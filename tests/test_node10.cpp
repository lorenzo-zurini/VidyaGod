// Node10 — the generation 10 node (MetaPackageFormat 25) read and lowered into gen 9 layers, end to end through the
// fold and the mount spec.

#include <cstring>
#include "vgtest.h"
#include "node10.h"
#include "nodegraph.h"
#include "nodelower.h"
#include "fold.h"
#include "manifestmodel.h"
#include "launchtree.h"
#include "validate.h"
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

//Fields come in 25.1's order, every branch of its shape; anything else is refused. FILES is a tree (25.3): a key is one
//name. Teeth: accept a field out of order, an unknown field, a key that is a path (a flat list's, or one with a leading
//'/'), an empty name, an escape of a '/' inside a name, or REG without its ARCH; refuse a leave-out (false).
TEST(node10_a_node_is_refused_what_25_does_not_allow)
{
    const json Ok = json::parse(R"J({"LABEL":"a","TAKE":{"bafyX":true},"FILES":{"%GameDir%":{"a.exe":[3,"bafyA"]}}})J");
    CHECK(Node10::Check(Ok).empty());
    CHECK(!Node10::Check(json::parse(R"J({"LABEL":"a","TAKE":{"bafyX":true},"FILES":{"%GameDir%/a.exe":[3,"bafyA"]}})J")).empty());   // a flat list
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"":{"a":[1,"bafyA"]}}})J")).empty());             // the tree of "/a"
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{},"LABEL":"a"})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"LABEL":"a","LAYER":[]})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"/a":[1,"bafyA"]}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"a%2Fb":[1,"bafyA"]}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"a":[1]}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX/REG/HKLM\\x":true}})J")).empty());
    CHECK(Node10::Check(json::parse(R"J({"TAKE":{"bafyX/REG/32/HKLM\\x":true}})J")).empty());
    CHECK(Node10::Check(json::parse(R"J({"TAKE":{"bafyX":true,"bafyX/FILES/a":false}})J")).empty());   // a leave-out (25.2)
    CHECK(!Node10::Check(json::parse(R"J({"WHEN":{"%v%==1":{"FILES":{},"TAKE":{}}}})J")).empty());   // a subtree's order too
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"a:b":[1,"bafyA"]}})J")).empty());                // ':' is %3A
    CHECK(Node10::Check(json::parse(R"J({"FILES":{"a%3Ab":[1,"bafyA"],"%up_res:dword%":{"x":[1,"bafyA"]}}})J")).empty());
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
      "FILES":{"%GameDir%":{"x.exe":[4,"bafyX"],"%sub%":{"d":{"y.dat":[2,"bafyY"]}},"old.txt":null,
               "c.ini":null,"c.ini#TEXT":{"MODE":"Overwrite","VALUE":"k=1"},
               "x.exe#BYTES:0x10":{"MODE":"Replace","OFFSET":"0x10","EXPECT":"00","REPLACE":"01"}},"readme.txt":[1,"bafyR"]},
      "REG":{"32":{"HKLM\\G":{"V":"1"}}},
      "EXEC":{"Game v1":{"HOST":"win32","EXE":"%GameDir%/x.exe"}},
      "WHEN":{"%m%==1":{"FILES":{"%GameDir%":{"m.dat":[1,"bafyM"]}},"VARS":{"m2":{"DEFAULT":"1"}}}}})J");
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
    const json Base = json::parse(R"J({"LABEL":"Base","FILES":{"%GameDir%":{"a.exe":[3,"bafyA1"],"b.dat":[5,"bafyB"]}},"EXEC":{"Game":{"HOST":"win32","EXE":"%GameDir%/a.exe"}}})J");
    const std::string BB = Write(D / "Base.json", Base);
    const std::string BaseCid = CidOf(BB);
    const json Patch = { {"LABEL", "Patch"}, {"TAKE", { {BaseCid, true} }}, {"FILES", { {"%GameDir%", { {"a.exe", json::array({ 4, "bafyA2" })} }} }} };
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
    { json Changed = Patch; Changed["FILES"]["%GameDir%"]["a.exe"][0] = 9; Write(D / "Patch.json", Changed);
      const json S2 = ManifestModel::MakeVfsSpecLayer(O1, (D / "Patch.json").string(), "G");
      CHECK(S2["files"].empty()); CHECK(S2.contains("error")); }
    fs::remove_all(D);
}

//A removed folder and a file the node adds inside it (the folder's ".": null beside the file, 25.3): the removal is of
//what the parents gave, so the added file stays (the Delete comes before the node's own files). Teeth: lower removals
//after the listings; pass over a folder's ".".
TEST(node10_a_removed_folder_keeps_what_the_node_adds_inside_it)
{
    const json N = json::parse(R"J({"FILES":{"%GameDir%":{"Data":{".":null,"new.txt":[3,"bafyN"]}}}})J");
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

//A false in a TAKE leaves its address out of what a broader entry of the same node in the same TAKE brings (25.2: the
//most specific entry decides; MW4 Mercenaries' MekTek base takes Point Release 1 whole but its VariantsMercs.txt, which
//lies in a kept folder where a removal would reach the user's state). Lowered: the NODE layer's LEAVE, gen 9 addresses
//(a path unescaped, a registry address keeping its ARCH). A node taken whole at a place of its own competes with nothing
//and leaves nothing out; a take inside a leave-out is a layer of its own; a false in a WHEN subtree is that subtree's
//alone; one after "." counts the same. A false that no broader entry of its TAKE covers would leave out nothing and is
//refused (a typo, a false in a subtree aimed at the node's main TAKE, the other ARCH); so is a false path that is not a
//path (an escape of '/', a ".." part). Teeth: refuse false again; drop LEAVE; keep the escape; give the own-place copy a
//LEAVE; merge the take inside a leave-out into the run around it; read the falses on one side of "." only; accept an
//uncovered false; skip the path checks.
TEST(node10_a_take_false_leaves_out_what_a_broader_take_brings)
{
    std::string Err;
    const auto Layer = [](const json &L) { return NodeLower::CheckNode(json{ {"LABEL", "l"}, {"LAYERS", json::array({ L })} }, "bafyL"); };
    const auto Low = [&](const char *Src) { const json L = Node10::Lower(json::parse(Src), "n.json", Err); CHECK(Err.empty()); return L.is_object() ? L["LAYERS"] : json::array(); };
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{".":false}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX/FILES/a":["FILES/b",false]}})J")).empty());   // a list holds places
    CHECK(Node10::Check(json::parse(R"J({"TAKE":{"bafyX":true,"bafyX/FILES/a":false,"bafyX/VARS/o":false,"bafyX/REG/32/HKLM\\K":false}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX":true,"bafyX/FILES/a":false,"bafyX/FILES/a/b":true}})J")).empty());   // (whole and a take: not built)
    //whole less a file, a folder, a key of one arch, an option, a field of an entry
    json Ls = Low(R"J({"TAKE":{"bafyX":true,"bafyX/FILES/%GameDir%/RESOURCE/V/100%25.txt":false,"bafyX/FILES/%GameDir%/d":false,
        "bafyX/REG/32/HKLM\\K":false,"bafyX/VARS/o":false,"bafyX/EXEC/Game/ARGS":false}})J");
    CHECK_EQ(Ls, json::parse(R"J([{"NODE":"bafyX","LEAVE":["FILES/%GameDir%/RESOURCE/V/100%%.txt","FILES/%GameDir%/d","REG/32/HKLM\\K","VARS/o","EXEC/Game/ARGS"]}])J"));
    for (const auto &L : Ls) CHECK(Layer(L).empty());
    //a whole copy at a place of its own leaves nothing out (the false is its address take's); one taken where its files
    //go does (under its condition)
    Ls = Low(R"J({"TAKE":{"bafyX":"FILES/%GameDir%/_archive","bafyX/FILES/a":true,"bafyX/FILES/a/b":false}})J");
    CHECK_EQ(Ls, json::parse(R"J([{"NODE":"bafyX","TARGET":"FILES/%GameDir%/_archive"},{"NODE":"bafyX","TAKE":[["FILES/a","FILES/a"]],"LEAVE":["FILES/a/b"]}])J"));
    CHECK(!Node10::Check(json::parse(R"J({"TAKE":{"bafyX":"FILES/%GameDir%/_archive","bafyX/FILES/a":false}})J")).empty());
    Ls = Low(R"J({"TAKE":{"bafyX":{"WHEN":"%v%==1"},"bafyX/FILES/a":false}})J");
    CHECK_EQ(Ls, json::parse(R"J([{"NODE":"bafyX","LEAVE":["FILES/a"],"WHEN":"%v%==1"}])J"));
    //by address: a false below a taken folder; a take inside it a layer of its own; a false below nothing taken is nothing
    Ls = Low(R"J({"TAKE":{"bafyX/FILES/a":true,"bafyX/FILES/a/b":false,"bafyX/FILES/a/b/c":true,"bafyX/FILES/e":true}})J");
    CHECK_EQ(Ls, json::parse(R"J([{"NODE":"bafyX","TAKE":[["FILES/a","FILES/a"]],"LEAVE":["FILES/a/b"]},{"NODE":"bafyX","TAKE":[["FILES/a/b/c","FILES/a/b/c"]]},
        {"NODE":"bafyX","TAKE":[["FILES/e","FILES/e"]]}])J"));
    for (const auto &L : Ls) CHECK(Layer(L).empty());
    Ls = Low(R"J({"TAKE":{"bafyX/REG/32/HKLM\\K":true,"bafyX/REG/32/HKLM\\K\\S":false,"bafyX/REG/64/HKLM\\K#v":false,"bafyX/FILES/D":true,"bafyX/FILES/d/x":false}})J");
    CHECK_EQ(Ls, json::parse(R"J([{"NODE":"bafyX","TAKE":["REG/HKLM\\K",["FILES/D","FILES/D"]],"LEAVE":["REG/32/HKLM\\K\\S","REG/64/HKLM\\K#v","FILES/d/x"]}])J"));   // (any case, any arch)
    //a false nothing broader in its TAKE covers: refused (and the paths it names are paths)
    for (const char *Bad : { R"J({"TAKE":{"bafyX/FILES/a":true,"bafyX/FILES/z":false}})J", R"J({"TAKE":{"bafyX/REG/32/HKLM\\K":true,"bafyX/REG/32/HKLM\\KK":false}})J",
                             R"J({"TAKE":{"bafyX/REG/32/HKLM\\K":true,"bafyX/REG/64/HKLM\\K":false}})J", R"J({"TAKE":{"bafyX/FILES/a":false,"bafyX":false}})J",
                             R"J({"TAKE":{"bafyY":true,"bafyX/FILES/a":false}})J", R"J({"TAKE":{"bafyX":true},"WHEN":{"%v%==1":{"TAKE":{"bafyX/FILES/b":false}}}})J",
                             R"J({"TAKE":{"bafyX":true,"bafyX/FILES/a%2Fb":false}})J", R"J({"TAKE":{"bafyX":true,"bafyX/FILES/a/../../etc":false}})J",
                             R"J({"TAKE":{"bafyX/FILES/q":true,"bafyX/FILES/a%2Fb":false}})J" })
        CHECK(!Node10::Check(json::parse(Bad)).empty());
    //a WHEN subtree's TAKE is its own; "." splits the entries, never what a false covers
    Ls = Low(R"J({"TAKE":{"bafyX":true},"WHEN":{"%v%==1":{"TAKE":{"bafyY":true,"bafyY/FILES/a":false}}}})J");
    CHECK_EQ(Ls, json::parse(R"J([{"NODE":"bafyX"},{"NODE":"bafyY","LEAVE":["FILES/a"],"WHEN":"%v%==1"}])J"));
    Ls = Low(R"J({"TAKE":{".":true,"bafyX":true,"bafyX/FILES/a":false},"FILES":{"x":[1,"bafyF"]}})J");
    CHECK_EQ(Ls.size(), (size_t)2);
    if (Ls.size() == 2) CHECK_EQ(Ls[1], json::parse(R"J({"NODE":"bafyX","LEAVE":["FILES/a"]})J"));
    Ls = Low(R"J({"TAKE":{"bafyX":true,".":true,"bafyX/FILES/a":false},"FILES":{"x":[1,"bafyF"]}})J");   // (the false after ".", the take before)
    CHECK_EQ(Ls.size(), (size_t)2);
    if (Ls.size() == 2) CHECK_EQ(Ls[0], json::parse(R"J({"NODE":"bafyX","LEAVE":["FILES/a"]})J"));
    //gen 9's LEAVE itself: a list of addresses, none holding a selection of the layer's own TAKE
    CHECK(!Layer(json::parse(R"J({"NODE":"bafyX","LEAVE":"FILES/a"})J")).empty());
    CHECK(!Layer(json::parse(R"J({"NODE":"bafyX","LEAVE":[]})J")).empty());
    CHECK(!Layer(json::parse(R"J({"NODE":"bafyX","LEAVE":["a/b"]})J")).empty());
    CHECK(!Layer(json::parse(R"J({"NODE":"bafyX","TAKE":[["FILES/a/b/c","FILES/q"]],"LEAVE":["FILES/a/b"]})J")).empty());
    CHECK(!Layer(json::parse(R"J({"NODE":"bafyX","TAKE":["REG/HKLM\\K\\S"],"LEAVE":["REG/64/hklm\\k"]})J")).empty());
    CHECK(!Layer(json::parse(R"J({"ZIP":"a.zip","LEAVE":["FILES/a"]})J")).empty());
    CHECK(!Layer(json::parse(R"J({"NODE":"bafyX","LEAVE":["FILES/a/../../etc"]})J")).empty());
    CHECK(!Layer(json::parse(R"J({"NODE":"bafyX","TAKE":[["FILES/A/b","FILES/q"]],"LEAVE":["FILES/a"]})J")).empty());   // (any case)
    CHECK(Layer(json::parse(R"J({"NODE":"bafyX","LEAVE":["VARS","KEEP/REG/HKCU\\K#v"]})J")).empty());
}

namespace {
//A gen 10 library on disk: each node written canonical, read back lowered (keyed by its CID)
struct Lib10
{
    fs::path D; std::map<std::string, json> Nodes; Fold::Library Lib;
    explicit Lib10(const char *Tag) : D(Fresh(Tag)) {}
    ~Lib10() { fs::remove_all(D); }
    std::string Add(const std::string &Name, const json &N)
    {
        Write(D / (Name + ".json"), N);
        json L; CHECK(NodeGraph::ReadTreeJsonBounded(D / (Name + ".json"), L));
        const std::string C = L["GEN10"]["CID"].get<std::string>();
        Nodes[C] = std::move(L);
        Lib.Nodes[C] = { &Nodes[C], D.string() };
        return C;
    }
};
const json *OpOf(const std::vector<std::pair<size_t, json>> &Ops, const Fold::Plan &P, const std::string &From, size_t Nth = 0)
{
    for (const auto &[J, Op] : Ops) if (P.Seq[J].From == From && Nth-- == 0) return &Op;
    return nullptr;
}
} // namespace

//End to end: MW4 Mercenaries' shape — an end takes a version whole (which takes the base install whole) but a file of
//the base, a folder, a key of one arch, an option, a field of the entry. The fold leaves each out, with what goes with
//it: the base's own edit of the file and its KEEP (the kept folder stays kept); the mount hides them in every layer of
//the version's composition (the base's listing, which still mounts whole at its folder); the FS's plan masks them there. Through a TAKE the hidden place goes
//where the take puts it, and a take inside a left-out folder brings its file back in a mount of its own. Teeth: no
//leave-out in MapFiles (the edit stays), in the KEEP check, in the registry's arch, in VARS, in EXEC; no hide; a leave-
//only view mounted by submounts; a hide not carried through a take.
TEST(node10_a_left_out_address_is_out_of_the_fold_and_hidden_in_the_mount)
{
    Lib10 L("leave");
    const std::string Base = L.Add("Base", json::parse(R"J({"LABEL":"Base","FILES":{"%GameDir%":{"a.exe":[3,"bafyA"],
        "RESOURCE":{"V":{"V.txt":[5,"bafyV"],"V.txt#TEXT":{"MODE":"Overwrite","VALUE":"k=1"},"keep.txt":[4,"bafyK"]}},
        "d":{"x.txt":[1,"bafyX"],"y.txt":[2,"bafyY"]}},"%SysDir32%":{"q.dll":[1,"bafyQ"]}},
        "REG":{"32":{"HKLM\\K":{"a":"1"}},"64":{"HKLM\\K":{"a":"1"}}},"VARS":{"o":{"DEFAULT":"1"},"p":{"DEFAULT":"2"}},
        "KEEP":{"FILES/%GameDir%/RESOURCE/V/":true,"FILES/%GameDir%/RESOURCE/V/V.txt":true},
        "EXEC":{"Game":{"HOST":"win32","EXE":"%GameDir%/a.exe","ARGS":["-x"]}}})J"));
    const std::string Mid = L.Add("Mid", { {"LABEL", "Mid"}, {"TAKE", { {Base, true} }}, {"FILES", { {"%GameDir%", { {"pr1.txt", json::array({ 1, "bafyP" })} }} }} });
    const std::string End = L.Add("End", { {"LABEL", "End"}, {"TAKE", { {Mid, true}, {Mid + "/FILES/%GameDir%/RESOURCE/V/V.txt", false}, {Mid + "/FILES/%GameDir%/d", false}, {Mid + "/FILES/%SysDir32%", false},
        {Mid + "/REG/32/HKLM\\K", false}, {Mid + "/VARS/o", false}, {Mid + "/EXEC/Game/ARGS", false} }} });
    const Fold::Plan P = Fold::Resolve(L.Lib, End);
    CHECK(P.Error.empty());
    //the fold
    for (const auto &I : P.Seq) CHECK(!(I.Kind == "EDIT" && I.Target == "%GameDir%/RESOURCE/V/V.txt"));
    CHECK(P.Keep.contains("FILES/%GameDir%/RESOURCE/V/"));
    CHECK(!P.Keep.contains("FILES/%GameDir%/RESOURCE/V/V.txt"));
    CHECK_EQ(P.Reg.size(), (size_t)1);
    if (!P.Reg.empty()) CHECK_EQ(P.Reg.begin()->second.Arch, json("64"));
    CHECK(!P.Decls.contains("o") && P.Decls.contains("p"));
    CHECK(P.Exec.contains("Game") && !P.Exec["Game"].contains("ARGS") && P.Exec["Game"].contains("EXE"));
    //the mount: the base's listing whole at its folder, the left-out places hidden; the version's own, untouched
    const auto Ops = NodeLower::ContentOps(P);
    const json *B = OpOf(Ops, P, Base), *M = OpOf(Ops, P, Mid);
    CHECK(B && M);
    if (!B || !M) return;
    CHECK(!B->contains("SUBMOUNTS"));
    CHECK_EQ((*B)["HIDE"], json::parse(R"J(["%GameDir%/RESOURCE/V/V.txt","%GameDir%/d"])J"));
    CHECK(!M->contains("SUBMOUNTS"));
    for (const auto &[J, Op] : Ops) CHECK(Op.value("TARGET", std::string()) != "%SysDir32%");   // a listing inside a left-out folder: not mounted
    //(the editor's and the CLI's view of one file: a step's LEAVE, then its TAKE)
    CHECK(!Fold::ThroughView(json::parse(R"J([[null,"",["FILES/a"]]])J"), "FILES/a/x").has_value());
    CHECK_EQ(Fold::ThroughView(json::parse(R"J([[null,"",["FILES/a"]],[["FILES/b"],"t"]])J"), "FILES/b/y").value_or(""), std::string("FILES/t/b/y"));
    CHECK_EQ((*M)["HIDE"], (*B)["HIDE"]);                                 // (all of the version's composition: nothing there to hide)
    const LaunchTree T = LaunchTree::Of(P);
    CHECK(T.T.problems.empty());
    size_t Jb = P.Seq.size();
    for (const auto &[J, Op] : Ops) if (P.Seq[J].From == Base) Jb = J;
    const auto Lb = T.LayerOf.find(Jb);
    CHECK(Lb != T.LayerOf.end());
    if (Lb != T.LayerOf.end())
    {
        CHECK((T.S.layers[Lb->second].hide == std::vector<std::string>{ "%GameDir%/RESOURCE/V/V.txt", "%GameDir%/d" }));
        const auto &Mu = T.T.maskedUnder[Lb->second];
        CHECK(std::find(Mu.begin(), Mu.end(), "%GameDir%/d") != Mu.end());
    }

    //through a TAKE: the folder taken, a file of it left out — hidden where the take puts it
    const std::string Part = L.Add("Part", { {"LABEL", "Part"}, {"TAKE", { {Base + "/FILES/%GameDir%/d", "FILES/%GameDir%/dd"}, {Base + "/FILES/%GameDir%/d/x.txt", false} }} });
    const Fold::Plan P2 = Fold::Resolve(L.Lib, Part);
    const auto Ops2 = NodeLower::ContentOps(P2);
    const json *B2 = OpOf(Ops2, P2, Base);
    CHECK(B2);
    if (B2) { CHECK_EQ((*B2)["SUBMOUNTS"], json::parse(R"J(["d:%GameDir%/dd"])J")); CHECK_EQ((*B2)["HIDE"], json::parse(R"J(["%GameDir%/dd/x.txt"])J")); }

    //a take inside a left-out folder: the run around it hides the folder, its own layer brings the file back
    const std::string Back = L.Add("Back", { {"LABEL", "Back"}, {"TAKE", { {Base + "/FILES/%GameDir%/RESOURCE", true}, {Base + "/FILES/%GameDir%/RESOURCE/V", false},
        {Base + "/FILES/%GameDir%/RESOURCE/V/keep.txt", true} }} });
    const Fold::Plan P3 = Fold::Resolve(L.Lib, Back);
    const auto Ops3 = NodeLower::ContentOps(P3);
    const json *O1 = OpOf(Ops3, P3, Base, 0), *O2 = OpOf(Ops3, P3, Base, 1);
    CHECK(O1 && O2);
    if (O1 && O2)
    {
        CHECK_EQ((*O1)["SUBMOUNTS"], json::parse(R"J(["RESOURCE:%GameDir%/RESOURCE"])J"));
        CHECK_EQ((*O1)["HIDE"], json::parse(R"J(["%GameDir%/RESOURCE/V"])J"));
        CHECK_EQ((*O2)["SUBMOUNTS"], json::parse(R"J(["RESOURCE/V/keep.txt:%GameDir%/RESOURCE/V/keep.txt"])J"));
        CHECK(!O2->contains("HIDE"));
    }
    //a take inside what a node between left out: nothing of it mounts
    const std::string Mid2 = L.Add("Mid2", { {"LABEL", "Mid2"}, {"TAKE", { {Base, true}, {Base + "/FILES/%GameDir%/d", false} }} });
    const std::string Outer = L.Add("Outer", { {"LABEL", "Outer"}, {"TAKE", { {Mid2 + "/FILES/%GameDir%/d/x.txt", true}, {Mid2 + "/FILES/%GameDir%/a.exe", true} }} });
    const Fold::Plan P4 = Fold::Resolve(L.Lib, Outer);
    const auto Ops4 = NodeLower::ContentOps(P4);
    const json *O4 = OpOf(Ops4, P4, Base);
    CHECK(O4);
    if (O4) CHECK_EQ((*O4)["SUBMOUNTS"], json::parse(R"J(["a.exe:%GameDir%/a.exe"])J"));
    //the base's own edit of V.txt lies in the left-out folder, and nothing takes the file back: it is out
    for (const auto &I : P3.Seq) CHECK(!(I.Kind == "EDIT" && I.Target.find("V.txt") != std::string::npos));
}

//Files and DLL names are matched in any ASCII case, as the file system, the validator and the reference resolver match
//them (VidyaGodFS's hide too): a false spelt "data/v.txt" leaves out "Data/v.txt" with its edit and its KEEP, and
//"DLL/d3d9" the override "D3D9"; through a TAKE, the hide is spelt as the take spells the folder. Teeth: match a FILES
//or DLL leave-out exactly (the edit and the KEEP stay, the DLL stays); map a hide spelt in another case through a take.
TEST(node10_a_take_false_matches_file_and_dll_names_in_any_case)
{
    Lib10 L("leavecase");
    const std::string Base = L.Add("Base", json::parse(R"J({"LABEL":"Base","FILES":{"%GameDir%":{"Data":{"v.txt":[1,"bafyV"],"v.txt#TEXT":{"MODE":"Overwrite","VALUE":"k=1"},
        "w.txt":[1,"bafyW"]},"a.exe":[1,"bafyA"]}},"DLL":{"D3D9":"native"},"KEEP":{"FILES/%GameDir%/Data/v.txt":true}})J"));
    const std::string End = L.Add("End", { {"LABEL", "End"}, {"TAKE", { {Base, true}, {Base + "/FILES/%GameDir%/data/v.txt", false}, {Base + "/DLL/d3d9", false} }} });
    const Fold::Plan P = Fold::Resolve(L.Lib, End);
    for (const auto &I : P.Seq) CHECK(I.Kind != "EDIT");
    CHECK(P.Keep.empty());
    CHECK(P.Dll.empty());
    const auto Ops = NodeLower::ContentOps(P);
    const json *B = OpOf(Ops, P, Base);
    CHECK(B && (*B)["HIDE"] == json::parse(R"J(["%GameDir%/data/v.txt"])J"));
    const std::string Part = L.Add("Part", { {"LABEL", "Part"}, {"TAKE", { {Base + "/FILES/%GameDir%/Data", "FILES/%GameDir%/dd"}, {Base + "/FILES/%GameDir%/data/v.txt", false} }} });
    const Fold::Plan P2 = Fold::Resolve(L.Lib, Part);
    const auto Ops2 = NodeLower::ContentOps(P2);
    const json *B2 = OpOf(Ops2, P2, Base);
    CHECK(B2 && (*B2)["HIDE"] == json::parse(R"J(["%GameDir%/dd/v.txt"])J"));
    for (const auto &I : P2.Seq) CHECK(I.Kind != "EDIT");
}

//The validator reads a launch as the mount makes it, and judges each leave-out on the node it takes.
// * A layer does not provide what it hides, and provides its files where its mounts put them: an end's own edit of a
//   file, then a node taken after it whole but that file, is not beneath anything; the same end without the false is
//   refused for it — through a TAKE that renames the folder too.
// * A false that leaves out nothing there under any of its options (a typo; an option's name in the wrong case) is
//   refused — a file and an option behind a non-default enum choice are there; so is one that leaves out a place the
//   package KEEPs (a kept folder); a file left out inside a kept folder is not (MW4 Mercenaries).
//Teeth: let a hidden file count as provided; read names under the layer's own target, not its mounts; accept an entry
//that matches nothing; accept leaving out a kept folder; refuse a file inside a kept folder; judge only the default
//composition (the enum's file).
TEST(node10_validate_reads_a_left_out_file_as_the_mount_does)
{
    const fs::path D = Fresh("leaveval");
    const json Base = json::parse(R"J({"LABEL":"Base","FILES":{"%GameDir%":{"f.txt":[1,"bafyF"],"g.txt":[1,"bafyG"],"Saves":{"s.sav":[1,"bafyS"]},
        "d":{"x.txt":[1,"bafyX"],"y.txt":[1,"bafyY"]}}},"VARS":{"o":{"DEFAULT":"1"},"lang":{"DEFAULT":"en","UI":{"CONTROL":"enum","VALUES":["en","de"]}}},
        "KEEP":{"FILES/%GameDir%/Saves/":true},"WHEN":{"%lang%==de":{"FILES":{"%GameDir%":{"de.txt":[1,"bafyDe"]}},"VARS":{"de_only":{"DEFAULT":"1"}}}}})J");
    const std::string BaseCid = CidOf(Write(D / "Base.json", Base));
    std::map<std::string, std::string> Cids;
    const auto End = [&](const std::string &Name, json Take, const std::string &Edit) {
        json N = { {"LABEL", Name}, {"VARIANT", "1"}, {"TAKE", std::move(Take)} };
        if (!Edit.empty()) N["FILES"] = { {Edit + "#TEXT", { {"MODE", "Overwrite"}, {"VALUE", "x"} }} };
        N["EXEC"] = { {Name + " v1", { {"HOST", "win32"}, {"EXE", "%GameDir%/g.txt"} }} };
        std::string Why; CHECK(Node10::NestNode(N, Why)); CHECK(Node10::Check(N).empty());   // (the edit's address as its place in the tree)
        Cids[Name] = CidOf(Write(D / (Name + ".json"), N));
    };
    const auto T = [&](std::initializer_list<std::pair<std::string, json>> E) { json J = json::object(); for (const auto &[K, V] : E) J[K] = V; return J; };
    End("Left", T({ {".", true}, {BaseCid, true}, {BaseCid + "/FILES/%GameDir%/f.txt", false} }), "%GameDir%/f.txt");
    End("Whole", T({ {".", true}, {BaseCid, true} }), "%GameDir%/f.txt");
    End("Moved", T({ {".", true}, {BaseCid + "/FILES/%GameDir%/d", "FILES/%GameDir%/dd"} }), "%GameDir%/dd/x.txt");
    End("MovedLeft", T({ {".", true}, {BaseCid + "/FILES/%GameDir%/d", "FILES/%GameDir%/dd"}, {BaseCid + "/FILES/%GameDir%/d/x.txt", false} }), "%GameDir%/dd/x.txt");
    End("Typo", T({ {BaseCid, true}, {BaseCid + "/FILES/%GameDir%/nothere.txt", false} }), "");
    End("Option", T({ {BaseCid, true}, {BaseCid + "/VARS/O", false} }), "");
    End("Kept", T({ {BaseCid, true}, {BaseCid + "/FILES/%GameDir%/saves", false} }), "");
    End("Lang", T({ {BaseCid, true}, {BaseCid + "/FILES/%GameDir%/de.txt", false}, {BaseCid + "/VARS/de_only", false} }), "");
    End("InKept", T({ {BaseCid, true}, {BaseCid + "/FILES/%GameDir%/Saves/s.sav", false}, {BaseCid + "/VARS/o", false} }), "");
    NodeIndex Idx;
    ManifestModel::ScanBundleNodes(D, Idx);
    ManifestModel::DeriveFacts(Idx);
    std::vector<std::string> E, W;
    Validate::Nodes(Idx, E, W);
    const auto Has = [&](const std::string &Name, const std::string &What) {
        for (const auto &X : E) if (X.find("'" + Cids[Name] + "'") != std::string::npos && X.find(What) != std::string::npos) return true;
        return false;
    };
    CHECK(!Has("Left", "lies beneath"));
    CHECK(Has("Whole", "lies beneath"));
    CHECK(Has("Moved", "lies beneath"));
    CHECK(!Has("MovedLeft", "lies beneath"));
    CHECK(Has("Typo", "holds nothing there"));
    CHECK(Has("Option", "holds nothing there"));
    CHECK(Has("Kept", "KEEPs"));
    CHECK(!Has("InKept", "KEEPs") && !Has("InKept", "holds nothing"));
    for (const char *N : { "Left", "MovedLeft", "Lang" }) CHECK(!Has(N, "holds nothing") && !Has(N, "KEEPs"));   // (Lang: behind an enum choice)
    fs::remove_all(D);
}

//A removal under what the package keeps for the user is no error: the mount makes it in its turn (the package's own file
//is gone from its layers; the user's copy, above them, stays), written as a null or as an edit's Delete. A Delete that an
//option decides is an edit after the mount, and the launch refuses one that reaches the user's state: that one is still
//said, and only where it reaches kept state. Teeth: a removal in its turn reported; an option's Delete let by.
TEST(node10_validate_takes_a_removal_under_keep_for_the_mounts_and_refuses_an_options_delete_there)
{
    const fs::path D = Fresh("keepremove");
    const json Base = json::parse(R"J({"LABEL":"Base","FILES":{"%GameDir%":{"g.txt":[1,"bafyG"],"h.txt":[1,"bafyH"],"Saves":{"s.sav":[1,"bafyS"]}}},
        "VARS":{"clean":{"DEFAULT":"0"}},"KEEP":{"FILES/%GameDir%/Saves/":true}})J");
    const std::string BaseCid = CidOf(Write(D / "Base.json", Base));
    std::map<std::string, std::string> Cids;
    const auto End = [&](const std::string &Name, const std::string &Key, const json &Value) {
        json N = { {"LABEL", Name}, {"VARIANT", "1"}, {"TAKE", { {BaseCid, true} }} };
        N["FILES"] = json::object();
        N["FILES"][Key] = Value;
        N["EXEC"] = { {Name + " v1", { {"HOST", "win32"}, {"EXE", "%GameDir%/g.txt"} }} };
        std::string Why; CHECK(Node10::NestNode(N, Why)); CHECK(Node10::Check(N).empty());   // (the address as its place in the tree)
        Cids[Name] = CidOf(Write(D / (Name + ".json"), N));
    };
    End("Null", "%GameDir%/Saves/s.sav", nullptr);
    End("Edit", "%GameDir%/Saves/s.sav#TEXT", { {"MODE", "Delete"} });
    End("Option", "%GameDir%/Saves/s.sav#TEXT", { {"MODE", "Delete"}, {"WHEN", "%clean%==1"} });
    End("Elsewhere", "%GameDir%/h.txt#TEXT", { {"MODE", "Delete"}, {"WHEN", "%clean%==1"} });
    NodeIndex Idx;
    ManifestModel::ScanBundleNodes(D, Idx);
    ManifestModel::DeriveFacts(Idx);
    std::vector<std::string> E, W;
    Validate::Nodes(Idx, E, W);
    const auto Has = [&](const std::string &Name, const std::string &What) {
        for (const auto &X : E) if (X.find("'" + Cids[Name] + "'") != std::string::npos && X.find(What) != std::string::npos) return true;
        return false;
    };
    CHECK(!Has("Null", "which the user keeps"));
    CHECK(!Has("Edit", "which the user keeps"));
    CHECK(Has("Option", "that an option decides reaches 'FILES/%GameDir%/Saves/', which the user keeps"));
    CHECK(!Has("Elsewhere", "which the user keeps"));
    fs::remove_all(D);
}

//A layer WHEN reads the FINAL variables, after every applied part's declarations, gated ones included (HoMM3: the HD Mod
//graft sets the end's h3_ddraw_redirect to 0 on Complete only, and the end's own BinaryPatch of Heroes3.exe under
//"%h3_ddraw_redirect%==1" stayed, read with the end's default). Without the graft, or on another game, the patch is
//there; the EXEC-only resolve gates entries alike; a declaration a TAKE leaves out stays out; a declaration on only
//while its own condition is off never settles and is refused. Teeth: read only phase 1's ungated declarations; compare
//no variable; never refuse the loop; leave the declarations out of the EXEC-only resolve; fold them past their view.
TEST(node10_a_layer_when_reads_the_final_variables_a_graft_sets)
{
    Lib10 L("whenfinal");
    const std::string End = L.Add("End", json::parse(R"J({"LABEL":"End","VARIANT":"English","FILES":{"%GameDir%":{"Heroes3.exe":[4,"bafyH"]}},
        "VARS":{"h3_ddraw_redirect":{"DEFAULT":"1"},"h3_game":{"DEFAULT":"complete"}},
        "EXEC":{"End v1":{"HOST":"win32","EXE":"%GameDir%/Heroes3.exe"}},
        "WHEN":{"%h3_ddraw_redirect%==1":{"FILES":{"%GameDir%":{"Heroes3.exe#BYTES:0x10":{"MODE":"Replace","OFFSET":"0x10","EXPECT":"00","REPLACE":"01"}}},
                                           "EXEC":{"Redirect check":{"HOST":"win32","EXE":"%GameDir%/Heroes3.exe"}}}}})J"));
    const std::string Hd = L.Add("HD", { {"LABEL", "HD"}, {"INTO", json::array({ End })},
        {"WHEN", { {"%h3_game%==complete", { {"VARS", { {"h3_ddraw_redirect", { {"DEFAULT", "0"} }} }} }} }} });
    const auto Patched = [](const Fold::Plan &P) { for (const auto &I : P.Seq) if (I.Kind == "EDIT" && I.Target == "%GameDir%/Heroes3.exe") return true; return false; };
    const Fold::Plan With = Fold::Resolve(L.Lib, End, {}, {}, { Hd });
    CHECK(With.Error.empty());
    CHECK(!Patched(With));
    CHECK_EQ(With.WhenVars.count("h3_ddraw_redirect") ? With.WhenVars.at("h3_ddraw_redirect") : std::string(), std::string("0"));
    CHECK(Patched(Fold::Resolve(L.Lib, End)));
    CHECK(Patched(Fold::Resolve(L.Lib, End, { {"h3_game", "sod"} }, {}, { Hd })));
    //the entries are gated alike (the EXEC-only resolve composes the declarations too)
    CHECK(Fold::ResolveEntries(L.Lib, End).Exec.contains("Redirect check"));
    //a declaration a TAKE leaves out is out of the final variables too: the patch's condition does not hold
    const std::string Bare = L.Add("Bare", { {"LABEL", "Bare"}, {"VARIANT", "Bare"}, {"TAKE", { {End, true}, {End + "/VARS/h3_ddraw_redirect", false} }} });
    CHECK(!Patched(Fold::Resolve(L.Lib, Bare)));
    const std::string Osc = L.Add("Osc", json::parse(R"J({"LABEL":"Osc","VARIANT":"1","VARS":{"a":{"DEFAULT":"1"}},"WHEN":{"%a%==1":{"VARS":{"a":{"DEFAULT":"0"}}}}})J"));
    CHECK(Fold::Resolve(L.Lib, Osc).Error.find("never settle") != std::string::npos);
}
