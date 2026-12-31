// Removals made in their turn. A gen 10 node's null at a path of its FILES tree takes what its parents gave (MetaPackageFormat 25.3); Node10::Lower
// writes it as an EDIT of one Delete before the node's own files, and the launch makes it there: the mount hides the path in
// every layer beneath the removal (as a LEAVE hides what it leaves out), so the removing node's own files and later nodes'
// files at that path stay. Each case runs the launch's own sequence in process: the nodes read from their files, folded,
// lowered (NodeLower::LowerPlan), the content ops mounted by VidyaGodFS over a write layer as VfsMount::MountVFS mounts them,
// then every FileEdit Delete left in the plan made through that mount, in the plan's order, as the override pass makes it
// (FileEdits::ProcessFileEdits, after the mount: containerwrapper.cpp, step 10).

#include <cstring>
#include <chrono>
#include "vgtest.h"
#include "cid.h"
#include "cidcache.h"
#include "fold.h"
#include "manifestmodel.h"
#include "nodegraph.h"
#include "nodelower.h"
#include "layerspec.h"   // VidyaGodFS
#include "overlay.h"
#include "vfsops.h"
#include "commit.h"       // the builder: nodes and their trees (maps) as a package is written
#include "state.h"        // and the state it resolves a node to
#include "resolve.h"
#include "node10.h"
#include "source.h"
#include "store.h"

#include <algorithm>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

std::string CidOfText(const std::string &B)
{
    size_t At = 0;
    return Cid::OfContent([&](char *O, size_t N) { const size_t K = std::min(N, B.size() - At); std::memcpy(O, B.data() + At, K); At += K; return K; });
}

// A package folder of gen 10 nodes, its storage the files themselves (plain files beside the nodes).
struct Pkg
{
    fs::path D, Cache;
    std::map<std::string, json> Read;                                   // cid -> the node as the library reads it
    explicit Pkg(const char *Tag)
    {
        D = fs::temp_directory_path() / (std::string("vg_rmorder_") + Tag);
        Cache = fs::temp_directory_path() / (std::string("vg_rmorder_cache_") + Tag);
        fs::remove_all(D); fs::remove_all(Cache);
        fs::create_directories(D / "store"); fs::create_directories(Cache);
    }
    ~Pkg() { std::error_code Ec; fs::remove_all(D, Ec); fs::remove_all(Cache, Ec); }
    // FILES entry for a file of the node, its bytes put in the storage
    json File(const std::string &Bytes)
    {
        const std::string C = CidOfText(Bytes);
        std::ofstream(D / "store" / C, std::ios::binary) << Bytes;
        return json::array({ Bytes.size(), C });
    }
    // The node written in canonical form, read back by the library's reader; its CID. The cases give FILES as a list of
    // addresses ("Data": null beside "Data/new.txt": a folder removed and filled again); the node written holds the tree
    // of them (25.3: the folder with its ".": null and the file), which is the only form the reader takes.
    std::string Node(const std::string &Label, json N)
    {
        std::string Why;
        CHECK(Node10::NestNode(N, Why));
        const fs::path F = D / (Label + ".json");
        std::ofstream(F, std::ios::binary) << N.dump();
        json L;
        CHECK(NodeGraph::ReadTreeJsonBounded(F, L));
        CHECK(L.contains("GEN10") && !L["GEN10"].contains("ERROR"));
        const std::string C = L["GEN10"]["CID"].get<std::string>();
        Read[C] = std::move(L);
        return C;
    }
};

std::string ReadThrough(VfsState &S, const std::string &P)
{
    OpenFile *Of = nullptr;
    if (VfsOpen(S, P, O_RDONLY, Of) != 0 || !Of) return "(absent)";
    std::string Out; std::vector<char> B(4096);
    for (uint64_t At = 0;;) { const ssize_t N = VfsRead(Of, B.data(), B.size(), At); if (N <= 0) break; Out.append(B.data(), static_cast<size_t>(N)); At += static_cast<uint64_t>(N); }
    VfsRelease(Of);
    return Out;
}

// FileEdits::DeletePath (std::filesystem::remove_all) through the mount
void RemoveThrough(VfsState &S, const std::string &P)
{
    VfsAttr A;
    if (VfsGetattr(S, P, A) != 0) return;
    if (A.isDir)
    {
        std::vector<std::string> Names;
        VfsReaddir(S, P, [&](const std::string &N) { if (N != "." && N != "..") Names.push_back(N); });
        for (const std::string &N : Names) RemoveThrough(S, P.empty() ? N : P + "/" + N);
        VfsRmdir(S, P);
    }
    else VfsUnlink(S, P);
}

// The launch of a node: what each path in Ask shows once the mount is up and the plan's edits are made
// Seed: files already in the write layer (the user's own copies) when the mount comes up. Edits: the plan's FileEdits, counted.
std::map<std::string, std::string> Launch(Pkg &K, const std::string &Root, const std::vector<std::string> &Ask,
                                          const std::map<std::string, std::string> &Seed = {}, int *Edits = nullptr)
{
    Fold::Library Lib;
    for (const auto &[C, L] : K.Read) Lib.Nodes[C] = { &L, K.D.string() };
    const Fold::Plan P = Fold::Resolve(Lib, Root);
    CHECK(P.Error.empty());
    const json Ops = NodeLower::LowerPlan(P);
    json Layers = json::array(), Removals = json::array();
    size_t PlanStart = 0;
    for (const auto &Op : Ops)
    {
        if (!ManifestModel::IsVfsLayer(Op.value("TYPE", std::string()))) continue;
        const json L = ManifestModel::MakeVfsSpecLayer(Op, ManifestModel::ResolveLayerSource(Op, fs::path()),
                                                       ManifestModel::NormalizeTargetPath(Op.value("TARGET", std::string())));
        ManifestModel::SpecRemovals(Op, Layers.size(), PlanStart, Removals);   // the plan's removals, as the mount takes them
        if (!L.is_null()) Layers.push_back(L);
    }
    const fs::path Wl = K.D / "writelayer";
    fs::remove_all(Wl); fs::create_directories(Wl);
    for (const auto &[F, B] : Seed) { fs::create_directories((Wl / F).parent_path()); std::ofstream(Wl / F, std::ios::binary) << B; }
    if (Edits) *Edits = static_cast<int>(std::count_if(Ops.begin(), Ops.end(), [](const json &Op) { return Op.value("TYPE", std::string()) == "FileEdit"; }));
    json Sj = { {"mountpoint", "/m"}, {"readonly", false}, {"writelayer", Wl.string()}, {"layers", Layers}, {"removals", Removals} };
    CidCache::UseRecipes(Sj, K.Cache);
    Spec Sp; std::string Err; VfsState S;
    std::map<std::string, std::string> Out;
    if (!ParseSpecText(Sj.dump(), Sp, Err) || !S.Init(Sp, Err)) { CHECK(false); std::fprintf(stderr, "the mount does not start: %s\n", Err.c_str()); return Out; }
    for (const auto &Op : Ops)
        if (Op.value("TYPE", std::string()) == "FileEdit" && Op.value("MODE", std::string()) == "Delete") RemoveThrough(S, Op.value("FILE", std::string()));
    for (const std::string &A : Ask) Out[A] = ReadThrough(S, A);
    return Out;
}

json Take(std::initializer_list<std::string> Cids) { json T = json::object(); for (const auto &C : Cids) T[C] = true; return T; }

} // namespace

// Case 1: removed in one version (over a node that takes two), given again in the next: the launch shows the next one's.
// Teeth: make the Delete after the mount again (x.txt is lost), or hide the path in the layers above the removal.
TEST(removal_order_a_path_removed_then_given_again_shows_the_later_file)
{
    Pkg K("given_again");
    const std::string A = K.Node("A", { {"LABEL", "A"}, {"FILES", { {"a.txt", K.File("A")}, {"x.txt", K.File("x, as first shipped")} }} });
    const std::string B = K.Node("B", { {"LABEL", "B"}, {"FILES", { {"b.txt", K.File("B")} }} });
    const std::string Both = K.Node("Both", { {"LABEL", "Both"}, {"TAKE", Take({ A, B })} });
    const std::string V1 = K.Node("V1", { {"LABEL", "V1"}, {"TAKE", Take({ Both })}, {"FILES", { {"x.txt", nullptr} }} });
    const std::string V2 = K.Node("V2", { {"LABEL", "V2"}, {"TAKE", Take({ V1 })}, {"FILES", { {"x.txt", K.File("x, back again")} }} });
    auto Got = Launch(K, V2, { "a.txt", "b.txt", "x.txt" });
    CHECK_EQ(Got["a.txt"], std::string("A"));
    CHECK_EQ(Got["b.txt"], std::string("B"));
    CHECK_EQ(Got["x.txt"], std::string("x, back again"));
    Got = Launch(K, V1, { "a.txt", "x.txt" });                         // and V1 itself has none
    CHECK_EQ(Got["a.txt"], std::string("A"));
    CHECK_EQ(Got["x.txt"], std::string("(absent)"));
}

// Case 2: a node that removes a folder and gives a file inside it (test_node10's shape), with and without a line that is
// not a file (ENV). The file it gives stays, the parent's file in that folder goes. Teeth: make the Delete after the mount (new.txt is lost);
// make no removal at all (old.txt shows).
TEST(removal_order_a_removed_folder_keeps_the_file_the_node_gives_inside_it)
{
    for (int Fact = 0; Fact < 2; ++Fact)
    {
        Pkg K(Fact ? "folder_env" : "folder");
        const std::string Base = K.Node("Base", { {"LABEL", "Base"}, {"FILES", { {"Data/old.txt", K.File("old")}, {"keep.txt", K.File("kept")} }} });
        json N = { {"LABEL", "Next"}, {"TAKE", Take({ Base })}, {"FILES", { {"Data", nullptr}, {"Data/new.txt", K.File("new")} }} };
        if (Fact) N["ENV"] = { {"VG_DEMO", "1"} };
        const std::string Next = K.Node("Next", N);
        auto Got = Launch(K, Next, { "Data/new.txt", "Data/old.txt", "keep.txt" });
        CHECK_EQ(Got["Data/new.txt"], std::string("new"));
        CHECK_EQ(Got["Data/old.txt"], std::string("(absent)"));
        CHECK_EQ(Got["keep.txt"], std::string("kept"));
    }
}

// Case 3: a parent's own file, then a chain taken after it whose second node removes that path. Laid in its turn the removal
// is above the parent's own file too (the builder's state of the parent has no such file), with and without a line that is
// not a file in the chain. Teeth: make no removal at all (the parent's own file shows).
TEST(removal_order_a_chain_taken_after_the_parents_own_file_removes_it)
{
    for (int Fact = 0; Fact < 2; ++Fact)
    {
        Pkg K(Fact ? "chain_env" : "chain");
        const std::string T1 = K.Node("Tool 1", { {"LABEL", "Tool 1"}, {"FILES", { {"gone.txt", K.File("the tool's, in its first version")}, {"tool.txt", K.File("the tool")} }} });
        json N = { {"LABEL", "Tool 2"}, {"TAKE", Take({ T1 })}, {"FILES", { {"gone.txt", nullptr} }} };
        if (Fact) N["ENV"] = { {"VG_DEMO", "1"} };
        const std::string T2 = K.Node("Tool 2", N);
        json T = json::object(); T["."] = true; T[T2] = true;
        const std::string Parent = K.Node("Parent", { {"LABEL", "Parent"}, {"TAKE", T}, {"FILES", { {"gone.txt", K.File("the parent's own")} }} });
        auto Got = Launch(K, Parent, { "gone.txt", "tool.txt" });
        CHECK_EQ(Got["gone.txt"], std::string("(absent)"));
        CHECK_EQ(Got["tool.txt"], std::string("the tool"));
    }
}

// Case 4, the shape of a real end (Quake II's Yamagi Quake II (Windows), from the gen 9 to gen 10 conversion: "replace this
// folder with these files"): a node with an entry, a kept folder and a variant takes the version that gives
// %GameDir%/music as a link into the rerelease's folder, removes %GameDir%/music and gives the music files inside it. Its
// music is its own files, a folder, and the rerelease's folder the link pointed into stays. Teeth: make the Delete after the
// mount (no music at all); hide the path in the removing node's own files.
TEST(removal_order_a_folder_replaced_by_the_files_the_node_gives_is_those_files)
{
    Pkg K("replaced_folder");
    const std::string Base = K.Node("Steam", { {"LABEL", "Quake II 3.20 (Steam)"}, {"FILES", {
        {"%GameDir%/music", { {"LINK", "rerelease/baseq2/music"} }}, {"%GameDir%/quake2.exe", K.File("the original exe")},
        {"%GameDir%/rerelease/baseq2/music/track02.ogg", K.File("the rerelease's track 2")} }} });
    const json N = { {"LABEL", "Quake II - Yamagi Quake II (Windows)"}, {"VARIANT", "Yamagi Quake II 8.70 (source port, Windows)"},
        {"TAKE", Take({ Base })},
        {"FILES", { {"%GameDir%/Yamagi/yquake2.exe", K.File("the port")}, {"%GameDir%/music", nullptr},
                    {"%GameDir%/music/D_DDTBLU.ogg", K.File("the port's D_DDTBLU")}, {"%GameDir%/music/track02.ogg", K.File("the port's track 2")} }},
        {"KEEP", { {"FILES/%Documents%/YamagiQ2/", true} }},
        {"EXEC", { {"Quake II v8.70", { {"EXE", "%GameDir%/Yamagi/yquake2.exe"}, {"HOST", "win32"}, {"WORKDIR", "%GameDir%"} }} }} };
    const std::string End = K.Node("Yamagi", N);
    auto Got = Launch(K, End, { "%GameDir%/music/D_DDTBLU.ogg", "%GameDir%/music/track02.ogg", "%GameDir%/rerelease/baseq2/music/track02.ogg",
                                "%GameDir%/quake2.exe", "%GameDir%/Yamagi/yquake2.exe" });
    CHECK_EQ(Got["%GameDir%/music/D_DDTBLU.ogg"], std::string("the port's D_DDTBLU"));
    CHECK_EQ(Got["%GameDir%/music/track02.ogg"], std::string("the port's track 2"));
    CHECK_EQ(Got["%GameDir%/rerelease/baseq2/music/track02.ogg"], std::string("the rerelease's track 2"));
    CHECK_EQ(Got["%GameDir%/quake2.exe"], std::string("the original exe"));
    CHECK_EQ(Got["%GameDir%/Yamagi/yquake2.exe"], std::string("the port"));
}

// ---- A map and its chain laid: the same files. A chain of plain nodes (files only, reached one way) folds to one MAP layer
// when its tree maps it whole (Composer::MapLayers); the map carries what its chain removes, and the layers before its place
// hide those paths, as the chain's removals laid in their turn would hide them. Each case is written by the builder (the nodes
// and their trees), then launched twice through the same sequence as above: folded as it folds (a map where one stands), and
// with no map (Fold::MapProbe unset: every chain laid node by node).

namespace {

using FileSet = std::map<std::string, std::string>;

struct Built
{
    fs::path R;
    std::string Dir;
    std::unique_ptr<Build::Table> Store;
    int Seq = 0;
    explicit Built(const char *Tag)
    {
        R = fs::temp_directory_path() / (std::string("vg_rmorder_built_") + Tag);
        fs::remove_all(R);
        fs::create_directories(R);
        Dir = (R / "pkg").string();
        Store = Build::Table::Open((R / "store").string());
    }
    ~Built() { std::error_code Ec; Store.reset(); fs::remove_all(R, Ec); }
    std::string Lay(const FileSet &Files)
    {
        const fs::path F = R / ("src" + std::to_string(Seq++));
        fs::create_directories(F);
        for (const auto &[P, B] : Files) { fs::create_directories((F / P).parent_path()); std::ofstream(F / P, std::ios::binary) << B; }
        return F.string();
    }
    // a node of its own files
    Build::CommitResult Folder(const std::string &Label, const FileSet &Files)
    {
        Build::CommitResult Res; std::string Err;
        CHECK(Build::CommitFolder(Lay(Files), Dir, Label, Store.get(), &Res, &Err));
        if (!Err.empty()) std::fprintf(stderr, "    commit of %s: %s\n", Label.c_str(), Err.c_str());
        return Res;
    }
    // a node as written (its own files laid beside it), following Parent when it takes one node
    // (FILES given as a list of addresses, written as their tree: see Pkg::Node)
    Build::CommitResult Written(json N, const FileSet &Own, const std::string &Parent = std::string())
    {
        std::string Why;
        CHECK(Node10::NestNode(N, Why));
        CHECK(Node10::Check(N).empty());
        Build::FolderSource S(Lay(Own));
        Build::CommitOptions O; O.NodeBytes = N.dump(); O.Parent = Parent;
        Build::CommitResult Res; std::string Err;
        CHECK(Build::Commit(S, Dir, N["LABEL"].get<std::string>(), Store.get(), &Res, &Err, O));
        if (!Err.empty()) std::fprintf(stderr, "    commit of %s: %s\n", N["LABEL"].get<std::string>().c_str(), Err.c_str());
        return Res;
    }
};

json FileOf(const std::string &B) { return json::array({ B.size(), CidOfText(B) }); }

// The launch of a node of a built package, folded with maps (Map) or every chain laid; Kinds: the kinds of its plan's items
std::map<std::string, std::string> LaunchBuilt(Built &K, const std::string &NodeFile, const std::vector<std::string> &Ask, bool Map, std::set<std::string> *Kinds)
{
    std::map<std::string, json> Ls;
    for (const auto &X : fs::directory_iterator(K.Dir))
    {
        if (X.path().extension() != ".json") continue;
        json L;
        if (!NodeGraph::ReadTreeJsonBounded(X.path(), L) || !L.contains("GEN10")) continue;
        const std::string C = L["GEN10"]["CID"].get<std::string>();
        Ls[C] = std::move(L);
    }
    Fold::Library Lib;
    for (const auto &[C, L] : Ls) Lib.Nodes[C] = { &L, K.Dir };
    const Fold::MapProbeFn Probe = Fold::MapProbe();
    if (!Map) Fold::MapProbe() = nullptr;
    const Fold::Plan P = Fold::Resolve(Lib, Cid::OfFile(NodeFile));
    Fold::MapProbe() = Probe;
    CHECK(P.Error.empty());
    Kinds->clear();
    for (const Fold::Item &I : P.Seq) Kinds->insert(I.Kind);
    const json Ops = NodeLower::LowerPlan(P);
    json Layers = json::array(), Removals = json::array();
    size_t PlanStart = 0;
    for (const auto &Op : Ops)
    {
        if (!ManifestModel::IsVfsLayer(Op.value("TYPE", std::string()))) continue;
        const json L = ManifestModel::MakeVfsSpecLayer(Op, ManifestModel::ResolveLayerSource(Op, fs::path()),
                                                       ManifestModel::NormalizeTargetPath(Op.value("TARGET", std::string())));
        ManifestModel::SpecRemovals(Op, Layers.size(), PlanStart, Removals);   // the plan's removals, as the mount takes them
        if (!L.is_null()) Layers.push_back(L);
    }
    const fs::path Wl = K.R / ("writelayer" + std::to_string(K.Seq++));
    fs::create_directories(Wl);
    const json Sj = { {"mountpoint", "/m"}, {"readonly", false}, {"writelayer", Wl.string()}, {"layers", Layers}, {"removals", Removals} };
    Spec Sp; std::string Err; VfsState S;
    std::map<std::string, std::string> Out;
    if (!ParseSpecText(Sj.dump(), Sp, Err) || !S.Init(Sp, Err)) { CHECK(false); std::fprintf(stderr, "the mount does not start: %s\n", Err.c_str()); return Out; }
    for (const auto &Op : Ops)
        if (Op.value("TYPE", std::string()) == "FileEdit" && Op.value("MODE", std::string()) == "Delete") RemoveThrough(S, Op.value("FILE", std::string()));
    for (const std::string &A : Ask) Out[A] = ReadThrough(S, A);
    return Out;
}

} // namespace

// Cases 2a and 2b: a node that removes a folder and gives a file inside it, over its parent. Files only (2a) its chain folds to
// a map, its removal inside it; with an ENV line (2b) the node is laid over its parent's map. Folded and laid, both show the
// file it gives and not the parent's. Teeth: make the Delete after the mount (2b, and both laid, lose new.txt).
TEST(removal_order_map_and_laid_chain_show_the_same_files_a_removed_folder)
{
    for (int Fact = 0; Fact < 2; ++Fact)
    {
        Built K(Fact ? "map2b" : "map2a");
        const Build::CommitResult A = K.Folder("Base", { { "Data/old.txt", "old" }, { "keep.txt", "kept" } });
        json N = { {"LABEL", "Next"}, {"TAKE", Take({ A.NodeCid })}, {"FILES", { {"Data", nullptr}, {"Data/new.txt", FileOf("new")} }} };
        if (Fact) N["ENV"] = { {"VG_DEMO", "1"} };
        const Build::CommitResult V = K.Written(N, { { "Data/new.txt", "new" } }, A.Node);
        const std::vector<std::string> Ask{ "Data/new.txt", "Data/old.txt", "keep.txt" };
        std::set<std::string> KFolded, KLaid;
        const auto Folded = LaunchBuilt(K, V.Node, Ask, true, &KFolded);
        const auto Laid = LaunchBuilt(K, V.Node, Ask, false, &KLaid);
        CHECK(KFolded.count("MAP") && KFolded.count("EDIT") == static_cast<size_t>(Fact));   // files only: the removal is in a map
        CHECK(!KLaid.count("MAP") && KLaid.count("EDIT"));
        CHECK(Folded == Laid);
        CHECK_EQ(Laid.at("Data/new.txt"), std::string("new"));
        CHECK_EQ(Laid.at("Data/old.txt"), std::string("(absent)"));
        CHECK_EQ(Laid.at("keep.txt"), std::string("kept"));
    }
}

// Cases 3a and 3b: a parent's own file, then a chain taken after it whose second node removes that path. Files only (3a) the
// chain folds to a map, which now hides the removed path in what comes before it, the parent's own file too, as the chain laid
// does (and as the builder's state of the parent says). With an ENV line (3b) Tool 2 is laid over Tool 1's map. In 3c a third
// node over Tool 2 is the one the map is of: the removal is one node down its chain. Teeth: drop the map's removals (3a and 3c
// folded show the parent's own file); take only the map node's own removals (3c).
TEST(removal_order_map_and_laid_chain_show_the_same_files_a_chain_over_the_parents_own_file)
{
    for (int Fact = 0; Fact < 3; ++Fact)
    {
        Built K(Fact == 1 ? "map3b" : Fact == 2 ? "map3c" : "map3a");
        const Build::CommitResult T1 = K.Folder("Tool 1", { { "gone.txt", "the tool's, in its first version" }, { "tool.txt", "the tool" } });
        json N = { {"LABEL", "Tool 2"}, {"TAKE", Take({ T1.NodeCid })}, {"FILES", { {"gone.txt", nullptr} }} };
        if (Fact == 1) N["ENV"] = { {"VG_DEMO", "1"} };
        Build::CommitResult T2 = K.Written(N, {}, T1.Node);
        if (Fact == 2)                                                     // (3c: the removal one node down the map's chain)
            T2 = K.Written({ {"LABEL", "Tool 3"}, {"TAKE", Take({ T2.NodeCid })}, {"FILES", { {"more.txt", FileOf("more")} }} }, { { "more.txt", "more" } }, T2.Node);
        json T = json::object(); T["."] = true; T[T2.NodeCid] = true;
        const json Pn = { {"LABEL", "Parent"}, {"TAKE", T}, {"FILES", { {"gone.txt", FileOf("the parent's own")} }} };
        const Build::CommitResult Pr = K.Written(Pn, { { "gone.txt", "the parent's own" } });
        const std::vector<std::string> Ask{ "gone.txt", "tool.txt" };
        std::set<std::string> KFolded, KLaid;
        const auto Folded = LaunchBuilt(K, Pr.Node, Ask, true, &KFolded);
        const auto Laid = LaunchBuilt(K, Pr.Node, Ask, false, &KLaid);
        CHECK(KFolded.count("MAP") && KFolded.count("EDIT") == static_cast<size_t>(Fact == 1));   // files only: the removal is in a map
        CHECK(!KLaid.count("MAP") && KLaid.count("EDIT"));
        CHECK(Folded == Laid);
        CHECK_EQ(Folded.at("gone.txt"), std::string("(absent)"));
        CHECK_EQ(Folded.at("tool.txt"), std::string("the tool"));
    }
}

// Across versions, the shape of Warcraft III (wc3_1_27a removes %GameDir%/CustomKeyInfo.txt, wc3_1_28_5 gives it again): a
// chain of versions with facts (VARS, REG: laid node by node), the second removing a file and a folder the first gave, the third
// giving the file again; the end a variant with an entry over the third. The launch shows the third's file and not the removed
// folder's. Teeth: make the Delete after the mount (CustomKeyInfo.txt is lost); make no removal (the folder's file shows).
TEST(removal_order_a_file_removed_in_one_version_and_given_again_in_a_later_one)
{
    Pkg K("versions");
    const json Vars = { {"wc3_lang", { {"DEFAULT", "en"} }} };
    const std::string V1 = K.Node("wc3_1_21b", { {"LABEL", "wc3_1_21b"}, {"FILES", {
        {"%GameDir%/CustomKeyInfo.txt", K.File("keys, 1.21b")}, {"%GameDir%/Movies/intro.mpq", K.File("an intro")}, {"%GameDir%/war3.exe", K.File("1.21b")} }},
        {"VARS", Vars} });
    const std::string V2 = K.Node("wc3_1_27a", { {"LABEL", "wc3_1_27a"}, {"TAKE", Take({ V1 })}, {"FILES", {
        {"%GameDir%/CustomKeyInfo.txt", nullptr}, {"%GameDir%/Movies", nullptr}, {"%GameDir%/war3.exe", K.File("1.27a")} }},
        {"VARS", Vars} });
    const std::string V3 = K.Node("wc3_1_28_5", { {"LABEL", "wc3_1_28_5"}, {"TAKE", Take({ V2 })}, {"FILES", {
        {"%GameDir%/CustomKeyInfo.txt", K.File("keys, 1.28.5")}, {"%GameDir%/war3.exe", K.File("1.28.5")} }},
        {"REG", { {"32", { {"HKCU\\Software\\Blizzard Entertainment\\Warcraft III", { {"Allow Local Files", "dword:00000001"} }} }} }},
        {"VARS", Vars} });
    const std::string End = K.Node("v1.28.5", { {"LABEL", "v1.28.5"}, {"VARIANT", "1.28.5"}, {"TAKE", Take({ V3 })},
        {"EXEC", { {"Warcraft III", { {"EXE", "%GameDir%/war3.exe"}, {"HOST", "win32"}, {"WORKDIR", "%GameDir%"} }} }} });
    auto Got = Launch(K, End, { "%GameDir%/CustomKeyInfo.txt", "%GameDir%/Movies/intro.mpq", "%GameDir%/war3.exe" });
    CHECK_EQ(Got["%GameDir%/CustomKeyInfo.txt"], std::string("keys, 1.28.5"));
    CHECK_EQ(Got["%GameDir%/Movies/intro.mpq"], std::string("(absent)"));
    CHECK_EQ(Got["%GameDir%/war3.exe"], std::string("1.28.5"));
}

// A runner's chain, the shape of proton-wine (wine_8_32_content_delta_from_wine_7_55 removes protonfixes/.git and gives
// protonfixes/.git/COMMIT_EDITMSG and the rest inside it), under a runner node with its entry. A runner's build is its own
// resolve, mounted on its own from its VFS layers alone (LaunchResolver's RunnerLink: IsRunnerBuildLayer; VfsMount's runner
// build), and its edits were appended to the game's, aimed at the game's runtime. So a removal in a runner's chain was never
// made in the runner's build at all. Made in its turn, it is in the runner build's own removal list: the runner's own layers
// are that chain's layers. The build shows the files the newer version gives inside the folder and not the older version's, and
// no Delete is left to be aimed at the game. Teeth: keep the Delete as an edit (it is left in the runner's ops, and the build
// still shows the old file); make no removal.
TEST(removal_order_a_runners_removal_is_made_in_its_own_build)
{
    Pkg K("runner");
    const std::string W1 = K.Node("wine_7_55", { {"LABEL", "wine_7_55_content_base_ge_proton7_55"}, {"FILES", {
        {"files/bin/wine", K.File("wine 7.55")}, {"protonfixes/.git/HEAD", K.File("ref 7.55")}, {"protonfixes/.git/ORIG_HEAD", K.File("only in 7.55")} }},
        {"VARS", { {"PROTON_VERSION", { {"DEFAULT", "GE-Proton7-55"} }} }} });
    const std::string W2 = K.Node("wine_8_32", { {"LABEL", "wine_8_32_content_delta_from_wine_7_55"}, {"TAKE", Take({ W1 })}, {"FILES", {
        {"files/bin/wine", K.File("wine 8.32")}, {"protonfixes/.git", nullptr},
        {"protonfixes/.git/COMMIT_EDITMSG", K.File("8.32's message")}, {"protonfixes/.git/HEAD", K.File("ref 8.32")} }} });
    const std::string Runner = K.Node("geproton_8_32", { {"LABEL", "geproton_8_32"}, {"TAKE", Take({ W2 })},
        {"ENV", { {"PROTONFIXES_DISABLE", "1"} }},
        {"EXEC", { {"geproton_8_32_runner_exec", { {"EXE", "%RunnerMount%/proton"}, {"GUEST", json::array({ "win32", "win64" })}, {"HOST", "linux64"} }} }} });
    Fold::Library Lib;
    for (const auto &[C, L] : K.Read) Lib.Nodes[C] = { &L, K.D.string() };
    const Fold::Plan P = Fold::Resolve(Lib, Runner);
    CHECK(P.Error.empty());
    const json Ops = NodeLower::LowerPlan(P);
    json Layers = json::array(), Removals = json::array();
    size_t PlanStart = 0;
    for (const auto &Op : Ops)
    {
        CHECK(!(Op.value("TYPE", std::string()) == "FileEdit" && Op.value("MODE", std::string()) == "Delete"));   // nothing aimed at the game
        if (!ManifestModel::IsRunnerBuildLayer(Op)) continue;
        ManifestModel::SpecRemovals(Op, Layers.size(), PlanStart, Removals);
        Layers.push_back(ManifestModel::MakeVfsSpecLayer(Op, ManifestModel::ResolveLayerSource(Op, fs::path()),
                                                         ManifestModel::NormalizeTargetPath(Op.value("TARGET", std::string()))));
    }
    json Sj = { {"mountpoint", "/runner"}, {"readonly", true}, {"layers", Layers}, {"removals", Removals} };
    CidCache::UseRecipes(Sj, K.Cache);
    Spec Sp; std::string Err; VfsState S;
    CHECK(ParseSpecText(Sj.dump(), Sp, Err) && S.Init(Sp, Err));
    CHECK_EQ(ReadThrough(S, "protonfixes/.git/COMMIT_EDITMSG"), std::string("8.32's message"));
    CHECK_EQ(ReadThrough(S, "protonfixes/.git/HEAD"), std::string("ref 8.32"));
    CHECK_EQ(ReadThrough(S, "protonfixes/.git/ORIG_HEAD"), std::string("(absent)"));
    CHECK_EQ(ReadThrough(S, "files/bin/wine"), std::string("wine 8.32"));
}

// A removal under a kept folder (Quake II keeps %GameDir%/baseq2/config.cfg and its 2022 depot removes it): node A gives
// saves/old.sav, version 2 removes it, the end keeps FILES/saves/. The package's file is gone, a file the user already has in
// the write layer above stays, and no edit is left for the launch to refuse (it used to be a Delete marked KEPT, refused, and
// the launch marked failed). Teeth: leave a kept removal as an edit (the plan holds one, and through the mount it takes the
// user's copy).
TEST(removal_order_a_removal_under_a_kept_folder_is_made_and_the_users_copy_stays)
{
    Pkg K("kept");
    const std::string A = K.Node("A", { {"LABEL", "A"}, {"FILES", { {"game.exe", K.File("the game")}, {"saves/old.sav", K.File("the package's save")},
                                                                    {"saves/slot1.sav", K.File("the package's slot")} }} });
    const std::string V2 = K.Node("V2", { {"LABEL", "V2"}, {"TAKE", Take({ A })}, {"FILES", { {"saves/old.sav", nullptr} }} });
    const std::string End = K.Node("End", { {"LABEL", "End"}, {"VARIANT", "the game"}, {"TAKE", Take({ V2 })}, {"KEEP", { {"FILES/saves/", true} }},
        {"EXEC", { {"Play", { {"EXE", "game.exe"}, {"HOST", "win32"} }} }} });
    int Edits = -1;
    auto Got = Launch(K, End, { "saves/old.sav", "saves/slot1.sav", "game.exe" }, {}, &Edits);
    CHECK_EQ(Edits, 0);
    CHECK_EQ(Got["saves/old.sav"], std::string("(absent)"));
    CHECK_EQ(Got["saves/slot1.sav"], std::string("the package's slot"));
    CHECK_EQ(Got["game.exe"], std::string("the game"));
    // the user has their own old.sav (in the write layer, above the package's layers): it stays
    Got = Launch(K, End, { "saves/old.sav", "saves/slot1.sav" }, { { "saves/old.sav", "the user's save" } }, &Edits);
    CHECK_EQ(Edits, 0);
    CHECK_EQ(Got["saves/old.sav"], std::string("the user's save"));
    CHECK_EQ(Got["saves/slot1.sav"], std::string("the package's slot"));
}

// The sharpest kept case, RollerCoaster Tycoon 2's: the end keeps %GameDir%/Data/game.cfg (the file itself, not a folder)
// and removes it, the game writing its own. The package's game.cfg is gone; once the user has a game.cfg (a kept file is
// seeded into the write layer before the mount) it is theirs that shows; nothing is left for the launch to refuse. Teeth:
// leave a kept removal as an edit.
TEST(removal_order_a_removed_file_that_is_itself_kept_shows_only_the_users)
{
    Pkg K("kept_file");
    const std::string Base = K.Node("RCT2", { {"LABEL", "RollerCoaster Tycoon 2"}, {"FILES", {
        {"%GameDir%/Data/game.cfg", K.File("the package's default settings")}, {"%GameDir%/RCT2.exe", K.File("the game")} }} });
    const std::string End = K.Node("End", { {"LABEL", "RollerCoaster Tycoon 2 (OpenRCT2)"}, {"VARIANT", "OpenRCT2"}, {"TAKE", Take({ Base })},
        {"FILES", { {"%GameDir%/Data/game.cfg", nullptr} }}, {"KEEP", { {"FILES/%GameDir%/Data/game.cfg", true} }},
        {"EXEC", { {"Play", { {"EXE", "%GameDir%/RCT2.exe"}, {"HOST", "win32"} }} }} });
    int Edits = -1;
    auto Got = Launch(K, End, { "%GameDir%/Data/game.cfg", "%GameDir%/RCT2.exe" }, {}, &Edits);
    CHECK_EQ(Edits, 0);
    CHECK_EQ(Got["%GameDir%/Data/game.cfg"], std::string("(absent)"));
    CHECK_EQ(Got["%GameDir%/RCT2.exe"], std::string("the game"));
    Got = Launch(K, End, { "%GameDir%/Data/game.cfg" }, { { "%GameDir%/Data/game.cfg", "the user's settings" } }, &Edits);
    CHECK_EQ(Edits, 0);
    CHECK_EQ(Got["%GameDir%/Data/game.cfg"], std::string("the user's settings"));
}

// ---- The fold of a long laid chain: near-linear in layers plus removals ----------------------------------------------------
namespace {

// A chain of lowered gen 10 nodes (each: NODE its parent, an EDIT Delete per null, its own list), taken with one other node
// by a top node, as the proof and the builder fold it (no folder: no map stands for the chain). Its time, and its items.
double FoldChain(int Nodes, int Nulls, size_t *Items = nullptr)
{
    std::map<std::string, json> N;
    for (int I = 0; I < Nodes; ++I)
    {
        json L = json::array();
        if (I) L.push_back({ {"NODE", "N" + std::to_string(I - 1)} });
        if (I) for (int F = 0; F < Nulls; ++F)
            L.push_back({ {"EDIT", json::array({ { {"MODE", "Delete"} } })}, {"TARGET", "FILES/%GameDir%/data/d" + std::to_string(I - 1) + "/f" + std::to_string(F) + ".bin"} });
        L.push_back({ {"CIDS", "N" + std::to_string(I) + ".json"}, {"SUB", -1}, {"PART", 0}, {"TARGET", "FILES/%GameDir%"} });
        N["N" + std::to_string(I)] = { {"LABEL", "N" + std::to_string(I)}, {"LAYERS", L} };
    }
    N["Other"] = { {"LABEL", "Other"}, {"LAYERS", json::array({ { {"CIDS", "Other.json"}, {"SUB", -1}, {"PART", 0}, {"TARGET", "FILES/%GameDir%"} } })} };
    N["Top"] = { {"LABEL", "Top"}, {"LAYERS", json::array({ { {"NODE", "Other"} }, { {"NODE", "N" + std::to_string(Nodes - 1)} } })} };
    Fold::Library Lib;
    for (const auto &[C, J] : N) Lib.Nodes.emplace(C, Fold::Library::Entry{ &J, std::string() });
    const auto T0 = std::chrono::steady_clock::now();
    const Fold::Plan P = Fold::Resolve(Lib, "Top");
    const double S = std::chrono::duration<double>(std::chrono::steady_clock::now() - T0).count();
    CHECK(P.Error.empty());
    size_t Edits = 0;
    for (const auto &It : P.Seq) Edits += It.Kind == "EDIT";
    CHECK_EQ(Edits, static_cast<size_t>(Nodes - 1) * Nulls);
    CHECK_EQ(P.Seq.size(), Edits + Nodes + 1);
    if (Items) *Items = P.Seq.size();
    return S;
}

size_t PeakKiB()
{
    std::ifstream I("/proc/self/status");
    std::string L;
    while (std::getline(I, L)) if (L.rfind("VmHWM:", 0) == 0) return std::stoull(L.substr(6));
    return 0;
}

} // namespace

// Four times the layers take about four times as long, not sixteen (each layer was matched against the whole composition
// so far, and every node's composition copied). Then the size of Minecraft's newest end, 907 nodes and 589,442 removals,
// folds in bounded time and memory (it did not finish before: 1,000 by 500 was stopped at five and a half minutes). The big
// one is asked only once the small ones scale, so a quadratic fold fails here instead of hanging the suite. Teeth: build the
// composition's index again for every layer; keep a copy of every node's composition; copy a parent's composition into its
// child instead of handing it down.
TEST(removal_order_a_long_laid_chain_folds_in_time_near_linear_in_its_layers)
{
    double Small = 1e9, Big = 1e9;
    for (int Run = 0; Run < 3; ++Run) { Small = std::min(Small, FoldChain(50, 99)); Big = std::min(Big, FoldChain(200, 99)); }
    std::printf("    50 x 99: %.3f s, 200 x 99: %.3f s (ratio %.1f)\n", Small, Big, Big / std::max(Small, 1e-3));
    CHECK(Big < 2.0);
    CHECK(Big < 8.0 * std::max(Small, 0.01));
    if (Big >= 2.0 || Big >= 8.0 * std::max(Small, 0.01)) return;
    const size_t Before = PeakKiB();
    size_t Items = 0;
    const double S = FoldChain(907, 650, &Items);
    const size_t Peak = PeakKiB();
    std::printf("    907 x 650 (Minecraft's newest end): %zu items, %.2f s, peak %zu MiB (%zu MiB before)\n", Items, S, Peak / 1024, Before / 1024);
    CHECK(S < 60.0);
    CHECK(Peak < Before + 3 * 1024 * 1024);                                     // under 3 GiB more than before
}

// Removals merged onto one op cover each other by the name as written, as the builder, the proof and the mount on Linux match
// names: a folder removal "Data" does not cover "data/x.txt", nor "README.TXT" "readme.txt" (two files in the state, each
// removed). A parent's own files, then a chain whose second node removes them, laid and folded to a map (the map's chain-wide
// removals land on one op), show the same files as the builder's state of the parent: none of the four. Teeth: cover in any
// letter case (one of each pair shows).
TEST(removal_order_removals_merged_on_one_op_cover_by_the_name_as_written)
{
    for (int Fact = 0; Fact < 2; ++Fact)
    {
        Built K(Fact ? "case_laid" : "case_map");
        const FileSet Four = { { "Data/a.txt", "the tool's a" }, { "data/x.txt", "the tool's x" }, { "README.TXT", "the tool's README" },
                               { "readme.txt", "the tool's readme" }, { "tool.txt", "the tool" } };
        const Build::CommitResult T1 = K.Folder("Tool 1", Four);
        json N = { {"LABEL", "Tool 2"}, {"TAKE", Take({ T1.NodeCid })},
                   {"FILES", { {"Data", nullptr}, {"README.TXT", nullptr}, {"data/x.txt", nullptr}, {"readme.txt", nullptr} }} };
        if (Fact) N["ENV"] = { {"VG_DEMO", "1"} };                    // (a line that is not a file: laid, not a map)
        const Build::CommitResult T2 = K.Written(N, {}, T1.Node);
        json T = json::object(); T["."] = true; T[T2.NodeCid] = true;
        const json Pn = { {"LABEL", "Parent"}, {"TAKE", T}, {"FILES", { {"Data/a.txt", FileOf("the parent's a")}, {"README.TXT", FileOf("the parent's README")},
                                                                       {"data/x.txt", FileOf("the parent's x")}, {"readme.txt", FileOf("the parent's readme")} }} };
        const Build::CommitResult Pr = K.Written(Pn, { { "Data/a.txt", "the parent's a" }, { "README.TXT", "the parent's README" },
                                                       { "data/x.txt", "the parent's x" }, { "readme.txt", "the parent's readme" } });
        const std::vector<std::string> Ask{ "Data/a.txt", "data/x.txt", "README.TXT", "readme.txt", "tool.txt" };
        std::set<std::string> KFolded, KLaid;
        const auto Folded = LaunchBuilt(K, Pr.Node, Ask, true, &KFolded);
        const auto Laid = LaunchBuilt(K, Pr.Node, Ask, false, &KLaid);
        CHECK_EQ(KFolded.count("MAP") && !KFolded.count("EDIT"), Fact == 0);   // files only: the chain is a map
        CHECK(Folded == Laid);
        //the builder's state of the parent: none of the four, the tool's own file
        Build::StateRoot Rt; std::string Err;
        CHECK(Build::NodeState(*K.Store, Pr.Node, &Rt, &Err));
        for (const std::string &A : Ask)
        {
            Build::StateEntry E;
            const bool InState = Build::StateReader(*K.Store, Rt).Get(A, &E);
            CHECK_EQ(InState, A == "tool.txt");
            CHECK_EQ(Laid.at(A) != "(absent)", InState);
            CHECK_EQ(Folded.at(A) != "(absent)", InState);
        }
    }
}
