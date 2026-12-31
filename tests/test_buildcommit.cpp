// A commit (spec 29, section 4): a folder becomes one gen 10 node and the unit that makes the CIDs nothing made yet.
// The engine's own CID cache, which knows nothing of the builder, must find every file the node names made by the unit
// and checked (made and hashed); a second commit of the same bytes must need no storage at all; and the same folder
// must give the same bytes twice.
#include "d3proof.h"
#include "delta3.h"
#include "vgtest.h"
#include <functional>
#include "cid.h"
#include "commit.h"
#include "fold.h"
#include "nodegraph.h"
#include "nodelower.h"
#include "plan.h"
#include "node10.h"
#include "resolve.h"
#include "state.h"
#include "store.h"
#include "source.h"
#include "storedsource.h"
#include "unit.h"
#include "viewsource.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <zstd.h>
#include <zlib.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

std::string Root(const char *Name)
{
    const std::string D = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") + "/vg_commit_" + Name + "_" + std::to_string(::getpid());
    fs::remove_all(D);
    fs::create_directories(D);
    return D;
}

void Put(const std::string &Path, const std::string &Bytes)
{
    fs::create_directories(fs::path(Path).parent_path());
    std::ofstream(Path, std::ios::binary) << Bytes;
}

std::string Noise(size_t N, unsigned Seed)
{
    std::string S(N, '\0');
    uint32_t X = Seed * 2654435761u + 1;
    for (auto &C : S) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); }
    return S;
}

std::string Read(const std::string &P) { std::ifstream I(P, std::ios::binary); return std::string(std::istreambuf_iterator<char>(I), {}); }

std::string CidOfBytes(const std::string &X) { return Build::HashBytes(reinterpret_cast<const unsigned char *>(X.data()), X.size(), 1).Cid; }

// FILES is a tree (25.3). A node's own FILES by address (25.4: the names from the root joined by '/'), as a walk of the
// tree gives them: files, empty folders, links, removals (a folder's ".": null at the folder's address) and edits.
std::map<std::string, nlohmann::ordered_json> ByAddress(const nlohmann::ordered_json &Node)
{
    std::map<std::string, nlohmann::ordered_json> Out;
    if (Node.is_object() && Node.contains("FILES")) for (auto &[A, V] : Node10::FlatFiles(Node["FILES"])) { CHECK(!Out.count(A)); Out[A] = V; }
    return Out;
}

// The members of the containers a node file lists (25.3: under "<file>#<ENC>" beside the file, a tree), each by its
// address, the one its storage record names it by: its size and CID, or Gone (listed null). The record never repeats
// a member's size or CID (26): the node is where they are said.
struct MemberOf { bool Gone = false; uint64_t Size = 0; std::string Cid; };
std::map<std::string, MemberOf> NodeMembers(const std::string &NodeFile)
{
    std::map<std::string, MemberOf> Out;
    std::string Err;
    CHECK(Node10::Read(Read(NodeFile), nullptr, [&](const std::string &A, bool Gone, uint64_t Size, const std::string &Cid) {
        CHECK(!Out.count(A));
        Out[A] = { Gone, Size, Cid };
        return true; }, Err));
    if (!Err.empty()) std::fprintf(stderr, "    members of %s: %s\n", NodeFile.c_str(), Err.c_str());
    return Out;
}
// Whether the node lists the member at Address with this size (and this CID, when one is given).
bool NodeListsMember(const std::string &NodeFile, const std::string &Address, uint64_t Size, const std::string &Cid = std::string())
{
    const auto Ms = NodeMembers(NodeFile);
    const auto It = Ms.find(Address);
    const bool Ok = It != Ms.end() && !It->second.Gone && It->second.Size == Size && !It->second.Cid.empty() && (Cid.empty() || It->second.Cid == Cid);
    if (!Ok) std::fprintf(stderr, "    the node lists %s %s\n", Address.c_str(), It == Ms.end() ? "not at all" : It->second.Gone ? "as gone" : (std::to_string(It->second.Size) + " " + It->second.Cid).c_str());
    return Ok;
}
// A record's line for Address, after the address and its tab ("=\t<pieces>" for a member or a listed file: no size, no
// CID); "<none>" when the record has no line that begins with the address.
std::string LineOf(const std::string &Record, const std::string &Address)
{
    const size_t At = Record.find("\n" + Address + "\t");
    if (At == std::string::npos) return "<none>";
    const size_t From = At + Address.size() + 2, End = Record.find('\n', From);
    return Record.substr(From, End == std::string::npos ? End : End - From);
}

std::string MakeFolder(const std::string &R)
{
    const std::string F = R + "/src";
    Put(F + "/readme.txt", "hello\n");
    Put(F + "/empty.dat", "");
    Put(F + "/data/big.bin", Noise(3 * Cid::PieceBytes + 1234, 1));       // four pieces
    Put(F + "/data/copy.bin", Noise(3 * Cid::PieceBytes + 1234, 1));      // the same bytes: one line makes both
    Put(F + "/Data/Mixed Case.TXT", "case\n");
    Put(F + "/odd/a#b:c%d.txt", "escaped\n");
    Put(F + "/bin/run.sh", "#!/bin/sh\necho hi\n");
    fs::permissions(F + "/bin/run.sh", fs::perms::owner_exec, fs::perm_options::add);
    fs::create_directories(F + "/saves");                                  // an empty folder the game expects
    fs::create_symlink("../readme.txt", F + "/data/readme-link");
    return F;
}


// The members of a STORE zip as its local headers say (name, CRC field, stored bytes), walked from the start: an
// independent read of what the unit writer wrote (the engine's cache does not check member CRCs).
struct ZipMember { std::string Name; uint32_t Crc; std::string Data; };
std::vector<ZipMember> Members(const std::string &Zip)
{
    std::vector<ZipMember> Out;
    auto U16 = [&](size_t At) { return static_cast<uint32_t>(static_cast<unsigned char>(Zip[At]) | (static_cast<unsigned char>(Zip[At + 1]) << 8)); };
    auto U32 = [&](size_t At) { return U16(At) | (U16(At + 2) << 16); };
    size_t At = 0;
    while (At + 30 <= Zip.size() && U32(At) == 0x04034b50)
    {
        const uint32_t Crc = U32(At + 14), Size = U32(At + 18), NameLen = U16(At + 26), Extra = U16(At + 28);
        const std::string Name = Zip.substr(At + 30, NameLen);
        const size_t Data = At + 30 + NameLen + Extra;
        Out.push_back({ Name, Crc, Zip.substr(Data, Size) });
        if (Name == "RECORD.txt.zst")
        {   // (the record, compressed: given back as its text, by the name a reader asks for)
            const std::string &C = Out.back().Data;
            std::string T(ZSTD_getFrameContentSize(C.data(), C.size()), '\0');
            T.resize(ZSTD_decompress(T.data(), T.size(), C.data(), C.size()));
            Out.back() = { "RECORD.txt", Build::Crc32(0, T.data(), T.size()), T };
        }
        At = Data + Size;
    }
    return Out;
}

// The proof (d3proof.h): from the package folder alone, the node's state worked out again from the node files and held
// against the delta's map (paths, kinds, sizes, links, owners), every file made by the reader through WHERE and through
// the records alone and hashed against its CID. It is the builder's own judge of its own output, read back by another
// path (the reader), not the launch: the numbering a launch uses is held against the delta in the repack test below.
bool EngineMakesEveryFile(const std::string &Node, const std::string &, const std::string &)
{
    Build::D3::Prover P;
    Build::D3::Prover::Result Res;
    std::string Err;
    const bool Ok = P.Node(Node, &Res, Err);
    if (!Ok) std::fprintf(stderr, "    proof: %s\n", Err.c_str());
    return Ok;
}

} // namespace

// Teeth: a node naming a CID its unit does not make (a skipped line, a wrong add member, a seek table or zip CRC
// off by a byte), an escape missed in an address, a mode, folder or link dropped, or a node not in canonical bytes:
// each fails here: the delta is read back by the reader and held against the node files (d3proof.h).
TEST(commit_folder_makes_every_file_the_engine_can_produce_and_check)
{
    const std::string R = Root("make");
    const std::string F = MakeFolder(R);
    auto Store = Build::Table::Open(R + "/store");
    CHECK(Store != nullptr);
    Build::CommitResult Res;
    std::string Err;
    CHECK(Build::CommitFolder(F, R + "/pkg", "Game 1.0", Store.get(), &Res, &Err));
    CHECK(Err.empty());
    CHECK(Res.Files == 7);
    CHECK(Res.NewFiles == 6);                                              // copy.bin is big.bin's bytes
    CHECK(!Res.Unit.empty() && fs::exists(Res.Unit));

    const std::string Bytes = Read(Res.Node);
    const auto Node = nlohmann::ordered_json::parse(Bytes);
    CHECK(Node10::Check(Node).empty());
    CHECK(Node10::Canonical(Node) == Bytes);
    const auto &Files = Node["FILES"];
    // (a tree: a folder holds its children by name, each name with its escapes)
    CHECK(Files.contains("odd") && Files["odd"].contains("a%23b%3Ac%25d.txt") && Files["odd"]["a%23b%3Ac%25d.txt"].is_array());
    CHECK(Files.contains("bin") && Files["bin"].contains("run.sh") && Files["bin"]["run.sh"].size() == 3 && Files["bin"]["run.sh"][2] == "755");
    CHECK(Files.contains("saves") && Files["saves"].is_object() && Files["saves"].empty());
    CHECK(Files.contains("data") && Files["data"].contains("readme-link") && Files["data"]["readme-link"].contains("LINK") && Files["data"]["readme-link"]["LINK"] == "../readme.txt");
    CHECK(Files.contains("data") && Files["data"].contains("big.bin") && Files["data"]["big.bin"][1] == Cid::OfFile(F + "/data/big.bin"));
    for (auto It = Files.begin(); It != Files.end(); ++It) CHECK(It.key().find('/') == std::string::npos);   // (no key is a path)

    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache"));

    // The delta itself, read independently: its two members in the format's order (decision 38: its record and its new
    // bytes, nothing that names another delta), every member's CRC, the record's entries in bytewise path order: one for
    // each file, and a line for the folder and for the link (the record is the whole of the version's change).
    const auto Ms = Members(Read(Res.Unit));
    CHECK(Ms.size() == 2 && Ms[0].Name == "RECORD.txt" && Ms[1].Name == "NEW.zst");
    for (const auto &M : Ms) if (M.Name != "RECORD.txt") CHECK(Build::Crc32(0, M.Data.data(), M.Data.size()) == M.Crc);
    if (!Ms.empty())
    {
        const std::string &T = Ms[0].Data;
        CHECK(T.rfind("VGDELTA 3\nnode\t" + Res.NodeCid + "\nplain\nroot\n\n", 0) == 0);   // (its head: files only, all under one root)
        CHECK(T.find("\nbase\t") == std::string::npos);                     // (a root: everything it has is its own)
        delta3::Record Rec;
        std::string PErr;
        CHECK(delta3::ParseRecord(T, Rec, PErr));                            // (which refuses entries out of path order)
        CHECK(Rec.entries.size() == 9);
        CHECK(T.find("\ndata/copy.bin\t=\t./data/big.bin\t0.." + std::to_string(3 * Cid::PieceBytes + 1234) + "\n") != std::string::npos);   // the same bytes: stored once
        CHECK(T.find("\nempty.dat\t=\n") != std::string::npos);
        CHECK(T.find("\nodd/a%23b%3Ac%25d.txt\t=\tnew\t") != std::string::npos);
        CHECK(T.find("\nsaves/\n") != std::string::npos && T.find("\ndata/readme-link\t->\t../readme.txt\n") != std::string::npos);
        CHECK(T.find("bafk") == T.rfind("bafk") && T.find("Qm") == std::string::npos);   // (no CID but its node's: a file's is in the node)
    }

    // A second commit of the same bytes with no parent: a root stands alone, so it stores them again (SPEC_DELTA3: a
    // delta is closed over its base, and a root has none), and is made whole from its own delta.
    Build::CommitResult Again;
    CHECK(Build::CommitFolder(F, R + "/pkg", "Game 1.0 again", Store.get(), &Again, &Err));
    CHECK(!Again.Unit.empty());
    CHECK(Again.NewFiles == 6);
    CHECK(EngineMakesEveryFile(Again.Node, R + "/pkg", R + "/cache"));
    {
        std::vector<delta3::Listed> Es;
        std::string LErr;
        CHECK(delta3::List(Again.Unit, Again.NodeCid, Es, LErr) && !Es.empty());
        delta3::Reader Rd2;
        const auto Fm2 = Rd2.flatten(Again.Unit, LErr, Again.NodeCid);
        CHECK(Fm2 != nullptr);
        for (const delta3::Listed &E : Es)
            if (E.kind == 0 && Fm2)
            {   // (every part of every file its own new bytes)
                std::vector<delta3::Reader::FlatPartInfo> Ps;
                CHECK(Rd2.flatParts(Fm2, E.path, Ps));
                for (const auto &P2 : Ps) CHECK(P2.kind == 'n' && P2.delta == Again.Unit);
            }
    }
    CHECK(Build::CommitFolder(F, R + "/pkg", "Game 1.0", Store.get(), &Again, &Err) == false);   // never overwrites
    // Another package is whole on its own: the same bytes are made again there, not borrowed from this one.
    Build::CommitResult Other;
    CHECK(Build::CommitFolder(F, R + "/other", "Game 1.0", Store.get(), &Other, &Err));
    CHECK(Other.NewFiles == 6);
    CHECK(!Other.Unit.empty());
    fs::remove_all(R);
}

// Teeth: thread timing leaking into the bytes (frames written out of order, a member order that follows a hash map,
// a table not sorted) makes two commits of one folder differ.
TEST(commit_folder_is_deterministic)
{
    const std::string R = Root("same");
    const std::string F = MakeFolder(R);
    Build::CommitResult A, B;
    std::string Err;
    CHECK(Build::CommitFolder(F, R + "/a", "X", nullptr, &A, &Err));
    CHECK(Build::CommitFolder(F, R + "/b", "X", nullptr, &B, &Err));
    CHECK(Read(A.Node) == Read(B.Node));
    CHECK(Read(A.Unit) == Read(B.Unit));
    CHECK(A.NodeCid == B.NodeCid && !A.NodeCid.empty());
    fs::remove_all(R);
}

TEST(commit_folder_refuses_a_label_that_cannot_be_a_file)
{
    const std::string R = Root("label");
    const std::string F = MakeFolder(R);
    std::string Err;
    for (const char *L : { "", "a/b", ".hidden", "x:y" }) CHECK(!Build::CommitFolder(F, R + "/pkg", L, nullptr, nullptr, &Err));
    CHECK(!fs::exists(R + "/pkg") || fs::is_empty(R + "/pkg"));
    fs::remove_all(R);
}

namespace {
// A source from memory, carrying facts: what an adapter (a mounted view, an archive) gives a commit.
struct MemSource : Build::Source
{
    std::map<std::string, std::string> Files;
    nlohmann::ordered_json F;
    std::string Name() const override { return "memory"; }
    bool List(std::vector<Build::SourceEntry> *Out, std::string *) override
    {
        for (const auto &[P, B] : Files) { Build::SourceEntry E; E.Path = P; E.Size = B.size(); Out->push_back(E); }
        return true;
    }
    std::unique_ptr<Build::Flat> Bytes(const Build::SourceEntry &E, std::string *) override
    {
        const std::string &B = Files.at(E.Path);
        return std::make_unique<Build::Flat>(reinterpret_cast<const unsigned char *>(B.data()), B.size(), -1, false);
    }
    nlohmann::ordered_json Facts() const override { return F; }
};
}

// Teeth: a commit that only works from a folder, drops a source's facts, or puts them out of the format's field order
// (the node would not be well-formed gen 10, or not canonical), fails here; so does a floor on free space ignored.
TEST(a_commit_takes_any_source_and_its_facts)
{
    const std::string R = Root("source");
    MemSource S;
    S.Files["game.exe"] = std::string(300000, 'e');
    S.Files["data/a.txt"] = "a\n";
    S.F = { { "EXEC", { { "Play", { { "PATH", "%GameDir%/game.exe" } } } } }, { "REG", { { "32", { { "HKEY_CURRENT_USER\\Software\\X", { { "Lang", "en" } } } } } } },
            { "VARIANT", "Steam" } };
    Build::CommitResult Res;
    std::string Err;
    CHECK(Build::Commit(S, R + "/pkg", "From memory", nullptr, &Res, &Err));
    CHECK(Err.empty());
    const std::string Bytes = Read(Res.Node);
    const auto Node = nlohmann::ordered_json::parse(Bytes);
    CHECK(Node10::Check(Node).empty());
    CHECK(Node10::Canonical(Node) == Bytes);
    std::vector<std::string> Keys;
    for (auto It = Node.begin(); It != Node.end(); ++It) Keys.push_back(It.key());
    CHECK((Keys == std::vector<std::string>{ "LABEL", "VARIANT", "FILES", "REG", "EXEC" }));
    const std::string &Exe = S.Files["game.exe"];
    size_t At = 0;
    CHECK(Node["FILES"]["game.exe"][1] == Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, Exe.size() - At); std::memcpy(B, Exe.data() + At, K); At += K; return K; }));
    Build::CommitOptions O;
    O.MinFree = uint64_t(1) << 62;                                            // more than any disk has
    CHECK(!Build::Commit(S, R + "/pkg2", "Too big", nullptr, &Res, &Err, O));
    CHECK(Err.find("not enough room") != std::string::npos);
    fs::remove_all(R);
}

#include <zip.h>

namespace {
// A deflated zip (what a depot or an installer holds): members compressed, so storing it whole stores them compressed.
void MakeZip(const std::string &Path, const std::map<std::string, std::string> &Files)
{
    int Err = 0;
    zip_t *Z = zip_open(Path.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &Err);
    if (!Z) return;
    for (const auto &[N, B] : Files)
    {
        zip_source_t *S = zip_source_buffer(Z, B.data(), B.size(), 0);
        const zip_int64_t I = zip_file_add(Z, N.c_str(), S, ZIP_FL_OVERWRITE);
        zip_set_file_compression(Z, static_cast<zip_uint64_t>(I), ZIP_CM_DEFLATE, 9);
        zip_file_set_mtime(Z, static_cast<zip_uint64_t>(I), 1700000000, 0);   // (a fixed time: two builds' zips differ only where their members do)
    }
    zip_close(Z);
}
}

// Teeth: a container stored whole instead of decoded (its members compressed inside, never deduped or patched), a
// coded line the engine cannot make back, a content whose pieces miss a member or a gap, or a member made by nothing:
// each fails here, the engine's cache (which makes every coded line through the plugin, and hashes it) being the judge.
// And a member the node does not list in its container's contents (with its size and CID), or one whose record line
// repeats them (USER 31 December 2026: the members are the node's to list, the record names them and how they are made).
TEST(a_container_is_decoded_proven_and_its_members_stored_as_files)
{
    const std::string R = Root("decode");
    std::map<std::string, std::string> Files;
    for (int I = 0; I < 6; ++I) Files["data/level" + std::to_string(I) + ".txt"] = std::string(20000 + I * 977, static_cast<char>('a' + I)) + Noise(5000, I);
    Files["readme.txt"] = "hello zip\n";
    Files["maps/a#b.txt"] = Noise(5000, 77);               // ('#' is the address's own separator: escaped)
    fs::create_directories(R + "/src");
    MakeZip(R + "/src/game.pk3", Files);
    fs::copy_file(R + "/src/game.pk3", R + "/src/zcopy.pk3");   // (the same container twice: decoded once)
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Zipped", Store.get(), &Res, &Err, O));
    CHECK(Err.empty());
    CHECK(Res.Decoded == 1);
    CHECK(Res.Members == Files.size());
    const auto Ms = Members(Read(Res.Unit));
    std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    // the record says it as it is: the zip is closed from its content and its record by whatever closes ZIP records of
    // that layout (never a plugin's name); the content is the bytes between members and the members; each member is
    // new bytes; the second copy is the first, part by part
    CHECK(Tree.find("\ngame.pk3\t=\tZIP/") != std::string::npos && Tree.find("\tgame.pk3#ZIP\tgame.pk3#ZIP#rec\n") != std::string::npos);
    CHECK(Tree.find("\nplugin\t") == std::string::npos && Tree.find("\nenc\t") == std::string::npos);
    CHECK(Tree.find("\ngame.pk3#ZIP\t") != std::string::npos && Tree.find("\t./game.pk3#ZIP#gap\t0..") != std::string::npos && Tree.find("\t./game.pk3#ZIP:data/level3.txt\t0..") != std::string::npos);
    CHECK(Tree.find("\ngame.pk3#ZIP:data/level3.txt\t") != std::string::npos);
    // a member's line names it and how it is made, without its size or CID: the node lists them, in the zip's contents
    // beside the zip ("game.pk3#ZIP": a tree, the member's name escaped)
    CHECK(LineOf(Tree, "game.pk3#ZIP:maps/a%23b.txt").rfind("=\tnew\t", 0) == 0);
    CHECK(NodeListsMember(Res.Node, "game.pk3#ZIP:maps/a%23b.txt", 5000, CidOfBytes(Files["maps/a#b.txt"])));
    {
        const auto NJ = nlohmann::ordered_json::parse(Read(Res.Node), nullptr, false);
        const bool There = NJ.is_object() && NJ.contains("FILES") && NJ["FILES"].contains("game.pk3") && NJ["FILES"].contains("game.pk3#ZIP") && NJ["FILES"]["game.pk3#ZIP"].contains("maps")
                           && NJ["FILES"]["game.pk3#ZIP"]["maps"].contains("a%23b.txt");
        CHECK(There);
        if (There) CHECK(NJ["FILES"]["game.pk3#ZIP"]["maps"]["a%23b.txt"] == nlohmann::ordered_json::array({ 5000, CidOfBytes(Files["maps/a#b.txt"]) }));
        if (There) CHECK(NJ["FILES"]["game.pk3#ZIP"].contains("readme.txt") && NJ["FILES"]["game.pk3#ZIP"]["readme.txt"] == nlohmann::ordered_json::array({ 10, CidOfBytes("hello zip\n") }));
    }
    CHECK(NodeMembers(Res.Node).size() == 2 * Files.size());       // (each zip's eight, and nothing that is no member: no gap, no content)
    CHECK(Tree.find("\nzcopy.pk3\t=\t./game.pk3\t0..") != std::string::npos);
    CHECK(LineOf(Tree, "zcopy.pk3#ZIP:readme.txt") == "=\t./game.pk3#ZIP:readme.txt\t0..10");
    CHECK(NodeListsMember(Res.Node, "zcopy.pk3#ZIP:readme.txt", 10, CidOfBytes("hello zip\n")));
    // the reader makes both zips back, bit for bit, from what the delta holds (through its map, and through its record)
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

#include "decoders.h"
#include "storedsource.h"
#include <zstd.h>

// Where side inputs are looked for (decoders.json side_rules, as the migration proved them): from the container's folder,
// never above the root, a rooted path, wildcards and members kept as written; providers matched anywhere in an address.
TEST(side_inputs_are_looked_for_where_the_rules_say)
{
    using V = std::vector<std::vector<std::string>>;
    const auto Is = Build::SideCandidates("ISCAB", "disk1/data2.cab");
    // (beside it first, then in a sibling folder; the rules of the archive round add more places after these)
    CHECK(Is && Is->size() == 1 && !(*Is)[0].empty() && (*Is)[0][0] == "disk1/data1.hdr" && std::find((*Is)[0].begin(), (*Is)[0].end(), "*/data1.hdr") != (*Is)[0].end());
    // (a header the conversion wrote out beside the cabinet under its image's name, and one inside any image beside it:
    // Grand Theft Auto: Vice City's "(Install).bin__DATA1.HDR", whose images are not named "(Disc N)", 28 December)
    const auto Vc = Build::SideCandidates("ISCAB", "%GameDir%/DATA2.CAB");
    CHECK(Vc && std::find((*Vc)[0].begin(), (*Vc)[0].end(), "%GameDir%/*__DATA1.hdr") != (*Vc)[0].end());
    CHECK(Vc && std::find((*Vc)[0].begin(), (*Vc)[0].end(), "%GameDir%/*#CDSECTOR:data#ISO9660:DATA1.hdr") != (*Vc)[0].end());
    const auto Bx = Build::SideCandidates("BXF", "chr/c1000.tpfbdt.patch");
    CHECK(Bx && *Bx == V({ { "chr/c1000.tpfbhd.patch" } }));
    const auto Bi = Build::SideCandidates("BIFFKEY", "data/AREA.BIF");                 // (any case: the rule's own)
    CHECK(Bi && *Bi == V({ { "chitin.key", "data/chitin.key", "*.key", "data/*.key" } }));   // ../../ is above the root
    const auto Zs = Build::SideCandidates("ZSTDDICT", "romfs.bin#ROMFS:Model/a.bfres.zs");
    // (first at the root of the container the file is in, then at the package's root and under romfs/)
    CHECK(Zs && Zs->size() == 1 && (*Zs)[0].size() == 12 && (*Zs)[0][0] == "romfs.bin#ROMFS:Pack/ZsDic.pack.zs#ZSTD#SARC:zs.zsdic" && (*Zs)[0][1] == "Pack/ZsDic.pack.zs#ZSTD#SARC:zs.zsdic");
    // (each container it is inside, the innermost first, then the package's root: a file in a pack in the file system)
    const auto Zn = Build::SideCandidates("ZSTDDICT", "nand/a#b.nca#NCA:section1.romfs#ROMFS:AI/Node/x.byml.zs");
    CHECK(Zn && (*Zn)[0].size() == 15 && (*Zn)[0][0] == "nand/a#b.nca#NCA:section1.romfs#ROMFS:Pack/ZsDic.pack.zs#ZSTD#SARC:zs.zsdic");
    CHECK(Zn && (*Zn)[0].size() == 15 && (*Zn)[0][1] == "nand/a#b.nca#NCA:Pack/ZsDic.pack.zs#ZSTD#SARC:zs.zsdic" && (*Zn)[0][2] == "Pack/ZsDic.pack.zs#ZSTD#SARC:zs.zsdic");
    CHECK(Zn && (*Zn)[0].size() == 15 && (*Zn)[0][6] == "nand/a#b.nca#NCA:section1.romfs#ROMFS:Pack/ZsDic.pack.zs#ZSTD#SARC:pack.zsdic");
    const auto Zp = Build::SideCandidates("ZSTDDICT", "Model/a.bfres.zs");            // (no member: the package's root, asked once)
    CHECK(Zp && (*Zp)[0].size() == 9 && (*Zp)[0][0] == "Pack/ZsDic.pack.zs#ZSTD#SARC:zs.zsdic");
    const auto Pk = Build::SideCandidates("XCOMPCK", "a.zip#ZIP:units/xcom.pck");      // (a member's sibling member)
    CHECK(Pk && *Pk == V({ { "a.zip#ZIP:units/xcom.tab", "a.zip#ZIP:units/xcom.TAB" } }));
    CHECK(!Build::SideCandidates("BXF", "chr/c1000.tpf"));                             // not one of its containers
    CHECK(!Build::SideCandidates("ZIP", "a.zip"));                                     // no rule
    CHECK(Build::SideProvider("romfs.bin#ROMFS:Pack/ZsDic.pack.zs"));
    CHECK(Build::SideProvider("Pack/zsdic.pack.zs"));
    CHECK(!Build::SideProvider("Pack/ZsDic.pack.zs.bak") && !Build::SideProvider("Pack/MyZsDic.pack.zs"));
}

namespace {
void W(std::string &B, uint64_t V, int N, bool Be) { for (int I = 0; I < N; ++I) B += static_cast<char>(V >> (8 * (Be ? N - 1 - I : I))); }
void P(std::string &B, size_t At, uint64_t V, int N, bool Be) { for (int I = 0; I < N; ++I) B[At + I] = static_cast<char>(V >> (8 * (Be ? N - 1 - I : I))); }
void Pad(std::string &B, size_t A) { while (B.size() % A) B += '\0'; }

// A BHF3 header and its BDF3 data (the BXF plugin's test fixture): the data file is the container, the header its side.
void MakeBxf(const std::vector<std::pair<std::string, std::string>> &F, std::string *Bhd, std::string *Bdt)
{
    std::string &B = *Bhd, &D = *Bdt;
    B = std::string("BHF307D7R6\0\0", 12) + std::string("\x2E\x01\x01\x00", 4);
    W(B, F.size(), 4, true); W(B, 0, 4, true); W(B, 0, 4, true); W(B, 0, 4, true);
    const size_t Ent = B.size();
    B.append(F.size() * 24, '\0');
    std::vector<size_t> No;
    for (const auto &X : F) { No.push_back(B.size()); B += X.first; B += '\0'; }
    D = std::string("BDF307D7R6\0\0\0\0\0\0", 16);
    for (size_t I = 0; I < F.size(); ++I)
    {
        Pad(D, 16);
        const size_t At = D.size();
        D += F[I].second;
        const size_t E = Ent + I * 24;
        B[E] = 0x40;
        P(B, E + 4, F[I].second.size(), 4, true); P(B, E + 8, At, 4, true); P(B, E + 12, 100 + I, 4, true);
        P(B, E + 16, No[I], 4, true); P(B, E + 20, F[I].second.size(), 4, true);
    }
}

// An X-COM sprite pack and its index of 16-bit places (the XCOMPCK plugin's test fixture)
void MakePck(unsigned N, std::string *Pck, std::string *Tab)
{
    for (unsigned K = 0; K < N; ++K)
    {
        W(*Tab, Pck->size(), 2, false);
        const unsigned Seed = K * 13 + 1;
        *Pck += static_cast<char>(K % 5);
        for (int J = 0; J < 5; ++J) { *Pck += '\xFE'; *Pck += '\xD2'; }   // (drawn down past its 32nd row, as X-COM's frames are: the plugin asks it)
        for (unsigned I = 0; I < 20 + Seed % 30; ++I)
        {
            if (I % 7 == 3) { *Pck += '\xFE'; *Pck += static_cast<char>(1 + (Seed + I) % 40); }
            else *Pck += static_cast<char>((Seed * 31 + I * 7) % 0xFE);
        }
        *Pck += '\xFF';
    }
}

// A little-endian SARC (the SARC plugin's test fixture)
std::string MakeSarc(const std::vector<std::pair<std::string, std::string>> &F)
{
    std::string B = "SARC";
    W(B, 0x14, 2, false); B += "\xFF\xFE"; W(B, 0, 4, false); W(B, 0, 4, false); W(B, 0x100, 2, false); W(B, 0, 2, false);
    B += "SFAT"; W(B, 0xC, 2, false); W(B, F.size(), 2, false); W(B, 0x65, 4, false);
    const size_t Nodes = B.size();
    B.append(F.size() * 16, '\0');
    B += "SFNT"; W(B, 8, 2, false); W(B, 0, 2, false);
    const size_t Nb = B.size();
    for (size_t I = 0; I < F.size(); ++I)
    {
        P(B, Nodes + 16 * I + 4, 0x01000000u | static_cast<uint32_t>((B.size() - Nb) / 4), 4, false);
        B += F[I].first; B += '\0';
        while ((B.size() - Nb) % 4) B += '\0';
        P(B, Nodes + 16 * I, 0x1000u + I, 4, false);
    }
    Pad(B, 0x100);
    const size_t Data = B.size();
    P(B, 0x0C, Data, 4, false);
    for (size_t I = 0; I < F.size(); ++I)
    {
        Pad(B, 0x80);
        P(B, Nodes + 16 * I + 8, B.size() - Data, 4, false);
        B += F[I].second;
        P(B, Nodes + 16 * I + 12, B.size() - Data, 4, false);
    }
    P(B, 8, B.size(), 4, false);
    return B;
}

std::string Zstd(const std::string &In, const std::string &Dict = std::string())
{
    std::string Out(ZSTD_compressBound(In.size()), '\0');
    ZSTD_CCtx *C = ZSTD_createCCtx();
    const size_t N = Dict.empty() ? ZSTD_compressCCtx(C, Out.data(), Out.size(), In.data(), In.size(), 19)
                                  : ZSTD_compress_usingDict(C, Out.data(), Out.size(), In.data(), In.size(), Dict.data(), Dict.size(), 19);
    ZSTD_freeCCtx(C);
    Out.resize(ZSTD_isError(N) ? 0 : N);
    return Out;
}

}

// Teeth: a format with a side input decoded without it (refused), its side found in the wrong folder or case, a coded or
// open line that does not name the side (the engine cannot make or list it), or the side itself made by nothing.
TEST(a_container_reads_its_side_input_and_its_line_names_it)
{
    const std::string R = Root("sides");
    std::string Bhd, Bdt, Pck, Tab;
    MakeBxf({ { "chr\\c1000.flver", Noise(5000, 1) }, { "chr\\c1000.tpf", Noise(70000, 2) }, { "chr\\c1000.hkx", "x" } }, &Bhd, &Bdt);
    MakePck(180, &Pck, &Tab);
    Put(R + "/src/chr/c1000.tpfbdt", Bdt);
    Put(R + "/src/chr/c1000.tpfbhd", Bhd);
    Put(R + "/src/units/XCOM.PCK", Pck);                    // (its index named in capitals: found by the rule's .TAB)
    Put(R + "/src/units/XCOM.TAB", Tab);
    Put(R + "/src/other/c2000.tpfbdt", Bdt + "extra");      // (its header is not in its folder: kept whole, said why)
    CHECK(Pck.size() >= Build::DecodeMin());
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Sided", Store.get(), &Res, &Err, O));
    CHECK(Err.empty());
    CHECK(Res.Decoded == 1 && Res.Opened == 1);
    CHECK(Res.SideMissing == 1 && !Res.RefusedExamples.empty() && Res.RefusedExamples[0].find("other/c2000.tpfbdt: BXF: side input 1 not found") == 0);
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    const Build::Hashed HBhd = Build::HashBytes(reinterpret_cast<const unsigned char *>(Bhd.data()), Bhd.size(), 1);
    const Build::Hashed HTab = Build::HashBytes(reinterpret_cast<const unsigned char *>(Tab.data()), Tab.size(), 1);
    const Build::Hashed HPck = Build::HashBytes(reinterpret_cast<const unsigned char *>(Pck.data()), Pck.size(), 1);
    // the container's line names its side input, by its path, after its content and record
    CHECK(Tree.find("\nchr/c1000.tpfbdt\t=\tBXF/") != std::string::npos && Tree.find("\tchr/c1000.tpfbdt#BXF\tchr/c1000.tpfbdt#BXF#rec\tchr/c1000.tpfbhd\n") != std::string::npos);
    // the pack read in place with its index: it stays a file of new bytes, each member (named by the index) a range of
    // it, by its path: nothing for a reader to list again
    {   // (one stretch of the new bytes, wherever the version's stream put it)
        const size_t Q = Tree.find("\nunits/XCOM.PCK\t=\tnew\t");
        CHECK(Q != std::string::npos);
        unsigned long long Ra = 0, Rb = 0;
        CHECK(Q != std::string::npos && std::sscanf(Tree.c_str() + Q + 22, "%llu..%llu", &Ra, &Rb) == 2 && Rb - Ra == Pck.size());
        CHECK(Q != std::string::npos && Tree.substr(Q, Tree.find('\n', Q + 1) - Q) == "\nunits/XCOM.PCK\t=\tnew\t" + std::to_string(Ra) + ".." + std::to_string(Rb));
    }
    CHECK(Tree.find("\t" + HPck.Cid) == std::string::npos);                 // (the pack's CID is its node's to say)
    (void)HTab; (void)HBhd;
    {   // every member a range of the pack, each made by the reader from the delta alone and hashed to the CID the node
        // lists it with (its line names it and its range, and says neither its size nor its CID)
        size_t N = 0;
        delta3::Reader Rd;
        const auto Listed = NodeMembers(Res.Node);
        for (size_t At = Tree.find("\nunits/XCOM.PCK#XCOMPCK:"); At != std::string::npos; At = Tree.find("\nunits/XCOM.PCK#XCOMPCK:", At + 1))
        {
            const size_t E = Tree.find('\n', At + 1);
            const std::string L = Tree.substr(At + 1, E - At - 1);
            const size_t T1 = L.find('\t');
            CHECK(L.find("\t=\t./units/XCOM.PCK\t", T1) == T1);
            const auto Me = Listed.find(L.substr(0, T1));
            CHECK(Me != Listed.end() && !Me->second.Gone && !Me->second.Cid.empty());
            std::string OErr;
            const auto S = Rd.openByRecord(Res.Unit, L.substr(0, T1), OErr, Res.NodeCid);
            std::string B(S ? static_cast<size_t>(S->size()) : 0, '\0');
            CHECK(S && S->preadAll(B.data(), B.size(), 0) && Me != Listed.end() && B.size() == Me->second.Size && Build::HashBytes(reinterpret_cast<const unsigned char *>(B.data()), B.size(), 1).Cid == Me->second.Cid);
            ++N;
        }
        CHECK(N > 100);
        size_t InNode = 0;                                       // (and the node lists no member of the pack the record does not name)
        for (const auto &[A, M] : Listed) InNode += A.rfind("units/XCOM.PCK#XCOMPCK:", 0) == 0;
        CHECK_EQ(InNode, N);
    }
    CHECK(Tree.find("\nchr/c1000.tpfbdt#BXF:") != std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: a side input found in another version of the package (Metro 2033: the header of one depot's archives is a
// file of the other depot) stored at its bare path, where the version's records then show a file its node never
// listed; or not stored at all, so nothing makes the container.
TEST(a_side_input_from_another_version_is_a_part_and_no_file_of_this_one)
{
    const std::string R = Root("sideelse");
    std::string Bhd, Bdt;
    MakeBxf({ { "chr\\c1000.flver", Noise(5000, 1) }, { "chr\\c1000.tpf", Noise(70000, 2) }, { "chr\\c1000.hkx", "x" } }, &Bhd, &Bdt);
    Put(R + "/src/chr/c1000.tpfbdt", Bdt);
    Put(R + "/src/readme.txt", "hello");
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    const Build::Hashed HBhd = Build::HashBytes(reinterpret_cast<const unsigned char *>(Bhd.data()), Bhd.size(), 1);
    int Asked = 0;
    O.ElsewhereSide = [&](const std::string &Path, std::string *Cid, uint64_t *Size, std::string *Real, std::shared_ptr<Build::Flat> *Bytes) {
        if (Path != "chr/c1000.tpfbhd") return false;
        ++Asked;
        *Cid = HBhd.Cid; *Size = Bhd.size(); *Real = "chr/c1000.tpfbhd";
        *Bytes = std::make_shared<Build::Flat>(reinterpret_cast<const unsigned char *>(Bhd.data()), Bhd.size(), -1, false);
        return true; };
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Elsewhere", Store.get(), &Res, &Err, O));
    CHECK(Err.empty());
    CHECK(Asked == 1 && Res.SidesElsewhere == 1 && Res.Decoded == 1 && Res.SideMissing == 0 && Res.Refused == 0);
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    // the container's line names the header as a part; the header has a line of its own there, with its size and CID
    CHECK(Tree.find("\tchr/c1000.tpfbdt#BXF\tchr/c1000.tpfbdt#BXF#rec\tchr/c1000.tpfbhd#side\n") != std::string::npos);
    CHECK(Tree.find("\nchr/c1000.tpfbhd#side\t" + std::to_string(Bhd.size()) + "\t" + HBhd.Cid + "\t=\t") != std::string::npos);
    CHECK(Tree.find("\nchr/c1000.tpfbhd\t") == std::string::npos);
    {   // the version, as its records list it, has the two files its node lists and nothing else
        delta3::Reader Rd;
        std::string FErr;
        const auto Fm = Rd.flatten(Res.Unit, FErr, Res.NodeCid);
        std::vector<delta3::Listed> Ls;
        CHECK(Fm && Rd.flatList(Fm, Ls, FErr));
        std::vector<std::string> Files;
        for (const delta3::Listed &L : Ls) if (L.kind == 0) Files.push_back(L.path);
        CHECK(Files == std::vector<std::string>({ "chr/c1000.tpfbdt", "readme.txt" }));
        // and the header is made from the delta alone
        const auto S = Rd.openByRecord(Res.Unit, "chr/c1000.tpfbhd#side", FErr, Res.NodeCid);
        std::string B(S ? static_cast<size_t>(S->size()) : 0, '\0');
        CHECK(S && S->preadAll(B.data(), B.size(), 0) && B == Bhd);
    }
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: a dictionary inside a container decoded after the file that needs it (TotK's ZsDic.pack.zs: zstd, then SARC)
// not waited for (the file kept whole or read without it); the provider waiting for itself; in a later build, where
// the package made the provider already, its members not looked at again (the changed file kept whole).
TEST(a_side_inside_a_container_decoded_later_is_waited_for)
{
    const std::string R = Root("sidelater");
    std::string Dict;
    for (int I = 0; I < 200; ++I) Dict += "actor_" + std::to_string(I * 7919 % 1000) + "_bfres_model_texture_shader ";
    std::string Text;
    for (int I = 0; I < 400; ++I) Text += "actor_" + std::to_string(I * 104729 % 1000) + "_bfres_model_texture_shader " + std::to_string(I) + "\n";
    Text += Noise(6000, 9);                                 // (a frame over decode_min)
    const std::string Sarc = MakeSarc({ { "bcett.byml.zsdic", Noise(3000, 4) }, { "zs.zsdic", Dict } });
    Put(R + "/b1/Pack/ZsDic.pack.zs", Zstd(Sarc));
    Put(R + "/b1/Model/a.bfres.zs", Zstd(Text, Dict));
    CHECK(Zstd(Text, Dict).size() < Zstd(Text).size());     // (the dictionary is used)
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/b1", R + "/pkg", "One", Store.get(), &Res, &Err, O));
    CHECK(Err.empty());
    CHECK(Res.Decoded == 3 && Res.SideMissing == 0);       // ZsDic.pack.zs (ZSTD), its SARC, a.bfres.zs (ZSTDDICT)
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    const Build::Hashed HDict = Build::HashBytes(reinterpret_cast<const unsigned char *>(Dict.data()), Dict.size(), 1);
    (void)HDict;
    // the file's line names the dictionary where it is: a member of a container inside a container
    CHECK(Tree.find("\nModel/a.bfres.zs\t=\tZSTDDICT/") != std::string::npos && Tree.find("\tModel/a.bfres.zs#ZSTDDICT#rec\tPack/ZsDic.pack.zs#ZSTD:data#SARC:zs.zsdic\n") != std::string::npos);
    CHECK(Tree.find("\nPack/ZsDic.pack.zs\t=\tZSTD/") != std::string::npos);
    CHECK(Tree.find("\nPack/ZsDic.pack.zs#ZSTD:data\t") != std::string::npos && Tree.find("\t=\tSARC/") != std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    // the next build: the dictionary's container unchanged (made already), the file that needs it changed
    Put(R + "/b2/Pack/ZsDic.pack.zs", Zstd(Sarc));
    Put(R + "/b2/Model/a.bfres.zs", Zstd(Text + "one more line\n", Dict));
    Build::CommitResult Res2;
    Build::CommitOptions O2 = O; O2.Parent = Res.Node;
    CHECK(Build::CommitFolder(R + "/b2", R + "/pkg", "Two", Store.get(), &Res2, &Err, O2));
    CHECK(Err.empty());
    CHECK(Res2.Decoded == 1 && Res2.Probed == 2 && Res2.SideMissing == 0);
    const auto Ms2 = Members(Read(Res2.Unit));
    const std::string Tree2 = Ms2.empty() ? std::string() : Ms2[0].Data;
    CHECK(Tree2.find("\nModel/a.bfres.zs\t=\tZSTDDICT/") != std::string::npos && Tree2.find("\tPack/ZsDic.pack.zs#ZSTD:data#SARC:zs.zsdic\n") != std::string::npos);
    CHECK(Tree2.find("\nPack/") == std::string::npos);        // (nothing of the provider made twice: it is its base's)
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree2.c_str());
    CHECK(Tree2.find("\t=\t/Model/a.bfres.zs#ZSTDDICT") != std::string::npos);   // (the changed file's content: its parent's, and a few new bytes)
    CHECK(EngineMakesEveryFile(Res2.Node, R + "/pkg", R + "/cache3"));
    fs::remove_all(R);
}

// Teeth: the dictionary looked for at the package's root only (a console image's file system holds its own: Tears of
// the Kingdom's 23,350 files kept whole for want of it, 28 December); a file read with another container's dictionary.
TEST(a_dictionary_is_found_at_the_root_of_the_container_its_file_is_in)
{
    const std::string R = Root("sideroot");
    std::string Dict[2], Text[2];
    for (int D = 0; D < 2; ++D)
    {
        const std::string Word = D ? "_bfevfl_event_flow_node " : "_bfres_model_texture_shader ";
        for (int I = 0; I < 200; ++I) Dict[D] += "actor_" + std::to_string(I * 7919 % 1000) + Word;
        for (int I = 0; I < 400; ++I) Text[D] += "actor_" + std::to_string(I * 104729 % 1000) + Word + std::to_string(I) + "\n";
        Text[D] += Noise(6000, 9 + D);
    }
    // the game and its update, each a pack with its own dictionary at its own root
    fs::create_directories(R + "/b1/nand");
    MakeZip(R + "/b1/nand/base.zip", { { "Pack/ZsDic.pack.zs", Zstd(MakeSarc({ { "zs.zsdic", Dict[0] } })) }, { "Model/a.bfres.zs", Zstd(Text[0], Dict[0]) } });
    MakeZip(R + "/b1/nand/update.zip", { { "Pack/ZsDic.pack.zs", Zstd(MakeSarc({ { "zs.zsdic", Dict[1] } })) }, { "Event/a.bfevfl.zs", Zstd(Text[1], Dict[1]) } });
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/b1", R + "/pkg", "One", Store.get(), &Res, &Err, O));
    CHECK(Err.empty());
    CHECK(Res.SideMissing == 0 && Res.Refused == 0);
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
    CHECK(Tree.find("\tnand/base.zip#ZIP:Model/a.bfres.zs#ZSTDDICT#rec\tnand/base.zip#ZIP:Pack/ZsDic.pack.zs#ZSTD:data#SARC:zs.zsdic\n") != std::string::npos);
    CHECK(Tree.find("\tnand/update.zip#ZIP:Event/a.bfevfl.zs#ZSTDDICT#rec\tnand/update.zip#ZIP:Pack/ZsDic.pack.zs#ZSTD:data#SARC:zs.zsdic\n") != std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

namespace {
// A Chromium resource pack, version 4: its header, (id, offset) entries and a sentinel, then the resources
std::string MakeChromePak(const std::vector<std::string> &Res)
{
    std::string B;
    W(B, 4, 4, false); W(B, Res.size(), 4, false); B += '\x01';
    size_t At = 9 + (Res.size() + 1) * 6;
    for (size_t I = 0; I < Res.size(); ++I) { W(B, 100 + I, 2, false); W(B, At, 4, false); At += Res[I].size(); }
    W(B, 0, 2, false); W(B, At, 4, false);
    for (const std::string &X : Res) B += X;
    return B;
}
}

// Teeth: a rebuild trusted without its CID compared; a format named by its extension claiming another file; a file whose
// magic says it is plain (an ELF with a zip glued on) decoded; containers nested past decode_depth decoded.
TEST(decoding_keeps_to_its_rules_and_its_proof)
{
    const std::string R = Root("rules");
    auto U8 = [](const std::string &X) { return reinterpret_cast<const unsigned char *>(X.data()); };
    // a Chrome pak is CHROMEPAK's only by its extension
    const std::string Pak = MakeChromePak({ Noise(3000, 1), Noise(4000, 2) });
    const auto Named = Build::Detect(U8(Pak), Pak.size(), "res/chrome_100_percent.pak");
    CHECK(Named.K == Build::Detection::Container && std::any_of(Named.Ok.begin(), Named.Ok.end(), [](const Build::Candidate &C) { return C.Enc == "CHROMEPAK"; }));
    const auto Other = Build::Detect(U8(Pak), Pak.size(), "res/chrome_100_percent.bin");
    CHECK(std::none_of(Other.Ok.begin(), Other.Ok.end(), [](const Build::Candidate &C) { return C.Enc == "CHROMEPAK"; }));
    // an ELF is plain by its magic, whatever a plugin would make of the zip after it
    std::map<std::string, std::string> Files{ { "a.txt", Noise(6000, 3) } };
    MakeZip(R + "/z.zip", Files);
    const std::string Zip = Read(R + "/z.zip");
    CHECK(Build::Detect(U8(Zip), Zip.size(), "z.zip").K == Build::Detection::Container);
    const std::string Elf = std::string("\x7f" "ELF\x02\x01\x01", 7) + std::string(57, '\0') + Zip;
    CHECK(Build::Detect(U8(Elf), Elf.size(), "setup.bin").K == Build::Detection::Plain);
    // a leftover archive is named by ALL of its format's marks: MechWarrior 2's project is "PROJ" with "DDIT" at 12. A
    // text that opens with the word (GoldenEye's "PROJECT MIDAS" help, refused as an archive on 31 December) is plain;
    // a file with both marks that no plugin reads is still caught
    const std::string Help = "PROJECT MIDAS - ini help\r\n" + std::string(70000, 'x');
    CHECK(Build::Detect(U8(Help), Help.size(), "ge/midas_ini_help.txt").K == Build::Detection::Plain);
    const std::string Proj = std::string("PROJ\x01\x02\x03\x04\x05\x06\x07\x08" "DDIT", 16) + Noise(70000, 5);
    const auto Left = Build::Detect(U8(Proj), Proj.size(), "data/mw2.bin");
    CHECK(Left.K == Build::Detection::NoPlugin && Left.Type == "MechWarrior 2 project");
    // the proof: a rebuild must hash to the container's CID
    const auto D = Build::Detect(U8(Zip), Zip.size(), "z.zip");
    Build::Decoded Out;
    std::string E;
    const std::string ZipCid = Build::HashBytes(U8(Zip), Zip.size(), 1).Cid;
    Build::Arena Ar(R);
    CHECK(!D.Ok.empty() && Build::DecodeProven(D.Ok[0], U8(Zip), Zip.size(), ZipCid, Ar, &Out, &E));
    std::string Other2 = Zip; Other2[Other2.size() / 2] ^= 1;
    const std::string WrongCid = Build::HashBytes(U8(Other2), Other2.size(), 1).Cid;
    CHECK(!D.Ok.empty() && !Build::DecodeProven(D.Ok[0], U8(Zip), Zip.size(), WrongCid, Ar, &Out, &E) && E.find("made other bytes") != std::string::npos);
    // nested past the depth limit: the innermost containers are kept whole
    CHECK(Build::DecodeDepth() == 8);
    std::string Inner = Noise(6000, 5);
    for (int I = 0; I < 9; ++I) { MakeZip(R + "/n.zip", { { "level" + std::to_string(I) + ".bin", Inner } }); Inner = Read(R + "/n.zip"); }
    Put(R + "/src/nested.zip", Inner);
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Nested", Store.get(), &Res, &E, O));
    CHECK(Res.Decoded == 8);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

namespace {
// An Infinity Engine BIF (file entries only) and a KEY naming its resources (the BIFF plugin's test fixture)
std::string MakeBif(const std::vector<std::string> &Res)
{
    std::string B = "BIFFV1  ";
    W(B, Res.size(), 4, false); W(B, 0, 4, false); W(B, 20, 4, false);
    size_t At = 20 + 16 * Res.size();
    for (size_t I = 0; I < Res.size(); ++I) { W(B, I, 4, false); W(B, At, 4, false); W(B, Res[I].size(), 4, false); W(B, 0x3F4, 2, false); W(B, 0xABCD, 2, false); At += Res[I].size(); }
    for (const std::string &X : Res) B += X;
    return B;
}
std::string MakeKey(uint32_t BifSize, size_t N)
{
    std::string B = "KEY V1  ";
    const uint32_t Bo = 24, Names = Bo + 12, Ro = Names + 16;
    W(B, 1, 4, false); W(B, N, 4, false); W(B, Bo, 4, false); W(B, Ro, 4, false);
    W(B, BifSize, 4, false); W(B, Names, 4, false); W(B, 16, 2, false); W(B, 1, 2, false);
    std::string Nm = "data\\AREA.BIF"; Nm.resize(16, '\0'); B += Nm;
    for (size_t I = 0; I < N; ++I) { std::string R = "RES" + std::to_string(I); R.resize(8, '\0'); B += R; W(B, 0x3F4, 2, false); W(B, I, 4, false); }
    return B;
}
}

// Teeth: the container itself offered as its own side input; only the first set of side files tried (a bad header
// first, the right one second); a wildcard matching across folders.
TEST(side_files_are_tried_in_order_never_the_container_and_wildcards_stay_in_their_folder)
{
    auto U8 = [](const std::string &X) { return reinterpret_cast<const unsigned char *>(X.data()); };
    auto CidOf = [&](const std::string &X) { return Build::HashBytes(U8(X), X.size(), 1).Cid; };
    auto Side = [&](const std::string &Label, const std::string &X) { return Build::SideFile{ Label, CidOf(X), std::make_shared<Build::Flat>(U8(X), X.size(), -1, false) }; };
    std::string Bhd, Bdt;
    MakeBxf({ { "chr\\c1000.flver", Noise(5000, 1) }, { "chr\\c1000.tpf", Noise(70000, 2) } }, &Bhd, &Bdt);
    // the container offered as its own header: no side, never tried
    const Build::SideFinder Self = [&](const std::string &) { return std::vector<Build::SideFile>{ Side("chr/c1000.tpfbdt", Bdt) }; };
    CHECK(Build::Detect(U8(Bdt), Bdt.size(), "chr/c1000.tpfbdt", Self, CidOf(Bdt)).K == Build::Detection::SideMissing);
    // a header that does not read this data first, then the right one: the second set is taken
    std::string Bad = Bhd;
    for (size_t E = 0x20; E + 12 <= Bad.size() && E < 0x20 + 48; E += 24) P(Bad, E + 8, 0x7FFFFFF0, 4, true);   // (offsets past the data)
    const Build::SideFinder Two = [&](const std::string &) { return std::vector<Build::SideFile>{ Side("a/bad.tpfbhd", Bad), Side("chr/c1000.tpfbhd", Bhd) }; };
    const auto D = Build::Detect(U8(Bdt), Bdt.size(), "chr/c1000.tpfbdt", Two, CidOf(Bdt));
    CHECK(D.K == Build::Detection::Container && !D.Ok.empty() && D.Ok[0].Enc == "BXF" && !D.Ok[0].Sides.empty() && D.Ok[0].Sides[0].Cid == CidOf(Bhd));
    // "data/*.key" is a key in data/, not one in data/old/: the BIF is read without one
    const std::string R = Root("wild");
    std::vector<std::string> Res;
    for (int I = 0; I < 6; ++I) Res.push_back(Noise(1000, 20 + I));
    const std::string Bif = MakeBif(Res);
    Put(R + "/src/data/AREA.BIF", Bif);
    Put(R + "/src/data/old/chitin.key", MakeKey(static_cast<uint32_t>(Bif.size()), Res.size()));
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res1;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Wild", Store.get(), &Res1, &Err, O));
    const auto Ms = Members(Read(Res1.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    CHECK(Res1.Opened == 1 && Tree.find("BIFFKEY") == std::string::npos && LineOf(Tree, "data/AREA.BIF#BIFF:000000.2da") == "=\t./data/AREA.BIF\t116..1116");
    CHECK(NodeListsMember(Res1.Node, "data/AREA.BIF#BIFF:000000.2da", 1000, CidOf(Res[0])));   // (its size and CID: the node's to say)
    // the same key in data/ is the BIF's side input
    Put(R + "/src2/data/AREA.BIF", Bif);
    Put(R + "/src2/data/chitin.key", MakeKey(static_cast<uint32_t>(Bif.size()), Res.size()));
    Build::CommitResult Res2;
    CHECK(Build::CommitFolder(R + "/src2", R + "/pkg2", "Wild", Store.get(), &Res2, &Err, O));
    const auto Ms2 = Members(Read(Res2.Unit));
    const std::string Tree2 = Ms2.empty() ? std::string() : Ms2[0].Data;
    CHECK(LineOf(Tree2, "data/AREA.BIF#BIFFKEY:RES0.2da").rfind("=\t", 0) == 0 && Tree2.find("#BIFF:") == std::string::npos);
    CHECK(NodeListsMember(Res2.Node, "data/AREA.BIF#BIFFKEY:RES0.2da", 1000, CidOf(Res[0])));
    CHECK(EngineMakesEveryFile(Res2.Node, R + "/pkg2", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: a probed provider's member used as a side input but never stored (nothing would make it).
TEST(a_probed_member_named_as_a_side_input_is_stored)
{
    const std::string R = Root("probeside");
    std::string Dict;
    for (int I = 0; I < 200; ++I) Dict += "actor_" + std::to_string(I * 7919 % 1000) + "_bfres_model_texture_shader ";
    std::string Text;
    for (int I = 0; I < 400; ++I) Text += "actor_" + std::to_string(I * 104729 % 1000) + "_bfres_model_texture_shader " + std::to_string(I) + "\n";
    Text += Noise(6000, 9);
    const std::string Packed = Zstd(MakeSarc({ { "zs.zsdic", Dict } }));
    CHECK(Packed.size() < Build::DecodeMin());               // (stored whole in build one: small, and no provider there)
    Put(R + "/b1/Pack/ZsDic.pack.bin", Packed);
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/b1", R + "/pkg", "One", Store.get(), &Res, &Err, O));
    const std::string DictCid0 = Build::HashBytes(reinterpret_cast<const unsigned char *>(Dict.data()), Dict.size(), 1).Cid;
    // (the next builds follow build one: what it holds is their base's)
    O.Parent = Res.Node;
    // a probed member no line names as a side is not made: a node naming it is refused
    Put(R + "/b3/Pack/ZsDic.pack.zs", Packed);
    Build::FolderSource S3(R + "/b3");
    nlohmann::ordered_json N3;
    N3["LABEL"] = "Three";
    N3["FILES"] = { { "Pack/ZsDic.pack.zs", { Packed.size(), Build::HashBytes(reinterpret_cast<const unsigned char *>(Packed.data()), Packed.size(), 1).Cid } },
                    { "zs.zsdic", { Dict.size(), DictCid0 } } };
    Build::CommitOptions O3 = O; O3.NodeBytes = N3.dump();
    Build::CommitResult Res3;
    std::string E3;
    CHECK(!Build::Commit(S3, R + "/pkg", "Three", Store.get(), &Res3, &E3, O3) && E3.find("which no storage makes") != std::string::npos);
    Put(R + "/b2/Pack/ZsDic.pack.zs", Packed);              // (made already: probed for its dictionary)
    Put(R + "/b2/Model/a.bfres.zs", Zstd(Text, Dict));
    Build::CommitResult Res2;
    CHECK(Build::CommitFolder(R + "/b2", R + "/pkg", "Two", Store.get(), &Res2, &Err, O));
    CHECK(Err.empty() && Res2.Decoded == 1 && Res2.Probed >= 1);
    const auto Ms = Members(Read(Res2.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    const std::string DictCid = Build::HashBytes(reinterpret_cast<const unsigned char *>(Dict.data()), Dict.size(), 1).Cid;
    // the provider is its base's bytes under their old name; the dictionary inside it, which the base never opened, is
    // an entry of this delta because a line reads it
    CHECK(Tree.find("\nPack/ZsDic.pack.zs\t=\t/Pack/ZsDic.pack.bin\t0.." + std::to_string(Packed.size()) + "\n") != std::string::npos);
    CHECK(LineOf(Tree, "Pack/ZsDic.pack.zs#ZSTD:data#SARC:zs.zsdic").rfind("=\tnew\t", 0) == 0);
    CHECK(NodeListsMember(Res2.Node, "Pack/ZsDic.pack.zs#ZSTD:data#SARC:zs.zsdic", Dict.size(), DictCid));   // (listed by the node, inside the provider's contents)
    CHECK(Tree.find("\tPack/ZsDic.pack.zs#ZSTD:data#SARC:zs.zsdic\n") != std::string::npos);
    CHECK(EngineMakesEveryFile(Res2.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// A repack: a package whose storage keeps a zip whole (a plain file) becomes one whose zip is decoded. Its node, a
// staged one (FILES a flat list, indented), is written in the final form and is otherwise the node it was: its fields
// and their order, its FILES as the tree of the same addresses in the same order, each WHEN branch's too, and beside
// the zip the members the repack found in it (25.3; before 31 December 2026 the node was kept byte for byte, its
// members named only by the record). Teeth: a node rewritten in anything else (a field, a file, an order); the members
// left out of it; a file it names left unmade; the zip kept whole; a WHEN subtree's file at the same address as
// another missed.
TEST(a_repack_decodes_the_old_storage_and_keeps_the_node)
{
    const std::string R = Root("repack");
    std::map<std::string, std::string> Files;
    for (int I = 0; I < 4; ++I) Files["maps/m" + std::to_string(I) + ".bsp"] = Noise(9000, 40 + I);
    fs::create_directories(R + "/old");
    MakeZip(R + "/old/game.pk3", Files);
    const std::string Zip = Read(R + "/old/game.pk3");
    const std::string Cfg = "fov 90\n", Cfg2 = "fov 110\n";
    Put(R + "/old/a.cfg", Cfg);
    Put(R + "/old/b.cfg", Cfg2);
    auto CidOf = [](const std::string &X) { return Build::HashBytes(reinterpret_cast<const unsigned char *>(X.data()), X.size(), 1).Cid; };
    nlohmann::ordered_json N;
    N["LABEL"] = "Game 1.0";
    // (the review of 22 December: a TAKE entry with its own WHEN must not shift the WHEN branches' numbers; a name with
    // an escape in it must not be escaped twice; a second branch has its own number)
    const std::string Odd = "odd name\n", Cfg3 = "fov 70\n";
    Put(R + "/old/odd.cfg", Odd);
    Put(R + "/old/c.cfg", Cfg3);
    N["TAKE"] = { { "bafkreigm4sxd7fbkaeqv6tbnvmcwpgu3fwwh2yb6jeqqu6eyxrb5whw7sq", { { "WHEN", "dlc" } } } };
    N["FILES"] = { { "%GameDir%/game.pk3", { Zip.size(), CidOf(Zip) } }, { "%GameDir%/game.cfg", { Cfg.size(), CidOf(Cfg) } }, { "%GameDir%/a%23b%3Ac.cfg", { Odd.size(), CidOf(Odd) } } };
    N["WHEN"] = { { "wide", { { "FILES", { { "%GameDir%/game.cfg", { Cfg2.size(), CidOf(Cfg2) } } } } } },
                  { "tall", { { "FILES", { { "%GameDir%/game.cfg", { Cfg3.size(), CidOf(Cfg3) } } } } } } };
    const std::string NodeBytes = N.dump(1);                // (indented: not what the canonical dump would write)
    Put(R + "/old/Game 1.0.json", NodeBytes);
    std::string OErr;
    auto Src = Build::StoredSource::Open(N, { R + "/old" }, R + "/cache", R + "/scratch", "Game 1.0", &OErr);
    CHECK(Src != nullptr && OErr.empty() && Zip.size() > 4096);
    if (!Src) { fs::remove_all(R); return; }
    std::vector<Build::SourceEntry> L;
    CHECK(Src->List(&L, nullptr) && L.size() == 5);
    CHECK(std::any_of(L.begin(), L.end(), [](const Build::SourceEntry &E) { return E.Path == "%WHEN2%/%GameDir%/game.cfg"; }));
    CHECK(std::any_of(L.begin(), L.end(), [](const Build::SourceEntry &E) { return E.Path == "%GameDir%/a%23b%3Ac.cfg"; }));
    CHECK(std::any_of(L.begin(), L.end(), [](const Build::SourceEntry &E) { return E.Path == "%WHEN1%/%GameDir%/game.cfg"; }));
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache"; O.NodeBytes = NodeBytes;
    CHECK(Build::Commit(*Src, R + "/new", "Game 1.0", Store.get(), &Res, &Err, O));
    CHECK(Err.empty() && Res.Decoded == 1 && Res.Members == Files.size());
    {
        nlohmann::ordered_json Want = N, Dir = nlohmann::ordered_json::object();
        std::string NW;
        CHECK(Node10::NestNode(Want, NW));
        for (const auto &[K, V] : Want["FILES"]["%GameDir%"].items())
        {
            Dir[K] = V;
            if (K == "game.pk3") for (const auto &[M, B] : Files) Dir["game.pk3#ZIP"]["maps"][M.substr(5)] = nlohmann::ordered_json::array({ B.size(), CidOf(B) });
        }
        Want["FILES"]["%GameDir%"] = Dir;
        CHECK(Read(R + "/new/Game 1.0.json") == Want.dump());
        CHECK(Node10::Check(Want).empty() && Dir.size() == 4);
    }
    {   // a node file named with a leading dot keeps its name (".NET Runtime 10.0.14 (Linux x64).json")
        auto Dot = Build::StoredSource::Open(N, { R + "/old" }, R + "/cache", R + "/scratch6", ".Game", nullptr);
        Build::CommitResult Rd;
        std::string Ed;
        CHECK(Dot && Build::Commit(*Dot, R + "/newdot", ".Game", Store.get(), &Rd, &Ed, O) && fs::exists(R + "/newdot/.Game.json"));
        CHECK(fs::exists(R + "/newdot/Game.vgtz") && EngineMakesEveryFile(R + "/newdot/.Game.json", R + "/newdot", R + "/cachedot"));   // (a unit the engine's cache sees)
    }
    CHECK(EngineMakesEveryFile(R + "/new/Game 1.0.json", R + "/new", R + "/cache2"));
    {   // every file the node lists, at its address (Node10::EntryNumbers' keys: WHEN branches and escaped names
        // included), is an entry of the flattened version: what a launch that lays nodes over one another asks for
        const std::map<std::string, uint64_t> Nums = Node10::EntryNumbers(N);
        CHECK_EQ(Nums.size(), size_t(5));
        const std::map<std::string, std::string> Want = { { "%GameDir%/game.pk3", Zip }, { "%GameDir%/game.cfg", Cfg }, { "%GameDir%/a%23b%3Ac.cfg", Odd },
                                                           { "%WHEN1%/%GameDir%/game.cfg", Cfg2 }, { "%WHEN2%/%GameDir%/game.cfg", Cfg3 } };
        delta3::Reader Rd;
        std::string FErr;
        const auto Fm = Rd.flatten(Res.Unit, FErr, Res.NodeCid);
        CHECK(Fm != nullptr);
        for (const auto &[Addr, I] : Nums)
        {
            std::string WErr;
            const auto S = Fm ? Rd.openFlat(Fm, Addr, WErr) : nullptr;
            std::string B(S ? static_cast<size_t>(S->size()) : 0, '\0');
            CHECK(Want.count(Addr) && S && (B.empty() || S->preadAll(B.data(), B.size(), 0)) && B == Want.at(Addr));
        }
        CHECK(Members(Read(Res.Unit))[0].Data.find("\n%GameDir%/a%23b%3Ac.cfg\t=\tnew\t") != std::string::npos);
        CHECK(Members(Read(Res.Unit))[0].Data.find("%2523") == std::string::npos);
    }
    {   // the file listed under a condition is made too, at the address the source gives it
        delta3::Reader Rd;
        std::string WErr;
        const auto S = Rd.openByRecord(Res.Unit, "%WHEN1%/%GameDir%/game.cfg", WErr, Res.NodeCid);
        std::string B(S ? static_cast<size_t>(S->size()) : 0, '\0');
        CHECK(S && S->preadAll(B.data(), B.size(), 0) && B == Cfg2);
    }
    // the same files again into another package: every one known by its recipe, nothing read
    {
        auto Again = Build::StoredSource::Open(N, { R + "/old" }, R + "/cache", R + "/scratch3", "Game 1.0", nullptr);
        Build::CommitResult Res3;
        CHECK(Again && Build::Commit(*Again, R + "/new2", "Game 1.0", Store.get(), &Res3, &Err, O) && Res3.KnownByRecipe == 5);
    }
    // a node whose size for a file is not what its storage makes: no bytes
    {
        nlohmann::ordered_json N3 = N;
        N3["FILES"]["%GameDir%/game.cfg"] = { Cfg.size() - 1, CidOf(Cfg) };
        auto Wrong = Build::StoredSource::Open(N3, { R + "/old" }, R + "/cache", R + "/scratch4", "Game 1.0", nullptr);
        std::vector<Build::SourceEntry> L3;
        std::string BE;
        CHECK(Wrong && Wrong->List(&L3, nullptr));
        for (const auto &E : L3) if (E.Path == "%GameDir%/game.cfg") CHECK(!Wrong->Bytes(E, &BE) && BE.find("its storage makes") != std::string::npos);
    }
    // a given node naming a file no storage makes: refused, nothing written
    {
        nlohmann::ordered_json N4 = N;
        N4["FILES"]["%GameDir%/lost.bin"] = { 5, CidOf("lost!") };
        auto Src4 = Build::StoredSource::Open(N, { R + "/old" }, R + "/cache", R + "/scratch5", "Game 1.2", nullptr);
        Build::CommitOptions O4 = O; O4.NodeBytes = N4.dump();
        Build::CommitResult Res4;
        std::string E4;
        CHECK(Src4 && !Build::Commit(*Src4, R + "/new3", "Game 1.2", Store.get(), &Res4, &E4, O4) && E4.find("which no storage makes") != std::string::npos);
        CHECK(!fs::exists(R + "/new3/Game 1.2.json"));
    }
    // a node naming a file its storage does not make is refused before anything is written
    nlohmann::ordered_json N2 = N;
    N2["FILES"]["%GameDir%/lost.bin"] = { 5, CidOf("lost!") };
    std::string E2;
    auto Lost = Build::StoredSource::Open(N2, { R + "/old" }, R + "/cache", R + "/scratch2", "Game 1.1", &E2);
    CHECK(Lost == nullptr && E2.find("lost.bin") != std::string::npos);
    fs::remove_all(R);
}

namespace {
// A zip with each member stored or deflated as asked (a jar: images and some classes stored, the rest deflated)
void MakeMixedZip(const std::string &Path, const std::vector<std::tuple<std::string, std::string, bool>> &Files)
{
    int Err = 0;
    zip_t *Z = zip_open(Path.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &Err);
    if (!Z) return;
    for (const auto &[N, B, Stored] : Files)
    {
        zip_source_t *S = zip_source_buffer(Z, B.data(), B.size(), 0);
        const zip_int64_t I = zip_file_add(Z, N.c_str(), S, ZIP_FL_OVERWRITE);
        zip_set_file_compression(Z, static_cast<zip_uint64_t>(I), Stored ? ZIP_CM_STORE : ZIP_CM_DEFLATE, 9);
    }
    zip_close(Z);
}
}

// Teeth: a zip with stored members kept whole; a stored member stored twice (in the content's in-between bytes and
// again as a file); a stored member with the same bytes as a deflated one made by a range line the content is
// assembled from (a ring the engine cannot follow).
// (25 December: a stored member is a member of the content, a file of its own, where it was a range of the zip.)
TEST(a_zip_with_stored_members_is_decoded_and_they_are_stored_once)
{
    const std::string R = Root("stored");
    const std::string Png = Noise(20000, 61), Cls = std::string(9000, 'c') + Noise(3000, 62), Dup = std::string(8000, 'd') + Noise(2000, 63);
    fs::create_directories(R + "/src");
    std::vector<std::tuple<std::string, std::string, bool>> Files = {
        { "META-INF/MANIFEST.MF", "Manifest-Version: 1.0\n", false }, { "art/logo.png", Png, true }, { "a/B.class", Cls, false },
        { "x/dup.bin", Dup, true }, { "y/dup.bin", Dup, false } };
    MakeMixedZip(R + "/src/lib.jar", Files);
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Jar", Store.get(), &Res, &Err, O));
    CHECK(Err.empty() && Res.Decoded == 1 && Res.Refused == 0 && Res.Members == Files.size());
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    auto CidOf = [](const std::string &X) { return Build::HashBytes(reinterpret_cast<const unsigned char *>(X.data()), X.size(), 1).Cid; };
    const std::string Jar = Read(R + "/src/lib.jar");
    (void)Jar; (void)Cls;
    // the stored image: a member like the others, no range of the jar, its bytes in the unit once
    CHECK(LineOf(Tree, "lib.jar#ZIP:art/logo.png").rfind("=\t", 0) == 0);
    CHECK(NodeListsMember(Res.Node, "lib.jar#ZIP:art/logo.png", Png.size(), CidOf(Png)));
    CHECK(Tree.find("\t=\t./lib.jar\t") == std::string::npos);
    uint64_t Stored = 0;
    for (size_t I = 1; I < Ms.size(); ++I) Stored += Ms[I].Data.size();
    CHECK(Stored < Png.size() + 3000 + 2000 + 4000);
    // the duplicate: stored once (its deflated copy's bytes), the other the first by its path
    // (22 December: the first is whatever the version's stream found for it, new bytes or bytes the version already
    // holds; what matters is that the second costs nothing)
    CHECK(LineOf(Tree, "lib.jar#ZIP:x/dup.bin").rfind("=\t", 0) == 0);
    CHECK(NodeListsMember(Res.Node, "lib.jar#ZIP:x/dup.bin", Dup.size(), CidOf(Dup)));
    CHECK(LineOf(Tree, "lib.jar#ZIP:y/dup.bin") == "=\t./lib.jar#ZIP:x/dup.bin\t0.." + std::to_string(Dup.size()));
    CHECK(NodeListsMember(Res.Node, "lib.jar#ZIP:y/dup.bin", Dup.size(), CidOf(Dup)));
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: a container read in place kept whole when one of its members is decoded (the member's bytes stored twice: in
// the container and as its content), or its join left naming a member by a line that reads through the container.
TEST(a_container_read_in_place_is_made_of_its_members_once_one_of_them_is_decoded)
{
    const std::string R = Root("rejoin");
    std::string Txt;
    for (int I = 0; I < 3000; ++I) Txt += "line " + std::to_string(I * 7919 % 100003) + " of the readme, said once\n";
    fs::create_directories(R + "/src/data");
    MakeMixedZip(R + "/in.zip", { { "a/readme.txt", Txt, false } });
    std::vector<std::string> Rs;
    for (int I = 0; I < 3; ++I) Rs.push_back(Noise(1000, 40 + I));
    Rs.push_back(Read(R + "/in.zip"));
    for (int I = 0; I < 2; ++I) Rs.push_back(Noise(1000, 50 + I));
    const std::string Bif = MakeBif(Rs);
    Put(R + "/src/data/AREA.BIF", Bif);
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Rejoin", Store.get(), &Res, &Err, O));
    CHECK(Err.empty() && Res.Opened == 1 && Res.Decoded == 1 && Res.Refused == 0 && Res.Rejoined == 1);
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
    // no line is a range of the archive any more: it is made of its members, the zip by its own closed line
    CHECK(Tree.find("\t=\t./data/AREA.BIF\t") == std::string::npos);
    CHECK(Tree.find("\ndata/AREA.BIF#BIFF:000003.2da\t") != std::string::npos && Tree.find("\t=\tZIP/") != std::string::npos);
    // the zip's deflated bytes are nowhere in the unit: it holds the text once, and that is smaller than the zip
    uint64_t Stored = 0;
    for (size_t I = 1; I < Ms.size(); ++I) Stored += Ms[I].Data.size();
    CHECK(Stored < Bif.size());
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: a zip of stored members only (World of Goo 2's res.goo, 914 MB) taken for a closed container: its content is
// the zip itself, so nothing closes it, yet its members' ranges hung from it as from a closed root and no member decoded
// inside could take its bytes out of it. Every decoded member was stored twice (12.8 GB for a package staged at 1.8).
TEST(a_zip_of_stored_members_is_read_in_place_and_rejoined)
{
    const std::string R = Root("storedzip");
    std::string Txt;
    for (int I = 0; I < 3000; ++I) Txt += "line " + std::to_string(I * 7919 % 100003) + " of the manual, said once\n";
    fs::create_directories(R + "/src/game");
    MakeMixedZip(R + "/in.zip", { { "a/manual.txt", Txt, false } });
    const std::string Inner = Read(R + "/in.zip");
    MakeMixedZip(R + "/src/game/res.goo", { { "res/one.bin", Noise(3000, 71), true }, { "res/manual.zip", Inner, true }, { "res/two.bin", Noise(3000, 72), true } });
    const std::string Zip = Read(R + "/src/game/res.goo");
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Stored", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
    CHECK(Err.empty() && Res.Refused == 0 && Res.Rejoined == 1);
    // no line is a range of the zip: it is made of its members and the bytes between them, the inner zip by its closed line
    CHECK(Tree.find("\t=\t./game/res.goo\t") == std::string::npos);
    CHECK(Tree.find("\ngame/res.goo\t=\t./game/res.goo#ZIP#gap\t0..") != std::string::npos);
    CHECK(LineOf(Tree, "game/res.goo#ZIP:res/manual.zip").rfind("=\tZIP/", 0) == 0);
    CHECK(NodeListsMember(Res.Node, "game/res.goo#ZIP:res/manual.zip", Inner.size(), CidOfBytes(Inner)));
    // the inner zip's deflated bytes are nowhere in the unit: the noise, the text once, and little else
    uint64_t Stored = 0;
    for (size_t I = 1; I < Ms.size(); ++I) Stored += Ms[I].Data.size();
    CHECK(Stored < Zip.size());
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: a stored member of a zip that also has deflated members left a range of the zip: its bytes stay in the file of
// the bytes between members, and when it is a container itself (decoded, its content stored) they are stored twice.
TEST(a_stored_member_of_a_closed_zip_is_a_member_of_its_content)
{
    const std::string R = Root("storedinclosed");
    std::string Txt;
    for (int I = 0; I < 3000; ++I) Txt += "line " + std::to_string(I * 7919 % 100003) + " of the manual, said once\n";
    fs::create_directories(R + "/src/game");
    MakeMixedZip(R + "/in.zip", { { "a/manual.txt", Txt, false } });
    const std::string Inner = Read(R + "/in.zip");
    MakeMixedZip(R + "/src/game/data.zip", { { "res/one.bin", std::string(9000, 'x') + Noise(3000, 71), false }, { "res/manual.zip", Inner, true }, { "res/two.bin", Noise(3000, 72), true } });
    const std::string Zip = Read(R + "/src/game/data.zip");
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Mixed", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
    CHECK(Err.empty() && Res.Refused == 0);
    // the zip is closed, and no member is a range of it: the inner zip is closed too, the stored noise a file
    CHECK(Tree.find("\ngame/data.zip\t=\tZIP/") != std::string::npos);
    CHECK(Tree.find("\t=\t./game/data.zip\t") == std::string::npos);
    CHECK(LineOf(Tree, "game/data.zip#ZIP:res/manual.zip").rfind("=\tZIP/", 0) == 0);
    CHECK(NodeListsMember(Res.Node, "game/data.zip#ZIP:res/manual.zip", Inner.size(), CidOfBytes(Inner)));
    // the inner zip's deflated bytes are nowhere in the unit
    uint64_t Stored = 0;
    for (size_t I = 1; I < Ms.size(); ++I) Stored += Ms[I].Data.size();
    CHECK(Stored < 6000 + Inner.size() * 3 / 2);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: the same two levels down (World of Goo 2: a zip of stored images, each a head and a zstd stream; the image is
// read in place too, so the archive's member is a range and that member's member is the one decoded): the archive
// kept whole, with every stream's bytes in it and decoded beside it.
TEST(a_container_read_in_place_is_rejoined_through_a_member_read_in_place)
{
    const std::string R = Root("rejoin2");
    std::string Txt;
    for (int I = 0; I < 3000; ++I) Txt += "pixel row " + std::to_string(I * 7919 % 100003) + " of the picture, said once\n";
    fs::create_directories(R + "/src/data");
    std::vector<std::string> Rs;
    for (int I = 0; I < 3; ++I) Rs.push_back(Noise(1000, 40 + I));
    const std::string Image = std::string("IMG1 a head of thirty-two bytes.", 32) + Zstd(Txt);
    Rs.push_back(Image);
    for (int I = 0; I < 2; ++I) Rs.push_back(Noise(1000, 50 + I));
    const std::string Bif = MakeBif(Rs);
    Put(R + "/src/data/AREA.BIF", Bif);
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Rejoin2", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
    CHECK(Err.empty() && Res.Opened == 2 && Res.Decoded == 1 && Res.Refused == 0 && Res.Rejoined == 2);
    CHECK(Tree.find("\t=\t./data/AREA.BIF\t") == std::string::npos);
    CHECK(Tree.find("#ZSTWRAP:data.zst\t") != std::string::npos && Tree.find("\t=\tZSTD/") != std::string::npos);
    uint64_t Stored = 0;
    for (size_t I = 1; I < Ms.size(); ++I) Stored += Ms[I].Data.size();
    CHECK(Tree.find("\t=\t./data/AREA.BIF#BIFF:000003.2da#ZSTWRAP#gap\t0..32\t./data/AREA.BIF#BIFF:000003.2da#ZSTWRAP:data.zst\t0..") != std::string::npos);
    (void)Stored;
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: a zip of stored members none of which is decoded (a zip of pictures) marked made while no line makes it: its
// members are ranges of a CID nothing in the delta makes, and the commit fails. (25 December, the review's finding.)
TEST(a_zip_of_stored_plain_members_is_stored_as_the_file_it_is)
{
    const std::string R = Root("storedplain");
    fs::create_directories(R + "/src");
    MakeMixedZip(R + "/src/art.zip", { { "a.png", Noise(9000, 81), true }, { "b.png", Noise(7000, 82), true }, { "c.png", Noise(5000, 83), true } });
    const std::string Zip = Read(R + "/src/art.zip");
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Plain", Store.get(), &Res, &Err, O));
    CHECK(Err.empty() && Res.Refused == 0 && Res.Rejoined == 0);
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
    CHECK(Tree.find("\nart.zip\t=\tnew\t") != std::string::npos);
    // (its members: the zip's own stored bytes, no bytes of their own)
    // (named by the record, a line with no size or CID; the node lists it with both: bafkreie6qt…, the picture's)
    CHECK(LineOf(Tree, "art.zip#ZIP:a.png").rfind("=\t", 0) == 0);
    CHECK(CidOfBytes(Noise(9000, 81)) == "bafkreie6qt7h4yhutwbnmivlqvpzib7ac6bsltau5gdkugaukphnujypgy" && NodeListsMember(Res.Node, "art.zip#ZIP:a.png", 9000, CidOfBytes(Noise(9000, 81))));
    uint64_t Stored = 0;
    for (size_t I = 1; I < Ms.size(); ++I) Stored += Ms[I].Data.size();
    CHECK(Stored < Zip.size() + 2000);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// USER 12-29: a document is no archive. A Windows help file, a compiled HTML help file and an office document stay whole
// like a picture or a sound, loose or as a member of an archive that IS opened, whatever a plugin could make of them.
// Teeth: the document names (or the two help magics) out of the plain rules: the spreadsheet is opened as the zip it
// is, and the help files are asked of their plugins and refused.
TEST(a_help_file_or_an_office_document_is_left_whole_like_a_picture)
{
    const std::string R = Root("documents");
    fs::create_directories(R + "/src");
    std::string Sheet;
    for (int I = 0; I < 4000; ++I) Sheet += "<row r=\"" + std::to_string(I) + "\"><c t=\"s\"><v>" + std::to_string((I * 7919) % 613) + "</v></c></row>\n";
    MakeMixedZip(R + "/src/prices.xlsx", { { "xl/worksheets/sheet1.xml", Sheet, false }, { "[Content_Types].xml", "<Types/>", false } });
    MakeMixedZip(R + "/letter.docx", { { "word/document.xml", "<w:document>" + Sheet + "</w:document>", false } });   // (another document than the sheet: the same bytes would be one file stored once)
    MakeMixedZip(R + "/src/letter.zip", { { "letter.docx", Read(R + "/letter.docx"), true }, { "note.txt", Sheet, false } });
    // (a help file its plugin recognises: the magic, the directory's place, its stated size, and a directory whose
    // B+ tree magic reads: one empty leaf page. Random bytes after the magic are not asked of the plugin at all)
    auto Help = [](char Fill) {
        std::string H("\x3f\x5f\x03\x00\x10\x00\x00\x00\xff\xff\xff\xff", 12);
        const uint32_t Size = 16 + 9 + 38 + 1024 + 70000;       // (and free space after it: a file under decode_min is asked of no plugin)
        for (int K = 0; K < 4; ++K) H.push_back(static_cast<char>(Size >> (8 * K)));
        const uint32_t Used = 38 + 1024, Reserved = Used + 9;
        for (int K = 0; K < 4; ++K) H.push_back(static_cast<char>(Reserved >> (8 * K)));
        for (int K = 0; K < 4; ++K) H.push_back(static_cast<char>(Used >> (8 * K)));
        H.push_back('\x04');
        H += std::string("\x3b\x29\x02\x04\x00\x04", 6) + std::string("z4", 2) + std::string(14, '\0');
        H += std::string("\x00\x00\x00\x00\x00\x00\xff\xff\x01\x00\x01\x00\x00\x00\x00\x00", 16);
        H += std::string("\xf8\x03\x00\x00\xff\xff\xff\xff", 8) + std::string(1016, Fill) + std::string(70000, Fill);
        return H; };
    Put(R + "/src/manual.hlp", Help('\0'));
    Put(R + "/src/renamed.dat", Help('\x20'));                // (a help file under another name: by its first bytes)
    Put(R + "/src/guide.chm", "ITSF" + Noise(7000, 92));
    Put(R + "/src/renamed.bin", "ITSF" + Noise(6000, 95));    // (and a compiled HTML help file under another name)
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Documents", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\nerr %s refused %llu decoded %llu opened %llu\n", Tree.c_str(), Err.c_str(), (unsigned long long)Res.Refused, (unsigned long long)Res.Decoded, (unsigned long long)Res.Opened);
    CHECK(Err.empty() && Res.Refused == 0 && Res.InexactDecodes == 0);
    for (const char *Doc : { "prices.xlsx", "manual.hlp", "renamed.dat", "guide.chm", "renamed.bin" })
    {
        CHECK(Tree.find(std::string("\n") + Doc + "\t=\tnew\t") != std::string::npos);
        CHECK(Tree.find(std::string("\n") + Doc + "#") == std::string::npos);
    }
    // (the archive around a document is opened as ever; the document in it is a member, whole)
    CHECK(Tree.find("letter.zip#ZIP:note.txt") != std::string::npos);
    CHECK(Tree.find("letter.zip#ZIP:letter.docx#") == std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
    // the rule itself, entry by entry (the files above that are no real help files are asked of no plugin either way):
    // a document by its name whatever its bytes, a help file by its first bytes whatever its name
    auto Plain = [](const std::string &Head, const char *Name) { return Build::IsPlain(reinterpret_cast<const unsigned char *>(Head.data()), Head.size(), Name); };
    const std::string Zip("PK\x03\x04 and the rest of a zip's first bytes", 40), Ole("\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1 an OLE file", 24), Other("nothing that is known by its bytes", 34);
    for (const char *Name : { "a.docx", "a.xlsx", "a.pptx", "a.docm", "a.xlsm", "a.pptm", "a.dotx", "a.xltx", "a.odt", "a.ods", "a.odp", "A.XLSX" }) CHECK(Plain(Zip, Name));
    for (const char *Name : { "a.doc", "a.xls", "a.ppt" }) CHECK(Plain(Ole, Name));
    for (const char *Name : { "a.hlp", "A.HLP", "a.chm" }) CHECK(Plain(Other, Name));
    CHECK(Plain(std::string("\x3f\x5f\x03\x00 a help file's first bytes", 28), "dijoy.hl_#SZDD:data"));
    CHECK(Plain(std::string("ITSF a compiled HTML help file's first bytes", 44), "dxdiag.ch_#SZDD:data"));
    CHECK(!Plain(Zip, "a.zip") && !Plain(Zip, "a.pk3") && !Plain(Ole, "a.msi") && !Plain(Other, "a.dat"));
}

// Teeth: the next version of a zip read in place, its decoded member unchanged (so already made by the parent and not
// decoded again), marked made while no line of the new delta made it: World of Goo 2's second version failed with
// "nothing in this delta or its base makes it" after three hours. (25 December.)
TEST(the_next_version_of_a_zip_read_in_place_is_built_over_the_last)
{
    const std::string R = Root("storedzip2");
    fs::create_directories(R);
    std::string Txt;
    for (int I = 0; I < 3000; ++I) Txt += "line " + std::to_string(I * 7919 % 100003) + " of the manual, said once\n";
    MakeMixedZip(R + "/in.zip", { { "a/manual.txt", Txt, false } });
    const std::string Inner = Read(R + "/in.zip");
    auto Store = Build::Table::Open(R + "/store");
    std::string Prev;
    std::vector<Build::CommitResult> Rs;
    for (int V = 0; V < 3; ++V)
    {
        fs::remove_all(R + "/v");
        fs::create_directories(R + "/v/game");
        // (the second version changes a plain member; the third drops one)
        std::vector<std::tuple<std::string, std::string, bool>> In = { { "res/one.bin", Noise(3000, 71), true }, { "res/manual.zip", Inner, true }, { "res/two.bin", Noise(3000, V ? 73 : 72), true } };
        if (V == 2) In.erase(In.begin());
        MakeMixedZip(R + "/v/game/res.goo", In);
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(R + "/v", R + "/pkg", "Build " + std::to_string(V), Store.get(), &Res, &Err, O));
        CHECK(Err.empty() && Res.Refused == 0);
        CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2-" + std::to_string(V)));
        Rs.push_back(Res);
        Prev = Res.Node;
    }
    // the later versions hold what changed and little else: never the inner zip or the unchanged noise again
    for (int V = 1; V < 3 && V < static_cast<int>(Rs.size()); ++V)
    {
        const auto Ms = Members(Read(Rs[V].Unit));
        if (getenv("VG_SHOW_TREE") && !Ms.empty()) fprintf(stderr, "%s\n", Ms[0].Data.c_str());
        uint64_t Stored = 0;
        for (size_t I = 1; I < Ms.size(); ++I) Stored += Ms[I].Data.size();
        CHECK(Stored < (V == 1 ? 3000 + 1500 : 1500));
    }
    fs::remove_all(R);
}

// Teeth: a stored member listed after its deflated twin found inside the twin's bytes: its own stay in the bytes between
// members and are stored again.
TEST(a_stored_member_after_its_deflated_twin_is_stored_once)
{
    const std::string R = Root("twinfirst");
    const std::string Dup = std::string(8000, 'd') + Noise(6000, 91);
    fs::create_directories(R + "/src");
    // (and a stored member too short to be looked for in the content, with a deflated twin: it is the twin's copy, never a
    // range of the zip, which a reader could only take by making the whole zip again)
    MakeMixedZip(R + "/src/pak.zip", { { "a/dup.bin", Dup, false }, { "b/pad.txt", std::string(9000, 'p'), false }, { "t/small.txt", "twenty bytes, said..", false },
                                       { "u/small.txt", "twenty bytes, said..", true }, { "z/dup.bin", Dup, true } });
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Twin", Store.get(), &Res, &Err, O));
    CHECK(Err.empty() && Res.Refused == 0);
    const auto Ms = Members(Read(Res.Unit));
    uint64_t Stored = 0;
    for (size_t I = 1; I < Ms.size(); ++I) Stored += Ms[I].Data.size();
    CHECK(Stored < 6000 + 3000);                              // (the noise once, and little else)
    // (the unit's compression hides a second copy: the file of the bytes between members is the measure, headers only)
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    const size_t G = Tree.find("\npak.zip#ZIP#gap\t");
    CHECK(G != std::string::npos && std::stoull(Tree.substr(G + 17)) < 2000);
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
    CHECK(LineOf(Tree, "pak.zip#ZIP:u/small.txt").rfind("=\t./pak.zip#ZIP:t/small.txt\t0..20", 0) == 0);
    CHECK(NodeListsMember(Res.Node, "pak.zip#ZIP:u/small.txt", 20, CidOfBytes("twenty bytes, said..")));
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: the bytes between a container's members (a zip's headers and directory) kept inside the pieces line's own add
// (stored whole every build, never patched), or a pieces line naming a CID nothing makes: the next build's unit is as
// big as the headers again, or the engine cannot make the content, and this fails.
TEST(the_bytes_between_members_are_a_file_patched_over_the_last_build)
{
    const std::string R = Root("gapfile");
    std::map<std::string, std::string> Files;
    for (int I = 0; I < 3000; ++I) Files["levels/area_" + std::to_string(I / 100) + "/chunk_" + std::to_string(I) + "_of_the_world.dat"] = Noise(64, I);
    auto Store = Build::Table::Open(R + "/store");
    std::string Prev;
    std::vector<Build::CommitResult> Rs;
    for (int V = 0; V < 2; ++V)
    {
        if (V) Files["levels/area_7/chunk_777_of_the_world.dat"] = Noise(64, 99999);     // one member changes
        fs::remove_all(R + "/v");
        fs::create_directories(R + "/v");
        MakeZip(R + "/v/game.pk3", Files);
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(R + "/v", R + "/pkg", "Build " + std::to_string(V), Store.get(), &Res, &Err, O));
        CHECK(Err.empty());
        CHECK(Res.Decoded == 1);
        Rs.push_back(Res);
        Prev = Res.Node;
    }
    const auto Ms = Members(Read(Rs[1].Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    // the second build: the bytes between members (3000 headers and the directory, about 400 KB) are its parent's, by
    // path, around the few that changed; so is the zip's record; the content names them and its members, no bytes of its own
    const size_t G = Tree.find("\ngame.pk3#ZIP#gap\t");
    CHECK(G != std::string::npos && Tree.find("\t=\t/game.pk3#ZIP#gap\t0..", G) < Tree.find('\n', G + 1));
    const size_t P = Tree.find("\ngame.pk3#ZIP\t");
    CHECK(P != std::string::npos);
    if (P != std::string::npos)
    {
        const std::string Line = Tree.substr(P + 1, Tree.find('\n', P + 1) - P - 1);
        CHECK(Line.find("\tnew\t") == std::string::npos && Line.find("\t./game.pk3#ZIP#gap\t") != std::string::npos);
    }
    const size_t Rc = Tree.find("\ngame.pk3#ZIP#rec\t");
    CHECK(Rc != std::string::npos && Tree.find("\t=\t/game.pk3#ZIP#rec\t0..", Rc) < Tree.find('\n', Rc + 1));
    CHECK(Tree.find("\ngame.pk3\t=\tZIP/") != std::string::npos && Tree.find("\tgame.pk3#ZIP\tgame.pk3#ZIP#rec\n") != std::string::npos);
    {   // (after its head: the zip, its content, gap and record, the one member that changed)
        const size_t Body = Tree.find("\n\n");
        CHECK(Body != std::string::npos && std::count(Tree.begin() + static_cast<long>(Body) + 2, Tree.end(), '\n') == 5);
    }
    // (the version's new bytes: the changed member's 64 and a few of the headers'; the gap alone stored again is 400 KB)
    size_t NewBytes = 0;
    for (const auto &M : Ms) { if (M.Name == "NEW.zst") NewBytes += M.Data.size(); CHECK(M.Name.rfind("rec/", 0) != 0 && M.Name.rfind("patch/", 0) != 0 && M.Name.rfind("add/", 0) != 0); }
    CHECK(NewBytes > 0 && NewBytes < 4000);
    CHECK(Rs[1].UnitBytes < 40000);
    for (int V = 0; V < 2; ++V) CHECK(EngineMakesEveryFile(Rs[V].Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: big frames for any stored file (8 MiB for a file read whole, as before 21 December: a later version's file made
// of pieces of it decodes 8 MiB per piece, Minecraft's 930th version read in 79 s instead of 2.1 s), or for a container
// kept whole: either add below in another frame count fails.
TEST(every_stored_file_is_in_small_frames_that_a_piece_of_it_reads_alone)
{
    const std::string R = Root("frames");
    std::string Text;
    for (int I = 0; Text.size() < (9u << 20); ++I) Text += "line " + std::to_string(I * 7919 % 100003) + " of the level script\n";
    std::string Broken = "PK\x03\x04" + Text;                   // a zip no plugin reads: kept whole
    Put(R + "/src/script.txt", Text);
    Put(R + "/src/broken.zip", Broken);
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    Build::CommitResult Res;
    std::string Err;
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Frames", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    // NEW: both files' bytes, in frames of 256 KiB of content at most (the seek table at its end says so)
    uint32_t Frames = 0, Biggest = 0;
    for (const auto &M : Ms)
        if (M.Name == "NEW.zst" && M.Data.size() >= 17)
        {
            const auto *E = reinterpret_cast<const unsigned char *>(M.Data.data() + M.Data.size() - 9);
            Frames = uint32_t(E[0]) | uint32_t(E[1]) << 8 | uint32_t(E[2]) << 16 | uint32_t(E[3]) << 24;
            CHECK((uint32_t(E[5]) | uint32_t(E[6]) << 8 | uint32_t(E[7]) << 16 | uint32_t(E[8]) << 24) == 0x8F92EAB1u);
            for (uint32_t K = 0; K < Frames && size_t(Frames) * 8 + 9 <= M.Data.size(); ++K)
            {
                const auto *T = E - size_t(Frames - K) * 8 + 4;
                Biggest = std::max(Biggest, uint32_t(T[0]) | uint32_t(T[1]) << 8 | uint32_t(T[2]) << 16 | uint32_t(T[3]) << 24);
            }
        }
    CHECK(Frames == 37);                                          // 9 MiB and a line, once: the zip no plugin reads is kept whole, and is those same bytes
    CHECK(Biggest == (256u << 10));
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth (PLAN_REBUILD 4d, decisions 25 and 26): a version's new files compressed over anything but its parent's anchor
// (no anchor: the renamed files stored again, the unit big), an anchor the engine resolves in another order or without
// a coded container's content in its place (the stream decodes to other bytes: the engine makes nothing), each fails.
TEST(a_version_is_one_stream_over_its_parents_anchor_found_under_any_name)
{
    const std::string R = Root("anchor");
    const char *Was = std::getenv("VIDYAGODFS_SCRATCH");
    const std::string WasV = Was ? Was : "";
    ::setenv("VIDYAGODFS_SCRATCH", (R + "/scratch").c_str(), 1);   // (the flat versions this test makes: its own)
    auto Store = Build::Table::Open(R + "/store");
    std::map<std::string, std::string> Small, Zipped;
    for (int I = 0; I < 40; ++I) Small["data/file" + std::to_string(I) + ".dat"] = Noise(20000, 300 + I);
    for (int I = 0; I < 30; ++I) Zipped["level" + std::to_string(I) + ".bin"] = Noise(30000, 700 + I);
    auto Commit = [&](const std::string &Label, const std::map<std::string, std::string> &Files, const std::map<std::string, std::string> &Zip, const std::string &Parent) {
        const std::string F = R + "/src-" + Label;
        for (const auto &[K, V] : Files) Put(F + "/" + K, V);
        fs::create_directories(F);
        MakeZip(F + "/game.pk3", Zip);
        Build::CommitOptions O; O.Parent = Parent; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", Label, Store.get(), &Res, &Err, O));
        CHECK(Err.empty());
        return Res;
    };
    const auto V0 = Commit("v0", Small, Zipped, "");
    CHECK(fs::exists(R + "/flat") && std::any_of(fs::directory_iterator(R + "/flat"), fs::directory_iterator(), [](const auto &D) { return D.path().filename().string().rfind("anchor-", 0) == 0; }));
    // v1: every small file renamed and changed by a byte; the zip's members renamed and changed by a byte
    std::map<std::string, std::string> Small1, Zipped1;
    // (changed at its 6000th byte; file0 at its 1234th: a copy under 4 KiB is not worth a piece, its bytes go as new.
    // file0, the first of them: a file after another may begin inside a copy that began in the one before, the two
    // lying one after the other in the parent as well)
    for (const auto &[K, V] : Small) { std::string B = V; B[K == "data/file0.dat" ? 1234 : 6000] ^= 0x55; Small1["moved/" + K.substr(5)] = B; }
    for (const auto &[K, V] : Zipped) { std::string B = V; B[4321] ^= 0x33; Zipped1["renamed_" + K] = B; }
    const auto V1 = Commit("v1", Small1, Zipped1, V0.Node);
    CHECK(V1.UnitBytes < 60000);                                   // (2 MB of renamed, changed files: found in the anchor)
    const auto Ms = Members(Read(V1.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    // the changed files are sparse partial files: bytes of their parent's files, named by the path they had, and a few
    // new bytes; the zip's renamed members are bytes of the parent's zip's content
    const size_t A = Tree.find("\nmoved/file5.dat\t=\t/data/file5.dat\t0..6000\tnew\t");
    CHECK(A != std::string::npos && Tree.find("\t/data/file5.dat\t6001..20000\n", A) < Tree.find('\n', A + 1) + 1);
    // (file0: its first 1234 bytes and the changed one are new bytes, the rest its parent's: no copy of 1234 bytes)
    const size_t A9 = Tree.find("\nmoved/file0.dat\t=\tnew\t");
    CHECK(A9 != std::string::npos && Tree.find("\t/data/file0.dat\t1235..20000\n", A9) < Tree.find('\n', A9 + 1) + 1);
    CHECK(Tree.find("\t/data/file0.dat\t0..1234\t") == std::string::npos);
    // (a copy from inside the parent's zip says which member it is from, not an offset into the zip's content)
    CHECK(LineOf(Tree, "game.pk3#ZIP:renamed_level0.bin").rfind("=\t/game.pk3#ZIP:level0.bin\t0..4321\tnew\t", 0) == 0);
    CHECK(NodeListsMember(V1.Node, "game.pk3#ZIP:renamed_level0.bin", 30000, CidOfBytes(Zipped1["renamed_level0.bin"])));
    {   // (and the member under its old name is gone: null in the zip's contents, "-" in the record)
        const auto Listed = NodeMembers(V1.Node);
        CHECK(Listed.count("game.pk3#ZIP:level0.bin") && Listed.at("game.pk3#ZIP:level0.bin").Gone && LineOf(Tree, "game.pk3#ZIP:level0.bin") == "-");
    }
    CHECK(Tree.find("\t/game.pk3#ZIP\t") == std::string::npos);
    CHECK(Tree.find("@") == std::string::npos && Tree.find("#anchor") == std::string::npos && Tree.find("#new") == std::string::npos);
    CHECK(EngineMakesEveryFile(V0.Node, R + "/pkg", R + "/cache2"));
    CHECK(EngineMakesEveryFile(V1.Node, R + "/pkg", R + "/cache2"));
    if (Was) ::setenv("VIDYAGODFS_SCRATCH", WasV.c_str(), 1); else ::unsetenv("VIDYAGODFS_SCRATCH");
    fs::remove_all(R);
}

// Teeth (23 December: the proof of World of Goo crashed). A reader lets go of the deltas asked for longest ago, and
// since that morning of their parsed records too. A read under way holds what it reads by its own pointers: a
// container opened through the record before the reader let everything go still reads, whole and right. With the
// record read through the delta instead of held, this test dies.
TEST(a_read_under_way_survives_the_reader_letting_its_delta_go)
{
    const std::string R = Root("letgo");
    std::map<std::string, std::string> Zipped;
    for (int I = 0; I < 12; ++I) Zipped["level" + std::to_string(I) + ".bin"] = Noise(30000, 900 + I) + std::string(30000, char('a' + I));
    fs::create_directories(R + "/src");
    MakeZip(R + "/src/game.pk3", Zipped);
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    Build::CommitResult Res;
    std::string Err;
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "LetGo", Store.get(), &Res, &Err, O));
    CHECK(Err.empty() && Res.Decoded == 1);
    const std::string Zip = Read(R + "/src/game.pk3");
    delta3::Reader Rd;
    std::string RErr;
    const auto S = Rd.openByRecord(Res.Unit, "game.pk3", RErr);
    CHECK(S != nullptr);
    Rd.letGo(true);                                               // (every delta and record the reader held)
    if (S)
    {
        std::string Got(static_cast<size_t>(S->size()), '\0');
        CHECK(S->preadAll(Got.data(), Got.size(), 0));
        CHECK(Got == Zip);
    }
    fs::remove_all(R);
}

// Teeth (22 December, the migration's first batch: Final DOOM came out 28% bigger than its old storage, its two WADs
// sharing a third of their bytes and frames of 256 KiB compressing apart): a first version is matched too, over nothing,
// and a file copies from the version's own files before it. Two files that share most of their bytes hold them once; a
// file is never made of itself (one that repeats inside stays new bytes); the engine makes every file and a version
// over it still reads. With the own-file copies off, the unit is twice the size and the line is all new bytes.
TEST(a_first_version_holds_once_what_its_own_files_share)
{
    const std::string R = Root("selfcopy");
    const char *Was = std::getenv("VIDYAGODFS_SCRATCH");
    const std::string WasV = Was ? Was : "";
    ::setenv("VIDYAGODFS_SCRATCH", (R + "/scratch").c_str(), 1);
    auto Store = Build::Table::Open(R + "/store");
    const std::string A = Noise(600000, 11), X = Noise(300000, 12);
    std::map<std::string, std::string> Fs;
    Fs["a.bin"] = A;
    Fs["b.bin"] = Noise(1000, 13) + A.substr(5000, 495000) + Noise(2000, 14);   // (most of a.bin, moved by 4000 bytes)
    Fs["c.bin"] = X + X;                                                         // (repeats inside itself)
    auto Commit = [&](const std::string &Label, const std::map<std::string, std::string> &Files, const std::string &Parent) {
        const std::string F = R + "/src-" + Label;
        for (const auto &[K, V] : Files) Put(F + "/" + K, V);
        Build::CommitOptions O; O.Parent = Parent; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", Label, Store.get(), &Res, &Err, O));
        CHECK(Err.empty());
        return Res;
    };
    const auto V0 = Commit("v0", Fs, "");
    CHECK(V0.UnitBytes < 1250000);                                 // (600000 + 3000 + 600000 of noise, not 495000 more)
    const auto Ms = Members(Read(V0.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    const size_t B = Tree.find("\nb.bin\t=\tnew\t");
    CHECK(B != std::string::npos && Tree.find("\t./a.bin\t5000..500000\tnew\t", B) < Tree.find('\n', B + 1));
    const size_t C = Tree.find("\nc.bin\t=\t");
    CHECK(C != std::string::npos && Tree.substr(C, Tree.find('\n', C + 1) - C).find("./") == std::string::npos);
    CHECK(EngineMakesEveryFile(V0.Node, R + "/pkg", R + "/cache2"));
    {
        Build::D3::Prover P;
        Build::D3::Prover::Result Pr;
        std::string PErr;
        P.Deep = true;
        CHECK(P.Node(V0.Node, &Pr, PErr));
        CHECK(PErr.empty());
    }
    // a version over it: b.bin changed by a byte reads from its parent's b.bin, which is itself partly a.bin
    std::map<std::string, std::string> F1 = Fs;
    F1["b.bin"][300000] ^= 0x5a;
    const auto V1 = Commit("v1", F1, V0.Node);
    CHECK(V1.UnitBytes < 20000);
    CHECK(EngineMakesEveryFile(V1.Node, R + "/pkg", R + "/cache2"));
    if (Was) ::setenv("VIDYAGODFS_SCRATCH", WasV.c_str(), 1); else ::unsetenv("VIDYAGODFS_SCRATCH");
    fs::remove_all(R);
}

#include "cidstore.h"
#include "progress.h"

// Teeth (PLAN_REBUILD 4d, 21 December: "there must be no setup on first launch, all work should be built into the
// delta"): every version of a chain listed from its own tree and every file of it read from its read line, bytes as the
// source's, with no index and nothing looked up by CID: a change, a rename, a deletion, a zip's member changed (the zip
// rebuilt by its plugin), a version that adds no new bytes and one after it (its parent's anchor still found). A version
// that changes three files of three hundred keeps most of its parent's leaves. A read line off by one, a map that
// loses or misplaces a file, a member named for the wrong tree, or a version after one with nothing new losing its
// parent's anchor fails.
TEST(every_version_is_read_from_its_own_delta_with_no_index)
{
    const std::string R = Root("maps");
    const char *Was = std::getenv("VIDYAGODFS_SCRATCH");
    const std::string WasV = Was ? Was : "";
    ::setenv("VIDYAGODFS_SCRATCH", (R + "/scratch").c_str(), 1);
    auto Store = Build::Table::Open(R + "/store");
    std::map<std::string, std::string> Fs, Zip;
    for (int I = 0; I < 300; ++I) Fs["data/f" + std::to_string(100 + I) + ".dat"] = Noise(3000, 900 + I);
    Fs["empty.txt"] = "";
    for (int I = 0; I < 20; ++I) Zip["lvl" + std::to_string(10 + I) + ".bin"] = Noise(20000, 1500 + I);
    std::vector<std::pair<std::map<std::string, std::string>, std::map<std::string, std::string>>> Vs;
    Vs.push_back({ Fs, Zip });
    Fs["data/f107.dat"][100] ^= 0x41;                                        // v1: changed, renamed, deleted
    Fs["moved/f108.dat"] = Fs["data/f108.dat"]; Fs.erase("data/f108.dat");
    Fs.erase("data/f109.dat");
    Vs.push_back({ Fs, Zip });
    Zip["lvl13.bin"][500] ^= 0x22; Fs["new/x.bin"] = Noise(700000, 31337);    // v2: a zip's member changed, a file added
    Vs.push_back({ Fs, Zip });
    Vs.push_back({ Fs, Zip });                                               // v3: nothing new
    Fs["data/f110.dat"][7] ^= 0x13;                                          // v4: after it
    Vs.push_back({ Fs, Zip });
    std::string Prev;
    std::vector<uint64_t> MapBytes;
    for (size_t V = 0; V < Vs.size(); ++V)
    {
        const std::string F = R + "/src" + std::to_string(V);
        for (const auto &[K, B] : Vs[V].first) Put(F + "/" + K, B);
        MakeZip(F + "/game.pk3", Vs[V].second);
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "v" + std::to_string(V), Store.get(), &Res, &Err, O));
        CHECK(Err.empty());
        CHECK(V == 0 || Res.AnchorMissing.empty());
        CHECK(!Res.Unit.empty());                                            // (even a version with nothing new: its map)
        Prev = Res.Node;
        std::vector<delta3::Listed> Es;
        CHECK(delta3::List(Res.Unit, Res.NodeCid, Es, Err));
        std::map<std::string, std::string> Want = Vs[V].first;
        Want["game.pk3"] = Read(F + "/game.pk3");
        delta3::Reader Rd;                                                   // (fresh each version: nothing kept between them)
        size_t Files = 0, Right = 0, ByRecord = 0;
        for (const delta3::Listed &E : Es)
        {
            if (E.kind != 0) continue;
            ++Files;
            const auto W = Want.find(E.path);
            if (W == Want.end()) continue;
            auto B = Rd.openListed(E, Err);
            std::string Got(E.size, '\0');
            if (B && B->size() == W->second.size() && (Got.empty() || B->preadAll(Got.data(), Got.size(), 0)) && Got == W->second) ++Right;
            // ... and through the records alone, from this version down (enter-anywhere)
            auto C = Rd.openByRecord(Res.Unit, E.path, Err, Res.NodeCid);
            std::string Got2(C ? static_cast<size_t>(C->size()) : 0, '\0');
            if (C && (Got2.empty() || C->preadAll(Got2.data(), Got2.size(), 0)) && Got2 == W->second) ++ByRecord;
        }
        CHECK_EQ(Files, Want.size());
        CHECK_EQ(Right, Want.size());
        CHECK_EQ(ByRecord, Want.size());
        const auto Ms = Members(Read(Res.Unit));
        for (const auto &M : Ms) if (M.Name == "RECORD.txt") MapBytes.push_back(M.Data.size());
        if (V == 3) for (const auto &M : Ms) CHECK(M.Name != "NEW.zst");     // (nothing new: a record of no entry)

    }
    // (a version's record is what it changed: v1, three files of three hundred; v3, nothing, a head alone)
    CHECK(MapBytes.size() == Vs.size() && MapBytes[1] * 10 < MapBytes[0] && MapBytes[3] < 200);
    CHECK(!fs::exists(R + "/cache2"));
    if (Was) ::setenv("VIDYAGODFS_SCRATCH", WasV.c_str(), 1); else ::unsetenv("VIDYAGODFS_SCRATCH");
    fs::remove_all(R);
}

// Teeth (Minecraft's 13w23b: a Thumbs.db of 13w16b, gone, then back as it was): a version bringing back a container an
// older version had, unchanged, writes its anchor all the same (the container's decoded parts read from the package,
// since neither its parent's anchor nor this build holds them), and its child is built over it. An anchor writer that
// gives up on a part it does not hold fails.
TEST(a_container_back_from_an_older_version_still_gives_its_version_an_anchor)
{
    const std::string R = Root("backagain");
    const char *Was = std::getenv("VIDYAGODFS_SCRATCH");
    const std::string WasV = Was ? Was : "";
    ::setenv("VIDYAGODFS_SCRATCH", (R + "/scratch").c_str(), 1);
    auto Store = Build::Table::Open(R + "/store");
    std::map<std::string, std::string> Zip;
    for (int I = 0; I < 6; ++I) Zip["m" + std::to_string(I) + ".bin"] = Noise(9000, 4400 + I);
    std::string Prev;
    std::vector<Build::CommitResult> Rs;
    for (int V = 0; V < 4; ++V)
    {
        const std::string F = R + "/src" + std::to_string(V);
        for (int I = 0; I < 10; ++I) Put(F + "/d/f" + std::to_string(I) + ".dat", Noise(5000, 700 + I + (I == 2 ? V : 0)));
        if (V != 1) MakeZip(F + "/pack.zip", Zip);                 // (v1 drops it; v2 brings it back as it was)
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "v" + std::to_string(V), Store.get(), &Res, &Err, O));
        CHECK(Err.empty());
        CHECK(Res.AnchorNotWritten.empty());
        CHECK(V == 0 || Res.AnchorMissing.empty());
        Prev = Res.Node;
        Rs.push_back(Res);
    }
    if (Was) ::setenv("VIDYAGODFS_SCRATCH", WasV.c_str(), 1); else ::unsetenv("VIDYAGODFS_SCRATCH");
    fs::remove_all(R);
}

// Teeth (the adversary's 12-21 review): the store is every package's, and a CID two packages hold has a read line and a
// member in each; a version's map and read lines name only its own package's trees. Two packages holding the same
// files (the same stream, by its CID) under trees of other names, then a version of the first over its v0: every file
// reads back its own bytes from the first package. Records keyed by CID alone name the second's tree ("w0.vgtz"), which
// the first does not have, and this fails.
TEST(a_versions_lines_name_only_its_own_packages_trees)
{
    const std::string R = Root("twopkgs");
    auto Store = Build::Table::Open(R + "/store");
    std::map<std::string, std::string> Fs, Extra;
    for (int I = 0; I < 30; ++I) Fs["d/f" + std::to_string(10 + I) + ".dat"] = Noise(4000, 300 + I);
    for (int I = 0; I < 7; ++I) Extra["a/e" + std::to_string(I) + ".dat"] = Noise(3000, 900 + I);
    auto Commit = [&](const std::string &Pkg, const std::string &Label, const std::map<std::string, std::string> &Files, const std::string &Parent) {
        const std::string F = R + "/src-" + Pkg + "-" + Label;
        for (const auto &[K, B] : Files) Put(F + "/" + K, B);
        Build::CommitOptions O; O.Parent = Parent; O.CacheDir = R + "/cache-" + Pkg; O.FlatCache = R + "/flat-" + Pkg;
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/" + Pkg, Label, Store.get(), &Res, &Err, O));
        CHECK(Err.empty());
        return Res;
    };
    const auto A0 = Commit("one", "v0", Fs, "");
    Commit("two", "w0", Fs, "");                                           // (the same CIDs, the same stream, another tree)
    (void)Extra;
    std::map<std::string, std::string> Fs1 = Fs; Fs1["d/f12.dat"][9] ^= 0x5;
    const auto A1 = Commit("one", "v1", Fs1, A0.Node);
    std::vector<delta3::Listed> Es;
    std::string Err;
    CHECK(delta3::List(A1.Unit, A1.NodeCid, Es, Err));
    delta3::Reader Rd;
    size_t Right = 0;
    for (const delta3::Listed &E : Es)
    {
        if (E.kind != 0) continue;
        CHECK(E.delta.rfind(R + "/one/", 0) == 0);
        auto B = Rd.openListed(E, Err);
        std::string Got(E.size, '\0');
        if (B && (Got.empty() || B->preadAll(Got.data(), Got.size(), 0)) && Fs1.count(E.path) && Got == Fs1[E.path]) ++Right;
    }
    CHECK_EQ(Right, Fs1.size());
    fs::remove_all(R);
}

// Teeth: a flat cache that keeps nothing past its size still keeps the anchor a commit just made (its children's base)
// and every anchor it is told a later child needs (a repack's order builds other nodes between a parent and its child:
// Minecraft's 13w24a lost its parent's anchor so); one not kept is gone, and a child of it says so. An eviction that
// drops the newest anchor, or ignores the ones kept, fails.
TEST(an_anchor_a_later_child_needs_stays_in_the_flat_cache)
{
    const std::string R = Root("keep");
    auto Store = Build::Table::Open(R + "/store");
    std::map<std::string, Build::CommitResult> Rs;
    auto Commit = [&](const std::string &Label, int Seed, const std::string &Parent, const std::set<std::string> &Keep) {
        const std::string F = R + "/src-" + Label;
        for (int I = 0; I < 20; ++I) Put(F + "/d/f" + std::to_string(I) + ".dat", Noise(5000, Seed * 100 + I + (I == 3 ? 7 : 0)));
        Build::CommitOptions O; O.Parent = Parent; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat"; O.FlatCacheBytes = 1; O.KeepAnchors = Keep;
        O.FlatCacheGrace = 0;                                 // (a commit of a moment ago is not waited for here)
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", Label, Store.get(), &Res, &Err, O));
        Rs[Label] = Res;
        return Res;
    };
    const auto A = Commit("a", 1, "", {});
    const auto B = Commit("b", 1, A.Node, {});                     // (a's anchor: the newest when a was made)
    CHECK(B.AnchorMissing.empty());
    const auto C = Commit("c", 1, A.Node, { B.NodeCid });          // (a's anchor went when b was made; b's kept: d and e need it)
    // (a's anchor went from the cache when b was made: c's build makes it again from the package, and c is a delta of
    // a all the same; the cache is only a saving)
    CHECK(C.AnchorMissing.empty() && C.UnitBytes < 4000);
    CHECK(!fs::exists(R + "/flat/anchor-" + Build::AnchorId(A.NodeCid, A.Node) + ".lay") && fs::exists(R + "/flat/anchor-" + Build::AnchorId(B.NodeCid, B.Node) + ".lay"));
    const auto D = Commit("d", 1, B.Node, { B.NodeCid });
    const auto E = Commit("e", 1, B.Node, {});
    CHECK(D.AnchorMissing.empty() && E.AnchorMissing.empty());
    fs::remove_all(R);
}

// Teeth (DECISION 27: "the cumulative from 1 to delta N flatten exactly like our old opaque deltas, thus buying infinite
// depth with no speed cost"): a file changed by a byte in each of 120 versions is read from one list of the pieces that
// hold its bytes (about two per version), not through 120 nested layers; a reader that nests (a piece of a composed file
// kept whole) reads it through three parts deep down, and this fails. Its bytes are the last version's. Read from the
// last version's own tree (its map and read lines): an unchanged file points to the first version's line, the changed one
// to the last's; a map that loses a file, or points it elsewhere, fails.
TEST(a_file_deep_in_a_chain_reads_from_one_flat_list_of_its_stored_pieces)
{
    const std::string R = Root("deep");
    auto Store = Build::Table::Open(R + "/store");
    std::string Big = Noise(1u << 20, 4242);
    std::string Prev;
    constexpr int N = 120;
    std::string LastCid;
    for (int V = 0; V < N; ++V)
    {
        if (V) Big[static_cast<size_t>(V) * 8191] ^= 0x5A;
        const std::string F = R + "/v";
        fs::remove_all(F);
        Put(F + "/data.bin", Big);
        for (int K = 0; K < 30; ++K) Put(F + "/other/f" + std::to_string(K) + ".dat", Noise(4096, 77 + K));   // (unchanged throughout)
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "v" + std::to_string(V), Store.get(), &Res, &Err, O));
        CHECK(Err.empty());
        Prev = Res.Node;
        LastCid = nlohmann::ordered_json::parse(Read(Res.Node))["FILES"]["data.bin"][1].get<std::string>();
    }
    // read as a launch reads it (PLAN_REBUILD 4d, 21 December): the last version's list from its own tree, the file
    // from its read line; no index, nothing looked up by CID, nothing kept
    const std::string Last = R + "/pkg/v" + std::to_string(N - 1) + ".vgtz";
    std::string LastNode;
    { const std::string NB = Read(R + "/pkg/v" + std::to_string(N - 1) + ".json"); size_t At = 0; LastNode = Cid::OfContent([&](char *B, size_t K) { const size_t X = std::min(K, NB.size() - At); std::memcpy(B, NB.data() + At, X); At += X; return X; }); }
    std::vector<delta3::Listed> Es;
    std::string Err;
    CHECK(delta3::List(Last, LastNode, Es, Err));
    CHECK(Es.size() == 31);                                       // (data.bin and the 30 files of other/: a folder with files is no entry)
    const auto D = std::find_if(Es.begin(), Es.end(), [](const delta3::Listed &E) { return E.path == "data.bin"; });
    CHECK(D != Es.end());
    if (D == Es.end()) { fs::remove_all(R); return; }
    delta3::Reader Rd;
    const auto Fm = Rd.flatten(Last, Err, LastNode);
    CHECK(Fm != nullptr);
    if (!Fm) { fs::remove_all(R); return; }
    std::vector<delta3::Reader::FlatPartInfo> Dp, Op;
    CHECK(Rd.flatParts(Fm, "data.bin", Dp));
    CHECK(std::any_of(Dp.begin(), Dp.end(), [&](const auto &P2) { return P2.delta == Last; }));   // (changed in the last version: some of it its new bytes)
    for (const delta3::Listed &E : Es)
        if (E.path.rfind("other/f", 0) == 0) { CHECK(Rd.flatParts(Fm, E.path, Op) && Op.size() == 1 && Op[0].delta == R + "/pkg/v0.vgtz"); }   // (never changed: the first's new bytes, one part)
    const size_t Parts = Dp.size();
    CHECK(Parts > N && Parts < 3 * N);                            // (two pieces a version: a copy, a new byte)
    auto B = Rd.openListed(*D, Err);
    std::string Got(Big.size(), '\0');
    CHECK(B && B->size() == Big.size() && B->preadAll(Got.data(), Got.size(), 0) && Got == Big);
    CHECK(!fs::exists(R + "/cache2"));
    fs::remove_all(R);
}

// DECISIONS 30, 32 and 38: a delta names nothing but its base, by the node it is. So an ancestor's delta can be re-encoded
// (here: v0's new bytes compressed again in other frames) and the last version still lists and reads every file, through
// the map of its records and by the walk. Removed, nothing reads, and the reader says which node has no storage. Teeth:
// anything in a later delta that names v0's frames or members.
TEST(an_ancestors_delta_may_be_re_encoded_and_later_versions_still_read)
{
    const std::string R = Root("nodes30");
    auto Store = Build::Table::Open(R + "/store");
    std::string Big = Noise(1u << 20, 99);
    std::map<std::string, std::string> Want;
    std::string Prev;
    std::vector<std::string> Cids;
    for (int V = 0; V < 3; ++V)
    {
        if (V) Big[static_cast<size_t>(V) * 4099] ^= 0x33;
        const std::string F = R + "/v";
        fs::remove_all(F);
        Want.clear();
        Want["data.bin"] = Big;
        for (int K = 0; K < 6; ++K) Want["other/f" + std::to_string(K) + ".dat"] = Noise(5000, 300 + K);   // (unchanged throughout)
        for (const auto &[P, B] : Want) Put(F + "/" + P, B);
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "v" + std::to_string(V), Store.get(), &Res, &Err, O));
        CHECK(Err.empty());
        Prev = Res.Node;
        Cids.push_back(Res.NodeCid);
    }
    const std::string Last = R + "/pkg/v2.vgtz", First = R + "/pkg/v0.vgtz";
    auto ReadsAll = [&](bool ByRecord) {
        std::vector<delta3::Listed> Es;
        std::string Err;
        if (!delta3::List(Last, Cids[2], Es, Err)) return false;
        delta3::Reader Rd;
        const auto Fm = Rd.flatten(Last, Err, Cids[2]);
        if (!Fm) return false;
        size_t Files = 0, FromFirst = 0;
        for (const delta3::Listed &E : Es)
        {
            if (E.kind != 0) continue;
            ++Files;
            std::vector<delta3::Reader::FlatPartInfo> Ps;
            if (Rd.flatParts(Fm, E.path, Ps) && Ps.size() == 1 && Ps[0].delta == First) ++FromFirst;
            auto B = ByRecord ? Rd.openByRecord(Last, E.path, Err, Cids[2]) : Rd.openFlat(Fm, E.path, Err);
            const auto W = Want.find(E.path);
            if (!B || W == Want.end() || B->size() != W->second.size()) return false;
            std::string G(W->second.size(), '\0');
            if (!B->preadAll(G.data(), G.size(), 0) || G != W->second) return false;
        }
        return Files == Want.size() && FromFirst == 6;                 // (the unchanged files: v0's new bytes, one part each)
    };
    std::string Why;
    CHECK(delta3::Complete(Last, Cids[2], Why));
    CHECK(ReadsAll(false));
    CHECK(ReadsAll(true));
    auto Rewrite = [&](const std::string &Path, const std::function<bool(ZipMember &)> &Keep) {
        std::vector<ZipMember> Ms = Members(Read(Path));
        int E = 0;
        fs::remove(Path);
        zip_t *Zp = zip_open(Path.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &E);
        std::vector<std::string> Held;
        Held.reserve(Ms.size());
        for (ZipMember &M : Ms)
        {
            if (M.Name == "RECORD.txt") { M.Name = delta3::kRecord; M.Data = delta3::Compress(M.Data); }   // (the helper gave its text)
            if (!Keep(M)) continue;
            Held.push_back(M.Data);
            zip_source_t *S = zip_source_buffer(Zp, Held.back().data(), Held.back().size(), 0);
            const zip_int64_t I = zip_file_add(Zp, M.Name.c_str(), S, ZIP_FL_OVERWRITE);
            zip_set_file_compression(Zp, static_cast<zip_uint64_t>(I), ZIP_CM_STORE, 0);
        }
        zip_close(Zp);
    };
    // v0's delta re-encoded: its new bytes decompressed and compressed again in frames of 50,000 bytes
    size_t Frames = 0;
    Rewrite(First, [&](ZipMember &M) {
        if (M.Name != delta3::kNew) return true;
        std::string Raw, Buf(1u << 20, '\0');
        ZSTD_DStream *Ds = ZSTD_createDStream();
        ZSTD_inBuffer In{ M.Data.data(), M.Data.size(), 0 };
        for (size_t Rc = 1; In.pos < In.size && !ZSTD_isError(Rc);) { ZSTD_outBuffer Ob{ Buf.data(), Buf.size(), 0 }; Rc = ZSTD_decompressStream(Ds, &Ob, &In); Raw.append(Buf.data(), Ob.pos); }
        ZSTD_freeDStream(Ds);
        std::vector<std::string> Fr;
        for (size_t At = 0; At < Raw.size(); At += 50000) Fr.push_back(Raw.substr(At, 50000));
        Frames = Fr.size();
        M.Data = delta3::Seekable(Fr);
        return true; });
    CHECK(Frames > 20);
    CHECK(delta3::Complete(Last, Cids[2], Why));
    CHECK(ReadsAll(false));
    CHECK(ReadsAll(true));
    // v0's delta removed: nothing of the last version can be made, and it says what is missing
    fs::remove(First);
    {
        delta3::Reader Rd;
        std::string Err;
        CHECK(!Rd.openByRecord(Last, "other/f0.dat", Err, Cids[2]) && Err.find("no storage of node " + Cids[0]) != std::string::npos);
    }
    fs::remove_all(R);
}

// Teeth for the proof itself (the review's H6, on the record now that it is all a launch has): a record that gives a
// path another file's bytes of the same size, leaves a file out, adds one, says a file gone, lies about its chain or its
// roots, or is of another node, is not proven. A proof that only hashed what the record offers passed several of these.
TEST(the_proof_holds_the_records_against_the_nodes_and_refuses_one_that_lies)
{
    const std::string R = Root("prooflies");
    auto Store = Build::Table::Open(R + "/store");
    Put(R + "/v0/a.bin", Noise(4000, 1));
    Put(R + "/v0/b.bin", Noise(4000, 2));
    Put(R + "/v0/c.bin", Noise(4000, 3));
    Build::CommitResult Res;
    std::string Err;
    CHECK(Build::CommitFolder(R + "/v0", R + "/pkg", "v0", Store.get(), &Res, &Err));
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", ""));
    const std::string Whole = Read(Res.Unit);
    auto Rewrite = [&](const std::function<void(ZipMember &)> &Change) {
        std::vector<ZipMember> Ms = Members(Whole);
        int E = 0;
        fs::remove(Res.Unit);
        zip_t *Zp = zip_open(Res.Unit.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &E);
        std::vector<std::string> Held;
        Held.reserve(Ms.size());
        for (ZipMember &M : Ms)
        {
            if (M.Name == "RECORD.txt") { M.Name = delta3::kRecord; M.Data = delta3::Compress(M.Data); }
            Change(M);
            if (M.Name.empty()) continue;
            Held.push_back(M.Data);
            zip_source_t *S = zip_source_buffer(Zp, Held.back().data(), Held.back().size(), 0);
            const zip_int64_t I = zip_file_add(Zp, M.Name.c_str(), S, ZIP_FL_OVERWRITE);
            zip_set_file_compression(Zp, static_cast<zip_uint64_t>(I), ZIP_CM_STORE, 0);
        }
        zip_close(Zp);
    };
    auto Proven = [&](std::string &Why) { Build::D3::Prover P; return P.Node(Res.Node, nullptr, Why); };
    // its record as it wrote it, then with one thing wrong at a time (the record is all a launch has: decision 38)
    std::string Rec0;
    { delta3::Reader Rd; std::string E; if (const auto Rc = Rd.record(Res.Unit, E)) Rec0 = delta3::RecordText(*Rc); }
    CHECK(Rec0.find("\nplain\nroot\n\na.bin\t=\tnew\t") != std::string::npos);
    auto With = [&](const std::string &Text) { Rewrite([&](ZipMember &M) { if (M.Name == delta3::kRecord) M.Data = delta3::Compress(Text); }); };
    auto Line = [&](const std::string &Path) { const size_t A = Rec0.find("\n" + Path + "\t=") + 1; return Rec0.substr(A, Rec0.find('\n', A) + 1 - A); };
    auto Swap = [](std::string T, const std::string &A, const std::string &B) { const size_t P = T.find(A); if (P != std::string::npos) T.replace(P, A.size(), B); return T; };
    std::string Why;
    With(Rec0);
    CHECK(Proven(Why));                                                       // (rewritten as it was: proven, so the ones below fail for what is wrong with them)
    const std::string La = Line("a.bin"), Lb = Line("b.bin"), Lc = Line("c.bin");
    // a.bin given b.bin's bytes (the same size): the launch would serve b's bytes as a
    With(Swap(Rec0, La, "a.bin" + Lb.substr(5)));
    CHECK(!Proven(Why) && Why.find("a.bin") != std::string::npos);
    // a file left out of the record
    With(Swap(Rec0, Lc, ""));
    CHECK(!Proven(Why) && Why.find("c.bin") != std::string::npos);
    // a file the node does not have
    With(Rec0 + "zz.bin\t=\tnew\t0..10\n");
    CHECK(!Proven(Why) && Why.find("zz.bin") != std::string::npos);
    // a folder and a link the node does not have; a file the node has, said gone
    With(Rec0 + "ghost/\n");
    CHECK(!Proven(Why) && Why.find("ghost") != std::string::npos);
    With(Swap(Rec0, Lc, Lc + "d.lnk\t->\ta.bin\n"));
    CHECK(!Proven(Why) && Why.find("d.lnk") != std::string::npos);
    // a record that says its chain is plain or not, against the nodes; roots that are not its files'
    With(Swap(Rec0, "\nplain\n", "\n"));
    CHECK(!Proven(Why) && Why.find("plain") != std::string::npos);
    With(Swap(Rec0, "\nroot\n", "\nroot\t%Elsewhere%\n"));
    CHECK(!Proven(Why) && Why.find("roots") != std::string::npos);
    // a record of another node
    With(Swap(Rec0, Res.NodeCid, "bafkreistranger"));
    CHECK(!Proven(Why) && Why.find("bafkreistranger") != std::string::npos);
    Rewrite([](ZipMember &) {});                                              // (v0 as it was)
    // a second version, a.bin changed (the same size), and a sibling of it over v0 too
    Put(R + "/v1/a.bin", Noise(4000, 9)); Put(R + "/v1/b.bin", Noise(4000, 2)); Put(R + "/v1/c.bin", Noise(4000, 3));
    Put(R + "/s/a.bin", Noise(4000, 1)); Put(R + "/s/b.bin", Noise(4000, 2)); Put(R + "/s/c.bin", Noise(4000, 77));
    Build::CommitOptions O1; O1.Parent = Res.Node;
    Build::CommitResult V1, Sib;
    CHECK(Build::CommitFolder(R + "/v1", R + "/pkg", "v1", Store.get(), &V1, &Err, O1));
    CHECK(Build::CommitFolder(R + "/s", R + "/pkg", "s", Store.get(), &Sib, &Err, O1));
    auto Proven1 = [&](std::string &W2) { Build::D3::Prover P; return P.Node(V1.Node, nullptr, W2); };
    CHECK(Proven1(Why));
    const std::string Whole1 = Read(V1.Unit);
    auto Rewrite1 = [&](const std::function<void(ZipMember &)> &Change) {
        std::vector<ZipMember> Ms = Members(Whole1);
        int E = 0;
        fs::remove(V1.Unit);
        zip_t *Zp = zip_open(V1.Unit.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &E);
        std::vector<std::string> Held;
        Held.reserve(Ms.size());
        for (ZipMember &M : Ms)
        {
            if (M.Name == "RECORD.txt") { M.Name = delta3::kRecord; Change(M); M.Data = delta3::Compress(M.Data); }
            else Change(M);
            Held.push_back(M.Data);
            zip_source_t *S = zip_source_buffer(Zp, Held.back().data(), Held.back().size(), 0);
            const zip_int64_t I = zip_file_add(Zp, M.Name.c_str(), S, ZIP_FL_OVERWRITE);
            zip_set_file_compression(Zp, static_cast<zip_uint64_t>(I), ZIP_CM_STORE, 0);
        }
        zip_close(Zp);
    };
    // its record leaving the changed a.bin out: the same path, the same size, its parent's old bytes
    std::string Rec1b;
    { delta3::Reader Rd; std::string E; if (const auto Rc = Rd.record(V1.Unit, E)) Rec1b = delta3::RecordText(*Rc); }
    {
        const size_t A = Rec1b.find("\na.bin\t=") + 1;
        CHECK(A != 0);
        std::string Without = Rec1b;
        Without.erase(A, Rec1b.find('\n', A) + 1 - A);
        Rewrite1([&](ZipMember &M) { if (M.Name == delta3::kRecord) M.Data = Rec1b; });
        CHECK(Proven1(Why));                                                  // (as it was)
        Rewrite1([&](ZipMember &M) { if (M.Name == delta3::kRecord) M.Data = Without; });
        CHECK(!Proven1(Why) && Why.find("a.bin") != std::string::npos);
    }
    // a record names its base by its node alone (decision 30), so it cannot be pointed at another delta's file. Naming
    // its sibling's NODE as its base is refused: that is no node its own node takes
    std::string Rec1;
    { delta3::Reader Rd; std::string E; if (const auto Rc = Rd.record(V1.Unit, E)) Rec1 = delta3::RecordText(*Rc); }
    const size_t BaseAt = Rec1.find("base\tnode\t" + Res.NodeCid + "\n");
    CHECK(BaseAt != std::string::npos);
    if (BaseAt != std::string::npos) Rec1.replace(BaseAt, 10 + Res.NodeCid.size(), "base\tnode\t" + Sib.NodeCid);
    Rewrite1([&](ZipMember &M) { if (M.Name == delta3::kRecord) M.Data = Rec1; });
    CHECK(!Proven1(Why) && Why.find(Sib.NodeCid) != std::string::npos);
    fs::remove_all(R);
}

// Teeth: the flat anchor a node's build keeps for its children is, byte for byte, its laid entries end to end, each read
// back from the package through the node's own records: a child built over it copies by place, and a place that held
// another entry's bytes would cost every such copy (found as new bytes instead) without anything failing. Held for a
// root and for a child whose anchor is stretches of its parent's and of its own new bytes; and what is laid is what was
// stored: a member and the bytes between members, never a content whole beside them.
#include "anchor.h"
TEST(a_flat_anchor_is_its_laid_entries_read_back_from_the_package)
{
    const std::string R = Root("flatanchor");
    fs::create_directories(R);
    std::string Txt;
    for (int I = 0; I < 2500; ++I) Txt += "page " + std::to_string(I * 7919 % 100003) + " of the manual, said once\n";
    auto Store = Build::Table::Open(R + "/store");
    std::string Prev;
    for (int V = 0; V < 3; ++V)
    {
        fs::remove_all(R + "/v");
        fs::create_directories(R + "/v/data");
        // (a zip of two deflated members, one changed in the second version; a plain file renamed in the second and gone
        // in the third; a file new in the third)
        MakeMixedZip(R + "/v/data/docs.zip", { { "manual.txt", Txt + (V ? "an addendum\n" : ""), false }, { "notes.txt", Txt.substr(0, 30000) + "notes", false } });
        if (V < 2) Put(R + (V ? "/v/data/moved.bin" : "/v/data/plain.bin"), Noise(9000, 5));
        if (V == 2) Put(R + "/v/late.bin", Noise(5000, 6));
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(R + "/v", R + "/pkg", "Build " + std::to_string(V), Store.get(), &Res, &Err, O));
        CHECK_EQ(Err, std::string());
        CHECK(Res.AnchorNotWritten.empty());
        Prev = Res.Node;
        const auto X = Build::Anchor::Open(R + "/flat/anchor-" + Build::AnchorId(Res.NodeCid, Res.Node) + ".idx", &Err);
        CHECK(X != nullptr);
        if (!X) break;
        // (its flat anchor: each laid entry's bytes where its layout says a build left them, end to end)
        std::string Flat;
        {
            Build::Layout L;
            CHECK(Build::ReadLayout(R + "/flat/anchor-" + Build::AnchorId(Res.NodeCid, Res.Node) + ".lay", &L));
            CHECK_EQ(L.At.size(), X->LaidCount());
            std::map<uint32_t, std::string> Files;
            for (size_t K = 0; K < L.At.size() && K < X->LaidCount(); ++K)
            {
                const uint32_t Fn = L.At[K].File; const uint64_t At = L.At[K].At;
                if (!Files.count(Fn)) { Files[Fn] = Read(R + "/flat/" + L.Files[Fn].first); CHECK_EQ(uint64_t(Files[Fn].size()), L.Files[Fn].second); }
                const uint64_t Sz = X->At(X->Laid(K)).Size;
                CHECK(At + Sz <= Files[Fn].size());
                if (At + Sz <= Files[Fn].size()) Flat += Files[Fn].substr(static_cast<size_t>(At), static_cast<size_t>(Sz));
            }
        }
        CHECK_EQ(uint64_t(Flat.size()), X->FlatSize());
        CHECK(X->LaidCount() >= 4);
        delta3::Reader Rd;
        bool ContentLaid = false, MemberLaid = false;
        for (size_t K = 0; K < X->LaidCount(); ++K)
        {
            const Build::Anchor::Entry E = X->At(X->Laid(K));
            const std::string Addr(E.Addr);
            if (Addr == "data/docs.zip#ZIP") ContentLaid = true;
            if (Addr == "data/docs.zip#ZIP:manual.txt") MemberLaid = true;
            std::string RErr;
            const auto S = Rd.openByRecord(Res.Unit, Addr, RErr, Res.NodeCid);
            CHECK(S != nullptr && S->size() == E.Size);
            if (!S || S->size() != E.Size || E.FlatAt + E.Size > Flat.size()) continue;
            std::string Got(static_cast<size_t>(E.Size), '\0');
            CHECK(S->preadAll(Got.data(), Got.size(), 0));
            CHECK(Got == Flat.substr(static_cast<size_t>(E.FlatAt), static_cast<size_t>(E.Size)));
        }
        CHECK(MemberLaid && !ContentLaid);
        if (V == 1) CHECK(X->Find("data/plain.bin") == Build::Anchor::None && X->Find("data/moved.bin") != Build::Anchor::None);
        if (V == 2) CHECK(X->Find("data/moved.bin") == Build::Anchor::None);
        CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2-" + std::to_string(V)));
    }
    fs::remove_all(R);
}

// Teeth (the review, 26 December): a file that becomes a link at the same path, then a file again. The node writes the
// link over the file (never null), so the file stayed in the node's anchor index though no reader has it there: the
// version after took its bytes "from the base", which does not hold them.
TEST(a_file_that_becomes_a_link_leaves_the_anchor_and_comes_back_as_new_bytes)
{
    const std::string R = Root("filelink");
    auto Store = Build::Table::Open(R + "/store");
    std::string Prev;
    for (int V = 0; V < 3; ++V)
    {
        fs::remove_all(R + "/v");
        fs::create_directories(R + "/v");
        Put(R + "/v/keep.bin", Noise(4000, 3));
        if (V == 1) fs::create_symlink("keep.bin", R + "/v/x.bin"); else Put(R + "/v/x.bin", Noise(6000, 9));
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(R + "/v", R + "/pkg", "Build " + std::to_string(V), Store.get(), &Res, &Err, O));
        CHECK_EQ(Err, std::string());
        Prev = Res.Node;
        const auto X = Build::Anchor::Open(R + "/flat/anchor-" + Build::AnchorId(Res.NodeCid, Res.Node) + ".idx", &Err);
        CHECK(X != nullptr);
        if (X) CHECK_EQ(X->Find("x.bin") != Build::Anchor::None, V != 1);
        if (V == 2) CHECK(Res.NewBytes >= 6000);                              // (stored again: its parent does not hold it)
        CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2-" + std::to_string(V)));
        Build::D3::Prover Pv; Pv.Deep = true;
        std::string Why;
        CHECK(Pv.Node(Res.Node, nullptr, Why));
        CHECK_EQ(Why, std::string());
    }
    fs::remove_all(R);
}

// ---------------------------------------------------------------------------------------------------------------
// The builder's bytes (26 December)

namespace {
// A source that names its files' recipes and can be made to lie about one.
struct RecipeSource : MemSource
{
    std::string Recipe(const Build::SourceEntry &E) override { return "made-of:" + E.Path; }
};
}

// Teeth: a file the store knows by its recipe is not read when a version is prepared; it is read only when its bytes
// are stored, and what is stored was hashed. A source that makes other bytes for that recipe the second time (a recipe
// taken unchecked from old storage) must fail the commit: a builder that stores them under the CID it remembered
// writes a delta whose file is not the file its node names.
TEST(a_file_read_only_when_it_is_stored_is_held_to_its_cid)
{
    const std::string R = Root("late-hash");
    auto Store = Build::Table::Open(R + "/store");
    RecipeSource S1;
    S1.Files["big.bin"] = Noise(90000, 1);
    S1.Files["other.bin"] = Noise(5000, 2);
    Build::CommitResult R1, R2, R3;
    std::string Err;
    CHECK(Build::Commit(S1, R + "/pkg-a", "One", Store.get(), &R1, &Err));
    CHECK_EQ(Err, std::string());
    // (another package, no parent: the file is this delta's to store; the store knows its recipe, so it is not hashed
    // when the version is prepared)
    RecipeSource S2;
    S2.Files = S1.Files;
    CHECK(Build::Commit(S2, R + "/pkg-b", "One", Store.get(), &R2, &Err));
    CHECK_EQ(Err, std::string());
    CHECK_EQ(R2.KnownByRecipe, uint64_t(2));
    RecipeSource S3;
    S3.Files = S1.Files;
    S3.Files["big.bin"][4000] ^= 1;                                       // (the same size, other bytes)
    CHECK(!Build::Commit(S3, R + "/pkg-c", "One", Store.get(), &R3, &Err));
    CHECK(Err.find("big.bin") != std::string::npos && Err.find("makes other bytes") != std::string::npos);
    CHECK(!fs::exists(R + "/pkg-c/One.vgtz") && !fs::exists(R + "/pkg-c/One.json"));
    fs::remove_all(R);
}

// Teeth: a child's flat anchor is its parent's bytes where the parent's build left them and its own where its own
// build left them: its layout names the parent's kept files for what it carries, and no flat anchor is written as a
// file of its own. When the parent's anchor leaves the cache, the bytes a kept child's layout still names stay, and
// bytes no layout names go. A builder that copies the anchor, or tidies away bytes a layout names, fails here.
TEST(a_childs_anchor_names_its_parents_bytes_and_copies_none)
{
    const std::string R = Root("layout-chain");
    auto Store = Build::Table::Open(R + "/store");
    unsigned Grace = 0;                                      // (bytes no layout names go at once; see below for the wait)
    auto Commit = [&](const std::string &Label, const std::string &Parent, uint64_t CacheBytes, const std::set<std::string> &Keep, int Changed) {
        const std::string F = R + "/src";
        fs::remove_all(F);
        for (int I = 0; I < 12; ++I) Put(F + "/d/f" + std::to_string(I) + ".dat", Noise(40000, 100 + I + (I < Changed ? 1000 : 0)));
        Build::CommitOptions O; O.Parent = Parent; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat"; O.FlatCacheBytes = CacheBytes; O.KeepAnchors = Keep;
        O.FlatCacheGrace = Grace;
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", Label, Store.get(), &Res, &Err, O));
        CHECK_EQ(Err, std::string());
        CHECK(Res.AnchorNotWritten.empty());
        return Res;
    };
    auto Names = [&](const Build::CommitResult &Of) { Build::Layout L; CHECK(Build::ReadLayout(R + "/flat/anchor-" + Build::AnchorId(Of.NodeCid, Of.Node) + ".lay", &L)); std::set<std::string> N; for (const auto &F : L.Files) N.insert(F.first); return N; };
    auto CacheBytes = [&] { uint64_t T = 0; for (const auto &X : fs::directory_iterator(R + "/flat")) if (X.path().filename().string().rfind("bytes-", 0) == 0) T += X.file_size(); return T; };
    const auto A = Commit("a", "", 16ull << 30, {}, 0);
    const std::set<std::string> An = Names(A);
    CHECK(!An.empty());
    for (const std::string &N : An) CHECK(N.rfind("bytes-" + A.NodeCid, 0) == 0 && fs::exists(R + "/flat/" + N));
    const uint64_t AfterA = CacheBytes();
    CHECK(AfterA >= 12 * 40000 && AfterA < 12 * 40000 + 200000);
    // b: two files changed. Its anchor is a's bytes for ten files and its own for two; the cache grew by its two files
    const auto B = Commit("b", A.Node, 16ull << 30, {}, 2);
    const std::set<std::string> Bn = Names(B);
    bool OfA = false, OfB = false;
    for (const std::string &N : Bn) { OfA = OfA || An.count(N); OfB = OfB || N.rfind("bytes-" + B.NodeCid, 0) == 0; CHECK(fs::exists(R + "/flat/" + N)); }
    CHECK(OfA && OfB);
    const uint64_t AfterB = CacheBytes();
    CHECK(AfterB - AfterA >= 2 * 40000 && AfterB - AfterA < 2 * 40000 + 100000);
    CHECK(!fs::exists(R + "/flat/anchor-" + B.NodeCid));                  // (no flat anchor as a file of its own)
    // c over b, the cache held to nothing but what is kept (b's anchor): a's anchor goes, the bytes b's layout names stay
    const auto C = Commit("c", B.Node, 1, { B.NodeCid }, 3);
    CHECK(C.AnchorMissing.empty() && C.UnitBytes < 60000);                // (a delta of b: one file new)
    CHECK(!fs::exists(R + "/flat/anchor-" + Build::AnchorId(A.NodeCid, A.Node) + ".lay"));
    for (const std::string &N : Names(B)) CHECK(fs::exists(R + "/flat/" + N));
    // d over b again, nothing kept but itself: b's anchor goes, and with it every byte only it named
    const auto D = Commit("d", B.Node, 1, {}, 4);
    CHECK(D.AnchorMissing.empty() && D.UnitBytes < 100000);
    CHECK(!fs::exists(R + "/flat/anchor-" + Build::AnchorId(B.NodeCid, B.Node) + ".lay"));
    const std::set<std::string> Dn = Names(D);
    for (const auto &X : fs::directory_iterator(R + "/flat"))
    {
        const std::string N = X.path().filename().string();
        if (N.rfind("bytes-", 0) == 0) CHECK(Dn.count(N) == 1);          // (bytes no layout names are gone)
    }
    for (const std::string &N : Dn) CHECK(fs::exists(R + "/flat/" + N));
    // a file no layout names is left alone while it is new: it may be a build's under way, whose layout is yet to come
    {
        Put(R + "/flat/bytes-of-a-build-under-way.0", "its layout is not written yet");
        Grace = 600;
        const auto D2 = Commit("d2", D.Node, 16ull << 30, { D.NodeCid }, 4);
        CHECK(fs::exists(R + "/flat/bytes-of-a-build-under-way.0"));
        Grace = 0;
        const auto D3 = Commit("d3", D.Node, 16ull << 30, { D.NodeCid }, 4);
        CHECK(!fs::exists(R + "/flat/bytes-of-a-build-under-way.0"));
        CHECK(D2.AnchorMissing.empty() && D3.AnchorMissing.empty());
    }
    // a kept file cut short is not the file d's layout names: e is built over d all the same, its base made again from
    // the package, and is a delta of it
    for (const std::string &N : Dn) { const auto Sz = fs::file_size(R + "/flat/" + N); if (Sz > 10) { fs::resize_file(R + "/flat/" + N, Sz - 7); break; } }
    const auto E5 = Commit("e", D.Node, 16ull << 30, {}, 5);
    CHECK(E5.AnchorMissing.empty() && E5.UnitBytes < 60000);
    // a kept file that grew is not the file e's layout names either (its length is part of what the layout says): f's
    // base is made again from the package, into a file of the cache that says so
    auto Made = [&] { size_t N = 0; for (const auto &X : fs::directory_iterator(R + "/flat")) if (X.path().extension() == ".made") ++N; return N; };
    const size_t MadeBefore = Made();
    for (const std::string &N : Names(E5)) { std::ofstream(R + "/flat/" + N, std::ios::binary | std::ios::app) << "x"; break; }
    const auto F6 = Commit("f", E5.Node, 16ull << 30, {}, 6);
    CHECK(F6.AnchorMissing.empty() && F6.UnitBytes < 60000);
    CHECK(Made() > MadeBefore);
    // hashes a layout places past the end of their file: no layout (they would be read from beyond it); g is built
    // over f all the same
    {
        Build::Layout L;
        CHECK(Build::ReadLayout(R + "/flat/anchor-" + Build::AnchorId(F6.NodeCid, F6.Node) + ".lay", &L));
        bool Any = false;
        for (auto &X : L.At) if (X.HashFile != Build::Layout::None) { X.HashAt = 1ull << 40; Any = true; break; }
        CHECK(Any);
        std::string LErr;
        CHECK(Build::WriteLayout(R + "/flat/anchor-" + Build::AnchorId(F6.NodeCid, F6.Node) + ".lay", L, &LErr));
    }
    const size_t MadeThen = Made();
    const auto G7 = Commit("g", F6.Node, 16ull << 30, {}, 7);
    CHECK(G7.AnchorMissing.empty() && G7.UnitBytes < 60000);
    CHECK(Made() > MadeThen);
    // a layout written before the machine last started is no layout: what it names was never forced to the disk, and a
    // file of the right length may hold pages that did not reach it. h is built over g all the same, its base made again
    {
        Build::Layout L;
        const std::string Lp = R + "/flat/anchor-" + Build::AnchorId(G7.NodeCid, G7.Node) + ".lay";
        CHECK(Build::ReadLayout(Lp, &L));
        CHECK(!L.Boot.empty() && L.Boot == Build::BootId());
        L.Boot = "the start before this one";
        std::string LErr;
        CHECK(Build::WriteLayout(Lp, L, &LErr));
    }
    const size_t MadeAgain = Made();
    const auto H8 = Commit("h", G7.Node, 16ull << 30, {}, 8);
    CHECK(H8.AnchorMissing.empty() && H8.UnitBytes < 60000);
    CHECK(Made() > MadeAgain);
    // an anchor is kept under its node's CID and its delta's own mark: the same files committed into two packages
    // with other settings are the same node and two deltas, and each has its own anchor
    {
        std::string Text;
        for (int I = 0; I < 20000; ++I) Text += "line " + std::to_string(I * 7919 % 1000) + " of a file that compresses\n";
        fs::remove_all(R + "/src2");
        Put(R + "/src2/readme.txt", Text);
        Build::CommitResult P1, P2;
        std::string E2;
        Build::CommitOptions O2; O2.CacheDir = R + "/cache"; O2.FlatCache = R + "/flat";
        O2.Level = 19;
        CHECK(Build::CommitFolder(R + "/src2", R + "/pkg-p", "t", Store.get(), &P1, &E2, O2));
        O2.Level = 1;
        CHECK(Build::CommitFolder(R + "/src2", R + "/pkg-q", "t", Store.get(), &P2, &E2, O2));
        CHECK_EQ(P1.NodeCid, P2.NodeCid);
        CHECK(P1.UnitBytes != P2.UnitBytes);
        const std::string Id1 = Build::AnchorId(P1.NodeCid, P1.Node), Id2 = Build::AnchorId(P2.NodeCid, P2.Node);
        CHECK(!Id1.empty() && !Id2.empty() && Id1 != Id2 && Id1.rfind(P1.NodeCid + "-", 0) == 0);
        CHECK(fs::exists(R + "/flat/anchor-" + Id2 + ".idx") && fs::exists(R + "/flat/anchor-" + Id2 + ".lay"));
        CHECK(Build::AnchorId(P1.NodeCid, R + "/pkg-p/no such node.json").empty());
    }
    // the chain proves from the package alone
    Build::D3::Prover Pv;
    for (const auto *X : { &A, &B, &C, &D, &E5, &F6, &G7, &H8 }) { Build::D3::Prover::Result Pr; std::string PE; CHECK(Pv.Node(X->Node, &Pr, PE)); CHECK_EQ(PE, std::string()); }
    fs::remove_all(R);
}

// Teeth: a commit cut short between its two writes leaves a delta with no node. The next commit of that label takes its
// place; a delta whose node is in the package under any name is never taken for one. A builder that refuses the label
// for ever, or removes a delta a node needs, fails here.
TEST(a_delta_left_without_its_node_is_made_again)
{
    const std::string R = Root("orphan");
    auto Store = Build::Table::Open(R + "/store");
    Put(R + "/src/a.bin", Noise(30000, 1));
    Build::CommitResult R1, R2, R3;
    std::string Err;
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "One", Store.get(), &R1, &Err));
    const std::string NodeBytes = Read(R1.Node);
    // (the node gone, as if the commit had stopped before writing it)
    fs::remove(R1.Node);
    Put(R + "/src/a.bin", Noise(30000, 2));
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "One", Store.get(), &R2, &Err));
    CHECK_EQ(Err, std::string());
    CHECK(R2.NodeCid != R1.NodeCid);
    { Build::D3::Prover Pv; Build::D3::Prover::Result Pr; std::string PE; CHECK(Pv.Node(R2.Node, &Pr, PE)); CHECK_EQ(PE, std::string()); }
    // a delta whose node is there under another name is some node's storage: the label is refused, the delta stays
    fs::rename(R2.Node, R + "/pkg/Renamed.json");
    const auto Before = fs::file_size(R2.Unit);
    CHECK(!Build::CommitFolder(R + "/src", R + "/pkg", "One", Store.get(), &R3, &Err));
    CHECK(Err.find("Renamed.json") != std::string::npos);
    CHECK(fs::exists(R2.Unit) && fs::file_size(R2.Unit) == Before);
    fs::remove_all(R);
}

// Teeth: old storage is asked a file at a time, and a file's recipe is the first of its lines whose inputs are all
// made: one that reads a file nothing makes, or that goes round in a ring with another, is passed over for the next.
// A reader that takes the first line it finds gives no bytes for such a file (or the wrong error for ever).
TEST(a_file_of_old_storage_is_made_by_its_first_recipe_that_can_be_made)
{
    const std::string R = Root("lazy-recipes");
    const std::string Base = Noise(8000, 1), X = Base.substr(100, 5000), M = Base.substr(200, 3000);
    auto CidOf = [](const std::string &B) { return Build::HashBytes(reinterpret_cast<const unsigned char *>(B.data()), B.size(), 1).Cid; };
    Put(R + "/old/base.bin", Base);
    const std::string M2 = Base.substr(300, 3000), M2c = CidOf(M2);
    const std::string Bc = CidOf(Base), Xc = CidOf(X), Mc = CidOf(M), Yc = CidOf(Noise(6000, 50)), Wc = CidOf(Noise(6000, 51)), Qc = CidOf("never stored");
    // x: a range of y first (y and w are made of each other: a ring), then pieces of the plain file
    // m: a range of a file nothing makes first, then pieces of the plain file
    const std::string Tree = "VGTREE 2\n"
        "range\tx.bin\t5000\t" + Xc + "\t" + Yc + "\t0..5000\n"
        "pieces\tx.bin\t5000\t" + Xc + "\t-\t" + Bc + " 100..5100\n"
        "range\ty.bin\t6000\t" + Yc + "\t" + Wc + "\t0..6000\n"
        "range\tw.bin\t6000\t" + Wc + "\t" + Yc + "\t0..6000\n"
        "range\tm.bin\t3000\t" + Mc + "\t" + Qc + "\t0..3000\n"
        "pieces\tm.bin\t3000\t" + Mc + "\t-\t" + Bc + " 200..3200\n"
        "range\tm2.bin\t3000\t" + M2c + "\t" + Qc + "\t0..3000\n"          // (asked after m: by then that file is known to be made by nothing)
        "pieces\tm2.bin\t3000\t" + M2c + "\t-\t" + Bc + " 300..3300\n";
    MakeMixedZip(R + "/old/t.vgtz", { { "TREE.txt", Tree, true } });
    auto NodeOf = [](const std::string &Label, const std::vector<std::tuple<std::string, uint64_t, std::string>> &Files) {
        nlohmann::ordered_json N2, Fs = nlohmann::ordered_json::object();
        N2["LABEL"] = Label;
        for (const auto &[P, Sz, C] : Files) Fs[P] = nlohmann::ordered_json::array({ Sz, C });
        N2["FILES"] = std::move(Fs);
        return N2;
    };
    const nlohmann::ordered_json N = NodeOf("Old", { { "m.bin", 3000, Mc }, { "m2.bin", 3000, M2c }, { "x.bin", 5000, Xc } });
    std::string Err;
    auto Src = Build::StoredSource::Open(N, { R + "/old" }, R + "/cache", R + "/scratch", "Old", &Err);
    CHECK(Src != nullptr);
    CHECK_EQ(Err, std::string());
    if (!Src) return;
    std::vector<Build::SourceEntry> L;
    CHECK(Src->List(&L, nullptr) && L.size() == 3);
    for (const Build::SourceEntry &E : L)
    {
        std::string BE;
        const auto F = Src->Bytes(E, &BE);
        CHECK_EQ(BE, std::string());
        CHECK(F && std::string(reinterpret_cast<const char *>(F->P), F->N) == (E.Path == "x.bin" ? X : E.Path == "m.bin" ? M : M2));
    }
    // a file whose only recipes go round in a ring is said so when it is read: nothing makes it
    {
        const nlohmann::ordered_json N2 = NodeOf("Ring", { { "y.bin", 6000, Yc } });
        auto S2 = Build::StoredSource::Open(N2, { R + "/old" }, R + "/cache", R + "/scratch2", "Ring", &Err);
        CHECK(S2 != nullptr);
        std::vector<Build::SourceEntry> L2;
        std::string BE;
        if (S2) { CHECK(S2->List(&L2, nullptr) && L2.size() == 1); CHECK(!L2.empty() && !S2->Bytes(L2[0], &BE) && BE.find("nothing in its package makes it") != std::string::npos); }
    }
    // a node naming a file with no line at all is refused when the source is opened
    {
        const nlohmann::ordered_json N3 = NodeOf("Lost", { { "q.bin", 12, Qc } });
        std::string E3;
        CHECK(Build::StoredSource::Open(N3, { R + "/old" }, R + "/cache", R + "/scratch3", "Lost", &E3) == nullptr);
        CHECK(E3.find("nothing in its package makes") != std::string::npos);
    }
    fs::remove_all(R);
}

// THE BYTES LET GO (26 December). A container inside a container inside a container: each level's bytes go back to the
// builder's disk when the level is decoded, so the arena never holds more than two of them, and at the end only the
// file inside. Teeth: every level kept until the commit ends (three of them at once: Bloodborne's package held 87 GB
// of a disk with 88 free), or a member's stretch given back with its container's (the engine then makes other bytes).
TEST(a_container_inside_containers_gives_each_level_back_as_it_is_decoded)
{
    const std::string R = Root("levels");
    const uint64_t S = 64u << 20, M = 1u << 20;
    const std::string F = Noise(S, 31);
    // (an archive that packs nothing: decoding and proving a level is a copy and a hash of it)
    Put(R + "/src/deep.sarc", MakeSarc({ { "l1.sarc", MakeSarc({ { "l2.sarc", MakeSarc({ { "f.bin", F } }) } }) } }));
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Deep", Store.get(), &Res, &Err, O));
    CHECK(Err.empty());
    CHECK(Res.Decoded == 3);
    CHECK(Res.ScratchBytes >= 3 * S);                       // (three levels were written)
    // (two levels and what a lane asks of the disk ahead, 16 MiB each of three lanes; three levels are 192 MiB and more)
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "peak %llu MiB, held %llu MiB\n", static_cast<unsigned long long>(Res.ScratchPeak / M), static_cast<unsigned long long>(Res.ScratchHeld / M));
    CHECK(Res.ScratchPeak >= 2 * S && Res.ScratchPeak < 190 * M);
    CHECK(Res.ScratchHeld >= S && Res.ScratchHeld < S + 60 * M);
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    CHECK(LineOf(Tree, "deep.sarc#SARC:l1.sarc#SARC:l2.sarc#SARC:f.bin").rfind("=\t", 0) == 0);
    CHECK(NodeListsMember(Res.Node, "deep.sarc#SARC:l1.sarc#SARC:l2.sarc#SARC:f.bin", S, CidOfBytes(F)));   // (each level's contents inside the one above: 25.3)
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Once the plan knows what is stored, nothing else stays in the arena: a version that changes one small member of an
// archive holds that member, not the archive it decoded to find it. Teeth: the arena swept only when the commit ends
// (the unchanged member's 96 MiB held through the match, the record and the delta's writing).
TEST(a_version_holds_on_the_builders_disk_only_what_it_stores)
{
    const std::string R = Root("holds");
    const uint64_t M = 1u << 20;
    const std::string Big = Noise(96 * M, 5);
    Put(R + "/b1/pack.sarc", MakeSarc({ { "big.bin", Big }, { "small.bin", Noise(9000, 6) } }));
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res, Res2;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/b1", R + "/pkg", "One", Store.get(), &Res, &Err, O));
    CHECK(Err.empty() && Res.Decoded == 1);
    CHECK(Res.ScratchHeld >= 96 * M);                       // (the first version stores it)
    Put(R + "/b2/pack.sarc", MakeSarc({ { "big.bin", Big }, { "small.bin", Noise(9000, 7) } }));
    Build::CommitOptions O2 = O; O2.Parent = Res.Node;
    CHECK(Build::CommitFolder(R + "/b2", R + "/pkg", "Two", Store.get(), &Res2, &Err, O2));
    CHECK(Err.empty() && Res2.Decoded == 1);
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "peak %llu MiB, held %llu MiB, unit %llu\n", static_cast<unsigned long long>(Res2.ScratchPeak / M), static_cast<unsigned long long>(Res2.ScratchHeld / M), static_cast<unsigned long long>(Res2.UnitBytes));
    CHECK(Res2.ScratchPeak >= 96 * M);                      // (it was decoded: the archive lay there)
    CHECK(Res2.ScratchHeld < 72 * M);                       // (and is gone: what three lanes asked ahead, and the small member)
    CHECK(Res2.UnitBytes < M);
    CHECK(EngineMakesEveryFile(Res2.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// A container that was decoded and let go, and that a container planned later reads as its side input, is made again
// from its members and held to its CID: the dictionary here is itself a zip, decoded two waves before the file that
// needs it is planned again. Teeth: a part let go that cannot be had again (the file is then kept whole, its side
// "missing", and what is decided depends on what was given back), or one made again as other bytes.
TEST(a_side_input_that_was_decoded_and_let_go_is_made_again)
{
    const std::string R = Root("sideagain");
    // (a zip with a member stored as it is, so the zip's own bytes hold words the file's frame is matched against,
    // and members deflated, so the zip is a closed container: made of its content, let go once decoded)
    std::string Words;
    for (int I = 0; I < 200; ++I) Words += "actor_" + std::to_string(I * 7919 % 1000) + "_bfres_model_texture_shader ";
    MakeMixedZip(R + "/dict.zip", { { "words.txt", Words, true }, { "d0.txt", std::string(9000, 'x') + Noise(5000, 41), false },
                                    { "d1.txt", std::string(7000, 'y') + Noise(5000, 42), false } });
    const std::string Dict = Read(R + "/dict.zip");
    CHECK(Dict.size() > 4096);
    std::string Text;
    for (int I = 0; I < 400; ++I) Text += "actor_" + std::to_string(I * 104729 % 1000) + "_bfres_model_texture_shader " + std::to_string(I) + "\n";
    Text += Noise(6000, 9);
    CHECK(Zstd(Text, Dict).size() < Zstd(Text).size());     // (the dictionary is used)
    // (the zip first and 70 KiB after it: a SARC that ended with a zip's directory would be taken for the zip)
    Put(R + "/b1/Pack/ZsDic.pack.zs", Zstd(MakeSarc({ { "zs.zsdic", Dict }, { "bcett.byml.zsdic", Noise(70000, 4) } })));
    Put(R + "/b1/Model/a.bfres.zs", Zstd(Text, Dict));
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/b1", R + "/pkg", "One", Store.get(), &Res, &Err, O));
    CHECK(Err.empty());
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "decoded %llu, side missing %llu\n", static_cast<unsigned long long>(Res.Decoded), static_cast<unsigned long long>(Res.SideMissing));
    CHECK(Res.Decoded == 4 && Res.SideMissing == 0);       // ZsDic.pack.zs, its SARC, the dictionary (a zip), a.bfres.zs
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
    CHECK(Tree.find("\nModel/a.bfres.zs\t=\tZSTDDICT/") != std::string::npos && Tree.find("\tModel/a.bfres.zs#ZSTDDICT#rec\tPack/ZsDic.pack.zs#ZSTD:data#SARC:zs.zsdic\n") != std::string::npos);
    const size_t L = Tree.find("\nPack/ZsDic.pack.zs#ZSTD:data#SARC:zs.zsdic\t");
    CHECK(L != std::string::npos && Tree.substr(L + 1, Tree.find('\n', L + 1) - L - 1).find("\t=\tZIP/") != std::string::npos);   // (the side is a closed container)
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// The deep proof: every file a node lists is made a second time, down its chain of records (the walk), beside its
// making through the map; each of the two a job of its own, so a large file's two makings run side by side. Teeth: a
// proof asked to be deep that walks nothing, or one that counts a file's bytes twice for having made it twice.
TEST(a_deep_proof_makes_every_listed_file_a_second_time_by_its_records)
{
    const std::string R = Root("deepproof");
    auto Store = Build::Table::Open(R + "/store");
    Put(R + "/v0/a.bin", Noise(40000, 1));
    Put(R + "/v0/b.bin", Noise(9000, 2));
    Put(R + "/v0/c.bin", Noise(300, 3));
    Build::CommitResult Res, Res2;
    std::string Err, Why;
    CHECK(Build::CommitFolder(R + "/v0", R + "/pkg", "v0", Store.get(), &Res, &Err));
    Put(R + "/v1/a.bin", Noise(40000, 1));
    Put(R + "/v1/b.bin", Noise(9000, 2) + "more");
    Put(R + "/v1/d.bin", Noise(5000, 4));
    Build::CommitOptions O2; O2.Parent = Res.Node;
    CHECK(Build::CommitFolder(R + "/v1", R + "/pkg", "v1", Store.get(), &Res2, &Err, O2));
    Build::D3::Prover Plain, Deep;
    Deep.Deep = true;
    Build::D3::Prover::Result P0, P1, D0, D1;
    CHECK(Plain.Node(Res.Node, &P0, Why) && Plain.Node(Res2.Node, &P1, Why));
    CHECK(Deep.Node(Res.Node, &D0, Why) && Deep.Node(Res2.Node, &D1, Why));
    CHECK(P0.Checked == 3 && P0.ByRecord == 0 && P1.Checked >= 2 && P1.ByRecord == 0);
    CHECK(D0.Checked == P0.Checked && D0.ByRecord == D0.Checked);
    CHECK(D1.Checked == P1.Checked && D1.ByRecord == D1.Checked);
    CHECK(D0.Bytes == P0.Bytes && D1.Bytes == P1.Bytes && D0.Parts == P0.Parts && D1.Parts == P1.Parts);
    fs::remove_all(R);
}

// Every stream of one member is a ring (its content is that member, whole, and the member has the content's bytes:
// a copy of it), cut by storing the member. All of them are cut in one walk of the plan. Teeth: the walk begun again
// from the first part after every cut (forty thousand streams took minutes; Bloodborne's plan, a million parts with
// tens of thousands of such streams, held one thread for over half an hour after everything was decoded).
TEST(a_plan_of_many_one_member_streams_has_its_rings_cut_in_one_walk)
{
    Build::Plan P;
    const unsigned N = 40000;
    std::vector<uint32_t> Ks, Cs, Ms;
    for (unsigned I = 0; I < N; ++I)
    {
        const std::string Name = "f" + std::to_string(I) + ".zs";
        auto Make = [&](const std::string &Addr, const std::string &Cid, uint64_t Size, Build::Part::Kind What, uint32_t Up) {
            Build::Part X;
            X.Addr = Addr; X.Cid = Cid; X.Size = Size; X.What = What; X.TopLen = static_cast<uint32_t>(Name.size()); X.Depth = Up == Build::NoPart ? 0 : 1;
            return P.Add(std::move(X), Up);
        };
        const uint32_t K = Make(Name, "k" + std::to_string(I), 50, Build::Part::File, Build::NoPart);
        const uint32_t C = Make(Name + "#ZSTD", "d" + std::to_string(I), 100, Build::Part::Content, K);
        const uint32_t Rc = Make(Name + "#ZSTD#rec", "r" + std::to_string(I), 10, Build::Part::Rec, K);
        const uint32_t M = Make(Name + "#ZSTD:data", "d" + std::to_string(I), 100, Build::Part::Member, K);
        P.Parts[C].How = Build::Part::Joined;
        P.SetPieces(C, { { Build::Piece::Own, M, 0, 100 } });
        Build::Closing Cl;
        Cl.Enc = "ZSTD"; Cl.Version = 1; Cl.Args = { C, Rc };
        P.Parts[K].How = Build::Part::Closed;
        P.Parts[K].Ref = static_cast<uint32_t>(P.Closings.size());
        P.Closings.push_back(std::move(Cl));
        Ks.push_back(K); Cs.push_back(C); Ms.push_back(M);
    }
    Build::BaseOf Base;
    Build::CommitResult R;
    std::string Err;
    const auto T0 = std::chrono::steady_clock::now();
    CHECK(Build::Resolve(P, Base, true, R, &Err));
    const double S = std::chrono::duration<double>(std::chrono::steady_clock::now() - T0).count();
    CHECK(Err.empty());
    bool Right = true;
    for (unsigned I = 0; I < N && Right; ++I)
        Right = P.Parts[Ks[I]].How == Build::Part::Closed && P.Parts[Cs[I]].How == Build::Part::Joined && P.Parts[Ms[I]].How == Build::Part::Stored;
    CHECK(Right);
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "resolved in %.2f s\n", S);
    CHECK(S < 20);                                           // (a fraction of a second; begun again after each cut, minutes)
    // a ring with no copy on it is refused, and named
    Build::Plan Q;
    Build::Part A, B;
    A.Addr = "a"; A.Cid = "x"; A.Size = 5; A.TopLen = 1;
    B.Addr = "b"; B.Cid = "y"; B.Size = 5; B.TopLen = 1;
    const uint32_t Ai = Q.Add(std::move(A), Build::NoPart), Bi = Q.Add(std::move(B), Build::NoPart);
    Q.Parts[Ai].How = Build::Part::Joined; Q.SetPieces(Ai, { { Build::Piece::Own, Bi, 0, 5 } });
    Q.Parts[Bi].How = Build::Part::Joined; Q.SetPieces(Bi, { { Build::Piece::Own, Ai, 0, 5 } });
    CHECK(!Build::Resolve(Q, Base, true, R, &Err) && Err.find("is made of itself") != std::string::npos);
}

#include "vgthreads.h"

// A WIDE READ: a file that is many parts (an archive read in place, each member closed again by its plugin) read a
// megabyte or more at a time is made on the threads the process has to spare, through the map and through the walk,
// and is the same bytes as when read a little at a time on one. Teeth: a part put at the wrong place of the caller's
// buffer, a range left unread when a helper took it, a walk that still holds the reader's lock while it reads (then
// no helper ever gets a range: nothing is lent), or wide reads on without being asked for (a launch's reads stay on
// the thread that asks).
TEST(a_wide_read_of_a_file_of_many_parts_is_made_on_spare_threads_and_is_the_same_bytes)
{
    const std::string R = Root("wide");
    std::vector<std::tuple<std::string, std::string, bool>> Files;
    for (int I = 0; I < 40; ++I)
    {
        std::string T;
        for (int J = 0; J < 2500; ++J) T += "image " + std::to_string(I) + " row " + std::to_string(J * (I + 3) % 977) + " of the atlas\n";
        Files.emplace_back("img/i" + std::to_string(I) + ".zst", Zstd(T + Noise(90000, 100 + I)), true);   // (stored: each a stream of its own)
    }
    fs::create_directories(R + "/src");
    MakeMixedZip(R + "/src/res.goo", Files);
    const std::string Want = Read(R + "/src/res.goo");
    CHECK(Want.size() > (3u << 20));
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Wide", Store.get(), &Res, &Err, O));
    CHECK(Err.empty() && Res.Rejoined == 1 && Res.Decoded >= 40);
    auto ReadAll = [&](ByteSource &S, size_t Step) {
        std::string Out(S.size(), '\0');
        for (uint64_t At = 0; At < Out.size(); At += Step)
            if (!S.preadAll(Out.data() + At, static_cast<size_t>(std::min<uint64_t>(Step, Out.size() - At)), At)) return std::string("does not read");
        return Out;
    };
    const bool Was = vgthreads::WideReads().exchange(false);
    {
        delta3::Reader Rd;
        const auto Fm = Rd.flatten(Res.Unit, Err, Res.NodeCid);
        CHECK(Fm != nullptr);
        if (Fm)
        {
            const auto Map = Rd.openFlat(Fm, "res.goo", Err);
            const auto Walk = Rd.openByRecord(Res.Unit, "res.goo", Err, Res.NodeCid);
            CHECK(Map && Walk);
            if (Map && Walk)
            {
                // not asked for: a read as wide as the file lends nothing
                const uint64_t L0 = vgthreads::Lent().load();
                CHECK(ReadAll(*Map, Want.size()) == Want && ReadAll(*Walk, Want.size()) == Want);
                CHECK(vgthreads::Lent().load() == L0);
                // asked for: the map's read lends threads, then the walk's does; narrow reads lend none; all the same bytes
                vgthreads::WideReads().store(true);
                CHECK(ReadAll(*Map, 65536) == Want && ReadAll(*Walk, 65536) == Want);
                CHECK(vgthreads::Lent().load() == L0);
                const uint64_t H0 = vgthreads::Helped().load();
                CHECK(ReadAll(*Map, Want.size()) == Want);
                const uint64_t L1 = vgthreads::Lent().load(), H1 = vgthreads::Helped().load();
                CHECK(vgthreads::Limit() < 2 || (L1 > L0 && H1 > H0));
                // (the walk's helpers take ranges only if the lock is free while bytes are read)
                CHECK(ReadAll(*Walk, Want.size()) == Want);
                CHECK(vgthreads::Limit() < 2 || (vgthreads::Lent().load() > L1 && vgthreads::Helped().load() > H1));
                CHECK(ReadAll(*Map, (1u << 20) + 12345) == Want && ReadAll(*Walk, (1u << 20) + 777) == Want);
                // (and several at once on one reader, each opening the file for itself: walks no longer wait for one another)
                {
                    std::vector<std::thread> Ts;
                    std::atomic<int> Wrong{ 0 };
                    for (int T = 0; T < 6; ++T)
                        Ts.emplace_back([&, T] {
                            std::string E2;
                            const auto S = T % 2 ? Rd.openByRecord(Res.Unit, "res.goo", E2, Res.NodeCid) : Rd.openFlat(Fm, "res.goo", E2);
                            if (!S || ReadAll(*S, T < 3 ? Want.size() : 300000) != Want) ++Wrong;
                        });
                    for (std::thread &T : Ts) T.join();
                    CHECK(Wrong.load() == 0);
                }
                CHECK(vgthreads::Busy().load() == 0);       // (every thread lent was given back)
            }
        }
    }
    // and the deep proof, which reads this way, proves it
    Build::D3::Prover Deep;
    Deep.Deep = true;
    Build::D3::Prover::Result D0;
    std::string Why;
    CHECK(Deep.Node(Res.Node, &D0, Why));
    CHECK(D0.Checked == 1 && D0.ByRecord == 1 && vgthreads::Busy().load() == 0);
    vgthreads::WideReads().store(Was);
    fs::remove_all(R);
}

// The rings cut in one walk are the rings a walk begun again after every cut would cut, in the same order, whatever
// the plan: rings through one another, a cut in the middle of the walk's stack, a cut of the part the walk began at.
// Held against that slower way on two thousand plans made by chance. Teeth: a part left unvisited after a cut, a
// finished part that should have been walked again, another copy cut than the one the first ring found names.
TEST(the_rings_cut_in_one_walk_are_those_cut_by_beginning_again_each_time)
{
    auto Inputs = [](const Build::Plan &P, uint32_t I) {
        std::vector<uint32_t> In;
        const Build::Part &X = P.Parts[I];
        if (X.How == Build::Part::Ranges || X.How == Build::Part::Joined) { for (uint32_t J = X.P0; J < X.P0 + X.Pn; ++J) if (P.Pieces[J].K == Build::Piece::Own) In.push_back(P.Pieces[J].Of); }
        else if (X.How == Build::Part::Closed) In = P.Closings[X.Ref].Args;
        else if (X.How == Build::Part::Copy) In.push_back(X.Ref);
        return In;
    };
    // (the way it was: the first ring a walk from the start finds, cut; and again, until none)
    auto Old = [&](Build::Plan &P) {
        for (;;)
        {
            std::vector<uint8_t> Color(P.Parts.size(), 0);
            struct Frame { uint32_t I; std::vector<uint32_t> In; size_t At; };
            std::vector<Frame> Stack;
            std::vector<uint32_t> Ring;
            for (uint32_t Root : P.Order)
            {
                if (Color[Root] || !Ring.empty()) continue;
                Color[Root] = 1; Stack.push_back({ Root, Inputs(P, Root), 0 });
                while (!Stack.empty() && Ring.empty())
                {
                    Frame &F = Stack.back();
                    if (F.At == F.In.size()) { Color[F.I] = 2; Stack.pop_back(); continue; }
                    const uint32_t J = F.In[F.At++];
                    if (Color[J] == 2) continue;
                    if (Color[J] == 1) { size_t K = Stack.size(); while (K-- > 0) { Ring.push_back(Stack[K].I); if (Stack[K].I == J) break; } break; }
                    Color[J] = 1; Stack.push_back({ J, Inputs(P, J), 0 });
                }
            }
            if (Ring.empty()) return true;
            uint32_t Cut = Build::NoPart;
            for (uint32_t I : Ring) if (P.Parts[I].How == Build::Part::Copy && (Cut == Build::NoPart || I > Cut)) Cut = I;
            if (Cut == Build::NoPart) return false;
            P.Parts[Cut].How = Build::Part::Stored; P.Parts[Cut].Ref = Build::NoPart; P.Parts[Cut].Pn = 0;
        }
    };
    uint32_t X = 12345;
    auto Rnd = [&](uint32_t N) { X = X * 1664525u + 1013904223u; return (X >> 8) % N; };
    unsigned Cuts = 0, Refused = 0, Differ = 0;
    for (int Round = 0; Round < 2000; ++Round)
    {
        const uint32_t N = 3 + Rnd(40);
        auto Make = [&](Build::Plan &P) {
            for (uint32_t I = 0; I < N; ++I) { Build::Part T; T.Addr = "p" + std::to_string(I); T.Cid = "c" + std::to_string(I); T.Size = 10; T.TopLen = static_cast<uint32_t>(T.Addr.size()); P.Add(std::move(T), Build::NoPart); }
        };
        Build::Plan A;
        Make(A);
        // (mostly copies, so that most rings can be cut; some joined and closed parts; edges to anywhere, itself left out)
        for (uint32_t I = 0; I < N; ++I)
        {
            auto Other = [&] { uint32_t J = Rnd(N); return J == I ? (J + 1) % N : J; };
            const uint32_t Kind = Rnd(10);
            if (Kind < 5) { A.Parts[I].How = Build::Part::Copy; A.Parts[I].Ref = Other(); }
            else if (Kind < 7) { std::vector<Build::Piece> Ps; for (uint32_t K = 0, M = 1 + Rnd(3); K < M; ++K) Ps.push_back({ Build::Piece::Own, Other(), 0, 5 }); A.Parts[I].How = Build::Part::Joined; A.SetPieces(I, Ps); }
            else if (Kind < 8) { Build::Closing Cl; Cl.Enc = "X"; Cl.Args = { Other(), Other() }; A.Parts[I].How = Build::Part::Closed; A.Parts[I].Ref = static_cast<uint32_t>(A.Closings.size()); A.Closings.push_back(Cl); }
            else A.Parts[I].How = Build::Part::Stored;
        }
        for (uint32_t I = 0; I < N; ++I) A.Order.push_back(I);
        // (the walk's order is the plan's: tried in another order too)
        if (Round % 2) for (uint32_t I = N; I-- > 1;) std::swap(A.Order[I], A.Order[Rnd(I + 1)]);
        Build::Plan B = A;
        std::string Why;
        const bool Oa = Old(A), Ob = Build::CutRings(B, &Why);
        if (Oa != Ob) { ++Differ; continue; }
        if (!Oa) { ++Refused; CHECK(Why.find("is made of itself") != std::string::npos); continue; }
        for (uint32_t I = 0; I < N; ++I)
        {
            if (A.Parts[I].How != B.Parts[I].How || A.Parts[I].Ref != B.Parts[I].Ref) { ++Differ; break; }
            if (A.Parts[I].How == Build::Part::Stored) ++Cuts;
        }
    }
    CHECK(Differ == 0);
    CHECK(Cuts > 2000 && Refused > 50);                     // (both happened, many times)
}

// A parent's anchor that is no longer in the flat cache (the machine started again since) is made again from the
// package for the child's commit; if that commit then fails, what was made again goes with it: left there, it is what
// took the room, and the next try would find less. Teeth: a failed commit that leaves the base it made in the cache.
TEST(a_base_made_again_for_a_commit_that_fails_does_not_stay)
{
    const std::string R = Root("remade");
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitOptions O; O.FlatCache = R + "/flat"; O.FlatCacheGrace = 0;
    RecipeSource S0;                                        // (another package first: the store learns late.bin's recipe)
    S0.Files["late.bin"] = Noise(30000, 9);
    Build::CommitResult R0, R1, R2, R3;
    std::string Err;
    CHECK(Build::Commit(S0, R + "/other", "One", Store.get(), &R0, &Err));
    RecipeSource S1;
    S1.Files["big.bin"] = Noise(200000, 1);
    S1.Files["small.bin"] = Noise(5000, 2);
    CHECK(Build::Commit(S1, R + "/pkg", "One", Store.get(), &R1, &Err, O));
    CHECK_EQ(Err, std::string());
    auto Count = [&](const char *End) { size_t N = 0; std::error_code Ec; for (const auto &X : fs::directory_iterator(R + "/flat", Ec)) { const std::string Nm = X.path().filename().string(); if (Nm.size() >= strlen(End) && Nm.compare(Nm.size() - strlen(End), strlen(End), End) == 0) ++N; } return N; };
    CHECK(Count(".lay") == 1);
    // the machine "started again": the layout is gone, and the bytes it named
    { std::error_code Ec; std::vector<fs::path> Go; for (const auto &X : fs::directory_iterator(R + "/flat", Ec)) { const std::string Nm = X.path().filename().string(); if (Nm.rfind("bytes-", 0) == 0 || Nm.find(".lay") != std::string::npos) Go.push_back(X.path()); } for (const auto &G : Go) fs::remove(G, Ec); }
    CHECK(Count(".lay") == 0 && Count(".made") == 0);
    // a child that fails once its base was made again: late.bin is known by its recipe, and the source lies about it
    RecipeSource S2;
    S2.Files = S1.Files;
    S2.Files["big.bin"][1000] ^= 1;
    S2.Files["late.bin"] = S0.Files["late.bin"];
    S2.Files["late.bin"][77] ^= 1;
    Build::CommitOptions O2 = O; O2.Parent = R1.Node;
    CHECK(!Build::Commit(S2, R + "/pkg", "Two", Store.get(), &R2, &Err, O2));
    CHECK(Err.find("makes other bytes") != std::string::npos);
    CHECK(Count(".made") == 0 && Count(".lay") == 0);       // (nothing of the base it made again is left)
    // the same child, right this time: its base is made again, kept, and the child is a delta of it
    S2.Files["late.bin"][77] ^= 1;
    Err.clear();
    CHECK(Build::Commit(S2, R + "/pkg", "Two", Store.get(), &R3, &Err, O2));
    CHECK_EQ(Err, std::string());
    CHECK(R3.AnchorMissing.empty() && R3.UnitBytes < 60000);   // (big.bin's one changed byte, and late.bin)
    CHECK(Count(".made") == 1);
    CHECK(EngineMakesEveryFile(R3.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// What a long chain leaves in the flat cache: each version's kept bytes stay while a later version's layout names any
// of them, and what later versions replaced is given back, so the cache holds what the anchors still wanted are made
// of and not every version whole. Teeth: a cache that keeps a file whole for one byte still named (Frostpunk's 35
// versions held 67 GB for two anchors), or one that gives back a stretch a wanted anchor names (the next version is
// then matched over holes: it is built all the same, as new bytes, and is no small delta any more).
TEST(the_flat_cache_gives_back_what_no_wanted_anchor_names)
{
    const std::string R = Root("cache-holes");
    auto Store = Build::Table::Open(R + "/store");
    const uint64_t M = 1u << 20;
    // four files of 8 MiB; each version after the first replaces one of them whole
    std::vector<std::string> F = { Noise(8 * M, 1), Noise(8 * M, 2), Noise(8 * M, 3), Noise(8 * M, 4) };
    auto OnDisk = [&] {
        uint64_t T = 0;
        std::error_code Ec;
        for (const auto &X : fs::directory_iterator(R + "/flat", Ec))
            if (X.path().filename().string().rfind("bytes-", 0) == 0) { struct stat St{}; if (::stat(X.path().c_str(), &St) == 0) T += static_cast<uint64_t>(St.st_blocks) * 512; }
        return T;
    };
    Build::CommitOptions O; O.FlatCache = R + "/flat"; O.FlatCacheGrace = 0; O.FlatCacheBytes = 0;   // (only wanted anchors stay)
    std::string Parent, Err;
    std::vector<uint64_t> Held;
    Build::CommitResult Last;
    for (int V = 0; V < 4; ++V)
    {
        if (V) F[V - 1] = Noise(8 * M, 10 + V);              // (one file is other bytes now)
        // (and another has one byte changed: stored again, as its parent's bytes found by the hashes the cache kept
        // of them, all but that byte. Found only if those hashes were kept too)
        if (V) F[(V + 1) % 4][12345 + V] ^= 1;
        MemSource S;
        for (int I = 0; I < 4; ++I) S.Files["f" + std::to_string(I) + ".bin"] = F[I];
        Build::CommitOptions Ov = O; Ov.Parent = Parent;
        Build::CommitResult Res;
        CHECK(Build::Commit(S, R + "/pkg", "v" + std::to_string(V), Store.get(), &Res, &Err, Ov));
        CHECK(Res.AnchorMissing.empty() && Res.AnchorNotWritten.empty());
        if (V) CHECK(Res.UnitBytes > 7 * M && Res.UnitBytes < 9 * M);   // (one file new; one its parent's but a byte; two as they were)
        Parent = Res.Node;
        Held.push_back(OnDisk());
        Last = Res;
    }
    if (getenv("VG_SHOW_TREE")) for (uint64_t H : Held) fprintf(stderr, "cache holds %llu MiB\n", static_cast<unsigned long long>(H / M));
    // (four files and their hashes, whatever the version: 32 MiB and a thirty-second, not 32 + 8 for every version after)
    for (uint64_t H : Held) CHECK(H >= 32 * M && H < 36 * M);
    CHECK(EngineMakesEveryFile(Last.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// ---- compressed files are decoded like any other container (28 December). The rule of 27 December that left a
// container of one picture, sound, film or font whole is withdrawn (USER: "dont special case for pictures, it was only
// an example"). What made World of Goo 2 come out 3.7 times its size decoded was a zstd encoder the plugin did not
// have, which ZSTD 2 is. A file that IS a picture or a sound is no container, and is left alone as it always was.

// Teeth: a compressed picture left whole again, by the builder or by the rules (decoders.json had the heads of such
// files as plain: "boyi", "BAMC"). A zstd frame of a DDS, a head and a zstd frame around a KTX texture (World of Goo 2's
// .image, 1,898 of them), a zlib stream of an Infinity Engine sprite and a picture codec's file (X-COM's run-length
// pictures) are decoded as the compressed text beside them is: a coded line and a content entry each. The frames are
// made again by the plugin's encoder from their parameters alone, so their records are small and nothing is counted as
// a plugin gap. Two heads around the same frame are both read, the frame decoded once.
TEST(a_compressed_picture_is_decoded_like_any_other_compressed_file)
{
    const std::string R = Root("pictures");
    fs::create_directories(R + "/src/game");
    std::string Txt, Pix, PixB;
    for (int I = 0; I < 3000; ++I) Txt += "a line of the manual, number " + std::to_string(I * 7919 % 100003) + ", said once\n";
    for (int I = 0; I < 3000; ++I) Pix += "texel row " + std::to_string(I * 104729 % 100003) + " of the texture\n";
    for (int I = 0; I < 3000; ++I) PixB += "pixel row " + std::to_string(I * 7919 % 100003) + " of the second picture\n";
    const std::string Ktx("\xABKTX 11\xBB\r\n\x1A\n", 12);
    const std::string HeadA("IMG1 a head of thirty-two bytes.", 32), HeadB("IMG1 another head, 32 bytes too.", 32), Goo("boyi, the game's own head of 32.", 32);
    Put(R + "/src/tex.zs", Zstd(std::string("DDS |\0\0\0", 8) + Pix));
    Put(R + "/src/text.zs", Zstd(Txt));
    MakeMixedZip(R + "/src/game/res.goo", { { "res/picture.image", Goo + Zstd(Ktx + Pix), true }, { "res/sheet.bin", HeadA + Zstd(Txt + Txt), true } });
    {   // ("BAMCV1  ", the decoded size, a zlib stream of the sprite)
        const std::string Bam = "BAM V1  " + PixB;
        std::string Z(compressBound(Bam.size()), '\0');
        uLongf Zn = Z.size();
        CHECK(compress2(reinterpret_cast<Bytef *>(Z.data()), &Zn, reinterpret_cast<const Bytef *>(Bam.data()), Bam.size(), 9) == Z_OK);
        std::string Head = "BAMCV1  ";
        W(Head, Bam.size(), 4, false);
        Put(R + "/src/sprite.bam", Head + Z.substr(0, Zn));
    }
    const std::string Frame = Zstd(Ktx + PixB);
    Put(R + "/src/twin_a.image", HeadA + Frame);
    Put(R + "/src/twin_b.image", HeadB + Frame);
    {   // (one code of 64,000 pixels, then the end code)
        std::string Spk("\xFE\xFF\x00\x7D", 4);
        {   // (as X-COM's packer writes it, which is all UFOSPK 2 makes: maximal runs. One run of pixels, so no pair of
            // two zero bytes in it: the packer would have made that a skip)
            std::string Pixels = Noise(64000, 96);
            for (char &C : Pixels) if (C == 0) C = 1;
            Spk += Pixels;
        }
        Spk += std::string("\xFD\xFF", 2);
        Put(R + "/src/pic.spk", Spk);
    }
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Pictures", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\nopened %llu decoded %llu members %llu proven %llu inexact %llu\n", Tree.c_str(), (unsigned long long)Res.Opened, (unsigned long long)Res.Decoded, (unsigned long long)Res.Members, (unsigned long long)Res.ProvenDecodes, (unsigned long long)Res.InexactDecodes);
    CHECK(Err.empty() && Res.Refused == 0);
    // (the compressed texture: a coded line, its content an entry, as the compressed text's)
    for (const char *Coded : { "tex.zs", "text.zs" })
    {
        CHECK(Tree.find(std::string("\n") + Coded + "\t=\tZSTD/") != std::string::npos);
        CHECK(Tree.find(std::string(Coded) + "#ZSTD:data\t") != std::string::npos);
    }
    {   // (its record: the encoder's parameters, a few bytes against a frame of thousands)
        const size_t A = Tree.find("\ntex.zs#ZSTD#rec\t");
        const uint64_t Rec = A == std::string::npos ? UINT64_MAX : std::stoull(Tree.substr(A + 16));
        CHECK(Rec < 256 && Rec * 50 < Read(R + "/src/tex.zs").size());
    }
    CHECK(Res.InexactDecodes == 0 && Res.InexactExamples.empty());
    // (the head and the stream around a texture are opened as they are around a text)
    CHECK(Tree.find("game/res.goo#ZIP:res/picture.image#ZSTWRAP:data.zst#ZSTD:data\t") != std::string::npos);
    CHECK(Tree.find("game/res.goo#ZIP:res/sheet.bin#ZSTWRAP:data.zst#ZSTD:data\t") != std::string::npos);
    // (the twins: each head read in place, the second's frame the first's, its content and record with it)
    CHECK(Tree.find("\ntwin_a.image#ZSTWRAP:data.zst\t") != std::string::npos && Tree.find("\t=\tZSTD/3\t7303\ttwin_a.image#ZSTWRAP:data.zst#ZSTD\t") != std::string::npos);
    CHECK(Tree.find("\t=\t./twin_a.image#ZSTWRAP:data.zst\t0..") != std::string::npos && Tree.find("\ntwin_b.image#ZSTWRAP:data.zst#ZSTD:data\t") != std::string::npos);
    // (read in place: the four heads. Decoded, each made again by its encoder and held to its CID: the archive, the
    // sprite, the picture codec's file and five frames, the twins' one once)
    CHECK(Res.Opened == 4 && Res.Decoded == 8 && Res.ProvenDecodes == 8 && Res.ReusedDecodes == 0);
    CHECK(Tree.find("\npic.spk\t=\tUFOSPK/") != std::string::npos && Tree.find("pic.spk#UFOSPK:image\t") != std::string::npos);
    CHECK(Tree.find("\nsprite.bam\t=\tZLIBWRAP/") != std::string::npos && Tree.find("sprite.bam#ZLIBWRAP:data\t") != std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

namespace {
// An EA "SHPI" image file (.fsh): the head, a table of 4-byte names and offsets, then each image (a 16-byte head whose
// next-block offset is 0, and its pixels)
std::string MakeFsh(const std::vector<std::pair<std::string, std::string>> &Images)
{
    std::string Tab, Body;
    const size_t First = 16 + Images.size() * 8;
    for (const auto &[Name, Pixels] : Images)
    {
        std::string N4 = (Name + "    ").substr(0, 4);
        Tab += N4;
        W(Tab, First + Body.size(), 4, false);
        Body += std::string("\x7D\0\0\0", 4) + std::string(12, '\0') + Pixels;
    }
    std::string B = "SHPI";
    W(B, First + Body.size(), 4, false); W(B, Images.size(), 4, false); B += "G354";
    return B + Tab + Body;
}
}

namespace { std::string MakeIsoOfOneFile(const std::string &Name, const std::string &Data); }

// Teeth: a disc image stored whole beside its decoded files (Grand Theft Auto: Vice City, 28 December: both images
// whole in the unit and their cabinets and music decoded in it too, 0.9 GB over the staged package). An image with a
// file that is decoded is made of its files and the bytes between them, and holds no bytes of its own but those.
TEST(a_disc_image_whose_file_is_decoded_is_made_of_its_files)
{
    const std::string R = Root("discjoin");
    fs::create_directories(R + "/src");
    std::string Text;
    for (int I = 0; I < 6000; ++I) Text += "line " + std::to_string((I * 104729) % 100003) + " of the manual on the disc\n";
    const std::string Packed = Zstd(Text);
    Put(R + "/src/disc.iso", MakeIsoOfOneFile("MANUAL.ZS", Packed));
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "DiscJoin", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\nerr %s rejoined %llu decoded %llu opened %llu\n", Tree.c_str(), Err.c_str(), (unsigned long long)Res.Rejoined, (unsigned long long)Res.Decoded, (unsigned long long)Res.Opened);
    CHECK(Err.empty() && Res.Refused == 0);
    CHECK(Res.Rejoined == 1);
    CHECK(Tree.find("\ndisc.iso\t=\tnew\t") == std::string::npos);
    CHECK(Tree.find("disc.iso#ISO9660#gap\t") != std::string::npos);
    CHECK(Tree.find("disc.iso#ISO9660:MANUAL.ZS#ZSTD:data\t") != std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    // the same image inside a wrapper whose content is the image (a bin/cue's sectors; here a zstd stream): the image
    // is the wrapper's one member, and is made of its files all the same, not kept whole beside them
    fs::remove_all(R + "/src"); fs::create_directories(R + "/src2");
    Put(R + "/src2/disc.iso.zs", Zstd(MakeIsoOfOneFile("MANUAL.ZS", Packed)));
    Build::CommitResult Res2;
    Build::CommitOptions O2; O2.CacheDir = R + "/cache3";
    CHECK(Build::CommitFolder(R + "/src2", R + "/pkg2", "DiscJoin2", Store.get(), &Res2, &Err, O2));
    const auto Ms2 = Members(Read(Res2.Unit));
    const std::string Tree2 = Ms2.empty() ? std::string() : Ms2[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\nerr %s rejoined %llu decoded %llu\n", Tree2.c_str(), Err.c_str(), (unsigned long long)Res2.Rejoined, (unsigned long long)Res2.Decoded);
    CHECK(Err.empty() && Res2.Refused == 0 && Res2.Rejoined == 1);
    CHECK(Tree2.find("disc.iso.zs#ZSTD:data#ISO9660#gap\t") != std::string::npos);
    CHECK(Tree2.find("disc.iso.zs#ZSTD:data#ISO9660:MANUAL.ZS#ZSTD:data\t") != std::string::npos);
    {   // (the image's own line is its files and the bytes between, no new bytes of its own)
        const size_t A = Tree2.find("\ndisc.iso.zs#ZSTD:data\t"), B = A == std::string::npos ? A : Tree2.find('\n', A + 1);
        CHECK(A != std::string::npos && Tree2.substr(A, B - A).find("\tnew\t") == std::string::npos && Tree2.substr(A, B - A).find("#ISO9660#gap") != std::string::npos);
    }
    CHECK(EngineMakesEveryFile(Res2.Node, R + "/pkg2", R + "/cache4"));
    fs::remove_all(R);
}

// Teeth: an archive cut short as shipped counted as a refusal or as a container nothing reads, so that its package is
// held for it (TimeSplitters: Future Perfect's file-type test samples, each the first 128 KiB of a real file, 28
// December). The plugin says "cut short: the format says N bytes, the file has M", and the rules leave such a file
// whole, counted as nothing. A whole archive beside it is decoded as ever.
TEST(an_archive_cut_short_as_shipped_stays_whole_and_is_no_refusal)
{
    const std::string R = Root("cutshort");
    fs::create_directories(R + "/src");
    std::string Text;
    for (int I = 0; I < 5000; ++I) Text += "line " + std::to_string((I * 104729) % 100003) + " of a sample\n";
    MakeMixedZip(R + "/whole.zip", { { "a.txt", Text, false }, { "b.bin", Noise(20000, 77), true } });
    const std::string Zip = Read(R + "/whole.zip");
    Put(R + "/src/whole.zip", Zip);
    Put(R + "/src/test.key", Zip.substr(0, Zip.size() / 2));               // (its first entries, no directory)
    {   // (a cabinet's head that says 827,518 bytes, and 20,000 of them)
        std::string Cab = "MSCF";
        W(Cab, 0, 4, false); W(Cab, 827518, 4, false); W(Cab, 0, 4, false); W(Cab, 44, 4, false); W(Cab, 0, 4, false);
        Cab += '\x03'; Cab += '\x01'; W(Cab, 1, 2, false); W(Cab, 1, 2, false); W(Cab, 0, 2, false); W(Cab, 0x1234, 2, false); W(Cab, 0, 2, false);
        Cab += Noise(20000 - Cab.size(), 78);
        Put(R + "/src/fuji.themepack", Cab);
    }
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "CutShort", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) { fprintf(stderr, "%s\nerr %s refused %llu undecoded %llu decoded %llu\n", Tree.c_str(), Err.c_str(), (unsigned long long)Res.Refused, (unsigned long long)Res.Undecoded, (unsigned long long)Res.Decoded); for (const auto &E : Res.RefusedExamples) fprintf(stderr, "refused: %s\n", E.c_str()); for (const auto &E : Res.UndecodedExamples) fprintf(stderr, "undecoded: %s\n", E.c_str()); }
    CHECK(Err.empty());
    CHECK(Res.Refused == 0 && Res.Undecoded == 0 && Res.InexactDecodes == 0);
    CHECK(Tree.find("\ntest.key\t=\tnew\t") != std::string::npos && Tree.find("test.key#") == std::string::npos);
    CHECK(Tree.find("\nfuji.themepack\t=\tnew\t") != std::string::npos && Tree.find("fuji.themepack#") == std::string::npos);
    CHECK(Tree.find("whole.zip#ZIP:a.txt\t") != std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: a decode whose record holds the original's choices passing for a clean one (USER 12-28: "remove the fallback
// ... consider such a case a plugin gap"). A Yaz0 stream no encoder makes (its copies chosen by dice) is closed from
// what the plugin keeps of its choices, a record a sixth of the stream's size: counted and named. A zstd frame our encoder
// makes again is exact and is not counted, nor is a pack of many small files, whose large record is only layout.
TEST(a_decode_whose_record_is_large_against_its_container_is_counted_as_a_plugin_gap)
{
    const std::string R = Root("inexact");
    fs::create_directories(R + "/src");
    std::string Text;
    for (int I = 0; I < 20000; ++I) Text += "line " + std::to_string((I * 104729) % 100003) + " of a table, with words that come back: actor model texture shader\n";
    Put(R + "/src/exact.zs", Zstd(Text));
    {   // (the head, then groups of a flag byte and eight chunks. After a start of literals each chunk is, as the dice
        // fall, the text's next byte or a copy of any length from any distance back: the decoded file is whatever
        // those copies give, and no matcher looking for the best copy chooses them)
        const size_t Groups = 4000;
        const std::string Dice = Noise(Groups * 8 * 3, 97);
        std::string Body;
        uint64_t Made = 0;
        size_t Lit = 0;
        for (size_t G = 0; G < Groups; ++G)
        {
            unsigned char Flags = 0;
            std::string Chunks;
            for (int Bit = 0; Bit < 8; ++Bit)
            {
                const size_t At = (G * 8 + Bit) * 3;
                const unsigned D0 = static_cast<unsigned char>(Dice[At]), D1 = static_cast<unsigned char>(Dice[At + 1]), D2 = static_cast<unsigned char>(Dice[At + 2]);
                if (Made < 64 || D0 % 2) { Flags |= static_cast<unsigned char>(0x80 >> Bit); Chunks += Text[Lit++]; ++Made; continue; }
                const uint64_t Dist = 1 + (D1 | (D2 & 0x0F) << 8) % std::min<uint64_t>(Made, 4096), Len = 3 + (D2 >> 4) % 15;
                Chunks += static_cast<char>((Len - 2) << 4 | (Dist - 1) >> 8);
                Chunks += static_cast<char>((Dist - 1) & 0xFF);
                Made += Len;
            }
            Body += static_cast<char>(Flags);
            Body += Chunks;
        }
        std::string Yaz = "Yaz0";
        W(Yaz, Made, 4, true);
        Yaz += std::string(8, '\0');
        Put(R + "/src/dice.szs", Yaz + Body);
    }
    {   // (a pack of many small files: its record, their names and places, is large against it, and is only layout)
        std::vector<std::pair<std::string, std::string>> Small;
        for (int I = 0; I < 700; ++I) Small.push_back({ "strings/line_" + std::to_string(I * 7919 % 100003) + "_of_the_table.txt", "text " + std::to_string(I) });
        Put(R + "/src/many.sarc", MakeSarc(Small));
    }
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Inexact", Store.get(), &Res, &Err, O));
    {   // (the pack's record is indeed over both bounds)
        const auto Ms0 = Members(Read(Res.Unit));
        const std::string Tree0 = Ms0.empty() ? std::string() : Ms0[0].Data;
        if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree0.c_str());
        const size_t A = Tree0.find("\nmany.sarc#SARC#rec\t");
        const uint64_t Rec = A == std::string::npos ? 0 : std::stoull(Tree0.substr(A + 19));
        if (getenv("VG_SHOW_TREE")) fprintf(stderr, "sarc record %llu of %zu\n", (unsigned long long)Rec, Read(R + "/src/many.sarc").size());
        CHECK(Rec > 4096 && Rec * 50 > Read(R + "/src/many.sarc").size());
    }
    if (getenv("VG_SHOW_TREE")) { fprintf(stderr, "err %s decoded %llu refused %llu inexact %llu bytes %llu\n", Err.c_str(), (unsigned long long)Res.Decoded, (unsigned long long)Res.Refused, (unsigned long long)Res.InexactDecodes, (unsigned long long)Res.InexactRecordBytes); for (const auto &E : Res.InexactExamples) fprintf(stderr, "inexact: %s\n", E.c_str()); for (const auto &E : Res.RefusedExamples) fprintf(stderr, "refused: %s\n", E.c_str()); }
    CHECK(Err.empty() && Res.Refused == 0 && Res.Decoded == 3);
    CHECK(Res.InexactDecodes == 1 && Res.InexactRecordBytes > 4096);
    CHECK(Res.InexactExamples.size() == 1 && Res.InexactExamples[0].find("dice.szs (YAZ0: ") == 0 && Res.InexactExamples[0].find(" kept bytes in its record)") != std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: the rules' "versions" key ignored (decoders.json: ZSTD and ZSTDDICT name version 3 alone; USER 12-28: no
// fallback). A frame no exact encoder makes is refused, not closed by an older version's model: version 1 would read a
// frame of a level none of our encoders has to its sequences and keep them, a record as large as the frame. The file
// stays whole, the refusal names it, and the frame our encoder makes beside it is decoded.
TEST(a_frame_no_exact_encoder_makes_is_refused_not_closed_by_an_older_versions_model)
{
    const std::string R = Root("versions");
    fs::create_directories(R + "/src");
    std::string Text;
    for (int I = 0; I < 20000; ++I) Text += "line " + std::to_string((I * 104729) % 100003) + " of a table, with words that come back: actor model texture shader\n";
    Put(R + "/src/exact.zs", Zstd(Text));
    {
        std::string Out(ZSTD_compressBound(Text.size()), '\0');
        const size_t N = ZSTD_compress(Out.data(), Out.size(), Text.data(), Text.size(), -5);   // (a negative level: no version makes it)
        CHECK(!ZSTD_isError(N));
        Out.resize(ZSTD_isError(N) ? 0 : N);
        Put(R + "/src/other.zs", Out);
    }
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Versions", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) { fprintf(stderr, "%s\nerr %s decoded %llu refused %llu inexact %llu\n", Tree.c_str(), Err.c_str(), (unsigned long long)Res.Decoded, (unsigned long long)Res.Refused, (unsigned long long)Res.InexactDecodes); for (const auto &E : Res.RefusedExamples) fprintf(stderr, "refused: %s\n", E.c_str()); }
    CHECK(Err.empty() && Res.Decoded == 1 && Res.Refused == 1);
    CHECK(Res.RefusedExamples.size() == 1 && Res.RefusedExamples[0].find("other.zs: ") == 0);
    CHECK(Tree.find("\nother.zs\t=\tnew\t") != std::string::npos && Tree.find("other.zs#") == std::string::npos);
    CHECK(Tree.find("\nexact.zs\t=\tZSTD/3\t") != std::string::npos && Tree.find("exact.zs#ZSTD:data\t") != std::string::npos);
    CHECK(Res.InexactDecodes == 0);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: a texture set left whole because its name says picture (.fsh was plain by name until 28 December; USER:
// "open", and "an archive with just one file is still an archive"): a set of one texture is opened as a set of three is.
TEST(a_texture_set_is_opened_whether_it_holds_one_texture_or_several)
{
    const std::string R = Root("fsh");
    fs::create_directories(R + "/src");
    Put(R + "/src/stadium.fsh", MakeFsh({ { "tp00", Noise(6000, 201) }, { "skcd", Noise(5000, 202) }, { "seat", Noise(7000, 203) } }));
    Put(R + "/src/logo.fsh", MakeFsh({ { "tp00", Noise(9000, 204) } }));
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "Fsh", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
    CHECK(Err.empty() && Res.Refused == 0);
    CHECK(Tree.find("logo.fsh#EASHPI:tp00\t") != std::string::npos);
    for (const char *Tex : { "tp00", "skcd", "seat" }) CHECK(Tree.find(std::string("stadium.fsh#EASHPI:") + Tex + "\t") != std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

namespace {
// A one-file ISO 9660 image: 16 empty sectors, the primary volume descriptor, the terminator, a path table, the root
// folder, the file.
std::string MakeIsoOfOneFile(const std::string &Name, const std::string &Data)
{
    const uint32_t Sec = 2048, FileLba = 21, Sectors = FileLba + static_cast<uint32_t>((Data.size() + Sec - 1) / Sec);
    std::string Img(static_cast<size_t>(Sectors) * Sec, '\0');
    auto Both32 = [](std::string &B, size_t At, uint32_t V) { for (int I = 0; I < 4; ++I) { B[At + I] = static_cast<char>(V >> (8 * I)); B[At + 7 - I] = static_cast<char>(V >> (8 * I)); } };
    auto Both16 = [](std::string &B, size_t At, uint16_t V) { B[At] = static_cast<char>(V); B[At + 1] = static_cast<char>(V >> 8); B[At + 2] = static_cast<char>(V >> 8); B[At + 3] = static_cast<char>(V); };
    auto Record = [&](const std::string &Id, uint32_t Lba, uint32_t Len, bool Dir) {
        std::string R(33 + Id.size() + ((Id.size() % 2) ? 0 : 1), '\0');
        R[0] = static_cast<char>(R.size());
        Both32(R, 2, Lba); Both32(R, 10, Len);
        R[18] = 99; R[19] = 7; R[20] = 31;                   // (1999-07-31)
        R[25] = Dir ? 2 : 0;
        Both16(R, 28, 1);
        R[32] = static_cast<char>(Id.size());
        R.replace(33, Id.size(), Id);
        return R;
    };
    std::string Pvd(Sec, '\0');
    Pvd[0] = 1; Pvd.replace(1, 5, "CD001"); Pvd[6] = 1;
    Pvd.replace(8, 32, std::string(32, ' ')); Pvd.replace(40, 32, std::string("ONEFILE") + std::string(25, ' '));
    Both32(Pvd, 80, Sectors); Both16(Pvd, 120, 1); Both16(Pvd, 124, 1); Both16(Pvd, 128, static_cast<uint16_t>(Sec));
    Both32(Pvd, 132, 10);
    Pvd[140] = 18; Pvd[151] = 19;                            // (the path tables: little-endian at 18, big-endian at 19)
    Pvd.replace(156, 34, Record(std::string(1, '\0'), 20, Sec, true));
    Pvd[881] = 1;
    Img.replace(16 * Sec, Sec, Pvd);
    std::string Term(Sec, '\0');
    Term[0] = static_cast<char>(255); Term.replace(1, 5, "CD001"); Term[6] = 1;
    Img.replace(17 * Sec, Sec, Term);
    const char Lpt[10] = { 1, 0, 20, 0, 0, 0, 1, 0, 0, 0 }, Mpt[10] = { 1, 0, 0, 0, 0, 20, 0, 1, 0, 0 };
    Img.replace(18 * Sec, 10, std::string(Lpt, 10)); Img.replace(19 * Sec, 10, std::string(Mpt, 10));
    const std::string Root = Record(std::string(1, '\0'), 20, Sec, true) + Record(std::string(1, '\1'), 20, Sec, true)
                             + Record(Name + ";1", FileLba, static_cast<uint32_t>(Data.size()), false);
    Img.replace(20 * Sec, Root.size(), Root);
    Img.replace(static_cast<size_t>(FileLba) * Sec, Data.size(), Data);
    return Img;
}
}

// Teeth: an archive or a disc judged by what it holds. An archive is opened with one file as with many (USER 12-28:
// "an archive with just one file is still an archive"), a picture or not, and so is one inside a stream or named like a
// tracker module. A disc image is absorbed whatever is on it: a disc of one film is read in place, the film a member
// and no container; a disc of one compressed picture is read in place and the picture decoded inside it, as it is
// inside an archive. Each decode kept is made again by its plugin's encoder and held to its CID by the builder itself.
TEST(an_archive_of_one_picture_is_opened_and_a_disc_of_one_film_is_absorbed)
{
    const std::string R = Root("onefile");
    fs::create_directories(R + "/src");
    std::string PixA, PixC;
    for (int I = 0; I < 3000; ++I) PixA += "pixel row " + std::to_string(I * 104729 % 100003) + " of the first picture\n";
    for (int I = 0; I < 3000; ++I) PixC += "pixel row " + std::to_string((I * 104729 + 17) % 100003) + " of the third picture\n";
    const std::string Ktx("\xABKTX 11\xBB\r\n\x1A\n", 12), Head("IMG1 a head of thirty-two bytes.", 32);
    Put(R + "/src/one.sarc", MakeSarc({ { "only.png", std::string("\x89PNG\r\n\x1A\n", 8) + Noise(6000, 93) } }));
    Put(R + "/src/two.sarc", MakeSarc({ { "a.png", Noise(6000, 94) }, { "b.png", Noise(5000, 95) } }));
    // (a compressed pack of one sound. A FromSoftware texture is the like: a DCX stream around a pack of one DDS)
    Put(R + "/src/voice.zs", Zstd(MakeBif({ std::string("OggS") + Noise(7000, 97) })));
    MakeMixedZip(R + "/src/onepack.zip", { { "tex.image", Head + Zstd(Ktx + PixA), true } });
    MakeMixedZip(R + "/src/holder.zip", { { "pack.it", MakeSarc({ { "a.bin", Noise(5000, 101) }, { "b.bin", Noise(6000, 102) } }), true } });
    Put(R + "/src/film.iso", MakeIsoOfOneFile("INTRO.OGG", std::string("OggS") + Noise(9000, 98)));
    Put(R + "/src/disc.iso", MakeIsoOfOneFile("PIC.TEX", Head + Zstd(Ktx + PixC)));
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "OneFile", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\nopened %llu decoded %llu members %llu proven %llu reused %llu\n", Tree.c_str(), (unsigned long long)Res.Opened, (unsigned long long)Res.Decoded, (unsigned long long)Res.Members, (unsigned long long)Res.ProvenDecodes, (unsigned long long)Res.ReusedDecodes);
    CHECK(Err.empty() && Res.Refused == 0);
    CHECK(Tree.find("one.sarc#SARC:only.png\t") != std::string::npos && Tree.find("only.png#") == std::string::npos);
    CHECK(Tree.find("two.sarc#SARC:a.png\t") != std::string::npos && Tree.find("two.sarc#SARC:b.png\t") != std::string::npos);
    CHECK(Tree.find("voice.zs#ZSTD:data#BIFF:") != std::string::npos);
    CHECK(Tree.find("onepack.zip#ZIP:tex.image#ZSTWRAP:data.zst#ZSTD:data\t") != std::string::npos);
    CHECK(Tree.find("holder.zip#ZIP:pack.it#SARC:a.bin\t") != std::string::npos);
    CHECK(Tree.find("film.iso#ISO9660:INTRO.OGG\t") != std::string::npos && Tree.find("INTRO.OGG#") == std::string::npos);
    CHECK(Tree.find("disc.iso#ISO9660:PIC.TEX#ZSTWRAP:data.zst#ZSTD:data\t") != std::string::npos);
    // (read in place: the two discs, the two heads and the pack of one sound. Decoded: the three archives of files, the
    // archive inside one of them, the two zip archives and three frames, the sound pack's among them)
    CHECK(Res.Opened == 5 && Res.Decoded == 8 && Res.Members == 10);
    CHECK(Res.ProvenDecodes == 8 && Res.ReusedDecodes == 0);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: the same over versions. A compressed picture that changes by a few rows is, in the next version, a few rows
// over its parent's decoded content: the new frame is made by the plugin from that content and is not stored. Left
// whole, the new frame would be stored again in full, nothing of it being like the old frame's bytes. An unchanged
// picture is not stored again, and every file of both versions is made.
TEST(a_compressed_picture_that_changes_is_a_delta_over_its_parents_decoded_content)
{
    const std::string R = Root("picversions");
    fs::create_directories(R);
    const std::string Ktx("\xABKTX 11\xBB\r\n\x1A\n", 12), Head("IMG1 a head of thirty-two bytes.", 32);
    auto Pix = [](int Seed, int Changed) {
        std::string S;
        for (int I = 0; I < 3000; ++I) S += "pixel row " + std::to_string((I * 104729 + Seed + (I % 500 == 7 ? Changed : 0)) % 100003) + " of a picture\n";
        return S;
    };
    const std::string Same = Head + Zstd(Ktx + Pix(1, 0)), One = Head + Zstd(Ktx + Pix(2, 0)), Two = Head + Zstd(Ktx + Pix(2, 31));
    {   // (the two frames share next to nothing as bytes: the change is early, and the stream's codes differ from there on)
        size_t Alike = 0;
        for (size_t I = 0; I < std::min(One.size(), Two.size()); ++I) Alike += One[I] == Two[I];
        CHECK(Alike < One.size() / 4);
    }
    auto Store = Build::Table::Open(R + "/store");
    std::string Prev;
    for (int V = 0; V < 2; ++V)
    {
        fs::remove_all(R + "/v");
        fs::create_directories(R + "/v/game");
        MakeMixedZip(R + "/v/game/res.goo", { { "res/same.image", Same, true }, { "res/changes.image", V ? Two : One, true }, { "res/notes.bin", Noise(9000, 71), true } });   // (each over 4 KiB: the least a copy from the base is)
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(R + "/v", R + "/pkg", "Build " + std::to_string(V), Store.get(), &Res, &Err, O));
        CHECK(Err.empty() && Res.Refused == 0);
        const auto Ms = Members(Read(Res.Unit));
        const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
        if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
        CHECK(Tree.find("res/changes.image#ZSTWRAP:data.zst#ZSTD:data\t") != std::string::npos);
        uint64_t Stored = 0;
        for (size_t I = 1; I < Ms.size(); ++I) Stored += Ms[I].Data.size();
        if (getenv("VG_SHOW_TREE")) fprintf(stderr, "version %d stored %llu, the changed picture %zu\n", V, (unsigned long long)Stored, Two.size());
        // (the changed picture's content: a few new bytes between stretches of the parent's content, not a frame stored again)
        if (V) CHECK(Tree.find("\t/game/res.goo#ZIP:res/changes.image#ZSTWRAP:data.zst#ZSTD:data\t") != std::string::npos);
        if (V) CHECK(Stored < Two.size() / 4);
        CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2-" + std::to_string(V)));
        Prev = Res.Node;
    }
    fs::remove_all(R);
}

// Teeth: the builder's own proof of a decode, apart from the decode (ProveDecoded). A container decoded without a proof
// is made again by its plugin's encoder and its bytes held to the CID asked for: the right one passes, any other is
// refused with what the rebuild made. (The proof used to be the tail of the decode; it now runs once its members are found.)
TEST(a_decode_is_proven_against_the_containers_cid_and_refused_against_another)
{
    const std::string R = Root("prove");
    fs::create_directories(R);
    std::string Txt;
    for (int I = 0; I < 3000; ++I) Txt += "a line of the manual, number " + std::to_string(I * 7919 % 100003) + ", said once\n";
    const std::string Z = Zstd(Txt);
    auto U8 = [](const std::string &S) { return reinterpret_cast<const unsigned char *>(S.data()); };
    const auto D = Build::Detect(U8(Z), Z.size(), "manual.zs");
    CHECK(D.K == Build::Detection::Container && !D.Ok.empty());
    if (D.K == Build::Detection::Container && !D.Ok.empty())
    {
        Build::Arena Scratch(R);
        {
            Build::Decoded Dd;
            std::string Err;
            CHECK(Build::DecodeProven(D.Ok.front(), U8(Z), Z.size(), std::string(), Scratch, &Dd, &Err));
            const std::string Cid = Build::HashBytes(U8(Z), Z.size(), 1).Cid, Other = Build::HashBytes(U8(Txt), Txt.size(), 1).Cid;
            CHECK(Build::ProveDecoded(D.Ok.front(), Dd, Z.size(), Cid, &Err));
            Err.clear();
            CHECK(!Build::ProveDecoded(D.Ok.front(), Dd, Z.size(), Other, &Err));
            CHECK(Err.find("the rebuild made other bytes") != std::string::npos);
            CHECK(!Build::ProveDecoded(D.Ok.front(), Dd, Z.size() + 1, Cid, &Err));
        }
    }
    fs::remove_all(R);
}

// ---- volume sets (27 December): an archive split over several files is joined and decoded as one.

// Teeth: Baldur's Gate II's installer in two slices, refused because the builder handed the plugin one file ("INNO:
// data entry 144 names slices 0..1 of 1"). Here a zip cut into three volumes: joined in order into one entry that the
// zip plugin reads, each volume a range of it, the archive's files members. And a set whose join no plugin reads (its
// second volume is not the archive's): each volume stays the file it is.
TEST(an_archive_in_volumes_is_joined_and_decoded_as_one)
{
    const std::string R = Root("joinset");
    fs::create_directories(R + "/src/dl");
    std::map<std::string, std::string> Files;
    for (int F = 0; F < 3; ++F)
    {
        std::string T;
        for (int I = 0; I < 4000; ++I) T += "chapter " + std::to_string(F) + ", line " + std::to_string((I * 104729 + F) % 100003) + " of the manual\n";
        Files["doc/part" + std::to_string(F) + ".txt"] = T;
    }
    // (the archive's second file is itself a zip, stored, and the set is cut exactly around it: the second volume, alone,
    // is a whole zip. It is the set's all the same, and is not looked into on its own)
    MakeZip(R + "/inner.zip", { { "inside.txt", Files["doc/part1.txt"] } });
    const std::string Inner = Read(R + "/inner.zip");
    MakeMixedZip(R + "/whole.zip", { { "doc/part0.txt", Files["doc/part0.txt"], false }, { "doc/inner.zip", Inner, true }, { "doc/part2.txt", Files["doc/part2.txt"], false } });
    const std::string Zip = Read(R + "/whole.zip");
    const size_t A = Zip.find(Inner), B = A + Inner.size();
    CHECK(A != std::string::npos && Inner.size() > 4096);
    Put(R + "/src/dl/game.zip.001", Zip.substr(0, A));
    Put(R + "/src/dl/game.zip.002", Zip.substr(A, B - A));
    Put(R + "/src/dl/game.zip.003", Zip.substr(B));
    // (a set that joins into something the plugin then refuses)
    {
        std::map<std::string, std::string> Other;
        std::string T;
        for (int I = 0; I < 4000; ++I) T += "another archive, line " + std::to_string((I * 7919 + 5) % 100003) + "\n";
        Other["notes.txt"] = T;
        MakeZip(R + "/other.zip", Other);
        std::string Oz = Read(R + "/other.zip");
        // (a zip by its end record, whose directory places its one file far outside the archive: joined, taken for a
        // zip, and then refused when it is listed)
        const size_t Cd = Oz.rfind(std::string("PK\x01\x02", 4));
        CHECK(Cd != std::string::npos);
        if (Cd != std::string::npos) { Oz[Cd + 42] = '\xF0'; Oz[Cd + 43] = '\xFF'; Oz[Cd + 44] = '\xFF'; Oz[Cd + 45] = '\x7F'; }
        Put(R + "/src/dl/broken.zip.001", Oz.substr(0, Oz.size() / 2));
        Put(R + "/src/dl/broken.zip.002", Oz.substr(Oz.size() / 2));
    }
    {   // (a set whose join is an archive too small to be looked into: joined, never decoded, and taken apart again)
        MakeMixedZip(R + "/tiny.zip", { { "t.txt", std::string("a small file, stored"), true } });
        const std::string Tz = Read(R + "/tiny.zip");
        Put(R + "/src/dl/tiny.zip.001", Tz.substr(0, Tz.size() / 2));
        Put(R + "/src/dl/tiny.zip.002", Tz.substr(Tz.size() / 2));
    }
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "JoinSet", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\njoined %llu refused %llu decoded %llu members %llu\n", Tree.c_str(), (unsigned long long)Res.JoinedSets, (unsigned long long)Res.Refused, (unsigned long long)Res.Decoded, (unsigned long long)Res.Members);
    CHECK(Err.empty());
    CHECK(Res.JoinedSets == 1);
    // (each volume a range of the joined entry, in order)
    const std::string Jn = "./dl/game.zip.001#JOIN\t";
    CHECK(Tree.find("\ndl/game.zip.001\t=\t" + Jn + "0.." + std::to_string(A) + "\n") != std::string::npos);
    CHECK(Tree.find("\ndl/game.zip.002\t=\t" + Jn + std::to_string(A) + ".." + std::to_string(B) + "\n") != std::string::npos);
    CHECK(Tree.find("\ndl/game.zip.003\t=\t" + Jn + std::to_string(B) + ".." + std::to_string(Zip.size()) + "\n") != std::string::npos);
    // (the joined entry is the whole archive, read by the zip plugin: its files are members)
    CHECK(Tree.find("\ndl/game.zip.001#JOIN\t" + std::to_string(Zip.size()) + "\t" + Build::HashBytes(reinterpret_cast<const unsigned char *>(Zip.data()), Zip.size(), 1).Cid + "\t=\tZIP/") != std::string::npos);
    CHECK(Tree.find("dl/game.zip.001#JOIN#ZIP:doc/part2.txt\t") != std::string::npos);
    CHECK(Tree.find("dl/game.zip.001#JOIN#ZIP:doc/inner.zip#ZIP:inside.txt\t") != std::string::npos);
    CHECK(Tree.find("\ndl/tiny.zip.001\t=\tnew\t") != std::string::npos && Tree.find("tiny.zip.001#") == std::string::npos && Tree.find("\ndl/tiny.zip.002\t=\tnew\t") != std::string::npos);
    // (no volume was looked into on its own)
    CHECK(Tree.find("game.zip.002#") == std::string::npos && Tree.find("game.zip.003#") == std::string::npos && Tree.find("game.zip.001#ZIP") == std::string::npos);
    // (the set that does not join into an archive: files as they are, nothing of a join left)
    CHECK(Tree.find("\ndl/broken.zip.001\t=\tnew\t") != std::string::npos && Tree.find("broken.zip.001#") == std::string::npos);
    CHECK(Tree.find("\ndl/broken.zip.002\t=\tnew\t") != std::string::npos);
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "counts: refused %llu decoded %llu members %llu\n", (unsigned long long)Res.Refused, (unsigned long long)Res.Decoded, (unsigned long long)Res.Members);
    CHECK(Res.Refused == 0 && Res.Decoded == 2 && Res.Members == 4);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: a set inside a container READ IN PLACE not joined at all (its volumes are ranges of the container, and the
// join took only files of their own: Grand Theft Auto: San Andreas' DATA2.CAB and DATA3.CAB inside its disc image,
// 28 December); the container kept whole beside the decoded set (the set stored twice); a set taken apart leaving its
// volumes files with no place in their container.
TEST(a_volume_set_inside_a_container_read_in_place_is_joined_and_the_container_made_of_its_members)
{
    const std::string R = Root("joininplace");
    fs::create_directories(R + "/src");
    std::string T0, T1;
    for (int I = 0; I < 4000; ++I) T0 += "chapter one, line " + std::to_string((I * 104729) % 100003) + " of the manual\n";
    for (int I = 0; I < 4000; ++I) T1 += "chapter two, line " + std::to_string((I * 7919 + 3) % 100003) + " of the manual\n";
    MakeMixedZip(R + "/whole.zip", { { "doc/part0.txt", T0, false }, { "doc/part1.txt", T1, false } });
    const std::string Zip = Read(R + "/whole.zip");
    MakeMixedZip(R + "/tiny.zip", { { "t.txt", std::string("a small file, stored"), true } });
    const std::string Tz = Read(R + "/tiny.zip");
    const size_t Cut = Zip.size() / 2;
    // (a stored zip is read in place: its members are ranges of it)
    MakeMixedZip(R + "/src/disc.zip", { { "DATA.zip.001", Zip.substr(0, Cut), true }, { "DATA.zip.002", Zip.substr(Cut), true },
                                        { "tiny.zip.001", Tz.substr(0, Tz.size() / 2), true }, { "tiny.zip.002", Tz.substr(Tz.size() / 2), true },
                                        { "readme.bin", Noise(9000, 61), true } });
    const std::string Disc = Read(R + "/src/disc.zip");
    // (a container whose only set is joined and taken apart again: it stays whole, its volumes the ranges of it they were)
    MakeMixedZip(R + "/tiny2.zip", { { "u.txt", std::string("another small file"), true } });
    const std::string Tz2 = Read(R + "/tiny2.zip");
    MakeMixedZip(R + "/src/other.zip", { { "tiny.zip.001", Tz2.substr(0, Tz2.size() / 2), true }, { "tiny.zip.002", Tz2.substr(Tz2.size() / 2), true }, { "pad.bin", Noise(7000, 62), true } });
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "JoinInPlace", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\nerr %s joined %llu refused %llu rejoined %llu unit %zu\n", Tree.c_str(), Err.c_str(), (unsigned long long)Res.JoinedSets, (unsigned long long)Res.Refused, (unsigned long long)Res.Rejoined, Read(Res.Unit).size());
    CHECK(Err.empty() && Res.Refused == 0);
    CHECK(Res.JoinedSets == 1 && Res.Rejoined == 1);
    // (the set decoded as one; each volume a range of it; the container made of its members and the bytes between)
    CHECK(Tree.find("disc.zip#ZIP:DATA.zip.001#JOIN#ZIP:doc/part1.txt\t") != std::string::npos);
    CHECK(Tree.find("=\t./disc.zip#ZIP:DATA.zip.001#JOIN\t0.." + std::to_string(Cut) + "\n") != std::string::npos);
    CHECK(Tree.find("=\t./disc.zip#ZIP:DATA.zip.001#JOIN\t" + std::to_string(Cut) + ".." + std::to_string(Zip.size()) + "\n") != std::string::npos);
    CHECK(Tree.find("\ndisc.zip\t=\tnew\t") == std::string::npos);        // (not kept whole beside the decoded set)
    CHECK(Tree.find("DATA.zip.002#") == std::string::npos && Tree.find("tiny.zip.001#") == std::string::npos);
    CHECK(Tree.find("\nother.zip\t=\tnew\t") != std::string::npos);
    CHECK(Tree.find("other.zip#ZIP:tiny.zip.001\t") != std::string::npos && Tree.find("=\t./other.zip\t") != std::string::npos);
    {   // (each of its volumes one line, a range of the container)
        const size_t L0 = Tree.find("\nother.zip#ZIP:tiny.zip.001\t"), L1 = L0 == std::string::npos ? L0 : Tree.find('\n', L0 + 1);
        CHECK(L0 != std::string::npos && Tree.substr(L0, L1 - L0).find("=\t./other.zip\t") != std::string::npos);
    }
    // (the unit holds the two chapters once: far under the container's size plus the decoded set's)
    CHECK(Read(Res.Unit).size() < Disc.size() + 20000);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: the volumes of a set inside a DECODED archive given back to the disk when the set is joined (they have no
// source to be read from again: a set then taken apart left files with no bytes, "its bytes do not read"; adversary
// review, 28 December). A compressed zip holding a set that is joined and decoded, and one joined and taken apart.
TEST(a_volume_set_inside_a_decoded_archive_is_joined_and_one_taken_apart_keeps_its_bytes)
{
    const std::string R = Root("joininside");
    fs::create_directories(R + "/src");
    std::string T0, T1;
    for (int I = 0; I < 4000; ++I) T0 += "chapter one, line " + std::to_string((I * 104729) % 100003) + " of the manual\n";
    for (int I = 0; I < 4000; ++I) T1 += "chapter two, line " + std::to_string((I * 7919 + 3) % 100003) + " of the manual\n";
    MakeMixedZip(R + "/whole.zip", { { "doc/part0.txt", T0, false }, { "doc/part1.txt", T1, false } });
    const std::string Zip = Read(R + "/whole.zip");
    MakeMixedZip(R + "/tiny.zip", { { "t.txt", std::string("a small file, stored"), true } });
    const std::string Tz = Read(R + "/tiny.zip");
    const size_t Cut = Zip.size() / 2;
    std::map<std::string, std::string> Outer;
    Outer["dl/game.zip.001"] = Zip.substr(0, Cut);
    Outer["dl/game.zip.002"] = Zip.substr(Cut);
    Outer["dl/tiny.zip.001"] = Tz.substr(0, Tz.size() / 2);     // (joined, an archive too small to be looked into: taken apart)
    Outer["dl/tiny.zip.002"] = Tz.substr(Tz.size() / 2);
    std::string Pad;
    for (int I = 0; I < 3000; ++I) Pad += "the read-me, line " + std::to_string((I * 31337) % 100003) + "\n";
    Outer["readme.txt"] = Pad;
    MakeZip(R + "/src/bundle.zip", Outer);
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/src", R + "/pkg", "JoinInside", Store.get(), &Res, &Err, O));
    const auto Ms = Members(Read(Res.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\nerr %s joined %llu refused %llu\n", Tree.c_str(), Err.c_str(), (unsigned long long)Res.JoinedSets, (unsigned long long)Res.Refused);
    CHECK(Err.empty() && Res.Refused == 0);
    CHECK(Res.JoinedSets == 1);
    CHECK(Tree.find("bundle.zip#ZIP:dl/game.zip.001#JOIN#ZIP:doc/part1.txt\t") != std::string::npos);
    CHECK(Tree.find("\nbundle.zip#ZIP:dl/game.zip.002\t") != std::string::npos && Tree.find("game.zip.002#") == std::string::npos);
    CHECK(Tree.find("\nbundle.zip#ZIP:dl/tiny.zip.001\t") != std::string::npos && Tree.find("tiny.zip.001#") == std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// Teeth: the next version of a set whose FIRST volume did not change while a later one did. The set is joined anew (a
// later volume read alone is no archive, and for an installer's slice it would be refused); the first volume, which the
// base holds, costs nothing again.
TEST(a_set_whose_later_volume_changed_is_joined_again_over_the_last_version)
{
    const std::string R = Root("joinset2");
    fs::create_directories(R);
    auto Text = [](int Seed, int Lines) { std::string T; for (int I = 0; I < Lines; ++I) T += "volume text " + std::to_string((I * 104729 + Seed) % 100003) + " line\n"; return T; };
    const std::string First = Text(1, 6000);
    auto Store = Build::Table::Open(R + "/store");
    std::string Prev, FirstVolume;
    for (int V = 0; V < 2; ++V)
    {
        fs::remove_all(R + "/v");
        fs::create_directories(R + "/v/dl");
        MakeMixedZip(R + "/z.zip", { { "a/first.txt", First, false }, { "a/second.txt", Text(10 + V, 4000), false }, { "a/third.txt", Text(20 + V, 4000), false } });
        const std::string Zip = Read(R + "/z.zip");
        const size_t A = 8192, B = Zip.size() * 3 / 4;          // (the first cut lies inside the first file's stream, the same in both versions)
        // (the first volume is the first version's, byte for byte: a zip's headers carry the time it was made, and the
        // two zips may be made on either side of a second)
        if (!V) FirstVolume = Zip.substr(0, A);
        Put(R + "/v/dl/game.zip.001", FirstVolume);
        Put(R + "/v/dl/game.zip.002", Zip.substr(A, B - A));
        Put(R + "/v/dl/game.zip.003", Zip.substr(B));
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(R + "/v", R + "/pkg", "Build " + std::to_string(V), Store.get(), &Res, &Err, O));
        CHECK(Err.empty() && Res.Refused == 0 && Res.JoinedSets == 1);
        const auto Ms = Members(Read(Res.Unit));
        const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
        if (getenv("VG_SHOW_TREE")) fprintf(stderr, "%s\n", Tree.c_str());
        CHECK(Tree.find("\ndl/game.zip.002\t=\t./dl/game.zip.001#JOIN\t") != std::string::npos);
        CHECK(Tree.find("dl/game.zip.001#JOIN#ZIP:a/second.txt\t") != std::string::npos);
        if (V) CHECK(Tree.find("\ndl/game.zip.001\t=") == std::string::npos);      // (the base's, at its address: no entry)
        if (V) CHECK(Tree.find("\ndl/game.zip.001#JOIN#ZIP:a/first.txt\t") == std::string::npos);   // (and its first file is the base's too: no entry of its own)
        CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2-" + std::to_string(V)));
        Prev = Res.Node;
    }
    fs::remove_all(R);
}

// ---- A parent that takes more than one node whole (resolve.h). The judge is a launch: the package's nodes as the
// engine's reader takes them, folded, lowered and mounted by the engine and the file system themselves.
namespace {

using OJ = nlohmann::ordered_json;
using FileSet = std::map<std::string, std::string>;         // a folder's files: path -> bytes

std::string CidOfText(const std::string &X) { return Build::HashBytes(reinterpret_cast<const unsigned char *>(X.data()), X.size(), 1).Cid; }

// A file's path as a node writes its address (a '#' and a '%' in a name escaped), and an address as a mount serves it.
std::string AddressOf(const std::string &Path)
{
    std::string Out;
    for (char C : Path) Out += C == '%' ? std::string("%25") : C == '#' ? std::string("%23") : std::string(1, C);
    return Out;
}
std::string ServedOf(const std::string &Address)
{
    std::string Root, Rel;
    Node10::ServedPath(Address, Root, Rel);
    return Root.empty() ? Rel : Root + "/" + Rel;
}

// What a launch shows of a node, each file by its address with its bytes: the folder's nodes read by the engine's
// reader (NodeGraph::ReadTreeJsonBounded), folded (Fold::Resolve), lowered to the launch's ops (NodeLower::LowerPlan),
// the content ops mounted in-process by the file system (Build::ViewSource), every file of the one mount read, and any
// removal the plan still holds as an edit made in what the mount shows, after it (FileEdits::ProcessFileEdits; a
// removal made in its turn is the mount's own, and leaves no edit). Laid: every chain laid node by node, no map
// standing for one (Fold::MapProbe unset, as tests/test_removalorder.cpp launches): the two must show the same files.
// *Maps: how many maps stand for chains in the plan. A removal the launch would refuse (one an option decides that
// reaches what is kept for the user) is no launch.
bool LaunchShows(const std::string &Pkg, const std::string &NodeFile, const std::string &Scratch, FileSet *Out, bool Laid = false, size_t *Maps = nullptr)
{
    auto No = [](const std::string &Why) { std::fprintf(stderr, "    launch: %s\n", Why.c_str()); return false; };
    std::map<std::string, OJ> Ls;
    for (const auto &X : fs::directory_iterator(Pkg))
    {
        if (X.path().extension() != ".json") continue;
        OJ L;
        if (!NodeGraph::ReadTreeJsonBounded(X.path(), L) || !L.contains("GEN10") || L["GEN10"].contains("ERROR")) return No(X.path().string() + " is no node the engine reads");
        const std::string C = L["GEN10"]["CID"].get<std::string>();
        Ls[C] = std::move(L);
    }
    Fold::Library Lib;
    for (const auto &[C, L] : Ls) Lib.Nodes[C] = { &L, Pkg };
    const Fold::MapProbeFn Probe = Fold::MapProbe();
    if (Laid) Fold::MapProbe() = nullptr;
    const Fold::Plan P = Fold::Resolve(Lib, Cid::OfFile(NodeFile));
    Fold::MapProbe() = Probe;
    if (!P.Error.empty()) return No(P.Error);
    for (const auto &[What, Who] : P.Events) if (What == "missing" || What == "cycle") return No(What + " " + Who);
    const size_t Mapped = static_cast<size_t>(std::count_if(P.Seq.begin(), P.Seq.end(), [](const Fold::Item &I) { return I.Kind == "MAP"; }));
    if (Laid && Mapped) return No("a map stands for a chain that was to be laid");
    if (Maps) *Maps = Mapped;
    const OJ Ops = NodeLower::LowerPlan(P);
    std::string Err;
    Out->clear();
    auto V = Build::ViewSource::Open(Ops, OJ::object(), Scratch, "launch", &Err);
    if (!V) return No(Err);
    std::vector<Build::SourceEntry> Es;
    if (!V->List(&Es, &Err)) return No(Err);
    for (const Build::SourceEntry &E : Es)
    {
        if (E.K != Build::StateEntry::File) continue;
        const auto B = V->Bytes(E, &Err);
        if (!B) return No(E.Path + ": " + Err);
        (*Out)[E.Path] = std::string(reinterpret_cast<const char *>(B->P), static_cast<size_t>(B->N));
    }
    for (const auto &Op : Ops)
    {
        if (Op.value("TYPE", std::string()) != "FileEdit" || Op.value("MODE", std::string()) != "Delete") continue;
        if (Op.contains("KEPT")) return No("the launch refuses the removal of " + Op.value("FILE", std::string()) + ", which reaches what is kept for the user");
        const std::string F = Build::AddressOfViewPath(Op.value("FILE", std::string()));
        size_t Gone = Out->erase(F);
        for (auto It = Out->lower_bound(F + "/"); It != Out->end() && It->first.compare(0, F.size() + 1, F + "/") == 0; ++Gone) It = Out->erase(It);
        if (!Gone) return No("a removal of " + F + ", which the mount does not show");
    }
    return true;
}

// The builder's state of a node is what a launch shows of it: the same files, each of the same size and CID. And so is
// the state the proof works out for it (Build::D3::Prover::State), by its own code. Against the launch both ways: a map
// standing for each chain that has one, and every chain laid node by node. MapsStand: a map does stand for a chain in
// the first (so the two are two launches, not one made twice); false where the fold lays every chain itself, which is
// then held to as well. Each file by its bytes' CID.
bool StateIsWhatALaunchShows(Build::Table &Store, const std::string &Pkg, const std::string &NodeFile, const std::string &Scratch, bool MapsStand = true)
{
    using Sizes = std::map<std::string, std::pair<uint64_t, std::string>>;
    auto Differ = [](const char *Whose, const char *How, Sizes &Have, Sizes &Want) {
        if (Have == Want) return false;
        for (const auto &[P, V] : Want) if (!Have.count(P) || Have[P] != V) std::fprintf(stderr, "    %s: %s is %s, a launch (%s) shows %s\n", Whose, P.c_str(), Have.count(P) ? Have[P].second.c_str() : "not there", How, V.second.c_str());
        for (const auto &[P, V] : Have) if (!Want.count(P)) std::fprintf(stderr, "    %s: it has %s, a launch (%s) does not show it\n", Whose, P.c_str(), How);
        return true; };
    Sizes Built, Proven;
    {
        Build::StateRoot Rt;
        std::string Err;
        if (!Build::NodeState(Store, NodeFile, &Rt, &Err)) { std::fprintf(stderr, "    state: %s\n", Err.c_str()); return false; }
        Build::StateReader(Store, Rt).ForEach([&](const Build::StateEntry &E) { if (E.K == Build::StateEntry::File) Built[Build::AddressOfViewPath(ServedOf(E.Path))] = { E.Size, E.Cid }; return true; });
        Build::D3::Prover P;
        std::map<std::string, Build::D3::Prover::Seen> Seen;
        std::string Why;
        if (!P.State(NodeFile, &Seen, Why)) { std::fprintf(stderr, "    proof state: %s\n", Why.c_str()); return false; }
        for (const auto &[Path, S] : Seen) if (S.Kind == 0) Proven[Build::AddressOfViewPath(Path)] = { S.Size, S.Cid };
    }
    for (int Laid = 0; Laid < 2; ++Laid)
    {
        FileSet Shown;
        size_t Maps = 0;
        if (!LaunchShows(Pkg, NodeFile, Scratch + (Laid ? "-laid" : ""), &Shown, Laid != 0, &Maps)) return false;
        if (!Laid && (Maps != 0) != MapsStand) { std::fprintf(stderr, "    launch: %zu maps stand for chains of %s\n", Maps, NodeFile.c_str()); return false; }
        Sizes Launch;
        for (const auto &[Path, B] : Shown) Launch[Path] = { B.size(), CidOfText(B) };
        const char *How = Laid ? "every chain laid" : "maps where they stand";
        if (Differ("state", How, Built, Launch) | Differ("proof state", How, Proven, Launch)) return false;
    }
    return true;
}

// A launch of a node shows the folder it was built from: every file with its bytes, and no other.
bool LaunchShowsTheFolder(const std::string &Pkg, const std::string &NodeFile, const FileSet &Folder, const std::string &Scratch)
{
    FileSet Shown, Want;
    if (!LaunchShows(Pkg, NodeFile, Scratch, &Shown)) return false;
    for (const auto &[P, B] : Folder) Want[Build::AddressOfViewPath(P)] = B;
    if (Shown == Want) return true;
    for (const auto &[P, B] : Want) if (!Shown.count(P) || Shown[P] != B) std::fprintf(stderr, "    launch: %s is %s\n", P.c_str(), Shown.count(P) ? ("\"" + Shown[P] + "\"").c_str() : "not shown");
    for (const auto &[P, B] : Shown) if (!Want.count(P)) std::fprintf(stderr, "    launch: it shows %s, which the folder does not have\n", P.c_str());
    return false;
}

// The proof (d3proof.h) of a node, and what it says it held: Whole, the node's whole state, every file a launch would
// show, held against its records. *NotProven: why the state was not worked out ("" when it was). *NotHeld: why, worked
// out, it was held against no record ("" when it was held, or not worked out).
bool Proves(const std::string &Node, bool *Whole = nullptr, std::string *NotProven = nullptr, std::string *NotHeld = nullptr)
{
    Build::D3::Prover P;
    Build::D3::Prover::Result Res;
    std::string Err;
    const bool Ok = P.Node(Node, &Res, Err);
    if (!Ok) std::fprintf(stderr, "    proof: %s\n", Err.c_str());
    if (Whole) *Whole = Ok && Res.StateHeld;
    if (NotProven) *NotProven = Res.NotProven;
    if (NotHeld) *NotHeld = Res.NotHeld;
    return Ok;
}
// The proof holds, and held the node's whole state.
bool ProvesItsWholeState(const std::string &Node)
{
    bool Whole = false;
    std::string Not;
    if (!Proves(Node, &Whole, &Not)) return false;
    if (!Whole) std::fprintf(stderr, "    proof: its whole state was not held%s%s\n", Not.empty() ? "" : ": ", Not.c_str());
    return Whole;
}

// A package under way: folders committed as nodes, and nodes given whole (a TAKE as written), in one folder and store.
struct TakePkg
{
    std::string R, Dir;
    std::unique_ptr<Build::Table> Store;
    int Seq = 0;
    explicit TakePkg(const char *Name) : R(Root(Name)), Dir(R + "/pkg"), Store(Build::Table::Open(R + "/store")) {}
    ~TakePkg() { fs::remove_all(R); }
    std::string Scratch() { return R + "/scratch" + std::to_string(Seq++); }
    std::string Lay(const FileSet &Files)
    {
        const std::string F = R + "/src" + std::to_string(Seq++);
        fs::create_directories(F);
        for (const auto &[P, B] : Files) Put(F + "/" + P, B);
        return F;
    }
    // The files as a node of their own, or as the node that follows Parent.
    Build::CommitResult Folder(const std::string &Label, const FileSet &Files, const std::string &Parent = std::string())
    {
        Build::CommitOptions O; O.Parent = Parent;
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(Lay(Files), Dir, Label, Store.get(), &Res, &Err, O));
        if (!Err.empty()) std::fprintf(stderr, "    commit of %s: %s\n", Label.c_str(), Err.c_str());
        return Res;
    }
    // A node given whole: its TAKE as written, its own files listed. Parent: the one node it takes, when it takes one
    // (what its delta is over, as a repack gives it).
    Build::CommitResult Given(const std::string &Label, const OJ &Take, const FileSet &Files = FileSet(), const std::string &Parent = std::string())
    {
        OJ N;
        N["LABEL"] = Label;
        N["TAKE"] = Take;
        for (const auto &[P, B] : Files) N["FILES"][P] = OJ::array({ B.size(), CidOfText(B) });
        std::string Why;                                        // (its files by address, written as their tree: 25.3)
        CHECK(Node10::NestNode(N, Why));
        CHECK(Node10::Check(N).empty());
        Build::FolderSource S(Lay(Files));
        Build::CommitOptions O; O.NodeBytes = N.dump(); O.Parent = Parent;
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::Commit(S, Dir, Label, Store.get(), &Res, &Err, O));
        if (!Err.empty()) std::fprintf(stderr, "    commit of %s: %s\n", Label.c_str(), Err.c_str());
        return Res;
    }
    // The CID the state of a node gives a path ("" when it has no such file).
    std::string CidAt(const std::string &NodeFile, const std::string &Path)
    {
        Build::StateRoot Rt;
        Build::StateEntry E;
        return Build::NodeState(*Store, NodeFile, &Rt) && Build::StateReader(*Store, Rt).Get(Path, &E) ? E.Cid : std::string();
    }
    // Why a node written as it is (no storage: only its state is asked) does not resolve ("" when it does).
    std::string Refusal(const std::string &Name, const OJ &Node)
    {
        Put(Dir + "/" + Name + ".json", Node.dump());
        Build::StateRoot Rt;
        std::string Err;
        const bool Ok = Build::NodeState(*Store, Dir + "/" + Name + ".json", &Rt, &Err);
        fs::remove(Dir + "/" + Name + ".json");
        return Ok ? std::string() : Err;
    }
};

} // namespace

// Two nodes taken whole, their files meeting at two paths: the node taken last gives them, which is the engine's answer
// (the fold lays the second node's files over the first's). A child built over that parent lists only what its folder
// has otherwise, and a launch of the child shows the folder. The proof of the child holds its whole state: what the
// engine's fold composes of its nodes, laid down by the proof's own code, against what its records make. Teeth: the two
// nodes laid in the other order by the builder (the child then leaves a file to its parent that the parent gives with
// other bytes: the proof fails on it, as does the launch).
TEST(a_child_is_built_over_a_parent_that_takes_two_nodes_whose_files_meet_at_a_path)
{
    TakePkg K("taketwo");
    const Build::CommitResult A = K.Folder("A", { { "shared.txt", "shared, as A has it" }, { "turn.txt", "turn, as A has it" }, { "kept.txt", "only A has this" }, { "a/only.txt", "A's own folder" } });
    const Build::CommitResult B = K.Folder("B", { { "shared.txt", "shared, as B has it: B is taken last" }, { "turn.txt", "turn, as B has it" }, { "b/only.txt", "B's own folder" } });
    OJ Take; Take[A.NodeCid] = true; Take[B.NodeCid] = true;
    const Build::CommitResult P = K.Given("Both", Take);
    CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch()));
    CHECK_EQ(K.CidAt(P.Node, "shared.txt"), CidOfText("shared, as B has it: B is taken last"));
    CHECK_EQ(K.CidAt(P.Node, "kept.txt"), CidOfText("only A has this"));
    {   // kept as any node's state is: under its CID, with where its file is
        std::string Sid, Where;
        CHECK(K.Store->Get(Build::NodeStateKey(P.NodeCid), &Sid) && Sid.rfind("state:", 0) == 0);
        CHECK(K.Store->Get(Build::KeyOf(Build::KindNode, "node:" + P.NodeCid), &Where) && fs::path(Where).filename() == "Both.json");
    }
    // the child: one path as its parent has it (B's), the other as the node taken first had it, one file gone, one new
    const FileSet Folder = { { "shared.txt", "shared, as B has it: B is taken last" }, { "turn.txt", "turn, as A has it" }, { "kept.txt", "only A has this" },
                             { "a/only.txt", "A's own folder" }, { "new.txt", "the child's own" } };
    const Build::CommitResult C = K.Folder("Child", Folder, P.Node);
    const OJ Node = OJ::parse(Read(C.Node), nullptr, false);
    CHECK(Node.is_object() && Node["TAKE"].size() == 1 && Node["TAKE"].begin().key() == P.NodeCid);
    CHECK_EQ(C.Listed, uint64_t(3));
    {   // (by address: the file gone lies in a folder of the node's tree)
        const auto Fa = ByAddress(Node);
        CHECK(Node.is_object() && Fa.count("turn.txt") && Fa.count("new.txt") && Fa.count("b/only.txt") && Fa.at("b/only.txt").is_null());
    }
    CHECK(ProvesItsWholeState(C.Node));
    CHECK(LaunchShowsTheFolder(K.Dir, C.Node, Folder, K.Scratch()));
}

// A parent that takes itself between two nodes ({first, ".", last}): its own files go over the first node's and under
// the last's, as the engine lowers a "." (Node10::Lower). Teeth: the node's own files left out of its state; the nodes
// after the first laid in the other order.
TEST(a_child_is_built_over_a_parent_that_takes_itself_between_two_nodes)
{
    TakePkg K("takeself");
    const Build::CommitResult B = K.Folder("First", { { "one.txt", "First's one" }, { "under.txt", "First's, under the parent's own" }, { "first.txt", "First's own" } });
    const Build::CommitResult D = K.Folder("Last", { { "two.txt", "Last's two" }, { "over.txt", "Last's, over the parent's own" }, { "last.txt", "Last's own" } });
    OJ Take; Take[B.NodeCid] = true; Take["."] = true; Take[D.NodeCid] = true;
    const Build::CommitResult P = K.Given("Between", Take, { { "under.txt", "the parent's own, over First's" }, { "over.txt", "the parent's own, under Last's" }, { "own.txt", "only the parent has this" } });
    CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch()));
    CHECK_EQ(K.CidAt(P.Node, "under.txt"), CidOfText("the parent's own, over First's"));
    CHECK_EQ(K.CidAt(P.Node, "over.txt"), CidOfText("Last's, over the parent's own"));
    CHECK_EQ(K.CidAt(P.Node, "own.txt"), CidOfText("only the parent has this"));
    // the child: a file of the parent's own gone, the path Last covered back to what the parent's own was
    const FileSet Folder = { { "one.txt", "First's one" }, { "first.txt", "First's own" }, { "two.txt", "Last's two" }, { "last.txt", "Last's own" },
                             { "under.txt", "the parent's own, over First's" }, { "over.txt", "the parent's own, under Last's" } };
    const Build::CommitResult C = K.Folder("Child", Folder, P.Node);
    const OJ Node = OJ::parse(Read(C.Node), nullptr, false);
    CHECK_EQ(C.Listed, uint64_t(2));
    CHECK(Node.is_object() && Node["FILES"].contains("over.txt") && Node["FILES"].contains("own.txt") && Node["FILES"]["own.txt"].is_null());
    CHECK(ProvesItsWholeState(C.Node));
    CHECK(LaunchShowsTheFolder(K.Dir, C.Node, Folder, K.Scratch()));
}

// A node taken into a place: its files go under that folder, but for one anchored at a %variable% of its own, which
// stays where it is (the fold's Place); a path the placed node gives twice that way is the later list's. Teeth: the
// place ignored; the first of two lists kept at a path both give.
TEST(a_child_is_built_over_a_parent_that_takes_a_node_into_a_place)
{
    TakePkg K("takeplace");
    const Build::CommitResult A = K.Folder("Game", { { "%GameDir%/game.exe", "the game" }, { "%GameDir%/mods/readme.txt", "the game's readme for mods" } });
    const Build::CommitResult B = K.Folder("Mod", { { "loose.txt", "the mod's loose file" }, { "readme.txt", "the mod's readme" }, { "deep/in.txt", "the mod's file in a folder" },
                                                    { "%GameDir%/anchored.txt", "the mod's file with a place of its own" },
                                                    { "twice.txt", "given under the place" }, { "%GameDir%/mods/twice.txt", "given by its own anchor" } });
    OJ Take; Take[A.NodeCid] = true; Take[B.NodeCid] = "FILES/%GameDir%/mods";
    const Build::CommitResult P = K.Given("Modded", Take);
    CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch()));
    CHECK_EQ(K.CidAt(P.Node, "%GameDir%/mods/loose.txt"), CidOfText("the mod's loose file"));
    CHECK_EQ(K.CidAt(P.Node, "%GameDir%/mods/deep/in.txt"), CidOfText("the mod's file in a folder"));
    CHECK_EQ(K.CidAt(P.Node, "%GameDir%/mods/readme.txt"), CidOfText("the mod's readme"));
    CHECK_EQ(K.CidAt(P.Node, "%GameDir%/anchored.txt"), CidOfText("the mod's file with a place of its own"));
    CHECK(K.CidAt(P.Node, "loose.txt").empty() && K.CidAt(P.Node, "%GameDir%/mods/%GameDir%/anchored.txt").empty());
    // the child: a placed file changed, another gone
    FileSet Folder = { { "%GameDir%/game.exe", "the game" }, { "%GameDir%/mods/readme.txt", "the mod's readme" }, { "%GameDir%/mods/loose.txt", "the child's loose file" },
                       { "%GameDir%/anchored.txt", "the mod's file with a place of its own" } };
    {   // (the path given twice: as a launch shows it in the parent, whichever list that is)
        FileSet Shown;
        CHECK(LaunchShows(K.Dir, P.Node, K.Scratch(), &Shown) && Shown.count("mods/twice.txt"));
        Folder["%GameDir%/mods/twice.txt"] = Shown["mods/twice.txt"];
    }
    const Build::CommitResult C = K.Folder("Child", Folder, P.Node);
    const OJ Node = OJ::parse(Read(C.Node), nullptr, false);
    CHECK_EQ(C.Listed, uint64_t(2));
    {
        const auto Fa = ByAddress(Node);
        CHECK(Node.is_object() && Fa.count("%GameDir%/mods/loose.txt") && Fa.count("%GameDir%/mods/deep/in.txt") && Fa.at("%GameDir%/mods/deep/in.txt").is_null());
    }
    CHECK(ProvesItsWholeState(C.Node));
    CHECK(LaunchShowsTheFolder(K.Dir, C.Node, Folder, K.Scratch()));
}

// The history rule is the engine's, not layering: two nodes that both follow one node carry it once, so the copy the
// second brings never covers what the first made of it, nor brings back what the first removed. And a node taken
// again after a node that follows it is laid over that node. Teeth: a removal of a node laid after the first left
// out; the first node's kept state taken for the start of a composition that does not begin with it.
TEST(a_parent_that_takes_two_nodes_carrying_one_node_composes_it_once)
{
    TakePkg K("takeonce");
    const Build::CommitResult Z = K.Folder("Base", { { "z1.txt", "Base's one" }, { "z2.txt", "Base's two" }, { "z3.txt", "Base's three" } });
    const Build::CommitResult A = K.Folder("Patch", { { "z1.txt", "one, as the patch has it" }, { "z3.txt", "Base's three" }, { "a.txt", "the patch's own" } }, Z.Node);
    const Build::CommitResult M = K.Folder("Mod", { { "z1.txt", "Base's one" }, { "z2.txt", "Base's two" }, { "z3.txt", "three, as the mod has it" }, { "m.txt", "the mod's own" } }, Z.Node);
    for (int Way = 0; Way < 2; ++Way)
    {   // (either node first: the other's own files and removals are then what is laid, the base they share never again)
        OJ Take;
        if (Way) { Take[M.NodeCid] = true; Take[A.NodeCid] = true; } else { Take[A.NodeCid] = true; Take[M.NodeCid] = true; }
        const Build::CommitResult P = K.Given(Way ? "Mod then patch" : "Patch then mod", Take);
        // (no map stands here: the two chains share their base, so neither is one node's own, and the fold lays them)
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch(), false));
        CHECK_EQ(K.CidAt(P.Node, "z1.txt"), CidOfText("one, as the patch has it"));
        CHECK(K.CidAt(P.Node, "z2.txt").empty());
        CHECK_EQ(K.CidAt(P.Node, "z3.txt"), CidOfText("three, as the mod has it"));
    }
    // the base taken again after a node that follows it (one that removes none of its files): the base's files over that node's
    const Build::CommitResult A2 = K.Folder("Tweak", { { "z1.txt", "one, as the tweak has it" }, { "z2.txt", "Base's two" }, { "z3.txt", "Base's three" }, { "t.txt", "the tweak's own" } }, Z.Node);
    OJ Again; Again[A2.NodeCid] = true; Again[Z.NodeCid] = true;
    const Build::CommitResult P2 = K.Given("Tweak then base again", Again);
    CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P2.Node, K.Scratch(), false));
    CHECK_EQ(K.CidAt(P2.Node, "z1.txt"), CidOfText("Base's one"));
    CHECK_EQ(K.CidAt(P2.Node, "t.txt"), CidOfText("the tweak's own"));
}

// An address left out (false) is not in the state, and what is beside it is. Teeth: the leave-out ignored.
TEST(a_parent_that_takes_a_node_but_for_an_address_leaves_it_out)
{
    TakePkg K("takeleave");
    const Build::CommitResult A = K.Folder("Whole", { { "keep.txt", "kept" }, { "Skip/a.txt", "left out" }, { "Skip/deep/b.txt", "left out too" }, { "Skip.txt", "beside the folder, kept" } });
    OJ Take; Take[A.NodeCid] = true; Take[A.NodeCid + "/FILES/Skip"] = false;
    const Build::CommitResult P = K.Given("But for a folder", Take, { { "own.txt", "the parent's own" } });
    CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch()));
    CHECK(K.CidAt(P.Node, "Skip/a.txt").empty() && K.CidAt(P.Node, "Skip/deep/b.txt").empty());
    CHECK_EQ(K.CidAt(P.Node, "Skip.txt"), CidOfText("beside the folder, kept"));
    CHECK_EQ(K.CidAt(P.Node, "keep.txt"), CidOfText("kept"));
}

// What one state cannot say, or the builder does not lay down yet, is refused by name and nothing is kept for it: a
// condition, a part, an address of a node taken on its own, a node at several places, a place with an escape, a node
// that is not in the folder, a file left out only in another case of its letters (the fold leaves it out in any case,
// the mount of a launch hides it by its name as written: found by the test above, with "skip" for "Skip"); and the same
// held by a node further down.
TEST(a_parent_that_takes_what_no_state_can_say_is_refused_by_name)
{
    TakePkg K("takerefuse");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" } });
    const Build::CommitResult B = K.Folder("B", { { "b.txt", "B" } });
    const std::string Absent = CidOfText("a node nobody wrote");
    auto Node = [&](const OJ &Take) { OJ N; N["LABEL"] = "n"; N["TAKE"] = Take; return N; };
    auto Has = [](const std::string &Err, const std::string &What) { if (Err.find(What) == std::string::npos) std::fprintf(stderr, "    refusal: \"%s\" does not say \"%s\"\n", Err.c_str(), What.c_str()); return Err.find(What) != std::string::npos; };
    { OJ T; T[A.NodeCid] = true; T[B.NodeCid] = { { "WHEN", "%opt%==1" } }; CHECK(Has(K.Refusal("when", Node(T)), "under a condition (WHEN)")); }
    { OJ T; T[A.NodeCid] = true; T[B.NodeCid] = true; OJ N = Node(T); N["WHEN"]["%opt%==1"]["FILES"]["x.txt"] = OJ::array({ 1, CidOfText("x") }); CHECK(Has(K.Refusal("branch", N), "under a condition (WHEN)")); }
    { OJ N; N["LABEL"] = "n"; N["INTO"] = OJ::array({ A.NodeCid }); N["TAKE"][B.NodeCid] = true; CHECK(Has(K.Refusal("into", N), "a part (INTO)")); }
    { OJ T; T[A.NodeCid] = true; T[B.NodeCid + "/FILES/b.txt"] = "FILES/c.txt"; CHECK(Has(K.Refusal("address", Node(T)), "it takes an address of " + B.NodeCid)); }
    { OJ T; T[A.NodeCid] = true; T[B.NodeCid] = OJ::array({ "FILES/one", "FILES/two" }); CHECK(Has(K.Refusal("places", Node(T)), "at several places")); }
    { OJ T; T[A.NodeCid] = true; T[B.NodeCid] = "FILES/a%23b"; CHECK(Has(K.Refusal("escape", Node(T)), "a place with an escaped character")); }
    { OJ T; T[A.NodeCid] = true; T[Absent] = true; CHECK(Has(K.Refusal("absent", Node(T)), "(" + Absent + ") is not in its folder")); }
    { OJ T; T[A.NodeCid] = true; T[A.NodeCid + "/FILES/A.TXT"] = false; T[B.NodeCid] = true; CHECK(Has(K.Refusal("case", Node(T)), "only in another case of its letters")); }
    {   // (the proof says the same of that one, from the places the mount hides of the list)
        OJ T; T[A.NodeCid] = true; T[A.NodeCid + "/FILES/A.TXT"] = false; T[B.NodeCid] = true;
        Put(K.Dir + "/case.json", Node(T).dump());
        Build::D3::Prover Pv;
        std::map<std::string, Build::D3::Prover::Seen> Seen;
        std::string Why;
        CHECK(!Pv.State(K.Dir + "/case.json", &Seen, Why) && Has(Why, "a.txt is hidden or not by the case of its letters alone"));
        fs::remove(K.Dir + "/case.json");
    }
    {   // held by a node it takes: refused all the same, and named by that node's file
        OJ T; T[A.NodeCid] = true; T[B.NodeCid] = { { "WHEN", "%opt%==1" } };
        Put(K.Dir + "/Inner.json", Node(T).dump());
        OJ T2; T2[A.NodeCid] = true; T2[Cid::OfFile(K.Dir + "/Inner.json")] = true;
        const std::string Err = K.Refusal("outer", Node(T2));
        CHECK(Has(Err, "Inner.json") && Has(Err, "under a condition (WHEN)"));
    }
    // what is resolved beside them still is: the two nodes whole
    { OJ T; T[A.NodeCid] = true; T[B.NodeCid] = true; CHECK(K.Refusal("both", Node(T)).empty()); }
}

// ---- A node written as a diff from its parent (`build10 repack --diff-nodes`: Build::DiffFromParent, then a commit of
// the node so written from the files its listing named).
namespace {

// What the repack does with one node that lists its files whole and has a parent: the listing rewritten as a diff, the
// node committed with it from its old storage (loose files in a folder), over the parent. "" and *Res, or why not.
std::string WrittenAsADiff(TakePkg &K, const std::string &Label, const FileSet &Files, const std::string &Parent, Build::CommitResult *Res, Build::D3::Prover *Kept = nullptr)
{
    OJ Whole;
    Whole["LABEL"] = Label;
    const std::string Old = K.R + "/old" + std::to_string(K.Seq++);
    int I = 0;
    for (const auto &[P, B] : Files) { Whole["FILES"][AddressOf(P)] = OJ::array({ B.size(), CidOfText(B) }); Put(Old + "/file" + std::to_string(I++), B); }
    std::string PCid, Err;
    OJ D;
    if (!Build::DiffFromParent(*K.Store, Parent, Whole["FILES"], &PCid, &D, &Err, Kept)) return Err;
    OJ N;
    N["LABEL"] = Label;
    N["TAKE"][PCid] = true;
    if (!D.empty()) N["FILES"] = D;
    // (the diff is by address; the node written holds its tree, as `build10 repack --diff-nodes` writes it)
    if (std::string Why; !Node10::NestNode(N, Why)) return "the node written is not a gen 10 node: " + Why;
    if (!Node10::Check(N).empty()) return "the node written is not a gen 10 node: " + Node10::Check(N);
    auto Src = Build::StoredSource::Open(Whole, { Old }, K.R + "/cache", K.Scratch(), Label, &Err);
    if (!Src) return "its old storage: " + Err;
    Build::CommitOptions O; O.NodeBytes = Node10::Canonical(N); O.Parent = Parent; O.CacheDir = K.R + "/cache";
    if (!Build::Commit(*Src, K.Dir, Label, K.Store.get(), Res, &Err, O)) return "its commit: " + Err;
    return std::string();
}

// A node given as written (FILES and all), committed over a parent from a folder holding Own.
Build::CommitResult GivenAsWritten(TakePkg &K, const OJ &N, const FileSet &Own, const std::string &Parent, std::string *Err = nullptr)
{
    Build::FolderSource S(K.Lay(Own));
    Build::CommitOptions O; O.NodeBytes = N.dump(); O.Parent = Parent;
    Build::CommitResult Res;
    std::string E;
    const bool Ok = Build::Commit(S, K.Dir, N["LABEL"].get<std::string>(), K.Store.get(), &Res, &E, O);
    if (Err) *Err = E; else { CHECK(Ok); if (!E.empty()) std::fprintf(stderr, "    commit of %s: %s\n", N["LABEL"].get<std::string>().c_str(), E.c_str()); }
    return Res;
}

// The state the proof works out for a node is exactly a listing: every file, its size and CID, and no other.
bool ProofStateIs(const std::string &Node, const FileSet &Files)
{
    Build::D3::Prover P;
    std::map<std::string, Build::D3::Prover::Seen> Seen;
    std::string Why;
    if (!P.State(Node, &Seen, Why)) { std::fprintf(stderr, "    proof state: %s\n", Why.c_str()); return false; }
    std::map<std::string, std::pair<uint64_t, std::string>> Have, Want;
    for (const auto &[Path, S] : Seen) if (S.Kind == 0) Have[Path] = { S.Size, S.Cid };
    for (const auto &[Path, B] : Files) Want[Path] = { B.size(), CidOfText(B) };
    if (Have == Want) return true;
    for (const auto &[Path, V] : Want) if (!Have.count(Path) || Have[Path] != V) std::fprintf(stderr, "    proof state: %s is %s, the listing has %s\n", Path.c_str(), Have.count(Path) ? Have[Path].second.c_str() : "not there", V.second.c_str());
    for (const auto &[Path, V] : Have) if (!Want.count(Path)) std::fprintf(stderr, "    proof state: it has %s, the listing does not\n", Path.c_str());
    return false;
}

} // namespace

// A node that listed its files whole, written as a diff from a parent that takes two nodes and holds files of its own
// between them: it takes the parent and lists only what differs, and its proof holds its whole state, which is exactly
// the listing its original node had. The files the nodes give at the same paths are all of one size, so only their CIDs
// tell them apart. Teeth: the builder's state of the parent wrong in its order, in a place, or without the parent's
// own files (the rewrite stops: the proof's state of the parent is another); the same with that check taken out (the
// node is written from the wrong state, and its proof fails on the first file whose CID is not the one a launch shows).
TEST(a_node_written_as_a_diff_from_a_parent_that_takes_two_is_proven_to_be_its_whole_listing)
{
    TakePkg K("takediff");
    const Build::CommitResult A = K.Folder("First", { { "data/one.bin", "one, as First has it" }, { "data/both.bin", "both, as First has it." }, { "first.txt", "First's own" } });
    const Build::CommitResult B = K.Folder("Last", { { "data/two.bin", "two, as Last has it." }, { "data/all.bin", "all, as Last has it." }, { "last.txt", "Last's own" } });
    const Build::CommitResult Lib = K.Folder("Library", { { "lib.dll", "a library" }, { "readme.txt", "a library's readme" } });
    OJ Take; Take[A.NodeCid] = true; Take["."] = true; Take[B.NodeCid] = true; Take[Lib.NodeCid] = "FILES/redist";
    const Build::CommitResult P = K.Given("Parent", Take, { { "data/both.bin", "both, the parent's own" }, { "data/all.bin", "all, parent's own.." }, { "data/two.bin", "two, parent's own.." }, { "own.txt", "the parent's own" } });
    // the listing: the parent's state but for one file changed to what the node taken first had, one gone, one new
    const FileSet Listing = { { "data/one.bin", "one, as First has it" }, { "data/both.bin", "both, the parent's own" }, { "data/all.bin", "all, parent's own.." }, { "data/two.bin", "two, as Last has it." },
                              { "first.txt", "First's own" }, { "last.txt", "Last's own" }, { "redist/lib.dll", "a library" }, { "new.txt", "the node's own" } };
    Build::CommitResult C;
    const std::string Err = WrittenAsADiff(K, "Version", Listing, P.Node, &C);
    if (!Err.empty()) std::fprintf(stderr, "    written as a diff: %s\n", Err.c_str());
    CHECK(Err.empty());
    if (!Err.empty()) return;
    const OJ Node = OJ::parse(Read(C.Node), nullptr, false);
    CHECK(Node.is_object() && Node["TAKE"].size() == 1 && Node["TAKE"].begin().key() == P.NodeCid);
    // (what differs: all.bin back to the parent's own bytes, own.txt and the library's readme gone, new.txt)
    {   // (four addresses in its tree, two of them inside folders)
        const auto Fa = ByAddress(Node);
        CHECK(Node.is_object() && Fa.size() == 4 && Fa.count("data/all.bin") && Fa.count("new.txt")
              && Fa.count("own.txt") && Fa.at("own.txt").is_null() && Fa.count("redist/readme.txt") && Fa.at("redist/readme.txt").is_null());
    }
    CHECK(ProvesItsWholeState(C.Node));
    CHECK(ProofStateIs(C.Node, Listing));
    CHECK(LaunchShowsTheFolder(K.Dir, C.Node, Listing, K.Scratch()));
    // the next version, a diff from that one: held too, by its own record over the first's
    FileSet Next = Listing;
    Next["data/one.bin"] = "one, in the next one."; Next.erase("last.txt");
    Build::CommitResult C2;
    const std::string Err2 = WrittenAsADiff(K, "Version 2", Next, C.Node, &C2);
    if (!Err2.empty()) std::fprintf(stderr, "    written as a diff: %s\n", Err2.c_str());
    CHECK(Err2.empty());
    const OJ Node2 = OJ::parse(Read(C2.Node), nullptr, false);
    {
        const auto Fa = ByAddress(Node2);
        CHECK(Node2.is_object() && Fa.size() == 2 && Fa.count("data/one.bin") && Fa.count("last.txt") && Fa.at("last.txt").is_null());
    }
    CHECK(ProvesItsWholeState(C2.Node) && ProofStateIs(C2.Node, Next));
    CHECK(LaunchShowsTheFolder(K.Dir, C2.Node, Next, K.Scratch()));
}

// A node is written as a diff only over a parent whose state the builder and the proof both work out: each refusal
// names the parent and why, and nothing is written.
TEST(a_node_is_not_written_as_a_diff_from_a_parent_the_proof_cannot_hold)
{
    TakePkg K("takediffrefuse");
    auto Has = [](const std::string &Err, const std::string &What) { if (Err.find(What) == std::string::npos) std::fprintf(stderr, "    refusal: \"%s\" does not say \"%s\"\n", Err.c_str(), What.c_str()); return Err.find(What) != std::string::npos; };
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" }, { "x.txt", "x, as first shipped" } });
    const Build::CommitResult B = K.Folder("B", { { "b.txt", "B" } });
    Build::CommitResult C;
    {   // a parent that takes a node under a condition: the builder's refusal, by the parent's file and the shape
        OJ T; T[A.NodeCid] = true; T[B.NodeCid] = { { "WHEN", "%opt%==1" } };
        const Build::CommitResult P = K.Given("Conditional", T);
        const std::string Err = WrittenAsADiff(K, "Over a condition", { { "a.txt", "A" } }, P.Node, &C);
        CHECK(Has(Err, "Conditional.json") && Has(Err, "under a condition (WHEN)") && !fs::exists(K.Dir + "/Over a condition.json"));
    }
    {   // a parent the builder resolves and the proof does not (a removal of a name with a percent sign, which the
        // proof does not turn into the name a mount serves): refused, since the node's proof could not hold its state
        const Build::CommitResult Z = K.Folder("Odd", { { "100%.sav", "a save" }, { "z.txt", "Z" } });
        const Build::CommitResult Z2 = K.Folder("Odd 2", { { "z.txt", "Z" } }, Z.Node);
        OJ T; T[A.NodeCid] = true; T[Z2.NodeCid] = true;
        const Build::CommitResult P = K.Given("Percent", T);
        Build::StateRoot Rt;
        CHECK(Build::NodeState(*K.Store, P.Node, &Rt));
        const std::string Err = WrittenAsADiff(K, "Over a percent", { { "a.txt", "A" }, { "z.txt", "Z" } }, P.Node, &C);
        CHECK(Has(Err, "Percent.json") && Has(Err, "the proof does not work out its state") && Has(Err, "percent sign") && !fs::exists(K.Dir + "/Over a percent.json"));
    }
}

// A removal is made in its turn, by the builder, by the proof and by a launch alike: a path one node removes and a later
// one gives again is there, a file a node gives inside a folder it removes is there, and a removal a taken chain makes
// takes what a node laid before the chain gave. Each node is written as a diff, proven with its whole state held, and
// launched in process both ways (a map for each chain that has one, and every chain laid): the builder's state, the
// proof's state and the mount show the same files. Teeth: the builder not making a removal it lays down (the file
// stays in its state); the proof making a removal out of its turn, or not at all; a removal counted twice, by the fold
// and by the mount's hidden places.
TEST(a_path_removed_and_given_again_is_written_proven_and_shown_by_a_launch)
{
    TakePkg K("takeagain");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" }, { "x.txt", "x, as first shipped" } });
    const Build::CommitResult B = K.Folder("B", { { "b.txt", "B" } });
    auto Written = [&](const std::string &Label, const FileSet &Listing, const std::string &Parent) {
        Build::CommitResult C;
        const std::string Err = WrittenAsADiff(K, Label, Listing, Parent, &C);
        if (!Err.empty()) std::fprintf(stderr, "    %s: %s\n", Label.c_str(), Err.c_str());
        CHECK(Err.empty());
        if (Err.empty())
        {
            CHECK(ProvesItsWholeState(C.Node) && ProofStateIs(C.Node, Listing));
            CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, C.Node, K.Scratch()));
            CHECK(LaunchShowsTheFolder(K.Dir, C.Node, Listing, K.Scratch()));
        }
        return C; };
    {   // removed in one version, given again in the next, over a parent that takes two
        OJ T; T[A.NodeCid] = true; T[B.NodeCid] = true;
        const Build::CommitResult P = K.Given("Both", T);
        const Build::CommitResult V1 = Written("V1", { { "a.txt", "A" }, { "b.txt", "B" } }, P.Node);
        const Build::CommitResult V2 = Written("V2", { { "a.txt", "A" }, { "b.txt", "B" }, { "x.txt", "x, back again" } }, V1.Node);
        const OJ N1 = OJ::parse(Read(V1.Node), nullptr, false), N2 = OJ::parse(Read(V2.Node), nullptr, false);
        CHECK(N1.is_object() && N1["FILES"].size() == 1 && N1["FILES"]["x.txt"].is_null());
        CHECK(N2.is_object() && N2["FILES"].size() == 1 && N2["FILES"]["x.txt"].is_array());
        CHECK_EQ(K.CidAt(V2.Node, "x.txt"), CidOfText("x, back again"));
    }
    {   // a file given inside a folder a node below removed, file by file
        const Build::CommitResult F = K.Folder("Folders", { { "dir/in.txt", "in a folder" }, { "f.txt", "F" } });
        OJ T; T[A.NodeCid] = true; T[F.NodeCid] = true;
        const Build::CommitResult P = K.Given("With a folder", T);
        const Build::CommitResult W1 = Written("W1", { { "a.txt", "A" }, { "x.txt", "x, as first shipped" }, { "f.txt", "F" } }, P.Node);
        Written("W2", { { "a.txt", "A" }, { "x.txt", "x, as first shipped" }, { "f.txt", "F" }, { "dir/in.txt", "back in the folder" } }, W1.Node);
    }
    {   // a file given inside a folder the node itself removes: the parent holds the folder empty, the node its first file
        fs::create_directories(K.R + "/emptysrc/saves");
        Put(K.R + "/emptysrc/e.txt", "E");
        Build::CommitResult Em; std::string EmErr;
        CHECK(Build::CommitFolder(K.R + "/emptysrc", K.Dir, "Empty folder", K.Store.get(), &Em, &EmErr));
        OJ T; T[A.NodeCid] = true; T[Em.NodeCid] = true;
        const Build::CommitResult P = K.Given("With an empty folder", T);
        const Build::CommitResult S = Written("First save", { { "a.txt", "A" }, { "x.txt", "x, as first shipped" }, { "e.txt", "E" }, { "saves/one.sav", "a save" } }, P.Node);
        const OJ N = OJ::parse(Read(S.Node), nullptr, false);
        // (by address: "saves" null and "saves/one.sav"; in the node's tree: the folder with its ".": null, what the
        // parent gave there removed first, and the file)
        const auto Fa = ByAddress(N);
        CHECK(N.is_object() && Fa.count("saves") && Fa.at("saves").is_null() && Fa.count("saves/one.sav") && Fa.at("saves/one.sav").is_array());
        CHECK(N.is_object() && N.contains("FILES") && N["FILES"].contains("saves") && N["FILES"]["saves"].is_object() && N["FILES"]["saves"].contains(".") && N["FILES"]["saves"]["."].is_null()
              && N["FILES"]["saves"].contains("one.sav"));
    }
    {   // a removal made inside the parent's own composition, by a chain it takes first or after another node: the
        // parent's state has no such file, and a node over it gives the path again
        const Build::CommitResult Q1 = K.Folder("Q1", { { "q.txt", "Q" }, { "y.txt", "y, as first shipped" } });
        const Build::CommitResult Q2 = K.Folder("Q2", { { "q.txt", "Q" } }, Q1.Node);
        for (int First = 0; First < 2; ++First)
        {
            OJ T;
            if (First) { T[Q2.NodeCid] = true; T[B.NodeCid] = true; } else { T[B.NodeCid] = true; T[Q2.NodeCid] = true; }
            const Build::CommitResult P = K.Given(First ? "Chain first" : "Chain last", T);
            CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch()) && K.CidAt(P.Node, "y.txt").empty());
            Written(First ? "Over chain first" : "Over chain last", { { "b.txt", "B" }, { "q.txt", "Q" }, { "y.txt", "y, back again" } }, P.Node);
        }
    }
    {   // a parent's own file, then a chain whose second node removes that path: the removal takes the parent's file,
        // with a map standing for the chain as with the chain laid. And the other way round: a node taken after the
        // chain gives the path, and it is there
        const Build::CommitResult D1 = K.Folder("Tool 1", { { "gone.txt", "the tool's, in its first version" }, { "tool.txt", "the tool" } });
        const Build::CommitResult D2 = K.Folder("Tool 2", { { "tool.txt", "the tool" } }, D1.Node);
        OJ T; T["."] = true; T[D2.NodeCid] = true;
        const Build::CommitResult P = K.Given("Parent", T, { { "gone.txt", "the parent's own" }, { "own.txt", "the parent's own, kept" } });
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch()));
        CHECK(K.CidAt(P.Node, "gone.txt").empty() && K.CidAt(P.Node, "own.txt") == CidOfText("the parent's own, kept"));
        Written("Over the parent", { { "own.txt", "the parent's own, kept" }, { "tool.txt", "the tool" }, { "new.txt", "new" } }, P.Node);
        const Build::CommitResult G = K.Folder("Giver", { { "gone.txt", "given again" } });
        OJ T2; T2[D2.NodeCid] = true; T2[G.NodeCid] = true;
        const Build::CommitResult P2 = K.Given("Given again", T2);
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P2.Node, K.Scratch()));
        CHECK_EQ(K.CidAt(P2.Node, "gone.txt"), CidOfText("given again"));
    }
    // and down a chain of single nodes, with no node that takes two
    const Build::CommitResult S1 = Written("S1", { { "a.txt", "A" } }, A.Node);
    Written("S2", { { "a.txt", "A" }, { "x.txt", "x, back again" } }, S1.Node);
}

// A node given as it is, with a file of its own, over a parent that takes two: its record holds its own files, as its
// parent's does, whether or not the store already has the parent's state (it then has it from a diff written before).
// Its proof makes its files, and says its state, worked out, is held by no record, and why. Teeth: such a node
// written as if its anchor held its state (the commit then fails: the state has files its anchor does not); the proof
// silent on why it held nothing.
TEST(a_node_given_whole_over_a_parent_that_takes_two_holds_its_own_files_only)
{
    TakePkg K("takegiven");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" } });
    const Build::CommitResult B = K.Folder("B", { { "b.txt", "B" } });
    OJ Take; Take[A.NodeCid] = true; Take[B.NodeCid] = true;
    const Build::CommitResult P = K.Given("Both", Take);
    for (int Known = 0; Known < 2; ++Known)
    {
        if (Known) { Build::StateRoot Rt; CHECK(Build::NodeState(*K.Store, P.Node, &Rt)); }   // (the parent's state now in the store)
        OJ One; One[P.NodeCid] = true;
        const Build::CommitResult E = K.Given(Known ? "End, the state known" : "End", One, { { "end.cfg", Known ? "an end's own file!" : "an end's own file" } }, P.Node);
        CHECK(!E.Node.empty() && fs::exists(E.Node));
        bool Whole = true;
        std::string Not, NotHeld;
        CHECK(Proves(E.Node, &Whole, &Not, &NotHeld) && !Whole && Not.empty() && NotHeld.find("its record holds its own files and names no roots") != std::string::npos);
        CHECK(LaunchShowsTheFolder(K.Dir, E.Node, { { "a.txt", "A" }, { "b.txt", "B" }, { "end.cfg", Known ? "an end's own file!" : "an end's own file" } }, K.Scratch()));
    }
}

// A state the proof cannot work out is said, with why, and never passed in silence. It is worked out only where it is
// needed: a node that takes other than one node whole (or one node of another folder) is proven by its own files, and
// its proof says no record stands for its state, without composing it; the composition is attempted for a node over it
// and for the state asked outright, and what cannot be composed is said there: a condition, an address of a node taken
// on its own, a node of another folder. Teeth: the composed node's own proof composing it (it then says why its state
// is not worked out, where nothing asked); a node of another folder taken alone said to take several.
TEST(the_proof_says_which_whole_state_it_could_not_work_out_and_why)
{
    TakePkg K("takenotproven");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" } });
    const Build::CommitResult B = K.Folder("B", { { "b.txt", "B" } });
    const std::string Several = "it takes other than one node whole: no record stands for its state";
    int Seq = 0;
    // the node's own proof (which composes nothing, and says what Held); then why a node over it is not proven, and
    // why its state, asked outright, is not worked out
    auto Says = [&](const Build::CommitResult &N, const std::string &Held, const std::string &What) {
        Build::D3::Prover Pv;
        Build::D3::Prover::Result Res;
        std::string Err, Why;
        bool Ok = Pv.Node(N.Node, &Res, Err) && !Res.StateHeld && Res.NotProven.empty() && Res.NotHeld.find(Held) != std::string::npos && Pv.Composed == 0;
        if (!Ok) std::fprintf(stderr, "    its own proof: %s / not proven \"%s\" / not held \"%s\" / composed %llu\n", Err.c_str(), Res.NotProven.c_str(), Res.NotHeld.c_str(), static_cast<unsigned long long>(Pv.Composed));
        OJ Over; Over["LABEL"] = "Over " + std::to_string(++Seq); Over["TAKE"][N.NodeCid] = true; Over["FILES"]["over.txt"] = OJ::array({ 4, CidOfText("over") });
        const Build::CommitResult O = GivenAsWritten(K, Over, { { "over.txt", "over" } }, N.Node);
        bool Whole = true;
        std::string Not, NotHeld;
        const bool Proven = Proves(O.Node, &Whole, &Not, &NotHeld);
        std::map<std::string, Build::D3::Prover::Seen> Seen;
        const bool Stated = Pv.State(N.Node, &Seen, Why);
        if (!Proven || Whole || Not.find(What) == std::string::npos || !NotHeld.empty() || Stated || Why.find(What) == std::string::npos)
        { std::fprintf(stderr, "    over it: not proven \"%s\" / not held \"%s\"; its state: \"%s\"; neither says \"%s\"\n", Not.c_str(), NotHeld.c_str(), Why.c_str(), What.c_str()); Ok = false; }
        return Ok; };
    { OJ T; T[A.NodeCid] = true; T[B.NodeCid] = { { "WHEN", "%opt%==1" } }; CHECK(Says(K.Given("When", T, { { "w.txt", "W" } }), Several, "under a condition (WHEN)")); }
    { OJ T; T[A.NodeCid] = true; T[B.NodeCid + "/FILES/b.txt"] = "FILES/c.txt"; CHECK(Says(K.Given("Address", T), Several, "takes an address of " + B.NodeCid + " on its own")); }
    { OJ T; T[A.NodeCid] = true; T[CidOfText("a node of another folder")] = true; CHECK(Says(K.Given("Elsewhere", T), Several, "which is no node of its folder")); }
    { OJ T; T[CidOfText("a node of another folder")] = true;
      CHECK(Says(K.Given("Only elsewhere", T, { { "o.txt", "O" } }), "it takes " + CidOfText("a node of another folder") + ", which is no node of its folder: no record here stands for its state", "which is no node of its folder")); }
    // a node that takes two and can be composed says the same of itself; a root says neither
    { OJ T; T[A.NodeCid] = true; T[B.NodeCid] = true; bool Whole = true; std::string Not, NotHeld; CHECK(Proves(K.Given("Both", T).Node, &Whole, &Not, &NotHeld) && !Whole && Not.empty() && NotHeld.find(Several) != std::string::npos); }
    { bool Whole = false; std::string Not, NotHeld; CHECK(Proves(A.Node, &Whole, &Not, &NotHeld) && Whole && Not.empty() && NotHeld.empty()); }
}

// The proof folds no composition nobody needs, and neither does a commit. A package of a chain and an end over it that
// takes the chain's top and another node: every node proven by one prover, nothing was composed (the end's files are
// proven, and its proof says no record stands for its state); the commit of the end resolved no state. A node written
// as a diff over the end needs the end's state: the proof composes it, once, and holds the node's whole state. Two
// names a mount serves otherwise than their addresses are written go down the chain and through the composition.
// Teeth: the proof of a node composing it eagerly.
TEST(a_composition_is_folded_only_where_its_state_is_needed)
{
    TakePkg K("takelazy");
    const Build::CommitResult C1 = K.Folder("1.0", { { "game.exe", "version one" }, { "data/a.bin", "a" }, { "data/old.bin", "old" }, { "we#ird.txt", "a hash in its name" }, { "100%.sav", "a percent in its name" } });
    const Build::CommitResult C2 = K.Folder("1.1", { { "game.exe", "version two" }, { "data/a.bin", "a" }, { "data/b.bin", "b" }, { "we#ird.txt", "a hash in its name" }, { "100%.sav", "a percent in its name" } }, C1.Node);
    const Build::CommitResult C3 = K.Folder("1.2", { { "game.exe", "version 003" }, { "data/b.bin", "b" }, { "we#ird.txt", "a hash in its name" }, { "100%.sav", "a percent in its name" } }, C2.Node);
    const Build::CommitResult Other = K.Folder("Tool", { { "tool/t.exe", "a tool" } });
    OJ T; T[C3.NodeCid] = true; T[Other.NodeCid] = true;
    const Build::CommitResult End = K.Given("End", T, { { "end.cfg", "the end's own" } });
    std::string Kept;
    CHECK(!K.Store->Get(Build::NodeStateKey(End.NodeCid), &Kept));           // (the commit of the end resolved nothing)
    Build::D3::Prover Pv;
    for (const Build::CommitResult *N : { &C1, &C2, &C3, &Other, &End })
    {
        Build::D3::Prover::Result Res;
        std::string Err;
        CHECK(Pv.Node(N->Node, &Res, Err));
        CHECK(Res.NotProven.empty() && Res.StateHeld == (N != &End) && (N != &End || Res.NotHeld.find("it takes other than one node whole") != std::string::npos));
    }
    CHECK_EQ(Pv.Composed, uint64_t(0));
    const FileSet Listing = { { "game.exe", "version 004" }, { "data/b.bin", "b" }, { "tool/t.exe", "a tool" }, { "end.cfg", "the end's own" }, { "we#ird.txt", "a hash in its name" }, { "100%.sav", "a percent in its name" } };
    Build::CommitResult V;
    CHECK(WrittenAsADiff(K, "Over the end", Listing, End.Node, &V).empty());
    Build::D3::Prover::Result Res;
    std::string Err;
    CHECK(Pv.Node(V.Node, &Res, Err) && Res.StateHeld);
    CHECK_EQ(Pv.Composed, uint64_t(1));
    CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, End.Node, K.Scratch()));
    CHECK(LaunchShowsTheFolder(K.Dir, V.Node, Listing, K.Scratch()));
    // and a node that takes that one and another: a composition over a node that is itself over a composition
    const Build::CommitResult Add = K.Folder("Addon", { { "addon.txt", "an addon" } });
    OJ T2; T2[V.NodeCid] = true; T2[Add.NodeCid] = true;
    const Build::CommitResult End2 = K.Given("End over the diff", T2);
    CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, End2.Node, K.Scratch()));
    CHECK_EQ(K.CidAt(End2.Node, "100%25.sav"), CidOfText("a percent in its name"));
}

// A node the first TAKE reaches only at another place, or only in part, and that a later TAKE carries whole and where
// it is, is laid again by that later TAKE: the fold names a node's place by the node, the view it is seen through and
// the place it is under, so the two are two places. And the other way round: a node the first TAKE carries whole, that
// a later TAKE brings into a place, itself or by a node that carries it. The builder's state, the proof's and what a
// launch shows (a map for each chain that has one, and every chain laid; by contents) are the same files: a
// composition is the engine's whole fold, laid in its order. And a composition whose first node's delta is gone is
// composed by the proof all the same: it reads node files alone.
// Teeth (found by the review of 29 December, with a rule that kept the first node's state and gave the fold nothing of
// what it reached): the base not laid again, so that the files at the root, or the folder left out, are missing from
// the builder's state and from the proof's alike.
TEST(a_node_the_first_take_reaches_at_another_place_is_laid_again_by_a_later_take)
{
    TakePkg K("takeagainplace");
    const Build::CommitResult Base = K.Folder("Base", { { "base.txt", "the base" }, { "shared.txt", "shared, the base's" }, { "intro/a.avi", "an intro" } });
    OJ Tm; Tm[Base.NodeCid] = true;
    const Build::CommitResult Mod = K.Given("Mod", Tm, { { "mod.txt", "the mod" } }, Base.Node);
    {   // a wrapper that takes the base into a folder, then the mod: the base is at the root too
        OJ Tw; Tw["."] = true; Tw[Base.NodeCid] = "FILES/old";
        const Build::CommitResult Wrap = K.Given("Wrap", Tw, { { "wrap.txt", "the wrap" } });
        OJ T; T[Wrap.NodeCid] = true; T[Mod.NodeCid] = true;
        const Build::CommitResult P = K.Given("Wrapped then modded", T);
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch(), false));
        CHECK_EQ(K.CidAt(P.Node, "base.txt"), CidOfText("the base"));
        CHECK_EQ(K.CidAt(P.Node, "old/base.txt"), CidOfText("the base"));
        CHECK_EQ(K.CidAt(P.Node, "mod.txt"), CidOfText("the mod"));
    }
    {   // a node that takes the base but for its intro, then the mod: the mod carries the base whole, intro and all
        OJ Tf; Tf[Base.NodeCid] = true; Tf[Base.NodeCid + "/FILES/intro"] = false;
        const Build::CommitResult First = K.Given("No intro", Tf, { { "first.txt", "the first" } });
        OJ T; T[First.NodeCid] = true; T[Mod.NodeCid] = true;
        const Build::CommitResult P = K.Given("No intro then modded", T);
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch(), false));
        CHECK_EQ(K.CidAt(P.Node, "intro/a.avi"), CidOfText("an intro"));
        CHECK_EQ(K.CidAt(P.Node, "first.txt"), CidOfText("the first"));
    }
    const Build::CommitResult Top = K.Folder("Top", { { "base.txt", "the base" }, { "shared.txt", "shared, the top's." }, { "top.txt", "the top" } }, Base.Node);
    {   // the top of the base's chain, then the mod whole: the base is carried once, and the top's file stands
        OJ T; T[Top.NodeCid] = true; T[Mod.NodeCid] = true;
        const Build::CommitResult P = K.Given("Modded", T);
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch(), false));
        CHECK_EQ(K.CidAt(P.Node, "shared.txt"), CidOfText("shared, the top's."));
        CHECK(K.CidAt(P.Node, "intro/a.avi").empty());
    }
    {   // the mod taken into a place: its base is laid again there
        OJ T; T[Top.NodeCid] = true; T[Mod.NodeCid] = "FILES/mods";
        const Build::CommitResult P = K.Given("Mod in a place", T);
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch(), false));
        CHECK_EQ(K.CidAt(P.Node, "mods/shared.txt"), CidOfText("shared, the base's"));
        CHECK_EQ(K.CidAt(P.Node, "shared.txt"), CidOfText("shared, the top's."));
    }
    {   // a node taken into a place that carries the mod, which carries the base: laid again there, all the way down
        OJ Tc; Tc[Mod.NodeCid] = true;
        const Build::CommitResult Carrier = K.Given("Carrier", Tc, { { "carried.txt", "carried" } }, Mod.Node);
        OJ T; T[Top.NodeCid] = true; T[Carrier.NodeCid] = "FILES/deep";
        const Build::CommitResult P = K.Given("Carried in a place", T);
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, P.Node, K.Scratch(), false));
        CHECK_EQ(K.CidAt(P.Node, "deep/shared.txt"), CidOfText("shared, the base's"));
    }
    {   // the first node's delta gone: the proof composes from the node files all the same
        OJ T; T[Top.NodeCid] = true; T[Mod.NodeCid] = true;
        OJ P; P["LABEL"] = "Over a top without its delta"; P["TAKE"] = T;
        Put(K.Dir + "/Recordless.json", P.dump());
        fs::remove(Top.Unit);
        Build::D3::Prover Pv;
        std::map<std::string, Build::D3::Prover::Seen> Seen;
        std::string Why;
        CHECK(Pv.State(K.Dir + "/Recordless.json", &Seen, Why) && Seen.count("top.txt") && Seen.count("mod.txt"));
    }
}

// A composed node holds a file of its own that a node it takes after itself covers with other bytes of the same size.
// A node given as it is over it, with a file of its own and an EXEC: the composed node's anchor has that path, but not
// with the state's bytes, so the node's record makes no claim of a whole state, and its proof passes (the state held
// by no record, said so). Whether or not the commit's source also held the covered file. Teeth: the anchor held to
// the path alone, or a file the commit read held to the path alone (the record then claims the state, serves the
// composed node's own bytes at that path, and the proof fails on them).
TEST(a_node_given_whole_over_a_parent_whose_own_file_a_later_take_covers_claims_no_state)
{
    TakePkg K("takecovers");
    const std::string Own = "y, the composed node's", Other = "y, as the patch has it";
    CHECK_EQ(Own.size(), Other.size());
    const Build::CommitResult Patch = K.Folder("Patch", { { "y.txt", Other } });
    OJ Take; Take["."] = true; Take[Patch.NodeCid] = true;
    const Build::CommitResult C = K.Given("Composed", Take, { { "y.txt", Own }, { "z.txt", "z, the composed node's" } });
    CHECK_EQ(K.CidAt(C.Node, "y.txt"), CidOfText(Other));
    for (int Extra = 0; Extra < 2; ++Extra)
    {
        OJ N;
        N["LABEL"] = Extra ? "Over, its source holding y" : "Over";
        N["TAKE"][C.NodeCid] = true;
        N["FILES"]["k.txt"] = OJ::array({ 1 + Extra, CidOfText(Extra ? "kk" : "k") });
        N["EXEC"]["Game"] = { { "HOST", "linux" }, { "EXE", "k.txt" } };
        FileSet Src = { { "k.txt", Extra ? "kk" : "k" } };
        if (Extra) Src["y.txt"] = Own;                       // (the commit reads the composed node's own y too: not the state's)
        const Build::CommitResult K2 = GivenAsWritten(K, N, Src, C.Node);
        bool Whole = true;
        std::string Not, NotHeld;
        CHECK(Proves(K2.Node, &Whole, &Not, &NotHeld) && !Whole && Not.empty() && !NotHeld.empty());
        CHECK(LaunchShowsTheFolder(K.Dir, K2.Node, { { "y.txt", Other }, { "z.txt", "z, the composed node's" }, { "k.txt", Extra ? "kk" : "k" } }, K.Scratch()));
    }
}

// What is written for a node never hangs on what an earlier command left in the store. A node given as it is over a
// composed node whose state is all its own files: its record stands for its whole state, and its unit is the same bytes
// whether the store had the parent's state already (from `build10 state`, here asked of a copy of the parent in another
// folder, which also leaves the store pointing there) or not. Teeth: the parent's state taken only when the store
// happens to hold it (the unit then names roots in one build and not in the other).
TEST(a_units_bytes_do_not_hang_on_what_the_store_was_left_with)
{
    std::string Units[2], Nodes[2];
    for (int Kept = 0; Kept < 2; ++Kept)
    {
        TakePkg K(Kept ? "takedet1" : "takedet0");
        OJ Take; Take["."] = true;
        const Build::CommitResult C = K.Given("Own", Take, { { "y.txt", "y" }, { "z.txt", "z" } });
        if (Kept)
        {
            Put(K.R + "/elsewhere/Own.json", Read(C.Node));
            Build::StateRoot Rt;
            CHECK(Build::NodeState(*K.Store, K.R + "/elsewhere/Own.json", &Rt));
        }
        OJ N;
        N["LABEL"] = "Over";
        N["TAKE"][C.NodeCid] = true;
        N["FILES"]["k.txt"] = OJ::array({ 1, CidOfText("k") });
        const Build::CommitResult K2 = GivenAsWritten(K, N, { { "k.txt", "k" } }, C.Node);
        Units[Kept] = Read(K2.Unit); Nodes[Kept] = Read(K2.Node);
        CHECK(ProvesItsWholeState(K2.Node));
    }
    CHECK(!Units[0].empty() && Units[0] == Units[1]);
    CHECK(!Nodes[0].empty() && Nodes[0] == Nodes[1]);
}

// A prover kept for a run of rewrites works a composition out once: the versions written one after the other over it
// are each worked out from the one before. Teeth: the kept prover not used (a new one made for every node).
TEST(a_prover_kept_for_a_run_of_diffs_composes_their_parent_once)
{
    TakePkg K("takekept");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" } });
    const Build::CommitResult B = K.Folder("B", { { "b.txt", "B" } });
    OJ Take; Take[A.NodeCid] = true; Take[B.NodeCid] = true;
    const Build::CommitResult P = K.Given("Both", Take);
    Build::D3::Prover Kept;
    std::string Parent = P.Node;
    for (int V = 1; V <= 3; ++V)
    {
        Build::CommitResult C;
        CHECK(WrittenAsADiff(K, "V" + std::to_string(V), { { "a.txt", "A" }, { "b.txt", "B" }, { "v.txt", "version " + std::to_string(V) } }, Parent, &C, &Kept).empty());
        CHECK(ProvesItsWholeState(C.Node));
        Parent = C.Node;
    }
    CHECK_EQ(Kept.Composed, uint64_t(1));
}

// The store remembers where each committed node's file is. A file written again under that name since (another node now)
// is not taken for the node it was: the folder is asked, and the node is found where it is now. Teeth: the remembered
// path believed without a look at the file there.
TEST(a_node_file_written_again_under_a_remembered_name_is_not_taken_for_the_node_it_was)
{
    TakePkg K("takemoved");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" } });
    CHECK_EQ(K.CidAt(A.Node, "a.txt"), CidOfText("A"));        // (asked once: the store now remembers A's file)
    fs::rename(A.Node, K.Dir + "/A, moved.json");
    OJ Other; Other["LABEL"] = "Other"; Other["FILES"]["o.txt"] = OJ::array({ 1, CidOfText("O") });
    Put(A.Node, Other.dump());
    OJ C; C["LABEL"] = "C"; C["TAKE"][A.NodeCid] = true; C["FILES"]["c.txt"] = OJ::array({ 1, CidOfText("C") });
    Put(K.Dir + "/C.json", C.dump());
    CHECK_EQ(K.CidAt(K.Dir + "/C.json", "a.txt"), CidOfText("A"));
    CHECK(K.CidAt(K.Dir + "/C.json", "o.txt").empty());
}

// A diff asks the proof for its parent's state only over a composition: the parent, or a node down its chain of single
// nodes, takes other than one node whole. Seen through a parent whose delta is gone, which the proof cannot read: over
// a chain of single nodes the diff is made all the same, over a composition it is refused. And what was found out of a
// node is kept: asked again with the node it takes gone from the folder, it still answers. Teeth: the proof asked
// whatever the parent; a node over a composition taken for a chain of single nodes; nothing kept.
TEST(a_diff_asks_the_proof_of_its_parent_only_over_a_composition)
{
    TakePkg K("takeasks");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" } });
    const Build::CommitResult B = K.Folder("B", { { "b.txt", "B" } });
    auto Diff = [&](const std::string &Parent, const FileSet &Files) {
        OJ Listing = OJ::object(), D;
        for (const auto &[P, Bytes] : Files) Listing[P] = OJ::array({ Bytes.size(), CidOfText(Bytes) });
        std::string PCid, Err;
        return Build::DiffFromParent(*K.Store, Parent, Listing, &PCid, &D, &Err) ? std::string() : Err; };
    Build::CommitResult S1, V1;
    CHECK(WrittenAsADiff(K, "S1", { { "a.txt", "A" }, { "s.txt", "S" } }, A.Node, &S1).empty());
    OJ T; T[A.NodeCid] = true; T[B.NodeCid] = true;
    const Build::CommitResult P = K.Given("Both", T);
    CHECK(WrittenAsADiff(K, "V1", { { "a.txt", "A" }, { "b.txt", "B" }, { "v.txt", "V" } }, P.Node, &V1).empty());
    fs::remove(S1.Unit); fs::remove(V1.Unit);
    CHECK(Diff(S1.Node, { { "a.txt", "A" }, { "s.txt", "S, changed" } }).empty());
    const std::string Err = Diff(V1.Node, { { "a.txt", "A" }, { "b.txt", "B" }, { "v.txt", "V, changed" } });
    CHECK(Err.find("V1.json: the proof does not work out its state") != std::string::npos);
    fs::remove(A.Node);
    CHECK(Diff(S1.Node, { { "a.txt", "A" }, { "s.txt", "S, again" } }).empty());
}

// An edit whose op is Delete (a key with '#') is a removal of its file, made in its turn as a null's is: what the nodes
// before it gave there is gone. In a composition and down a chain of single nodes alike, for the builder, the proof and
// a launch. One an option decides (a WHEN on the op) is an edit as any other: the state keeps the file. An edit that is
// no removal leaves the file as it is. Teeth: the builder or the proof taking such a Delete for an edit of no
// consequence, in a composition or down a chain; an option's Delete made.
TEST(a_delete_written_as_an_edit_is_a_removal_in_its_turn)
{
    TakePkg K("takeeditdelete");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" }, { "cfg.ini", "k=0" } });
    const Build::CommitResult B = K.Folder("B", { { "b.txt", "B" } });
    auto Has = [&](const Build::CommitResult &N, const std::string &Path) {   // the builder's state and the proof's: both, or neither
        Build::D3::Prover Pv;
        std::map<std::string, Build::D3::Prover::Seen> Seen;
        std::string Why;
        CHECK(Pv.State(N.Node, &Seen, Why));
        CHECK_EQ(!K.CidAt(N.Node, Path).empty(), Seen.count(Path) != 0);
        return Seen.count(Path) != 0; };
    auto Composed = [&](const char *Label, const OJ &Op) { OJ N; N["LABEL"] = Label; N["TAKE"][A.NodeCid] = true; N["TAKE"][B.NodeCid] = true; N["FILES"]["cfg.ini#TEXT"] = Op; return N; };
    {   // in a composition: the file a node below gave is gone, and the node's own files are there
        OJ N = Composed("Deleting", { { "MODE", "Delete" } });
        N["FILES"]["stays.txt"] = OJ::array({ 5, CidOfText("stays") });
        const Build::CommitResult D = GivenAsWritten(K, N, { { "stays.txt", "stays" } }, std::string());
        CHECK(!Has(D, "cfg.ini") && Has(D, "a.txt") && Has(D, "stays.txt"));
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, D.Node, K.Scratch()));
    }
    {   // one an option decides, and an edit that is no removal: the file stays in the state
        const Build::CommitResult W = GivenAsWritten(K, Composed("Deleting by option", { { "MODE", "Delete" }, { "WHEN", "%clean%==1" } }), {}, std::string());
        const Build::CommitResult E = GivenAsWritten(K, Composed("Editing", { { "MODE", "Overwrite" }, { "VALUE", "k=1" } }), {}, std::string());
        CHECK(Has(W, "cfg.ini") && Has(E, "cfg.ini"));
        CHECK_EQ(K.CidAt(E.Node, "cfg.ini"), CidOfText("k=0"));
    }
    {   // down a chain of single nodes: the same, and the node's record follows (its proof holds its whole state)
        OJ N; N["LABEL"] = "Chain deleting"; N["TAKE"][A.NodeCid] = true; N["FILES"]["cfg.ini#TEXT"] = { { "MODE", "Delete" } }; N["FILES"]["own.txt"] = OJ::array({ 3, CidOfText("own") });
        const Build::CommitResult D = GivenAsWritten(K, N, { { "own.txt", "own" } }, A.Node);
        CHECK(!Has(D, "cfg.ini") && Has(D, "a.txt") && Has(D, "own.txt"));
        CHECK(ProvesItsWholeState(D.Node));
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, D.Node, K.Scratch()));
        OJ W; W["LABEL"] = "Chain deleting by option"; W["TAKE"][A.NodeCid] = true; W["FILES"]["cfg.ini#TEXT"] = { { "MODE", "Delete" }, { "WHEN", "%clean%==1" } };
        const Build::CommitResult Wd = GivenAsWritten(K, W, {}, A.Node);
        CHECK(Has(Wd, "cfg.ini") && ProvesItsWholeState(Wd.Node));
    }
}

// What a node keeps for the user (KEEP) changes nothing of a removal: a null under a kept folder is a removal in its
// turn like any other (the user's kept copy lies above the package's layers), so the state has no such file. In a
// composition that keeps the folder, and down a chain of single nodes with the KEEP on the end above the node that
// removes; for the builder and for the proof, the chain's records hold their whole states, and a launch of each, which
// refuses nothing, shows the package's file gone (a map standing for each chain, and every chain laid).
TEST(a_removal_under_what_is_kept_for_the_user_is_a_removal_in_its_turn)
{
    TakePkg K("takekeep");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" }, { "saves/old.sav", "a save" } });
    const Build::CommitResult B = K.Folder("B", { { "b.txt", "B" } });
    auto Files = [&](const Build::CommitResult &N) {            // the builder's state and the proof's: the same paths
        std::set<std::string> Built, Proven;
        Build::StateRoot Rt;
        std::string Err, Why;
        CHECK(Build::NodeState(*K.Store, N.Node, &Rt, &Err));
        Build::StateReader(*K.Store, Rt).ForEach([&](const Build::StateEntry &E) { Built.insert(E.Path); return true; });
        Build::D3::Prover Pv;
        std::map<std::string, Build::D3::Prover::Seen> Seen;
        CHECK(Pv.State(N.Node, &Seen, Why));
        for (const auto &[Path, S] : Seen) Proven.insert(Path);
        CHECK(Built == Proven);
        return Built; };
    {   // a composition that keeps the folder and removes a file in it
        OJ N; N["LABEL"] = "Keeping"; N["TAKE"][A.NodeCid] = true; N["TAKE"][B.NodeCid] = true; N["FILES"]["saves"]["old.sav"] = nullptr; N["KEEP"]["FILES/saves/"] = { { "NAME", "saves" } };
        CHECK(Node10::Check(N).empty());
        const Build::CommitResult Kc = GivenAsWritten(K, N, {}, std::string());
        CHECK(Files(Kc) == std::set<std::string>({ "a.txt", "b.txt" }));
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, Kc.Node, K.Scratch()));
    }
    {   // a chain: the node that removes, and over it the end that keeps the folder
        OJ R; R["LABEL"] = "Removing"; R["TAKE"][A.NodeCid] = true; R["FILES"]["saves"]["old.sav"] = nullptr;
        const Build::CommitResult Rm = GivenAsWritten(K, R, {}, A.Node);
        OJ E; E["LABEL"] = "End"; E["TAKE"][Rm.NodeCid] = true; E["FILES"]["end.txt"] = OJ::array({ 3u, CidOfText("end") }); E["KEEP"]["FILES/saves/"] = { { "NAME", "saves" } };
        CHECK(Node10::Check(E).empty());
        const Build::CommitResult End = GivenAsWritten(K, E, { { "end.txt", "end" } }, Rm.Node);
        CHECK(Files(Rm) == std::set<std::string>({ "a.txt" }));
        CHECK(Files(End) == std::set<std::string>({ "a.txt", "end.txt" }));
        CHECK(ProvesItsWholeState(Rm.Node) && ProvesItsWholeState(End.Node));
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, Rm.Node, K.Scratch()));
        CHECK(StateIsWhatALaunchShows(*K.Store, K.Dir, End.Node, K.Scratch()));
    }
}

// Edits that would make a launch show other files than any state says are no state, for the builder and for the proof
// alike, each by its own code and each saying which file and why: a file one edit deletes and another edits (the launch
// hides it and then writes it: bytes no node lists); a file listed as null and edited whose first edit does not write
// it whole (the engine's reader drops such a null, so the file below it would show: a Delete an option decides, a
// keyed write, an Overwrite an option decides, an Overwrite that is not the first); a file the node gives and its own
// edit deletes, itself or by a folder above it (its record would make a file no launch shows). In a composition and in
// a node that takes nothing or one node (a commit of such a node is refused). What is a state: a file listed as null
// that its first edit overwrites whole (the launch writes it; the state has no file there), a file with several edits
// of which none deletes, a file beside a deleted folder whose name begins as the folder's. Teeth: any of the three
// rules taken out of the builder or of the proof; the first edit not the one asked; an option's Overwrite taken for a
// whole write; the edits of all files counted as one file's; a folder's name matched as a prefix of letters; a
// null-listed file that its edits write left in a composition's state.
TEST(edits_that_leave_what_a_launch_shows_unsure_are_no_state_for_the_builder_or_the_proof)
{
    TakePkg K("takeedits");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" }, { "cfg.ini", "k=0" } });
    const Build::CommitResult B = K.Folder("B", { { "b.txt", "B" } });
    const OJ Delete = { { "MODE", "Delete" } }, Write = { { "MODE", "Overwrite" }, { "VALUE", "k=1" } }, Key = { { "MODE", "ConfigWrite" }, { "KEY", "k=" }, { "VALUE", "2" } };
    const OJ DeleteByOption = { { "MODE", "Delete" }, { "WHEN", "%clean%==1" } }, WriteByOption = { { "MODE", "Overwrite" }, { "VALUE", "k=1" }, { "WHEN", "%clean%==1" } };
    // the node: a composition of A and B, or a node that takes nothing, with these FILES
    auto Node = [&](bool Composed, const std::vector<std::pair<std::string, OJ>> &Files) {
        OJ N; N["LABEL"] = "Edited";
        if (Composed) { N["TAKE"][A.NodeCid] = true; N["TAKE"][B.NodeCid] = true; }
        for (const auto &[P, V] : Files) N["FILES"][P] = V;
        std::string Why;                                        // (given by address, in this order; written as the tree of them)
        CHECK(Node10::NestNode(N, Why));
        return N; };
    // what the builder and the proof each say of it ("": a state)
    auto Says = [&](const OJ &N, std::string *Built, std::string *Proven, std::set<std::string> *Paths) {
        const std::string File = K.Dir + "/Edited.json";
        Put(File, N.dump());
        Build::StateRoot Rt;
        Built->clear(); Proven->clear(); Paths->clear();
        std::set<std::string> Mine;
        if (Build::NodeState(*K.Store, File, &Rt, Built)) Build::StateReader(*K.Store, Rt).ForEach([&](const Build::StateEntry &E) { Mine.insert(E.Path); return true; });
        Build::D3::Prover Pv;
        std::map<std::string, Build::D3::Prover::Seen> Seen;
        if (Pv.State(File, &Seen, *Proven)) for (const auto &[Path, S] : Seen) Paths->insert(Path);
        CHECK(Mine == *Paths);
        fs::remove(File); };
    auto Refused = [&](const std::vector<std::pair<std::string, OJ>> &Files, const std::string &Why) {
        bool Ok = true;
        for (int Composed = 0; Composed < 2; ++Composed)
        {
            std::string Built, Proven;
            std::set<std::string> Paths;
            Says(Node(Composed != 0, Files), &Built, &Proven, &Paths);
            if (Built.find("Edited.json: " + Why) == std::string::npos || Built.find("not resolved by the builder") == std::string::npos || Proven.find("Edited.json: " + Why) == std::string::npos)
            { std::fprintf(stderr, "    %s: the builder says \"%s\", the proof \"%s\"\n", Composed ? "composed" : "alone", Built.c_str(), Proven.c_str()); Ok = false; }
        }
        return Ok; };
    auto State = [&](bool Composed, const std::vector<std::pair<std::string, OJ>> &Files) {
        std::string Built, Proven;
        std::set<std::string> Paths;
        Says(Node(Composed, Files), &Built, &Proven, &Paths);
        if (!Built.empty() || !Proven.empty()) std::fprintf(stderr, "    %s: the builder says \"%s\", the proof \"%s\"\n", Composed ? "composed" : "alone", Built.c_str(), Proven.c_str());
        CHECK(Built.empty() && Proven.empty());
        return Paths; };
    // (an edit is one key beside its file, "<file>#<ENC>:<unit>" (25.4); A and B stand for two encodings, so that a file has
    // two edits in a given order. A key "<file>#<ENC>" with no unit is a container's contents since 31 December 2026)
    const OJ Own = OJ::array({ 3, CidOfText("own") });
    CHECK(Refused({ { "cfg.ini#A:1", Delete }, { "cfg.ini#B:1", Write } }, "cfg.ini is deleted by one edit and edited by another"));
    CHECK(Refused({ { "cfg.ini#A:1", Write }, { "own.txt", Own }, { "cfg.ini#B:1", Delete } }, "cfg.ini is deleted by one edit and edited by another"));
    CHECK(Refused({ { "cfg.ini", nullptr }, { "cfg.ini#A:1", DeleteByOption } }, "cfg.ini is listed as null and edited, and its first edit does not write it whole"));
    CHECK(Refused({ { "cfg.ini", nullptr }, { "cfg.ini#A:1", Key } }, "cfg.ini is listed as null and edited, and its first edit does not write it whole"));
    CHECK(Refused({ { "cfg.ini", nullptr }, { "cfg.ini#A:1", WriteByOption } }, "cfg.ini is listed as null and edited, and its first edit does not write it whole"));
    CHECK(Refused({ { "cfg.ini", nullptr }, { "cfg.ini#A:1", Key }, { "cfg.ini#B:1", Write } }, "cfg.ini is listed as null and edited, and its first edit does not write it whole"));
    CHECK(Refused({ { "own.txt", Own }, { "own.txt#A:1", Delete } }, "own.txt is given by the node and deleted by its own edit"));
    CHECK(Refused({ { "dir#A:1", Delete }, { "stays.txt", Own }, { "dir/sub/in.txt", Own } }, "dir/sub/in.txt is given by the node and deleted by its own edit"));
    // a file listed as null that its first edit writes whole: the launch writes it, the state has no file there
    CHECK(State(true, { { "cfg.ini", nullptr }, { "cfg.ini#A:1", Write }, { "cfg.ini#B:1", Key } }) == std::set<std::string>({ "a.txt", "b.txt" }));
    CHECK(State(false, { { "own.txt", Own }, { "cfg.ini", nullptr }, { "cfg.ini#A:1", Write }, { "cfg.ini#B:1", Key } }) == std::set<std::string>({ "own.txt" }));
    // each file's edits are its own: one deleted, another written and keyed, a third deleted by option and keyed
    CHECK(State(true, { { "a.txt#A:1", Delete }, { "cfg.ini#A:1", Write }, { "cfg.ini#B:1", Key }, { "b.txt#A:1", DeleteByOption }, { "b.txt#B:1", Key } }) == std::set<std::string>({ "b.txt", "cfg.ini" }));
    CHECK(State(false, { { "own.txt", Own }, { "own.txt#A:1", Write }, { "own.txt#B:1", Key }, { "dir#A:1", Delete }, { "dir2/in.txt", Own }, { "dir.txt", Own } }) == std::set<std::string>({ "dir.txt", "dir2/in.txt", "own.txt" }));
    {   // an edit that is no op at all (a number): no well-formed node for the builder; the proof, which reads a node
        // file as it is, takes it for no edit
        const std::string File = K.Dir + "/Odd.json";
        Put(File, R"({"LABEL":"Odd","FILES":{"own.txt":[3,")" + CidOfText("own") + R"("],"own.txt#A:1":5}})");
        Build::StateRoot Rt;
        std::string Err, Why;
        CHECK(!Build::NodeState(*K.Store, File, &Rt, &Err) && Err.find("not a well-formed gen 10 node") != std::string::npos);
        Build::D3::Prover Pv;
        std::map<std::string, Build::D3::Prover::Seen> Seen;
        CHECK(Pv.State(File, &Seen, Why) && Seen.size() == 1 && Seen.count("own.txt"));
        fs::remove(File);
        // (and a listing that was never a node's, given to the builder as files: the same, no edit)
        OJ Listing; Listing["own.txt"] = Own; Listing["own.txt#A:1"] = OJ::array({ 5, "five" });
        Err.clear();
        CHECK(Build::StateReader(*K.Store, Build::ApplyFiles(*K.Store, nullptr, Listing, &Err)).Count() == 1 && Err.empty());
    }
    {   // and a commit of a node over one node with such edits is refused, by the file and the reason
        OJ N; N["LABEL"] = "Chain edited"; N["TAKE"][A.NodeCid] = true; N["FILES"]["cfg.ini#A:1"] = Delete; N["FILES"]["cfg.ini#B:1"] = Write;
        std::string Err;
        GivenAsWritten(K, N, {}, A.Node, &Err);
        CHECK(Err.find("its file list: cfg.ini is deleted by one edit and edited by another") != std::string::npos && !fs::exists(K.Dir + "/Chain edited.json"));
    }
}

// A state an older builder left in the store is not believed: what a state means has changed since (an edit's Delete is
// a removal now), so states are kept under a new name. Teeth: states kept under the old name.
TEST(what_an_older_builder_left_in_the_store_of_a_node_is_not_believed)
{
    TakePkg K("takeoldkeys");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" }, { "cfg.ini", "k=0" } });
    {   // a node whose edit deletes a file: the older builder's state of it, its parent's, lies under the old name
        OJ N; N["LABEL"] = "Deleting"; N["TAKE"][A.NodeCid] = true; N["FILES"]["cfg.ini#TEXT"] = { { "MODE", "Delete" } };
        Put(K.Dir + "/Deleting.json", N.dump());
        std::string OfA;
        CHECK(K.Store->Get(Build::NodeStateKey(A.NodeCid), &OfA));
        K.Store->Put(Build::KeyOf(Build::KindNode, "nodestate:" + CidOfText(N.dump())), OfA);
        CHECK(K.CidAt(K.Dir + "/Deleting.json", "cfg.ini").empty() && K.CidAt(K.Dir + "/Deleting.json", "a.txt") == CidOfText("A"));
    }
}

// The builder's view of a node (Build::ViewSource: the file system, in process, over the plan's content ops) does not
// show what the node's chain removes: the plan's removals go into the view's mount as a launch's do. With every chain
// laid node by node and with a map standing for it; a file removed down the chain itself, and a file a node gives
// before it takes a chain that removes that path. Teeth: the view's mount made without the plan's removals.
TEST(a_view_of_a_node_does_not_show_what_its_chain_removes)
{
    TakePkg K("takeview");
    const Build::CommitResult A = K.Folder("1.0", { { "keep.txt", "kept" }, { "gone.txt", "gone in the next" }, { "dir/a.txt", "a" }, { "dir/b.txt", "b" } });
    const Build::CommitResult A2 = K.Folder("1.1", { { "keep.txt", "kept" }, { "new.txt", "new" } }, A.Node);
    OJ T; T["."] = true; T[A2.NodeCid] = true;
    const Build::CommitResult P = K.Given("Over", T, { { "gone.txt", "the node's own, before the chain" }, { "own.txt", "the node's own" } });
    for (int Laid = 0; Laid < 2; ++Laid)
    {
        FileSet Chain, Over;
        size_t Maps = 0;
        CHECK(LaunchShows(K.Dir, A2.Node, K.Scratch(), &Chain, Laid != 0, &Maps));
        CHECK((Maps != 0) == !Laid);
        CHECK(Chain == FileSet({ { "keep.txt", "kept" }, { "new.txt", "new" } }));
        CHECK(LaunchShows(K.Dir, P.Node, K.Scratch(), &Over, Laid != 0, &Maps));
        CHECK((Maps != 0) == !Laid);
        CHECK(Over == FileSet({ { "keep.txt", "kept" }, { "new.txt", "new" }, { "own.txt", "the node's own" } }));
    }
}

// A node's removals come before what it gives, whatever the order its FILES are written in: a folder listed as null
// after a file the node gives inside it takes what the parent had there, and the node's file stays. For the builder,
// the proof (its record holds its whole state) and a launch. Teeth: the proof making the removals where they are written.
TEST(a_null_written_after_a_file_under_it_still_comes_first)
{
    TakePkg K("takenullorder");
    const Build::CommitResult A = K.Folder("A", { { "a.txt", "A" }, { "dir/old.txt", "the parent's" } });
    OJ N; N["LABEL"] = "Hand written"; N["TAKE"][A.NodeCid] = true;
    N["FILES"]["dir/a.txt"] = OJ::array({ 3, CidOfText("new") }); N["FILES"]["dir"] = nullptr;
    const Build::CommitResult C = GivenAsWritten(K, N, { { "dir/a.txt", "new" } }, A.Node);
    const FileSet Want = { { "a.txt", "A" }, { "dir/a.txt", "new" } };
    CHECK_EQ(K.CidAt(C.Node, "dir/a.txt"), CidOfText("new"));
    CHECK(K.CidAt(C.Node, "dir/old.txt").empty());
    CHECK(ProofStateIs(C.Node, Want));
    CHECK(ProvesItsWholeState(C.Node));
    CHECK(LaunchShowsTheFolder(K.Dir, C.Node, Want, K.Scratch()));
}

// A repack's parent of each node, and what it refuses before it builds anything (Build::RepackParents, the rule
// `build10 repack --parents --diff-nodes` asks first). A link is the parent of a node with no TAKE, and of a node whose
// TAKE takes that parent whole among others (MechWarrior 4: Point Release 3.0 takes Patch 2.0 whole, itself and a node
// under a condition). A link whose child has a TAKE without the parent whole is refused by name (Rise of Nations:
// its unit was written over a parent its node did not take, and its proof refused it after the build). With
// --diff-nodes a child is not written as a diff from a parent whose state the node files already say cannot resolve
// (Far Cry Instincts: the parent takes a node of another package; 137 s of building before the refusal).
// Teeth: the link taken whatever the child takes; a parent taken into a place counted as taken whole; the look at the
// parent's shape skipped, or made without --diff-nodes; a node missing from the folder, or a refused shape, let by.
TEST(a_repack_says_before_it_builds_which_parent_cannot_be)
{
    const std::string Foreign = CidOfText("a node of another package");
    auto Cid = [](const std::string &Stem) { return CidOfText("node " + Stem); };
    auto Make = [&](const std::string &Stem, const OJ &Node, bool Lists) {
        Build::RepackNode N; N.Stem = Stem; N.Cid = Cid(Stem); N.Node = Node; N.Lists = Lists;
        std::function<void(const OJ &)> Walk = [&](const OJ &V) { if (V.is_object()) for (auto It = V.begin(); It != V.end(); ++It) { if (It.key().rfind("bafk", 0) == 0 && It.key().find('/') == std::string::npos) N.Takes.insert(It.key()); Walk(It.value()); } };
        Walk(Node);
        return N; };
    auto Has = [](const std::string &Err, const std::string &What) { if (Err.find(What) == std::string::npos) std::fprintf(stderr, "    \"%s\" does not say \"%s\"\n", Err.c_str(), What.c_str()); return Err.find(What) != std::string::npos; };
    OJ Pr3; Pr3["LABEL"] = "PR3"; Pr3["TAKE"][Cid("Patch 2.0")] = true; Pr3["TAKE"]["."] = true; Pr3["TAKE"][Cid("Extra")] = { { "WHEN", "%extra%==1" } };
    OJ Bad; Bad["LABEL"] = "Bad"; Bad["TAKE"][Cid("Extra")] = true;
    OJ Placed; Placed["LABEL"] = "Placed"; Placed["TAKE"][Cid("Base")] = "FILES/%GameDir%/x";
    OJ Xbox; Xbox["LABEL"] = "Xbox"; Xbox["TAKE"]["."] = true; Xbox["TAKE"][Foreign] = "FILES/%GameDir%/xemu";
    const std::vector<Build::RepackNode> Ns = { Make("Base", { { "LABEL", "Base" } }, true), Make("Patch 2.0", { { "LABEL", "Patch 2.0" } }, true), Make("PR3", Pr3, true), Make("Extra", { { "LABEL", "Extra" } }, true),
                                                Make("Bad", Bad, false), Make("Placed", Placed, false), Make("Xbox", Xbox, true), Make("Recomp", { { "LABEL", "Recomp" } }, true), Make("Facts", { { "LABEL", "Facts" } }, false) };
    auto Ask = [&](const std::map<std::string, std::string> &Links, bool Diff, std::vector<std::string> *Parent) { std::string Err; std::vector<std::string> P; const bool Ok = Build::RepackParents(Ns, Links, Diff, Parent ? Parent : &P, &Err); CHECK(Ok == Err.empty()); return Err; };
    std::vector<std::string> P;
    // links that stand; a link to no node of the package, or to the node itself, is none; no link: the one node it names
    CHECK(Ask({ { "Patch 2.0", "Base" }, { "PR3", "Patch 2.0" }, { "Extra", "Nowhere" }, { "Base", "Base" } }, true, &P).empty());
    CHECK(P == std::vector<std::string>({ "", "Base", "Patch 2.0", "", "Extra", "Base", "", "", "" }));
    // a child whose TAKE does not take the linked parent whole
    { const std::string E = Ask({ { "Bad", "Base" } }, false, nullptr); CHECK(Has(E, "the parent given for 'Bad' is 'Base'") && Has(E, "it takes 'Extra' whole")); }
    { const std::string E = Ask({ { "Placed", "Base" } }, false, nullptr); CHECK(Has(E, "the parent given for 'Placed' is 'Base'") && Has(E, "it takes 'Base', not whole")); }
    { const std::string E = Ask({ { "PR3", "Extra" } }, false, nullptr); CHECK(Has(E, "the parent given for 'PR3' is 'Extra'") && Has(E, "it takes 'Patch 2.0' whole, itself, 'Extra', not whole")); }
    // a node that will be written as a diff from a parent whose state cannot resolve: said with --diff-nodes only (the
    // unit of a node that is not rewritten needs no state of its parent), and only of a node that will be rewritten
    { const std::string E = Ask({ { "Recomp", "Xbox" } }, true, nullptr); CHECK(Has(E, "'Recomp' would be written as a diff from its parent 'Xbox'") && Has(E, "'Xbox' takes " + Foreign + ", which is not a node of the package's folder") && Has(E, "Nothing was built")); }
    CHECK(Ask({ { "Recomp", "Xbox" } }, false, nullptr).empty());
    CHECK(Ask({ { "Facts", "Xbox" } }, true, nullptr).empty());
    {   // (nor of a node that keeps its own TAKE, the parent whole in it: it is not rewritten)
        OJ Keeps; Keeps["LABEL"] = "Keeps"; Keeps["TAKE"][Cid("Xbox")] = true; Keeps["TAKE"]["."] = true;
        std::vector<Build::RepackNode> Ms = Ns;
        Ms.push_back(Make("Keeps", Keeps, true));
        std::string Err; std::vector<std::string> Pp;
        CHECK(Build::RepackParents(Ms, { { "Keeps", "Xbox" } }, true, &Pp, &Err) && Pp.back() == "Xbox");
    }
    {   // nodes that take each other in a ring are the repack's to refuse, after this: the look comes back from them
        OJ One; One["LABEL"] = "One"; One["TAKE"][Cid("Two")] = true; OJ Two; Two["LABEL"] = "Two"; Two["TAKE"][Cid("One")] = true;
        const std::vector<Build::RepackNode> Ms = { Make("One", One, true), Make("Two", Two, true), Make("Child", { { "LABEL", "Child" } }, true) };
        std::string Err; std::vector<std::string> Pp;
        CHECK(Build::RepackParents(Ms, { { "Child", "One" } }, true, &Pp, &Err));
    }
    // the same by the shapes NodeState refuses, wherever in the parent's composition: a condition (in a node the parent
    // takes), a part, an address taken on its own, a node at several places, a node that is no gen 10 node
    auto Over = [&](const OJ &Parent, const OJ *Inner = nullptr) {
        std::vector<Build::RepackNode> Ms = { Make("Base", { { "LABEL", "Base" } }, true), Make("Parent", Parent, true), Make("Child", { { "LABEL", "Child" } }, true) };
        if (Inner) Ms.push_back(Make("Inner", *Inner, true));
        std::string Err; std::vector<std::string> Pp;
        Build::RepackParents(Ms, { { "Child", "Parent" } }, true, &Pp, &Err);
        return Err; };
    { OJ Inner; Inner["LABEL"] = "Inner"; Inner["WHEN"]["%o%==1"]["TAKE"][Cid("Base")] = true; OJ Par; Par["LABEL"] = "Parent"; Par["TAKE"][Cid("Base")] = true; Par["TAKE"][Cid("Inner")] = true;
      CHECK(Has(Over(Par, &Inner), "'Child' would be written as a diff from its parent 'Parent', whose state does not resolve: 'Inner': what it holds under a condition (WHEN)")); }
    { OJ Par; Par["LABEL"] = "Parent"; Par["INTO"] = OJ::array({ Cid("Base") }); CHECK(Has(Over(Par), "'Parent': a part (INTO)")); }
    { OJ Par; Par["LABEL"] = "Parent"; Par["TAKE"][Cid("Base") + "/FILES/a.txt"] = "FILES/b.txt"; CHECK(Has(Over(Par), "'Parent': it takes an address of " + Cid("Base"))); }
    { OJ Par; Par["LABEL"] = "Parent"; Par["TAKE"][Cid("Base")] = OJ::array({ "FILES/one", "FILES/two" }); CHECK(Has(Over(Par), "'Parent': it takes " + Cid("Base") + " at several places")); }
    { OJ Par; Par["LABEL"] = "Parent"; Par["TAKE"][Cid("Base")] = 5; CHECK(Has(Over(Par), "'Parent' is not a well-formed gen 10 node")); }
    { OJ Par; Par["LABEL"] = "Parent"; Par["TAKE"][Cid("Base")] = true; Par["TAKE"]["."] = true; CHECK(Over(Par).empty()); }
}
