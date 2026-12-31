// A package's storage as shared (storagelisting.h): which paths and CIDs a peer may name, the listing kept beside the
// nodes, and what a download would fetch. And a gen 10 node file as a receiver checks it (NodeGraph::VerifyGen10Bytes).

#include <cstring>
#include "vgtest.h"
#include "storagelisting.h"
#include "nodegraph.h"
#include "node10.h"
#include "cid.h"

#include <filesystem>
#include <vector>
#include <fstream>
#include <unistd.h>

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

fs::path Fresh(const char *Tag)
{
    fs::path D = fs::temp_directory_path() / (std::string("vg_storage_") + Tag + "_" + std::to_string(getpid()));
    fs::remove_all(D);
    fs::create_directories(D);
    return D;
}

std::string CidOf(const std::string &B)
{
    size_t At = 0;
    return Cid::OfContent([&](char *O, size_t N) { const size_t K = std::min(N, B.size() - At); std::memcpy(O, B.data() + At, K); At += K; return K; });
}

} // namespace

//A path a peer names is a plain path in the package, or the package is not taken: nothing escapes the folder, hides, or
//names what Windows cannot hold; a CID is the recipe's for its size (one raw block up to 256 KiB, a file DAG above).
//Teeth: accept "..", a leading '/', a hidden part, a backslash, a control byte, a device name, a trailing dot, a path
//past 31 folders; accept a raw block for 300 KiB, a file DAG for 10 bytes, a CID of another alphabet, no size.
TEST(storage_paths_and_cids_a_peer_may_name)
{
    using StorageListing::PathRefused;
    using StorageListing::CidRefused;
    CHECK(PathRefused("data.bin").empty());
    CHECK(PathRefused("libraries/org/lwjgl/lwjgl-3.3.1.jar").empty());
    CHECK(PathRefused("Jazz\xC2\xB2 Resurrection 3.9.0 - Cache.vgtz").empty());     // UTF-8 is a name like any
    CHECK(PathRefused("dirs.json").empty());                                          // a loose .json is storage
    for (const std::string &Bad : std::vector<std::string>{ "", "../x", "a/../b", "/etc/passwd", "a//b", ".hidden", "a/.git/x", "a\\b", "c:x",
                                   std::string("a\x01" "b"), "NUL", "con.txt", "x.", "x ", "a/b/", "\xFF\xFE" })
    {
        CHECK(!PathRefused(Bad).empty());
        if (PathRefused(Bad).empty()) std::fprintf(stderr, "  accepted: '%s'\n", Bad.c_str());
    }
    std::string Deep;
    for (int I = 0; I < 31; ++I) Deep += "d/";
    CHECK(PathRefused(Deep + "f").empty());          // 31 folders deep: as deep as the CID cache walks
    CHECK(!PathRefused(Deep + "d/f").empty());       // 32: deeper
    for (const char *Bad8 : { "\xC0\xAF", "\xE0\x80\xAF", "\xED\xA0\x80", "\xF5\x80\x80\x80", "\xF0\x80\x80\xAF", "\xF4\x90\x80\x80" })
        CHECK(!PathRefused(Bad8).empty());           // overlong, a surrogate, past U+10FFFF
    CHECK(PathRefused("\xF0\x9F\x8E\xAE.txt").empty());   // a real 4-byte character
    CHECK(!PathRefused(std::string(5000, 'a')).empty());

    const std::string Raw = CidOf("hello"), Dag = CidOf(std::string(300 << 10, 'x'));
    CHECK(Raw.rfind("bafkrei", 0) == 0 && Dag.rfind("Qm", 0) == 0);
    CHECK(CidRefused(Raw, 5).empty());
    CHECK(CidRefused(Raw, 262144).empty());
    CHECK(!CidRefused(Raw, 262145).empty());
    CHECK(CidRefused(Dag, 300 << 10).empty());
    CHECK(!CidRefused(Dag, 10).empty());
    CHECK(!CidRefused(Dag, -1).empty());
    CHECK(!CidRefused("bafybeigdyrzt5sfp7udm7hu76uh7y26nf3efuylqabf3oclgtqy55fbzdi", 10).empty());   // a folder (dag-pb v1)
    CHECK(!CidRefused(Raw.substr(0, 58) + "1", 5).empty());                                             // not base32
    CHECK(!CidRefused("Qm" + std::string(44, '0'), 300 << 10).empty());                                // '0' is not base58
}

//The listing kept beside the nodes reads back as written, and what a download would fetch is what it names and the
//folder does not hold at that size; a listing a peer could have spoilt (a path out of the folder, a CID unlike its size)
//reads as no listing. Teeth: Missing by presence alone (the short file is taken for there); read an entry without
//checking it; write a listing not read back.
TEST(storage_listing_reads_back_and_names_what_is_missing)
{
    const fs::path D = Fresh("listing");
    const std::string A = "abc", B = std::string(300 << 10, 'b');
    { std::ofstream(D / "a.bin", std::ios::binary) << A; }
    fs::create_directories(D / "sub");
    { std::ofstream(D / "sub" / "b.bin", std::ios::binary) << "short"; }   // there, but not at its size
    json L = { {"a.bin", json::array({ 3, CidOf(A) })}, {"sub/b.bin", json::array({ B.size(), CidOf(B) })},
               {"gone.bin", json::array({ 3, CidOf("xyz") })} };
    std::string Err;
    CHECK(StorageListing::Write(D, L, &Err));
    json Back;
    CHECK(StorageListing::Read(D, Back, &Err));
    CHECK(Back == L);
    const auto M = StorageListing::Missing(D);
    CHECK_EQ(M.size(), size_t(2));
    bool SawB = false, SawGone = false;
    for (const auto &E : M) { SawB = SawB || E.Path == "sub/b.bin"; SawGone = SawGone || E.Path == "gone.bin"; }
    CHECK(SawB && SawGone);
    //A spoilt listing reads as none, and names nothing to fetch.
    for (const json &Bad : { json{ {"../a.bin", json::array({ 3, CidOf(A) })} }, json{ {"a.bin", json::array({ 300000, CidOf(A) })} },
                             json{ {"a.bin", json::array({ CidOf(A), 3 })} }, json::array() })
    {
        { std::ofstream(D / StorageListing::FileName, std::ios::binary) << Bad.dump(); }
        bool Has = false;
        CHECK(!StorageListing::Read(D, Back, &Err, &Has));
        CHECK(Has);
        CHECK(StorageListing::Missing(D).empty());
    }
    fs::remove(D / StorageListing::FileName);
    bool Has = true;
    CHECK(!StorageListing::Read(D, Back, &Err, &Has));
    CHECK(!Has);
    fs::remove_all(D);
}

//A gen 10 node file a peer sent is checked by the library's content recipe, whatever its size: one over one block (a
//file DAG, "Qm…") verifies as one of one block does; one that is not its CID's bytes, not in its canonical form, or no
//gen 10 node is refused; a gen 9 node still verifies as one. Teeth: refuse a node over one block (the 256 KiB bound
//kept); hash with the raw-block CID (a file DAG never matches); skip the canonical check; skip Check.
TEST(a_gen10_node_file_over_one_block_verifies_by_its_recipe)
{
    json Files = json::object();
    for (int I = 0; I < 4000; ++I)
    {
        char Name[64];
        std::snprintf(Name, sizeof Name, "level%05d.dat", I);
        Files["%GameDir%"]["levels"][Name] = json::array({ 0, CidOf("") });
    }
    const json Node = { {"LABEL", "Big"}, {"FILES", Files} };
    const std::string Bytes = Node.dump();
    CHECK(Bytes.size() > Cid::MaxNodeBytes);
    const std::string C = CidOf(Bytes);
    CHECK(C.rfind("Qm", 0) == 0);
    json J;
    std::string Err;
    CHECK(NodeGraph::VerifyGen10Bytes(Bytes, C, J, &Err));
    CHECK(J == Node);
    CHECK(!NodeGraph::VerifyGen10Bytes(Bytes, CidOf(Bytes + " "), J, &Err));                // not its CID
    const std::string Pretty = Node.dump(1);
    CHECK(!NodeGraph::VerifyGen10Bytes(Pretty, CidOf(Pretty), J, &Err));                  // not canonical
    const std::string Stray = R"({"userDataPath":"."})";
    CHECK(!NodeGraph::VerifyGen10Bytes(Stray, CidOf(Stray), J, &Err));                    // no gen 10 node
    const std::string Late = R"({"FILES":{},"LABEL":"x"})";                                // its fields out of order
    CHECK(!NodeGraph::VerifyGen10Bytes(Late, CidOf(Late), J, &Err));
    //A node whose values come every few bytes (here 20,000 options of one character each, a value every six bytes) would
    //parse into a tree many times its size: refused for its density before it is parsed, though it is a well-formed node.
    //(Every node of the staged library is at most a third of the bound.) Teeth: no density bound (it verifies).
    {
        json Vars = json::object();
        for (int I = 0; I < 20000; ++I) { char K[16]; std::snprintf(K, sizeof K, "v%05d", I); Vars[K] = { {"DEFAULT", "1"} }; }
        const json Dense = { {"LABEL", "Dense"}, {"VARS", Vars} };
        CHECK(Node10::Check(Dense).empty());
        const std::string DB = Dense.dump();
        CHECK(!NodeGraph::VerifyGen10Bytes(DB, CidOf(DB), J, &Err));
        CHECK(Err.find("denser") != std::string::npos);
    }
    //…and as a landed file, beside a gen 9 one
    const fs::path D = Fresh("gen10node");
    { std::ofstream(D / "big.json", std::ios::binary) << Bytes; }
    CHECK(NodeGraph::VerifyLanded(D / "big.json", C, &J, &Err));
    CHECK(!NodeGraph::VerifyLanded(D / "big.json", CidOf("x"), nullptr, &Err));
    const json Gen9 = { {"LABEL", "g9"}, {"LAYERS", json::array({ json{ {"ZIP", "a.zip"} } })} };
    const std::string B9 = Cid::Canonical(Gen9);
    { std::ofstream(D / "g9.json", std::ios::binary) << B9; }
    CHECK(NodeGraph::VerifyLanded(D / "g9.json", Cid::OfBytes(B9), &J, &Err));
    fs::remove_all(D);
}
