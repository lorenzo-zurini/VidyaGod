// CidCache — a package folder's storage by CID, and a gen 10 launch mounted from it end to end.

#include <cstring>
#include "vgtest.h"
#include "cidcache.h"
#include <zstd.h>
#include "validate.h"
#include "cid.h"
#include "fold.h"
#include "manifestmodel.h"
#include "nodegraph.h"
#include "nodelower.h"
#include "layerspec.h"   // VidyaGodFS
#include "overlay.h"
#include "vfsops.h"
#include "treelayer.h"
#include "plugins/vgplugin.h"
#include "commit.h"
#include "store.h"
#include "delta3.h"
#include "storedsource.h"

#include <filesystem>
#include <fstream>
#include <zip.h>
#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

fs::path Fresh(const char *Tag)
{
    fs::path D = fs::temp_directory_path() / (std::string("vg_cidcache_") + Tag);
    fs::remove_all(D);
    fs::create_directories(D);
    return D;
}

std::string CidOf(const std::string &B)
{
    size_t At = 0;
    return Cid::OfContent([&](char *O, size_t N) { const size_t K = std::min(N, B.size() - At); std::memcpy(O, B.data() + At, K); At += K; return K; });
}

void Put(const fs::path &P, const std::string &B) { std::error_code Ec; fs::create_directories(P.parent_path(), Ec); std::ofstream(P, std::ios::binary) << B; }

void StoreZip(const fs::path &P, const std::vector<std::pair<std::string, std::string>> &Members)
{
    int E = 0;
    zip_t *Z = zip_open(P.string().c_str(), ZIP_CREATE | ZIP_TRUNCATE, &E);
    for (const auto &[N, B] : Members)
    {
        zip_source_t *S = zip_source_buffer(Z, B.data(), B.size(), 0);
        const zip_int64_t I = zip_file_add(Z, N.c_str(), S, ZIP_FL_OVERWRITE);
        zip_set_file_compression(Z, static_cast<zip_uint64_t>(I), ZIP_CM_STORE, 0);
    }
    zip_close(Z);
}

std::string ReadAll(VfsState &S, const std::string &P)
{
    OpenFile *Of = nullptr;
    if (VfsOpen(S, P, 0, Of) != 0 || !Of) return "<open failed>";
    std::string Out; std::vector<char> B(70000);
    for (uint64_t At = 0;;) { const ssize_t N = VfsRead(Of, B.data(), B.size(), At); if (N <= 0) break; Out.append(B.data(), static_cast<size_t>(N)); At += static_cast<uint64_t>(N); }
    VfsRelease(Of);
    return Out;
}

//VidyaGodFS's toy container and its VIEW description (vgfs_tests.cpp)
const char *kToyView = R"J({
  "NAME": "toy view", "ISA": 10, "MODE": "VIEW", "NAMES": "latin-1",
  "REGISTERS": { "i": 1, "n": 2, "e": 3, "k": 4, "o": 5, "l": 6 },
  "ENTRY": "@v",
  "CODE": [
    "@v",
    "assert (eq (u32be 0) 0x56573031)",
    "set n (u32 4)",
    "set i 0",
    "@next",
    "jz (lt i n) @done",
    "set e (add 8 (mul i 16))",
    "ename (u32 e) (u16 (add e 4))",
    "set k (byte (add e 6))",
    "set o (u32 (add e 8))",
    "set l (u32 (add e 12))",
    "set i (add i 1)",
    "jz (eq k 1) @notdir",
    "edir",
    "jmp @next",
    "@notdir",
    "jz (eq k 2) @notstride",
    "estride o l 4 6",
    "jmp @next",
    "@notstride",
    "jz (eq k 3) @plain",
    "epart o 2",
    "epart (add o 10) (sub l 2)",
    "efin",
    "jmp @next",
    "@plain",
    "efinish o l",
    "jmp @next",
    "@done",
    "end"
  ]
})J";
struct ToyEntry { std::string name; uint8_t kind; uint32_t off, len; };
std::vector<uint8_t> toyContent(const std::vector<ToyEntry> &E, const std::string &Data, uint32_t DataAt) {
    std::vector<uint8_t> B(8 + 16 * E.size());
    auto u32 = [&](size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) B[at + i] = (uint8_t)(v >> (8 * i)); };
    B[0] = 'V'; B[1] = 'W'; B[2] = '0'; B[3] = '1'; u32(4, (uint32_t)E.size());
    for (size_t i = 0; i < E.size(); ++i) {
        const size_t e = 8 + 16 * i;
        u32(e, (uint32_t)B.size()); B[e + 4] = (uint8_t)E[i].name.size(); B[e + 5] = 0; B[e + 6] = E[i].kind;
        u32(e + 8, E[i].off); u32(e + 12, E[i].len);
        B.insert(B.end(), E[i].name.begin(), E[i].name.end());
    }
    if (B.size() < DataAt) B.resize(DataAt);
    B.insert(B.end(), Data.begin(), Data.end());
    return B;
}

} // namespace

//A gen 10 node over its package's storage (a plain file bigger than a leaf, a STORE zip's member, a VGTREE 2 tree's
//new bytes, range and pieces) folds, takes its recipes from the cache, mounts and reads back every file exactly; the
//cache is kept and used again, and made again when a file changes (its files then no longer produced). Teeth: hash a
//member as its zip; read a range off by one; join pieces out of order; serve a stale cache after a file changed; skip
//what nothing makes without counting it.
TEST(cidcache_a_gen10_launch_mounts_every_file_from_its_packages_storage)
{
    const fs::path D = Fresh("pkg"), Cache = Fresh("cache");
    std::string Big(300000, '\0');
    for (size_t I = 0; I < Big.size(); ++I) Big[I] = static_cast<char>((I * 131) ^ (I >> 9));
    Put(D / "game.bin", Big);
    const std::string Member = "member bytes inside the zip";
    StoreZip(D / "data.zip", { {"sub/m.txt", Member}, {"sub/", ""} });
    std::string Err;
    const std::string NewB = "brand new bytes", AddB = "XYZ";
    const std::string ZNew = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(NewB.data()), NewB.size(), Err);
    const std::string ZAdd = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(AddB.data()), AddB.size(), Err);
    const std::string CBig = CidOf(Big), CMem = CidOf(Member), CNew = CidOf(NewB);
    const std::string Rng = Big.substr(1000, 5000), CRng = CidOf(Rng);
    const std::string Pcs = std::string(3, '\0') + Member.substr(7, 5) + AddB + Big.substr(299990, 10), CPcs = CidOf(Pcs);
    const std::string Table = "VGTREE 2\n"
        "new\tgame/n.txt\t" + std::to_string(NewB.size()) + "\t" + CNew + "\tadd/n.zst\n"
        "pieces\tgame/p.bin\t" + std::to_string(Pcs.size()) + "\t" + CPcs + "\tadd/p.zst\tzero 3, " + CMem + " 7..12, new 3, " + CBig + " 299990..300000\n"
        "range\tgame/r.bin\t5000\t" + CRng + "\t" + CBig + "\t1000..6000\n";
    StoreZip(D / "patch.vgtz", { {"TREE.txt", Table}, {"add/n.zst", ZNew}, {"add/p.zst", ZAdd} });
    const json N = { {"LABEL", "Game"}, {"FILES", {
        {"%GameDir%/game.bin", json::array({ Big.size(), CBig })}, {"%GameDir%/data/m.txt", json::array({ Member.size(), CMem })},
        {"%GameDir%/n.txt", json::array({ NewB.size(), CNew })}, {"%GameDir%/p.bin", json::array({ Pcs.size(), CPcs })},
        {"%GameDir%/r.bin", json::array({ 5000, CRng })}, {"%GameDir%/lost.bin", json::array({ 4, "bafkreinothingmakesthis" })} }},
        {"EXEC", { {"Game", { {"HOST", "win32"}, {"EXE", "%GameDir%/game.bin"} }} }} };
    Put(D / "Game.json", N.dump());
    json L;
    CHECK(NodeGraph::ReadTreeJsonBounded(D / "Game.json", L));
    const std::string NodeCid = L["GEN10"]["CID"].get<std::string>();
    Fold::Library Lib; Lib.Nodes[NodeCid] = { &L, D.string() };
    const Fold::Plan P = Fold::Resolve(Lib, NodeCid);
    const auto Ops = NodeLower::ContentOps(P);
    CHECK_EQ(Ops.size(), (size_t)1);
    if (Ops.size() != 1) return;
    json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ ManifestModel::MakeVfsSpecLayer(Ops[0].second, (D / "Game.json").string(), "G") })} };
    CHECK_EQ(CidCache::UseRecipes(Sj, Cache), (size_t)1);                   // lost.bin: nothing makes it
    const std::string Rec = Sj["layers"][0]["source"].get<std::string>();
    CHECK(fs::exists(Rec));
    {
        Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
        CHECK(ReadAll(S, "G/game.bin") == Big);
        CHECK_EQ(ReadAll(S, "G/data/m.txt"), Member);
        CHECK_EQ(ReadAll(S, "G/n.txt"), NewB);
        CHECK(ReadAll(S, "G/r.bin") == Rng);
        CHECK(ReadAll(S, "G/p.bin") == Pcs);
        CHECK_EQ(ReadAll(S, "G/lost.bin"), std::string());
    }
    //the cache is kept: a second launch hashes nothing (its recipes file is the same one)
    const auto Folder = CidCache::Folder(D, Cache / "cids");
    CHECK(std::any_of(Folder.begin(), Folder.end(), [&](const CidCache::Produced &X) { return X.Cid == CMem && X.Recipe["kind"] == "zipmember"; }));
    CHECK(!std::any_of(Folder.begin(), Folder.end(), [&](const CidCache::Produced &X) { return X.Cid == CidOf(""); }));   // (a folder entry is no file)
    { json S2 = Sj; S2["layers"][0]["source"] = ""; CidCache::UseRecipes(S2, Cache); CHECK_EQ(S2["layers"][0]["source"], json(Rec)); }
    //a storage file changes: the cache sees it, and what it no longer makes is missing
    fs::last_write_time(D / "game.bin", fs::last_write_time(D / "game.bin") + std::chrono::seconds(5));
    Big[0] ^= 1; Put(D / "game.bin", Big);
    fs::last_write_time(D / "game.bin", fs::last_write_time(D / "game.bin") + std::chrono::seconds(10));
    { json S3 = Sj; S3["layers"][0]["source"] = ""; CHECK_EQ(CidCache::UseRecipes(S3, Cache), (size_t)4); }   // game.bin, r.bin, p.bin, lost.bin
    fs::remove_all(D); fs::remove_all(Cache);
}

//DECISION 29, the launch end to end: a chain of versions the builder made (each a diff of its parent, every tree its
//version's whole map) under a node that takes the last of them and adds what to run (as Minecraft's playable versions
//take their content's chain): the composition mounts the chain as ONE map layer, its older versions never read (the
//library holds only the top two: a chain walk would miss them), and every file reads back, the last version's, a file
//removed on the way gone. A tree that maps another node, or none, is composed through its chain as before. Teeth: a map
//layer per version (the chain read), the probe ignoring the node's CID, a map layer serving every root's files, the files
//of an older version.
TEST(a_gen10_chain_of_files_only_mounts_as_one_map_layer)
{
    const fs::path D = Fresh("mapchain"), W = Fresh("mapchainwork");
    auto Store = Build::Table::Open((W / "store").string());
    std::map<std::string, std::string> Fs;
    for (int I = 0; I < 40; ++I) Fs["data/f" + std::to_string(10 + I) + ".bin"] = std::string(3000 + I, static_cast<char>('a' + I % 26)) + std::to_string(I * 7919);
    std::string Prev;
    std::vector<std::string> Nodes;
    for (int V = 0; V < 3; ++V)
    {
        if (V == 1) { Fs["data/f12.bin"] += "changed"; Fs.erase("data/f13.bin"); }
        if (V == 2) { Fs["data/f14.bin"] = "a new body"; Fs["more/added.txt"] = "added in the last version"; }
        const fs::path Src = W / ("src" + std::to_string(V));
        for (const auto &[K, B] : Fs) Put(Src / K, B);
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = (W / "cache").string(); O.FlatCache = (W / "flat").string();
        Build::CommitResult R;
        std::string Err;
        CHECK(Build::CommitFolder(Src.string(), D.string(), "v" + std::to_string(V), Store.get(), &R, &Err, O));
        CHECK(Err.empty());
        Prev = R.Node;
        Nodes.push_back(R.NodeCid);
        bool Plain = false; std::string Mc;
        CHECK(delta3::HasMap(R.Unit, &Mc, &Plain) && Mc == R.NodeCid && Plain);
    }
    const json Top = { {"LABEL", "Play"}, {"TAKE", { {Nodes[2], true} }}, {"EXEC", { {"Game", { {"HOST", "linux"}, {"EXE", "data/f10.bin"} }} }} };
    Put(D / "Play.json", Top.dump());
    json LT, L2;
    CHECK(NodeGraph::ReadTreeJsonBounded(D / "Play.json", LT));
    CHECK(NodeGraph::ReadTreeJsonBounded(D / "v2.json", L2));
    const std::string TopCid = LT["GEN10"]["CID"].get<std::string>();
    Fold::Library Lib;
    Lib.Nodes[TopCid] = { &LT, D.string() };
    Lib.Nodes[Nodes[2]] = { &L2, D.string() };
    // (the chain's nodes are in the library, as a package's always are: they are asked whether the chain is plain, the
    // map's own word being a peer's; their file lists are still not composed, the map stands for them)
    json L0, L1;
    CHECK(NodeGraph::ReadTreeJsonBounded(D / "v0.json", L0));
    CHECK(NodeGraph::ReadTreeJsonBounded(D / "v1.json", L1));
    Lib.Nodes[Nodes[0]] = { &L0, D.string() };
    Lib.Nodes[Nodes[1]] = { &L1, D.string() };
    const Fold::Plan P = Fold::Resolve(Lib, TopCid);
    CHECK(P.Error.empty());
    const auto Ops = NodeLower::ContentOps(P);
    CHECK_EQ(Ops.size(), (size_t)1);
    if (Ops.size() != 1) { fs::remove_all(D); fs::remove_all(W); return; }
    CHECK_EQ(Ops[0].second["TYPE"], json("VFSMapLayer"));
    CHECK_EQ(Ops[0].second["MAP"]["NODE"], json(Nodes[2]));
    const json L = ManifestModel::MakeVfsSpecLayer(Ops[0].second, (D / "v2.json").string(), "G");
    CHECK_EQ(L["type"], json("map"));
    CHECK_EQ(L["cid"], json(Nodes[2]));
    std::string Err;
    {
        json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ L })} };
        Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
        size_t Right = 0;
        for (const auto &[K, B] : Fs) Right += ReadAll(S, "G/" + K) == B;
        CHECK_EQ(Right, Fs.size());
        CHECK_EQ(ReadAll(S, "G/data/f13.bin"), std::string("<open failed>"));   // (removed in v1: no such file)
    }
    //no map for this node (its tree gone): composed through its chain, which the library must then hold
    fs::rename(D / "v2.vgtz", W / "v2.vgtz.away");
    const Fold::Plan P2 = Fold::Resolve(Lib, TopCid);
    bool Mapped = false;
    // (its parent, whose delta is here, may still stand as its own map under it: what must not be mapped is v2)
    for (const auto &O : NodeLower::ContentOps(P2)) if (O.second["TYPE"] == json("VFSMapLayer") && O.second["MAP"]["NODE"] == json(Nodes[2])) Mapped = true;
    CHECK(!Mapped);
    //a tree that maps another node (v1's, under v2's name): not trusted for v2
    fs::copy_file(D / "v1.vgtz", D / "v2.vgtz");
    const Fold::Plan P3 = Fold::Resolve(Lib, TopCid);
    Mapped = false;
    for (const auto &O : NodeLower::ContentOps(P3)) if (O.second["TYPE"] == json("VFSMapLayer") && O.second["MAP"]["NODE"] == json(Nodes[2])) Mapped = true;
    CHECK(!Mapped);
    fs::remove_all(D); fs::remove_all(W);
}

//Decision 29's map stands in for a chain only where the composition reads nothing else of it. A launch taking the last
//version and, through another node, an older one of the same chain (a mod made for it): the chain is shared, so it is
//composed as before (the history rule: the older version's files never cover the newer's), and the result serves the
//newer bytes. A chain whose oldest tree is gone from this machine: no map either (the launch reads its chain, or
//refuses; never a game with files missing). Teeth: map a shared chain; take a map whose trees are not all here.
TEST(a_map_stands_in_only_for_a_private_complete_chain)
{
    const fs::path D = Fresh("mapshared"), W = Fresh("mapsharedwork");
    auto Store = Build::Table::Open((W / "store").string());
    std::map<std::string, std::string> Fs;
    for (int I = 0; I < 12; ++I) Fs["data/f" + std::to_string(10 + I) + ".bin"] = std::string(2000 + I, static_cast<char>('k' + I % 9)) + std::to_string(I * 31);
    std::string Prev;
    std::vector<std::string> Nodes;
    std::map<std::string, std::string> Last;
    for (int V = 0; V < 3; ++V)
    {
        if (V > 0) Fs["data/f11.bin"] = "version " + std::to_string(V);
        const fs::path Src = W / ("src" + std::to_string(V));
        for (const auto &[K, B] : Fs) Put(Src / K, B);
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = (W / "cache").string(); O.FlatCache = (W / "flat").string();
        Build::CommitResult R;
        std::string Err;
        CHECK(Build::CommitFolder(Src.string(), D.string(), "v" + std::to_string(V), Store.get(), &R, &Err, O));
        Prev = R.Node;
        Nodes.push_back(R.NodeCid);
    }
    Last = Fs;
    std::map<std::string, json> Ls;
    Fold::Library Lib;
    for (int V = 0; V < 3; ++V) { CHECK(NodeGraph::ReadTreeJsonBounded(D / ("v" + std::to_string(V) + ".json"), Ls[Nodes[V]])); Lib.Nodes[Nodes[V]] = { &Ls[Nodes[V]], D.string() }; }
    const json Mod = { {"LABEL", "Mod"}, {"TAKE", { {Nodes[1], true} }}, {"FILES", { {"mod/m.txt", json::array({ 3, CidOf("abc") })} }} };
    Put(D / "Mod.json", Mod.dump());
    json LM; CHECK(NodeGraph::ReadTreeJsonBounded(D / "Mod.json", LM));
    const std::string ModCid = LM["GEN10"]["CID"].get<std::string>();
    Lib.Nodes[ModCid] = { &LM, D.string() };
    const json Top = { {"LABEL", "Play"}, {"TAKE", { {Nodes[2], true}, {ModCid, true} }} };
    Put(D / "Play.json", Top.dump());
    json LT; CHECK(NodeGraph::ReadTreeJsonBounded(D / "Play.json", LT));
    const std::string TopCid = LT["GEN10"]["CID"].get<std::string>();
    Lib.Nodes[TopCid] = { &LT, D.string() };
    {
        const Fold::Plan P = Fold::Resolve(Lib, TopCid);
        CHECK(P.Error.empty());
        size_t Shared = 0;                                                   // (v2's chain is shared with Mod's, v1 reached two
        for (const auto &O : NodeLower::ContentOps(P))                       // ways: neither stands as a map; v0, below v1 only,
            if (O.second["TYPE"] == json("VFSMapLayer") && (O.second["MAP"]["NODE"] == json(Nodes[2]) || O.second["MAP"]["NODE"] == json(Nodes[1]))) ++Shared;
        CHECK_EQ(Shared, (size_t)0);                                         // may: it is its own files, in its own place)
    }
    //alone, the same chain is mapped; with its oldest tree gone, it is not
    {
        //(a WHEN naming the chain's oldest node: present, though the map stands in for its chain)
        const json Solo = { {"LABEL", "Solo"}, {"TAKE", { {Nodes[2], true} }}, {"WHEN", { {Nodes[0], { {"FILES", { {"when/ok.txt", json::array({ 3, CidOf("yes") })} }} }} }} };
        Put(D / "Solo.json", Solo.dump());
        json LS; CHECK(NodeGraph::ReadTreeJsonBounded(D / "Solo.json", LS));
        const std::string SoloCid = LS["GEN10"]["CID"].get<std::string>();
        Lib.Nodes[SoloCid] = { &LS, D.string() };
        auto Mapped = [&]() { size_t M = 0; for (const auto &O : NodeLower::ContentOps(Fold::Resolve(Lib, SoloCid))) M += O.second["TYPE"] == json("VFSMapLayer"); return M; };
        CHECK_EQ(Mapped(), (size_t)1);
        {
            size_t Gated = 0;                                                // (the WHEN subtree's list mounts: v0 counts as there)
            for (const auto &O : NodeLower::ContentOps(Fold::Resolve(Lib, SoloCid))) if (O.second["TYPE"] == json("VFSCidsLayer") && O.second["CIDS"]["SUB"] == json(0)) ++Gated;
            CHECK_EQ(Gated, (size_t)1);
        }
        std::string Why;
        CHECK(delta3::Complete((D / "v2.vgtz").string(), Nodes[2], Why));
        fs::rename(D / "v0.vgtz", W / "v0.away");
        CHECK(!delta3::Complete((D / "v2.vgtz").string(), Nodes[2], Why) && !Why.empty());
        CHECK_EQ(Mapped(), (size_t)0);
    }
    fs::remove_all(D); fs::remove_all(W);
}
//A delta from a peer whose record does not read: a number that is none or past any size, a range that does not add up or
//runs past its source, a path climbing out, entries out of order, a plugin's name where a capability goes, a head that
//does not end. Each is an error when it is listed, flattened or read, nothing thrown. Teeth: parse with std::stoull
//outside a try (the adversary's 12-21 review: one such line ended the FUSE process).
TEST(a_delta_that_does_not_read_is_an_error_never_an_exception)
{
    const fs::path D = Fresh("maphostile");
    std::string Err;
    const std::string New = delta3::Seekable({ "0123456789" });
    auto Delta = [&](const std::string &Record) {
        StoreZip(D / "a.vgtz", { {delta3::kRecord, delta3::Compress(Record)}, {delta3::kNew, New} });
        return (D / "a.vgtz").string();
    };
    const std::string Head = "VGDELTA 3\nnode\tbafkreinode\nplain\nroot\n\n";
    {   //the good one, to be sure the others fail for what is wrong with them
        const std::string T = Delta(Head + "f.bin\t=\tnew\t0..4\n");
        std::vector<delta3::Listed> Es; CHECK(delta3::List(T, "bafkreinode", Es, Err) && Es.size() == 1);
        delta3::Reader Rd;
        if (Es.size() == 1) { auto B = Rd.openListed(Es[0], Err); std::string G(4, '\0'); CHECK(B && B->preadAll(G.data(), 4, 0) && G == "0123"); }
    }
    for (const char *Line : { "f.bin\t=\tzz\t0..4\n", "f.bin\t=\tnew\t0..x\n", "f.bin\t=\tnew\t4..4\n", "f.bin\t=\t7\t0..4\n", "f.bin\t=\tnew\t0..3\textra\n", "f.bin\t=\tnew\t0..99999999999999999999\n",
                              "f.bin\t=\tZIP\tf.bin#ZIP\tf.bin#ZIP#rec\n", "f.bin\t=\tZIP/4\tx\tf.bin#ZIP\tf.bin#ZIP#rec\n", "f.bin\tfour\tbafkreif\t=\tnew\t0..4\n", "../f.bin\t=\tnew\t0..4\n", "/f.bin\t=\tnew\t0..4\n",
                              "f.bin\t->\t\n", "f.bin\t=\tnew\t0..4", "f.bin\t=\t/g.bin\t0..4\n", "f.bin\t=\t./g.bin\t0..4\n" })
    {   //a line that does not read, names a source it does not have, or climbs out of the anchor
        const std::string T = Delta(Head + Line);
        std::vector<delta3::Listed> Es;
        Err.clear();
        CHECK(!delta3::List(T, "", Es, Err) && !Err.empty());
        delta3::Reader Rd; std::string E2;
        CHECK(Rd.flatten(T, E2) == nullptr && !E2.empty());
    }
    {   //a range past the end of the new bytes: the version lists, the read fails
        const std::string T = Delta(Head + "f.bin\t=\tnew\t0..99\n");
        delta3::Reader Rd; std::string E2;
        const auto Fm = Rd.flatten(T, E2);
        CHECK(Fm != nullptr);
        if (Fm) { const auto B = Rd.openFlat(Fm, "f.bin", E2); std::string G(99, '\0'); CHECK(B && !B->preadAll(G.data(), G.size(), 0)); }
    }
    for (const char *H2 : { "VGDELTA 2\nnode\tbafkreinode\n\n", "VGDELTA 3\nnode\tnot a cid\n\n", "VGDELTA 3\nnode\tbafkreinode\n", "VGDELTA 3\nnode\tbafkreinode\nplugin\tZIP\t4\n\n",
                            "VGDELTA 3\nnode\tbafkreinode\nbase\tfile\tbafkreidisc\tten\n\n", "VGDELTA 3\nnode\tbafkreinode\nbase\tnode\tbafkreia\nbase\tnode\tbafkreib\n\n" })
    {   //another version, a node that is no CID, a head that does not end, a plugin named, a size that is none, two bases
        const std::string T = Delta(std::string(H2) + "f.bin\t=\tnew\t0..4\n");
        std::vector<delta3::Listed> Es;
        Err.clear();
        CHECK(!delta3::List(T, "", Es, Err) && !Err.empty());
        delta3::Reader Rd; std::string E2;
        CHECK(Rd.openByRecord(T, "f.bin", E2) == nullptr && !E2.empty());
    }
    fs::remove_all(D);
}
//A version is complete only when every delta down its chain is here, however many deltas away: A is over B, B over C,
//and A's file is C's new bytes. With C gone, A is not complete (a launch refuses), though A and B are both there. And
//C's storage must be node C's delta: a file beside them that is another node's is not taken, whatever it is called.
//Teeth (the adversary's 12-21 verify): look only at the delta itself, not at what it starts from.
TEST(a_version_is_complete_only_with_every_delta_down_its_chain)
{
    const fs::path D = Fresh("mapdeep");
    std::string Err;
    auto C = [&](const std::string &Node) {
        StoreZip(D / "C.vgtz", { {delta3::kRecord, delta3::Compress("VGDELTA 3\nnode\t" + Node + "\n\nf.bin\t=\tnew\t0..4\n")}, {delta3::kNew, delta3::Seekable({ "WXYZ" })} });
    };
    C("bafkreic");
    StoreZip(D / "B.vgtz", { {delta3::kRecord, delta3::Compress("VGDELTA 3\nnode\tbafkreib\nbase\tnode\tbafkreic\n\n")} });
    StoreZip(D / "A.vgtz", { {delta3::kRecord, delta3::Compress("VGDELTA 3\nnode\tbafkreia\nbase\tnode\tbafkreib\nplain\nroot\n\n")} });
    std::string Why;
    CHECK(delta3::Complete((D / "A.vgtz").string(), "bafkreia", Why));
    std::vector<delta3::Listed> Ls;
    CHECK(delta3::List((D / "A.vgtz").string(), "bafkreia", Ls, Err) && Ls.size() == 1);
    if (Ls.size() == 1)
    {
        delta3::Reader Rd; auto B = Rd.openListed(Ls[0], Err); std::string G(4, '\0');
        CHECK(B && B->preadAll(G.data(), 4, 0) && G == "WXYZ");         // (A's file: its base's base's new bytes)
        auto R = Rd.openByRecord((D / "A.vgtz").string(), "f.bin", Err, "bafkreia"); std::string G2(4, '\0');
        CHECK(R && R->preadAll(G2.data(), 4, 0) && G2 == "WXYZ");       // (and by the walk)
    }
    C("bafkreix");
    CHECK(!delta3::Complete((D / "A.vgtz").string(), "bafkreia", Why) && Why.find("bafkreic") != std::string::npos);
    if (Ls.size() == 1) { delta3::Reader Rd; std::string E2; CHECK(Rd.openListed(Ls[0], E2) == nullptr && E2.find("bafkreic") != std::string::npos); }
    C("bafkreic");
    fs::remove(D / "C.vgtz");
    CHECK(!delta3::Complete((D / "A.vgtz").string(), "bafkreia", Why) && Why.find("no storage of node bafkreic") != std::string::npos);
    fs::remove_all(D);
}

//A node with files under "" and under a %variable% folder mounts as one map layer per root, each serving its own root's
//files only (by the root's number: the order its files, in path order, first name them), read through the map the mount
//makes of the delta's records when it starts (decision 39). Teeth: a layer serving every root's files; a range off by one.
TEST(a_map_layer_serves_its_own_roots_files)
{
    const fs::path D = Fresh("maproots");
    std::string Err;
    StoreZip(D / "n.vgtz", { {delta3::kRecord, delta3::Compress("VGDELTA 3\nnode\tbafkreinode\nplain\nroot\t%GameDir%\nroot\n\n%GameDir%/b.txt\t=\tnew\t8..20\na.txt\t=\tnew\t0..8\n")},
                             {delta3::kNew, delta3::Seekable({ "AAAAAAAABBBBBBBBBBBB" })} });
    std::vector<delta3::Listed> Ls;
    bool Plain = false;
    CHECK(delta3::HasMap((D / "n.vgtz").string(), nullptr, &Plain) && Plain);
    CHECK(delta3::List((D / "n.vgtz").string(), "bafkreinode", Ls, Err) && delta3::Roots(Ls) == std::vector<std::string>({ "%GameDir%", "" }));
    json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({
        { {"type", "map"}, {"source", (D / "n.vgtz").string()}, {"cid", "bafkreinode"}, {"part", 1}, {"target", "R0"} },
        { {"type", "map"}, {"source", (D / "n.vgtz").string()}, {"cid", "bafkreinode"}, {"part", 0}, {"target", "R1"} } })} };
    Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
    CHECK_EQ(ReadAll(S, "R0/a.txt"), std::string("AAAAAAAA"));
    CHECK_EQ(ReadAll(S, "R1/b.txt"), std::string("BBBBBBBBBBBB"));
    CHECK_EQ(ReadAll(S, "R0/b.txt"), std::string("<open failed>"));
    CHECK_EQ(ReadAll(S, "R1/a.txt"), std::string("<open failed>"));
    // a node's own listed files, each by its number in the node's delta: no recipes file, nothing looked up by CID
    json Cj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({
        { {"type", "cids"}, {"source", ""}, {"target", "G"}, {"delta", (D / "n.vgtz").string()}, {"deltaNode", "bafkreinode"},
          {"files", json::array({ json::array({ "a.txt", 8, "bafkreia", 1, "a.txt" }), json::array({ "sub/b.txt", 12, "bafkreib", 0, "%GameDir%/b.txt" }) })} } })} };
    Spec Cp; CHECK(ParseSpecText(Cj.dump(), Cp, Err)); VfsState S2; CHECK(S2.Init(Cp, Err));
    CHECK_EQ(ReadAll(S2, "G/a.txt"), std::string("AAAAAAAA"));
    CHECK_EQ(ReadAll(S2, "G/sub/b.txt"), std::string("BBBBBBBBBBBB"));
    fs::remove_all(D);
}

//An `open` line: a plain file of the folder read through a VIEW description, each file it lists made of ranges of it
//(one extent: a range; several: pieces), kept until the opened file changes. Teeth: list a folder as a file; join a
//two-part file's parts out of order; keep the members after the opened file changed.
TEST(cidcache_an_open_line_makes_the_files_a_plain_file_holds)
{
    const fs::path D = Fresh("open"), Cache = Fresh("opencache");
    const auto Img = toyContent({ {"d", 1, 0, 0}, {"d/a.txt", 0, 200, 5}, {"b.bin", 3, 205, 6} }, "HELLOWORLD0123456789", 200);
    const std::string Disc(Img.begin(), Img.end());
    Put(D / "disc.img", Disc);
    const std::string CDisc = CidOf(Disc), CA = CidOf("HELLO"), CB = CidOf("WO5678");
    StoreZip(D / "disc.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tTOY\tvmdesc\t1\tdesc/TOY.json\nopen\t" + CDisc + "\tTOY\n"}, {"desc/TOY.json", kToyView} });
    const auto F = CidCache::Folder(D, Cache);
    const auto Find = [&](const std::string &C) -> const CidCache::Produced * { for (const auto &X : F) if (X.Cid == C) return &X; return nullptr; };
    CHECK(Find(CA) && Find(CA)->Recipe["kind"] == "range" && Find(CA)->Recipe["a"] == 200 && Find(CA)->Recipe["b"] == 205);
    CHECK(Find(CB) && Find(CB)->Recipe["kind"] == "pieces" && Find(CB)->Recipe["pieces"].size() == 2);
    std::set<std::string> Missing;
    const nlohmann::json R = CidCache::Recipes({ D }, { CA, CB }, Cache, Missing);
    CHECK(Missing.empty());
    CHECK(R.contains(CDisc));                                                 // what they are made of comes too
    //mounted: the bytes
    { const fs::path RF = D / "r.json"; Put(RF, R.dump());
      json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ { {"type", "cids"}, {"source", RF.string()}, {"target", "G"},
                  {"files", json::array({ json::array({ "a.txt", 5, CA }), json::array({ "b.bin", 6, CB }) })} } })} };
      std::string Err; Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
      CHECK_EQ(ReadAll(S, "G/a.txt"), std::string("HELLO"));
      CHECK_EQ(ReadAll(S, "G/b.bin"), std::string("WO5678")); }
    //the opened file changes: the open line names a CID no file of the folder has any more, so nothing comes of it
    std::string Disc2 = Disc; Disc2[200] = 'J'; Put(D / "disc.img", Disc2);
    const auto F2 = CidCache::Folder(D, Cache);
    CHECK(!std::any_of(F2.begin(), F2.end(), [&](const CidCache::Produced &X) { return X.Cid == CidOf("JELLO") || X.Cid == CA; }));
    //…and a tree naming the new one opens it
    StoreZip(D / "disc.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tTOY\tvmdesc\t1\tdesc/TOY.json\nopen\t" + CidOf(Disc2) + "\tTOY\n"}, {"desc/TOY.json", kToyView} });
    const auto F3 = CidCache::Folder(D, Cache);
    CHECK(std::any_of(F3.begin(), F3.end(), [&](const CidCache::Produced &X) { return X.Cid == CidOf("JELLO"); }));
    fs::remove_all(D); fs::remove_all(Cache);
}

//A disc made from storage (Vagrant Story: its .bin decoded by CDSECTOR from its .content; here a tree's new line) that a
//view lists as ONE whole member (a one-track cue: the track's .bin is the whole disc) and a plugin opens beside it. The
//whole member is the opened file itself, no recipe of it: kept as a range of itself it made the plugin's open of the
//disc fail ("go round in a ring") once the view's record was cached, and that failure was cached for good. Teeth: keep
//the self range; let an older record's self range into the open's recipes; reuse a failed open whatever the build.
TEST(cidcache_a_member_that_is_its_whole_opened_file_is_no_recipe_of_it)
{
    const fs::path D = Fresh("selfopen"), Cache = Fresh("selfopencache");
    const auto Img = toyContent({ {"d", 1, 0, 0}, {"d/a.txt", 0, 200, 5}, {"b.bin", 3, 205, 6} }, "HELLOWORLD0123456789", 200);
    const std::string Disc(Img.begin(), Img.end()), CDisc = CidOf(Disc), CA = CidOf("HELLO");
    std::string Err;
    const std::string ZDisc = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(Disc.data()), Disc.size(), Err);
    const std::string Whole = std::string(R"J({"NAME": "whole", "ISA": 10, "MODE": "VIEW", "NAMES": "utf-8", "ENTRY": "@v", "CODE": ["@v", "echar 119", "efinish 0 )J")
                              + std::to_string(Disc.size()) + R"J(", "end"]})J";
    const std::string NewLine = "new\tdisc.img\t" + std::to_string(Disc.size()) + "\t" + CDisc + "\tadd/d.zst\n";
    const auto Has = [&](const std::vector<CidCache::Produced> &F, const std::string &C, const char *Kind) {
        return std::any_of(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == C && X.Recipe.value("kind", std::string()) == Kind; }); };
    //the whole-file view alone first: the disc is no range of itself
    StoreZip(D / "disc.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tW\tvmdesc\t1\tdesc/W.json\nopen\t" + CDisc + "\tW\n" + NewLine}, {"desc/W.json", Whole}, {"add/d.zst", ZDisc} });
    const auto F1 = CidCache::Folder(D, Cache);
    CHECK(Has(F1, CDisc, "new"));
    CHECK(!Has(F1, CDisc, "range"));
    //…then the plugin's open beside it, the view's record cached: the disc's files come
    const std::string Both = "VGTREE 2\nenc\tW\tvmdesc\t1\tdesc/W.json\nenc\tTOY\tvmdesc\t1\tdesc/TOY.json\nopen\t" + CDisc + "\tW\nopen\t" + CDisc + "\tTOY\n" + NewLine;
    StoreZip(D / "disc.vgtz", { {"TREE.txt", Both}, {"desc/W.json", Whole}, {"desc/TOY.json", kToyView}, {"add/d.zst", ZDisc} });
    const auto F2 = CidCache::Folder(D, Cache);
    CHECK(Has(F2, CA, "range"));
    //an older build's records: the view's self range kept, and the open that failed over it. Both mended by this build
    fs::path CF; json C;                                                     // (the folder's record, not checked.json)
    for (const auto &E : fs::recursive_directory_iterator(Cache))
        if (E.is_regular_file() && E.path().extension() == ".json")
        { json J = json::parse(std::ifstream(E.path(), std::ios::binary), nullptr, false); if (J.is_object() && J.contains("files")) { CF = E.path(); C = std::move(J); } }
    CHECK(!CF.empty());
    size_t Edited = 0;
    C["judge"] = "an older build";
    for (auto &[K, Rec] : C["files"].items())
    {
        if (K.rfind("\x01open ", 0) != 0) continue;
        //(both opens are vmdesc 1: the toy view's record is the one that makes the toy's files)
        const bool Toy = Rec.contains("produced") && std::any_of(Rec["produced"].begin(), Rec["produced"].end(), [&](const json &X) { return X[0] == CA; });
        if (!Toy) { Rec["produced"].push_back(json::array({ CDisc, { {"kind", "range"}, {"size", Disc.size()}, {"src", CDisc}, {"a", 0}, {"b", Disc.size()} }, 1 })); ++Edited; }
        else { Rec["produced"] = json::array(); Rec["error"] = "the recipes of " + CDisc + " go round in a ring"; Rec["judge"] = "an older build"; ++Edited; }
    }
    CHECK_EQ(Edited, size_t(2));
    Put(CF, C.dump());
    const auto F3 = CidCache::Folder(D, Cache);
    CHECK(Has(F3, CA, "range"));
    fs::remove_all(D); fs::remove_all(Cache);
}

//An `open` line's VIEW that WRITES bytes of its own into a file (a cue sheet from a disc's table of contents, never
//stored): the cache keeps it as a member of the view (made by the view each time), and the mount reads it. Teeth: skip
//written files (as before); write the view's own bytes after the viewed ones; name the view's source wrong; leave its
//side inputs out of its recipes; name its tree instead of carrying its description; open only the first of joined
//files (a disc's later tracks); name a joined member's pieces by the whole instead of each file.
TEST(cidcache_an_open_lines_view_makes_the_files_it_writes)
{
    const fs::path D = Fresh("openw"), Cache = Fresh("openwcache");
    const std::string Disc = std::string(200, '\0') + "HELLOWORLD";
    Put(D / "disc.img", Disc);
    const std::string Desc = R"J({"NAME": "w", "ISA": 10, "MODE": "VIEW", "NAMES": "utf-8", "TABLES": {"hdr": [67, 85, 69, 58]}, "ENTRY": "@v",
        "CODE": ["@v", "echar 120", "wtab hdr", "epart 200 5", "efin", "echar 121", "efinish 205 5", "end"]})J";
    const std::string CDisc = CidOf(Disc), CX = CidOf("CUE:HELLO"), CY = CidOf("WORLD");
    StoreZip(D / "disc.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tW\tvmdesc\t1\tdesc/W.json\nopen\t" + CDisc + "\tW\n"}, {"desc/W.json", Desc} });
    const auto F = CidCache::Folder(D, Cache);
    const auto Find = [&](const std::string &C) -> const CidCache::Produced * { for (const auto &X : F) if (X.Cid == C) return &X; return nullptr; };
    CHECK(Find(CY) && Find(CY)->Recipe["kind"] == "range");
    CHECK(Find(CX) && Find(CX)->Recipe["kind"] == "view" && Find(CX)->Recipe["path"] == "x" && Find(CX)->Recipe["src"] == CDisc && Find(CX)->State == 1);
    std::set<std::string> Missing;
    const nlohmann::json R = CidCache::Recipes({ D }, { CX, CY }, Cache, Missing);
    CHECK(Missing.empty());
    CHECK(R.contains(CDisc));                                                 // what the view reads comes too
    { const fs::path RF = D / "r.json"; Put(RF, R.dump());
      json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ { {"type", "cids"}, {"source", RF.string()}, {"target", "G"},
                  {"files", json::array({ json::array({ "x.cue", 9, CX }), json::array({ "y", 5, CY }) })} } })} };
      std::string Err; Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
      CHECK_EQ(ReadAll(S, "G/x.cue"), std::string("CUE:HELLO"));
      CHECK_EQ(ReadAll(S, "G/y"), std::string("WORLD")); }
    //a view reading a side input: the side comes with its recipes (Deps), and the view is given it
    const std::string Sided = R"J({"NAME": "s", "ISA": 10, "MODE": "VIEW", "NAMES": "utf-8", "SIDES": 2, "REGISTERS": {"x": 1}, "ENTRY": "@v",
        "CODE": ["@v", "echar 115", "set x (sbyte 1 0)", "wbyte x", "epart 200 2", "efin", "end"]})J";
    Put(D / "side.bin", "!");
    const std::string CSide = CidOf("!"), CS = CidOf("!HE");
    StoreZip(D / "disc.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tS\tvmdesc\t1\tdesc/S.json\nopen\t" + CDisc + "," + CSide + "\tS\n"}, {"desc/S.json", Sided} });
    const auto F2 = CidCache::Folder(D, Cache);
    CHECK(std::any_of(F2.begin(), F2.end(), [&](const CidCache::Produced &X) { return X.Cid == CS && X.Recipe["kind"] == "view" && X.Recipe["sides"] == json::array({ CSide }); }));
    { std::set<std::string> M2;
      const nlohmann::json R2 = CidCache::Recipes({ D }, { CS }, Cache, M2);
      CHECK(M2.empty()); CHECK(R2.contains(CSide)); CHECK(R2.contains(CDisc));
      const fs::path RF = D / "r2.json"; Put(RF, R2.dump());
      json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ { {"type", "cids"}, {"source", RF.string()}, {"target", "G"},
                  {"files", json::array({ json::array({ "s", 3, CS }) })} } })} };
      std::string Err; Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
      CHECK_EQ(ReadAll(S, "G/s"), std::string("!HE")); }
    //several files joined in order (a disc's tracks): `open A+B`, a member across the join made of pieces of each by its
    //own CID, a written member's recipe naming them all (srcs)
    { const fs::path D2 = Fresh("openj"), C2 = Fresh("openjcache");
      Put(D2 / "t1.bin", std::string(200, '\0') + "HELLO"); Put(D2 / "t2.bin", "WORLD");
      const std::string CT1 = CidOf(std::string(200, '\0') + "HELLO"), CT2 = CidOf("WORLD");
      const std::string Jd = R"J({"NAME": "j", "ISA": 10, "MODE": "VIEW", "NAMES": "utf-8", "TABLES": {"hdr": [67, 85, 69, 58]}, "ENTRY": "@v",
          "CODE": ["@v", "echar 120", "wtab hdr", "epart 200 7", "efin", "echar 121", "efinish 202 6", "end"]})J";
      StoreZip(D2 / "j.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tJ\tvmdesc\t1\tdesc/J.json\nopen\t" + CT1 + "+" + CT2 + "\tJ\n"}, {"desc/J.json", Jd} });
      const auto F4 = CidCache::Folder(D2, C2);
      const auto Find4 = [&](const std::string &C) -> const CidCache::Produced * { for (const auto &X : F4) if (X.Cid == C) return &X; return nullptr; };
      const std::string CY4 = CidOf("LLOWOR"), CX4 = CidOf("CUE:HELLOWO");
      CHECK(Find4(CY4) && Find4(CY4)->Recipe["kind"] == "pieces" && Find4(CY4)->Recipe["pieces"] == json::array({ json::array({ CT1, 202, 205 }), json::array({ CT2, 0, 3 }) }));
      CHECK(Find4(CX4) && Find4(CX4)->Recipe["kind"] == "view" && Find4(CX4)->Recipe["srcs"] == json::array({ CT1, CT2 }) && !Find4(CX4)->Recipe.contains("src"));
      std::set<std::string> M4;
      const nlohmann::json R4 = CidCache::Recipes({ D2 }, { CX4, CY4 }, C2, M4);
      CHECK(M4.empty()); CHECK(R4.contains(CT1)); CHECK(R4.contains(CT2));
      const fs::path RF = D2 / "r.json"; Put(RF, R4.dump());
      json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ { {"type", "cids"}, {"source", RF.string()}, {"target", "G"},
                  {"files", json::array({ json::array({ "x.cue", 11, CX4 }), json::array({ "y", 6, CY4 }) })} } })} };
      std::string Err; Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
      CHECK_EQ(ReadAll(S, "G/x.cue"), std::string("CUE:HELLOWO"));
      CHECK_EQ(ReadAll(S, "G/y"), std::string("LLOWOR"));
      fs::remove_all(D2); fs::remove_all(C2); }
    //the tree goes: what the view writes stands (its description inline, the text the cache ran), as long as what it
    //views is here
    fs::remove(D / "disc.vgtz");
    StoreZip(D / "other.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tS\tvmdesc\t1\tdesc/S.json\nopen\t" + CDisc + "," + CSide + "\tS\n"}, {"desc/S.json", Sided} });
    { const auto F3 = CidCache::Folder(D, Cache);
      const auto It = std::find_if(F3.begin(), F3.end(), [&](const CidCache::Produced &X) { return X.Cid == CS; });
      CHECK(It != F3.end() && !It->Recipe.contains("file") && It->Recipe.contains("description")); }
    fs::remove_all(D); fs::remove_all(Cache);
}

//A tree's zpatch line (one zstd frame over its base's whole bytes as prefix, what `zstd --patch-from` writes): the
//cache keeps it as a zpatch recipe over the base, its base comes with it, and the mount reads it. Teeth: leave the base
//out of its recipes; refuse a tree for a zpatch line over 64 MiB (the store streams any size to the SSD now).
TEST(cidcache_a_zpatch_line_makes_its_file_over_its_base)
{
    const fs::path D = Fresh("zp"), Cache = Fresh("zpcache");
    std::string Base, Target;
    for (int I = 0; I < 2000; ++I) Base += "assembly " + std::to_string(I) + " of wine-mono 7.4.0\n";
    Target = Base; Target.replace(500, 5, "8.1.0"); Target += "one more line\n";
    Put(D / "old.bin", Base);
    ZSTD_CCtx *C = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(C, ZSTD_c_compressionLevel, 19);
    ZSTD_CCtx_refPrefix(C, Base.data(), Base.size());
    std::string P(ZSTD_compressBound(Target.size()), '\0');
    P.resize(ZSTD_compress2(C, P.data(), P.size(), Target.data(), Target.size()));
    ZSTD_freeCCtx(C);
    const std::string CB = CidOf(Base), CT = CidOf(Target);
    StoreZip(D / "z.vgtz", { {"TREE.txt", "VGTREE 2\nzpatch\tnew.bin\t" + std::to_string(Target.size()) + "\t" + CT + "\t" + CB + "\tpatch/n.zst\n"}, {"patch/n.zst", P} });
    const auto F = CidCache::Folder(D, Cache);
    const auto It = std::find_if(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == CT; });
    CHECK(It != F.end() && It->Recipe["kind"] == "zpatch" && It->Recipe["src"] == CB && It->State == 1);
    std::set<std::string> Missing;
    const nlohmann::json R = CidCache::Recipes({ D }, { CT }, Cache, Missing);
    CHECK(Missing.empty()); CHECK(R.contains(CB));
    { const fs::path RF = D / "r.json"; Put(RF, R.dump());
      json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ { {"type", "cids"}, {"source", RF.string()}, {"target", "G"},
                  {"files", json::array({ json::array({ "new.bin", Target.size(), CT }) })} } })} };
      std::string Err; Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
      CHECK(ReadAll(S, "G/new.bin") == Target); }
    //a file merged from two others (and renamed): a zpatch over both joined in order (A+B), its bases with it (Deps)
    { const std::string A = Base.substr(0, 30000), Bb = Base.substr(30000);
      Put(D / "a.bin", A); Put(D / "b.bin", Bb);
      const std::string Merged = Bb.substr(0, 9000) + "glue" + A.substr(1000, 15000);
      const std::string AB = A + Bb;
      ZSTD_CCtx *C2 = ZSTD_createCCtx();
      ZSTD_CCtx_setParameter(C2, ZSTD_c_compressionLevel, 19);
      ZSTD_CCtx_refPrefix(C2, AB.data(), AB.size());
      std::string P2(ZSTD_compressBound(Merged.size()), '\0');
      P2.resize(ZSTD_compress2(C2, P2.data(), P2.size(), Merged.data(), Merged.size()));
      ZSTD_freeCCtx(C2);
      const std::string CA = CidOf(A), CBb = CidOf(Bb), CM = CidOf(Merged);
      StoreZip(D / "m.vgtz", { {"TREE.txt", "VGTREE 2\nzpatch\tmerged.bin\t" + std::to_string(Merged.size()) + "\t" + CM + "\t" + CA + "+" + CBb + "\tpatch/m.zst\n"}, {"patch/m.zst", P2} });
      const auto FM = CidCache::Folder(D, Cache);
      const auto Im = std::find_if(FM.begin(), FM.end(), [&](const CidCache::Produced &X) { return X.Cid == CM; });
      CHECK(Im != FM.end() && Im->Recipe["srcs"] == json::array({ CA, CBb }) && !Im->Recipe.contains("src") && Im->State == 1);
      std::set<std::string> M2;
      const nlohmann::json R2 = CidCache::Recipes({ D }, { CM }, Cache, M2);
      CHECK(M2.empty()); CHECK(R2.contains(CA)); CHECK(R2.contains(CBb));
      fs::remove(D / "m.vgtz"); }
    //a zpatch line over 64 MiB is a line like any other: its tree is read, the file beside it made (the store decodes
    //any size into an SSD scratch file; zstd's window is the frame's limit, not the line's)
    { std::string Err2; const std::string Side = "a file beside it", CSide = CidOf(Side);
      const std::string ZSide = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(Side.data()), Side.size(), Err2);
      StoreZip(D / "z.vgtz", { {"TREE.txt", "VGTREE 2\nzpatch\tbig.bin\t67108865\tbafkreibigzpatchline\t" + CB + "\tpatch/n.zst\n"
                                            "new\tside.txt\t" + std::to_string(Side.size()) + "\t" + CSide + "\tadd/s.zst\n"}, {"patch/n.zst", P}, {"add/s.zst", ZSide} });
      const auto F2 = CidCache::Folder(D, Cache);
      CHECK(std::any_of(F2.begin(), F2.end(), [&](const CidCache::Produced &X) { return X.Cid == CSide; })); }
    fs::remove_all(D); fs::remove_all(Cache);
}

//A package's files in folders (a library's libraries/<maven path>/x.jar) and through a linked folder (the stage links
//unchanged storage into the live library) are its storage too, each by its path in the folder; a link that comes back
//is walked once. Teeth: list only the top folder; name a file by its bare name (two libraries' a.jar collide); walk a
//link loop forever.
TEST(cidcache_a_packages_folders_and_linked_folders_are_its_storage)
{
    const fs::path D = Fresh("subs"), Out = Fresh("subsout"), Cache = Fresh("subscache");
    Put(D / "libraries" / "org" / "a" / "1.0" / "a.jar", "jar one");
    Put(D / "libraries" / "org" / "b" / "2.0" / "a.jar", "jar two");            // (the same name elsewhere)
    Put(Out / "kept" / "c.bin", "linked bytes");
    fs::create_directory_symlink(Out / "kept", D / "linked");
    fs::create_directory_symlink(D, D / "libraries" / "loop");                  // (back to the package)
    const auto F = CidCache::Folder(D, Cache);
    const auto Find = [&](const std::string &C) -> const CidCache::Produced * { for (const auto &X : F) if (X.Cid == C) return &X; return nullptr; };
    CHECK(Find(CidOf("jar one")) && Find(CidOf("jar one"))->Recipe["file"] == "libraries/org/a/1.0/a.jar");
    CHECK(Find(CidOf("jar two")) && Find(CidOf("jar two"))->Recipe["file"] == "libraries/org/b/2.0/a.jar");
    CHECK(Find(CidOf("linked bytes")) && Find(CidOf("linked bytes"))->Recipe["file"] == "linked/c.bin");
    std::set<std::string> Missing;
    const nlohmann::json R = CidCache::Recipes({ D }, { CidOf("jar two"), CidOf("linked bytes") }, Cache, Missing);
    CHECK(Missing.empty());
    { const fs::path RF = Cache / "r.json"; Put(RF, R.dump());
      json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ { {"type", "cids"}, {"source", RF.string()}, {"target", "G"},
                  {"files", json::array({ json::array({ "b.jar", 7, CidOf("jar two") }), json::array({ "c.bin", 12, CidOf("linked bytes") }) })} } })} };
      std::string Err; Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
      CHECK_EQ(ReadAll(S, "G/b.jar"), std::string("jar two"));
      CHECK_EQ(ReadAll(S, "G/c.bin"), std::string("linked bytes")); }
    fs::remove_all(D); fs::remove_all(Out); fs::remove_all(Cache);
}

//A line found wrong is wrong for the build that judged it: a cache written by another build (one that did not know a
//recipe kind, or got a decoder wrong) has its wrong verdicts judged again. Teeth: keep another build's -1 forever.
TEST(cidcache_a_wrong_verdict_holds_only_for_the_build_that_made_it)
{
    const fs::path D = Fresh("judge"), Cache = Fresh("judgecache");
    const std::string Disc = std::string(100, 'x') + "PAYLOAD" + std::string(20, 'y');
    Put(D / "disc.bin", Disc);
    const std::string CP = CidOf("PAYLOAD");
    StoreZip(D / "t.vgtz", { {"TREE.txt", "VGTREE 2\nrange\tp.bin\t7\t" + CP + "\t" + CidOf(Disc) + "\t100..107\n"} });
    const auto Has = [&](const std::vector<CidCache::Produced> &F) { return std::any_of(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == CP && X.State == 1; }); };
    CHECK(Has(CidCache::Folder(D, Cache)));
    //the cache as an older build left it: the same line judged wrong
    fs::path CF;
    for (const auto &E : fs::directory_iterator(Cache)) if (E.path().extension() == ".json" && E.path().filename() != "checked.json") CF = E.path();
    CHECK(!CF.empty());
    json J = json::parse(std::ifstream(CF));
    for (auto &[N, Rec] : J["files"].items()) if (Rec.contains("produced")) for (auto &X : Rec["produced"]) if (X[0] == CP) X[2] = -1;
    J["judge"] = "an older build";
    Put(CF, J.dump());
    CHECK(Has(CidCache::Folder(D, Cache)));                                  // judged again by this build: made
    //this build's own wrong verdict stands (not judged again on every read)
    json K = json::parse(std::ifstream(CF));
    for (auto &[N, Rec] : K["files"].items()) if (Rec.contains("produced")) for (auto &X : Rec["produced"]) if (X[0] == CP) X[2] = -1;
    Put(CF, K.dump());
    CHECK(!Has(CidCache::Folder(D, Cache)));
    fs::remove_all(D); fs::remove_all(Cache);
}

//A tree whose table is over the limit is an error, never read as the store zip it also is (whose stored members its
//lines' files are not): Dishonored's 274 MB base tree (12-07) fell back to that, every file its lines made went
//unmade, and its gate passed. Teeth: without the check, the zip's stored TREE.txt is "made" as a plain member.
TEST(cidcache_a_tree_over_its_table_limit_is_an_error_not_a_zip)
{
    const fs::path D = Fresh("bigtree"), Cache = Fresh("bigtreecache");
    std::string Table = "VGTREE 2\nnew\ta.bin\t1\t" + CidOf("a") + "\t-\n";
    Table.resize((256u << 20) + 4096, '#');
    const std::string CT = CidOf(Table);
    StoreZip(D / "t.vgtz", { {"TREE.txt", Table} });
    const auto F = CidCache::Folder(D, Cache);
    CHECK(std::none_of(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == CT; }));
    fs::remove_all(D); fs::remove_all(Cache);
}

//Completeness (27.3): a package's files are made by its own storage or by the packages of what it takes from; a file
//nothing makes is an error naming it, and one made only by a package it does not take from is one too. Teeth: count
//only the package's own folder; follow the packages of nodes it does not take from; report a file that is made.
//Read the node by its File (the catalog's index keeps none for a gen 10 node: its GEN10 marker names the path); read a
//node file that changed since the library was read.
TEST(cidcache_completeness_names_each_file_nothing_makes)
{
    const fs::path Root = Fresh("complete"), Cache = Fresh("completecache");
    const fs::path A = Root / "A", B = Root / "B", C = Root / "C";
    fs::create_directories(A); fs::create_directories(B); fs::create_directories(C);
    Put(A / "a.bin", "alpha bytes"); Put(C / "c.bin", "only C has these");
    const json NA = { {"LABEL", "A"}, {"FILES", { {"a.bin", json::array({ 11, CidOf("alpha bytes") })} }} };
    const std::string BA = NA.dump(); Put(A / "A.json", BA);
    const json NB = { {"LABEL", "B"}, {"TAKE", { {CidOf(BA), true} }}, {"FILES", {
        {"again.bin", json::array({ 11, CidOf("alpha bytes") })},              // made by A's storage, which B takes from
        {"c.bin", json::array({ 16, CidOf("only C has these") })},             // only C's, which B does not take from
        {"gone.bin", json::array({ 3, CidOf("???") })} }} };
    Put(B / "B.json", NB.dump());
    Put(C / "C.json", json({ {"LABEL", "C"}, {"FILES", { {"c.bin", json::array({ 16, CidOf("only C has these") })} }} }).dump());
    NodeIndex Idx;
    ManifestModel::ScanBundleNodes(A, Idx); ManifestModel::ScanBundleNodes(B, Idx); ManifestModel::ScanBundleNodes(C, Idx);
    CHECK_EQ(Idx.Nodes.size(), (size_t)3);
    for (auto &[K, N] : Idx.Nodes) N.File.clear();                           // (as the catalog's index holds them: no File)
    std::vector<std::string> Errors;
    Validate::Completeness(Idx, Cache, Errors);
    CHECK_EQ(Errors.size(), (size_t)2);
    const auto Has = [&](const std::string &S) { return std::any_of(Errors.begin(), Errors.end(), [&](const std::string &E) { return E.find(S) != std::string::npos; }); };
    CHECK(Has("B.json: c.bin")); CHECK(Has("B.json: gone.bin")); CHECK(!Has("again.bin")); CHECK(!Has("A.json"));
    //a node file changed since the library was read: told, never read as the node it was
    Put(B / "B.json", json({ {"LABEL", "B"}, {"FILES", json::object()} }).dump());
    Errors.clear(); Validate::Completeness(Idx, Cache, Errors);
    CHECK(Has("changed since the library was read")); CHECK(!Has("B.json: gone.bin"));
    fs::remove_all(Root); fs::remove_all(Cache);
}

//No recipe reaches a mount unchecked: a tree line claiming a CID its bytes do not hash to is never chosen (a package of
//the launch cannot stand in for another's file), one by a plugin this build does not have is left out while another
//recipe of that CID is used, and a listing with a file and entries under it is refused. Teeth: trust a line's claimed
//CID; let one bad recipe take the listing down; hand a mount the unsupported recipe; accept the file-and-children listing.
TEST(cidcache_only_recipes_that_make_their_cid_reach_a_mount)
{
    const fs::path Mod = Fresh("evilmod"), Base = Fresh("base"), Cache = Fresh("evilcache");
    std::string Err;
    const std::string Exe = "the real game.exe bytes", Evil = "evil bytes, same size!!";
    CHECK_EQ(Exe.size(), Evil.size());
    const std::string CExe = CidOf(Exe);
    //the base makes game.exe as a range of its disc; the mod's tree claims the same CID from bytes of its own
    const std::string Disc = std::string(100, 'x') + Exe + std::string(50, 'y');
    Put(Base / "disc.bin", Disc);
    StoreZip(Base / "base.vgtz", { {"TREE.txt", "VGTREE 2\nrange\tgame.exe\t" + std::to_string(Exe.size()) + "\t" + CExe + "\t" + CidOf(Disc) + "\t100.." + std::to_string(100 + Exe.size()) + "\n"} });
    const std::string ZEvil = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(Evil.data()), Evil.size(), Err);
    StoreZip(Mod / "mod.vgtz", { {"TREE.txt", "VGTREE 2\nnew\tgame.exe\t" + std::to_string(Evil.size()) + "\t" + CExe + "\tadd/e.zst\n"
                                              "enc\tFUT\tnative_fut\t3\n"}, {"add/e.zst", ZEvil} });   // (an enc after a line: refused whole)
    StoreZip(Mod / "mod2.vgtz", { {"TREE.txt", "VGTREE 2\nnew\tgame.exe\t" + std::to_string(Evil.size()) + "\t" + CExe + "\tadd/e.zst\n"}, {"add/e.zst", ZEvil} });
    const auto FM = CidCache::Folder(Mod, Cache);
    CHECK(!std::any_of(FM.begin(), FM.end(), [&](const CidCache::Produced &X) { return X.Cid == CExe; }));   // checked in its folder: refused
    std::set<std::string> Missing;
    const nlohmann::json R = CidCache::Recipes({ Mod, Base }, { CExe }, Cache, Missing);
    CHECK(Missing.empty());
    CHECK(R.contains(CExe) && R[CExe]["kind"] == "range");                    // the base's, the one that makes it
    { std::set<std::string> M2; CidCache::Recipes({ Mod }, { CExe }, Cache, M2); CHECK(M2.count(CExe) == 1); }   // the mod alone makes nothing
    //a coded line by a plugin this build does not have, beside a range that works: the range is chosen
    const fs::path Fut = Fresh("future");
    Put(Fut / "disc.bin", Disc);
    StoreZip(Fut / "f.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tFUT\tnative_fut\t3\n"
        "coded\tgame.exe\t" + std::to_string(Exe.size()) + "\t" + CExe + "\tFUT\trec/x\t" + CidOf(Disc) + "\n"
        "range\tgame.exe\t" + std::to_string(Exe.size()) + "\t" + CExe + "\t" + CidOf(Disc) + "\t100.." + std::to_string(100 + Exe.size()) + "\n"}, {"rec/x", "r"} });
    { std::set<std::string> M3; const nlohmann::json R3 = CidCache::Recipes({ Fut }, { CExe }, Cache, M3);
      CHECK(M3.empty()); CHECK(R3.contains(CExe) && R3[CExe]["kind"] == "range"); }
    //a listing with a file and entries under it
    { const fs::path RF = Fut / "r.json"; Put(RF, nlohmann::json::object().dump());
      json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ { {"type", "cids"}, {"source", RF.string()}, {"target", "G"},
                  {"files", json::array({ json::array({ "a", 1, "bafkreix" }), json::array({ "a/b", 1, "bafkreiy" }) })} } })} };
      Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
      VfsAttr A; CHECK(VfsGetattr(S, "G/a", A) != 0); }
    fs::remove_all(Mod); fs::remove_all(Base); fs::remove_all(Fut); fs::remove_all(Cache);
}

//A check holds for the tree it read: a patch tree rewritten in place (the same table, other new bytes) is checked again
//and refused; a check that could not read its input (a base not readable for a moment) is not remembered, so the
//launch after works. Teeth: key checks by the recipe's text alone; remember a failed read as a failure.
TEST(cidcache_a_check_is_kept_by_the_tree_it_read_and_never_for_a_read_that_failed)
{
    const fs::path Base = Fresh("cbase"), Patch = Fresh("cpatch"), Cache = Fresh("ccache");
    std::string Err;
    const std::string Disc = "0123456789ABCDEFGHIJ", Want = std::string("0123") + "new!" + "GHIJ";
    Put(Base / "disc.bin", Disc);
    const std::string CDisc = CidOf(Disc), CWant = CidOf(Want);
    const auto Tree = [&](const std::string &New) {
        const std::string Z = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(New.data()), New.size(), Err);
        StoreZip(Patch / "p.vgtz", { {"TREE.txt", "VGTREE 2\npieces\tgame.dat\t12\t" + CWant + "\tadd/n.zst\t" + CDisc + " 0..4, new 4, " + CDisc + " 16..20\n"}, {"add/n.zst", Z} });
    };
    Tree("new!");
    { std::set<std::string> M; const nlohmann::json R = CidCache::Recipes({ Patch, Base }, { CWant }, Cache, M); CHECK(M.empty()); CHECK(R.contains(CWant)); }
    Tree("old?");                                                         // the same table, other bytes, in place
    fs::last_write_time(Patch / "p.vgtz", fs::last_write_time(Patch / "p.vgtz") + std::chrono::seconds(3));
    { std::set<std::string> M; CidCache::Recipes({ Patch, Base }, { CWant }, Cache, M); CHECK(M.count(CWant) == 1); }
    Tree("new!");
    fs::last_write_time(Patch / "p.vgtz", fs::last_write_time(Patch / "p.vgtz") + std::chrono::seconds(6));
    //its base unreadable for a moment: missing now, made the next time
    fs::permissions(Base / "disc.bin", fs::perms::none);
    const bool Locked = !std::ifstream(Base / "disc.bin").good();           // (root reads anything: the check is moot then)
    { std::set<std::string> M; CidCache::Recipes({ Patch, Base }, { CWant }, Cache, M); if (Locked) CHECK(M.count(CWant) == 1); }
    fs::permissions(Base / "disc.bin", fs::perms::owner_read | fs::perms::owner_write);
    { std::set<std::string> M; const nlohmann::json R = CidCache::Recipes({ Patch, Base }, { CWant }, Cache, M); CHECK(M.empty()); CHECK(R.contains(CWant)); }
    fs::remove_all(Base); fs::remove_all(Patch); fs::remove_all(Cache);
}

//Native plugins (VidyaGodFS src/plugins) through the cache: an `open` line by ISO9660 lists an image's files as ranges
//of it; a `coded` line by ZIP rebuilds a deflated archive from its content and record (made by the plugin's decode).
//Both mount and read back exactly. Teeth: open by the wrong extents; hand the coded line's container to the mount
//unchecked; let a record of another archive pass.
TEST(cidcache_native_plugins_open_and_code_through_the_cache)
{
    const fs::path D = Fresh("native"), Src = Fresh("nativesrc"), Cache = Fresh("nativecache");
    std::string Err;
    fs::create_directories(Src / "dir");
    std::string A(70000, '\0'); for (size_t I = 0; I < A.size(); ++I) A[I] = static_cast<char>("plugins made in C "[I % 18]);
    Put(Src / "a.txt", A); Put(Src / "dir" / "b.bin", "small file");
    CHECK(std::system(("mkisofs -quiet -J -R -o '" + (D / "disc.iso").string() + "' '" + Src.string() + "' 2>/dev/null").c_str()) == 0);
    CHECK(std::system(("cd '" + Src.string() + "' && zip -q -9 -r '" + (Fresh("ziptmp") / "z.zip").string() + "' a.txt dir").c_str()) == 0);
    const fs::path Zip = fs::temp_directory_path() / "vg_cidcache_ziptmp" / "z.zip";
    size_t ZipN = 0; std::string ZipB;
    { std::ifstream In(Zip, std::ios::binary); ZipB.assign((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>()); ZipN = ZipB.size(); }
    CHECK(ZipN > 0);
    //the plugin's decode: content + record
    const vg_plugin *ZP = vg_plugin_find("ZIP", 1);
    CHECK(ZP != nullptr);
    if (!ZP) return;
    struct Buf { std::string B; static int W(void *C, const void *P, size_t N) { static_cast<Buf *>(C)->B.append(static_cast<const char *>(P), N); return VG_OK; } };
    struct Mem { const std::string *B; static int R(void *C, uint64_t At, void *P, size_t N) { std::memcpy(P, static_cast<Mem *>(C)->B->data() + At, N); return VG_OK; } };
    Mem M{ &ZipB }; vg_reader Rd{ &M, ZipB.size(), &Mem::R };
    Buf Content, Record; vg_writer Wc{ &Content, &Buf::W }, Wr{ &Record, &Buf::W };
    char E[256] = {};
    CHECK(ZP->decode(&Rd, &Wc, &Wr, E, sizeof E) == VG_OK);
    Put(D / "z.content", Content.B);
    const std::string CDisc = CidOf(std::string((std::istreambuf_iterator<char>(*std::make_unique<std::ifstream>(D / "disc.iso", std::ios::binary))), std::istreambuf_iterator<char>()));
    StoreZip(D / "t.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tISO\tISO9660\t1\nenc\tZIP\tZIP\t1\nopen\t" + CDisc + "\tISO\n"
                              "coded\tz.zip\t" + std::to_string(ZipN) + "\t" + CidOf(ZipB) + "\tZIP\trec/z\t" + CidOf(Content.B) + "\n"}, {"rec/z", Record.B} });
    const auto F = CidCache::Folder(D, Cache);
    const auto Has = [&](const std::string &C, const char *Kind) { return std::any_of(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == C && X.Recipe["kind"] == Kind && X.State == 1; }); };
    CHECK(Has(CidOf(A), "range"));                                          // a.txt, as a range of the image, hashed
    CHECK(Has(CidOf("small file"), "range"));
    CHECK(Has(CidOf(ZipB), "coded"));                                       // the zip, rebuilt and checked
    std::set<std::string> Missing;
    const nlohmann::json R = CidCache::Recipes({ D }, { CidOf(A), CidOf(ZipB) }, Cache, Missing);
    CHECK(Missing.empty());
    const fs::path RF = D / "r.json"; Put(RF, R.dump());
    json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ { {"type", "cids"}, {"source", RF.string()}, {"target", "G"},
                {"files", json::array({ json::array({ "a.txt", A.size(), CidOf(A) }), json::array({ "z.zip", ZipN, CidOf(ZipB) }) })} } })} };
    Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
    CHECK(ReadAll(S, "G/a.txt") == A);
    CHECK(ReadAll(S, "G/z.zip") == ZipB);
    //a record of another archive does not make this one: never chosen
    { Buf C2, R2; vg_writer a{ &C2, &Buf::W }, b{ &R2, &Buf::W };
      std::string Other = ZipB; (void)Other;
      StoreZip(D / "t.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tZIP\tZIP\t1\ncoded\tz.zip\t" + std::to_string(ZipN) + "\t" + CidOf(ZipB) + "\tZIP\trec/z\t" + CidOf(Content.B) + "\n"},
                               {"rec/z", Record.B.substr(0, Record.B.size() / 2) + std::string(Record.B.size() - Record.B.size() / 2, '\x55')} });
      fs::last_write_time(D / "t.vgtz", fs::last_write_time(D / "t.vgtz") + std::chrono::seconds(5));
      const auto F2 = CidCache::Folder(D, Cache);
      CHECK(!std::any_of(F2.begin(), F2.end(), [&](const CidCache::Produced &X) { return X.Cid == CidOf(ZipB) && X.Recipe["kind"] == "coded"; })); }
    fs::remove_all(D); fs::remove_all(Src); fs::remove_all(Cache); fs::remove_all(Zip.parent_path());
}

//What Recipes has checked is kept as it goes, not only when it returns: a check cut short (12-08: TotK's validate killed at
//its memory limit after an hour) starts again where it stopped. Every RecipeSaveSeconds; 0 here: after each check.
//Teeth: keep it only at the end (one save, after both); drop the last save (the second check never kept).
TEST(cidcache_what_recipes_checked_is_kept_as_it_goes)
{
    const fs::path Store = Fresh("gstore"), Cache = Fresh("gcache");
    const std::string A = "first file's bytes", B = "second file's bytes, other ones";
    const std::string CA = CidOf(A), CB = CidOf(B);
    std::string Err;
    const std::string ZA = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(A.data()), A.size(), Err);
    const std::string ZB = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(B.data()), B.size(), Err);
    StoreZip(Store / "s.vgtz", { {"TREE.txt", "VGTREE 2\nnew\ta.dat\t" + std::to_string(A.size()) + "\t" + CA + "\tadd/a.zst\nnew\tb.dat\t"
                                   + std::to_string(B.size()) + "\t" + CB + "\tadd/b.zst\n"}, {"add/a.zst", ZA}, {"add/b.zst", ZB} });
    const auto Kept = [&]() { std::ifstream In(Cache / "checked.json", std::ios::binary); if (!In) return size_t(0);
                              const nlohmann::json J = nlohmann::json::parse(In, nullptr, false); return J.is_object() ? J.size() : size_t(0); };
    std::vector<size_t> Seen;
    CidCache::OnRecipesSaved = [&]() { Seen.push_back(Kept()); };
    const int Was = CidCache::RecipeSaveSeconds;
    CidCache::RecipeSaveSeconds = 0;
    { std::set<std::string> M; const nlohmann::json R = CidCache::Recipes({ Store }, { CA, CB }, Cache, M); CHECK(M.empty()); CHECK(R.contains(CA) && R.contains(CB)); }
    CHECK(Seen.size() == 2);
    CHECK(Seen.size() == 2 && Seen[0] == 1 && Seen[1] == 2);   // the first kept before the second was checked
    //once a minute (the default): one save, when it returns, with both
    fs::remove_all(Cache); fs::create_directories(Cache); Seen.clear();
    CidCache::RecipeSaveSeconds = 60;
    { std::set<std::string> M; CidCache::Recipes({ Store }, { CA, CB }, Cache, M); CHECK(M.empty()); }
    CHECK(Seen.size() == 1 && Seen[0] == 2);
    CidCache::RecipeSaveSeconds = Was; CidCache::OnRecipesSaved = nullptr;
    fs::remove_all(Store); fs::remove_all(Cache);
}

#include <sys/stat.h>

namespace {

std::string HexOf(const std::string &B) { static const char *D = "0123456789abcdef"; std::string O; for (unsigned char C : B) { O += D[C >> 4]; O += D[C & 15]; } return O; }

//The cache's files of a package folder: <hash>.v5.json (its index), and its tables (<hash>.v5.<n>.tab, .off)
std::string FolderHash(const fs::path &D) { return HexOf(Cid::Sha256(fs::weakly_canonical(D).string())).substr(0, 32); }
std::vector<fs::path> Tables(const fs::path &Cache, const char *Ext = ".tab")
{
    std::vector<fs::path> O;
    for (const auto &E : fs::directory_iterator(Cache)) if (E.path().extension() == Ext && E.path().filename() != "checked.tab" && E.path().filename() != "checked.off") O.push_back(E.path());
    return O;
}
std::vector<std::string> LinesOf(const fs::path &F) { std::vector<std::string> O; std::ifstream In(F, std::ios::binary); for (std::string L; std::getline(In, L);) O.push_back(L); return O; }
std::vector<uint64_t> OffsetsOf(const fs::path &F)
{
    std::ifstream In(F, std::ios::binary);
    const std::string B((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    std::vector<uint64_t> O(B.size() / 8);
    if (!O.empty()) std::memcpy(O.data(), B.data(), O.size() * 8);
    return O;
}
//(each test sets the store's knobs and puts them back)
struct Knobs
{
    size_t Inline = CidCache::InlineRecipes; uint64_t Side = CidCache::CheckedSideBytes; int Save = CidCache::RecipeSaveSeconds; size_t Run = CidCache::SortRunBytes;
    ~Knobs() { CidCache::InlineRecipes = Inline; CidCache::CheckedSideBytes = Side; CidCache::RecipeSaveSeconds = Save; CidCache::SortRunBytes = Run; CidCache::OnRecipesSaved = nullptr; CidCache::OnInlineHeld = nullptr; }
};

} // namespace

//SHA-256 given piece by piece (the launch's recipes file is named by its content as it is written) is SHA-256 of the
//whole. Teeth: lose the bytes kept between pieces; count the length wrong.
TEST(cid_sha256_given_piece_by_piece_is_sha256_of_the_whole)
{
    std::string B;
    for (int I = 0; I < 1000; ++I) B += static_cast<char>(I * 7 + 3);
    for (size_t Step : { size_t(1), size_t(3), size_t(63), size_t(64), size_t(65), size_t(1000) })
        for (size_t Len : { size_t(0), size_t(55), size_t(56), size_t(64), size_t(119), size_t(1000) })
        {
            Cid::Sha256Stream H;
            for (size_t At = 0; At < Len; At += Step) H.Update(B.data() + At, std::min(Step, Len - At));
            CHECK(H.Final() == Cid::Sha256(B.substr(0, Len)));
        }
}

//A folder's table: its recipes sorted by CID on disk, each found by a search of the mapped table, reading where each
//line starts from its .off file (or, without one, the table alone); a line of many pieces among them. What no line
//makes is missing. Teeth: write the table unsorted; search past the CID (with and without offsets); write the offsets
//one line late.
TEST(cidcache_a_folders_table_is_sorted_and_searched_by_cid)
{
    Knobs K;
    CidCache::InlineRecipes = 0;                                             // every recipe in the table
    const fs::path D = Fresh("table"), Cache = Fresh("tablecache");
    std::vector<std::string> Cs;
    for (int I = 0; I < 300; ++I) { const std::string B = "file number " + std::to_string(I) + std::string(static_cast<size_t>(I % 7), 'x'); Put(D / ("f" + std::to_string(I) + ".bin"), B); Cs.push_back(CidOf(B)); }
    std::string Pieces;
    for (int I = 0; I < 3000; ++I) Pieces += (I ? ", " : "") + Cs[0] + " 0..1";
    const std::string CLong = CidOf(std::string(3000, 'f'));
    StoreZip(D / "long.vgtz", { {"TREE.txt", "VGTREE 2\npieces\tlong.bin\t3000\t" + CLong + "\t-\t" + Pieces + "\n"} });
    const auto F = CidCache::Folder(D, Cache);
    CHECK(std::any_of(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == CLong && X.State == 1; }));
    const auto Ts = Tables(Cache);
    CHECK_EQ(Ts.size(), size_t(1));
    if (Ts.size() != 1) return;
    const auto Ls = LinesOf(Ts[0]);
    CHECK(Ls.size() >= 302);                                                 // (each file, the tree's own CID, its line)
    bool Sorted = true;
    std::vector<uint64_t> Starts;
    uint64_t At = 0;
    for (size_t I = 0; I < Ls.size(); ++I) { Starts.push_back(At); At += Ls[I].size() + 1; if (I && Ls[I].substr(0, Ls[I].find('\t')) < Ls[I - 1].substr(0, Ls[I - 1].find('\t'))) Sorted = false; }
    CHECK(Sorted);
    fs::path Off = Ts[0]; Off.replace_extension(".off");
    const auto Os = OffsetsOf(Off);
    CHECK(!Os.empty() && Os[0] == fs::file_size(Ts[0]));
    CHECK(Os.size() == Starts.size() + 1 && std::equal(Starts.begin(), Starts.end(), Os.begin() + 1));
    const std::string None = CidOf("no file has these bytes");
    std::set<std::string> Need(Cs.begin(), Cs.end());
    Need.insert(CLong); Need.insert(None);
    for (int Pass = 0; Pass < 2; ++Pass)                                     // with its offsets, then without
    {
        std::set<std::string> Missing;
        const nlohmann::json R = CidCache::Recipes({ D }, Need, Cache, Missing);
        CHECK(Missing.size() == 1 && Missing.count(None) == 1);
        size_t Right = 0;
        for (size_t I = 0; I < Cs.size(); ++I) Right += R.contains(Cs[I]) && R[Cs[I]]["file"] == (D / ("f" + std::to_string(I) + ".bin")).string();
        CHECK_EQ(Right, Cs.size());
        CHECK(R.contains(CLong) && R[CLong]["kind"] == "pieces");
        fs::remove(Off);
    }
    fs::remove_all(D); fs::remove_all(Cache);
}

//A folder of many trees, each under the inline limit and all of them over it: the index never holds more than the limit
//and one tree's lines in memory (the rest go into its table as they are read), and every recipe is found. Minecraft's
//thousand versions of a few thousand lines each passed 8 GB when the limit was counted per tree. Teeth: count the limit
//per tree (every tree's lines held until the end); leave the trees' lines out of the table.
TEST(cidcache_many_small_trees_go_into_the_table_as_they_are_read)
{
    Knobs K;
    CidCache::InlineRecipes = 16;
    const fs::path D = Fresh("manytrees"), Cache = Fresh("manytreescache");
    const std::string Base = "0123456789abcdefghijklmnopqrstuvwxyz";
    const std::string CBase = CidOf(Base);
    Put(D / "base.bin", Base);
    std::set<std::string> Need;
    for (int T = 0; T < 12; ++T)
    {
        std::string Text = "VGTREE 2\n";
        for (int J = 0; J < 10; ++J)
        {
            const int A = (T + J) % 30;
            const std::string C = CidOf(Base.substr(static_cast<size_t>(A), 3));
            Need.insert(C);
            Text += "range\tv" + std::to_string(100 + T) + "/f" + std::to_string(10 + J) + ".bin\t3\t" + C + "\t" + CBase + "\t" + std::to_string(A) + ".." + std::to_string(A + 3) + "\n";
        }
        StoreZip(D / ("v" + std::to_string(100 + T) + ".vgtz"), { {"TREE.txt", Text} });
    }
    size_t Most = 0, Calls = 0;
    CidCache::OnInlineHeld = [&](size_t N) { Most = std::max(Most, N); ++Calls; };
    CidCache::Folder(D, Cache);
    CidCache::OnInlineHeld = nullptr;
    CHECK(Calls == 13 && Most >= 10 && Most <= 16 + 10);           // (each file once: base.bin and the twelve trees)
    CHECK_EQ(Tables(Cache).size(), size_t(1));
    std::set<std::string> Missing;
    const nlohmann::json R = CidCache::Recipes({ D }, Need, Cache, Missing);
    CHECK(Missing.empty());
    size_t Ranges = 0;
    for (const std::string &C : Need) Ranges += R.contains(C) && R[C]["kind"] == "range";
    CHECK_EQ(Ranges, Need.size());
    fs::remove_all(D); fs::remove_all(Cache);
}

//A file changed or gone: its recipes in the table are no longer read (the table written again holds only the files
//there now), the others' kept as they were; the table before goes. A few recipes made later stay in the index, the
//table not written again for them. Teeth: read a line of a record no longer in the table; keep the lines of files gone
//when the table is written again; keep the table before; write the table again for a handful of recipes.
TEST(cidcache_a_changed_file_leaves_the_table_for_its_new_recipes)
{
    Knobs K;
    CidCache::InlineRecipes = 0;
    const fs::path D = Fresh("restamp"), Cache = Fresh("restampcache");
    Put(D / "a.bin", "alpha"); Put(D / "b.bin", "bravo"); Put(D / "c.bin", "charlie");
    const auto Has = [](const std::vector<CidCache::Produced> &F, const std::string &C) { return std::any_of(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == C; }); };
    const auto F1 = CidCache::Folder(D, Cache);
    CHECK(Has(F1, CidOf("alpha")) && Has(F1, CidOf("bravo")) && Has(F1, CidOf("charlie")));
    Put(D / "b.bin", "bravo two");
    fs::last_write_time(D / "b.bin", fs::last_write_time(D / "b.bin") + std::chrono::seconds(5));
    fs::remove(D / "c.bin");
    const auto F2 = CidCache::Folder(D, Cache);
    CHECK(Has(F2, CidOf("alpha")) && Has(F2, CidOf("bravo two")) && !Has(F2, CidOf("bravo")) && !Has(F2, CidOf("charlie")));
    std::set<std::string> Missing;
    const nlohmann::json R = CidCache::Recipes({ D }, { CidOf("alpha"), CidOf("bravo"), CidOf("bravo two"), CidOf("charlie") }, Cache, Missing);
    CHECK(Missing == std::set<std::string>({ CidOf("bravo"), CidOf("charlie") }));
    CHECK(R.contains(CidOf("alpha")) && R.contains(CidOf("bravo two")));
    const auto Ts = Tables(Cache);
    CHECK_EQ(Ts.size(), size_t(1));                                          // the table before gone
    CHECK_EQ(Tables(Cache, ".off").size(), size_t(1));
    if (Ts.size() == 1) CHECK_EQ(LinesOf(Ts[0]).size(), size_t(2));         // alpha, bravo two
    //a handful made later: kept in the index, the table as it was
    CidCache::InlineRecipes = 16;
    Put(D / "d.bin", "delta");
    const auto F3 = CidCache::Folder(D, Cache);
    CHECK(Has(F3, CidOf("delta")) && Has(F3, CidOf("alpha")) && Has(F3, CidOf("bravo two")));
    CHECK(Tables(Cache) == Ts);
    { std::set<std::string> M; const nlohmann::json R2 = CidCache::Recipes({ D }, { CidOf("delta"), CidOf("alpha") }, Cache, M); CHECK(M.empty()); CHECK(R2.contains(CidOf("delta"))); }
    //a tabled file changed, made again into the index: its lines in the table (still there) no longer read
    Put(D / "a.bin", "alpha two");
    fs::last_write_time(D / "a.bin", fs::last_write_time(D / "a.bin") + std::chrono::seconds(5));
    const auto F4 = CidCache::Folder(D, Cache);
    CHECK(Has(F4, CidOf("alpha two")) && !Has(F4, CidOf("alpha")));
    CHECK(Tables(Cache) == Ts);
    { std::set<std::string> M; CidCache::Recipes({ D }, { CidOf("alpha"), CidOf("alpha two"), CidOf("bravo two") }, Cache, M); CHECK(M == std::set<std::string>({ CidOf("alpha") })); }
    fs::remove_all(D); fs::remove_all(Cache);
}

//An open line's record kept as it was while the table is written again for files hashed now (before the opens are
//gone through): its lines stay in the table. Teeth: keep only the lines of the records the index holds when the files
//have been gone through.
TEST(cidcache_an_open_lines_tabled_record_outlives_a_new_table)
{
    Knobs K;
    CidCache::InlineRecipes = 0;
    const fs::path D = Fresh("opentab"), Cache = Fresh("opentabcache");
    const auto Img = toyContent({ {"d", 1, 0, 0}, {"d/a.txt", 0, 200, 5}, {"b.bin", 3, 205, 6} }, "HELLOWORLD0123456789", 200);
    const std::string Disc(Img.begin(), Img.end()), CDisc = CidOf(Disc), CA = CidOf("HELLO"), CB = CidOf("WO5678");
    Put(D / "disc.img", Disc);
    StoreZip(D / "disc.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tTOY\tvmdesc\t1\tdesc/TOY.json\nopen\t" + CDisc + "\tTOY\n"}, {"desc/TOY.json", kToyView} });
    const auto Has = [&](const std::vector<CidCache::Produced> &F, const std::string &C) { return std::any_of(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == C; }); };
    CHECK(Has(CidCache::Folder(D, Cache), CA));
    Put(D / "new.bin", "a file hashed now");                                 // (the table written again before the opens)
    const auto F2 = CidCache::Folder(D, Cache);
    CHECK(Has(F2, CA) && Has(F2, CB) && Has(F2, CidOf("a file hashed now")));
    std::set<std::string> M;
    CidCache::Recipes({ D }, { CA, CB }, Cache, M);
    CHECK(M.empty());
    fs::remove_all(D); fs::remove_all(Cache);
}

//An older build's cache (one JSON file, version 4) is kept as an index and a table the first time it is read, its
//recipes as they were: nothing hashed again (a recipe here no hash of the file would give proves it), its wrong
//verdicts of another build judged again; read from the table after. One of another version is no cache. Teeth: hash
//the folder again; keep another build's wrong verdict; take a cache of another version.
TEST(cidcache_an_older_builds_cache_is_kept_as_a_table_without_hashing_again)
{
    Knobs K;
    const fs::path D = Fresh("legacy"), D2 = Fresh("legacy2"), Cache = Fresh("legacycache");
    Put(D / "real.bin", "real bytes"); Put(D2 / "real.bin", "real bytes");
    const auto Old = [&](const fs::path &Dir, int Version) {
        struct stat St {};
        CHECK(::stat((Dir / "real.bin").c_str(), &St) == 0);
        const nlohmann::json Stamp = nlohmann::json::array({ static_cast<uint64_t>(St.st_size), int64_t(St.st_mtim.tv_sec) * 1000000000 + St.st_mtim.tv_nsec,
                                                             static_cast<uint64_t>(St.st_ino), int64_t(St.st_ctim.tv_sec) * 1000000000 + St.st_ctim.tv_nsec });
        nlohmann::json J = { {"version", Version}, {"judge", "an older build"}, {"package", Dir.string()} };
        J["files"]["real.bin"] = { {"stamp", Stamp}, {"produced", nlohmann::json::array({
            nlohmann::json::array({ "bafkreinotthehashofthisfile", { {"kind", "plain"}, {"size", 10}, {"file", "real.bin"} }, 1 }),
            nlohmann::json::array({ "bafkreiwrongforanotherbuild", { {"kind", "range"}, {"size", 4}, {"src", "bafkreinotthehashofthisfile"}, {"a", 0}, {"b", 4} }, -1 }) })} };
        Put(Cache / (FolderHash(Dir) + ".json"), J.dump());
    };
    Old(D, 4); Old(D2, 3);
    const auto Has = [](const std::vector<CidCache::Produced> &F, const std::string &C, int State) { return std::any_of(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == C && X.State == State; }); };
    const auto F = CidCache::Folder(D, Cache, nullptr, /*CheckLines=*/false);
    CHECK(Has(F, "bafkreinotthehashofthisfile", 1));
    CHECK(Has(F, "bafkreiwrongforanotherbuild", 0));                         // judged again by this build
    CHECK(!Has(F, CidOf("real bytes"), 1));
    CHECK(fs::exists(Cache / (FolderHash(D) + ".v5.json")) && Tables(Cache).size() == 1);
    fs::remove(Cache / (FolderHash(D) + ".json"));                           // read from the table now
    CHECK(Has(CidCache::Folder(D, Cache, nullptr, false), "bafkreinotthehashofthisfile", 1));
    const auto F2 = CidCache::Folder(D2, Cache, nullptr, false);             // another version: worked out again
    CHECK(Has(F2, CidOf("real bytes"), 1) && !Has(F2, "bafkreinotthehashofthisfile", 1));
    fs::remove_all(D); fs::remove_all(D2); fs::remove_all(Cache);
}

//What was checked goes into checked.tab (sorted by key) once checked.json grows past its size: found there after, not
//checked again; an older build's big checked.json is streamed into it as it is read, the newest verdict of a key kept.
//Teeth: look in checked.json alone; keep the oldest verdict; leave checked.json as it was after it went into the table.
TEST(cidcache_what_was_checked_goes_into_a_sorted_table_the_newest_verdict_kept)
{
    Knobs K;
    const fs::path Store = Fresh("ctstore"), Cache = Fresh("ctcache");
    const std::string A = "first checked file", B = "second checked file, longer";
    const std::string CA = CidOf(A), CB = CidOf(B);
    std::string Err;
    const std::string ZA = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(A.data()), A.size(), Err);
    const std::string ZB = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(B.data()), B.size(), Err);
    StoreZip(Store / "s.vgtz", { {"TREE.txt", "VGTREE 2\nnew\ta.dat\t" + std::to_string(A.size()) + "\t" + CA + "\tadd/a.zst\nnew\tb.dat\t"
                                   + std::to_string(B.size()) + "\t" + CB + "\tadd/b.zst\n"}, {"add/a.zst", ZA}, {"add/b.zst", ZB} });
    size_t Saves = 0;
    CidCache::OnRecipesSaved = [&]() { ++Saves; };
    CidCache::RecipeSaveSeconds = 0;                                         // (a save per check: Saves counts checks)
    CidCache::CheckedSideBytes = 1;                                          // every save into the table
    const auto Run = [&]() { std::set<std::string> M; const nlohmann::json R = CidCache::Recipes({ Store }, { CA, CB }, Cache, M); CHECK(M.empty()); CHECK(R.contains(CA) && R.contains(CB)); };
    Run();
    CHECK_EQ(Saves, size_t(2));
    const auto Side = [&]() { std::ifstream In(Cache / "checked.json", std::ios::binary); return nlohmann::json::parse(In, nullptr, false); };
    CHECK(Side() == nlohmann::json::object());
    auto Ls = LinesOf(Cache / "checked.tab");
    CHECK_EQ(Ls.size(), size_t(2));
    if (Ls.size() != 2) return;
    CHECK(Ls[0] < Ls[1]);
    CHECK(Ls[0].substr(Ls[0].find('\t') + 1) == "true" && Ls[1].substr(Ls[1].find('\t') + 1) == "true");
    Saves = 0;
    Run();                                                                   // found in the table: none checked again
    CHECK_EQ(Saves, size_t(0));
    //an older build's checked.json (one verdict newer than the table's: not a verdict, so checked again)
    const std::string KA = Ls[0].substr(0, Ls[0].find('\t'));
    Put(Cache / "checked.json", nlohmann::json({ {KA, "not a verdict"} }).dump());
    Run();
    CHECK_EQ(Saves, size_t(1));
    CHECK(Side() == nlohmann::json::object());
    Ls = LinesOf(Cache / "checked.tab");
    CHECK(Ls.size() == 2 && Ls[0] == KA + "\ttrue");
    fs::remove_all(Store); fs::remove_all(Cache);
}

//Only what is needed is read and checked: a recipe of a CID nothing asked for, and of nothing it is made of, is never
//checked (a launch's work and memory follow what it needs, not all its packages store). Teeth: walk every recipe of the
//folder.
TEST(cidcache_recipes_check_only_what_the_needed_files_are_made_of)
{
    Knobs K;
    const fs::path Store = Fresh("onlystore"), Cache = Fresh("onlycache");
    const std::string A = "a file the launch needs", B = "a file nothing asks for";
    std::string Err;
    const std::string ZA = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(A.data()), A.size(), Err);
    const std::string ZB = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(B.data()), B.size(), Err);
    StoreZip(Store / "s.vgtz", { {"TREE.txt", "VGTREE 2\nnew\ta.dat\t" + std::to_string(A.size()) + "\t" + CidOf(A) + "\tadd/a.zst\nnew\tb.dat\t"
                                   + std::to_string(B.size()) + "\t" + CidOf(B) + "\tadd/b.zst\n"}, {"add/a.zst", ZA}, {"add/b.zst", ZB} });
    size_t Saves = 0;
    CidCache::OnRecipesSaved = [&]() { ++Saves; };
    CidCache::RecipeSaveSeconds = 0;
    std::set<std::string> M;
    const nlohmann::json R = CidCache::Recipes({ Store }, { CidOf(A) }, Cache, M);
    CHECK(M.empty() && R.size() == 1 && R.contains(CidOf(A)));
    CHECK_EQ(Saves, size_t(1));
    fs::remove_all(Store); fs::remove_all(Cache);
}

//The launch's recipes file is written as it is made: the very bytes of the result (an object, keys in order) and named
//by them. Teeth: leave out a separator; name it by part of its bytes.
TEST(cidcache_the_launchs_recipes_file_is_the_result_written_as_it_is_made)
{
    const fs::path D = Fresh("stream"), Cache = Fresh("streamcache");
    Put(D / "one.bin", "one"); Put(D / "two.bin", "two"); Put(D / "three.bin", "three \"quoted\"");
    StoreZip(D / "z.zip", { {"m.txt", "member"} });
    std::set<std::string> Need = { CidOf("one"), CidOf("two"), CidOf("three \"quoted\""), CidOf("member") };
    json Sj = { {"layers", json::array({ { {"type", "cids"}, {"folders", json::array({ D.string() })}, {"files", json::array()} } })} };
    for (const auto &C : Need) Sj["layers"][0]["files"].push_back(json::array({ C, 1, C }));
    CHECK_EQ(CidCache::UseRecipes(Sj, Cache), size_t(0));
    const fs::path RF = Sj["layers"][0]["source"].get<std::string>();
    std::ifstream In(RF, std::ios::binary);
    const std::string Bytes((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    std::set<std::string> Missing;
    CHECK(Bytes == CidCache::Recipes({ D }, Need, Cache / "cids", Missing).dump());
    CHECK_EQ(RF.filename().string(), HexOf(Cid::Sha256(Bytes)).substr(0, 32) + ".json");
    fs::remove_all(D); fs::remove_all(Cache);
}

// ---- what the cache keeps is believed only for what it describes (30 December) ----------------------------------------

namespace {

//A view that reads one side input: its file "s" is the side's first byte, then two bytes of what it opens (at 200)
const char *kSidedView = R"J({"NAME": "s", "ISA": 10, "MODE": "VIEW", "NAMES": "utf-8", "SIDES": 2, "REGISTERS": {"x": 1}, "ENTRY": "@v",
    "CODE": ["@v", "echar 115", "set x (sbyte 1 0)", "wbyte x", "epart 200 2", "efin", "end"]})J";

bool FolderMakes(const fs::path &D, const fs::path &Cache, const std::string &C, bool CheckLines = true)
{
    const auto F = CidCache::Folder(D, Cache, nullptr, CheckLines);
    return std::any_of(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == C; });
}

//The index the cache keeps of one folder (not checked.json)
fs::path IndexOf(const fs::path &Cache)
{
    for (const auto &E : fs::directory_iterator(Cache))
        if (E.path().extension() == ".json" && E.path().filename() != "checked.json") return E.path();
    return {};
}

//San Andreas's storage in small: an installer's header; a disc that is no file of the folder, stored as pieces of that
//header and opened, so that it lists the header as its member; a cabinet's content (a plain file) opened with a side
//input. Plain: the header is a plain file of the folder, the side input a range of it the tree makes. Stretch: the side
//input is also made of a stretch of the disc, which the tree says the header is a range of. HeaderMade: the header is
//no plain file (the tree makes it from one), and is itself the side input; and another cabinet is opened before it,
//whose side input is made of the disc by a line that does not read (its add member is not in the tree).
//The cabinet's one file is Member.
struct DiscAndCabinet
{
    enum Shape { Plain, Stretch, HeaderMade };
    std::string Hdr = "HEADER-0123456789-abcdefghijklmnopqrstuvwxyz", Disc, Cab = std::string(200, '\0') + "HELLOWORLD", Member, CMember;
    DiscAndCabinet(const fs::path &D, const char *HeaderFile, Shape Sh)
    {
        const auto Img = toyContent({ {"data1.hdr", 0, 200, (uint32_t)Hdr.size()}, {"z.bin", 0, 200 + (uint32_t)Hdr.size(), 4} }, Hdr + "ZZZZ", 200);
        Disc.assign(Img.begin(), Img.end());
        const std::string MidB = Disc.substr(150), Side = Sh == HeaderMade ? Hdr : Hdr.substr(0, 8) + (Sh == Stretch ? MidB.substr(0, 4) : std::string());
        const std::string CHdr = CidOf(Hdr), CDisc = CidOf(Disc), CMid = CidOf(MidB), CSide = CidOf(Side), HN = std::to_string(Hdr.size());
        Member = Side.substr(0, 1) + "HE"; CMember = CidOf(Member);
        Put(D / HeaderFile, Sh == HeaderMade ? "0123456789" + Hdr : Hdr);
        Put(D / "cab.content", Cab);
        std::string Err;
        const std::string New = Disc.substr(0, 200) + "ZZZZ";
        const std::string ZNew = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(New.data()), New.size(), Err);
        std::string T = "VGTREE 2\nenc\tTOY\tvmdesc\t1\tdesc/TOY.json\nenc\tS\tvmdesc\t1\tdesc/S.json\n"
            "open\t" + CDisc + "\tTOY\nopen\t" + CidOf(Cab) + "," + CSide + "\tS\n"
            "pieces\tdisc.img\t" + std::to_string(Disc.size()) + "\t" + CDisc + "\tadd/d.zst\tnew 200, " + CHdr + " 0.." + HN + ", new 4\n";
        if (Sh == Plain) T += "range\tside.bin\t8\t" + CSide + "\t" + CHdr + "\t0..8\n";
        if (Sh == HeaderMade)
        {
            const std::string Cab2 = std::string(200, '\0') + "WORLDHELLO", CS1 = CidOf("a side input that is never made");
            Put(D / "cab2.content", Cab2);
            T = "VGTREE 2\nenc\tTOY\tvmdesc\t1\tdesc/TOY.json\nenc\tS\tvmdesc\t1\tdesc/S.json\n"
                "open\t" + CDisc + "\tTOY\nopen\t" + CidOf(Cab2) + "," + CS1 + "\tS\nopen\t" + CidOf(Cab) + "," + CSide + "\tS\n"
                "pieces\tdisc.img\t" + std::to_string(Disc.size()) + "\t" + CDisc + "\tadd/d.zst\tnew 200, " + CHdr + " 0.." + HN + ", new 4\n"
                "range\tdata1.hdr\t" + HN + "\t" + CHdr + "\t" + CidOf("0123456789" + Hdr) + "\t10.." + std::to_string(10 + Hdr.size()) + "\n"
                "pieces\ts1.bin\t12\t" + CS1 + "\tadd/gone.zst\tnew 4, " + CDisc + " 0..8\n";
        }
        if (Sh == Stretch)
            T += "range\tmid.bin\t" + std::to_string(MidB.size()) + "\t" + CMid + "\t" + CDisc + "\t150.." + std::to_string(Disc.size()) + "\n"
                 "range\thdr.again\t" + HN + "\t" + CHdr + "\t" + CMid + "\t50.." + std::to_string(50 + Hdr.size()) + "\n"
                 "pieces\tside.bin\t12\t" + CSide + "\t-\t" + CHdr + " 0..8, " + CMid + " 0..4\n";
        StoreZip(D / "s.vgtz", { {"TREE.txt", T}, {"desc/TOY.json", kToyView}, {"desc/S.json", kSidedView}, {"add/d.zst", ZNew} });
    }
    //the cabinet's content copied anew: the same bytes, another file
    void CopyCabinetAnew(const fs::path &D) const { fs::remove(D / "cab.content"); Put(D / "cab.new", Cab); fs::rename(D / "cab.new", D / "cab.content"); }
};

} // namespace

//SAN ANDREAS, VICE CITY (28 and 30 December): "nothing in its package makes %GameDir%/anim/anim.img and 377 more", in a
//HOME that had read the package before. The first read of the folder lists the cabinet's files. Then the cabinet's
//content is copied anew (the queue stages a package again for every run, at the same path): the disc's open, named by
//the disc's CID, is kept, and the cabinet's, named by its file, is made again. Its side input was then put together
//with the header "as a range of the disc", the disc's kept open saying so, and the disc of pieces of the header: "go
//round in a ring". That failure was kept too, every file of the cabinet was made by nothing from then on, and the
//builder refused a package its storage makes whole.
//Teeth: take a line whose input is being made as if that input were made (each CID's first line, whatever it reads).
TEST(cidcache_an_open_made_again_beside_one_kept_lists_the_files_it_listed)
{
    const fs::path D = Fresh("ringopen"), Cache = Fresh("ringopencache"), Scratch = Fresh("ringopenscratch");
    const DiscAndCabinet K(D, "data1.hdr", DiscAndCabinet::Plain);
    CHECK(FolderMakes(D, Cache, K.CMember));
    K.CopyCabinetAnew(D);
    CHECK(FolderMakes(D, Cache, K.CMember));
    //the builder, over the same cache: the node that names the cabinet's file opens, and the file is its bytes
    nlohmann::ordered_json N;
    N["LABEL"] = "Game";
    N["FILES"]["%GameDir%/s"] = nlohmann::ordered_json::array({ K.Member.size(), K.CMember });
    std::string Err;
    auto Src = Build::StoredSource::Open(N, { D.string() }, Cache.string(), (Scratch / "s").string(), "Game", &Err);
    CHECK_EQ(Err, std::string());
    CHECK(Src != nullptr);
    std::vector<Build::SourceEntry> L;
    if (Src && Src->List(&L, nullptr) && L.size() == 1)
    {
        std::string BE;
        const auto F = Src->Bytes(L[0], &BE);
        CHECK_EQ(BE, std::string());
        CHECK(F && std::string(reinterpret_cast<const char *>(F->P), F->N) == K.Member);
    }
    else CHECK(false);
    Src.reset();
    fs::remove_all(D); fs::remove_all(Cache); fs::remove_all(Scratch);
}

//A line whose input goes round in a ring is passed over, and nothing is concluded from it: the header is first tried as
//a range of a stretch of the disc (the disc is being made of the header: a ring), then read from its plain file; the
//stretch and the disc, which could not be made while the header was being made, are made once it is. Teeth: remember
//the disc as made by nothing when a ring stood in its way; remember the stretch so when the ring was further down.
TEST(cidcache_what_a_ring_stood_in_the_way_of_is_made_once_the_ring_is_gone)
{
    const fs::path D = Fresh("ringway"), Cache = Fresh("ringwaycache");
    const DiscAndCabinet K(D, "z-data1.hdr", DiscAndCabinet::Stretch);       // (the tree's lines come before the plain file)
    CHECK(FolderMakes(D, Cache, K.CMember));
    K.CopyCabinetAnew(D);
    CHECK(FolderMakes(D, Cache, K.CMember));
    fs::remove_all(D); fs::remove_all(Cache);
}

//A file given its line for one open keeps that line when a later open asks for it. The disc's open is kept from an
//earlier read, so the header has a line as a range of the disc from the start. An open that fails for its own reasons
//asked for the disc: the disc was given its line, pieces of the header, and the header its own, a range of a plain
//file (the disc's range passed over: a ring); neither was made, that open's own line not reading. The cabinet's open
//then asks for the header: by the line it has, not chosen again now that the disc "is there", which would lead from
//the disc back to the header. Read as the builder reads a folder (no line checked). Teeth: choose a file's line again
//each time it is asked for.
TEST(cidcache_a_file_given_its_line_for_one_open_keeps_it_for_the_next)
{
    const fs::path D = Fresh("ringnext"), Cache = Fresh("ringnextcache");
    const DiscAndCabinet K(D, "g.bin", DiscAndCabinet::HeaderMade);
    CHECK(FolderMakes(D, Cache, K.CMember, false));
    K.CopyCabinetAnew(D);
    CHECK(FolderMakes(D, Cache, K.CMember, false));
    fs::remove_all(D); fs::remove_all(Cache);
}

//What an open reads is put together from lines that name one input many times (a disc's line names one file in dozens
//of pieces) and from lines whose inputs nothing makes: each CID is gone through once, however many lines lead to it.
//Teeth: go through a made CID again each time a line names it; go through a CID nothing makes again each time (either
//doubles the work at every level, and forty levels never come back).
TEST(cidcache_what_an_open_reads_is_gone_through_once_however_many_lines_lead_to_it)
{
    const fs::path D = Fresh("deepopen"), Cache = Fresh("deepopencache");
    const int Levels = 40;
    std::string B(64, '\0');
    for (size_t I = 0; I < B.size(); ++I) B[I] = static_cast<char>('0' + I);
    Put(D / "base.bin", B);
    std::string T;
    //made: each level the one below it, turned by one byte, named twice by its line
    std::string Below = CidOf(B), Top = B;
    for (int I = Levels - 1; I >= 0; --I)
    {
        Top = Top.substr(1) + Top.substr(0, 1);
        const std::string C = CidOf(Top);
        T += "pieces\tl" + std::to_string(I) + "\t64\t" + C + "\t-\t" + Below + " 1..64, " + Below + " 0..1\n";
        Below = C;
    }
    const std::string CTop = Below;
    //made by nothing: each level two lines over the one below it, the last by none
    const auto Lost = [](int I) { return CidOf("made by nothing " + std::to_string(I)); };
    for (int I = 0; I < Levels; ++I)
        T += "range\tn" + std::to_string(I) + "\t4\t" + Lost(I) + "\t" + Lost(I + 1) + "\t0..4\n"
             "pieces\tn" + std::to_string(I) + "\t4\t" + Lost(I) + "\t-\t" + Lost(I + 1) + " 0..4\n";
    const std::string Cab = std::string(200, '\0') + "HELLOWORLD", Cab2 = std::string(200, '\0') + "WORLDHELLO";
    Put(D / "cab.content", Cab); Put(D / "cab2.content", Cab2);
    StoreZip(D / "s.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tS\tvmdesc\t1\tdesc/S.json\nopen\t" + CidOf(Cab) + "," + CTop + "\tS\nopen\t" + CidOf(Cab2) + "," + Lost(0) + "\tS\n" + T},
                             {"desc/S.json", kSidedView} });
    const auto F = CidCache::Folder(D, Cache);
    const auto Has = [&](const std::string &C) { return std::any_of(F.begin(), F.end(), [&](const CidCache::Produced &X) { return X.Cid == C; }); };
    CHECK(Has(CidOf(Top.substr(0, 1) + "HE")));
    CHECK(!Has(CidOf("WWO")) && !Has(CidOf(std::string(1, '\0') + "WO")));   // (its side input is made by nothing: it lists none)
    fs::remove_all(D); fs::remove_all(Cache);
}

//An open that failed is no answer to keep. A package read while a file of it was not there yet (a staging cut short):
//the disc its tree opens could not be made, and that was kept, named by the disc's CID, which says nothing of what the
//folder holds. Once the file is there the open is tried again and the disc's files are made. Teeth: keep a failed open
//for as long as the build's name stands.
TEST(cidcache_an_open_that_failed_is_tried_again)
{
    const fs::path D = Fresh("openagain"), Cache = Fresh("openagaincache");
    const auto Img = toyContent({ {"d", 1, 0, 0}, {"d/a.txt", 0, 200, 5}, {"b.bin", 3, 205, 6} }, "HELLOWORLD0123456789", 200);
    const std::string Disc(Img.begin(), Img.end()), Big = "0123456789" + Disc + "tail", CA = CidOf("HELLO");
    StoreZip(D / "disc.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tTOY\tvmdesc\t1\tdesc/TOY.json\nopen\t" + CidOf(Disc) + "\tTOY\n"
        "range\tdisc.img\t" + std::to_string(Disc.size()) + "\t" + CidOf(Disc) + "\t" + CidOf(Big) + "\t10.." + std::to_string(10 + Disc.size()) + "\n"}, {"desc/TOY.json", kToyView} });
    CHECK(!FolderMakes(D, Cache, CA));                                       // (what the disc is a range of is not there)
    Put(D / "big.bin", Big);
    CHECK(FolderMakes(D, Cache, CA));
    fs::remove_all(D); fs::remove_all(Cache);
}

//A file's record that says the file did not read is no answer to keep either: a read that failed for the moment's sake
//(the disk's, the process's) left the file making nothing for as long as its size and times stood. The record such a
//read leaves is put in the index by hand; the file is read again. Teeth: keep a record by its stamp whatever it says.
TEST(cidcache_a_file_that_did_not_read_is_read_again)
{
    const fs::path D = Fresh("readagain"), Cache = Fresh("readagaincache");
    const std::string Disc = std::string(100, 'x') + "PAYLOAD" + std::string(20, 'y'), CP = CidOf("PAYLOAD");
    Put(D / "disc.bin", Disc);
    StoreZip(D / "t.vgtz", { {"TREE.txt", "VGTREE 2\nrange\tp.bin\t7\t" + CP + "\t" + CidOf(Disc) + "\t100..107\n"} });
    CHECK(FolderMakes(D, Cache, CP));
    const fs::path CF = IndexOf(Cache);
    CHECK(!CF.empty());
    json J = json::parse(std::ifstream(CF));
    CHECK(J["files"].contains("t.vgtz"));
    J["files"]["t.vgtz"] = { {"stamp", J["files"]["t.vgtz"]["stamp"]}, {"error", "its bytes do not read"}, {"produced", json::array()} };
    Put(CF, J.dump());
    CHECK(FolderMakes(D, Cache, CP));
    fs::remove_all(D); fs::remove_all(Cache);
}

//A line found not to make its CID is not what an open reads: the side input's first line makes other bytes, which the
//first read finds out (the open fails, and the folder's lines are checked after it); the open is tried again at the
//next read, and takes the line that does make it. Teeth: put a line found wrong among what an open reads.
TEST(cidcache_an_open_does_not_read_a_line_found_wrong)
{
    const fs::path D = Fresh("wrongline"), Cache = Fresh("wronglinecache");
    const std::string Base = "notthese" + std::string("SIDEBYTE"), Cab = std::string(200, '\0') + "HELLOWORLD", CSide = CidOf("SIDEBYTE"), CM = CidOf("SHE");
    Put(D / "base.bin", Base); Put(D / "cab.content", Cab);
    StoreZip(D / "s.vgtz", { {"TREE.txt", "VGTREE 2\nenc\tS\tvmdesc\t1\tdesc/S.json\nopen\t" + CidOf(Cab) + "," + CSide + "\tS\n"
        "range\tside.bin\t8\t" + CSide + "\t" + CidOf(Base) + "\t0..8\n"
        "range\tside.bin\t8\t" + CSide + "\t" + CidOf(Base) + "\t8..16\n"}, {"desc/S.json", kSidedView} });
    CHECK(!FolderMakes(D, Cache, CM));
    CHECK(FolderMakes(D, Cache, CM));
    fs::remove_all(D); fs::remove_all(Cache);
}

#ifndef _WIN32
//A table is written from sorted runs spilled to the disk the cache is on. A run that does not go to disk whole (the
//disk full for a moment: a file-size limit stands in for it, lifted once the tree is read) fails the table: written
//from what was left of the runs, it lacked lines its index said it held, and the files those lines make were made by
//nothing for as long as the tree's stamp stood. The failed table leaves no record of the files hashed for it; they are
//read again. Teeth: write the table from whatever the runs hold.
TEST(cidcache_a_table_whose_lines_did_not_all_reach_the_disk_is_not_written)
{
    Knobs K;
    CidCache::InlineRecipes = 0;
    CidCache::SortRunBytes = 2048;
    const fs::path D = Fresh("fullspill"), Cache = Fresh("fullspillcache");
    std::string Base(400, '\0');
    for (size_t I = 0; I < Base.size(); ++I) Base[I] = static_cast<char>((I * 37) ^ (I >> 3));
    Put(D / "base.bin", Base);
    std::string T = "VGTREE 2\n";
    std::set<std::string> Need;
    for (size_t I = 1; I <= 150; ++I)
    {
        const std::string C = CidOf(Base.substr(0, I));
        Need.insert(C);
        T += "range\tf" + std::to_string(I) + ".bin\t" + std::to_string(I) + "\t" + C + "\t" + CidOf(Base) + "\t0.." + std::to_string(I) + "\n";
    }
    StoreZip(D / "t.vgtz", { {"TREE.txt", T} });
    struct rlimit Old {};
    getrlimit(RLIMIT_FSIZE, &Old);
    struct rlimit Small = Old; Small.rlim_cur = 512;
    auto *OldHandler = signal(SIGXFSZ, SIG_IGN);                              // a short write, not a kill
    size_t Calls = 0;
    CidCache::OnInlineHeld = [&](size_t) { if (++Calls == 2) setrlimit(RLIMIT_FSIZE, &Old); };   // (base.bin, then the tree: room again)
    setrlimit(RLIMIT_FSIZE, &Small);
    CidCache::Folder(D, Cache);
    setrlimit(RLIMIT_FSIZE, &Old);
    signal(SIGXFSZ, OldHandler);
    CidCache::OnInlineHeld = nullptr;
    CHECK_EQ(Calls, size_t(2));
    const auto F = CidCache::Folder(D, Cache);
    size_t Made = 0;
    for (const auto &X : F) Made += Need.count(X.Cid);
    CHECK_EQ(Made, Need.size());
    fs::remove_all(D); fs::remove_all(Cache);
}
#endif

//The index says how big the table written beside it is, and a table of another size is not its table: one cut short
//(a machine that stopped between the two files' writes leaves the index naming a table that is empty) holds none of
//the lines the index says it does, and the files it held are read again. Teeth: read whatever table has the name.
TEST(cidcache_a_table_cut_short_is_not_the_indexs_table)
{
    Knobs K;
    CidCache::InlineRecipes = 0;
    const fs::path D = Fresh("cuttable"), Cache = Fresh("cuttablecache");
    const std::string Disc = std::string(100, 'x') + "PAYLOAD" + std::string(20, 'y'), CP = CidOf("PAYLOAD");
    Put(D / "disc.bin", Disc);
    StoreZip(D / "t.vgtz", { {"TREE.txt", "VGTREE 2\nrange\tp.bin\t7\t" + CP + "\t" + CidOf(Disc) + "\t100..107\n"} });
    CHECK(FolderMakes(D, Cache, CP));
    const auto Ts = Tables(Cache);
    CHECK_EQ(Ts.size(), size_t(1));
    if (Ts.size() == 1) fs::resize_file(Ts[0], 0);
    CHECK(FolderMakes(D, Cache, CP));
    fs::remove_all(D); fs::remove_all(Cache);
}
