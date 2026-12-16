// A package's content: what is installed, what a closure fetches (its own, its runners'), hydrating and
// dehydrating it.
#include "packagecatalog.h"
#include "sessions.h"
#include "nodestore.h"
#include "contentfile.h"
#include "storagelisting.h"   // gen 10: a package's storage as shared
#include "validate.h"         // gen 10: Completeness — what a downloaded package's storage makes
#include "builtinrunners.h"
#include "fold.h"   // Fold — a row's grafts are what its resolution offers
#include "packagecatalog_p.h"
#include "apppaths.h"
#include "instancestore.h"
#include "manifestmodel.h"
#include "nodegraph.h"        // gigagraph catalog: GatherWorkingTree / FreezeToIndex
#include "parallel.h"
#include <tuple>
#include "platform/platform.h"   // SelfExe — the program an index cache was built by
#include <optional>
#include <mutex>
#include "commonutils.h"
#include "jsonoperations.h"
#include "ipfswrapper.h"
#include "downloadqueue.h"      // EnqueueBatch/WaitBatch — closure completion rides the ONE rolling queue
#include "runnerwrapper.h"
#include "varsubst.h"           // %KEY% substitution — resolve CustomVar-templated content-layer PATHs for hydration
#include "launchresolver.h"     // ResolveChainIds — pool a game's resolved runner chain into its hydrate (full-closure)
#include "launchparams.h"       // ContainerParams (minimal, for the chain resolve)

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QThread>
#include <unordered_map>
#include <QStringList>
#include <cstdint>
#include <map>
#include <mutex>
#include <condition_variable>
#include <set>
#include <deque>
#include <functional>
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <chrono>
#include <cctype>
#include <vector>

using namespace ManifestModel;   // LayerLocator / IsVfsLayer / …

namespace PackageCatalog {
using namespace Shelf;       // the library walks rows and grafts as the plan sees them
using namespace Installed;

bool CollectRunnerNodeTargets(const NodeIndex &Idx, const std::string &RunnerNodeId,
                              std::vector<IpfsWrapper::FetchTarget> &Out, std::string *Error)
{
    const Node *R = Idx.Find(RunnerNodeId);
    if (!R || !R->IsRunner()) { if (Error) *Error = "not a runner node: " + RunnerNodeId; return false; }
    std::error_code Ec;
    for (const Node *C : Installed::RunnerBuildNodes(Idx, RunnerNodeId))
        for (const auto &L : C->ContentLayers)
        {
            if (!ManifestModel::IsRunnerBuildLayer(L)) continue;                   // NOT IsVfsLayer — see RunnerBuildPresent
            std::filesystem::path Local; std::string Cid;
            ManifestModel::LayerLocator(L, C->BundleDir, Local, Cid);             // against the layer's OWN node bundle
            if (Cid.empty() || Local == C->BundleDir || std::filesystem::exists(Local, Ec)) continue;  // present / no source
            Out.push_back({Cid, Local.string(), false});
        }
    return true;
}

namespace {
//Per package folder of the index: the node ScanBundleIdentity would name it by (a presentable launchable first, then
//any node with a UID, then the first) and its shelf rows — the same rule, read from the index instead of the disk.
struct BundleNodes { const Node *Rep = nullptr; bool RepLaunchable = false; std::vector<const Node *> Variants; };
std::map<std::filesystem::path, BundleNodes> NodesByBundle(const NodeIndex &Idx)
{
    std::map<std::filesystem::path, BundleNodes> Out;
    for (const auto &[K, N] : Idx.Nodes)
    {
        if (N.BundleDir.empty() || N.Received) continue;
        BundleNodes &B = Out[std::filesystem::path(N.BundleDir).lexically_normal()];
        if (N.IsVariant()) B.Variants.push_back(&N);
        const bool Launchable = N.IsVariant() && !N.IsGraft;
        if (Launchable && (!B.RepLaunchable || (N.Presentable() && !B.Rep->Presentable()))) { B.Rep = &N; B.RepLaunchable = true; }
        else if (!B.RepLaunchable && (!B.Rep || (B.Rep->Uid.empty() && !N.Uid.empty()))) B.Rep = &N;
    }
    return Out;
}
std::string IdentityUid(const Node &N) { return N.Uid.empty() ? N.NodeId : N.Uid; }
} // namespace

std::vector<InstalledPackage> InstalledPackages(const nlohmann::ordered_json &GlobalConfigJSON, const NodeIndex &Idx, bool Sizes)
{
    std::vector<InstalledPackage> Out;
    const auto Hyd = HydrationMap(Idx);
    const std::filesystem::path Root = LibraryRootDir(GlobalConfigJSON);
    for (const auto &[Dir, B] : NodesByBundle(Idx))   // a peer's CATALOG stubs are not in it (Node::Received)
    {
        if (!B.RepLaunchable) continue;
        bool Installed = false;
        for (const Node *V : B.Variants)
        {
            const auto It = Hyd.find(V->Key());
            Installed = Installed || (!V->IsGraft && It != Hyd.end() && It->second.OnDisk && It->second.Hydrated);
        }
        if (!Installed) continue;
        InstalledPackage P;
        P.Dir = Dir;
        P.Uid = IdentityUid(*B.Rep);
        P.Title = B.Rep->Meta.is_object() ? B.Rep->Meta.value("TITLE", B.Rep->NodeId) : B.Rep->NodeId;
        P.Local = Root.empty() || !PathUnder(Root, Dir);
        if (GlobalConfigJSON.contains("LIBRARY") && GlobalConfigJSON["LIBRARY"].is_array())
            for (const auto &E : GlobalConfigJSON["LIBRARY"])
                if (E.is_object() && std::filesystem::path(E.value("PATH", std::string())).lexically_normal() == Dir) { P.HasEntry = true; break; }
        P.Library = P.Local ? std::string() : LibraryOf(Dir, Root);
        for (const Node *V : B.Variants) if (!V->IsGraft) P.Variants.push_back(V->Variant);
        std::sort(P.Variants.begin(), P.Variants.end());
        P.Variants.erase(std::unique(P.Variants.begin(), P.Variants.end()), P.Variants.end());
        Out.push_back(std::move(P));
    }
    if (Sizes)
        Parallel::For(Out.size(), [&](std::size_t I) {
            std::error_code Ec;
            for (auto It = std::filesystem::recursive_directory_iterator(Out[I].Dir, std::filesystem::directory_options::skip_permission_denied, Ec);
                 !Ec && It != std::filesystem::recursive_directory_iterator(); It.increment(Ec))
                if (std::error_code E2; It->is_regular_file(E2)) Out[I].Bytes += It->file_size(E2);
        });
    std::sort(Out.begin(), Out.end(), [](const InstalledPackage &A, const InstalledPackage &B) {
        return std::tie(A.Local, A.Library, A.Title, A.Dir) < std::tie(B.Local, B.Library, B.Title, B.Dir);
    });
    return Out;
}

std::vector<std::filesystem::path> PackageDirsWithUid(const NodeIndex &Idx, const std::string &Uid)
{
    std::vector<std::filesystem::path> Out;
    for (const auto &[Dir, B] : NodesByBundle(Idx))
    {
        const std::string F = Dir.filename().string();   // "[7804] Age of Mythology": the UID it was made under
        const bool Folder = F.size() > Uid.size() + 1 && F[0] == '[' && F.compare(1, Uid.size(), Uid) == 0 && F[Uid.size() + 1] == ']';
        if ((B.Rep && IdentityUid(*B.Rep) == Uid) || Folder) Out.push_back(Dir);
    }
    return Out;
}

namespace { std::atomic<int> g_GuiJudges{0}; }
int DebugJudgesOnGuiThread() { return g_GuiJudges.load(); }

UninstallVerdict JudgeUninstall(const nlohmann::ordered_json &Config, const NodeIndex &Idx, const std::filesystem::path &Dir)
{
    namespace fs = std::filesystem;
    if (QCoreApplication *App = QCoreApplication::instance(); App && QThread::currentThread() == App->thread()) ++g_GuiJudges;
    UninstallVerdict V;
    std::error_code Ec;
    if (!fs::is_directory(Dir, Ec)) return V;
    const fs::path Want = fs::weakly_canonical(Dir, Ec);
    //Canonical paths, each folder worked out once: a library's layers are thousands of files in far fewer folders, and
    //this runs on the GUI thread when the user asks. A file is where its folder is (a link to elsewhere lies here).
    std::unordered_map<std::string, fs::path> Canon;
    const auto CanonDir = [&](const fs::path &P) -> const fs::path & {
        auto It = Canon.find(P.string());
        if (It == Canon.end()) { std::error_code E2; It = Canon.emplace(P.string(), fs::weakly_canonical(P, E2)).first; }
        return It->second;
    };
    const auto InHere = [&](const fs::path &File) { return PathUnder(Want, CanonDir(File.parent_path()) / File.filename()); };
    const fs::path Root = LibraryRootDir(Config);
    if (Root.empty() || !PathUnder(fs::weakly_canonical(Root, Ec), Want))
    {
        if (Config.contains("LIBRARY") && Config["LIBRARY"].is_array())
            for (const auto &E : Config["LIBRARY"])
                if (E.is_object() && fs::weakly_canonical(E.value("PATH", std::string()), Ec) == Want) { V.K = UninstallVerdict::Kind::Forget; break; }
        return V;
    }
    //A package folder of the index only: a library's folder, or any other above or beside the packages, is none.
    const auto Bundles = NodesByBundle(Idx);
    if (std::none_of(Bundles.begin(), Bundles.end(), [&](const auto &B) { return CanonDir(B.first) == Want; }))
        return V;
    //Another package whose closure reaches into this folder loses it too: a node homed here (content or none — a
    //library's runner, a tile), content lying here, the base a graft row runs on. Every variant, grafts included.
    for (const auto &[Other, B] : Bundles)
    {
        if (CanonDir(Other) == Want) continue;
        bool Uses = false;
        for (const Node *L : B.Variants)
        {
            if (Uses) break;
            for (const std::string &K : ManifestModel::Closure(Idx, L->Key()))
                if (const Node *N = Idx.Find(K); N && !N->BundleDir.empty() && !N->Received
                    && CanonDir(fs::path(N->BundleDir).lexically_normal()) == Want) { Uses = true; break; }
            if (!Uses)
                ForEachContentLayer(Idx, L->Key(), {}, [&](const nlohmann::ordered_json&, const fs::path &Local, const std::string&) {
                    Uses = Uses || InHere(Local);
                }, false, true);
        }
        if (Uses) V.NeededBy.push_back(B.Rep->Meta.is_object() ? B.Rep->Meta.value("TITLE", B.Rep->NodeId) : B.Rep->NodeId);
    }
    if (Config.contains("ShareSheet"))
        for (const SheetEntry &E : SheetEntries(Config["ShareSheet"]))
            if (CanonDir(Root / E.Lib / E.Pkg) == Want) { V.Shared = true; break; }
    if (const std::string Cid = SourceOfPackage(Config, Dir); !Cid.empty())
    {
        V.K = UninstallVerdict::Kind::Download;
        V.From = "the source " + Cid;
        for (const auto &S : Config["Settings"]["PackageSources"])
            if (PackageSourceCID(S) == Cid && S.is_object() && !S.value("NAME", std::string()).empty())
                V.From = "the source '" + S.value("NAME", std::string()) + "'";
        return V;
    }
    V.ListedBy = PeerListingPackage(Config, Dir);   // said, never taken for a copy
    V.K = UninstallVerdict::Kind::OnlyCopy;
    return V;
}

std::string Uninstall(const nlohmann::ordered_json &Config, const NodeIndex &Idx, const std::filesystem::path &Dir,
                      bool DeleteOnlyCopy, const std::string &PinFolder, bool *Changed)
{
    namespace fs = std::filesystem;
    using K = UninstallVerdict::Kind;
    if (Changed) *Changed = false;
    const UninstallVerdict V = JudgeUninstall(Config, Idx, Dir);
    if (V.K == K::OnlyCopy)
    {
        if (!DeleteOnlyCopy)
            return "this is the only copy: nothing could download it again (no source of yours has it, and a peer listing it "
                   "may not hold its files) — deleting it moves its folder to the trash";
        if (!V.NeededBy.empty())
        {
            std::string Names;
            for (const std::string &N : V.NeededBy) Names += (Names.empty() ? "" : ", ") + N;
            return "its content is also " + Names + "'s, and nothing could download it again: uninstall "
                   + (V.NeededBy.size() == 1 ? "that" : "those") + " first";
        }
        std::string Err;
        if (!TrashPackage(Idx, Dir, &Err, PinFolder)) return Err;
        if (Changed) *Changed = true;
        return {};
    }
    //Download (or a folder no longer a package): its content dehydrated, its nodes and cover kept, back in the Catalog.
    std::error_code Ec;
    const fs::path Own = fs::weakly_canonical(Dir, Ec);
    std::map<std::string, fs::path> Canon;
    std::vector<std::string> Variants;
    for (const auto &[Key, N] : Idx.Nodes)
    {
        if (!N.IsVariant() || N.BundleDir.empty()) continue;
        auto It = Canon.find(N.BundleDir);
        if (It == Canon.end()) It = Canon.emplace(N.BundleDir, fs::weakly_canonical(N.BundleDir, Ec)).first;
        if (It->second == Own) Variants.push_back(Key);
    }
    if (Variants.empty()) return "nothing of it is installed here";
    for (const std::string &Key : Variants) DehydrateNode(Idx, Key);
    if (Changed) *Changed = true;
    return {};
}

std::string UninstallBlocked(const std::filesystem::path &Dir)
{
    if (Sessions::RuntimesLive() > 0 || !Sessions::LiveMountpointsUnder(Sessions::Root()).empty())
        return "a game is running — close it first, then uninstall";
    if (IpfsWrapper::LandingUnder(Dir.string())) return "a download into it is in progress — let it finish first";
    return {};
}

int DehydrateNode(const NodeIndex &Idx, const std::string &LaunchNodeId)
{
    // Inverse of Download: delete the node closure's local content-layer files (keeping the manifests + cover, so
    // the package returns to the Catalog as re-downloadable) and unpin + drop the references for their CIDs (so the
    // node stops "seeding" content that's no longer on disk). Cover art (META.COVER) is left in place — it's tiny,
    // git-tracked, and needed to render the catalog tile.
    //Only the game's OWN content goes: a file in another package's folder (a library its closure contains — DirectPlay, a
    //runner) is other games' too, and a file with no CID has no source to download again from. Both stay.
    int Removed = 0;
    std::set<std::string> Cids;
    const Node *Launch = Idx.Find(LaunchNodeId);
    if (!Launch || Launch->BundleDir.empty()) return 0;
    std::error_code EcB;
    const std::filesystem::path Own = std::filesystem::weakly_canonical(Launch->BundleDir, EcB);
    ForEachContentLayer(Idx, LaunchNodeId, {}, [&](const nlohmann::ordered_json&, const std::filesystem::path &Local, const std::string &Cid){
        std::error_code Ec;
        const auto Rel = std::filesystem::weakly_canonical(Local, Ec).lexically_relative(Own);
        if (Cid.empty() || Rel.empty() || *Rel.begin() == "..") return;
        Cids.insert(Cid);                                    // unpinned whether or not its file is still there
        if (std::filesystem::is_regular_file(Local, Ec) && std::filesystem::remove(Local, Ec)) ++Removed;
    }, false, false);
    //Gen 10: the storage a peer listed for it (a package downloaded from one): what a download fetched, and fetches again
    //(the listing stays). A package of one's own has no such listing: its files are its masters and stay.
    nlohmann::ordered_json Listing;
    if (StorageListing::Read(Own, Listing, nullptr, nullptr, StorageListing::ReceivedName))
        for (const StorageListing::Entry &E : StorageListing::Entries(Own, Listing))
        {
            std::error_code Ec;
            if (!NodeGraph::PathWithin(Own, E.File)) continue;
            Cids.insert(E.Cid);
            if (std::filesystem::is_regular_file(E.File, Ec) && std::filesystem::remove(E.File, Ec)) ++Removed;
        }
    for (const std::string &C : Cids) IpfsWrapper::Unpin(C);
    IpfsWrapper::DropRefs({ Cids.begin(), Cids.end() });   // together: a drop each was its own commit and compaction
    return Removed;
}

namespace {
//Gen 10: the storage the listings of a launchable's package folders name (its content closure, the grafts ticked).
std::vector<StorageListing::Entry> ListedStorage(const NodeIndex &Idx, const std::string &LaunchNodeId, const GraftChoice &Grafts)
{
    std::vector<StorageListing::Entry> Out;
    std::set<std::filesystem::path> Dirs;
    for (const std::string &Id : ContentClosure(Idx, LaunchNodeId, Grafts, /*WithGrafts=*/true))
        if (const Node *N = Idx.Find(Id); N && !N->BundleDir.empty() && Dirs.insert(N->BundleDir).second)
        {
            nlohmann::ordered_json L;
            if (StorageListing::Read(N->BundleDir, L, nullptr, nullptr, StorageListing::ReceivedName))
                for (StorageListing::Entry &E : StorageListing::Entries(N->BundleDir, L)) Out.push_back(std::move(E));
        }
    return Out;
}
}

std::vector<std::string> NodeContentCids(const NodeIndex &Idx, const std::string &LaunchNodeId, const GraftChoice &Grafts)
{
    std::vector<std::string> Cids;
    std::set<std::string> Seen;
    ForEachContentLayer(Idx, LaunchNodeId, Grafts, [&](const nlohmann::ordered_json&, const std::filesystem::path&, const std::string &Cid){
        if (!Cid.empty() && Seen.insert(Cid).second) Cids.push_back(Cid);
    });
    for (const StorageListing::Entry &E : ListedStorage(Idx, LaunchNodeId, Grafts))
        if (Seen.insert(E.Cid).second) Cids.push_back(E.Cid);
    return Cids;
}

std::map<std::string, long long> NodeContentSizes(const NodeIndex &Idx, const std::string &LaunchNodeId,
                                                  const GraftChoice &Grafts)
{
    // The stamped SOURCE.SIZE per content CID — the sizes-in-JSON keystone: a download size must derive INSTANTLY
    // and OFFLINE from the graph, never from a ~35s network probe per CID (which left the pre-download dialog
    // "estimating…" for minutes). Only stamped (>0) entries are returned; the caller probes the rare unstamped rest.
    std::map<std::string, long long> Out;
    ForEachContentLayer(Idx, LaunchNodeId, Grafts, [&](const nlohmann::ordered_json &L, const std::filesystem::path&, const std::string &Cid){
        if (Cid.empty() || !L.contains("SOURCE") || !L["SOURCE"].is_object()) return;
        const long long Sz = L["SOURCE"].value("SIZE", (long long)0);
        if (Sz > 0) Out[Cid] = Sz;
    });
    for (const StorageListing::Entry &E : ListedStorage(Idx, LaunchNodeId, Grafts)) if (E.Size > 0) Out[E.Cid] = E.Size;
    return Out;
}

bool CollectContentTargets(const NodeIndex &Idx, const std::string &LaunchNodeId, const GraftChoice &Grafts,
                           std::vector<IpfsWrapper::FetchTarget> &Out, std::string *Error)
{
    auto Fail = [&](const std::string &M) -> bool { if (Error) *Error = M; LogErr("PackageCatalog::CollectContentTargets", M); return false; };
    const Node *Launch = Idx.Find(LaunchNodeId);
    if (!Launch) return Fail("launch node not found: " + LaunchNodeId);

    // Required content layers: fetch any that aren't already on disk; a missing layer with no IPFS source is fatal
    // for the game's OWN closure — a graft's (a ticked mod's) is reported and skipped, so one broken mod never
    // bricks the base game's download.
    bool MissingSource = false; std::string MissingErr;
    std::set<std::string> OwnLayers;
    ForEachContentLayer(Idx, LaunchNodeId, Grafts, [&](const nlohmann::ordered_json &, const std::filesystem::path &Local, const std::string &){
        OwnLayers.insert(Local.string()); });
    ForEachContentLayer(Idx, LaunchNodeId, Grafts, [&](const nlohmann::ordered_json &L, const std::filesystem::path &Local, const std::string &Cid){
        if (MissingSource) return;
        std::error_code Ec;
        if (std::filesystem::exists(Local, Ec)) return;                          // already present
        if (Cid.empty())
        {
            if (!OwnLayers.count(Local.string()))
            { LogWarn("PackageCatalog::CollectContentTargets", "graft layer has no local file and no IPFS source, skipped: " + Local.string()); return; }
            MissingSource = true; MissingErr = "missing local content with no IPFS source: " + Local.string(); return;
        }
        // Push the stamped SOURCE.SIZE to the node so a gateway-fallback fetch of this layer reports a real % (and a
        // pre-fetch total). Done HERE — at fetch-build, on the shared path for the GUI download, --fetch AND
        // --download-all — so it works headless with no GUI model, and before getRoot's gateway phase runs.
        if (L.contains("SOURCE") && L["SOURCE"].is_object())
        { const long long Sz = L["SOURCE"].value("SIZE", (long long)0); if (Sz > 0) IpfsWrapper::SetExpectedSize(Cid, Sz); }
        Out.push_back({Cid, Local.string(), false});
    }, /*WithGrafts=*/true);
    if (MissingSource) return Fail(MissingErr);

    // Cover: fetch if remote; if already on disk but un-seeded/orphaned, seed it by reference so a downloader serves
    // it too. Best-effort (a cover never fails a hydrate).
    if (Launch->Meta.is_object() && Launch->Meta.contains("COVER") && Launch->Meta["COVER"].is_object())
    {
        std::filesystem::path Local; std::string Cid;
        LayerLocator(Launch->Meta["COVER"], Launch->BundleDir, Local, Cid);
        std::error_code Ec;
        if (!Cid.empty() && Local != Launch->BundleDir)
        {
            if (!std::filesystem::exists(Local, Ec))
            {
                const auto &Cv = Launch->Meta["COVER"];                      // register the cover's stamped SIZE too
                if (Cv.contains("SOURCE") && Cv["SOURCE"].is_object())
                { const long long Sz = Cv["SOURCE"].value("SIZE", (long long)0); if (Sz > 0) IpfsWrapper::SetExpectedSize(Cid, Sz); }
                Out.push_back({Cid, Local.string(), true});                 // not local → fetch over IPFS (FetchToPath seeds it)
            }
            else if (!IpfsWrapper::HasLocal(Cid) || IpfsWrapper::CidMissing(Cid))
            {
                if (IpfsWrapper::CidMissing(Cid)) IpfsWrapper::DropRef(Cid);   // re-point a stale reference
                std::string E;
                if (IpfsWrapper::AddNoCopy(Local.string(), &E).empty())
                    LogWarn("PackageCatalog::CollectContentTargets", "could not seed local cover " + Local.string() + " (" + E + ")");
            }
        }
    }
    return true;
}

std::set<std::filesystem::path> PackagesToAdopt(const NodeIndex &Idx, const std::vector<std::string> &LaunchIds,
                                                const std::vector<std::string> &RunnerIds,
                                                const nlohmann::ordered_json &GlobalConfigJSON)
{
    std::set<std::filesystem::path> Out;
    auto Take = [&](const std::string &Root) {
        for (const std::string &Id : ManifestModel::Closure(Idx, Root))
            if (const Node *N = Idx.Find(Id); N && N->Received && !N->BundleDir.empty()) Out.insert(N->BundleDir);
    };
    for (const std::string &Lid : LaunchIds)
    {
        Take(Lid);
        for (const std::string &Rid : RunnerChainIds(Idx, Lid, GlobalConfigJSON)) Take(Rid);
    }
    for (const std::string &Rid : RunnerIds) Take(Rid);
    return Out;
}

std::vector<std::string> RunnerChainIds(const NodeIndex &Idx, const std::string &LaunchNodeId,
                                        const nlohmann::ordered_json &GlobalConfigJSON, bool EveryEntry)
{
    const Node *Launch = Idx.Find(LaunchNodeId);
    if (!Launch) return {};
    if (Launch->IsGraft)
    {   // a graft runs on what it applies onto: that version's runtime
        const std::string Base = DefaultGraftBase(Idx, Launch->Key());
        return Base.empty() || Base == LaunchNodeId ? std::vector<std::string>{} : RunnerChainIds(Idx, Base, GlobalConfigJSON, EveryEntry);
    }
    ContainerParams Cp(Launch->BundleDir);
    Cp.NodeIdx = &Idx; Cp.LaunchNodeId = LaunchNodeId; Cp.PackageUID = Launch->Uid;   // for the per-package runner pin lookup
    //With EveryEntry, every ENTRYPOINT's chain: the entries may run on different platforms (a native and a win32
    //build), and a downloaded game must be playable through whichever the user picks.
    std::vector<std::string> Ids;
    std::set<std::string> Seen;
    std::vector<std::string> Labels = EveryEntry ? Launch->EntrypointLabels() : std::vector<std::string>();
    if (Labels.empty()) Labels.push_back(std::string());   // "": the default entry
    for (const std::string &Label : Labels)
    {
        Cp.Entrypoint = Label;
        for (const std::string &RunnerId : LaunchResolver::ResolveChainIds(Idx, *Launch, Cp, GlobalConfigJSON))
            if (RunnerId != LaunchResolver::kNativeTerminalId && Seen.insert(RunnerId).second) Ids.push_back(RunnerId);
    }
    return Ids;
}

void CollectRunnerChainTargets(const NodeIndex &Idx, const std::string &LaunchNodeId,
                               const nlohmann::ordered_json &GlobalConfigJSON, std::vector<IpfsWrapper::FetchTarget> &Out)
{
    // A downloaded game is only PLAYABLE once its runtime is present too — so a download pools the resolved runner
    // CHAIN's build content (e.g. a Minecraft version's java_<major> JRE, or a wine game's Proton build) into the same
    // fetch batch. The game's own closure is CollectContentTargets'; only the runners, which that walk skips, are added
    // here. A native / build-less runner contributes nothing; one whose build cannot be collected is on the record.
    for (const std::string &RunnerId : RunnerChainIds(Idx, LaunchNodeId, GlobalConfigJSON, /*EveryEntry=*/true))
    {
        std::string E;
        if (!CollectRunnerNodeTargets(Idx, RunnerId, Out, &E))
            LogWarn("PackageCatalog::CollectRunnerChainTargets", "runner '" + RunnerId + "': " + E);
    }
}

std::set<std::filesystem::path> DownloadFolders(const NodeIndex &Idx, const std::vector<std::string> &LaunchIds,
                                                const std::vector<std::string> &RunnerIds, const GraftChoice &Grafts,
                                                const nlohmann::ordered_json &GlobalConfigJSON)
{
    std::set<std::filesystem::path> Out;
    const auto Take = [&](const std::vector<std::string> &Ids) {
        for (const std::string &Id : Ids)
            if (const Node *N = Idx.Find(Id); N && !N->BundleDir.empty()) Out.insert(std::filesystem::path(N->BundleDir).lexically_normal());
    };
    for (const std::string &Lid : LaunchIds)
    {
        Take(ContentClosure(Idx, Lid, Grafts, /*WithGrafts=*/true));
        for (const std::string &Rid : RunnerChainIds(Idx, Lid, GlobalConfigJSON, /*EveryEntry=*/true)) Take(ManifestModel::Closure(Idx, Rid));
    }
    for (const std::string &Rid : RunnerIds) Take(ManifestModel::Closure(Idx, Rid));
    return Out;
}

void CollectStorageTargets(const std::set<std::filesystem::path> &Folders, std::vector<IpfsWrapper::FetchTarget> &Out,
                           std::set<std::filesystem::path> *Fetching, std::vector<std::string> *Conflicts)
{
    //Only what a peer listed for a package of theirs (its received listing): a package of one's own is never fetched into.
    for (const std::filesystem::path &Dir : Folders)
        for (const StorageListing::Entry &E : StorageListing::Missing(Dir, StorageListing::ReceivedName))
        {
            //Its folders are the package's own (a link inside it leading elsewhere is never fetched into).
            if (!NodeGraph::PathWithin(Dir, E.File))
            { LogWarn("PackageCatalog::CollectStorageTargets", E.File.string() + " lies outside its package — not fetched"); continue; }
            //Another file there at another size is never replaced: whatever it is, it is not ours to delete.
            if (std::error_code Ec; std::filesystem::exists(E.File, Ec) || std::filesystem::is_symlink(E.File, Ec))
            {
                const std::string Why = Dir.filename().string() + "/" + E.Path + " is there at another size than its peer listed: "
                                        "move it away to download it again";
                LogWarn("PackageCatalog::CollectStorageTargets", Why);
                if (Conflicts) Conflicts->push_back(Why);
                continue;
            }
            IpfsWrapper::FetchTarget T{ E.Cid, E.File.string(), /*Optional=*/false, /*Dir=*/false, /*Verify=*/false };
            T.MaxBytes = std::max<long long>(E.Size, 1);
            IpfsWrapper::SetExpectedSize(E.Cid, E.Size);
            Out.push_back(std::move(T));
            if (Fetching) Fetching->insert(Dir);
        }
}

namespace {
//A storage file is never a node: a peer's .json that reads as one would join the package's nodes unchecked (a node file
//lands only through the node checks; the index skips what a received listing names, and this takes it away). Each one
//found goes, named in Bad.
void RemoveNodeShapedStorage(const std::filesystem::path &Dir, const nlohmann::ordered_json &L, std::vector<std::string> &Bad)
{
    for (const StorageListing::Entry &E : StorageListing::Entries(Dir, L))
    {
        std::error_code Ec;
        if (E.File.extension() != ".json" || !std::filesystem::is_regular_file(E.File, Ec)) continue;
        nlohmann::ordered_json J;
        if (!NodeGraph::ReadTreeJsonBounded(E.File, J) || !J.is_object()) continue;
        if (!J.contains("LAYERS") && !J.contains("GEN10")) continue;   // (ReadTreeJsonBounded marks a gen 10 node GEN10)
        IpfsWrapper::DropRef(E.Cid);
        std::filesystem::remove(E.File, Ec);
        Bad.push_back(Dir.filename().string() + "/" + E.Path + " is a node, not storage: removed");
    }
}
}

bool CheckStorage(const std::set<std::filesystem::path> &Folders, const std::filesystem::path &CacheDir, const NodeIndex *Idx,
                  std::string *Error)
{
    //Every piece of a file was checked against its CID as it arrived (the node takes a block only when it hashes to the
    //CID its DAG names, and the DAG is the listed CID's, bounded by the listed size): what is left to see is that every
    //file the listing names landed whole, at its size. Nothing is read again here.
    std::vector<std::string> Bad;
    std::set<std::string> Nodes;   // the folders' gen 10 nodes: what Completeness looks at
    for (const std::filesystem::path &Dir : Folders)
    {
        nlohmann::ordered_json L;
        std::string Why;
        bool Has = false;
        if (!StorageListing::Read(Dir, L, &Why, &Has, StorageListing::ReceivedName)) { if (Has) Bad.push_back(Dir.filename().string() + ": " + Why); continue; }
        for (const StorageListing::Entry &E : StorageListing::Missing(Dir, StorageListing::ReceivedName))
            Bad.push_back(Dir.filename().string() + "/" + E.Path + " did not land (" + std::to_string(E.Size) + " bytes, " + E.Cid + ")");
        RemoveNodeShapedStorage(Dir, L, Bad);
        if (Idx)
            for (const auto &[K, N] : Idx->Nodes)
                if (!N.Received && N.Json->contains("GEN10") && std::filesystem::path(N.BundleDir).lexically_normal() == Dir) Nodes.insert(K);
    }
    //What the package's nodes list that its storage (and what it takes from) does not make: the seeder's package has the
    //same gaps, so they are told, not refused.
    if (Idx && !Nodes.empty() && Bad.empty())
    {
        std::vector<std::string> Gaps;
        Validate::Completeness(*Idx, CacheDir, Gaps, &Nodes);
        for (const std::string &G : Gaps) LogWarn("PackageCatalog::CheckStorage", G);
    }
    if (Bad.empty()) return true;
    if (Error)
    {
        *Error = std::to_string(Bad.size()) + " storage file(s) did not land as their peer listed them: ";
        for (size_t I = 0; I < Bad.size() && I < 5; ++I) *Error += (I ? "; " : "") + Bad[I];
        if (Bad.size() > 5) *Error += " and " + std::to_string(Bad.size() - 5) + " more";
    }
    for (const std::string &B : Bad) LogErr("PackageCatalog::CheckStorage", B);
    return false;
}

bool Download(std::shared_ptr<const NodeIndex> Idx, const std::vector<std::string> &LaunchIds,
              const std::vector<std::string> &RunnerIds, const GraftChoice &Grafts,
              nlohmann::ordered_json Config, std::string *Error)
{
    const IpfsWrapper::ForegroundHold Hold;   // closures, installs, content: one download, no gap for walks
    std::string Err;
    const auto Fail = [&](std::string Why) { if (Error) *Error = std::move(Why); return false; };
    // Everything a download needs is in packages that have landed: a node a package contains comes with its own
    // package (a node has one home), never fetched into this one. A gap means that package is not here yet.
    {
        std::vector<std::string> All = LaunchIds;
        All.insert(All.end(), RunnerIds.begin(), RunnerIds.end());
        for (const std::string &Lid : LaunchIds)
            for (const std::string &Rid : RunnerChainIds(*Idx, Lid, Config)) All.push_back(Rid);
        for (const std::string &Id : All)
            if (const auto Missing = MissingFromClosure(*Idx, Id); !Missing.empty())
            {
                const std::string Where = SheetPath(Config, Missing.front());   // a peer's sheet names where it lives
                return Fail("'" + Id + "' contains " + std::to_string(Missing.size()) + " node(s) from a package that has "
                            "not arrived (or is not shared with you), e.g. " + (Where.empty() ? Missing.front() : Where));
            }
    }
    // What it fetches, from an index: the selected launchables' content and each one's runner chain build, and the
    // runners asked for. Collected twice: first as a dry run over the received index, so a download that cannot
    // complete (content naming no source) fails BEFORE anything moves; then over the adopted packages' new home.
    // Moved first, a failed download left a package out of CATALOG and not installed: gone from both tabs.
    std::set<std::filesystem::path> Fetching;   // the package folders whose storage this download fetches
    const auto Collect = [&](const NodeIndex &I, std::vector<IpfsWrapper::FetchTarget> &T) {
        for (const std::string &Lid : LaunchIds)
        {
            if (!CollectContentTargets(I, Lid, Grafts, T, &Err)) return false;
            CollectRunnerChainTargets(I, Lid, Config, T);
        }
        for (const std::string &Rid : RunnerIds)
            if (!CollectRunnerNodeTargets(I, Rid, T, &Err)) return false;
        //Gen 10: every package the download reaches, whole — the storage its listing names (a peer's package: what its
        //snapshot says it holds).
        std::vector<std::string> Conflicts;
        CollectStorageTargets(DownloadFolders(I, LaunchIds, RunnerIds, Grafts, Config), T, &Fetching, &Conflicts);
        if (!Conflicts.empty()) { Err = Conflicts.front() + (Conflicts.size() > 1 ? " (and " + std::to_string(Conflicts.size() - 1) + " more)" : ""); return false; }
        return true;
    };
    if (std::vector<IpfsWrapper::FetchTarget> Dry; !Collect(*Idx, Dry)) return Fail(Err);
    Fetching.clear();
    // INSTALL = ADOPT: a received package (its nodes live under CATALOG) moves into LIBRARY/<lib>/<pkg> before a byte
    // of content is fetched, so the content lands in the library and the package is ours from here on — launchable,
    // its grafts offered, re-published with our library. Every package the closures reach: adopt, then re-index once.
    const std::set<std::filesystem::path> Adopt = PackagesToAdopt(*Idx, LaunchIds, RunnerIds, Config);
    if (std::string AErr; !Adopt.empty() && !AdoptReceivedPackages(Config, { Adopt.begin(), Adopt.end() }, nullptr, &AErr)) return Fail(AErr);
    if (!Adopt.empty()) Idx = FreshCatalogIndex(Config);
    // Pool EVERY fetch into ONE concurrent batch, so a game downloads TOGETHER with the runtime it needs (bounded by
    // MaxConcurrentDownloads; dedup handles a runner both resolved and asked for).
    std::vector<IpfsWrapper::FetchTarget> Targets;
    if (!Collect(*Idx, Targets)) return Fail(Err);
    Idx.reset();   // targets collected: the index is not held through the (long) fetch
    if (!IpfsWrapper::FetchTargetsConcurrent(Targets, &Err))
    {
        //What landed before the download failed is looked at too: a node-shaped storage file goes whatever else did not land.
        std::vector<std::string> Planted;
        for (const std::filesystem::path &Dir : Fetching)
            if (nlohmann::ordered_json L; StorageListing::Read(Dir, L, nullptr, nullptr, StorageListing::ReceivedName))
                RemoveNodeShapedStorage(Dir, L, Planted);
        for (const std::string &P : Planted) LogErr("PackageCatalog::Download", P);
        return Fail(Err);
    }
    //Gen 10: every file the listings name landed whole (each piece was checked against its CID as it came), and what the
    //packages' nodes list is made by their storage (told, not refused).
    if (!Fetching.empty())
    {
        const auto Fresh = FreshCatalogIndex(Config);
        if (!CheckStorage(Fetching, AppPaths::DataRoot() / "CACHE" / "cids", Fresh.get(), &Err)) return Fail(Err);
    }
    // Builds are now present locally → the runner is ready: its prefix assembles from the build at launch, so
    // fetching the build IS the install.
    LogSucc("PackageCatalog::Download", "Downloaded " + std::to_string(Targets.size()) + " file(s).");
    return true;
}

} // namespace PackageCatalog
