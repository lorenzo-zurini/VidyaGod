#include "cidcache.h"
#include <zstd.h>

#include "bytesource.h"     // VidyaGodFS: FdByteSource, SliceByteSource
#include "cid.h"            // Cid::OfContent: the library's content recipe
#include "cidstore.h"       // VidyaGodFS: the recipes a mount reads, made here to check them
#include "commonutils.h"    // Log*
#include "hostio.h"         // VidyaGodFS: HostIO::Open
#include "node10.h"         // Node10::Is: a folder's node files are not storage
#include "progress.h"       // Progress: --progress lines (index, gather, check, write)
#include "pluginsource.h"    // VidyaGodFS: native format plugins (src/plugins): open and coded lines by them
#include "ziplayer.h"       // VidyaGodFS: BuildZipIndex, ZipDataOffset
#include "viewmode.h"       // VidyaGodFS: RunView, ViewFileBytes (an `open` line's members)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <link.h>          // dl_iterate_phdr: the build ID of the program
#endif

namespace fs = std::filesystem;
using nlohmann::json;

namespace CidCache
{
int RecipeSaveSeconds = 60;
std::function<void()> OnRecipesSaved;
std::function<void(size_t)> OnInlineHeld;
size_t InlineRecipes = 16384;
uint64_t CheckedSideBytes = 8ull << 20;
size_t SortRunBytes = 64u << 20;
std::function<bool(const std::string &, uint64_t, size_t)> OnRead;

bool ReadFailed(ssize_t Got, size_t Asked, uint64_t At, uint64_t Size) { return Got < 0 || (Got == 0 && Asked && At < Size); }

namespace
{

#ifndef VIDYAGOD_VERSION
#define VIDYAGOD_VERSION "dev"
#endif
//A recipe found WRONG is wrong for the build that judged it: an engine fixed since (a recipe kind it did not know, a
//decoder it got wrong) must judge it again, so a wrong verdict carries its build and counts for that build only.
//The build that judges: its version and, where the linker writes one, the link's own identity (the build ID, a hash of
//the program). The version alone is worked out when cmake runs, so a plugin fixed and built again without it kept the
//name, and what the build before it had refused stayed refused.
std::string JudgeName()
{
    std::string Name = VIDYAGOD_VERSION;
#if defined(__linux__)
    struct Ctx { uintptr_t Me; std::string Id; };
    static const char Anchor = 0;
    Ctx C{ reinterpret_cast<uintptr_t>(&Anchor), {} };
    dl_iterate_phdr([](struct dl_phdr_info *I, size_t, void *V) -> int {
        Ctx &X = *static_cast<Ctx *>(V);
        bool Mine = false;                                               // the program these lines are linked into
        for (int K = 0; K < I->dlpi_phnum; ++K)
        {
            const auto &H = I->dlpi_phdr[K];
            if (H.p_type == PT_LOAD && X.Me >= I->dlpi_addr + H.p_vaddr && X.Me - (I->dlpi_addr + H.p_vaddr) < H.p_memsz) Mine = true;
        }
        if (!Mine) return 0;
        for (int K = 0; K < I->dlpi_phnum; ++K)
        {
            const auto &H = I->dlpi_phdr[K];
            if (H.p_type != PT_NOTE) continue;
            const uint8_t *P = reinterpret_cast<const uint8_t *>(I->dlpi_addr + H.p_vaddr);
            for (size_t At = 0, End = H.p_memsz; At + sizeof(ElfW(Nhdr)) <= End;)
            {
                ElfW(Nhdr) N;
                std::memcpy(&N, P + At, sizeof N);
                const size_t Nm = At + sizeof N, Ds = Nm + ((size_t(N.n_namesz) + 3) & ~size_t(3)), Nx = Ds + ((size_t(N.n_descsz) + 3) & ~size_t(3));
                if (Ds > End || N.n_descsz > End - Ds) break;
                if (N.n_type == NT_GNU_BUILD_ID && N.n_namesz == 4 && !std::memcmp(P + Nm, "GNU", 4))
                {
                    static const char Hx[] = "0123456789abcdef";
                    for (size_t B = 0; B < N.n_descsz && B < 8; ++B) { X.Id += Hx[P[Ds + B] >> 4]; X.Id += Hx[P[Ds + B] & 15]; }
                    return 1;
                }
                At = Nx;
            }
        }
        return 1;
    }, &C);
    if (!C.Id.empty()) Name += "+" + C.Id;
#endif
    return Name;
}
const std::string kJudge = JudgeName();
constexpr int kLegacyVersion = 4;   // (3: open lines keep their plugin, version and side inputs; 4: and the files their views write)
constexpr int kVersion = 5;         // (5: an index and a table, the lines of big records in the table)
//a tree comes from a peer (26.3)
constexpr size_t kMaxLines = 1u << 22, kMaxPieces = 1u << 24, kMaxAddress = 4096;
constexpr uint64_t kMaxTable = 256ull << 20;

std::string Hex(const std::string &B)
{
    static const char *D = "0123456789abcdef";
    std::string O;
    for (unsigned char C : B) { O.push_back(D[C >> 4]); O.push_back(D[C & 15]); }
    return O;
}

//What the cache reads of a storage file, noting a read that failed (ReadFailed). What was worked out from bytes that
//did not all read is no answer to keep: a member left out for a read's sake, a table taken for a plain zip. It is
//worked out again at the next read; what a file that did read was found to be is kept.
struct ReadNote
{
    std::string Name;                            // the file's name in its folder, or the CID of a file made from storage
    std::atomic<bool> Failed{ false };
    template <class Fn> ssize_t Read(Fn &&Do, size_t N, uint64_t Off, uint64_t Size)
    {
        const ssize_t R = OnRead && !OnRead(Name, Off, N) ? -EIO : Do();
        if (ReadFailed(R, N, Off, Size)) Failed = true;
        return R;
    }
};
struct WatchedFile : FdByteSource, ReadNote
{
    WatchedFile(HostIO::Fd F, uint64_t S, std::string N) : FdByteSource(F, S, true) { Name = std::move(N); }
    ssize_t pread(void *B, size_t N, uint64_t Off) override { return Read([&] { return FdByteSource::pread(B, N, Off); }, N, Off, sz); }
};
struct WatchedMade : ByteSource, ReadNote
{
    std::shared_ptr<ByteSource> In;
    WatchedMade(std::shared_ptr<ByteSource> S, std::string N) : In(std::move(S)) { Name = std::move(N); }
    ssize_t pread(void *B, size_t N, uint64_t Off) override { return Read([&] { return In->pread(B, N, Off); }, N, Off, In->size()); }
    uint64_t size() const override { return In->size(); }
};

std::shared_ptr<WatchedFile> OpenSource(const fs::path &P, const std::string &Name, std::string &Err)
{
    HostIO::Fd Fd = HostIO::Open(P.string(), O_RDONLY);
    if (Fd < 0) { Err = "cannot open " + P.string(); return nullptr; }
    HostIO::Stat St;
    if (HostIO::Fstat(Fd, St) != 0) { HostIO::Close(Fd); Err = "cannot stat " + P.string(); return nullptr; }
    return std::make_shared<WatchedFile>(Fd, St.size, Name);
}

//The CID of every byte of S ("" when they do not all read: a disk failing mid-file never gives a prefix's CID)
std::string CidOfSource(ByteSource &S)
{   // (Cid::OfContent reads 2 MiB at a time and hashes eight pieces at once)
    uint64_t At = 0;
    bool Bad = false;
    const std::string C = Cid::OfContent([&](char *B, size_t N) -> size_t {
        if (At >= S.size()) return 0;
        const size_t Want = static_cast<size_t>(std::min<uint64_t>(N, S.size() - At));
        if (!S.preadAll(B, Want, At)) { Bad = true; return 0; }
        At += Want;
        return Want;
    });
    return Bad || At != S.size() ? std::string() : C;
}

bool ReadMember(const std::shared_ptr<ZipIndex> &Z, const std::string &Name, std::string &Out, uint64_t Max = 64u << 20)
{
    const auto It = Z->byName.find(Name);
    if (It == Z->byName.end() || !It->second.stored || It->second.size > Max) return false;
    const uint64_t D = ZipDataOffset(*Z, It->second);
    if (D == UINT64_MAX) return false;
    Out.assign(static_cast<size_t>(It->second.size), '\0');
    return Out.empty() || Z->src->preadAll(Out.data(), Out.size(), D);
}

std::vector<std::string> Split(const std::string &S, const std::string &By)
{
    std::vector<std::string> O;
    for (size_t A = 0, B; A <= S.size(); A = B + By.size()) { B = S.find(By, A); if (B == std::string::npos) B = S.size(); O.push_back(S.substr(A, B - A)); }
    return O;
}

bool U64(const std::string &S, uint64_t &V)
{
    if (S.empty() || S.size() > 19) return false;
    V = 0;
    for (char C : S) { if (C < '0' || C > '9') return false; V = V * 10 + static_cast<uint64_t>(C - '0'); }
    return true;
}

bool Range(const std::string &S, uint64_t &A, uint64_t &B)
{
    const size_t D = S.find("..");
    return D != std::string::npos && U64(S.substr(0, D), A) && U64(S.substr(D + 2), B) && B >= A;
}

//an `open` line: a file's CID and what reads it, a VIEW description (vmdesc 1) or a native plugin
struct Open { std::string Cid, Plugin; uint32_t Version = 0; std::string Desc; std::vector<std::string> Sides; };
using Opens = std::vector<Open>;

//A VGTREE 2 table (26.2): what each line makes, and how. Name: the tree's file name in its folder. Within 26.3's limits;
//a line whose recipe does not add up (a range or pieces of another size) refuses the table.
//Each line goes to Out as it is read: a table of a million lines is never held as a million recipes (26 December: a
//record-level plugin's tree, 1.3 million lines, was 2.6 GB of them at once, and its text twice over).
bool TreeLines(const std::string &T, const std::shared_ptr<ZipIndex> &Z, const std::string &Name, const std::function<void(Produced &&)> &Out, Opens &Op, std::string &Err)
{
    size_t TextAt = 0;
    const auto NextLine = [&](std::string &L) {
        if (TextAt >= T.size()) return false;
        size_t E = T.find('\n', TextAt);
        if (E == std::string::npos) E = T.size();
        L.assign(T, TextAt, E - TextAt);
        TextAt = E + 1;
        return true;
    };
    std::string L;
    if (!NextLine(L) || L != "VGTREE 2") { Err = "not a VGTREE 2 table"; return false; }
    struct Enc { std::string Plugin; uint32_t Version = 0; std::string Desc; };
    std::map<std::string, Enc> Encs;
    size_t N = 1, Lines = 0, Pieces = 0;
    while (NextLine(L))
    {
        ++N;
        const auto F = Split(L, "\t");
        const auto Bad = [&](const std::string &Why) { Err = "line " + std::to_string(N) + ": " + Why; return false; };
        if (F.empty() || F[0].empty()) return Bad("an empty line");
        if ((F[0] == "enc" || F[0] == "open") && Lines) return Bad("an " + F[0] + " line after the lines a tree makes");   // (declared first, 26.2)
        if (F[0] == "enc")
        {
            if (F.size() < 4 || F.size() > 5) return Bad("enc <NAME> <plugin> <version> [description member]");
            uint64_t V = 0; if (!U64(F[3], V) || V > UINT32_MAX) return Bad("a version is a number");
            Enc E{ F[2], static_cast<uint32_t>(V), F.size() == 5 ? F[4] : std::string() };
            if (E.Plugin == "vmdesc" && (E.Desc.empty() || !Z->byName.count(E.Desc))) return Bad("a vmdesc encoding's description member is not in the tree");
            Encs[F[1]] = std::move(E);
            continue;
        }
        if (F[0] == "open")                                              // a file read through a plugin (its members: Folder)
        {
            if (F.size() != 3 || F[1].empty()) return Bad("open <CID>[+<CID>…][,<side CID>…] <ENC>");
            auto Ins = Split(F[1], ",");
            const std::string Opened = Ins[0];                             // (several files joined in order: CIDs between '+')
            for (const auto &X : Split(Opened, "+")) if (X.empty()) return Bad("an empty file among what an open line joins");
            std::vector<std::string> SideCids(Ins.begin() + 1, Ins.end());
            for (const auto &X : SideCids) if (X.empty()) return Bad("an empty side input");
            const auto E = Encs.find(F[2]);
            if (E == Encs.end()) return Bad("an encoding not declared: " + F[2]);
            if (E->second.Plugin == "vmdesc")
            {
                if (E->second.Version != 1) { LogWarn("CidCache::Folder", Name + ": an open line by vmdesc " + std::to_string(E->second.Version) + ", which this build does not have"); continue; }
                std::string D;
                if (!ReadMember(Z, E->second.Desc, D)) return Bad("its description does not read");
                Op.push_back({ Opened, "vmdesc", 1, std::move(D), SideCids });   // (its side inputs: as many as the description reads, checked when it runs)
            }
            else if (const vg_plugin *Pl = plugins::Find(E->second.Plugin, E->second.Version))
            {
                if (SideCids.size() != Pl->nsides) return Bad(E->second.Plugin + " reads " + std::to_string(Pl->nsides) + " side input(s), the line names " + std::to_string(SideCids.size()));
                Op.push_back({ Opened, E->second.Plugin, E->second.Version, std::string(), SideCids });
            }
            else LogWarn("CidCache::Folder", Name + ": an open line by plugin " + E->second.Plugin + " " + std::to_string(E->second.Version) + ", which this build does not have");
            continue;
        }
        if (++Lines > kMaxLines) return Bad("more lines than a tree may hold");
        if (F.size() < 5) return Bad("<op> <address> <size> <CID> <fields>");
        if (F[1].empty() || F[1].size() > kMaxAddress) return Bad("an address is 1 to 4096 bytes");
        for (unsigned char C : F[1]) if (C < 0x20) return Bad("an address with a control byte");
        uint64_t Size = 0; if (!U64(F[2], Size)) return Bad("a size is a number");
        const std::string &C = F[3];
        if (C.empty()) return Bad("a line makes a CID");
        json R = { {"size", Size} };
        if (F[1].size() > 4 && F[1].compare(F[1].size() - 4, 4, "#gap") == 0) R["gap"] = true;   // (a container's gap file: in its anchor part)
        if (F[0] == "new")
        {
            R["kind"] = "new";
            if (F.size() != 5) return Bad("new <add member or ->");
            if (F[4] != "-") { R["file"] = Name; R["member"] = F[4]; }
            else if (Size) return Bad("new bytes of no member");
        }
        else if (F[0] == "range")
        {
            uint64_t A = 0, B = 0;
            if (F.size() != 6 || !Range(F[5], A, B)) return Bad("range <src CID> <a>..<b>");
            if (B - A != Size) return Bad("a range of another size than its line's");
            R["kind"] = "range"; R["src"] = F[4]; R["a"] = A; R["b"] = B;
        }
        else if (F[0] == "pieces" || F[0] == "flat")
        {   // (flat: DECISION 27, the same file as ranges of the package's stored files, beside its canonical line)
            if (F.size() != 6) return Bad("pieces <add member or -> <pieces>");
            if (F[0] == "flat" && F[4] != "-") return Bad("a flat line with an add member");
            R["kind"] = "pieces"; R["file"] = Name;
            if (F[0] == "flat") R["flat"] = true;
            if (F[4] != "-") R["add"] = F[4];
            json Ps = json::array();
            uint64_t Sum = 0;
            for (const std::string &P : Split(F[5], ", "))
            {
                if (++Pieces > kMaxPieces) return Bad("more pieces than a tree may hold");
                const size_t Sp = P.find(' ');
                if (Sp == std::string::npos) return Bad("a malformed piece");
                const std::string H = P.substr(0, Sp), Rest = P.substr(Sp + 1);
                uint64_t A = 0, B = 0, K = 0;
                if ((H == "new" || H == "zero") && U64(Rest, K) && K) { Ps.push_back(json::array({ H, K })); Sum += K; }
                else if (H != "new" && H != "zero" && Range(Rest, A, B) && B > A) { Ps.push_back(json::array({ H, A, B })); Sum += B - A; }
                else return Bad("a malformed piece");
            }
            if (Sum != Size) return Bad("pieces that do not add up to the line's size");
            R["pieces"] = std::move(Ps);
        }
        else if (F[0] == "patch")
        {
            if (F.size() != 6) return Bad("patch <base CID> <patch member>");
            R["kind"] = "patch"; R["file"] = Name; R["src"] = F[4]; R["member"] = F[5];
        }
        else if (F[0] == "zpatch")                                       // one zstd frame over its base as prefix (--patch-from)
        {
            if (F.size() != 6) return Bad("zpatch <base CID>[+<base CID>…] <patch member>");
            R["kind"] = "zpatch"; R["file"] = Name; R["member"] = F[5];
            if (!F[4].empty() && F[4][0] == '@')
            {   // its base: a node's anchor (PLAN_REBUILD 4d: the node's files in address order, a coded container's
                // content in its place), resolved from the folder's node files when the line is gathered
                if (F[4].size() < 2) return Bad("an empty node in a zpatch's anchor");
                R["anchor"] = F[4].substr(1);
                Out({ C, std::move(R), 0 });
                continue;
            }
            //its base: one file, or several joined in order (a file merged from parts of others, renamed)
            const auto Bs = Split(F[4], "+");
            for (const auto &X : Bs) if (X.empty()) return Bad("an empty base among what a zpatch joins");
            if (Bs.size() == 1) R["src"] = F[4]; else R["srcs"] = Bs;
        }
        else if (F[0] == "coded")
        {
            if (F.size() != 7) return Bad("coded <ENC> <rec member> <content CID>[,<side CID>…]");
            const auto E = Encs.find(F[4]);
            if (E == Encs.end()) return Bad("an encoding not declared: " + F[4]);
            const auto Ins = Split(F[6], ",");
            R["kind"] = "coded"; R["file"] = Name; R["src"] = Ins[0];
            if (F[5].find('/') == std::string::npos) R["rec"] = F[5]; else R["member"] = F[5];   // (a record by CID, or a member)
            R["plugin"] = E->second.Plugin; R["version"] = E->second.Version;
            if (!E->second.Desc.empty()) R["desc"] = E->second.Desc;   // (vmdesc: the member, read once per tree)
            json Sides = json::array(); for (size_t I = 1; I < Ins.size(); ++I) Sides.push_back(Ins[I]);
            R["sides"] = std::move(Sides);
        }
        else return Bad("an unknown op '" + F[0] + "'");
        Out({ C, std::move(R), 0 });
    }
    return true;
}

//What one storage file produces: its own CID; a STORE zip's stored members; a tree's lines (all, or none)
//Many: asked how many lines the file makes (a tree's, its own included); true: they are given to To one by one, each
//with its place among them, and Out stays empty. A tree is read through once first, so that one that does not read
//gives none of its lines.
bool Produce(const std::shared_ptr<ByteSource> &Src, const fs::path &P, const std::string &Name, std::vector<Produced> &Out, Opens &Op, std::string &Err,
             const std::function<bool(size_t)> &Many = {}, const std::function<void(size_t, Produced &&)> &To = {})
{   //(Name: its path in the package folder, '/' between parts: a library's libraries/<maven path>/x.jar)
    const std::string Own = CidOfSource(*Src);
    if (Own.empty()) { Err = "its bytes do not read"; return false; }
    Out.push_back({ Own, { {"kind", "plain"}, {"size", Src->size()}, {"file", Name} }, 1 });
    char Magic[4] = {};
    if (Src->size() < 22 || !Src->preadAll(Magic, 4, 0) || std::memcmp(Magic, "PK\x03\x04", 4) != 0) return true;
    auto Z = BuildZipIndex(Src, P.string());
    if (!Z) return true;                                                  // not a zip after all: a plain file
    std::string T;
    //A tree whose table is over the limit does not read: an error, never a fall back to its zip's stored members (which
    //made none of its lines' files: Dishonored's 274 MB base tree, 12-07, left every later build's unchanged files made
    //by nothing, and passed its gate). The converter splits such a tree into parts under the limits.
    if (P.extension() == ".vgtz")
        if (const auto It = Z->byName.find("TREE.txt"); It != Z->byName.end() && It->second.size > kMaxTable)
        {
            Out.resize(1); Op.clear();
            Err = "its table is " + std::to_string(It->second.size) + " bytes, over the " + std::to_string(kMaxTable)
                + " a tree may hold (split the tree into parts)";
            return false;
        }
    // (the table stored as it is, or as one zstd frame in "TREE.txt.zst": what it holds at most is the same limit)
    if (P.extension() == ".vgtz" && T.empty() && Z->byName.count("TREE.txt.zst"))
    {
        std::string C;
        if (ReadMember(Z, "TREE.txt.zst", C, kMaxTable))
        {
            const unsigned long long N = ZSTD_getFrameContentSize(C.data(), C.size());
            if (N != ZSTD_CONTENTSIZE_ERROR && N != ZSTD_CONTENTSIZE_UNKNOWN && N <= kMaxTable)
            {
                T.assign(static_cast<size_t>(N), '\0');
                if (ZSTD_isError(ZSTD_decompress(T.data(), T.size(), C.data(), C.size()))) T.clear();
            }
            else { Out.resize(1); Op.clear(); Err = "its compressed table says no size, or one over the " + std::to_string(kMaxTable) + " a tree may hold"; return false; }
        }
    }
    if (P.extension() == ".vgtz" && (!T.empty() || ReadMember(Z, "TREE.txt", T, kMaxTable)) && T.rfind("VGTREE 2\n", 0) == 0)
    {
        size_t Count = 1;
        Opens Seen;
        if (!TreeLines(T, Z, Name, [&](Produced &&) { ++Count; }, Seen, Err))
        {
            Out.resize(1); Op.clear();                                    // a tree that does not read makes nothing
            Err = "its table: " + Err;
            return false;
        }
        if (Many && To && Many(Count))
        {
            size_t I = 0;
            To(I++, std::move(Out[0]));
            Out.clear();
            return TreeLines(T, Z, Name, [&](Produced &&X) { To(I++, std::move(X)); }, Op, Err);
        }
        return TreeLines(T, Z, Name, [&](Produced &&X) { Out.push_back(std::move(X)); }, Op, Err);
    }
    for (const auto &[M, E] : Z->byName)
    {
        if (E.isDir || E.symlink || !E.stored) continue;                 // (a deflated member: made a tree first)
        const uint64_t D = ZipDataOffset(*Z, E);
        if (D == UINT64_MAX) continue;
        SliceByteSource S(Z->src, D, E.size);
        const std::string C = CidOfSource(S);
        if (!C.empty()) Out.push_back({ C, { {"kind", "zipmember"}, {"size", E.size}, {"src", Own}, {"member", M} }, 1 });
    }
    return true;
}

//A folder's node file (gen 9 or gen 10) is no storage; any other .json is (a loose file kept as it is)
bool IsNodeFile(const fs::path &P)
{
    std::error_code Ec;
    if (fs::file_size(P, Ec) > (256u << 20) || Ec) return false;
    std::ifstream In(P, std::ios::binary);
    const std::string B((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    for (size_t I = 0, D = 0; I < B.size(); ++I) { if (B[I] == '{' || B[I] == '[') { if (++D > 64) return false; } else if (B[I] == '}' || B[I] == ']') { if (D) --D; } }   // (bounded, as every node read)
    const json J = json::parse(B, nullptr, false);
    if (!J.is_object()) return false;
    if (J.contains("LAYERS")) return true;
    return Node10::Is(nlohmann::ordered_json(J));
}

//What a cached record is kept by: size, change time, inode and status change time (a replaced file whose size and
//time were kept, `cp -p`, still reads as another file)
json Stamp(const fs::path &P)
{
    struct stat St {};
    if (::stat(P.c_str(), &St) != 0) return nullptr;
#if defined(__APPLE__)
    const int64_t M = int64_t(St.st_mtimespec.tv_sec) * 1000000000 + St.st_mtimespec.tv_nsec, C = int64_t(St.st_ctimespec.tv_sec) * 1000000000 + St.st_ctimespec.tv_nsec;
#else
    const int64_t M = int64_t(St.st_mtim.tv_sec) * 1000000000 + St.st_mtim.tv_nsec, C = int64_t(St.st_ctim.tv_sec) * 1000000000 + St.st_ctim.tv_nsec;
#endif
    return json::array({ static_cast<uint64_t>(St.st_size), M, static_cast<uint64_t>(St.st_ino), C });
}

std::mutex &CacheLock() { static std::mutex M; return M; }

bool WriteAtomically(const fs::path &F, const std::string &Bytes)
{
    static std::atomic<unsigned> N{0};
    std::error_code Ec;
    fs::create_directories(F.parent_path(), Ec);
    const fs::path Tmp = F.string() + "." + std::to_string(::getpid()) + "." + std::to_string(++N) + ".tmp";
    { std::ofstream O(Tmp, std::ios::binary | std::ios::trunc); O << Bytes; O.close(); if (O.fail()) { fs::remove(Tmp, Ec); return false; } }
    fs::rename(Tmp, F, Ec);
    if (Ec) { fs::remove(Tmp, Ec); return false; }
    return true;
}

json Absolute(json R, const fs::path &Package)
{
    if (R.contains("file") && R["file"].is_string()) R["file"] = (Package / R["file"].get<std::string>()).string();
    return R;
}

std::vector<std::string> Deps(const json &R)
{
    std::vector<std::string> O;
    const std::string K = R.value("kind", std::string());
    if ((K == "zipmember" || K == "range" || K == "patch" || K == "zpatch" || K == "coded" || K == "view") && R.contains("src") && R["src"].is_string()) O.push_back(R["src"].get<std::string>());
    if ((K == "view" || K == "zpatch" || K == "join") && R.contains("srcs")) for (const auto &S : R["srcs"]) if (S.is_string()) O.push_back(S.get<std::string>());
    if (K == "coded" && R.contains("rec") && R["rec"].is_string()) O.push_back(R["rec"].get<std::string>());
    if ((K == "coded" || K == "view") && R.contains("sides")) for (const auto &S : R["sides"]) if (S.is_string()) O.push_back(S.get<std::string>());
    if (K == "pieces" && R.contains("pieces"))
        for (const auto &P : R["pieces"]) if (P.is_array() && P.size() == 3 && P[0].is_string()) O.push_back(P[0].get<std::string>());
    return O;
}

int Preference(const json &R)
{
    static const std::vector<std::string> K = { "plain", "zipmember", "new", "range", "pieces", "patch", "zpatch", "coded", "view", "join" };
    const auto It = std::find(K.begin(), K.end(), R.value("kind", std::string()));
    return static_cast<int>(It - K.begin());
}


//Does recipe R (paths absolute) make the bytes of C, over what St already makes? (St keeps it when it does.) Wrong: it
//does not, for good (it does not parse, or it makes other bytes); a read that fails is neither, and is tried again later.
enum class Made { Yes, Wrong, Unread };
Made Makes(cidstore::Store &St, const std::string &C, const json &R, std::string &Why)
{
    cidstore::Recipe X;
    if (!cidstore::ParseRecipe(R, X, Why)) return Made::Unread;        // (another build's, perhaps: never recorded as wrong)
    St.put(C, std::move(X));
    auto B = St.get(C, Why);
    if (B && !C.empty() && C[0] == '@' && R.value("kind", std::string()) == "join") return Made::Yes;   // (a node's anchor: a view
    // of files each checked as itself, no CID of its own)
    const std::string Got = B ? CidOfSource(*B) : std::string();
    if (Got == C) return Made::Yes;
    const bool Refused = B && Got.empty() && St.refused(C, Why);       // (a patch that does not apply: known once it is read)
    St.drop(C);
    if (Refused) return Made::Wrong;
    if (!B)
    {   //not made: when every input it reads is made, the recipe itself is wrong (a record that does not read); else a
        //read failed, which is tried again later
        for (const std::string &D : Deps(R)) { std::string W; if (!St.get(D, W)) return Made::Unread; }
        if (R.contains("file") && R["file"].is_string() && !std::ifstream(R["file"].get<std::string>(), std::ios::binary).good()) return Made::Unread;
        return Made::Wrong;
    }
    if (Got.empty()) { Why = "its bytes do not read"; return Made::Unread; }
    Why = "it makes other bytes (" + Got + ")";
    return Made::Wrong;
}

//What a check of a recipe holds for: the recipe, and the stamp of the tree it reads (inputs are named by CID, which no
//change can make other bytes; a tree changed in place makes other bytes from the same text)
std::string RecipeKey(const std::string &C, const json &R)
{
    std::string K = R.dump();
    if (R.contains("file") && R["file"].is_string()) K += "\n" + Stamp(R["file"].get<std::string>()).dump();
    return C + " " + Hex(Cid::Sha256(K)).substr(0, 24);
}

// ---- the store on disk -------------------------------------------------------------------------------------------
//
// A folder's records are kept in two files beside each other in the cache folder (<hash>: its path's):
//   <hash>.v5.json      its index: per storage file (and per `open` line) its stamp, error, opens; a small record's
//                       lines inline ("produced": [[CID, recipe, state], …]), as the old one-file cache kept them all
//   <hash>.v5.<n>.tab   its table: the lines of the records marked "tabled", one per line, sorted by CID (then record
//                       and place), mapped and searched: CID \t record \t place \t state \t recipe (compact JSON); the
//                       record by its place in the index's "names" (the table's records, by name)
//   <hash>.v5.<n>.off   where each of its lines starts (the search reads CIDs, never a line's length of bytes)
// The index says how many bytes its table is ("tablebytes"): a table of another size is not the one it was written
// beside, and the records it held are worked out again.
// Lines go inline as files are hashed and into the table when they are many (InlineRecipes): the table is written
// again then, once, from the one before (a stage folder taking a build at a time does not write it every build).
// checked.json likewise: what was checked lately, beside checked.tab (key \t verdict, by key; checked.off), merged into it when it
// grows past CheckedSideBytes. A whole cache of an older build (<hash>.json, version 4; a big checked.json) is turned
// into these once, as it is read, streamed: nothing is hashed again.

//A table line, its fields as views of it
struct Line { std::string_view Cid, Name, Recipe; uint64_t Idx = 0; int State = 0; };

bool U64v(std::string_view S, uint64_t &V)
{
    if (S.empty() || S.size() > 19) return false;
    V = 0;
    for (char C : S) { if (C < '0' || C > '9') return false; V = V * 10 + static_cast<uint64_t>(C - '0'); }
    return true;
}

bool ParseLine(std::string_view L, Line &X)
{
    if (!L.empty() && L.back() == '\n') L.remove_suffix(1);
    size_t F[4];
    for (size_t I = 0, At = 0; I < 4; ++I) { F[I] = L.find('\t', At); if (F[I] == std::string_view::npos) return false; At = F[I] + 1; }
    X.Cid = L.substr(0, F[0]);
    X.Name = L.substr(F[0] + 1, F[1] - F[0] - 1);
    if (!U64v(L.substr(F[1] + 1, F[2] - F[1] - 1), X.Idx)) return false;
    const std::string_view S = L.substr(F[2] + 1, F[3] - F[2] - 1);
    if (S == "1") X.State = 1; else if (S == "0") X.State = 0; else if (S == "-1") X.State = -1; else return false;
    X.Recipe = L.substr(F[3] + 1);
    return true;
}

//A record's name in a line: '\' and control bytes escaped (no tab, no newline in it)
std::string EscName(const std::string &N)
{
    static const char *D = "0123456789abcdef";
    std::string O;
    O.reserve(N.size());
    for (unsigned char C : N)
        if (C == '\\') O += "\\\\";
        else if (C < 0x20) { O += '\\'; O += D[C >> 4]; O += D[C & 15]; }
        else O += static_cast<char>(C);
    return O;
}

std::string UnescName(std::string_view S)
{
    const auto V = [](char C) { return C >= 'a' ? C - 'a' + 10 : C - '0'; };
    std::string O;
    O.reserve(S.size());
    for (size_t I = 0; I < S.size(); ++I)
    {
        if (S[I] != '\\') { O += S[I]; continue; }
        if (I + 1 < S.size() && S[I + 1] == '\\') { O += '\\'; ++I; }
        else if (I + 2 < S.size()) { O += static_cast<char>(V(S[I + 1]) * 16 + V(S[I + 2])); I += 2; }
    }
    return O;
}

bool LineSafe(const std::string &C) { return !C.empty() && C.find_first_of("\t\n") == std::string::npos; }

std::string RawLine(std::string_view Cid, std::string_view EscapedName, uint64_t Idx, int State, std::string_view Recipe)
{
    std::string L;
    L.reserve(Cid.size() + EscapedName.size() + Recipe.size() + 32);
    L.append(Cid).append("\t").append(EscapedName).append("\t").append(std::to_string(Idx)).append("\t").append(std::to_string(State)).append("\t").append(Recipe).append("\n");
    return L;
}

std::string MakeLine(const std::string &Cid, const std::string &Name, uint64_t Idx, int State, const std::string &Recipe)
{
    return RawLine(Cid, EscName(Name), Idx, State, Recipe);
}

//A table's order: CID, then record, then place (a checked table's: its key alone)
struct SortKey
{
    std::string A, B;
    uint64_t C = 0;
    bool operator<(const SortKey &O) const { if (A != O.A) return A < O.A; if (B != O.B) return B < O.B; return C < O.C; }
};
using KeyOf = SortKey (*)(std::string_view);

std::string_view Field0(std::string_view L)
{
    size_t T = L.find('\t');
    if (T == std::string_view::npos) { T = L.size(); if (T && L[T - 1] == '\n') --T; }
    return L.substr(0, T);
}

SortKey LineKey(std::string_view L)
{
    Line X;
    if (!ParseLine(L, X)) return { std::string(Field0(L)), std::string(), 0 };
    return { std::string(X.Cid), UnescName(X.Name), X.Idx };
}

SortKey CheckedKey(std::string_view L) { return { std::string(Field0(L)), std::string(), 0 }; }

//A table file, mapped (read-only; a table written again is another file: this one stays as it was while mapped), and
//where its lines start (its .off file: the table's size, then each line's start, 8 bytes each), when it has them
struct Mapped
{
    const char *P = nullptr;
    size_t N = 0;
    const uint64_t *Off = nullptr;
    size_t Lines = 0, OffBytes = 0;
    Mapped() = default;
    Mapped(const Mapped &) = delete;
    Mapped &operator=(const Mapped &) = delete;
    ~Mapped() { if (P) ::munmap(const_cast<char *>(P), N); if (Off) ::munmap(const_cast<uint64_t *>(Off - 1), OffBytes); }
    static const void *Map(const fs::path &F, size_t &Size, bool &Ok)
    {
        Ok = false;
        const int Fd = ::open(F.c_str(), O_RDONLY | O_CLOEXEC);
        if (Fd < 0) return nullptr;
        struct stat St {};
        if (::fstat(Fd, &St) != 0) { ::close(Fd); return nullptr; }
        Size = static_cast<size_t>(St.st_size);
        void *X = nullptr;
        if (Size) { X = ::mmap(nullptr, Size, PROT_READ, MAP_SHARED, Fd, 0); if (X == MAP_FAILED) { ::close(Fd); return nullptr; } ::madvise(X, Size, MADV_RANDOM); }
        ::close(Fd);
        Ok = true;
        return X;
    }
    static std::shared_ptr<Mapped> Open(const fs::path &F)
    {
        auto M = std::make_shared<Mapped>();
        bool Ok = false;
        M->P = static_cast<const char *>(Map(F, M->N, Ok));
        if (!Ok) return nullptr;
        fs::path OF = F;
        OF.replace_extension(".off");
        size_t OB = 0;
        if (const auto *O = static_cast<const uint64_t *>(Map(OF, OB, Ok)); Ok && O)
        {
            const size_t K = OB / 8;
            //(one that does not fit its table is not used: the search reads the table alone then)
            if (OB % 8 == 0 && K >= 1 && O[0] == M->N && (K == 1 ? M->N == 0 : O[1] == 0 && O[K - 1] < M->N)) { M->Off = O + 1; M->Lines = K - 1; M->OffBytes = OB; }
            else ::munmap(const_cast<uint64_t *>(O), OB);
        }
        return M;
    }
    void Sequential() const { if (P) ::madvise(const_cast<char *>(P), N, MADV_SEQUENTIAL); }
    void Random() const { if (P) ::madvise(const_cast<char *>(P), N, MADV_RANDOM); }
    //the line at At (its '\n' included) and where the next starts
    std::string_view LineAt(size_t At, size_t &Next) const
    {
        const char *E = static_cast<const char *>(std::memchr(P + At, '\n', N - At));
        Next = E ? static_cast<size_t>(E - P) + 1 : N;
        return std::string_view(P + At, Next - At);
    }
    //the first field of the line at At (read no further than it)
    std::string_view FirstAt(size_t At) const
    {
        const size_t Max = std::min<size_t>(N - At, 4096);
        const void *T = std::memchr(P + At, '\t', Max);
        return T ? std::string_view(P + At, static_cast<size_t>(static_cast<const char *>(T) - (P + At))) : Field0(std::string_view(P + At, Max));
    }
    //where the first line whose first field is K or after it starts (N: none)
    size_t LowerBound(std::string_view K) const
    {
        if (Off)
        {
            size_t Lo = 0, Hi = Lines;
            while (Lo < Hi) { const size_t Mid = Lo + (Hi - Lo) / 2; if (FirstAt(Off[Mid]) < K) Lo = Mid + 1; else Hi = Mid; }
            return Lo < Lines ? Off[Lo] : N;
        }
        size_t Lo = 0, Hi = N;
        while (Lo < Hi)
        {
            const size_t Mid = Lo + (Hi - Lo) / 2;
            const void *Nl = Mid > Lo ? ::memrchr(P + Lo, '\n', Mid - Lo) : nullptr;
            const size_t S = Nl ? static_cast<size_t>(static_cast<const char *>(Nl) - P) + 1 : Lo;
            size_t E;
            if (Field0(LineAt(S, E)) < K) Lo = E; else Hi = S;
        }
        return Lo;
    }
};

//Lines in a table's order, one at a time (each line with its '\n')
struct Source { virtual ~Source() = default; virtual bool Next(std::string &L) = 0; };
struct FileSource : Source
{
    std::ifstream In;
    explicit FileSource(const fs::path &P) : In(P, std::ios::binary) {}
    bool Next(std::string &L) override { if (!std::getline(In, L)) return false; L += '\n'; return true; }
};
struct VecSource : Source
{
    std::vector<std::string> &V;
    size_t I = 0;
    explicit VecSource(std::vector<std::string> &X) : V(X) {}
    bool Next(std::string &L) override { if (I >= V.size()) return false; L = std::move(V[I++]); return true; }
};
struct MapSource : Source   // a table's lines, each kept, left out or changed by Keep
{
    std::shared_ptr<Mapped> M;
    std::function<bool(std::string_view, std::string &)> Keep;
    size_t At = 0;
    MapSource(std::shared_ptr<Mapped> X, std::function<bool(std::string_view, std::string &)> K) : M(std::move(X)), Keep(std::move(K)) { if (M) M->Sequential(); }
    ~MapSource() override { if (M) M->Random(); }
    bool Next(std::string &L) override
    {
        while (M && At < M->N)
        {
            size_t Nx;
            const std::string_view X = M->LineAt(At, Nx);
            At = Nx;
            if (!Keep) { L.assign(X); return true; }
            if (Keep(X, L)) return true;
        }
        return false;
    }
};

//A table written from lines given in any order: sorted in runs of at most SortRunBytes (spilled beside the table, on the
//SSD the cache is on) and merged with the lines of older tables. A run that does not go to disk whole (the disk full)
//fails the table: written from what was left of it, the table lacked lines its index said it held, and their files
//were made by nothing from then on.
class Sorter
{
public:
    Sorter(fs::path Base, KeyOf K) : Base(std::move(Base)), Key(K) {}
    ~Sorter() { std::error_code Ec; for (const auto &R : Runs) fs::remove(R, Ec); }
    Sorter(const Sorter &) = delete;
    Sorter &operator=(const Sorter &) = delete;
    void Add(std::string L) { Bytes += L.size(); Buf.push_back(std::move(L)); if (Bytes >= SortRunBytes) Spill(); }
    bool Empty() const { return Buf.empty() && Runs.empty(); }
    //Out: every line added and those of Older, in order. Unique: one line per key, the newest (Older the oldest, then
    //what was added, later over earlier). Final: each line as it is written (false: left out); OffOut: where each starts
    bool Finish(const fs::path &Out, std::vector<std::unique_ptr<Source>> Older, bool Unique, uint64_t &Lines,
                const std::function<bool(std::string &)> &Final = nullptr, const fs::path &OffOut = {})
    {
        if (Lost) return false;
        SortBuf();
        std::vector<std::unique_ptr<Source>> Ss = std::move(Older);
        for (const auto &R : Runs) Ss.push_back(std::make_unique<FileSource>(R));
        Ss.push_back(std::make_unique<VecSource>(Buf));
        struct Head { std::string L; SortKey K; bool Has = false; };
        std::vector<Head> H(Ss.size());
        const auto Pull = [&](size_t I) { H[I].Has = Ss[I]->Next(H[I].L); if (H[I].Has) H[I].K = Key(H[I].L); };
        for (size_t I = 0; I < Ss.size(); ++I) Pull(I);
        std::vector<char> OB(1u << 20);
        std::ofstream O;
        O.rdbuf()->pubsetbuf(OB.data(), static_cast<std::streamsize>(OB.size()));
        O.open(Out, std::ios::binary | std::ios::trunc);
        Lines = 0;
        std::vector<uint64_t> Offs;                                      // (flushed as they come: millions of lines)
        std::ofstream OO;
        if (!OffOut.empty()) { OO.open(OffOut, std::ios::binary | std::ios::trunc); Offs.push_back(0); }   // (its first: the table's size, at the end)
        uint64_t Pos = 0;
        const auto FlushOffs = [&]() { if (!Offs.empty()) OO.write(reinterpret_cast<const char *>(Offs.data()), static_cast<std::streamsize>(Offs.size() * 8)); Offs.clear(); };
        const auto Write = [&](std::string &L) {
            if (Final && !Final(L)) return;
            if (L.empty() || L.back() != '\n') L += '\n';
            if (!OffOut.empty()) { Offs.push_back(Pos); if (Offs.size() >= 65536) FlushOffs(); }
            O.write(L.data(), static_cast<std::streamsize>(L.size()));
            Pos += L.size();
            ++Lines;
        };
        for (;;)
        {
            size_t Min = SIZE_MAX;
            for (size_t I = 0; I < H.size(); ++I)
                if (H[I].Has && (Min == SIZE_MAX || H[I].K < H[Min].K || (Unique && !(H[Min].K < H[I].K)))) Min = I;
            if (Min == SIZE_MAX) break;
            if (!Unique) { Write(H[Min].L); Pull(Min); continue; }
            const SortKey K = H[Min].K;
            std::string Best = std::move(H[Min].L);
            for (Pull(Min); H[Min].Has && !(K < H[Min].K); Pull(Min)) Best = std::move(H[Min].L);
            for (size_t I = 0; I < H.size(); ++I) while (H[I].Has && !(K < H[I].K)) Pull(I);
            Write(Best);
        }
        O.close();
        Buf.clear(); Bytes = 0;
        if (!OffOut.empty())
        {
            FlushOffs();
            OO.seekp(0);
            OO.write(reinterpret_cast<const char *>(&Pos), 8);
            OO.close();
            if (OO.fail()) return false;
        }
        return !O.fail();
    }
private:
    void SortBuf()
    {
        std::vector<std::pair<SortKey, size_t>> Ks;
        Ks.reserve(Buf.size());
        for (size_t I = 0; I < Buf.size(); ++I) Ks.push_back({ Key(Buf[I]), I });
        std::stable_sort(Ks.begin(), Ks.end(), [](const auto &A, const auto &B) { return A.first < B.first; });
        std::vector<std::string> O;
        O.reserve(Buf.size());
        for (auto &K : Ks) O.push_back(std::move(Buf[K.second]));
        Buf.swap(O);
    }
    void Spill()
    {
        SortBuf();
        const fs::path R = Base.string() + ".run" + std::to_string(Runs.size()) + "." + std::to_string(::getpid()) + ".tmp";
        std::ofstream O(R, std::ios::binary | std::ios::trunc);
        for (const auto &L : Buf) O.write(L.data(), static_cast<std::streamsize>(L.size()));
        O.close();
        if (O.fail()) Lost = true;
        Runs.push_back(R);
        Buf.clear(); Bytes = 0;
    }
    fs::path Base;
    KeyOf Key;
    std::vector<std::string> Buf;
    size_t Bytes = 0;
    std::vector<fs::path> Runs;
    bool Lost = false;                           // a run did not go to disk whole (no room): no table comes of these lines
};

//The cache folder's lock on one of its files, across processes (a launch and a storage job on one data dir)
struct FileLock
{
    int Fd = -1;
    explicit FileLock(const fs::path &P)
    {
        std::error_code Ec;
        fs::create_directories(P.parent_path(), Ec);
        Fd = ::open(P.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (Fd >= 0) while (::flock(Fd, LOCK_EX) != 0 && errno == EINTR) {}
    }
    ~FileLock() { if (Fd >= 0) ::close(Fd); }
    FileLock(const FileLock &) = delete;
    FileLock &operator=(const FileLock &) = delete;
};

bool IsOpenKey(const std::string &N) { return N.rfind("\x01open ", 0) == 0; }

bool ValidLine(const json &X) { return X.is_array() && X.size() == 3 && X[0].is_string() && X[1].is_object() && X[2].is_number_integer(); }

//A recipe line as a lookup finds it: its record, place, state and recipe text (in the table, or in Pool)
struct Hit { std::string Name; uint64_t Idx = 0; int State = 0; std::string_view Text; };

//One folder's records, as Refresh leaves them
struct Pkg
{
    fs::path Package;
    json Files = json::object();                 // its records, by name ("\x01open …" for an open line's)
    std::shared_ptr<Mapped> Table;               // the lines of the records marked "tabled"
    std::vector<std::string> Dict;               // the table's records, by name (a line names its record by its place here)
    bool TableReset = false;                     // the table's wrong verdicts are another build's: read as not checked
    std::map<std::string, std::vector<std::pair<const std::string *, uint64_t>>> Inline;   // CID -> (record, place) of inline lines
    size_t InlineLines = 0;

    void Index(const std::string &N)
    {
        const auto It = Files.find(N);
        if (It == Files.end() || !It->is_object() || !It->contains("produced") || !(*It)["produced"].is_array()) return;
        const std::string *Key = &It.key();
        uint64_t I = 0;
        for (const auto &X : (*It)["produced"]) { if (ValidLine(X)) { Inline[X[0].get<std::string>()].push_back({ Key, I }); ++InlineLines; } ++I; }
    }
    void Unindex(const std::string &N)
    {
        const auto It = Files.find(N);
        if (It == Files.end() || !It->is_object() || !It->contains("produced") || !(*It)["produced"].is_array()) return;
        for (const auto &X : (*It)["produced"])
            if (ValidLine(X))
                if (const auto In = Inline.find(X[0].get<std::string>()); In != Inline.end())
                {
                    auto &V = In->second;
                    const size_t Was = V.size();
                    V.erase(std::remove_if(V.begin(), V.end(), [&](const auto &R) { return *R.first == N; }), V.end());
                    InlineLines -= Was - V.size();
                    if (V.empty()) Inline.erase(In);
                }
    }
    void Put(const std::string &N, json Rec) { Unindex(N); Files[N] = std::move(Rec); Index(N); }
    //A node's anchor (PLAN_REBUILD 4d), as CIDs in order: its files (its TAKE chain's within this folder, then its
    //FILES, null removing) in address order, each a coded container's content in its place (a container the storage
    //codes is its decoded content; a coded member of that content adds its own content after it). "" in Err: made.
    mutable std::map<std::string, std::string> NodePath;          // node CID -> its file (made on first ask)
    mutable std::map<std::string, std::map<std::string, std::string>> Composed;
    const std::map<std::string, std::string> *Compose(const std::string &Node, std::string &Err, int Depth = 0) const
    {
        if (const auto It = Composed.find(Node); It != Composed.end()) return &It->second;
        if (NodePath.empty())
            for (auto It = Files.begin(); It != Files.end(); ++It)
                if (It->is_object() && It->value("node", false))
                {   // (a record from before node CIDs were kept: hashed now)
                    const std::string F = (Package / It.key()).string();
                    const std::string C = It->contains("cid") && (*It)["cid"].is_string() ? (*It)["cid"].get<std::string>() : Cid::OfFile(F);
                    if (!C.empty()) NodePath[C] = F;
                }
        const auto P = NodePath.find(Node);
        if (P == NodePath.end()) { Err = "no node " + Node + " in the folder"; return nullptr; }
        if (Depth > 4096) { Err = "a TAKE chain over 4096 deep"; return nullptr; }
        std::ifstream In(P->second, std::ios::binary);
        const json J = Node10::ParseFlat(std::string(std::istreambuf_iterator<char>(In), {}));   // (its files by address)
        if (!J.is_object()) { Err = P->second + ": not a node"; return nullptr; }
        std::map<std::string, std::string> M;
        if (J.contains("TAKE") && J["TAKE"].is_object())
            for (auto It = J["TAKE"].begin(); It != J["TAKE"].end(); ++It)
                if (NodePath.count(It.key()))
                {
                    const auto *T = Compose(It.key(), Err, Depth + 1);
                    if (!T) return nullptr;
                    for (const auto &[K, V] : *T) M[K] = V;
                }
        if (J.contains("FILES") && J["FILES"].is_object())
            for (auto It = J["FILES"].begin(); It != J["FILES"].end(); ++It)
            {
                if (It->is_null()) M.erase(It.key());
                else if (It->is_array() && It->size() >= 2 && (*It)[1].is_string()) M[It.key()] = (*It)[1].get<std::string>();
            }
        return &(Composed[Node] = std::move(M));
    }
    void Contribute(const std::string &C, std::vector<std::string> &Out, std::deque<std::string> &Pool, int Depth) const
    {
        std::vector<Hit> Hs;
        Of(C, nullptr, Hs, Pool);
        std::string Content;
        for (const Hit &H : Hs)
        {
            if (H.State < 0) continue;
            const json R = json::parse(H.Text.begin(), H.Text.end(), nullptr, false);
            if (R.is_object() && R.value("kind", std::string()) == "coded" && R.contains("src") && R["src"].is_string()) { Content = R["src"].get<std::string>(); break; }
        }
        if (Content.empty() || Depth > 64) { Out.push_back(C); return; }
        // a coded container's part: its content; its gap file and its record, when they are files of their own (the
        // next version's headers and record match them whole); then its coded members' parts, in the content's order
        Out.push_back(Content);
        std::string Rec;
        for (const Hit &H : Hs)
        {
            if (H.State < 0) continue;
            const json R = json::parse(H.Text.begin(), H.Text.end(), nullptr, false);
            if (R.is_object() && R.value("kind", std::string()) == "coded") { if (R.contains("rec") && R["rec"].is_string()) Rec = R["rec"].get<std::string>(); break; }
        }
        std::vector<Hit> Cs;
        Of(Content, nullptr, Cs, Pool);
        for (const Hit &H : Cs)
        {
            if (H.State < 0) continue;
            const json R = json::parse(H.Text.begin(), H.Text.end(), nullptr, false);
            if (!R.is_object() || R.value("kind", std::string()) != "pieces" || !R.contains("pieces")) continue;
            for (const auto &P2 : R["pieces"])
            {
                if (!P2.is_array() || P2.size() != 3 || !P2[0].is_string()) continue;
                std::vector<Hit> Gs;
                Of(P2[0].get<std::string>(), nullptr, Gs, Pool);
                bool Gap = false;
                for (const Hit &G : Gs) { const json Rg = json::parse(G.Text.begin(), G.Text.end(), nullptr, false); if (Rg.is_object() && Rg.value("gap", false)) { Gap = true; break; } }
                if (Gap) { Out.push_back(P2[0].get<std::string>()); break; }
            }
            break;
        }
        if (!Rec.empty()) Out.push_back(Rec);
        for (const Hit &H : Cs)
        {
            if (H.State < 0) continue;
            const json R = json::parse(H.Text.begin(), H.Text.end(), nullptr, false);
            if (!R.is_object() || R.value("kind", std::string()) != "pieces" || !R.contains("pieces")) continue;
            std::set<std::string> Seen;
            for (const auto &P2 : R["pieces"])
                if (P2.is_array() && P2.size() == 3 && P2[0].is_string() && Seen.insert(P2[0].get<std::string>()).second)
                {
                    std::vector<std::string> Sub;
                    Contribute(P2[0].get<std::string>(), Sub, Pool, Depth + 1);
                    if (!(Sub.size() == 1 && Sub[0] == P2[0].get<std::string>())) Out.insert(Out.end(), Sub.begin(), Sub.end());   // (a coded member: its content after the content holding it)
                }
            break;
        }
    }
    bool Anchor(const std::string &Node, std::vector<std::string> &Out, std::deque<std::string> &Pool, std::string &Err) const
    {
        const auto *M = Compose(Node, Err);
        if (!M) return false;
        for (const auto &[K, V] : *M) Contribute(V, Out, Pool, 0);
        return true;
    }
    void Reindex() { Inline.clear(); InlineLines = 0; for (auto It = Files.begin(); It != Files.end(); ++It) Index(It.key()); }
    bool Tabled(const std::string &N) const { const auto It = Files.find(N); return It != Files.end() && It->is_object() && It->contains("tabled"); }
    const std::string *NameOf(std::string_view Field) const { uint64_t I = 0; return U64v(Field, I) && I < Dict.size() ? &Dict[I] : nullptr; }
    int Eff(int State) const { return TableReset && State < 0 ? 0 : State; }

    //Every line of C (whose record Use takes), in the order of their records' names and places
    void Of(const std::string &C, const std::function<bool(const std::string &)> &Use, std::vector<Hit> &Out, std::deque<std::string> &Pool) const
    {
        const size_t From = Out.size();
        if (const auto It = Inline.find(C); It != Inline.end())
            for (const auto &[N, I] : It->second)
            {
                if (Use && !Use(*N)) continue;
                const json &X = Files.at(*N).at("produced").at(I);
                Pool.push_back(X[1].dump());
                Out.push_back({ *N, I, X[2].get<int>(), Pool.back() });
            }
        if (Table)
            for (size_t At = Table->LowerBound(C), Next; At < Table->N; At = Next)
            {
                const std::string_view L = Table->LineAt(At, Next);
                if (Field0(L) != C) break;
                Line X;
                if (!ParseLine(L, X)) continue;
                const std::string *N = NameOf(X.Name);
                if (!N || !Tabled(*N) || (Use && !Use(*N))) continue;
                Out.push_back({ *N, X.Idx, Eff(X.State), X.Recipe });
            }
        std::sort(Out.begin() + static_cast<std::ptrdiff_t>(From), Out.end(), [](const Hit &A, const Hit &B) { return A.Name != B.Name ? A.Name < B.Name : A.Idx < B.Idx; });
    }
    //Every live line of the table, in its order (state as it reads now)
    template <class F> void EachTabled(F &&Fn) const
    {
        if (!Table) return;
        Table->Sequential();
        for (size_t At = 0, Next; At < Table->N; At = Next)
        {
            Line X;
            if (!ParseLine(Table->LineAt(At, Next), X)) continue;
            const std::string *N = NameOf(X.Name);
            if (N && Tabled(*N)) Fn(*N, X, Eff(X.State));
        }
        Table->Random();
    }
};

std::string FolderHash(const fs::path &Package)
{
    std::error_code Ec;
    const fs::path A = fs::weakly_canonical(Package, Ec);
    return Hex(Cid::Sha256((Ec ? Package : A).string())).substr(0, 32);
}

//An older build's whole cache of the folder (MetaPackageFormat 27 as it was: everything inline, version 4)
fs::path LegacyFile(const fs::path &Package, const fs::path &Dir) { return Dir / (FolderHash(Package) + ".json"); }
fs::path StemOf(const fs::path &Package, const fs::path &Dir) { return Dir / (FolderHash(Package) + ".v5"); }
fs::path TablePath(const fs::path &Stem, uint64_t Gen) { return Stem.string() + "." + std::to_string(Gen) + ".tab"; }
fs::path OffPath(fs::path Tab) { return Tab.replace_extension(".off"); }

//A table written from lines that name their records (escaped): each record named by its place in Dict instead
std::function<bool(std::string &)> ByPlace(const std::vector<std::string> &Dict)
{
    auto At = std::make_shared<std::map<std::string, size_t>>();
    for (size_t I = 0; I < Dict.size(); ++I) (*At)[Dict[I]] = I;
    return [At](std::string &L) {
        Line X;
        if (!ParseLine(L, X)) return false;
        const auto It = At->find(UnescName(X.Name));
        if (It == At->end()) return false;
        L = RawLine(X.Cid, std::to_string(It->second), X.Idx, X.State, X.Recipe);
        return true;
    };
}

//A table and its offsets written to .tmp files put in place (the offsets first: a table is never there without them)
bool PutTable(const fs::path &Tab)
{
    std::error_code Ec;
    fs::rename(OffPath(Tab).string() + ".tmp", OffPath(Tab), Ec);
    if (!Ec) fs::rename(Tab.string() + ".tmp", Tab, Ec);
    if (Ec) { fs::remove(Tab.string() + ".tmp", Ec); fs::remove(OffPath(Tab).string() + ".tmp", Ec); return false; }
    return true;
}
void DropTable(const fs::path &Tab) { std::error_code Ec; fs::remove(Tab, Ec); fs::remove(OffPath(Tab), Ec); fs::remove(Tab.string() + ".tmp", Ec); fs::remove(OffPath(Tab).string() + ".tmp", Ec); }

//A JSON document read with its big parts handed over as each is read (never all of it in memory, nor a trace of it
//left behind): Hand says, for a value about to be added where Path is (each open object's key, "[]" in an array),
//whether Take gets it instead. The rest is built as json::parse builds it.
class Streamed : public nlohmann::json_sax<json>
{
public:
    using HandFn = std::function<bool(const std::vector<std::string> &)>;
    using TakeFn = std::function<void(const std::vector<std::string> &, json &&)>;
    Streamed(HandFn H, TakeFn T) : Hand(std::move(H)), Take(std::move(T)) {}
    json Root;
    bool Ok = true;
    bool null() override { return Add(json(nullptr)); }
    bool boolean(bool V) override { return Add(json(V)); }
    bool number_integer(number_integer_t V) override { return Add(json(V)); }
    bool number_unsigned(number_unsigned_t V) override { return Add(json(V)); }
    bool number_float(number_float_t V, const string_t &) override { return Add(json(V)); }
    bool string(string_t &V) override { return Add(json(std::move(V))); }
    bool binary(binary_t &) override { return Add(json()); }               // (never in JSON text)
    bool start_object(std::size_t) override { Open.push_back({ json::object(), {} }); Path.emplace_back(); return true; }
    bool key(string_t &K) override { Open.back().Key = K; Path.back() = K; return true; }
    bool end_object() override { return Close(); }
    bool start_array(std::size_t) override { Open.push_back({ json::array(), {} }); Path.emplace_back("[]"); return true; }
    bool end_array() override { return Close(); }
    bool parse_error(std::size_t, const std::string &, const nlohmann::detail::exception &) override { Ok = false; return false; }
private:
    struct Frame { json V; std::string Key; };
    std::vector<Frame> Open;
    std::vector<std::string> Path;
    HandFn Hand;
    TakeFn Take;
    bool Close() { json V = std::move(Open.back().V); Open.pop_back(); Path.pop_back(); return Add(std::move(V)); }
    bool Add(json V)
    {
        if (Open.empty()) { Root = std::move(V); return true; }
        if (Hand(Path)) { Take(Path, std::move(V)); return true; }
        Frame &F = Open.back();
        if (F.V.is_object()) F.V[F.Key] = std::move(V); else F.V.push_back(std::move(V));
        return true;
    }
};

//The folder's index as kept, and its table; a table gone (a cache copied without it) leaves its records out, so their
//files are worked out again
bool LoadIndex(const fs::path &Stem, json &Doc, std::shared_ptr<Mapped> &Table)
{
    std::ifstream In(Stem.string() + ".json", std::ios::binary);
    if (!In) return false;
    json D = json::parse(In, nullptr, false);
    if (!D.is_object() || D.value("version", 0) != kVersion) return false;
    if (D.contains("tablegen") && D["tablegen"].is_number_unsigned())
    {
        Table = Mapped::Open(TablePath(Stem, D["tablegen"].get<uint64_t>()));
        //(the table the index was written beside, to the byte: one cut short, which a machine that stopped between the
        //two files' writes leaves, held none of the lines the index says it does)
        if (Table && D.contains("tablebytes") && D["tablebytes"] != Table->N) Table = nullptr;
        if (!Table)
        {
            LogWarn("CidCache::Folder", Stem.string() + ": its table is gone: the files it held are read again");
            if (D.contains("files") && D["files"].is_object())
                for (auto It = D["files"].begin(); It != D["files"].end();)
                {
                    if (It->is_object() && It->contains("tabled")) It = D["files"].erase(It);
                    else ++It;
                }
            D.erase("tablegen"); D.erase("tablejudge"); D.erase("tablelines"); D.erase("names");
        }
    }
    Doc = std::move(D);
    return true;
}

//An older build's cache (version 4) turned into an index and a table, streamed (its lines never all in memory at once),
//nothing hashed again; written at once
bool Convert(const fs::path &Legacy, const fs::path &Stem, json &Doc, std::shared_ptr<Mapped> &Table)
{
    std::ifstream In(Legacy, std::ios::binary);
    if (!In) return false;
    const auto T0 = std::chrono::steady_clock::now();
    Sorter S(Stem.string() + ".conv", LineKey);
    std::map<std::string, uint64_t> Places, Count;
    Streamed X0([](const std::vector<std::string> &P) { return P.size() == 4 && P[0] == "files" && P[2] == "produced" && P[3] == "[]"; },
                [&](const std::vector<std::string> &P, json &&V) {           // (kept in the table, not in the index)
                    const uint64_t I = Places[P[1]]++;
                    if (ValidLine(V) && LineSafe(V[0].get<std::string>())) { S.Add(MakeLine(V[0].get<std::string>(), P[1], I, V[2].get<int>(), V[1].dump())); ++Count[P[1]]; }
                });
    if (!json::sax_parse(In, &X0) || !X0.Ok) return false;
    json D = std::move(X0.Root);
    if (!D.is_object() || D.value("version", 0) != kLegacyVersion || !D.contains("files") || !D["files"].is_object()) return false;
    for (auto &[N, Rec] : D["files"].items())
        if (Rec.is_object() && Rec.contains("produced"))
        {
            const auto C = Count.find(N);
            if (C == Count.end()) continue;                                // (none: as it was)
            Rec.erase("produced");
            Rec["tabled"] = C->second;
        }
    uint64_t Lines = 0;
    const fs::path Tab = TablePath(Stem, 1);
    std::vector<std::string> Dict;
    for (const auto &[N, K] : Count) Dict.push_back(N);
    if (!S.Finish(Tab.string() + ".tmp", {}, false, Lines, ByPlace(Dict), OffPath(Tab).string() + ".tmp") || !PutTable(Tab)) { DropTable(Tab); return false; }
    Table = Mapped::Open(Tab);
    if (!Table) return false;
    json X = { {"version", kVersion}, {"judge", D.value("judge", std::string())}, {"package", D.value("package", std::string())},
               {"tablegen", 1}, {"tablejudge", D.value("judge", std::string())}, {"tablelines", Lines}, {"tablebytes", Table->N}, {"names", Dict} };
    X["files"] = std::move(D["files"]);
    if (!WriteAtomically(Stem.string() + ".json", X.dump())) return false;
    Doc = std::move(X);
    LogOut("CidCache::Folder", Legacy.string() + ": an older build's cache, kept as an index and a table of " + std::to_string(Lines) + " lines in "
           + std::to_string(static_cast<int>(std::chrono::duration<double>(std::chrono::steady_clock::now() - T0).count())) + " s");
    return true;
}

//The table being written: the lines of records too big to keep inline, as they are hashed (Names: their records)
struct Pending { std::unique_ptr<Sorter> S; std::set<std::string> Names; };

//What the index says of its table
struct TableState { uint64_t Gen = 0, Lines = 0; std::string Judge; std::vector<uint64_t> Obsolete; };

//Every inline line, and the pending ones, into a new table written from the one before (the lines of its records
//still tabled kept, and those of Also, records the index may yet take back as they were (an open line's, before the
//opens are gone through); states Set changed; those of records gone or made again left out). The records become
//"tabled".
bool Merge(Pkg &P, const fs::path &Stem, Pending &Pend, TableState &T, const std::map<std::pair<std::string, uint64_t>, int> &Set,
           const std::set<std::string> &Also = {})
{
    if (!Pend.S) Pend.S = std::make_unique<Sorter>(Stem.string() + ".merge", LineKey);
    std::vector<std::unique_ptr<Source>> Older;
    if (P.Table)
    {
        std::set<std::string> Live = Also;
        for (auto It = P.Files.begin(); It != P.Files.end(); ++It) if (It->is_object() && It->contains("tabled")) Live.insert(It.key());
        for (const std::string &N : Pend.Names) Live.erase(N);
        for (auto It = P.Files.begin(); It != P.Files.end(); ++It) if (It->is_object() && It->contains("produced")) Live.erase(It.key());
        Older.push_back(std::make_unique<MapSource>(P.Table, [Live = std::move(Live), &P, &Set](std::string_view L, std::string &Out) {
            Line X;
            if (!ParseLine(L, X)) return false;
            const std::string *N = P.NameOf(X.Name);
            if (!N || !Live.count(*N)) return false;
            int S = P.Eff(X.State);
            if (const auto It = Set.find({ *N, X.Idx }); It != Set.end()) S = It->second;
            Out = RawLine(X.Cid, EscName(*N), X.Idx, S, X.Recipe);
            return true;
        }));
    }
    std::map<std::string, uint64_t> Moved;
    for (auto It = P.Files.begin(); It != P.Files.end(); ++It)
    {
        json &R = *It;
        if (!R.is_object() || !R.contains("produced") || !R["produced"].is_array() || R["produced"].empty()) continue;
        uint64_t I = 0, K = 0;
        for (const auto &X : R["produced"])
        {
            if (ValidLine(X) && LineSafe(X[0].get<std::string>())) { Pend.S->Add(MakeLine(X[0].get<std::string>(), It.key(), I, X[2].get<int>(), X[1].dump())); ++K; }
            ++I;
        }
        Moved[It.key()] = K;
    }
    //the new table's records: those whose lines it keeps, and those it takes
    std::set<std::string> Names(Pend.Names.begin(), Pend.Names.end());
    for (const auto &[N, K] : Moved) Names.insert(N);
    if (P.Table) for (auto It = P.Files.begin(); It != P.Files.end(); ++It) if (It->is_object() && It->contains("tabled")) Names.insert(It.key());
    for (const std::string &N : Also) Names.insert(N);
    std::vector<std::string> Dict(Names.begin(), Names.end());
    const uint64_t Gen = T.Gen + 1;
    const fs::path Tab = TablePath(Stem, Gen);
    uint64_t Lines = 0;
    if (!Pend.S->Finish(Tab.string() + ".tmp", std::move(Older), false, Lines, ByPlace(Dict), OffPath(Tab).string() + ".tmp") || !PutTable(Tab)) { DropTable(Tab); return false; }
    auto M = Mapped::Open(Tab);
    if (!M) return false;
    for (const auto &[N, K] : Moved) { json &R = P.Files[N]; R.erase("produced"); R["tabled"] = K; }
    if (T.Gen) T.Obsolete.push_back(T.Gen);
    T.Gen = Gen; T.Lines = Lines; T.Judge = kJudge;
    P.Table = std::move(M);
    P.Dict = std::move(Dict);
    P.TableReset = false;
    Pend = Pending();
    P.Reindex();
    return true;
}

// ---- choosing ----------------------------------------------------------------------------------------------------

//The CIDs a choice walks: from those needed, outward through every input of every recipe of each (the closure: what
//any of them could be made of). Choosing over it chooses what choosing over everything would for each of them: when a
//CID is chosen depends only on when its recipes' inputs are, all within the closure.
struct Entry;
struct Cand
{
    std::string_view Text;                       // the recipe as its folder keeps it (paths by name)
    const fs::path *Pkg = nullptr;               // that folder
    int State = 0, Was = 0, Pref = 0;
    bool Tried = false;                          // (checked once at least: what --progress counts)
    uint64_t Size = 0;                           // the bytes it makes (what checking it reads)
    std::vector<Entry *> Deps;
    const std::string *Name = nullptr;           // (a folder's own check: its record and place)
    uint64_t Idx = 0;
    json R() const { return Absolute(json::parse(Text.begin(), Text.end()), *Pkg); }
};
struct Entry
{
    const std::string *Cid = nullptr;
    std::vector<Cand> Rs;
    Cand *Chosen = nullptr;
    bool Walked = false, Stored = false, Out = false;
};
using Graph = std::map<std::string, Entry>;

//Verdict: a line not checked yet, given its recipe (paths absolute): what was kept of a check of it (its State set)
//Pr: each CID walked counted (the closure's size is known only once it is walked)
//DECISION 27: a file with a flat line (its bytes as ranges of the package's stored files) is gathered by it alone, so
//reading a version deep in a chain resolves only stored files; off, every line counts (a reader that entered the chain
//from elsewhere, without those stored files, falls back to the canonical lines over the parent's anchor)
thread_local bool PreferFlat = true;
thread_local bool Unchecked = false;                         // (Recipes, Check false: a recipe is chosen without its bytes being made)
thread_local bool FlatTaken = false;                         // (a flat line was taken over a canonical one in this walk)

void Gather(Graph &W, const std::vector<Pkg *> &Ps, std::vector<std::string> Todo, std::deque<std::string> &Pool, std::set<std::string> *Names,
            const std::function<void(const std::string &, Cand &, const json &)> &Verdict, Progress *Pr = nullptr)
{
    std::vector<Hit> Hs;
    while (!Todo.empty())
    {
        const std::string C = std::move(Todo.back());
        Todo.pop_back();
        const auto It = W.try_emplace(C).first;
        Entry &E = It->second;
        if (E.Walked) continue;
        E.Walked = true;
        E.Cid = &It->first;
        if (Pr) Pr->Add(1, 0, C);
        if (!C.empty() && C[0] == '@')
        {   // a node's anchor named by a piece (DECISION 27): its files joined in order, from the first folder holding it
            for (Pkg *P : Ps)
            {
                std::vector<std::string> A;
                std::string AErr;
                if (!P->Anchor(C.substr(1), A, Pool, AErr) || A.empty()) continue;
                uint64_t Size = 0;
                bool Sized = true;
                for (const std::string &X : A)
                {
                    std::vector<Hit> Hz;
                    P->Of(X, nullptr, Hz, Pool);
                    bool Got = false;
                    for (const Hit &H : Hz)
                    {
                        const json R2 = json::parse(H.Text.begin(), H.Text.end(), nullptr, false);
                        if (R2.is_object() && R2.contains("size") && R2["size"].is_number_unsigned()) { Size += R2["size"].get<uint64_t>(); Got = true; break; }
                    }
                    if (!Got) { Sized = false; break; }
                }
                if (!Sized) continue;
                const json R = { {"kind", "join"}, {"size", Size}, {"srcs", A} };
                Pool.push_back(R.dump());
                Cand X;
                X.Text = Pool.back(); X.Pkg = &P->Package; X.State = 1; X.Was = 1; X.Pref = Preference(R); X.Size = Size;
                for (const std::string &D : Deps(R))
                {
                    const auto Dt = W.try_emplace(D).first;
                    Dt->second.Cid = &Dt->first;
                    X.Deps.push_back(&Dt->second);
                    if (!Dt->second.Walked) Todo.push_back(D);
                }
                E.Rs.push_back(std::move(X));
                break;
            }
            continue;
        }
        for (Pkg *P : Ps)
        {
            Hs.clear();
            P->Of(C, nullptr, Hs, Pool);
            bool FlatHere = false;
            if (PreferFlat)
                for (const Hit &H : Hs)
                    if (H.State >= 0 && H.Text.find("\"flat\":true") != std::string_view::npos) { FlatHere = true; break; }
            for (Hit &H : Hs)
            {
                if (H.State < 0) continue;                                  // (found not to make it: never chosen)
                if (FlatHere && H.Text.find("\"flat\":true") == std::string_view::npos) { FlatTaken = true; continue; }   // (its flat line only)
                json R = json::parse(H.Text.begin(), H.Text.end(), nullptr, false);
                if (!R.is_object()) continue;
                std::string_view Text = H.Text;
                if (R.contains("anchor") && R["anchor"].is_string())
                {   // a zpatch over a node's anchor: its base is those CIDs joined, in order
                    std::vector<std::string> A;
                    std::string AErr;
                    if (!P->Anchor(R["anchor"].get<std::string>(), A, Pool, AErr) || A.empty()) { LogWarn("CidCache", C + ": its anchor: " + AErr); continue; }
                    R.erase("anchor");
                    if (A.size() == 1) R["src"] = A[0]; else R["srcs"] = A;
                    Pool.push_back(R.dump());
                    Text = Pool.back();
                }
                Cand X;
                X.Text = Text; X.Pkg = &P->Package; X.State = H.State; X.Pref = Preference(R);
                if (const auto Sz = R.find("size"); Sz != R.end() && Sz->is_number_unsigned()) X.Size = Sz->get<uint64_t>();
                if (Names) { X.Name = &*Names->insert(H.Name).first; X.Idx = H.Idx; }
                if (X.State == 0 && Verdict) { Verdict(C, X, Absolute(R, P->Package)); if (X.State < 0) continue; }
                X.Was = X.State;
                for (const std::string &D : Deps(R))
                {
                    const auto Dt = W.try_emplace(D).first;
                    Dt->second.Cid = &Dt->first;
                    X.Deps.push_back(&Dt->second);
                    if (!Dt->second.Walked) Todo.push_back(D);
                }
                E.Rs.push_back(std::move(X));
            }
        }
        std::stable_sort(E.Rs.begin(), E.Rs.end(), [](const Cand &A, const Cand &B) { return A.Pref < B.Pref; });
    }
}

//The least fixpoint, round by round: a CID is producible in the first round where one of its recipes' inputs all are
//(from earlier rounds); that recipe is the one chosen, and one not yet checked is checked then (its bytes made and
//hashed, over the recipes chosen before it: a recipe that does not make its CID is never handed a mount). What is
//chosen never goes round in a circle; at most kMaxDepth rounds (deeper chains are not made). The store a check makes
//its bytes with holds the recipes chosen for its inputs, all the way down, put there as a check first needs them.
//Pr: each recipe checked counted with the bytes it makes, the first time it is checked (one that did not read is checked
//again in a later round); a CID chosen takes the checks its other recipes will never need off the total.
void Choose(Graph &W, const std::function<void(const std::string &, const json &, Made, const std::string &)> &Checked, Progress *Pr = nullptr)
{
    cidstore::Store St({});
    const auto Stock = [&](const Cand &X) {
        std::vector<Entry *> Todo(X.Deps.begin(), X.Deps.end());
        while (!Todo.empty())
        {
            Entry *E = Todo.back();
            Todo.pop_back();
            if (E->Stored || !E->Chosen) continue;
            E->Stored = true;
            cidstore::Recipe Y;
            std::string Why;
            if (cidstore::ParseRecipe(E->Chosen->R(), Y, Why)) St.put(*E->Cid, std::move(Y));
            for (Entry *D : E->Chosen->Deps) Todo.push_back(D);
        }
    };
    for (int Round = 0; Round < cidstore::Store::kMaxDepth; ++Round)
    {
        std::vector<std::pair<Entry *, Cand *>> Now;
        for (auto &[C, E] : W)
        {
            if (E.Chosen) continue;
            for (Cand &X : E.Rs)
            {
                if (X.State < 0) continue;
                if (!std::all_of(X.Deps.begin(), X.Deps.end(), [](const Entry *D) { return D->Chosen != nullptr; })) continue;
                std::string Why;
                const json R = X.R();
                if (X.State == 1 || Unchecked) { cidstore::Recipe Y; if (!cidstore::ParseRecipe(R, Y, Why)) continue; }   // (this build cannot read it: left as it was)
                else
                {
                    if (Pr) Pr->Add(0, 0, C);                                   // (what a slow check is at)
                    Stock(X);
                    const Made M = Makes(St, C, R, Why);
                    if (Pr && !X.Tried) Pr->Add(1, static_cast<int64_t>(X.Size));
                    X.Tried = true;
                    if (M == Made::Wrong) X.State = -1;
                    if (M == Made::Yes) { X.State = 1; E.Stored = true; }   // (Makes keeps it in the store)
                    Checked(C, R, M, Why);
                    if (M != Made::Yes) continue;
                }
                Now.push_back({ &E, &X });
                break;
            }
        }
        if (Now.empty()) break;
        for (auto &[E, X] : Now) E->Chosen = X;
        if (Pr)
            for (auto &[E, X] : Now)
                for (const Cand &Y : E->Rs) if (Y.State == 0 && !Y.Tried) Pr->AddTotal(-1, -static_cast<int64_t>(Y.Size));
        St.forget();                                                     // (its files closed between rounds: a folder of thousands)
    }
}

//Every file of a package, its folders' too (a library kept as libraries/<maven path>/x.jar; a linked folder into the
//live library, as the stage keeps unchanged storage): followed, each folder once (a link that comes back is not walked
//again), at most 32 deep; hidden names are scratch, never storage. Ec: the folder did not list.
void ListFiles(const fs::path &Package, std::vector<fs::path> &Es, std::error_code &Ec)
{
    std::set<fs::path> Seen;
    { std::error_code Ce; Seen.insert(fs::canonical(Package, Ce)); }
    fs::recursive_directory_iterator It(Package, fs::directory_options::follow_directory_symlink | fs::directory_options::skip_permission_denied, Ec), End;
    for (; !Ec && It != End; It.increment(Ec))
    {
        std::error_code Fe;
        const std::string N = It->path().filename().string();
        if (N.empty() || N[0] == '.') { if (It->is_directory(Fe)) It.disable_recursion_pending(); continue; }
        if (It->is_directory(Fe))
        {
            std::error_code Ce;
            if (It.depth() >= 31 || !Seen.insert(fs::canonical(It->path(), Ce)).second) It.disable_recursion_pending();
            continue;
        }
        if (!It->is_regular_file(Fe)) continue;
        Es.push_back(It->path());
    }
}

//Refresh's work: the folder's records brought up to date (and kept), as Folder documents
//Prog: each file counted with its size once it is known again or hashed (and named while it is hashed), each open named
std::unique_ptr<Pkg> Refresh(const fs::path &Package, const fs::path &Dir, std::string *Err, bool CheckLines, Progress *Prog = nullptr)
{
    std::lock_guard<std::mutex> G(CacheLock());
    const fs::path Stem = StemOf(Package, Dir);
    FileLock Fl(Stem.string() + ".lock");
    auto P = std::make_unique<Pkg>();
    P->Package = Package;
    json Old = json::object();
    {
        std::shared_ptr<Mapped> T;
        if (!LoadIndex(Stem, Old, T) && !Convert(LegacyFile(Package, Dir), Stem, Old, T)) { Old = json::object(); T = nullptr; }
        P->Table = std::move(T);
    }
    TableState Tab;
    if (P->Table)
    {
        Tab.Gen = Old.value("tablegen", uint64_t(0));
        Tab.Lines = Old.value("tablelines", uint64_t(0));
        Tab.Judge = Old.value("tablejudge", std::string());
        P->TableReset = Tab.Judge != kJudge;
        if (Old.contains("names") && Old["names"].is_array()) for (const auto &X : Old["names"]) P->Dict.push_back(X.is_string() ? X.get<std::string>() : std::string());
    }
    const uint64_t GenAtStart = Tab.Gen;
    //(moved out, never copied: a record-level plugin's package holds millions of recipes)
    json OldFiles = Old.contains("files") && Old["files"].is_object() ? std::move(Old["files"]) : json::object();
    if (Old.value("judge", std::string()) != kJudge)                  // another build's wrong verdicts: judged again
        for (auto &[N, Rec] : OldFiles.items()) if (Rec.is_object() && Rec.contains("produced") && Rec["produced"].is_array())
            for (auto &X : Rec["produced"]) if (X.is_array() && X.size() == 3 && X[2].is_number_integer() && X[2].get<int>() < 0) X[2] = 0;
    std::error_code Ec;
    std::vector<fs::path> Es;
    ListFiles(Package, Es, Ec);
    if (Ec)                                                               // a folder that does not list: what was known stays
    {
        if (Err) *Err = "cannot list " + Package.string() + ": " + Ec.message();
        P->Files = std::move(OldFiles);
        P->Reindex();
        return P;
    }
    std::sort(Es.begin(), Es.end());
    bool Changed = !Old.contains("files");
    Pending Pend;
    for (const fs::path &F : Es)
    {
        const std::string N = F.lexically_relative(Package).generic_string();   // (its path in the folder: names repeat across folders)
        const json S = Stamp(F);
        if (Prog) Prog->Add(0, 0, N);
        json Rec;
        //(a record that says its file did not read is no answer to keep: the file is read again. A read that failed
        //for the moment's sake, a disk's or the process's, left its file making nothing for as long as its stamp stood.
        //One that says the file read and this build made no sense of it, "judged", is kept: for this build, and these
        //bytes, it is so however often it is asked, and asking hashes the whole file again)
        if (OldFiles.contains(N) && OldFiles[N].value("stamp", json()) == S && !S.is_null()
            && (!OldFiles[N].contains("error") || OldFiles[N].value("judged", std::string()) == kJudge)) Rec = std::move(OldFiles[N]);
        else if (F.extension() == ".json" && IsNodeFile(F)) { Changed = true; Rec = { {"stamp", S}, {"node", true}, {"cid", Cid::OfFile(F.string())} }; }   // a node file: no storage (kept, so not parsed again; its CID for anchors)
        else
        {
            Changed = true;
            std::vector<Produced> Pr; Opens Op; std::string Why;
            const auto T0 = std::chrono::steady_clock::now();
            Rec = { {"stamp", S} };
            //many lines, in this file or in the folder's files held so far: straight into the table being written (a
            //thousand versions of a few thousand lines each are no more to hold in memory than one of millions), each
            //as it is read from the file's own table
            uint64_t K = 0;
            bool Streamed = false;
            const auto Table = [&](size_t I, Produced &&X) {
                if (!Pend.S) Pend.S = std::make_unique<Sorter>(Stem.string() + ".merge", LineKey);
                if (LineSafe(X.Cid)) { Pend.S->Add(MakeLine(X.Cid, N, I, X.State, X.Recipe.dump())); ++K; }
            };
            const auto Src = OpenSource(F, N, Why);
            const bool Ok = Src && Produce(Src, F, N, Pr, Op, Why, [&](size_t Count) { return Streamed = Count > InlineRecipes || P->InlineLines + Count > InlineRecipes; }, Table);
            if (!Src || Src->Failed) Rec["error"] = Ok ? "its bytes did not all read" : Why;
            else if (!Ok) { Rec["error"] = Why; Rec["judged"] = kJudge; }
            if (Rec.contains("error")) LogWarn("CidCache::Folder", F.string() + ": " + Rec["error"].get<std::string>());
            if (Streamed) { Rec["tabled"] = K; Pend.Names.insert(N); }
            else if (Pr.size() > InlineRecipes || P->InlineLines + Pr.size() > InlineRecipes)
            {
                for (size_t I = 0; I < Pr.size(); ++I) Table(I, std::move(Pr[I]));
                Rec["tabled"] = K;
                Pend.Names.insert(N);
            }
            else { json Ps = json::array(); for (auto &X : Pr) Ps.push_back(json::array({ X.Cid, std::move(X.Recipe), X.State })); Rec["produced"] = std::move(Ps); }
            if (!Op.empty()) { json O = json::array(); for (auto &X : Op) O.push_back(json::array({ X.Cid, X.Plugin, X.Version, X.Desc, X.Sides })); Rec["opens"] = std::move(O); }
            const double Sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - T0).count();
            if (Sec > 5) LogOut("CidCache::Folder", "hashed " + F.string() + " in " + std::to_string(static_cast<int>(Sec)) + " s");
        }
        P->Put(N, std::move(Rec));
        if (OnInlineHeld) OnInlineHeld(P->InlineLines);
        if (Prog) Prog->Add(1, S.is_array() && !S.empty() && S[0].is_number_unsigned() ? static_cast<int64_t>(S[0].get<uint64_t>()) : 0);
    }
    const auto Fail = [&](const char *What) { LogErr("CidCache::Folder", Package.string() + ": its table could not be written (" + What + ")"); };
    //what the opens and checks below look up is in the table first, when it is much (the open lines' records kept as
    //they were come back below: their lines stay)
    std::set<std::string> OldOpens;
    for (auto It = OldFiles.begin(); It != OldFiles.end(); ++It) if (IsOpenKey(It.key()) && It->is_object() && It->contains("tabled")) OldOpens.insert(It.key());
    if (Pend.S || P->InlineLines > InlineRecipes)
    {
        Changed = true;
        if (!Merge(*P, Stem, Pend, Tab, {}, OldOpens))
        {   //(the lines hashed straight for the table are lost: their files are hashed again next time)
            Fail("lines hashed now");
            for (const std::string &N : Pend.Names) P->Files.erase(N);
            Pend = Pending();
        }
    }
    std::map<std::pair<std::string, uint64_t>, int> Set;                 // states found for tabled lines (an open's input; the checks)
    //`open` lines: a file of this folder (a plain file, or one its storage makes: a disc's cooked user data) read through
    //a VIEW description or a native plugin; each member listed as ranges of it is a range (or pieces) of it, hashed as
    //it is listed. A member a plugin lists in its decoded content is made only by a tree's coded line (the container
    //from content + record), never here. Kept by what was opened: a plain file's stamp, else its CID.
    {
        std::deque<std::string> Pool;
        std::map<std::string, std::optional<std::string>> PlainName;     // CID -> its plain file here (none: nullopt), as looked up
        const auto PlainOf = [&](const std::string &C) -> const std::string * {
            auto [It, New] = PlainName.try_emplace(C);
            if (New)
            {
                std::vector<Hit> Hs;
                P->Of(C, [](const std::string &N) { return !IsOpenKey(N); }, Hs, Pool);   // (the files' records: the opens' come after)
                for (const Hit &H : Hs)
                {
                    const json R = json::parse(H.Text.begin(), H.Text.end(), nullptr, false);
                    if (R.is_object() && R.value("kind", std::string()) == "plain") { It->second = R.value("file", std::string()); break; }
                }
            }
            return It->second ? &*It->second : nullptr;
        };
        Opens Want;
        for (const auto &[N, Rec] : P->Files.items()) if (Rec.is_object() && Rec.contains("opens") && Rec["opens"].is_array()) for (const auto &O : Rec["opens"])
            if (O.is_array() && O.size() == 5 && O[0].is_string() && O[1].is_string() && O[2].is_number_unsigned() && O[3].is_string() && O[4].is_array())
                Want.push_back({ O[0].get<std::string>(), O[1].get<std::string>(), O[2].get<uint32_t>(), O[3].get<std::string>(), O[4].get<std::vector<std::string>>() });
        //the folder's recipes, for an opened file or a side input no plain file holds: those of its files' records and
        //of the opens gone through so far (kept, or made now: the same either way), one per CID, put in as a file needs
        //them (StockRecipes): for each, the first of its lines whose inputs are all made in turn, never round in a
        //ring, a plain file before a member, a member before a tree's line. (A disc stored as pieces of a file it also
        //lists as a member: that member's range of the disc is no way to make the disc. Each CID's first line that
        //read, whatever it read, was just that once the disc's open was kept from an earlier run and the open after it
        //was made again, its file copied anew: San Andreas and Vice City, "go round in a ring", their cabinets' files
        //then made by nothing.)
        std::unique_ptr<cidstore::Store> Made;
        //(a CID Made holds keeps the recipe it has: the others were chosen over it, and another line for it, an open's
        //listed since, could lead back to them)
        std::set<std::string> Stocked;                                   // the CIDs whose recipe Made holds
        struct From { std::string Name; uint64_t Idx = 0; };             // a line: its record and place
        std::map<std::string, std::vector<From>> Tried;                  // a CID's lines as LinesOf last gave them
        std::map<std::string, From> Chose;                               // the line each CID of Made was given
        std::vector<std::string> Order;                                  // those CIDs, each after what it is made of
        std::set<std::pair<std::string, uint64_t>> Skip;                 // lines that made nothing in this read
        const auto LinesOf = [&](const std::string &X) {
            struct Got { json R; int Pref; From F; };
            std::vector<Got> Gs;
            std::vector<Hit> Hs;
            P->Of(X, nullptr, Hs, Pool);
            for (const Hit &H : Hs)
            {
                const auto J = Set.find({ H.Name, H.Idx });
                if ((J != Set.end() ? J->second : H.State) < 0) continue;   // (found not to make it, before or in this read)
                if (Skip.count({ H.Name, H.Idx })) continue;                // (made nothing in this read)
                json R = json::parse(H.Text.begin(), H.Text.end(), nullptr, false);
                if (!R.is_object()) continue;
                const int Pref = Preference(R);
                Gs.push_back({ Absolute(std::move(R), Package), Pref, { H.Name, H.Idx } });
            }
            std::stable_sort(Gs.begin(), Gs.end(), [](const Got &A, const Got &B) { return A.Pref < B.Pref; });
            std::vector<json> Rs;
            std::vector<From> &T = Tried[X];
            T.clear();
            for (Got &G : Gs) { Rs.push_back(std::move(G.R)); T.push_back(std::move(G.F)); }
            return Rs;
        };
        const auto Stock = [&](const std::string &Root) {
            std::set<std::string> No;                                    // made by nothing here, as this walk found
            return StockRecipes<cidstore::Recipe>(Root, LinesOf,
                [](const json &R, cidstore::Recipe &Y) { std::string W2; return cidstore::ParseRecipe(R, Y, W2); },
                [&](const std::string &C) { return Stocked.count(C) ? 1 : No.count(C) ? -1 : 0; },
                [&](const std::string &C, cidstore::Recipe &&Y, size_t Which) { Made->put(C, std::move(Y)); Stocked.insert(C); Chose[C] = Tried[C][Which]; Order.push_back(C); },
                [&](const std::string &C) { No.insert(C); });
        };
        for (const Open &Op : Want)
        {
            const std::string &C = Op.Cid;
            std::string SideKey; for (const auto &X : Op.Sides) SideKey += "," + X;
            const std::string Key = "\x01open " + C + SideKey + " " + Op.Plugin + " " + std::to_string(Op.Version) + " " + Hex(Cid::Sha256(Op.Desc)).substr(0, 16);
            const std::string *Pn = PlainOf(C);
            if (Prog) Prog->Add(0, 0, "open " + C);
            json Of = json(C);
            if (Pn) { const auto Fr = P->Files.find(*Pn); Of = json::array({ *Pn, Fr != P->Files.end() && Fr->is_object() ? Fr->value("stamp", json()) : json() }); }
            json Rec;
            //(an open whose bytes could not be read or made is never kept as an answer: it is tried again. What it could
            //not do may be this folder's as it was then, a file not yet there, or the moment's: a ring among the
            //folder's recipes in Vagrant Story's case and in San Andreas's, kept for good. One the plugin or the
            //description said no to, of bytes that did read, "judged", is this build's judgement of those bytes, and
            //is kept: asking again makes and hashes what it opens, and gets the same no)
            if (OldFiles.contains(Key) && OldFiles[Key].value("of", json()) == Of
                && (!OldFiles[Key].contains("error") || OldFiles[Key].value("judged", std::string()) == kJudge))
            { P->Put(Key, OldFiles[Key]); continue; }
            Changed = true;
            Rec = { {"of", Of} };
            std::string Why;
            std::vector<std::shared_ptr<ReadNote>> Notes;                // what this open read: whether a read failed
            const auto Note = [&](const auto &S) { if (S) Notes.push_back(std::shared_ptr<ReadNote>(S, S.get())); return S; };
            //a file the folder holds: its plain file, else made from the folder's recipes and checked to be its bytes.
            //Other bytes: a line it was put together from is wrong. Which one is found (each file it is made of hashed,
            //those they are made of first: the first that is not its CID's bytes, its inputs being theirs), that line is
            //set aside, for this read and, kept as lines found wrong are, for those after it; what was put together is
            //taken back, and the walk goes on to the lines left. (A launch and the builder check no line as they read a
            //folder: an open whose input's first line was wrong failed at every one of their reads.)
            const auto Bytes = [&](const std::string &Want2, std::string &W) -> std::shared_ptr<ByteSource> {
                if (const std::string *F = PlainOf(Want2)) return Note(OpenSource(Package / *F, *F, W));
                std::string First;                                       // why the first line set aside made nothing
                for (;;)
                {
                    if (!Made) Made = std::make_unique<cidstore::Store>(std::map<std::string, cidstore::Recipe>{});
                    if (!Stock(Want2)) { W = First.empty() ? "nothing in the folder makes it" : First; return nullptr; }
                    auto Got = Made->get(Want2, W);
                    const auto B = Got ? Note(std::make_shared<WatchedMade>(std::move(Got), Want2)) : nullptr;
                    const std::string Is = B ? CidOfSource(*B) : std::string();
                    if (B && Is == Want2) return B;
                    //(not made, or its bytes did not read: a line under it may be the wrong one all the same, a patch
                    //over other bytes than its base's decoding to nothing. The search says)
                    const std::string *Bad = nullptr;
                    std::string Makes;
                    bool Nothing = false;
                    for (const std::string &X : Order)
                    {
                        std::string W3;
                        auto In = Made->get(X, W3);
                        if (!In) { Bad = &X; Nothing = true; if (First.empty()) First = W3; break; }
                        Makes = CidOfSource(*Note(std::make_shared<WatchedMade>(std::move(In), X)));
                        if (Makes.empty()) break;                        // (a read failed: nothing is concluded)
                        if (Makes != X) { Bad = &X; break; }
                    }
                    if (!Bad) { W = "its bytes do not read"; return nullptr; }
                    const From L = Chose.at(*Bad);
                    if (Nothing)
                    {   //its line makes nothing now, what it is made of being right: a record that does not read, or the
                        //moment's (a file gone, no room to decode in). Set aside for this read only, no verdict kept
                        Skip.insert({ L.Name, L.Idx });
                    }
                    else
                    {
                        LogWarn("CidCache::Folder", Package.string() + ": a line that should make " + *Bad + " does not: it makes other bytes (" + Makes + ")");
                        if (P->Tabled(L.Name)) Set[{ L.Name, L.Idx }] = -1;
                        else P->Files[L.Name]["produced"][L.Idx][2] = -1;
                    }
                    //what was put together is taken back, and with it what the store decoded and listed over the wrong
                    //bytes: it keeps those by the CIDs they were made of, not by the bytes those had
                    Made->forget();
                    Stocked.clear(); Order.clear();                      // (each is given its line anew as the walk comes to it)
                }
            };
            //what it opens: one file, or several joined in order (a disc's tracks: a CUE view's content is all of them)
            const std::vector<std::string> Parts = Split(C, "+");
            std::vector<std::pair<std::string, uint64_t>> PartAt;            // each part's CID and where it starts in the whole
            std::shared_ptr<ByteSource> Src;
            bool Refused = false;                                        // the plugin or the description said no
            {
                std::vector<std::shared_ptr<ByteSource>> Ps0; uint64_t At = 0;
                for (const std::string &Pt : Parts)
                {
                    auto B = Bytes(Pt, Why);
                    if (!B) { Ps0.clear(); if (Parts.size() > 1) Why = Pt + ": " + Why; break; }
                    PartAt.push_back({ Pt, At }); At += B->size(); Ps0.push_back(std::move(B));
                }
                if (!Ps0.empty()) Src = Ps0.size() == 1 ? Ps0[0] : std::make_shared<ConcatByteSource>(Ps0);
            }
            std::vector<std::shared_ptr<ByteSource>> SideBytes;
            for (const auto &X : Op.Sides) { if (!Src) break; auto B = Bytes(X, Why); if (!B) { Src = nullptr; Why = "its side input " + X + ": " + Why; break; } SideBytes.push_back(std::move(B)); }
            json Ps = json::array();
            //a member, by ranges of what it opens: hashed, and kept as a range or pieces of the files it lies in (a range
            //over joined files is split where they meet, each piece named by its own file's CID)
            const auto Keep = [&](const std::vector<std::pair<uint64_t, uint64_t>> &Ext, uint64_t Size, const std::shared_ptr<ByteSource> &Bs) {
                const std::string MC = Bs ? CidOfSource(*Bs) : std::string();
                if (MC.empty()) return;
                json P2 = json::array();
                for (const auto &[A0, Ln0] : Ext)
                    for (uint64_t A = A0, Ln = Ln0; Ln;)
                    {
                        size_t I = PartAt.size() - 1;
                        while (I > 0 && PartAt[I].second > A) --I;
                        const uint64_t End = I + 1 < PartAt.size() ? PartAt[I + 1].second : Src->size();
                        const uint64_t N = std::min(Ln, End - A), Off = A - PartAt[I].second;
                        if (!P2.empty() && P2.back()[0] == PartAt[I].first && P2.back()[2].get<uint64_t>() == Off) P2.back()[2] = Off + N;
                        else P2.push_back(json::array({ PartAt[I].first, Off, Off + N }));
                        A += N; Ln -= N;
                    }
                //the whole opened file (a one-track disc's cue view lists its track as all of the disc): that file
                //itself, no recipe of it; a range of itself would make it from itself, a ring
                if (P2.size() == 1 && P2[0][0] == MC) return;
                json R = { {"size", Size} };
                if (Size == 0) R["kind"] = "new";
                else if (P2.size() == 1) { R["kind"] = "range"; R["src"] = P2[0][0]; R["a"] = P2[0][1]; R["b"] = P2[0][2]; }
                else { R["kind"] = "pieces"; R["pieces"] = std::move(P2); }
                Ps.push_back(json::array({ MC, std::move(R), 1 }));
            };
            if (!Src) { Rec["error"] = Why; LogWarn("CidCache::Folder", Package.string() + ": opening " + C + ": " + Why); }
            else if (Op.Plugin == "vmdesc")
            {
                coding::Description D;
                std::vector<coding::ViewEntry> Es2;
                bool Ok = coding::Read(Op.Desc, D, Why) && D.view;
                if (Ok)
                {   //side 0 is the opened file itself; the line names the others, in the description's order
                    const size_t Reads = D.sides ? D.sides - 1u : 0u;
                    if (SideBytes.size() != Reads) { Ok = false; Why = "its description reads " + std::to_string(Reads) + " side input(s), the line names " + std::to_string(SideBytes.size()); }
                }
                if (Ok) Ok = coding::RunView(D, *Src, Es2, Why, 1ull << 32, SideBytes);
                if (!Ok) { if (Why.empty()) Why = "its description is no VIEW"; Refused = true; Rec["error"] = Why; LogWarn("CidCache::Folder", Package.string() + ": opening " + C + ": " + Why); }
                else
                    for (const auto &E : Es2)
                    {
                        if (E.dir) continue;
                        if (std::none_of(E.fromData.begin(), E.fromData.end(), [](bool B) { return B; })) { Keep(E.extents, E.size(), coding::ViewFileBytes(E, Src)); continue; }
                        //bytes the view writes (a cue sheet from a disc's table of contents: never stored): made by the
                        //view each time, a member of its listing. Its description goes inline, the very text run here (a
                        //tree renamed or rewritten later leaves this record standing: it names no tree)
                        const auto B = coding::ViewFileBytes(E, Src);
                        const std::string MC = B ? CidOfSource(*B) : std::string();
                        if (MC.empty()) continue;
                        json R = { {"kind", "view"}, {"size", E.size()}, {"path", E.path}, {"description", Op.Desc}, {"sides", Op.Sides} };
                        if (Parts.size() == 1) R["src"] = C; else R["srcs"] = Parts;
                        Ps.push_back(json::array({ MC, std::move(R), 1 }));
                    }
            }
            else
            {
                const vg_plugin *Pl = plugins::Find(Op.Plugin, Op.Version);
                std::vector<plugins::Member> Ms;
                size_t Coded = 0;
                if (!Pl || !plugins::List(*Pl, *Src, Ms, Why, SideBytes))
                { if (Why.empty()) Why = "no plugin " + Op.Plugin; Refused = true; Rec["error"] = Why; LogWarn("CidCache::Folder", Package.string() + ": opening " + C + ": " + Why); }
                else
                    for (const auto &M : Ms)
                    {
                        if (M.kind != VG_FILE) continue;
                        if (M.where != VG_IN_CONTAINER) { ++Coded; continue; }
                        std::vector<std::pair<uint64_t, uint64_t>> Ext;
                        std::vector<std::shared_ptr<ByteSource>> Pieces;
                        uint64_t Sum = 0; bool Bad = false;
                        for (const auto &E : M.extents)
                        {
                            if (E.at > Src->size() || E.n > Src->size() - E.at) { Bad = true; break; }
                            Ext.push_back({ E.at, E.n }); Sum += E.n;
                            Pieces.push_back(std::make_shared<SliceByteSource>(Src, E.at, E.n));
                        }
                        if (Bad || Sum != M.size) { LogWarn("CidCache::Folder", Package.string() + ": " + Op.Plugin + " lists " + M.path + " out of its container"); continue; }
                        Keep(Ext, M.size, Pieces.empty() ? std::make_shared<MemByteSource>(std::vector<uint8_t>()) : Pieces.size() == 1 ? Pieces[0] : std::make_shared<ConcatByteSource>(Pieces));
                    }
                if (Coded) LogOut("CidCache::Folder", Package.string() + ": " + std::to_string(Coded) + " member(s) of " + C + " are coded: a tree's coded line makes them");
            }
            Rec["produced"] = std::move(Ps);
            //a read that failed: what was listed stands for this read, and the open is no answer to keep (a member left
            //out for a read's sake was left out for good, the open named by a CID never asked again)
            const bool Unread = std::any_of(Notes.begin(), Notes.end(), [](const std::shared_ptr<ReadNote> &X) { return X->Failed.load(); });
            if (Unread && !Rec.contains("error")) { Rec["error"] = "its bytes did not all read"; LogWarn("CidCache::Folder", Package.string() + ": opening " + C + ": its bytes did not all read"); }
            if (Refused && !Unread) Rec["judged"] = kJudge;
            P->Put(Key, std::move(Rec));
        }
    }
    //every line not yet checked whose inputs this folder makes: made and hashed now, once (what needs another folder's
    //storage is checked when a launch first chooses it, Recipes)
    if (CheckLines)
    {
        std::vector<std::string> Need;
        for (const auto &[C, Refs] : P->Inline)
            for (const auto &[N, I] : Refs) if (P->Files.at(*N).at("produced").at(I)[2].get<int>() == 0) { Need.push_back(C); break; }
        std::string Last;
        P->EachTabled([&](const std::string &, const Line &X, int S) { if (S == 0 && X.Cid != Last) { Last = std::string(X.Cid); Need.push_back(Last); } });
        if (!Need.empty())
        {
            Graph W;
            std::deque<std::string> Pool;
            std::set<std::string> Names;
            Gather(W, { P.get() }, std::move(Need), Pool, &Names, nullptr);
            Choose(W, [&](const std::string &C, const json &, Made M, const std::string &Why) {
                if (M != Made::Yes) LogWarn("CidCache::Folder", Package.string() + ": a line that should make " + C + (M == Made::Wrong ? " does not: " : " does not read now: ") + Why); });
            for (auto &[C, E] : W)
                for (const Cand &X : E.Rs)
                {
                    if (X.State == X.Was) continue;
                    Changed = true;
                    if (P->Tabled(*X.Name)) Set[{ *X.Name, X.Idx }] = X.State;
                    else P->Files[*X.Name]["produced"][X.Idx][2] = X.State;
                }
        }
    }
    if (OldFiles.size() != P->Files.size()) Changed = true;                 // a file gone
    if (Changed)
    {
        uint64_t Live = 0;
        for (const auto &R : P->Files) if (R.is_object() && R.contains("tabled") && R["tabled"].is_number_unsigned()) Live += R["tabled"].get<uint64_t>();
        const uint64_t Dead = Tab.Lines > Live ? Tab.Lines - Live : 0;  // lines of records gone or made again
        if (!Set.empty() || P->InlineLines > InlineRecipes || (P->Table && Dead > std::max<uint64_t>(InlineRecipes, Live)))
            if (!Merge(*P, Stem, Pend, Tab, Set)) Fail("its recipes");    // (the index as it is: a check found now is made again)
    }
    if (Changed)
    {
        json Doc = { {"version", kVersion}, {"judge", kJudge}, {"package", Package.string()} };
        if (Tab.Gen) { Doc["tablegen"] = Tab.Gen; Doc["tablejudge"] = Tab.Judge; Doc["tablelines"] = Tab.Lines; Doc["tablebytes"] = P->Table->N; Doc["names"] = P->Dict; }
        Doc["files"] = std::move(P->Files);
        const bool Kept = WriteAtomically(Stem.string() + ".json", Doc.dump());
        P->Files = std::move(Doc["files"]);
        //the tables this one replaces go; not kept, the index before still names the one before, and those made now go
        if (Kept) for (const uint64_t G0 : Tab.Obsolete) DropTable(TablePath(Stem, G0));
        else for (uint64_t G0 = GenAtStart + 1; G0 <= Tab.Gen; ++G0) DropTable(TablePath(Stem, G0));
    }
    return P;
}

// ---- checked -----------------------------------------------------------------------------------------------------

//What was checked across folders (a line over another package's storage), by CID and recipe (RecipeKey): checked.json
//(lately) over checked.tab (key \t verdict, by key)
struct CheckedStore
{
    fs::path Dir;
    json Side = json::object();
    std::shared_ptr<Mapped> Table;

    json ReadSide() const
    {
        std::ifstream In(Dir / "checked.json", std::ios::binary);
        if (!In) return json::object();
        json J = json::parse(In, nullptr, false);
        return J.is_object() ? J : json::object();
    }
    bool SideBig() const { std::error_code Ec; const auto N = fs::file_size(Dir / "checked.json", Ec); return !Ec && N > CheckedSideBytes; }
    //checked.json into the table (Now: as read; else streamed from the file, an older build's whole one): the table
    //written again, the newest verdict of each key kept; checked.json emptied
    void MergeSide(const json *Now)
    {
        Sorter S(Dir / "checked.merge", CheckedKey);
        const auto Add = [&](const std::string &K, const json &V) { if (LineSafe(K)) S.Add(K + "\t" + V.dump() + "\n"); };
        if (Now) for (const auto &[K, V] : Now->items()) Add(K, V);
        else
        {
            std::ifstream In(Dir / "checked.json", std::ios::binary);
            Streamed X([](const std::vector<std::string> &P) { return P.size() == 1; }, [&](const std::vector<std::string> &P, json &&V) { Add(P[0], V); });
            (void)json::sax_parse(In, &X);                                // (what read before an error is kept: each a verdict)
        }
        std::vector<std::unique_ptr<Source>> Older;
        if (auto T = Mapped::Open(Dir / "checked.tab")) Older.push_back(std::make_unique<MapSource>(std::move(T), nullptr));
        uint64_t Lines = 0;
        const fs::path Tab = Dir / "checked.tab";
        if (!S.Finish(Tab.string() + ".tmp", std::move(Older), true, Lines, nullptr, OffPath(Tab).string() + ".tmp") || !PutTable(Tab))
        {   //(the table before stays, and checked.json: nothing lost)
            std::error_code Ec; fs::remove(Tab.string() + ".tmp", Ec); fs::remove(OffPath(Tab).string() + ".tmp", Ec);
            return;
        }
        WriteAtomically(Dir / "checked.json", "{}");
    }
    void Open(const fs::path &D)
    {
        Dir = D;
        std::lock_guard<std::mutex> G(CacheLock());
        FileLock L(Dir / "checked.lock");
        if (SideBig()) MergeSide(nullptr);
        Side = ReadSide();
        Table = Mapped::Open(Dir / "checked.tab");
    }
    //the verdict kept for K (null: none)
    json Find(const std::string &K) const
    {
        if (const auto It = Side.find(K); It != Side.end()) return *It;
        if (Table && LineSafe(K))
        {
            size_t Next;
            const size_t At = Table->LowerBound(K);
            if (At < Table->N)
            {
                const std::string_view L = Table->LineAt(At, Next);
                if (Field0(L) == K)
                {
                    std::string_view V = L.substr(K.size() + 1);
                    if (!V.empty() && V.back() == '\n') V.remove_suffix(1);
                    return json::parse(V.begin(), V.end(), nullptr, false);
                }
            }
        }
        return nullptr;
    }
    //Fresh kept: read again under the locks and merged (two launches checking at once keep both)
    void Save(const json &Fresh)
    {
        std::lock_guard<std::mutex> G(CacheLock());
        FileLock L(Dir / "checked.lock");
        if (SideBig()) MergeSide(nullptr);
        json Now = ReadSide();
        for (const auto &[K, V] : Fresh.items()) Now[K] = V;
        std::string B = Now.dump();
        if (B.size() > CheckedSideBytes) MergeSide(&Now);
        else WriteAtomically(Dir / "checked.json", B);
    }
};

//What Recipes does, its result handed to Sink (each CID it makes, in order, and its recipe, paths absolute)
//Pr: its phases, index (every file of the folders, read again or known by its stamp), gather (the CIDs walked), check
//(the recipes checked by making their bytes), and write (the recipes handed to Sink, which says the bytes it wrote)
void Walk(const std::vector<fs::path> &Packages, const std::set<std::string> &Need, const fs::path &Dir, std::set<std::string> &Missing, bool WantRecipes,
          const std::function<uint64_t(const std::string &, const json &)> &Sink, Progress *Pr = nullptr)
{
    std::vector<std::unique_ptr<Pkg>> Ps;
    std::vector<Pkg *> Pp;
    {
        std::set<fs::path> Seen;
        std::vector<fs::path> Folders;
        for (const fs::path &P : Packages) if (Seen.insert(P).second) Folders.push_back(P);
        if (Pr)
        {   //(the folders listed once more, for the totals: Refresh lists each again under the cache's lock)
            int64_t N = 0, B = 0;
            for (const fs::path &P : Folders)
            {
                std::vector<fs::path> Es; std::error_code Ec;
                ListFiles(P, Es, Ec);
                N += static_cast<int64_t>(Es.size());
                for (const fs::path &F : Es) { std::error_code Fe; const auto Sz = fs::file_size(F, Fe); if (!Fe) B += static_cast<int64_t>(Sz); }
            }
            Pr->Phase("index", N, B);
        }
        for (const fs::path &P : Folders) { Ps.push_back(Refresh(P, Dir, nullptr, /*CheckLines=*/false, Pr)); Pp.push_back(Ps.back().get()); }
    }
    if (Pr) Pr->Phase("gather");
    CheckedStore Ck;
    Ck.Open(Dir);
    Graph W;
    std::deque<std::string> Pool;
    FlatTaken = false;
    //true: made; {"wrong": build}: wrong for that build only (another build judges it again); anything else: unchecked
    Gather(W, Pp, std::vector<std::string>(Need.begin(), Need.end()), Pool, nullptr, [&](const std::string &C, Cand &X, const json &R) {
        const json V = Ck.Find(RecipeKey(C, R));
        if (V.is_boolean() && V.get<bool>()) X.State = 1;
        else if (V.is_object() && V.value("wrong", std::string()) == kJudge) X.State = -1;
    }, Pr);
    if (Pr)
    {   //every recipe not checked yet, at most (a CID chosen spares its others)
        int64_t N = 0, B = 0;
        for (const auto &[C, E] : W) for (const Cand &X : E.Rs) if (X.State == 0) { ++N; B += static_cast<int64_t>(X.Size); }
        Pr->Phase("check", N, B);
    }
    Ck.Side = json::object();                                            // (read: no longer needed)
    json Fresh = json::object();
    bool NewChecks = false;
    //What was checked is kept as it goes (every minute), not only at the end: a check cut short (a validate killed at its
    //memory limit, 12-08 TotK after an hour of checks) starts again where it stopped, each recipe still checked once.
    auto LastSave = std::chrono::steady_clock::now();
    const auto Save = [&]() {
        if (Fresh.empty()) return;
        Ck.Save(Fresh);
        Fresh = json::object();
        LastSave = std::chrono::steady_clock::now();
        if (OnRecipesSaved) OnRecipesSaved();
    };
    Choose(W, [&](const std::string &C, const json &R, Made M, const std::string &Why) {
        if (M != Made::Unread) { Fresh[RecipeKey(C, R)] = M == Made::Yes ? json(true) : json({ {"wrong", kJudge} }); NewChecks = true; }   // (a read that failed: tried again)
        if (M != Made::Yes) LogWarn("CidCache::Recipes", "a recipe that should make " + C + (M == Made::Wrong ? " does not: " : " does not read now: ") + Why);
        if (std::chrono::steady_clock::now() - LastSave >= std::chrono::seconds(RecipeSaveSeconds)) Save(); }, Pr);
    if (NewChecks) Save();
    std::vector<Entry *> Todo;
    for (const std::string &C : Need) if (const auto It = W.find(C); It != W.end()) Todo.push_back(&It->second);
    while (!Todo.empty())
    {
        Entry *E = Todo.back();
        Todo.pop_back();
        if (E->Out) continue;
        if (!E->Chosen) { Missing.insert(*E->Cid); continue; }
        E->Out = true;
        for (Entry *D : E->Chosen->Deps) Todo.push_back(D);
    }
    if (PreferFlat && FlatTaken && !Missing.empty())
    {   // (a flat line's stored files are not all here: entered from elsewhere; again with the canonical lines)
        PreferFlat = false;
        Missing.clear();
        Walk(Packages, Need, Dir, Missing, WantRecipes, Sink, Pr);
        PreferFlat = true;
        return;
    }
    if (!WantRecipes) return;                                            // (what nothing makes, only)
    if (Pr)
    {
        int64_t N = 0;
        for (const auto &[C, E] : W) N += E.Out;
        Pr->Phase("write", N);
    }
    for (const auto &[C, E] : W)
        if (E.Out) { const uint64_t B = Sink(C, E.Chosen->R()); if (Pr) Pr->Add(1, static_cast<int64_t>(B), C); }
}

} // namespace

std::vector<fs::path> StorageFiles(const fs::path &Package, std::error_code &Ec)
{
    std::vector<fs::path> Es, Out;
    ListFiles(Package, Es, Ec);
    for (fs::path &F : Es) if (!(F.extension() == ".json" && IsNodeFile(F))) Out.push_back(std::move(F));
    std::sort(Out.begin(), Out.end());
    return Out;
}

const std::string &Judge() { return kJudge; }

std::vector<Produced> Folder(const fs::path &Package, const fs::path &Dir, std::string *Err, bool CheckLines)
{
    const auto P = Refresh(Package, Dir, Err, CheckLines);
    struct At { std::string Name; uint64_t Idx; Produced X; };
    std::vector<At> All;
    for (auto It = P->Files.begin(); It != P->Files.end(); ++It)
        if (It->is_object() && It->contains("produced") && (*It)["produced"].is_array())
        {
            uint64_t I = 0;
            for (auto &X : (*It)["produced"]) { if (ValidLine(X) && X[2].get<int>() >= 0) All.push_back({ It.key(), I, { X[0].get<std::string>(), std::move(X[1]), X[2].get<int>() } }); ++I; }
        }
    P->EachTabled([&](const std::string &N, const Line &X, int S) {
        if (S >= 0) All.push_back({ N, X.Idx, { std::string(X.Cid), json::parse(X.Recipe.begin(), X.Recipe.end(), nullptr, false), S } }); });
    std::sort(All.begin(), All.end(), [](const At &A, const At &B) { return A.Name != B.Name ? A.Name < B.Name : A.Idx < B.Idx; });
    std::vector<Produced> Out;
    Out.reserve(All.size());
    for (auto &A : All) Out.push_back(std::move(A.X));
    return Out;
}

json Recipes(const std::vector<fs::path> &Packages, const std::set<std::string> &Need, const fs::path &Dir, std::set<std::string> &Missing, bool WantRecipes,
             Progress *Pr, bool Check)
{
    json Out = json::object();
    struct Flag { bool Was; explicit Flag(bool V) : Was(Unchecked) { Unchecked = V; } ~Flag() { Unchecked = Was; } } Flag_(!Check);
    Walk(Packages, Need, Dir, Missing, WantRecipes, [&](const std::string &C, const json &R) -> uint64_t { Out[C] = R; return 0; }, Pr);
    return Out;
}

size_t UseRecipes(nlohmann::ordered_json &Spec, const fs::path &Dir, Progress *Pr)
{
    if (!Spec.contains("layers") || !Spec["layers"].is_array()) return 0;
    std::set<std::string> Need;
    std::vector<fs::path> Packages;
    std::vector<size_t> Layers;
    for (size_t I = 0; I < Spec["layers"].size(); ++I)
    {
        auto &L = Spec["layers"][I];
        if (!L.is_object() || L.value("type", std::string()) != "cids") continue;
        if (L.contains("delta")) continue;                                   // (SPEC_DELTA3: read from its node's delta, no recipes)
        Layers.push_back(I);
        if (L.contains("node") && L["node"].is_string()) Packages.push_back(fs::path(L["node"].get<std::string>()).parent_path());
        if (L.contains("folders") && L["folders"].is_array()) for (const auto &F : L["folders"]) if (F.is_string()) Packages.push_back(F.get<std::string>());
        if (L.contains("files") && L["files"].is_array())
            for (const auto &F : L["files"]) if (F.is_array() && F.size() >= 3 && F[2].is_string()) Need.insert(F[2].get<std::string>());
    }
    if (Layers.empty()) return 0;
    std::set<std::string> Missing;
    //the recipes file, written as it is made (never whole in memory) and named by its content: {cid: recipe, …} as
    //nlohmann writes an object, keys in order
    static std::atomic<unsigned> Seq{0};
    std::error_code Ec;
    fs::create_directories(Dir / "recipes", Ec);
    const fs::path Tmp = Dir / "recipes" / (".writing." + std::to_string(::getpid()) + "." + std::to_string(++Seq));
    Cid::Sha256Stream H;
    {
        std::vector<char> OB(1u << 20);
        std::ofstream O;
        O.rdbuf()->pubsetbuf(OB.data(), static_cast<std::streamsize>(OB.size()));
        O.open(Tmp, std::ios::binary | std::ios::trunc);
        const auto Put = [&](const std::string &S) { O.write(S.data(), static_cast<std::streamsize>(S.size())); H.Update(S.data(), S.size()); };
        bool First = true;
        Put("{");
        Walk(Packages, Need, Dir / "cids", Missing, true, [&](const std::string &C, const json &R) -> uint64_t {
            const std::string K = json(C).dump(), V = R.dump();
            const uint64_t N = K.size() + 1 + V.size() + (First ? 0 : 1);   // (what it writes: --progress counts it)
            if (!First) Put(",");
            First = false; Put(K); Put(":"); Put(V);
            return N; }, Pr);
        Put("}");
        O.close();
        if (O.fail()) LogErr("CidCache::UseRecipes", "cannot write " + Tmp.string());
    }
    const fs::path File = Dir / "recipes" / (Hex(H.Final()).substr(0, 32) + ".json");
    if (fs::exists(File, Ec)) fs::remove(Tmp, Ec);
    else { fs::rename(Tmp, File, Ec); if (Ec) fs::remove(Tmp, Ec); }
    for (size_t I : Layers) Spec["layers"][I]["source"] = File.string();
    size_t N = 0;
    for (size_t I : Layers)                                               // a listing that did not read (its node file changed)
        if (Spec["layers"][I].contains("error")) { ++N; LogErr("CidCache::UseRecipes", "a listing of " + Spec["layers"][I].value("node", std::string()) + " did not read: " + Spec["layers"][I].value("error", std::string())); }
    for (size_t I : Layers)
        for (const auto &F : Spec["layers"][I]["files"])
            if (F.is_array() && F.size() >= 3 && F[2].is_string() && Missing.count(F[2].get<std::string>()))
            {
                if (++N <= 20) LogErr("CidCache::UseRecipes", "nothing in its packages makes " + F[0].get<std::string>() + " (" + F[2].get<std::string>() + ")");
            }
    if (N > 20) LogErr("CidCache::UseRecipes", std::to_string(N - 20) + " more files nothing makes");
    return N;
}

// ---- a folder's storage asked a CID at a time

struct Lookup::Impl
{
    std::vector<std::unique_ptr<Pkg>> Ps;
    std::mutex Mu;
};

std::unique_ptr<Lookup> Lookup::Open(const std::vector<fs::path> &Packages, const fs::path &Dir)
{
    std::unique_ptr<Lookup> L(new Lookup);
    L->I = std::make_unique<Impl>();
    std::set<fs::path> Seen;
    for (const fs::path &P : Packages) if (Seen.insert(P).second) L->I->Ps.push_back(Refresh(P, Dir, nullptr, /*CheckLines=*/false, nullptr));
    return L;
}

Lookup::Lookup() = default;
Lookup::~Lookup() = default;

//As Gather finds a CID's lines (a node's anchor joined; a zpatch over an anchor given its base; a flat line before the
//canonical one beside it), each as a recipe with its paths absolute; lines found not to make the CID left out.
std::vector<json> Lookup::Of(const std::string &C)
{
    std::lock_guard<std::mutex> G(I->Mu);
    std::deque<std::string> Pool;
    struct Found { json R; int Pref; bool Flat; };
    std::vector<Found> Fs;
    if (!C.empty() && C[0] == '@')
    {
        for (const auto &P : I->Ps)
        {
            std::vector<std::string> A;
            std::string AErr;
            if (!P->Anchor(C.substr(1), A, Pool, AErr) || A.empty()) continue;
            uint64_t Size = 0;
            bool Sized = true;
            for (const std::string &X : A)
            {
                std::vector<Hit> Hz;
                P->Of(X, nullptr, Hz, Pool);
                bool Got = false;
                for (const Hit &H : Hz)
                {
                    const json R2 = json::parse(H.Text.begin(), H.Text.end(), nullptr, false);
                    if (R2.is_object() && R2.contains("size") && R2["size"].is_number_unsigned()) { Size += R2["size"].get<uint64_t>(); Got = true; break; }
                }
                if (!Got) { Sized = false; break; }
            }
            if (!Sized) continue;
            return { json{ {"kind", "join"}, {"size", Size}, {"srcs", A} } };
        }
        return {};
    }
    for (const auto &P : I->Ps)
    {
        std::vector<Hit> Hs;
        P->Of(C, nullptr, Hs, Pool);
        for (const Hit &H : Hs)
        {
            if (H.State < 0) continue;                                    // (found not to make it: never chosen)
            json R = json::parse(H.Text.begin(), H.Text.end(), nullptr, false);
            if (!R.is_object()) continue;
            if (R.contains("anchor") && R["anchor"].is_string())
            {   // a zpatch over a node's anchor: its base is those CIDs joined, in order
                std::vector<std::string> A;
                std::string AErr;
                if (!P->Anchor(R["anchor"].get<std::string>(), A, Pool, AErr) || A.empty()) { LogWarn("CidCache", C + ": its anchor: " + AErr); continue; }
                R.erase("anchor");
                if (A.size() == 1) R["src"] = A[0]; else R["srcs"] = A;
            }
            const bool Flat = R.value("flat", false);
            const int Pref = Preference(R);
            Fs.push_back({ Absolute(std::move(R), P->Package), Pref, Flat });
        }
    }
    //(a flat line first, as a walk prefers it; then by kind; a walk falls back to the canonical lines when a flat line's
    //files are not here, and so does whoever tries these in order)
    std::stable_sort(Fs.begin(), Fs.end(), [](const Found &A, const Found &B) { return A.Flat != B.Flat ? A.Flat : A.Pref < B.Pref; });
    std::vector<json> Out;
    Out.reserve(Fs.size());
    for (Found &F : Fs) Out.push_back(std::move(F.R));
    return Out;
}

std::vector<std::string> RecipeInputs(const json &R) { return Deps(R); }

} // namespace CidCache
