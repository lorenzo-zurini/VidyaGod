#include "vgthreads.h"
#include "hasher.h"
#include "sha256x8.h"
#include "cid.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <thread>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Build
{

namespace {
constexpr size_t Piece = Cid::PieceBytes;
constexpr size_t Lanes = 8;
}

void HashPieces(const unsigned char *Data, size_t N, Digest *Out)
{
    size_t I = 0;
    for (; I + Lanes <= N; I += Lanes)
    {
        const unsigned char *Msg[Lanes];
        for (size_t L = 0; L < Lanes; ++L) Msg[L] = Data + (I + L) * Piece;
        Sha256x8(Msg, Piece, reinterpret_cast<unsigned char (*)[32]>(Out + I));
    }
    if (I == N) return;
    // A short batch: the spare lanes repeat its first piece, and only the real lanes' digests are kept.
    const unsigned char *Msg[Lanes];
    unsigned char Tmp[Lanes][32];
    for (size_t L = 0; L < Lanes; ++L) Msg[L] = Data + (I + std::min(L, N - I - 1)) * Piece;
    Sha256x8(Msg, Piece, Tmp);
    for (size_t L = 0; I + L < N; ++L) std::memcpy(Out[I + L].data(), Tmp[L], 32);
}

PieceHasher::PieceHasher() : Batch(Lanes * Piece) {}

void PieceHasher::Feed(const void *Data, size_t N)
{
    const auto *P = static_cast<const unsigned char *>(Data);
    Out.Size += N;
    while (N)
    {
        const size_t K = std::min(N, Batch.size() - Have);
        std::memcpy(Batch.data() + Have, P, K);
        Have += K; P += K; N -= K;
        if (Have == Batch.size())
        {
            const size_t At = Out.Pieces.size();
            Out.Pieces.resize(At + Lanes);
            HashPieces(Batch.data(), Lanes, Out.Pieces.data() + At);
            Have = 0;
        }
    }
}

Hashed PieceHasher::Finish()
{
    const size_t Whole = Have / Piece, Rest = Have % Piece;
    const size_t At = Out.Pieces.size();
    Out.Pieces.resize(At + Whole + (Rest ? 1 : 0));
    HashPieces(Batch.data(), Whole, Out.Pieces.data() + At);
    if (Rest) Cid::Sha256Into(Batch.data() + Whole * Piece, Rest, Out.Pieces.back().data());
    Out.Cid = Cid::OfPieces(Out.Pieces, Out.Size);
    Batch.clear(); Batch.shrink_to_fit(); Have = 0;
    return std::move(Out);
}

void SampleFingerprints(const unsigned char *P, size_t N, std::vector<uint64_t> &Out)
{
    static const auto Gear = [] { std::array<uint64_t, 256> G{}; uint64_t X = 0x9E3779B97F4A7C15ull; for (auto &g : G) { X ^= X << 13; X ^= X >> 7; X ^= X << 17; g = X; } return G; }();
    constexpr uint64_t Mask = (1u << 13) - 1;                    // about 8 KiB a chunk
    constexpr size_t Min = 2048, Max = 65536;
    uint64_t H = 0, F = 0xcbf29ce484222325ull;
    size_t Len = 0;
    for (size_t I = 0; I < N; ++I)
    {
        const unsigned char C = P[I];
        H = (H << 1) + Gear[C];
        F = (F ^ C) * 0x100000001b3ull;
        ++Len;
        if ((Len >= Min && (H & Mask) == 0) || Len >= Max || I + 1 == N)
        {
            if (Len >= Min && (F & 7) == 0) Out.push_back(F);   // one chunk in eight, by its own content
            H = 0; F = 0xcbf29ce484222325ull; Len = 0;
        }
    }
}

Hashed HashBytes(const unsigned char *Base, uint64_t Size, unsigned Threads, std::vector<uint64_t> *Fingerprints, bool DropMappedPages)
{
    Hashed R;
    R.Size = Size;
    const size_t N = static_cast<size_t>((R.Size + Piece - 1) / Piece);
    R.Pieces.resize(N);
    if (N == 0) { R.Cid = Cid::OfPieces(R.Pieces, 0); return R; }

    // Work in batches of eight whole pieces, handed out in order so the threads read close to sequentially; the last
    // piece (short, or the only one) is hashed alone. A file's mapped pages are dropped behind each batch.
    const size_t Whole = R.Size % Piece ? N - 1 : N;
    const size_t Batches = (Whole + Lanes - 1) / Lanes;
    unsigned T = Threads ? Threads : std::max(1u, vgthreads::Limit());
    T = static_cast<unsigned>(std::min<size_t>(T, std::max<size_t>(1, Batches)));
    std::atomic<size_t> Next{ 0 };
    std::vector<std::vector<uint64_t>> PieceFp(Fingerprints ? N : 0);
    auto Work = [&] {
        for (;;)
        {
            const size_t B = Next.fetch_add(1);
            if (B >= Batches) return;
            const size_t First = B * Lanes, Count = std::min(Lanes, Whole - First);
            HashPieces(Base + First * Piece, Count, R.Pieces.data() + First);
            if (Fingerprints)
                for (size_t I = 0; I < Count; ++I) SampleFingerprints(Base + (First + I) * Piece, Piece, PieceFp[First + I]);
            if (DropMappedPages) ::madvise(const_cast<unsigned char *>(Base) + First * Piece, Count * Piece, MADV_DONTNEED);
        }
    };
    std::vector<std::thread> Pool;
    for (unsigned I = 1; I < T; ++I) Pool.emplace_back(Work);
    Work();
    for (auto &Th : Pool) Th.join();
    if (Whole < N)
    {
        Cid::Sha256Into(Base + Whole * Piece, static_cast<size_t>(R.Size - Whole * Piece), R.Pieces.back().data());
        if (Fingerprints) SampleFingerprints(Base + Whole * Piece, static_cast<size_t>(R.Size - Whole * Piece), PieceFp[Whole]);
    }
    if (Fingerprints) for (auto &V : PieceFp) Fingerprints->insert(Fingerprints->end(), V.begin(), V.end());
    R.Cid = Cid::OfPieces(R.Pieces, R.Size);
    return R;
}

Hashed HashFile(const std::string &Path, unsigned Threads, std::string *Error, std::vector<uint64_t> *Fingerprints)
{
    const int Fd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC);
    if (Fd < 0) { if (Error) *Error = Path + ": " + std::strerror(errno); return Hashed{}; }
    struct stat St {};
    if (::fstat(Fd, &St) != 0 || !S_ISREG(St.st_mode)) { if (Error) *Error = Path + ": not a regular file"; ::close(Fd); return Hashed{}; }
    const uint64_t Size = static_cast<uint64_t>(St.st_size);
    if (Size == 0) { ::close(Fd); return HashBytes(nullptr, 0, 1, Fingerprints); }
    void *Map = ::mmap(nullptr, Size, PROT_READ, MAP_PRIVATE, Fd, 0);
    if (Map == MAP_FAILED) { if (Error) *Error = Path + ": " + std::strerror(errno); ::close(Fd); return Hashed{}; }
    ::madvise(Map, Size, MADV_SEQUENTIAL);
    Hashed R = HashBytes(static_cast<const unsigned char *>(Map), Size, Threads, Fingerprints, true);
    ::munmap(Map, Size);
    ::posix_fadvise(Fd, 0, 0, POSIX_FADV_DONTNEED);
    ::close(Fd);
    return R;
}

} // namespace Build
