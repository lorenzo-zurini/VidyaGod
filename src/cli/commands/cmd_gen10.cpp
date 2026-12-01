// `VidyaGod gen10 …` and `VidyaGod cids …` — generation 10 (MetaPackageFormat 25 to 27): a node read and lowered as the
// library index reads it, a package folder's storage by CID (the application's CID cache), and the recipes a launch's
// listings of files by CID read, made and checked against their CIDs.

#include "command.h"
#include "cmdutil.h"
#include "apppaths.h"
#include "bytesource.h"
#include "cid.h"
#include "cidcache.h"
#include "cidstore.h"
#include "node10.h"
#include "nodegraph.h"
#include "pluginsource.h"
#include <fcntl.h>
#include "hostio.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace
{
double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

std::string ReadText(const std::string &P)
{
    std::ifstream F(P, std::ios::binary);
    if (!F) throw Command::BadArgs("cannot read " + P);
    return std::string((std::istreambuf_iterator<char>(F)), std::istreambuf_iterator<char>());
}

//--sides a,b: the files a plugin reads beside its container, in its order
std::vector<std::shared_ptr<ByteSource>> SideFiles(const json &A)
{
    std::vector<std::shared_ptr<ByteSource>> Sides;
    if (!A.contains("sides")) return Sides;
    for (std::string Rest = Command::Str(A, "sides"); !Rest.empty();)
    {
        const size_t C = Rest.find(',');
        const std::string S = Rest.substr(0, C);
        Rest = C == std::string::npos ? std::string() : Rest.substr(C + 1);
        if (S.empty()) continue;
        HostIO::Fd Sd = HostIO::Open(S, O_RDONLY);
        if (Sd < 0) throw Command::BadArgs("cannot read " + S);
        HostIO::Stat Ss; HostIO::Fstat(Sd, Ss);
        Sides.push_back(std::make_shared<FdByteSource>(Sd, Ss.size, true));
    }
    return Sides;
}

int ReadSide(void *C, uint64_t At, void *B, size_t N) { return static_cast<ByteSource *>(C)->preadAll(B, N, At) ? VG_OK : VG_ERR; }
}

VG_COMMANDS
{
    using Command::Type;
    using Command::Needs;
    using Command::Pos;
    using Command::Opt;
    using Command::Flag;
    using Command::AsPath;
    Command::RegisterGroup("gen10", "generation 10 nodes: one ordered state tree, keyed by the CID of its bytes (MetaPackageFormat 25)");
    Command::RegisterGroup("cids", "files by CID: what a package folder's storage produces, and the recipes a launch reads (MetaPackageFormat 26, 27)");

    Command::Register({
        "gen10 check", "read a gen 10 node file as the library index does: its CID, whether it is well-formed, and its gen 9 layers",
        "A gen 10 node is checked (fields in order, every branch of its shape, canonical bytes) and lowered into the gen 9 "
        "layers the engine folds: TAKE as NODE layers, FILES as CIDS listings by variable-rooted folder (read from the "
        "node's file at launch) and EDIT layers, then its facts and its WHEN subtrees. --listing ROOT: the files one of its "
        "listings serves (--branch: of a WHEN subtree). --unescape: a path as gen 9 spells it.",
        { AsPath(Pos("node", "a gen 10 node file")), Opt("listing", "a folder (\"\", \"%GameDir%\", …) whose files to list"),
          Opt("branch", "the WHEN condition whose subtree --listing reads"), Opt("unescape", "a gen 10 path to unescape") },
        { "gen10 check ~/stage/LIBRARY/VidyaGod/[749]\\ Age\\ of\\ Empires\\ II/Patch\\ 2.0a.json",
          "gen10 check Patch.json --listing %GameDir%" },
        { "Node10::Is", "Node10::Check", "Node10::Canonical", "Node10::Lower", "Node10::Listing", "Node10::Roots", "Node10::Unescape",
          "NodeGraph::ReadNodeBytes", "NodeGraph::Gen10Bytes", "Cid::OfContent" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const std::string P = Command::Str(A, "node");
            const std::string Bytes = ReadText(P);
            const json J = json::parse(Bytes, nullptr, false);
            if (!Node10::Is(J)) return json{{"node", false}, {"problem", Node10::Check(J)}};   // (why it is none)
            const json L = NodeGraph::ReadNodeBytes(Bytes, fs::path(P).filename().string(), fs::absolute(P).string());
            std::string Again, AgainWhy;
            json Out = { {"cid", L.contains("GEN10") ? L["GEN10"].value("CID", std::string()) : std::string()}, {"canonical", Node10::Canonical(J) == Bytes},
                         {"problem", Node10::Check(J)}, {"lowered", L} };
            if (L.contains("GEN10") && L["GEN10"].contains("ERROR")) Out["problem"] = L["GEN10"]["ERROR"];
            Out["file_checked"] = NodeGraph::Gen10Bytes(L, Again, &AgainWhy) ? json(true) : json(AgainWhy);   // what a publish stores
            if (A.contains("listing"))
            {   //the list by its folder and subtree as written (the engine names them by number: SUB, PART)
                int Sub = -1;
                if (A.contains("branch")) { int W = 0; Sub = -2; if (J.contains("WHEN")) for (const auto &[C, T] : J["WHEN"].items()) { if (C == Command::Str(A, "branch")) Sub = W; ++W; } }
                const auto Rs = Node10::Roots(J, Sub);
                const auto It = std::find(Rs.begin(), Rs.end(), Command::Str(A, "listing"));
                json L; std::string Why;
                if (Sub == -2 || It == Rs.end() || !Node10::Listing(J, Sub, static_cast<int>(It - Rs.begin()), L, Why)) Out["listing"] = nullptr;
                else Out["listing"] = L;
                Out["folders"] = Rs;
            }
            if (A.contains("unescape")) { std::string U; Out["unescaped"] = Node10::Unescape(Command::Str(A, "unescape"), U) ? json(U) : json(); }
            return Out;
        }, {} });

    Command::Register({
        "cids folder", "what a package folder's storage produces, by CID (made where its cache is missing or stale)",
        "Every storage file of the folder (all but its node files): its own CID, a STORE zip's stored members, a VGTREE 2 "
        "tree's lines, and the files an `open` line's description lists in a plain file. Kept in <data root>/CACHE/cids, one "
        "file per folder, made again only for files whose size or time changed. --list: every CID with its recipe.",
        { AsPath(Pos("package", "a package folder")), Flag("list", "every CID and how it is made"),
          AsPath(Opt("file", "the CID of one file (the library's content recipe), nothing else")) },
        { "cids folder ~/.VidyaGod/LIBRARY/VidyaGod/[749]\\ Age\\ of\\ Empires\\ II", "cids folder . --file game.bin" },
        { "CidCache::Folder", "Cid::OfFile" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            if (A.contains("file")) { uint64_t N = 0; const std::string C = Cid::OfFile(Command::Str(A, "file"), &N); if (C.empty()) throw std::runtime_error("cannot read " + Command::Str(A, "file")); return json{{"cid", C}, {"size", N}}; }
            const double T0 = Now();
            std::string Err;
            const auto F = CidCache::Folder(Command::Str(A, "package"), AppPaths::DataRoot() / "CACHE" / "cids", &Err);
            std::map<std::string, size_t> Kinds;
            json List = json::array();
            for (const auto &X : F)
            {
                ++Kinds[X.Recipe.value("kind", std::string())];
                if (Command::Bool(A, "list", false)) List.push_back({ {"cid", X.Cid}, {"recipe", X.Recipe} });
            }
            json Out = { {"produced", F.size()}, {"kinds", Kinds}, {"seconds", Now() - T0} };
            if (!Err.empty()) Out["error"] = Err;
            if (Command::Bool(A, "list", false)) Out["list"] = std::move(List);
            return Out;
        }, {} });

    Command::Register({
        "cids plugins", "the format plugins built into this build (src/plugins): each encoding, its version, what it does",
        "Generation 10 storage reads containers through format plugins (MetaPackageFormat 26.4): plain C, built in, named by "
        "their encoding and versioned. A tree names one in its enc lines; one this build lacks makes nothing here. "
        "--file: whether a file is one of a plugin's, and its members (name, size, where, and its extents: [at, n] ranges of the "
        "container or of the decoded content); --sides: the files a plugin reads beside it, in its order (Inno Setup's setup program).",
        { Opt("name", "only this encoding"), AsPath(Opt("file", "a container to list with the plugin that recognises it")),
          Opt("sides", "its side inputs, comma-separated paths, in the plugin's order") },
        { "cids plugins", "cids plugins --file disc.iso", "cids plugins --name INNO --file setup-1.bin --sides setup.exe" },
        { "vg_plugin_find", "plugins::Find", "plugins::List", "plugins::CodedSource" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            json Out = json::array();
            for (const vg_plugin *const *P = vg_plugins; *P; ++P)
            {
                if (A.contains("name") && Command::Str(A, "name") != (*P)->name) continue;
                json X = { {"name", (*P)->name}, {"version", (*P)->version}, {"summary", (*P)->summary ? (*P)->summary : ""},
                           {"codes", (*P)->nsides ? (*P)->decode_sides != nullptr : (*P)->decode != nullptr}, {"sides", (*P)->nsides}, {"found", plugins::Find((*P)->name, (*P)->version) == *P} };
                if (A.contains("file"))
                {
                    std::string Err;
                    HostIO::Fd Fd = HostIO::Open(Command::Str(A, "file"), O_RDONLY);
                    if (Fd < 0) throw Command::BadArgs("cannot read " + Command::Str(A, "file"));
                    HostIO::Stat St; HostIO::Fstat(Fd, St);
                    FdByteSource F(Fd, St.size, true);
                    vg_reader R{ &F, F.size(), [](void *C, uint64_t At, void *B, size_t N) { return static_cast<ByteSource *>(C)->preadAll(B, N, At) ? VG_OK : VG_ERR; } };
                    X["recognises"] = (*P)->recognise(&R) == 1;
                    const std::vector<std::shared_ptr<ByteSource>> Sides = SideFiles(A);
                    if (X["recognises"].get<bool>() && Sides.size() != (*P)->nsides)
                        X["error"] = std::string((*P)->name) + " reads " + std::to_string((*P)->nsides) + " side input(s); --sides gave " + std::to_string(Sides.size());
                    else if (X["recognises"].get<bool>())
                    {
                        std::vector<plugins::Member> Ms;
                        if (!plugins::List(**P, F, Ms, Err, Sides)) X["error"] = Err;
                        json L = json::array();
                        for (const auto &M : Ms)
                        {
                            json E = json::array(); for (const auto &Ex : M.extents) E.push_back(json::array({ Ex.at, Ex.n }));
                            L.push_back({ {"path", M.path}, {"size", M.size}, {"kind", M.kind}, {"in", M.where == VG_IN_CONTAINER ? "container" : "content"}, {"extents", std::move(E)} });
                        }
                        X["members"] = std::move(L);
                    }
                }
                Out.push_back(std::move(X));
            }
            return Out;
        }, {} });

    Command::Register({
        "cids code", "a container as its plugin's content and record (what a tree's coded line rebuilds it from)",
        "The plugin of the encoding decodes the container into its CONTENT (the decoded bytes its members are ranges of) and "
        "its RECORD (what encoding needs beyond them), refused unless encoding gives the container back bit for bit (the "
        "plugin checks it). A tree then makes the container with `coded <addr> <size> <CID> <ENC> <record member> <content "
        "CID>`; the content is stored as other files are (plain, or a line of the tree). Prints the three CIDs and sizes.",
        { Pos("encoding", "the plugin's encoding (CAB, CDSECTOR, ZIP, …)"), AsPath(Pos("container", "the container file")),
          AsPath(Pos("content", "the content to write")), AsPath(Pos("record", "the record to write")),
          Opt("version", "the plugin version (default 1)", Type::Int), Opt("sides", "its side inputs, comma-separated paths, in the plugin's order") },
        { "cids code ZIP mod.zip mod.content mod.rec", "cids code CDSECTOR 'Track 1.bin' track1.content track1.rec",
          "cids code INNO setup-1.bin setup-1.content setup-1.rec --sides setup.exe" },
        { "Cid::OfFile" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const vg_plugin *P = plugins::Find(Command::Str(A, "encoding"), static_cast<uint32_t>(Command::Int(A, "version", 1)));
            if (!P) throw Command::BadArgs("this build has no plugin " + Command::Str(A, "encoding") + " " + std::to_string(Command::Int(A, "version", 1)) + " (`cids plugins` lists them)");
            if (!(P->nsides ? P->decode_sides != nullptr : P->decode != nullptr)) throw Command::BadArgs(std::string(P->name) + " lists only: its members are ranges of the container, nothing to code");
            HostIO::Fd Fd = HostIO::Open(Command::Str(A, "container"), O_RDONLY);
            if (Fd < 0) throw Command::BadArgs("cannot read " + Command::Str(A, "container"));
            HostIO::Stat St; HostIO::Fstat(Fd, St);
            FdByteSource F(Fd, St.size, true);
            vg_reader R{ &F, F.size(), [](void *C, uint64_t At, void *B, size_t N) { return static_cast<ByteSource *>(C)->preadAll(B, N, At) ? VG_OK : VG_ERR; } };
            if (P->recognise(&R) != 1) throw Command::BadArgs(Command::Str(A, "container") + " is not " + P->name);
            struct Out { std::ofstream F; static int W(void *C, const void *B, size_t N) { auto *O = static_cast<Out *>(C); O->F.write(static_cast<const char *>(B), static_cast<std::streamsize>(N)); return O->F.good() ? VG_OK : VG_ERR; } };
            const std::string CP = Command::Str(A, "content"), RP = Command::Str(A, "record");
            Out Oc{ std::ofstream(CP + ".part", std::ios::binary | std::ios::trunc) }, Or{ std::ofstream(RP + ".part", std::ios::binary | std::ios::trunc) };
            vg_writer Wc{ &Oc, &Out::W }, Wr{ &Or, &Out::W };
            char E[512] = {};
            const double T0 = Now();
            const std::vector<std::shared_ptr<ByteSource>> Sides = SideFiles(A);
            if (Sides.size() != P->nsides)
                throw Command::BadArgs(std::string(P->name) + " reads " + std::to_string(P->nsides) + " side input(s); --sides gave " + std::to_string(Sides.size()));
            std::vector<vg_reader> Sr;
            for (const auto &X : Sides) Sr.push_back({ X.get(), X->size(), &ReadSide });
            const int Rc = P->nsides ? P->decode_sides(&R, Sr.data(), &Wc, &Wr, E, sizeof E) : P->decode(&R, &Wc, &Wr, E, sizeof E);
            Oc.F.close(); Or.F.close();
            std::error_code Ec;
            if (Rc != VG_OK) { fs::remove(CP + ".part", Ec); fs::remove(RP + ".part", Ec); throw std::runtime_error(std::string(P->name) + " refused it: " + E); }   // (a writer's partial output goes)
            fs::rename(CP + ".part", CP, Ec); fs::rename(RP + ".part", RP, Ec);
            uint64_t Nc = 0, Nr = 0, Nk = 0;
            const std::string Cc = Cid::OfFile(CP, &Nc), Cr = Cid::OfFile(RP, &Nr), Ck = Cid::OfFile(Command::Str(A, "container"), &Nk);
            return json{{"container", {{"cid", Ck}, {"size", Nk}}}, {"content", {{"cid", Cc}, {"size", Nc}}}, {"record", {{"cid", Cr}, {"size", Nr}}},
                        {"plugin", P->name}, {"version", P->version}, {"seconds", Now() - T0}};
        }, {} });

    Command::Register({
        "cids warm", "work out the CID cache of every package folder under a library root, ahead of the launches that read it",
        "A launch reads the cache of the folders it mounts and works out what is missing on the spot (every storage file "
        "hashed once). This does it beforehand, folder by folder: the first launch of a package then mounts at once. Folders "
        "already current cost a stat per file. Default root: <data root>/LIBRARY. --gen10-only: only folders holding a gen 10 node.",
        { AsPath(Command::OptPos("root", "a library root (its packages two levels down: <library>/<package>)")), Flag("gen10-only", "only folders with a gen 10 node") },
        { "cids warm", "cids warm /srv/staged/LIBRARY --gen10-only" },
        { "CidCache::Folder" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const fs::path Root = A.contains("root") ? fs::path(Command::Str(A, "root")) : AppPaths::DataRoot() / "LIBRARY";
            const double T0 = Now();
            size_t Folders = 0, Produced = 0, Unchecked = 0; json Errors = json::array();
            std::error_code Ec;
            for (const auto &Lib : fs::directory_iterator(Root, Ec))
            {
                std::error_code E2;
                if (!Lib.is_directory(E2)) continue;
                for (const auto &Pkg : fs::directory_iterator(Lib.path(), E2))
                {
                    std::error_code E3;
                    if (!Pkg.is_directory(E3) || Pkg.path().filename().string().rfind('.', 0) == 0) continue;
                    if (Command::Bool(A, "gen10-only", false))
                    {
                        bool Any = false;
                        for (const auto &F : fs::directory_iterator(Pkg.path(), E3))
                            if (F.path().extension() == ".json") { std::ifstream In(F.path(), std::ios::binary); const json J = json::parse(In, nullptr, false); if (Node10::Is(J)) { Any = true; break; } }
                        if (!Any) continue;
                    }
                    std::string Err;
                    const auto P = CidCache::Folder(Pkg.path(), AppPaths::DataRoot() / "CACHE" / "cids", &Err);
                    ++Folders; Produced += P.size();
                    for (const auto &X : P) Unchecked += X.State == 0;
                    if (!Err.empty()) Errors.push_back({ {"folder", Pkg.path().string()}, {"error", Err} });
                }
            }
            if (Ec) throw Command::BadArgs("cannot read " + Root.string());
            return json{{"folders", Folders}, {"produced", Produced}, {"unchecked", Unchecked}, {"errors", Errors}, {"seconds", Now() - T0}};
        }, {} });

    Command::Register({
        "cids recipes", "the recipes a mount spec's listings of files by CID read, made from their packages' storage",
        "What a launch does before it mounts: every \"cids\" layer of the spec (a launch's vidyagodfs.spec.json, or `launch "
        "plan`'s) gets the launch's recipes file, chosen from the CID caches of the folders of its nodes' files. Reports "
        "what nothing makes. --read: make every listed file from its recipes and check it against its CID (slow: every "
        "byte). --out: write the spec reading the recipes.",
        { AsPath(Pos("spec", "a vidyagodfs mount spec (JSON)")), Flag("read", "make every file and check its CID"),
          AsPath(Opt("out", "write the spec with its recipes here")) },
        { "cids recipes /tmp/vg/vidyagodfs.spec.json", "cids recipes spec.json --read" },
        { "CidCache::UseRecipes", "CidCache::Recipes", "cidstore::ParseRecipe", "cidstore::Store::Store", "cidstore::Store::get",
          "cidstore::Store::recipes", "vgdelta::ScratchDir" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            json Spec = json::parse(ReadText(Command::Str(A, "spec")), nullptr, false);
            if (!Spec.is_object()) throw Command::BadArgs(Command::Str(A, "spec") + " is not a mount spec");
            const double T0 = Now();
            const size_t Missing = CidCache::UseRecipes(Spec, AppPaths::DataRoot() / "CACHE");
            json Out = { {"missing", Missing}, {"seconds", Now() - T0} };
            std::string Recipes;
            for (const auto &L : Spec.value("layers", json::array())) if (L.value("type", std::string()) == "cids") { Recipes = L.value("source", std::string()); break; }
            Out["recipes"] = Recipes;
            if (Command::Bool(A, "read", false) && !Recipes.empty())
            {
                const nlohmann::json R = nlohmann::json::parse(ReadText(Recipes), nullptr, false);
                std::map<std::string, cidstore::Recipe> Rs;
                for (const auto &[C, X] : R.items()) { cidstore::Recipe Y; std::string E; if (!cidstore::ParseRecipe(X, Y, E)) throw std::runtime_error("the recipe of " + C + ": " + E); Rs.emplace(C, std::move(Y)); }
                cidstore::Store St(std::move(Rs));
                size_t Ok = 0, Bad = 0; json First = json::array();
                for (const auto &L : Spec.value("layers", json::array()))
                    for (const auto &F : L.value("files", json::array()))
                    {
                        if (!F.is_array() || F.size() < 3) continue;
                        const std::string C = F[2].get<std::string>();
                        std::string E;
                        auto S = St.get(C, E);
                        uint64_t At = 0;
                        const std::string Got = S ? Cid::OfContent([&](char *B, size_t N) -> size_t { const ssize_t K = S->pread(B, N, At); if (K <= 0) return 0; At += (uint64_t)K; return (size_t)K; }) : std::string();
                        if (Got == C) ++Ok;
                        else { ++Bad; if (First.size() < 20) First.push_back({ {"file", F[0]}, {"cid", C}, {"why", S ? "made other bytes (" + Got + ")" : E} }); }
                    }
                Out["read"] = { {"identical", Ok}, {"wrong", Bad}, {"first", First}, {"recipes", St.recipes()} };
            }
            if (A.contains("out")) { std::ofstream O(Command::Str(A, "out"), std::ios::binary); O << Spec.dump(2); }
            return Out;
        }, {} });
}
