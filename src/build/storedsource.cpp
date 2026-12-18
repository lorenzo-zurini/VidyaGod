#include "storedsource.h"
#include "cidcache.h"
#include "cidstore.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <functional>
#include <set>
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
    // every FILES object in the node, in written order: the node's own first, then each subtree's as it comes
    int Sub = 0;
    std::function<void(const json &, int)> Walk = [&](const json &J, int In) {
        if (J.is_array()) { for (const auto &V : J) Walk(V, In); return; }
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
                    std::string A = F.key();
                    bool Same = false;
                    for (int K = std::max(In, 1); X->CidOf.count(A); ++K)
                    {
                        if (X->CidOf[A] == C) { Same = true; break; }       // (the same file again)
                        A = "%WHEN" + std::to_string(K) + "%/" + F.key();
                    }
                    if (Same) continue;
                    SourceEntry E;
                    E.Path = A; E.K = StateEntry::File; E.Size = static_cast<uint64_t>(V[0].get<int64_t>());
                    E.Exec = V.size() > 2 && V[2].is_string() && V[2].get<std::string>() == "755";
                    X->CidOf[A] = C;
                    X->Entries.push_back(std::move(E));
                }
            }
            else if (It.key() == "WHEN") Walk(It.value(), ++Sub);
            else if (It.value().is_object() || It.value().is_array()) Walk(It.value(), In);
        }
    };
    Walk(Node, 0);
    std::sort(X->Entries.begin(), X->Entries.end(), [](const SourceEntry &A, const SourceEntry &B) { return A.Path < B.Path; });
    // how the folders' storage makes each of them (the CID cache's recipes, the engine's own)
    std::set<std::string> Need;
    for (const auto &[A, C] : X->CidOf) Need.insert(C);
    if (Need.empty()) return X;
    // the first folder first (its own storage); what it does not make is looked for in all of them (an older copy of
    // the package, its original files), so a folder that is not needed is never indexed
    std::set<std::string> Missing;
    nlohmann::json R = CidCache::Recipes({ fs::path(Folders.empty() ? std::string() : Folders.front()) }, Need, CacheDir, Missing, true);
    if (!Missing.empty() && Folders.size() > 1)
    {
        std::vector<fs::path> Fo(Folders.begin(), Folders.end());
        std::set<std::string> Still;
        const nlohmann::json More = CidCache::Recipes(Fo, Missing, CacheDir, Still, true);
        for (auto It = More.begin(); It != More.end(); ++It) if (!R.contains(It.key())) R[It.key()] = It.value();
        Missing = std::move(Still);
    }
    if (!Missing.empty())
    {
        std::string Where;
        for (const auto &[A, C] : X->CidOf) if (Missing.count(C)) { Where = A + " (" + C + ")"; break; }
        if (Error) *Error = X->N + ": nothing in its package makes " + Where + (Missing.size() > 1 ? " and " + std::to_string(Missing.size() - 1) + " more" : "");
        return nullptr;
    }
    std::map<std::string, cidstore::Recipe> Parsed;
    for (auto It = R.begin(); It != R.end(); ++It)
    {
        cidstore::Recipe Y;
        std::string Err;
        if (!cidstore::ParseRecipe(It.value(), Y, Err)) { if (Error) *Error = X->N + ": " + It.key() + ": " + Err; return nullptr; }
        Parsed[It.key()] = std::move(Y);
    }
    X->S = std::make_unique<cidstore::Store>(std::move(Parsed));
    return X;
}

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

std::unique_ptr<Flat> StoredSource::Bytes(const SourceEntry &E, std::string *Error)
{
    const auto It = CidOf.find(E.Path);
    if (It == CidOf.end()) { if (Error) *Error = E.Path + ": not a file of " + N; return nullptr; }
    if (E.Size == 0) return std::make_unique<Flat>(nullptr, 0, -1, false);
    if (!S) { if (Error) *Error = N + ": no storage"; return nullptr; }
    std::string Err;
    auto Src = S->get(It->second, Err);
    if (!Src) { if (Error) *Error = E.Path + ": " + Err; return nullptr; }
    if (Src->size() != E.Size) { if (Error) *Error = E.Path + ": its storage makes " + std::to_string(Src->size()) + " bytes, the node says " + std::to_string(E.Size); return nullptr; }
    // read once into an unlinked scratch file, mapped (gone with the mapping)
    static std::atomic<uint64_t> Seq{ 0 };
    const std::string T = Scratch + "/f-" + std::to_string(::getpid()) + "-" + std::to_string(Seq.fetch_add(1));
    const int W = ::open(T.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (W < 0) { if (Error) *Error = T + ": cannot be written"; return nullptr; }
    ::unlink(T.c_str());
    std::vector<char> Buf(8 << 20);
    for (uint64_t At = 0; At < E.Size;)
    {
        const size_t K = static_cast<size_t>(std::min<uint64_t>(Buf.size(), E.Size - At));
        if (!Src->preadAll(Buf.data(), K, At)) { ::close(W); if (Error) *Error = E.Path + ": its bytes do not read"; return nullptr; }
        for (size_t D = 0; D < K;)
        {
            const ssize_t Y = ::write(W, Buf.data() + D, K - D);
            if (Y <= 0) { ::close(W); if (Error) *Error = Scratch + ": the disk is full or failing"; return nullptr; }
            D += static_cast<size_t>(Y);
        }
        At += K;
    }
    void *M = ::mmap(nullptr, E.Size, PROT_READ, MAP_SHARED, W, 0);
    if (M == MAP_FAILED) { ::close(W); if (Error) *Error = E.Path + ": cannot be mapped"; return nullptr; }
    auto F = std::make_unique<Flat>(static_cast<const unsigned char *>(M), E.Size, W, true);
    F->Copy = true;
    return F;
}

} // namespace Build
