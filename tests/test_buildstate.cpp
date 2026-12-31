// A node's state (spec 29, section 5): a Prolly tree in the content store. Every entry found again; two states that
// differ in a few paths share every chunk but a few; a diff that skips shared chunks finds exactly what changed; a
// state is the same tree however it was reached; and a child commit lists only what its build changed, yet resolves
// to exactly the folder.
#include "vgtest.h"
#include "cid.h"
#include "d3proof.h"
#include "delta3.h"
#include "commit.h"
#include "source.h"
#include "hasher.h"
#include "node10.h"
#include "resolve.h"
#include "state.h"
#include "store.h"

#include <thread>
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

// A node proven from its package folder alone (d3proof.h): every file of its state made through its map, every file it
// lists made through the records alone, each hashed against its CID. The builder is asked nothing.
bool Proven(const std::string &Node)
{
    Build::D3::Prover P;
    std::string Err;
    const bool Ok = P.Node(Node, nullptr, Err);
    if (!Ok) std::fprintf(stderr, "    proof of %s: %s\n", Node.c_str(), Err.c_str());
    return Ok;
}
std::string RecordOf(const std::string &Unit)
{
    delta3::Reader Rd;
    std::string Err;
    const auto R = Rd.record(Unit, Err);
    return R ? delta3::RecordText(*R) : "<" + Err + ">";
}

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
    CHECK(Node["FILES"]["data"]["f7.txt"].size() == 3);

    // resolved, the child is exactly the folder: the same state a whole commit of v2 gets
    CHECK(Build::CommitFolder(V2, R + "/whole", "Game 1.1", S.get(), &Whole, &Err));
    Build::StateRoot Rs;
    CHECK(Build::NodeState(*S, B.Node, &Rs, &Err));
    CHECK(Build::StateId(Rs) == Whole.State);
    CHECK(B.State == Whole.State);

    // both versions are made from the two deltas alone; the child's record has an entry for what changed, a line for
    // what is gone, and f7 (a mode only) is its parent's bytes by path
    CHECK(Proven(A.Node));
    CHECK(Proven(B.Node));
    const std::string Rec = RecordOf(B.Unit);
    CHECK(Rec.find("data/f7.txt\t=\t/data/f7.txt\t0..") != std::string::npos);
    CHECK(Rec.find("new.cfg\t=\tnew\t") != std::string::npos);
    CHECK(Rec.find("\nold.cfg\t-\n") != std::string::npos);                // (gone: the record says so, as the node does)
    CHECK(Rec.find("data/f8.txt") == std::string::npos);
    fs::remove_all(R);
}

// Teeth: a changed file stored whole when its change is a byte, a delta the reader cannot make back, or a file that
// reads through as many steps as it has versions (its located pieces must be final: a few per version): each fails here.
TEST(a_changed_file_costs_its_change_and_reads_in_one_step_however_deep_its_chain)
{
    const std::string R = Root("zpatch");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    std::string Big(3u << 20, '\0');
    uint32_t X = 7;
    for (auto &C : Big) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); }
    std::string Prev, LastUnit, LastCid;
    for (int V = 0; V < 7; ++V)
    {
        Big[static_cast<size_t>(V) * 100003 + 17] ^= 0x5a;                      // one byte changes each build
        const std::string F = R + "/v" + std::to_string(V);
        Put(F + "/game.dat", Big);
        Put(F + "/readme.txt", "build " + std::to_string(V) + "\n");
        Build::CommitOptions O;
        O.Parent = Prev;                                                          // (no flat cache: the parent's anchor is made from the package)
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "Build " + std::to_string(V), S.get(), &Res, &Err, O));
        CHECK(Err.empty());
        if (V > 0) CHECK(Res.UnitBytes < 100000);                                 // a byte's change, not 3 MiB again, at any depth
        CHECK(Proven(Res.Node));
        Prev = Res.Node; LastUnit = Res.Unit; LastCid = Res.NodeCid;
    }
    // the file changed in each of seven versions: its pieces are final (bytes of the versions' new bytes), a few a
    // version, never a chain of seven reads
    std::string LErr;
    delta3::Reader Rd;
    const auto Fm = Rd.flatten(LastUnit, LErr, LastCid);
    CHECK(Fm != nullptr);
    std::vector<delta3::Reader::FlatPartInfo> Ps;
    if (Fm) { CHECK(Rd.flatParts(Fm, "game.dat", Ps)); CHECK(Ps.size() >= 7 && Ps.size() <= 40); }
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
// A null on a folder removes the folder's files the base holds (gen 10 25.3: what the node removes from what its parents
// gave), and a file the node adds inside it stays; a file beside it named like it ("a.txt" by "a/") stays. Teeth (the
// adversary's 12-21 review: a map kept every Movies/* file of a removed Movies): match a null only on its own path.
TEST(a_null_folder_removes_what_the_base_holds_under_it)
{
    const std::string R = Root("nullfolder");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    const nlohmann::ordered_json Base = { { "a/x.bin", nlohmann::ordered_json::array({ 1, Cid1(1) }) }, { "a/sub/y.bin", nlohmann::ordered_json::array({ 2, Cid1(2) }) },
                                          { "a.txt", nlohmann::ordered_json::array({ 3, Cid1(3) }) }, { "b.bin", nlohmann::ordered_json::array({ 4, Cid1(4) }) } };
    std::string Err;
    const Build::StateRoot B = Build::ApplyFiles(*S, nullptr, Base, &Err);
    const nlohmann::ordered_json Ed = { { "a", nullptr }, { "a/z.bin", nlohmann::ordered_json::array({ 5, Cid1(5) }) } };
    const Build::StateRoot After = Build::ApplyFiles(*S, &B, Ed, &Err);
    CHECK(Err.empty());
    std::set<std::string> Paths;
    Build::StateReader(*S, After).ForEach([&](const Build::StateEntry &E) { Paths.insert(E.Path); return true; });
    CHECK(Paths == std::set<std::string>({ "a.txt", "a/z.bin", "b.bin" }));
    fs::remove_all(R);
}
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

// Teeth: a file moved, renamed and changed between builds (no counterpart at its path) stored whole again instead of
// as its old bytes wherever they were, or a record that does not say which file of the parent they are.
TEST(a_moved_file_is_its_old_bytes_found_under_any_name)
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
    Build::CommitOptions O;
    CHECK(Build::CommitFolder(R + "/v1", R + "/pkg", "One", S.get(), &A, &Err, O));
    O.Parent = A.Node;
    CHECK(Build::CommitFolder(R + "/v2", R + "/pkg", "Two", S.get(), &B, &Err, O));
    CHECK(Err.empty());
    CHECK(B.UnitBytes < 100000);
    CHECK(Proven(B.Node));
    // the record says it in words: the new file is the parent's file by its old path, around a few new bytes
    const std::string Rec = RecordOf(B.Unit);
    CHECK(Rec.find("content/levels/first.pak\t=\t/data/level1.pak\t0..") != std::string::npos);
    CHECK(Rec.find("\tnew\t") != std::string::npos);
    fs::remove_all(R);
}

// Teeth: a big file laid out again (its halves swapped, new bytes between them) stored whole because its bytes are no
// longer where they were, or new bytes in frames a read of a few bytes must decode whole: each fails here.
TEST(a_big_file_laid_out_again_costs_only_its_new_bytes)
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
        O.Parent = Prev;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "Build " + std::to_string(V), S.get(), &Rs[V], &Err, O));
        CHECK(Err.empty());
        Prev = Rs[V].Node;
        fs::remove_all(F);
    }
    CHECK(Rs[1].UnitBytes < (512u << 10));                    // the new 64 KiB, little else
    CHECK(Proven(Rs[0].Node));
    CHECK(Proven(Rs[1].Node));
    // its record: the file is its parent's file, second half first (from 40 MiB on), then the first half, around the
    // new 64 KiB and the eight bytes that changed
    const std::string Rec = RecordOf(Rs[1].Unit);
    const size_t Second = Rec.find("\t/data.pak\t4194304"), FirstHalf = Rec.find("\t/data.pak\t0..");
    CHECK(Rec.find("\ndata.pak\t=\t") != std::string::npos && Second != std::string::npos && FirstHalf != std::string::npos && Second < FirstHalf);
    fs::remove_all(R);
}

// Teeth: small files changed two builds after they were new (their old bytes are not among the parent's NEW bytes, but
// they are in the parent's anchor) stored almost whole, and this fails.
TEST(small_files_changed_long_after_they_were_new_cost_their_change)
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
        Build::CommitOptions O; O.Parent = Prev; O.FlatCache = R + "/flat";
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "Build " + std::to_string(V), S.get(), &Rs[V], &Err, O));
        CHECK(Err.empty());
        Prev = Rs[V].Node;
    }
    // build 2: 40 files of 20,000 bytes each changed by a byte, each its parent's file by path around that byte
    CHECK(Rs[2].UnitBytes < 60000);
    for (int V = 0; V < 3; ++V) CHECK(Proven(Rs[V].Node));
    CHECK(RecordOf(Rs[2].Unit).find("a/file7.dat\t=\t/a/file7.dat\t0..") != std::string::npos);
    fs::remove_all(R);
}

// Teeth (decision 22 and SPEC_DELTA3's closure): bytes taken from a sibling branch (whatever was built last: v1b over
// v1a's new bytes, or a file v1a happens to store) make v1b's delta small, or leave it leaning on v1a's delta, and this
// fails; bytes of the parent's anchor not found because they were last new in the grandparent make v2's delta big, and
// this fails.
// A chain whose versions are prepared ahead (listed and hashed before the versions before them are committed, all at
// once, sharing what they hash) is, byte for byte, the chain built one version at a time; and each commit knows by
// recipe exactly the files it would have known in its turn.
TEST(a_chain_prepared_ahead_is_the_chain_built_in_turn)
{
    struct Recipes : Build::FolderSource
    {   // (a folder whose files say how they are made: by their bytes)
        std::string Dir;
        explicit Recipes(std::string F) : Build::FolderSource(F), Dir(std::move(F)) {}
        std::string Recipe(const Build::SourceEntry &E) override { return "test:" + Read(Dir + "/" + E.Path); }
    };
    auto Noise = [](size_t N, uint32_t X) { std::string B(N, '\0'); for (auto &C : B) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); } return B; };
    std::vector<std::map<std::string, std::string>> Vs(4);
    for (int I = 0; I < 30; ++I) Vs[0]["a/f" + std::to_string(I) + ".dat"] = Noise(70000, 100 + I);
    Vs[1] = Vs[0];
    for (int I = 0; I < 12; ++I) Vs[1]["b/n" + std::to_string(I) + ".dat"] = Noise(70000, 500 + I);   // new in v1
    Vs[2] = Vs[1];
    for (int I = 0; I < 5; ++I) Vs[2]["a/f" + std::to_string(I) + ".dat"][999] ^= 0x41;              // changed in v2
    Vs[2]["c/copy.dat"] = Vs[1]["b/n3.dat"];                                                         // v1's bytes, a new name
    Vs[3] = Vs[2];
    Vs[3].erase("b/n7.dat");
    Vs[3]["d/back.dat"] = Vs[0]["a/f2.dat"];                                                         // v0's bytes again
    auto Build2 = [&](const std::string &R, bool Ahead, std::vector<uint64_t> &Known) {
        auto S = Build::Table::Open(R + "/store");
        if (!S) { CHECK(false); return; }
        std::vector<std::unique_ptr<Recipes>> Srcs;
        for (size_t I = 0; I < Vs.size(); ++I)
        {
            const std::string F = R + "/src-" + std::to_string(I);
            for (const auto &[K, V] : Vs[I]) Put(F + "/" + K, V);
            Srcs.push_back(std::make_unique<Recipes>(F));
        }
        const auto Memo = Build::NewHashMemo();
        std::vector<std::shared_ptr<Build::Prepared>> Ready(Vs.size());
        if (Ahead)
        {   // every version prepared before the first is committed, all at once
            std::vector<std::thread> Ts;
            for (size_t I = 0; I < Vs.size(); ++I)
                Ts.emplace_back([&, I] { Build::CommitOptions Po; Po.Memo = Memo.get(); std::string E; Ready[I] = Build::Prepare(*Srcs[I], S.get(), &E, Po); });
            for (auto &T : Ts) T.join();
            for (const auto &P : Ready) CHECK(P != nullptr);
        }
        std::string Parent;
        for (size_t I = 0; I < Vs.size(); ++I)
        {
            Build::CommitOptions O; O.Parent = Parent; O.FlatCache = R + "/flat"; O.Ready = Ready[I]; O.Memo = Ahead ? Memo.get() : nullptr;
            Build::CommitResult Res;
            std::string Err;
            CHECK(Build::Commit(*Srcs[I], R + "/pkg", "v" + std::to_string(I), S.get(), &Res, &Err, O));
            CHECK(Err.empty());
            CHECK(Proven(Res.Node));
            Known.push_back(Res.KnownByRecipe);
            Parent = Res.Node;
        }
    };
    const std::string Ra = Root("ahead-turn"), Rb = Root("ahead-ahead");
    std::vector<uint64_t> Ka, Kb;
    Build2(Ra, false, Ka);
    Build2(Rb, true, Kb);
    CHECK(Ka == Kb);
    CHECK(Ka.size() == 4 && Ka[1] == 30 && Ka[2] == 38);   // (v1 knows v0's thirty; v2 all of v1's but the five it changed, and the copy)
    size_t Files = 0;
    for (const auto &X : fs::directory_iterator(Ra + "/pkg"))
    {
        if (!X.is_regular_file()) continue;
        ++Files;
        CHECK(Read(X.path().string()) == Read(Rb + "/pkg/" + X.path().filename().string()));
    }
    CHECK_EQ(Files, size_t(8));
    fs::remove_all(Ra); fs::remove_all(Rb);
}

// Decision 30: a record names its base by the node's CID and nothing else. So the deltas below a version may go by
// any file name: every file of the version is still made through the records alone, each base found by the node its
// delta says it is of. (Teeth: a record that names its parent's file, or a reader that looks for one by name, fails
// the moment the files are renamed.)
TEST(a_record_names_its_base_node_and_no_file)
{
    const std::string R = Root("nameless");
    auto S = Build::Table::Open(R + "/store");
    if (!S) { CHECK(false); return; }
    auto Noise = [](size_t N, uint32_t X) { std::string B(N, '\0'); for (auto &C : B) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); } return B; };
    std::vector<std::map<std::string, std::string>> Vs(3);
    for (int I = 0; I < 12; ++I) Vs[0]["a/f" + std::to_string(I) + ".dat"] = Noise(30000, 40 + I);
    Vs[1] = Vs[0];
    for (int I = 0; I < 4; ++I) Vs[1]["a/f" + std::to_string(I) + ".dat"][100] ^= 0x11;
    Vs[2] = Vs[1];
    for (int I = 2; I < 8; ++I) Vs[2]["a/f" + std::to_string(I) + ".dat"][20000] ^= 0x22;
    std::vector<Build::CommitResult> Rs;
    std::string Parent;
    for (size_t I = 0; I < Vs.size(); ++I)
    {
        const std::string F = R + "/src-" + std::to_string(I);
        for (const auto &[K, V] : Vs[I]) Put(F + "/" + K, V);
        Build::CommitOptions O; O.Parent = Parent; O.FlatCache = R + "/flat";
        Build::CommitResult Res;
        std::string Err;
        CHECK(Build::CommitFolder(F, R + "/pkg", "v" + std::to_string(I), S.get(), &Res, &Err, O));
        CHECK(Err.empty());
        Parent = Res.Node;
        Rs.push_back(Res);
    }
    if (Rs.size() != 3) return;
    for (const auto &X : Rs) CHECK(RecordOf(X.Unit).find(".vgtz") == std::string::npos);
    CHECK(RecordOf(Rs[2].Unit).find("\nbase\tnode\t" + Rs[1].NodeCid + "\n") != std::string::npos);
    fs::rename(Rs[0].Unit, R + "/pkg/zz-moved.vgtz");
    fs::rename(Rs[1].Unit, R + "/pkg/aa-other.vgtz");
    delta3::Reader Rd;
    {   // DECISION 39: the version flattened at run time, from its records down the renamed chain: every file its bytes,
        // each in parts of the deltas' new bytes alone (three deltas: three sources at most), and only its own files kept
        std::string FE;
        delta3::Reader::FlatStats Fs;
        const auto Fm = Rd.flatten(Rs[2].Unit, FE, Rs[2].NodeCid, &Fs);
        CHECK(Fm != nullptr);
        CHECK_EQ(FE, std::string());
        if (Fm)
        {
            CHECK_EQ(Fs.records, uint64_t(3));
            size_t Flat = 0;
            for (const auto &[K, V] : Vs[2])
            {
                const auto B = Rd.openFlat(Fm, K, FE);
                if (!B) { CHECK(false); continue; }
                std::string Got(static_cast<size_t>(B->size()), '\0');
                if (B->preadAll(Got.data(), Got.size(), 0) && Got == V) ++Flat;
            }
            CHECK_EQ(Flat, Vs[2].size());
            uint64_t P0 = 0, F0 = 0, B0 = 0, P1 = 0, F1 = 0, B1 = 0;
            Rd.flatSize(Fm, P0, F0, B0);
            Rd.flatKeep(Fm, { "a/f0.dat", "a/f5.dat" });
            Rd.flatSize(Fm, P1, F1, B1);
            CHECK(P0 >= Vs[2].size() && P1 == 2 && F1 < F0);
            // a/f5 changed in v2 only (one byte): its old bytes before, one new byte, its old bytes after
            CHECK(F1 >= 3 && F1 <= 8);
            CHECK(Rd.openFlat(Fm, "a/f9.dat", FE) == nullptr);                 // (let go with the rest)
        }
        // another node's CID asked for: refused
        CHECK(Rd.flatten(Rs[2].Unit, FE, Rs[1].NodeCid) == nullptr && FE.find(Rs[1].NodeCid) != std::string::npos);
    }
    size_t Right = 0;
    for (const auto &[K, V] : Vs[2])
    {
        std::string Err;
        const auto B = Rd.openByRecord(Rs[2].Unit, K, Err, Rs[2].NodeCid);
        CHECK(B != nullptr);
        if (!B) { CHECK_EQ(Err, std::string()); continue; }
        std::string Got(static_cast<size_t>(B->size()), '\0');
        if (B->preadAll(Got.data(), Got.size(), 0) && Got == V) ++Right;
    }
    CHECK_EQ(Right, Vs[2].size());
    // ... and with the storage of a base gone, a read says which node has none
    fs::remove(R + "/pkg/aa-other.vgtz");
    delta3::Reader Rd2;
    std::string Err;
    CHECK(Rd2.openByRecord(Rs[2].Unit, "a/f9.dat", Err, Rs[2].NodeCid) == nullptr);
    CHECK(Err.find("no storage of node " + Rs[1].NodeCid) != std::string::npos);
    fs::remove_all(R);
}

TEST(a_delta_holds_everything_its_parent_does_not_and_nothing_of_a_sibling)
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
        Build::CommitOptions O; O.Parent = Parent; O.FlatCache = R + "/flat";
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
    // a third child of v0 with exactly v1a's files: the package stores every one of them already, in v1a's delta, a
    // sibling's. It stores them again (findings A1, A2: a delta is closed over its base)
    const auto V1c = Commit(Join(A, B), "v1c", V0.Node);
    CHECK(V1c.UnitBytes > 700000);
    for (const auto &N : { V0.Node, V1a.Node, V1b.Node, V1c.Node, V2.Node }) CHECK(Proven(N));
    // ... so it stands without its siblings: their deltas gone, v1c is still made whole from v0's and its own
    fs::remove(V1a.Unit); fs::remove(V1b.Unit); fs::remove(V2.Unit);
    CHECK(Proven(V1c.Node));
    CHECK(Proven(V0.Node));
    fs::remove_all(R);
}
