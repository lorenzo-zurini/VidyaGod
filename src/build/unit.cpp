#include "unit.h"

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
bool SeekableTo(const unsigned char *P, uint64_t N, int Level, unsigned T, int Fd, uint32_t *Crc, uint64_t *Written, std::string *Error,
                size_t Frame = UnitWriter::FrameSeek)
{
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
            const size_t C = ZSTD_compress2(Cx, Slot[S].data(), Bound, P + At, In);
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
        if (!WriteAll(Fd, Slot[S].data(), Len[S])) { G.lock(); Failed = true; Err = "a frame was not written"; Cv.notify_all(); break; }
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

} // namespace

// ---- the writer ----------------------------------------------------------------------------------------------------

UnitWriter::UnitWriter(std::string W, int L, unsigned T)
    : Work(std::move(W)), Level(L), Threads(T ? T : std::max(1u, std::thread::hardware_concurrency()))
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

// Content-defined chunks (a gear hash: a boundary where its low 12 bits are zero, chunks of 1 to 64 KiB) with an FNV-1a
// hash of each: what a patch frame's stretch of the base is found by.
template <class Fn> void Chunks(const unsigned char *P, uint64_t N, Fn &&Each)
{
    static const auto Gear = [] { std::array<uint64_t, 256> G{}; uint64_t X = 0x9E3779B97F4A7C15ull; for (auto &V : G) { X ^= X << 13; X ^= X >> 7; X ^= X << 17; V = X; } return G; }();
    uint64_t At = 0;
    while (At < N)
    {
        const uint64_t Max = std::min<uint64_t>(N - At, 64u << 10);
        uint64_t H = 0, L = 0;
        for (; L < Max; ++L) { H = (H << 1) + Gear[P[At + L]]; if (L >= 1024 && (H & 0xFFF) == 0) { ++L; break; } }
        uint64_t F = 0xcbf29ce484222325ull;
        for (uint64_t I = 0; I < L; ++I) { F ^= P[At + I]; F *= 0x100000001b3ull; }
        Each(At, L, F);
        At += L;
    }
}

// A seekable zpatch of the file at P (N bytes) over the base at B (BN bytes), see vgtree::SeekZPatchSource: frames of
// Frame bytes, each compressed with the stretch of the base its chunks are found in (at most 32 MiB, the stretch that
// holds the most of them; none found: the base's same place in proportion) as its prefix, by up to T threads. Gives up
// (false, no error) once the patch passes Limit bytes: storing the file whole wins then.
bool SeekZPatchTo(const unsigned char *P, uint64_t N, const unsigned char *B, uint64_t BN, int Level, unsigned T, int Fd, uint32_t *Crc,
                  uint64_t *Written, std::string *Error, size_t Frame, uint64_t Limit, uint64_t WholeMax = 32u << 20)
{
    const uint64_t Cap = std::max<uint64_t>(WholeMax, 32u << 20), Margin = 1u << 20;
    std::unordered_map<uint64_t, uint64_t> Where;                  // a base chunk's hash -> its first offset
    Chunks(B, BN, [&](uint64_t At, uint64_t, uint64_t H) { Where.emplace(H, At); });
    const uint64_t Frames = std::max<uint64_t>(1, (N + Frame - 1) / Frame);
    std::vector<std::vector<unsigned char>> Out(Frames);
    std::vector<uint64_t> BAt(Frames), BLen(Frames);
    std::atomic<uint64_t> Next{ 0 }, Total{ 0 };
    std::atomic<bool> Over{ false }, Failed{ false };
    auto Worker = [&] {
        ZSTD_CCtx *Cx = ZSTD_createCCtx();
        if (!Cx) { Failed = true; return; }
        for (uint64_t K; !Over && !Failed && (K = Next.fetch_add(1)) < Frames;)
        {
            const uint64_t At = K * Frame, Nk = std::min<uint64_t>(Frame, N - At);
            std::vector<std::pair<uint64_t, uint64_t>> Hits;       // (base offset, length) of the frame's chunks found
            Chunks(P + At, Nk, [&](uint64_t, uint64_t L, uint64_t H) { if (const auto W = Where.find(H); W != Where.end()) Hits.emplace_back(W->second, L); });
            uint64_t S = 0, E = 0;
            // (a base that fits is every frame's prefix whole: files changed a little share no chunk with their old
            // version but most of their bytes, and a stretch by chunks leaves them out: Minecraft's small streams' patches
            // were 4% bigger that way, up to 76% for one; 8 MiB frames reload it rarely)
            if (BN <= Cap) { S = 0; E = BN; }
            else if (Hits.empty())
            {
                const uint64_t C = static_cast<uint64_t>((static_cast<long double>(At) + Nk / 2) * BN / std::max<uint64_t>(N, 1));
                S = C > Cap / 2 ? std::min(C - Cap / 2, BN - Cap) : 0; E = S + Cap;
            }
            else
            {   // the window of Cap bytes holding the most found bytes, then trimmed to what it holds (and a margin)
                std::sort(Hits.begin(), Hits.end());
                uint64_t Best = 0, In = 0; size_t BI = 0, BJ = 0;
                for (size_t I = 0, J = 0; J < Hits.size(); ++J)
                {
                    In += Hits[J].second;
                    while (Hits[J].first + Hits[J].second - Hits[I].first > Cap) In -= Hits[I++].second;
                    if (In > Best) { Best = In; BI = I; BJ = J; }
                }
                S = Hits[BI].first > Margin ? Hits[BI].first - Margin : 0;
                E = std::min(BN, Hits[BJ].first + Hits[BJ].second + Margin);
                if (E - S > Cap) E = S + Cap;
            }
            BAt[K] = S; BLen[K] = E - S;
            int WLog = 10;
            while (WLog < 31 && (uint64_t(1) << WLog) < BLen[K] + Nk) ++WLog;
            ZSTD_CCtx_reset(Cx, ZSTD_reset_session_and_parameters);
            const bool Ok0 = !ZSTD_isError(ZSTD_CCtx_setParameter(Cx, ZSTD_c_compressionLevel, Level))
                && !ZSTD_isError(ZSTD_CCtx_setParameter(Cx, ZSTD_c_checksumFlag, 1))
                && !ZSTD_isError(ZSTD_CCtx_setParameter(Cx, ZSTD_c_windowLog, WLog))
                && !ZSTD_isError(ZSTD_CCtx_setParameter(Cx, ZSTD_c_enableLongDistanceMatching, 1))
                && !ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(Cx, Nk))
                && (BLen[K] == 0 || !ZSTD_isError(ZSTD_CCtx_refPrefix(Cx, B + S, static_cast<size_t>(BLen[K]))));
            if (!Ok0) { Failed = true; break; }
            Out[K].resize(ZSTD_compressBound(static_cast<size_t>(Nk)));
            ZSTD_outBuffer Ob{ Out[K].data(), Out[K].size(), 0 };
            ZSTD_inBuffer Ib{ P + At, static_cast<size_t>(Nk), 0 };
            const size_t Left = ZSTD_compressStream2(Cx, &Ob, &Ib, ZSTD_e_end);   // (compress2 would forget the prefix)
            if (ZSTD_isError(Left) || Left != 0) { Failed = true; break; }
            const size_t C = Ob.pos;
            Out[K].resize(C); Out[K].shrink_to_fit();
            if ((Total += C) > Limit) Over = true;
        }
        ZSTD_freeCCtx(Cx);
    };
    std::vector<std::thread> Pool;
    for (unsigned I = 0; I < std::max(1u, T); ++I) Pool.emplace_back(Worker);
    for (auto &X : Pool) X.join();
    if (Failed) { if (Error) *Error = "a patch frame did not compress"; return false; }
    if (Over) return false;
    std::string Tbl;
    Le(Tbl, Skippable, 4); Le(Tbl, Frames * 24 + 9, 4);
    for (uint64_t K = 0; K < Frames; ++K) { Le(Tbl, Out[K].size(), 4); Le(Tbl, std::min<uint64_t>(Frame, N - K * Frame), 4); Le(Tbl, BAt[K], 8); Le(Tbl, BLen[K], 8); }
    Le(Tbl, Frames, 4); Tbl += '\0'; Le(Tbl, SeekZPatchMagic, 4);
    uint32_t C = 0; uint64_t W = 0;
    for (const auto &O : Out)
    {
        if (!WriteAll(Fd, O.data(), O.size())) { if (Error) *Error = "a patch was not written"; return false; }
        C = Crc32(C, O.data(), O.size()); W += O.size();
    }
    if (!WriteAll(Fd, Tbl.data(), Tbl.size())) { if (Error) *Error = "a patch was not written"; return false; }
    *Crc = Crc32(C, Tbl.data(), Tbl.size()); *Written = W + Tbl.size();
    return true;
}

} // namespace

bool UnitWriter::AddBest(const std::string &Address, const Hashed &H, const unsigned char *TP, const std::string &BaseCid,
                         const std::string &BaseFile, bool *Patched, std::string *Error, unsigned T, size_t Frame, uint64_t WholeBase)
{
    *Patched = false;
    if (Address.empty() || Address.size() > 4096 || Address.find_first_of(std::string("\t\n\r\0", 4)) != std::string::npos)
    { if (Error) *Error = "an address the table cannot hold: " + Address.substr(0, 200); return false; }
    {
        std::lock_guard<std::mutex> G(Mu);
        if (!Made.insert(H.Cid).second) return true;
    }
    if (H.Size == 0) { std::lock_guard<std::mutex> G(Mu); Table.push_back({ Address, "new\t" + Address + "\t0\t" + H.Cid + "\t-\n" }); return true; }
    auto Map = [&](const std::string &Path, uint64_t *Size) -> unsigned char * {
        const int Fd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC);
        if (Fd < 0) return nullptr;
        struct stat St {}; ::fstat(Fd, &St); *Size = static_cast<uint64_t>(St.st_size);
        void *M = *Size ? ::mmap(nullptr, *Size, PROT_READ, MAP_PRIVATE, Fd, 0) : MAP_FAILED;
        ::close(Fd);
        return M == MAP_FAILED ? nullptr : static_cast<unsigned char *>(M);
    };
    const uint64_t TN = H.Size;
    uint64_t BN = 0;
    unsigned char *BP = Map(BaseFile, &BN);
    if (!BP) { if (Error) *Error = BaseFile + ": cannot be read"; return false; }
    Member Plain, Z;
    Plain.Name = "add/" + H.Cid + ".zst";      Plain.Path = Work + "/" + H.Cid + ".zst";
    Z.Name = "patch/" + H.Cid + ".zpatch";     Z.Path = Work + "/" + H.Cid + ".zpatch";
    // the patch first (given up once it passes the file's own size); when it is under an eighth of the file, the whole
    // file is not compressed as well
    int Fd = ::open(Z.Path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    std::string ZErr;
    const bool ZOk = Fd >= 0 && SeekZPatchTo(TP, TN, BP, BN, Level, T ? T : Threads, Fd, &Z.Crc, &Z.Size, &ZErr, Frame, TN, WholeBase);
    if (Fd >= 0) ::close(Fd);
    ::munmap(BP, BN);
    bool Ok = true;
    if (!ZOk || Z.Size * 8 >= TN)
    {
        Fd = ::open(Plain.Path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        Ok = Fd >= 0 && SeekableTo(TP, TN, Level, T ? T : Threads, Fd, &Plain.Crc, &Plain.Size, Error, Frame);
        if (Fd >= 0) ::close(Fd);
    }
    else Plain.Size = UINT64_MAX;                                                  // (not made: the patch wins)
    if (!Ok) { std::error_code Ec; fs::remove(Plain.Path, Ec); fs::remove(Z.Path, Ec); return false; }
    std::error_code Ec;
    std::lock_guard<std::mutex> G(Mu);
    if (ZOk && Z.Size < Plain.Size)
    {
        fs::remove(Plain.Path, Ec);
        Members.push_back(Z);
        Table.push_back({ Address, "zpatch\t" + Address + "\t" + std::to_string(H.Size) + "\t" + H.Cid + "\t" + BaseCid + "\t" + Z.Name + "\n" });
        *Patched = true;
    }
    else
    {
        fs::remove(Z.Path, Ec);
        Members.push_back(Plain);
        Table.push_back({ Address, "new\t" + Address + "\t" + std::to_string(H.Size) + "\t" + H.Cid + "\t" + Plain.Name + "\n" });
    }
    return true;
}

void UnitWriter::AddEnc(const std::string &Enc, uint32_t Version)
{
    const std::string L = "enc\t" + Enc + "\t" + Enc + "\t" + std::to_string(Version) + "\n";   // (a native plugin: its own name)
    std::lock_guard<std::mutex> G(Mu);
    if (std::find(Encs.begin(), Encs.end(), L) == Encs.end()) Encs.push_back(L);
}

void UnitWriter::AddOpen(const std::string &Cid, const std::string &Enc, const std::vector<std::string> &Sides)
{
    std::string In = Cid;
    for (const std::string &S : Sides) In += "," + S;
    const std::string L = "open\t" + In + "\t" + Enc + "\n";
    std::lock_guard<std::mutex> G(Mu);
    if (std::find(Opens.begin(), Opens.end(), L) == Opens.end()) Opens.push_back(L);
}

namespace {
std::string SideList(const std::vector<std::string> &Sides) { std::string R; for (const std::string &S : Sides) R += "," + S; return R; }
bool WriteMember(const std::string &Path, const unsigned char *P, uint64_t N, uint32_t *Crc)
{
    const int Fd = ::open(Path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (Fd < 0) return false;
    const bool Ok = N == 0 || WriteAll(Fd, P, static_cast<size_t>(N));
    ::close(Fd);
    *Crc = Crc32(0, P, static_cast<size_t>(N));
    return Ok;
}
}

bool UnitWriter::AddCoded(const std::string &Address, uint64_t Size, const std::string &Cid, const std::string &Enc,
                          const unsigned char *Record, uint64_t RecordSize, const std::string &ContentCid,
                          const std::vector<std::string> &Sides, std::string *Error, const std::string &RecCid)
{
    {
        std::lock_guard<std::mutex> G(Mu);
        if (!Made.insert(Cid).second) return true;
    }
    if (!RecCid.empty())
    {   // (its record a file of its own, which another line makes)
        std::lock_guard<std::mutex> G(Mu);
        Table.push_back({ Address, "coded\t" + Address + "\t" + std::to_string(Size) + "\t" + Cid + "\t" + Enc + "\t" + RecCid + "\t" + ContentCid + SideList(Sides) + "\n" });
        return true;
    }
    std::string Lower = Enc;
    std::transform(Lower.begin(), Lower.end(), Lower.begin(), [](unsigned char C) { return std::tolower(C); });
    Member M;
    M.Name = "rec/" + Cid + "." + Lower;
    M.Path = Work + "/" + Cid + ".rec";
    M.Size = RecordSize;
    if (!WriteMember(M.Path, Record, RecordSize, &M.Crc)) { if (Error) *Error = M.Path + ": cannot be written"; return false; }
    std::lock_guard<std::mutex> G(Mu);
    Members.push_back(M);
    Table.push_back({ Address, "coded\t" + Address + "\t" + std::to_string(Size) + "\t" + Cid + "\t" + Enc + "\t" + M.Name + "\t" + ContentCid + SideList(Sides) + "\n" });
    return true;
}

void UnitWriter::AddFlat(const std::string &Address, uint64_t Size, const std::string &Cid, const std::string &Runs)
{
    std::lock_guard<std::mutex> G(Mu);
    Table.push_back({ Address, "flat\t" + Address + "\t" + std::to_string(Size) + "\t" + Cid + "\t-\t" + Runs + "\n" });
}

std::vector<std::pair<std::string, std::string>> UnitWriter::LineTexts() const
{
    std::lock_guard<std::mutex> G(Mu);
    std::vector<std::pair<std::string, std::string>> Out;
    Out.reserve(Table.size());
    for (const Line &L : Table) Out.emplace_back(L.Address, L.Text);
    return Out;
}

void UnitWriter::AddRange(const std::string &Address, uint64_t Size, const std::string &Cid, const std::string &SrcCid, uint64_t A, uint64_t B)
{
    std::lock_guard<std::mutex> G(Mu);
    if (!Made.insert(Cid).second) return;
    Table.push_back({ Address, "range\t" + Address + "\t" + std::to_string(Size) + "\t" + Cid + "\t" + SrcCid + "\t" + std::to_string(A) + ".." + std::to_string(B) + "\n" });
}

bool UnitWriter::AddPieces(const std::string &Address, uint64_t Size, const std::string &Cid, const unsigned char *Gap, uint64_t GapSize,
                           const std::string &Pieces, std::string *Error)
{
    {
        std::lock_guard<std::mutex> G(Mu);
        if (!Made.insert(Cid).second) return true;
    }
    std::string Add = "-";
    if (GapSize)
    {
        Member M;
        M.Name = "add/" + Cid + ".zst";
        M.Path = Work + "/" + Cid + ".gap.zst";
        const int Fd = ::open(M.Path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        const bool Ok = Fd >= 0 && SeekableTo(Gap, GapSize, Level, 1, Fd, &M.Crc, &M.Size, Error);
        if (Fd >= 0) ::close(Fd);
        if (!Ok) { if (Error && Error->empty()) *Error = M.Path + ": cannot be written"; return false; }
        std::lock_guard<std::mutex> G(Mu);
        Members.push_back(M);
        Add = M.Name;
    }
    std::lock_guard<std::mutex> G(Mu);
    Table.push_back({ Address, "pieces\t" + Address + "\t" + std::to_string(Size) + "\t" + Cid + "\t" + Add + "\t" + Pieces + "\n" });
    return true;
}

bool UnitWriter::Finish(const std::string &OutPath, std::string *Error)
{
    if (Error) Error->clear();
    if (Table.empty() && Opens.empty()) return false;
    std::sort(Table.begin(), Table.end(), [](const Line &A, const Line &B) { return A.Address < B.Address; });
    std::sort(Encs.begin(), Encs.end());
    std::sort(Opens.begin(), Opens.end());                   // (by CID: "open\t<CID>…")
    std::string Tree = "VGTREE 2\n";
    for (const std::string &L : Encs) Tree += L;
    for (const std::string &L : Opens) Tree += L;
    for (const Line &L : Table) Tree += L.Text;
    if (Tree.size() > (256u << 20) || Table.size() > (1u << 22)) { if (Error) *Error = "the table is over the spec's limits (26.3)"; return false; }
    std::sort(Members.begin(), Members.end(), [](const Member &A, const Member &B) {
        auto Rank = [](const std::string &N) { return N.rfind("add/", 0) == 0 ? 0 : N.rfind("patch/", 0) == 0 ? 1 : N.rfind("rec/", 0) == 0 ? 2 : 3; };
        return Rank(A.Name) != Rank(B.Name) ? Rank(A.Name) < Rank(B.Name) : A.Name < B.Name;
    });

    const std::string Tmp = OutPath + ".tmp";
    const int Fd = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (Fd < 0) { if (Error) *Error = Tmp + ": " + std::strerror(errno); return false; }
    struct Entry { std::string Name; uint64_t Size, Offset; uint32_t Crc; };
    std::vector<Entry> Dir;
    uint64_t At = 0;
    bool Ok = true;
    const uint16_t DosDate = (0 << 9) | (1 << 5) | 1;       // 1980-01-01, 00:00:00
    auto Local = [&](const std::string &Name, uint64_t Size, uint32_t Crc) {
        const bool Z64 = Size >= 0xFFFFFFFFu;
        std::string H;
        Le(H, 0x04034b50, 4); Le(H, Z64 ? 45 : 20, 2);
        bool Ascii = std::all_of(Name.begin(), Name.end(), [](char C) { return static_cast<unsigned char>(C) < 0x80; });
        Le(H, Ascii ? 0 : 0x0800, 2); Le(H, 0, 2); Le(H, 0, 2); Le(H, DosDate, 2); Le(H, Crc, 4);
        Le(H, Z64 ? 0xFFFFFFFFu : Size, 4); Le(H, Z64 ? 0xFFFFFFFFu : Size, 4);
        Le(H, Name.size(), 2); Le(H, Z64 ? 20 : 0, 2);
        H += Name;
        if (Z64) { Le(H, 0x0001, 2); Le(H, 16, 2); Le(H, Size, 8); Le(H, Size, 8); }
        Dir.push_back({ Name, Size, At, Crc });
        Ok = Ok && WriteAll(Fd, H.data(), H.size());
        At += H.size();
    };
    // the table compressed (a stored member holding one zstd frame: the zip stays all stored, read in place): a line per
    // file repeats paths and the solid stream's CID, which text compression all but removes
    {
        std::string Z(ZSTD_compressBound(Tree.size()), '\0');
        const size_t Zn = ZSTD_compress(Z.data(), Z.size(), Tree.data(), Tree.size(), 19);
        if (ZSTD_isError(Zn)) { ::close(Fd); if (Error) *Error = "the table does not compress"; return false; }
        Z.resize(Zn);
        Tree.swap(Z);
    }
    Local("TREE.txt.zst", Tree.size(), Crc32(0, Tree.data(), Tree.size()));
    Ok = Ok && WriteAll(Fd, Tree.data(), Tree.size());
    At += Tree.size();
    for (const Member &M : Members)
    {
        Local(M.Name, M.Size, M.Crc);
        const int In = ::open(M.Path.c_str(), O_RDONLY | O_CLOEXEC);
        uint64_t Left = M.Size;
        while (Ok && In >= 0 && Left) { const ssize_t C = ::copy_file_range(In, nullptr, Fd, nullptr, Left, 0); if (C <= 0) Ok = false; else Left -= static_cast<uint64_t>(C); }
        if (In < 0 || Left) Ok = false;
        if (In >= 0) ::close(In);
        At += M.Size;
    }
    const uint64_t CdAt = At;
    std::string Cd;
    for (const Entry &E : Dir)
    {
        const bool Z64S = E.Size >= 0xFFFFFFFFu, Z64O = E.Offset >= 0xFFFFFFFFu;
        std::string X;
        if (Z64S || Z64O) { std::string V; if (Z64S) { Le(V, E.Size, 8); Le(V, E.Size, 8); } if (Z64O) Le(V, E.Offset, 8); Le(X, 0x0001, 2); Le(X, V.size(), 2); X += V; }
        bool Ascii = std::all_of(E.Name.begin(), E.Name.end(), [](char C) { return static_cast<unsigned char>(C) < 0x80; });
        Le(Cd, 0x02014b50, 4); Le(Cd, (3 << 8) | (X.empty() ? 20 : 45), 2); Le(Cd, X.empty() ? 20 : 45, 2);
        Le(Cd, Ascii ? 0 : 0x0800, 2); Le(Cd, 0, 2); Le(Cd, 0, 2); Le(Cd, DosDate, 2); Le(Cd, E.Crc, 4);
        Le(Cd, Z64S ? 0xFFFFFFFFu : E.Size, 4); Le(Cd, Z64S ? 0xFFFFFFFFu : E.Size, 4);
        Le(Cd, E.Name.size(), 2); Le(Cd, X.size(), 2); Le(Cd, 0, 2); Le(Cd, 0, 2); Le(Cd, 0, 2); Le(Cd, 0, 4);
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
    Ok = Ok && WriteAll(Fd, Cd.data(), Cd.size()) && WriteAll(Fd, End.data(), End.size()) && ::fsync(Fd) == 0;
    ::close(Fd);
    if (!Ok || ::rename(Tmp.c_str(), OutPath.c_str()) != 0) { ::unlink(Tmp.c_str()); if (Error) *Error = OutPath + ": cannot be written"; return false; }
    const int D = ::open(fs::path(OutPath).parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (D >= 0) { ::fsync(D); ::close(D); }
    return true;
}

bool PatchProbe(const unsigned char *P, uint64_t N, const unsigned char *B, uint64_t BN, int Level, unsigned Threads, size_t Frame,
                uint64_t *Bytes, std::string *Error)
{
    const int Fd = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (Fd < 0) { if (Error) *Error = "/dev/null does not open"; return false; }
    uint32_t Crc = 0;
    const bool Ok = SeekZPatchTo(P, N, B, BN, Level, Threads, Fd, &Crc, Bytes, Error, Frame, UINT64_MAX);
    ::close(Fd);
    return Ok;
}

} // namespace Build
