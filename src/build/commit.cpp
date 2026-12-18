#include "commit.h"
#include "cid.h"
#include "hasher.h"
#include "node10.h"
#include "parallel.h"
#include "bases.h"
#include "resolve.h"
#include "source.h"
#include "state.h"
#include "store.h"
#include "unit.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <unordered_set>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Build
{

namespace fs = std::filesystem;

std::string EncName(const std::string &S)
{
    static const std::regex Tok("%[A-Za-z_][A-Za-z0-9_]*(?::[A-Za-z0-9_]+)?%");
    auto Esc = [](const std::string &P) {
        std::string O;
        for (char C : P) { if (C == '%') O += "%25"; else if (C == '#') O += "%23"; else if (C == ':') O += "%3A"; else O += C; }
        return O;
    };
    std::string Out;
    size_t I = 0;
    for (auto It = std::sregex_iterator(S.begin(), S.end(), Tok); It != std::sregex_iterator(); ++It)
    {
        Out += Esc(S.substr(I, static_cast<size_t>(It->position()) - I));
        Out += It->str();
        I = static_cast<size_t>(It->position() + It->length());
    }
    return Out + Esc(S.substr(I));
}

namespace {

struct Entry
{
    SourceEntry S;                 // as the source lists it
    Hashed H;
    std::vector<uint64_t> Fp;      // sampled chunk fingerprints (files of 64 KiB and more)
    std::string Recipe;            // how the source makes it, when it said and the file was read (to remember)
    std::shared_ptr<Flat> Bytes;   // its bytes as read to hash them, kept for the unit (a delta-made file is not made twice)
};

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

} // namespace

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
    const std::string &Parent = O.Parent;
    const int Level = O.Level;
    if (!Parent.empty() && !Store) { if (Error) *Error = "a commit over a parent needs the content store"; return false; }
    CommitResult R;
    if (!SafeLabel(Label)) { if (Error) *Error = "a label that cannot name a file: " + Label; return false; }
    std::error_code Ec;
    R.Node = Package + "/" + Label + ".json";
    const std::string UnitPath = Package + "/" + Label + ".vgtz";
    if (fs::exists(R.Node, Ec) || fs::exists(UnitPath, Ec)) { if (Error) *Error = Label + ": the package has a node or unit of that name"; return false; }

    auto Clock = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    double Tp = Clock();
    auto Lap = [&](double &Into) { const double N = Clock(); Into += N - Tp; Tp = N; };
    // 1. the source's entries, in path order
    std::vector<SourceEntry> Listed;
    if (!Src.List(&Listed, Error)) return false;
    fs::create_directories(Package, Ec);
    std::vector<Entry> E(Listed.size());
    for (size_t I = 0; I < Listed.size(); ++I) E[I].S = std::move(Listed[I]);
    Lap(R.ListS);

    // 2. every file hashed once (files in parallel; each read in place, pages dropped behind)
    std::vector<std::string> Errs(E.size());
    std::atomic<uint64_t> Known{ 0 };
    std::atomic<size_t> Kept{ 0 };
    Parallel::For(E.size(), [&](size_t I) {
        if (E[I].S.K != StateEntry::File) return;
        // a recipe the store has seen: the same bytes as then, nothing read (a build's untouched files, every version)
        const std::string Rc = Store ? Src.Recipe(E[I].S) : std::string();
        if (!Rc.empty())
        {
            std::string V, Pc;
            Key K;
            if (Store->Get(KeyOf(KindAnswer, "recipe:" + Rc), &V) && V.size() > 1 && KeyOfCid(V, &K) && Store->Get(K, &Pc) && Pc.size() % 32 == 0)
            {
                E[I].H.Cid = V; E[I].H.Size = E[I].S.Size;
                E[I].H.Pieces.resize(Pc.size() / 32);
                for (size_t J = 0; J < E[I].H.Pieces.size(); ++J) std::memcpy(E[I].H.Pieces[J].data(), Pc.data() + J * 32, 32);
                if (Cid::OfPieces(E[I].H.Pieces, E[I].H.Size) == V) { Known.fetch_add(1); return; }   // (checked, not trusted)
                E[I].H = Hashed{};
            }
        }
        auto F = Src.Bytes(E[I].S, &Errs[I]);
        if (!F) { if (Errs[I].empty()) Errs[I] = E[I].S.Path + ": its bytes do not read"; return; }
        E[I].H = HashBytes(F->P, F->N, 1, F->N >= (64u << 10) && Store ? &E[I].Fp : nullptr);
        if (!Rc.empty()) E[I].Recipe = Rc;
        if (Kept.fetch_add(1) < 256) E[I].Bytes = std::move(F);   // (a mapping, its bytes on disk; at most 256 kept open)
    });
    R.KnownByRecipe = Known.load();
    Lap(R.HashS);
    for (const std::string &X : Errs) if (!X.empty()) { if (Error) *Error = X; return false; }
    if (O.MinFree)
    {   // the most this commit can write: every file's bytes once (members), plus the scratch it reads bases into
        uint64_t Most = 0;
        for (const Entry &X : E) Most += X.H.Size;
        const auto Sp = fs::space(fs::absolute(Package, Ec), Ec);
        if (!Ec && Sp.available < Most + O.MinFree)
        { if (Error) *Error = "not enough room: " + std::to_string(Sp.available >> 30) + " GB free, this commit may write up to " + std::to_string(Most >> 30) + " GB and " + std::to_string(O.MinFree >> 30) + " GB must stay free"; return false; }
    }

    // 3. the unit: a line for each CID nothing makes yet
    const std::string Work = Package + "/.vgbuild-" + std::to_string(::getpid());
    UnitWriter U(Work, Level);
    std::vector<const Entry *> New;                         // the files whose CID nothing makes yet, first address each
    {
        std::unordered_set<std::string> Seen;
        for (const Entry &X : E)
        {
            if (X.S.K != StateEntry::File) continue;
            ++R.Files; R.Bytes += X.H.Size;
            // made already, by a unit of this package (a package is whole on its own: another package's unit is not
            // there for a peer that receives only this one, until packages take each other's storage, milestone 3)
            std::string By;
            if (Store && Store->Get(KeyOf(KindNode, "made:" + X.H.Cid), &By) && fs::path(By).parent_path() == fs::absolute(Package).lexically_normal()
                && fs::exists(By, Ec)) continue;
            if (!Seen.insert(X.H.Cid).second) continue;
            New.push_back(&X);
            ++R.NewFiles; R.NewBytes += X.H.Size;
        }
    }
    // A changed file with a parent: its base is the parent's file at the same path, when that is worth a patch and not
    // already MaxDepth patches deep (spec 29, 6.2: a read never chains further than that).
    std::vector<std::string> BaseOf(New.size());
    StateRoot ParentState{};
    const bool HaveParent = !Parent.empty() && NodeState(*Store, Parent, &ParentState, nullptr);
    std::unique_ptr<Bases> Bs;
    if (HaveParent && !O.CacheDir.empty())
    {
        StateReader PR(*Store, ParentState);
        std::set<std::string> Need;
        for (size_t I = 0; I < New.size(); ++I)
        {
            StateEntry Pe;
            if (New[I]->H.Size < (64u << 10) || !PR.Get(EncName(New[I]->S.Path), &Pe) || Pe.K != StateEntry::File || Pe.Cid == New[I]->H.Cid || Pe.Size < (64u << 10)) continue;
            std::string D;
            if (Store->Get(KeyOf(KindNode, "depth:" + Pe.Cid), &D) && std::stoul(D) >= O.MaxDepth) continue;
            BaseOf[I] = Pe.Cid;
            Need.insert(Pe.Cid);
        }
        // a file with no counterpart at its path (moved, renamed, split): the match index votes for the CID it shares
        // most chunks with, among those this package makes
        for (size_t I = 0; I < New.size(); ++I)
        {
            if (!BaseOf[I].empty() || New[I]->Fp.size() < 4) continue;
            std::map<std::string, size_t> Votes;
            for (uint64_t F : New[I]->Fp)
            {
                std::string C;
                if (Store->Get(KeyOf(KindChunk, std::string(reinterpret_cast<const char *>(&F), 8)), &C) && C != New[I]->H.Cid) ++Votes[C];
            }
            const auto Best = std::max_element(Votes.begin(), Votes.end(), [](const auto &A, const auto &B) { return A.second < B.second; });
            if (Best == Votes.end() || Best->second * 10 < New[I]->Fp.size() || Best->second < 4) continue;
            std::string By, D;
            if (!Store->Get(KeyOf(KindNode, "made:" + Best->first), &By) || fs::path(By).parent_path() != fs::absolute(Package).lexically_normal()) continue;
            if (Store->Get(KeyOf(KindNode, "depth:" + Best->first), &D) && std::stoul(D) >= O.MaxDepth) continue;
            BaseOf[I] = Best->first;
            Need.insert(Best->first);
        }
        if (!Need.empty())
        {
            Bs = std::make_unique<Bases>(Work + "/bases", O.CacheDir, O.FlatCache);
            std::string BErr;
            const std::set<std::string> Missing = Bs->Prepare({ Package }, Need, &BErr);
            for (std::string &B : BaseOf) if (Missing.count(B)) B.clear();          // not made here: stored whole
        }
    }
    Lap(R.BasesS);
    std::vector<std::string> AddErr(New.size());
    std::vector<char> WasPatched(New.size(), 0);
    auto KeepFlat = [&](size_t I, const Flat &F) {              // the next build's base, kept flat
        if (O.FlatCache.empty() || F.N < (64u << 10)) return;
        const std::string To = O.FlatCache + "/" + New[I]->H.Cid;
        std::error_code E2;
        if (fs::exists(To, E2)) return;
        const std::string Tmp = To + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(I);
        const int W = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        bool Ok = W >= 0;
        for (uint64_t At = 0; Ok && At < F.N;) { const ssize_t X = ::write(W, F.P + At, static_cast<size_t>(std::min<uint64_t>(F.N - At, 8u << 20))); if (X <= 0) Ok = false; else At += static_cast<uint64_t>(X); }
        if (W >= 0) ::close(W);
        if (!Ok || ::rename(Tmp.c_str(), To.c_str()) != 0) ::unlink(Tmp.c_str());
    };
    auto Add = [&](size_t I, unsigned Th) {
        std::shared_ptr<Flat> F = New[I]->Bytes ? New[I]->Bytes : std::shared_ptr<Flat>(Src.Bytes(New[I]->S, &AddErr[I]));
        if (!F) { if (AddErr[I].empty()) AddErr[I] = New[I]->S.Path + ": its bytes do not read"; return; }
        if (F->N != New[I]->H.Size) { AddErr[I] = New[I]->S.Path + ": changed while it was committed"; return; }
        if (Bs && !BaseOf[I].empty())
        {
            std::string FErr;
            const std::string Flat = Bs->Flat(BaseOf[I], &FErr);
            if (!Flat.empty()) { bool P = false; if (U.AddBest(New[I]->S.Path, New[I]->H, F->P, BaseOf[I], Flat, &P, &AddErr[I], Th)) { WasPatched[I] = P; KeepFlat(I, *F); } return; }
        }
        if (U.AddNew(New[I]->S.Path, New[I]->H, F->P, &AddErr[I], Th)) KeepFlat(I, *F);
    };
    // Small files in parallel, one thread each; big ones one at a time, each by every thread (its frames in parallel).
    constexpr uint64_t Big = 8u << 20;
    Parallel::For(New.size(), [&](size_t I) { if (New[I]->H.Size < Big) Add(I, 1); });
    {   // big files patched over a base: a patch frame runs on one thread, so up to four of them at once (each holds
        // its base and target mapped and zstd's tables, a few hundred MB: four stay well inside the memory budget)
        std::vector<size_t> Patch;
        for (size_t I = 0; I < New.size(); ++I) if (New[I]->H.Size >= Big && Bs && !BaseOf[I].empty()) Patch.push_back(I);
        std::atomic<size_t> Next{ 0 };
        std::vector<std::thread> Pool;
        for (size_t T = 0; T < std::min<size_t>(4, Patch.size()); ++T)
            Pool.emplace_back([&] { for (size_t K; (K = Next.fetch_add(1)) < Patch.size();) Add(Patch[K], 4); });
        for (auto &Th : Pool) Th.join();
    }
    for (size_t I = 0; I < New.size(); ++I)                 // big files stored whole: one at a time, every thread on its frames
        if (New[I]->H.Size >= Big && !(Bs && !BaseOf[I].empty())) Add(I, 0);
    for (const std::string &X : AddErr) if (!X.empty()) { Bs.reset(); fs::remove_all(Work, Ec); if (Error) *Error = X; return false; }
    Bs.reset();
    for (Entry &X : E) X.Bytes.reset();
    for (size_t I = 0; I < New.size(); ++I) R.Patched += WasPatched[I];
    Lap(R.StoreS);

    std::vector<std::string> NewCids;                       // what this unit makes (the store learns only these)
    for (const Entry *X : New) NewCids.push_back(X->H.Cid);

    // 4. the node's state (every entry by its gen 10 address), and what the node lists: all of it, or the diff
    std::vector<std::pair<std::string, nlohmann::ordered_json>> Files;
    for (const Entry &X : E)
    {
        nlohmann::ordered_json V;
        if (X.S.K == StateEntry::Folder) V = nlohmann::ordered_json::object();
        else if (X.S.K == StateEntry::Link) V = nlohmann::ordered_json{ { "LINK", X.S.Target } };
        else { V = nlohmann::ordered_json::array({ X.H.Size, X.H.Cid }); if (X.S.Exec) V.push_back("755"); }
        Files.emplace_back(EncName(X.S.Path), std::move(V));
    }
    StateRoot Mine{};
    std::string ParentCid;
    if (Store)
    {
        std::vector<std::pair<std::string, nlohmann::ordered_json>> ByAddr = Files;
        std::sort(ByAddr.begin(), ByAddr.end(), [](const auto &A, const auto &B) { return A.first < B.first; });
        StateBuilder SB(*Store);
        for (const auto &[K, V] : ByAddr) { StateEntry Se; EntryOfValue(K, V, &Se); SB.Add(Se); }
        Mine = SB.Finish();
        R.State = StateId(Mine);
    }
    if (!Parent.empty())
    {
        StateRoot Base{};
        std::string PErr;
        if (!NodeState(*Store, Parent, &Base, &PErr)) { fs::remove_all(Work, Ec); if (Error) *Error = "the parent: " + PErr; return false; }
        std::ifstream Pi(Parent, std::ios::binary);
        const std::string PBytes((std::istreambuf_iterator<char>(Pi)), {});
        size_t Pa = 0;
        ParentCid = Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, PBytes.size() - Pa); std::memcpy(B, PBytes.data() + Pa, K); Pa += K; return K; });
        const nlohmann::ordered_json D = FilesDiff(*Store, Base, Mine);
        // proof before anything is written: the parent with this diff is exactly the folder
        std::string AErr;
        const StateRoot Again = ApplyFiles(*Store, &Base, D, &AErr);
        if (!AErr.empty() || !(Again == Mine)) { fs::remove_all(Work, Ec); if (Error) *Error = "the diff from the parent does not give the folder back" + (AErr.empty() ? std::string() : ": " + AErr); return false; }
        Files.clear();
        for (auto It = D.begin(); It != D.end(); ++It) Files.emplace_back(It.key(), It.value());
    }
    nlohmann::ordered_json Node;
    Node["LABEL"] = Label;
    if (!ParentCid.empty()) Node["TAKE"] = nlohmann::ordered_json{ { ParentCid, true } };
    std::stable_sort(Files.begin(), Files.end(), [](const auto &A, const auto &B) {   // convert10's order: by address, case folded
        std::string La = A.first, Lb = B.first;
        std::transform(La.begin(), La.end(), La.begin(), [](unsigned char C) { return std::tolower(C); });
        std::transform(Lb.begin(), Lb.end(), Lb.begin(), [](unsigned char C) { return std::tolower(C); });
        return La < Lb;
    });
    R.Listed = Files.size();
    if (!Files.empty())
    {
        nlohmann::ordered_json F = nlohmann::ordered_json::object();
        for (auto &[K, V] : Files) F[K] = std::move(V);
        Node["FILES"] = std::move(F);
    }
    // the facts the source carries (REG, VARS, ENV, DLL, KEEP, EXEC, WHEN), after FILES in the format's field order
    const nlohmann::ordered_json Facts = Src.Facts();
    for (const char *K : { "REG", "VARS", "ENV", "DLL", "KEEP", "EXEC", "WHEN", "NOTES" })
        if (Facts.contains(K)) Node[K] = Facts[K];
    for (const char *K : { "VARIANT", "COMMENT", "SECTION" })                  // (these sit before FILES: rebuilt in order)
        if (Facts.contains(K)) { nlohmann::ordered_json N2; N2["LABEL"] = Node["LABEL"]; N2[K] = Facts[K]; for (auto It = Node.begin(); It != Node.end(); ++It) if (It.key() != "LABEL") N2[It.key()] = It.value(); Node = std::move(N2); }
    if (const std::string Why = Node10::Check(Node); !Why.empty()) { fs::remove_all(Work, Ec); if (Error) *Error = "the node is not valid gen 10: " + Why; return false; }
    const std::string Bytes = Node10::Canonical(Node);

    // 5. write: the unit, then the node (a node never names a CID nothing makes), then the store
    std::string UErr;
    if (U.Finish(UnitPath, &UErr)) { R.Unit = UnitPath; R.UnitBytes = fs::file_size(UnitPath, Ec); }
    else if (!UErr.empty()) { fs::remove_all(Work, Ec); if (Error) *Error = UErr; return false; }
    fs::remove_all(Work, Ec);
    if (!WriteFileAtomic(R.Node, Bytes, Error)) { if (!R.Unit.empty()) fs::remove(R.Unit, Ec); return false; }
    {
        const int D = ::open(Package.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (D >= 0) { ::fsync(D); ::close(D); }
    }
    size_t At = 0;
    R.NodeCid = Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, Bytes.size() - At); std::memcpy(B, Bytes.data() + At, K); At += K; return K; });
    if (Store)
    {
        for (const Entry &X : E)
        {
            if (X.S.K != StateEntry::File) continue;
            std::string P;
            P.reserve(X.H.Pieces.size() * 32);
            for (const Digest &D : X.H.Pieces) P.append(reinterpret_cast<const char *>(D.data()), 32);
            Key K;
            if (KeyOfCid(X.H.Cid, &K)) Store->Put(K, P);                       // pieces: its piece digests
        }
        for (size_t I = 0; I < New.size(); ++I)                                 // depth: how many patches deep a read goes
            if (WasPatched[I])
            {
                std::string D;
                const unsigned Below = Store->Get(KeyOf(KindNode, "depth:" + BaseOf[I]), &D) ? static_cast<unsigned>(std::stoul(D)) : 0;
                Store->Put(KeyOf(KindNode, "depth:" + New[I]->H.Cid), std::to_string(Below + 1));
            }
        for (const Entry *X : New)                                              // match: its chunks, for later builds
            for (uint64_t F : X->Fp) Store->Put(KeyOf(KindChunk, std::string(reinterpret_cast<const char *>(&F), 8)), X->H.Cid);
        for (const std::string &C : NewCids)                                   // made: which unit makes it
            Store->Put(KeyOf(KindNode, "made:" + C), (fs::absolute(Package).lexically_normal() / fs::path(R.Unit).filename()).string());
        for (const Entry &X : E)                                               // recipe: its CID, for the next view
            if (!X.Recipe.empty()) Store->Put(KeyOf(KindAnswer, "recipe:" + X.Recipe), X.H.Cid);
        Store->Put(KeyOf(KindNode, "node:" + R.NodeCid), fs::absolute(R.Node).string());
        Store->Put(KeyOf(KindNode, "nodestate:" + R.NodeCid), R.State);
        if (!Store->Flush(Error)) return false;
    }
    if (!O.FlatCache.empty())                               // the flat cache stays under its size: oldest used go first
    {
        std::vector<std::pair<fs::file_time_type, fs::path>> Fs;
        uint64_t Total = 0;
        for (const auto &X : fs::directory_iterator(O.FlatCache, Ec))
            if (X.is_regular_file(Ec) && X.path().string().find(".tmp.") == std::string::npos) { Total += X.file_size(Ec); Fs.emplace_back(X.last_write_time(Ec), X.path()); }
        std::sort(Fs.begin(), Fs.end());
        for (const auto &[T, P] : Fs) { if (Total <= O.FlatCacheBytes) break; const uint64_t N = fs::file_size(P, Ec); fs::remove(P, Ec); Total -= N; }
    }
    Lap(R.WriteS);
    if (Out) *Out = std::move(R);
    return true;
}

} // namespace Build
