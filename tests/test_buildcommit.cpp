// A commit (spec 29, section 4): a folder becomes one gen 10 node and the unit that makes the CIDs nothing made yet.
// The engine's own CID cache, which knows nothing of the builder, must find every file the node names made by the unit
// and checked (made and hashed); a second commit of the same bytes must need no storage at all; and the same folder
// must give the same bytes twice.
#include "vgtest.h"
#include "cid.h"
#include "cidcache.h"
#include "commit.h"
#include "node10.h"
#include "store.h"
#include "source.h"
#include "unit.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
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
        At = Data + Size;
    }
    return Out;
}

} // namespace

// Teeth: a node naming a CID its unit does not make (a skipped line, a wrong add member, a seek table or zip CRC
// off by a byte), an escape missed in an address, a mode, folder or link dropped, or a node not in canonical bytes:
// each fails here, because the engine's cache, not the builder, is the judge.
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
    CHECK(Files["odd/a%23b%3Ac%25d.txt"].is_array());
    CHECK(Files["bin/run.sh"].size() == 3 && Files["bin/run.sh"][2] == "755");
    CHECK(Files["saves"].is_object() && Files["saves"].empty());
    CHECK(Files["data/readme-link"]["LINK"] == "../readme.txt");
    CHECK(Files["data/big.bin"][1] == Cid::OfFile(F + "/data/big.bin"));

    std::set<std::string> Need;
    for (const auto &[K, V] : Files.items()) if (V.is_array()) Need.insert(V[1].get<std::string>());
    std::string CErr;
    const auto Produced = CidCache::Folder(R + "/pkg", R + "/cache", &CErr, true);
    CHECK(CErr.empty());
    std::map<std::string, int> State;
    for (const auto &P : Produced) State[P.Cid] = std::max(State[P.Cid], P.State);
    for (const std::string &C : Need) CHECK(State.count(C) && State[C] == 1);

    // The unit itself, read independently: TREE.txt first, its lines in bytewise address order, every member's CRC.
    const auto Ms = Members(Read(Res.Unit));
    CHECK(!Ms.empty() && Ms[0].Name == "TREE.txt");
    for (const auto &M : Ms) CHECK(Build::Crc32(0, M.Data.data(), M.Data.size()) == M.Crc);
    if (!Ms.empty())
    {
        std::vector<std::string> Addr;
        size_t P = Ms[0].Data.find('\n') + 1;
        CHECK(Ms[0].Data.substr(0, P) == "VGTREE 2\n");
        while (P < Ms[0].Data.size()) { const size_t E = Ms[0].Data.find('\n', P); const std::string L = Ms[0].Data.substr(P, E - P); const size_t T1 = L.find('\t'); Addr.push_back(L.substr(T1 + 1, L.find('\t', T1 + 1) - T1 - 1)); P = E + 1; }
        CHECK(Addr.size() == 6);
        CHECK(std::is_sorted(Addr.begin(), Addr.end()));
    }

    // A second commit of the same bytes: the store knows they are made, so no unit at all.
    Build::CommitResult Again;
    CHECK(Build::CommitFolder(F, R + "/pkg", "Game 1.0 again", Store.get(), &Again, &Err));
    CHECK(Again.Unit.empty());
    CHECK(Again.NewFiles == 0);
    CHECK(!fs::exists(R + "/pkg/Game 1.0 again.vgtz"));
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
    }
    zip_close(Z);
}
}

// Teeth: a container stored whole instead of decoded (its members compressed inside, never deduped or patched), a
// coded line the engine cannot make back, a content whose pieces miss a member or a gap, or a member made by nothing:
// each fails here, the engine's cache (which makes every coded line through the plugin, and hashes it) being the judge.
TEST(a_container_is_decoded_proven_and_its_members_stored_as_files)
{
    const std::string R = Root("decode");
    std::map<std::string, std::string> Files;
    for (int I = 0; I < 6; ++I) Files["data/level" + std::to_string(I) + ".txt"] = std::string(20000 + I * 977, static_cast<char>('a' + I)) + Noise(5000, I);
    Files["readme.txt"] = "hello zip\n";
    fs::create_directories(R + "/src");
    MakeZip(R + "/src/game.pk3", Files);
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
    CHECK(Tree.find("\nenc\tZIP\tZIP\t") != std::string::npos);
    CHECK(Tree.find("\ncoded\tgame.pk3\t") != std::string::npos);
    CHECK(Tree.find("\npieces\tgame.pk3#ZIP\t") != std::string::npos);
    CHECK(Tree.find("\nnew\tgame.pk3#ZIP:data/level3.txt\t") != std::string::npos);
    // the engine makes the zip back, bit for bit, from what the unit holds
    const std::string ZipCid = nlohmann::ordered_json::parse(Read(Res.Node))["FILES"]["game.pk3"][1].get<std::string>();
    std::string CErr;
    std::map<std::string, int> State;
    for (const auto &P : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) State[P.Cid] = std::max(State[P.Cid], P.State);
    CHECK(CErr.empty());
    CHECK(State.count(ZipCid) && State[ZipCid] == 1);
    fs::remove_all(R);
}
