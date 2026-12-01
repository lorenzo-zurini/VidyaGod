// Node10 — the generation 10 node (MetaPackageFormat 25) read and lowered into gen 9 layers, end to end through the
// fold and the mount spec.

#include <cstring>
#include "vgtest.h"
#include "node10.h"
#include "nodegraph.h"
#include "nodelower.h"
#include "fold.h"
#include "manifestmodel.h"
#include "cid.h"

#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

fs::path Fresh(const char *Tag)
{
    fs::path D = fs::temp_directory_path() / (std::string("vg_node10_") + Tag);
    fs::remove_all(D);
    fs::create_directories(D);
    return D;
}

std::string CidOf(const std::string &B)
{
    size_t At = 0;
    return Cid::OfContent([&](char *O, size_t N) { const size_t K = std::min(N, B.size() - At); std::memcpy(O, B.data() + At, K); At += K; return K; });
}

std::string Write(const fs::path &P, const json &J) { const std::string B = J.dump(); std::ofstream(P, std::ios::binary) << B; return B; }

} // namespace

//Fields come in 25.1's order, every branch of its shape; anything else is refused. Teeth: accept a field out of order,
//an unknown field, a leading '/', an escape of a '/' inside a name, REG without its ARCH, or a leave-out (false) TAKE.
TEST(node10_a_node_is_refused_what_25_does_not_allow)
{
    const json Ok = json::parse(R"J({"LABEL":"a","TAKE":{"bafyX":true},"FILES":{"%GameDir%/a.exe":[3,"bafyA"]}})J");
    CHECK(Node10::Check(Ok).empty());
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{},"LABEL":"a"})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"LABEL":"a","LAYER":[]})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"/a":[1,"bafyA"]}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"a%2Fb":[1,"bafyA"]}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"a":[1]}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX/REG/HKLM\\x":true}})J")).empty());
    CHECK(Node10::Check(json::parse(R"J({"TAKE":{"bafyX/REG/32/HKLM\\x":true}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX":true,"bafyX/FILES/a":false}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"WHEN":{"%v%==1":{"FILES":{},"TAKE":{}}}})J")).empty());   // a subtree's order too
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"a:b":[1,"bafyA"]}})J")).empty());                // ':' is %3A
    CHECK(Node10::Check(json::parse(R"J({"FILES":{"a%3Ab":[1,"bafyA"],"%up_res:dword%/x":[1,"bafyA"]}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX":true,"bafyX/FILES/a":"FILES/b"}})J")).empty());   // whole and an address
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX/FILES/a":"FILES"}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX":true},"WHEN":{"%v%==1":{"TAKE":{"bafyX/FILES/a":true}}}})J")).empty());   // across subtrees
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX":"FILES","bafyX/FILES/a":"FILES/b"}})J")).empty());      // whole at FILES: where the address goes
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX":{"WHEN":"%v%==1"},"bafyX/FILES/a":true}})J")).empty());  // a condition is no place
    CHECK(!Node10::Is(json::parse(R"J({"TYPE":"DeclareExec","LABEL":"x"})J")));                    // a legacy block
    CHECK(!Node10::Is(json::parse(R"J({"LABEL":"a","LAYERS":[]})J")));
    std::string U;
    CHECK(Node10::Unescape("%GameDir%/100%25 %23x%3Ay.txt", U)); CHECK_EQ(U, std::string("%GameDir%/100%% #x:y.txt"));
    CHECK(Node10::Unescape("%up_res:dword%", U)); CHECK_EQ(U, std::string("%up_res:dword%"));
    CHECK(!Node10::Unescape("50%", U));
}

//A node taken at several places (F.E.A.R.'s SecuROMLoader into FEARXP and FEARXP2; dgVoodoo's Glide.dll into two
//folders): a TAKE value may be a list of places, each lowered to its own NODE layer in the list's order. A TAKE is
//keyed by CID, so before this the second place silently overwrote the first. Teeth: lower only the first place; merge
//the two places into one layer; accept a list of one or the same place twice.
TEST(node10_a_take_placed_at_several_places_lowers_once_per_place)
{
    CHECK(Node10::Check(json::parse(R"J({"TAKE":{"bafyX":["FILES/%GameDir%/A","FILES/%GameDir%/B"]}})J")).empty());
    CHECK(Node10::Check(json::parse(R"J({"TAKE":{"bafyX/FILES/d.dll":["FILES/%GameDir%/d.dll",{"WHEN":"%n%==1","AT":"FILES/%GameDir%/N/d.dll"}]}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX":["FILES/%GameDir%/A"]}})J")).empty());                          // one: written as itself
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX":["FILES/%GameDir%/A","FILES/%GameDir%/A"]}})J")).empty());     // the same place twice
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX":["FILES/%GameDir%/A",3]}})J")).empty());
    std::string Err;
    const json W = Node10::Lower(json::parse(R"J({"LABEL":"w","TAKE":{"bafyX":["FILES/%GameDir%/A","FILES/%GameDir%/B"]}})J"), "w.json", Err);
    CHECK(Err.empty());
    CHECK_EQ(W["LAYERS"][0], json::parse(R"J({"NODE":"bafyX","TARGET":"FILES/%GameDir%/A"})J"));
    CHECK_EQ(W["LAYERS"][1], json::parse(R"J({"NODE":"bafyX","TARGET":"FILES/%GameDir%/B"})J"));
    const json F = Node10::Lower(json::parse(R"J({"LABEL":"f","TAKE":{"bafyD/FILES/Glide.dll":["FILES/%GameDir%/Glide.dll","FILES/%GameDir%/Nitro Pack/Glide.dll"],"bafyD/FILES/dgVoodoo.conf":"FILES/%GameDir%/dgVoodoo.conf"}})J"), "f.json", Err);
    CHECK(Err.empty());
    CHECK_EQ(F["LAYERS"][0], json::parse(R"J({"NODE":"bafyD","TAKE":[["FILES/Glide.dll","FILES/%GameDir%/Glide.dll"]]})J"));
    CHECK_EQ(F["LAYERS"][1], json::parse(R"J({"NODE":"bafyD","TAKE":[["FILES/Glide.dll","FILES/%GameDir%/Nitro Pack/Glide.dll"],["FILES/dgVoodoo.conf","FILES/%GameDir%/dgVoodoo.conf"]]})J"));
}

//A node taken in part into the game and whole, at a place of its own, besides (Shadow Warrior Classic Redux: some files of
//the Redux depot into the game folder, and the whole depot into _archive_redux_windows_225161 when %swredux_archive%==1):
//two copies, each its own NODE layer, each placing its own selection, as gen 9 did. Teeth: refuse it (as before); lower
//the whole copy into the partial layer; drop its condition or its place.
TEST(node10_a_node_taken_whole_at_its_own_place_and_in_part_lowers_to_both)
{
    const json N = json::parse(R"J({"LABEL":"r","TAKE":{"bafyR/FILES/gameroot/a.exe":true,"bafyR/FILES/gameroot/b.dat":true,
        "bafyR":{"WHEN":"%swredux_archive%==1","AT":"FILES/%GameDir%/_archive"}}})J");
    CHECK(Node10::Check(N).empty());
    CHECK(Node10::Check(json::parse(R"J({"TAKE":{"bafyR":["FILES/%GameDir%/A","FILES/%GameDir%/B"],"bafyR/FILES/a":true}})J")).empty());   // every whole copy elsewhere
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyR":["FILES","FILES/%GameDir%/B"],"bafyR/FILES/a":true}})J")).empty());              // one of them where a goes
    std::string Err;
    const json L = Node10::Lower(N, "r.json", Err);
    CHECK(Err.empty());
    CHECK_EQ(L["LAYERS"].size(), size_t(2));
    CHECK_EQ(L["LAYERS"][0], json::parse(R"J({"NODE":"bafyR","TAKE":[["FILES/gameroot/a.exe","FILES/gameroot/a.exe"],["FILES/gameroot/b.dat","FILES/gameroot/b.dat"]]})J"));
    CHECK_EQ(L["LAYERS"][1]["NODE"], json("bafyR"));
    CHECK_EQ(L["LAYERS"][1]["TARGET"], json("FILES/%GameDir%/_archive"));
    CHECK(!L["LAYERS"][1].contains("TAKE"));
    CHECK_EQ(L["LAYERS"][1].dump().find("%swredux_archive%==1") != std::string::npos, true);
}

//A fact namespace taken whole ("<CID>/VARS": every option of dgVoodoo, as Carmageddon 2 takes them): gen 9's take of
//"VARS", which matches every VARS/<name>. FILES is taken whole by the node itself, REG by its ARCH. Teeth: refuse the
//namespace; accept FILES or REG bare; lower it to anything but gen 9's "VARS".
TEST(node10_a_fact_namespace_is_taken_whole)
{
    for (const char *Ns : { "VARS", "ENV", "DLL", "KEEP", "EXEC" })
        CHECK(Node10::Check(json::parse(std::string(R"({"TAKE":{"bafyX/)") + Ns + R"(":true}})")).empty());
    CHECK(!Node10::Check(json::parse(R"({"TAKE":{"bafyX/FILES":true}})")).empty());
    CHECK(!Node10::Check(json::parse(R"({"TAKE":{"bafyX/REG":true}})")).empty());
    CHECK(!Node10::Check(json::parse(R"({"TAKE":{"bafyX/VARSX":true}})")).empty());
    std::string Err;
    const json L = Node10::Lower(json::parse(R"({"LABEL":"c","TAKE":{"bafyX/VARS":true,"bafyX/FILES/a.dll":true}})"), "c.json", Err);
    CHECK(Err.empty());
    CHECK_EQ(L["LAYERS"][0], json::parse(R"({"NODE":"bafyX","TAKE":["VARS",["FILES/a.dll","FILES/a.dll"]]})"));
}

//INTO may be a list of lists: the part goes into one node of each list (gen 9's INTO layers, one per list: HD Mod's
//Horn of the Abyss mode into the game and into HotA), each lowered to its own INTO layer, RECOMMENDED on the first.
//Teeth: refuse the lists; merge them into one list of alternatives; accept a mix or an empty list.
TEST(node10_into_may_be_a_list_of_lists_one_of_each)
{
    CHECK(Node10::Check(json::parse(R"({"INTO":["bafyA","bafyB"]})")).empty());
    CHECK(Node10::Check(json::parse(R"({"INTO":[["bafyA"],["bafyB","bafyC"]]})")).empty());
    CHECK(!Node10::Check(json::parse(R"({"INTO":[["bafyA"],"bafyB"]})")).empty());
    CHECK(!Node10::Check(json::parse(R"({"INTO":[["bafyA"],[]]})")).empty());
    CHECK(!Node10::Check(json::parse(R"({"INTO":[[""]]})")).empty());
    std::string Err;
    const json L = Node10::Lower(json::parse(R"({"LABEL":"h","INTO":[["bafyA"],["bafyB","bafyC"]],"RECOMMENDED":true})"), "h.json", Err);
    CHECK(Err.empty());
    CHECK_EQ(L["LAYERS"][0], json::parse(R"({"INTO":["bafyA"],"RECOMMENDED":true})"));
    CHECK_EQ(L["LAYERS"][1], json::parse(R"({"INTO":["bafyB","bafyC"]})"));
}

//A node lowers to gen 9 layers in 25.1's order of application: its INTO, its TAKE runs (as NODE layers, a taken file
//kept at its path or placed), its removals (of what its parents gave), its files by folder (CIDS naming the node's own
//file), its edits in written order (a file written whole by its edits is not removed first), its facts, then each WHEN
//subtree, conditioned. Teeth: merge two nodes' TAKE runs; let a taken file left-strip (gen 9's default); put a file
//under the wrong root; emit a Delete before an Overwrite; remove after adding; drop REG's ARCH; apply WHEN first.
TEST(node10_a_node_lowers_to_the_gen9_layers_it_means)
{
    const json N = json::parse(R"J({"LABEL":"Patch","VARIANT":"P","INTO":["bafyEnd"],"RECOMMENDED":true,
      "TAKE":{"bafyBase":true,"bafyLib/FILES/codecs/a.dll":true,"bafyLib/FILES/codecs/b.dll":"FILES/%SysDir32%/b.dll","bafyLib/REG/32/HKLM\\D":true},
      "FILES":{"%GameDir%/x.exe":[4,"bafyX"],"%GameDir%/%sub%/d/y.dat":[2,"bafyY"],"%GameDir%/old.txt":null,
               "%GameDir%/c.ini":null,"%GameDir%/c.ini#TEXT":{"MODE":"Overwrite","VALUE":"k=1"},
               "%GameDir%/x.exe#BYTES:0x10":{"MODE":"Replace","OFFSET":"0x10","EXPECT":"00","REPLACE":"01"},"readme.txt":[1,"bafyR"]},
      "REG":{"32":{"HKLM\\G":{"V":"1"}}},
      "EXEC":{"Game v1":{"HOST":"win32","EXE":"%GameDir%/x.exe"}},
      "WHEN":{"%m%==1":{"FILES":{"%GameDir%/m.dat":[1,"bafyM"]},"VARS":{"m2":{"DEFAULT":"1"}}}}})J");
    std::string Err;
    const json L = Node10::Lower(N, "Patch.json", Err);
    CHECK(Err.empty());
    CHECK_EQ(L["LABEL"], json("Patch")); CHECK_EQ(L["VARIANT"], json("P"));
    const json &Ls = L["LAYERS"];
    { json M = L; M["GEN10"] = { {"CID", "bafyPatch"}, {"FILE", "Patch.json"} }; CHECK(NodeLower::CheckNode(M, "bafyPatch").empty());
      CHECK(!NodeLower::CheckNode(L, "bafyPatch").empty()); }              // (a CIDS layer is gen 10's reader's alone)
    CHECK_EQ(Ls[0], json::parse(R"J({"INTO":["bafyEnd"],"RECOMMENDED":true})J"));
    CHECK_EQ(Ls[1], json::parse(R"J({"NODE":"bafyBase"})J"));
    CHECK_EQ(Ls[2], json::parse(R"J({"NODE":"bafyLib","TAKE":[["FILES/codecs/a.dll","FILES/codecs/a.dll"],["FILES/codecs/b.dll","FILES/%SysDir32%/b.dll"],"REG/HKLM\\D"]})J"));
    CHECK_EQ(Ls[3], json::parse(R"J({"EDIT":[{"MODE":"Delete"}],"TARGET":"FILES/%GameDir%/old.txt"})J"));   // removals first
    CHECK_EQ(Ls[4], json::parse(R"J({"CIDS":"Patch.json","SUB":-1,"PART":0,"TARGET":"FILES/%GameDir%"})J"));
    CHECK_EQ(Ls[5], json::parse(R"J({"CIDS":"Patch.json","SUB":-1,"PART":1,"TARGET":"FILES/%GameDir%/%sub%"})J"));
    CHECK_EQ(Ls[6], json::parse(R"J({"CIDS":"Patch.json","SUB":-1,"PART":2,"TARGET":"FILES"})J"));
    CHECK_EQ(Ls[7], json::parse(R"J({"EDIT":[{"MODE":"Overwrite","VALUE":"k=1"}],"TARGET":"FILES/%GameDir%/c.ini"})J"));
    CHECK_EQ(Ls[8]["TARGET"], json("FILES/%GameDir%/x.exe"));
    CHECK_EQ(Ls[9], json::parse(R"J({"REG":{"HKLM\\G":{"V":"1"}},"ARCH":["32"]})J"));
    CHECK(Ls[10].contains("EXEC"));
    CHECK_EQ(Ls[11], json::parse(R"J({"CIDS":"Patch.json","SUB":0,"PART":0,"TARGET":"FILES/%GameDir%","WHEN":"%m%==1"})J"));
    CHECK_EQ(Ls[12], json::parse(R"J({"VARS":{"m2":{"DEFAULT":"1"}},"WHEN":"%m%==1"})J"));
    CHECK_EQ(Ls.size(), (size_t)13);
    //each list: its folder's files, by their path under it
    json Li;
    CHECK(Node10::Listing(N, -1, 0, Li, Err)); CHECK_EQ(Li, json::parse(R"J({"x.exe":[4,"bafyX"]})J"));
    CHECK(Node10::Listing(N, -1, 1, Li, Err)); CHECK_EQ(Li, json::parse(R"J({"d/y.dat":[2,"bafyY"]})J"));
    CHECK(Node10::Listing(N, 0, 0, Li, Err)); CHECK_EQ(Li, json::parse(R"J({"m.dat":[1,"bafyM"]})J"));
    CHECK(!Node10::Listing(N, 0, 1, Li, Err));                             // no such list: refused, never empty
    CHECK(!Node10::Listing(N, 5, 0, Li, Err));
}

//Read from its file, a gen 10 node is keyed by the CID of its bytes and indexed lowered; a file not in canonical form
//is indexed with the reason; a gen 9 node cannot smuggle the marker in. End to end: a patch over its base folds to
//both lists (the base's below), and the spec builder reads each list from its node's file — and refuses a file that
//changed since. Teeth: key by the lowered form's CID; accept indented bytes; keep a gen 9 GEN10; serve the patch's file
//under the base's; read a changed node file.
TEST(node10_a_library_of_gen10_nodes_folds_and_mounts_by_cid)
{
    const fs::path D = Fresh("lib");
    const json Base = json::parse(R"J({"LABEL":"Base","FILES":{"%GameDir%/a.exe":[3,"bafyA1"],"%GameDir%/b.dat":[5,"bafyB"]},"EXEC":{"Game":{"HOST":"win32","EXE":"%GameDir%/a.exe"}}})J");
    const std::string BB = Write(D / "Base.json", Base);
    const std::string BaseCid = CidOf(BB);
    const json Patch = { {"LABEL", "Patch"}, {"TAKE", { {BaseCid, true} }}, {"FILES", { {"%GameDir%/a.exe", json::array({ 4, "bafyA2" })} }} };
    const std::string PB = Write(D / "Patch.json", Patch);
    const std::string PatchCid = CidOf(PB);
    json LB, LP;
    CHECK(NodeGraph::ReadTreeJsonBounded(D / "Base.json", LB));
    CHECK(NodeGraph::ReadTreeJsonBounded(D / "Patch.json", LP));
    CHECK_EQ(Cid::OfNode(LP), PatchCid);
    CHECK(!LP.contains("CID"));                                            // no gen 9 handle: its CID is its bytes'
    CHECK_EQ(LP["GEN10"]["CID"], json(PatchCid));
    CHECK(!LP["GEN10"].contains("ERROR"));
    CHECK_EQ(LP["LAYERS"][0], json({ {"NODE", BaseCid} }));
    //not canonical: indexed with why
    { std::ofstream(D / "Loose.json") << Base.dump(1); json X; CHECK(NodeGraph::ReadTreeJsonBounded(D / "Loose.json", X));
      CHECK(X["GEN10"].contains("ERROR")); CHECK(!NodeLower::CheckNode(X, "x").empty()); }
    //a gen 9 node's GEN10 is dropped
    { const json G9 = json::parse(R"J({"LABEL":"g","LAYERS":[],"GEN10":{"CID":"bafyForged"}})J");
      CHECK(!NodeGraph::ReadNodeBytes(G9.dump(), "g.json").contains("GEN10")); }
    Fold::Library Lib;
    Lib.Nodes[BaseCid] = { &LB, D.string() };
    Lib.Nodes[PatchCid] = { &LP, D.string() };
    const Fold::Plan P = Fold::Resolve(Lib, PatchCid);
    CHECK(P.Error.empty());
    const auto Ops = NodeLower::ContentOps(P);
    CHECK_EQ(Ops.size(), (size_t)2);
    if (Ops.size() != 2) return;
    const json &O0 = Ops[0].second, &O1 = Ops[1].second;
    CHECK_EQ(O0["TYPE"], json("VFSCidsLayer"));
    CHECK_EQ(O0["CIDS"]["NODE"], json(BaseCid));
    //the list is named by number: a launch substitutes variables in every text of its plan, and a %GameDir% read back as
    //"C:\\2189" named no list (Icewind Dale's first read mounted nothing and called it clean)
    CHECK(O0["CIDS"]["SUB"].is_number_integer() && O0["CIDS"]["PART"].is_number_integer() && !O0["CIDS"].contains("ROOT"));
    CHECK_EQ(O1["CIDS"]["NODE"], json(PatchCid));
    const json S0 = ManifestModel::MakeVfsSpecLayer(O0, (D / "Base.json").string(), "G");
    const json S1 = ManifestModel::MakeVfsSpecLayer(O1, (D / "Patch.json").string(), "G");
    CHECK_EQ(S0["type"], json("cids"));
    CHECK_EQ(S0["files"], json::parse(R"J([["a.exe",3,"bafyA1"],["b.dat",5,"bafyB"]])J"));
    CHECK_EQ(S1["files"], json::parse(R"J([["a.exe",4,"bafyA2"]])J"));
    //the node file changed since the library was read: its list is refused, not served
    { json Changed = Patch; Changed["FILES"]["%GameDir%/a.exe"][0] = 9; Write(D / "Patch.json", Changed);
      const json S2 = ManifestModel::MakeVfsSpecLayer(O1, (D / "Patch.json").string(), "G");
      CHECK(S2["files"].empty()); CHECK(S2.contains("error")); }
    fs::remove_all(D);
}

//A removed folder and a file the node adds inside it: the removal is of what the parents gave, so the added file stays
//(the Delete comes before the node's own files). Teeth: lower removals after the listings.
TEST(node10_a_removed_folder_keeps_what_the_node_adds_inside_it)
{
    const json N = json::parse(R"J({"FILES":{"%GameDir%/Data":null,"%GameDir%/Data/new.txt":[3,"bafyN"]}})J");
    std::string Err;
    const json L = Node10::Lower(N, "n.json", Err);
    CHECK(Err.empty());
    CHECK_EQ(L["LAYERS"].size(), (size_t)2);
    CHECK_EQ(L["LAYERS"][0]["TARGET"], json("FILES/%GameDir%/Data"));
    CHECK(L["LAYERS"][0].contains("EDIT"));
    CHECK(L["LAYERS"][1].contains("CIDS"));
}

//"." in a node's TAKE is where its own state goes: what is taken before it composes first, what after it last (a gen 9
//node mounting its own zip and then a node that edits a file of it). Without it every TAKE entry comes first. Teeth: put
//the own branches before "."; let a subtree's TAKE hold "."; drop the entries after ".".
TEST(node10_the_own_state_goes_where_the_take_puts_it)
{
    const json N = json::parse(R"J({"LABEL":"lib","TAKE":{"bafyFirst":true,".":true,"bafyConfig":true},"FILES":{"x.ini":[3,"bafyX"]},"DLL":{"ddraw":"native"},
      "WHEN":{"%v%==1":{"FILES":{"y.txt":[1,"bafyY"]}}}})J");
    std::string Err;
    const json L = Node10::Lower(N, "lib.json", Err);
    CHECK(Err.empty());
    const json &Ls = L["LAYERS"];
    CHECK_EQ(Ls.size(), (size_t)5);
    if (Ls.size() != 5) return;
    CHECK_EQ(Ls[0], json::parse(R"J({"NODE":"bafyFirst"})J"));
    CHECK(Ls[1].contains("CIDS"));                                         // its own files
    CHECK(Ls[2].contains("DLL"));
    CHECK(Ls[3].contains("CIDS") && Ls[3].contains("WHEN"));               // its WHEN subtree, still its own state
    CHECK_EQ(Ls[4], json::parse(R"J({"NODE":"bafyConfig"})J"));            // taken after: its edits win
    CHECK(Node10::Check(json::parse(R"J({"WHEN":{"%v%==1":{"TAKE":{".":true}}}})J")).find("not a subtree") != std::string::npos);
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{".":false}})J")).empty());
    const json Plain = json::parse(R"J({"TAKE":{"bafyA":true},"FILES":{"x":[1,"bafyX"]}})J");
    const json L2 = Node10::Lower(Plain, "p.json", Err);
    CHECK(L2["LAYERS"][0].contains("NODE") && L2["LAYERS"][1].contains("CIDS"));   // no ".": taken first
}
