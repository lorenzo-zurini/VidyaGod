#include "storedsource.h"
#include "plan.h"
#include "keptheap.h"
#include "cidcache.h"
#include "cidstore.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <functional>
#include <set>
#include <unordered_set>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace Build
{

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

std::unique_ptr<StoredSource> StoredSource::Open(const json &Node, const std::vector<std::string> &Folders, const std::string &CacheDir,
                                                 std::string Scratch, std::string Name, std::string *Error)
{
    std::unique_ptr<StoredSource> X(new StoredSource);
    X->N = std::move(Name);
    X->Scratch = std::move(Scratch);
    std::error_code Ec;
    fs::create_directories(X->Scratch, Ec);
    // every file the node lists (SPEC_DELTA3): its own FILES at their keys, then each branch of its WHEN, in the node's
    // order, at "%WHEN<i>%/<key>" (i from 1, every branch counted): Node10::FileAddress, which the launch and the proof
    // work out the same way. Nothing else in a node lists files (a TAKE entry's WHEN is a condition, not a branch).
    auto List = [&](const json &J, int In) {
        if (!J.is_object()) return;
        for (auto It = J.begin(); It != J.end(); ++It)
        {
            if (It.key() == "FILES" && It.value().is_object())
            {
                for (auto F = It.value().begin(); F != It.value().end(); ++F)
                {
                    const json &V = F.value();
                    // (a size is any non-negative integer: JSON made in code may hold it signed)
                    if (!V.is_array() || V.size() < 2 || !V[0].is_number_integer() || V[0].get<int64_t>() < 0 || !V[1].is_string()) continue;
                    const std::string C = V[1].get<std::string>();
                    // (SPEC_DELTA3: the node's own files at their keys, a file under its i-th WHEN branch at
                    // "%WHEN<i>%/<key>": Node10::FileAddress, which a launch works out the same way)
                    const std::string A = In > 0 ? "%WHEN" + std::to_string(In) + "%/" + F.key() : F.key();
                    if (X->CidOf.count(A)) continue;
                    SourceEntry E;
                    E.Path = A; E.K = StateEntry::File; E.Size = static_cast<uint64_t>(V[0].get<int64_t>());
                    E.Exec = V.size() > 2 && V[2].is_string() && V[2].get<std::string>() == "755";
                    X->CidOf[A] = C;
                    X->Entries.push_back(std::move(E));
                }
            }
        }
    };
    List(Node, 0);
    if (Node.is_object() && Node.contains("WHEN") && Node["WHEN"].is_object())
    { int Sub = 0; for (auto B = Node["WHEN"].begin(); B != Node["WHEN"].end(); ++B) List(B.value(), ++Sub); }
    std::sort(X->Entries.begin(), X->Entries.end(), [](const SourceEntry &A, const SourceEntry &B) { return A.Path < B.Path; });
    // how the folders' storage makes each of them: asked of the CID cache's records when a file is read (Ensure). Here
    // only that each is made by something: a node naming a file nothing makes is refused before anything is built.
    if (X->CidOf.empty()) return X;
    X->Folders = Folders;
    X->CacheDir = CacheDir;
    X->Own = CidCache::Lookup::Open({ fs::path(Folders.empty() ? std::string() : Folders.front()) }, CacheDir);
    X->S = std::make_unique<cidstore::Store>(std::map<std::string, cidstore::Recipe>{});
    std::set<std::string> Seen;
    std::string Where;
    size_t Missing = 0;
    for (const auto &[A, C] : X->CidOf)
        if (Seen.insert(C).second && X->Candidates(C).empty()) { if (!Missing++) Where = A + " (" + C + ")"; }
    if (Missing)
    {
        if (Error) *Error = X->N + ": nothing in its package makes " + Where + (Missing > 1 ? " and " + std::to_string(Missing - 1) + " more" : "");
        return nullptr;
    }
    return X;
}

// The recipes that could make a CID: its own folder's, else every folder's (an older copy of the package, its original
// files), which are opened only then: a folder that is not needed is never indexed.
std::vector<nlohmann::json> StoredSource::Candidates(const std::string &Cid)
{
    std::vector<nlohmann::json> V = Own->Of(Cid);
    if (!V.empty() || Folders.size() < 2) return V;
    if (!All) { std::vector<fs::path> Fo(Folders.begin(), Folders.end()); All = CidCache::Lookup::Open(Fo, CacheDir); }
    return All->Of(Cid);
}

// A CID's recipe in the store, with those of everything it is made of: for each, the first of its recipes whose inputs
// are all made. Unchecked (the builder hashes every file it reads against the CID its node names, here or where it
// stores it, and proves the delta it writes: a recipe that makes other bytes fails the commit, it is never stored).
// Walked without recursion: a chain of patches may be thousands deep.
bool StoredSource::Ensure(const std::string &Root)
{
    std::lock_guard<std::mutex> G(Mu);
    if (const auto K = Known.find(Root); K != Known.end()) return K->second;
    struct Frame { std::string C; std::vector<nlohmann::json> Cs; size_t Ci = 0; std::vector<std::string> Ds; size_t Di = 0; cidstore::Recipe Y; bool Have = false, Ring = false; };
    std::vector<Frame> St;
    std::unordered_set<std::string> Busy;
    auto Push = [&](std::string C) { Frame F; F.Cs = Candidates(C); Busy.insert(C); F.C = std::move(C); St.push_back(std::move(F)); };
    Push(Root);
    bool Back = false, BackOk = false, BackRing = false;      // (a frame has just ended: with what)
    while (!St.empty())
    {
        Frame *F = &St.back();
        if (Back)
        {
            Back = false;
            if (BackOk) ++F->Di;
            else { F->Have = false; ++F->Ci; F->Ring = F->Ring || BackRing; }
        }
        if (!F->Have)
        {   // its next recipe that reads
            for (; F->Ci < F->Cs.size(); ++F->Ci)
            {
                std::string Why;
                F->Y = cidstore::Recipe{};
                { KeptHere Kept; if (!cidstore::ParseRecipe(F->Cs[F->Ci], F->Y, Why)) continue; }   // (a recipe: kept as long as the source)
                F->Ds = CidCache::RecipeInputs(F->Cs[F->Ci]);
                F->Di = 0; F->Have = true;
                break;
            }
            if (!F->Have)
            {   // nothing makes it (not remembered when a ring stood in the way: asked again from elsewhere, it may be made)
                if (!F->Ring) Known[F->C] = false;
                Busy.erase(F->C);
                BackRing = F->Ring; BackOk = false; Back = true;
                St.pop_back();
                continue;
            }
        }
        bool Down = false;
        while (F->Di < F->Ds.size())
        {
            const std::string D = F->Ds[F->Di];
            if (const auto K = Known.find(D); K != Known.end())
            {
                if (K->second) { ++F->Di; continue; }
                F->Have = false; ++F->Ci;                            // (an input nothing makes: its next recipe)
                break;
            }
            if (Busy.count(D)) { F->Have = false; ++F->Ci; F->Ring = true; break; }   // (a ring: not by this recipe)
            Push(D);                                                 // (F is no longer where it was)
            Down = true;
            break;
        }
        if (Down) continue;
        F = &St.back();
        if (!F->Have) continue;
        { KeptHere Kept; S->put(std::string(F->C.data(), F->C.size()), std::move(F->Y)); Known[std::string(F->C.data(), F->C.size())] = true; }
        Busy.erase(F->C);
        BackOk = true; BackRing = false; Back = true;
        St.pop_back();
    }
    const auto K = Known.find(Root);
    return K != Known.end() && K->second;
}

StoredSource::StoredSource() = default;

StoredSource::~StoredSource()
{
    S.reset();
    std::error_code Ec;
    fs::remove_all(Scratch, Ec);
}

bool StoredSource::List(std::vector<SourceEntry> *Out, std::string *)
{
    *Out = Entries;
    return true;
}

std::string StoredSource::Recipe(const SourceEntry &E)
{
    const auto It = CidOf.find(E.Path);
    return It == CidOf.end() ? std::string() : "cid:" + It->second;
}

std::vector<std::string> StoredSource::Cids() const
{
    std::set<std::string> U;
    for (const auto &[A, C] : CidOf) U.insert(C);
    return std::vector<std::string>(U.begin(), U.end());
}

namespace {
// A source's bytes read once: into the version's arena when its build gave one, where every step reads them and from
// where nothing copies them again; else into an unlinked scratch file, mapped (gone with the mapping). Null: it does
// not read (*Why).
std::unique_ptr<Flat> FlatOf(ByteSource &Src, Arena *Ar, const std::string &Scratch, std::string *Why)
{
    const uint64_t Size = Src.size();
    if (Size == 0) return std::make_unique<Flat>(nullptr, 0, -1, false);
    if (Ar)
    {
        unsigned char *To = Ar->Take(Size);
        if (!To) { if (Why) *Why = "no room on the builder's disk"; return nullptr; }
        for (uint64_t At = 0; At < Size;)
        {
            const size_t K = static_cast<size_t>(std::min<uint64_t>(8u << 20, Size - At));
            if (!Src.preadAll(reinterpret_cast<char *>(To) + At, K, At)) { if (Why) *Why = "its bytes do not read"; return nullptr; }
            At += K;
        }
        return std::make_unique<Flat>(To, Size, -1, false);
    }
    static std::atomic<uint64_t> Seq{ 0 };
    const std::string T = Scratch + "/k-" + std::to_string(::getpid()) + "-" + std::to_string(Seq.fetch_add(1));
    const int W = ::open(T.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (W < 0) { if (Why) *Why = T + ": cannot be written"; return nullptr; }
    ::unlink(T.c_str());
    PlainScratch(W);
    std::vector<char> Buf(8 << 20);
    for (uint64_t At = 0; At < Size;)
    {
        const size_t K = static_cast<size_t>(std::min<uint64_t>(Buf.size(), Size - At));
        if (!Src.preadAll(Buf.data(), K, At)) { ::close(W); if (Why) *Why = "its bytes do not read"; return nullptr; }
        for (size_t D = 0; D < K;)
        {
            const ssize_t Y = ::write(W, Buf.data() + D, K - D);
            if (Y <= 0) { ::close(W); if (Why) *Why = Scratch + ": the disk is full or failing"; return nullptr; }
            D += static_cast<size_t>(Y);
        }
        At += K;
    }
    void *M = ::mmap(nullptr, Size, PROT_READ, MAP_SHARED, W, 0);
    if (M == MAP_FAILED) { ::close(W); if (Why) *Why = "cannot be mapped"; return nullptr; }
    return std::make_unique<Flat>(static_cast<const unsigned char *>(M), Size, W, true);
}
}

std::shared_ptr<Flat> StoredSource::BytesOfCid(const std::string &Cid)
{
    if (!S || !Ensure(Cid)) return nullptr;
    std::string Err;
    const auto Src = S->get(Cid, Err);
    return Src ? std::shared_ptr<Flat>(FlatOf(*Src, Ar, Scratch, nullptr)) : nullptr;
}

bool StoredSource::KnownDecode(const std::string &Cid, const std::string &Enc, uint32_t Version, const std::vector<std::string> &Sides,
                               std::shared_ptr<Flat> *Content, std::shared_ptr<Flat> *Record)
{
    if (!S || !Ensure(Cid)) return false;
    std::string Plugin, Err;
    uint32_t V = 0;
    std::vector<std::string> Sd;
    std::shared_ptr<ByteSource> C, Rc;
    if (!S->coded(Cid, Plugin, V, Sd, C, Rc, Err) || Plugin != Enc || V != Version || Sd != Sides) return false;
    std::shared_ptr<Flat> Fc = FlatOf(*C, Ar, Scratch, nullptr), Fr = FlatOf(*Rc, Ar, Scratch, nullptr);
    if (!Fc || !Fr) return false;
    *Content = std::move(Fc); *Record = std::move(Fr);
    return true;
}

std::unique_ptr<Flat> StoredSource::Bytes(const SourceEntry &E, std::string *Error)
{
    const auto It = CidOf.find(E.Path);
    if (It == CidOf.end()) { if (Error) *Error = E.Path + ": not a file of " + N; return nullptr; }
    if (E.Size == 0) return std::make_unique<Flat>(nullptr, 0, -1, false);
    if (!S) { if (Error) *Error = N + ": no storage"; return nullptr; }
    if (!Ensure(It->second)) { if (Error) *Error = E.Path + ": nothing in its package makes it (" + It->second + ")"; return nullptr; }
    std::string Err;
    auto Src = S->get(It->second, Err);
    if (!Src) { if (Error) *Error = E.Path + ": " + Err; return nullptr; }
    if (Src->size() != E.Size) { if (Error) *Error = E.Path + ": its storage makes " + std::to_string(Src->size()) + " bytes, the node says " + std::to_string(E.Size); return nullptr; }
    std::string Why;
    auto F = FlatOf(*Src, Ar, Scratch, &Why);
    if (!F && Error) *Error = E.Path + ": " + Why;
    return F;
}

} // namespace Build
