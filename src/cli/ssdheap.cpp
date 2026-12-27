// THE BUILDER'S HEAP ON THE SSD (24 December; USER: "why dont you move all this off memory and onto the SSD?").
//
// A build's tables are small blocks by the million: an item for every member, its address and CID, the unit's lines,
// the maps that find them (Deus Ex: 400,000 members of its Unreal packages, 3.5 GB of blocks under 128 KiB; its
// Revision was killed at the 8 GB limit). They were the C library's heap: memory that is nothing else, which the limit
// counts and nothing can take back. Here every block of up to 128 KiB is given out of ONE FILE on the builder's disk,
// mapped shared: its pages are the file's, written to the SSD and dropped by the kernel when memory is wanted, read
// back when touched. Nothing in the builder changes: malloc, free and the rest are this program's own (the C library
// is made for that: every one of its entry points is defined below), and they hand the small blocks to the file once
// a build turns it on (vg_ssdheap_enable). Larger blocks (read buffers, a compressor's tables) stay the C library's:
// they are short-lived, and mapped and unmapped one by one already (main.cpp's fixed threshold).
//
// The file: sparse, 256 GiB of addresses, no copy-on-write, unlinked as soon as it is mapped (it goes with the
// process). Cut into spans of 2 MiB, each of blocks of one size (52 sizes, 16 bytes to 128 KiB, at most a quarter
// lost); a block's size is its span's. A thread keeps a few free blocks of each size; more are taken from and given
// back to the size's shelf in chains, one lock a size. Freed blocks are used again and never given back to the file:
// its pages cost nothing once written.
//
// THE FIRST GIBIBYTE IS NOT THE FILE'S (26 December). A file's pages that are written to are flushed to the disk every
// few seconds for as long as they keep being written, and a heap's are: DOOM II, a package of 308 MB, sent 11.3 GB of
// heap to the SSD (13.4 GB in all; 2.0 GB with the heap in memory), and Dishonored 1.2 TB, its build waiting on the
// disk most of the time. What a heap writes to over and over are the blocks it gives, takes back and gives again, and
// those are its first spans (a freed block is given again before a new span is cut). So the first spans, up to
// vg_ssdheap_enable's budget, are plain memory, never written anywhere; what the heap grows past that, the tables that
// grow with the input, is the file's as before: written once as it is filled, dropped and read back as the kernel
// likes. Memory stays bounded by the budget; the SSD is written what does not fit in it, once.
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
void *__libc_malloc(size_t);
void __libc_free(void *);
void *__libc_realloc(void *, size_t);
void *__libc_calloc(size_t, size_t);
void *__libc_memalign(size_t, size_t);
void *__libc_valloc(size_t);
void *__libc_pvalloc(size_t);
}

namespace
{
constexpr unsigned SpanShift = 21;
constexpr size_t SpanBytes = size_t(1) << SpanShift;
constexpr uint64_t Reserve = 1ull << 40;
constexpr uint64_t ColdBase = Reserve / 2;    // the heap's upper half: the tables kept (below)
constexpr size_t MaxSmall = 128 * 1024;
// The largest block given out of the heap's file. What a build holds by the million is small: an entry's address, its
// CID, a node of a map, a piece (the tables this heap was made for). A block of kibibytes is a buffer: bytes read or
// decoded on their way somewhere, taken and given back thousands of times a second, and in the file every one of
// those bytes was written to the SSD (a proof of Dishonored took and gave back 88 GB of such buffers in seven minutes
// and had written 585 GB in an hour, 26 December). Those are the C library's: memory while they live, nothing after.
std::atomic<size_t> FileMax{ 2048 };
constexpr unsigned Classes = 52;

inline unsigned ClassOf(size_t N)
{
    if (N <= 256) return N ? static_cast<unsigned>((N + 15) / 16 - 1) : 0;
    const unsigned B = 63 - static_cast<unsigned>(__builtin_clzll(N - 1));
    return 16 + (B - 8) * 4 + static_cast<unsigned>((N - 1 - (size_t(1) << B)) >> (B - 2));
}
inline size_t SizeOf(unsigned C)
{
    if (C < 16) return (C + 1) * 16;
    const unsigned B = 8 + (C - 16) / 4, K = (C - 16) % 4;
    return (size_t(1) << B) + (K + 1) * (size_t(1) << (B - 2));
}
inline unsigned BatchOf(unsigned C) { const size_t N = 65536 / SizeOf(C); return N < 2 ? 2 : N > 64 ? 64 : static_cast<unsigned>(N); }

std::atomic<char *> Base{ nullptr };          // the file's mapping; null until a build turns the heap on
std::atomic<bool> Off{ false };               // a forked child: it shares the pages, so it neither takes nor frees them
std::atomic<uint64_t> Top{ 0 };               // bytes of the heap's addresses given to spans
std::atomic<uint64_t> InMemory{ 0 };          // how many of the first of them are plain memory, not the file's
unsigned ClassAtRaw(const void *P);
unsigned char SpanClass[Reserve >> SpanShift];

// TABLES KEPT (26 December). A heap in a file is written to the disk again wherever it is written to again, and a heap
// is written to everywhere: a block given back is given out again, so a page that holds one table's entry and three
// free blocks is dirtied by whoever takes those blocks next, and what the kernel finds dirty it writes within half a
// minute. A proof holding 4 GB of parsed records that it only read wrote 100 MB a second for as long as it ran. So
// what is built to be kept, a parsed record, the plan's entries, a store's recipes, is not given out of the shelves:
// while a thread says so (vg_heap_cold), its blocks are laid end to end in spans of their own (the heap's upper half,
// always the file's), each with its size before it. Such a block is never given out again: freeing it only counts it
// off its span, and a span whose blocks are all gone is given back to the disk whole and used again from its start.
// Its pages are then written when the table is built, once, and stay as they are until it goes. A block as large as
// half a span or more has spans of its own.
constexpr unsigned ColdMark = 255, ColdMore = 254;       // (a span's class: of kept blocks; the rest of a large one)
constexpr size_t ColdHead = 16;                          // (before each kept block: its size, and its spans when it has its own)
constexpr size_t ColdMax = size_t(1) << 32;
std::atomic<uint64_t> ColdTop{ ColdBase };
std::atomic<uint64_t> ColdBytes{ 0 };                    // bytes of spans holding kept blocks now
std::atomic<uint32_t> ColdLive[ColdBase >> SpanShift];   // blocks alive in each span of the upper half (one more while a thread fills it)
pthread_mutex_t ColdMu = PTHREAD_MUTEX_INITIALIZER;
uint32_t *ColdSpare = nullptr;                           // spans given back, to be filled again (ColdMu)
size_t ColdSpares = 0, ColdSpareRoom = 0;
struct ColdOf { char *Cur, *End; int Depth; };
__thread ColdOf Co;

// A span of the upper half whose blocks are all gone: its pages given back to the disk, and the span to be used again.
// (One that cannot be given back, a file system without holes, is left: what is filled is then always blank.)
void ColdGone(uint32_t Ix, size_t Spans)
{
    char *At = Base.load(std::memory_order_relaxed) + ColdBase + (uint64_t(Ix) << SpanShift);
    if (::madvise(At, Spans << SpanShift, MADV_REMOVE) != 0) return;
    ColdBytes.fetch_sub(uint64_t(Spans) << SpanShift);
    pthread_mutex_lock(&ColdMu);
    if (ColdSpares + Spans > ColdSpareRoom)
    {   // (its list: the C library's, never this heap's)
        const size_t Room = ColdSpareRoom ? ColdSpareRoom * 2 : 4096;
        if (void *N = __libc_realloc(ColdSpare, (Room > ColdSpares + Spans ? Room : ColdSpares + Spans) * sizeof(uint32_t)))
        { ColdSpare = static_cast<uint32_t *>(N); ColdSpareRoom = Room > ColdSpares + Spans ? Room : ColdSpares + Spans; }
    }
    for (size_t K = 0; K < Spans && ColdSpares < ColdSpareRoom; ++K) ColdSpare[ColdSpares++] = Ix + static_cast<uint32_t>(K);
    pthread_mutex_unlock(&ColdMu);
}
inline void ColdDrop(uint32_t Ix) { if (ColdLive[Ix].fetch_sub(1, std::memory_order_acq_rel) == 1) ColdGone(Ix, 1); }
inline uint32_t ColdIx(const char *P) { return static_cast<uint32_t>((static_cast<uint64_t>(P - Base.load(std::memory_order_relaxed)) - ColdBase) >> SpanShift); }

void *ColdTake(size_t N)
{
    char *B = Base.load(std::memory_order_relaxed);
    const size_t Need = (N + ColdHead + 15) & ~size_t(15);
    if (Need > SpanBytes / 2)
    {   // spans of its own, new ones (never a run pieced together from spans given back)
        const uint64_t Spans = (Need + SpanBytes - 1) >> SpanShift;
        const uint64_t At = ColdTop.fetch_add(Spans << SpanShift);
        if (At + (Spans << SpanShift) > Reserve) { ColdTop.fetch_sub(Spans << SpanShift); return nullptr; }
        SpanClass[At >> SpanShift] = ColdMark;
        for (uint64_t K = 1; K < Spans; ++K) SpanClass[(At >> SpanShift) + K] = ColdMore;
        ColdLive[(At - ColdBase) >> SpanShift].store(1);
        ColdBytes.fetch_add(Spans << SpanShift);
        uint64_t *H = reinterpret_cast<uint64_t *>(B + At);
        H[0] = N; H[1] = Spans;
        return B + At + ColdHead;
    }
    if (!Co.Cur || static_cast<size_t>(Co.End - Co.Cur) < Need)
    {
        if (Co.Cur) ColdDrop(ColdIx(Co.End - 1));            // (the span it was filling: no longer held for that)
        Co.Cur = Co.End = nullptr;
        uint64_t At = 0;
        pthread_mutex_lock(&ColdMu);
        const bool Spare = ColdSpares > 0;
        if (Spare) At = ColdBase + (uint64_t(ColdSpare[--ColdSpares]) << SpanShift);
        pthread_mutex_unlock(&ColdMu);
        if (!Spare)
        {
            At = ColdTop.fetch_add(SpanBytes);
            if (At + SpanBytes > Reserve) { ColdTop.fetch_sub(SpanBytes); return nullptr; }
        }
        SpanClass[At >> SpanShift] = ColdMark;
        ColdLive[(At - ColdBase) >> SpanShift].store(1);     // (held while this thread fills it)
        ColdBytes.fetch_add(SpanBytes);
        Co.Cur = B + At; Co.End = Co.Cur + SpanBytes;
    }
    char *P = Co.Cur;
    Co.Cur += Need;
    uint64_t *H = reinterpret_cast<uint64_t *>(P);
    H[0] = N; H[1] = 0;
    ColdLive[ColdIx(P)].fetch_add(1, std::memory_order_relaxed);
    return P + ColdHead;
}
inline bool IsCold(const void *P) { return ClassAtRaw(P) >= ColdMore; }
inline size_t ColdSize(const void *P) { return static_cast<size_t>(reinterpret_cast<const uint64_t *>(static_cast<const char *>(P) - ColdHead)[0]); }
void ColdBack(void *P)
{
    if (Off.load(std::memory_order_relaxed)) return;
    const char *Hp = static_cast<const char *>(P) - ColdHead;
    const uint64_t Spans = reinterpret_cast<const uint64_t *>(Hp)[1];
    if (Spans) { ColdLive[ColdIx(Hp)].store(0); ColdGone(ColdIx(Hp), static_cast<size_t>(Spans)); }
    else ColdDrop(ColdIx(Hp));
}

// A chain: free blocks linked through their first word; the first block's second word is the next chain of the shelf.
struct Shelf { pthread_mutex_t Mu = PTHREAD_MUTEX_INITIALIZER; void *Chains = nullptr; char *Cur = nullptr, *End = nullptr; };
Shelf Shelves[Classes];
struct Cache { void *Head[Classes]; uint16_t N[Classes]; bool Told, Gone; };
__thread Cache Tc;

inline bool Mine(const void *P)
{
    const char *B = Base.load(std::memory_order_relaxed);
    return B && static_cast<const char *>(P) >= B && static_cast<const char *>(P) < B + Reserve;
}
inline unsigned ClassAt(const void *P) { return SpanClass[(static_cast<const char *>(P) - Base.load(std::memory_order_relaxed)) >> SpanShift]; }
unsigned ClassAtRaw(const void *P) { return ClassAt(P); }

// Gives a chain of up to a batch of blocks of class C (null: the file is used up).
void *Take(unsigned C, unsigned *Count)
{
    Shelf &S = Shelves[C];
    const size_t Sz = SizeOf(C);
    const unsigned Want = BatchOf(C);
    pthread_mutex_lock(&S.Mu);
    if (void *H = S.Chains)
    {
        S.Chains = static_cast<void **>(H)[1];
        pthread_mutex_unlock(&S.Mu);
        unsigned K = 0;
        for (void *P = H; P; P = *static_cast<void **>(P)) ++K;
        *Count = K;
        return H;
    }
    void *H = nullptr;
    unsigned K = 0;
    while (K < Want)
    {
        if (static_cast<size_t>(S.End - S.Cur) < Sz)
        {
            const uint64_t At = Top.fetch_add(SpanBytes);
            if (At + SpanBytes > ColdBase) { Top.fetch_sub(SpanBytes); break; }
            SpanClass[At >> SpanShift] = static_cast<unsigned char>(C);
            S.Cur = Base.load(std::memory_order_relaxed) + At; S.End = S.Cur + SpanBytes;
        }
        void *P = S.Cur; S.Cur += Sz;
        *static_cast<void **>(P) = H; H = P; ++K;
    }
    pthread_mutex_unlock(&S.Mu);
    *Count = K;
    return H;
}
void Give(unsigned C, void *Chain)
{
    Shelf &S = Shelves[C];
    pthread_mutex_lock(&S.Mu);
    static_cast<void **>(Chain)[1] = S.Chains; S.Chains = Chain;
    pthread_mutex_unlock(&S.Mu);
}
// A thread that ends gives its blocks back.
struct Reaper
{
    ~Reaper()
    {
        Tc.Gone = true;
        if (Co.Cur) { ColdDrop(ColdIx(Co.End - 1)); Co.Cur = Co.End = nullptr; }
        for (unsigned C = 0; C < Classes; ++C) if (Tc.Head[C]) { Give(C, Tc.Head[C]); Tc.Head[C] = nullptr; Tc.N[C] = 0; }
    }
};
void Tell() { Tc.Told = true; static thread_local Reaper R; (void)R; }

inline void *Small(size_t N)
{
    const unsigned C = ClassOf(N);
    if (void *P = Tc.Head[C]) { Tc.Head[C] = *static_cast<void **>(P); --Tc.N[C]; return P; }
    if (!Tc.Told) Tell();
    unsigned K = 0;
    void *H = Take(C, &K);
    if (!H) return nullptr;
    void *Rest = *static_cast<void **>(H);
    if (Tc.Gone) { if (Rest) Give(C, Rest); return H; }
    Tc.Head[C] = Rest; Tc.N[C] = static_cast<uint16_t>(K - 1);
    return H;
}
inline void Back(void *P)
{
    if (Off.load(std::memory_order_relaxed)) return;
    const unsigned C = ClassAt(P);
    if (Tc.Gone) { *static_cast<void **>(P) = nullptr; Give(C, P); return; }
    *static_cast<void **>(P) = Tc.Head[C]; Tc.Head[C] = P;
    const unsigned B = BatchOf(C);
    if (++Tc.N[C] < 2 * B) return;
    // (the newer half stays: the older half goes to the shelf as one chain)
    void *Keep = P;
    for (unsigned I = 1; I < B; ++I) Keep = *static_cast<void **>(Keep);
    void *Chain = *static_cast<void **>(Keep);
    *static_cast<void **>(Keep) = nullptr;
    Tc.N[C] = static_cast<uint16_t>(B);
    Give(C, Chain);
}
inline bool On() { return Base.load(std::memory_order_relaxed) && !Off.load(std::memory_order_relaxed); }
void InChild() { Off.store(true); }
}

extern "C" {
// Turns the heap on, its file in Dir (the builder's disk). False, with why, when it cannot; a second call is true.
bool vg_ssdheap_enable(const char *Dir, char *Why, size_t WhyLen)
{
    static pthread_mutex_t Mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&Mu);
    bool Ok = Base.load() != nullptr;
    if (!Ok)
    {
        const std::string Path = std::string(Dir) + "/.vgheap-" + std::to_string(::getpid());
        const int Fd = ::open(Path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        const char *Step = "open";
        void *M = MAP_FAILED;
        if (Fd >= 0)
        {
            int Fl = 0;
            if (::ioctl(Fd, FS_IOC_GETFLAGS, &Fl) == 0) { Fl |= FS_NOCOW_FL; ::ioctl(Fd, FS_IOC_SETFLAGS, &Fl); }   // (btrfs: written in place)
            Step = "size";
            if (::ftruncate(Fd, static_cast<off_t>(Reserve)) == 0)
            {
                Step = "map";
                M = ::mmap(nullptr, Reserve, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, Fd, 0);
            }
            ::unlink(Path.c_str());
            ::close(Fd);
        }
        if (M == MAP_FAILED) { if (Why && WhyLen) std::snprintf(Why, WhyLen, "%s: cannot %s the heap's file (%s)", Path.c_str(), Step, std::strerror(errno)); }
        else
        {
            // (the first spans in plain memory: VG_HEAP_MEMORY_MB, a gibibyte unless said; 0 puts every span in the file)
            uint64_t Mem = 1024;
            if (const char *E = ::getenv("VG_HEAP_MEMORY_MB")) Mem = std::strtoull(E, nullptr, 10);
            if (const char *E = ::getenv("VG_HEAP_BLOCK_MAX")) { const size_t V = std::strtoull(E, nullptr, 10); if (V >= 16 && V <= MaxSmall) FileMax.store(V); }
            Mem = (Mem << 20) & ~(uint64_t(SpanBytes) - 1);
            if (Mem > Reserve / 2) Mem = Reserve / 2;
            if (Mem && ::mmap(M, Mem, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) == M) InMemory.store(Mem);
            ::madvise(M, Reserve, MADV_NOHUGEPAGE);
            pthread_atfork(nullptr, nullptr, InChild);
            Base.store(static_cast<char *>(M));
            Ok = true;
        }
    }
    pthread_mutex_unlock(&Mu);
    return Ok;
}
// A thread says that what it takes from here on is built to be kept (1), and that it no longer is (0): see TABLES KEPT.
// The two are paired, and may be said one inside another.
void vg_heap_cold(int Kept) { if (Kept) ++Co.Depth; else if (Co.Depth > 0) --Co.Depth; }
// Bytes of spans holding kept tables now.
uint64_t vg_ssdheap_kept(void) { return ColdBytes.load(); }
// Bytes of the file given out to blocks so far (whole spans), and of plain memory before them.
uint64_t vg_ssdheap_bytes(void) { const uint64_t T = Top.load(), M = InMemory.load(); return T > M ? T - M : 0; }
uint64_t vg_ssdheap_memory(void) { const uint64_t T = Top.load(), M = InMemory.load(); return T < M ? T : M; }

// A profiler's hooks (25 December): a preloaded library that defines them is told of every block given and taken
// back, whichever heap it is from (~/.fastwork/gen10/dbg/heapsamp samples the live heap by stack). Absent, one test each.
void vg_heap_note(void *P, size_t N) __attribute__((weak));
void vg_heap_gone(void *P) __attribute__((weak));
void *malloc(size_t N)
{
    void *P = nullptr;
    if (On())
    {
        if (Co.Depth && N <= ColdMax) { if (!Tc.Told) Tell(); P = ColdTake(N); }
        if (!P && N <= FileMax.load(std::memory_order_relaxed)) P = Small(N);
    }
    if (!P) P = __libc_malloc(N);
    if (vg_heap_note && P) vg_heap_note(P, N);
    return P;
}
void free(void *P)
{
    if (!P) return;
    if (vg_heap_gone) vg_heap_gone(P);
    if (Mine(P)) { if (IsCold(P)) ColdBack(P); else Back(P); return; }
    __libc_free(P);
}
void *calloc(size_t A, size_t B)
{
    size_t N;
    if (__builtin_mul_overflow(A, B, &N)) { errno = ENOMEM; return nullptr; }
    void *P = nullptr;
    if (On())
    {
        if (Co.Depth && N <= ColdMax) { if (!Tc.Told) Tell(); P = ColdTake(N); }   // (blank: a span is filled new, or after its pages were given back)
        if (!P && N <= FileMax.load(std::memory_order_relaxed)) if ((P = Small(N))) std::memset(P, 0, N);
    }
    if (!P) P = __libc_calloc(A, B);
    if (vg_heap_note && P) vg_heap_note(P, N);
    return P;
}
void *realloc(void *P, size_t N)
{
    if (!P) return malloc(N);
    if (!Mine(P))
    {
        if (vg_heap_gone) vg_heap_gone(P);
        void *Q = __libc_realloc(P, N);
        if (vg_heap_note && Q) vg_heap_note(Q, N);
        return Q;
    }
    if (!N) { free(P); return nullptr; }
    const bool Cold = IsCold(P);
    const size_t Has = Cold ? ColdSize(P) : SizeOf(ClassAt(P));
    if (Cold ? N <= Has : N <= Has && (N > Has / 2 || Has <= 64)) return P;
    void *Q = malloc(N);
    if (!Q) return nullptr;
    std::memcpy(Q, P, N < Has ? N : Has);
    free(P);
    return Q;
}
void *memalign(size_t Al, size_t N) { return Al <= 16 ? malloc(N) : __libc_memalign(Al, N); }
void *aligned_alloc(size_t Al, size_t N) { return memalign(Al, N); }
int posix_memalign(void **Out, size_t Al, size_t N)
{
    if (Al < sizeof(void *) || (Al & (Al - 1))) return EINVAL;
    void *P = memalign(Al, N);
    if (!P) return ENOMEM;
    *Out = P;
    return 0;
}
void *valloc(size_t N) { return __libc_valloc(N); }
void *pvalloc(size_t N) { return __libc_pvalloc(N); }
size_t malloc_usable_size(void *P)
{
    if (!P) return 0;
    if (Mine(P)) return IsCold(P) ? ColdSize(P) : SizeOf(ClassAt(P));
    static size_t (*Real)(void *) = nullptr;
    if (!Real) Real = reinterpret_cast<size_t (*)(void *)>(dlsym(RTLD_NEXT, "malloc_usable_size"));
    return Real ? Real(P) : 0;
}
}
