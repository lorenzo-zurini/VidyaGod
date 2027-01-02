#include "plan.h"

#include "cid.h"
#include "delta3.h"
#include "resolve.h"
#include "store.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <set>
#include <cstring>
#include <filesystem>
#include <fstream>

#include <fcntl.h>
#include <linux/falloc.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

// A COMMIT (spec 29, section 4): one node and the delta that makes what it names, written so that a reader never sees
// one without the other. The steps are plan.h's, in order; this file runs them and writes what they made.

namespace Build
{

namespace fs = std::filesystem;

namespace {

bool SafeLabel(const std::string &L)
{
    if (L.empty() || L.size() > 120 || L.front() == '.' || L.find('/') != std::string::npos) return false;
    return std::none_of(L.begin(), L.end(), [](char C) { return static_cast<unsigned char>(C) < 0x20 || std::strchr("\\:*?\"<>|", C); });
}

bool WriteFileAtomic(const std::string &Path, const std::string &Bytes, std::string *Error)
{
    const std::string Tmp = Path + ".tmp";
    const int Fd = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool Ok = Fd >= 0;
    for (size_t At = 0; Ok && At < Bytes.size();)
    {
        const ssize_t W = ::write(Fd, Bytes.data() + At, Bytes.size() - At);
        if (W < 0 && errno == EINTR) continue;
        if (W <= 0) Ok = false; else At += static_cast<size_t>(W);
    }
    Ok = Ok && ::fsync(Fd) == 0;
    if (Fd >= 0) ::close(Fd);
    if (!Ok || ::rename(Tmp.c_str(), Path.c_str()) != 0) { ::unlink(Tmp.c_str()); if (Error) *Error = Path + ": cannot be written"; return false; }
    return true;
}

// The node's flat anchor kept for its children's matcher: its layout written (each laid entry's bytes where they are: in
// the files its parent's layout names, or in this version's arena), then the lanes of the arena that hold any of them
// kept as files of the flat cache. Not a byte is copied. "" or why it was not kept.
std::string KeepAnchor(const std::string &Cache, const std::string &NodeCid, const std::string &Id, const std::vector<LaidAt> &Laid, const BaseOf &Base, const Stream &S, Arena &Ar)
{
    // (a name no build used before: a layout left by an earlier build of a node of this CID, or of one built over it,
    // keeps naming the files it was written for)
    static std::atomic<uint64_t> Seq{ 0 };
    char Tag[40];
    std::snprintf(Tag, sizeof Tag, "%x%llx%llx", static_cast<unsigned>(::getpid()),
                  static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count() & 0xFFFFFFFFFFull), static_cast<unsigned long long>(Seq.fetch_add(1)));
    Layout L;
    L.Boot = BootId();
    if (L.Boot.empty()) return "this machine does not say which start it is in: a kept anchor could not be told from one cut short";
    L.At.reserve(Laid.size());
    std::vector<uint32_t> BaseFile(Base.Lay.Files.size(), NoPart), LaneFile(Arena::MaxLanes, NoPart);
    std::vector<std::vector<std::pair<uint64_t, uint64_t>>> Live(Arena::MaxLanes);
    for (const LaidAt &X : Laid)
    {
        if (!X.Own)
        {
            if (!Base.HasFlat || X.K >= Base.Lay.At.size()) return "its parent's flat anchor is not at hand";
            Layout::Place Pl = Base.Lay.At[X.K];
            for (uint32_t *F : { &Pl.File, &Pl.HashFile })
            {
                if (*F == Layout::None) continue;
                if (BaseFile[*F] == NoPart) { BaseFile[*F] = static_cast<uint32_t>(L.Files.size()); L.Files.push_back(Base.Lay.Files[*F]); }
                *F = BaseFile[*F];
            }
            L.At.push_back(Pl);
            continue;
        }
        unsigned Ln = 0; uint64_t Off = 0;
        if (X.K >= S.Bytes.size() || !Ar.Where(S.Bytes[X.K].p, &Ln, &Off)) return "a stored part is not in the version's arena";
        auto Lane = [&](unsigned N) { if (LaneFile[N] == NoPart) { LaneFile[N] = static_cast<uint32_t>(L.Files.size()); L.Files.push_back({ "bytes-" + NodeCid + "-" + Tag + "." + std::to_string(N), 0 }); } return LaneFile[N]; };
        Layout::Place Pl;
        Pl.File = Lane(Ln); Pl.At = Off;
        Live[Ln].push_back({ Off, S.Bytes[X.K].n });
        // (its windows' hashes, where the matcher left them in the arena: kept beside its bytes)
        unsigned Hl = 0; uint64_t Ho = 0;
        if (X.K < S.Hashes.size() && S.Hashes[X.K] && Ar.Where(reinterpret_cast<const unsigned char *>(S.Hashes[X.K]), &Hl, &Ho))
        {
            Pl.HashFile = Lane(Hl); Pl.HashAt = Ho;
            Live[Hl].push_back({ Ho, S.Bytes[X.K].n / vgdelta::kWindow * 8 });
        }
        L.At.push_back(Pl);
    }
    for (unsigned Ln = 0; Ln < Arena::MaxLanes; ++Ln)
        if (LaneFile[Ln] != NoPart) { L.Files[LaneFile[Ln]].second = Ar.Used(Ln); std::sort(Live[Ln].begin(), Live[Ln].end()); }
    // (the layout first, then the files it names: the cache never holds bytes no layout names, so another build's
    // tidying takes nothing of this one's)
    const std::string LayPath = Cache + "/anchor-" + Id + ".lay";
    std::string Err;
    if (!WriteLayout(LayPath, L, &Err)) return Err;
    for (unsigned Ln = 0; Ln < Arena::MaxLanes; ++Ln)
        if (LaneFile[Ln] != NoPart && !Ar.Keep(Ln, Cache + "/" + L.Files[LaneFile[Ln]].first, Live[Ln], &Err))
        {
            std::error_code Ec;
            fs::remove(LayPath, Ec);
            for (unsigned J = 0; J < Ln; ++J) if (LaneFile[J] != NoPart) fs::remove(Cache + "/" + L.Files[LaneFile[J]].first, Ec);
            return Err;
        }
    return std::string();
}

// The flat cache tidied: bytes no layout names go; then, while it is over its size, the anchor used longest ago (its
// index and its layout) and the bytes only it named. An anchor a node not built yet will need stays, whatever the size.
void TrimFlatCache(const CommitOptions &O, const std::string &NodeCid, int LockFd = -1)
{
    std::error_code Ec;
    struct Anc { fs::file_time_type T{}; uint64_t Bytes = 0; bool Young = false; std::vector<fs::path> Files; std::vector<std::string> Names; };
    std::map<std::string, Anc> Anchors;
    std::map<std::string, uint64_t> Held;                    // the kept lanes, by name
    // (what a file holds on the disk, not its length: a kept lane is mostly holes)
    auto OnDisk = [](const fs::path &P) -> uint64_t { struct stat St{}; return ::stat(P.c_str(), &St) == 0 ? static_cast<uint64_t>(St.st_blocks) * 512 : 0; };
    const auto Now = fs::file_time_type::clock::now();
    for (const auto &X : fs::directory_iterator(O.FlatCache, Ec))
    {
        if (!X.is_regular_file(Ec)) continue;
        const std::string Nm = X.path().filename().string();
        // (a file written in the last while may be another build's, under way: its layout may not be there yet)
        const bool Young = Now - X.last_write_time(Ec) < std::chrono::seconds(O.FlatCacheGrace);
        if (const size_t Tp = Nm.find(".tmp."); Tp != std::string::npos)
        {   // (scratch of a build: gone with it, unless the build was cut short. Then it goes here, once its process is gone)
            const std::string Pid = Nm.substr(Tp + 5);
            const bool Digits = !Pid.empty() && Pid.find_first_not_of("0123456789") == std::string::npos;
            if (Digits && !Young && !fs::exists("/proc/" + Pid, Ec)) fs::remove(X.path(), Ec);
            continue;
        }
        const bool Idx = Nm.size() > 4 && Nm.compare(Nm.size() - 4, 4, ".idx") == 0, Lay = Nm.size() > 4 && Nm.compare(Nm.size() - 4, 4, ".lay") == 0;
        if (Nm.rfind("anchor-", 0) == 0 && (Idx || Lay))
        {
            Anc &A = Anchors[Nm.substr(7, Nm.size() - 11)];          // (its id: the node's CID and its delta's mark)
            A.Files.push_back(X.path()); A.Bytes += OnDisk(X.path()); A.T = std::max(A.T, X.last_write_time(Ec));
            A.Young = A.Young || Young;
            if (Lay) { Layout L; if (ReadLayout(X.path().string(), &L, true)) for (const auto &F : L.Files) A.Names.push_back(F.first); }
        }
        else if (Nm.rfind("bytes-", 0) == 0) { if (!Young) Held[Nm] = OnDisk(X.path()); }
        else if (Nm.rfind("anchor-", 0) == 0 && Nm.find('.') == std::string::npos && !Young) fs::remove(X.path(), Ec);   // (a flat anchor of the kind that was one file: nothing reads it)
    }
    auto CidOfId = [](const std::string &Id) { return Id.substr(0, Id.find('-')); };
    for (;;)
    {
        std::set<std::string> Named;
        for (const auto &[C, A] : Anchors) Named.insert(A.Names.begin(), A.Names.end());
        uint64_t Total = 0;
        for (auto It = Held.begin(); It != Held.end();)
        {
            if (Named.count(It->first)) { Total += It->second; ++It; continue; }
            fs::remove(fs::path(O.FlatCache) / It->first, Ec);
            It = Held.erase(It);
        }
        for (const auto &[C, A] : Anchors) Total += A.Bytes;
        if (Total <= O.FlatCacheBytes) break;
        auto Old = Anchors.end();
        for (auto It = Anchors.begin(); It != Anchors.end(); ++It)
            if (!It->second.Young && !O.KeepAnchors.count(CidOfId(It->first)) && CidOfId(It->first) != NodeCid && (Old == Anchors.end() || It->second.T < Old->second.T)) Old = It;   // (and this node's own: its CID is new to a repack)
        if (Old == Anchors.end()) break;
        for (const fs::path &F : Old->second.Files) fs::remove(F, Ec);
        Anchors.erase(Old);
    }
    // ---- THE STRETCHES NOTHING NAMES (27 December). A kept file stays while any kept layout names a byte of it, and
    // a version's kept bytes are named by its children for what they did not change: every version of a long chain
    // left its whole self in the cache, the parts later versions replaced with it (Frostpunk's 35 versions: 67 GB,
    // for two anchors still wanted). What no kept layout names of a kept file goes back to the disk, whole pages of
    // it. Only when no other build is using this cache (LockFd: this commit's hold on the cache's lock, made the
    // only one here, or nothing is given back): a build under way may be matching over an anchor that has just left
    // the cache, whose files it has mapped; taking a file's name away leaves it those bytes, a hole does not.
    if (LockFd < 0 || ::flock(LockFd, LOCK_EX | LOCK_NB) != 0) return;
    std::map<std::string, std::vector<std::pair<uint64_t, uint64_t>>> Live;   // a kept file -> the stretches named (start, end)
    for (const auto &[Id, A] : Anchors)
    {
        std::string Idx, Lay;
        for (const fs::path &F : A.Files) (F.extension() == ".idx" ? Idx : Lay) = F.string();
        Layout L;
        if (Lay.empty() || !ReadLayout(Lay, &L)) continue;                  // (no layout: it names nothing)
        std::string IErr;
        const auto Ix = Idx.empty() ? nullptr : Anchor::Open(Idx, &IErr);
        if (!Ix || Ix->LaidCount() != L.At.size())
        {   // (a layout that cannot be read against its index: every file it names is kept whole)
            for (const auto &[Name, Len] : L.Files) Live[Name].push_back({ 0, UINT64_MAX });
            continue;
        }
        for (size_t K = 0; K < L.At.size(); ++K)
        {
            const uint64_t Size = Ix->At(Ix->Laid(K)).Size;
            const Layout::Place &X = L.At[K];
            if (!Size || X.File >= L.Files.size()) continue;
            Live[L.Files[X.File].first].push_back({ X.At, X.At + Size });
            if (X.HashFile != Layout::None && X.HashFile < L.Files.size())
                Live[L.Files[X.HashFile].first].push_back({ X.HashAt, X.HashAt + Size / vgdelta::kWindow * 8 });
        }
    }
    for (const auto &[Name, OnDiskBytes] : Held)
    {
        (void)OnDiskBytes;
        const auto It = Live.find(Name);
        if (It == Live.end()) continue;                                     // (named by a layout that does not read: left)
        std::vector<std::pair<uint64_t, uint64_t>> &V = It->second;
        std::sort(V.begin(), V.end());
        const std::string Path = (fs::path(O.FlatCache) / Name).string();
        const int Fd = ::open(Path.c_str(), O_RDWR | O_CLOEXEC);
        if (Fd < 0) continue;
        struct stat St{};
        if (::fstat(Fd, &St) == 0)
        {
            const uint64_t End = static_cast<uint64_t>(St.st_size), Page = 4096;
            uint64_t At = 0;
            auto Free = [&](uint64_t A0, uint64_t Z0) {
                A0 = (A0 + Page - 1) & ~(Page - 1); Z0 &= ~(Page - 1);
                if (Z0 > A0) ::fallocate(Fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(A0), static_cast<off_t>(Z0 - A0));
            };
            for (const auto &[A0, Z0] : V) { if (A0 > At) Free(At, std::min(A0, End)); At = std::max(At, Z0); if (At >= End) break; }
            if (End > At) Free(At, End);
        }
        ::close(Fd);
    }
}

} // namespace

// A file put at Path whole or not at all, from a file of the builder's own (a node written with its members).
bool CopyFileAtomic(const std::string &From, const std::string &Path, std::string *Error)
{
    const std::string Tmp = Path + ".tmp";
    std::error_code Ec;
    std::filesystem::copy_file(From, Tmp, std::filesystem::copy_options::overwrite_existing, Ec);
    bool Ok = !Ec;
    if (Ok)
    {
        const int Fd = ::open(Tmp.c_str(), O_WRONLY | O_CLOEXEC);
        Ok = Fd >= 0 && ::fsync(Fd) == 0;
        if (Fd >= 0) ::close(Fd);
    }
    if (Ok) { std::filesystem::rename(Tmp, Path, Ec); Ok = !Ec; }
    if (!Ok) { std::filesystem::remove(Tmp, Ec); if (Error) *Error = Path + ": could not be written"; }
    return Ok;
}


namespace {
std::atomic<const char *> PhaseWord{ nullptr };
std::atomic<int64_t> PhaseSince{ 0 };
thread_local bool PhaseMine = false;
int64_t PhaseClock() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}
void SetPhase(const char *What) { if (!PhaseMine) return; PhaseSince.store(PhaseClock()); PhaseWord.store(What); }
const char *PhaseNow(double *Seconds)
{
    const char *W = PhaseWord.load();
    if (Seconds) *Seconds = W ? (PhaseClock() - PhaseSince.load()) / 1000.0 : 0;
    return W;
}
PhaseOwner::PhaseOwner() : Mine(!PhaseMine) { if (Mine) PhaseMine = true; }
PhaseOwner::~PhaseOwner() { if (Mine) { SetPhase(nullptr); PhaseMine = false; } }

bool CommitFolder(const std::string &Folder, const std::string &Package, const std::string &Label, Table *Store,
                  CommitResult *Out, std::string *Error, const CommitOptions &O)
{
    std::error_code Ec;
    if (!fs::is_directory(Folder, Ec)) { if (Error) *Error = Folder + ": not a folder"; return false; }
    FolderSource Src(Folder);
    return Commit(Src, Package, Label, Store, Out, Error, O);
}

bool Commit(Source &Src, const std::string &Package, const std::string &Label, Table *Store,
            CommitResult *Out, std::string *Error, const CommitOptions &O)
{
    auto Fail = [&](const std::string &Why) { if (Error && !Why.empty()) *Error = Why; return false; };
    if (!O.Parent.empty() && !Store) return Fail("a commit over a parent needs the content store");
    CommitResult R;
    // (a node given whole keeps the file name it has, a leading dot included: ".NET Runtime 10.0.14 (Linux x64)")
    if (!SafeLabel(Label) && !(!O.NodeBytes.empty() && Label.size() > 1 && Label.front() == '.' && SafeLabel(Label.substr(1))))
        return Fail("a label that cannot name a file: " + Label);
    std::error_code Ec;
    R.Node = Package + "/" + Label + ".json";
    // (the delta is joined to the node by CIDs, never by name: a label with a leading dot names a delta without it,
    // since the engine's cache, like every listing of a folder, leaves hidden files out)
    std::string UnitName = Label;
    while (!UnitName.empty() && UnitName.front() == '.') UnitName.erase(0, 1);
    const std::string UnitPath = Package + "/" + (UnitName.empty() ? std::string("unit") : UnitName) + ".vgtz";
    if (fs::exists(R.Node, Ec)) return Fail(Label + ": the package has a node or unit of that name");
    if (fs::exists(UnitPath, Ec))
    {   // a delta with no node: what a commit cut short between the two left (the delta is written first). It is that
        // only when no node of the package is the one it was written for; then it goes, and the commit is made again.
        delta3::Reader Rd;
        std::string HNode, HBase, HErr;
        if (!Rd.headOf(UnitPath, HNode, HBase, HErr)) return Fail(Label + ": the package has a unit of that name, which does not read (" + HErr + ")");
        for (const auto &X : fs::directory_iterator(Package, Ec))
        {
            if (!X.is_regular_file(Ec) || X.path().extension() != ".json") continue;
            std::ifstream In(X.path(), std::ios::binary);
            const std::string B((std::istreambuf_iterator<char>(In)), {});
            size_t At = 0;
            if (Cid::OfContent([&](char *O2, size_t N) { const size_t K = std::min(N, B.size() - At); std::memcpy(O2, B.data() + At, K); At += K; return K; }) == HNode)
                return Fail(Label + ": the package has a unit of that name, written for its node " + X.path().filename().string());
        }
        fs::remove(UnitPath, Ec);
    }

    auto Clock = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    double Tp = Clock();
    auto Lap = [&](double &Into) { const double N = Clock(); Into += N - Tp; Tp = N; };
    PhaseOwner Watch;
    SetPhase("listing and hashing its files");

    // ---- the source listed, each file hashed once: here, or ahead of time by Prepare (O.Ready)
    std::shared_ptr<Prepared> Prep = O.Ready;
    if (!Prep) { Prep = Prepare(Src, Store, Error, O, Package); if (!Prep) return false; }
    fs::create_directories(Package, Ec);
    std::vector<Entry> &E = Prep->E;
    R.ListS = Prep->ListS; R.HashS = Prep->HashS; R.KnownByRecipe = Prep->Known;
    Tp = Clock();
    if (O.Ready && Store)
    {   // prepared ahead: a file it hashed may be one a version committed since has taught the store. Then this commit
        // is what it would have been in its turn: the file known by its recipe, not read (so a chain built with versions
        // prepared ahead is, byte for byte, the chain built one version at a time)
        for (Entry &X : E)
        {
            if (!X.Maybe) continue;
            Hashed H;
            if (!KnownByRecipe(*Store, X.Recipe, X.S.Size, &H)) continue;
            X.H = std::move(H); X.Recipe.clear(); X.Maybe = false;
            ++R.KnownByRecipe;
        }
    }
    struct Forget_ { HashMemo *M; std::vector<Entry> &E; ~Forget_() { if (M) Forget(*M, E); } } Forget__{ O.Memo, E };
    uint64_t Most = 0;                                       // the most this commit can write: every file's bytes once
    for (const Entry &X : E) Most += X.H.Size;
    if (O.MinFree)
    {
        const auto Sp = fs::space(fs::absolute(Package, Ec), Ec);
        if (!Ec && Sp.available < Most + O.MinFree)
            return Fail("not enough room: " + std::to_string(Sp.available >> 30) + " GB free, this commit may write up to " + std::to_string(Most >> 30) + " GB and " + std::to_string(O.MinFree >> 30) + " GB must stay free");
    }

    // ---- everything from here works in a scratch folder of the package's disk, gone when the commit ends
    const std::string Work = Package + "/.vgbuild-" + std::to_string(::getpid());
    struct Scratch_ { const std::string &W; ~Scratch_() { std::error_code E2; fs::remove_all(W, E2); } } Scratch__{ Work };
    fs::create_directories(Work, Ec);
    // (this commit's hold on its flat cache, shared with any other build's: TrimFlatCache gives back stretches of kept
    // files only when it can make it the only hold)
    struct CacheLock_ { int Fd = -1; ~CacheLock_() { if (Fd >= 0) ::close(Fd); } } CacheLock;
    if (!O.FlatCache.empty())
    {
        fs::create_directories(O.FlatCache, Ec);
        CacheLock.Fd = ::open((O.FlatCache + "/.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (CacheLock.Fd >= 0) ::flock(CacheLock.Fd, LOCK_SH);
    }
    BaseOf Base;
    // (a base this commit made again in the flat cache goes if the commit fails: left there, it is what took the room)
    struct Unmade_ { BaseOf &B; bool Kept = false; ~Unmade_() { if (!Kept) for (const std::string &F : B.MadeHere) ::unlink(F.c_str()); } } Unmade__{ Base };
    {
        Arena &Scratch = *Prep->Scratch;
        Stream Strm;
        Plan P;
        SetPhase("opening its base");
        if (!OpenBase(O.Parent, Package, Work, Store, O, &Base, R, Error)) return false;
        Lap(R.BasesS);

        // ---- the plan: the source's files, then what is inside the containers among them
        for (Entry &X : E)
            if (X.S.K == StateEntry::File)
            {
                ++R.Files; R.Bytes += X.H.Size;
                Part I;
                I.Addr = X.S.Path; I.Cid = X.H.Cid; I.Size = X.H.Size; I.Bytes = X.Bytes; I.S = &X.S; I.TopLen = static_cast<uint32_t>(I.Addr.size());
                P.Add(std::move(I), NoPart);
            }
        SetPhase("decoding containers");
        if (!DecodeContainers(P, Src, Base, O, Scratch, R, Error)) return false;
        if (!Resolve(P, Base, !O.NodeBytes.empty(), R, Error)) return false;
        SetPhase("giving back what is not stored");
        // (from here on only what is stored is read. Every other byte of the arena goes back to the disk now, not when
        // the commit ends: a file the base holds already, a container that was decoded, a second copy)
        {
            R.ScratchPeak = std::max(R.ScratchPeak, Scratch.OnDisk());
            std::vector<std::pair<const unsigned char *, uint64_t>> Live;
            for (Part &X : P.Parts)
            {
                if (X.How != Part::Stored || !X.Size) X.Bytes.reset();
                else if (X.Bytes) Live.emplace_back(X.Bytes->P, X.Bytes->N);
            }
            Scratch.KeepOnly(Live);
            R.ScratchHeld = Scratch.OnDisk();
        }
        Lap(R.DecodeS);

        // ---- the base's flat anchor, now that what this commit stores is known: its bytes, their hashes (a
        // thirty-second), and a delta no larger than them
        {
            SetPhase("opening its base's bytes");
            uint64_t Stored = 0;
            for (const Part &X : P.Parts) if (X.How == Part::Stored) Stored += X.Size;
            if (!OpenFlat(Package, Work, O, 2 * Stored + Stored / 32, &Base, R, Error)) return false;
        }
        Lap(R.BasesS);

        // ---- the bytes to store, matched over the base; the node; the record and the node's index
        if (!StoreNew(P, Src, Base, O, Scratch, &Strm, R, Error)) return false;
        Lap(R.StoreS);
        NodeOf Node;
        SetPhase("making the node");
        if (!MakeNode(P, *Prep, Src, Base, Package, Label, Store, O, &Node, R, Error)) return false;
        Lap(R.NodeS);
        const bool KeepFlat = !O.FlatCache.empty() && O.WriteAnchor;
        if (KeepFlat) fs::create_directories(O.FlatCache, Ec);
        std::string IndexPath = Work + "/mine.idx";
        std::map<std::string, std::pair<uint8_t, std::string>> Kinds;
        std::vector<LaidAt> Laid;
        std::string RecordText;
        {
            SetPhase("writing the record");
            AnchorWriter Index(IndexPath, Node.Cid, (Base.Ix ? Base.Ix->Count() : 0) + P.Order.size());
            std::string TErr;
            if (!WriteRecord(P, Base, Node, Strm, Work, &RecordText, Index, &Kinds, &Laid, R, &TErr)) return Fail(Label + ": " + TErr);
        }
        // (the node's CID is known from here: the record's walk found its members, and the node was written with them)
        // (what an earlier build of this very node left in the flat cache is not this build's: a repack gives a node
        // whole, so it keeps its CID while a plugin's change gives it another anchor. Gone before anything is written;
        // what this build keeps is written anew. The bytes that build kept go when no layout names them any more.)
        if (!O.FlatCache.empty())
            for (const auto &X : fs::directory_iterator(O.FlatCache, Ec))
            {
                const std::string Nm = X.path().filename().string();
                if (Nm.rfind("anchor-" + Node.Cid + "-", 0) == 0 || Nm == "anchor-" + Node.Cid + ".idx" || Nm == "anchor-" + Node.Cid + ".lay") fs::remove(X.path(), Ec);
            }
        Lap(R.TranslateS);

        // ---- written: the delta, then the store, then the node (a node never names a CID nothing makes; and the node
        // is what a repack resumes by, so the records a later build needs are in the store before it)
        std::string UErr;
        SetPhase("compressing the delta");
        if (!WriteDelta(UnitPath, RecordText, Strm.New, Strm.NewN, O.Level, O.Threads, &UErr)) return Fail(UErr.empty() ? UnitPath + ": could not be written" : UErr);
        R.Unit = UnitPath; R.UnitBytes = fs::file_size(UnitPath, Ec);
        R.NodeCid = Node.Cid;
        R.ScratchBytes = Scratch.Used();
        R.Vain = Scratch.Vain();
        R.IndexBytes = fs::file_size(IndexPath, Ec);
        if (Ec) { R.IndexBytes = 0; Ec.clear(); }
        R.ScratchPeak = std::max(R.ScratchPeak, Scratch.OnDisk());
        // (what its anchor is kept under: its CID and the mark of the delta just written. Its index goes to the flat
        // cache under that name only now)
        SetPhase("the anchor, the store and the node");
        const std::string Id = AnchorId(Node.Cid, R.Node);
        if (Id.empty()) { fs::remove(UnitPath, Ec); return Fail(UnitPath + ": written, and does not read back"); }
        if (KeepFlat)
        {
            const std::string To = O.FlatCache + "/anchor-" + Id + ".idx";
            fs::rename(IndexPath, To, Ec);
            if (Ec) { Ec.clear(); fs::copy_file(IndexPath, To, fs::copy_options::overwrite_existing, Ec); }
            if (Ec) { fs::remove(UnitPath, Ec); return Fail(To + ": the anchor index could not be kept"); }
            IndexPath = To;
        }
        auto Undo = [&] { fs::remove(UnitPath, Ec); if (KeepFlat) { fs::remove(IndexPath, Ec); fs::remove(O.FlatCache + "/anchor-" + Id + ".lay", Ec); } };
        if (Store)
        {
            for (const Entry &X : E)
            {   // a file's piece digests, by its CID
                if (X.S.K != StateEntry::File) continue;
                std::string Pc;
                Pc.reserve(X.H.Pieces.size() * 32);
                for (const Digest &D : X.H.Pieces) Pc.append(reinterpret_cast<const char *>(D.data()), 32);
                Key K;
                if (KeyOfCid(X.H.Cid, &K)) Store->Put(K, Pc);
            }
            // this node's anchor index and its folders and links, for its children's builds (the builder's own: both
            // could be made again from the package's deltas)
            std::string SErr;
            if (!StoreAnchor(*Store, Id, IndexPath, &SErr)) { Undo(); return Fail(SErr); }
            std::string Lt;
            for (const auto &[Pk, Kv] : Kinds) Lt += std::string(Kv.first == 2 ? "L" : "F") + "\t" + Pk + (Kv.first == 2 ? "\t" + Kv.second : std::string()) + "\n";
            Store->Put(KeyOf(KindNode, PackageKey(Package, "kinds3", Node.Cid)), Lt);
            Store->Put(KeyOf(KindNode, PackageKey(Package, "plain3", Node.Cid)), Node.Plain ? "1" : "0");   // (said either way: a missing answer is asked of the delta)
            // its flat anchor, for its children's matcher: its layout, and the lanes of its arena kept as they are
            if (KeepFlat)
            {
                std::string IErr;
                const auto Mine = Anchor::Open(IndexPath, &IErr);
                if (!Mine || Mine->LaidCount() != Laid.size()) R.AnchorNotWritten = "its index does not lay out what its record laid";
                else R.AnchorNotWritten = KeepAnchor(O.FlatCache, Node.Cid, Id, Laid, Base, Strm, Scratch);
            }
            const std::string Made = (fs::absolute(Package).lexically_normal() / fs::path(UnitPath).filename()).string();
            // made: which delta makes it, for the files the version holds (what `build10 store` answers). Not for what is
            // inside them: a version of a million members was a million entries of the store, written for nobody, and
            // merged again with every run of it (Deus Ex: two minutes a merge, 26 December)
            for (uint32_t I : P.Order)
                if (P.Parts[I].What == Part::File && P.Parts[I].How != Part::Stays && P.Parts[I].How != Part::FromBase) Store->Put(KeyOf(KindNode, "made:" + P.Parts[I].Cid), Made);
            for (const Entry &X : E)                                               // recipe: its CID, for the next view
                if (!X.Recipe.empty()) Store->Put(KeyOf(KindAnswer, "recipe:" + X.Recipe), X.H.Cid);
            Store->Put(KeyOf(KindNode, "node:" + R.NodeCid), fs::absolute(R.Node).string());
            if (!R.State.empty()) Store->Put(NodeStateKey(R.NodeCid), R.State);
            if (!Store->Flush(Error)) { Undo(); return false; }
        }
        if (!(Node.File.empty() ? WriteFileAtomic(R.Node, Node.Bytes, Error) : CopyFileAtomic(Node.File, R.Node, Error))) { Undo(); return false; }
    }
    {
        const int D = ::open(Package.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (D >= 0) { ::fsync(D); ::close(D); }
    }
    Unmade__.Kept = true;
    if (!O.FlatCache.empty()) TrimFlatCache(O, R.NodeCid, CacheLock.Fd);
    Lap(R.WriteS);
    if (Out) *Out = std::move(R);
    return true;
}

} // namespace Build
