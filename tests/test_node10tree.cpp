// Node10's FILES as a tree (spec 25.3, USER 31 December 2026): files and the members of opened containers nested by
// name, the flat view the older rules work on, a node read in one pass without holding its members, and written back.

#include "vgtest.h"
#include "node10.h"

#include <algorithm>
#include <map>
#include <sstream>
#include <vector>

using json = nlohmann::ordered_json;

namespace {

struct Seen { std::string A; bool Gone; uint64_t Size; std::string Cid; };

std::string Flat(const Node10::FlatList &L)
{
    std::string T;
    for (const auto &[K, V] : L) T += K + "=" + V.dump() + "\n";
    return T;
}

const char *kTree = R"J({"LABEL":"a","FILES":{"%GameDir%":{
  "game.exe":[3,"bafyE"],
  "Data":{"Meshes.bsa":[9,"bafyB"],
          "Meshes.bsa#BSA":{"inner.zip":[4,"bafyI"],
                            "inner.zip#ZIP":{"a:b.txt":[1,"bafyT"]},
                            "meshes":{"old.nif":null,"rock.nif":[5,"bafyR"]}},
          "game.ini":[2,"bafyG"],
          "game.ini#INI:Video/Width":{"MODE":"Set","VALUE":"800"}},
  "music":{".":null,"t.ogg":[7,"bafyO"]},
  "saves":{},
  "lnk":{"LINK":"game.exe"},
  "gone.txt":null}},
 "WHEN":{"%v%==1":{"FILES":{"%GameDir%":{"x.pak":[6,"bafyX"],"x.pak#PAK":{"m":[1,"bafyM"]}}}}}})J";

} // namespace

//The tree is checked as 25.3 says. Teeth: accept a key holding a '/', a "." that is not null or sits at the root, a
//member with a mode or with a size that is no number, a contents key holding a list, or an inner '#' that is no
//contents key; refuse the tree above.
TEST(node10_files_are_a_tree_of_names)
{
    CHECK(Node10::Check(json::parse(kTree)).empty());
    const auto Bad = [](const char *F) { return !Node10::Check(json::parse(std::string(R"J({"FILES":)J") + F + "}")).empty(); };
    CHECK(Bad(R"J({"%GameDir%/a.exe":[3,"bafyA"]})J"));                           // a full path is no name
    CHECK(Bad(R"J({".":null})J"));                                                // the root has no "."
    CHECK(Bad(R"J({"d":{".":[1,"bafyA"]}})J"));
    CHECK(Bad(R"J({"a.zip":[3,"bafyA"],"a.zip#ZIP":[1,"bafyM"]})J"));             // contents are a tree
    CHECK(Bad(R"J({"a.zip":[3,"bafyA"],"a.zip#ZIP":[[1,"bafyM"]]})J"));           // (a list of members is no tree either)
    CHECK(Bad(R"J({"a.zip":[3,"bafyA"],"a.zip#ZIP":{"m":[1,"bafyM","755"]}})J")); // a member has no mode
    CHECK(Bad(R"J({"a.zip":[3,"bafyA"],"a.zip#ZIP":{"m":["1","bafyM"]}})J"));
    CHECK(Bad(R"J({"a.zip":[3,"bafyA"],"a.zip#ZIP":{"m#x y":[1,"bafyM"]}})J"));   // a '#' in a member's name is %23
    CHECK(Bad(R"J({"a.zip":[3,"bafyA"],"a.zip#ZIP":{"m#x y":{"n":[1,"bafyM"]}}})J"));   // (in a folder's name too: "m#x y" is no <name>#<ENC>)
    CHECK(Bad(R"J({"a.zip":[3,"bafyA"],"a.zip#ZIP":{"in.zip#ZIP":[1,"bafyM"]}})J"));
    CHECK(Bad(R"J({"a.zip":[3,"bafyA"],"a.zip#ZIP":{"..":[1,"bafyM"]}})J"));
    CHECK(!Bad(R"J({"a.zip":[3,"bafyA"],"a.zip#ZIP":{}})J"));                     // opened, and empty
    CHECK(!Bad(R"J({"d":{"LINK":[1,"bafyA"]}})J"));                               // a folder holding a file named LINK
    CHECK(Bad(R"J({"d":{"LINK":""}})J"));
    CHECK(Node10::IsContents("a.zip#ZIP") && !Node10::IsContents("a.txt#TEXT") && !Node10::IsContents("a.ini#INI:k") && !Node10::IsContents("a.zip"));
}

//The flat view gives every address the older rules work by, and no member. Teeth: let a member through, lose the
//folder's own removal or put it after its children, split an edit's unit at its '/', or flatten a link or an empty folder.
TEST(node10_a_tree_reads_as_its_addresses)
{
    const json J = json::parse(kTree);
    CHECK_EQ(Flat(Node10::FlatFiles(J["FILES"])),
             std::string("%GameDir%/game.exe=[3,\"bafyE\"]\n"
                         "%GameDir%/Data/Meshes.bsa=[9,\"bafyB\"]\n"
                         "%GameDir%/Data/game.ini=[2,\"bafyG\"]\n"
                         "%GameDir%/Data/game.ini#INI:Video/Width={\"MODE\":\"Set\",\"VALUE\":\"800\"}\n"
                         "%GameDir%/music=null\n"
                         "%GameDir%/music/t.ogg=[7,\"bafyO\"]\n"
                         "%GameDir%/saves={}\n"
                         "%GameDir%/lnk={\"LINK\":\"game.exe\"}\n"
                         "%GameDir%/gone.txt=null\n"));
    //and the rules that go by address see what they saw before: the folders files are placed at, their numbers
    CHECK_EQ(Node10::Roots(J, -1).size(), size_t(1));
    CHECK_EQ(Node10::Roots(J, -1)[0], std::string("%GameDir%"));
    const auto Nums = Node10::EntryNumbers(J);
    CHECK_EQ(Nums.size(), size_t(5));                                             // four files of its own, one of the branch
    CHECK(Nums.count("%GameDir%/Data/Meshes.bsa") && Nums.count("%WHEN1%/%GameDir%/x.pak") && !Nums.count("%GameDir%/Data/Meshes.bsa#BSA:inner.zip"));
    json L; std::string Err;
    CHECK(Node10::Listing(J, -1, 0, L, Err));
    CHECK(L.contains("Data/Meshes.bsa") && L.contains("music/t.ogg") && L.contains("saves") && !L.contains("gone.txt") && L.size() == 6);
}

//A flat list becomes the tree that reads back as it. Teeth: drop the removal of a folder the node fills again, take a
//file under a file, split an edit's unit, or lose the order names first came in.
TEST(node10_a_flat_list_nests)
{
    const json FlatNode = json::parse(R"J({"LABEL":"a","FILES":{
        "%GameDir%/b/z.txt":[1,"bafyZ"],
        "%GameDir%/a.exe":[3,"bafyA"],
        "%GameDir%/music":null,
        "%GameDir%/music/t.ogg":[7,"bafyO"],
        "%GameDir%/b/game.ini#XML:/a/b[1]":{"MODE":"Set"},
        "%GameDir%/b/y.txt":null,
        "%GameDir%/late/x":[1,"bafyX"],
        "%GameDir%/late":null,
        "top.txt":[2,"bafyT"]},
      "WHEN":{"%v%==1":{"FILES":{"%GameDir%/c/d":[1,"bafyD"]}}}})J");
    json N = FlatNode; std::string Err;
    CHECK(Node10::NestNode(N, Err));
    CHECK_EQ(N["FILES"].dump(),
             std::string(R"J({"%GameDir%":{"b":{"z.txt":[1,"bafyZ"],"game.ini#XML:/a/b[1]":{"MODE":"Set"},"y.txt":null},"a.exe":[3,"bafyA"],)J"
                         R"J("music":{".":null,"t.ogg":[7,"bafyO"]},"late":{".":null,"x":[1,"bafyX"]}},"top.txt":[2,"bafyT"]})J"));
    CHECK_EQ(N["WHEN"]["%v%==1"]["FILES"].dump(), std::string(R"J({"%GameDir%":{"c":{"d":[1,"bafyD"]}}})J"));
    CHECK(Node10::Check(N).empty());
    //the same addresses, each with its value (a folder's removal before its children)
    std::map<std::string, std::string> Was, Is;
    for (const auto &[K, V] : FlatNode["FILES"].items()) Was[K] = V.dump();
    for (const auto &[K, V] : Node10::FlatFiles(N["FILES"])) Is[K] = V.dump();
    CHECK(Was == Is);
    json Again = N;
    CHECK(Node10::NestNode(Again, Err) && Again == N);                            // a tree stays the tree it is
    //and back: the node of flat lists the builder's rules read, the same whether it is given the tree or the list
    json Back = N, Twice;
    Node10::FlattenNode(Back);
    std::map<std::string, std::string> Got;
    for (const auto &[K, V] : Back["FILES"].items()) Got[K] = V.dump();
    CHECK(Got == Was);
    CHECK_EQ(Back["WHEN"]["%v%==1"]["FILES"].dump(), FlatNode["WHEN"]["%v%==1"]["FILES"].dump());
    Twice = Back;
    Node10::FlattenNode(Twice);
    CHECK(Twice == Back);
    json Rd;
    CHECK(Node10::ReadFlat(N.dump(), Rd, nullptr, Err) && Rd == Back);
    json Clash = json::parse(R"J({"FILES":{"a":[1,"bafyA"],"a/b":[1,"bafyB"]}})J");
    CHECK(!Node10::NestNode(Clash, Err));
    CHECK(Err.find("lists as a file") != std::string::npos);
}

//One pass over a node's bytes gives the node without its members, and every member at its address. Teeth: keep the
//contents in the shallow node, misplace a member of an inner container or of a WHEN branch, take a "#" key outside
//FILES for contents, or pass a name twice.
TEST(node10_a_node_is_read_without_holding_its_members)
{
    json Shallow; std::string Err;
    std::vector<Seen> Ms;
    CHECK(Node10::Read(std::string(kTree), &Shallow, [&](const std::string &A, bool Gone, uint64_t Size, const std::string &Cid) { Ms.push_back({ A, Gone, Size, Cid }); return true; }, Err));
    CHECK_EQ(Ms.size(), size_t(5));
    if (Ms.size() == 5)
    {
        CHECK_EQ(Ms[0].A, std::string("%GameDir%/Data/Meshes.bsa#BSA:inner.zip"));
        CHECK(!Ms[0].Gone && Ms[0].Size == 4 && Ms[0].Cid == "bafyI");
        CHECK_EQ(Ms[1].A, std::string("%GameDir%/Data/Meshes.bsa#BSA:inner.zip#ZIP:a:b.txt"));
        CHECK_EQ(Ms[2].A, std::string("%GameDir%/Data/Meshes.bsa#BSA:meshes/old.nif"));
        CHECK(Ms[2].Gone);
        CHECK_EQ(Ms[3].A, std::string("%GameDir%/Data/Meshes.bsa#BSA:meshes/rock.nif"));
        CHECK(!Ms[3].Gone && Ms[3].Size == 5 && Ms[3].Cid == "bafyR");
        CHECK_EQ(Ms[4].A, std::string("%WHEN1%/%GameDir%/x.pak#PAK:m"));
    }
    //the shallow node: the full one with every contents key taken out, and nothing else changed
    json Want = json::parse(kTree);
    Want["FILES"]["%GameDir%"]["Data"].erase("Meshes.bsa#BSA");
    Want["WHEN"]["%v%==1"]["FILES"]["%GameDir%"].erase("x.pak#PAK");
    CHECK_EQ(Shallow.dump(), Want.dump());
    CHECK(Node10::Check(Shallow).empty());
    //a '#' key that is no file's contents is read as it is written: a registry key, an edit's op
    const std::string Reg = R"J({"LABEL":"a","REG":{"32":{"HKLM\\A#B":{"v#W":{"x":1}}}},"NOTES":{"a#ZIP":"n"}})J";
    json R2; Ms.clear();
    CHECK(Node10::Read(Reg, &R2, [&](const std::string &A, bool, uint64_t, const std::string &) { Ms.push_back({ A, false, 0, "" }); return true; }, Err));
    CHECK(Ms.empty());
    CHECK_EQ(R2.dump(), json::parse(Reg).dump());
    //refused: a member that is no [size, CID], a name twice, text that is no JSON
    CHECK(!Node10::Read(std::string(R"J({"FILES":{"a.zip":[1,"bafyA"],"a.zip#ZIP":{"m":[1]}}})J"), nullptr, nullptr, Err));
    CHECK(!Node10::Read(std::string(R"J({"FILES":{"a.zip":[1,"bafyA"],"a.zip#ZIP":{"m":[1,"bafyM"],"m":null}}})J"), nullptr, nullptr, Err));
    CHECK(!Node10::Read(std::string(R"J({"FILES":{"a":[1,"bafyA"],"a":null}})J"), &R2, nullptr, Err));
    CHECK(!Node10::Read(std::string(R"J({"FILES":{"a.zip":[1,"bafyA"],"a.zip#ZIP":{"in.zip#ZIP":null}}})J"), nullptr, nullptr, Err));
    CHECK(!Node10::Read(std::string("{\"FILES\":"), &R2, nullptr, Err));
    //the same pass says whether the bytes are the node's canonical form, members and all
    bool Canon = false;
    const std::string Compact = json::parse(kTree).dump();
    CHECK(Node10::Read(Compact, &R2, nullptr, Err, &Canon) && Canon);
    CHECK(Node10::Read(std::string(kTree), &R2, nullptr, Err, &Canon) && !Canon);            // (written with spaces)
    std::string Spaced = Compact;
    Spaced.insert(Spaced.find("\"rock.nif\":") + 11, " ");                                     // one space, inside a container's contents
    CHECK(Node10::Read(Spaced, &R2, nullptr, Err, &Canon) && !Canon);
    std::string Escaped = Compact;
    Escaped.replace(Escaped.find("rock"), 1, "\\u0072");                                       // the same name, spelled with an escape
    CHECK(Node10::Read(Escaped, &R2, nullptr, Err, &Canon) && !Canon);
    CHECK(Node10::Read(std::string(R"J({"LABEL":"a","VARS":{"x":{"DEFAULT":1.5,"N":-3,"B":true,"Z":null,"L":[1,[2,3],{}]}}})J"), &R2, nullptr, Err, &Canon) && Canon);
    //members come in the order of their addresses, each once: a folder's name sorts with its '/', an inner container's
    //with its ':' (so "a.b" comes before the folder "a", and "x" before "x#ZIP")
    const auto Mem = [&](const char *Tree) { return Node10::Read(std::string(R"J({"FILES":{"a.zip":[1,"bafyA"],"a.zip#ZIP":)J") + Tree + "}}", nullptr, nullptr, Err); };
    CHECK(Mem(R"J({"a.b":[1,"c1"],"a":{"x":[1,"c2"]},"b":[1,"c3"],"b#ZIP":{"m":[1,"c4"]},"c":[1,"c5"]})J"));
    CHECK(!Mem(R"J({"b":[1,"c3"],"a":[1,"c1"]})J"));
    CHECK(!Mem(R"J({"a":{"x":[1,"c2"]},"a.b":[1,"c1"]})J"));
    CHECK(!Mem(R"J({"d":{"y":[1,"c1"],"x":[1,"c2"]}})J"));
    CHECK(!Mem(R"J({"b#ZIP":{"m":[1,"c4"]},"b":[1,"c3"]})J"));
    //a member and a folder of members of one name (an MPQ holds both): the folder's key ends in '/', and only then
    CHECK(!Mem(R"J({"a":[1,"c1"],"a":{"x":[1,"c2"]}})J"));
    CHECK(!Mem(R"J({"a":null,"a":{"x":[1,"c2"]}})J"));
    CHECK(Mem(R"J({"a":[1,"c1"],"a#ZIP":{"m":[1,"c0"]},"a.b":[1,"c3"],"a/":{"x":[1,"c2"]},"b":[1,"c4"]})J"));
    CHECK(!Mem(R"J({"a/":{"x":[1,"c2"]}})J"));                                      // no member of that name beside it
    CHECK(!Mem(R"J({"a":[1,"c1"],"a/":[1,"c2"]})J"));                               // a key that ends in '/' is a folder
    std::vector<std::string> Both;
    CHECK(Node10::Read(std::string(R"J({"FILES":{"a.zip":[1,"bafyA"],"a.zip#ZIP":{"a":[1,"c1"],"a/":{"x":[1,"c2"]}}}})J"), nullptr,
                       [&](const std::string &A, bool, uint64_t, const std::string &) { Both.push_back(A); return true; }, Err));
    CHECK(Both.size() == 2 && Both[0] == "a.zip#ZIP:a" && Both[1] == "a.zip#ZIP:a/x");
    CHECK(Node10::Check(json::parse(R"J({"FILES":{"a.zip":[1,"bafyA"],"a.zip#ZIP":{"a":[1,"c1"],"a/":{"x":[1,"c2"]}}}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"a.zip":[1,"bafyA"],"a.zip#ZIP":{"a/":{"x":[1,"c2"]}}}})J")).empty());
    {
        std::ostringstream Ob;
        Node10::MemberTree Tb(Ob);
        CHECK(Tb.Add("a", false, 1, "c1", Err) && Tb.Add("a#ZIP:m", false, 1, "c0", Err) && Tb.Add("a.b", false, 1, "c3", Err) && Tb.Add("a/x", false, 1, "c2", Err) && Tb.Add("b/y", false, 1, "c5", Err));
        Tb.Finish();
        CHECK_EQ(Ob.str(), std::string(R"J({"a":[1,"c1"],"a#ZIP":{"m":[1,"c0"]},"a.b":[1,"c3"],"a/":{"x":[1,"c2"]},"b":{"y":[1,"c5"]}})J"));
    }
    CHECK(Node10::Check(json::parse(R"J({"FILES":{"a.zip":[1,"bafyA"],"a.zip#ZIP":{"a.b":[1,"c1"],"a":{"x":[1,"c2"]}}}})J")).empty());
    CHECK(!Node10::Check(json::parse(R"J({"FILES":{"a.zip":[1,"bafyA"],"a.zip#ZIP":{"b":[1,"c3"],"a":[1,"c1"]}}})J")).empty());
    //a folder that holds nothing but a container's contents (of a file the node does not list) is no folder of the node
    //read: not "a folder that must exist"
    json Sh;
    CHECK(Node10::Read(std::string(R"J({"LABEL":"a","FILES":{"keep":{"k.txt":[1,"c1"]},"only":{"deep":{"old.zip#ZIP":{"m":[1,"c2"]}}},"must":{}}})J"), &Sh, nullptr, Err));
    CHECK_EQ(Sh.dump(), std::string(R"J({"LABEL":"a","FILES":{"keep":{"k.txt":[1,"c1"]},"must":{}}})J"));
    //a contents key's file name is held to the rules of a name
    CHECK(!Node10::Read(std::string(R"J({"FILES":{"..#ZIP":{"m":[1,"c2"]}}})J"), &Sh, nullptr, Err));
    //a reader that has what it came for stops the pass, and that is no failure
    int N = 0;
    CHECK(Node10::Read(std::string(kTree), nullptr, [&](const std::string &, bool, uint64_t, const std::string &) { return ++N < 2; }, Err));
    CHECK_EQ(N, 2);
}

//A node is written from its shallow form and its members in address order, and reads back as both. Teeth: place a
//container's contents anywhere but after its file, lose the comma between two folders that close, close only one of
//several folders that close together, write an inner container flat, take members out of order, or write bytes other
//than the compact form of the same node.
TEST(node10_a_node_is_written_with_its_members)
{
    json Shallow; std::string Err;
    std::map<std::string, std::vector<Seen>> ByContents;                          // a contents' address -> its members
    CHECK(Node10::Read(std::string(kTree), &Shallow, [&](const std::string &A, bool Gone, uint64_t Size, const std::string &Cid) {
        const size_t C = A.find(':', A.find('#')); ByContents[A.substr(0, C)].push_back({ A.substr(C + 1), Gone, Size, Cid }); return true; }, Err));
    CHECK_EQ(ByContents.size(), size_t(2));
    for (const auto &[A, Ms] : ByContents) CHECK(Node10::AddContents(Shallow, A, Err));
    //and one for a file the node does not list (its parent has it; only now is it opened), in a folder it does not have
    CHECK(Node10::AddContents(Shallow, "%GameDir%/new/dir/old.zip#ZIP", Err));
    CHECK(Node10::AddContents(Shallow, "%GameDir%/new/dir/old.zip#ZIP", Err));     // (twice is once)
    ByContents["%GameDir%/new/dir/old.zip#ZIP"].push_back({ "m.txt", false, 2, "bafyN" });
    CHECK(!Node10::AddContents(Shallow, "%GameDir%/game.exe/x.zip#ZIP", Err));     // under a file
    CHECK(!Node10::AddContents(Shallow, "%WHEN2%/%GameDir%/x.pak#PAK", Err));      // no such branch
    CHECK(!Node10::AddContents(Shallow, "%GameDir%/a.ini#INI:k", Err));            // an edit is no contents
    struct From : Node10::ContentsSource
    {
        std::map<std::string, std::vector<Seen>> *By = nullptr;
        size_t Asked = 0;
        std::vector<std::string> Of(const std::string &File) override
        {
            std::vector<std::string> Encs;
            for (const auto &[A, Ms] : *By) if (A.size() > File.size() && A.compare(0, File.size(), File) == 0 && A[File.size()] == '#') Encs.push_back(A.substr(File.size() + 1));
            return Encs;
        }
        bool Write(const std::string &Address, std::ostream &O, std::string &E) override
        {
            ++Asked;
            std::vector<Seen> Ms = (*By)[Address];
            std::sort(Ms.begin(), Ms.end(), [](const Seen &X, const Seen &Y) { return X.A < Y.A; });
            Node10::MemberTree T(O);
            for (const Seen &M : Ms) if (!T.Add(M.A, M.Gone, M.Size, M.Cid, E)) return false;
            T.Finish();
            return true;
        }
    } Contents;
    Contents.By = &ByContents;
    std::ostringstream Out;
    CHECK(Node10::Write(Out, Shallow, &Contents, Err));
    CHECK_EQ(Contents.Asked, size_t(3));
    //the same node: its members sorted by address inside each container, everything else as written
    json Want = json::parse(kTree);
    Want["FILES"]["%GameDir%"]["Data"]["Meshes.bsa#BSA"] = json::parse(R"J({"inner.zip":[4,"bafyI"],"inner.zip#ZIP":{"a:b.txt":[1,"bafyT"]},"meshes":{"old.nif":null,"rock.nif":[5,"bafyR"]}})J");
    Want["FILES"]["%GameDir%"]["new"] = json::parse(R"J({"dir":{"old.zip#ZIP":{"m.txt":[2,"bafyN"]}}})J");
    CHECK_EQ(Out.str(), Want.dump());
    CHECK(Node10::Check(json::parse(Out.str())).empty());
    //a node with no FILES gets one, where the format's order has it
    json Bare = json::parse(R"J({"LABEL":"a","TAKE":{"bafyP":true},"EXEC":{}})J");
    CHECK(Node10::AddContents(Bare, "x.zip#ZIP", Err));
    CHECK_EQ(Bare.dump(), std::string(R"J({"LABEL":"a","TAKE":{"bafyP":true},"FILES":{"x.zip#ZIP":{}},"EXEC":{}})J"));
    //without a writer of contents it is the compact form, byte for byte
    std::ostringstream Plain;
    CHECK(Node10::Write(Plain, json::parse(kTree), nullptr, Err));
    CHECK_EQ(Plain.str(), Node10::Canonical(json::parse(kTree)));
    //members out of order, and what is no member, are refused; no member at all is an empty tree
    std::ostringstream O2;
    Node10::MemberTree T(O2);
    CHECK(T.Add("b", false, 1, "bafyB", Err));
    CHECK(!T.Add("a", false, 1, "bafyA", Err));
    CHECK(!T.Add("c//d", false, 1, "bafyA", Err));
    for (const char *NoMember : { "x.zip#ZIP", "x.zip#ZIP#rec", "x.zip#ZIP:", "", "a/../b" })
    {
        std::ostringstream O3;
        Node10::MemberTree T3(O3);
        CHECK(!T3.Add(NoMember, false, 1, "bafyA", Err));
    }
    std::ostringstream O4;
    Node10::MemberTree T4(O4);
    T4.Finish();
    CHECK_EQ(O4.str(), std::string("{}"));
    //folders of members that close together (four of them, an inner container's contents among them; then one) before
    //the next member: each closes, and what follows takes its comma
    std::ostringstream O5;
    Node10::MemberTree T5(O5);
    CHECK(T5.Add("a/b/c.txt", false, 1, "bafyC", Err) && T5.Add("a/b/d.zip", false, 2, "bafyD", Err) && T5.Add("a/b/d.zip#ZIP:x/y.txt", false, 3, "bafyY", Err)
          && T5.Add("e/f.txt", false, 4, "bafyF", Err) && T5.Add("g.txt", true, 0, std::string(), Err));
    T5.Finish();
    CHECK_EQ(O5.str(), std::string(R"J({"a":{"b":{"c.txt":[1,"bafyC"],"d.zip":[2,"bafyD"],"d.zip#ZIP":{"x":{"y.txt":[3,"bafyY"]}}}},"e":{"f.txt":[4,"bafyF"]},"g.txt":null})J"));
    CHECK(Node10::IsMemberAddress("a/x.zip#ZIP:m") && Node10::IsMemberAddress("a/x.zip#ZIP:in.zip#ZIP:m") && !Node10::IsMemberAddress("a/x.zip")
          && !Node10::IsMemberAddress("a/x.zip#ZIP") && !Node10::IsMemberAddress("a/x.zip#ZIP#rec") && !Node10::IsMemberAddress("a/x.zip#ZIP:in.zip#ZIP#gap")
          && !Node10::IsMemberAddress("%v:dword%/a"));
}
