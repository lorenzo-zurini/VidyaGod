// The heap on the SSD (src/cli/ssdheap.cpp), by itself: blocks of every size taken, filled, grown, shrunk and freed
// by several threads at once, some freed by another thread than took them and some by threads that have ended; every
// block must keep the bytes written to it, no two live blocks may overlap, and small blocks must come from the file
// once it is on (and from the C library before, and those must still free after).
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include <malloc.h>
extern "C" bool vg_ssdheap_enable(const char *Dir, char *Why, size_t WhyLen);
extern "C" uint64_t vg_ssdheap_bytes(void);
extern "C" uint64_t vg_ssdheap_memory(void);
extern "C" uint64_t vg_ssdheap_kept(void);
extern "C" void vg_heap_cold(int Kept);

static std::atomic<int> Bad{ 0 };
#define CHECK(X) do { if (!(X)) { std::fprintf(stderr, "FAILED %s (line %d)\n", #X, __LINE__); ++Bad; } } while (0)
struct Blk { unsigned char *P; size_t N; unsigned char Tag; };
static void Fill(const Blk &B) { std::memset(B.P, B.Tag, B.N); }
static bool Holds(const Blk &B, size_t N) { for (size_t I = 0; I < N; ++I) if (B.P[I] != B.Tag) return false; return true; }

int main(int Argc, char **Argv)
{
    const char *Dir = Argc > 1 ? Argv[1] : ".";
    // Two ways of running, each a test of its own (the heap reads its rules when it is turned on):
    //   file   every small block in the file, whatever its size (VG_HEAP_MEMORY_MB=0, VG_HEAP_BLOCK_MAX=131072): the
    //          heap as it was first built, and what the checks below were written against
    //   rules  the rules as the builder runs with them since 26 December: the first gibibyte of spans in memory,
    //          blocks over 2 KiB the C library's, and what is built to be kept laid in spans of its own
    // (the test ran only the first way and was not run after the rules came: it failed on "0 MiB of the file used")
    const bool Rules = Argc > 2 && std::string(Argv[2]) == "rules";
    if (!Rules) { ::setenv("VG_HEAP_MEMORY_MB", "0", 1); ::setenv("VG_HEAP_BLOCK_MAX", "131072", 1); }
    else { ::unsetenv("VG_HEAP_MEMORY_MB"); ::unsetenv("VG_HEAP_BLOCK_MAX"); }
    void *Before = std::malloc(100);                      // the C library's: must free after the heap is on
    std::memset(Before, 7, 100);
    char Why[256] = "";
    CHECK(vg_ssdheap_enable(Dir, Why, sizeof Why));
    if (Bad) { std::fprintf(stderr, "%s\n", Why); return 1; }
    CHECK(vg_ssdheap_enable(Dir, Why, sizeof Why));       // (a second call is true)
    Before = std::realloc(Before, 200);
    CHECK(static_cast<unsigned char *>(Before)[99] == 7);
    std::free(Before);
    {   // sizes at every class edge: usable size covers the request, and a fresh calloc is zero even on a used block
        for (size_t N : { size_t(0), size_t(1), size_t(16), size_t(17), size_t(256), size_t(257), size_t(320), size_t(321), size_t(4096), size_t(65537), size_t(131072) })
        {
            unsigned char *P = static_cast<unsigned char *>(std::malloc(N));
            CHECK(P && malloc_usable_size(P) >= N && (reinterpret_cast<uintptr_t>(P) & 15) == 0);
            std::memset(P, 0xEE, N);
            std::free(P);
            unsigned char *Q = static_cast<unsigned char *>(std::calloc(1, N));
            bool Zero = true;
            for (size_t I = 0; I < N; ++I) Zero = Zero && Q[I] == 0;
            CHECK(Zero);
            std::free(Q);
        }
        const uint64_t Was = vg_ssdheap_bytes();
        if (!Rules) CHECK(Was > 0);
        else
        {   // the rules: small blocks are in the heap's memory, none of the file is used yet, and a block over 2 KiB is
            // the C library's (taking a megabyte of them moves neither count)
            CHECK(Was == 0 && vg_ssdheap_memory() > 0);
            std::vector<void *> Mid;
            Mid.reserve(256);                                // (the list's own block is taken before the counts are read)
            const uint64_t M0 = vg_ssdheap_memory();
            for (int I = 0; I < 256; ++I) Mid.push_back(std::malloc(4096));
            CHECK(vg_ssdheap_memory() == M0 && vg_ssdheap_bytes() == 0);
            for (void *P : Mid) std::free(P);
            // what is built to be kept: laid in spans of its own, counted while it lives, given back when it is all gone
            const uint64_t K0 = vg_ssdheap_kept();
            std::vector<Blk> Kept;
            Kept.reserve(20000);                             // (the list itself is no kept block)
            vg_heap_cold(1);
            for (int I = 0; I < 20000; ++I) { Blk B{ static_cast<unsigned char *>(std::malloc(100 + I % 900)), size_t(100 + I % 900), static_cast<unsigned char>(I) }; CHECK(B.P); Fill(B); Kept.push_back(B); }
            vg_heap_cold(0);
            unsigned char *Plain = static_cast<unsigned char *>(std::malloc(300));   // (outside: an ordinary block, among the others)
            std::memset(Plain, 9, 300);
            CHECK(vg_ssdheap_kept() >= K0 + (8u << 20));     // (twenty thousand blocks of 100 to 1000 bytes: over 10 MiB)
            bool All = true;
            for (const Blk &B : Kept) All = All && Holds(B, B.N);
            CHECK(All && Plain[299] == 9);
            for (const Blk &B : Kept) std::free(B.P);
            std::free(Plain);
            if (getenv("VG_SHOW_TREE")) std::fprintf(stderr, "kept before %llu, after %llu\n", static_cast<unsigned long long>(K0), static_cast<unsigned long long>(vg_ssdheap_kept()));
            CHECK(vg_ssdheap_kept() <= K0 + (2u << 20));     // (their spans are let go once every block in them is freed: all but the one this thread is still filling, 2 MiB)
        }
        void *Big = std::malloc(131073);                  // past the largest small block: the C library's
        CHECK(Big && vg_ssdheap_bytes() == Was);
        void *Grown = std::realloc(std::malloc(100), 1 << 20);   // a small block grown past it moves there, bytes kept
        CHECK(Grown);
        std::free(Big); std::free(Grown);
        void *Al = nullptr;
        CHECK(posix_memalign(&Al, 4096, 100) == 0 && (reinterpret_cast<uintptr_t>(Al) & 4095) == 0);
        std::free(Al);
    }
    {   // a thread that ends gives back the blocks it kept: two hundred threads, one after another, each taking and
        // freeing one large block, use the same few blocks (kept by each, they would be 50 MiB of the file)
        const uint64_t Was = vg_ssdheap_bytes();
        for (int T = 0; T < 200; ++T) std::thread([] { unsigned char *volatile P = static_cast<unsigned char *>(std::malloc(100000)); P[0] = 1; P[99999] = 1; std::free(P); }).join();   // (volatile: the compiler may not drop the pair)
        CHECK(vg_ssdheap_bytes() <= Was + (8u << 20));
    }
    std::mutex Mu;
    std::vector<Blk> Shared;                              // blocks handed to whoever frees them
    auto Work = [&](unsigned Seed, size_t Rounds) {
        std::mt19937_64 Rng(Seed);
        std::vector<Blk> Mine;
        for (size_t R = 0; R < Rounds; ++R)
        {
            const unsigned Op = Rng() % 100;
            if (Op < 45 || Mine.empty())
            {
                const size_t N = 1 + (Rng() % 8 ? Rng() % 600 : Rng() % 140000 / (1 + Rng() % 16));
                Blk B{ static_cast<unsigned char *>(std::malloc(N)), N, static_cast<unsigned char>(Rng()) };
                CHECK(B.P);
                Fill(B); Mine.push_back(B);
            }
            else if (Op < 60)
            {   // grown or shrunk: the bytes both sizes have are kept
                Blk &B = Mine[Rng() % Mine.size()];
                const size_t N = 1 + (Rng() % 4 ? Rng() % 2000 : Rng() % 200000);
                B.P = static_cast<unsigned char *>(std::realloc(B.P, N));
                CHECK(B.P && Holds(B, std::min(N, B.N)));
                B.N = N; Fill(B);
            }
            else if (Op < 70)
            {   // handed over, and one of the others' taken to free
                const size_t K = Rng() % Mine.size();
                std::lock_guard<std::mutex> G(Mu);
                Shared.push_back(Mine[K]); Mine[K] = Mine.back(); Mine.pop_back();
                if (Shared.size() > 64) { const size_t J = Rng() % Shared.size(); Mine.push_back(Shared[J]); Shared[J] = Shared.back(); Shared.pop_back(); }
            }
            else
            {
                const size_t K = Rng() % Mine.size();
                CHECK(Holds(Mine[K], Mine[K].N));
                std::free(Mine[K].P);
                Mine[K] = Mine.back(); Mine.pop_back();
            }
        }
        std::lock_guard<std::mutex> G(Mu);                // (what is left outlives the thread: freed by the main thread)
        for (const Blk &B : Mine) Shared.push_back(B);
    };
    for (int Lap = 0; Lap < 3; ++Lap)
    {   // (threads that end between laps: their kept blocks go back to the shelves and are given out again)
        std::vector<std::thread> Ts;
        for (unsigned T = 0; T < 8; ++T) Ts.emplace_back(Work, 1000 * Lap + T + 1, 40000);
        for (std::thread &T : Ts) T.join();
    }
    const uint64_t After3 = vg_ssdheap_bytes();
    for (const Blk &B : Shared) { CHECK(Holds(B, B.N)); std::free(B.P); }
    Shared.clear();
    {   // freed blocks are used again: the same work once more takes no more of the file than a tenth again
        std::vector<std::thread> Ts;
        for (unsigned T = 0; T < 8; ++T) Ts.emplace_back(Work, 5000 + T, 40000);
        for (std::thread &T : Ts) T.join();
        for (const Blk &B : Shared) { CHECK(Holds(B, B.N)); std::free(B.P); }
        CHECK(vg_ssdheap_bytes() <= After3 + After3 / 10 + (64u << 20));
        if (Rules) CHECK(vg_ssdheap_memory() <= (1ull << 30));   // (and never more of memory than its gibibyte)
    }
    std::printf("ssdheap (%s): %s, %llu MiB of the file used, %llu MiB of memory\n", Rules ? "the rules" : "all in the file", Bad ? "FAILED" : "ok",
                static_cast<unsigned long long>(vg_ssdheap_bytes() >> 20), static_cast<unsigned long long>(vg_ssdheap_memory() >> 20));
    return Bad ? 1 : 0;
}
