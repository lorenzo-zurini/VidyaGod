#include "vgthreads.h"
#include "unit.h"
#include "delta3.h"

#include <zstd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Build
{

namespace fs = std::filesystem;

// ---- CRC-32, slicing by eight --------------------------------------------------------------------------------------

namespace {
struct CrcTables
{
    uint32_t T[8][256];
    CrcTables()
    {
        for (uint32_t I = 0; I < 256; ++I)
        {
            uint32_t C = I;
            for (int K = 0; K < 8; ++K) C = C & 1 ? 0xEDB88320u ^ (C >> 1) : C >> 1;
            T[0][I] = C;
        }
        for (uint32_t I = 0; I < 256; ++I)
            for (int S = 1; S < 8; ++S) T[S][I] = (T[S - 1][I] >> 8) ^ T[0][T[S - 1][I] & 0xFF];
    }
};
const CrcTables &Tables() { static const CrcTables C; return C; }
}

uint32_t Crc32(uint32_t Crc, const void *Data, size_t N)
{
    const auto &T = Tables().T;
    const auto *P = static_cast<const unsigned char *>(Data);
    uint32_t C = ~Crc;
    for (; N >= 8; P += 8, N -= 8)
    {
        uint32_t A, B;
        std::memcpy(&A, P, 4); std::memcpy(&B, P + 4, 4);
        A ^= C;
        C = T[7][A & 0xFF] ^ T[6][(A >> 8) & 0xFF] ^ T[5][(A >> 16) & 0xFF] ^ T[4][A >> 24] ^
            T[3][B & 0xFF] ^ T[2][(B >> 8) & 0xFF] ^ T[1][(B >> 16) & 0xFF] ^ T[0][B >> 24];
    }
    while (N--) C = T[0][(C ^ *P++) & 0xFF] ^ (C >> 8);
    return ~C;
}

// ---- helpers -------------------------------------------------------------------------------------------------------

namespace {

constexpr uint32_t Skippable = 0x184D2A5E, SeekMagic = 0x8F92EAB1, SeekZPatchMagic = 0x8F92EAB3;   // (vgtree::kSeekZPatchMagic)

bool WriteAll(int Fd, const void *P, size_t N)
{
    const auto *C = static_cast<const char *>(P);
    while (N) { const ssize_t W = ::write(Fd, C, N); if (W < 0) { if (errno == EINTR) continue; return false; } C += W; N -= static_cast<size_t>(W); }
    return true;
}

void Le(std::string &O, uint64_t V, int Bytes) { for (int I = 0; I < Bytes; ++I) O += static_cast<char>(V >> (8 * I)); }

// The seekable zstd of N bytes at P into Fd: frames compressed by up to T threads at once, written in order, with the
// CRC-32 and size of what was written. Memory: a window of compressed frames (4 per thread), never the whole input.
// The bytes are stretches back to back (V, N in all), read where they lie: a frame inside one stretch is compressed
// from there, one across stretches from a worker's own buffer.
bool SeekableTo(const std::vector<vgdelta::Span> &V, uint64_t N, int Level, unsigned T, int Fd, uint32_t *Crc, uint64_t *Written, std::string *Error,
                size_t Frame = UnitWriter::Frame)
{
    std::vector<uint64_t> Start;
    Start.reserve(V.size() + 1);
    { uint64_t At = 0; for (const vgdelta::Span &X : V) { Start.push_back(At); At += X.n; } Start.push_back(At); if (At != N) { if (Error) *Error = "the new bytes do not add up"; return false; } }
    const uint64_t Frames = std::max<uint64_t>(1, (N + Frame - 1) / Frame);
    const size_t Bound = ZSTD_compressBound(Frame);
    const size_t Window = std::max<size_t>(4, size_t(T) * 4);
    std::vector<std::vector<unsigned char>> Slot(Window, std::vector<unsigned char>(Bound));
    std::vector<size_t> Len(Window, 0);
    std::vector<int> State(Window, 0);                      // 0 free, 1 compressing, 2 ready
    std::vector<uint64_t> SlotFrame(Window, 0);
    std::vector<std::pair<uint32_t, uint32_t>> Seek(Frames);
    std::mutex Mu;
    std::condition_variable Cv;
    uint64_t NextTake = 0, NextWrite = 0;
    bool Failed = false;
    std::string Err;

    auto Worker = [&] {
        ZSTD_CCtx *Cx = ZSTD_createCCtx();
        if (!Cx || ZSTD_isError(ZSTD_CCtx_setParameter(Cx, ZSTD_c_compressionLevel, Level)) || ZSTD_isError(ZSTD_CCtx_setParameter(Cx, ZSTD_c_checksumFlag, 1)))
        { std::lock_guard<std::mutex> G(Mu); Failed = true; Err = "no zstd context"; Cv.notify_all(); if (Cx) ZSTD_freeCCtx(Cx); return; }
        std::vector<unsigned char> Own;
        for (;;)
        {
            uint64_t F; size_t S;
            {
                std::unique_lock<std::mutex> G(Mu);
                Cv.wait(G, [&] { return Failed || NextTake >= Frames || State[NextTake % Window] == 0; });
                if (Failed || NextTake >= Frames) break;
                F = NextTake++; S = F % Window; State[S] = 1; SlotFrame[S] = F;
            }
            const uint64_t At = F * Frame;
            const size_t In = static_cast<size_t>(std::min<uint64_t>(Frame, N - std::min(N, At)));
            const unsigned char *From = nullptr;
            if (In)
            {
                size_t K = static_cast<size_t>(std::upper_bound(Start.begin(), Start.end() - 1, At) - Start.begin()) - 1;
                if (At - Start[K] + In <= V[K].n) From = V[K].p + (At - Start[K]);
                else
                {
                    Own.resize(Frame);
                    for (size_t D = 0; D < In; ++K)
                    {
                        const uint64_t O2 = At + D - Start[K];
                        const size_t M = static_cast<size_t>(std::min<uint64_t>(In - D, V[K].n - O2));
                        std::memcpy(Own.data() + D, V[K].p + O2, M);
                        D += M;
                    }
                    From = Own.data();
                }
            }
            const size_t C = ZSTD_compress2(Cx, Slot[S].data(), Bound, From, In);
            std::lock_guard<std::mutex> G(Mu);
            if (ZSTD_isError(C)) { Failed = true; Err = "a frame did not compress"; }
            else { Len[S] = C; State[S] = 2; Seek[F] = { static_cast<uint32_t>(C), static_cast<uint32_t>(In) }; }
            Cv.notify_all();
        }
        ZSTD_freeCCtx(Cx);
    };
    std::vector<std::thread> Pool;
    for (unsigned I = 0; I < std::max(1u, T); ++I) Pool.emplace_back(Worker);
    uint32_t C = 0; uint64_t W = 0;
    while (NextWrite < Frames)
    {
        const size_t S = NextWrite % Window;
        std::unique_lock<std::mutex> G(Mu);
        Cv.wait(G, [&] { return Failed || (State[S] == 2 && SlotFrame[S] == NextWrite); });
        if (Failed) break;
        G.unlock();
        C = Crc32(C, Slot[S].data(), Len[S]);
        if (!WriteAll(Fd, Slot[S].data(), Len[S])) { G.lock(); Failed = true; Err = std::string("a frame was not written: ") + std::strerror(errno); Cv.notify_all(); break; }
        W += Len[S];
        G.lock();
        State[S] = 0; ++NextWrite;
        Cv.notify_all();
    }
    for (auto &Th : Pool) Th.join();
    if (Failed) { if (Error) *Error = Err; return false; }
    std::string Tab;
    Le(Tab, Skippable, 4); Le(Tab, Frames * 8 + 9, 4);
    for (const auto &[Cl, Dl] : Seek) { Le(Tab, Cl, 4); Le(Tab, Dl, 4); }
    Le(Tab, Frames, 4); Tab += '\0'; Le(Tab, SeekMagic, 4);
    C = Crc32(C, Tab.data(), Tab.size());
    if (!WriteAll(Fd, Tab.data(), Tab.size())) { if (Error) *Error = "the seek table was not written"; return false; }
    *Crc = C; *Written = W + Tab.size();
    return true;
}
bool SeekableTo(const unsigned char *P, uint64_t N, int Level, unsigned T, int Fd, uint32_t *Crc, uint64_t *Written, std::string *Error,
                size_t Frame = UnitWriter::Frame)
{
    return SeekableTo(std::vector<vgdelta::Span>{ { P, N } }, N, Level, T, Fd, Crc, Written, Error, Frame);
}
// The most the seekable zstd of N bytes can be: what decides, before a byte is compressed, whether its member of the
// zip is written the ZIP64 way (so the same bytes make the same file, and the member is written where it stays).
uint64_t SeekableBound(uint64_t N, size_t Frame = UnitWriter::Frame)
{
    const uint64_t Frames = std::max<uint64_t>(1, (N + Frame - 1) / Frame);
    return Frames * ZSTD_compressBound(Frame) + Frames * 8 + 17;
}

} // namespace

// ---- the writer ----------------------------------------------------------------------------------------------------

UnitWriter::UnitWriter(std::string W, int L, unsigned T)
    : Work(std::move(W)), Level(L), Threads(T ? T : std::max(1u, vgthreads::Limit()))
{
    std::error_code Ec;
    fs::create_directories(Work, Ec);
}

UnitWriter::~UnitWriter()
{
    std::error_code Ec;
    for (const Member &M : Members) fs::remove(M.Path, Ec);
}

uint64_t UnitWriter::MemberBytes() const
{
    std::lock_guard<std::mutex> G(Mu);
    uint64_t N = 0;
    for (const Member &M : Members) N += M.Size;
    return N;
}

bool UnitWriter::AddNew(const std::string &Address, const Hashed &H, const unsigned char *P, std::string *Error, unsigned T, size_t Frame)
{
    if (Address.empty() || Address.size() > 4096 || Address.find_first_of(std::string("\t\n\r\0", 4)) != std::string::npos)
    { if (Error) *Error = "an address the table cannot hold: " + Address.substr(0, 200); return false; }
    {
        std::lock_guard<std::mutex> G(Mu);
        if (!Made.insert(H.Cid).second) return true;                              // one maker per CID
    }
    std::string Text = "new\t" + Address + "\t" + std::to_string(H.Size) + "\t" + H.Cid + "\t";
    if (H.Size == 0) { std::lock_guard<std::mutex> G(Mu); Table.push_back({ Address, Text + "-\n" }); return true; }
    Member M;
    M.Name = "add/" + H.Cid + ".zst";
    M.Path = Work + "/" + H.Cid + ".zst";
    const int Out = ::open(M.Path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    const bool Ok = Out >= 0 && SeekableTo(P, H.Size, Level, T ? T : Threads, Out, &M.Crc, &M.Size, Error, Frame);
    if (Out >= 0) ::close(Out);
    if (!Ok) { if (Error && Error->empty()) *Error = M.Path + ": cannot be written"; return false; }
    std::lock_guard<std::mutex> G(Mu);
    Members.push_back(M);
    Table.push_back({ Address, Text + M.Name + "\n" });
    return true;
}

namespace {
// A STORE zip of the parts given, in their order: dated 1980-01-01, no extra field but ZIP64's, written beside its
// name, synced and renamed. A part is a file (Path, with its Size and Crc) or bytes.
struct ZPart { std::string Name, Path, Bytes; uint64_t Size = 0; uint32_t Crc = 0; };
bool WriteZip(const std::string &OutPath, const std::vector<ZPart> &Parts, std::string *Error);
} // namespace

bool UnitWriter::Finish(const std::string &OutPath, std::string *Error)
{
    if (Error) Error->clear();
    if (Table.empty()) return false;
    std::sort(Table.begin(), Table.end(), [](const Line &A, const Line &B) { return A.Address < B.Address; });
    std::string Tree = "VGTREE 2\n";
    for (const Line &L : Table) Tree += L.Text;
    if (Tree.size() > (256u << 20) || Table.size() > (1u << 22)) { if (Error) *Error = "the table is over the spec's limits (26.3)"; return false; }
    std::sort(Members.begin(), Members.end(), [](const Member &A, const Member &B) {
        auto Rank = [](const std::string &N) { return N.rfind("add/", 0) == 0 ? 0 : N.rfind("patch/", 0) == 0 ? 1 : N.rfind("rec/", 0) == 0 ? 2 : 3; };
        return Rank(A.Name) != Rank(B.Name) ? Rank(A.Name) < Rank(B.Name) : A.Name < B.Name;
    });

    // the table compressed (a stored member holding one zstd frame: the zip stays all stored, read in place): a line per
    // file repeats paths and the solid stream's CID, which text compression all but removes
    {
        std::string Z(ZSTD_compressBound(Tree.size()), '\0');
        const size_t Zn = ZSTD_compress(Z.data(), Z.size(), Tree.data(), Tree.size(), 19);
        if (ZSTD_isError(Zn)) { if (Error) *Error = "the table does not compress"; return false; }
        Z.resize(Zn);
        Tree.swap(Z);
    }
    std::vector<ZPart> Parts;
    { ZPart T; T.Name = "TREE.txt.zst"; T.Bytes = std::move(Tree); Parts.push_back(std::move(T)); }
    for (const Member &M : Members) Parts.push_back({ M.Name, M.Path, std::string(), M.Size, M.Crc });
    if (!WriteZip(OutPath, Parts, Error)) return false;
    return true;
}

namespace {
const uint16_t kDosDate = (0 << 9) | (1 << 5) | 1;          // 1980-01-01, 00:00:00
bool AsciiName(const std::string &Name) { return std::all_of(Name.begin(), Name.end(), [](char C) { return static_cast<unsigned char>(C) < 0x80; }); }
std::string LocalHeader(const std::string &Name, uint64_t Size, uint32_t Crc, bool Z64)
{
    std::string H;
    Le(H, 0x04034b50, 4); Le(H, Z64 ? 45 : 20, 2);
    Le(H, AsciiName(Name) ? 0 : 0x0800, 2); Le(H, 0, 2); Le(H, 0, 2); Le(H, kDosDate, 2); Le(H, Crc, 4);
    Le(H, Z64 ? 0xFFFFFFFFu : Size, 4); Le(H, Z64 ? 0xFFFFFFFFu : Size, 4);
    Le(H, Name.size(), 2); Le(H, Z64 ? 20 : 0, 2);
    H += Name;
    if (Z64) { Le(H, 0x0001, 2); Le(H, 16, 2); Le(H, Size, 8); Le(H, Size, 8); }
    return H;
}
struct ZEntry { std::string Name; uint64_t Size = 0, Offset = 0; uint32_t Crc = 0; bool Z64 = false; };
// The central directory and the end records of a zip whose members end at CdAt.
std::string ZipEnd(const std::vector<ZEntry> &Dir, uint64_t CdAt)
{
    std::string Cd;
    for (const ZEntry &E : Dir)
    {
        const bool Z64S = E.Z64, Z64O = E.Offset >= 0xFFFFFFFFu;
        std::string X;
        if (Z64S || Z64O) { std::string V; if (Z64S) { Le(V, E.Size, 8); Le(V, E.Size, 8); } if (Z64O) Le(V, E.Offset, 8); Le(X, 0x0001, 2); Le(X, V.size(), 2); X += V; }
        Le(Cd, 0x02014b50, 4); Le(Cd, (3 << 8) | (X.empty() ? 20 : 45), 2); Le(Cd, X.empty() ? 20 : 45, 2);
        Le(Cd, AsciiName(E.Name) ? 0 : 0x0800, 2); Le(Cd, 0, 2); Le(Cd, 0, 2); Le(Cd, kDosDate, 2); Le(Cd, E.Crc, 4);
        Le(Cd, Z64S ? 0xFFFFFFFFu : E.Size, 4); Le(Cd, Z64S ? 0xFFFFFFFFu : E.Size, 4);
        Le(Cd, E.Name.size(), 2); Le(Cd, X.size(), 2); Le(Cd, 0, 2); Le(Cd, 0, 2); Le(Cd, 0, 2); Le(Cd, 0100644u << 16, 4);   // (a regular file anyone may read: unzip gives readable files)
        Le(Cd, Z64O ? 0xFFFFFFFFu : E.Offset, 4);
        Cd += E.Name; Cd += X;
    }
    const bool Z64End = Dir.size() >= 0xFFFF || CdAt >= 0xFFFFFFFFu || Cd.size() >= 0xFFFFFFFFu;
    std::string End;
    if (Z64End)
    {
        const uint64_t Z64At = CdAt + Cd.size();
        Le(End, 0x06064b50, 4); Le(End, 44, 8); Le(End, 45, 2); Le(End, 45, 2); Le(End, 0, 4); Le(End, 0, 4);
        Le(End, Dir.size(), 8); Le(End, Dir.size(), 8); Le(End, Cd.size(), 8); Le(End, CdAt, 8);
        Le(End, 0x07064b50, 4); Le(End, 0, 4); Le(End, Z64At, 8); Le(End, 1, 4);
    }
    Le(End, 0x06054b50, 4); Le(End, 0, 2); Le(End, 0, 2);
    Le(End, Z64End ? 0xFFFF : Dir.size(), 2); Le(End, Z64End ? 0xFFFF : Dir.size(), 2);
    Le(End, Z64End ? 0xFFFFFFFFu : Cd.size(), 4); Le(End, Z64End ? 0xFFFFFFFFu : CdAt, 4); Le(End, 0, 2);
    return Cd + End;
}

// A text file as one zstd frame (level 19, its size and a checksum in the frame), written to Fd where it stands.
bool CompressTextTo(const std::string &TextPath, int Fd, uint32_t *CrcOut, uint64_t *SizeOut)
{
    const int In = ::open(TextPath.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat St{};
    if (In < 0 || ::fstat(In, &St) != 0) { if (In >= 0) ::close(In); return false; }
    ZSTD_CCtx *C = ZSTD_createCCtx();
    bool Ok = C != nullptr;
    if (Ok)
    {
        // (each one taken, or no record: a zstd built without worker threads would write another frame for the same
        // text, and a record is the same bytes on every machine)
        // (four workers, on any machine: the frame depends on the count, never on the cores at hand. A record of two
        // million entries, 600 MB of text, took five minutes on one thread. Dishonored, 26 December)
        // (a window of 512 KiB: a record is paths in order, and what repeats in it repeats nearby. Measured on Oblivion's
        // first version, 388 MB of text: the level's own window of 128 MiB made 61.2 MB in 89 s with 818 MB of memory;
        // this one makes 59.1 MB in 44 s with 54 MB. 26 December)
        for (const auto &[Pm, V] : { std::pair<ZSTD_cParameter, int>{ ZSTD_c_compressionLevel, 19 }, { ZSTD_c_checksumFlag, 1 }, { ZSTD_c_contentSizeFlag, 1 },
                                     { ZSTD_c_nbWorkers, 4 }, { ZSTD_c_windowLog, 19 } })
            Ok = Ok && !ZSTD_isError(ZSTD_CCtx_setParameter(C, Pm, V));
        Ok = Ok && !ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(C, static_cast<unsigned long long>(St.st_size)));
    }
    std::vector<char> Buf(4u << 20), Zb(ZSTD_CStreamOutSize());
    uint32_t Crc = 0;
    uint64_t Size = 0;
    for (bool End = false; Ok && !End;)
    {
        const ssize_t K = ::read(In, Buf.data(), Buf.size());
        if (K < 0) { if (errno == EINTR) continue; Ok = false; break; }
        End = K == 0;
        ZSTD_inBuffer Ib{ Buf.data(), static_cast<size_t>(K), 0 };
        for (;;)
        {
            ZSTD_outBuffer Ob{ Zb.data(), Zb.size(), 0 };
            const size_t Left = ZSTD_compressStream2(C, &Ob, &Ib, End ? ZSTD_e_end : ZSTD_e_continue);
            if (ZSTD_isError(Left) || !WriteAll(Fd, Zb.data(), Ob.pos)) { Ok = false; break; }
            Crc = Crc32(Crc, Zb.data(), Ob.pos); Size += Ob.pos;
            if (End ? Left == 0 : Ib.pos == Ib.size) break;
        }
    }
    if (C) ZSTD_freeCCtx(C);
    ::close(In);
    *CrcOut = Crc; *SizeOut = Size;
    return Ok;
}
} // namespace

namespace {
bool WriteZip(const std::string &OutPath, const std::vector<ZPart> &Parts, std::string *Error)
{
    const std::string Tmp = OutPath + ".tmp";
    const int Fd = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (Fd < 0) { if (Error) *Error = Tmp + ": " + std::strerror(errno); return false; }
    std::vector<ZEntry> Dir;
    uint64_t At = 0;
    bool Ok = true;
    for (const ZPart &M : Parts)
    {
        ZEntry E;
        E.Name = M.Name; E.Offset = At;
        E.Size = M.Path.empty() ? M.Bytes.size() : M.Size;
        E.Crc = M.Path.empty() ? Crc32(0, M.Bytes.data(), M.Bytes.size()) : M.Crc;
        E.Z64 = E.Size >= 0xFFFFFFFFu;
        const std::string H = LocalHeader(E.Name, E.Size, E.Crc, E.Z64);
        Ok = Ok && WriteAll(Fd, H.data(), H.size());
        At += H.size() + E.Size;
        Dir.push_back(E);
        if (M.Path.empty()) { Ok = Ok && WriteAll(Fd, M.Bytes.data(), M.Bytes.size()); continue; }
        const int In = ::open(M.Path.c_str(), O_RDONLY | O_CLOEXEC);
        uint64_t Left = M.Size;
        while (Ok && In >= 0 && Left) { const ssize_t C = ::copy_file_range(In, nullptr, Fd, nullptr, Left, 0); if (C <= 0) Ok = false; else Left -= static_cast<uint64_t>(C); }
        if (In < 0 || Left) Ok = false;
        if (In >= 0) ::close(In);
    }
    const std::string End = ZipEnd(Dir, At);
    Ok = Ok && WriteAll(Fd, End.data(), End.size()) && ::fsync(Fd) == 0;
    ::close(Fd);
    if (!Ok || ::rename(Tmp.c_str(), OutPath.c_str()) != 0) { ::unlink(Tmp.c_str()); if (Error) *Error = OutPath + ": cannot be written"; return false; }
    const int D = ::open(fs::path(OutPath).parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (D >= 0) { ::fsync(D); ::close(D); }
    return true;
}
} // namespace

// The delta's file, each member compressed straight into its place in it (26 December: the record and the new bytes
// were each made as a file of their own and copied in, the new bytes of a large version twice over).
bool WriteDelta(const std::string &Out, const std::string &RecordText, const std::vector<vgdelta::Span> &New, uint64_t NewN,
                int Level, unsigned Threads, std::string *Error, uint64_t MaxText)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    if (Error) Error->clear();
    {   // (a record the reader would refuse is refused here, before an hour of proof finds it: BioShock Infinite, 28 December)
        struct stat Rs{};
        const uint64_t Most = MaxText ? MaxText : delta3::kMaxText;
        if (::stat(RecordText.c_str(), &Rs) == 0 && static_cast<uint64_t>(Rs.st_size) > Most)
            return Fail(Out + ": its record is " + std::to_string(Rs.st_size >> 20) + " MiB of text, and a reader takes " + std::to_string(Most >> 20) + " MiB at most");
    }
    const std::string Tmp = Out + ".tmp";
    const int Fd = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (Fd < 0) return Fail(Tmp + ": " + std::strerror(errno));
    std::vector<ZEntry> Dir;
    uint64_t At = 0;
    std::string Why;
    // a member: room for its header, its bytes as Make writes them, then the header over the room
    auto Member = [&](const std::string &Name, bool Z64, const std::function<bool(uint32_t *, uint64_t *)> &Make) {
        ZEntry E; E.Name = Name; E.Offset = At; E.Z64 = Z64;
        const std::string Room(LocalHeader(Name, 0, 0, Z64).size(), '\0');
        if (!WriteAll(Fd, Room.data(), Room.size())) { Why = Tmp + ": the disk is full or failing"; return false; }
        if (!Make(&E.Crc, &E.Size)) { if (Why.empty()) Why = Tmp + ": " + Name + " could not be compressed or written"; return false; }
        if (!Z64 && E.Size >= 0xFFFFFFFFu) { Why = Name + ": larger than its bound"; return false; }
        const std::string H = LocalHeader(Name, E.Size, E.Crc, Z64);
        if (::pwrite(Fd, H.data(), H.size(), static_cast<off_t>(At)) != static_cast<ssize_t>(H.size())) { Why = Tmp + ": the disk is full or failing"; return false; }
        At += H.size() + E.Size;
        Dir.push_back(std::move(E));
        return true;
    };
    bool Ok = Member("RECORD.txt.zst", false, [&](uint32_t *Crc, uint64_t *Size) { return CompressTextTo(RecordText, Fd, Crc, Size); });
    if (Ok && NewN)
        Ok = Member("NEW.zst", SeekableBound(NewN) >= 0xFFFFFFFFu, [&](uint32_t *Crc, uint64_t *Size) {
            return SeekableTo(New, NewN, Level, Threads ? Threads : std::max(1u, vgthreads::Limit()), Fd, Crc, Size, &Why); });
    if (Ok)
    {
        const std::string End = ZipEnd(Dir, At);
        Ok = WriteAll(Fd, End.data(), End.size()) && ::fsync(Fd) == 0;
        if (!Ok) Why = Tmp + ": the disk is full or failing";
    }
    ::close(Fd);
    if (!Ok || ::rename(Tmp.c_str(), Out.c_str()) != 0) { ::unlink(Tmp.c_str()); return Fail(Why.empty() ? Out + ": cannot be written" : Why); }
    const int D = ::open(fs::path(Out).parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (D >= 0) { ::fsync(D); ::close(D); }
    return true;
}

namespace {
// The members of a delta this builder wrote, as they lie in its file: local header after local header from its start.
struct OldMember { std::string Name; uint64_t DataAt = 0, Size = 0; uint32_t Crc = 0; bool Z64 = false; };
bool OldMembers(int Fd, std::vector<OldMember> *Out)
{
    uint64_t At = 0;
    for (;;)
    {
        unsigned char H[30];
        const ssize_t K = ::pread(Fd, H, sizeof H, static_cast<off_t>(At));
        if (K < 4) return false;
        const auto U = [&](size_t O, int N) { uint64_t V = 0; for (int I = 0; I < N; ++I) V |= static_cast<uint64_t>(H[O + static_cast<size_t>(I)]) << (8 * I); return V; };
        if (U(0, 4) != 0x04034b50) return !Out->empty();              // (the central directory: the members are over)
        if (K < static_cast<ssize_t>(sizeof H) || U(8, 2) != 0) return false;   // (stored, as a delta's members are)
        OldMember M;
        M.Crc = static_cast<uint32_t>(U(14, 4));
        M.Size = U(18, 4);
        const uint64_t NameLen = U(26, 2), ExtraLen = U(28, 2);
        M.Name.assign(NameLen, '\0');
        if (::pread(Fd, M.Name.data(), NameLen, static_cast<off_t>(At + 30)) != static_cast<ssize_t>(NameLen)) return false;
        if (M.Size == 0xFFFFFFFFu)
        {
            unsigned char X[20];
            if (ExtraLen != 20 || ::pread(Fd, X, 20, static_cast<off_t>(At + 30 + NameLen)) != 20 || X[0] != 1 || X[1] != 0) return false;
            M.Size = 0;
            for (int I = 0; I < 8; ++I) M.Size |= static_cast<uint64_t>(X[4 + I]) << (8 * I);
            M.Z64 = true;
        }
        M.DataAt = At + 30 + NameLen + ExtraLen;
        At = M.DataAt + M.Size;
        Out->push_back(std::move(M));
    }
}
} // namespace

bool ReadDeltaRecord(const std::string &Delta, const std::string &TextOut, std::string *Error)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    const int Fd = ::open(Delta.c_str(), O_RDONLY | O_CLOEXEC);
    if (Fd < 0) return Fail(Delta + ": " + std::strerror(errno));
    std::vector<OldMember> Ms;
    const OldMember *Rec = nullptr;
    if (OldMembers(Fd, &Ms)) for (const OldMember &M : Ms) if (M.Name == delta3::kRecord) Rec = &M;
    if (!Rec) { ::close(Fd); return Fail(Delta + ": no delta this builder wrote (its record is not found)"); }
    const int Out = ::open(TextOut.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    ZSTD_DCtx *Dc = ZSTD_createDCtx();
    bool Ok = Out >= 0 && Dc != nullptr;
    std::vector<char> Ib(ZSTD_DStreamInSize()), Ob(ZSTD_DStreamOutSize());
    size_t Last = 1;
    for (uint64_t Done = 0; Ok && Done < Rec->Size;)
    {
        const size_t Want = static_cast<size_t>(std::min<uint64_t>(Ib.size(), Rec->Size - Done));
        if (::pread(Fd, Ib.data(), Want, static_cast<off_t>(Rec->DataAt + Done)) != static_cast<ssize_t>(Want)) { Ok = false; break; }
        Done += Want;
        ZSTD_inBuffer In{ Ib.data(), Want, 0 };
        while (Ok && In.pos < In.size)
        {
            ZSTD_outBuffer Ot{ Ob.data(), Ob.size(), 0 };
            Last = ZSTD_decompressStream(Dc, &Ot, &In);
            Ok = !ZSTD_isError(Last) && WriteAll(Out, Ob.data(), Ot.pos);
        }
    }
    Ok = Ok && Last == 0;                                             // (one whole frame)
    if (Dc) ZSTD_freeDCtx(Dc);
    if (Out >= 0) ::close(Out);
    ::close(Fd);
    return Ok ? true : Fail(Delta + ": its record does not decompress");
}

bool RewriteDelta(const std::string &Out, const std::string &RecordText, const std::string &OldDelta, std::string *Error)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    if (Error) Error->clear();
    {
        struct stat Rs{};
        if (::stat(RecordText.c_str(), &Rs) == 0 && static_cast<uint64_t>(Rs.st_size) > delta3::kMaxText)
            return Fail(Out + ": its record is " + std::to_string(Rs.st_size >> 20) + " MiB of text, and a reader takes " + std::to_string(delta3::kMaxText >> 20) + " MiB at most");
    }
    const int Old = ::open(OldDelta.c_str(), O_RDONLY | O_CLOEXEC);
    if (Old < 0) return Fail(OldDelta + ": " + std::strerror(errno));
    std::vector<OldMember> Ms;
    if (!OldMembers(Old, &Ms)) { ::close(Old); return Fail(OldDelta + ": no delta this builder wrote"); }
    const OldMember *New = nullptr;
    for (const OldMember &M : Ms)
    {
        if (M.Name == delta3::kNew) New = &M;
        else if (M.Name != delta3::kRecord) { ::close(Old); return Fail(OldDelta + ": holds " + M.Name + ", which a delta written anew would lose"); }
    }
    const std::string Tmp = Out + ".tmp";
    const int Fd = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (Fd < 0) { ::close(Old); return Fail(Tmp + ": " + std::strerror(errno)); }
    std::vector<ZEntry> Dir;
    uint64_t At = 0;
    std::string Why;
    auto Member = [&](const std::string &Name, bool Z64, const std::function<bool(uint32_t *, uint64_t *)> &Make) {
        ZEntry E; E.Name = Name; E.Offset = At; E.Z64 = Z64;
        const std::string Room(LocalHeader(Name, 0, 0, Z64).size(), '\0');
        if (!WriteAll(Fd, Room.data(), Room.size())) { Why = Tmp + ": the disk is full or failing"; return false; }
        if (!Make(&E.Crc, &E.Size)) { if (Why.empty()) Why = Tmp + ": " + Name + " could not be written"; return false; }
        if (!Z64 && E.Size >= 0xFFFFFFFFu) { Why = Name + ": larger than its bound"; return false; }
        const std::string H = LocalHeader(Name, E.Size, E.Crc, Z64);
        if (::pwrite(Fd, H.data(), H.size(), static_cast<off_t>(At)) != static_cast<ssize_t>(H.size())) { Why = Tmp + ": the disk is full or failing"; return false; }
        At += H.size() + E.Size;
        Dir.push_back(std::move(E));
        return true;
    };
    bool Ok = Member(delta3::kRecord, false, [&](uint32_t *Crc, uint64_t *Size) { return CompressTextTo(RecordText, Fd, Crc, Size); });
    if (Ok && New)
        Ok = Member(delta3::kNew, New->Z64, [&](uint32_t *Crc, uint64_t *Size) {
            std::vector<char> Buf(4u << 20);
            uint32_t C = 0;
            for (uint64_t Done = 0; Done < New->Size;)
            {
                const size_t Want = static_cast<size_t>(std::min<uint64_t>(Buf.size(), New->Size - Done));
                if (::pread(Old, Buf.data(), Want, static_cast<off_t>(New->DataAt + Done)) != static_cast<ssize_t>(Want)) { Why = OldDelta + ": cut short"; return false; }
                if (!WriteAll(Fd, Buf.data(), Want)) { Why = Tmp + ": the disk is full or failing"; return false; }
                C = Crc32(C, Buf.data(), Want);
                Done += Want;
            }
            if (C != New->Crc) { Why = OldDelta + ": its new bytes are not the ones its own header counted (damaged)"; return false; }
            *Crc = C; *Size = New->Size;
            return true; });
    if (Ok)
    {
        const std::string End = ZipEnd(Dir, At);
        Ok = WriteAll(Fd, End.data(), End.size()) && ::fsync(Fd) == 0;
        if (!Ok) Why = Tmp + ": the disk is full or failing";
    }
    ::close(Fd);
    ::close(Old);
    if (!Ok || ::rename(Tmp.c_str(), Out.c_str()) != 0) { ::unlink(Tmp.c_str()); return Fail(Why.empty() ? Out + ": cannot be written" : Why); }
    const int D = ::open(fs::path(Out).parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (D >= 0) { ::fsync(D); ::close(D); }
    return true;
}

} // namespace Build
