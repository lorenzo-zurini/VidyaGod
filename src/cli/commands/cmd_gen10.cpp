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
        { "Node10::Is", "Node10::Check", "Node10::Canonical", "Node10::Lower", "Node10::Listing", "Node10::Unescape",
          "NodeGraph::ReadNodeBytes", "NodeGraph::Gen10Bytes", "Cid::OfContent" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const std::string P = Command::Str(A, "node");
            const std::string Bytes = ReadText(P);
            const json J = json::parse(Bytes, nullptr, false);
            if (!Node10::Is(J)) return json{{"node", false}, {"problem", Node10::Check(J)}};   // (why it is none)
            const json L = NodeGraph::ReadNodeBytes(Bytes, fs::path(P).filename().string(), fs::absolute(P).string());
            std::string Again, AgainWhy;
            json Out = { {"cid", L.value("CID", std::string())}, {"canonical", Node10::Canonical(J) == Bytes},
                         {"problem", Node10::Check(J)}, {"lowered", L} };
            if (L.contains("GEN10") && L["GEN10"].contains("ERROR")) Out["problem"] = L["GEN10"]["ERROR"];
            Out["file_checked"] = NodeGraph::Gen10Bytes(L, Again, &AgainWhy) ? json(true) : json(AgainWhy);   // what a publish stores
            if (A.contains("listing")) Out["listing"] = Node10::Listing(J, Command::Str(A, "branch", ""), Command::Str(A, "listing"));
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
          "cidstore::Store::recipes" }, Needs::Config, false,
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
