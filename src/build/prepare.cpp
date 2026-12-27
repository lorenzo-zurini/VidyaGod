#include "plan.h"

#include "cid.h"
#include "parallel.h"
#include "store.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <future>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

// The first half of a commit, which needs nothing of the package nor of the versions before it: the source listed and
// every file hashed.

namespace Build
{

// ---- what the store knows ------------------------------------------------------------------------------------------

bool KnownByRecipe(const Table &Store, const std::string &Rc, uint64_t Size, Hashed *H)
{
    std::string V, Pc;
    Key K;
    if (Rc.empty() || !Store.Get(KeyOf(KindAnswer, "recipe:" + Rc), &V) || V.size() <= 1 || !KeyOfCid(V, &K) || !Store.Get(K, &Pc) || Pc.size() % 32 != 0) return false;
    Hashed X;
    X.Cid = V; X.Size = Size;
    X.Pieces.resize(Pc.size() / 32);
    for (size_t J = 0; J < X.Pieces.size(); ++J) std::memcpy(X.Pieces[J].data(), Pc.data() + J * 32, 32);
    if (Cid::OfPieces(X.Pieces, X.Size) != V) return false;
    *H = std::move(X);
    return true;
}

struct HashMemo
{
    std::mutex Mu;
    std::unordered_map<std::string, std::shared_future<std::shared_ptr<const Hashed>>> M;   // by recipe (null: it did not read)
};
std::shared_ptr<HashMemo> NewHashMemo() { return std::make_shared<HashMemo>(); }

// (a version committed has taught the store its files: the memo lets them go, and stays as small as the versions in hand)
void Forget(HashMemo &M, const std::vector<Entry> &E)
{
    std::lock_guard<std::mutex> G(M.Mu);
    for (const Entry &X : E) if (!X.Recipe.empty()) M.M.erase(X.Recipe);
}

// ---- the source listed and hashed ----------------------------------------------------------------------------------

std::shared_ptr<Prepared> Prepare(Source &Src, Table *Store, std::string *Error, const CommitOptions &O, const std::string &Scratch)
{
    HashMemo *Memo = O.Memo;
    auto Clock = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    double Tp = Clock();
    auto Lap = [&](double &Into) { const double N = Clock(); Into += N - Tp; Tp = N; };
    // 1. the source's entries, in path order
    std::vector<SourceEntry> Listed;
    if (!Src.List(&Listed, Error)) return nullptr;
    auto Out = std::make_shared<Prepared>();
    {
        std::error_code Ec;
        Out->Scratch = std::make_shared<Arena>(!O.FlatCache.empty() ? O.FlatCache : !Scratch.empty() ? Scratch : std::filesystem::temp_directory_path(Ec).string(),
                                               std::max<uint64_t>(O.MinFree, 1ull << 30));
        Src.WriteInto(Out->Scratch.get());
    }
    std::vector<Entry> &E = Out->E;
    E.resize(Listed.size());
    for (size_t I = 0; I < Listed.size(); ++I) E[I].S = std::move(Listed[I]);
    Lap(Out->ListS);

    // (a file the source maps where it is holds a mapping and an open file while it is kept: at most this many. One
    // written into the arena holds nothing: it stays, and is never made again)
    size_t KeepFiles = 256;
    {
        struct rlimit Rl{};
        if (::getrlimit(RLIMIT_NOFILE, &Rl) == 0)
        {
            if (Rl.rlim_cur < Rl.rlim_max) { Rl.rlim_cur = Rl.rlim_max; ::setrlimit(RLIMIT_NOFILE, &Rl); ::getrlimit(RLIMIT_NOFILE, &Rl); }
            if (Rl.rlim_cur > 4096) KeepFiles = static_cast<size_t>(std::min<rlim_t>(Rl.rlim_cur / 2, 1u << 18));
        }
    }
    // 2. every file hashed once (files in parallel; each read in place, pages dropped behind)
    std::vector<std::string> Errs(E.size());
    std::atomic<uint64_t> Known{ 0 };
    std::atomic<size_t> Kept{ 0 };
    const unsigned T = std::max(1u, O.Threads ? static_cast<unsigned>(std::min<size_t>(E.size(), O.Threads)) : Parallel::Threads(E.size()));
    Parallel::Run<Parallel::NoState>(E.size(), T, [&](Parallel::NoState &, size_t I) {
        if (E[I].S.K != StateEntry::File) return;
        // a recipe the store has seen: the same bytes as then, nothing read (a build's untouched files, every version)
        const std::string Rc = Store ? Src.Recipe(E[I].S) : std::string();
        if (!Rc.empty())
        {
            if (KnownByRecipe(*Store, Rc, E[I].S.Size, &E[I].H)) { Known.fetch_add(1); return; }   // (checked, not trusted)
            E[I].H = Hashed{};
        }
        // (versions prepared at once: a file one of them is hashing is not read by the others)
        std::promise<std::shared_ptr<const Hashed>> Mine;
        bool Owner = false;
        if (Memo && !Rc.empty())
        {
            std::shared_future<std::shared_ptr<const Hashed>> Theirs;
            {
                std::lock_guard<std::mutex> G(Memo->Mu);
                const auto It = Memo->M.find(Rc);
                if (It != Memo->M.end()) Theirs = It->second;
                else { Memo->M.emplace(Rc, Mine.get_future().share()); Owner = true; }
            }
            if (!Owner)
                if (const auto D = Theirs.get(); D && D->Size == E[I].S.Size)
                { E[I].H = *D; E[I].Recipe = Rc; E[I].Maybe = true; return; }
        }
        struct Tell { std::promise<std::shared_ptr<const Hashed>> &P; bool On; std::shared_ptr<const Hashed> V; ~Tell() { if (On) P.set_value(V); } } Tell_{ Mine, Owner, nullptr };
        auto F = Src.Bytes(E[I].S, &Errs[I]);
        if (!F) { if (Errs[I].empty()) Errs[I] = E[I].S.Path + ": its bytes do not read"; return; }
        E[I].H = HashBytes(F->P, F->N, 1, nullptr);
        if (!Rc.empty()) { E[I].Recipe = Rc; E[I].Maybe = true; }
        if (Owner) Tell_.V = std::make_shared<const Hashed>(E[I].H);
        // (kept for the steps after: a file is made from its source once, not once a step)
        unsigned Ln = 0; uint64_t Off = 0;
        if ((F->N && Out->Scratch->Where(F->P, &Ln, &Off)) || Kept.fetch_add(1) < KeepFiles) E[I].Bytes = std::move(F);
    });
    Out->Known = Known.load();
    Lap(Out->HashS);
    for (const std::string &X : Errs) if (!X.empty()) { if (Error) *Error = X; return nullptr; }
    return Out;
}

} // namespace Build
