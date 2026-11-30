#include <thread>
#include "vgtest.h"
#include "validate.h"
#include "manifestmodel.h"
#include "nodefixture.h"
#include "nodelower.h"
#include "contentfile.h"
#include "fold.h"
#include "cid.h"
#include "layerspec.h"   // NormalizeVPath — linked from vgfs_core (the parity test below)
#include "vgdelta.h"     // GenerateDelta — a real delta for the case lint
#include "launchtree.h"  // LaunchTree — a launch as VidyaGodFS reads it
#include "coding.h"      // a coded stream minted for the CODED layer test
#include "descbuilders.h"
#include "lz4family.h"   // Bethesda's packer, as the family that predicts it (a BSA made here)
#include "codedcache.h"  // a predicted record mounts its plain twin
#include "overlay.h"
#include "vfsops.h"      // the filesystem read in-process, as the game would see it

#include <zip.h>

#include <algorithm>
#include <iostream>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

using nlohmann::ordered_json;
namespace NF = NodeFixture;

// Generation 6, one rule per test. The FOLD itself (expansion, occurrences, TAKE/TARGET, the per-address fold) is held
// plan-for-plan to the reference resolver by tools/gen6/fold_gate.py (ctest: fold_fixtures); these cover what the
// engine builds on it — parsing and the vocabulary, the index's derived facts, closure, lowering, ownership, the
// validator, and identity.

static void Add(NodeIndex &Idx, const ordered_json &J, const std::string &Dir = "/bundle")
{
    Node N;
    if (ManifestModel::ParseNode(J, "f.json", Dir, N)) Idx.Nodes[N.Key()] = N;
}
static void AddChain(NodeIndex &Idx, const std::string &Id, const std::vector<ordered_json> &Sections,
                     const std::vector<std::string> &Contains = {}, const ordered_json &Tail = ordered_json::object(),
                     const std::string &Dir = "/bundle")
{
    for (const auto &N : NF::Chain(Id, Sections, Contains, Tail)) Add(Idx, N, Dir);
}
static bool AnyContains(const std::vector<std::string> &V, const std::string &Needle)
{
    for (const auto &S : V) if (S.find(Needle) != std::string::npos) return true;
    return false;
}
static std::vector<std::string> Errors(const NodeIndex &Idx, std::vector<std::string> *Warnings = nullptr)
{
    std::vector<std::string> E, W;
    Validate::Nodes(Idx, E, W);
    if (Warnings) *Warnings = W;
    return E;
}

// ---- parsing and the vocabulary -------------------------------------------------------------------------------

TEST(parse_reads_a_gen6_node)
{
    const ordered_json J = {
        {"CID", "h1"}, {"LABEL", "v"}, {"VARIANT", "1.0"},
        {"LAYERS", ordered_json::array({
            {{"NODE", "base"}, {"WHEN", "bafkreirivalnoderivalnoderivalnoderivalnoderivalnoderivalno == false"}},
            {{"ZIP", "g.zip"}, {"SOURCE", "Qm1"}, {"SIZE", 5}, {"TARGET", "FILES/%GameDir%"}},
            {{"EDIT", ordered_json::array({ {{"MODE", "Poke"}, {"OFFSET", "0x1"}, {"VALUE", "00"}} })}, {"TARGET", "FILES/%GameDir%/g.exe"}},
            {{"EXEC", ordered_json::object({ {"Play", {{"HOST", "win32"}, {"EXE", "%GameDir%/g.exe"}, {"TILE", {{"UID", "7"}}}, {"RECOMMENDED", true}}} })}},
        })},
    };
    Node N;
    CHECK(ManifestModel::ParseNode(J, "f.json", "/b", N));
    CHECK(N.LowerError.empty());
    CHECK_EQ(N.Cid, std::string("h1"));
    CHECK_EQ(N.Variant, std::string("1.0"));
    CHECK(N.Recommended.empty());                                     // derived from its entries (DeriveFacts)
    CHECK(N.Refs == std::vector<std::string>{"base"});                // NODE refs are followed…
    CHECK(N.Requires == std::vector<std::string>{"bafkreirivalnoderivalnoderivalnoderivalnoderivalnoderivalno"});   // …a condition's node CIDs only compared
    CHECK(N.Into.empty());
    CHECK(!N.IsGraft);
    CHECK(N.OwnTile);
    //Its own layers lowered to the engine's vocabulary: content (TARGET without the FILES namespace), edit ops; the
    //content ones kept on the node.
    const nlohmann::ordered_json Lowered = N.LoweredLayers();
    CHECK_EQ(N.ContentLayers.size(), (size_t)1);
    CHECK_EQ(N.ContentLayers[0].dump(), Lowered[0].dump());
    CHECK_EQ(Lowered.size(), (size_t)2);
    CHECK_EQ(Lowered[0]["TYPE"].get<std::string>(), std::string("VFSZipLayer"));
    CHECK_EQ(Lowered[0]["TARGET"].get<std::string>(), std::string("%GameDir%"));
    CHECK_EQ(Lowered[0]["SOURCE"]["CID"].get<std::string>(), std::string("Qm1"));
    CHECK_EQ(Lowered[0]["SOURCE"]["SIZE"].get<int>(), 5);
    CHECK_EQ(Lowered[1]["TYPE"].get<std::string>(), std::string("BinaryPatch"));
    CHECK_EQ(Lowered[1]["FILE"].get<std::string>(), std::string("%GameDir%/g.exe"));
}

TEST(a_part_is_a_node_whose_list_begins_with_into)
{
    Node G, H;
    CHECK(ManifestModel::ParseNode({{"LABEL", "g"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"v"})}}, {{"ZIP", "m.zip"}} })}}, "f", "/b", G));
    CHECK(ManifestModel::ParseNode({{"LABEL", "h"}, {"LAYERS", ordered_json::array({ {{"ZIP", "m.zip"}}, {{"INTO", ordered_json::array({"v"})}} })}}, "f", "/b", H));
    CHECK(G.IsGraft);
    CHECK(G.Into == std::vector<std::string>{"v"});
    CHECK(!H.IsGraft);                                                // INTO layers must open the list: refused
    CHECK(!H.LowerError.empty());
}

// A layer's LABEL and SECTION name it and place it in the editor's tree; the fold never reads them, so a named layer
// lowers exactly like the bare one. Teeth: drop them from CheckLayer's accepted keys (the node stops lowering).
TEST(a_layer_label_and_section_are_presentation_only)
{
    Node Bare, Named;
    CHECK(ManifestModel::ParseNode({{"LABEL", "n"}, {"LAYERS", ordered_json::array({ {{"ENV", {{"A", "1"}}}} })}}, "f", "/b", Bare));
    CHECK(ManifestModel::ParseNode({{"LABEL", "n"}, {"LAYERS", ordered_json::array({ {{"ENV", {{"A", "1"}}},
          {"LABEL", "Font hinting"}, {"SECTION", "Compatibility/Fonts"}, {"COMMENT", "why"}} })}}, "f", "/b", Named));
    CHECK(Named.LowerError.empty());
    CHECK_EQ(Named.LoweredLayers().dump(), Bare.LoweredLayers().dump());
}

TEST(the_vocabulary_refuses_malformed_nodes_and_keeps_them_indexed)
{
    const std::vector<ordered_json> Bad = {
        {{"LABEL", "a"}, {"LAYERS", ordered_json::array({ {{"ZIP", "x.zip"}, {"DIR", "y"}} })}},          // two type keys
        {{"LABEL", "b"}, {"LAYERS", ordered_json::array({ {{"PATH", "x.zip"}} })}},                          // none
        {{"LABEL", "c"}, {"OVER", ordered_json::array()}, {"LAYERS", ordered_json::array()}},                // unknown field
        {{"LABEL", "d"}, {"VARIANT", ""}, {"LAYERS", ordered_json::array()}},                                 // empty VARIANT
        {{"LABEL", "e"}, {"RECOMMENDED", ordered_json::array({"7"})}, {"LAYERS", ordered_json::array()}},     // node-level: it is the entry's
        {{"LABEL", "f"}, {"LAYERS", ordered_json::array({ {{"EDIT", ordered_json::array({ {{"MODE", "Poke"}} })}} })}},   // no TARGET
        {{"LABEL", "g"}, {"LAYERS", ordered_json::array({ {{"KEEP", {{"EXEC/Play", true}}}} })}},             // KEEP outside FILES/REG/VARS
        {{"LABEL", "h"}, {"LAYERS", ordered_json::array({ {{"ZIP", "x.zip"}, {"TARGET", "REG/HKCU"}} })}},     // content TARGET not in FILES
        {{"LABEL", "i"}, {"LAYERS", ordered_json::array({ {{"EDIT", ordered_json::array({ {{"MODE", "Poke"}, {"VALUE", 5}} })}, {"TARGET", "FILES/x"}} })}},   // VALUE not text
        {{"LABEL", "j"}, {"LAYERS", ordered_json::array({ {{"EXEC", ordered_json::array({ {{"LABEL", "Play"}} })}} })}},   // EXEC a list, not {label: entry}
        {{"LABEL", "k"}, {"LAYERS", ordered_json::array({ {{"ENV", {{"A", "1"}}}, {"LABEL", ""}} })}},             // empty layer LABEL
        {{"LABEL", "l"}, {"LAYERS", ordered_json::array({ {{"ENV", {{"A", "1"}}}, {"SECTION", 3}} })}},            // SECTION not a path
    };
    for (const auto &J : Bad)
    {
        Node N;
        CHECK(ManifestModel::ParseNode(J, "f.json", "/b", N));        // still a node: indexed so validation can name it
        CHECK(!N.LowerError.empty());
        CHECK(N.LoweredLayers().empty() && N.ContentLayers.empty());                                      // …and it lowers to nothing
    }
    NodeIndex Idx;
    Add(Idx, Bad[0]);
    CHECK(AnyContains(Errors(Idx), "exactly one type key"));
}

// ---- the index: closure and derived facts ---------------------------------------------------------------------

// An empty key names no node - a reference not filled in yet (NODE "") - even when a node has no LABEL or working
// handle (both ""). Teeth: drop the guard (the nameless node is found).
TEST(an_empty_key_finds_no_node)
{
    NodeIndex Idx;
    Node N;
    CHECK(ManifestModel::ParseNode(ordered_json::parse(R"({"LAYERS":[{"ZIP":"a.zip"}]})"), "f.json", "/bundle", N));
    N.Cid = "bafkreinamelessnode";                        // a library node: keyed by its CID, no LABEL, no handle
    Idx.Nodes[N.Cid] = N;
    CHECK(Idx.Find("") == nullptr);
    CHECK(Idx.Find("bafkreinamelessnode") != nullptr);
}

TEST(closure_follows_node_refs_post_order_and_reports_missing)
{
    NodeIndex Idx;
    AddChain(Idx, "lib", { NF::Content("zip", "l.zip") });
    AddChain(Idx, "v", { NF::Content("zip", "a.zip"), ordered_json{{"ZIP", "b.zip"}} }, { "lib", "ghost" });
    std::vector<std::string> Missing;
    const auto Order = ManifestModel::Closure(Idx, "v", &Missing);
    CHECK((Order == std::vector<std::string>{ "lib", "v__l0", "v" }));   // contained first, the root last
    CHECK((Missing == std::vector<std::string>{ "ghost" }));
    //Options count: a download is whole chains, a WHEN-gated NODE layer included.
    NodeIndex Idx2;
    AddChain(Idx2, "opt", { NF::Content("zip", "o.zip") });
    Add(Idx2, { {"CID", "g"}, {"LABEL", "g"}, {"LAYERS", ordered_json::array({ {{"NODE", "opt"}, {"WHEN", "%o%==1"}} })} });
    CHECK(ManifestModel::Closure(Idx2, "g").size() == 2);
}

TEST(facts_come_from_the_entries_a_row_ends_with)
{
    // base carries the tile on an entry that does not run; a variant's own Play entry replaces it WHOLE (nothing folds):
    // without a TILE of its own it presents no card, and with one it presents it — its own TITLE and META.
    NodeIndex Idx;
    AddChain(Idx, "base", { NF::Merge({ NF::Content("zip", "g.zip", "%GameDir%"), NF::Tile("7", "Game", {{"TGDBID", "7"}}) }) });
    AddChain(Idx, "bare", { NF::Merge({ NF::Exec("win32", "%GameDir%/g.exe"), NF::Variant("bare") }) }, { "base" });
    AddChain(Idx, "v", { NF::Merge({ NF::Exec("win32", "%GameDir%/g.exe"), NF::Tile("7", "Game v", {{"TGDBID", "7"}}), NF::Variant("1.0") }) }, { "base" });
    ManifestModel::DeriveFacts(Idx);
    const Node &B = Idx.Nodes.at("bare");
    CHECK(B.HasExec && B.Faces.empty());                                 // the base's tile went with its entry
    const Node &V = Idx.Nodes.at("v");
    CHECK(V.IsVariant());
    CHECK(V.HasExec && !V.HasRunner);
    CHECK_EQ(V.HostPlatform, std::string("win32"));
    CHECK_EQ(V.Exec["CONTENTPATH"].get<std::string>(), std::string("%GameDir%/g.exe"));
    CHECK(V.Faces == std::vector<std::string>{"7"});
    CHECK_EQ(V.Uid, std::string("7"));
    CHECK_EQ(V.PackageUid, std::string("7"));
    CHECK_EQ(V.Meta.value("TGDBID", std::string()), std::string("7"));   // META hoisted flat
    CHECK(Idx.Nodes.at("base").OwnTile && !Idx.Nodes.at("base").HasExec);   // an entry with no program does not run
}

// The default entry (09 §9.2) — what a row's card runs and shows: the node's own RECOMMENDED entry, else its own tiled
// entry, else an inherited RECOMMENDED one, else the first tiled one. Teeth: drop any one step (the next one picks
// another entry: A over B, Inh over Mine, X over Y).
// One recommended row per card (09): two is a contradiction, none among several an accident of naming. A scope
// never hides a card's recommended row, and reports only the cards a row of it is on. Teeth: accept two; accept
// none; count only the scope's rows (s1 and s3 look unrecommended); report every card whatever the scope.
TEST(a_card_has_one_recommended_row)
{
    NodeIndex Idx;
    const auto Row = [&](const char *Id, const char *Uid, bool Rec) {
        ordered_json E = { {"HOST", "win32"}, {"EXE", "g.exe"}, {"TILE", {{"UID", Uid}, {"TITLE", "T"}}} };
        if (Rec) E["RECOMMENDED"] = true;
        Add(Idx, { {"CID", Id}, {"LABEL", Id}, {"VARIANT", Id}, {"LAYERS", ordered_json::array({ {{"EXEC", {{"Play", E}}}} })} });
    };
    Row("r1", "5", true); Row("r2", "5", true);
    Row("q1", "6", false); Row("q2", "6", false);
    Row("s1", "7", false); Row("s2", "7", true); Row("s3", "7", false);
    ManifestModel::DeriveFacts(Idx);
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "tile 5: 2 rows are RECOMMENDED"));
    CHECK(AnyContains(E, "tile 6: 2 rows"));
    CHECK(!AnyContains(E, "tile 7"));
    std::vector<std::string> Es, Ws;
    const std::set<std::string> Scope = { "s1", "s3" };
    Validate::Nodes(Idx, Es, Ws, &Scope);
    CHECK(!AnyContains(Es, "tile 7"));                       // s2, outside the scope, is its recommended row
    CHECK(!AnyContains(Es, "tile 6") && !AnyContains(Es, "tile 5"));
}

// A package scope is all of the package (the Golden Pass's NetMech disc, 2026-11-29: a disc node that did not lower,
// named by no row, validated clean under --scope <uid>). Teeth: scope a UID to its closure only (bad is missed); take
// every package's nodes (other comes in); take a node id's whole folder (sib comes in).
TEST(a_package_scope_validates_every_node_of_the_package)
{
    NodeIndex Idx;
    Add(Idx, { {"CID", "row"}, {"LABEL", "row"}, {"VARIANT", "row"}, {"LAYERS", ordered_json::array({
        {{"EXEC", {{"Play", {{"HOST", "win32"}, {"EXE", "g.exe"}, {"TILE", {{"UID", "9257"}, {"TITLE", "T"}}}}}}}} })} }, "/lib/[9257] T");
    Add(Idx, { {"CID", "bad"}, {"LABEL", "bad"}, {"LAYERS", ordered_json::array({ {{"BOGUS", 1}} })} }, "/lib/[9257] T");
    Add(Idx, { {"CID", "sib"}, {"LABEL", "sib"}, {"LAYERS", ordered_json::array({ ordered_json{{"ZIP", "s.zip"}} })} }, "/lib/[9257] T");
    Add(Idx, { {"CID", "other"}, {"LABEL", "other"}, {"LAYERS", ordered_json::array({ ordered_json{{"ZIP", "o.zip"}} })} }, "/lib/[1] O");
    ManifestModel::DeriveFacts(Idx);
    CHECK(!Idx.Nodes.at("bad").LowerError.empty());
    auto Sc = Validate::ScopeOf(Idx, "9257");
    CHECK(Sc.count("row") && Sc.count("bad") && Sc.count("sib") && !Sc.count("other"));
    std::vector<std::string> Es, Ws;
    Validate::Nodes(Idx, Es, Ws, &Sc);
    CHECK(AnyContains(Es, "bad"));
    Sc = Validate::ScopeOf(Idx, "[9257] T");
    CHECK(Sc.count("bad") && !Sc.count("other"));
    Sc = Validate::ScopeOf(Idx, "row");                     // a node: its closure only
    CHECK(Sc.count("row") && !Sc.count("sib") && !Sc.count("bad"));
    CHECK(Validate::ScopeOf(Idx, "nothing").empty());
}

// A graft that runs is a row: with no TILE and no TAKE of one it appears on no card. And one TAKE selecting a place
// twice (one selection inside another: a folder's file, a key's subkey or value) is refused. Teeth: accept the
// faceless graft; miss the registry's \ or #; double a trailing separator.
TEST(a_faceless_graft_row_and_a_twice_taken_place_are_errors)
{
    NodeIndex Idx;
    Add(Idx, { {"CID", "base"}, {"LABEL", "base"}, {"LAYERS", ordered_json::array({ ordered_json{{"ZIP", "b.zip"}} })} });
    Add(Idx, { {"CID", "port"}, {"LABEL", "port"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"base"})}},
        {{"EXEC", {{"Port", {{"HOST", "linux"}, {"EXE", "port"}}}}}} })} });
    const auto Taker = [&](const char *Id, std::initializer_list<const char *> Sel) {
        ordered_json T = ordered_json::array();
        for (const char *S : Sel) T.push_back(S);
        Add(Idx, { {"CID", Id}, {"LABEL", Id}, {"LAYERS", ordered_json::array({ {{"NODE", "base"}, {"TAKE", T}} })} });
    };
    Taker("sub", { "REG/HKCU\\A", "REG/HKCU\\A\\B" });
    Taker("val", { "REG/HKCU\\A", "REG/HKCU\\A#v" });
    Taker("dir", { "FILES/Data/", "FILES/Data/x" });
    Taker("ok", { "REG/HKCU\\A", "REG/HKCU\\AB", "FILES/Data", "FILES/DataX" });
    ManifestModel::DeriveFacts(Idx);
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "appears on no card"));
    CHECK(AnyContains(E, "'REG/HKCU\\A\\B' twice"));
    CHECK(AnyContains(E, "'REG/HKCU\\A#v' twice"));
    CHECK(AnyContains(E, "'FILES/Data/x' twice"));
    CHECK(!AnyContains(E, "'REG/HKCU\\AB' twice") && !AnyContains(E, "'FILES/DataX' twice"));
}

TEST(the_default_entry_is_own_recommended_then_own_then_inherited_recommended)
{
    NodeIndex Idx;
    const auto E = [](const char *Exe, const char *Uid, bool Rec = false) {
        ordered_json J = { {"HOST", "win32"}, {"EXE", Exe}, {"TILE", {{"UID", Uid}}} };
        if (Rec) J["RECOMMENDED"] = true;
        return J;
    };
    Add(Idx, { {"CID", "two"}, {"LABEL", "two"}, {"LAYERS", ordered_json::array({ {{"EXEC", {{"A", E("a.exe", "2")}, {"B", E("b.exe", "2", true)}}}} })} });
    Add(Idx, { {"CID", "b1"}, {"LABEL", "b1"}, {"LAYERS", ordered_json::array({ {{"EXEC", {{"Inh", E("i.exe", "1")}}}} })} });
    Add(Idx, { {"CID", "own"}, {"LABEL", "own"}, {"LAYERS", ordered_json::array({ {{"NODE", "b1"}}, {{"EXEC", {{"Mine", E("m.exe", "1")}}}} })} });
    Add(Idx, { {"CID", "b2"}, {"LABEL", "b2"}, {"LAYERS", ordered_json::array({ {{"EXEC", {{"X", E("x.exe", "3")}, {"Y", E("y.exe", "3", true)}}}} })} });
    Add(Idx, { {"CID", "inh"}, {"LABEL", "inh"}, {"LAYERS", ordered_json::array({ {{"NODE", "b2"}} })} });
    ManifestModel::DeriveFacts(Idx);
    CHECK_EQ(Idx.Nodes.at("two").Label, std::string("B"));
    CHECK_EQ(Idx.Nodes.at("own").Label, std::string("Mine"));
    CHECK_EQ(Idx.Nodes.at("inh").Label, std::string("Y"));
}

// A part is ticked by default ("*" in Recommended) only when its INTO says RECOMMENDED and it writes no game entry of
// its own (a part with one is a row); a runner's entry does not make it a row. Teeth: tick every INTO; drop the row
// exclusion; count runner entries as game entries.
TEST(a_part_is_ticked_by_its_into_unless_it_is_a_row)
{
    NodeIndex Idx;
    const auto Star = [&](const char *Id) { const auto &R = Idx.Nodes.at(Id).Recommended; return std::find(R.begin(), R.end(), "*") != R.end(); };
    Add(Idx, { {"CID", "base"}, {"LABEL", "base"}, {"LAYERS", ordered_json::array({ ordered_json{{"ZIP", "b.zip"}} })} });
    Add(Idx, { {"CID", "plain"}, {"LABEL", "plain"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"base"})}}, ordered_json{{"ZIP", "p.zip"}} })} });
    Add(Idx, { {"CID", "rec"}, {"LABEL", "rec"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"base"})}, {"RECOMMENDED", true}}, ordered_json{{"ZIP", "r.zip"}} })} });
    Add(Idx, { {"CID", "row"}, {"LABEL", "row"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"base"})}, {"RECOMMENDED", true}},
        {{"EXEC", {{"Port", {{"HOST", "linux"}, {"EXE", "port"}}}}}} })} });
    Add(Idx, { {"CID", "card"}, {"LABEL", "card"}, {"LAYERS", ordered_json::array({ {{"EXEC", {{"Play", {{"HOST", "win32"}, {"EXE", "g.exe"}, {"TILE", {{"UID", "4"}}}}}}}} })} });
    Add(Idx, { {"CID", "taken"}, {"LABEL", "taken"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"base"})}, {"RECOMMENDED", true}},
        {{"EXEC", {{"Port", {{"HOST", "linux"}, {"EXE", "port"}}}}}},
        {{"NODE", "card"}, {"TAKE", ordered_json::array({ ordered_json::array({"EXEC/Play/TILE", "EXEC/Port/TILE"}) })}} })} });
    Add(Idx, { {"CID", "eng"}, {"LABEL", "eng"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"base"})}, {"RECOMMENDED", true}},
        {{"EXEC", {{"Engine", {{"HOST", "linux"}, {"GUEST", ordered_json::array({"custom"})}}}}}} })} });
    ManifestModel::DeriveFacts(Idx);
    CHECK(!Star("plain"));
    CHECK(Star("rec"));
    CHECK(!Star("row"));
    CHECK(!Star("taken"));                                   // a row under the card whose tile it takes
    CHECK((Idx.Nodes.at("taken").Faces == std::vector<std::string>{"4"}));
    for (const auto &E : Errors(Idx))                        // on a card: no "appears on no card"
        CHECK(!(E.find("node 'taken'") != std::string::npos && E.find("appears on no card") != std::string::npos));
    CHECK(Star("eng"));
}

// A card's face is the FULL tile wherever a row carries it: AoE2's The Conquerors card has its full tile on 1.0c and
// the recommended 1.0e names it by {UID} only. Teeth: present the recommended row's stub (the card named by a CID).
TEST(a_cards_face_is_its_full_tile_on_any_row)
{
    NodeIndex Idx;
    AddChain(Idx, "c", { NF::Merge({ NF::Tile("13006", "The Conquerors", {{"YEAR", "2000"}}), NF::Exec("win32", "age2_x1.exe"), NF::Variant("1.0c") }) });
    AddChain(Idx, "e", { NF::Merge({ NF::Tile("13006"), NF::Exec("win32", "age2_x1.exe"), NF::Variant("1.0e"), NF::Recommended() }) }, { "c" });
    ManifestModel::DeriveFacts(Idx);
    CHECK(Idx.Nodes.at("e").Recommended == std::vector<std::string>{"13006"});
    CHECK_EQ(Idx.Nodes.at("e").Meta.value("TITLE", std::string()), std::string("The Conquerors"));
    CHECK_EQ(Idx.Tiles.at("13006").value("TITLE", std::string()), std::string("The Conquerors"));
    std::vector<std::string> W;
    Errors(Idx, &W);
    CHECK(!AnyContains(W, "has no TITLE"));
}

TEST(a_tiles_presentation_is_its_recommended_variants_fold)
{
    // Two variants of one tile; each writes its own Play entry with a different TITLE. The shelf shows the recommended
    // row's tile, the RECOMMENDED its entry says (one per card).
    NodeIndex Idx;
    AddChain(Idx, "base", { NF::Merge({ NF::Tile("7", "Old Title"), NF::Exec("win32", "g.exe") }) });
    AddChain(Idx, "a", { NF::Merge({ NF::Tile("7", "Title A"), NF::Exec("win32", "g.exe"), NF::Variant("a") }) }, { "base" });
    AddChain(Idx, "b", { NF::Merge({ NF::Tile("7", "Title B"), NF::Exec("win32", "g.exe"), NF::Variant("b"), NF::Recommended() }) }, { "base" });
    ManifestModel::DeriveFacts(Idx);
    CHECK(Idx.Nodes.at("b").Recommended == std::vector<std::string>{"7"});
    CHECK(Idx.Nodes.at("a").Recommended.empty());
    CHECK_EQ(Idx.Nodes.at("a").Meta.value("TITLE", std::string()), std::string("Title B"));
    CHECK_EQ(Idx.Nodes.at("b").Meta.value("TITLE", std::string()), std::string("Title B"));
}

TEST(a_tiles_entry_is_replaced_whole)
{
    // The expansion's Play entry replaces the base game's whole (nothing folds): its own cover file, not yet published
    // (no SOURCE), never the base cover's SOURCE (the card would fetch and show the base game's image), and only its
    // own META.
    NodeIndex Idx;
    ordered_json Base = NF::Merge({ NF::Tile("749", "AoK", {{"YEAR", "1999"}}), NF::Exec("win32", "empires2.exe"), NF::Variant("aok") });
    Base["LAYERS"][0]["EXEC"]["Play"]["TILE"]["COVER"] = { {"FILE", "aok.png"}, {"SOURCE", "bafkreiaokcover"}, {"SIZE", 7} };
    ordered_json Tc = NF::Merge({ NF::Tile("13006", "TC", {{"DEVELOPER", "Ensemble"}}), NF::Variant("tc") });
    Tc["LAYERS"][0]["EXEC"]["Play"]["TILE"]["COVER"] = { {"FILE", "tc.png"} };
    AddChain(Idx, "aok", { Base });
    AddChain(Idx, "tc", { Tc }, { "aok" });
    ManifestModel::DeriveFacts(Idx);
    const ordered_json &Cv = Idx.Nodes.at("tc").Meta["COVER"];
    CHECK_EQ(Cv.value("PATH", std::string()), std::string("tc.png"));
    CHECK(!Cv.contains("SOURCE"));
    CHECK(!Idx.Nodes.at("tc").Meta.contains("YEAR"));
    CHECK_EQ(Idx.Nodes.at("tc").Meta.value("DEVELOPER", std::string()), std::string("Ensemble"));
    CHECK_EQ(Idx.Nodes.at("aok").Meta["COVER"]["SOURCE"].value("CID", std::string()), std::string("bafkreiaokcover"));
}

TEST(package_uid_is_the_root_of_the_parentuid_chain)
{
    NodeIndex Idx;
    AddChain(Idx, "roc", { NF::Merge({ NF::Tile("802", "RoC"), NF::Exec("win32", "war3.exe"), NF::Variant("roc") }) });
    AddChain(Idx, "tft", { NF::Merge({ NF::Tile("803", "TFT", {}, "802"), NF::Variant("tft") }) }, { "roc" });
    ManifestModel::DeriveFacts(Idx);
    CHECK_EQ(Idx.Nodes.at("tft").Uid, std::string("803"));
    CHECK_EQ(Idx.Nodes.at("tft").PackageUid, std::string("802"));   // %PackageUID% = the family (the base game)
    CHECK_EQ(Idx.Nodes.at("tft").GameKey(), std::string("802"));
}

TEST(a_runner_is_an_entry_with_guest_platforms)
{
    NodeIndex Idx;
    ordered_json R = NF::Runner("linux64", {"win32", "win64"}, "%RunnerMount%/proton");
    R["LAYERS"][0]["EXEC"]["run"]["GUEST_ROOTS"] = { {"%GameDir%", "C:\\%PackageUID%"} };
    R["LAYERS"][0]["EXEC"]["run"]["DRIVES"] = { {"C:", "%PrefixRoot%/drive_c"} };
    R["LAYERS"][0]["EXEC"]["run"]["PREFIX_GENERATE"] = true;
    AddChain(Idx, "proton", { R });
    ManifestModel::DeriveFacts(Idx);
    const Node &P = Idx.Nodes.at("proton");
    CHECK(P.IsRunner() && P.OwnRunner && !P.HasExec);
    CHECK((P.GuestPlatform == std::vector<std::string>{"win32", "win64"}));
    CHECK_EQ(P.Exec["EXECUTABLE"].get<std::string>(), std::string("%RunnerMount%/proton"));
    CHECK(P.Exec["GUEST_ROOTS"].contains("%GameDir%"));
    CHECK(P.Exec["DRIVES"].contains("C:"));
    CHECK(P.Exec["PREFIX_GENERATE"].get<bool>());
}

TEST(tile_endpoints_chain_collapses_to_tip)
{
    // v1 ← v2 ← v3 (each contains the previous and adds content): one download row, the tip, dominating all three.
    NodeIndex Idx;
    AddChain(Idx, "v1", { NF::Merge({ NF::ContentCid("zip", "1.zip", "Qm1"), NF::Exec("win32", "g"), NF::Tile("1"), NF::Variant("1") }) });
    AddChain(Idx, "v2", { NF::Merge({ NF::DeltaOver("2.vgdelta", { "Qm1" }, {}, "Qm2"), NF::Variant("2") }) }, { "v1" });
    AddChain(Idx, "v3", { NF::Merge({ NF::DeltaOver("3.vgdelta", { "Qm2" }), NF::Variant("3") }) }, { "v2" });
    ManifestModel::DeriveFacts(Idx);
    const auto Rows = ManifestModel::TileEndpoints(Idx, { "v1", "v2", "v3" });
    CHECK_EQ(Rows.size(), (size_t)1);
    CHECK((Rows[0].Ids == std::vector<std::string>{ "v3" }));
    CHECK_EQ(Rows[0].LaunchableCount, 3);
    CHECK_EQ(Rows[0].Label, std::string("3"));                        // a row is named by its VARIANT
}

// ---- lowering and ownership -------------------------------------------------------------------------------------

TEST(user_ownership_is_decided_by_the_most_specific_keep)
{
    const ordered_json Keep = { {"FILES/%UserProfile%/Saved Games/X/", {{"NAME", "X"}}},
                                {"FILES/%UserProfile%/Saved Games/X/ubi.ini", false},
                                {"FILES/%GameDir%/Default.cfg#/W:", true} };
    CHECK(NodeLower::UserOwned(Keep, "FILES/%UserProfile%/Saved Games/X/save1.sav"));
    CHECK(!NodeLower::UserOwned(Keep, "FILES/%UserProfile%/Saved Games/X/ubi.ini"));   // taken back
    CHECK(NodeLower::UserOwned(Keep, "FILES/%UserProfile%/saved games/x/other"));       // FILES compare case-insensitively
    CHECK(!NodeLower::UserOwned(Keep, "FILES/%GameDir%/Default.cfg"));                        // the file is the package's…
    CHECK(NodeLower::UserOwned(Keep, "FILES/%GameDir%/Default.cfg#/W:"));                     // …one key in it is the user's
    CHECK(!NodeLower::UserOwned(Keep, "FILES/%Documents%/elsewhere"));                            // nothing covers it: the package's
    // A pattern keep covers the files it names (AoE2's per-profile hotkeys) and nothing beside them.
    // Teeth: compare the pattern as a literal path.
    const ordered_json Hk = { {"FILES/%GameDir%/player*.hki", true} };
    CHECK(NodeLower::UserOwned(Hk, "FILES/%GameDir%/player2.hki"));
    CHECK(NodeLower::UserOwned(Hk, "FILES/%GameDir%/PLAYER12.HKI"));
    CHECK(!NodeLower::UserOwned(Hk, "FILES/%GameDir%/player.nfz"));
    CHECK(!NodeLower::UserOwned(Hk, "FILES/%GameDir%/Data/player2.hki.bak"));
    CHECK(!NodeLower::UserOwned(Hk, "FILES/%GameDir%/sub/player2.hki"));   // only files in the pattern's own folder, as persistence keeps
    const ordered_json Ini = { {"FILES/%GameDir%/*.ini", true} };
    CHECK(NodeLower::UserOwned(Ini, "FILES/%GameDir%/game.ini"));
    CHECK(!NodeLower::UserOwned(Ini, "FILES/%GameDir%/sub/x.ini"));        // a * does not cross a folder
    // The validator: a pattern only in a FILES address's last segment, and never a folder.
    const auto Keeps = [](const char *A) {
        return NodeLower::CheckNode(ordered_json{ {"LABEL", "n"}, {"LAYERS", ordered_json::array({ ordered_json{{"KEEP", {{A, true}}}} })} }, "n");
    };
    CHECK(Keeps("FILES/%GameDir%/save/slot*").empty());
    CHECK(!Keeps("FILES/%GameDir%/*/profile.dat").empty());
    CHECK(!Keeps("REG/HKCU\\Software\\*").empty());
    CHECK(!Keeps("FILES/%GameDir%/save*/").empty());
}

TEST(lower_plan_places_folds_and_applies_edits_by_ownership)
{
    // An EDIT applies to the files beneath it, so every file edit runs after the mount (OVERRIDE) — before the mount
    // (the engine's base pass) a zip's config.ini does not exist yet, and an edit there would shadow it with a stub.
    // The game keeps its save dir but takes ubi.ini back: its edit of ubi.ini is the package's, re-applied every
    // launch; its edit of prefs.ini (inside the kept dir) is a package DEFAULT — applied while the user has no saved
    // copy (IF_UNSAVED). A binary patch always runs after the mount and carries neither.
    const ordered_json Game = { {"CID", "g"}, {"LABEL", "g"}, {"LAYERS", ordered_json::array({
        {{"ZIP", "g.zip"}, {"SOURCE", "Qm1"}, {"SIZE", 9}, {"TARGET", "FILES/%GameDir%"}},
        {{"EDIT", ordered_json::array({ {{"MODE", "Overwrite"}, {"VALUE", "v"}} })}, {"TARGET", "FILES/%UserProfile%/Saved Games/X/ubi.ini"}},
        {{"EDIT", ordered_json::array({ {{"MODE", "ConfigWrite"}, {"KEY", "/W:"}, {"VALUE", "%ScreenWidth%"}} })}, {"TARGET", "FILES/%GameDir%/Default.cfg"}},
        {{"EDIT", ordered_json::array({ {{"MODE", "Overwrite"}, {"VALUE", "p"}} })}, {"TARGET", "FILES/%UserProfile%/Saved Games/X/prefs.ini"}},
        {{"EDIT", ordered_json::array({ {{"MODE", "Poke"}, {"OFFSET", "0x10"}, {"VALUE", "ff"}} })}, {"TARGET", "FILES/%GameDir%/g.exe"}},
        {{"KEEP", {{"FILES/%UserProfile%/Saved Games/X/", {{"NAME", "X"}}}, {"FILES/%UserProfile%/Saved Games/X/ubi.ini", false}}}},
        {{"REG", {{"HKCU\\Software\\A", {{"k1", "1"}, {"k2", "2"}}}}}, {"ARCH", ordered_json::array({"32"})}},
        {{"DLL", {{"d3d8", "n,b"}}}},
        {{"VARS", {{"W", {{"DEFAULT", "1"}}}}}},
    })} };
    Fold::Library Lib;
    Lib.Nodes["g"] = { &Game, "/b" };
    const Fold::Plan P = Fold::Resolve(Lib, "g");
    const ordered_json Ops = NodeLower::LowerPlan(P);
    auto Find = [&](const std::string &Type, const std::string &Key, const std::string &Val) -> const ordered_json * {
        for (const auto &O : Ops) if (O.value("TYPE", std::string()) == Type && O.value(Key, std::string()) == Val) return &O;
        return nullptr;
    };
    const ordered_json *Zip = Find("VFSZipLayer", "TARGET", "%GameDir%");
    CHECK(Zip && (*Zip)["PATH"] == "/b/g.zip" && (*Zip)["SOURCE"]["CID"] == "Qm1" && (*Zip)["SOURCE"]["SIZE"] == 9);
    const ordered_json *Ubi = Find("FileEdit", "FILE", "%UserProfile%/Saved Games/X/ubi.ini");
    CHECK(Ubi && Ubi->value("OVERRIDE", false) && !Ubi->contains("IF_UNSAVED"));   // taken back ⇒ the package's, every launch
    const ordered_json *Cfg = Find("FileEdit", "FILE", "%GameDir%/Default.cfg");
    CHECK(Cfg && Cfg->value("OVERRIDE", false) && !Cfg->contains("IF_UNSAVED"));   // the package's: over the mounted zip
    const ordered_json *Prefs = Find("FileEdit", "FILE", "%UserProfile%/Saved Games/X/prefs.ini");
    CHECK(Prefs && Prefs->value("OVERRIDE", false) && Prefs->value("IF_UNSAVED", false));   // the user's: a default
    const ordered_json *Poke = Find("BinaryPatch", "FILE", "%GameDir%/g.exe");
    CHECK(Poke && !Poke->contains("OVERRIDE") && !Poke->contains("IF_UNSAVED"));
    const ordered_json *Reg = Find("RegEdit", "REGPATH", "HKCU\\Software\\A");
    CHECK(Reg && (*Reg)["KEYVALUES"].size() == 2 && (*Reg)["ARCHITECTURE"] == "32");   // one RegEdit per key
    CHECK(Find("DllOverride", "DLLOVERRIDE", "d3d8=n,b"));
    CHECK(Find("CustomVar", "KEY", "W"));
    const ordered_json *Keep = Find("DeclarePersist", "SCOPE", "file");
    CHECK(Keep && (*Keep)["PATH"] == "%UserProfile%/Saved Games/X/" && (*Keep)["TARGET"] == "X");
    int Persists = 0;
    for (const auto &O : Ops) if (O.value("TYPE", std::string()) == "DeclarePersist") ++Persists;
    CHECK_EQ(Persists, 1);                                              // a KEEP false persists nothing
}

// A delta built over two bases (Wild Metal Country's freeware release over the retail install and its CD music zip):
// BASE_SOURCES reaches the mount as written, in order, wherever the delta's node is placed. And a base no TAKE shows
// still reaches the mount, for its bytes only — and only that: a file nothing shows and no delta reads has no op, and
// one shown already is not mounted again. Teeth: drop the bases; drop a base nothing shows; emit every unshown file.
TEST(a_delta_over_several_bases_lowers_them_in_order)
{
    const ordered_json Retail = { {"CID", "r"}, {"LABEL", "r"}, {"LAYERS", ordered_json::array({
        {{"ZIP", "wmc.zip"}, {"SOURCE", "QmW"}, {"TARGET", "FILES/wmc"}},
        {{"ZIP", "music.zip"}, {"SOURCE", "QmM"}, {"TARGET", "FILES/wmc/WinEnv"}},
        {{"ZIP", "docs.zip"}, {"SOURCE", "QmDocs"}, {"TARGET", "FILES/docs"}} })} };
    const ordered_json Free = { {"CID", "f"}, {"LABEL", "f"}, {"LAYERS", ordered_json::array({
        {{"NODE", "r"}},
        {{"DELTA", "free.vgdelta"}, {"TARGET", "FILES/wmc"}, {"BASE_SOURCES", ordered_json::array({"QmW", "QmM"})}} })} };
    const ordered_json Placed = { {"CID", "s"}, {"LABEL", "s"}, {"LAYERS", ordered_json::array({
        {{"NODE", "f"}, {"TARGET", "FILES/sub"}} })} };
    const ordered_json Taken = { {"CID", "t"}, {"LABEL", "t"}, {"LAYERS", ordered_json::array({
        {{"NODE", "f"}, {"TAKE", ordered_json::array({ ordered_json::array({"FILES/wmc/bin", "bin"}) })}} })} };
    //Retail contained twice: first through a TAKE that hides its game and music, then whole (inside Free) — the delta
    //reads the copies shown, and no unshown copy is mounted for bytes.
    const ordered_json Twice = { {"CID", "u"}, {"LABEL", "u"}, {"LAYERS", ordered_json::array({
        {{"NODE", "r"}, {"TAKE", ordered_json::array({ "FILES/docs" })}}, {{"NODE", "f"}} })} };
    Fold::Library Lib;
    Lib.Nodes["r"] = { &Retail, "/r" };
    Lib.Nodes["f"] = { &Free, "/f" };
    Lib.Nodes["s"] = { &Placed, "/s" };
    Lib.Nodes["t"] = { &Taken, "/t" };
    Lib.Nodes["u"] = { &Twice, "/u" };
    auto Ops = [&](const std::string &Root) { return NodeLower::LowerPlan(Fold::Resolve(Lib, Root)); };
    auto Delta = [&](const std::string &Root) -> ordered_json {
        for (const auto &O : Ops(Root))
            if (O.value("TYPE", std::string()) == "VFSDeltaLayer") return O;
        return ordered_json();
    };
    CHECK((ManifestModel::LayerBaseSources(Delta("f")) == std::vector<std::string>{ "QmW", "QmM" }));
    CHECK((ManifestModel::LayerBaseSources(Delta("s")) == std::vector<std::string>{ "QmW", "QmM" }));
    CHECK_EQ(Delta("s").value("TARGET", std::string()), std::string("sub/wmc"));
    std::vector<std::string> BytesOnly, Mounted;
    for (const auto &O : Ops("t"))
        if (O.contains("PATH")) (O.value("BYTES_ONLY", false) ? BytesOnly : Mounted).push_back(std::filesystem::path(O.value("PATH", std::string())).filename().string());
    CHECK((BytesOnly == std::vector<std::string>{ "music.zip" }));     // none of it is taken, and the delta reads it
    CHECK(std::find(Mounted.begin(), Mounted.end(), "docs.zip") == Mounted.end());   // nothing takes or reads it: no op at all
    CHECK(std::find(Mounted.begin(), Mounted.end(), "wmc.zip") != Mounted.end());    // shown (its bin): mounted once, not again for bytes
    for (const auto &O : Ops("u")) CHECK(!O.value("BYTES_ONLY", false));
}

TEST(a_registry_value_taken_back_inside_a_kept_key_is_reapplied)
{
    // AoE2: the user keeps TC's key (music/sound volume) while UserPatch's options in it stay the package's (they come
    // from the pre-launch options). The kept value is a base default under the user's restored state; the value taken
    // back goes to the key's OVERRIDE RegEdit, re-applied after the restore. Teeth: judge the key, not the value
    // (both values land in one base RegEdit and the user's stored option wins over the picker).
    const ordered_json Game = { {"CID", "g"}, {"LABEL", "g"}, {"LAYERS", ordered_json::array({
        {{"REG", {{"HKCU\\Software\\K", {{"Music Volume", "dword:00000001"}, {"Numeric Age", "dword:00000000"}}},
                  {"HKCU\\Software\\K\\Sub", {{"kept", "1"}, {"back", "2"}}}}}},
        {{"KEEP", {{"REG/HKCU\\Software\\K", true}, {"REG/HKCU\\Software\\K#Numeric Age", false},
                   {"REG/HKCU\\Software\\K\\Sub#back", false}}}},
    })} };
    Fold::Library Lib;
    Lib.Nodes["g"] = { &Game, "/b" };
    const ordered_json Ops = NodeLower::LowerPlan(Fold::Resolve(Lib, "g"));
    const ordered_json *Base = nullptr, *Over = nullptr;
    for (const auto &O : Ops)
        if (O.value("TYPE", std::string()) == "RegEdit" && O.value("REGPATH", std::string()) == "HKCU\\Software\\K")
            (O.value("OVERRIDE", false) ? Over : Base) = &O;
    CHECK(Base && Over);
    CHECK(Base && (*Base)["KEYVALUES"] == ordered_json({{"Music Volume", "dword:00000001"}}));
    CHECK(Over && (*Over)["KEYVALUES"] == ordered_json({{"Numeric Age", "dword:00000000"}}));
    //the key holds its subkeys too: a subkey's value is the user's, one taken back in it is re-applied
    const ordered_json *SubBase = nullptr, *SubOver = nullptr;
    for (const auto &O : Ops)
        if (O.value("TYPE", std::string()) == "RegEdit" && O.value("REGPATH", std::string()) == "HKCU\\Software\\K\\Sub")
            (O.value("OVERRIDE", false) ? SubOver : SubBase) = &O;
    CHECK(SubBase && (*SubBase)["KEYVALUES"] == ordered_json({{"kept", "1"}}));
    CHECK(SubOver && (*SubOver)["KEYVALUES"] == ordered_json({{"back", "2"}}));
    int Persists = 0;
    for (const auto &O : Ops) if (O.value("TYPE", std::string()) == "DeclarePersist") ++Persists;
    CHECK_EQ(Persists, 1);                                              // the key; the value taken back persists nothing
}

// EVAL is honoured only as a boolean true; anything else (a string from a foreign or unvalidated node) is ignored,
// never thrown out of the resolve. Teeth: read it with .value("EVAL", false) (type_error on "true").
TEST(eval_only_a_boolean_true_evaluates)
{
    const nlohmann::ordered_json D = { {"a", {{"DEFAULT", "1+1"}, {"EVAL", true}}}, {"b", {{"DEFAULT", "1+1"}, {"EVAL", "true"}}},
                                       {"c", {{"DEFAULT", "1+1"}, {"EVAL", 1}}} };
    Fold::Vars V;
    bool Threw = false;
    try { V = Fold::ResolveVars(D, {}, {}); } catch (...) { Threw = true; }
    CHECK(!Threw);
    CHECK_EQ(V["a"], std::string("2"));
    CHECK_EQ(V["b"], std::string("1+1"));
    CHECK_EQ(V["c"], std::string("1+1"));
}

TEST(lower_plan_mounts_only_what_take_selects_where_it_lands)
{
    // lib's zip mounts at bin/; mid takes one file of it (renamed) and a directory, and lib's own a.dll (renamed),
    // placing lib at lib/; g takes the contents of lib/ to its game folder. Each layer mounts only what the takes
    // select, each piece where the takes put it: submounts "path in the layer:where it lands".
    const ordered_json Lib = { {"CID", "lib"}, {"LABEL", "lib"}, {"LAYERS", ordered_json::array({
        {{"ZIP", "lib.zip"}, {"TARGET", "FILES/bin"}},
        {{"FILE", "a.dll"}},
        {{"DIR", "x"}, {"TARGET", "FILES/other"}} })} };
    const ordered_json Mid = { {"CID", "mid"}, {"LABEL", "mid"}, {"LAYERS", ordered_json::array({
        {{"NODE", "lib"}, {"TAKE", ordered_json::array({ ordered_json::array({"FILES/bin/a.dll", "FILES/b.dll"}), "FILES/bin/save",
                                                         ordered_json::array({"FILES/a.dll", "FILES/c.dll"}) })}, {"TARGET", "FILES/lib"}} })} };
    const ordered_json G = { {"CID", "g"}, {"LABEL", "g"}, {"LAYERS", ordered_json::array({
        {{"NODE", "mid"}, {"TAKE", ordered_json::array({ "FILES/lib/" })}, {"TARGET", "FILES/%GameDir%"}} })} };
    Fold::Library L;
    L.Nodes["lib"] = { &Lib, "/b" };
    L.Nodes["mid"] = { &Mid, "/b" };
    L.Nodes["g"] = { &G, "/b" };
    const ordered_json Ops = NodeLower::LowerPlan(Fold::Resolve(L, "g"));
    CHECK_EQ(Ops.size(), (size_t)2);                                                 // the untaken dir mounts nothing
    const ordered_json &Zip = Ops[0];
    CHECK(Zip["TYPE"] == "VFSZipLayer" && Zip["PATH"] == "/b/lib.zip");
    CHECK(Zip["SUBMOUNTS"] == ordered_json::array({ "a.dll:%GameDir%/b.dll", "save:%GameDir%/save" }));
    const ordered_json &File = Ops[1];                                                // a FILE: itself, placed by its submount
    CHECK(File["TYPE"] == "VFSFileLayer" && File["PATH"] == "/b/a.dll");
    CHECK(File["SUBMOUNTS"] == ordered_json::array({ "a.dll:%GameDir%/c.dll" }));
    // Without a take nothing is submounted: the layer mounts whole at its placement.
    const ordered_json Whole = { {"CID", "w"}, {"LABEL", "w"}, {"LAYERS", ordered_json::array({
        {{"NODE", "lib"}, {"TARGET", "FILES/%GameDir%"}} })} };
    L.Nodes["w"] = { &Whole, "/b" };
    const ordered_json W = NodeLower::LowerPlan(Fold::Resolve(L, "w"));
    CHECK_EQ(W.size(), (size_t)3);
    CHECK(!W[0].contains("SUBMOUNTS") && W[0]["TARGET"] == "%GameDir%/bin");
}

TEST(a_file_seen_through_take_mounts_its_bumped_name)
{
    // Two versions of a library kept side by side in one package: both name "a.dll", so each lives at its bumped name
    // (ContentFile). A game taking that file renamed must mount the bytes of ITS version — the submount's source is
    // the file on disk, its address the name the node gives it. Teeth: the plain name as the source mounts nothing
    // (or the other version's file).
    namespace fs = std::filesystem;
    char Tmpl[] = "/tmp/vgbumpXXXXXX";
    const fs::path D = mkdtemp(Tmpl);
    const std::string C1 = "bafkreiaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa11111111";
    const std::string C2 = "bafkreiaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa22222222";
    const ordered_json V1 = { {"CID", "v1"}, {"LABEL", "v1"}, {"LAYERS", ordered_json::array({ {{"FILE", "a.dll"}, {"SOURCE", C1}} })} };
    const ordered_json V2 = { {"CID", "v2"}, {"LABEL", "v2"}, {"LAYERS", ordered_json::array({ {{"FILE", "a.dll"}, {"SOURCE", C2}} })} };
    std::ofstream(D / "v1.json") << V1.dump();
    std::ofstream(D / "v2.json") << V2.dump();
    const ordered_json G = { {"CID", "g"}, {"LABEL", "g"}, {"LAYERS", ordered_json::array({
        {{"NODE", "v2"}, {"TAKE", ordered_json::array({ ordered_json::array({"FILES/a.dll", "FILES/b.dll"}) })}, {"TARGET", "FILES/%GameDir%"}} })} };
    Fold::Library L;
    L.Nodes["v1"] = { &V1, D.string() };
    L.Nodes["v2"] = { &V2, D.string() };
    L.Nodes["g"] = { &G, D.string() };
    const ordered_json Ops = NodeLower::LowerPlan(Fold::Resolve(L, "g"));
    CHECK_EQ(Ops.size(), (size_t)1);
    CHECK(Ops.size() == 1 && Ops[0]["TYPE"] == "VFSFileLayer" && Ops[0]["PATH"] == (D / "a [22222222].dll").generic_string());
    CHECK(Ops.size() == 1 && Ops[0]["SUBMOUNTS"] == ordered_json::array({ "a [22222222].dll:%GameDir%/b.dll" }));
    CHECK(Ops.size() == 1 && Ops[0]["SOURCE"]["CID"] == C2);                          // it keeps its CID (a delta may name it)
    std::error_code Ec;
    fs::remove_all(D, Ec);
}

TEST(content_names_that_differ_only_in_case_are_one_name)
{
    // On Windows "dx.zip" and "DX.zip" are one file: two CIDs claiming them must be bumped apart on every platform,
    // or one version reads the other's bytes there. And the claims are re-read when a node file changes, not when
    // content lands beside the nodes (a download into a package must not re-parse its node files). Teeth: compare
    // names case-sensitively; key the cache on the folder's time alone.
    namespace fs = std::filesystem;
    char Tmpl[] = "/tmp/vgcaseXXXXXX";
    const fs::path D = mkdtemp(Tmpl);
    const std::string C1 = "bafkreiaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa11111111";
    const std::string C2 = "bafkreiaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa22222222";
    std::ofstream(D / "v1.json") << ordered_json({ {"LABEL", "v1"}, {"LAYERS", ordered_json::array({ {{"ZIP", "dx.zip"}, {"SOURCE", C1}} })} }).dump();
    std::ofstream(D / "v2.json") << ordered_json({ {"LABEL", "v2"}, {"LAYERS", ordered_json::array({ {{"ZIP", "DX.zip"}, {"SOURCE", C2}} })} }).dump();
    CHECK_EQ(ContentFile::Path(D, "dx.zip", C1), D / "dx [11111111].zip");
    CHECK_EQ(ContentFile::Path(D, "DX.zip", C2), D / "DX [22222222].zip");
    const auto First = ContentFile::Claims(D);
    std::ofstream(D / "dx [11111111].zip") << "bytes";                          // content lands: the folder's time moves
    fs::last_write_time(D, fs::last_write_time(D) + std::chrono::seconds(5));
    CHECK(ContentFile::Claims(D) == First);                                    // …the claims are the same, not re-read
    std::ofstream(D / "v3.json") << ordered_json({ {"LABEL", "v3"}, {"LAYERS", ordered_json::array({ {{"ZIP", "b.zip"}, {"SOURCE", C1}} })} }).dump();
    fs::last_write_time(D, fs::last_write_time(D) + std::chrono::seconds(10));
    CHECK(ContentFile::Claims(D) != First && ContentFile::Claims(D)->count("b.zip") == 1);   // a node file: re-read
    std::error_code Ec;
    fs::remove_all(D, Ec);
}

TEST(guest_paths_map_through_a_runners_drives)
{
    // A guest path (an anchor already resolved: C:\\802\\g.exe, separators normalized) lands where its drive lives.
    const ordered_json Drives = { {"C:", "%PrefixRoot%/drive_c"}, {"D:", "%PrefixRoot%/media"} };
    CHECK_EQ(Fold::ToLayout("C:/802/g.exe", Drives), std::string("%PrefixRoot%/drive_c/802/g.exe"));
    CHECK_EQ(Fold::ToLayout("c:/x", Drives), std::string("%PrefixRoot%/drive_c/x"));            // drives case-insensitive
    CHECK_EQ(Fold::ToLayout("D:/track.ogg", Drives), std::string("%PrefixRoot%/media/track.ogg"));
    CHECK_EQ(Fold::ToLayout("client/x.jar", Drives), std::string("client/x.jar"));             // not a guest path
    CHECK_EQ(Fold::ToLayout("C:x", Drives), std::string("C:x"));                               // not under the drive
}

TEST(captured_guest_paths_are_respelled_by_their_most_specific_anchor)
{
    const std::map<std::string, std::string> A = { {"%GameDir%", "C:\\802"}, {"%ProgramFiles%", "C:\\Program Files"},
                                                   {"%ProgramFiles32%", "C:\\Program Files (x86)"}, {"%Windows%", "C:\\windows"},
                                                   {"%SysDir32%", "C:\\windows\\syswow64"}, {"%Media%", "E:\\"} };
    CHECK_EQ(Fold::ToAnchors("C:\\Program Files (x86)\\LAV\\x.ax", A), std::string("%ProgramFiles32%\\LAV\\x.ax"));  // longest wins
    CHECK_EQ(Fold::ToAnchors("c:/WINDOWS/SysWOW64/a.dll", A), std::string("%SysDir32%/a.dll"));          // case, separators
    CHECK_EQ(Fold::ToAnchors("C:\\windows\\win.ini", A), std::string("%Windows%\\win.ini"));
    CHECK_EQ(Fold::ToAnchors("C:\\802", A), std::string("%GameDir%"));                                  // the whole value
    CHECK_EQ(Fold::ToAnchors("C:\\8020\\x", A), std::string("C:\\8020\\x"));                        // not a prefix at a boundary
    CHECK_EQ(Fold::ToAnchors("\"C:\\802\\u.exe\" /S", A), std::string("\"%GameDir%\\u.exe\" /S"));   // inside a command line
    CHECK_EQ(Fold::ToAnchors("RunDll32 C:\\windows\\syswow64\\x.dll,Go", A), std::string("RunDll32 %SysDir32%\\x.dll,Go"));
    CHECK_EQ(Fold::ToAnchors("E:\\", A), std::string("%Media%"));                                       // a drive-root anchor
    CHECK_EQ(Fold::ToAnchors("D:\\x", A), std::string("D:\\x"));                                        // under no anchor: as written
    CHECK_EQ(Fold::ToAnchors("dword:0000C:\\802", A), std::string("dword:0000C:\\802"));               // not at a path start
}

// ---- the validator ----------------------------------------------------------------------------------------------

// What a part goes INTO is checked (the hard link): an end (a VARIANT) or another part, never a runner and never a plain
// content node; a layer naming nothing here is warned about (a part for a version you lack); a condition naming a
// runner is refused, one naming an absent node warned (it reads false). Teeth: accept any INTO target; skip the runner
// check; drop the warning for an INTO with no member here.
TEST(validate_checks_what_a_part_goes_into)
{
    const std::string Rn = "bafkreirunnerrunnerrunnerrunnerrunnerrunnerrunnerrunnerrunn", Gone = "bafkreigonegonegonegonegonegonegonegonegonegonegonegonegone";
    NodeIndex Idx;
    Add(Idx, {{"CID", "end"}, {"LABEL", "end"}, {"VARIANT", "1.0"}, {"LAYERS", ordered_json::array({
        {{"EXEC", ordered_json::object({ {"End v1.0", {{"HOST", "win32"}, {"EXE", "g.exe"}}} })}} })}});
    Add(Idx, {{"CID", Rn}, {"LABEL", "runner"}, {"LAYERS", ordered_json::array({
        {{"EXEC", ordered_json::object({ {"run", {{"HOST", "linux64"}, {"GUEST", ordered_json::array({"win32"})}, {"EXE", "r"}}} })}} })}});
    Add(Idx, {{"CID", "plain"}, {"LABEL", "plain"}, {"LAYERS", ordered_json::array({ {{"ZIP", "p.zip"}} })}});
    Add(Idx, {{"CID", "ok"}, {"LABEL", "ok"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"end"})}}, {{"ZIP", "m.zip"}} })}});
    Add(Idx, {{"CID", "onpart"}, {"LABEL", "onpart"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"ok"})}}, {{"INTO", ordered_json::array({"end"})}} })}});
    Add(Idx, {{"CID", "partofpart"}, {"LABEL", "partofpart"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"ok"})}} })}});
    Add(Idx, {{"CID", "torunner"}, {"LABEL", "torunner"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({Rn})}} })}});
    Add(Idx, {{"CID", "toplain"}, {"LABEL", "toplain"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"plain"})}} })}});
    Add(Idx, {{"CID", "nowhere"}, {"LABEL", "nowhere"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"absent"})}} })}});
    Add(Idx, {{"CID", "cond"}, {"LABEL", "cond"}, {"LAYERS", ordered_json::array({
        {{"INTO", ordered_json::array({"end"})}, {"WHEN", Rn + " == false && " + Gone + " == false"}} })}});
    ManifestModel::DeriveFacts(Idx);
    std::vector<std::string> W;
    const auto E = Errors(Idx, &W);
    CHECK(!AnyContains(E, "node 'ok'") && !AnyContains(E, "node 'onpart'"));
    CHECK(AnyContains(E, "node 'torunner'") && AnyContains(E, "INTO names runner"));
    CHECK(AnyContains(E, "node 'toplain'") && AnyContains(E, "neither an end"));
    CHECK(AnyContains(W, "node 'nowhere'") && AnyContains(W, "names no node in this library"));
    CHECK(AnyContains(E, "a condition names runner"));
    CHECK(AnyContains(W, "a condition names node '" + Gone + "'"));
    {   // a node CID in a declaration's or an edit op's condition: read after the fold, refused
        NodeIndex I2;
        Add(I2, {{"CID", "late"}, {"LABEL", "late"}, {"LAYERS", ordered_json::array({
            {{"VARS", {{"v", {{"DEFAULT", "1"}, {"WHEN", Gone + " == true"}}}}}},
            {{"EDIT", ordered_json::array({ {{"MODE", "Overwrite"}, {"VALUE", "x"}, {"WHEN", Gone + " == false"}} })}, {"TARGET", "FILES/C:/g/a.ini"}} })}});
        ManifestModel::DeriveFacts(I2);
        const auto E2 = Errors(I2);
        int N = 0;
        for (const auto &X : E2) if (X.find("a node's presence is read only in a layer's WHEN") != std::string::npos) ++N;
        CHECK_EQ(N, 2);
    }
    //and the facts: a part's INTO members are its hard links, every layer of them
    CHECK(Idx.Find("onpart")->IsGraft);
    CHECK((Idx.Find("onpart")->Into == std::vector<std::string>{"ok", "end"}));
    CHECK((ManifestModel::GraftBases(Idx, "onpart") == std::vector<std::string>{"end"}));
    CHECK((ManifestModel::GraftBases(Idx, "partofpart") == std::vector<std::string>{"end"}));   // through the part, to the end
}

TEST(validate_names_missing_refs_and_cycles)
{
    NodeIndex Idx;
    AddChain(Idx, "a", { NF::Content("zip", "a.zip") }, { "nowhere" });
    Add(Idx, { {"CID", "p"}, {"LABEL", "p"}, {"LAYERS", ordered_json::array({ {{"NODE", "q"}} })} });
    Add(Idx, { {"CID", "q"}, {"LABEL", "q"}, {"LAYERS", ordered_json::array({ {{"NODE", "p"}} })} });
    ManifestModel::DeriveFacts(Idx);
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "contains missing node 'nowhere'"));
    CHECK(AnyContains(E, "form a cycle"));
}

// Registry persistence is per key: a KEEP of the whole registry or of a bare hive root is refused (it would save a hive
// wholesale, and its restore would shadow every later base edit in it), while a named key is fine.
TEST(validate_refuses_keeping_the_whole_registry)
{
    NodeIndex Idx;
    Add(Idx, { {"CID", "whole"}, {"LABEL", "whole"}, {"LAYERS", ordered_json::array({ {{"KEEP", {{"REG", true}}}} })} });
    Add(Idx, { {"CID", "root"}, {"LABEL", "root"}, {"LAYERS", ordered_json::array({ {{"KEEP", {{"REG/HKCU", true}}}} })} });
    Add(Idx, { {"CID", "key"}, {"LABEL", "key"}, {"LAYERS", ordered_json::array({ {{"KEEP", {{"REG/HKCU\\Software\\Game", true}}}} })} });
    ManifestModel::DeriveFacts(Idx);
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "node 'whole': a KEEP of a whole registry hive"));
    CHECK(AnyContains(E, "node 'root': a KEEP of a whole registry hive"));
    CHECK(!AnyContains(E, "node 'key': a KEEP of a whole registry hive"));
}

// A KEEP's durable folder is its NAME, else its address's last segment — a reserved one (the instance's own state) is
// flagged either way, since the launch would refuse it and that folder's saves would silently stop persisting.
TEST(validate_flags_a_reserved_keep_name_given_or_defaulted)
{
    NodeIndex Idx;
    Add(Idx, { {"CID", "named"}, {"LABEL", "named"}, {"LAYERS", ordered_json::array({ {{"KEEP", {{"FILES/%GameDir%/save/", {{"NAME", "RegKeys"}}}}}} })} });
    Add(Idx, { {"CID", "leaf"}, {"LABEL", "leaf"}, {"LAYERS", ordered_json::array({ {{"KEEP", {{"FILES/%GameDir%/Registry/", true}}}} })} });
    Add(Idx, { {"CID", "fine"}, {"LABEL", "fine"}, {"LAYERS", ordered_json::array({ {{"KEEP", {{"FILES/%GameDir%/Saves/", true}}}} })} });
    ManifestModel::DeriveFacts(Idx);
    std::vector<std::string> W;
    Errors(Idx, &W);
    CHECK(AnyContains(W, "node 'named': KEEP NAME 'RegKeys' is RESERVED"));
    CHECK(AnyContains(W, "node 'leaf': KEEP NAME 'Registry' is RESERVED"));
    CHECK(!AnyContains(W, "node 'fine': KEEP NAME"));
}

// Two kept folders with the same last segment (a game's and its expansion's "Saved Games/") would be stored as one
// folder: the launch keeps only the first, so it is an error naming the one it drops first; a NAME on one of them settles it, and the
// same name differing only in case still collides (instances travel to case-insensitive disks). Teeth: never flag;
// flag the NAME'd pair; compare with case.
TEST(validate_refuses_two_keeps_stored_under_one_name)
{
    NodeIndex Idx;
    Add(Idx, { {"CID", "clash"}, {"LABEL", "clash"}, {"LAYERS", ordered_json::array({ {{"KEEP", {
        {"FILES/%GameDir%/Base/Saved Games/", true}, {"FILES/%GameDir%/Expansion/saved games/", true}}}} })} });
    Add(Idx, { {"CID", "named"}, {"LABEL", "named"}, {"LAYERS", ordered_json::array({ {{"KEEP", {
        {"FILES/%GameDir%/Base/Saved Games/", true}, {"FILES/%GameDir%/Expansion/Saved Games/", {{"NAME", "Expansion Saved Games"}}}}}} })} });
    ManifestModel::DeriveFacts(Idx);
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "node 'clash': KEEP"));
    CHECK(AnyContains(E, "KEEP '%GameDir%/Expansion/saved games/' is stored as 'saved games' like '%GameDir%/Base/Saved Games/'"));
    CHECK(!AnyContains(E, "node 'named': KEEP"));
}

// The launch keeps the FOLDED KEEP: a base game's "Save/" and its mod version's "Revision/Save/" (in different nodes) are
// stored under one name, and the version's launch keeps only the base's - an error on the version, naming the one it
// drops; a NAME on the version's own address settles it. Teeth: check nodes one at a time; check the version anyway.
TEST(validate_refuses_two_keeps_stored_under_one_name_across_nodes)
{
    NodeIndex Idx;
    AddChain(Idx, "base", { NF::Merge({ NF::Content("zip", "g.zip", "%GameDir%"), NF::Tile("7", "Game"),
                                        NF::Layers({ {{"KEEP", {{"FILES/%GameDir%/Save/", true}}}} }) }) });
    AddChain(Idx, "mod", { NF::Merge({ NF::Exec("win32", "%GameDir%/g.exe"), NF::Variant("Revision"),
                                       NF::Layers({ {{"KEEP", {{"FILES/%GameDir%/Revision/Save/", true}}}} }) }) }, { "base" });
    AddChain(Idx, "named", { NF::Merge({ NF::Exec("win32", "%GameDir%/g.exe"), NF::Variant("Named"),
                                         NF::Layers({ {{"KEEP", {{"FILES/%GameDir%/Revision/Save/", {{"NAME", "Revision Save"}}}}}} }) }) }, { "base" });
    ManifestModel::DeriveFacts(Idx);
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "KEEP '%GameDir%/Revision/Save/' is stored as 'Save' like '%GameDir%/Save/'"));
    CHECK(!AnyContains(E, "Revision Save"));
    int Hits = 0;
    for (const auto &M : E) if (M.find("is stored as") != std::string::npos) ++Hits;
    CHECK(Hits == 1);                                           // the mod version only, not the named one
}

// A platform is served when a CHAIN of runners reaches this machine: a Windows-only engine for its own platform runs
// under proton on Linux (and directly on Windows). A platform no chain reaches is still named.
TEST(validate_counts_a_runner_chain_as_serving_a_platform)
{
    NodeIndex Idx;
    AddChain(Idx, "proton", { NF::Runner("linux64", {"win64"}, "%RunnerMount%/proton") });
    AddChain(Idx, "engine", { NF::Runner("win64", {"enginegame"}, "%RunnerMount%/engine.exe") });
    auto Game = [&](const char *Id, const char *Host) {
        Add(Idx, { {"CID", Id}, {"LABEL", Id}, {"VARIANT", "1"}, {"LAYERS", ordered_json::array({
            {{"EXEC", ordered_json::object({ {"Play", {{"HOST", Host}, {"EXE", "%GameDir%/x"}, {"TILE", {{"UID", Id}}}}} })}} })} });
    };
    Game("chained", "enginegame");
    Game("stranded", "nowhere");
    // "custom" is served only by an engine in the game's own package.
    AddChain(Idx, "theirs", { NF::Runner("linux64", {"custom"}, "%RunnerMount%/gemrb") }, {}, ordered_json::object(), "/other");
    Game("custom_elsewhere", "custom");
    // ...and a package's own engine counts, even a Windows one (it runs under proton).
    AddChain(Idx, "own_engine", { NF::Runner("win64", {"custom"}, "%RunnerMount%/engine.exe") }, {}, ordered_json::object(), "/mine");
    Add(Idx, { {"CID", "custom_own"}, {"LABEL", "custom_own"}, {"VARIANT", "1"}, {"LAYERS", ordered_json::array({
        {{"EXEC", ordered_json::object({ {"Play", {{"HOST", "custom"}, {"EXE", "%GameDir%/x"}, {"TILE", {{"UID", "custom_own"}}}}} })}} })} }, "/mine");
    ManifestModel::DeriveFacts(Idx);
    std::vector<std::string> W;
    Errors(Idx, &W);
    CHECK(!AnyContains(W, "no runner serves platform 'enginegame'"));
    CHECK(AnyContains(W, "no runner serves platform 'nowhere'"));
    CHECK(AnyContains(W, "node 'custom_elsewhere': no runner serves platform 'custom'"));
    CHECK(!AnyContains(W, "node 'custom_own'"));
}

TEST(validate_requires_a_variant_to_present_a_tile_it_recommends)
{
    NodeIndex Idx;
    AddChain(Idx, "untiled", { NF::Merge({ NF::Exec("win32", "g.exe"), NF::Variant("x") }) });
    AddChain(Idx, "norun", { NF::Merge({ NF::Tile("5"), NF::Variant("z") }) });
    ManifestModel::DeriveFacts(Idx);
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "'untiled': VARIANT 'x' presents no tile"));
    CHECK(AnyContains(E, "'norun': VARIANT 'z' has no effective entry"));
}

// An entry left with the starter Exe (the game's folder, "%GameDir%/") runs nothing: an error, its own message.
// Teeth: accept any Exe; check only Exes without a %variable%.
TEST(validate_refuses_an_entry_that_runs_a_folder)
{
    NodeIndex Idx;
    AddChain(Idx, "starter", { NF::Merge({ NF::Exec("win32", "%GameDir%/"), NF::Tile("5"), NF::Variant("s") }) });
    AddChain(Idx, "real", { NF::Merge({ NF::Exec("win32", "%GameDir%/g.exe"), NF::Tile("6"), NF::Variant("r") }) });
    ManifestModel::DeriveFacts(Idx);
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "'starter': entry 'Play' runs a folder (EXE '%GameDir%/')"));
    CHECK(!AnyContains(E, "'real': entry"));
}

// A row is checked with its add-ons, never with another row's graft version as one: the version applies first, as the
// row it is. Here the add-on edits a file the version's DIR provides — fine on the version's own row (the add-on comes
// after it), and the version is no add-on of the base. Teeth: offer graft versions as add-ons (the add-on sorts before
// the version and its edit reads as covered).
TEST(validate_never_checks_a_graft_version_as_an_add_on)
{
    NodeIndex Idx;
    const ordered_json Edit = NF::Layers({ { {"EDIT", ordered_json::array({ {{"MODE", "Overwrite"}, {"VALUE", "x"}} })}, {"TARGET", "FILES/%GameDir%/a.cfg"} } });
    const ordered_json OnBase = NF::Layers({ { {"INTO", ordered_json::array({"b"})} } });
    AddChain(Idx, "b", { NF::Merge({ NF::Content("dir", "base", "%GameDir%"), NF::Exec("win32", "g.exe"), NF::Tile("1"), NF::Variant("v1") }) });
    AddChain(Idx, "ver", { NF::Merge({ OnBase, NF::Content("dir", "d", "%GameDir%"), NF::Variant("v2") }) });
    AddChain(Idx, "addon", { NF::Merge({ OnBase, Edit }) });
    ManifestModel::DeriveFacts(Idx);
    const auto E = Errors(Idx);
    CHECK(!AnyContains(E, "lies beneath"));
}

TEST(validate_refuses_an_edit_beneath_what_replaces_its_file)
{
    // A DIR provides everything under its target: an EDIT beneath it has no effect. Above it, it is fine.
    NodeIndex Covered, Fine;
    const ordered_json Edit = NF::Layers({ { {"EDIT", ordered_json::array({ {{"MODE", "Overwrite"}, {"VALUE", "x"}} })}, {"TARGET", "FILES/%GameDir%/a.cfg"} } });
    AddChain(Covered, "v", { NF::Merge({ Edit, NF::Content("dir", "d", "%GameDir%"), NF::Exec("win32", "g.exe"), NF::Tile("1"), NF::Variant("v") }) });
    AddChain(Fine, "v", { NF::Merge({ NF::Content("dir", "d", "%GameDir%"), Edit, NF::Exec("win32", "g.exe"), NF::Tile("1"), NF::Variant("v") }) });
    ManifestModel::DeriveFacts(Covered);
    ManifestModel::DeriveFacts(Fine);
    CHECK(AnyContains(Errors(Covered), "lies beneath"));
    CHECK(!AnyContains(Errors(Fine), "lies beneath"));
    //a removal (Delete ops only: a file a version no longer has) beneath what brings the path back is layering, not a
    //covered edit; a removal mixed with an overwrite still is one. Teeth: treat every EDIT alike.
    NodeIndex Removed, Mixed;
    const ordered_json Del = NF::Layers({ { {"EDIT", ordered_json::array({ {{"MODE", "Delete"}} })}, {"TARGET", "FILES/%GameDir%/a.cfg"} } });
    const ordered_json Both = NF::Layers({ { {"EDIT", ordered_json::array({ {{"MODE", "Delete"}}, {{"MODE", "Overwrite"}, {"VALUE", "x"}} })}, {"TARGET", "FILES/%GameDir%/a.cfg"} } });
    AddChain(Removed, "v", { NF::Merge({ Del, NF::Content("dir", "d", "%GameDir%"), NF::Exec("win32", "g.exe"), NF::Tile("1"), NF::Variant("v") }) });
    AddChain(Mixed, "v", { NF::Merge({ Both, NF::Content("dir", "d", "%GameDir%"), NF::Exec("win32", "g.exe"), NF::Tile("1"), NF::Variant("v") }) });
    ManifestModel::DeriveFacts(Removed);
    ManifestModel::DeriveFacts(Mixed);
    CHECK(!AnyContains(Errors(Removed), "lies beneath"));
    CHECK(AnyContains(Errors(Mixed), "lies beneath"));
}

// A delta names its bases by CID: each must be a file this launch holds — anywhere in it (a file's bytes do not depend
// on where it is placed), but in it: not absent, not gated off. Teeth: accept a base nothing carries; refuse one above.
TEST(validate_refuses_a_delta_whose_base_is_not_in_its_launch)
{
    auto Errs = [](std::vector<ordered_json> L) {
        NodeIndex Idx;
        L.insert(L.end(), { NF::Exec("win32", "g.exe"), NF::Tile("1"), NF::Variant("v") });
        AddChain(Idx, "v", { NF::Merge(L) });
        ManifestModel::DeriveFacts(Idx);
        return Errors(Idx);
    };
    const auto Base = NF::ContentCid("zip", "b.zip", "QmB", "%GameDir%");
    auto Gated = Base;
    Gated["LAYERS"][0]["WHEN"] = "%nope%==1";
    const auto D = NF::DeltaOver("d.vgdelta", { "QmB" }, "%GameDir%");
    const std::string Msg = "it names QmB, which no zip, delta or file here carries";
    CHECK(AnyContains(Errs({ D }), Msg));
    CHECK(AnyContains(Errs({ Gated, D }), Msg));                       // gated off: not in this launch
    CHECK(!AnyContains(Errs({ Base, D }), Msg));
    CHECK(!AnyContains(Errs({ D, Base }), Msg));                       // above it: its bytes are the same
    CHECK(!AnyContains(Errs({ Base, NF::Content("zip", "p.zip", "%GameDir%"), D }), Msg));   // a patch between is no base
}

// A registry key kept for one bitness while its REG layer writes the other only keeps a view the game never reads.
TEST(validate_warns_when_a_kept_key_is_kept_in_a_view_nothing_writes)
{
    auto Game = [](const char *Hive, const char *Keep, const char *KeepArch) {
        ordered_json L = NF::Merge({ NF::Exec("win32", "g.exe"), NF::Tile("1", "G"), NF::Variant("v") });
        L["LAYERS"].push_back({ {"REG", {{std::string(Hive) + "\\Software\\Acme", {{"V", "1"}}}}}, {"ARCH", ordered_json::array({"32"})} });
        L["LAYERS"].push_back({ {"KEEP", {{Keep, {{"ARCH", ordered_json::array({KeepArch})}}}}} });
        return L;
    };
    auto Warned = [&](const ordered_json &G) {
        NodeIndex Idx;
        AddChain(Idx, "v", { G });
        ManifestModel::DeriveFacts(Idx);
        std::vector<std::string> W;
        CHECK(Errors(Idx, &W).empty());
        return AnyContains(W, "the view kept is one the game never reads");
    };
    CHECK(Warned(Game("HKLM", "REG/HKLM\\Software\\Acme", "64")));
    CHECK(Warned(Game("HKLM", "REG/HKEY_LOCAL_MACHINE\\software\\acme", "64")));   // however the KEEP spells it
    CHECK(!Warned(Game("HKLM", "REG/HKLM\\Software\\Acme", "32")));
    CHECK(!Warned(Game("HKCU", "REG/HKCU\\Software\\Acme", "64")));                 // HKCU: one key for both
}

// A delta over several bases needs each one beneath it, an archive (a folder is not one), and nothing at its own target.
// A delta built over a single file (a disc image, the extracted files rebuilt from it): the file's bytes are its base,
// and it is in the launch like any base — anywhere in it, not gated off. A file no TAKE shows that a delta names is
// mounted for its bytes only; a file's mount spec names its CID (and bytes-only). Teeth: a file carries no CID for the
// plan (the delta cannot rebuild); the bytes-only file left out; the spec writer naming no file's CID.
TEST(a_delta_may_be_built_over_a_single_file)
{
    auto Errs = [](std::vector<ordered_json> L) {
        NodeIndex Idx;
        L.insert(L.end(), { NF::Exec("win32", "g.exe"), NF::Tile("1"), NF::Variant("v") });
        AddChain(Idx, "v", { NF::Merge(L) });
        ManifestModel::DeriveFacts(Idx);
        return Errors(Idx);
    };
    const auto Iso = NF::ContentCid("file", "game.iso", "QmIso", "%GameDir%");
    auto Gated = Iso;
    Gated["LAYERS"][0]["WHEN"] = "%nope%==1";
    const auto D = NF::DeltaOver("files.vgdelta", { "QmIso" }, "%GameDir%");
    const std::string Msg = "it names QmIso";
    CHECK(!AnyContains(Errs({ Iso, D }), Msg));
    CHECK(AnyContains(Errs({ Gated, D }), Msg));
    //Lowered: a file a delta names but nothing shows is there for its bytes only, with its CID.
    const ordered_json Disc = { {"CID", "disc"}, {"LABEL", "disc"}, {"LAYERS", ordered_json::array({ {{"FILE", "game.iso"}, {"SOURCE", "QmIso"}} })} };
    const ordered_json V = { {"CID", "v"}, {"LABEL", "v"}, {"LAYERS", ordered_json::array({
        {{"NODE", "disc"}, {"TAKE", ordered_json::array({ "FILES/nothing" })}},
        {{"DELTA", "files.vgdelta"}, {"SOURCE", "QmFiles"}, {"BASE_SOURCES", ordered_json::array({ "QmIso" })}, {"TARGET", "FILES/%GameDir%"}} })} };
    Fold::Library L;
    L.Nodes["disc"] = { &Disc, "/b" };
    L.Nodes["v"] = { &V, "/b" };
    const ordered_json Ops = NodeLower::LowerPlan(Fold::Resolve(L, "v"));
    bool BytesOnlyIso = false;
    for (const auto &Op : Ops)
        if (Op["TYPE"] == "VFSFileLayer" && Op["PATH"] == "/b/game.iso" && Op.value("BYTES_ONLY", false) && Op["SOURCE"]["CID"] == "QmIso")
        {
            BytesOnlyIso = true;
            const ordered_json Spec = ManifestModel::MakeVfsSpecLayer(Op, "/b/game.iso", "");
            CHECK(Spec["type"] == "file" && Spec["cid"] == "QmIso" && Spec.value("bytesOnly", false));
        }
    CHECK(BytesOnlyIso);
}

TEST(validate_reads_a_deltas_bases)
{
    const auto Delta = NF::DeltaOver("d.vgdelta", { "QmA", "QmB" }, "%GameDir%/out");
    NodeIndex Good, Short;
    AddChain(Good, "v", { NF::Merge({ NF::ContentCid("zip", "a.zip", "QmA", "%GameDir%/a"), NF::ContentCid("zip", "b.zip", "QmB", "%GameDir%/b"),
                                      Delta, NF::Exec("win32", "g.exe"), NF::Tile("1"), NF::Variant("v") }) });
    AddChain(Short, "v", { NF::Merge({ NF::ContentCid("zip", "a.zip", "QmA", "%GameDir%/a"), NF::Content("dir", "bdir", "%GameDir%/b"),
                                       Delta, NF::Exec("win32", "g.exe"), NF::Tile("1"), NF::Variant("v") }) });
    ManifestModel::DeriveFacts(Good);
    ManifestModel::DeriveFacts(Short);
    CHECK(!AnyContains(Errors(Good), "beneath it"));
    CHECK(AnyContains(Errors(Short), "it names QmB, which no zip, delta or file here carries"));   // a folder is not an archive
    CHECK(!AnyContains(Errors(Short), "QmA"));
}

// A delta rebuilds from the bytes of the bases it names, which must be the bytes it was built over (its header's base
// size): a base named wrongly — or in the wrong order of sizes — fails to mount, which nothing reported until launch.
// Where the bases lie no longer matters: a patch between a base and its delta is no part of it. Teeth: each case flips
// with one name or one size changed.
TEST(validate_checks_a_delta_against_the_bases_it_names)
{
    namespace fs = std::filesystem;
    char Tmpl[] = "/tmp/vgdbaseXXXXXX";
    const fs::path D = mkdtemp(Tmpl);
    auto Bytes = [&](const std::string &Name, size_t N) { std::ofstream(D / Name, std::ios::binary) << std::string(N, 'z'); };
    auto Header = [&](const std::string &Name, uint64_t Target, uint64_t Base) {
        std::string H = "VGD1";
        auto Put = [&](uint64_t V, int W) { for (int B = 0; B < W; ++B) H.push_back(char((V >> (8 * B)) & 0xff)); };
        Put(1, 4); Put(262144, 4); Put(Target, 8); Put(Base, 8);
        std::ofstream(D / Name, std::ios::binary) << H;
    };
    Bytes("base.zip", 100); Bytes("patch.zip", 50); Bytes("a.zip", 30); Bytes("b.zip", 70);
    Header("over_base.vgdelta", 200, 100);    // built over base.zip
    Header("over_both.vgdelta", 300, 100);    // built over a.zip + b.zip
    Header("over_d1.vgdelta", 250, 200);      // built over what over_base rebuilds
    Header("over_d1_wrong.vgdelta", 250, 201);
    Header("over_a.vgdelta", 120, 30);        // a language depot's delta over a.zip
    auto Errors = [&](std::vector<ordered_json> Layers) {
        Layers.insert(Layers.end(), { NF::Exec("win32", "g.exe"), NF::Tile("1"), NF::Variant("v") });
        NodeIndex Idx;
        AddChain(Idx, "v", { NF::Merge(Layers) }, {}, ordered_json::object(), D.string());
        ManifestModel::DeriveFacts(Idx);
        return ::Errors(Idx);
    };
    const auto Zip = [](const char *N, const char *Cid, const char *T = "%GameDir%") { return NF::ContentCid("zip", N, Cid, T); };
    const auto Over = [](const char *N, std::vector<std::string> Bases, const char *Cid = "") {
        return NF::DeltaOver(N, std::move(Bases), "%GameDir%", Cid);
    };
    const std::string Msg = "the bases it names are";
    CHECK(!AnyContains(Errors({ Zip("base.zip", "QmBase"), Over("over_base.vgdelta", { "QmBase" }) }), Msg));
    CHECK(AnyContains(Errors({ Zip("base.zip", "QmBase"), Zip("patch.zip", "QmPatch"), Over("over_base.vgdelta", { "QmPatch" }) }),
                      "'over_base.vgdelta' was built over 100 bytes, but the bases it names are 'patch.zip' (50 bytes)"));
    CHECK(!AnyContains(Errors({ Zip("base.zip", "QmBase"), Zip("patch.zip", "QmPatch"), Over("over_base.vgdelta", { "QmBase" }) }), Msg));
    //Several bases: their sizes add up, in the order named.
    CHECK(!AnyContains(Errors({ Zip("a.zip", "QmA", "%GameDir%/a"), Zip("b.zip", "QmB", "%GameDir%/b"), Over("over_both.vgdelta", { "QmA", "QmB" }) }), Msg));
    CHECK(AnyContains(Errors({ Zip("a.zip", "QmA", "%GameDir%/a"), Zip("patch.zip", "QmP", "%GameDir%/b"), Over("over_both.vgdelta", { "QmA", "QmP" }) }),
                      "are 'a.zip' + 'patch.zip' (80 bytes)"));
    //A chain: a delta over a delta is built over what the lower one rebuilds (its header's target size).
    CHECK(!AnyContains(Errors({ Zip("base.zip", "QmBase"), Over("over_base.vgdelta", { "QmBase" }, "QmD1"), Over("over_d1.vgdelta", { "QmD1" }) }), Msg));
    CHECK(AnyContains(Errors({ Zip("base.zip", "QmBase"), Over("over_base.vgdelta", { "QmBase" }, "QmD1"), Over("over_d1_wrong.vgdelta", { "QmD1" }) }),
                      "built over 201 bytes"));
    //Two depots' chains interleaved at one target: each delta reads what it names.
    CHECK(!AnyContains(Errors({ Zip("a.zip", "QmA"), Zip("base.zip", "QmBase"), Over("over_a.vgdelta", { "QmA" }), Over("over_base.vgdelta", { "QmBase" }) }), Msg));
    //Not here to read: nothing to compare, nothing said (fetching is hydration's job).
    CHECK(!AnyContains(Errors({ Zip("base.zip", "QmBase"), Zip("absent.zip", "QmAbs"), Over("over_base.vgdelta", { "QmAbs" }) }), Msg));
    //A single file (a disc image) is a base by its size too: the right one passes, another one is said.
    Bytes("game.iso", 100); Bytes("other.iso", 50);
    const auto Iso = [](const char *N, const char *Cid) { return NF::ContentCid("file", N, Cid, "%GameDir%"); };
    CHECK(!AnyContains(Errors({ Iso("game.iso", "QmIso"), Over("over_base.vgdelta", { "QmIso" }) }), Msg));
    CHECK(AnyContains(Errors({ Iso("other.iso", "QmOther"), Over("over_base.vgdelta", { "QmOther" }) }),
                      "'over_base.vgdelta' was built over 100 bytes, but the bases it names are 'other.iso' (50 bytes)"));
    fs::remove_all(D);
}

TEST(validate_a_layer_when_may_only_read_ungated_variables)
{
    NodeIndex Idx;
    Add(Idx, { {"CID", "n"}, {"LABEL", "n"}, {"LAYERS", ordered_json::array({
        {{"VARS", {{"mode", {{"DEFAULT", "a"}}}}}, {"WHEN", "%other%==1"}},           // mode: declared only gated
        {{"VARS", {{"other", {{"DEFAULT", "1"}}}}}},
        {{"ZIP", "x.zip"}, {"WHEN", "%mode%==a"}},                                    // reads it → phase-1 violation
        {{"ZIP", "y.zip"}, {"WHEN", "%other%==1"}},                                   // fine
    })} });
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "reads %mode%"));
    CHECK(!AnyContains(E, "reads %other%"));
}

TEST(validate_names_undefined_variables_and_malformed_whens)
{
    NodeIndex Idx;
    Add(Idx, { {"CID", "n"}, {"LABEL", "n"}, {"LAYERS", ordered_json::array({
        {{"ZIP", "%typo_var%.zip"}},
        {{"ZIP", "%HostAppData%/%HostSysDir32%.zip"}},   // the host's own folders: built-in, though only Windows sets them
        {{"DIR", "d"}, {"WHEN", "%a% === 1"}},
        {{"EDIT", ordered_json::array({ {{"MODE", "Poke"}, {"OFFSET", "0x1"}, {"VALUE", "01"}, {"COMMENT", "keeps '%prose%'"}} })},
         {"TARGET", "FILES/%GameDir%/g.exe"}, {"COMMENT", "%also_prose%"}, {"LABEL", "%label_prose%"}},
    })} });
    const auto E = Errors(Idx);
    CHECK(!AnyContains(E, "%prose%"));                                  // a COMMENT is prose, not a reference
    CHECK(!AnyContains(E, "%also_prose%"));
    CHECK(!AnyContains(E, "%label_prose%"));
    CHECK(AnyContains(E, "undefined variable %typo_var%"));
    CHECK(!AnyContains(E, "%HostAppData%"));
    CHECK(!AnyContains(E, "%HostSysDir32%"));
    CHECK(AnyContains(E, "malformed WHEN"));
}

// "%%" is a literal '%': a registry value an installer NAMES %%Value%% (written %%%%Value%%%%) references no variable,
// while a real token beside literal percents still does. Teeth: scan the node as one text for %NAME% (finds %Value%
// inside %%Value%%); skip the token after "%%".
TEST(validate_reads_a_double_percent_as_a_literal_percent)
{
    NodeIndex Idx;
    Add(Idx, { {"CID", "n"}, {"LABEL", "n"}, {"LAYERS", ordered_json::array({
        {{"REG", {{"HKCU\\Software\\Plugins", {{"%%%%Value%%%%", "str(100%%)"}, {"%%x", "str(%typo2%)"}}}}}, {"ARCH", ordered_json::array({"32"})}},
    })} });
    const auto E = Errors(Idx);
    CHECK(!AnyContains(E, "%Value%"));
    CHECK(AnyContains(E, "undefined variable %typo2%"));
}

TEST(validate_warns_two_key_options_of_a_section_bound_to_one_key)
{
    auto Key = [](const char *Def, const char *Section) {
        return ordered_json{{"DEFAULT", Def}, {"UI", {{"CONTROL", "key"}, {"SECTION", Section}}}};
    };
    NodeIndex Idx;
    Add(Idx, { {"CID", "n"}, {"LABEL", "n"}, {"LAYERS", ordered_json::array({
        {{"VARS", {{"fwd", Key("w", "Input")}, {"jump", Key("w", "Input")},           // a clash
                   {"menu", Key("escape", "Input")}, {"cam", Key("escape", "Camera")},  // same key, other section
                   {"fwd_alt", Key("", "Input")}, {"back_alt", Key("", "Input")}}}},    // unbound twice is no clash
        {{"ZIP", "%fwd%%jump%%menu%%cam%%fwd_alt%%back_alt%.zip"}},
    })} });
    std::vector<std::string> W;
    Errors(Idx, &W);
    CHECK(AnyContains(W, "%fwd% and %jump% are both bound to 'w'"));
    CHECK(!AnyContains(W, "'escape'"));
    CHECK(!AnyContains(W, "bound to ''"));
}

TEST(validate_names_a_map_reading_an_undeclared_table)
{
    NodeIndex Idx;
    Add(Idx, { {"CID", "n"}, {"LABEL", "n"}, {"LAYERS", ordered_json::array({
        {{"VARS", {{"fwd", {{"DEFAULT", "w"}, {"UI", {{"CONTROL", "key"}}}}},
                   {"unity_keys", {{"MAP", {{"enter", "return"}}}}}}}},
        {{"ZIP", "%fwd:map:unity_keys%%fwd:map:unty_keys%.zip"}},
    })} });
    std::vector<std::string> W;
    const auto E = Errors(Idx, &W);
    CHECK(AnyContains(E, "reads the table 'unty_keys'"));
    CHECK(!AnyContains(E, "table 'unity_keys'"));
    CHECK(!AnyContains(E, "undefined variable %fwd%"));                // %fwd:map:…% reads fwd
    CHECK(!AnyContains(W, "%fwd% has a UI but is referenced nowhere"));
}

TEST(validate_refuses_drive_letters_and_non_canonical_anchors)
{
    // A package names places by anchor only, and each place by its MOST specific anchor; the runner's own map
    // (GUEST_ROOTS, DRIVES) is where drive letters live.
    NodeIndex Idx;
    ordered_json R = NF::Runner("linux64", {"win32"}, "%RunnerMount%/proton");
    R["LAYERS"][0]["EXEC"]["run"]["GUEST_ROOTS"] = { {"%GameDir%", "C:\\%PackageUID%"}, {"%Windows%", "C:\\windows"},
                                                 {"%SysDir32%", "C:\\windows\\syswow64"} };
    R["LAYERS"][0]["EXEC"]["run"]["DRIVES"] = { {"C:", "%PrefixRoot%/drive_c"} };
    AddChain(Idx, "proton", { R });
    Add(Idx, { {"CID", "g"}, {"LABEL", "g"}, {"LAYERS", ordered_json::array({
        {{"ZIP", "g.zip"}, {"TARGET", "FILES/C:/%PackageUID%"}},                              // a drive in a path
        {{"REG", {{"HKLM\\Software\\G", {{"CDPath", "E:\\"}}}}}},                   // …and in a value
        {{"FILE", "a.dll"}, {"TARGET", "FILES/%Windows%/syswow64/a.dll"}},                     // %SysDir32% spelled long
        {{"FILE", "b.ini"}, {"TARGET", "FILES/%Windows%/win.ini"}},                            // fine: nothing narrower
        {{"FILE", "c.dll"}, {"TARGET", "FILES/%SysDir32%/c.dll"}},                             // fine
        {{"REG", {{"HKLM\\Software\\G", {{"Path", "%GameDir%\\bin"}}}}}},            // fine
        {{"EDIT", ordered_json::array({ {{"MODE", "Overwrite"}, {"VALUE", "[Alias]\r\nHD0=.\\\r\nCD0=F:\\\r\nMODULES=.\\modules\r\n"}} })},
         {"TARGET", "FILES/%GameDir%/game.ini"}},                                               // a seed file's line
    })} });
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "'FILES/C:/%PackageUID%' names a drive"));
    CHECK(AnyContains(E, "'E:\\' names a drive"));
    CHECK(AnyContains(E, "'CD0=F:\\' names a drive"));                                       // the line, not the file
    CHECK(!AnyContains(E, "MODULES"));
    CHECK(AnyContains(E, "'FILES/%Windows%/syswow64/a.dll' is inside %SysDir32%"));
    CHECK(!AnyContains(E, "win.ini"));
    CHECK(!AnyContains(E, "c.dll"));
    CHECK(!AnyContains(E, "%GameDir%\\bin"));
    CHECK(!AnyContains(E, "node 'proton'"));                                                   // the map is not a use
}

// Every anchor in a value is held to its most specific spelling — the second one too (in "%GameDir%\\a;%Windows%
// \\syswow64\\x" it names a %SysDir32% place). Teeth: let the anchor's tail run past the next token ([^"]*) and the second
// anchor is never looked at.
TEST(validate_holds_every_anchor_in_a_value_to_its_most_specific_spelling)
{
    NodeIndex Idx;
    ordered_json R = NF::Runner("linux64", {"win32"}, "%RunnerMount%/proton");
    R["LAYERS"][0]["EXEC"]["run"]["GUEST_ROOTS"] = { {"%GameDir%", "C:\\%PackageUID%"}, {"%Windows%", "C:\\windows"},
                                                 {"%SysDir32%", "C:\\windows\\syswow64"} };
    R["LAYERS"][0]["EXEC"]["run"]["DRIVES"] = { {"C:", "%PrefixRoot%/drive_c"} };
    AddChain(Idx, "proton", { R });
    Add(Idx, { {"CID", "g"}, {"LABEL", "g"}, {"LAYERS", ordered_json::array({
        {{"REG", {{"HKLM\\Software\\G", {{"Paths", "%GameDir%\\a;%Windows%\\syswow64\\x.dll"}}}}}},
    })} });
    CHECK(AnyContains(Errors(Idx), "is inside %SysDir32%"));
}

TEST(validate_places_anchors_at_the_start_of_paths_and_reads_every_value)
{
    NodeIndex Idx;
    ordered_json R = NF::Runner("linux64", {"win32"}, "%RunnerMount%/proton");
    R["LAYERS"][0]["EXEC"]["run"]["GUEST_ROOTS"] = { {"%GameDir%", "C:\\%PackageUID%"}, {"%ProgramFiles32%", "C:\\Program Files (x86)"} };
    R["LAYERS"][0]["EXEC"]["run"]["DRIVES"] = { {"C:", "%PrefixRoot%/drive_c"} };
    AddChain(Idx, "proton", { R });
    Add(Idx, { {"CID", "g"}, {"LABEL", "g"}, {"LAYERS", ordered_json::array({
        {{"ZIP", "g.zip"}, {"TARGET", "FILES/mods/%GameDir%/x"}},                              // anchor mid-path
        {{"KEEP", {{"FILES/saves/%GameDir%/", true}}}},                                         // …in a KEEP
        {{"REG", {{"HKLM\\Software\\G", {{"CD", "E:"}}}}}},                          // a bare drive value
        {{"EDIT", ordered_json::array({ {{"MODE", "ConfigWrite"}, {"KEY", "/W:"}, {"VALUE", "1"}} })}, {"TARGET", "FILES/%GameDir%/c.cfg"}},  // a key, not a drive
        {{"REG", {{"HKLM\\Software\\G", {{"U", "RunDll32 %ProgramFiles32%\\x.dll"}}}}}, // a value may embed one
         {"COMMENT", "the installer wrote C:\\Program Files (x86)\\G"}},                     // prose is not a place
        {{"EXEC", ordered_json::object({ {"Play", {{"EXE", "%GameDir%/g.exe"}, {"WORKDIR", "bin/%GameDir%"}}} })}},
        // TAKE destinations: with the namespace or without (Fold::Taken adds it) the path starts at the anchor —
        // only an anchor INSIDE the path is refused.
        {{"NODE", "lib"}, {"TAKE", ordered_json::array({ ordered_json::array({"FILES/a/", "FILES/%GameDir%/a"}),
                                                          ordered_json::array({"FILES/b/", "%ProgramFiles32%/b"}),
                                                          ordered_json::array({"FILES/c/", "FILES/mods/%GameDir%"}) })}},
    })} });
    Add(Idx, { {"CID", "lib"}, {"LABEL", "lib"}, {"LAYERS", ordered_json::array({ {{"ZIP", "l.zip"}} })} });
    const auto E = Errors(Idx);
    CHECK(!AnyContains(E, "path 'FILES/%GameDir%/a'"));
    CHECK(!AnyContains(E, "path '%GameDir%/a'"));
    CHECK(!AnyContains(E, "%ProgramFiles32%/b' has"));
    CHECK(AnyContains(E, "path 'mods/%GameDir%' has %GameDir% inside it"));
    CHECK(AnyContains(E, "path 'mods/%GameDir%/x' has %GameDir% inside it"));
    CHECK(AnyContains(E, "path 'saves/%GameDir%/' has %GameDir% inside it"));
    CHECK(AnyContains(E, "path 'bin/%GameDir%' has %GameDir% inside it"));
    CHECK(!AnyContains(E, "path '%GameDir%/g.exe'"));
    CHECK(AnyContains(E, "'E:' names a drive"));
    CHECK(!AnyContains(E, "'/W:'"));
    CHECK(!AnyContains(E, "RunDll32"));
    CHECK(!AnyContains(E, "installer wrote"));
    // A native runner's anchor is a folder of its own runtime, not a guest path packages are checked against: no
    // disagreement. Teeth: drop the %runtimepath% skip in Validate and this warns.
    ordered_json Nat = NF::Runner("linux64", {"n64"}, "%RunnerMount%/emu");
    Nat["LAYERS"][0]["EXEC"]["run"]["GUEST_ROOTS"] = { {"%GameDir%", "%RuntimePath%/n64/%PackageUID%"} };
    AddChain(Idx, "native", { Nat });
    std::vector<std::string> NW;
    Errors(Idx, &NW);
    CHECK(!AnyContains(NW, "runners disagree where %GameDir% is"));
    // …and an anchor only native runners declare still starts a path. Teeth: check paths against AnchorGuest only.
    Nat["LAYERS"][0]["EXEC"]["run"]["GUEST_ROOTS"]["%SaveDir%"] = "%RuntimePath%/n64/saves";
    AddChain(Idx, "native", { Nat });
    Add(Idx, { {"CID", "natpkg"}, {"LABEL", "natpkg"}, {"LAYERS", ordered_json::array({
        {{"ZIP", "s.zip"}, {"TARGET", "FILES/mods/%SaveDir%/x"}} })} });
    CHECK(AnyContains(Errors(Idx), "path 'mods/%SaveDir%/x' has %SaveDir% inside it"));
    // Two runners that place an anchor differently: packages are checked against one of them — said out loud.
    ordered_json R2 = NF::Runner("linux64", {"win64"}, "%RunnerMount%/other");
    R2["LAYERS"][0]["EXEC"]["run"]["GUEST_ROOTS"] = { {"%GameDir%", "D:\\%PackageUID%"} };
    R2["LAYERS"][0]["EXEC"]["run"]["DRIVES"] = { {"D:", "%PrefixRoot%/drive_d"} };
    AddChain(Idx, "other", { R2 });
    std::vector<std::string> W;
    Errors(Idx, &W);
    CHECK(AnyContains(W, "runners disagree where %GameDir% is"));
}

// A windows-native runner finds the Windows folders on the machine at launch (%HostWindows%, …); a prefix runner puts
// them at fixed guest paths. Both are right for their platform: no disagreement, and the fixed paths are the map
// packages are checked against whichever runner sorts first. Two prefix runners that place a folder differently still
// warn, and so do two host runners that name different host folders. Teeth: drop the host-folder rule and
// "a-native"/"z-native" disagree with the prefix runners; let the host map win the merge and %Windows%/syswow64 is never
// seen inside %SysDir32%; keep only the fixed places and %Public%/documents is never seen inside %PublicDocs%.
TEST(validate_host_folder_runners_never_disagree_with_prefix_runners)
{
    NodeIndex Idx;
    auto Native = [](const std::string &Win) {
        ordered_json R = NF::Runner("win64", {"win32"}, "%RunnerMount%/native");
        R["LAYERS"][0]["EXEC"]["run"]["GUEST_ROOTS"] = { {"%Windows%", Win}, {"%SysDir32%", "%HostSysDir32%"},
                                                     {"%AppData%", "%HostAppData%"}, {"%Public%", "%HostPublic%"},
                                                     {"%PublicDocs%", "%HostPublic%\\Documents"} };
        return R;
    };
    auto Prefix = [](const std::string &Win) {
        ordered_json R = NF::Runner("linux64", {"win32"}, "%RunnerMount%/proton");
        R["LAYERS"][0]["EXEC"]["run"]["GUEST_ROOTS"] = { {"%Windows%", Win}, {"%SysDir32%", Win + "\\syswow64"},
                                                     {"%AppData%", "C:\\users\\steamuser\\AppData\\Roaming"} };
        R["LAYERS"][0]["EXEC"]["run"]["DRIVES"] = { {"C:", "%PrefixRoot%/drive_c"} };
        return R;
    };
    AddChain(Idx, "a-native", { Native("%HostWindows%") });            // before the prefix runners…
    AddChain(Idx, "b-proton", { Prefix("C:\\windows") });
    AddChain(Idx, "c-proton", { Prefix("c:/Windows") });                // the same place, spelled otherwise
    AddChain(Idx, "z-native", { Native("%HostWindows%") });            // …and after them
    Add(Idx, { {"CID", "g"}, {"LABEL", "g"}, {"LAYERS", ordered_json::array({
        {{"FILE", "a.dll"}, {"TARGET", "FILES/%Windows%/syswow64/a.dll"}},
        {{"FILE", "r.txt"}, {"TARGET", "FILES/%Public%/documents/r.txt"}} })} });
    std::vector<std::string> W;
    const auto E = Errors(Idx, &W);
    CHECK(!AnyContains(W, "runners disagree"));
    CHECK(AnyContains(E, "'FILES/%Windows%/syswow64/a.dll' is inside %SysDir32%"));
    // An anchor only host runners place is still a map: its host folders nest (%PublicDocs% inside %Public%).
    CHECK(AnyContains(E, "'FILES/%Public%/documents/r.txt' is inside %PublicDocs%"));
    // Two host runners that name different host folders for one anchor do disagree.
    AddChain(Idx, "y-native", { Native("%HostSysDir64%") });
    Errors(Idx, &W);
    CHECK(AnyContains(W, "runners disagree where %Windows% is ('%hostwindows%' vs '%hostsysdir64%', node 'y-native')"));
    CHECK(!AnyContains(W, "runners disagree where %SysDir32%"));
    // Two prefix runners that place it differently still warn — against the first fixed place.
    AddChain(Idx, "y-native", { Native("%HostWindows%") });
    AddChain(Idx, "d-proton", { Prefix("D:\\windows") });
    Errors(Idx, &W);
    CHECK(AnyContains(W, "runners disagree where %Windows% is ('c:/windows' vs 'd:/windows', node 'd-proton')"));
    CHECK(AnyContains(W, "runners disagree where %SysDir32% is ('c:/windows/syswow64' vs 'd:/windows/syswow64', node 'd-proton')"));
    CHECK(!AnyContains(W, "runners disagree where %AppData%"));
}

static void MakeZip(const std::string &Path, bool Stored)
{
    static const char *Data = "vgtest payload aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";   // compressible
    int Err = 0;
    zip_t *Za = zip_open(Path.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &Err);
    CHECK(Za != nullptr);
    if (!Za) return;
    zip_source_t *S = zip_source_buffer(Za, Data, std::strlen(Data), 0);
    zip_int64_t Idx = zip_file_add(Za, "hello.sh", S, ZIP_FL_OVERWRITE);
    zip_set_file_compression(Za, Idx, Stored ? ZIP_CM_STORE : ZIP_CM_DEFLATE, 0);
    zip_close(Za);
}

TEST(validate_flags_compressed_zip_layer)
{
    namespace fs = std::filesystem;
    fs::path Dir = fs::temp_directory_path() / ("vgtest_zip_" + std::to_string(::getpid()));
    fs::create_directories(Dir);
    MakeZip((Dir / "c.zip").string(), /*Stored=*/false);
    MakeZip((Dir / "s.zip").string(), /*Stored=*/true);
    {
        NodeIndex Idx;
        AddChain(Idx, "z", { NF::Content("zip", "c.zip") }, {}, ordered_json::object(), Dir.string());
        CHECK(AnyContains(Errors(Idx), "STORE"));
    }
    {
        NodeIndex Idx;
        AddChain(Idx, "z", { NF::Content("zip", "s.zip") }, {}, ordered_json::object(), Dir.string());
        CHECK(!AnyContains(Errors(Idx), "STORE"));
    }
    std::error_code Ec; fs::remove_all(Dir, Ec);
}

TEST(validate_warns_unzipped_dir_layer)
{
    NodeIndex Idx;
    AddChain(Idx, "d", { NF::Content("dir", "payload") });
    std::vector<std::string> W;
    const auto E = Errors(Idx, &W);
    CHECK(AnyContains(W, "unzipped authoring layer"));
    CHECK(!AnyContains(E, "unzipped"));
}

TEST(validate_flags_cross_layer_case_collision_once)
{
    namespace fs = std::filesystem;
    fs::path Dir = fs::temp_directory_path() / ("vgtest_case_" + std::to_string(::getpid()));
    fs::remove_all(Dir);
    fs::create_directories(Dir / "base" / "MAPS");
    fs::create_directories(Dir / "patch" / "maps");
    { std::ofstream F(Dir / "base" / "MAPS" / "level.dat");  F << "a"; }
    { std::ofstream F(Dir / "patch" / "maps" / "LEVEL.dat"); F << "b"; }
    NodeIndex Idx;
    AddChain(Idx, "shared", { NF::Content("dir", "base"), NF::Content("dir", "patch") }, {}, ordered_json::object(), Dir.string());
    AddChain(Idx, "gameA", { NF::Merge({ NF::Tile("cA", "A"), NF::Exec("win32", "base/MAPS/level.dat"), NF::Variant("a") }) }, { "shared" },
             ordered_json::object(), Dir.string());
    AddChain(Idx, "gameB", { NF::Merge({ NF::Tile("cB", "B"), NF::Exec("win32", "base/MAPS/level.dat"), NF::Variant("b") }) }, { "shared" },
             ordered_json::object(), Dir.string());
    ManifestModel::DeriveFacts(Idx);
    int CaseReports = 0;
    for (const std::string &E : Errors(Idx))
        if (E.find("case conflict across layers") != std::string::npos) ++CaseReports;
    CHECK_EQ(CaseReports, 1);                      // fires, and the shared content reports once, not per launchable
    fs::remove_all(Dir);
}

// A layer seen through a TAKE reaches the merged view only with what its takes let through: a library node that mounts
// one file of its folder (SecuROMLoader's version.dll) brings no README.txt to collide with the game's readme.txt —
// and what it does take still collides as itself. Teeth: list the whole layer at its target (the readme conflicts).
TEST(validate_a_taken_layer_collides_only_with_what_it_takes)
{
    namespace fs = std::filesystem;
    fs::path Dir = fs::temp_directory_path() / ("vgtest_casetake_" + std::to_string(::getpid()));
    fs::remove_all(Dir);
    fs::create_directories(Dir / "game");
    fs::create_directories(Dir / "loader");
    { std::ofstream F(Dir / "game" / "readme.txt");    F << "a"; }
    { std::ofstream F(Dir / "game" / "Version.DLL");   F << "a"; }
    { std::ofstream F(Dir / "loader" / "README.txt");  F << "b"; }
    { std::ofstream F(Dir / "loader" / "version.dll"); F << "b"; }
    NodeIndex Idx;
    AddChain(Idx, "loader", { NF::Content("dir", "loader") }, {}, ordered_json::object(), Dir.string());
    ordered_json Take = ordered_json::object();
    Take["LAYERS"] = ordered_json::array({ { {"NODE", "loader"}, {"TAKE", ordered_json::array({ "FILES/version.dll" })} } });
    AddChain(Idx, "game", { NF::Content("dir", "game"), Take,
                            NF::Merge({ NF::Tile("cG", "G"), NF::Exec("win32", "game.exe"), NF::Variant("g") }) }, {},
             ordered_json::object(), Dir.string());
    ManifestModel::DeriveFacts(Idx);
    std::vector<std::string> Case;
    for (const std::string &E : Errors(Idx))
        if (E.find("case conflict across layers") != std::string::npos) Case.push_back(E);
    CHECK_EQ(Case.size(), (size_t)1);                                     // version.dll, which it takes
    CHECK(!Case.empty() && Case[0].find("ersion") != std::string::npos);
    CHECK(Case.empty() || Case[0].find("eadme") == std::string::npos);   // not the readme it leaves out
    fs::remove_all(Dir);
}

// The case fix for one package walks that package's variants only: another package's variant reaching its zips (an
// add-on in another package over this game) renames toward that package's layers, which the scope leaves alone - and
// walking every variant of a library read every zip it holds (minutes, gigabytes) to fix one package. The package's
// own fix still lands, and a zip of another package it contains (B's b1, as an expansion contains its game) is left
// as it is. Teeth: walk every variant (B's walk logs a conflicting canonicalization of A's zip); drop the scope (B's
// zip is rewritten too).
// A Steam build that renamed a file by case only ('LUXOR.exe' -> 'Luxor.exe') is a delta over the older build's zip,
// which it hides: the old spelling is not in the view, the delta's own is. So a patch above with the new spelling is
// no conflict, one with the old spelling is (named against the delta), and the fixer neither rewrites the hidden base
// (the delta would no longer rebuild) nor spells the view after it. Teeth: lint the hidden base; skip the delta's
// rebuilt names; let the fixer canonicalize from the base, or rewrite a zip some variant's delta is built over.
TEST(a_delta_hides_its_bases_spelling_from_the_case_checks)
{
    namespace fs = std::filesystem;
    const fs::path D = fs::temp_directory_path() / ("vgtest_deltacase_" + std::to_string(::getpid()));
    fs::remove_all(D);
    fs::create_directories(D);
    auto Zip = [&](const char *Name, std::vector<std::string> Entries) {
        int Err = 0;
        zip_t *Za = zip_open((D / Name).string().c_str(), ZIP_CREATE | ZIP_TRUNCATE, &Err);
        for (const std::string &E : Entries)
        {
            zip_int64_t I = zip_file_add(Za, E.c_str(), zip_source_buffer(Za, "x", 1, 0), ZIP_FL_OVERWRITE);
            zip_set_file_compression(Za, (zip_uint64_t)I, ZIP_CM_STORE, 0);
            zip_file_set_mtime(Za, (zip_uint64_t)I, 0, 0);
        }
        zip_close(Za);
    };
    auto Slurp = [&](const char *Name) {
        std::ifstream F(D / Name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(F), {});
    };
    Zip("old.zip", { "LUXOR.exe", "data/a.dat" });
    Zip("new.zip", { "Luxor.exe", "data/a.dat" });
    Zip("steamless.zip", { "Luxor.exe" });
    Zip("other.zip", { "LUXOR.exe" });
    {
        const std::string B = Slurp("old.zip"), T = Slurp("new.zip");
        const auto Delta = vgdelta::GenerateDelta((const uint8_t *)B.data(), B.size(), (const uint8_t *)T.data(), T.size());
        std::ofstream(D / "new.vgdelta", std::ios::binary).write((const char *)Delta.data(), (std::streamsize)Delta.size());
    }
    const auto Z = [](const char *N) { return std::string(N) == "old.zip" ? NF::ContentCid("zip", N, "QmOld", "%GameDir%")
                                                                          : NF::Content("zip", N, "%GameDir%"); };
    const auto Dl = NF::DeltaOver("new.vgdelta", { "QmOld" }, "%GameDir%");
    auto Index = [&](std::vector<std::vector<ordered_json>> Variants) {
        NodeIndex Idx;
        int K = 0;
        for (auto &Layers : Variants)
        {
            const std::string V = "v" + std::to_string(++K);
            Layers.insert(Layers.end(), { NF::Exec("win32", "Luxor.exe"), NF::Tile(std::to_string(K)), NF::Variant(V) });
            AddChain(Idx, V, { NF::Merge(Layers) }, {}, ordered_json::object(), D.string());
        }
        ManifestModel::DeriveFacts(Idx);
        return Idx;
    };
    const std::string Msg = "content case conflict across layers";
    CHECK(!AnyContains(Errors(Index({ { Z("old.zip"), Dl, Z("steamless.zip") } })), Msg));
    CHECK(AnyContains(Errors(Index({ { Z("old.zip"), Dl, Z("other.zip") } })),
                      "file 'Luxor.exe' (new.vgdelta) vs 'LUXOR.exe' (other.zip)"));
    CHECK(AnyContains(Errors(Index({ { Z("old.zip"), Z("steamless.zip") } })), Msg));   // no delta: a real conflict
    //A base OUTSIDE its delta's target is only a source of bytes and stays in the view (a macOS build rebuilt over the
    //Windows one): its names still meet the layers beside it. Teeth: hide every base wherever it lies.
    CHECK(AnyContains(Errors(Index({ { NF::ContentCid("zip", "old.zip", "QmOld", "%GameDir%/win"),
                                       NF::DeltaOver("new.vgdelta", { "QmOld" }, "%GameDir%/mac"),
                                       NF::Content("zip", "steamless.zip", "%GameDir%/win") } })), Msg));

    const std::string Old = Slurp("old.zip"), Steamless = Slurp("steamless.zip");
    std::vector<std::string> Log;
    CHECK_EQ(Validate::FixCaseConflicts(Index({ { Z("old.zip"), Dl, Z("steamless.zip") } }), Log), 0);
    CHECK(Slurp("old.zip") == Old);
    CHECK(Slurp("steamless.zip") == Steamless);
    //The patch with the old spelling is spelled after the delta, not after the hidden base.
    CHECK_EQ(Validate::FixCaseConflicts(Index({ { Z("old.zip"), Dl, Z("other.zip") } }), Log), 1);
    {
        int Err = 0;
        zip_t *Za = zip_open((D / "other.zip").string().c_str(), ZIP_RDONLY, &Err);
        CHECK(Za && std::string(zip_get_name(Za, 0, 0)) == "Luxor.exe");
        if (Za) zip_close(Za);
    }
    //A zip that one variant's delta is built over is left alone even where another variant would rename it.
    Log.clear();
    CHECK_EQ(Validate::FixCaseConflicts(Index({ { Z("old.zip"), Dl }, { Z("steamless.zip"), Z("old.zip") } }), Log), 0);
    CHECK(Slurp("old.zip") == Old);
    CHECK(AnyContains(Log, "is a delta's base"));
    fs::remove_all(D);
}

TEST(fix_case_for_one_package_walks_only_its_variants)
{
    namespace fs = std::filesystem;
    const fs::path Root = fs::temp_directory_path() / ("vgtest_casefix_" + std::to_string(::getpid()));
    fs::remove_all(Root);
    const fs::path A = Root / "A", B = Root / "B";
    fs::create_directories(A); fs::create_directories(B);
    auto Zip = [](const fs::path &P, const char *Entry) {
        int Err = 0;
        zip_t *Za = zip_open(P.string().c_str(), ZIP_CREATE | ZIP_TRUNCATE, &Err);
        zip_int64_t I = zip_file_add(Za, Entry, zip_source_buffer(Za, "x", 1, 0), ZIP_FL_OVERWRITE);
        zip_set_file_compression(Za, (zip_uint64_t)I, ZIP_CM_STORE, 0);
        zip_close(Za);
    };
    auto Names = [](const fs::path &P) {
        std::vector<std::string> Out; int Err = 0;
        zip_t *Za = zip_open(P.string().c_str(), ZIP_RDONLY, &Err);
        for (zip_int64_t I = 0; Za && I < zip_get_num_entries(Za, 0); ++I) Out.push_back(zip_get_name(Za, (zip_uint64_t)I, 0));
        if (Za) zip_close(Za);
        return Out;
    };
    Zip(A / "a1.zip", "Data/x.dat");
    Zip(A / "a2.zip", "DATA/y.dat");
    Zip(B / "b0.zip", "data/z.dat");
    Zip(B / "b1.zip", "DaTa/w.dat");
    NodeIndex Idx;
    AddChain(Idx, "a1", { NF::Content("zip", "a1.zip") }, {}, ordered_json::object(), A.string());
    AddChain(Idx, "a2", { NF::Content("zip", "a2.zip") }, {}, ordered_json::object(), A.string());
    AddChain(Idx, "gameA", { NF::Merge({ NF::Exec("win32", "x.exe"), NF::Variant("a") }) }, { "a1", "a2", "b1" }, ordered_json::object(), A.string());
    AddChain(Idx, "b0", { NF::Content("zip", "b0.zip") }, {}, ordered_json::object(), B.string());
    AddChain(Idx, "b1", { NF::Content("zip", "b1.zip") }, {}, ordered_json::object(), B.string());
    AddChain(Idx, "gameB", { NF::Merge({ NF::Exec("win32", "x.exe"), NF::Variant("b") }) }, { "b0", "a2", "b1" }, ordered_json::object(), B.string());
    ManifestModel::DeriveFacts(Idx);
    std::vector<std::string> Log;
    CHECK_EQ(Validate::FixCaseConflicts(Idx, Log, &A), 1);
    CHECK(Names(A / "a2.zip") == std::vector<std::string>{"Data/y.dat"});
    CHECK(Names(B / "b1.zip") == std::vector<std::string>{"DaTa/w.dat"});
    CHECK(!AnyContains(Log, "conflicting canonicalization"));
    fs::remove_all(Root);
}

// ---- helpers shared with the FS and the runner chain ---------------------------------------------------------------

TEST(runtime_sourced_layer_separates_assembly_from_build)
{
    auto Lyr = [](const char *T, const std::string &P) { return ordered_json{{"TYPE", T}, {"PATH", P}}; };
    CHECK(ManifestModel::IsRuntimeSourcedLayer(Lyr("VFSDirLayer", "%DefaultPfxDir%")));
    CHECK(ManifestModel::IsRuntimeSourcedLayer(Lyr("VFSDirLayer", "%RunnerMount%/files/share/default_pfx")));
    CHECK(!ManifestModel::IsRuntimeSourcedLayer(Lyr("VFSZipLayer", "rt.zip")));
    CHECK(!ManifestModel::IsRuntimeSourcedLayer(Lyr("VFSZipLayer", "100%25%20done.zip")));   // escapes are not variables
    CHECK(!ManifestModel::IsRuntimeSourcedLayer(Lyr("VFSZipLayer", "a%1%b.zip")));
    CHECK(ManifestModel::IsRunnerBuildLayer(ordered_json{{"TYPE", "VFSZipLayer"}, {"PATH", "rt.zip"}}));
    CHECK(!ManifestModel::IsRunnerBuildLayer(ordered_json{{"TYPE", "VFSDirLayer"}, {"PATH", "%DefaultPfxDir%"}}));
    CHECK(!ManifestModel::IsRunnerBuildLayer(ordered_json{{"TYPE", "RegEdit"}}));
}

TEST(normalize_target_path_parity_with_fs)
{
    const char *SlashCases[] = { "", "/", "a", "/a", "a/", "/a/b/", "a/b/c", "//x//", "a/b//" };
    for (const char *C : SlashCases)
        CHECK_EQ(ManifestModel::NormalizeTargetPath(C), NormalizeVPath(C));
    CHECK_EQ(ManifestModel::NormalizeTargetPath("a\\b\\c\\"), std::string("a/b/c"));
    CHECK_EQ(ManifestModel::NormalizeTargetPath("\\pfx\\drive_c"), std::string("pfx/drive_c"));
}

// ---- identity -----------------------------------------------------------------------------------------------------

TEST(identity_is_the_kubo_cid_of_the_canonical_bytes)
{
    // SHA-256 known answers (FIPS 180-4): "abc", and a two-block message.
    auto Hex = [](const std::string &B) { std::string H; for (unsigned char C : B) { char X[3]; std::snprintf(X, 3, "%02x", C); H += X; } return H; };
    CHECK_EQ(Hex(Cid::Sha256("abc")), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(Hex(Cid::Sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
             std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    CHECK_EQ(Hex(Cid::Sha256("")), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    // Kubo: `ipfs add --cid-version=1` of "hello\n" (one raw block).
    CHECK_EQ(Cid::OfBytes("hello\n"), std::string("bafkreicysg23kiwv34eg2d7qweipxwosdo2py4ldv42nbauguluen5v6am"));
    // Canonical bytes: keys sorted, compact, the node's own CID and POS left out.
    const ordered_json N = { {"LAYERS", ordered_json::array()}, {"CID", "x"}, {"POS", ordered_json::array({1, 2})}, {"LABEL", "é"} };
    CHECK_EQ(Cid::Canonical(N), std::string("{\"LABEL\":\"é\",\"LAYERS\":[]}"));
    CHECK_EQ(Cid::OfNode(N), Cid::OfBytes("{\"LABEL\":\"é\",\"LAYERS\":[]}"));
    // Past one 256 KiB block a node is a chunked UnixFS file — refused by name, never a wrong CID.
    std::string Err;
    CHECK(Cid::OfBytes(std::string(256 * 1024 + 1, 'x'), &Err).empty());
    CHECK(!Err.empty());
}

// A re-mention re-provides that node's OWN layers (later wins): dgVoodoo mentioned again after b's files is raised over
// them, and the plan says so ("raise": the validator warns, as a re-mention overriding a newer value may not be meant).
// Mentioned first, it is composed once and nothing is raised. Teeth: a held first mention (no raise), or an event for
// every repeat (c2 raises nothing).
TEST(a_re_mention_that_overrides_newer_layers_is_a_raise)
{
    auto N = [](ordered_json L) { return ordered_json{ {"LAYERS", std::move(L)} }; };
    auto Z = [](const char *Name) { return ordered_json{ {"ZIP", Name}, {"TARGET", "FILES/C:/g"} }; };
    const ordered_json Dgv = N({ Z("dgv") }), A = N({ Z("game"), {{"NODE", "dgv"}} }), B = N({ {{"NODE", "a"}}, Z("b-over") });
    const ordered_json C = N({ {{"NODE", "b"}}, {{"NODE", "dgv"}} }), C2 = N({ {{"NODE", "dgv"}}, {{"NODE", "b"}} });
    Fold::Library L;
    for (const auto &[K, J] : std::vector<std::pair<std::string, const ordered_json *>>{
             {"dgv", &Dgv}, {"a", &A}, {"b", &B}, {"c", &C}, {"c2", &C2}})
        L.Nodes[K] = { J, "/b" };
    const Fold::Plan P = Fold::Resolve(L, "c"), P2 = Fold::Resolve(L, "c2");
    using Ev = std::pair<std::string, std::string>;
    CHECK(std::find(P.Events.begin(), P.Events.end(), Ev{"raise", "dgv"}) != P.Events.end());
    CHECK(P.Seq.size() == 3 && P.Seq.back().Payload == "dgv");          // game, b-over, then dgv raised over them
    CHECK(std::none_of(P2.Events.begin(), P2.Events.end(), [](const Ev &E) { return E.first == "raise"; }));
    CHECK(P2.Seq.size() == 3 && P2.Seq.back().Payload == "b-over");
}

// A published (generation-6) package names each node by its file, <cid>.json; the node carries no "CID" field. The
// scan keys it by that name, so two nodes sharing a LABEL are both indexed and a reference by CID resolves. Teeth:
// ignore the file name (key by LABEL) — the second "Soundtrack" is dropped and the reference dangles.
TEST(scan_names_a_published_node_by_its_file)
{
    namespace fs = std::filesystem;
    const fs::path D = fs::temp_directory_path() / "vg_scan_gen6";
    fs::remove_all(D); fs::create_directories(D);
    auto Put = [&](const ordered_json &N) {
        const std::string C = Cid::OfNode(N);
        std::ofstream(D / (C + ".json"), std::ios::binary) << Cid::Canonical(N);
        return C;
    };
    const std::string A = Put({{"LABEL", "Soundtrack"}, {"LAYERS", ordered_json::array({ {{"ZIP", "a.zip"}} })}});
    const std::string B = Put({{"LABEL", "Soundtrack"}, {"LAYERS", ordered_json::array({ {{"ZIP", "b.zip"}} })}});
    const std::string G = Put({{"LABEL", "Game"}, {"LAYERS", ordered_json::array({ {{"NODE", A}}, {{"ENV", {{"X", "1"}}}} })}});
    NodeIndex Idx;
    ManifestModel::ScanBundleNodes(D, Idx);
    CHECK_EQ(Idx.Nodes.size(), (size_t)3);
    CHECK(Idx.Find(A) && Idx.Find(B) && Idx.Find(G));
    std::vector<std::string> Missing;
    const auto Order = ManifestModel::Closure(Idx, G, &Missing);
    CHECK(Missing.empty());
    CHECK(std::find(Order.begin(), Order.end(), A) != Order.end());
}

// A node file nested a million deep (what a hostile share can land in a package folder) is skipped, and the scan goes
// on: the rest of the package is indexed. Teeth: parse it unguarded (as the scan did) and the recursion through the
// parsed value overflows the stack.
TEST(scan_skips_a_node_nested_too_deep)
{
    namespace fs = std::filesystem;
    const fs::path D = fs::temp_directory_path() / "vg_scan_deep";
    fs::remove_all(D); fs::create_directories(D);
    const ordered_json Good{{"LABEL", "Game"}, {"LAYERS", ordered_json::array({ {{"ZIP", "a.zip"}} })}};
    std::ofstream(D / (Cid::OfNode(Good) + ".json"), std::ios::binary) << Cid::Canonical(Good);
    {
        std::ofstream Deep(D / "deep.json", std::ios::binary);
        Deep << "{\"LABEL\":\"x\",\"LAYERS\":[{\"VARS\":{\"A\":" << std::string(1000000, '[') << std::string(1000000, ']') << "}}]}";
    }
    NodeIndex Idx;
    ManifestModel::ScanBundleNodes(D, Idx);
    CHECK_EQ(Idx.Nodes.size(), (size_t)1);
    fs::remove_all(D);
}

// A launch option written into a file the user keeps. On a kept address an edit is the package's DEFAULT (IF_UNSAVED):
// once the user has a saved copy it is skipped, so the option works on the first launch only. The validator says so;
// taking the option's key back (KEEP false) makes it the package's — applied every launch, over the user's copy.
// Keyed by its JSON pointer, a JsonSet is taken back per key like a ConfigWrite.
TEST(a_launch_option_in_a_kept_file_must_be_taken_back)
{
    const auto Game = [](bool TakeBack) {
        ordered_json Keep = { {"FILES/%GameDir%/cfg/", true} };
        if (TakeBack) Keep["FILES/%GameDir%/cfg/settings.json#/video/fullscreen"] = Keep["FILES/%GameDir%/cfg/settings.json#/video/real"] = false;
        return ordered_json{ {"CID", "g"}, {"LABEL", "g"}, {"VARIANT", "1"}, {"LAYERS", ordered_json::array({
            {{"EXEC", ordered_json::object({ {"Play", {{"HOST", "win32"}, {"EXE", "%GameDir%/g.exe"}, {"TILE", {{"UID", "7"}}}}} })}},
            {{"VARS", {{"fs", {{"DEFAULT", "1"}, {"UI", {{"CONTROL", "bool"}, {"LABEL", "Fullscreen"}}}}}}}},
            {{"EDIT", ordered_json::array({ {{"MODE", "JsonSet"}, {"KEY", "/video/fullscreen"}, {"VALUE", "%fs:bool%"}},
                                            {{"MODE", "JsonSet"}, {"KEY", "/video/real"}, {"VALUE", "true"}, {"WHEN", "%fs%==1"}} })},
             {"TARGET", "FILES/%GameDir%/cfg/settings.json"}},
            {{"KEEP", Keep}},
        })} };
    };
    for (const bool TakeBack : { false, true })
    {
        const ordered_json J = Game(TakeBack);
        NodeIndex Idx;
        Add(Idx, J);
        ManifestModel::DeriveFacts(Idx);
        std::vector<std::string> W;
        Errors(Idx, &W);
        CHECK_EQ(AnyContains(W, "launch option 'fs' is written to 'FILES/%GameDir%/cfg/settings.json#/video/fullscreen'"), !TakeBack);
        CHECK_EQ(AnyContains(W, "launch option 'fs' is written to 'FILES/%GameDir%/cfg/settings.json#/video/real'"), !TakeBack);   // via its WHEN
        Fold::Library Lib;
        Lib.Nodes["g"] = { &J, "/b" };
        const ordered_json Ops = NodeLower::LowerPlan(Fold::Resolve(Lib, "g"));
        const ordered_json *Set = nullptr;
        for (const auto &O : Ops) if (O.value("KEY", std::string()) == "/video/fullscreen") Set = &O;
        CHECK(Set && Set->value("OVERRIDE", false));
        CHECK(Set && Set->value("IF_UNSAVED", false) == !TakeBack);
    }
}

// ---- the shelf: what no single node shows ---------------------------------------------------------------------

static ordered_json PlayEntry(const ordered_json &Tile, bool Runnable = true)
{
    ordered_json E = {{"LABEL", "Play"}, {"TILE", Tile}};
    if (Runnable) { E["HOST"] = "win32"; E["EXE"] = "%GameDir%/g.exe"; }
    return E;
}
// The entry as its card's recommended row.
static ordered_json Rec(ordered_json E) { E["RECOMMENDED"] = true; return E; }

// A package whose only node carries the tile and the entry but no VARIANT: the card has no row to launch. Found on
// 2026-10-21 in 29 freshly made packages that launched fine by --node and passed every other check.
TEST(shelf_reports_a_tile_no_variant_presents)
{
    NodeIndex Idx;
    Add(Idx, {{"CID", "g"}, {"LAYERS", ordered_json::array({ {{"EXEC", NodeFixture::ExecOf({PlayEntry({{"UID", "7"}, {"TITLE", "Game"}})})}} })}});
    ManifestModel::DeriveFacts(Idx);
    const auto W = Validate::Shelf(Idx);
    CHECK(AnyContains(W, "tile 7 'Game'") && AnyContains(W, "no VARIANT presents it"));
    std::vector<std::string> VW; Errors(Idx, &VW);
    CHECK(AnyContains(VW, "no VARIANT presents it"));          // part of --validate-nodes

    NodeIndex Fixed;
    Add(Fixed, {{"CID", "g"}, {"VARIANT", "Windows"},
                {"LAYERS", ordered_json::array({ {{"EXEC", NodeFixture::ExecOf({Rec(PlayEntry({{"UID", "7"}, {"TITLE", "Game"}}))})}} })}});
    ManifestModel::DeriveFacts(Fixed);
    CHECK(Validate::Shelf(Fixed).empty());
}

// The shelf shows a card by its FULL tile, whichever row carries it (09 §9.3): a recommended port carrying only
// {"UID"} beside an original whose row holds the title shows the title (in 2026-10 it put a CID on 24 cards). A card
// no row gives a full tile is named by a CID, and reported.
TEST(shelf_reports_a_presentation_without_a_title)
{
    const ordered_json Full = {{"UID", "7"}, {"TITLE", "Game"}, {"META", {{"DEVELOPER", "Studio"}}}};
    NodeIndex Idx;
    Add(Idx, {{"CID", "orig"}, {"VARIANT", "Original"},
              {"LAYERS", ordered_json::array({ {{"EXEC", NodeFixture::ExecOf({PlayEntry(Full)})}} })}});
    Add(Idx, {{"CID", "port"}, {"VARIANT", "Port"},
              {"LAYERS", ordered_json::array({ {{"EXEC", NodeFixture::ExecOf({Rec(PlayEntry({{"UID", "7"}}))})}} })}});
    ManifestModel::DeriveFacts(Idx);
    CHECK(!AnyContains(Validate::Shelf(Idx), "no TITLE"));
    NodeIndex Stubs;
    Add(Stubs, {{"CID", "orig"}, {"VARIANT", "Original"},
                {"LAYERS", ordered_json::array({ {{"EXEC", NodeFixture::ExecOf({PlayEntry({{"UID", "7"}})})}} })}});
    Add(Stubs, {{"CID", "port"}, {"VARIANT", "Port"},
                {"LAYERS", ordered_json::array({ {{"EXEC", NodeFixture::ExecOf({Rec(PlayEntry({{"UID", "7"}}))})}} })}});
    ManifestModel::DeriveFacts(Stubs);
    const auto W = Validate::Shelf(Stubs);
    CHECK(AnyContains(W, "tile 7") && AnyContains(W, "no TITLE"));

    // The fix: the recommended row carries the card's facts, the other rows only {"UID"}.
    NodeIndex Fixed;
    Add(Fixed, {{"CID", "orig"}, {"VARIANT", "Original"}, {"LAYERS", ordered_json::array({
                   {{"EXEC", NodeFixture::ExecOf({PlayEntry({{"UID", "7"}})})}} })}});
    Add(Fixed, {{"CID", "port"}, {"VARIANT", "Port"}, {"LAYERS", ordered_json::array({
                   {{"EXEC", NodeFixture::ExecOf({Rec(PlayEntry(Full))})}} })}});
    ManifestModel::DeriveFacts(Fixed);
    CHECK(Validate::Shelf(Fixed).empty());
    CHECK(Fixed.Tile("7") && Fixed.Tile("7")->value("TITLE", std::string()) == "Game");
}

// A graft with its own card (a mod that is effectively its own game) has rows without being a variant: the versions
// it applies onto. It is not reported as rowless.
TEST(shelf_a_grafts_own_card_is_not_rowless)
{
    NodeIndex Idx;
    Add(Idx, {{"CID", "base"}, {"VARIANT", "1.0"},
              {"LAYERS", ordered_json::array({ {{"EXEC", NodeFixture::ExecOf({Rec(PlayEntry({{"UID", "7"}, {"TITLE", "Game"}}))})}} })}});
    Add(Idx, {{"CID", "mod"}, {"LAYERS", ordered_json::array({ {{"INTO", ordered_json::array({"base"})}},
              {{"EXEC", NodeFixture::ExecOf({PlayEntry({{"UID", "70"}, {"TITLE", "The Mod"}})})}} })}});
    ManifestModel::DeriveFacts(Idx);
    CHECK(Idx.TileGraft.count("70") == 1);
    CHECK(!AnyContains(Validate::Shelf(Idx), "tile 70"));
}

// A place (%Documents%, %GameDir%...) used where no runner is installed at all is said to be that - no runner here to
// define it - not a typo; a real typo is still one. Teeth: call every undefined name a place; keep "typo?" for places.
TEST(validate_a_place_with_no_runner_is_not_called_a_typo)
{
    NodeIndex Idx;
    Add(Idx, { {"CID", "n"}, {"LABEL", "n"}, {"LAYERS", ordered_json::array({
        {{"ZIP", "%Documents%/saves.zip"}},
        {{"ZIP", "%typo_var%.zip"}},
    })} });
    const auto E = Errors(Idx);
    CHECK(AnyContains(E, "%Documents%, a place runners define - no runner is installed"));
    CHECK(!AnyContains(E, "undefined variable %Documents%"));
    CHECK(AnyContains(E, "undefined variable %typo_var%"));
}

// A ReplaceAll op patches every match of EXPECT, so it has no site: the validator does not ask it for one, refuses
// one, and asks for the pattern and a REPLACE of its length (in bytes; a templated one is the launch's to measure).
// Teeth: demand an ANCHOR/OFFSET of it; accept a site; accept a REPLACE of another length.
TEST(validate_replaceall_needs_its_pattern_not_a_site)
{
    auto With = [](const ordered_json &Op) {
        NodeIndex Idx;
        AddChain(Idx, "g", { NF::Layers({ { {"EDIT", ordered_json::array({Op})}, {"TARGET", "FILES/%GameDir%/data/sd.afs"} } }) });
        ManifestModel::DeriveFacts(Idx);
        return Errors(Idx);
    };
    const auto Good = With({{"MODE", "ReplaceAll"}, {"EXPECT", "aabb"}, {"REPLACE", "1122"}});
    CHECK(!AnyContains(Good, "ReplaceAll") && !AnyContains(Good, "no site to patch") && !AnyContains(Good, "alformed"));
    CHECK(AnyContains(With({{"MODE", "Replace"}, {"EXPECT", "aabb"}, {"REPLACE", "1122"}}), "no site to patch"));   // the node is read
    CHECK(AnyContains(With({{"MODE", "ReplaceAll"}, {"OFFSET", "0x10"}, {"EXPECT", "aabb"}, {"REPLACE", "1122"}}), "takes no ANCHOR or OFFSET"));
    CHECK(AnyContains(With({{"MODE", "ReplaceAll"}, {"EXPECT", "aabb"}, {"REPLACE", "112233"}}), "as long as EXPECT"));
    CHECK(AnyContains(With({{"MODE", "ReplaceAll"}, {"REPLACE", "1122"}}), "no EXPECT"));
    //Bytes, not text: spaced hex is as long as unspaced; a REPLACE read from a variable is measured once substituted, at
    //the launch. Teeth: compare the text; measure the token.
    CHECK(!AnyContains(With({{"MODE", "ReplaceAll"}, {"EXPECT", "aa bb"}, {"REPLACE", "1122"}}), "as long as EXPECT"));
    CHECK(!AnyContains(With({{"MODE", "ReplaceAll"}, {"EXPECT", "f6680000a0428b"}, {"REPLACE", "f6680000%fov:map:FOV%8b"}}), "as long as EXPECT"));
}


// A Skyrim SE archive of one folder and one compressed member whose LZ4 frame is the family's own (Bethesda's packer):
// what a PREDICTED record codes from. Returns the archive.
static std::vector<uint8_t> FamilyBsa(const std::vector<uint8_t> &Data, uint32_t Attempts)
{
    auto U32 = [](std::vector<uint8_t> &V, uint32_t X) { for (int I = 0; I < 4; ++I) V.push_back(static_cast<uint8_t>(X >> (8 * I))); };
    coding::Lz4hcParser P; std::vector<coding::Lz4Seq> Seqs; uint64_t St = 0; P.parse(Data.data(), Data.size(), Attempts, Seqs, St);
    std::vector<uint8_t> Blk;
    auto Len = [](std::vector<uint8_t> &O, size_t N) { for (; N >= 255; N -= 255) O.push_back(255); O.push_back(static_cast<uint8_t>(N)); };
    for (const auto &Q : Seqs)
    {
        const size_t Ml = Q.ml ? Q.ml - 4 : 0;
        Blk.push_back(static_cast<uint8_t>((std::min<size_t>(Q.lit, 15) << 4) | (Q.ml ? std::min<size_t>(Ml, 15) : 0)));
        if (Q.lit >= 15) Len(Blk, Q.lit - 15);
        Blk.insert(Blk.end(), Data.begin() + Q.anchor, Data.begin() + Q.anchor + Q.lit);
        if (!Q.ml) break;
        Blk.push_back(static_cast<uint8_t>(Q.off)); Blk.push_back(static_cast<uint8_t>(Q.off >> 8));
        if (Ml >= 15) Len(Blk, Ml - 15);
    }
    std::vector<uint8_t> Member; U32(Member, static_cast<uint32_t>(Data.size()));
    for (uint8_t B : {0x04, 0x22, 0x4D, 0x18, 0x60, 0x70, 0x73}) Member.push_back(B);
    U32(Member, static_cast<uint32_t>(Blk.size())); Member.insert(Member.end(), Blk.begin(), Blk.end()); U32(Member, 0);
    const std::string Folder = "f", File = "a.dds";
    const uint32_t Region = 36 + 24 + (1 + static_cast<uint32_t>(Folder.size()) + 1) + 16 + static_cast<uint32_t>(File.size()) + 1;
    std::vector<uint8_t> H; U32(H, 0x00415342); U32(H, 105); U32(H, 36); U32(H, 0x7); U32(H, 1); U32(H, 1);
    U32(H, static_cast<uint32_t>(Folder.size()) + 1); U32(H, static_cast<uint32_t>(File.size()) + 1); U32(H, 0);
    U32(H, 0x1234); U32(H, 0); U32(H, 1); U32(H, 0); U32(H, 36 + 24 + static_cast<uint32_t>(File.size()) + 1); U32(H, 0);
    H.push_back(static_cast<uint8_t>(Folder.size() + 1)); H.insert(H.end(), Folder.begin(), Folder.end()); H.push_back(0);
    U32(H, 0x9876); U32(H, 0); U32(H, static_cast<uint32_t>(Member.size())); U32(H, Region);
    H.insert(H.end(), File.begin(), File.end()); H.push_back(0);
    H.insert(H.end(), Member.begin(), Member.end());
    return H;
}

// A coded layer whose record is PREDICTED mounts its PLAIN twin, made once in the machine's cache (VidyaGodFS's own
// reading of the content, here a delta over nothing: the content stored compressed), and the game reads the shipped
// bytes; a second launch reuses the twin; the same record over other content is refused and remembered; a record
// claiming an impossible size makes no scratch; content with no bytes keeps the predicted record. Teeth: skip the swap;
// re-expand every time; key the twin by the record alone; forget a failure; drop the size bound.
TEST(a_predicted_coded_record_mounts_its_plain_twin)
{
    namespace fs = std::filesystem;
    const fs::path Dir = fs::temp_directory_path() / ("vg_coded_twin_" + std::to_string(::getpid()));
    fs::remove_all(Dir); fs::create_directories(Dir / "cache");
    std::vector<uint8_t> Data(300000);
    for (size_t I = 0; I < Data.size(); ++I) Data[I] = static_cast<uint8_t>(((I / 7) * 13) ^ ((I % 251) < 120 ? 0 : I >> 5));
    const uint32_t Att = 256;
    const std::vector<uint8_t> Bsa = FamilyBsa(Data, Att);
    const coding::Description Desc = coding::BsaDescription(Att);
    std::vector<uint8_t> Content, Rec, Plain; std::string Err;
    CHECK(coding::Mint(Desc, Bsa.data(), Bsa.size(), 0, Data.size() * 2 + 4096, 1u << 20, Content, Rec, Err));
    if (!Err.empty()) std::cerr << "  mint: " << Err << "\n";
    CHECK(coding::Mint(Desc, Bsa.data(), Bsa.size(), 0, Data.size() * 2 + 4096, coding::SuggestedSpacing(Desc, Bsa.size(), true), Content, Plain, Err, false));
    CHECK(Rec.size() > 3 && Rec[3] == 'Q');
    const auto Put = [&](const fs::path &P, const std::vector<uint8_t> &B) { std::ofstream(P, std::ios::binary).write(reinterpret_cast<const char *>(B.data()), static_cast<std::streamsize>(B.size())); };
    const auto DescText = coding::Serialize(Desc);
    CHECK(!DescText.empty());
    Put(Dir / "a.bsa.vgcq", Rec);
    //the content: a delta over nothing (its bytes zstd-compressed, random access)
    const uint8_t None[1] = {0};
    const auto Dl = vgdelta::GenerateDelta(None, 0, Content.data(), Content.size());
    CHECK(!Dl.empty());
    Put(Dir / "a.bsa.content.vgdelta", Dl);
    auto Content2 = Content; Content2[Content2.size() - 100] ^= 1;          // another content (not the record's): a member's byte
    Put(Dir / "wrong.content", Content2);
    const auto SpecOf = [&](bool Right) {
        ordered_json L = ordered_json::array();
        const std::string C = Right ? "QmContent" : "QmOther";
        if (Right) L.push_back({{"type", "delta"}, {"source", (Dir / "a.bsa.content.vgdelta").string()}, {"target", "g"}, {"cid", C},
                                {"bases", ordered_json::array()}, {"bytesOnly", true}, {"rw", false}});
        else L.push_back({{"type", "file"}, {"source", (Dir / "wrong.content").string()}, {"target", "g"}, {"cid", C}, {"bytesOnly", true}, {"rw", false}});
        L.push_back({{"type", "coded"}, {"source", (Dir / "a.bsa.vgcq").string()}, {"target", "g"}, {"cid", "QmRecord"}, {"name", "a.bsa"},
                     {"description", ordered_json::parse(DescText.begin(), DescText.end())},
                     {"bases", ordered_json::array({C})}, {"rw", false}});
        return ordered_json{{"mountpoint", "/"}, {"readonly", true}, {"layers", L}};
    };
    ordered_json S = SpecOf(true);
    CHECK_EQ(CodedCache::UsePlainRecords(S, Dir / "cache"), 1u);
    const std::string DescCid = Cid::OfBytes(std::string(DescText.begin(), DescText.end()));   // (of its canonical text)
    CHECK(!DescCid.empty());
    const fs::path Twin = Dir / "cache" / ("QmRecord.QmContent." + DescCid + ".vgcr");
    CHECK_EQ(S["layers"][1].value("source", std::string()), Twin.string());
    std::vector<uint8_t> Got;
    { std::ifstream F(Twin, std::ios::binary); Got.assign(std::istreambuf_iterator<char>(F), {}); }
    CHECK(Got == Plain);                                                     // the plain mint's record, byte for byte
    //the game reads the shipped archive through the twin
    ::Spec P; CHECK(ParseSpecText(S.dump(), P, Err));
    VfsState V; CHECK(V.Init(P, Err));
    OpenFile *F = nullptr;
    CHECK_EQ(VfsOpen(V, "g/a.bsa", 0, F), 0);
    std::vector<uint8_t> Read(Bsa.size() + 16);
    const ssize_t N = F ? VfsRead(F, Read.data(), Read.size(), 0) : -1;
    if (F) VfsRelease(F);
    CHECK_EQ(N, static_cast<ssize_t>(Bsa.size()));
    Read.resize(N > 0 ? static_cast<size_t>(N) : 0);
    CHECK(Read == Bsa);
    //a second launch: the same twin, not made again
    const auto T0 = fs::last_write_time(Twin);
    ordered_json S2 = SpecOf(true);
    CHECK_EQ(CodedCache::UsePlainRecords(S2, Dir / "cache"), 1u);
    CHECK(fs::last_write_time(Twin) == T0);
    //the same record over other content codes another stream, which its segments' hashes refuse: no twin, the reason
    //remembered (not tried at every launch, unless asked), the first twin untouched, no scratch left behind
    ordered_json S3 = SpecOf(false);
    CHECK_EQ(CodedCache::UsePlainRecords(S3, Dir / "cache"), 0u);
    CHECK_EQ(S3["layers"][1].value("source", std::string()), (Dir / "a.bsa.vgcq").string());
    CHECK(!fs::exists(Dir / "cache" / ("QmRecord.QmOther." + DescCid + ".vgcr")));
    //a coded layer nothing in the launch reads (bytes only, no layer made from it: an installer slice its tree's view
    //reads through its content) gets no twin; one a layer reads from does (a disc image's delta over it)
    {   ordered_json S4 = SpecOf(true); S4["layers"][1]["bytesOnly"] = true; S4["layers"][1]["cid"] = "QmRecord2";
        CHECK_EQ(CodedCache::UsePlainRecords(S4, Dir / "cache"), 0u);
        CHECK_EQ(S4["layers"][1].value("source", std::string()), (Dir / "a.bsa.vgcq").string());
        ordered_json S5 = S4;
        S5["layers"].push_back({{"type", "delta"}, {"source", (Dir / "a.bsa.content.vgdelta").string()}, {"target", "h"}, {"cid", "QmOver"},
                                {"bases", ordered_json::array({"QmRecord2"})}, {"rw", false}});
        CHECK_EQ(CodedCache::UsePlainRecords(S5, Dir / "cache"), 1u);
    }
    CHECK(fs::exists(Dir / "cache" / ("QmRecord.QmOther." + DescCid + ".failed")));
    CHECK(fs::last_write_time(Twin) == T0);
    const auto F0 = fs::last_write_time(Dir / "cache" / ("QmRecord.QmOther." + DescCid + ".failed"));
    ordered_json S3b = SpecOf(false);
    CHECK_EQ(CodedCache::UsePlainRecords(S3b, Dir / "cache"), 0u);
    CHECK(fs::last_write_time(Dir / "cache" / ("QmRecord.QmOther." + DescCid + ".failed")) == F0);   // not tried again
    ordered_json S3c = SpecOf(false);
    CHECK_EQ(CodedCache::UsePlainRecords(S3c, Dir / "cache", true), 0u);                  // tried again: still refused
    {   size_t Parts = 0; for (const auto &E : fs::directory_iterator(Dir / "cache")) if (E.path().extension() == ".part") ++Parts;
        CHECK_EQ(Parts, 0u); }
    //a record claiming a stream far bigger than its content (a hostile peer's: 2^40 bytes) makes no scratch at all
    {
        auto Big = Rec; std::vector<uint8_t> H = {'V', 'G', 'C', 'Q'};
        size_t At = 4; while (Big[At] & 0x80) ++At; ++At;                      // past the shipped size's varint
        for (uint64_t V = 1ull << 40; V >= 0x80; V >>= 7) H.push_back(static_cast<uint8_t>(V | 0x80));
        H.push_back(static_cast<uint8_t>((1ull << 40) >> 35));
        H.insert(H.end(), Big.begin() + static_cast<long>(At), Big.end());
        Put(Dir / "big.vgcq", H);
        ordered_json S5 = SpecOf(true); S5["layers"][1]["source"] = (Dir / "big.vgcq").string(); S5["layers"][1]["cid"] = "QmBig";
        const auto T1 = std::chrono::steady_clock::now();
        CHECK_EQ(CodedCache::UsePlainRecords(S5, Dir / "cache4"), 0u);
        CHECK(std::chrono::steady_clock::now() - T1 < std::chrono::seconds(20));
        size_t Parts = 0; std::error_code Ec;
        for (const auto &E : fs::directory_iterator(Dir / "cache4", Ec)) if (E.path().extension() == ".part") ++Parts;
        CHECK_EQ(Parts, 0u);
    }
    //a launch whose content has no bytes: no twin, the predicted record stays
    ordered_json S4 = SpecOf(false); S4["layers"][0]["source"] = (Dir / "missing").string();
    CHECK_EQ(CodedCache::UsePlainRecords(S4, Dir / "cache3"), 0u);
    CHECK_EQ(S4["layers"][1].value("source", std::string()), (Dir / "a.bsa.vgcq").string());
    //a LAUNCH never waits for an expansion (GTA San Andreas waited 8 minutes, 2026-11-29): on a fresh cache it reads the
    //predicted record now, the same bytes, and the twin is made in the background for the next launch. Teeth: wait in
    //the launch (the twin is there at once); never start the background (no twin later); keep the predicted source when
    //the twin is ready.
    {   ordered_json L1 = SpecOf(true);
        CHECK_EQ(CodedCache::UsePlainRecords(L1, Dir / "cache5", false, /*Wait=*/false), 0u);
        CHECK_EQ(L1["layers"][1].value("source", std::string()), (Dir / "a.bsa.vgcq").string());
        ::Spec P1; CHECK(ParseSpecText(L1.dump(), P1, Err));
        VfsState V1; CHECK(V1.Init(P1, Err));
        OpenFile *F1 = nullptr;
        CHECK_EQ(VfsOpen(V1, "g/a.bsa", 0, F1), 0);
        std::vector<uint8_t> R1(Bsa.size());
        CHECK_EQ(F1 ? VfsRead(F1, R1.data(), R1.size(), 0) : -1, static_cast<ssize_t>(Bsa.size()));
        if (F1) VfsRelease(F1);
        CHECK(R1 == Bsa);
        for (int I = 0; I < 600 && CodedCache::BackgroundBusy(); ++I) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(!CodedCache::BackgroundBusy());
        CHECK(fs::exists(Dir / "cache5" / ("QmRecord.QmContent." + DescCid + ".vgcr")));
        ordered_json L2 = SpecOf(true);
        CHECK_EQ(CodedCache::UsePlainRecords(L2, Dir / "cache5", false, false), 1u);
        CHECK_EQ(L2["layers"][1].value("source", std::string()), (Dir / "cache5" / ("QmRecord.QmContent." + DescCid + ".vgcr")).string());
    }
    fs::remove_all(Dir);
}

// A CODED layer (MetaPackageFormat 04): the shipped file appears by its NAME, rebuilt bit-exact from its content and
// record through the description — data the layer carries inline (its DESCRIPTION), carried into the mount spec whole —
// and the content (named by CID) is bytes only, never a file of the game. A CODED layer without a description that
// reads (a CID, as the old form had, or one that does not read) is refused where nodes are checked, and a node holds no
// DESCRIPTION of its own. Teeth: show the content as a file; drop the text on the way to the spec; skip the check.
TEST(a_coded_layer_mounts_as_the_shipped_file_bit_exact)
{
    namespace fs = std::filesystem;
    const fs::path Pkg = fs::temp_directory_path() / "vg_coded_layer";
    fs::remove_all(Pkg); fs::create_directories(Pkg);
    //a raw deflate stream of one final stored block: its description decodes it, and codes it back
    std::vector<uint8_t> Data(3000);
    for (size_t I = 0; I < Data.size(); ++I) Data[I] = static_cast<uint8_t>((I * 7) ^ (I >> 3));
    std::vector<uint8_t> Shipped = { 0x01, 3000 & 0xFF, 3000 >> 8, static_cast<uint8_t>(~3000 & 0xFF), static_cast<uint8_t>((~3000 >> 8) & 0xFF) };
    Shipped.insert(Shipped.end(), Data.begin(), Data.end());
    const coding::Description Desc = coding::DeflateDescription();
    std::vector<uint8_t> Content, Record;
    std::string Err;
    CHECK(coding::Mint(Desc, Shipped.data(), Shipped.size(), 0, 1u << 20, 1024, Content, Record, Err));
    const auto Put = [&](const char *Name, const std::vector<uint8_t> &B) { std::ofstream(Pkg / Name, std::ios::binary).write(reinterpret_cast<const char *>(B.data()), static_cast<std::streamsize>(B.size())); };
    const auto DescBytes = coding::Serialize(Desc);
    const ordered_json DescJ = ordered_json::parse(DescBytes.begin(), DescBytes.end());
    Put("a.bin.content", Content);
    Put("a.bin.vgcr", Record);
    const auto Layers = [&]() {
        ordered_json L = ordered_json::array();
        L.push_back({{"FILE", "a.bin.content"}, {"SOURCE", "QmContent"}, {"TARGET", "FILES/C:/g"}});
        L.push_back({{"CODED", "a.bin.vgcr"}, {"SOURCE", "QmRecord"}, {"NAME", "a.bin"}, {"DESCRIPTION", DescJ},
                     {"BASE_SOURCES", ordered_json::array({"QmContent"})}, {"TARGET", "FILES/C:/g"}});
        L.push_back({{"EXEC", ordered_json::object({ {"Game v1.0", {{"HOST", "win32"}, {"EXE", "C:/g/a.exe"}, {"TILE", {{"UID", "1"}, {"TITLE", "Game"}}}}} })}});
        return L;
    };
    NodeIndex Idx;
    Add(Idx, {{"CID", "end"}, {"LABEL", "end"}, {"VARIANT", "Windows"}, {"LAYERS", Layers()}}, Pkg.string());
    ManifestModel::DeriveFacts(Idx);
    CHECK(Idx.Find("end") && Idx.Find("end")->LowerError.empty());
    const Fold::Library Lib = ManifestModel::LibraryOf(Idx);
    const LaunchTree L = LaunchTree::Of(Fold::Resolve(Lib, "end"));
    for (const auto &Pr : L.T.problems) std::cerr << "  coded problem: " << Pr << "\n";
    CHECK(L.T.problems.empty());
    int Coded = -1, Shown = 0;
    for (size_t I = 0; I < L.S.layers.size(); ++I)
    {
        if (L.S.layers[I].type == LayerType::Coded) Coded = static_cast<int>(I);
        else if (!L.S.layers[I].bytesOnly) ++Shown;
    }
    CHECK(Coded >= 0);
    CHECK_EQ(Shown, 0);                                                  // the content is bytes only
    if (Coded >= 0)
    {
        coding::Description Back; std::string Why;
        CHECK(coding::Read(L.S.layers[static_cast<size_t>(Coded)].description, Back, Why));   // the layer's text, whole
        CHECK(coding::Serialize(Back) == DescBytes);
    }
    //read through VidyaGodFS, in-process: the game sees a.bin, exactly the shipped bytes, and nothing else
    VfsState S;
    CHECK(S.Init(L.S, Err));
    OpenFile *F = nullptr;
    CHECK_EQ(VfsOpen(S, "C:/g/a.bin", 0, F), 0);
    std::vector<uint8_t> Got(Shipped.size() + 16);
    ssize_t N = F ? VfsRead(F, Got.data(), Got.size(), 0) : -1;
    if (F) VfsRelease(F);
    CHECK_EQ(N, static_cast<ssize_t>(Shipped.size()));
    Got.resize(N > 0 ? static_cast<size_t>(N) : 0);
    CHECK(Got == Shipped);
    OpenFile *G = nullptr;
    CHECK(VfsOpen(S, "C:/g/a.bin.content", 0, G) < 0);
    //the next build's content as a DELTA over this build's (the dedup chapter 22 measures): the delta's rebuild is the
    //coded stream's base, bytes only, never an archive the game sees
    //(the last build: its own stream over its own content, as a real chain holds it — which names prev.content)
    std::vector<uint8_t> Prev = Content;
    for (size_t I = 100; I < 200 && I < Prev.size(); ++I) Prev[I] ^= 0x5A;
    std::vector<uint8_t> ShippedPrev(Shipped.begin(), Shipped.begin() + 5);
    ShippedPrev.insert(ShippedPrev.end(), Prev.begin(), Prev.end());
    std::vector<uint8_t> ContentPrev, RecordPrev;
    CHECK(coding::Mint(Desc, ShippedPrev.data(), ShippedPrev.size(), 0, 1u << 20, 1024, ContentPrev, RecordPrev, Err));
    CHECK(ContentPrev == Prev);
    Put("prev.content", Prev);
    Put("a.bin.v1.vgcr", RecordPrev);
    const auto Dl = vgdelta::GenerateDelta(Prev.data(), Prev.size(), Content.data(), Content.size());
    CHECK(!Dl.empty());
    Put("a.bin.vgdelta", Dl);
    {
        ordered_json L2 = ordered_json::array({
            {{"FILE", "prev.content"}, {"SOURCE", "QmPrev"}, {"TARGET", "FILES/C:/g"}},
            {{"CODED", "a.bin.v1.vgcr"}, {"SOURCE", "QmRecordPrev"}, {"NAME", "a.bin"}, {"DESCRIPTION", DescJ},
             {"BASE_SOURCES", ordered_json::array({"QmPrev"})}, {"TARGET", "FILES/C:/g"}},
            {{"DELTA", "a.bin.vgdelta"}, {"SOURCE", "QmContent2"}, {"BASE_SOURCES", ordered_json::array({"QmPrev"})}, {"TARGET", "FILES/C:/g"}},
            {{"CODED", "a.bin.vgcr"}, {"SOURCE", "QmRecord"}, {"NAME", "a.bin"}, {"DESCRIPTION", DescJ},
             {"BASE_SOURCES", ordered_json::array({"QmContent2"})}, {"TARGET", "FILES/C:/g"}},
            {{"EXEC", ordered_json::object({ {"Game v1.1", {{"HOST", "win32"}, {"EXE", "C:/g/a.exe"}, {"TILE", {{"UID", "1"}, {"TITLE", "Game"}}}}} })}} });
        NodeIndex Idx2;
        Add(Idx2, {{"CID", "next"}, {"LABEL", "next"}, {"VARIANT", "Windows"}, {"LAYERS", L2}}, Pkg.string());
        ManifestModel::DeriveFacts(Idx2);
        const LaunchTree L3 = LaunchTree::Of(Fold::Resolve(ManifestModel::LibraryOf(Idx2), "next"));
        CHECK(L3.T.problems.empty());
        VfsState S2;
        CHECK(S2.Init(L3.S, Err));
        OpenFile *H = nullptr;
        CHECK_EQ(VfsOpen(S2, "C:/g/a.bin", 0, H), 0);
        std::vector<uint8_t> Got2(Shipped.size() + 16);
        const ssize_t N2 = H ? VfsRead(H, Got2.data(), Got2.size(), 0) : -1;
        if (H) VfsRelease(H);
        CHECK_EQ(N2, static_cast<ssize_t>(Shipped.size()));
        Got2.resize(N2 > 0 ? static_cast<size_t>(N2) : 0);
        CHECK(Got2 == Shipped);
        CHECK(VfsOpen(S2, "C:/g/prev.content", 0, H) < 0);                  // the last build's content: bytes only
    }
    //a stream inside a stream (a coded layer whose content is another coded layer's shipped bytes), the inner one read
    //only for its bytes: it brings its own content and description, and neither of them, nor it, shows
    {
        std::vector<uint8_t> Outer = { 0x01, static_cast<uint8_t>(Shipped.size() & 0xFF), static_cast<uint8_t>(Shipped.size() >> 8),
                                       static_cast<uint8_t>(~Shipped.size() & 0xFF), static_cast<uint8_t>((~Shipped.size() >> 8) & 0xFF) };
        Outer.insert(Outer.end(), Shipped.begin(), Shipped.end());
        std::vector<uint8_t> ContentO, RecordO;
        CHECK(coding::Mint(Desc, Outer.data(), Outer.size(), 0, 1u << 20, 1024, ContentO, RecordO, Err));
        CHECK(ContentO == Shipped);
        Put("outer.vgcr", RecordO);
        ordered_json L4 = ordered_json::array({
            {{"FILE", "a.bin.content"}, {"SOURCE", "QmContent"}, {"TARGET", "FILES/C:/g"}},
            {{"CODED", "a.bin.vgcr"}, {"SOURCE", "QmRecord"}, {"NAME", "inner.bin"}, {"DESCRIPTION", DescJ},
             {"BASE_SOURCES", ordered_json::array({"QmContent"})}, {"TARGET", "FILES/C:/g"}},
            {{"CODED", "outer.vgcr"}, {"SOURCE", "QmOuter"}, {"NAME", "outer.bin"}, {"DESCRIPTION", DescJ},
             {"BASE_SOURCES", ordered_json::array({"QmRecord"})}, {"TARGET", "FILES/C:/g"}},
            {{"EXEC", ordered_json::object({ {"Game v2", {{"HOST", "win32"}, {"EXE", "C:/g/a.exe"}, {"TILE", {{"UID", "1"}, {"TITLE", "Game"}}}}} })}} });
        NodeIndex Idx4;
        Add(Idx4, {{"CID", "nested"}, {"LABEL", "nested"}, {"VARIANT", "Windows"}, {"LAYERS", L4}}, Pkg.string());
        ManifestModel::DeriveFacts(Idx4);
        const LaunchTree L5 = LaunchTree::Of(Fold::Resolve(ManifestModel::LibraryOf(Idx4), "nested"));
        for (const auto &Pr : L5.T.problems) std::cerr << "  nested problem: " << Pr << "\n";
        CHECK(L5.T.problems.empty());
        VfsState S5;
        CHECK(S5.Init(L5.S, Err));
        OpenFile *H = nullptr;
        CHECK_EQ(VfsOpen(S5, "C:/g/outer.bin", 0, H), 0);
        std::vector<uint8_t> Got5(Outer.size() + 16);
        const ssize_t N5 = H ? VfsRead(H, Got5.data(), Got5.size(), 0) : -1;
        if (H) VfsRelease(H);
        Got5.resize(N5 > 0 ? static_cast<size_t>(N5) : 0);
        CHECK(Got5 == Outer);
        CHECK(VfsOpen(S5, "C:/g/inner.bin", 0, H) < 0);
        CHECK(VfsOpen(S5, "C:/g/a.bin.content", 0, H) < 0);
    }
    //a CODED layer whose DESCRIPTION is a CID (the old form), none, or one that does not read: refused where nodes are
    //checked; and a node has no DESCRIPTION of its own
    {
        const auto With = [&](const ordered_json &D) {
            ordered_json C = {{"CODED", "a.bin.vgcr"}, {"SOURCE", "QmRecord"}, {"NAME", "a.bin"}, {"BASE_SOURCES", ordered_json::array({"QmContent"})}, {"TARGET", "FILES/C:/g"}};
            if (!D.is_null()) C["DESCRIPTION"] = D;
            return NodeLower::CheckNode({{"LABEL", "n"}, {"LAYERS", ordered_json::array({C})}}, "n", "n"); };
        CHECK(With(DescJ).empty());
        CHECK(With("QmDesc").find("CODED needs DESCRIPTION") != std::string::npos);
        CHECK(With(ordered_json()).find("CODED needs DESCRIPTION") != std::string::npos);
        CHECK(With({{"NAME", "x"}}).find("CODED DESCRIPTION") != std::string::npos);
        CHECK(NodeLower::CheckNode({{"LABEL", "d"}, {"DESCRIPTION", DescJ}, {"LAYERS", ordered_json::array()}}, "d", "d").find("unknown field 'DESCRIPTION'") != std::string::npos);
    }
    fs::remove_all(Pkg);
}

// An EDIT beneath a layer read only for its bytes (a per-file chain's .content delta, read only by a coded stream) is not
// "beneath a layer that replaces its file": that layer shows nothing; nor is a coded stream, which is one file, its NAME
// (Skyrim SE 489832, 2026-11-28). Teeth: count a bytes-only layer, or a coded stream, as covering its whole TARGET.
TEST(a_bytes_only_layer_replaces_no_file)
{
    NodeIndex Idx;
    const ordered_json Desc = { {"NAME", "d"}, {"ISA", 6}, {"CODER", "BITS"}, {"ENTRY", "@s"}, {"CODE", ordered_json::array({"@s", "end"})} };
    Add(Idx, { {"CID", "b1"}, {"LABEL", "b1"}, {"VARIANT", "1"}, {"LAYERS", ordered_json::array({
        {{"FILE", "Patch.bsa"}, {"SOURCE", "QmPatch"}, {"TARGET", "FILES/C:/g/Data"}},
        {{"EDIT", ordered_json::array({ {{"MODE", "Delete"}} })}, {"TARGET", "FILES/C:/g/Data/Patch.bsa"}},
        {{"FILE", "i.content"}, {"SOURCE", "QmC1"}, {"TARGET", "FILES/C:/g/Data"}},
        {{"DELTA", "i2.content.vgdelta"}, {"SOURCE", "QmC2"}, {"BASE_SOURCES", ordered_json::array({"QmC1"})}, {"TARGET", "FILES/C:/g/Data"}},
        {{"CODED", "i.vgcr"}, {"SOURCE", "QmRec"}, {"NAME", "Interface.bsa"}, {"DESCRIPTION", Desc}, {"BASE_SOURCES", ordered_json::array({"QmC2"})}, {"TARGET", "FILES/C:/g/Data"}},
        {{"EXEC", {{"Play", {{"HOST", "win32"}, {"EXE", "C:/g/g.exe"}, {"TILE", {{"UID", "1"}, {"TITLE", "G"}}}, {"RECOMMENDED", true}}}}}} })} });
    ManifestModel::DeriveFacts(Idx);
    CHECK(!AnyContains(Errors(Idx), "lies beneath"));
}
