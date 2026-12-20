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
#include <zstd.h>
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
        if (Name == "TREE.txt.zst")
        {   // (the table, compressed: given back as the text, first, by the name a reader asks for)
            const std::string &C = Out.back().Data;
            std::string T(ZSTD_getFrameContentSize(C.data(), C.size()), '\0');
            T.resize(ZSTD_decompress(T.data(), T.size(), C.data(), C.size()));
            Out.back() = { "TREE.txt", Build::Crc32(0, T.data(), T.size()), T };
        }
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
        CHECK(Addr.size() == 7);                             // (six small files, each a range of the one solid stream)
        CHECK(std::is_sorted(Addr.begin(), Addr.end()));
        CHECK(Ms[0].Data.find("\nnew\t#solid\t") != std::string::npos && std::count(Ms[0].Data.begin(), Ms[0].Data.end(), '\n') == 8);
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
        zip_file_set_mtime(Z, static_cast<zip_uint64_t>(I), 1700000000, 0);   // (a fixed time: two builds' zips differ only where their members do)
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
    CHECK(Tree.find("\nenc\tZIP\tZIP\t") != std::string::npos);
    CHECK(Tree.find("\ncoded\tgame.pk3\t") != std::string::npos);
    CHECK(Tree.find("\npieces\tgame.pk3#ZIP\t") != std::string::npos);
    CHECK(Tree.find("\nrange\tgame.pk3#ZIP:data/level3.txt\t") != std::string::npos);
    CHECK(Tree.find("\nrange\tgame.pk3#ZIP:maps/a%23b.txt\t") != std::string::npos);
    CHECK(Tree.find("zcopy.pk3") == std::string::npos);
    // the engine makes the zip back, bit for bit, from what the unit holds
    const std::string ZipCid = nlohmann::ordered_json::parse(Read(Res.Node))["FILES"]["game.pk3"][1].get<std::string>();
    std::string CErr;
    std::map<std::string, int> State;
    for (const auto &P : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) State[P.Cid] = std::max(State[P.Cid], P.State);
    CHECK(CErr.empty());
    CHECK(State.count(ZipCid) && State[ZipCid] == 1);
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
    CHECK(Is && *Is == V({ { "disk1/data1.hdr", "*/data1.hdr" } }));
    const auto Bx = Build::SideCandidates("BXF", "chr/c1000.tpfbdt.patch");
    CHECK(Bx && *Bx == V({ { "chr/c1000.tpfbhd.patch" } }));
    const auto Bi = Build::SideCandidates("BIFFKEY", "data/AREA.BIF");                 // (any case: the rule's own)
    CHECK(Bi && *Bi == V({ { "chitin.key", "data/chitin.key", "*.key", "data/*.key" } }));   // ../../ is above the root
    const auto Zs = Build::SideCandidates("ZSTDDICT", "romfs.bin#ROMFS:Model/a.bfres.zs");
    CHECK(Zs && Zs->size() == 1 && (*Zs)[0].size() == 9 && (*Zs)[0][0] == "Pack/ZsDic.pack.zs#ZSTD#SARC:zs.zsdic");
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

// Every CID the node's FILES name, made by the package's storage and checked by the engine's own cache
bool EngineMakesEveryFile(const std::string &Node, const std::string &Pkg, const std::string &Cache)
{
    std::string CErr;
    std::map<std::string, int> State;
    for (const auto &X : CidCache::Folder(Pkg, Cache, &CErr, true)) State[X.Cid] = std::max(State[X.Cid], X.State);
    if (!CErr.empty()) return false;
    for (const auto &[Path, V] : nlohmann::ordered_json::parse(Read(Node))["FILES"].items())
        if (V.is_array() && V.size() > 1 && V[1].is_string() && !(State.count(V[1].get<std::string>()) && State[V[1].get<std::string>()] == 1))
            return false;
    return true;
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
    const size_t Coded = Tree.find("\ncoded\tchr/c1000.tpfbdt\t");
    CHECK(Coded != std::string::npos && Tree.substr(Coded, Tree.find('\n', Coded + 1) - Coded).ends_with("," + HBhd.Cid));
    // the pack read in place with its index: its members' lines written (ranges of it, named by the index), no open
    // line left for a reader to list and hash again; its encoding declared before the lines
    CHECK(Tree.find("\nopen\t") == std::string::npos);
    CHECK(Tree.find("\nenc\tXCOMPCK\t") != std::string::npos);
    CHECK(Tree.find("\nrange\tunits/XCOM.PCK#XCOMPCK:") != std::string::npos && Tree.find("\t" + HPck.Cid + "\t") != std::string::npos);
    CHECK(Tree.find("\nenc\tXCOMPCK\t") < std::min(Tree.find("\ncoded\t"), Tree.find("\nnew\t")));   // (declarations first)
    (void)HTab;
    {   // every member line made by the engine from the unit alone (a range off by a byte makes another CID: refused)
        std::set<std::string> Want;
        for (size_t At = Tree.find("\nrange\tunits/XCOM.PCK#XCOMPCK:"); At != std::string::npos; At = Tree.find("\nrange\tunits/XCOM.PCK#XCOMPCK:", At + 1))
        {
            size_t F = At + 1;
            for (int K = 0; K < 3; ++K) F = Tree.find('\t', F) + 1;
            Want.insert(Tree.substr(F, Tree.find('\t', F) - F));
        }
        CHECK(Want.size() > 100);
        std::string CErr;
        std::set<std::string> Made;
        for (const auto &X : CidCache::Folder(R + "/pkg", R + "/cache3", &CErr, true)) if (X.State == 1) Made.insert(X.Cid);
        for (const std::string &C : Want) CHECK(Made.count(C) == 1);
    }
    CHECK(Tree.find("\nrange\tchr/c1000.tpfbdt#BXF:") != std::string::npos);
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
    const size_t C1 = Tree.find("\ncoded\tModel/a.bfres.zs\t");
    CHECK(C1 != std::string::npos && Tree.find("\tZSTDDICT\t", C1) < Tree.find('\n', C1 + 1) && Tree.substr(C1, Tree.find('\n', C1 + 1) - C1).ends_with("," + HDict.Cid));
    const size_t C0 = Tree.find("\ncoded\tPack/ZsDic.pack.zs\t");
    CHECK(C0 != std::string::npos && Tree.find("\tZSTD\t", C0) < Tree.find('\n', C0 + 1));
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
    const size_t C2 = Tree2.find("\ncoded\tModel/a.bfres.zs\t");
    CHECK(C2 != std::string::npos && Tree2.substr(C2, Tree2.find('\n', C2 + 1) - C2).ends_with("," + HDict.Cid));
    CHECK(Tree2.find("ZsDic.pack.zs") == std::string::npos);   // (nothing of the provider made twice)
    CHECK(EngineMakesEveryFile(Res2.Node, R + "/pkg", R + "/cache3"));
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
    // the proof: a rebuild must hash to the container's CID
    const auto D = Build::Detect(U8(Zip), Zip.size(), "z.zip");
    Build::Decoded Out;
    std::string E;
    const std::string ZipCid = Build::HashBytes(U8(Zip), Zip.size(), 1).Cid;
    CHECK(!D.Ok.empty() && Build::DecodeProven(D.Ok[0], U8(Zip), Zip.size(), ZipCid, R, &Out, &E));
    std::string Other2 = Zip; Other2[Other2.size() / 2] ^= 1;
    const std::string WrongCid = Build::HashBytes(U8(Other2), Other2.size(), 1).Cid;
    CHECK(!D.Ok.empty() && !Build::DecodeProven(D.Ok[0], U8(Zip), Zip.size(), WrongCid, R, &Out, &E) && E.find("made other bytes") != std::string::npos);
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
    CHECK(Res1.Opened == 1 && Tree.find("BIFFKEY") == std::string::npos && Tree.find("\nrange\tdata/AREA.BIF#BIFF:") != std::string::npos);
    // the same key in data/ is the BIF's side input
    Put(R + "/src2/data/AREA.BIF", Bif);
    Put(R + "/src2/data/chitin.key", MakeKey(static_cast<uint32_t>(Bif.size()), Res.size()));
    Build::CommitResult Res2;
    CHECK(Build::CommitFolder(R + "/src2", R + "/pkg2", "Wild", Store.get(), &Res2, &Err, O));
    const auto Ms2 = Members(Read(Res2.Unit));
    const std::string Tree2 = Ms2.empty() ? std::string() : Ms2[0].Data;
    CHECK(Tree2.find("\nrange\tdata/AREA.BIF#BIFFKEY:") != std::string::npos && Tree2.find("\nenc\tBIFFKEY\t") != std::string::npos);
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
    CHECK(Tree.find("\nrange\tPack/ZsDic.pack.zs#ZSTD:data#SARC:zs.zsdic\t" + std::to_string(Dict.size()) + "\t" + DictCid) != std::string::npos);
    CHECK(EngineMakesEveryFile(Res2.Node, R + "/pkg", R + "/cache2"));
    fs::remove_all(R);
}

// A repack: a package whose storage keeps a zip whole (a plain file) becomes one whose zip is decoded, the node byte
// for byte the same. Teeth: a node rewritten; a file it names left unmade; the zip kept whole; a WHEN subtree's file
// at the same address as another missed.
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
    N["FILES"] = { { "%GameDir%/game.pk3", { Zip.size(), CidOf(Zip) } }, { "%GameDir%/game.cfg", { Cfg.size(), CidOf(Cfg) } } };
    N["WHEN"] = { { "wide", { { "FILES", { { "%GameDir%/game.cfg", { Cfg2.size(), CidOf(Cfg2) } } } } } } };
    const std::string NodeBytes = N.dump(1);                // (indented: not what the canonical dump would write)
    Put(R + "/old/Game 1.0.json", NodeBytes);
    std::string OErr;
    auto Src = Build::StoredSource::Open(N, { R + "/old" }, R + "/cache", R + "/scratch", "Game 1.0", &OErr);
    CHECK(Src != nullptr && OErr.empty() && Zip.size() > 4096);
    if (!Src) { fs::remove_all(R); return; }
    std::vector<Build::SourceEntry> L;
    CHECK(Src->List(&L, nullptr) && L.size() == 3);
    CHECK(std::any_of(L.begin(), L.end(), [](const Build::SourceEntry &E) { return E.Path == "%WHEN1%/%GameDir%/game.cfg"; }));
    auto Store = Build::Table::Open(R + "/store");
    Build::CommitResult Res;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache"; O.NodeBytes = NodeBytes;
    CHECK(Build::Commit(*Src, R + "/new", "Game 1.0", Store.get(), &Res, &Err, O));
    CHECK(Err.empty() && Res.Decoded == 1 && Res.Members == Files.size());
    CHECK(Read(R + "/new/Game 1.0.json") == NodeBytes);
    {   // a node file named with a leading dot keeps its name (".NET Runtime 10.0.14 (Linux x64).json")
        auto Dot = Build::StoredSource::Open(N, { R + "/old" }, R + "/cache", R + "/scratch6", ".Game", nullptr);
        Build::CommitResult Rd;
        std::string Ed;
        CHECK(Dot && Build::Commit(*Dot, R + "/newdot", ".Game", Store.get(), &Rd, &Ed, O) && fs::exists(R + "/newdot/.Game.json"));
        CHECK(fs::exists(R + "/newdot/Game.vgtz") && EngineMakesEveryFile(R + "/newdot/.Game.json", R + "/newdot", R + "/cachedot"));   // (a unit the engine's cache sees)
    }
    CHECK(EngineMakesEveryFile(R + "/new/Game 1.0.json", R + "/new", R + "/cache2"));
    std::string WhenCfg;
    { std::string CErr; for (const auto &X : CidCache::Folder(R + "/new", R + "/cache2", &CErr, true)) if (X.Cid == CidOf(Cfg2) && X.State == 1) WhenCfg = X.Cid; }
    CHECK(!WhenCfg.empty());
    // the same files again into another package: every one known by its recipe, nothing read
    {
        auto Again = Build::StoredSource::Open(N, { R + "/old" }, R + "/cache", R + "/scratch3", "Game 1.0", nullptr);
        Build::CommitResult Res3;
        CHECK(Again && Build::Commit(*Again, R + "/new2", "Game 1.0", Store.get(), &Res3, &Err, O) && Res3.KnownByRecipe == 3);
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

// Teeth: a zip with stored members kept whole (its stored members are ranges of the archive, not of its content); a
// stored member stored twice (in the content's in-between bytes and again as a file); a stored member with the same
// bytes as a deflated one made by a range line the content is assembled from (a ring the engine cannot follow).
TEST(a_zip_with_stored_members_is_decoded_and_they_are_ranges_of_it)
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
    // the stored image: a range of the jar, no bytes of its own
    CHECK(Tree.find("\npieces\tlib.jar#ZIP:art/logo.png\t" + std::to_string(Png.size()) + "\t" + CidOf(Png) + "\t-\t" + CidOf(Jar) + " ") != std::string::npos);
    CHECK(Tree.find("\nnew\tlib.jar#ZIP:art/logo.png\t") == std::string::npos);
    // the duplicate: stored once as a file (its deflated copy's), no range line
    CHECK(Tree.find("\tlib.jar#ZIP:x/dup.bin\t") == std::string::npos || Tree.find("\npieces\tlib.jar#ZIP:x/dup.bin\t") == std::string::npos);
    CHECK(Tree.find("\nrange\tlib.jar#ZIP:y/dup.bin\t") != std::string::npos || Tree.find("\nrange\tlib.jar#ZIP:x/dup.bin\t") != std::string::npos);
    CHECK(EngineMakesEveryFile(Res.Node, R + "/pkg", R + "/cache2"));
    { std::string CErr; std::map<std::string, int> St; for (const auto &X : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) St[X.Cid] = std::max(St[X.Cid], X.State);
      CHECK(St[CidOf(Png)] == 1 && St[CidOf(Dup)] == 1 && St[CidOf(Cls)] == 1); }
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
    // the second build: its gap file patched over the first's, the pieces line naming it
    const size_t G = Tree.find("\tgame.pk3#ZIP#gap\t");
    CHECK(G != std::string::npos);
    // (with the parent's anchor at hand the gap file is a range of the version's stream, which is patched over the anchor)
    // (with the parent's anchor at hand, decision 27: the gap file is a sparse partial file, copies of the parent's
    // anchor and new bytes)
    CHECK(G != std::string::npos && Tree.rfind('\n', G) != std::string::npos && Tree.compare(Tree.rfind('\n', G) + 1, 6, "pieces") == 0);
    CHECK(G != std::string::npos && Tree.find("\t@", G) != std::string::npos);
    const size_t P = Tree.find("\npieces\tgame.pk3#ZIP\t");
    CHECK(P != std::string::npos);
    if (P != std::string::npos)
    {
        const std::string Line = Tree.substr(P + 1, Tree.find('\n', P + 1) - P - 1);
        CHECK(Line.find("\t-\t") != std::string::npos);                               // no add of its own
        CHECK(Line.find("new ") == std::string::npos);
    }
    // (the headers of 3000 members, about 400 KB: patched, one member's changes; the new member's own bytes tiny)
    size_t PatchBytes = 0, AddBytes = 0;
    for (const auto &M : Ms) { if (M.Name.rfind("patch/", 0) == 0) PatchBytes += M.Data.size(); if (M.Name.rfind("add/", 0) == 0) AddBytes += M.Data.size(); }
    CHECK(PatchBytes + AddBytes < 40000);                        // (the version's new bytes: the gap's, the record's, the member's; the gap alone stored again is 400 KB)
    // the zip's record a file of its own too: the coded line names it, patched over the last build's, no rec member
    CHECK(Tree.find("\tgame.pk3#ZIP#rec\t") != std::string::npos);
    for (const auto &M : Ms) CHECK(M.Name.rfind("rec/", 0) != 0);

    std::set<std::string> Need;
    for (int V = 0; V < 2; ++V)
        for (const auto &[K, Vv] : nlohmann::ordered_json::parse(Read(R + "/pkg/Build " + std::to_string(V) + ".json"))["FILES"].items())
            if (Vv.is_array()) Need.insert(Vv[1].get<std::string>());
    std::string CErr;
    std::set<std::string> Made;
    for (const auto &X : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) if (X.State == 1) Made.insert(X.Cid);
    CHECK(CErr.empty());
    for (const std::string &C : Need) CHECK(Made.count(C) == 1);
    fs::remove_all(R);
}

// Teeth: one frame size for every file (all 256 KiB: 5% more storage for files read whole; all 8 MiB: a game seeking
// in a container kept whole decodes 8 MiB per read): the frame counts of the two adds below differ, or this fails.
TEST(files_read_whole_get_big_frames_and_containers_kept_whole_small_ones)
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
    auto FramesOf = [&](const std::string &Bytes) {
        const std::string Cid = Cid::OfContent([&, At = size_t(0)](char *B, size_t N) mutable { const size_t K = std::min(N, Bytes.size() - At); std::memcpy(B, Bytes.data() + At, K); At += K; return K; });
        for (const auto &M : Ms)
            if (M.Name == "add/" + Cid + ".zst" && M.Data.size() >= 9)
            { const auto *P = reinterpret_cast<const unsigned char *>(M.Data.data() + M.Data.size() - 9); return uint32_t(P[0]) | uint32_t(P[1]) << 8 | uint32_t(P[2]) << 16 | uint32_t(P[3]) << 24; }
        return 0u;
    };
    CHECK(FramesOf(Text) == 2);                                   // 9 MiB in 8 MiB frames
    CHECK(FramesOf(Broken) == 37);                                // 9 MiB + 4 in 256 KiB frames
    std::string CErr;
    std::set<std::string> Made;
    for (const auto &X : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) if (X.State == 1) Made.insert(X.Cid);
    CHECK(CErr.empty());
    for (const auto &[K, V] : nlohmann::ordered_json::parse(Read(Res.Node))["FILES"].items()) if (V.is_array()) CHECK(Made.count(V[1].get<std::string>()) == 1);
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
    for (const auto &[K, V] : Small) { std::string B = V; B[1234] ^= 0x55; Small1["moved/" + K.substr(5)] = B; }
    for (const auto &[K, V] : Zipped) { std::string B = V; B[4321] ^= 0x33; Zipped1["renamed_" + K] = B; }
    const auto V1 = Commit("v1", Small1, Zipped1, V0.Node);
    CHECK(V1.UnitBytes < 60000);                                   // (2 MB of renamed, changed files: found in the anchor)
    const auto Ms = Members(Read(V1.Unit));
    const std::string Tree = Ms.empty() ? std::string() : Ms[0].Data;
    // decision 27: the changed files are sparse partial files, copies of the parent's anchor ("@<node> a..b") and new
    // bytes (ranges of the version's one new-bytes file, "#new"); no stream of them is stored
    const size_t A = Tree.find("\npieces\tmoved/");
    CHECK(A != std::string::npos && Tree.find("\t@", A) != std::string::npos && Tree.find(", @", A) != std::string::npos);
    CHECK(Tree.find("\t#anchor\t") == std::string::npos);
    std::string CErr;
    std::set<std::string> Made;
    for (const auto &X : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) if (X.State == 1) Made.insert(X.Cid);
    CHECK(CErr.empty());
    for (const char *L : { "v0", "v1" })
        for (const auto &[K, Vv] : nlohmann::ordered_json::parse(Read(R + "/pkg/" + std::string(L) + ".json"))["FILES"].items())
            if (Vv.is_array()) CHECK(Made.count(Vv[1].get<std::string>()) == 1);
    if (Was) ::setenv("VIDYAGODFS_SCRATCH", WasV.c_str(), 1); else ::unsetenv("VIDYAGODFS_SCRATCH");
    fs::remove_all(R);
}

#include "cidstore.h"
#include "progress.h"

// Teeth (DECISION 27: "the cumulative from 1 to delta N flatten exactly like our old opaque deltas, thus buying infinite
// depth with no speed cost"): a file changed by a byte in each of 120 versions is read from one list of the pieces that
// hold its bytes (about two per version), not through 120 nested layers; a reader that nests (a piece of a composed file
// kept whole) reads it through three parts deep down, and this fails. Its bytes are the last version's.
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
    std::set<std::string> Missing;
    std::vector<std::string> Said;
    double Tick = 0;
    nlohmann::json Rs;
    {
        Progress Pr("cids recipes", { "index", "gather", "check", "write" }, [&](const std::string &L) { Said.push_back(L); }, [&] { return Tick += 1; }, 0);
        Rs = CidCache::Recipes({ R + "/pkg" }, { LastCid }, R + "/cache2", Missing, true, &Pr);
    }
    CHECK(Missing.empty() && Rs.is_object());
    int64_t Gathered = 0;                                         // (how many files the engine walked to find them)
    for (const std::string &L : Said) { const nlohmann::json J = nlohmann::json::parse(L, nullptr, false); if (J.is_object() && J.value("phase", std::string()) == "gather") Gathered = std::max<int64_t>(Gathered, J.value("done", int64_t(0))); }
    CHECK(Gathered > 0 && Gathered < N + 60);                     // (not every version's 31 files: a walk of the history)
    // the work in the delta (its flat lines): the file's recipes name only stored files, about one a version; no node's
    // anchor is joined (which would bring every version's files in)
    CHECK(Rs.size() < static_cast<size_t>(N) + 10);
    bool Joined = false;
    for (auto It = Rs.begin(); It != Rs.end(); ++It) if (It.key()[0] == '@' || It.value().value("kind", std::string()) == "join") Joined = true;
    CHECK(!Joined);
    std::map<std::string, cidstore::Recipe> M;
    for (auto It = Rs.begin(); It != Rs.end(); ++It) { cidstore::Recipe X; std::string E; if (cidstore::ParseRecipe(It.value(), X, E)) M[It.key()] = std::move(X); }
    cidstore::Store St(std::move(M));
    std::string Err;
    const size_t Parts = St.PartsOf(LastCid, Err);
    CHECK(Parts > N && Parts < 3 * N);                            // (two leaves a version: a copy, a new byte)
    auto B = St.get(LastCid, Err);
    std::string Got(Big.size(), '\0');
    CHECK(B && B->size() == Big.size() && B->preadAll(Got.data(), Got.size(), 0) && Got == Big);
    fs::remove_all(R);
}
