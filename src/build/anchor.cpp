#include "anchor.h"

#include "store.h"

#include <zstd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <numeric>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Build
{

// The file: Head and the node's CID in its first page; at the second, the entries (Rec, in address order); at Head.BlobAt,
// a page, the addresses and CIDs (an entry's CID follows its address); then, each at a multiple of 8, the entries' numbers
// in (CID, number) order and the laid entries' numbers. Between the entries and the addresses there may be a hole: room
// for the most entries there could have been. So the file is written once, in place, as its entries come (2 January 2027:
// they were gathered in two files and copied into this one. An index is as large as the version it is of, not as what
// changed in it: BioShock Infinite's is 758 MB, written twice for every version that changed a megabyte).
// Native byte order: the file never leaves the machine that wrote it.
struct Anchor::Rec
{
    uint64_t AddrOff, Size, FlatAt;
    uint32_t AddrLen;
    uint16_t CidLen, Flags;        // (Flags 1: laid)
};

namespace {

struct Head
{
    char Magic[8];
    uint64_t Count, Laid, Blob, Flat, BlobAt;
    uint32_t NodeLen, Pad;
};
constexpr size_t kFirst = 4096;                // (where the entries start)
constexpr size_t PadPage(size_t V) { return (V + 4095) & ~size_t(4095); }
constexpr char kMagic[8] = { 'V', 'G', 'A', 'N', 'C', 'H', '5', '\n' };
constexpr size_t Pad8(size_t V) { return (V + 7) & ~size_t(7); }

bool Fail(std::string *Error, const std::string &Why) { if (Error) *Error = Why; return false; }

} // namespace

Anchor::~Anchor() { if (Map) ::munmap(const_cast<unsigned char *>(Map), MapLen); }

std::shared_ptr<Anchor> Anchor::Open(const std::string &Path, std::string *Error)
{
    const int Fd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat St{};
    if (Fd < 0 || ::fstat(Fd, &St) != 0) { if (Fd >= 0) ::close(Fd); Fail(Error, Path + ": " + std::strerror(errno)); return nullptr; }
    const size_t Len = static_cast<size_t>(St.st_size);
    void *M = Len >= sizeof(Head) ? ::mmap(nullptr, Len, PROT_READ, MAP_SHARED, Fd, 0) : MAP_FAILED;
    ::close(Fd);
    if (M == MAP_FAILED) { Fail(Error, Path + ": not an anchor index"); return nullptr; }
    std::shared_ptr<Anchor> A(new Anchor());
    A->Map = static_cast<const unsigned char *>(M); A->MapLen = Len;
    Head H;
    std::memcpy(&H, A->Map, sizeof H);
    auto Bad = [&](const char *Why) { Fail(Error, Path + ": an anchor index that does not read (" + Why + ")"); return nullptr; };
    if (std::memcmp(H.Magic, kMagic, 8) != 0) return Bad("not one");
    // (every count against the file's size before it is multiplied)
    if (H.Count > Len / sizeof(Rec) || H.Laid > H.Count || H.Blob > Len || H.NodeLen > kFirst - sizeof(Head) || Len < kFirst) return Bad("its counts");
    A->NodeCid.assign(reinterpret_cast<const char *>(A->Map + sizeof(Head)), H.NodeLen);
    if (H.BlobAt % kFirst || H.BlobAt > Len || H.BlobAt < kFirst + H.Count * sizeof(Rec)) return Bad("its places");
    size_t At = Pad8(H.BlobAt + H.Blob);
    if (At + Pad8(H.Count * 4) + H.Laid * 4 != Len) return Bad("its size");
    A->N = H.Count; A->NLaid = H.Laid; A->Flat = H.Flat; A->BlobLen = H.Blob;
    A->Recs = reinterpret_cast<const Rec *>(A->Map + kFirst);
    A->Blob = reinterpret_cast<const char *>(A->Map + H.BlobAt);
    A->CidIx = reinterpret_cast<const uint32_t *>(A->Map + At); At += Pad8(H.Count * 4);
    A->LaidIx = reinterpret_cast<const uint32_t *>(A->Map + At);
    uint64_t Flat = 0;
    size_t Laid = 0;
    for (size_t I = 0; I < A->N; ++I)
    {
        const Rec &R = A->Recs[I];
        if (R.AddrOff > H.Blob || uint64_t(R.AddrLen) + R.CidLen > H.Blob - R.AddrOff) return Bad("an entry's address");
        if (I && !(A->At(I - 1).Addr < A->At(I).Addr)) return Bad("its order");
        if (R.Flags & 1) { if (R.FlatAt != Flat || Laid >= H.Laid || A->LaidIx[Laid] != I) return Bad("its layout"); Flat += R.Size; ++Laid; }
        if (A->CidIx[I] >= A->N) return Bad("its CIDs");
    }
    if (Laid != H.Laid || Flat != H.Flat) return Bad("its layout");
    return A;
}

Anchor::Entry Anchor::At(size_t I) const
{
    const Rec &R = Recs[I];
    Entry E;
    E.Addr = std::string_view(Blob + R.AddrOff, R.AddrLen);
    E.Cid = std::string_view(Blob + R.AddrOff + R.AddrLen, R.CidLen);
    E.Size = R.Size; E.Laid = (R.Flags & 1) != 0; E.FlatAt = R.FlatAt;
    return E;
}

size_t Anchor::Lower(std::string_view Addr) const
{
    size_t Lo = 0, Hi = N;
    while (Lo < Hi) { const size_t Mid = Lo + (Hi - Lo) / 2; if (At(Mid).Addr < Addr) Lo = Mid + 1; else Hi = Mid; }
    return Lo;
}

size_t Anchor::Find(std::string_view Addr) const
{
    const size_t I = Lower(Addr);
    return I < N && At(I).Addr == Addr ? I : None;
}

std::pair<size_t, size_t> Anchor::Under(std::string_view Addr) const
{
    std::string P(Addr);
    P += '#';
    const size_t A = Lower(P);
    P.back() = '$';                                         // ('#' + 1: the first address past every "<Addr>#…")
    return { A, Lower(P) };
}

size_t Anchor::FindCid(std::string_view Cid) const
{
    size_t Lo = 0, Hi = N;
    while (Lo < Hi) { const size_t Mid = Lo + (Hi - Lo) / 2; if (At(CidIx[Mid]).Cid < Cid) Lo = Mid + 1; else Hi = Mid; }
    return Lo < N && At(CidIx[Lo]).Cid == Cid ? CidIx[Lo] : None;
}

size_t Anchor::LaidBefore(uint64_t Off) const
{
    size_t Lo = 0, Hi = NLaid;
    while (Lo < Hi) { const size_t Mid = Lo + (Hi - Lo) / 2; if (Recs[LaidIx[Mid]].FlatAt <= Off) Lo = Mid + 1; else Hi = Mid; }
    return Lo ? Lo - 1 : None;
}

// ---- writing --------------------------------------------------------------------------------------------------------

namespace {
FILE *F(void *P) { return static_cast<FILE *>(P); }
bool Put(void *To, const void *P, size_t N) { return N == 0 || std::fwrite(P, 1, N, F(To)) == N; }
}

AnchorWriter::AnchorWriter(std::string P, std::string Nd, size_t Most_) : Path(std::move(P)), Node(std::move(Nd)), Most(Most_)
{
    BlobStart = PadPage(kFirst + Most * sizeof(Anchor::Rec));
    Fe = std::fopen((Path + ".tmp").c_str(), "wb+");
    Fb = Fe ? std::fopen((Path + ".tmp").c_str(), "rb+") : nullptr;
    for (void *X : { Fe, Fb }) if (X) std::setvbuf(F(X), nullptr, _IOFBF, 1u << 20);
    Bad = !Fe || !Fb || ::fseeko(F(Fe), static_cast<off_t>(kFirst), SEEK_SET) != 0 || ::fseeko(F(Fb), static_cast<off_t>(BlobStart), SEEK_SET) != 0;
}

AnchorWriter::~AnchorWriter()
{
    for (void *X : { Fe, Fb }) if (X) std::fclose(F(X));
    ::unlink((Path + ".tmp").c_str());                       // (gone already when Finish gave it its name)
}

bool AnchorWriter::Add(std::string_view Addr, std::string_view Cid, uint64_t Size, bool Laid)
{
    if (Bad) return false;
    if (N && !(std::string_view(Last) < Addr)) { Bad = true; return false; }        // (out of order: a builder's fault)
    if (N >= Most) { Bad = true; return false; }                                     // (more than there could be: a builder's fault)
    if (Addr.size() > 0xFFFFFFFFu || Cid.size() > 0xFFFF || N >= 0xFFFFFFFFu) { Bad = true; return false; }
    Anchor::Rec R{};
    R.AddrOff = BlobAt; R.Size = Size; R.AddrLen = static_cast<uint32_t>(Addr.size()); R.CidLen = static_cast<uint16_t>(Cid.size());
    R.Flags = Laid ? 1 : 0;
    if (Laid) { R.FlatAt = Flat; Flat += Size; ++NLaid; }
    Bad = !Put(Fb, Addr.data(), Addr.size()) || !Put(Fb, Cid.data(), Cid.size()) || !Put(Fe, &R, sizeof R);
    BlobAt += Addr.size() + Cid.size();
    Last.assign(Addr);
    ++N;
    return !Bad;
}

bool AnchorWriter::Finish(std::string *Error)
{
    if (Bad) return Fail(Error, Path + ": the anchor index could not be written");
    for (void *X : { Fe, Fb }) if (std::fflush(F(X)) != 0) return Fail(Error, Path + ": the anchor index could not be written");
    const size_t BLen = static_cast<size_t>(BlobAt);
    const int Fd = ::fileno(F(Fe));
    const size_t MLen = BlobStart + BLen;
    void *M = N ? ::mmap(nullptr, MLen, PROT_READ, MAP_SHARED, Fd, 0) : nullptr;
    if (M == MAP_FAILED) return Fail(Error, Path + ": the anchor index does not map");
    const auto *Recs = reinterpret_cast<const Anchor::Rec *>(static_cast<const char *>(M) + kFirst);
    const char *Blob = static_cast<const char *>(M) + BlobStart;
    auto CidOf = [&](size_t I) { return std::string_view(Blob + Recs[I].AddrOff + Recs[I].AddrLen, Recs[I].CidLen); };
    std::vector<uint32_t> CidIx(N), LaidIx;
    std::iota(CidIx.begin(), CidIx.end(), 0u);
    std::sort(CidIx.begin(), CidIx.end(), [&](uint32_t A, uint32_t B) { const int C = CidOf(A).compare(CidOf(B)); return C != 0 ? C < 0 : A < B; });
    LaidIx.reserve(NLaid);
    for (size_t I = 0; I < N; ++I) if (Recs[I].Flags & 1) LaidIx.push_back(static_cast<uint32_t>(I));
    if (M) ::munmap(M, MLen);
    Head H{};
    std::memcpy(H.Magic, kMagic, 8);
    H.Count = N; H.Laid = LaidIx.size(); H.Blob = BLen; H.Flat = Flat; H.BlobAt = BlobStart; H.NodeLen = static_cast<uint32_t>(Node.size());
    if (Node.size() > kFirst - sizeof H) return Fail(Error, Path + ": a node's CID of " + std::to_string(Node.size()) + " bytes");
    auto Out = [&](const void *P, size_t Len, uint64_t At) {
        const char *C = static_cast<const char *>(P);
        for (size_t W = 0; W < Len;)
        {
            const ssize_t K = ::pwrite(Fd, C + W, Len - W, static_cast<off_t>(At + W));
            if (K < 0 && errno == EINTR) continue;
            if (K <= 0) return false;
            W += static_cast<size_t>(K);
        }
        return true;
    };
    const uint64_t CidAt = Pad8(BlobStart + BLen), LaidIxAt = CidAt + Pad8(N * 4);
    const bool Ok = ::ftruncate(Fd, static_cast<off_t>(LaidIxAt + LaidIx.size() * 4)) == 0
        && Out(CidIx.data(), N * 4, CidAt) && Out(LaidIx.data(), LaidIx.size() * 4, LaidIxAt)
        && Out(Node.data(), Node.size(), sizeof H) && Out(&H, sizeof H, 0);
    if (!Ok || ::rename((Path + ".tmp").c_str(), Path.c_str()) != 0) return Fail(Error, Path + ": the anchor index could not be written");
    return true;
}

// ---- the store's copy: a file of its own in the store's folder, never one of the table's values. (As a value it was
// written to a run's heap, copied into the run, and copied again each time the runs were merged.)

namespace { std::string KeptAt(const Table &Store, const std::string &Id) { return Store.Folder() + "/index5-" + Id + ".zst"; } }

bool StoreAnchor(Table &Store, const std::string &NodeCid, const std::string &Path, std::string *Error)
{
    const int Fd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat St{};
    if (Fd < 0 || ::fstat(Fd, &St) != 0) { if (Fd >= 0) ::close(Fd); return Fail(Error, Path + ": " + std::strerror(errno)); }
    const size_t Len = static_cast<size_t>(St.st_size);
    void *M = Len ? ::mmap(nullptr, Len, PROT_READ, MAP_SHARED, Fd, 0) : nullptr;
    ::close(Fd);
    if (M == MAP_FAILED) return Fail(Error, Path + ": does not map");
    std::string Z(ZSTD_compressBound(Len), '\0');
    const size_t Zn = ZSTD_compress(Z.data(), Z.size(), M, Len, 3);
    if (M) ::munmap(M, Len);
    if (ZSTD_isError(Zn)) return Fail(Error, "the anchor index does not compress");
    const std::string To = KeptAt(Store, NodeCid), Tmp = To + ".tmp";
    const int W = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool Ok = W >= 0;
    for (size_t D = 0; Ok && D < Zn;)
    {
        const ssize_t K = ::write(W, Z.data() + D, Zn - D);
        if (K < 0 && errno == EINTR) continue;
        if (K <= 0) Ok = false; else D += static_cast<size_t>(K);
    }
    // (on the disk before the store's own records and the node are: what a build resumes by names nothing that is not)
    Ok = Ok && ::fsync(W) == 0;
    if (W >= 0) ::close(W);
    if (!Ok || ::rename(Tmp.c_str(), To.c_str()) != 0) { ::unlink(Tmp.c_str()); return Fail(Error, To + ": the anchor index could not be kept"); }
    return true;
}

bool FetchAnchor(const Table &Store, const std::string &NodeCid, const std::string &ToPath, std::string *Error)
{
    const std::string From = KeptAt(Store, NodeCid);
    const int In = ::open(From.c_str(), O_RDONLY | O_CLOEXEC);
    if (In < 0) return Fail(Error, "the content store has no anchor index of " + NodeCid);
    struct stat St{};
    void *Z = ::fstat(In, &St) == 0 && St.st_size > 0 ? ::mmap(nullptr, static_cast<size_t>(St.st_size), PROT_READ, MAP_SHARED, In, 0) : MAP_FAILED;
    ::close(In);
    if (Z == MAP_FAILED) return Fail(Error, "the anchor index of " + NodeCid + " does not read");
    const size_t Zn = static_cast<size_t>(St.st_size);
    const unsigned long long Sz = ZSTD_getFrameContentSize(Z, Zn);
    if (Sz == ZSTD_CONTENTSIZE_ERROR || Sz == ZSTD_CONTENTSIZE_UNKNOWN || Sz > (64ull << 30)) { ::munmap(Z, Zn); return Fail(Error, "the anchor index of " + NodeCid + " does not read"); }
    const std::string Tmp = ToPath + ".tmp." + std::to_string(::getpid());
    const int Fd = ::open(Tmp.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    // (a page of zeros is not written: the room between the entries and their addresses is a hole here too)
    bool Ok = Fd >= 0 && ::ftruncate(Fd, static_cast<off_t>(Sz)) == 0;
    ZSTD_DCtx *D = Ok ? ZSTD_createDCtx() : nullptr;
    std::vector<char> Buf(4u << 20);
    static const char Zeros[4096] = {};
    ZSTD_inBuffer Ib{ Z, Zn, 0 };
    uint64_t At = 0;
    size_t Left = 1;
    Ok = D != nullptr;
    while (Ok && Left != 0)
    {
        size_t Have = 0;                                     // (the buffer full, or the frame at its end)
        while (Ok && Have < Buf.size() && Left != 0)
        {
            ZSTD_outBuffer Ob{ Buf.data(), Buf.size(), Have };
            const size_t Was = Ib.pos;
            Left = ZSTD_decompressStream(D, &Ob, &Ib);
            if (ZSTD_isError(Left) || (Ob.pos == Have && Ib.pos == Was)) Ok = false;
            Have = Ob.pos;
        }
        Ok = Ok && At + Have <= Sz;
        for (size_t P = 0; Ok && P < Have;)
        {
            const size_t K = std::min<size_t>(4096, Have - P);
            if (std::memcmp(Buf.data() + P, Zeros, K) == 0) { P += K; continue; }
            size_t E = P + K;
            while (E < Have && std::memcmp(Buf.data() + E, Zeros, std::min<size_t>(4096, Have - E)) != 0) E += std::min<size_t>(4096, Have - E);
            for (size_t W = P; Ok && W < E;)
            {
                const ssize_t N = ::pwrite(Fd, Buf.data() + W, E - W, static_cast<off_t>(At + W));
                if (N < 0 && errno == EINTR) continue;
                if (N <= 0) Ok = false; else W += static_cast<size_t>(N);
            }
            P = E;
        }
        At += Have;
    }
    Ok = Ok && At == Sz;
    if (D) ZSTD_freeDCtx(D);
    ::munmap(Z, Zn);
    if (Fd >= 0) ::close(Fd);
    if (!Ok || ::rename(Tmp.c_str(), ToPath.c_str()) != 0) { ::unlink(Tmp.c_str()); return Fail(Error, ToPath + ": the anchor index of " + NodeCid + " could not be written out"); }
    return true;
}

std::string AnchorText(const Anchor &X)
{
    std::string T = "VGANCHOR 4\nnode\t" + std::string(X.Node()) + "\n";
    for (size_t I = 0; I < X.Count(); ++I)
    {
        const Anchor::Entry E = X.At(I);
        T.append(E.Addr); T += '\t'; T.append(E.Cid); T += '\t'; T += std::to_string(E.Size); T += E.Laid ? "\tL" : "\t-";
        T += '\n';
    }
    return T;
}

} // namespace Build
