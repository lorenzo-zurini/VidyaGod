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

// The file: Head; the node's CID; then, each starting at a multiple of 8: the entries (Rec, in address order), the
// entries' numbers in (CID, number) order, the laid entries' numbers, and the addresses and CIDs (an entry's CID
// follows its address). Native byte order: the file never leaves the machine that wrote it.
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
    uint64_t Count, Laid, Blob, Flat;
    uint32_t NodeLen, Pad;
};
constexpr char kMagic[8] = { 'V', 'G', 'A', 'N', 'C', 'H', '4', '\n' };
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
    if (H.Count > Len / sizeof(Rec) || H.Laid > H.Count || H.Blob > Len || H.NodeLen > 4096) return Bad("its counts");
    size_t At = sizeof(Head);
    if (At + H.NodeLen > Len) return Bad("its node");
    A->NodeCid.assign(reinterpret_cast<const char *>(A->Map + At), H.NodeLen);
    At = Pad8(At + H.NodeLen);
    const size_t Need = At + Pad8(H.Count * sizeof(Rec)) + Pad8(H.Count * 4) + Pad8(H.Laid * 4) + H.Blob;
    if (Need != Len) return Bad("its size");
    A->N = H.Count; A->NLaid = H.Laid; A->Flat = H.Flat; A->BlobLen = H.Blob;
    A->Recs = reinterpret_cast<const Rec *>(A->Map + At); At += Pad8(H.Count * sizeof(Rec));
    A->CidIx = reinterpret_cast<const uint32_t *>(A->Map + At); At += Pad8(H.Count * 4);
    A->LaidIx = reinterpret_cast<const uint32_t *>(A->Map + At); At += Pad8(H.Laid * 4);
    A->Blob = reinterpret_cast<const char *>(A->Map + At);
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

AnchorWriter::AnchorWriter(std::string P, std::string Nd) : Path(std::move(P)), Node(std::move(Nd))
{
    Fe = std::fopen((Path + ".e").c_str(), "wb+");
    Fb = std::fopen((Path + ".b").c_str(), "wb+");
    Bad = !Fe || !Fb;
    for (void *X : { Fe, Fb }) if (X) std::setvbuf(F(X), nullptr, _IOFBF, 1u << 20);
}

AnchorWriter::~AnchorWriter()
{
    for (void *X : { Fe, Fb }) if (X) std::fclose(F(X));
    for (const char *S : { ".e", ".b", ".tmp" }) ::unlink((Path + S).c_str());
}

bool AnchorWriter::Add(std::string_view Addr, std::string_view Cid, uint64_t Size, bool Laid)
{
    if (Bad) return false;
    if (N && !(std::string_view(Last) < Addr)) { Bad = true; return false; }        // (out of order: a builder's fault)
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
    const size_t ELen = N * sizeof(Anchor::Rec), BLen = static_cast<size_t>(BlobAt);
    void *Em = ELen ? ::mmap(nullptr, ELen, PROT_READ, MAP_SHARED, ::fileno(F(Fe)), 0) : nullptr;
    void *Bm = BLen ? ::mmap(nullptr, BLen, PROT_READ, MAP_SHARED, ::fileno(F(Fb)), 0) : nullptr;
    if (Em == MAP_FAILED || Bm == MAP_FAILED) { if (Em && Em != MAP_FAILED) ::munmap(Em, ELen); if (Bm && Bm != MAP_FAILED) ::munmap(Bm, BLen); return Fail(Error, Path + ": the anchor index could not be mapped"); }
    const auto *Recs = static_cast<const Anchor::Rec *>(Em);
    const char *Blob = static_cast<const char *>(Bm);
    auto CidOf = [&](size_t I) { return std::string_view(Blob + Recs[I].AddrOff + Recs[I].AddrLen, Recs[I].CidLen); };
    std::vector<uint32_t> CidIx(N), LaidIx;
    std::iota(CidIx.begin(), CidIx.end(), 0u);
    std::sort(CidIx.begin(), CidIx.end(), [&](uint32_t A, uint32_t B) { const int C = CidOf(A).compare(CidOf(B)); return C != 0 ? C < 0 : A < B; });
    LaidIx.reserve(NLaid);
    for (size_t I = 0; I < N; ++I) if (Recs[I].Flags & 1) LaidIx.push_back(static_cast<uint32_t>(I));
    Head H{};
    std::memcpy(H.Magic, kMagic, 8);
    H.Count = N; H.Laid = LaidIx.size(); H.Blob = BLen; H.Flat = Flat; H.NodeLen = static_cast<uint32_t>(Node.size());
    const std::string TmpPath = Path + ".tmp";
    const int Fd = ::open(TmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool Ok = Fd >= 0;
    uint64_t At = 0;
    static const char Zeros[8] = {};
    auto Out = [&](const void *P, size_t Len, bool Pad) {
        const char *C = static_cast<const char *>(P);
        for (size_t W = 0; Ok && W < Len;) { const ssize_t K = ::write(Fd, C + W, Len - W); if (K < 0 && errno == EINTR) continue; if (K <= 0) Ok = false; else W += static_cast<size_t>(K); }
        At += Len;
        if (Pad && (At & 7)) { const size_t Z = 8 - (At & 7); if (Ok && ::write(Fd, Zeros, Z) != static_cast<ssize_t>(Z)) Ok = false; At += Z; }
    };
    Out(&H, sizeof H, false);
    Out(Node.data(), Node.size(), true);
    Out(Recs, ELen, true);
    Out(CidIx.data(), CidIx.size() * 4, true);
    Out(LaidIx.data(), LaidIx.size() * 4, true);
    Out(Blob, BLen, false);
    if (Fd >= 0) ::close(Fd);
    if (Em) ::munmap(Em, ELen);
    if (Bm) ::munmap(Bm, BLen);
    if (!Ok || ::rename(TmpPath.c_str(), Path.c_str()) != 0) { ::unlink(TmpPath.c_str()); return Fail(Error, Path + ": the anchor index could not be written"); }
    return true;
}

// ---- the store's copy -----------------------------------------------------------------------------------------------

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
    Z.resize(Zn);
    Store.Put(KeyOf(KindNode, "index4:" + NodeCid), Z);
    return true;
}

bool FetchAnchor(const Table &Store, const std::string &NodeCid, const std::string &ToPath, std::string *Error)
{
    std::string Z;
    if (!Store.Get(KeyOf(KindNode, "index4:" + NodeCid), &Z)) return Fail(Error, "the content store has no anchor index of " + NodeCid);
    const unsigned long long Sz = ZSTD_getFrameContentSize(Z.data(), Z.size());
    if (Sz == ZSTD_CONTENTSIZE_ERROR || Sz == ZSTD_CONTENTSIZE_UNKNOWN || Sz > (64ull << 30)) return Fail(Error, "the anchor index of " + NodeCid + " does not read");
    const std::string Tmp = ToPath + ".tmp." + std::to_string(::getpid());
    const int Fd = ::open(Tmp.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool Ok = Fd >= 0 && ::ftruncate(Fd, static_cast<off_t>(Sz)) == 0;
    void *M = Ok && Sz ? ::mmap(nullptr, static_cast<size_t>(Sz), PROT_READ | PROT_WRITE, MAP_SHARED, Fd, 0) : nullptr;
    if (M == MAP_FAILED) { Ok = false; M = nullptr; }
    Ok = Ok && ZSTD_decompress(M, static_cast<size_t>(Sz), Z.data(), Z.size()) == Sz;
    if (M) ::munmap(M, static_cast<size_t>(Sz));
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
