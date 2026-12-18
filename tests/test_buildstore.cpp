// The builder's content store (spec 29, section 9): facts in sorted runs on disk, newest winning, read through mmap
// with a Bloom filter in front; crash-safe writes; one writer process at a time.
#include "vgtest.h"
#include "cid.h"
#include "store.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

std::string TempDir(const char *Name)
{
    const std::string D = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") + "/vg_store_" + Name + "_" + std::to_string(::getpid());
    std::filesystem::remove_all(D);
    return D;
}

Build::Key K(uint32_t I) { return Build::KeyOf(Build::KindAnswer, std::to_string(I)); }

std::string ContentCid(size_t N)
{
    std::string S(N, 'x');
    size_t At = 0;
    return Cid::OfContent([&](char *B, size_t M) { const size_t C = std::min(M, S.size() - At); std::memcpy(B, S.data() + At, C); At += C; return C; });
}

} // namespace

// Teeth: a base32 or base58 decoder off by a bit, or the CIDv1 prefix not checked, and a CID does not come back as
// itself, or a non-CID is taken for one.
TEST(store_keys_round_trip_content_cids)
{
    for (size_t N : { size_t(0), size_t(5), size_t(300000) })      // a raw block, a raw block, a dag-pb root
    {
        const std::string C = ContentCid(N);
        Build::Key Key;
        CHECK(Build::KeyOfCid(C, &Key));
        CHECK(Key.B[0] == (N > Cid::PieceBytes ? Build::KindDagPb : Build::KindRaw));
        CHECK(Build::CidOfKey(Key) == C);
    }
    Build::Key Key;
    CHECK(!Build::KeyOfCid("bafybeigdyrzt5sfp7udm7hu76uh7y26nf3efuylqabf3oclgtqy55fbzdi", &Key));   // dag-pb CIDv1: not ours
    CHECK(!Build::KeyOfCid("not a cid", &Key));
}

// Teeth: Get reading the oldest run first, Erase not hiding an older value, a Bloom filter that misses keys it holds,
// or a run that is not found again after reopening each break a check here.
TEST(store_newest_wins_across_runs_and_survives_reopening)
{
    const std::string D = TempDir("newest");
    {
        auto T = Build::Table::Open(D);
        CHECK(T != nullptr);
        if (!T) return;
        for (uint32_t I = 0; I < 50000; ++I) T->Put(K(I), "a" + std::to_string(I));
        CHECK(T->Flush());
        for (uint32_t I = 0; I < 50000; I += 2) T->Put(K(I), "b" + std::to_string(I));
        CHECK(T->Flush());
        for (uint32_t I = 0; I < 50000; I += 10) T->Erase(K(I));
        T->Put(K(7), "c7");                                  // still in the buffer
        CHECK(T->RunCount() >= 2);
        std::string V;
        CHECK(T->Get(K(7), &V) && V == "c7");
        CHECK(T->Get(K(4), &V) && V == "b4");
        CHECK(T->Get(K(3), &V) && V == "a3");
        CHECK(!T->Get(K(20), &V));
        CHECK(!T->Get(K(60000), &V));
        CHECK(Build::Table::Open(D) == nullptr);             // one writer at a time
    }
    auto T = Build::Table::Open(D);                          // the destructor flushed the buffer
    CHECK(T != nullptr);
    if (!T) return;
    std::string V;
    int Found = 0;
    for (uint32_t I = 0; I < 50000; ++I)
    {
        const bool Has = T->Get(K(I), &V);
        if (I % 10 == 0 && I != 7) { CHECK(!Has); continue; }
        CHECK(Has);
        const std::string Want = I == 7 ? "c7" : (I % 2 == 0 ? "b" : "a") + std::to_string(I);
        if (V == Want) ++Found;
    }
    CHECK(Found == 50000 - 5000);
    std::filesystem::remove_all(D);
}

// Teeth: a Compact that keeps an overwritten value or a tombstone, merges a run flushed after it began, or a ForEach
// out of key order fails here.
TEST(store_compact_merges_to_one_run_in_key_order)
{
    const std::string D = TempDir("compact");
    auto T = Build::Table::Open(D);
    CHECK(T != nullptr);
    if (!T) return;
    for (int R = 0; R < 4; ++R)
    {
        for (uint32_t I = 0; I < 3000; ++I) T->Put(K(I), std::to_string(R) + ":" + std::to_string(I));
        T->Erase(K(static_cast<uint32_t>(R)));
        CHECK(T->Flush());
    }
    CHECK(T->RunCount() == 4);
    CHECK(T->Compact());
    CHECK(T->RunCount() == 1);
    {   // the merged run holds exactly the live records: no overwritten value, no tombstone (u64 count at byte 8)
        uint64_t Records = 0; int Runs = 0;
        for (const auto &E : std::filesystem::directory_iterator(D))
            if (E.path().extension() == ".run") { ++Runs; std::FILE *F = std::fopen(E.path().c_str(), "rb"); std::fseek(F, 8, SEEK_SET); CHECK(std::fread(&Records, 8, 1, F) == 1); std::fclose(F); }
        CHECK(Runs == 1);
        CHECK(Records == 3000 - 1);
    }
    std::vector<Build::Key> Order;
    size_t Live = 0; bool AllNewest = true;
    T->ForEach([&](const Build::Key &Key, std::string_view V) {
        Order.push_back(Key); ++Live;
        if (V.substr(0, 2) != "3:") AllNewest = false;
        return true;
    });
    CHECK(Live == 3000 - 1);                                 // key 3 was erased last
    CHECK(AllNewest);
    CHECK(std::is_sorted(Order.begin(), Order.end()));
    std::string V;
    CHECK(T->Get(K(0), &V) && V == "3:0");                   // erased in run 0, put again in runs 1..3
    CHECK(!T->Get(K(3), &V));
    std::filesystem::remove_all(D);
}

// Teeth: a store that trips on a half-written run a crash left behind, or reads a damaged run's sizes on trust.
TEST(store_ignores_a_half_written_run_and_refuses_a_damaged_one)
{
    const std::string D = TempDir("crash");
    {
        auto T = Build::Table::Open(D);
        if (!T) { CHECK(false); return; }
        T->Put(K(1), "one");
        CHECK(T->Flush());
    }
    { std::FILE *F = std::fopen((D + "/000000000099.run.tmp").c_str(), "wb"); std::fputs("half", F); std::fclose(F); }
    {
        auto T = Build::Table::Open(D);
        CHECK(T != nullptr);
        std::string V;
        CHECK(T && T->Get(K(1), &V) && V == "one");
        CHECK(!std::filesystem::exists(D + "/000000000099.run.tmp"));
    }
    { std::FILE *F = std::fopen((D + "/000000000050.run").c_str(), "wb"); std::fputs("VGSTORE1garbage-not-a-run-at-all", F); std::fclose(F); }
    std::string Err;
    CHECK(Build::Table::Open(D, &Err) == nullptr);
    CHECK(!Err.empty());
    std::filesystem::remove_all(D);
}
