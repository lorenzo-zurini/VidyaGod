#include "plan.h"

#include "cid.h"
#include "delta3.h"
#include "store.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

#include <fcntl.h>
#include <sys/statvfs.h>
#include <unistd.h>

// THE BASE (SPEC_DELTA3): the parent's anchor index says what the parent's anchor holds, entry by entry. A CID it holds
// needs no storage in the child (it becomes a copy by path); everything else the child has is the child's delta's to
// store, whatever another branch of the package happens to hold (a delta is closed over its base: enter-anywhere).

namespace Build
{

namespace fs = std::filesystem;

std::string PackageKey(const std::string &Package, const char *Kind, const std::string &Id)
{
    std::error_code Ec;
    // (a node's records are its package's: a tree is named by its file in this folder, never another package's)
    return std::string(Kind) + ":" + fs::absolute(Package, Ec).lexically_normal().string() + "\x1f" + Id;
}

std::string BootId()
{
    static const std::string Id = [] {
        std::ifstream In("/proc/sys/kernel/random/boot_id");
        std::string S;
        std::getline(In, S);
        return S;
    }();
    return Id;
}

std::string AnchorId(const std::string &NodeCid, const std::string &NodeFile)
{
    // (the delta beside the node, named as a commit names it: the node's label without its leading dots)
    const fs::path NP(NodeFile);
    std::string Stem = NP.stem().string();
    while (!Stem.empty() && Stem.front() == '.') Stem.erase(0, 1);
    const fs::path Delta = NP.parent_path() / ((Stem.empty() ? std::string("unit") : Stem) + ".vgtz");
    std::error_code Ec;
    const uint64_t Len = fs::file_size(Delta, Ec);
    if (Ec) return std::string();
    // its first member is its record: the checksum and length its zip header says of it
    unsigned char H[30] = {};
    std::ifstream In(Delta, std::ios::binary);
    if (!In.read(reinterpret_cast<char *>(H), sizeof H) || H[0] != 'P' || H[1] != 'K' || H[2] != 3 || H[3] != 4) return std::string();
    auto Le4 = [&](size_t At) { return static_cast<uint32_t>(H[At]) | static_cast<uint32_t>(H[At + 1]) << 8 | static_cast<uint32_t>(H[At + 2]) << 16 | static_cast<uint32_t>(H[At + 3]) << 24; };
    char Tag[64];
    std::snprintf(Tag, sizeof Tag, "%08x%x.%llx", Le4(14), Le4(18), static_cast<unsigned long long>(Len));
    return NodeCid + "-" + Tag;
}

bool OpenBase(const std::string &Parent, const std::string &Package, const std::string &Work, Table *Store, const CommitOptions &O,
              BaseOf *Out, CommitResult &R, std::string *Error)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    if (Parent.empty()) return true;
    if (!Store) return Fail("a commit over a parent needs the content store");
    std::error_code Ec;
    std::ifstream Pi(Parent, std::ios::binary);
    const std::string PBytes((std::istreambuf_iterator<char>(Pi)), {});
    size_t Pa = 0;
    const std::string PC = PBytes.empty() ? std::string() : Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, PBytes.size() - Pa); std::memcpy(B, PBytes.data() + Pa, K); Pa += K; return K; });
    if (PC.empty()) return Fail(Parent + ": the parent's node does not read");

    // ---- its index: the copy its build left in the flat cache, else the store's, written out. Both by the parent's
    // CID and its delta's own mark: the anchor of this delta, not of another build of the node.
    std::string IErr;
    const std::string Id = AnchorId(PC, Parent);
    if (Id.empty()) return Fail(Parent + ": its delta is not beside it");
    const std::string Cached = O.FlatCache.empty() ? std::string() : O.FlatCache + "/anchor-" + Id + ".idx";
    // (the cached copy only with a layout of this start of the machine beside it: neither was forced to the disk. Else
    // the store's, which was.)
    {
        Layout Seen;
        const bool Trusted = !Cached.empty() && ReadLayout(O.FlatCache + "/anchor-" + Id + ".lay", &Seen, true) && !Seen.Boot.empty() && Seen.Boot == BootId();
        if (!Cached.empty() && !Trusted) fs::remove(Cached, Ec);
    }
    if (!Cached.empty() && fs::exists(Cached, Ec)) Out->Ix = Anchor::Open(Cached, &IErr);
    if (Out->Ix && Out->Ix->Node() != PC) Out->Ix.reset();
    if (!Out->Ix)
    {
        const std::string To = Cached.empty() ? Work + "/base.idx" : Cached;
        fs::create_directories(fs::path(To).parent_path(), Ec);
        if (FetchAnchor(*Store, Id, To, &IErr)) Out->Ix = Anchor::Open(To, &IErr);
        if (Out->Ix && Out->Ix->Node() != PC) { Out->Ix.reset(); IErr = "it is another node's"; }
    }
    if (!Out->Ix)
        return Fail("the parent's anchor index is not in the content store (" + Parent + "): the parent is built first, by this same builder (an older one's index is not read: build the package again)" + (IErr.empty() ? std::string() : " (" + IErr + ")"));

    // ---- its folders and links, as its commit kept them
    std::string Kt;
    if (Store->Get(KeyOf(KindNode, PackageKey(Package, "kinds3", PC)), &Kt))
        for (size_t P0 = 0; P0 < Kt.size();)
        {   // "F <path>" or "L <path> <target>", tabs between
            const size_t P1 = Kt.find('\n', P0);
            if (P1 == std::string::npos) break;
            const std::string Ln = Kt.substr(P0, P1 - P0);
            P0 = P1 + 1;
            const size_t T1 = Ln.find('\t');
            if (T1 == std::string::npos || T1 < 1) continue;
            const size_t T2 = Ln.find('\t', T1 + 1);
            Out->Kinds[Ln.substr(T1 + 1, T2 == std::string::npos ? std::string::npos : T2 - T1 - 1)] =
                { static_cast<uint8_t>(Ln[0] == 'L' ? 2 : 1), T2 == std::string::npos ? std::string() : Ln.substr(T2 + 1) };
        }

    Out->Id = Id; Out->Pc = PC;
    return true;
}

// The base's FLAT ANCHOR, opened when the commit comes to match over it (after its containers are decoded and its plan
// is resolved): where the parent's build (and the builds before it) left its laid entries' bytes, by its layout in the
// flat cache; else made again here from the package through the reader, into one file (the cache is only a saving:
// everything it holds can be made from the deltas). Need: what the commit will still write to the same disk, known
// by then (what it stores, the hashes of that, its delta): a base is made again only beside it. Made again before
// the commit had decoded anything, on a guess of what it would need, it could take the room the commit then lacked.
bool OpenFlat(const std::string &Package, const std::string &Work, const CommitOptions &O, uint64_t Need, BaseOf *Out,
              CommitResult &R, std::string *Error)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    if (!Out->Ix) return true;                              // (a root)
    std::error_code Ec;
    const std::string &Id = Out->Id, &PC = Out->Pc;
    // ---- its flat anchor: where its build (and the builds before it) left its laid entries' bytes, by its layout in
    // the flat cache; else made again here from the package through the reader, into one file (the cache is only a
    // saving: everything it holds can be made from the deltas)
    const uint64_t Total = Out->Ix->FlatSize();
    const std::string LayPath = O.FlatCache.empty() ? std::string() : O.FlatCache + "/anchor-" + Id + ".lay";
    // (Fresh: made by this very call, so read as it is whatever start of the machine this is)
    auto Open = [&](const std::string &Dir, bool Fresh) -> bool {
        // (taken only when it lays out what the index lays out, in files of the lengths it names: one left by another
        // build, or cut short, would turn every copy into bytes of the wrong file)
        if (Out->Lay.At.size() != Out->Ix->LaidCount()) return false;
        // (and only one written since the machine last started: see Layout::Boot)
        if (!Fresh && (Out->Lay.Boot.empty() || Out->Lay.Boot != BootId())) return false;
        Out->Maps.clear();
        for (const auto &[Name, Len] : Out->Lay.Files)
        {
            std::string FE;
            // (read where the child's bytes match, and again by the next child: not read through and dropped)
            std::shared_ptr<Flat> M = MapFile(Dir + "/" + Name, &FE, false);
            if (!M || M->N != Len) return false;
            Out->Maps.push_back(std::move(M));
        }
        for (size_t K = 0; K < Out->Lay.At.size(); ++K)
        {
            const Layout::Place &X = Out->Lay.At[K];
            const uint64_t Size = Out->Ix->At(Out->Ix->Laid(K)).Size;
            if (X.File >= Out->Maps.size() || X.At > Out->Maps[X.File]->N || Size > Out->Maps[X.File]->N - X.At) return false;
            if (X.HashFile == Layout::None) continue;
            const uint64_t Hn = Size / vgdelta::kWindow * 8;
            if (X.HashFile >= Out->Maps.size() || X.HashAt % 8 || X.HashAt > Out->Maps[X.HashFile]->N || Hn > Out->Maps[X.HashFile]->N - X.HashAt) return false;
        }
        return true;
    };
    if (!Total) { Out->HasFlat = true; Out->Lay = Layout{}; return true; }      // (nothing laid: an anchor of no bytes)
    if (!LayPath.empty() && ReadLayout(LayPath, &Out->Lay) && Open(O.FlatCache, false)) { Out->HasFlat = true; return true; }
    Out->Lay = Layout{}; Out->Maps.clear();
    {   // (made again from the package only where the builder's disk has room for it beside what it must keep free:
        // else this version's new parts are stored unmatched, and the build says so. No bound on its size otherwise)
        struct statvfs Sv{};
        const std::string Dir0 = O.FlatCache.empty() ? Work : O.FlatCache;
        fs::create_directories(Dir0, Ec);
        // (... and beside what this commit will still write there: Need)
        if (::statvfs(Dir0.c_str(), &Sv) == 0 && static_cast<uint64_t>(Sv.f_bavail) * Sv.f_frsize < Total + Need + std::max<uint64_t>(O.MinFree, 1ull << 30)) { R.AnchorMissing = PC; return true; }
    }
    {
        // (kept in the flat cache when there is one: a sibling built next reads it there, and this version's own
        // layout names it)
        const std::string Dir = O.FlatCache.empty() ? Work : O.FlatCache;
        const std::string Name = "bytes-" + PC + "-" + std::to_string(::getpid()) + "x" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() & 0xFFFFFFFFFFll) + ".made";
        fs::create_directories(Dir, Ec);
        const std::string Tmp = Dir + "/" + Name + ".tmp." + std::to_string(::getpid());
        const int W = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        std::string AErr = W < 0 ? Tmp + ": cannot be written" : std::string();
        if (W >= 0) PlainScratch(W);
        // (through the map a launch makes: the parent's records flattened once, every laid entry by its address)
        delta3::Reader Rd;
        std::shared_ptr<delta3::Reader::Flat> Pm;
        if (AErr.empty())
        {
            const std::string Pd = Rd.storageOf(Package, PC, AErr);
            if (!Pd.empty()) Pm = Rd.flatten(Pd, AErr, PC);
        }
        std::string Buf;
        Layout L;
        L.Boot = BootId();
        L.At.reserve(Out->Ix->LaidCount());
        for (size_t K = 0; K < Out->Ix->LaidCount() && AErr.empty() && Pm; ++K)
        {
            const Anchor::Entry En = Out->Ix->At(Out->Ix->Laid(K));
            { Layout::Place Pl; Pl.At = En.FlatAt; L.At.push_back(Pl); }
            if (!En.Size) continue;
            const std::string Addr(En.Addr);
            std::string OErr;
            const auto S = Rd.openFlat(Pm, Addr, OErr);
            if (!S || S->size() != En.Size) { AErr = Addr + ": " + (OErr.empty() ? std::string("not the size its index says") : OErr); break; }
            Buf.resize(static_cast<size_t>(std::min<uint64_t>(En.Size, 8u << 20)));
            for (uint64_t At = 0; At < En.Size;)
            {
                const size_t N = static_cast<size_t>(std::min<uint64_t>(Buf.size(), En.Size - At));
                if (!S->preadAll(Buf.data(), N, At) || ::write(W, Buf.data(), N) != static_cast<ssize_t>(N)) { AErr = Addr + ": does not read back"; break; }
                At += N;
            }
        }
        if (W >= 0) ::close(W);
        if (AErr.empty() && !Pm) AErr = "its delta does not open";
        L.Files.push_back({ Name, Total });
        std::string LErr;
        // (the layout first, then the file it names: a cache never holds bytes no layout names)
        if (AErr.empty() && !LayPath.empty() && !WriteLayout(LayPath, L, &LErr)) AErr = LErr;
        if (AErr.empty() && ::rename(Tmp.c_str(), (Dir + "/" + Name).c_str()) != 0) AErr = Dir + "/" + Name + ": cannot be written";
        if (!AErr.empty()) { ::unlink(Tmp.c_str()); if (!LayPath.empty()) ::unlink(LayPath.c_str()); return Fail("the parent's anchor cannot be made from the package: " + AErr); }
        R.BaseMade += Total;
        Out->MadeHere.push_back(Dir + "/" + Name);
        if (!LayPath.empty()) Out->MadeHere.push_back(LayPath);
        Out->Lay = std::move(L);
        if (!Open(Dir, true)) return Fail("the parent's anchor, made from the package, is not the size its index lays out");
        Out->HasFlat = true;
    }
    return true;
}

// ---- a layout's file: "VGLAY 3\n", the boot it was written in, then counts, the files' names and lengths, and a
// place for each laid entry (its file and where; its hashes' file, or all ones, and where)

namespace {
void Put64(std::string &O, uint64_t V) { for (int I = 0; I < 8; ++I) O += static_cast<char>(V >> (8 * I)); }
bool Get64(const unsigned char *&P, const unsigned char *End, uint64_t *V) { if (End - P < 8) return false; uint64_t X = 0; for (int I = 0; I < 8; ++I) X |= static_cast<uint64_t>(P[I]) << (8 * I); *V = X; P += 8; return true; }
const char kLayMagic[] = "VGLAY 3\n";
}

bool WriteLayout(const std::string &Path, const Layout &L, std::string *Error)
{
    const std::string Tmp = Path + ".tmp." + std::to_string(::getpid());
    std::FILE *F = std::fopen(Tmp.c_str(), "wb");
    if (!F) { if (Error) *Error = Tmp + ": cannot be written"; return false; }
    std::string B(kLayMagic, 8);
    Put64(B, L.Boot.size()); B += L.Boot;
    Put64(B, L.Files.size()); Put64(B, L.At.size());
    for (const auto &[Name, Len] : L.Files) { Put64(B, Name.size()); B += Name; Put64(B, Len); }
    bool Ok = std::fwrite(B.data(), 1, B.size(), F) == B.size();
    B.clear();
    for (size_t K = 0; K < L.At.size() && Ok; ++K)
    {
        Put64(B, L.At[K].File); Put64(B, L.At[K].At); Put64(B, L.At[K].HashFile == Layout::None ? ~0ull : L.At[K].HashFile); Put64(B, L.At[K].HashAt);
        if (B.size() >= (1u << 20) || K + 1 == L.At.size()) { Ok = std::fwrite(B.data(), 1, B.size(), F) == B.size(); B.clear(); }
    }
    Ok = (std::fclose(F) == 0) && Ok;
    if (!Ok || ::rename(Tmp.c_str(), Path.c_str()) != 0) { ::unlink(Tmp.c_str()); if (Error) *Error = Path + ": cannot be written"; return false; }
    return true;
}

bool ReadLayout(const std::string &Path, Layout *L, bool FilesOnly)
{
    *L = Layout{};
    std::error_code Ec;
    if (!fs::exists(Path, Ec)) return false;
    const auto M = MapFile(Path, nullptr);
    if (!M || M->N < 24 || std::memcmp(M->P, kLayMagic, 8) != 0) return false;
    const unsigned char *P = M->P + 8, *End = M->P + M->N;
    uint64_t Nf = 0, Na = 0, Nb = 0;
    if (!Get64(P, End, &Nb) || Nb > 128 || static_cast<uint64_t>(End - P) < Nb) return false;
    L->Boot.assign(reinterpret_cast<const char *>(P), static_cast<size_t>(Nb));
    P += Nb;
    if (!Get64(P, End, &Nf) || !Get64(P, End, &Na) || Nf > (1u << 20) || Na > static_cast<uint64_t>(End - P) / 32) return false;
    for (uint64_t I = 0; I < Nf; ++I)
    {
        uint64_t Nl = 0, Len = 0;
        if (!Get64(P, End, &Nl) || Nl > 4096 || static_cast<uint64_t>(End - P) < Nl) return false;
        std::string Name(reinterpret_cast<const char *>(P), static_cast<size_t>(Nl));
        P += Nl;
        // (a name of the flat cache, never a path out of it)
        if (!Get64(P, End, &Len) || Name.empty() || Name.find('/') != std::string::npos || Name == "." || Name == "..") return false;
        L->Files.push_back({ std::move(Name), Len });
    }
    if (static_cast<uint64_t>(End - P) != Na * 32) return false;
    if (FilesOnly) return true;
    L->At.resize(static_cast<size_t>(Na));
    for (uint64_t K = 0; K < Na; ++K)
    {
        uint64_t F = 0, At = 0, Hf = 0, Ha = 0;
        Get64(P, End, &F); Get64(P, End, &At); Get64(P, End, &Hf); Get64(P, End, &Ha);
        if (F >= Nf || (Hf != ~0ull && Hf >= Nf)) return false;
        Layout::Place &X = L->At[static_cast<size_t>(K)];
        X.File = static_cast<uint32_t>(F); X.At = At; X.HashFile = Hf == ~0ull ? Layout::None : static_cast<uint32_t>(Hf); X.HashAt = Ha;
    }
    return true;
}

std::vector<vgdelta::Span> BaseOf::Spans() const
{
    std::vector<vgdelta::Span> V;
    if (!HasFlat || !Ix) return V;
    V.reserve(Lay.At.size());
    for (size_t K = 0; K < Lay.At.size(); ++K)
    {
        const uint64_t N = Ix->At(Ix->Laid(K)).Size;
        const Layout::Place &X = Lay.At[K];
        if (N) V.push_back({ Maps[X.File]->P + X.At, N, X.HashFile == Layout::None ? nullptr : reinterpret_cast<const uint64_t *>(Maps[X.HashFile]->P + X.HashAt) });
    }
    return V;
}

} // namespace Build
