// A node's state (spec 29, section 5): a Prolly tree in the content store. Every entry found again; two states that
// differ in a few paths share every chunk but a few; a diff that skips shared chunks finds exactly what changed; a
// state is the same tree however it was reached; and a child commit lists only what its build changed, yet resolves
// to exactly the folder.
#include "vgtest.h"
#include "cid.h"
#include "cidcache.h"
#include "commit.h"
#include "hasher.h"
#include "node10.h"
#include "resolve.h"
#include "state.h"
#include "store.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::string Root(const char *Name)
{
    const std::string D = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") + "/vg_state_" + Name + "_" + std::to_string(::getpid());
    fs::remove_all(D);
    fs::create_directories(D);
    return D;
}

std::string Cid1(uint32_t I)                                  // a real content CID per index
{
    const std::string S = std::to_string(I);
    size_t At = 0;
    return Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, S.size() - At); std::memcpy(B, S.data() + At, K); At += K; return K; });
}

Build::StateEntry FileE(const std::string &P, uint32_t I) { Build::StateEntry E; E.Path = P; E.K = Build::StateEntry::File; E.Size = I; E.Cid = Cid1(I); return E; }

std::string PathOf(uint32_t I) { char B[64]; std::snprintf(B, sizeof B, "dir%03u/file%06u.dat", I % 97, I); return B; }

Build::StateRoot BuildOf(Build::Table &S, const std::map<std::string, Build::StateEntry> &M)
{
    Build::StateBuilder B(S);
    for (const auto &[P, E] : M) B.Add(E);
    return B.Finish();
}

void Put(const std::string &Path, const std::string &Bytes) { fs::create_directories(fs::path(Path).parent_path()); std::ofstream(Path, std::ios::binary) << Bytes; }
std::string Read(const std::string &P) { std::ifstream I(P, std::ios::binary); return std::string(std::istreambuf_iterator<char>(I), {}); }

} // namespace

// Teeth: a chunk boundary rule that depends on more than the path, a reader that picks the wrong child, a count that
// loses a level, or an empty state with no root: entries go missing or the count is off.
TEST(state_finds_every_entry_at_every_size)
{
    const std::string R = Root("sizes");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    for (uint32_t N : { 0u, 1u, 63u, 64u, 1000u, 50000u })
    {
        std::map<std::string, Build::StateEntry> M;
        for (uint32_t I = 0; I < N; ++I) M[PathOf(I)] = FileE(PathOf(I), I);
        const Build::StateRoot Rt = BuildOf(*S, M);
        Build::StateReader Rd(*S, Rt);
        CHECK(Rd.Ok());
        CHECK(Rd.Count() == N);
        size_t Seen = 0; bool InOrder = true; std::string Last;
        Rd.ForEach([&](const Build::StateEntry &E) { if (Seen && !(Last < E.Path)) InOrder = false; Last = E.Path; ++Seen; return true; });
        CHECK(Seen == N);
        CHECK(InOrder);
        for (uint32_t I = 0; I < N; I += std::max(1u, N / 300))
        {
            Build::StateEntry E;
            CHECK(Rd.Get(PathOf(I), &E) && E == M[PathOf(I)]);
        }
        Build::StateEntry E;
        CHECK(!Rd.Get("dir000/nope", &E));
        if (N >= 1000)
        {
            size_t Under = 0;
            Rd.ForEachFrom("dir005/", [&](const Build::StateEntry &X) { CHECK(X.Path.rfind("dir005/", 0) == 0); ++Under; return true; });
            CHECK(Under == N / 97 + (N % 97 > 5 ? 1 : 0));
        }
    }
    fs::remove_all(R);
}

// Teeth: chunk boundaries that shift for a changed value, or a diff that reads (or skips) the wrong chunks, show as
// too many unshared leaves or a diff that is not exactly the edits.
TEST(state_diff_finds_exactly_the_edits_and_shares_the_rest)
{
    const std::string R = Root("diff");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    std::map<std::string, Build::StateEntry> A;
    for (uint32_t I = 0; I < 20000; ++I) A[PathOf(I)] = FileE(PathOf(I), I);
    std::map<std::string, Build::StateEntry> B = A;
    B.erase(PathOf(0)); B.erase(PathOf(19999)); B.erase(PathOf(7777));          // first, last, middle removed
    B[PathOf(1234)] = FileE(PathOf(1234), 900001);                             // changed
    B[PathOf(5)].Mode = "755";                                                 // mode changed
    B["aaa/new-first.txt"] = FileE("aaa/new-first.txt", 900002);               // added before everything
    B["zzz/new-last.txt"] = FileE("zzz/new-last.txt", 900003);                 // and after
    B["dir050/file000050.dat-extra"] = FileE("dir050/file000050.dat-extra", 900004);
    const Build::StateRoot Ra = BuildOf(*S, A), Rb = BuildOf(*S, B);

    std::map<std::string, std::pair<bool, bool>> Got;                         // path -> (had old, has new)
    Build::Diff(*S, Ra, Rb, [&](const Build::StateEntry *O, const Build::StateEntry *N) {
        Got[O ? O->Path : N->Path] = { O != nullptr, N != nullptr };
        if (O && N) CHECK(!(*O == *N));
    });
    std::map<std::string, std::pair<bool, bool>> Want;
    for (const auto &[P, E] : A) if (!B.count(P)) Want[P] = { true, false }; else if (!(B.at(P) == E)) Want[P] = { true, true };
    for (const auto &[P, E] : B) if (!A.count(P)) Want[P] = { false, true };
    CHECK(Got == Want);
    CHECK(Want.size() == 8);

    const auto La = Build::StateReader(*S, Ra).Leaves(), Lb = Build::StateReader(*S, Rb).Leaves();
    const std::set<Build::Key> Sa(La.begin(), La.end());
    size_t Fresh = 0;
    for (const auto &K : Lb) if (!Sa.count(K)) ++Fresh;
    CHECK(La.size() > 200);
    CHECK(Fresh <= 2 * Want.size());                          // a few new chunks around each edit, nothing else
    fs::remove_all(R);
}

// Teeth: a state that depends on how it was reached (built whole, or a parent with a diff applied) would give two
// roots for one set of files: then a build's state could never be found by its content.
TEST(a_state_is_the_same_tree_however_it_was_reached)
{
    const std::string R = Root("same");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    std::map<std::string, Build::StateEntry> A, B;
    for (uint32_t I = 0; I < 5000; ++I) A[PathOf(I)] = FileE(PathOf(I), I);
    B = A;
    for (uint32_t I = 0; I < 5000; I += 37) B.erase(PathOf(I));
    for (uint32_t I = 6000; I < 6100; ++I) B[PathOf(I)] = FileE(PathOf(I), I);
    const Build::StateRoot Ra = BuildOf(*S, A), Rb = BuildOf(*S, B);
    const nlohmann::ordered_json D = Build::FilesDiff(*S, Ra, Rb);
    std::string Err;
    const Build::StateRoot Again = Build::ApplyFiles(*S, &Ra, D, &Err);
    CHECK(Err.empty());
    CHECK(Again == Rb);
    CHECK(Build::StateId(Again) == Build::StateId(Rb));
    Build::StateRoot Parsed;
    CHECK(Build::ParseStateId(Build::StateId(Rb), &Parsed) && Parsed == Rb);
    fs::remove_all(R);
}

// Teeth: a child commit that restates unchanged files, misses a removal (no null), stores the parent's bytes again,
// or resolves to anything but the folder: each fails here; the engine's cache must make every CID across both units.
TEST(a_child_commit_lists_only_what_its_build_changed)
{
    const std::string R = Root("child");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    const std::string V1 = R + "/v1", V2 = R + "/v2";
    for (int I = 0; I < 300; ++I) Put(V1 + "/data/f" + std::to_string(I) + ".txt", "content " + std::to_string(I) + "\n");
    Put(V1 + "/game.exe", std::string(600000, 'g'));
    Put(V1 + "/old.cfg", "old\n");
    fs::copy(V1, V2, fs::copy_options::recursive);
    Put(V2 + "/game.exe", std::string(600000, 'h'));            // changed
    fs::remove(V2 + "/old.cfg");                                 // removed
    Put(V2 + "/new.cfg", "new\n");                               // added
    fs::permissions(V2 + "/data/f7.txt", fs::perms::owner_exec, fs::perm_options::add);   // mode only

    Build::CommitResult A, B, Whole;
    std::string Err;
    CHECK(Build::CommitFolder(V1, R + "/pkg", "Game 1.0", S.get(), &A, &Err));
    Build::CommitOptions O; O.Parent = A.Node; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(V2, R + "/pkg", "Game 1.1", S.get(), &B, &Err, O));
    CHECK(Err.empty());
    CHECK(B.Listed == 4);
    CHECK(B.NewFiles == 2);                                      // game.exe's new bytes, new.cfg (f7's bytes are known)
    const auto Node = nlohmann::ordered_json::parse(Read(B.Node));
    CHECK(Node10::Check(Node).empty());
    CHECK(Node["TAKE"].size() == 1 && Node["TAKE"].begin().key() == A.NodeCid);
    CHECK(Node["FILES"]["old.cfg"].is_null());
    CHECK(Node["FILES"]["data/f7.txt"].size() == 3);

    // resolved, the child is exactly the folder: the same state a whole commit of v2 gets
    CHECK(Build::CommitFolder(V2, R + "/whole", "Game 1.1", S.get(), &Whole, &Err));
    Build::StateRoot Rs;
    CHECK(Build::NodeState(*S, B.Node, &Rs, &Err));
    CHECK(Build::StateId(Rs) == Whole.State);
    CHECK(B.State == Whole.State);

    // the engine's cache makes every CID the two nodes name, from the two units
    std::set<std::string> Need;
    for (const char *F : { "Game 1.0.json", "Game 1.1.json" })
        for (const auto &[K, V] : nlohmann::ordered_json::parse(Read(R + "/pkg/" + F))["FILES"].items()) if (V.is_array()) Need.insert(V[1].get<std::string>());
    std::string CErr;
    std::set<std::string> Made;
    for (const auto &P : CidCache::Folder(R + "/pkg", R + "/cache", &CErr, true)) if (P.State == 1) Made.insert(P.Cid);
    for (const std::string &C : Need) CHECK(Made.count(C) == 1);
    fs::remove_all(R);
}

// Teeth: a changed file stored whole when a patch over its parent's version is far smaller, a patch the engine cannot
// make back, or a chain of patches past the read-cost bound: each fails here.
TEST(a_changed_file_is_a_patch_over_its_parent_and_chains_stay_shallow)
{
    const std::string R = Root("zpatch");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    std::string Big(3u << 20, '\0');
    uint32_t X = 7;
    for (auto &C : Big) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); }
    std::string Prev;
    int Patches = 0, Whole = 0;
    for (int V = 0; V < 7; ++V)
    {
        Big[static_cast<size_t>(V) * 100003 + 17] ^= 0x5a;                      // one byte changes each build
        const std::string F = R + "/v" + std::to_string(V);
        Put(F + "/game.dat", Big);
        Put(F + "/readme.txt", "build " + std::to_string(V) + "\n");
        Build::CommitOptions O;
        O.Parent = Prev; O.CacheDir = R + "/cache"; O.MaxDepth = 3;
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "Build " + std::to_string(V), S.get(), &Res, &Err, O));
        CHECK(Err.empty());
        if (V > 0) { if (Res.Patched == 1) ++Patches; else ++Whole; }
        if (V > 0 && Res.Patched == 1) CHECK(Res.UnitBytes < 100000);           // a byte's patch, not 3 MiB again
        Prev = Res.Node;
    }
    CHECK(Patches == 5);                                                          // depths 1 2 3, whole, 1 2... (bound 3)
    CHECK(Whole == 1);
    std::set<std::string> Need;
    for (int V = 0; V < 7; ++V)
        for (const auto &[K, Vv] : nlohmann::ordered_json::parse(Read(R + "/pkg/Build " + std::to_string(V) + ".json"))["FILES"].items())
            if (Vv.is_array()) Need.insert(Vv[1].get<std::string>());
    std::string CErr;
    std::set<std::string> Made;
    for (const auto &P : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) if (P.State == 1) Made.insert(P.Cid);
    for (const std::string &C : Need) CHECK(Made.count(C) == 1);
    fs::remove_all(R);
}

// Teeth: a chunk boundary that hashes the value as well as the path moves when only values change; a tree shape that
// differs (one salt for every level, a single-child top kept) gives another root for the same entries, so a state could
// not be found again by its content on another machine or another build of the app. The root is pinned.
TEST(a_states_shape_depends_on_its_paths_only_and_is_pinned)
{
    const std::string R = Root("shape");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    std::map<std::string, Build::StateEntry> A, B;
    for (uint32_t I = 0; I < 20000; ++I) { A[PathOf(I)] = FileE(PathOf(I), I); B[PathOf(I)] = FileE(PathOf(I), I + 1000000); }
    const auto La = Build::StateReader(*S, BuildOf(*S, A)).Leaves(), Lb = Build::StateReader(*S, BuildOf(*S, B)).Leaves();
    CHECK(La.size() == Lb.size());                                          // every value changed, no boundary moved
    std::map<std::string, Build::StateEntry> M;
    for (uint32_t I = 0; I < 1000; ++I) M[PathOf(I)] = FileE(PathOf(I), I);
    CHECK(Build::StateId(BuildOf(*S, M)) == "state:b4696fcaba184906bb06df999ecda3cab9357f28546dc68568c6ff3b3e64d7e7");
    for (uint32_t N = 1; N <= 300; N += 7)                                  // a lone leaf is its own root, never wrapped
    {
        std::map<std::string, Build::StateEntry> Q;
        for (uint32_t I = 0; I < N; ++I) Q[PathOf(I)] = FileE(PathOf(I), I);
        const Build::StateRoot Rt = BuildOf(*S, Q);
        const auto L = Build::StateReader(*S, Rt).Leaves();
        CHECK(L.size() != 1 || L[0] == Rt);
    }
    fs::remove_all(R);
}

// Teeth: edits applied in the order a node lists them (case folded) rather than by path drop entries; a resolved state
// cached by the file's path rather than its bytes' CID returns a stale state for an edited node.
TEST(applying_files_sorts_them_and_states_are_cached_by_cid)
{
    const std::string R = Root("order");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    const nlohmann::ordered_json F = { { "b.txt", nlohmann::ordered_json::array({ 1, Cid1(1) }) }, { "B.txt", nlohmann::ordered_json::array({ 2, Cid1(2) }) },
                                       { "a.txt", nlohmann::ordered_json::array({ 3, Cid1(3) }) } };
    std::string Err;
    const Build::StateRoot Rt = Build::ApplyFiles(*S, nullptr, F, &Err);
    CHECK(Err.empty());
    CHECK(Build::StateReader(*S, Rt).Count() == 3);
    const std::string Node = R + "/n.json";
    std::ofstream(Node) << R"({"LABEL":"n","FILES":{"a.txt":[1,")" + Cid1(1) + R"("]}})";
    Build::StateRoot One, Two;
    CHECK(Build::NodeState(*S, Node, &One, &Err));
    std::ofstream(Node) << R"({"LABEL":"n","FILES":{"a.txt":[1,")" + Cid1(1) + R"("],"b.txt":[2,")" + Cid1(2) + R"("]}})";
    CHECK(Build::NodeState(*S, Node, &Two, &Err));
    CHECK(!(One == Two));
    CHECK(Build::StateReader(*S, Two).Count() == 2);
    fs::remove_all(R);
}

// Teeth: a Diff that opens the leaves two states share, or a prefix read that walks the children before the prefix,
// costs reads in proportion to the whole state: both are held to a handful here (the store counts its run reads).
TEST(diff_and_prefix_reads_touch_only_what_they_need)
{
    const std::string R = Root("cost");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    std::map<std::string, Build::StateEntry> A;
    for (uint32_t I = 0; I < 50000; ++I) A[PathOf(I)] = FileE(PathOf(I), I);
    auto B = A;
    B[PathOf(25000)] = FileE(PathOf(25000), 999999);
    const Build::StateRoot Ra = BuildOf(*S, A), Rb = BuildOf(*S, B);
    CHECK(S->Flush());                                                        // reads now come from runs
    Build::StateReader Rd(*S, Ra);
    const size_t Leaves = Rd.Leaves().size();
    uint64_t Before = S->RunReads();
    size_t Changes = 0;
    Build::Diff(*S, Ra, Rb, [&](const Build::StateEntry *, const Build::StateEntry *) { ++Changes; });
    const uint64_t DiffReads = S->RunReads() - Before;
    CHECK(Changes == 1);
    // the two leaf lists (all internal chunks, twice) and the one or two leaves that differ, not every leaf
    CHECK(DiffReads < Leaves / 2);
    Before = S->RunReads();
    size_t Under = 0;
    Rd.ForEachFrom("dir096/", [&](const Build::StateEntry &) { ++Under; return true; });
    CHECK(Under > 0);
    CHECK(S->RunReads() - Before < Leaves / 4);                               // dir096/ sorts last: earlier leaves unread
    fs::remove_all(R);
}

// Teeth: a file moved and renamed between builds (no counterpart at its path) stored whole again instead of as a patch
// over the CID it shares its chunks with, or chunk fingerprints that do not survive an insertion.
TEST(a_moved_file_is_patched_over_the_file_it_shares_chunks_with)
{
    const std::string R = Root("moved");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    std::string Data(2u << 20, '\0');
    uint32_t X = 99;
    for (auto &C : Data) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); }
    Put(R + "/v1/data/level1.pak", Data);
    Put(R + "/v1/readme.txt", "1\n");
    std::string Moved = Data;
    Moved.insert(700000, "a few bytes inserted, shifting all that follows");
    Put(R + "/v2/content/levels/first.pak", Moved);
    Put(R + "/v2/readme.txt", "2\n");
    Build::CommitResult A, B;
    std::string Err;
    Build::CommitOptions O; O.CacheDir = R + "/cache";
    CHECK(Build::CommitFolder(R + "/v1", R + "/pkg", "One", S.get(), &A, &Err, O));
    O.Parent = A.Node;
    CHECK(Build::CommitFolder(R + "/v2", R + "/pkg", "Two", S.get(), &B, &Err, O));
    CHECK(Err.empty());
    CHECK(B.Patched == 1);
    CHECK(B.UnitBytes < 100000);
    std::vector<uint64_t> Fa, Fb;
    Build::SampleFingerprints(reinterpret_cast<const unsigned char *>(Data.data()), Cid::PieceBytes, Fa);
    Build::SampleFingerprints(reinterpret_cast<const unsigned char *>(Moved.data()), Cid::PieceBytes, Fb);
    CHECK(Fa == Fb);                                           // the first piece, before the insertion: the same chunks
    std::set<std::string> Made;
    std::string CErr;
    for (const auto &P : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) if (P.State == 1) Made.insert(P.Cid);
    for (const auto &[K, V] : nlohmann::ordered_json::parse(Read(B.Node))["FILES"].items()) if (V.is_array()) CHECK(Made.count(V[1].get<std::string>()) == 1);
    fs::remove_all(R);
}

// Teeth: a patch that is one frame over its whole base (a read of any byte decodes the whole file), a frame given the
// wrong stretch of its base (a frame after an insertion keeps its old place: it finds nothing, the patch loses to the
// whole file), or a seek table the engine reads wrong: the patch is not taken, is not in frames, or does not make the
// file back, and this fails.
TEST(a_big_file_is_patched_frame_by_frame_each_over_its_own_stretch_of_the_base)
{
    const std::string R = Root("seekzpatch");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    std::string Big(80u << 20, '\0');
    uint32_t X = 11;
    for (auto &C : Big) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); }
    std::string Prev, Unit2;
    Build::CommitResult Rs[2];
    for (int V = 0; V < 2; ++V)
    {
        if (V)
        {   // its halves swapped (an archive laid out again: every frame's bytes far from their old place, where the same
            // place in proportion finds nothing), 64 KiB of new bytes between them, a few bytes changed
            std::string Ins(64u << 10, '\0');
            for (auto &C : Ins) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); }
            Big = Big.substr(40u << 20) + Ins + Big.substr(0, 40u << 20);
            for (int K = 0; K < 8; ++K) Big[static_cast<size_t>(K) * 9999991 + 5] ^= 0x33;
        }
        const std::string F = R + "/v" + std::to_string(V);
        Put(F + "/data.pak", Big);
        Build::CommitOptions O;
        O.Parent = Prev; O.CacheDir = R + "/cache";   // (no flat cache: no anchor, the per-file seekable patch this tests)
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "Build " + std::to_string(V), S.get(), &Rs[V], &Err, O));
        CHECK(Err.empty());
        Prev = Rs[V].Node;
        fs::remove_all(F);
    }
    CHECK(Rs[1].Patched == 1);
    CHECK(Rs[1].UnitBytes < (512u << 10));                    // the new 64 KiB, little else
    // the patch member: frames (one per 8 MiB), its table naming different stretches of the base
    const std::string U = Read(Rs[1].Unit);
    const size_t M = U.find("patch/");
    CHECK(M != std::string::npos);
    std::vector<uint64_t> Starts;
    {
        const size_t End = U.find("PK\x01\x02");                // (the zip's directory: the stored members end before it)
        auto Rd = [&](size_t At) { uint64_t V = 0; for (int I = 7; I >= 0; --I) V = V << 8 | static_cast<unsigned char>(U[At + I]); return V; };
        const size_t Foot = End == std::string::npos ? 0 : End - 9;
        const uint32_t Frames = static_cast<uint32_t>(Rd(Foot) & 0xFFFFFFFF);
        CHECK(static_cast<uint32_t>(Rd(Foot + 5) & 0xFFFFFFFF) == 0x8F92EAB3);
        CHECK(Frames == 11);                                   // 80 MiB and 64 KiB in 8 MiB frames
        for (uint32_t K = 0; Frames == 11 && K < Frames; ++K) Starts.push_back(Rd(Foot - size_t(Frames) * 24 + size_t(K) * 24 + 8));
    }
    CHECK(Starts.size() == 11 && Starts.front() > Starts.back());      // (the first frame's bytes are the base's second half)
    std::string CErr;
    std::set<std::string> Made;
    for (const auto &P : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) if (P.State == 1) Made.insert(P.Cid);
    CHECK(CErr.empty());
    for (int V = 0; V < 2; ++V)
        for (const auto &[K, Vv] : nlohmann::ordered_json::parse(Read(R + "/pkg/Build " + std::to_string(V) + ".json"))["FILES"].items())
            if (Vv.is_array()) CHECK(Made.count(Vv[1].get<std::string>()) == 1);
    fs::remove_all(R);
}

// Teeth: the solid stream patched over the last stream only (it holds only the files new in its build: the files
// changed here were last new two builds ago, in an older stream) stores them almost whole, and this fails.
TEST(a_solid_stream_is_patched_over_the_packages_recent_streams_joined)
{
    const std::string R = Root("solidjoin");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    auto Noise = [](size_t N, uint32_t X) { std::string B(N, '\0'); for (auto &C : B) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); } return B; };
    std::map<std::string, std::string> Files;
    for (int I = 0; I < 40; ++I) Files["a/file" + std::to_string(I) + ".dat"] = Noise(20000, 100 + I);
    std::string Prev;
    Build::CommitResult Rs[3];
    for (int V = 0; V < 3; ++V)
    {
        if (V == 1) for (int I = 0; I < 40; ++I) Files["b/file" + std::to_string(I) + ".dat"] = Noise(20000, 900 + I);
        if (V == 2) for (int I = 0; I < 40; ++I) Files["a/file" + std::to_string(I) + ".dat"][777] ^= 0x5A;
        const std::string F = R + "/v" + std::to_string(V);
        for (const auto &[K, B] : Files) Put(F + "/" + K, B);
        Build::CommitOptions O; O.Parent = Prev; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "Build " + std::to_string(V), S.get(), &Rs[V], &Err, O));
        CHECK(Err.empty());
        Prev = Rs[V].Node;
    }
    // build 2's stream: 40 files of 20,000 bytes each changed by a byte, patched over builds 0 and 1's streams joined
    CHECK(Rs[2].UnitBytes < 60000);
    std::string CErr;
    std::set<std::string> Made;
    for (const auto &P : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) if (P.State == 1) Made.insert(P.Cid);
    CHECK(CErr.empty());
    for (int V = 0; V < 3; ++V)
        for (const auto &[K, Vv] : nlohmann::ordered_json::parse(Read(R + "/pkg/Build " + std::to_string(V) + ".json"))["FILES"].items())
            if (Vv.is_array()) CHECK(Made.count(Vv[1].get<std::string>()) == 1);
    fs::remove_all(R);
}

// Teeth (decision 22, "the deltas have to reflect the actual version structure"): a base taken from a sibling branch
// (whatever was built last: v1b over v1a's stream) makes v1b's unit small, and this fails; a base not followed up the
// chain (v2's changed files last new in its grandparent v0) makes v2's unit big, and this fails.
TEST(bases_come_from_a_versions_ancestors_only)
{
    const std::string R = Root("ancestry");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    auto Noise = [](size_t N, uint32_t X) { std::string B(N, '\0'); for (auto &C : B) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); } return B; };
    std::map<std::string, std::string> A, B;
    for (int I = 0; I < 40; ++I) A["a/f" + std::to_string(I) + ".dat"] = Noise(20000, 100 + I);
    for (int I = 0; I < 40; ++I) B["b/f" + std::to_string(I) + ".dat"] = Noise(20000, 900 + I);
    auto Commit = [&](const std::map<std::string, std::string> &Files, const std::string &Label, const std::string &Parent) {
        const std::string F = R + "/src-" + Label;
        for (const auto &[K, V] : Files) Put(F + "/" + K, V);
        Build::CommitOptions O; O.Parent = Parent; O.CacheDir = R + "/cache"; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", Label, S.get(), &Res, &Err, O));
        CHECK(Err.empty());
        return Res;
    };
    auto Join = [](std::map<std::string, std::string> X, const std::map<std::string, std::string> &Y) { for (const auto &[K, V] : Y) X[K] = V; return X; };
    const auto V0 = Commit(A, "v0", "");
    const auto V1a = Commit(Join(A, B), "v1a", V0.Node);
    std::map<std::string, std::string> B2 = B;
    for (auto &[K, V] : B2) V[555] ^= 0x33;
    const auto V1b = Commit(Join(A, B2), "v1b", V0.Node);          // a sibling: v1a's files are not its ancestors'
    CHECK(V1b.UnitBytes > 700000);
    std::map<std::string, std::string> A2 = A;
    for (auto &[K, V] : A2) V[777] ^= 0x5A;
    const auto V2 = Commit(Join(A2, B), "v2", V1a.Node);           // A last new in v0, its grandparent
    CHECK(V2.UnitBytes < 60000);
    std::string CErr;
    std::set<std::string> Made;
    for (const auto &P : CidCache::Folder(R + "/pkg", R + "/cache2", &CErr, true)) if (P.State == 1) Made.insert(P.Cid);
    CHECK(CErr.empty());
    for (const char *L : { "v0", "v1a", "v1b", "v2" })
        for (const auto &[K, Vv] : nlohmann::ordered_json::parse(Read(R + "/pkg/" + L + ".json"))["FILES"].items())
            if (Vv.is_array()) CHECK(Made.count(Vv[1].get<std::string>()) == 1);
    fs::remove_all(R);
}
