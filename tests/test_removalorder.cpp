// Removals made in their turn. A gen 10 node's "path": null takes what its parents gave (MetaPackageFormat 25.3); Node10::Lower
// writes it as an EDIT of one Delete before the node's own files, and the launch makes it there: the mount hides the path in
// every layer beneath the removal (as a LEAVE hides what it leaves out), so the removing node's own files and later nodes'
// files at that path stay. Each case runs the launch's own sequence in process: the nodes read from their files, folded,
// lowered (NodeLower::LowerPlan), the content ops mounted by VidyaGodFS over a write layer as VfsMount::MountVFS mounts them,
// then every FileEdit Delete left in the plan made through that mount, in the plan's order, as the override pass makes it
// (FileEdits::ProcessFileEdits, after the mount: containerwrapper.cpp, step 10).

#include <cstring>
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

#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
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
    // The node written in canonical form, read back by the library's reader; its CID
    std::string Node(const std::string &Label, const json &N)
    {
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
std::map<std::string, std::string> Launch(Pkg &K, const std::string &Root, const std::vector<std::string> &Ask)
{
    Fold::Library Lib;
    for (const auto &[C, L] : K.Read) Lib.Nodes[C] = { &L, K.D.string() };
    const Fold::Plan P = Fold::Resolve(Lib, Root);
    CHECK(P.Error.empty());
    const json Ops = NodeLower::LowerPlan(P);
    json Layers = json::array();
    for (const auto &Op : Ops)
    {
        if (!ManifestModel::IsVfsLayer(Op.value("TYPE", std::string()))) continue;
        const json L = ManifestModel::MakeVfsSpecLayer(Op, ManifestModel::ResolveLayerSource(Op, fs::path()),
                                                       ManifestModel::NormalizeTargetPath(Op.value("TARGET", std::string())));
        if (!L.is_null()) Layers.push_back(L);
    }
    const fs::path Wl = K.D / "writelayer";
    fs::remove_all(Wl); fs::create_directories(Wl);
    json Sj = { {"mountpoint", "/m"}, {"readonly", false}, {"writelayer", Wl.string()}, {"layers", Layers} };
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
