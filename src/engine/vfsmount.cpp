#include "delta3.h"
#include "cidcache.h"
#include "vfsmount.h"
#include "binarypatch.h"   // PlanReadTime: patches the mount serves
#include "codedcache.h"    // UsePlainRecords: a predicted coded record mounts its plain twin
#include "apppaths.h"     // DataRoot: the cache of plain twins
#include "sessions.h"
#include "boxprefix.h"   // RemoveTree — a wipe that never follows a link (Windows)
#include <functional>
#include "platform/platform.h"
#include "procenv.h"         // SystemToolEnv + RunCommand
#include "commonutils.h"        // Log*
#include "persistlayer.h"       // Printable (a link target the game chose, in a log line)
#include "launchresolver.h"     // BoundaryLinkIndex / InnerRunnerMountRel (cross-namespace inner-runner mounts)
#include "treeplan.h"          // PlanTree — what the FS will make of a plan (from the FS repo via vgfs_core)
#include "varsubst.h"           // %variable% substitution in layer TARGETs (e.g. %ContentDir% → next to the exe)
#include "zipscan.h"            // shared ZIP64 CD walker (STORE check) — from the FS repo via vgfs_core
#include "hostio.h"             // HostIO::Open/Fstat for the ByteSource over a plain zip file
#include "bytesource.h"         // FdByteSource
#include <fstream>              // prefix-recipe read + marker seeding (zero-copy prefix assembly)
#include <sstream>

#include <QCoreApplication>
#include <QMetaObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QFileInfo>
#include <QString>
#include <QThread>

#include <fcntl.h>
#include <cerrno>
#ifndef _WIN32
#include <sys/file.h>   // flock (session ownership)
#endif
#include <unistd.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include <sys/stat.h>

#include <algorithm>
#include <cstring>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

//VFS layer helpers (IsVfsLayer/LayerType/ResolveLayerSource/...) live in ManifestModel; bring them in unqualified.
using namespace ManifestModel;

//Locates the vidyagodfs helper: next to the running binary first (via /proc/self/exe, which works
//in headless mode before any QApplication exists), else on PATH.
static std::string VidyagodfsPath()
{
#ifdef _WIN32
    constexpr const char *HelperName = "vidyagodfs.exe";
#else
    constexpr const char *HelperName = "vidyagodfs";
#endif
    std::filesystem::path Self = Platform::SelfExe();
    if (!Self.empty())
    {
        std::error_code ec;
        std::filesystem::path CoLocated = Self.parent_path() / HelperName;
        if (std::filesystem::exists(CoLocated, ec)) return CoLocated.string();
    }
    return HelperName;
}

//Returns the name of the first COMPRESSED (non-STORE) entry in the zip at Path, or "" if every entry
//is STORED (or the archive can't be parsed). Delegates to zipscan (the FS repo's shared ZIP64
//central-directory walker) — this file used to carry a near-identical hand-rolled copy of that walk.
//Used to block compressed zip layers before mounting — vidyagodfs serves zip layers zero-copy, which
//requires STORE.
static std::string ZipFirstCompressedEntry(const std::string &Path)
{
    HostIO::Fd Fd = HostIO::Open(Path, 0 /*O_RDONLY*/);
    if (Fd < 0) return "";
    HostIO::Stat St;
    if (HostIO::Fstat(Fd, St) != 0) { HostIO::Close(Fd); return ""; }
    FdByteSource Src(Fd, St.size, /*ownFd=*/true);   // closes Fd on destruction
    return zipscan::FirstCompressedEntry(Src);
}

//Builds the vidyagodfs JSON layer-spec from the resolved container: the DEFPREFIX base (when the runner
//generates a prefix), every VFS subcomponent rooted at CONTENT_ROOT + its TARGET (logically — no staging
//dirs), the persisted directories as durable RW passthrough layers (each UserDataPath/<Target> unioned at its
//runtime <Path>), and the always-ephemeral writable top branch (WRITELAYER). Array order is union priority
//(lowest first).
//The assembled plan is checked through the FS's own reading of it (CheckPlan) before it is handed over.
//WHOLE-LAYER %variable% substitution for the mount builders whose layer lists never pass through the resolver
//(the runner build, the inner-runner chain). It replaces a FIELD WHITELIST that substituted TARGET but
//not PATH or SUBMOUNTS — so a library package parented to a RUNNER (every one of the 26
//submount-using nodes carries a %var% in its destination) would mount under a directory literally named
//"%dxwnd_dir%", in silence. Whitelists rot; walking the whole object cannot miss a field added later.
//
//Substitutes VALUE BY VALUE rather than over the serialised text. The text form (dump -> substitute -> parse), which nothing uses any
//more, is only safe while no substituted VALUE can break JSON, and several
//can: %RuntimePath%, %TempPath% and %RunnerMount% are filesystem paths, backslash-laden on Windows, where "\U"
//and "\T" are invalid escapes; %PackageName%/%GameName% come from a package TITLE; CustomVar values are typed
//by the user in the pre-launch dialog. One quote or backslash and the re-parse fails — and returning the layer
//unchanged there means mounting with the tokens still in it, which is the exact disaster this function exists
//to prevent, arrived at silently.
//TOTAL readers. nlohmann's value() throws type_error.302 on a key that is PRESENT and NULL — which is the
//shape every read-only plan has — so the fix for that crash has to cover every read of a plan, not just the
//one that happened to crash first. An absent key and a null key mean the same thing here: not set.
static bool ReadBool(const nlohmann::ordered_json &J, const char *K)
{
    const auto It = J.find(K);
    return It != J.end() && It->is_boolean() && It->get<bool>();
}
static std::string ReadStr(const nlohmann::ordered_json &J, const char *K)
{
    const auto It = J.find(K);
    return (It != J.end() && It->is_string()) ? It->get<std::string>() : std::string();
}
static const nlohmann::ordered_json *ReadArray(const nlohmann::ordered_json &J, const char *K)
{
    const auto It = J.find(K);
    return (It != J.end() && It->is_array()) ? &*It : nullptr;
}

static nlohmann::ordered_json SubstituteLayerJson(const nlohmann::ordered_json &Sub,
                                                  const std::map<std::string, std::string> &Vars)
{
    return VarSubst::SubstituteJsonValues(Sub, Vars);
}

//What the FS will make of this plan, said through the engine before it mounts — so a launch reports it, and the audit
//captures the same line rather than re-deriving the plan and disagreeing about it. The FS decides (PlanTree): a delta
//whose bases name no file of this plan cannot rebuild, and it mounts without it.
static void CheckPlan(const nlohmann::ordered_json &Spec, const char *Ctx)
{
    for (const auto &L : Spec["layers"])
    {
        //SUBMOUNTS relocate a subtree to another runtime path, and every submount-using node in the library carries a
        //%var% in its destination. A token surviving there is the same silent disaster as one in TARGET — the files
        //mount under a directory literally named "%dxwnd_dir%".
        if (L.contains("hide") && L["hide"].is_array())
            for (const auto &H : L["hide"])
                if (H.is_string() && ManifestModel::HasLiveToken(H.get<std::string>()))
                    LogErr(Ctx, "Layer '" + (ReadStr(L, "source").empty() ? std::string("?") : ReadStr(L, "source")) + "': a hidden place '"
                                    + H.get<std::string>() + "' still contains a %token% after substitution — the layer "
                                      "will show what it should leave to the layers below.");
        if (L.contains("submounts") && L["submounts"].is_array())
            for (const auto &M : L["submounts"])
                if (M.is_string() && ManifestModel::HasLiveToken(M.get<std::string>()))
                    LogErr(Ctx, "Layer '" + (ReadStr(L, "source").empty() ? std::string("?") : ReadStr(L, "source")) + "': SUBMOUNT '"
                                    + M.get<std::string>() + "' still contains a %token% after substitution — "
                                      "those files will mount at that LITERAL path and be invisible.");
    }
    if (Spec.contains("removals") && Spec["removals"].is_array())
        for (const auto &R : Spec["removals"])
            if (R.is_object() && ManifestModel::HasLiveToken(ReadStr(R, "path")))
                LogErr(Ctx, "A removal '" + ReadStr(R, "path") + "' still contains a %token% after substitution — the layers "
                            "beneath it will show what the package no longer has.");
    ::Spec S;
    std::string Err;
    nlohmann::ordered_json Read = Spec;
    if (ReadStr(Read, "mountpoint").empty()) Read["mountpoint"] = "/";   // where it mounts is not the plan's question
    if (!ParseSpecText(Read.dump(), S, Err)) { LogErr(Ctx, "The mount plan is malformed (" + Err + ") — the FS will refuse it."); return; }
    for (const std::string &Why : PlanTree(S).problems)
        LogErr(Ctx, "The " + Why + ". The mount LEAVES IT OUT and its content will be missing from the runtime.");
}

//Who the mount reports owning its files: the user running it. A fixed 1000 broke every other uid: inside the
//sandbox's user namespace an unmapped owner reads as `nobody`, and a KEEP dir (saves) mounted 0775 refused the
//game's writes (CI's runner is uid 1001). On Windows the helper mounts as the mounting user (uid=-1) whatever the spec says.
static void SetMountOwner(nlohmann::ordered_json &Spec)
{
#ifdef _WIN32
    Spec["uid"] = 1000; Spec["gid"] = 1000;
#else
    Spec["uid"] = static_cast<unsigned>(::getuid()); Spec["gid"] = static_cast<unsigned>(::getgid());
#endif
}

nlohmann::ordered_json VfsMount::BuildLayerSpec(struct ContainerParams &ContainerParams)
{
    nlohmann::ordered_json Spec;
    Spec["mountpoint"] = ContainerParams.RuntimePath.string();
    SetMountOwner(Spec);
    Spec["readonly"] = ContainerParams.ReadOnlyVFS;
    //The mounts this launch makes share one budget of decompressed delta blocks (the FS splits it): the game's, and the
    //runner build's when it ships one (MountRunnerBuild, before this).
    Spec["launchMounts"] = VfsMount::RunnerShipsMountableBuild(ContainerParams) ? 2 : 1;
    if (ContainerParams.ReadOnlyVFS)
        Spec["writelayer"] = nullptr;
    else
    {
        //The RW upper is ALWAYS the ephemeral write layer (in /tmp). Durable state reaches the game only through
        //named KEEP-dir passthroughs below (each UserDataPath/<Target> unioned at its runtime <Path>) — there is no
        //whole-runtime "PersistAll makes the upper durable" mode any more, which is what keeps the instance config
        //(a sibling of the Target dirs) out of every game-writable mount.
        Spec["writelayer"] = ContainerParams.WriteLayerPath.string();
    }

    nlohmann::ordered_json Layers = nlohmann::ordered_json::array();

    //Prefix assembly has NO special case: a prefix-generating runner declares it as node LAYERS (default_pfx/DLL
    //VFSDirLayers + config_info/marker FileEdits), routed into SubComponentsArray by the resolver, so the generic
    //layer loop below + BuildDefaultData assemble the prefix from the delta chain — ZERO COPY, no wineboot, no
    //DEFPREFIX tree. Nothing to do here.

    //Host content placement is a RUNNER property (CONTENT_ROOT, resolved): "" = root; "drive_c/<UID>" maps
    //the game under Wine's C:; "pfx/drive_c/<UID>" places it inside Proton's pfx. Same game, different runner.
    const std::string &ContentRoot = ContainerParams.ContentRoot;

    // A layer's TARGET is %variable%-substituted (like runner ARGS/ENV) then placed RELATIVE TO THE VFS ROOT — there is
    // no implicit CONTENT_ROOT prefixing. The author states the anchor explicitly with variables: content root is
    // "%PrefixRoot%/drive_c/%PackageUID%", the wine system dir is "%PrefixRoot%/drive_c/windows/syswow64", etc. This is
    // what lets a node place files ANYWHERE in the runtime tree (prefix, system dir, userdata) instead of being trapped
    // under drive_c/<UID>. An absent TARGET means the VFS root ("" — the author composes from there). Content layers
    // pass an empty Base below; the inner-runner nesting passes its own mount base (engine-internal, not author TARGET).
    const std::map<std::string, std::string> Vars = ContainerParams.GetVariablesMap();
    //Resolves ONE already-extracted target string. Split out from the key-reading below because a multi-base
    //delta's bases are values inside an array, not a key on the layer — resolving them through a SYNTHETIC
    //one-key object (the first cut) made the diagnostic below read "Layer ? '?'", naming neither the layer type
    //nor the PATH, which is the only way to find the offender among 992 delta nodes. `Sub` is here for the
    //message and nothing else.
    //Substitutes, checks, then anchors. This is a SECOND pass for a layer that reached here through
    //BuildSubComponentsArray (which already substituted it), and that is deliberate: BuildLayerSpec's contract
    //is that it substitutes its own input, so it is correct for a caller that hands it raw layers — which the
    //tests do, and which any future caller might. Substitution is idempotent for every value that does not
    //contain a literal '%'.
    //
    //The cost, accepted rather than fixed: a value that legitimately contains a lone '%' (a game directory
    //like "100% Orange Juice") trips VarSubst's unmatched-'%' warning on the second pass. That is log noise on
    //a path that is otherwise silent; making it go away means dropping the substitution here and requiring
    //every caller to pre-substitute, which trades a cosmetic warning for a silent literal-token mount if any
    //caller ever forgets. The loud, wrong-looking warning is the better failure.
    auto ResolveOneTarget = [&](const std::string &Base, std::string T,
                                const nlohmann::ordered_json &Sub, const char *Key) -> std::string {
        VarSubst::StringVariableSubstitution(T, Vars);
        //A token that survived substitution becomes a LITERAL DIRECTORY NAME in the mount plan: the layer mounts at
        //"%Foo%/whatever", the game sees none of those files, and the mount itself succeeds — the quietest failure
        //this subsystem can produce. VarSubst names the variable; this says what it cost.
        if (ManifestModel::HasLiveToken(T))
            LogErr("VfsMount::BuildLayerSpec", "Layer " + (ReadStr(Sub, "TYPE").empty() ? std::string("?") : ReadStr(Sub, "TYPE")) + " '"
                                                   + (ReadStr(Sub, "PATH").empty() ? std::string("?") : ReadStr(Sub, "PATH")) + "': " + Key + " still contains a "
                                                   "%token% after substitution (\"" + T + "\") — it will mount at that "
                                                   "LITERAL path and its files will be invisible to the game.");
        T = NormalizeTargetPath(T);                                         // win separators + slash trim
        if (T.empty()) return Base;
        return Base.empty() ? T : (Base + "/" + T);
    };
    auto ResolveTargetKey = [&](const std::string &Base, const nlohmann::ordered_json &Sub, const char *Key) -> std::string {
        if (!Sub.contains(Key) || !Sub[Key].is_string()) return Base;
        return ResolveOneTarget(Base, Sub[Key].get<std::string>(), Sub, Key);
    };
    auto ResolveTarget = [&](const std::string &Base, const nlohmann::ordered_json &Sub) { return ResolveTargetKey(Base, Sub, "TARGET"); };
    // A layer's SOURCE is %variable%-substituted too (like TARGET): after substitution an ABSOLUTE path is used as-is
    // (LayerLocator), so a node can source from a RUNTIME path — e.g. a prefix-assembly VFSDirLayer with
    // PATH "%RunnerMount%/files/share/default_pfx". Package-content layers carry no %VAR% and are unaffected.
    auto ResolveSource = [&](const nlohmann::ordered_json &Sub, const std::filesystem::path &PkgPath) -> std::string {
        nlohmann::ordered_json S = Sub;
        auto SubP = [&](nlohmann::ordered_json &J){ if (J.contains("PATH") && J["PATH"].is_string()) {
            std::string P = J["PATH"].get<std::string>(); VarSubst::StringVariableSubstitution(P, Vars); J["PATH"] = P; } };
        SubP(S);
        if (S.contains("SOURCE") && S["SOURCE"].is_object()) SubP(S["SOURCE"]);
        return ResolveLayerSource(S, PkgPath);
    };

    auto SubstituteLayer = [&](const nlohmann::ordered_json &Sub) { return SubstituteLayerJson(Sub, Vars); };

    //Check-only twins for callers that have ALREADY substituted (the inner-runner chain). Same diagnostic,
    //same anchoring, no second substitution pass.
    auto CheckOneTarget = [&](const std::string &Base, std::string T,
                              const nlohmann::ordered_json &Sub, const char *Key) -> std::string {
        if (ManifestModel::HasLiveToken(T))
            LogErr("VfsMount::BuildLayerSpec", "Layer " + (ReadStr(Sub, "TYPE").empty() ? std::string("?") : ReadStr(Sub, "TYPE"))
                                                   + " '" + (ReadStr(Sub, "PATH").empty() ? std::string("?") : ReadStr(Sub, "PATH"))
                                                   + "': " + Key + " still contains a %token% after substitution (\"" + T
                                                   + "\") — it will mount at that LITERAL path and its files will be "
                                                     "invisible to the game.");
        T = NormalizeTargetPath(T);
        if (T.empty()) return Base;
        return Base.empty() ? T : (Base + "/" + T);
    };
    auto ResolveTargetPresubstituted = [&](const std::string &Base, const nlohmann::ordered_json &Sub) {
        return CheckOneTarget(Base, ReadStr(Sub, "TARGET"), Sub, "TARGET");
    };
    //The plans' removals, each once (NodeLower::ContentOps' REMOVES): one list the FS indexes, each gone from its plan's layers
    //laid up to it. A game's removal paths are guest coordinates, mapped into the runner's layout like its places.
    nlohmann::ordered_json Removals = nlohmann::ordered_json::array();
    size_t PlanStart = 0;
    for (auto &Sub : ContainerParams.SubComponentsArray)
    {
        if (!IsVfsLayer(Sub.value("TYPE", std::string()))) continue;
        SpecRemovals(Sub, Layers.size(), PlanStart, Removals, [&](const std::string &R) { return LaunchResolver::GuestToLayout(ContainerParams, R); });
        Layers.push_back(MakeVfsSpecLayer(Sub, ResolveSource(Sub, ContainerParams.PackagePath),
                                          ResolveTarget(std::string(), Sub)));   // VFS-root-relative target
    }

    //CROSS-NAMESPACE NESTING: an INNER chain runner (e.g. a win32 emulator under proton) runs inside the boundary's
    //guest fs, so its build mounts as content under <CONTENT_ROOT>/__runner_<id>__. Gated on inner links existing —
    //a complete no-op for every classic [content-runner, native] chain (BoundaryLinkIndex == 0).
    if (const int B = LaunchResolver::BoundaryLinkIndex(ContainerParams); B > 0)
        for (int i = 0; i < B; ++i)
        {
            const RunnerLink &L = ContainerParams.RunnerChain[i];
            const std::string Base = ContentRoot.empty() ? LaunchResolver::InnerRunnerMountRel(L.NodeId)
                                                         : (ContentRoot + "/" + LaunchResolver::InnerRunnerMountRel(L.NodeId));
            for (const auto &Raw : L.Layers)
            {
                if (!IsVfsLayer(Raw.value("TYPE", std::string()))) continue;
                //Substituted HERE (PATH and SUBMOUNTS too, not just TARGET) because an inner-runner link's
                //layers never pass through BuildSubComponentsArray. So the target resolvers must NOT
                //substitute again: this branch is the pre-substituted one, and a second pass over a finished
                //value makes a legitimate '%' in it trip the unmatched-token warning on every launch and
                //leaves the surviving-token error unable to tell "failed to resolve" from "came out of a
                //variable". (The SubComponentsArray loop above keeps substituting: it is BuildLayerSpec's
                //stated contract, and the tests feed it raw layers.)
                const nlohmann::ordered_json Sub = SubstituteLayer(Raw);
                nlohmann::ordered_json Spec = MakeVfsSpecLayer(Sub, ResolveLayerSource(Sub, L.PackagePath),
                                                               ResolveTargetPresubstituted(Base, Sub));
                //its hidden places are under the inner runner's mount too, as its target is (and its removals: its own plan's)
                if (Spec.contains("hide") && Spec["hide"].is_array())
                    for (auto &H : Spec["hide"]) if (H.is_string()) H = CheckOneTarget(Base, H.get<std::string>(), Sub, "HIDE");
                SpecRemovals(Sub, Layers.size(), PlanStart, Removals, [&](const std::string &R) { return CheckOneTarget(Base, R, Sub, "REMOVES"); });
                Layers.push_back(std::move(Spec));
            }
        }

    //DEFAULTDATA — package-encoded base (non-OVERRIDE) Reg/File edits, at the runtime root. Above the
    //component layers (so the edits override the package's own content) but below the writelayer (so the
    //user's persisted changes win). Built by BuildDefaultData for any runner; absent for edit-less packages.
    if (!ContainerParams.DefaultDataPath.empty()
        && std::filesystem::exists(ContainerParams.DefaultDataPath))
        Layers.push_back({{"type", "dir"}, {"source", ContainerParams.DefaultDataPath.string()}, {"target", ""}, {"rw", false},
                          {"fixed", true}});   // built before the mount, never changed under it

    //DIR persists → durable RW passthrough layers (high priority, appended after content). Each unions the durable
    //UserDataPath/<Target> over the lower layers AT its runtime <Path> (so a prefix skeleton stays visible) while
    //writes land in the durable Target dir — live. A Path=="" persist (file PersistAll) passes the Target dir
    //through at the runtime ROOT (target ""). The durable source is UserDataPath/<Target>, a NAMED sibling of the
    //instance config, never the instance-dir root — so instance.json is never inside a game-writable mount.
    //A dry run keeps nothing: the kept folders are read, not written through (the game's writes copy up into the
    //writelayer, which goes with the runtime).
    //A dry run of an instance never played has no kept folder yet: nothing is made in USERDATA for it, but the game
    //still sees the folder, empty (an empty read-only folder in the session's TempPath; its writes copy up into the
    //writelayer). A declared kept folder exists from the first launch in every mode: Bloodborne's Lantern runner
    //copies its default lantern.ini into it before making it, and a dry run without the folder failed there (12-07).
    for (const PersistTarget &D : ContainerParams.KeepDirs)
    {
        std::filesystem::path Kept = ContainerParams.UserDataPath / D.Target;
        if (std::error_code Ec; ContainerParams.DryRun && !std::filesystem::is_directory(Kept, Ec))
        {
            Kept = ContainerParams.TempPath / "dry-run-kept" / D.Target;
            std::filesystem::create_directories(Kept, Ec);
        }
        Layers.push_back({{"type", "dir"}, {"source", Kept.string()}, {"target", D.Path}, {"rw", !ContainerParams.DryRun}});
    }

    //A read-only layer identical to one above it (every field: type, source, target, ...) is wholly hidden by it: the
    //lower copy is dropped. A row that names its in-package runner's NODE brings the runner's zip a second time
    //(Bloodborne's Lantern and bbport rows, 12-07); the view and every priority stay the same, one mount layer fewer.
    for (size_t I = 0; I < Layers.size();)
    {
        bool Hidden = false;
        if (!Layers[I].value("rw", false))
            for (size_t J = I + 1; J < Layers.size() && !Hidden; ++J) Hidden = Layers[J] == Layers[I];
        if (Hidden) Layers.erase(I);
        else ++I;
    }

    //The mount plan IS the game's filesystem, and its ORDER IS PRIORITY — yet until now it was assembled and handed
    //to the FUSE helper without ever being stated. Print it: index, type, rw, target, source, and whether the source
    //actually exists. A layer whose source is gone mounts EMPTY and succeeds, so the game just quietly misses those
    //files; that is the same silence class as the FileEdit that never applied.
    LogOut("VfsMount::BuildLayerSpec", "Mount plan for " + ContainerParams.RuntimePath.string() + " — "
                                           + std::to_string(Layers.size()) + " layer(s), listed LOWEST priority first"
                                           + (ContainerParams.ReadOnlyVFS ? ", read-only (no writelayer)"
                                                                          : ", writelayer " + ReadStr(Spec, "writelayer")));
    //The SOURCE-EXISTENCE sweep lives in MountVFS, not here: it asks a question about the filesystem AT MOUNT
    //TIME, and a plan is also built by callers that will never mount one (--audit-packages builds all 960).
    //There, runtime-sourced layers legitimately do not exist yet, and reporting them made a healthy library
    //emit 56 errors of pure context artifact — which is how a diagnostic stops being read.

    Spec["layers"] = Layers;
    if (!Removals.empty()) Spec["removals"] = std::move(Removals);
    CheckPlan(Spec, "VfsMount::BuildLayerSpec");
    return Spec;
}

//Writes the layer-spec and mounts it by spawning vidyagodfs onto RuntimePath, replacing the former
//unionfs+fuse-zip+bindfs+staging pipeline with a single FUSE mount. The helper daemonizes once the
//mount is live, so the spawn returns; we then poll mountinfo to confirm readiness before proceeding.
//RuntimePath registers for the non-lazy save-safe unmount whenever durable data is reachable through
//the mount (any directory-persist RW passthrough), else the lazy path.
//A layer whose source is gone mounts EMPTY and succeeds, so the game just quietly misses those files — the same
//silence class as a FileEdit that never applied. A pure question about a plan and the filesystem, so it is named
//and callable: the MOUNT asks it (where "does this exist yet" is meaningful), a test asks it directly, and the
//plan BUILDER deliberately does not — --audit-packages builds 960 plans it will never mount, and there the
//runtime-sourced layers legitimately do not exist yet.
//Creates the writable paths a built plan NAMES: the write branch and every RW passthrough source (the durable
//persist-dir sources). The counterpart to building a plan without side effects — the plan says what it needs, the
//mount provides it. Named and callable so the two halves can be tested apart: nothing else in the suite can
//mount, so without this a mount that stopped creating them would break only on real hardware.
bool VfsMount::MaterializePlanPaths(const nlohmann::ordered_json &Spec)
{
    std::error_code Ec;
    bool Ok = true;
    //`writelayer` is NULL on every read-only plan — the runner build, runner install, a read-only runtime — and
    //nlohmann's value() THROWS on a present-but-wrong-type key rather than returning the default. It only
    //defaults when the key is ABSENT. So this read has to be total, like every other read of a spec field.
    const auto WLIt = Spec.find("writelayer");
    if (WLIt != Spec.end() && WLIt->is_string())
    {
        const std::string WL = WLIt->get<std::string>();
        //The game can swap it for a link between sessions (TempPath is open to it, and a busy mount leaves it in
        //place): the helper would then write the session into whatever the link names.
        if (!WL.empty() && std::filesystem::is_symlink(WL, Ec))
        {
            if (!std::filesystem::remove(WL, Ec) || Ec)
            {
                LogErr("VfsMount::MaterializePlanPaths", "The writelayer " + WL + " is a link and could not be removed ("
                       + (Ec ? Ec.message() : std::string("gone")) + ") — not mounting a session that would write through it.");
                return false;
            }
            LogWarn("VfsMount::MaterializePlanPaths", "The writelayer " + WL + " was a link — replaced by an empty folder.");
        }
        if (!WL.empty()) std::filesystem::create_directories(WL, Ec);
    }
    const auto LayersIt = Spec.find("layers");
    if (LayersIt == Spec.end() || !LayersIt->is_array()) return Ok;
    for (const auto &L : *LayersIt)
    {
        if (!L.is_object() || !ReadBool(L, "rw")) continue;
        const auto SrcIt = L.find("source");
        if (ReadStr(L, "type") != "dir" || SrcIt == L.end() || !SrcIt->is_string()) continue;
        const std::filesystem::path Src = SrcIt->get<std::string>();
        //A kept folder (an RW passthrough) that is a link: served as is, every write into the keep, the launcher's own
        //edits included, would land where it points, and the sandbox cannot open it to the game (bwrap refuses to
        //mount on a link). A game could leave one when the whole instance folder was open to it; a user may have made
        //one on purpose (saves in a synced folder). Either way it is not removed: the launch stops and says so.
        if (std::filesystem::is_symlink(Src, Ec))
        {
            const std::filesystem::path To = std::filesystem::read_symlink(Src, Ec);
            LogErr("VfsMount::MaterializePlanPaths", "The kept folder " + Src.string() + " is a link (to "
                   + PersistLayer::Printable(To.string()) + "), not a folder — not launching. Kept data is served from "
                   "the instance folder itself: move what the link points at into a folder of that name.");
            Ok = false;
            continue;
        }
        std::filesystem::create_directories(Src, Ec);
    }
    return Ok;
}

size_t VfsMount::ReportMissingSources(const nlohmann::ordered_json &Spec, bool SkipRuntimeSourced)
{
    const nlohmann::ordered_json *LayersPtr = ReadArray(Spec, "layers");
    const nlohmann::ordered_json Layers = LayersPtr ? *LayersPtr : nlohmann::ordered_json::array();
    size_t MissingSources = 0;
    for (size_t i = 0; i < Layers.size(); ++i)
    {
        const auto &L      = Layers[i];
        const std::string S = ReadStr(L, "source");
        //A RUNTIME-SOURCED layer reads from a path that only exists once something else is mounted (a prefix
        //assembly layer under %RunnerMount%), and an RW passthrough source is created BY the mount. Neither is
        //missing before a mount — a caller that is not mounting says so rather than reporting both as broken.
        if (SkipRuntimeSourced && (ReadBool(L, "rw") || ReadBool(L, "runtimeSourced"))) continue;
        //A gen 10 listing of files by CID gets its source (the launch's recipes) from the CID cache, after this: what of
        //it nothing makes is the cache's to say (CidCache::UseRecipes, which refuses the launch then)
        if (ReadStr(L, "type") == "cids" && S.empty()) continue;
        const bool Exists   = !S.empty() && std::filesystem::exists(S);
        if (!Exists) ++MissingSources;
        LogOut("VfsMount::ReportMissingSources", "  [" + std::to_string(i) + "] " + (ReadStr(L, "type").empty() ? std::string("?") : ReadStr(L, "type"))
                                               + (ReadBool(L, "rw") ? " rw " : " ro ") + "target='"
                                               + ReadStr(L, "target") + "' source=" + (S.empty() ? "(none)" : S)
                                               + (Exists ? "" : "   <-- SOURCE DOES NOT EXIST"));
    }
    if (MissingSources)
        LogErr("VfsMount::ReportMissingSources", std::to_string(MissingSources) + " of " + std::to_string(Layers.size())
                                               + " layer source(s) do not exist on disk — those layers will mount EMPTY "
                                                 "and the mount will still succeed. Expect missing files in the game.");
    return MissingSources;
}

//Gets a built plan ready to hand to the FS: create what it NAMES, then report what is still missing.
//The ORDER is the point and is why this is one function rather than two calls at the call site: the RW
//passthrough sources (the durable persist-dir sources) are created BY the mount, so sweeping first reports layers that
//are about to appear — a false "N of M layer source(s) do not exist" on the one diagnostic that exists to catch
//genuinely absent content. Splitting the plan builder from the mount inverted this order once already; as two
//statements in MountVFS nothing could pin the sequence, because no test can mount.
bool VfsMount::PrepareMount(const nlohmann::ordered_json &Spec)
{
    const bool Ok = VfsMount::MaterializePlanPaths(Spec);
    VfsMount::ReportMissingSources(Spec);
    return Ok;
}

bool VfsMount::MountVFS(struct ContainerParams &ContainerParams)
{
    nlohmann::ordered_json Spec = BuildLayerSpec(ContainerParams);

    //Materialize what the plan says it needs. BuildLayerSpec only COMPUTES these paths (KEEP dirs under
    //UserDataPath, DROP shadows under TempPath); creating them is the mount's job, so a plan can be built and
    //inspected — by a test, or by --audit-packages — without writing to the user's data directory.

    if (!VfsMount::PrepareMount(Spec)) return false;

    //A coded layer whose record is PREDICTED (small, the package's form) mounts its plain twin from this machine's cache
    //(made once, here, the first time): reads then never run the encoder family.
    CodedCache::UsePlainRecords(Spec, AppPaths::DataRoot() / "CACHE" / "coded", false, /*Wait=*/false);
    //Gen 10: every listing of files by CID reads the recipes this machine's CID cache chose from its packages' storage
    if (const size_t Missing = CidCache::UseRecipes(Spec, AppPaths::DataRoot() / "CACHE"))
    {   //a game missing files runs into I/O errors far from here: said once, whole, before anything mounts
        LogErr("VfsMount::MountVFS", std::to_string(Missing) + " file(s) of this launch are listed by CID but nothing in its packages' storage "
               "makes them (the first are logged above): the package is incomplete on this machine (`catalog validate` names them)");
        return false;
    }

    //Gen 10 (decision 29): a node mounted from its tree's map reads every tree its map names; one missing is refused here,
    //whole, not found as a game's missing files far from here
    delta3::Reader GateReader;                                //(one for every layer: it opens a folder's deltas once)
    if (const auto *Ls = ReadArray(Spec, "layers"))
        for (const auto &L : *Ls)
        {
            std::string Why;
            //(SPEC_DELTA3) a node's own files read from its delta: the delta, and every delta and file its entries name
            if (ReadStr(L, "type") == "cids" && !ReadStr(L, "delta").empty())
            {
                if (!ReadStr(L, "error").empty()) { LogErr("VfsMount::MountVFS", "a listing of " + ReadStr(L, "node") + " did not read: " + ReadStr(L, "error")); return false; }
                if (!delta3::Complete(GateReader, ReadStr(L, "delta"), ReadStr(L, "deltaNode"), Why))
                {
                    LogErr("VfsMount::MountVFS", "the files of " + ReadStr(L, "delta") + " do not read here: " + Why);
                    return false;
                }
                continue;
            }
            if (ReadStr(L, "type") != "map") continue;
            if (!delta3::Complete(GateReader, ReadStr(L, "source"), ReadStr(L, "cid"), Why))
            {
                LogErr("VfsMount::MountVFS", "the files of " + ReadStr(L, "source") + " do not read here: " + Why);
                return false;
            }
        }

    //Zip layers are served zero-copy, which requires STORE (uncompressed). Block any compressed
    //archive up front with a re-zip dialog (GUI) / log (headless), before mounting.
    const nlohmann::ordered_json *ZipLayers = ReadArray(Spec, "layers");
    for (const auto &L : ZipLayers ? *ZipLayers : nlohmann::ordered_json::array())
    {
        if (ReadStr(L, "type") != "zip") continue;
        std::string Src = ReadStr(L, "source");
        std::string Bad = ZipFirstCompressedEntry(Src);
        if (Bad.empty()) continue;

        //Said once, whole: a launch that fails to build shows its first error (the launch window's message).
        LogErr("VfsMount::MountVFS", "a zip layer is compressed (" + Src + ", first compressed entry '" + Bad + "'): zip layers are "
               "served as they are on disk, so they must be STORED — re-zip it with `zip -0 -r`, or run tools/store-zips.sh "
               "over the library");
        return false;
    }

    //The game's BinaryPatches on files the layers serve: put in the spec, so the mount serves them as it reads the files
    //(a one-byte fix to a disc image copies nothing). What is not planned here is written after the mount.
    BinaryPatch::PlanReadTime(ContainerParams, Spec);

    std::filesystem::path SpecPath = ContainerParams.TempPath / "vidyagodfs.spec.json";
    long long HelperPid = 0;
    if (!VfsMount::SpawnVidyagodfs(Spec, ContainerParams.RuntimePath, SpecPath, &HelperPid, ContainerParams.SandboxRemountsRuntime))
    {
        LogErr("VfsMount::MountVFS", "vidyagodfs mount did not appear at " + ContainerParams.RuntimePath.string());
        return false;
    }
    if (HelperPid > 0) ContainerParams.VfsHelperPids.push_back(HelperPid);   // Windows: terminated on Cleanup

    //Durable-backed when a live RW path reaches USERDATA through the mount: any dir persist is a live passthrough of
    //UserDataPath/<Target>. KEEP files/registry are copy-captured before unmount, not live.
    if (!ContainerParams.KeepDirs.empty())
        ContainerParams.CleanupPersistPaths.push_back(ContainerParams.RuntimePath);
    else
        ContainerParams.CleanupUnmountPaths.push_back(ContainerParams.RuntimePath);
    LogSucc("VfsMount::MountVFS", "Successfully mounted VFS.");
    return true;
}

std::vector<std::string> VfsMount::HelperArgs(const std::filesystem::path &SpecPath, const std::filesystem::path &Mountpoint,
                                              const std::string &WatchPid, bool Uncached)
{
    std::vector<std::string> A = { SpecPath.string(), Mountpoint.string(), "--watch-pid", WatchPid, "-o", "auto_cache" };
    if (Uncached) A.push_back("--uncached");
    return A;
}

//Low-level vidyagodfs mount: write Spec to SpecPath, spawn the helper onto Mountpoint, poll until live.
bool VfsMount::SpawnVidyagodfs(const nlohmann::ordered_json &Spec, const std::filesystem::path &Mountpoint,
                                       const std::filesystem::path &SpecPath, long long *OutPid, bool Uncached)
{
    //Every mount in the app goes through here — the runtime, the runner build, runner install — so this is the
    //one place that can guarantee a plan's writable paths exist before the helper is handed the spec. Doing it
    //in MountVFS instead left the runner paths to chance and left the call itself unpinnable: no test can FUSE
    //mount, so deleting it broke only real hardware.
    if (!VfsMount::MaterializePlanPaths(Spec)) return false;
    {
        std::ofstream Out(SpecPath);   // SpecPath lives under TempPath (already created) — safe on both OSes
        if (!Out) { LogErr("VfsMount::SpawnVidyagodfs", "Cannot write spec " + SpecPath.string()); return false; }
        Out << Spec.dump(2);
    }
    const std::string Helper = VidyagodfsPath();
    LogOut("VfsMount::SpawnVidyagodfs", "Mounting " + Mountpoint.string() + " via " + Helper);
    //--watch-pid: the helper's watchdog auto-unmounts if this (spawner) process dies, so a crash never leaks a mount.
    const std::string WatchPid = std::to_string(QCoreApplication::applicationPid());
#ifdef _WIN32
    // WinFsp CREATES the mountpoint itself (a reparse-point dir, or a drive letter) — mounting onto an
    // existing directory fails, so unlike Linux we must NOT pre-create it. And WinFsp's fuse_main BLOCKS
    // serving (no daemonize), so start the helper detached and poll until the mountpoint materializes.
    //WinFsp is a system-wide kernel driver; without it the helper cannot load winfsp-x64.dll and dies at once, which
    //used to surface only as "mount did not appear".
    const QString WinFspDll = QProcessEnvironment::systemEnvironment().value("ProgramFiles(x86)", "C:/Program Files (x86)")
                            + "/WinFsp/bin/winfsp-x64.dll";
    if (!QFileInfo::exists(WinFspDll))
    {
        LogErr("VfsMount::SpawnVidyagodfs", "WinFsp is not installed (no " + WinFspDll.toStdString()
               + "): every game is mounted through it — install it from https://winfsp.dev and launch again.");
        return false;
    }
    //WinFsp refuses a mountpoint that exists, and the wait below reads "it exists" as "it is mounted": a leftover from
    //a run that died would fail the mount AND read as success. An empty one is removed; anything else is reported.
    {
        std::error_code Ec;
        if (std::filesystem::is_directory(Mountpoint, Ec) && std::filesystem::is_empty(Mountpoint, Ec))
            std::filesystem::remove(Mountpoint, Ec);
        if (std::filesystem::exists(Mountpoint, Ec))
        {
            LogErr("VfsMount::SpawnVidyagodfs", "the mount folder already exists and is not empty (left by an earlier run?): "
                   + Mountpoint.string() + " — WinFsp cannot mount over it.");
            return false;
        }
    }
    //The helper serves detached, so its own output is kept in files beside the spec, and shown when the mount fails.
    const std::filesystem::path OutLog = SpecPath.parent_path() / (SpecPath.stem().string() + ".out.log");
    const std::filesystem::path ErrLog = SpecPath.parent_path() / (SpecPath.stem().string() + ".err.log");
    QProcess Proc;
    Proc.setProgram(QString::fromStdString(Helper));
    //A drive letter goes to WinFsp as "W:" (its mountpoint syntax), a folder as itself.
    std::string Where = Mountpoint.string();
    if (Where.size() == 3 && Where[1] == ':' && (Where[2] == '\\' || Where[2] == '/')) Where.pop_back();
    Proc.setArguments({ QString::fromStdString(SpecPath.string()), QString::fromStdString(Where),
                        "--watch-pid", QString::fromStdString(WatchPid) });
    Proc.setStandardOutputFile(QString::fromStdString(OutLog.string()));
    Proc.setStandardErrorFile(QString::fromStdString(ErrLog.string()));
    qint64 Pid = 0;
    if (!Proc.startDetached(&Pid))
    { LogErr("VfsMount::SpawnVidyagodfs", "Failed to start " + Helper); return false; }
    if (OutPid) *OutPid = (long long)Pid;
    for (int i = 0; i < 100; ++i)   // ~10s: mountpoint appears once WinFsp has mounted (exists() flips false→true)
    {
        if (std::filesystem::exists(Mountpoint)) { LogSucc("VfsMount::SpawnVidyagodfs", "mount live at " + Mountpoint.string()); return true; }
        QThread::msleep(100);
    }
    LogErr("VfsMount::SpawnVidyagodfs", "vidyagodfs mount did not appear at " + Mountpoint.string() + " — its output:");
    for (const auto &F : { ErrLog, OutLog })
    {
        std::ifstream In(F);
        std::string Line; int N = 0;
        while (std::getline(In, Line) && N < 40) { if (!Line.empty()) { LogErr("vidyagodfs", Line); ++N; } }
        if (N == 0) LogErr("vidyagodfs", "(nothing in " + F.filename().string() + ")");
    }
    return false;
#else
    //A mount already at (or under) the mountpoint, left by a run whose unmount failed: the helper cannot mount over it
    //(it exits non-zero) and the wait below would read the old mount as this one, so the game would run on another
    //build's files. Refused (the Packagizer's hash pass read Minecraft 1.21.5-pre2's files as pre3's this way, 12-07).
    if (const auto Old = Sessions::MountpointsUnder(Mountpoint); !Old.empty())
    {
        LogErr("VfsMount::SpawnVidyagodfs", "something is already mounted at " + Old.front() + " (left by an earlier run?): "
               "not mounting over it, or this launch would read its files");
        return false;
    }
    std::filesystem::create_directories(Mountpoint);   // FUSE mounts onto an existing empty dir
    const std::vector<std::string> Args = HelperArgs(SpecPath, Mountpoint, WatchPid, Uncached);
    //Said from the command line itself (the launch matrix reads it): what the helper is given, not what was meant.
    if (std::find(Args.begin(), Args.end(), "--uncached") != Args.end())
        LogOut("VfsMount::SpawnVidyagodfs", "(uncached: the game runs on the sandbox's own mount of it)");
    int result = RunCommand(Helper, Args);
    LogOut("VfsMount::SpawnVidyagodfs", "vidyagodfs spawn exit: " + std::to_string(result));
    if (OutPid) *OutPid = 0;   // Linux unmounts by mountpoint (fusermount3), not by pid
    if (result != 0)   // the helper exits 0 only once its mount is live (it daemonizes then)
    {
        LogErr("VfsMount::SpawnVidyagodfs", "vidyagodfs exited " + std::to_string(result) + ": " + Mountpoint.string() + " is not mounted");
        return false;
    }
    for (int i = 0; i < 50; ++i)
    {
        if (!Sessions::MountpointsUnder(Mountpoint).empty()) return true;
        QThread::msleep(100);
    }
    return false;
#endif
}

//Mounts the selected runner's build (its VFSZipLayer subcomponents) read-only at RunnerMountPath — the
//separate-mount, installed-runner model. The zips are mounted (never extracted) at the mount root by their
//resolved (cached) source. Registers the mount for lazy cleanup. No-op when the runner ships no build or is
//unified into the game RUNTIME.
//The runner build's mount plan, separated from the act of mounting it. It used to be built inline inside
//MountRunnerBuild, which meant the ONE builder where multi-base deltas actually pay (a prefix delta'd over
//[wine ‖ dxvk]) had no seam a test could reach: deleting its whole base-resolution block left every suite green.
nlohmann::ordered_json VfsMount::BuildRunnerLayerSpec(struct ContainerParams &ContainerParams)
{
    nlohmann::ordered_json Spec;
    Spec["mountpoint"] = ContainerParams.RunnerMountPath.string();
    SetMountOwner(Spec);
    Spec["readonly"] = true; Spec["writelayer"] = nullptr;
    Spec["launchMounts"] = 2;   // the game's mount follows (MountVFS): one budget of delta blocks between them
    nlohmann::ordered_json Layers = nlohmann::ordered_json::array();
    // A runner build may itself be a .vgdelta CHAIN (many Proton versions = base + deltas); MakeVfsSpecLayer handles
    // VFSDeltaLayer so pinning a specific version reconstructs it (its base zip precedes it — closure order is
    // parents-first). TARGETs are bare (beside the runner-mount root — no per-link base prefix here) and
    // %VAR%-substituted from the closure, so a SHARED library node (e.g. a dedup'd dxvk pinned by many proton versions)
    // can place itself per-referrer via TARGET:"%DXVK_TARGET%" — the composing runner defines DXVK_TARGET.
    const std::map<std::string, std::string> Vars = ContainerParams.GetVariablesMap();
    //Same substitution AND the same surviving-%token% diagnostic as the content mount. The first cut of this block
    //had its own bare substitution helper with no token check at all, so a runner-build layer whose target failed
    //to substitute produced a wrong mount plan in total silence — the one diagnostic this subsystem has, absent
    //from the one builder where multi-base actually pays (a prefix delta'd over [wine ‖ dxvk]).
    //CHECKS a target, it does not substitute one: SubstituteLayerJson below already walked every string in the
    //layer. Substituting again would run a second pass over an already-substituted value, so a legitimate '%'
    //in a VALUE would trip the unmatched-token warning on every launch, and the surviving-token diagnostic
    //could then only fire for a token that came out of a variable rather than one that failed to resolve.
    auto CheckTarget = [&](const std::string &In, const nlohmann::ordered_json &Sub, const char *Key) -> std::string {
        const std::string &T = In;
        if (ManifestModel::HasLiveToken(T))
            LogErr("VfsMount::MountRunnerBuild", "Runner layer " + (ReadStr(Sub, "TYPE").empty() ? std::string("?") : ReadStr(Sub, "TYPE")) + " '"
                                                     + (ReadStr(Sub, "PATH").empty() ? std::string("?") : ReadStr(Sub, "PATH")) + "': " + Key
                                                     + " still contains a %token% after substitution (\"" + T
                                                     + "\") — it will mount at that LITERAL path and its files will "
                                                       "be invisible to the runtime.");
        return NormalizeTargetPath(T);
    };
    //RunnerLayers are assigned straight from the boundary runner's node (launchresolver: CP.RunnerLayers =
    //Boundary.Layers) and never pass through BuildSubComponentsArray, so NOTHING has substituted them yet.
    //Substituting the whole layer here covers PATH and SUBMOUNTS as well as TARGET — a library package parented
    //to a runner would otherwise mount under a literal "%dxwnd_dir%".
    //the runner's own removals (its chain's: its layers are that chain's), each once, in the runner's own layout
    nlohmann::ordered_json Removals = nlohmann::ordered_json::array();
    size_t PlanStart = 0;
    for (const auto &RawSub : ContainerParams.RunnerLayers)
    {
        if (!IsVfsLayer(ReadStr(RawSub, "TYPE"))) continue;
        const nlohmann::ordered_json Sub = SubstituteLayerJson(RawSub, Vars);
        SpecRemovals(Sub, Layers.size(), PlanStart, Removals, [&](const std::string &R) { return CheckTarget(R, Sub, "REMOVES"); });
        Layers.push_back(MakeVfsSpecLayer(Sub, ResolveLayerSource(Sub, ContainerParams.RunnerPackagePath),
                                          CheckTarget(ReadStr(Sub, "TARGET"), Sub, "TARGET")));
    }
    // NB: GE-Proton's protonfixes hack forces PROTON_DLL_COPY='*' (COPY every builtin DLL into the prefix, ~650 MB,
    // instead of symlinking). It is neutralized by the `proton-settings` content node, which every runner PARENTs:
    // it ships a user_settings.py (VFSFileLayer, TARGET "") mounted right here at the runner-mount root, and proton
    // `import user_settings` (from its install dir, on sys.path) BEFORE setup_prefix runs — the import's side-effect
    // restores proton's default DLL_COPY list, so builtins SYMLINK into the RO wine mount. Pure node data; no engine
    // special-case (the loop above already mounted it like any other runner-build VFS layer).
    Spec["layers"] = Layers;
    if (!Removals.empty()) Spec["removals"] = std::move(Removals);
    CheckPlan(Spec, "VfsMount::BuildRunnerLayerSpec");
    return Spec;
}

//Does this container have a runner build to mount at all? Asked by the mount and by every caller that wants the
//runner's plan — stated once, because the same conjunction spelled out at two call sites is how "which node
//holds this" came to be answered four different ways.
bool VfsMount::RunnerShipsMountableBuild(const struct ContainerParams &ContainerParams)
{
    return ContainerParams.RunnerShipsBuild && !ContainerParams.UnifiedRuntime
           && !ContainerParams.RunnerLayers.empty();
}

bool VfsMount::MountRunnerBuild(struct ContainerParams &ContainerParams)
{
    if (!VfsMount::RunnerShipsMountableBuild(ContainerParams)) return true;

    //Ensure TempPath (for the spec) + the RUNNER mountpoint exist. This mount can run before MountVFS (which otherwise
    //creates TempPath), e.g. for a native runner that ships a build without generating a wine prefix — CleanStaleRuntime
    //may have removed TempPath, and SpawnVidyagodfs does not create it. create_directories is idempotent.
    { std::error_code Mec; std::filesystem::create_directories(ContainerParams.RunnerMountPath, Mec); }

    const nlohmann::ordered_json Spec = VfsMount::BuildRunnerLayerSpec(ContainerParams);

    const std::filesystem::path SpecPath = ContainerParams.TempPath / "vidyagodfs.runner.spec.json";
    long long RunnerHelperPid = 0;
    if (!VfsMount::SpawnVidyagodfs(Spec, ContainerParams.RunnerMountPath, SpecPath, &RunnerHelperPid))
    {
        LogErr("VfsMount::MountRunnerBuild", "runner build mount did not appear at " + ContainerParams.RunnerMountPath.string());
        return false;
    }
    if (RunnerHelperPid > 0) ContainerParams.VfsHelperPids.push_back(RunnerHelperPid);   // Windows: terminated on Cleanup
    ContainerParams.CleanupUnmountPaths.push_back(ContainerParams.RunnerMountPath);  // ephemeral, lazy unmount
    LogSucc("VfsMount::MountRunnerBuild", "Mounted runner build at " + ContainerParams.RunnerMountPath.string());
    return true;
}

//Walks DirectoryPath recursively, lowercasing every path and checking for duplicates.
//Collisions mean two files differ only in case — problematic under Wine because its
//filesystem emulation may resolve to the wrong file depending on access order.
//Logs every conflict and returns false if any are found (the launch goes on).
bool VfsMount::CheckCaseConflicts(const std::filesystem::path &DirectoryPath)
{
    std::unordered_set<std::string> FilePathList;
    std::unordered_set<std::string> CaseConflictList;
    bool NoConflict = true;
    //Walking a freshly-mounted FUSE tree can throw filesystem_error (a transient entry, a permission
    //issue) — catch it so the launch worker thread never dies here. skip_permission_denied avoids the
    //most common throw outright.
    try
    {
        for (const auto& FilePath : std::filesystem::recursive_directory_iterator(
                 DirectoryPath, std::filesystem::directory_options::skip_permission_denied))
        {
            std::string FilePathLowercase = FilePath.path().string();
            std::transform(FilePathLowercase.begin(), FilePathLowercase.end(),FilePathLowercase.begin(),[](unsigned char c){ return std::tolower(c); });

            if (FilePathList.find(FilePathLowercase) != FilePathList.end())
            {
                NoConflict = false;
                CaseConflictList.insert(FilePathLowercase);
            }
            else
            {
                FilePathList.insert(FilePathLowercase);
            }
        }
    }
    catch (const std::exception &e)
    {
        LogWarn("VfsMount::CheckCaseConflicts", std::string("Stopped scanning early: ") + e.what());
    }

    if(!NoConflict)
    {
        std::string List;
        size_t Shown = 0;
        for (const std::string &P : CaseConflictList) { if (++Shown > 20) break; List += "\n  " + P; }
        if (CaseConflictList.size() > 20) List += "\n  … and " + std::to_string(CaseConflictList.size() - 20) + " more";
        LogWarn("VfsMount::CheckCaseConflicts", "files differing only in case are in the runtime: a Windows game is "
                "case-insensitive, so Wine may open the wrong one; the game still launches. Lowercased:" + List);
        return false;
    }
    return true;
}


int VfsMount::SweepDeadSessions(const std::filesystem::path &Root)
{
    int Cleared = 0;
#ifndef _WIN32
    std::error_code Ec;
    if (!std::filesystem::is_directory(Root, Ec)) return 0;
    std::vector<std::filesystem::path> Packages;
    for (const auto &P : std::filesystem::directory_iterator(Root, Ec))
        if (P.is_directory(Ec) && !P.is_symlink(Ec)) Packages.push_back(P.path());
    for (const std::filesystem::path &Pkg : Packages)
    {
        std::set<std::filesystem::path> Sessions;
        for (const auto &S : std::filesystem::directory_iterator(Pkg, Ec))
        {
            if (S.is_symlink(Ec)) continue;
            if (S.is_directory(Ec)) Sessions.insert(S.path());
            else if (S.path().extension() == ".lock") Sessions.insert(S.path().parent_path() / S.path().stem());   // a lock whose launch died before its folder
        }
        for (const std::filesystem::path &S : Sessions)
        {
            const bool HadLock = std::filesystem::exists(Sessions::LockPath(S), Ec);
            const bool Existed = std::filesystem::is_directory(S, Ec);
            //Held while clearing, so a launch of this instance starting meanwhile is refused instead of cleared away.
            int Fd = Sessions::ClaimSession(S);
            if (Fd < -1) continue;                                           // a live launch owns it (or no lock can be made)
            if (!HadLock && !Sessions::MountpointsUnder(S).empty())
            {
                LogWarn("VfsMount::SweepDeadSessions", "Left in place (no owner lock, still mounted — a launch by an older build?): " + S.string());
                Sessions::ReleaseSession(Fd, S);
                continue;
            }
            //What the dead launch's game wrote and nothing stored: gone with the folder, so named here.
            std::vector<std::string> Unsaved;
            size_t Count = 0;
            const std::filesystem::path WL = S / "WRITELAYER";
            if (std::filesystem::is_directory(WL, Ec))
                for (auto It = std::filesystem::recursive_directory_iterator(WL, std::filesystem::directory_options::none, Ec);
                     It != std::filesystem::recursive_directory_iterator(); It.increment(Ec))
                    if (It->is_regular_file(Ec) && ++Count <= 8) Unsaved.push_back(std::filesystem::relative(It->path(), WL, Ec).generic_string());
            if (Count)
            {
                std::string List;
                for (const std::string &U : Unsaved) List += (List.empty() ? "" : ", ") + PersistLayer::Printable(U);
                if (Count > Unsaved.size()) List += ", … (" + std::to_string(Count - Unsaved.size()) + " more)";
                LogWarn("VfsMount::SweepDeadSessions", "A launch that did not end left " + std::to_string(Count) + " file(s) its game wrote and "
                        "nothing stored, cleared with it (" + S.string() + "): " + List);
            }
            (void)CleanStaleRuntime(S);   // a dead session's: what does not clear stays for the next sweep
            const bool Gone = !std::filesystem::exists(S, Ec);
            Sessions::ReleaseSession(Fd, S);
            if (Existed && Gone) ++Cleared;
        }
        std::filesystem::remove(Pkg, Ec);                                     // only when empty
    }
    if (Cleared) LogOut("VfsMount::SweepDeadSessions", "Cleared " + std::to_string(Cleared) + " session(s) left by launches that did not end: " + Root.string());
#else
    (void)Root;
#endif
    return Cleared;
}

bool VfsMount::CleanStaleRuntime(const std::filesystem::path &TempPath)
{
    if (TempPath.empty()) return true;

    std::vector<std::string> StaleMounts = Sessions::MountpointsUnder(TempPath);
    const bool Exists = std::filesystem::exists(TempPath);
    if (StaleMounts.empty() && !Exists) return true; //nothing left over — clean slate

    if (!StaleMounts.empty())
        LogWarn("VfsMount::CleanStaleRuntime",
                "Found " + std::to_string(StaleMounts.size()) + " stale mount(s) under " +
                TempPath.string() + " from a previous run; clearing before mount.");

    //Lazy-detach every stale mount (deepest-first). Lazy avoids the "target is busy" errors a
    //non-lazy unmount spews while a lingering wineserver still holds handles; the actual teardown
    //then finishes in the background, so we VERIFY it has fully cleared below before touching disk.
    for (const std::string &Mount : StaleMounts)
        VfsMount::UnmountLazy(Mount);

    //Save-safety gate (mirrors Cleanup): poll until nothing under TempPath is mounted, so remove_all
    //can never traverse a still-live PERSIST bind into PackagePath/USERDATA. Wait, don't assume.
    bool Clear = StaleMounts.empty();
    for (int Attempt = 0; !Clear && Attempt < 30; ++Attempt) //~6s max for lazy unmounts to settle
    {
        QThread::msleep(200);
        Clear = Sessions::MountpointsUnder(TempPath).empty();
    }
    if (!Clear)
    {
        LogErr("VfsMount::CleanStaleRuntime",
               "Stale mounts under TEMP did not clear in time; leaving it in place to protect USERDATA.");
        return false;
    }

    if (Exists)
    {
#ifdef _WIN32
        //Never through a link the game left in its writable layer (MinGW's remove_all follows junctions).
        if (std::vector<std::string> Left; !Platform::RemoveTree(TempPath, Left))
            LogWarn("VfsMount::CleanStaleRuntime", "Could not remove stale TEMP: " + Left.front());
#else
        std::error_code Ec;
        std::filesystem::remove_all(TempPath, Ec);
        if (Ec) LogWarn("VfsMount::CleanStaleRuntime", "Could not remove stale TEMP: " + Ec.message());
#endif
        else if (!StaleMounts.empty() || Exists)
            LogSucc("VfsMount::CleanStaleRuntime", "Stale runtime cleared.");
    }
    return true;
}
bool VfsMount::UnmountDurable(const std::string &Mount, int Retries)
{
#ifdef _WIN32
    (void)Mount; (void)Retries; return true;
#else
    for (int Attempt = 0; Attempt < Retries; ++Attempt)
    {
        if (Attempt > 0) QThread::msleep(200);   // give a lingering wineserver time to release
        if (RunCommand("fusermount3", {"-u", Mount}, SystemToolEnv()) == 0) return true;
    }
    //Lazy-detach so it eventually clears; the caller must treat the wipe as unsafe for this run.
    RunCommand("fusermount3", {"-uz", Mount}, SystemToolEnv());
    return false;
#endif
}

void VfsMount::UnmountLazy(const std::string &Mount)
{
#ifndef _WIN32
    RunCommand("fusermount3", {"-uz", Mount}, SystemToolEnv());
#else
    //A junction whose volume is gone (its machine died with the mount up) is only a name: removing the folder removes
    //the junction, never what it named. A live one (its volume answers) belongs to its helper, which unmounts it.
    const std::wstring W = std::filesystem::path(Mount).wstring();
    if (!Sessions::IsWinFspJunction(W) || !Sessions::JunctionDead(W)) return;
    if (!::RemoveDirectoryW(W.c_str()))
        LogWarn("VfsMount::UnmountLazy", "could not remove the dead mount junction " + Mount + " (error "
                + std::to_string(::GetLastError()) + ")");
#endif
}
