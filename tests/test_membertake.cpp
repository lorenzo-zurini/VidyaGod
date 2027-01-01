// A take through a container (spec 25.2; USER 31 December 2026: "The first node, with its image, completely describes
// the image, and all its members… the next node takes that and places it at a path", "taking a directory takes all
// inside it"): the members a node lists are taken by address and placed as files, a launch serves them from the taken
// node's delta, the builder's resolver and the proof compose the same files, and the repack's rewrite finds them.

#include <cstring>
#include "vgtest.h"
#include "cid.h"
#include "commit.h"
#include "d3proof.h"
#include "fold.h"
#include "layerspec.h"   // VidyaGodFS
#include "manifestmodel.h"
#include "node10.h"
#include "nodegraph.h"
#include "nodelower.h"
#include "overlay.h"
#include "resolve.h"
#include "state.h"
#include "store.h"
#include "vfsops.h"

#include <filesystem>
#include <fstream>
#include <set>
#include <zip.h>

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

fs::path Fresh(const char *Tag)
{
    fs::path D = fs::temp_directory_path() / (std::string("vg_membertake_") + Tag);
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

std::string Slurp(const fs::path &P) { std::ifstream In(P, std::ios::binary); return std::string((std::istreambuf_iterator<char>(In)), {}); }

void StoreZip(const fs::path &P, const std::vector<std::pair<std::string, std::string>> &Members)
{
    std::error_code Ec;
    fs::create_directories(P.parent_path(), Ec);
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

// A package of one node, "disc": a folder holding a zip of four members and a file beside it, committed by the builder
struct Disc
{
    fs::path D, W;
    decltype(Build::Table::Open(std::string())) Store;
    std::string A, B, Skip, C, Cid;
    Disc(const char *Tag) : D(Fresh((std::string(Tag) + "pkg").c_str())), W(Fresh((std::string(Tag) + "work").c_str())), Store(Build::Table::Open((W / "store").string()))
    {
        A = std::string(5000, 'a') + "A"; B = std::string(70000, 'b') + "B"; Skip = "a link nobody installs"; C = std::string(3000, 'c') + "C";
        for (size_t I = 0; I < B.size(); ++I) B[I] = static_cast<char>(B[I] ^ static_cast<char>(I * 31));     // (bytes no other member has)
        StoreZip(W / "src" / "disc.zip", { {"pc/a.txt", A}, {"pc/sub/b.bin", B}, {"pc/skip.url", Skip}, {"other/c.txt", C} });
        Put(W / "src" / "readme.txt", "beside the zip, in no container");
    }
    bool Commit(std::string &Err)
    {
        Build::CommitOptions O; O.CacheDir = (W / "cache").string(); O.FlatCache = (W / "flat").string();
        Build::CommitResult R;
        if (!Build::CommitFolder((W / "src").string(), D.string(), "disc", Store.get(), &R, &Err, O)) return false;
        Cid = R.NodeCid;
        return true;
    }
    ~Disc() { Store.reset(); fs::remove_all(D); fs::remove_all(W); }
};

} // namespace

//A node takes a folder of another node's zip, leaves one member out, and takes one more member to a name of its own
//that the folder also gives: the launch lists them from the taken node's file and serves their bytes from its delta.
//Teeth: lower each take as a list of its own (three reads of the node), serve the folder's a.txt where the later take
//places another member, serve what is left out or what lies beside the zip, read the bytes from the taker's own (absent)
//delta, or let the resolver or the proof compose other files than the mount shows; take nothing where a container's
//contents are taken whole (no place cut at the ':' after "#ZIP"), or lose the name a folder is placed under.
TEST(a_take_through_a_container_places_its_members_and_a_launch_serves_them)
{
    Disc K("serve");
    std::string Err;
    CHECK(K.Commit(Err));
    CHECK(Err.empty());
    //the disc's node lists the zip's members, each at its address
    std::set<std::string> Listed;
    CHECK(Node10::Read(Slurp(K.D / "disc.json"), nullptr, [&](const std::string &A, bool Gone, uint64_t, const std::string &) { if (!Gone) Listed.insert(A); return true; }, Err));
    CHECK(Listed.count("disc.zip#ZIP:pc/a.txt") && Listed.count("disc.zip#ZIP:pc/sub/b.bin") && Listed.count("disc.zip#ZIP:pc/skip.url") && Listed.count("disc.zip#ZIP:other/c.txt"));
    CHECK_EQ(Listed.size(), size_t(4));
    json Take = json::object();
    Take[K.Cid + "/FILES/disc.zip#ZIP:pc"] = "FILES/%GameDir%";
    Take[K.Cid + "/FILES/disc.zip#ZIP:pc/skip.url"] = false;
    Take[K.Cid + "/FILES/disc.zip#ZIP:other/c.txt"] = "FILES/%GameDir%/a.txt";
    const json Top = { {"LABEL", "Installed"}, {"TAKE", Take} };
    CHECK_EQ(Node10::Check(Top), std::string());
    Put(K.D / "Installed.json", Top.dump());
    json LT, LD;
    CHECK(NodeGraph::ReadTreeJsonBounded(K.D / "Installed.json", LT));
    CHECK(NodeGraph::ReadTreeJsonBounded(K.D / "disc.json", LD));
    CHECK(LT.contains("GEN10") && !LT["GEN10"].contains("ERROR"));
    if (!LT.contains("GEN10") || LT["GEN10"].contains("ERROR")) return;
    //lowered: ONE list of members for the two takes, what is left out with it, placed at the variable's folder
    CHECK_EQ(LT["LAYERS"].size(), size_t(1));
    CHECK_EQ(LT["LAYERS"][0]["TARGET"], json("FILES/%GameDir%"));
    CHECK_EQ(LT["LAYERS"][0]["MEMBERS"]["NODE"], json(K.Cid));
    CHECK_EQ(LT["LAYERS"][0]["MEMBERS"]["TAKES"], json::parse(R"J([["disc.zip#ZIP:pc",""],["disc.zip#ZIP:other/c.txt","a.txt"]])J"));
    CHECK_EQ(LT["LAYERS"][0]["MEMBERS"]["LEAVE"], json::parse(R"J(["disc.zip#ZIP:pc/skip.url"])J"));
    const std::string TopCid = LT["GEN10"]["CID"].get<std::string>();
    Fold::Library Lib;
    Lib.Nodes[TopCid] = { &LT, K.D.string() };
    Lib.Nodes[K.Cid] = { &LD, K.D.string() };
    const Fold::Plan P = Fold::Resolve(Lib, TopCid);
    CHECK(P.Error.empty());
    const auto Ops = NodeLower::ContentOps(P);
    CHECK_EQ(Ops.size(), size_t(1));
    if (Ops.size() != 1) return;
    const json L = ManifestModel::MakeVfsSpecLayer(Ops[0].second, (K.D / "Installed.json").string(), "G");
    CHECK(!L.contains("error"));
    CHECK_EQ(L.value("deltaNode", std::string()), K.Cid);                           // the bytes are the disc's delta's
    CHECK_EQ(fs::path(L.value("delta", std::string())).filename().string(), std::string("disc.vgtz"));
    CHECK_EQ(L["files"].size(), size_t(2));
    {
        json Sj = { {"mountpoint", "/m"}, {"readonly", true}, {"layers", json::array({ L })} };
        Spec Sp; CHECK(ParseSpecText(Sj.dump(), Sp, Err)); VfsState S; CHECK(S.Init(Sp, Err));
        CHECK(ReadAll(S, "G/sub/b.bin") == K.B);
        CHECK(ReadAll(S, "G/a.txt") == K.C);                                        // the later take's member, not the folder's a.txt
        CHECK_EQ(ReadAll(S, "G/skip.url"), std::string("<open failed>"));           // left out
        CHECK_EQ(ReadAll(S, "G/readme.txt"), std::string("<open failed>"));         // beside the zip: not what was taken
        CHECK_EQ(ReadAll(S, "G/pc/a.txt"), std::string("<open failed>"));           // placed, not at its path in the zip
    }
    //the builder's resolver and the proof compose the same two files
    Build::StateRoot St{};
    CHECK(Build::NodeState(*K.Store, (K.D / "Installed.json").string(), &St, &Err));
    std::map<std::string, std::string> Has;
    Build::StateReader(*K.Store, St).ForEach([&](const Build::StateEntry &E) { if (E.K == Build::StateEntry::File) Has[E.Path] = E.Cid; return true; });
    CHECK_EQ(Has.size(), size_t(2));
    CHECK_EQ(Has["%GameDir%/a.txt"], CidOf(K.C));
    CHECK_EQ(Has["%GameDir%/sub/b.bin"], CidOf(K.B));
    Build::D3::Prover Pr;
    std::map<std::string, Build::D3::Prover::Seen> Seen;
    std::string Why;
    CHECK(Pr.State((K.D / "Installed.json").string(), &Seen, Why));
    CHECK_EQ(Why, std::string());
    CHECK_EQ(Seen.size(), size_t(2));
    CHECK(Seen.count("%GameDir%/a.txt") && Seen["%GameDir%/a.txt"].Cid == CidOf(K.C) && Seen.count("%GameDir%/sub/b.bin") && Seen["%GameDir%/sub/b.bin"].Cid == CidOf(K.B));
    //the most specific key decides (25.2): a folder left out, and one file inside it taken all the same
    {
        json T2 = json::object();
        T2[K.Cid + "/FILES/disc.zip#ZIP"] = "FILES/%GameDir%";
        T2[K.Cid + "/FILES/disc.zip#ZIP:pc"] = false;
        T2[K.Cid + "/FILES/disc.zip#ZIP:pc/sub/b.bin"] = "FILES/%GameDir%/kept.bin";
        Put(K.D / "Specific.json", json{ {"LABEL", "Specific"}, {"TAKE", T2} }.dump());
        Build::StateRoot S3{};
        CHECK(Build::NodeState(*K.Store, (K.D / "Specific.json").string(), &S3, &Err));
        std::map<std::string, std::string> H3;
        Build::StateReader(*K.Store, S3).ForEach([&](const Build::StateEntry &E) { if (E.K == Build::StateEntry::File) H3[E.Path] = E.Cid; return true; });
        CHECK_EQ(H3.size(), size_t(2));
        CHECK(H3["%GameDir%/other/c.txt"] == CidOf(K.C) && H3["%GameDir%/kept.bin"] == CidOf(K.B));
    }
    //a node's own removal comes after its takes, as at a launch: what it takes into a folder it removes is gone, for
    //the builder's resolver as for the proof
    {
        json T2 = json::object();
        T2[K.Cid + "/FILES/disc.zip#ZIP:pc"] = "FILES/%GameDir%/music";
        const std::string Mine = "the node's own file";
        json Nd = { {"LABEL", "Removes"}, {"TAKE", T2}, {"FILES", { {"%GameDir%", { {"music", { {".", nullptr}, {"mine.txt", json::array({ Mine.size(), CidOf(Mine) })} }} }} }} };
        CHECK_EQ(Node10::Check(Nd), std::string());
        Put(K.D / "Removes.json", Nd.dump());
        Build::StateRoot S4{};
        CHECK(Build::NodeState(*K.Store, (K.D / "Removes.json").string(), &S4, &Err));
        std::map<std::string, std::string> H4;
        Build::StateReader(*K.Store, S4).ForEach([&](const Build::StateEntry &E) { if (E.K == Build::StateEntry::File) H4[E.Path] = E.Cid; return true; });
        CHECK_EQ(H4.size(), size_t(1));
        CHECK(H4.count("%GameDir%/music/mine.txt") && !H4.count("%GameDir%/music/a.txt"));
        std::string PW;
        CHECK(Build::StateIsTheProofs(*K.Store, S4, (K.D / "Removes.json").string(), nullptr, &PW));
        CHECK_EQ(PW, std::string());
    }
    //one member taken to two places (a file an install lays down twice): a list of places, each a file
    {
        json T2 = json::object();
        T2[K.Cid + "/FILES/disc.zip#ZIP:other/c.txt"] = json::array({ "FILES/%GameDir%/one.txt", "FILES/%GameDir%/deep/two.txt" });
        const json Nd = { {"LABEL", "Twice"}, {"TAKE", T2} };
        CHECK_EQ(Node10::Check(Nd), std::string());
        Put(K.D / "Twice.json", Nd.dump());
        Build::StateRoot S5{};
        CHECK(Build::NodeState(*K.Store, (K.D / "Twice.json").string(), &S5, &Err));
        std::map<std::string, std::string> H5;
        Build::StateReader(*K.Store, S5).ForEach([&](const Build::StateEntry &E) { if (E.K == Build::StateEntry::File) H5[E.Path] = E.Cid; return true; });
        CHECK_EQ(H5.size(), size_t(2));
        CHECK(H5["%GameDir%/one.txt"] == CidOf(K.C) && H5["%GameDir%/deep/two.txt"] == CidOf(K.C));
        std::string PW;
        CHECK(Build::StateIsTheProofs(*K.Store, S5, (K.D / "Twice.json").string(), nullptr, &PW));
        json T3 = json::object();
        T3[K.Cid + "/FILES/disc.zip#ZIP:other/c.txt"] = json::array({ "FILES/%GameDir%/one.txt", json{ {"WHEN", "%v%==1"} } });
        CHECK(!Node10::Check(json{ {"LABEL", "x"}, {"TAKE", T3} }).empty());       // (a place of the list that is none)
    }
    //refused: a member taken to no place; a take of an address under which the node lists nothing
    json Bad = json::object(); Bad[K.Cid + "/FILES/disc.zip#ZIP:pc"] = true;
    CHECK(!Node10::Check(json{ {"LABEL", "x"}, {"TAKE", Bad} }).empty());
    json None = json::object(); None[K.Cid + "/FILES/disc.zip#ZIP:nothing/here"] = "FILES/%GameDir%";
    Put(K.D / "None.json", json{ {"LABEL", "None"}, {"TAKE", None} }.dump());
    Build::StateRoot S2{};
    CHECK(!Build::NodeState(*K.Store, (K.D / "None.json").string(), &S2, &Err));
    CHECK(Err.find("lists no member") != std::string::npos);
    //a container's contents taken whole (every member, at its path in the zip below the place), and a folder of it
    //placed under a name of its own (its members below that name): the resolver's files and the proof's
    const auto Composes = [&](const char *Label, const std::string &Address, const std::string &Place, const std::map<std::string, std::string> &Want) {
        json T = json::object(); T[K.Cid + "/FILES/" + Address] = Place;
        const json N = { {"LABEL", Label}, {"TAKE", T} };
        CHECK_EQ(Node10::Check(N), std::string());
        const std::string File = (K.D / (std::string(Label) + ".json")).string();
        Put(File, N.dump());
        Build::StateRoot Sr{};
        std::string E2, Why2;
        CHECK(Build::NodeState(*K.Store, File, &Sr, &E2));
        CHECK_EQ(E2, std::string());
        std::map<std::string, std::string> Built, Proven;
        Build::StateReader(*K.Store, Sr).ForEach([&](const Build::StateEntry &E) { if (E.K == Build::StateEntry::File) Built[E.Path] = E.Cid; return true; });
        Build::D3::Prover P2;
        std::map<std::string, Build::D3::Prover::Seen> Sn;
        CHECK(P2.State(File, &Sn, Why2));
        CHECK_EQ(Why2, std::string());
        for (const auto &[Path, V] : Sn) Proven[Path] = V.Cid;
        CHECK(Built == Want);
        CHECK(Proven == Want);
        fs::remove(File); };
    Composes("Whole", "disc.zip#ZIP", "FILES/%GameDir%/all", { {"%GameDir%/all/pc/a.txt", CidOf(K.A)}, {"%GameDir%/all/pc/sub/b.bin", CidOf(K.B)},
                                                               {"%GameDir%/all/pc/skip.url", CidOf(K.Skip)}, {"%GameDir%/all/other/c.txt", CidOf(K.C)} });
    Composes("Named", "disc.zip#ZIP:pc", "FILES/%GameDir%/in/here", { {"%GameDir%/in/here/a.txt", CidOf(K.A)}, {"%GameDir%/in/here/sub/b.bin", CidOf(K.B)},
                                                                      {"%GameDir%/in/here/skip.url", CidOf(K.Skip)} });
    //below an address: after a '/', or after a ':' where the address ends in a container's contents; a ':' is otherwise
    //a letter of a member's name, and an address is not below itself or below a name it only begins with
    CHECK(Node10::Under("disc.zip#ZIP:pc/a.txt", "disc.zip#ZIP:pc") && Node10::Under("disc.zip#ZIP:pc", "disc.zip#ZIP") && Node10::Under("d/disc.zip#ZIP:in.zip#ZIP:m", "d/disc.zip#ZIP:in.zip#ZIP"));
    CHECK(!Node10::Under("disc.zip#ZIP:pc:a", "disc.zip#ZIP:pc") && !Node10::Under("disc.zip:x", "disc.zip") && !Node10::Under("disc.zip#ZIP:pcx/a", "disc.zip#ZIP:pc")
          && !Node10::Under("disc.zip#ZIP:pc", "disc.zip#ZIP:pc") && !Node10::Under("disc.zip#ZIP", "disc.zip#ZIP:pc"));
}

//The repack's rewrite: of the files a node lists, the ones that are members of the linked node's containers become
//takes (a folder where one lines up, with what the node does not have left out; one member for a file under another
//name), and the rest stay its own. Teeth: take the folder without leaving out what the node lacks, take a small file
//or a file of other bytes (alone, or at a member's path inside a folder that is taken), lose a file that no member
//gives, or count bytes it does not give.
TEST(a_nodes_files_that_are_members_of_its_linked_node_become_takes)
{
    Disc K("rewrite");
    std::string Err;
    CHECK(K.Commit(Err));
    const std::string Own = "bytes no member has";
    json Files = json::object();
    Files["%GameDir%/a.txt"] = json::array({ K.A.size(), CidOf(K.A) });
    Files["%GameDir%/sub/b.bin"] = json::array({ K.B.size(), CidOf(K.B) });
    Files["%GameDir%/renamed.bin"] = json::array({ K.C.size(), CidOf(K.C) });
    Files["%GameDir%/own.txt"] = json::array({ Own.size(), CidOf(Own) });
    Files["%GameDir%/gone.txt"] = nullptr;
    Files["%GameDir%/run.sh"] = json::array({ K.A.size(), CidOf(K.A), "755" });     // (a mode is the node's own word)
    Files["%GameDir%/wiped"] = nullptr;                                             // (a folder the node removes, and fills again:
    Files["%GameDir%/wiped/b.bin"] = json::array({ K.B.size(), CidOf(K.B) });       //  a take there would be removed with it)
    Build::MemberTakes Mt;
    std::string PCid;
    CHECK(Build::TakeMembers((K.D / "disc.json").string(), Files, &PCid, &Mt, &Err));
    CHECK_EQ(PCid, K.Cid);
    CHECK_EQ(Mt.Take.size(), size_t(3));
    if (Mt.Take.size() == 3)
    {
        CHECK_EQ(Mt.Take[0].first, K.Cid + "/FILES/disc.zip#ZIP:pc");
        CHECK_EQ(Mt.Take[0].second, json("FILES/%GameDir%"));
        CHECK_EQ(Mt.Take[1].first, K.Cid + "/FILES/disc.zip#ZIP:other/c.txt");
        CHECK_EQ(Mt.Take[1].second, json("FILES/%GameDir%/renamed.bin"));
        CHECK_EQ(Mt.Take[2].first, K.Cid + "/FILES/disc.zip#ZIP:pc/skip.url");
        CHECK_EQ(Mt.Take[2].second, json(false));
    }
    CHECK_EQ(Mt.Files, uint64_t(3));
    CHECK_EQ(Mt.Bytes, uint64_t(K.A.size() + K.B.size() + K.C.size()));
    CHECK_EQ(Mt.Rest.dump(), json({ {"%GameDir%/own.txt", json::array({ Own.size(), CidOf(Own) })}, {"%GameDir%/gone.txt", nullptr},
                                    {"%GameDir%/run.sh", json::array({ K.A.size(), CidOf(K.A), "755" })}, {"%GameDir%/wiped", nullptr},
                                    {"%GameDir%/wiped/b.bin", json::array({ K.B.size(), CidOf(K.B) })} }).dump());
    //the node written with them is the same files as the listing (composed by the resolver from the node files)
    json Take = json::object();
    for (const auto &[Kk, V] : Mt.Take) Take[Kk] = V;
    json Node = { {"LABEL", "Installed"}, {"TAKE", Take}, {"FILES", Mt.Rest} };
    CHECK(Node10::NestNode(Node, Err));
    CHECK_EQ(Node10::Check(Node), std::string());
    Put(K.D / "Installed.json", Node.dump());
    Build::StateRoot St{};
    CHECK(Build::NodeState(*K.Store, (K.D / "Installed.json").string(), &St, &Err));
    std::map<std::string, std::string> Has;
    Build::StateReader(*K.Store, St).ForEach([&](const Build::StateEntry &E) { if (E.K == Build::StateEntry::File) Has[E.Path] = E.Cid; return true; });
    CHECK_EQ(Has.size(), size_t(6));
    CHECK(Has["%GameDir%/wiped/b.bin"] == CidOf(K.B));
    CHECK(Has["%GameDir%/a.txt"] == CidOf(K.A) && Has["%GameDir%/sub/b.bin"] == CidOf(K.B) && Has["%GameDir%/renamed.bin"] == CidOf(K.C)
          && Has["%GameDir%/own.txt"] == CidOf(Own) && Has["%GameDir%/run.sh"] == CidOf(K.A) && !Has.count("%GameDir%/skip.url"));
    //nothing to take: a small file is not worth a line, other bytes are no member
    json Few = json::object();
    Few["%GameDir%/elsewhere/skip.url"] = json::array({ K.Skip.size(), CidOf(K.Skip) });
    Few["%GameDir%/x.bin"] = json::array({ Own.size(), CidOf(Own) });
    Build::MemberTakes None;
    CHECK(Build::TakeMembers((K.D / "disc.json").string(), Few, &PCid, &None, &Err));
    CHECK(None.Take.empty() && None.Bytes == 0 && None.Rest == Few);
    //other bytes at a member's path inside a folder that is taken: the folder is taken for what lines up, the file
    //stays the node's own (laid over what the take gives there), and no byte of it is counted
    json Mixed = json::object();
    Mixed["%GameDir%/a.txt"] = json::array({ K.A.size(), CidOf(K.A) });
    Mixed["%GameDir%/skip.url"] = json::array({ K.Skip.size(), CidOf(K.Skip) });
    Mixed["%GameDir%/sub/b.bin"] = json::array({ Own.size(), CidOf(Own) });
    Build::MemberTakes Mx;
    CHECK(Build::TakeMembers((K.D / "disc.json").string(), Mixed, &PCid, &Mx, &Err));
    CHECK_EQ(Mx.Take.size(), size_t(1));
    if (Mx.Take.size() == 1) { CHECK_EQ(Mx.Take[0].first, K.Cid + "/FILES/disc.zip#ZIP:pc"); CHECK_EQ(Mx.Take[0].second, json("FILES/%GameDir%")); }
    CHECK_EQ(Mx.Files, uint64_t(2));
    CHECK_EQ(Mx.Bytes, uint64_t(K.A.size() + K.Skip.size()));
    CHECK_EQ(Mx.Rest.dump(), json({ {"%GameDir%/sub/b.bin", json::array({ Own.size(), CidOf(Own) })} }).dump());
    json MixedTake = json::object();
    for (const auto &[Kk, V] : Mx.Take) MixedTake[Kk] = V;
    json MixedNode = { {"LABEL", "Mixed"}, {"TAKE", MixedTake}, {"FILES", Mx.Rest} };
    CHECK(Node10::NestNode(MixedNode, Err));
    CHECK_EQ(Node10::Check(MixedNode), std::string());
    Put(K.D / "Mixed.json", MixedNode.dump());
    Build::StateRoot Sm{};
    CHECK(Build::NodeState(*K.Store, (K.D / "Mixed.json").string(), &Sm, &Err));
    std::map<std::string, std::string> HasM;
    Build::StateReader(*K.Store, Sm).ForEach([&](const Build::StateEntry &E) { if (E.K == Build::StateEntry::File) HasM[E.Path] = E.Cid; return true; });
    CHECK((HasM == std::map<std::string, std::string>{ {"%GameDir%/a.txt", CidOf(K.A)}, {"%GameDir%/skip.url", CidOf(K.Skip)}, {"%GameDir%/sub/b.bin", CidOf(Own)} }));
}
