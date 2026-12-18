#include "bases.h"
#include "cidcache.h"
#include "cidstore.h"

#include <filesystem>
#include <mutex>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace Build
{

namespace fs = std::filesystem;

struct Bases::Impl
{
    std::string Scratch, CacheDir, FlatCache;
    std::unique_ptr<cidstore::Store> S;
    std::map<std::string, std::string> Made;                 // CID -> its flat file
    std::mutex Mu;
};

Bases::Bases(std::string Scratch, std::string CacheDir, std::string FlatCache) : P(new Impl)
{
    P->Scratch = std::move(Scratch);
    P->CacheDir = std::move(CacheDir);
    P->FlatCache = std::move(FlatCache);
    std::error_code Ec;
    fs::create_directories(P->Scratch, Ec);
}

Bases::~Bases()
{
    std::error_code Ec;
    for (const auto &[C, F] : P->Made) fs::remove(F, Ec);
    delete P;
}

std::set<std::string> Bases::Prepare(const std::vector<std::string> &Packages, const std::set<std::string> &Need, std::string *Error)
{
    std::set<std::string> Missing;
    std::set<std::string> Rest;                             // what the flat cache does not hold already
    std::error_code Ec;
    for (const std::string &C : Need) if (P->FlatCache.empty() || !fs::exists(P->FlatCache + "/" + C, Ec)) Rest.insert(C);
    if (Rest.empty()) return Missing;
    std::vector<fs::path> Folders(Packages.begin(), Packages.end());
    const nlohmann::json R = CidCache::Recipes(Folders, Rest, P->CacheDir, Missing, true);
    std::map<std::string, cidstore::Recipe> Parsed;
    for (auto It = R.begin(); It != R.end(); ++It)
    {
        cidstore::Recipe X; std::string Err;
        if (!cidstore::ParseRecipe(It.value(), X, Err)) { if (Error) *Error = It.key() + ": " + Err; continue; }
        Parsed[It.key()] = std::move(X);
    }
    std::lock_guard<std::mutex> G(P->Mu);
    P->S = std::make_unique<cidstore::Store>(std::move(Parsed));
    return Missing;
}

std::string Bases::Flat(const std::string &Cid, std::string *Error)
{
    std::lock_guard<std::mutex> G(P->Mu);
    if (const auto It = P->Made.find(Cid); It != P->Made.end()) return It->second;
    if (!P->FlatCache.empty())
    {
        std::error_code Ec;
        const std::string C = P->FlatCache + "/" + Cid;
        if (fs::exists(C, Ec)) { fs::last_write_time(C, fs::file_time_type::clock::now(), Ec); return C; }   // (kept: recently used)
    }
    if (!P->S) { if (Error) *Error = "no recipes prepared"; return std::string(); }
    std::string Err;
    auto Src = P->S->get(Cid, Err);
    if (!Src) { if (Error) *Error = Cid + ": " + Err; return std::string(); }
    const std::string F = P->Scratch + "/" + Cid;
    const int Fd = ::open(F.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (Fd < 0) { if (Error) *Error = F + ": cannot be written"; return std::string(); }
    std::vector<char> Buf(8 << 20);
    bool Ok = true;
    for (uint64_t At = 0, N = Src->size(); Ok && At < N;)
    {
        const size_t K = static_cast<size_t>(std::min<uint64_t>(Buf.size(), N - At));
        if (!Src->preadAll(Buf.data(), K, At)) { Ok = false; break; }
        for (size_t W = 0; W < K;) { const ssize_t X = ::write(Fd, Buf.data() + W, K - W); if (X <= 0) { Ok = false; break; } W += static_cast<size_t>(X); }
        At += K;
    }
    ::close(Fd);
    if (!Ok) { std::error_code Ec; fs::remove(F, Ec); if (Error) *Error = Cid + ": its bytes do not read"; return std::string(); }
    P->Made[Cid] = F;
    return F;
}

} // namespace Build
