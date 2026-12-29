// NodeLower — the schema FRONT-END (generation 6). It checks a node's vocabulary and lowers each typed layer into the
// engine's ops, so it is the single place the on-disk format meets the engine. The lowering is the ONLY code that
// reads most payload keys, so anything it forgets is invisible everywhere else — the node parses, validates and
// launches, and one layer just quietly never happens. So these tests assert the MAPPING, field by field, per type,
// and that hostile, type-confused input is refused rather than thrown on (a node file arrives from a peer).

#include "vgtest.h"
#include <algorithm>
#include <chrono>
#include "nodelower.h"
#include "fold.h"
#include "manifestmodel.h"
#include "keynames.h"

using ordered_json = nlohmann::ordered_json;

namespace {

ordered_json Node1(const ordered_json &Layer) { return { {"LABEL", "n"}, {"LAYERS", ordered_json::array({ Layer })} }; }
ordered_json Lower(const ordered_json &Layer) { return NodeLower::LowerNode(Node1(Layer), "n"); }
bool Refused(const ordered_json &Layer) { return !NodeLower::CheckNode(Node1(Layer), "n").empty(); }

} // namespace

TEST(lower_content_maps_the_type_key_and_carries_placement)
{
    const char *Kinds[][2] = { {"ZIP", "VFSZipLayer"}, {"DELTA", "VFSDeltaLayer"}, {"FILE", "VFSFileLayer"} };
    for (const auto &K : Kinds)
    {
        ordered_json In = { {K[0], "p.bin"}, {"TARGET", "FILES/%GameDir%"}, {"SOURCE", "Qm9"}, {"SIZE", 12}, {"WHEN", "%m%==1"} };
        if (std::string(K[0]) == "DELTA") In["BASE_SOURCES"] = ordered_json::array({ "Qm8" });
        const ordered_json L = Lower(In);
        if (L.empty()) { CHECK(!L.empty()); continue; }
        CHECK_EQ(L.size(), (size_t)1);
        CHECK_EQ(L[0]["TYPE"].get<std::string>(), std::string(K[1]));
        CHECK_EQ(L[0]["PATH"].get<std::string>(), std::string("p.bin"));
        CHECK_EQ(L[0]["TARGET"].get<std::string>(), std::string("%GameDir%"));   // the FILES namespace is the address, not the path
        CHECK_EQ(L[0]["SOURCE"]["TYPE"].get<std::string>(), std::string("ipfs"));
        CHECK_EQ(L[0]["SOURCE"]["CID"].get<std::string>(), std::string("Qm9"));
        CHECK_EQ(L[0]["SOURCE"]["SIZE"].get<int>(), 12);
        CHECK(!L[0].contains("SUBMOUNTS"));                                   // only a TAKE submounts (LowerPlan)
        CHECK_EQ(L[0]["WHEN"].get<std::string>(), std::string("%m%==1"));
    }
    //A DIR is a host directory: it lowers with its placement, and has no SOURCE to fetch.
    const ordered_json D = Lower({ {"DIR", "%DefaultPfxDir%"}, {"TARGET", "FILES/pfx"} });
    CHECK(D.size() == 1 && D[0]["TYPE"] == "VFSDirLayer" && D[0]["TARGET"] == "pfx");
    CHECK(Refused({ {"DIR", "d"}, {"SOURCE", "Qm9"} }));
    //No TARGET is the mount root: no TARGET key, not an empty one.
    CHECK(!Lower({ {"ZIP", "p.zip"} })[0].contains("TARGET"));
    CHECK(!Lower({ {"ZIP", "p.zip"}, {"TARGET", "FILES"} })[0].contains("TARGET"));
}

TEST(lower_edit_splits_text_and_binary_ops_onto_the_target_file)
{
    const ordered_json L = Lower({ {"EDIT", ordered_json::array({
            {{"MODE", "ConfigWrite"}, {"SECTION", "[D]"}, {"KEY", "W"}, {"VALUE", "%ScreenWidth%"}},
            {{"MODE", "Replace"}, {"OFFSET", "0x10"}, {"EXPECT", "00"}, {"REPLACE", "01"}},
            {{"MODE", "AppendLine"}, {"VALUE", "x"}} })},
        {"TARGET", "FILES/%GameDir%/a.bin"}, {"WHEN", "%w%==1"} });
    CHECK_EQ(L.size(), (size_t)3);
    CHECK_EQ(L[0]["TYPE"].get<std::string>(), std::string("FileEdit"));
    CHECK_EQ(L[0]["SECTION"].get<std::string>(), std::string("[D]"));
    CHECK_EQ(L[0]["KEY"].get<std::string>(), std::string("W"));
    CHECK_EQ(L[1]["TYPE"].get<std::string>(), std::string("BinaryPatch"));
    CHECK_EQ(L[1]["EXPECT"].get<std::string>(), std::string("00"));
    CHECK_EQ(L[2]["TYPE"].get<std::string>(), std::string("FileEdit"));
    for (const auto &O : L)
    {
        CHECK_EQ(O["FILE"].get<std::string>(), std::string("%GameDir%/a.bin"));
        CHECK_EQ(O["WHEN"].get<std::string>(), std::string("%w%==1"));        // the layer's WHEN reaches every op
    }
}

TEST(lower_reg_flattens_the_hive_tree_per_architecture)
{
    const ordered_json L = Lower({ {"REG", {{"HKCU\\Software\\A", {{"k", "v"}}}, {"HKCU\\Software\\A\\Sub", {{"k2", "v2"}}}, {"HKCU\\Software\\Empty", ordered_json::object()}}},
                                   {"ARCH", ordered_json::array({"32", "64"})} });
    int A = 0, Sub = 0, Empty = 0;
    for (const auto &R : L)
    {
        CHECK_EQ(R["TYPE"].get<std::string>(), std::string("RegEdit"));
        const std::string P = R["REGPATH"].get<std::string>();
        if (P == "HKCU\\Software\\A")          { ++A;     CHECK_EQ(R["KEYVALUES"]["k"].get<std::string>(), std::string("v")); }
        if (P == "HKCU\\Software\\A\\Sub")     { ++Sub;   CHECK_EQ(R["KEYVALUES"]["k2"].get<std::string>(), std::string("v2")); }
        if (P == "HKCU\\Software\\Empty")      { ++Empty; CHECK(R["KEYVALUES"].empty()); }   // an empty key is created
    }
    CHECK_EQ(A, 2); CHECK_EQ(Sub, 2); CHECK_EQ(Empty, 2);                  // one per architecture view
}

TEST(lower_dll_vars_and_keep)
{
    const ordered_json D = Lower({ {"DLL", {{"d3d8", "n,b"}, {"ddraw", ""}, {"gone", nullptr}}} });
    CHECK_EQ(D.size(), (size_t)2);                                         // null = a delete in the fold, not an op here
    CHECK_EQ(D[0]["DLLOVERRIDE"].get<std::string>(), std::string("d3d8=n,b"));
    CHECK_EQ(D[1]["DLLOVERRIDE"].get<std::string>(), std::string("ddraw="));   // an empty order is preserved

    const ordered_json V = Lower({ {"VARS", {{"K", {{"DEFAULT", "1"}, {"COMMENT", "c"}, {"WHEN", "%x%==1"},
                                                    {"UI", {{"LABEL", "Knob"}, {"CONTROL", "bool"}}}}}}} });
    CHECK_EQ(V[0]["TYPE"].get<std::string>(), std::string("CustomVar"));
    CHECK_EQ(V[0]["KEY"].get<std::string>(), std::string("K"));
    CHECK_EQ(V[0]["DEFAULT"].get<std::string>(), std::string("1"));
    CHECK_EQ(V[0]["WHEN"].get<std::string>(), std::string("%x%==1"));     // a declaration's WHEN gates its value
    CHECK_EQ(V[0]["UI"]["CONTROL"].get<std::string>(), std::string("bool"));

    const ordered_json K = Lower({ {"KEEP", {{"FILES/%UserProfile%/Saves/", {{"NAME", "Saves"}, {"CLOUD", false}}},
                                            {"FILES/%UserProfile%/Saves/cfg.ini", false},
                                            {"REG/HKCU\\Software\\Game", true}}} });
    CHECK_EQ(K.size(), (size_t)2);                                         // a KEEP false persists nothing
    CHECK_EQ(K[0]["SCOPE"].get<std::string>(), std::string("file"));
    CHECK_EQ(K[0]["PATH"].get<std::string>(), std::string("%UserProfile%/Saves/"));
    CHECK_EQ(K[0]["TARGET"].get<std::string>(), std::string("Saves"));
    CHECK(!K[0]["CLOUD"].get<bool>());
    CHECK_EQ(K[1]["SCOPE"].get<std::string>(), std::string("registry"));
    CHECK_EQ(K[1]["PATH"].get<std::string>(), std::string("HKCU\\Software\\Game"));
}

// A registry key in HKLM\Software is a different key for a 32-bit program (under Wow6432Node), so a KEEP of one names
// its view (ARCH), one DeclarePersist per view; without ARCH it is refused (NFSU2's settings were never captured: the
// capture looked in the 64-bit view). HKCU is shared by both, so it needs none. A take-back judges by address alone.
TEST(a_kept_hklm_key_names_the_programs_bitness)
{
    const ordered_json K = Lower({ {"KEEP", {{"REG/HKLM\\Software\\EA GAMES\\NFSU2", {{"ARCH", {"32", "64"}}, {"CLOUD", false}}}}} });
    CHECK_EQ(K.size(), (size_t)2);
    CHECK_EQ(K[0]["ARCHITECTURE"].get<std::string>(), std::string("32"));
    CHECK_EQ(K[1]["ARCHITECTURE"].get<std::string>(), std::string("64"));
    CHECK_EQ(K[0]["PATH"].get<std::string>(), std::string("HKLM\\Software\\EA GAMES\\NFSU2"));
    CHECK(!K[0]["CLOUD"].get<bool>());

    CHECK(!Refused({ {"KEEP", {{"REG/HKLM\\Software\\X", {{"ARCH", {"32"}}}}}} }));
    CHECK(!Refused({ {"KEEP", {{"REG/HKCU\\Software\\X", true}}} }));
    CHECK(!Refused({ {"KEEP", {{"REG/HKCU\\Software\\X", {{"ARCH", {"32"}}}}}} }));
    CHECK(!Refused({ {"KEEP", {{"REG/HKLM\\Software\\X#Volume", false}}} }));           // a value of the key, taken back
    CHECK(Refused({ {"KEEP", {{"REG/HKCU\\Software\\X#Volume", true}}} }));             // ...never kept alone
    CHECK(Refused({ {"KEEP", {{"REG/HKLM\\Software\\X", true}}} }));
    CHECK(Refused({ {"KEEP", {{"REG/hkey_local_machine\\SOFTWARE\\X", {{"CLOUD", false}}}}} }));
    CHECK(Refused({ {"KEEP", {{"REG/HKLM\\Software", true}}} }));
    CHECK(Refused({ {"KEEP", {{"REG/HKLM\\Software\\X", {{"ARCH", ordered_json::array()}}}}} }));
    CHECK(Refused({ {"KEEP", {{"REG/HKLM\\Software\\X", {{"ARCH", {"86"}}}}}} }));
    CHECK(Refused({ {"KEEP", {{"REG/HKLM\\Software\\X", {{"ARCH", "32"}}}}} }));
    CHECK(Refused({ {"KEEP", {{"REG/HKLM\\Software\\X", {{"ARCH", {"32", "32"}}}}}} }));
    CHECK(Refused({ {"KEEP", {{"FILES/%GameDir%/x.cfg", {{"ARCH", {"32"}}}}}} }));
    CHECK(Refused({ {"KEEP", {{"REG/HKLM\\\\Software\\X", {{"ARCH", {"32"}}}}}} }));   // an empty key name
    CHECK(Refused({ {"KEEP", {{"REG/HKLM/Software/X", {{"ARCH", {"32"}}}}}} }));         // '/' is no separator: no such hive
    CHECK(Refused({ {"KEEP", {{"REG/HKLM\\Software\\Wow6432Node\\X", {{"ARCH", {"32"}}}}}} }));   // ARCH places the view
    CHECK(Refused({ {"KEEP", {{"REG/HKCU\\Software\\Wow6432Node\\X", false}}} }));
}

TEST(check_accepts_key_options_holding_a_key_name_unbound_or_computed)
{
    for (const char *Def : { "w", "left shift", "keypad 0", "mouse left", "pad a", "pad right trigger", "", "%other_key%" })
        CHECK(!Refused({ {"VARS", {{"K", {{"DEFAULT", Def}, {"UI", {{"CONTROL", "key"}, {"SECTION", "Input"}}}}}}} }));
    CHECK(!Refused({ {"VARS", {{"T", {{"MAP", {{"keypad 0", "[0]"}, {"", "none"}}}, {"ELSE", ""}, {"WHEN", "%x%==1"}}}}} }));
    for (const char *Ctl : { "bool", "int", "float", "text", "enum", "secret", "key" })
        CHECK(!Refused({ {"VARS", {{"K", {{"UI", {{"CONTROL", Ctl}}}}}}} }));
}

// A key held with modifiers is one name: "ctrl+alt+shift+meta+<key>", modifiers side-less, in that order, each once,
// on a keyboard key or a mouse button. A pad's button and a modifier's own key take none; a modifier pressed alone keeps
// its side. Combine spells what the capture saw; a DEFAULT may be a combination. Teeth: accept modifiers in any order
// ("shift+ctrl+a" passes); accept a pad name after modifiers; Combine in bit order other than ctrl, alt, shift, meta.
TEST(a_key_held_with_modifiers_is_one_name)
{
    for (const char *V : { "shift+1", "ctrl+a", "alt+b", "ctrl+shift+f", "ctrl+alt+shift+meta+f9", "shift+keypad plus",
                           "ctrl+mouse left", "alt+mouse wheel up", "meta+page down" })
    {
        CHECK(KeyNames::IsValue(V));
        CHECK(!Refused({ {"VARS", {{"K", {{"DEFAULT", V}, {"UI", {{"CONTROL", "key"}, {"SECTION", "Input"}}}}}}} }));
    }
    for (const char *V : { "shift+ctrl+a", "ctrl+ctrl+a", "control+a", "ctrl+", "+a", "ctrl+pad a", "shift+left ctrl",
                           "ctrl+shift", "ctrl+bogus", "Shift+1", "ctrl-a", "shift+1+2" })
    {
        CHECK(!KeyNames::IsValue(V));
        CHECK(Refused({ {"VARS", {{"K", {{"DEFAULT", V}, {"UI", {{"CONTROL", "key"}, {"SECTION", "Input"}}}}}}} }));
    }
    using namespace KeyNames;
    CHECK_EQ(Combine(Shift | Ctrl, "f"), std::string("ctrl+shift+f"));
    CHECK_EQ(Combine(Meta | Shift | Alt | Ctrl, "f9"), std::string("ctrl+alt+shift+meta+f9"));
    CHECK_EQ(Combine(Alt, "mouse right"), std::string("alt+mouse right"));
    CHECK_EQ(Combine(0, "a"), std::string("a"));
    CHECK_EQ(Combine(Shift, "pad a"), std::string("pad a"));                    // a pad's button takes no modifier
    CHECK_EQ(Combine(Shift | Ctrl, "left shift"), std::string("left shift"));   // nor does a modifier's own key
    CHECK(IsModifier("right meta") && !IsModifier("menu"));
}

TEST(lower_facts_and_refs_lower_to_no_op)
{
    for (const ordered_json &L : { ordered_json{ {"NODE", "x"} }, ordered_json{ {"INTO", ordered_json::array({"x"})} },
                                   ordered_json{ {"NODE", "x"}, {"TAKE", ordered_json::array({   // distinct landings; contents merge
                                       "FILES/a/", "FILES/b/", "REG", "FILES/a/x.dll", "FILES/b/y.dll",
                                       ordered_json::array({"FILES/c/x.dll", "z.dll"}) })} },
                                   ordered_json{ {"ENV", {{"A", "1"}}} },
                                   ordered_json{ {"EXEC", ordered_json::object({ {"Play", {{"HOST", "win32"}}} })} },
                                   ordered_json{ {"EXEC", ordered_json::object({ {"run", {{"GUEST_ROOTS", {{"%GameDir%", "c:\\g"}}},  // drives: any case
                                                                                 {"DRIVES", {{"C:", "pfx/drive_c"}}}}} })} } })
    {
        CHECK(!Refused(L));
        CHECK(Lower(L).empty());
    }
}

TEST(lower_entry_splits_a_game_entry_from_a_runner_entry)
{
    const ordered_json G = NodeLower::LowerEntry({ {"HOST", "win32"}, {"EXE", "%GameDir%/g.exe"},
                                                  {"ARGS", ordered_json::array({"-w"})}, {"WORKDIR", "%GameDir%"} }, "Play");
    CHECK_EQ(G["LABEL"].get<std::string>(), std::string("Play"));                  // the key it is under
    CHECK_EQ(G["PLATFORM"].get<std::string>(), std::string("win32"));
    CHECK_EQ(G["CONTENTPATH"].get<std::string>(), std::string("%GameDir%/g.exe"));
    CHECK_EQ(G["EXEARGS"][0].get<std::string>(), std::string("-w"));
    CHECK_EQ(G["WORKDIR"].get<std::string>(), std::string("%GameDir%"));
    CHECK(!G.contains("GUEST"));
    const ordered_json R = NodeLower::LowerEntry({ {"HOST", "linux64"}, {"GUEST", ordered_json::array({"win32"})},
                                                  {"EXE", "%RunnerMount%/proton"}, {"CONTENT_ROOT", "pfx/drive_c/%PackageUID%"},
                                                  {"PREFIX_GENERATE", true}, {"GUEST_ROOTS", {{"%GameDir%", "C:\\%PackageUID%"}}},
                                                  {"DRIVES", {{"C:", "%PrefixRoot%/drive_c"}}} }, "run");
    CHECK_EQ(R["HOST"].get<std::string>(), std::string("linux64"));
    CHECK_EQ(R["EXECUTABLE"].get<std::string>(), std::string("%RunnerMount%/proton"));
    CHECK(R["ARGS"].is_array() && R["ARGS"].empty());
    CHECK(R["PREFIX_GENERATE"].get<bool>());
    CHECK_EQ(R["GUEST_ROOTS"]["%GameDir%"].get<std::string>(), std::string("C:\\%PackageUID%"));
    CHECK_EQ(R["DRIVES"]["C:"].get<std::string>(), std::string("%PrefixRoot%/drive_c"));
    CHECK_EQ(R["CONTENT_ROOT"].get<std::string>(), std::string("pfx/drive_c/%PackageUID%"));
}

TEST(check_refuses_type_confused_payloads_instead_of_throwing)
{
    const std::vector<ordered_json> Hostile = {
        { {"ZIP", 5} }, { {"ZIP", "x"}, {"SOURCE", {{"CID", 5}}} }, { {"ZIP", "x"}, {"SIZE", "big"} },
        { {"ZIP", "x"}, {"SUBMOUNTS", "a:b"} }, { {"ZIP", "x"}, {"WHEN", 1} }, { {"ZIP", "x"}, {"TARGET", 7} },
        { {"NODE", 5} }, { {"NODE", "x"}, {"TAKE", "FILES"} }, { {"NODE", "x"}, {"TAKE", ordered_json::array({ ordered_json::array({"a"}) })} },
        { {"EDIT", "x"}, {"TARGET", "FILES/f"} }, { {"EDIT", ordered_json::array({ {{"MODE", 1}} })}, {"TARGET", "FILES/f"} },
        { {"REG", "x"} }, { {"REG", ordered_json::object()}, {"ARCH", "32"} }, { {"REG", ordered_json::object()}, {"ARCH", ordered_json::array({"16"})} },
        { {"REG", ordered_json::object()} }, { {"REG", ordered_json::object()}, {"ARCH", ordered_json::array()} },     // ARCH is mandatory
        { {"REG", {{"HKLM\\Software\\Wow6432Node\\A", ordered_json::object()}}}, {"ARCH", ordered_json::array({"32"})} },
        { {"VARS", {{"K", "not-an-object"}}} }, { {"VARS", {{"K", {{"DEFAULT", 3}}}}} }, { {"VARS", {{"K", {{"UI", "x"}}}}} },
        { {"VARS", {{"K", {{"UI", {{"CONTROL", "slider"}}}}}}} },                                   // no such control
        { {"VARS", {{"K", {{"DEFAULT", "shift"}, {"UI", {{"CONTROL", "key"}}}}}}} },                 // not a key name
        { {"VARS", {{"T", {{"MAP", "enter=return"}}}}} },                                         // a MAP is an object
        { {"VARS", {{"T", {{"MAP", {{"enter", 13}}}}}}} },                                         // of strings
        { {"VARS", {{"T", {{"MAP", {{"a", "A"}}}, {"UI", {{"CONTROL", "text"}}}}}}} },               // a table is no option
        { {"VARS", {{"T", {{"MAP", {{"a", "A"}}}, {"ELSE", 0}}}}} },
        { {"VARS", {{"T", {{"DEFAULT", "1"}, {"ELSE", "x"}}}}} },                                  // ELSE belongs to a table
        { {"ENV", {{"A", 1}}} }, { {"DLL", ordered_json::array()} }, { {"DLL", {{"", "n,b"}}} }, { {"ENV", {{"", "1"}}} },
        { {"EXEC", ordered_json::object({ {"", {{"HOST", "win32"}}} })} },                                      // an empty label
        { {"EXEC", ordered_json::object({ {"Elf Bowling 1/7", {{"HOST", "win32"}}} })} },                       // '/' splits the address
        { {"EXEC", ordered_json::object({ {"Play", {{"LABEL", "Play"}, {"HOST", "win32"}}} })} },               // LABEL: the key's
        { {"EXEC", ordered_json::array({ {{"LABEL", "Play"}, {"HOST", "win32"}} })} },                         // a list
        { {"EXEC", ordered_json::object({ {"Play", {{"RECOMMENDED", "yes"}}} })} },
        { {"REG", {{"HKLM\\Software\\A", {{"v", {{"nested", "x"}}}}}}}, {"ARCH", ordered_json::array({"32"})} },   // values are data
        { {"REG", {{"Software\\A", ordered_json::object()}}}, {"ARCH", ordered_json::array({"32"})} },            // no hive
        { {"REG", {{"HKLM\\\\A", ordered_json::object()}}}, {"ARCH", ordered_json::array({"32"})} },             // an empty key name
        { {"REG", {{"HKLM\\A", "x"}}}, {"ARCH", ordered_json::array({"32"})} },
        { {"REG", ordered_json::object()}, {"ARCH", ordered_json::array({"32"})}, {"KEY", ""} },
        { {"INTO", ordered_json::array({"x"})}, {"RECOMMENDED", "yes"} },
        { {"EXEC", ordered_json::object({ {"P", {{"ARGS", ordered_json::array({1})}}} })} },
        { {"EXEC", ordered_json::object({ {"P", {{"TILE", "x"}}} })} },
        { {"EXEC", ordered_json::object({ {"P", {{"TILE", {{"UID", 802}}}}} })} },
        { {"EXEC", ordered_json::object({ {"P", {{"PREFIX_GENERATE", "yes"}}} })} },
        { {"EXEC", ordered_json::object({ {"P", {{"GUEST_ROOTS", {{"C:", "%PrefixRoot%/drive_c"}}}}} })} },  // a drive is not an anchor
        { {"EXEC", ordered_json::object({ {"P", {{"GUEST_ROOTS", {{"%GameDir%", 1}}}}} })} },
        { {"EXEC", ordered_json::object({ {"P", {{"DRIVES", "C:"}}} })} },
        { {"EXEC", ordered_json::object({ {"P", {{"GUEST_ROOTS", {{"%Media%", "E:\\"}}}, {"DRIVES", {{"C:", "pfx/drive_c"}}}}} })} },  // E: unmapped
        { {"EXEC", ordered_json::object({ {"P", {{"GUEST_ROOTS", {{"%GameDir%", "C:\\g"}}}}} })} },                              // no DRIVES
        { {"EXEC", ordered_json::object({ {"P", {{"DRIVES", {{"C:", ordered_json::array()}}}}} })} },
        { {"KEEP", {{"FILES/x", "yes"}}} }, { {"KEEP", {{"VARS/x", true}}} }, { {"KEEP", {{"FILESX/x", true}}} },
        { {"KEEP", {{"REGISTRY/HKCU/x", true}}} }, { {"INTO", ordered_json::array()} }, { {"INTO", ordered_json::array({1})} }, { {"INTO", ordered_json::array({""})} },
        { {"NOT", "x"} }, { {"ANY", ordered_json::array({"x"})} },   // gone from the vocabulary
        { {"ZIP", "x"}, {"EXTRA", 1} },
        //a delta's bases: REQUIRED, a non-empty list of distinct CIDs, and on a delta only
        { {"DELTA", "x"} },
        { {"ZIP", "x"}, {"BASE_SOURCES", ordered_json::array({"Qm1"})} },
        { {"DELTA", "x"}, {"BASE_SOURCES", "Qm1"} },
        { {"DELTA", "x"}, {"BASE_SOURCES", ordered_json::array({1})} },
        { {"DELTA", "x"}, {"BASE_SOURCES", ordered_json::array({""})} },
        { {"DELTA", "x"}, {"BASE_SOURCES", ordered_json::array({"Qm1", "Qm1"})} },
        { {"DELTA", "x"}, {"BASE_TARGETS", ordered_json::array({"FILES/a"})} },
        //two selections landing on one address (the same leaf name, a pair renamed onto a leaf, case aside)
        { {"NODE", "x"}, {"TAKE", ordered_json::array({"FILES/a/d3d8.dll", "FILES/b/D3D8.dll"})} },
        { {"NODE", "x"}, {"TAKE", ordered_json::array({"FILES/a/x.cfg", ordered_json::array({"FILES/b/y.cfg", "x.cfg"})})} },
        { {"NODE", "x"}, {"TAKE", ordered_json::array({ ordered_json::array({"REG/HKCU\\Software\\A", "REG/HKCU\\Software\\B"}) })} },   // no REG renames
    };
    //a null entry deletes an inherited label (a version renaming its entry); Wow6432Node is refused only as
    //Software\Wow6432Node (the 32-bit view the ARCH names), never inside Classes
    CHECK(!Refused(ordered_json{ {"EXEC", ordered_json::object({ {"Play", nullptr} })} }));
    CHECK(!Refused(ordered_json{ {"REG", {{"HKLM\\Software\\Classes\\Wow6432Node\\CLSID\\{X}", ordered_json::object()}}}, {"ARCH", ordered_json::array({"32"})} }));
    //an entry's parts land at their own addresses: two tiles of two entries never collide
    CHECK(!Refused(ordered_json{ {"NODE", "x"}, {"TAKE", ordered_json::array({"EXEC/Reign of Chaos/TILE", "EXEC/The Frozen Throne/TILE"})} }));
    //a delta over nothing (BASE_SOURCES []) is a file stored compressed, not a malformed delta
    CHECK(!Refused(ordered_json{ {"DELTA", "x"}, {"SOURCE", "QmX"}, {"BASE_SOURCES", ordered_json::array()}, {"TARGET", "FILES/a"} }));
    for (const auto &L : Hostile)
    {
        CHECK(Refused(L));
        Node N;
        CHECK(ManifestModel::ParseNode(Node1(L), "f.json", "/b", N));         // indexed with the reason, never thrown
        CHECK(!N.LowerError.empty());
    }
    //And a node that is not an object with a LAYERS list is not a node at all.
    Node N;
    CHECK(!ManifestModel::ParseNode(ordered_json{{"LABEL", "x"}}, "f.json", "/b", N));
    CHECK(!ManifestModel::ParseNode(ordered_json::array(), "f.json", "/b", N));
}

// A node arrives from a peer, and its file names direct DOWNLOADS: an absolute name or a ".." would write outside the
// package (a desktop autostart entry, a shell rc). The vocabulary refuses them — a node that fails lowers to nothing
// and never enters a resolution — while a runtime path anchored at a %VARIABLE% stays legal.
TEST(check_refuses_content_and_cover_names_that_leave_the_package)
{
    for (const char *Bad : { "../x.zip", "a/../../x.zip", "/home/u/.bashrc", "\\\\evil", "C:/x.zip", "c:\\x.zip", "..", "%RunnerMount%/../../etc" })
    {
        CHECK(Refused({ {"ZIP", Bad} }));
        CHECK(Refused({ {"DIR", Bad} }));
    }
    for (const char *Ok : { "x.zip", "sub/x.zip", "%RunnerMount%/extra", "..x.zip", "a..b/c.zip" })
        CHECK(!Refused({ {"ZIP", Ok} }));
    auto Tile = [](const ordered_json &Cover) {
        return ordered_json{ {"EXEC", ordered_json::object({ {"Play", {{"TILE", { {"UID", "1"}, {"COVER", Cover} }}}} })} };
    };
    CHECK(!Refused(Tile({ {"FILE", "cover.png"}, {"SOURCE", "bafkrei"} })));
    CHECK(Refused(Tile({ {"FILE", "../cover.png"} })));
    CHECK(Refused(Tile({ {"FILE", "/tmp/cover.png"} })));
    CHECK(Refused(Tile({ {"FILE", 5} })));
    CHECK(Refused(Tile({ {"FILE", "c.png"}, {"SOURCE", ordered_json::object()} })));
    CHECK(Refused(Tile({ {"SOURCE", "bafkrei"} })));                  // a cover folds whole: it names its own file
}

TEST(check_accepts_a_delta_over_several_bases)
{
    CHECK(!Refused({ {"DELTA", "x.vgdelta"}, {"TARGET", "FILES/%GameDir%"}, {"BASE_SOURCES", ordered_json::array({"Qm1", "Qm2"})} }));
    CHECK(!Refused({ {"DELTA", "x.vgdelta"}, {"BASE_SOURCES", ordered_json::array({"Qm1"})} }));
    const ordered_json L = Lower({ {"DELTA", "x.vgdelta"}, {"TARGET", "FILES/%GameDir%"}, {"BASE_SOURCES", ordered_json::array({"Qm2", "Qm1"})} });
    CHECK(L.size() == 1 && L[0]["BASE_SOURCES"] == ordered_json::array({"Qm2", "Qm1"}));   // as written, in order
}

// A Delete op removes its TARGET and reads nothing else: a VALUE, KEY or byte site on it is a mistake the author meant
// for another mode, refused rather than silently ignored. Teeth: drop the check (the three refusals pass).
TEST(delete_op_takes_only_its_target)
{
    const auto Del = [](const ordered_json &Op) {
        return ordered_json{ {"EDIT", ordered_json::array({ Op })}, {"TARGET", "FILES/%GameDir%/videos/intro.bik"} }; };
    CHECK(!Refused(Del({ {"MODE", "Delete"} })));
    CHECK(!Refused(Del({ {"MODE", "Delete"}, {"COMMENT", "skip the intro"}, {"WHEN", "%skip%==1"} })));
    CHECK(Refused(Del({ {"MODE", "Delete"}, {"VALUE", "x"} })));
    CHECK(Refused(Del({ {"MODE", "Delete"}, {"KEY", "a="} })));
    CHECK(Refused(Del({ {"MODE", "Delete"}, {"OFFSET", "0x10"} })));
    const ordered_json L = Lower(Del({ {"MODE", "Delete"} }));
    CHECK(L.size() == 1 && L[0]["TYPE"] == "FileEdit" && L[0]["FILE"] == "%GameDir%/videos/intro.bik");
}

// IF_EXISTS is a text op's: a boolean, carried to the engine op as written. On a binary op it would be read by nothing
// (the package provides the file it patches), so true there is refused; false is inert anywhere (an unticked editor
// box). Teeth: drop the boolean check (the string passes); drop the binary check (the Poke passes).
TEST(if_exists_is_a_text_ops_boolean)
{
    const auto Ed = [](const ordered_json &Op) {
        return ordered_json{ {"EDIT", ordered_json::array({ Op })}, {"TARGET", "FILES/%GameDir%/Users/Default.prf"} }; };
    const ordered_json Xml = { {"MODE", "XmlSet"}, {"KEY", "/playerprofile/resolution"}, {"VALUE", "%xres%"}, {"IF_EXISTS", true} };
    CHECK(!Refused(Ed(Xml)));
    CHECK(Refused(Ed({ {"MODE", "XmlSet"}, {"KEY", "/a"}, {"VALUE", "1"}, {"IF_EXISTS", "true"} })));
    CHECK(Refused(Ed({ {"MODE", "Poke"}, {"OFFSET", "0x10"}, {"VALUE", "1"}, {"IF_EXISTS", true} })));
    CHECK(!Refused(Ed({ {"MODE", "Poke"}, {"OFFSET", "0x10"}, {"VALUE", "1"}, {"IF_EXISTS", false} })));
    const ordered_json L = Lower(Ed(Xml));
    CHECK(L.size() == 1 && L[0]["TYPE"] == "FileEdit" && L[0].value("IF_EXISTS", false));
}

// A LineFlag names its line (one, non-blank) and has a VALUE that is 1, 0 or an option; its address is keyed like a
// ConfigWrite's, so KEEP can take that one line back. Teeth: drop the KEY check (blank and two-line keys pass), the
// VALUE check ("on" passes), the missing-VALUE check, or the keyed address.
TEST(a_line_flag_names_one_line_and_a_one_or_zero)
{
    const auto Ed = [](const ordered_json &Op) {
        return ordered_json{ {"EDIT", ordered_json::array({ Op })}, {"TARGET", "FILES/%Documents%/startup/persistent.cfg"} }; };
    const ordered_json Ok = { {"MODE", "LineFlag"}, {"KEY", "+EasyDragMilitary"}, {"VALUE", "%aom_easydrag%"}, {"IF_EXISTS", true} };
    CHECK(!Refused(Ed(Ok)));
    CHECK(!Refused(Ed({ {"MODE", "LineFlag"}, {"KEY", "+X"}, {"VALUE", "0"} })));
    CHECK(Refused(Ed({ {"MODE", "LineFlag"}, {"KEY", " "}, {"VALUE", "1"} })));
    CHECK(Refused(Ed({ {"MODE", "LineFlag"}, {"VALUE", "1"} })));
    CHECK(Refused(Ed({ {"MODE", "LineFlag"}, {"KEY", "+X\n+Y"}, {"VALUE", "1"} })));
    CHECK(Refused(Ed({ {"MODE", "LineFlag"}, {"KEY", "+X"}, {"VALUE", "on"} })));
    CHECK(Refused(Ed({ {"MODE", "LineFlag"}, {"KEY", "+X"} })));
    CHECK_EQ(NodeLower::EditAddress(Ok, "%Documents%/startup/persistent.cfg"),
             std::string("FILES/%Documents%/startup/persistent.cfg#+EasyDragMilitary"));
}

// A ConfigWrite's SECTION is its header line in brackets, and only a ConfigWrite has one; ABSENT goes on the keyed ops
// that read back (ConfigWrite, JsonSet, XmlSet); a ConfigWrite in a section is addressed by its section and key, so KEEP
// takes back that one key in that one section. Teeth: SECTION allowed on other modes, or without brackets; ABSENT on a
// LineFlag; the address without its section.
TEST(a_configwrite_section_and_absent_are_checked_and_addressed)
{
    const auto Ed = [](const ordered_json &Op) {
        return ordered_json{ {"EDIT", ordered_json::array({ Op })}, {"TARGET", "FILES/%GameDir%/xemu.toml"} }; };
    const ordered_json Ok = { {"MODE", "ConfigWrite"}, {"SECTION", "[display.quality]"}, {"KEY", "surface_scale = "},
                              {"VALUE", "%xemu_scale%"}, {"ABSENT", "1"} };
    CHECK(!Refused(Ed(Ok)));
    CHECK(Refused(Ed({ {"MODE", "ConfigWrite"}, {"SECTION", "display.quality"}, {"KEY", "k="}, {"VALUE", "1"} })));
    CHECK(Refused(Ed({ {"MODE", "ConfigWrite"}, {"SECTION", "[a]\n[b]"}, {"KEY", "k="}, {"VALUE", "1"} })));
    CHECK(Refused(Ed({ {"MODE", "ConfigWrite"}, {"SECTION", "[ ]"}, {"KEY", "k="}, {"VALUE", "1"} })));     // never found:
    CHECK(Refused(Ed({ {"MODE", "ConfigWrite"}, {"SECTION", "[a[b]]"}, {"KEY", "k="}, {"VALUE", "1"} })));  // a copy a launch
    CHECK(!Refused(Ed({ {"MODE", "ConfigWrite"}, {"SECTION", "[Player 1, Keys]"}, {"KEY", "k="}, {"VALUE", "1"} })));
    CHECK(!Refused(Ed({ {"MODE", "ConfigWrite"}, {"SECTION", "[[bindings]]"}, {"KEY", "k="}, {"VALUE", "1"} })));
    CHECK(Refused(Ed({ {"MODE", "JsonSet"}, {"SECTION", "[a]"}, {"KEY", "/k"}, {"VALUE", "1"} })));
    CHECK(!Refused(Ed({ {"MODE", "JsonSet"}, {"KEY", "/k"}, {"VALUE", "%v%"}, {"ABSENT", "0"} })));
    CHECK(Refused(Ed({ {"MODE", "LineFlag"}, {"KEY", "+X"}, {"VALUE", "%v%"}, {"ABSENT", "0"} })));
    CHECK_EQ(NodeLower::EditAddress(Ok, "%GameDir%/xemu.toml"),
             std::string("FILES/%GameDir%/xemu.toml#[display.quality]surface_scale = "));
    CHECK_EQ(NodeLower::EditAddress({ {"MODE", "ConfigWrite"}, {"KEY", "k="} }, "%GameDir%/a.ini"), std::string("FILES/%GameDir%/a.ini#k="));
}

// What a Delete may not reach: the user's state. A kept file, anything inside a kept folder (taken back or not: the
// folder is served live, so the removal would be stored with the saves), a folder holding a kept address, a file a
// kept pattern matches. Everything else is the package's. Teeth: drop the "folder holding it" clause (deleting
// %GameDir% passes), or the wildcard branch (the .SAV passes), or the inside clause (the taken-back file passes).
TEST(kept_under_finds_the_users_state_a_delete_would_reach)
{
    const ordered_json Keep = {
        {"FILES/%GameDir%/Saves/", true}, {"FILES/%GameDir%/Saves/cfg.ini", false}, {"FILES/%GameDir%/profile.dat", true},
        {"FILES/%Documents%/X/*.sav", true}, {"FILES/%GameDir%/game.ini#Lang=", true}, {"REG/HKCU\\Software\\X", true} };
    CHECK(!NodeLower::KeptUnder(Keep, "FILES/%GameDir%/Saves/a.sav").empty());        // inside a kept folder
    CHECK(!NodeLower::KeptUnder(Keep, "FILES/%GameDir%/Saves/cfg.ini").empty());      // taken back, still in the live folder
    CHECK(!NodeLower::KeptUnder(Keep, "FILES/%GameDir%").empty());                    // holds a kept folder
    CHECK(!NodeLower::KeptUnder(Keep, "FILES/%gamedir%/PROFILE.DAT").empty());        // kept file, any case
    CHECK(!NodeLower::KeptUnder(Keep, "FILES/%Documents%/X/slot1.SAV").empty());      // a kept pattern's match
    CHECK(!NodeLower::KeptUnder(Keep, "FILES/%Documents%").empty());                  // holds the pattern's folder
    CHECK(!NodeLower::KeptUnder(Keep, "FILES/%GameDir%/game.ini").empty());           // a kept key lives in the file
    CHECK(NodeLower::KeptUnder(Keep, "FILES/%GameDir%/videos/intro.bik").empty());
    CHECK(NodeLower::KeptUnder(Keep, "FILES/%GameDir%/Savesx/a").empty());            // a name boundary, not a prefix
    CHECK(NodeLower::KeptUnder(Keep, "FILES/%Documents%/X/readme.txt").empty());      // outside the pattern
}

// A package's removal under a kept address is made in its turn like any other: removed from the layer beneath (the user's
// copy lives in the write layer above it), no edit. A Delete an option decides (WHEN) stays an edit, carried with the
// kept address it meets (the launch refuses it), never a package default (IF_UNSAVED); one that meets no kept address has
// no mark. Teeth: leave a kept removal as an edit (the launch refuses it and is marked failed); drop the KEPT mark from the
// WHEN Delete; make the WHEN Delete in its turn.
TEST(lower_plan_marks_a_delete_that_reaches_kept_state)
{
    Fold::Plan P;
    P.Keep = { {"FILES/%GameDir%/Saves/", true}, {"FILES/%GameDir%/profile.dat", true} };
    const auto Edit = [](const std::string &Target, ordered_json Op = {{"MODE", "Delete"}}) {
        Fold::Item I; I.Kind = "EDIT"; I.Target = Target; I.Ops = ordered_json::array({ std::move(Op) }); return I; };
    Fold::Item Z; Z.Kind = "ZIP"; Z.Payload = "game.zip"; Z.Dir = "/lib/pkg"; Z.Target = "%GameDir%";
    const ordered_json When = {{"MODE", "Delete"}, {"WHEN", "%reset% == 1"}};
    P.Seq = { Z, Edit("%GameDir%/Saves/a.sav"), Edit("%GameDir%/profile.dat"), Edit("%GameDir%/videos/intro.bik"),
              Edit("%GameDir%/Saves/b.sav", When), Edit("%GameDir%/videos/outro.bik", When) };
    const ordered_json L = NodeLower::LowerPlan(P);
    std::vector<std::string> Edits;
    for (const auto &O : L)
    {
        if (O.value("TYPE", std::string()) == "VFSZipLayer")
            CHECK_EQ(O.value("REMOVES", ordered_json()), ordered_json::array({ "%GameDir%/Saves/a.sav", "%GameDir%/profile.dat", "%GameDir%/videos/intro.bik" }));
        if (O.value("TYPE", std::string()) != "FileEdit") continue;
        Edits.push_back(O["FILE"].get<std::string>());
        CHECK(O.value("OVERRIDE", false));
        CHECK(!O.contains("IF_UNSAVED"));
        CHECK_EQ(O.contains("KEPT"), O["FILE"] == "%GameDir%/Saves/b.sav");
    }
    CHECK_EQ(Edits, std::vector<std::string>({ "%GameDir%/Saves/b.sav", "%GameDir%/videos/outro.bik" }));
}

// Asked without the removals (the builder's proof: it places the lists and makes the removals itself), the content ops carry
// no removal's path, the plan no removal's edit, and the rest is as a launch has it: a re-provided copy's places stay hidden,
// an option's Delete stays an edit. Teeth: ignore the flag (the removals come back); drop the other hides with it.
TEST(content_ops_without_removal_hides_give_the_mount_places_alone)
{
    Fold::Plan P;
    const auto Edit = [](const std::string &Target, ordered_json Op = {{"MODE", "Delete"}}) {
        Fold::Item I; I.Kind = "EDIT"; I.Target = Target; I.Ops = ordered_json::array({ std::move(Op) }); return I; };
    Fold::Item Z; Z.Kind = "ZIP"; Z.Payload = "v1.zip"; Z.Dir = "/lib/pkg"; Z.Target = "%GameDir%"; Z.Except = { "%GameDir%/dgVoodoo.conf" };
    Fold::Item Z2 = Z; Z2.Payload = "v2.zip"; Z2.Except.clear();
    P.Seq = { Z, Edit("%GameDir%/Data"), Z2, Edit("%GameDir%/intro.bik", {{"MODE", "Delete"}, {"WHEN", "%skip% == 1"}}) };
    const auto With = NodeLower::ContentOps(P), Without = NodeLower::ContentOps(P, false);
    CHECK_EQ(With.size(), (size_t)2);
    CHECK_EQ(Without.size(), (size_t)2);
    if (With.size() != 2 || Without.size() != 2) return;
    CHECK_EQ(With[0].second.value("HIDE", ordered_json()), ordered_json::array({ "%GameDir%/dgVoodoo.conf" }));
    CHECK_EQ(With[0].second.value("REMOVES", ordered_json()), ordered_json::array({ "%GameDir%/Data" }));
    CHECK_EQ(Without[0].second.value("HIDE", ordered_json()), ordered_json::array({ "%GameDir%/dgVoodoo.conf" }));
    CHECK(!Without[0].second.contains("REMOVES") && !Without[0].second.contains("PLAN_START"));
    CHECK(!Without[1].second.contains("HIDE") && !Without[1].second.contains("REMOVES"));
    CHECK_EQ(Without[0].first, With[0].first);
    CHECK_EQ(Without[1].second.value("TARGET", std::string()), With[1].second.value("TARGET", std::string()));
    std::vector<std::string> Edits;
    for (const auto &O : NodeLower::LowerPlan(P, false)) if (O.value("TYPE", std::string()) == "FileEdit") Edits.push_back(O["FILE"].get<std::string>());
    CHECK_EQ(Edits, std::vector<std::string>({ "%GameDir%/intro.bik" }));
}

// A removal made in its turn (a Delete with no WHEN: gen 10's "path": null) lowers to no edit but to one entry on the content
// op laid last before it (REMOVES: gone from that layer and every one of its plan beneath, never from one laid after), the
// plan's first op marked PLAN_START. Each removal is held once, not copied into every layer beneath. A removal a folder at the
// same place already covers is not named again (by its name as written: another case is another name). A Delete an option decides (its WHEN) stays an edit after the
// mount. Teeth: keep the Delete as an edit; carry it on the op after it; copy it onto every op beneath; name a covered place
// again (or let a folder be skipped because a file inside it is held); cover in any letter case; make the WHEN Delete in
// its turn.
TEST(lower_plan_makes_a_removal_in_its_turn_as_the_layers_beneath_hide_it)
{
    Fold::Plan P;
    const auto Edit = [](const std::string &Target, ordered_json Op = {{"MODE", "Delete"}}) {
        Fold::Item I; I.Kind = "EDIT"; I.Target = Target; I.Ops = ordered_json::array({ std::move(Op) }); return I; };
    const auto Zip = [](const char *Payload) {
        Fold::Item I; I.Kind = "ZIP"; I.Payload = Payload; I.Dir = "/lib/pkg"; I.Target = "%GameDir%"; return I; };
    P.Seq = { Zip("v1.zip"), Edit("%GameDir%/Data"), Zip("v2.zip"), Edit("%GameDir%/data/X.txt"), Edit("%GameDir%/data/y.txt"),
              Zip("v3.zip"), Edit("%GameDir%/intro.bik", {{"MODE", "Delete"}, {"WHEN", "%skip_intro% == 1"}}), Zip("v4.zip") };
    const ordered_json L = NodeLower::LowerPlan(P);
    std::vector<ordered_json> Removes, Hides;
    std::vector<bool> Starts;
    std::vector<std::string> Edits;
    for (const auto &O : L)
    {
        if (O.value("TYPE", std::string()) == "VFSZipLayer")
        { Removes.push_back(O.value("REMOVES", ordered_json())); Hides.push_back(O.value("HIDE", ordered_json())); Starts.push_back(O.value("PLAN_START", false)); }
        if (O.value("TYPE", std::string()) == "FileEdit") Edits.push_back(O.value("FILE", std::string()));
    }
    CHECK_EQ(Removes.size(), (size_t)4);
    if (Removes.size() != 4) return;
    CHECK_EQ(Removes[0], ordered_json::array({ "%GameDir%/Data" }));
    CHECK_EQ(Removes[1], ordered_json::array({ "%GameDir%/data/X.txt", "%GameDir%/data/y.txt" }));
    CHECK(Removes[2].is_null() && Removes[3].is_null());                         // no removal after them; the WHEN one is an edit
    CHECK(std::all_of(Hides.begin(), Hides.end(), [](const ordered_json &H) { return H.is_null(); }));   // never copied into hides
    CHECK(Starts == std::vector<bool>({ true, false, false, false }));
    CHECK_EQ(Edits, std::vector<std::string>({ "%GameDir%/intro.bik" }));
    //at one place: the folder, then a file inside it (covered: not named), and the other way (both named)
    P.Seq = { Zip("v1.zip"), Edit("%GameDir%/Data"), Edit("%GameDir%/Data/x.txt") };
    const ordered_json L1 = NodeLower::LowerPlan(P);
    CHECK_EQ(L1.size(), (size_t)1);
    if (L1.size() == 1) CHECK_EQ(L1[0].value("REMOVES", ordered_json()), ordered_json::array({ "%GameDir%/Data" }));
    //another case is another name: kept, both ways (the mount on Linux, the builder and the proof match names exactly)
    P.Seq = { Zip("v1.zip"), Edit("%GameDir%/Data"), Edit("%GameDir%/data/x.txt"), Edit("%GameDir%/README.TXT"), Edit("%GameDir%/readme.txt") };
    const ordered_json Lc = NodeLower::LowerPlan(P);
    CHECK_EQ(Lc.size(), (size_t)1);
    if (Lc.size() == 1)
        CHECK_EQ(Lc[0].value("REMOVES", ordered_json()), ordered_json::array({ "%GameDir%/Data", "%GameDir%/data/x.txt", "%GameDir%/README.TXT", "%GameDir%/readme.txt" }));
    P.Seq = { Zip("v1.zip"), Edit("%GameDir%/data/x.txt"), Edit("%GameDir%/Data") };
    const ordered_json L2 = NodeLower::LowerPlan(P);
    CHECK_EQ(L2.size(), (size_t)1);
    if (L2.size() == 1) CHECK_EQ(L2[0].value("REMOVES", ordered_json()), ordered_json::array({ "%GameDir%/data/x.txt", "%GameDir%/Data" }));
    //a removal with nothing laid before it removes nothing
    P.Seq = { Edit("%GameDir%/x.txt"), Zip("v1.zip") };
    const ordered_json L3 = NodeLower::LowerPlan(P);
    CHECK_EQ(L3.size(), (size_t)1);
    if (L3.size() == 1) CHECK(!L3[0].contains("REMOVES"));
}

// The mount's spec holds a plan's removals as one list (ManifestModel::SpecRemovals): each path gone from the layers of its
// plan from the one PLAN_START marks up to the one that carries it; a second plan laid above (a game over a unified runner)
// starts its own; a path is placed as the caller maps it. Teeth: start every plan at 0 (a game's removal reaches the runner's
// layers); end one layer early (the carrier keeps the file); drop the mapping.
TEST(spec_removals_list_each_removal_once_with_the_layers_it_takes)
{
    const ordered_json A = { {"TYPE", "VFSZipLayer"}, {"PLAN_START", true} };
    const ordered_json B = { {"TYPE", "VFSZipLayer"}, {"REMOVES", ordered_json::array({ "%GameDir%/Data/", "x.txt" })} };
    const ordered_json C = { {"TYPE", "VFSZipLayer"}, {"PLAN_START", true}, {"REMOVES", ordered_json::array({ "y.txt" })} };
    ordered_json Removals;
    size_t Start = 0;
    const auto Map = [](const std::string &P) { return P.rfind("%GameDir%", 0) == 0 ? "drive_c/9" + P.substr(9) : P; };
    ManifestModel::SpecRemovals(A, 0, Start, Removals, Map);
    ManifestModel::SpecRemovals(B, 1, Start, Removals, Map);
    ManifestModel::SpecRemovals(C, 2, Start, Removals, Map);
    CHECK_EQ(Removals, ordered_json::parse(R"J([{"path":"drive_c/9/Data","from":0,"to":2},{"path":"x.txt","from":0,"to":2},{"path":"y.txt","from":2,"to":3}])J"));
}

// A content file whose name holds a '%' that names no variable ("100%25.zip", a URL-escaped download) is the
// package's file, joined to its folder like any other; a %variable% payload is the runtime's and stays as written.
// Teeth: ask find('%') (as the lowering did) and the escaped file loses its folder.
TEST(lower_plan_joins_a_percent_named_file_to_its_folder)
{
    Fold::Plan P;
    const auto Zip = [](const std::string &Payload) {
        Fold::Item I; I.Kind = "ZIP"; I.Payload = Payload; I.Dir = "/lib/pkg"; I.Target = "%GameDir%"; return I; };
    P.Seq = { Zip("100%25.zip"), Zip("%RunnerBuild%/base.zip") };
    const ordered_json L = NodeLower::LowerPlan(P);
    std::vector<std::string> Paths;
    for (const auto &O : L) if (O.contains("PATH")) Paths.push_back(O["PATH"].get<std::string>());
    CHECK_EQ(Paths.size(), (size_t)2);
    CHECK_EQ(Paths[0], std::string("/lib/pkg/100%25.zip"));
    CHECK_EQ(Paths[1], std::string("%RunnerBuild%/base.zip"));
}

// The validator's check reads the address as the place it names: "a/../Saves", "./Saves" and "a//b" reach a kept folder
// too. (The launch judges the resolved path again.) Teeth: drop the normalisation (the three spellings pass).
TEST(kept_under_sees_through_dot_segments)
{
    const ordered_json Keep = { {"FILES/%GameDir%/Saves/", true} };
    CHECK(!NodeLower::KeptUnder(Keep, "FILES/%GameDir%/videos/../Saves/a.sav").empty());
    CHECK(!NodeLower::KeptUnder(Keep, "FILES/%GameDir%/./Saves").empty());
    CHECK(!NodeLower::KeptUnder(Keep, "FILES/%GameDir%//Saves/a.sav").empty());
    CHECK(NodeLower::KeptUnder(Keep, "FILES/%GameDir%/Saves/../videos/intro.bik").empty());
}

// A re-provided copy (05 §5.4) leaves the places later layers of its composition rewrite to the layers below it: the
// lowering says so (HIDE, guest paths) and the mount spec carries them (hide) for the FS to mask. dgVoodoo raised over
// b's files keeps cfg's edited dgVoodoo.conf from below. Teeth: drop Except in the lowering, or hide on the first copy.
TEST(a_re_provided_copy_hides_what_later_layers_rewrote)
{
    auto N = [](ordered_json L) { return ordered_json{ {"LAYERS", std::move(L)} }; };
    auto Z = [](const char *Name) { return ordered_json{ {"ZIP", Name}, {"TARGET", "FILES/C:/g"} }; };
    const ordered_json Dgv = N({ Z("dgv"), {{"NODE", "cfg"}} });
    const ordered_json Cfg = N({ {{"EDIT", ordered_json::array({ {{"MODE", "AppendLine"}, {"VALUE", "x"}} })}, {"TARGET", "FILES/C:/g/dgVoodoo.conf"}} });
    const ordered_json A = N({ Z("game"), {{"NODE", "dgv"}} }), B = N({ {{"NODE", "a"}}, Z("b-over") });
    const ordered_json C = N({ {{"NODE", "b"}}, {{"NODE", "dgv"}} });
    Fold::Library L;
    for (const auto &[K, J] : std::vector<std::pair<std::string, const ordered_json *>>{
             {"dgv", &Dgv}, {"cfg", &Cfg}, {"a", &A}, {"b", &B}, {"c", &C}})
        L.Nodes[K] = { J, "/b" };
    const Fold::Plan P = Fold::Resolve(L, "c");
    const auto Ops = NodeLower::ContentOps(P);
    std::vector<ordered_json> Hides;
    for (const auto &[J, Op] : Ops) Hides.push_back(Op.contains("HIDE") ? Op["HIDE"] : ordered_json());
    CHECK(Hides.size() == 4);                                           // game, dgv, b-over, dgv again
    if (Hides.size() != 4) return;
    CHECK(Hides[0].is_null() && Hides[1].is_null() && Hides[2].is_null());
    CHECK(Hides[3] == ordered_json::array({"C:/g/dgVoodoo.conf"}));
    const ordered_json Spec = ManifestModel::MakeVfsSpecLayer(Ops.back().second, "/x/dgv.zip", "C:/g");
    CHECK(Spec["hide"] == ordered_json::array({"C:/g/dgVoodoo.conf"}));
    ordered_json Op = Ops.back().second;                                // a hidden path is a tree path, however written
    Op["HIDE"] = ordered_json::array({ "C:\\g\\dgVoodoo.conf" });
    CHECK(ManifestModel::MakeVfsSpecLayer(Op, "/x/dgv.zip", "C:/g")["hide"] == ordered_json::array({"C:/g/dgVoodoo.conf"}));
}

// A part laid over an end that already holds what it re-provides, twice (the dgVoodoo shape: c holds dgv and its re-provided
// copy, applied as a graft over an end that took dgv): the first copy replaces the end's, the second, matching a slot the
// part itself just replaced, is laid as it is — never matched again (the fold keeps one index for the whole composition,
// and a slot replaced in an item leaves it only once the item is laid). Teeth: match the replaced slot again (the index
// gives up a slot twice).
TEST(a_part_re_providing_one_copy_twice_replaces_the_ends_copy_once)
{
    auto N = [](ordered_json L) { return ordered_json{ {"LAYERS", std::move(L)} }; };
    auto Z = [](const char *Name) { return ordered_json{ {"ZIP", Name}, {"SOURCE", std::string("Qm") + Name}, {"TARGET", "FILES/C:/g"} }; };
    const ordered_json Dgv = N({ Z("dgv"), {{"NODE", "cfg"}} });
    const ordered_json Cfg = N({ {{"EDIT", ordered_json::array({ {{"MODE", "AppendLine"}, {"VALUE", "x"}} })}, {"TARGET", "FILES/C:/g/dgVoodoo.conf"}} });
    const ordered_json A = N({ Z("game"), {{"NODE", "dgv"}} }), B = N({ {{"NODE", "a"}}, Z("b-over") });
    const ordered_json C = N({ {{"NODE", "b"}}, {{"NODE", "dgv"}} });
    const ordered_json R = N({ {{"NODE", "dgv"}} });
    Fold::Library L;
    for (const auto &[K, J] : std::vector<std::pair<std::string, const ordered_json *>>{
             {"dgv", &Dgv}, {"cfg", &Cfg}, {"a", &A}, {"b", &B}, {"c", &C}, {"r", &R}})
        L.Nodes[K] = { J, "/b" };
    const Fold::Plan P = Fold::Resolve(L, "r", {}, {}, { "c" });
    CHECK(P.Error.empty());
    std::vector<std::string> Seq;
    for (const auto &I : P.Seq) Seq.push_back(I.Kind == "EDIT" ? std::string("edit") : I.Payload + (I.Except.empty() ? "" : "*"));
    CHECK(Seq == std::vector<std::string>({ "game", "dgv", "edit", "b-over", "dgv*" }));
}

// A VIEW layer (ISA 10, 04): its listing mounts as a folder over its one content, which mounts for its bytes when nothing
// shows it; a TAKE of part of it is a submount. Teeth: lower a view without its base; leave its content unmounted;
// accept a codec as its description; accept a listing not named .vgview.
TEST(a_view_lowers_over_its_content)
{
    const ordered_json Desc = { {"NAME", "v"}, {"ISA", 10}, {"MODE", "VIEW"}, {"NAMES", "ascii"}, {"ENTRY", "@v"}, {"CODE", ordered_json::array({"@v", "end"})} };
    const ordered_json Disc = { {"CID", "d"}, {"LABEL", "d"}, {"LAYERS", ordered_json::array({
        {{"FILE", "disc.iso"}, {"SOURCE", "QmDisc"}, {"TARGET", "FILES/media"}},
        {{"VIEW", "disc.vgview"}, {"SOURCE", "QmList"}, {"BASE_SOURCES", ordered_json::array({"QmDisc"})}, {"DESCRIPTION", Desc}, {"TARGET", "FILES/C:/g"}} })} };
    const ordered_json Take = { {"CID", "t"}, {"LABEL", "t"}, {"LAYERS", ordered_json::array({ {{"NODE", "d"}, {"TAKE", ordered_json::array({"FILES/C:/g/DATA/"})}} })} };
    Fold::Library Lib;
    Lib.Nodes["d"] = { &Disc, "/b" };
    Lib.Nodes["t"] = { &Take, "/b" };
    const auto Ops = NodeLower::ContentOps(Fold::Resolve(Lib, "t"));
    const ordered_json *View = nullptr, *File = nullptr;
    for (const auto &[J, Op] : Ops) { if (Op.value("TYPE", std::string()) == "VFSViewLayer") View = &Op; if (Op.value("TYPE", std::string()) == "VFSFileLayer") File = &Op; }
    CHECK(View && (*View)["BASE_SOURCES"] == ordered_json::array({"QmDisc"}));
    CHECK(View && View->contains("SUBMOUNTS") && (*View)["SUBMOUNTS"] == ordered_json::array({"DATA:"}));   // DATA/'s contents, at the NODE's place
    CHECK(File && File->value("BYTES_ONLY", false));                     // the disc: read by the view, shown nowhere
    if (View) {
        const ordered_json Spec = ManifestModel::MakeVfsSpecLayer(*View, "/x/disc.vgview", "");
        CHECK_EQ(Spec.value("type", std::string()), std::string("view"));
        CHECK(Spec["bases"] == ordered_json::array({"QmDisc"}));
        CHECK_EQ(Spec.value("cid", std::string()), std::string("QmList"));
    }
    //its side inputs (an InstallShield view's header): lowered with it and named in its mount layer, so the FS hides them
    //wherever it hides the view
    {   ordered_json SD = Desc; SD["SIDES"] = 2;
        const ordered_json DiscS = { {"CID", "ds"}, {"LABEL", "ds"}, {"LAYERS", ordered_json::array({
            {{"FILE", "disc.iso"}, {"SOURCE", "QmDisc"}, {"TARGET", "FILES/media"}},
            {{"FILE", "data1.hdr"}, {"SOURCE", "QmHdr"}, {"TARGET", "FILES/C:/g"}},
            {{"VIEW", "disc.vgview"}, {"SOURCE", "QmList"}, {"BASE_SOURCES", ordered_json::array({"QmDisc"})}, {"SIDES", ordered_json::array({"QmHdr"})}, {"DESCRIPTION", SD}, {"TARGET", "FILES/C:/g"}} })} };
        Fold::Library L2; L2.Nodes["ds"] = { &DiscS, "/b" };
        const ordered_json *V2 = nullptr;
        const auto Ops2 = NodeLower::ContentOps(Fold::Resolve(L2, "ds"));
        for (const auto &[J, Op] : Ops2) if (Op.value("TYPE", std::string()) == "VFSViewLayer") V2 = &Op;
        CHECK(V2 && (*V2)["SIDES"] == ordered_json::array({"QmHdr"}));
        if (V2) CHECK(ManifestModel::MakeVfsSpecLayer(*V2, "/x/disc.vgview", "")["sides"] == ordered_json::array({"QmHdr"}));
    }
    ordered_json Bad = Disc["LAYERS"][1];
    Bad.erase("BASE_SOURCES"); CHECK(Refused(Bad));
    Bad = Disc["LAYERS"][1]; Bad["BASE_SOURCES"] = ordered_json::array({"a", "b"}); CHECK(!Refused(Bad));     // several, joined (a disc's tracks)
    Bad = Disc["LAYERS"][1]; Bad["BASE_SOURCES"] = ordered_json::array({"a", "b", "a"}); CHECK(!Refused(Bad)); // one again: a disc whose tracks repeat
    Bad = Disc["LAYERS"][1]; Bad["BASE_SOURCES"] = ordered_json::array(); CHECK(Refused(Bad));
    Bad = Disc["LAYERS"][1]; Bad["DESCRIPTION"] = { {"NAME", "c"}, {"ISA", 10}, {"CODER", "BITS"}, {"ENTRY", "@v"}, {"CODE", ordered_json::array({"@v", "end"})} }; CHECK(Refused(Bad));
    Bad = Disc["LAYERS"][1]; Bad["VIEW"] = "disc.txt"; CHECK(Refused(Bad));
    CHECK(!Refused(Disc["LAYERS"][1]));
}

// SIDE INPUTS (ISA 10): a coded stream names the files its description reads beside its stream; they lower with it and
// are mounted for their bytes; their count is the description's.
TEST(a_coded_layer_lowers_with_its_side_inputs)
{
    const ordered_json Desc = { {"NAME", "is6"}, {"ISA", 10}, {"CODER", "BITS"}, {"SIDES", 2}, {"ENTRY", "@s"}, {"CODE", ordered_json::array({"@s", "byterun (su32 1 0)", "end"})} };
    const ordered_json N = { {"CID", "n"}, {"LABEL", "n"}, {"LAYERS", ordered_json::array({
        {{"FILE", "data1.cab.content"}, {"SOURCE", "QmCon"}, {"TARGET", "FILES/C:/g"}},
        {{"FILE", "data1.hdr"}, {"SOURCE", "QmHdr"}, {"TARGET", "FILES/media"}},
        {{"CODED", "data1.cab.vgcr"}, {"SOURCE", "QmRec"}, {"NAME", "data1.cab"}, {"BASE_SOURCES", ordered_json::array({"QmCon"})},
         {"SIDES", ordered_json::array({"QmHdr"})}, {"DESCRIPTION", Desc}, {"TARGET", "FILES/C:/g"}} })} };
    const ordered_json Take = { {"CID", "t"}, {"LABEL", "t"}, {"LAYERS", ordered_json::array({ {{"NODE", "n"}, {"TAKE", ordered_json::array({"FILES/C:/g/"})}} })} };
    Fold::Library Lib;
    Lib.Nodes["n"] = { &N, "/b" };
    Lib.Nodes["t"] = { &Take, "/b" };
    const auto Ops = NodeLower::ContentOps(Fold::Resolve(Lib, "t"));
    const ordered_json *Coded = nullptr, *Hdr = nullptr;
    for (const auto &[J, Op] : Ops) {
        if (Op.value("TYPE", std::string()) == "VFSCodedLayer") Coded = &Op;
        if (Op.contains("SOURCE") && Op["SOURCE"].value("CID", std::string()) == "QmHdr") Hdr = &Op;
    }
    CHECK(Coded && (*Coded)["SIDES"] == ordered_json::array({"QmHdr"}));
    CHECK(Hdr && Hdr->value("BYTES_ONLY", false));                        // the TAKE leaves it out; the stream reads it
    if (Coded) { const ordered_json Spec = ManifestModel::MakeVfsSpecLayer(*Coded, "/x/data1.cab.vgcr", ""); CHECK(Spec["sides"] == ordered_json::array({"QmHdr"})); }
    ordered_json Bad = N["LAYERS"][2];
    CHECK(!Refused(Bad));
    Bad.erase("SIDES"); CHECK(Refused(Bad));                                                     // its description reads one
    Bad = N["LAYERS"][2]; Bad["SIDES"] = ordered_json::array({"QmHdr", "QmX"}); CHECK(Refused(Bad));
    Bad = N["LAYERS"][2]; Bad["SIDES"] = ordered_json::array({""}); CHECK(Refused(Bad));
    Bad = N["LAYERS"][0]; Bad["SIDES"] = ordered_json::array({"QmHdr"}); CHECK(Refused(Bad));    // a FILE has none
    // a side input that is also a file of the game stays shown (only the content is never a file)
    const ordered_json All = { {"CID", "a"}, {"LABEL", "a"}, {"LAYERS", ordered_json::array({ {{"NODE", "n"}} })} };
    Lib.Nodes["a"] = { &All, "/b" };
    bool Shown = false;
    for (const auto &[J, Op] : NodeLower::ContentOps(Fold::Resolve(Lib, "a")))
        if (Op.contains("SOURCE") && Op["SOURCE"].value("CID", std::string()) == "QmHdr") Shown = !Op.value("BYTES_ONLY", false);
    CHECK(Shown);
}

// A TREE over a VIEW of a disc (22.18): the tree mounts; the view is its file source only and the disc its view's bytes
// only — neither shows. Teeth: leave the view showing beside the install; leave the disc unmounted.
TEST(a_tree_lowers_over_its_view_and_disc)
{
    const ordered_json Desc = { {"NAME", "v"}, {"ISA", 10}, {"MODE", "VIEW"}, {"NAMES", "ascii"}, {"ENTRY", "@v"}, {"CODE", ordered_json::array({"@v", "end"})} };
    const ordered_json Pkg = { {"CID", "p"}, {"LABEL", "p"}, {"LAYERS", ordered_json::array({
        {{"FILE", "disc.iso"}, {"SOURCE", "QmDisc"}, {"TARGET", "FILES/media"}},
        {{"VIEW", "disc.vgview"}, {"SOURCE", "QmList"}, {"BASE_SOURCES", ordered_json::array({"QmDisc"})}, {"DESCRIPTION", Desc}, {"TARGET", "FILES/C:/g"}},
        {{"TREE", "install.vgtz"}, {"SOURCE", "QmTree"}, {"BASE_SOURCES", ordered_json::array({"QmList"})}, {"TARGET", "FILES/C:/g/Game"}} })} };
    Fold::Library Lib;
    Lib.Nodes["p"] = { &Pkg, "/b" };
    std::map<std::string, const ordered_json *> By;
    const auto Ops = NodeLower::ContentOps(Fold::Resolve(Lib, "p"));
    for (const auto &[J, Op] : Ops) By[Op.value("TYPE", std::string())] = &Op;
    CHECK(By.count("VFSTreeLayer") && !By["VFSTreeLayer"]->value("BYTES_ONLY", false));
    CHECK(By.count("VFSTreeLayer") && (*By["VFSTreeLayer"])["BASE_SOURCES"] == ordered_json::array({"QmList"}));
    CHECK(By.count("VFSViewLayer") && By["VFSViewLayer"]->value("BYTES_ONLY", false));
    CHECK(By.count("VFSFileLayer"));                                     // the disc: mounted (placed at media/, as the node puts it)
    if (By.count("VFSTreeLayer")) CHECK_EQ(ManifestModel::MakeVfsSpecLayer(*By["VFSTreeLayer"], "/x/install.vgtz", "").value("type", std::string()), std::string("tree"));
    ordered_json Bad = Pkg["LAYERS"][2]; Bad["TREE"] = "install.zip"; CHECK(Refused(Bad));
    Bad = Pkg["LAYERS"][2]; Bad["BASE_SOURCES"] = ordered_json::array({"a", "a"}); CHECK(Refused(Bad));
    Bad = Pkg["LAYERS"][2]; Bad.erase("BASE_SOURCES"); CHECK(Refused(Bad));
}

// A DECODED layer (ISA 10): a CODED node layer with "DECODED": true lowers to a mount layer of type "decoded" (its bytes
// what its description decodes from its base, the stored stream), its base read for its bytes only, as a CODED's content.
TEST(a_decoded_layer_lowers_to_a_decoded_mount_layer)
{
    const ordered_json Desc = { {"NAME", "toy"}, {"ISA", 10}, {"CODER", "BITS"}, {"ENTRY", "@s"}, {"CODE", ordered_json::array({"@s", "end"})} };
    const ordered_json N = { {"CID", "n"}, {"LABEL", "n"}, {"LAYERS", ordered_json::array({
        {{"FILE", "disc.chd"}, {"SOURCE", "QmChd"}, {"TARGET", "FILES/C:/g"}},
        {{"CODED", "disc.vgdr"}, {"SOURCE", "QmRec"}, {"NAME", "disc.bin"}, {"BASE_SOURCES", ordered_json::array({"QmChd"})},
         {"DECODED", true}, {"DESCRIPTION", Desc}, {"TARGET", "FILES/C:/g"}} })} };
    Fold::Library Lib; Lib.Nodes["n"] = { &N, "/b" };
    const auto Ops = NodeLower::ContentOps(Fold::Resolve(Lib, "n"));
    const ordered_json *Coded = nullptr, *Chd = nullptr;
    for (const auto &[J, Op] : Ops) {
        if (Op.value("TYPE", std::string()) == "VFSCodedLayer") Coded = &Op;
        if (Op.contains("SOURCE") && Op["SOURCE"].value("CID", std::string()) == "QmChd") Chd = &Op;
    }
    CHECK(Coded && Coded->value("DECODED", false));
    CHECK(Chd && Chd->value("BYTES_ONLY", false));                         // the stream: bytes, never a file of the game
    if (Coded) { const ordered_json Spec = ManifestModel::MakeVfsSpecLayer(*Coded, "/x/disc.vgdr", ""); CHECK_EQ(Spec.value("type", std::string()), std::string("decoded")); }
    ordered_json Bad = N["LAYERS"][1]; CHECK(!Refused(Bad));
    Bad["DECODED"] = false; CHECK(Refused(Bad));
    Bad["DECODED"] = "yes"; CHECK(Refused(Bad));
    Bad = N["LAYERS"][1]; Bad["DESCRIPTION"]["ISA"] = 9; CHECK(Refused(Bad));
}

// An empty TAKE takes NOTHING (USER 2026-11-27: "no TAKE = all, TAKE = exactly that"): a NODE so named brings its layers
// in to be read for their bytes only (a FLAC holder naming its disc node: the disc's view and tracks appear nowhere; the
// track a delta reads is mounted for its bytes).
TEST(a_node_taken_with_an_empty_take_shows_nothing)
{
    const ordered_json VDesc = { {"NAME", "v"}, {"ISA", 10}, {"MODE", "VIEW"}, {"NAMES", "ascii"}, {"ENTRY", "@v"}, {"CODE", ordered_json::array({"@v", "end"})} };
    const ordered_json Disc = { {"CID", "disc"}, {"LABEL", "disc"}, {"LAYERS", ordered_json::array({
        {{"FILE", "Track 02.bin"}, {"SOURCE", "QmT2"}, {"TARGET", "FILES/C:/g"}},
        {{"VIEW", "disc.vgview"}, {"SOURCE", "QmList"}, {"BASE_SOURCES", ordered_json::array({"QmT2"})}, {"DESCRIPTION", VDesc}, {"TARGET", "FILES/C:/g"}} })} };
    const ordered_json Holder = { {"CID", "h"}, {"LABEL", "h"}, {"LAYERS", ordered_json::array({
        {{"NODE", "disc"}, {"TAKE", ordered_json::array()}},
        {{"DELTA", "Track02.flac.pcm.vgdelta"}, {"SOURCE", "QmD"}, {"BASE_SOURCES", ordered_json::array({"QmT2"})}, {"TARGET", "FILES/C:/g/music"}} })} };
    Fold::Library Lib; Lib.Nodes["disc"] = { &Disc, "/b" }; Lib.Nodes["h"] = { &Holder, "/b" };
    const auto Ops = NodeLower::ContentOps(Fold::Resolve(Lib, "h"));
    bool ViewShown = false; const ordered_json *T2 = nullptr;
    for (const auto &[J, Op] : Ops) {
        if (Op.value("TYPE", std::string()) == "VFSViewLayer") ViewShown = true;
        if (Op.contains("SOURCE") && Op["SOURCE"].value("CID", std::string()) == "QmT2") T2 = &Op;
    }
    CHECK(!ViewShown);
    CHECK(T2 && T2->value("BYTES_ONLY", false));
}

// A laid chain the size of Minecraft's worst end (907 layers, 589,442 removals): 900 layers and 600,000 removals lower to
// 600,000 entries in all (each removal once), not one in the list of every layer beneath it (some 270 million), and fast.
// Teeth: copy each removal onto every op beneath it.
TEST(a_minecraft_sized_chain_lowers_each_removal_once)
{
    Fold::Plan P;
    const size_t Layers = 900, PerVersion = 667;
    P.Seq.reserve(Layers * 2);
    size_t Made = 0;
    for (size_t V = 0; V < Layers; ++V)
    {
        Fold::Item Z; Z.Kind = "ZIP"; Z.Payload = "v" + std::to_string(V) + ".zip"; Z.Dir = "/lib/pkg"; Z.Target = "%GameDir%";
        if (V) for (size_t R = 0; R < PerVersion && Made < 600000; ++R, ++Made)
        {   //(one EDIT item per removal, as a node's nulls lower)
            Fold::Item E; E.Kind = "EDIT"; E.Target = "%GameDir%/assets/v" + std::to_string(V) + "/f" + std::to_string(R);
            E.Ops = ordered_json::array({ {{"MODE", "Delete"}} });
            P.Seq.push_back(std::move(E));
        }
        P.Seq.push_back(std::move(Z));
    }
    const auto T0 = std::chrono::steady_clock::now();
    const ordered_json L = NodeLower::LowerPlan(P);
    const double S = std::chrono::duration<double>(std::chrono::steady_clock::now() - T0).count();
    size_t Entries = 0, Hides = 0;
    for (const auto &O : L) { if (O.contains("REMOVES")) Entries += O["REMOVES"].size(); if (O.contains("HIDE")) Hides += O["HIDE"].size(); }
    std::printf("    %zu layers, %zu removals: %zu entries, lowered in %.2f s\n", Layers, Made, Entries, S);
    CHECK_EQ(Entries, Made);
    CHECK_EQ(Hides, (size_t)0);
    CHECK(S < 60.0);
}
