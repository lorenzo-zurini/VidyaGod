#include "hasher.h"
#include "sha256x8.h"
#include "cid.h"

#include <algorithm>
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

Hashed HashFile(const std::string &Path, unsigned Threads, std::string *Error)
{
    Hashed R;
    const int Fd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC);
    if (Fd < 0) { if (Error) *Error = Path + ": " + std::strerror(errno); return R; }
    struct stat St {};
    if (::fstat(Fd, &St) != 0 || !S_ISREG(St.st_mode)) { if (Error) *Error = Path + ": not a regular file"; ::close(Fd); return R; }
    R.Size = static_cast<uint64_t>(St.st_size);
    const size_t N = static_cast<size_t>((R.Size + Piece - 1) / Piece);
    R.Pieces.resize(N);
    if (N == 0) { ::close(Fd); R.Cid = Cid::OfPieces(R.Pieces, 0); return R; }
    void *Map = ::mmap(nullptr, R.Size, PROT_READ, MAP_PRIVATE, Fd, 0);
    if (Map == MAP_FAILED) { if (Error) *Error = Path + ": " + std::strerror(errno); ::close(Fd); return Hashed{}; }
    ::madvise(Map, R.Size, MADV_SEQUENTIAL);
    const auto *Base = static_cast<const unsigned char *>(Map);

    // Work in batches of eight whole pieces, handed out in file order so the threads read close to sequentially; the
    // last piece (short, or the only one) is hashed alone. Pages behind the slowest finished batch are dropped.
    const size_t Whole = R.Size % Piece ? N - 1 : N;
    const size_t Batches = (Whole + Lanes - 1) / Lanes;
    unsigned T = Threads ? Threads : std::max(1u, std::thread::hardware_concurrency());
    T = static_cast<unsigned>(std::min<size_t>(T, std::max<size_t>(1, Batches)));
    std::atomic<size_t> Next{ 0 };
    auto Work = [&] {
        for (;;)
        {
            const size_t B = Next.fetch_add(1);
            if (B >= Batches) return;
            const size_t First = B * Lanes, Count = std::min(Lanes, Whole - First);
            HashPieces(Base + First * Piece, Count, R.Pieces.data() + First);
            ::madvise(const_cast<unsigned char *>(Base) + First * Piece, Count * Piece, MADV_DONTNEED);
        }
    };
    std::vector<std::thread> Pool;
    for (unsigned I = 1; I < T; ++I) Pool.emplace_back(Work);
    Work();
    for (auto &Th : Pool) Th.join();
    if (Whole < N) Cid::Sha256Into(Base + Whole * Piece, static_cast<size_t>(R.Size - Whole * Piece), R.Pieces.back().data());
    ::munmap(Map, R.Size);
    ::posix_fadvise(Fd, 0, 0, POSIX_FADV_DONTNEED);
    ::close(Fd);
    R.Cid = Cid::OfPieces(R.Pieces, R.Size);
    return R;
}

} // namespace Build
