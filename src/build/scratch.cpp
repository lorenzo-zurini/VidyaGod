#include "plan.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>

#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

// THE BUILDER'S SCRATCH (26 December). Every byte a version's build makes that is as big as the data it reads, a file
// read out of old storage, a container's decoded content, the bytes between its members, is written ONCE, into the
// version's arena: a few sparse files on the builder's disk ("lanes"), each mapped once, a buffer being a stretch of
// that mapping. Nothing is copied from there again: the parts of the plan look into it, the matcher reads it where it
// lies, the new bytes are compressed out of it, and when the version has children to come its lanes are KEPT as they
// are, for the children's matcher to read (the flat cache's "bytes-<node>.<lane>", named by the anchor's layout).
//
// (Before: a file was read into a scratch file of its own, copied into the version's stream, copied into its flat
// anchor, and copied again into the flat anchor of every version after it. Dishonored, 16 GB, wrote 1.4 TB.)

namespace Build
{

namespace fs = std::filesystem;

namespace {
constexpr uint64_t kPage = 4096;

// No copy-on-write, no compression, no checksums for a scratch file (btrfs: every page of a mapped file written back
// was compressed and given a new place). Asked of an empty file; a file system that has no such thing says no.
void Plain(int Fd)
{
    int Fl = 0;
    if (::ioctl(Fd, FS_IOC_GETFLAGS, &Fl) == 0 && !(Fl & FS_NOCOW_FL)) { Fl |= FS_NOCOW_FL; ::ioctl(Fd, FS_IOC_SETFLAGS, &Fl); }
}
}

void PlainScratch(int Fd) { Plain(Fd); }

struct Arena::Lane
{
    int Fd = -1;
    unsigned char *Base = nullptr;
    std::atomic<uint64_t> Next{ 0 };
    std::atomic<uint64_t> Alloc{ 0 };                        // its blocks up to here are the disk's (Reserve)
    std::mutex Am;
    bool Busy = false;                                       // (Arena::Fm) a writer of unknown length has the lane to itself
    bool Nameless = false;                                   // made with O_TMPFILE: given a name only if kept
    bool Closed = false;                                     // kept: nothing more is taken from it
};

Arena::Arena(const std::string &Dir_, uint64_t Floor_) : Dir(Dir_), Floor(Floor_) {}

// A lane's blocks up to End made the disk's before they are handed out: asked of the file system 16 MiB at a time
// (fallocate: it says at once when there is no room, where a write into the mapping would end the process), and only
// while the disk keeps its floor free. Once refused, the arena gives nothing more. A file system with no such call is
// held to the floor alone.
bool Arena::Reserve(Lane *L, uint64_t End)
{
    if (Full.load(std::memory_order_relaxed)) return false;
    if (End <= L->Alloc.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> G(L->Am);
    const uint64_t Have = L->Alloc.load();
    if (End <= Have) return true;
    const uint64_t Chunk = 16ull << 20, To = std::min<uint64_t>(LaneCap, (End + Chunk - 1) / Chunk * Chunk);
    struct statvfs Sv{};
    if (::statvfs(Dir.c_str(), &Sv) == 0 && static_cast<uint64_t>(Sv.f_bavail) * Sv.f_frsize < Floor + (To - Have)) { Full.store(true); return false; }
    if (::fallocate(L->Fd, FALLOC_FL_KEEP_SIZE, static_cast<off_t>(Have), static_cast<off_t>(To - Have)) != 0 && errno != EOPNOTSUPP && errno != ENOSYS && errno != EINVAL)
    { Full.store(true); return false; }
    L->Alloc.store(To, std::memory_order_release);
    return true;
}

Arena::~Arena()
{
    for (unsigned I = 0; I < MaxLanes; ++I)
        if (Lane *L = Ls[I].load())
        {
            if (L->Base) ::munmap(L->Base, LaneCap);
            if (L->Fd >= 0) ::close(L->Fd);
            delete L;
        }
}

Arena::Lane *Arena::Get(unsigned I)
{
    if (I >= MaxLanes) return nullptr;
    if (Lane *L = Ls[I].load(std::memory_order_acquire)) return L->Base ? L : nullptr;
    std::lock_guard<std::mutex> G(Mk);
    if (Lane *L = Ls[I].load()) return L->Base ? L : nullptr;
    auto *L = new Lane;
    { std::error_code Ec; fs::create_directories(Dir, Ec); }
    // (no name while it is scratch: a build cut short leaves nothing behind)
    L->Fd = ::open(Dir.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (L->Fd >= 0) L->Nameless = true;
    else
    {
        static std::atomic<uint64_t> Seq{ 0 };
        const std::string T = Dir + "/arena-" + std::to_string(::getpid()) + "-" + std::to_string(Seq.fetch_add(1));
        L->Fd = ::open(T.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (L->Fd >= 0) ::unlink(T.c_str());
    }
    if (L->Fd >= 0)
    {
        Plain(L->Fd);
        if (::ftruncate(L->Fd, static_cast<off_t>(LaneCap)) == 0)
        {
            void *M = ::mmap(nullptr, LaneCap, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, L->Fd, 0);
            if (M != MAP_FAILED) L->Base = static_cast<unsigned char *>(M);
        }
    }
    Ls[I].store(L, std::memory_order_release);
    if (L->Base && I + 1 > Count.load()) Count.store(I + 1);
    return L->Base ? L : nullptr;
}

unsigned char *Arena::Take(uint64_t N)
{
    Lane *L = Get(0);
    if (!L || L->Closed) return nullptr;
    const uint64_t Need = (N + 63) & ~63ull;
    const uint64_t At = L->Next.fetch_add(Need);
    return At + Need <= LaneCap && Reserve(L, At + Need) ? L->Base + At : nullptr;
}

// Writers, N at once or none: a plugin writes a content and a record together, and a thread that held one lane while
// it waited for another could wait for ever on threads doing the same.
bool Arena::Open(std::unique_ptr<Writer> *W, unsigned N)
{
    if (N + 1 > MaxLanes) return false;
    std::unique_lock<std::mutex> G(Fm);
    std::vector<Lane *> Got;
    for (;;)
    {
        Got.clear();
        for (unsigned I = 1; I < MaxLanes && Got.size() < N; ++I)
        {
            Lane *X = Get(I);                                // (made when not there yet)
            if (!X) return false;
            if (!X->Closed && !X->Busy) Got.push_back(X);
        }
        if (Got.size() == N) break;
        Fc.wait(G);
    }
    for (unsigned K = 0; K < N; ++K)
    {
        Got[K]->Busy = true;
        W[K].reset(new Writer);
        W[K]->A = this; W[K]->L = Got[K]; W[K]->At0 = Got[K]->Next.load();
    }
    return true;
}

Arena::Writer::~Writer()
{
    if (!L) return;
    { std::lock_guard<std::mutex> G(A->Fm); L->Busy = false; }
    A->Fc.notify_all();
}

bool Arena::Writer::Write(const void *P, size_t K)
{
    if (Bad || Done) return false;
    if (At0 + N + K > LaneCap || !A->Reserve(L, At0 + N + K)) { Bad = true; return false; }
    std::memcpy(L->Base + At0 + N, P, K);
    N += K;
    return true;
}

// (the lane is the writer's until the writer goes: what it wrote is given out only here)
std::shared_ptr<Flat> Arena::Writer::Finish()
{
    if (Bad || Done) return nullptr;
    Done = true;
    const unsigned char *P = L->Base + At0;
    L->Next.store((At0 + N + 63) & ~63ull);
    return std::make_shared<Flat>(N ? P : nullptr, N, -1, false);
}

bool Arena::Where(const unsigned char *P, unsigned *LaneNo, uint64_t *Off) const
{
    for (unsigned I = 0; I < MaxLanes; ++I)
    {
        const Lane *L = Ls[I].load(std::memory_order_acquire);
        if (!L || !L->Base) continue;
        if (P >= L->Base && P < L->Base + LaneCap) { *LaneNo = I; *Off = static_cast<uint64_t>(P - L->Base); return true; }
    }
    return false;
}

void Arena::Release(const unsigned char *P, uint64_t N)
{
    unsigned Ln = 0; uint64_t Off = 0;
    if (!N || !Where(P, &Ln, &Off)) return;
    const Lane *L = Ls[Ln].load(std::memory_order_acquire);
    const uint64_t A = (Off + kPage - 1) & ~(kPage - 1), Z = (Off + N) & ~(kPage - 1);
    if (Z > A) ::fallocate(L->Fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(A), static_cast<off_t>(Z - A));
}

// Every byte of the arena given back to the disk but these stretches (whole pages of what lies between them): what a
// version's build no longer reads does not wait for the build's end on the builder's disk, and a page of it that was
// not written out yet never is.
void Arena::KeepOnly(const std::vector<std::pair<const unsigned char *, uint64_t>> &Live)
{
    std::vector<std::vector<std::pair<uint64_t, uint64_t>>> By(MaxLanes);
    for (const auto &[P, N] : Live)
    {
        unsigned Ln = 0; uint64_t Off = 0;
        if (N && Where(P, &Ln, &Off)) By[Ln].push_back({ Off, Off + N });
    }
    for (unsigned I = 0; I < MaxLanes; ++I)
    {
        const Lane *L = Ls[I].load(std::memory_order_acquire);
        if (!L || !L->Base) continue;
        std::sort(By[I].begin(), By[I].end());
        const uint64_t Used = std::min<uint64_t>(L->Next.load(), LaneCap);
        uint64_t At = 0;
        auto Free = [&](uint64_t A, uint64_t Z) {
            A = (A + kPage - 1) & ~(kPage - 1); Z &= ~(kPage - 1);
            if (Z > A) ::fallocate(L->Fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(A), static_cast<off_t>(Z - A));
        };
        for (const auto &[A, Z] : By[I]) { if (A > At) Free(At, A); At = std::max(At, Z); }
        if (Used > At) Free(At, Used);
    }
}

void Arena::InVain(const std::string &What, uint64_t N) { if (N) { std::lock_guard<std::mutex> G(Vm); Vn[What] += N; } }
std::map<std::string, uint64_t> Arena::Vain() const { std::lock_guard<std::mutex> G(Vm); return Vn; }

// What the arena holds of the builder's disk now (its files' blocks: what was given back is not counted).
uint64_t Arena::OnDisk() const
{
    uint64_t T = 0;
    for (unsigned I = 0; I < MaxLanes; ++I)
    {
        const Lane *L = Ls[I].load(std::memory_order_acquire);
        struct stat St{};
        if (L && L->Fd >= 0 && ::fstat(L->Fd, &St) == 0) T += static_cast<uint64_t>(St.st_blocks) * 512;
    }
    return T;
}

uint64_t Arena::Used(unsigned I) const
{
    const Lane *L = I < MaxLanes ? Ls[I].load(std::memory_order_acquire) : nullptr;
    return L && L->Base ? std::min<uint64_t>(L->Next.load(), LaneCap) : 0;
}

uint64_t Arena::Used() const
{
    uint64_t T = 0;
    for (unsigned I = 0; I < MaxLanes; ++I) T += Used(I);
    return T;
}

// A lane kept: what is not wanted of it given back to the disk, cut to what was used, and given its name. A lane with
// no name of its own (made with O_TMPFILE) is linked where it is, not a byte moved; one that cannot be (another file
// system, or one without such files) has its wanted bytes copied.
bool Arena::Keep(unsigned I, const std::string &To, const std::vector<std::pair<uint64_t, uint64_t>> &Live, std::string *Error)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    Lane *L = I < MaxLanes ? Ls[I].load() : nullptr;
    if (!L || !L->Base) return Fail(To + ": nothing to keep");
    { std::lock_guard<std::mutex> G(Fm); L->Closed = true; }
    const uint64_t Used = std::min<uint64_t>(L->Next.load(), LaneCap);
    // (the stretches between the wanted ones, whole pages of them)
    uint64_t At = 0;
    auto Free = [&](uint64_t A, uint64_t Z) {
        A = (A + kPage - 1) & ~(kPage - 1); Z &= ~(kPage - 1);
        if (Z > A) ::fallocate(L->Fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(A), static_cast<off_t>(Z - A));
    };
    for (const auto &[A, N] : Live) { if (A > At) Free(At, A); At = std::max(At, A + N); }
    if (Used > At) Free(At, Used);
    if (::ftruncate(L->Fd, static_cast<off_t>(Used)) != 0) return Fail(To + ": " + std::strerror(errno));
    const std::string Tmp = To + ".tmp." + std::to_string(::getpid());
    ::unlink(Tmp.c_str());
    bool Linked = false;
    if (L->Nameless)
    {
        const std::string Proc = "/proc/self/fd/" + std::to_string(L->Fd);
        Linked = ::linkat(AT_FDCWD, Proc.c_str(), AT_FDCWD, Tmp.c_str(), AT_SYMLINK_FOLLOW) == 0;
    }
    if (!Linked)
    {
        const int W = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (W < 0) return Fail(Tmp + ": " + std::strerror(errno));
        Plain(W);
        bool Ok = ::ftruncate(W, static_cast<off_t>(Used)) == 0;
        for (const auto &[A, N] : Live)
            for (uint64_t D = 0; Ok && D < N;)
            {
                const ssize_t K = ::pwrite(W, L->Base + A + D, static_cast<size_t>(std::min<uint64_t>(N - D, 8u << 20)), static_cast<off_t>(A + D));
                if (K <= 0) Ok = false; else D += static_cast<uint64_t>(K);
            }
        ::close(W);
        if (!Ok) { ::unlink(Tmp.c_str()); return Fail(To + ": the disk is full or failing"); }
    }
    if (::rename(Tmp.c_str(), To.c_str()) != 0) { ::unlink(Tmp.c_str()); return Fail(To + ": " + std::strerror(errno)); }
    return true;
}

std::shared_ptr<Flat> Gather::Finish()
{
    if (!N) return std::make_shared<Flat>(nullptr, 0, -1, false);
    unsigned char *To = Ar.Take(N);
    if (!To) return nullptr;
    uint64_t At = 0;
    for (const auto &[P, K] : Spans) { std::memcpy(To + At, P, static_cast<size_t>(K)); At += K; }
    Spans.clear(); Spans.shrink_to_fit();
    return std::make_shared<Flat>(To, N, -1, false);
}

} // namespace Build
