// `VidyaGod coding …` — the coding algebra (MetaPackageFormat chapter 22): shipped bytes (a compressed stream, an
// archive) described as DATA, decoded into their content and a record of the decisions, and coded back bit-exact.
// What a packager runs to make a coded layer, and what anyone runs to check one: describe a format, mint a shipped
// file (refused unless it codes back byte for byte), verify or rebuild it through the read path the mount uses.
// The older hand-wired deflate layer (one stream, its decisions) is here too.
#include "command.h"
#include "cmdutil.h"
#include "bytesource.h"
#include "coding.h"
#include "viewmode.h"
#include "treelayer.h"
#include "vgdelta.h"
#include "memlimit.h"     // UsableMemory: the matcher budget
#include "ziplayer.h"
#include "zipscan.h"
#include "layerspec.h"
#include "lz4family.h"
#include "codedcache.h"
#include "apppaths.h"
#include "deflatelayer.h"
#include "pluginsource.h"
#include "cid.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <array>
#include <unordered_map>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <exception>
#include <queue>
#include <optional>
#include <mutex>
#include <thread>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <functional>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>

namespace
{
using json = nlohmann::ordered_json;
using namespace CmdUtil;

std::vector<uint8_t> Slurp(const std::string &P)
{
    std::ifstream F(P, std::ios::binary);
    if (!F) throw Command::BadArgs("cannot read " + P);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(F), {});
}
//Written beside its place and renamed over it once whole: a failed write leaves nothing half-written.
void Spit(const std::string &P, const uint8_t *B, size_t N)
{
    const std::string Tmp = P + ".part";
    {
        std::ofstream F(Tmp, std::ios::binary | std::ios::trunc);
        F.write(reinterpret_cast<const char *>(B), static_cast<std::streamsize>(N));
        F.close();
        if (!F) { std::remove(Tmp.c_str()); throw std::runtime_error("cannot write " + P); }
    }
    if (std::rename(Tmp.c_str(), P.c_str()) != 0) { std::remove(Tmp.c_str()); throw std::runtime_error("cannot write " + P); }
}
std::shared_ptr<ByteSource> Map(const std::string &P)
{
    auto M = std::make_shared<MmapByteSource>();
    if (!M->Map(P)) throw Command::BadArgs("cannot read " + P + " (missing or empty)");
    return M;
}
// ISA 10: --side files (repeatable): a description's side inputs 1.., in order (side 0 is the stream, or a view's content)
std::vector<std::shared_ptr<ByteSource>> SideFiles(const json &A)
{
    std::vector<std::shared_ptr<ByteSource>> O;
    for (const auto &P : PathList(A, "side")) O.push_back(Map(P));
    return O;
}
std::vector<coding::Side> SideSpans(const std::vector<std::shared_ptr<ByteSource>> &F)
{
    std::vector<coding::Side> O;
    for (const auto &S : F) { const auto M = std::static_pointer_cast<MmapByteSource>(S); O.push_back({ M->p, M->n }); }
    return O;
}
// a view's content: --content, and every --more after it, joined in order (a disc's tracks)
std::shared_ptr<ByteSource> ViewContent(const json &A)
{
    std::vector<std::shared_ptr<ByteSource>> Parts{ Map(Command::Str(A, "content")) };
    for (const auto &P : PathList(A, "more")) Parts.push_back(Map(P));
    return Parts.size() == 1 ? Parts[0] : std::make_shared<ConcatByteSource>(Parts);
}
coding::Description Described(const std::string &P)
{
    const auto B = Slurp(P);
    coding::Description D;
    std::string Err;
    if (!coding::Parse(B.data(), B.size(), D, Err)) throw std::runtime_error("the description " + P + ": " + Err);
    return D;
}

// ---- TREE (.vgtz) tools: a base's files, by path, as bytes (an archive's stored members, a view's files, one file)
// Bytes named in JSON: a path (the file), or {"kind": "file", "path"}, or {"kind": "delta", "path": the .vgdelta,
// "bases": [bytes…]} — what the delta rebuilds over its bases (back to back; none: a delta over nothing), read through
// it at random, never written out: a build of a chain is read through its deltas down to the root base.
std::shared_ptr<ByteSource> TreeBytes(const json &S)
{
    if (S.is_string()) return Map(S.get<std::string>());
    if (!S.is_object()) throw Command::BadArgs("bytes are a path or {kind: file|delta, …}");
    const std::string Kind = S.value("kind", std::string()), Path = S.value("path", std::string());
    if (Kind == "file") return Map(Path);
    if (Kind == "coded")
    {   //a container made again from its content and record: by a native plugin, or by a gen 9 description (vmdesc), its
        //content and side inputs bytes as these (a coded base over a delta, a delta over a coded base)
        const std::string Plugin = S.value("plugin", std::string("vmdesc")), Rec = S.value("record", std::string());
        if (Rec.empty() || !S.contains("content")) throw Command::BadArgs("coded bytes name their record and content");
        auto Content = TreeBytes(S["content"]);
        std::vector<std::shared_ptr<ByteSource>> Sides;
        for (const auto &X : S.value("sides", json::array())) Sides.push_back(TreeBytes(X));
        std::string Err;
        std::shared_ptr<ByteSource> Out;
        if (Plugin == "vmdesc")
        {
            const std::string DescPath = S.value("description", std::string());
            if (DescPath.empty()) throw Command::BadArgs("vmdesc coded bytes name their description file");
            std::ifstream In(DescPath, std::ios::binary);
            if (!In) throw Command::BadArgs("cannot read " + DescPath);
            const std::string Text((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
            coding::Description D;
            if (!coding::Read(Text, D, Err)) throw std::runtime_error("the description " + DescPath + " does not read: " + Err);
            Out = coding::CodedByteSource::Create(std::make_shared<MemByteSource>(coding::Serialize(D)), Map(Rec), Content,
                                                  S.value("size", uint64_t(0)), Err, Sides);
        }
        else
        {
            const vg_plugin *P = plugins::Find(Plugin, S.value("version", 1u));
            if (!P) throw Command::BadArgs("this build has no plugin " + Plugin + " " + std::to_string(S.value("version", 1u)));
            if (Sides.size() != P->nsides) throw Command::BadArgs(Plugin + " reads " + std::to_string(P->nsides) + " side input(s); the bytes name " + std::to_string(Sides.size()));
            Out = plugins::CodedSource(*P, Content, Map(Rec), Err, Sides);
        }
        if (!Out) throw std::runtime_error("the coded bytes over " + Rec + " do not read: " + Err);
        return Out;
    }
    if (Kind != "delta") throw Command::BadArgs("bytes of kind '" + Kind + "' (file, delta or coded)");
    std::vector<std::shared_ptr<ByteSource>> Parts;
    for (const auto &B : S.value("bases", json::array())) Parts.push_back(TreeBytes(B));
    std::shared_ptr<ByteSource> Base = Parts.size() == 1 ? Parts.front() : std::make_shared<ConcatByteSource>(Parts);
    std::string Err;
    auto D = vgdelta::DeltaByteSource::Create(Map(Path), Base, Err);
    if (!D) throw std::runtime_error("the delta " + Path + " does not read over its bases: " + Err);
    return D;
}
struct TreeBaseFiles
{
    std::vector<std::pair<std::string, std::shared_ptr<ByteSource>>> files;   // path → bytes ("" a single file itself)
};
TreeBaseFiles LoadTreeBase(const json &B)
{
    TreeBaseFiles Out;
    const std::string Kind = B.value("kind", std::string()), Path = B.value("path", std::string());
    //a file's or a zip's bytes: its path, or "bytes" (TreeBytes: a delta's rebuild, read through it)
    const auto Own = [&]() { return B.contains("bytes") ? TreeBytes(B["bytes"]) : Map(Path); };
    if (Kind == "file") { Out.files.push_back({ std::string(), Own() }); return Out; }
    if (Kind == "zip")
    {
        auto Src = Own();
        auto Z = BuildZipIndex(Src, Path);
        if (!Z) throw std::runtime_error("the base " + Path + " is not a zip");
        for (const auto &[Name, E] : Z->byName)
        {
            if (E.isDir || E.symlink) continue;
            if (!E.stored) { std::fprintf(stderr, "tree make: the base %s's %s is compressed: no file is read from it\n", Path.c_str(), Name.c_str()); continue; }
            const uint64_t D = ZipDataOffset(*Z, E);
            if (D != UINT64_MAX) Out.files.push_back({ Name, std::make_shared<SliceByteSource>(Src, D, E.size) });
        }
        std::sort(Out.files.begin(), Out.files.end(), [](const auto &a, const auto &b) { return a.first < b.first; });   // one order, every run
        return Out;
    }
    if (Kind == "view")
    {
        //its content: bytes, or a list of them joined in order (a disc's tracks)
        std::shared_ptr<ByteSource> C;
        if (B.contains("content") && B["content"].is_array()) {
            std::vector<std::shared_ptr<ByteSource>> Parts; for (const auto &X : B["content"]) Parts.push_back(TreeBytes(X));
            if (Parts.empty()) throw Command::BadArgs("a view base's content list is empty");
            C = Parts.size() == 1 ? Parts[0] : std::make_shared<ConcatByteSource>(Parts);
        } else C = TreeBytes(B.contains("content") ? B["content"] : json(std::string()));
        const auto L = Slurp(Path);
        std::vector<coding::ViewEntry> V; std::string Err;
        if (!coding::ReadViewListing(std::string(L.begin(), L.end()), V, Err, C->size())) throw std::runtime_error("the view " + Path + ": " + Err);
        for (const auto &E : V)
        {
            if (E.dir) continue;
            Out.files.push_back({ E.path, coding::ViewFileBytes(E, C) });
        }
        return Out;
    }
    if (Kind == "tree")
    {   //a tree's files, each read through the tree's own bases (a later build's tree over its predecessor's: a chain)
        std::vector<TreeBaseFiles> Under;
        for (const auto &U : B.value("bases", json::array())) Under.push_back(LoadTreeBase(U));
        vgtree::Opened Tr; std::string Err;
        if (!vgtree::OpenTree(Map(Path), Tr, Err)) throw std::runtime_error("the base tree " + Path + ": " + Err);
        if (Tr.table.bases.size() != Under.size()) throw Command::BadArgs("the base tree " + Path + " reads " + std::to_string(Tr.table.bases.size()) + " base(s); its \"bases\" give " + std::to_string(Under.size()));
        std::vector<std::map<std::string, std::shared_ptr<ByteSource>>> By(Under.size());
        for (size_t i = 0; i < Under.size(); ++i) for (auto &F : Under[i].files) By[i].emplace(F.first, F.second);
        const auto BaseFile = [&](uint32_t i, const std::string &P) -> std::shared_ptr<ByteSource> {
            if (i >= By.size()) return nullptr;
            const auto It = By[i].find(P);
            return It == By[i].end() ? nullptr : It->second; };
        for (const auto &E : Tr.table.entries)
        {
            if (E.kind != vgtree::Entry::File) continue;
            auto Src = vgtree::EntryBytes(E, BaseFile, Tr, Err);
            if (!Src) throw std::runtime_error("the base tree " + Path + "'s " + E.path + ": " + Err);
            Out.files.push_back({ E.path, std::move(Src) });
        }
        return Out;
    }
    throw Command::BadArgs("a base's kind is file, zip, view or tree (got '" + Kind + "')");
}
// A file read when asked, its descriptor open only for that read: an install of a hundred thousand files holds none.
struct LazyFile : ByteSource
{
    std::string path; uint64_t n = 0;
    LazyFile(std::string P, uint64_t N) : path(std::move(P)), n(N) {}
    ssize_t pread(void *buf, size_t len, uint64_t off) override
    {
        if (off >= n) return 0;
        std::FILE *F = std::fopen(path.c_str(), "rb");
        if (!F) return -1;
        const size_t want = (size_t)std::min<uint64_t>(len, n - off);
        const ssize_t got = fseeko(F, (off_t)off, SEEK_SET) == 0 ? (ssize_t)std::fread(buf, 1, want, F) : -1;
        std::fclose(F);
        return got;
    }
    uint64_t size() const override { return n; }
};
// Scratch removed however the call ends.
struct Scratch { std::vector<std::string> paths; ~Scratch() { for (const auto &P : paths) std::remove(P.c_str()); } };
uint64_t HashOf(ByteSource &S)
{
    std::vector<uint8_t> B(4u << 20);
    uint64_t H = 1469598103934665603ull;
    for (uint64_t O = 0; O < S.size(); O += B.size())
    {
        const size_t N = (size_t)std::min<uint64_t>(B.size(), S.size() - O);
        if (!S.preadAll(B.data(), N, O)) throw std::runtime_error("a base file does not read");
        for (size_t i = 0; i < N; ++i) { H ^= B[i]; H *= 1099511628211ull; }
    }
    return H;
}
bool SameBytes(ByteSource &A, ByteSource &B)
{
    if (A.size() != B.size()) return false;
    std::vector<uint8_t> X(4u << 20), Y(4u << 20);
    for (uint64_t O = 0; O < A.size(); O += X.size())
    {
        const size_t N = (size_t)std::min<uint64_t>(X.size(), A.size() - O);
        if (!A.preadAll(X.data(), N, O) || !B.preadAll(Y.data(), N, O) || std::memcmp(X.data(), Y.data(), N)) return false;
    }
    return true;
}
std::vector<uint8_t> AllOf(ByteSource &S)
{
    std::vector<uint8_t> B((size_t)S.size());
    if (!S.preadAll(B.data(), B.size(), 0)) throw std::runtime_error("a file does not read");
    return B;
}
// Content-defined chunks of a file (a gear rolling hash: cut where the hash's low 12 bits are zero, every chunk 1 to
// 16 KiB, about 4 KiB on average), each as (64-bit hash of its bytes, its length): data moved inside or between files
// cuts at the same places, so a chunk found in two files is the same bytes, wherever they sit. A chunk whose bytes are
// all one value (padding: a long run of one byte is cut into identical chunks) has kOneValue set in its length: any two
// padded files would share those, so they match nothing (they still count in a file's length and whole-file hash).
constexpr uint32_t kOneValue = 1u << 31;
inline uint32_t ChunkLen(uint32_t L) { return L & ~kOneValue; }
std::vector<std::pair<uint64_t, uint32_t>> ChunksOf(ByteSource &S)
{
    static const auto Gear = [] { std::array<uint64_t, 256> G{}; uint64_t X = 0x9E3779B97F4A7C15ull; for (auto &g : G) { X ^= X << 13; X ^= X >> 7; X ^= X << 17; g = X; } return G; }();
    std::vector<std::pair<uint64_t, uint32_t>> Out;
    std::vector<uint8_t> B(8u << 20);
    uint64_t H = 0, Fh = 1469598103934665603ull; uint32_t Len = 0;
    uint8_t First = 0; bool One = true;                                // (the chunk's first byte; every byte of it that one)
    for (uint64_t At = 0; At < S.size(); At += B.size())
    {
        const size_t N = (size_t)std::min<uint64_t>(B.size(), S.size() - At);
        if (!S.preadAll(B.data(), N, At)) throw std::runtime_error("a file does not read");
        for (size_t i = 0; i < N; ++i)
        {
            const uint8_t c = B[i];
            if (!Len) First = c, One = true; else One &= c == First;
            H = (H << 1) + Gear[c]; Fh = (Fh ^ c) * 1099511628211ull; ++Len;
            if ((Len >= 1024 && (H & 0xFFF) == 0) || Len >= 16384) { Out.push_back({ Fh ^ Len, Len | (One ? kOneValue : 0) }); H = 0; Fh = 1469598103934665603ull; Len = 0; }
        }
    }
    if (Len) Out.push_back({ Fh ^ Len, Len | (One ? kOneValue : 0) });
    return Out;
}
// A byte source as flat memory for the streaming delta matcher, without loading it: a mapped file (or a slice of one,
// a zip's stored member) where it lies, else spilled once to a scratch file in the work folder (the SSD) and mapped.
// The scratch file is unlinked as soon as it is mapped; Keep holds what keeps the memory valid.
struct Flat { const uint8_t *P = nullptr; size_t N = 0; std::shared_ptr<void> Keep; };
Flat FlatOf(const std::shared_ptr<ByteSource> &S, const std::string &Work, const std::string &Tag)
{
    Flat F; F.N = (size_t)S->size();
    if (auto M = std::dynamic_pointer_cast<MmapByteSource>(S); M && M->p && M->n == S->size()) { F.P = M->p; F.Keep = M; return F; }
    if (auto Sl = std::dynamic_pointer_cast<SliceByteSource>(S))
        if (auto M = std::dynamic_pointer_cast<MmapByteSource>(Sl->src); M && M->p && Sl->off + Sl->len <= M->n) { F.P = M->p + Sl->off; F.Keep = M; return F; }
    const std::string Path = Work + "/.spill-" + Tag;
    {
        std::FILE *O = std::fopen(Path.c_str(), "wb");
        if (!O) throw std::runtime_error("cannot write " + Path);
        std::vector<uint8_t> B(8u << 20);
        for (uint64_t At = 0; At < S->size(); At += B.size())
        {
            const size_t K = (size_t)std::min<uint64_t>(B.size(), S->size() - At);
            if (!S->preadAll(B.data(), K, At) || std::fwrite(B.data(), 1, K, O) != K) { std::fclose(O); std::remove(Path.c_str()); throw std::runtime_error("cannot spill a file to " + Path); }
        }
        if (std::fclose(O) != 0) { std::remove(Path.c_str()); throw std::runtime_error("cannot write " + Path); }
    }
    auto M = std::make_shared<MmapByteSource>();
    const bool Ok = M->Map(Path);
    std::remove(Path.c_str());                                         // (mapped: its bytes stay until unmapped)
    if (!Ok) throw std::runtime_error("cannot map " + Path);
    F.P = M->p; F.Keep = M;
    return F;
}
double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// How many threads a tree command runs: --threads, else one for every core.
// Whether a file lies on a spinning disk: its mount (the longest mount point above it in /proc/self/mountinfo) is a block
// device whose queue says rotational (a partition's disk asked through its parent). A FUSE mount, tmpfs, or anything
// not answering says no: what is not known to seek is read in parallel.
bool OnSpinningDisk(const std::string &P)
{
    std::error_code Ec;
    const std::string R = std::filesystem::weakly_canonical(P, Ec).string();
    if (Ec || R.empty()) return false;
    const auto Unescape = [](const std::string &X) {                    // (mountinfo writes ' ' as \040 and so on)
        std::string O;
        for (size_t I = 0; I < X.size(); ++I)
            if (X[I] == '\\' && I + 3 < X.size() && std::isdigit((unsigned char)X[I + 1])) { O += (char)std::stoi(X.substr(I + 1, 3), nullptr, 8); I += 3; }
            else O += X[I];
        return O; };
    std::ifstream M("/proc/self/mountinfo");
    std::string L, Src; size_t Best = 0; bool Found = false;
    while (std::getline(M, L))
    {
        std::istringstream S(L); std::string Id, Parent, Dev, Root, Mp;
        if (!(S >> Id >> Parent >> Dev >> Root >> Mp)) continue;
        Mp = Unescape(Mp);
        const bool Under = R == Mp || Mp == "/" || (R.size() > Mp.size() && R.compare(0, Mp.size(), Mp) == 0 && R[Mp.size()] == '/');
        if (!Under || (Found && Mp.size() < Best)) continue;
        const size_t Dash = L.find(" - ");
        if (Dash == std::string::npos) continue;
        std::istringstream T(L.substr(Dash + 3)); std::string Type, Source;
        T >> Type >> Source;
        Best = Mp.size(); Src = Unescape(Source); Found = true;
    }
    if (!Found || Src.rfind("/dev/", 0) != 0) return false;
    const std::string Name = std::filesystem::path(std::filesystem::weakly_canonical(Src, Ec)).filename().string();
    if (Ec || Name.empty()) return false;
    const auto Sys = std::filesystem::canonical("/sys/class/block/" + Name, Ec);
    if (Ec) return false;
    for (const auto &D : { Sys, Sys.parent_path() })
    {
        std::ifstream Q(D / "queue" / "rotational"); int V = -1;
        if (Q >> V) return V == 1;
    }
    return false;
}

// Every file a command's inputs name: its --target, and each path in its --bases and --target-bytes JSON (a delta's
// files, a coded record, a description), there or anywhere inside.
std::vector<std::string> InputFiles(const json &A)
{
    std::vector<std::string> Out;
    std::error_code Ec;
    const std::function<void(const json &)> Walk = [&](const json &J) {
        if (J.is_string()) { const std::string X = J.get<std::string>(); if (!X.empty() && X[0] == '/' && std::filesystem::is_regular_file(X, Ec)) Out.push_back(X); }
        else if (J.is_array() || J.is_object()) for (const auto &E : J) Walk(E); };
    for (const char *K : { "bases", "target-bytes" })
        if (A.contains(K)) { try { Walk(json::parse(Slurp(Command::Str(A, K)))); } catch (const std::exception &) {} }
    if (A.contains("target")) { const std::string T = Command::Str(A, "target"); if (std::filesystem::is_regular_file(T, Ec)) Out.push_back(T); }
    return Out;
}

// The threads a tree command runs on: --threads, else every core; ONE when any file it reads lies on a spinning disk,
// whatever --threads says (parallel readers on one disk only add seeks: two jobs at eight threads each held a hard
// disk at sixty reads in flight for 100 MB/s together, starving everything else). Copy the inputs to the SSD first.
unsigned ThreadsOf(const json &A)
{
    const long long N = Command::Int(A, "threads", 0);
    const unsigned Want = N > 0 ? (unsigned)std::min<long long>(N, 1024) : std::max(1u, std::thread::hardware_concurrency());
    if (Want == 1) return 1;
    for (const std::string &F : InputFiles(A))
        if (OnSpinningDisk(F))
        {
            std::fprintf(stderr, "tree: %s lies on a spinning disk: one thread, not %u (copy the inputs to the SSD to use them all)\n", F.c_str(), Want);
            return 1;
        }
    return Want;
}
// Fn(i, w) for every i below N, on Threads threads (w: which one, below Threads), taken in the order Order gives (none:
// 0, 1, 2, …). The first failure stops the others taking more, and is thrown again once all have stopped.
void ForEach(size_t N, unsigned Threads, const std::function<void(size_t, unsigned)> &Fn, const std::vector<size_t> *Order = nullptr)
{
    std::atomic<size_t> Next{ 0 };
    std::atomic<bool> Stop{ false };
    std::mutex Mu; size_t ErrAt = SIZE_MAX; std::exception_ptr Err;
    const auto Run = [&](unsigned W) {
        for (size_t K; !Stop && (K = Next++) < N;)
        {
            const size_t I = Order ? (*Order)[K] : K;
            try { Fn(I, W); }
            catch (...) { std::lock_guard<std::mutex> G(Mu); if (I < ErrAt) { ErrAt = I; Err = std::current_exception(); } Stop = true; }
        }
    };
    std::vector<std::thread> Th;
    for (unsigned k = 1; k < std::min<size_t>(Threads, N); ++k) Th.emplace_back(Run, k);
    Run(0);
    for (auto &T : Th) T.join();
    if (Err) std::rethrow_exception(Err);
}
// The order to take work in: the biggest first, so the last one to finish is a small one (ties in their own order).
std::vector<size_t> BiggestFirst(const std::vector<uint64_t> &Sizes)
{
    std::vector<size_t> O(Sizes.size());
    for (size_t i = 0; i < O.size(); ++i) O[i] = i;
    std::stable_sort(O.begin(), O.end(), [&](size_t a, size_t b) { return Sizes[a] > Sizes[b]; });
    return O;
}
// The delta matcher's one big allocation is its base index (8 bytes a slot at 2/3 load for every 256 bytes of base:
// about a twentieth of the base). Matchers run side by side only while their indexes fit this together (a sixteenth
// of the memory the process may use: the machine's, or its cgroup's, UsableMemory); one bigger than all of it runs alone.
struct MatcherBudget
{
    std::mutex Mu; std::condition_variable Cv; uint64_t Free, Total;
    MatcherBudget() { const uint64_t M = UsableMemory(); Total = Free = std::max<uint64_t>(256ull << 20, (M ? M : 8ull << 30) / 16); }
    struct Held
    {
        MatcherBudget &B; uint64_t W;
        Held(MatcherBudget &B2, uint64_t W2) : B(B2), W(W2) {}
        Held(const Held &) = delete;
        ~Held() { { std::lock_guard<std::mutex> G(B.Mu); B.Free += W; } B.Cv.notify_all(); }
    };
    Held Take(uint64_t BaseBytes)
    {
        const uint64_t W = std::min(Total, BaseBytes / 20 + 1);
        std::unique_lock<std::mutex> L(Mu);
        Cv.wait(L, [&] { return Free >= W; });
        Free -= W;
        return Held(*this, W);
    }
};
// This process's tag for scratch names: two runs sharing a work folder never share a scratch file.
const std::string &Pid() { static const std::string P = std::to_string((long long)getpid()); return P; }
// A descriptor closed however the call ends.
struct FdCloser { int Fd; ~FdCloser() { if (Fd >= 0) ::close(Fd); } };
// N bytes written at At of an open file (threads writing their own ranges of one file at once).
void PutAt(int Fd, uint64_t At, const void *P, size_t N, const std::string &What)
{
    const char *C = static_cast<const char *>(P);
    while (N)
    {
        const ssize_t W = ::pwrite(Fd, C, std::min<size_t>(N, 1u << 30), (off_t)At);
        if (W <= 0) throw std::runtime_error("cannot write " + What);
        C += W; N -= (size_t)W; At += (uint64_t)W;
    }
}
// A folder's file mapped for the work on it (one mapping while its thread reads it, not one for every file at once);
// any other bytes as they are.
std::shared_ptr<ByteSource> Opened(const std::shared_ptr<ByteSource> &S)
{
    if (const auto L = std::dynamic_pointer_cast<LazyFile>(S); L && L->n) { auto M = Map(L->path); if (M->size() != L->n) throw std::runtime_error(L->path + " changed size"); return M; }
    return S;
}
// tree similar's chunk index: a chunk's hash and the base file holding it, 12 bytes on the SSD, sorted by both.
#pragma pack(push, 1)
struct ChunkRec { uint64_t h; uint32_t b; };
#pragma pack(pop)
static_assert(sizeof(ChunkRec) == 12, "a chunk record is 12 bytes");
bool ChunkRecLess(const ChunkRec &X, const ChunkRec &Y) { return X.h != Y.h ? X.h < Y.h : X.b < Y.b; }

// n zero bytes, held as none.
struct ZerosSource : ByteSource {
    uint64_t n;
    explicit ZerosSource(uint64_t N) : n(N) {}
    ssize_t pread(void *B, size_t N, uint64_t Off) override { if (Off >= n) return 0; const size_t K = (size_t)std::min<uint64_t>(N, n - Off); std::memset(B, 0, K); return (ssize_t)K; }
    uint64_t size() const override { return n; }
};
// The CID of a file's bytes, read front to back.
std::string CidOfBytes(ByteSource &S)
{
    uint64_t At = 0;
    const std::string C = Cid::OfContent([&](char *B, size_t N) {
        const size_t K = (size_t)std::min<uint64_t>(N, S.size() - At);
        if (K && !S.preadAll(B, K, At)) throw std::runtime_error("a file does not read");
        At += K; return K; });
    return C;
}
// A file's members by the listing plugin that recognises it (one whose members are ranges of the file: ISO 9660,
// XDVDFS), its newest version that lists it; none when no such plugin does. Each member: its ranges of the file.
std::vector<std::vector<vg_extent>> ListedMembers(ByteSource &F, std::string *Which = nullptr)
{
    vg_reader R{ &F, F.size(), [](void *C, uint64_t At, void *B, size_t N) { return static_cast<ByteSource *>(C)->preadAll(B, N, At) ? VG_OK : VG_ERR; } };
    const vg_plugin *Best = nullptr;
    for (const vg_plugin *const *P = vg_plugins; *P; ++P)
        if (!(*P)->decode && !(*P)->nsides && (*P)->recognise(&R) == 1 && (!Best || (std::strcmp(Best->name, (*P)->name) == 0 && (*P)->version > Best->version) || !Best)) Best = *P;
    std::vector<std::vector<vg_extent>> Out;
    if (!Best) return Out;
    std::vector<plugins::Member> Ms; std::string Err;
    if (!plugins::List(*Best, F, Ms, Err)) return Out;
    if (Which) *Which = std::string(Best->name) + " " + std::to_string(Best->version);
    for (auto &M : Ms) if (M.kind == VG_FILE && M.where == VG_IN_CONTAINER && M.size) Out.push_back(std::move(M.extents));
    return Out;
}

// Read Src front to back in 8 MiB pieces (asking ahead first, as a layer above would), comparing with Want or writing to
// Out; the read path the mount uses. Returns the seconds it took.
double ReadThrough(ByteSource &Src, const uint8_t *Want, std::FILE *Out)
{
    std::vector<uint8_t> B(8u << 20);
    const double T0 = Now();
    for (uint64_t O = 0; O < Src.size(); O += B.size())
    {
        const size_t N = static_cast<size_t>(std::min<uint64_t>(B.size(), Src.size() - O));
        Src.prefetch(O + N, std::min<uint64_t>(B.size(), Src.size() - std::min(Src.size(), O + N)));
        if (!Src.preadAll(B.data(), N, O)) {
            const auto *C = dynamic_cast<coding::CodedByteSource *>(&Src);
            throw std::runtime_error("read failed at " + std::to_string(O) + (C && !C->lastError().empty() ? ": " + C->lastError() : std::string()));
        }
        if (Want && std::memcmp(B.data(), Want + O, N)) throw std::runtime_error("DIFFERENT in [" + std::to_string(O) + ", " + std::to_string(O + N) + ")");
        if (Out && std::fwrite(B.data(), 1, N, Out) != N) throw std::runtime_error("cannot write");
    }
    return Now() - T0;
}
}

VG_COMMANDS
{
    using Command::Type;
    using Command::Needs;
    using Command::Pos;
    using Command::Opt;
    using Command::Flag;
    using Command::AsPath;
    Command::RegisterGroup("coding", "the coding algebra: check a description, mint a shipped file into content + record, verify it back");

    Command::Register({
        "coding check", "read and validate a description (alone, or the one a node's CODED layers carry); write its canonical text",
        "A description is data a CODED layer carries inline (MetaPackageFormat 04, 22.16): readable JSON, one instruction a string. It is checked "
        "as a package's would be (every op, register, table and label in bounds; nothing newer than this build's "
        "instruction set). --out: its canonical text (the same names; values laid out one canonical way).",
        { AsPath(Pos("description", "a description JSON, or a node whose CODED layers carry one")), AsPath(Opt("out", "the canonical text to write")) },
        { "coding check ~/x/BSA105.json", "coding check ~/x/inno.json --out ~/x/inno.canonical.json" },
        { "coding::Read", "coding::Print", "coding::Validate" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const auto B = Slurp(Command::Str(A, "description"));
            coding::Description D; coding::TextNames N; std::string Err, Text;
            if (!coding::Read(std::string(B.begin(), B.end()), D, Err, &N) || !coding::Print(D, Text, Err, &N))
                throw std::runtime_error("the description " + Command::Str(A, "description") + ": " + Err);
            if (const std::string O = Command::Str(A, "out", ""); !O.empty()) Spit(O, reinterpret_cast<const uint8_t *>(Text.data()), Text.size());
            return json{{"name", D.name}, {"isa", D.isa}, {"instructions", D.ops.size()}, {"values", D.ex.size()},
                        {"family", coding::UsesPrediction(D)}, {"canonical", Text == std::string(B.begin(), B.end())}};
        }, {} });

    Command::RegisterGroup("view", "VIEW descriptions (ISA 10): the file table a description reads out of a disc image or archive");
    Command::Register({
        "view ls", "run a VIEW description over a content and list the files in it (the canonical .vgview listing)",
        "A VIEW (MetaPackageFormat 22.17) is data: run over a content (a disc image, an archive), it lists the folders and "
        "files in it, each file's bytes as ranges of the content. The run is bounded (entries, names, fuel) and refused for "
        "anything a view may not list. --out: the listing to write (its CID is the VIEW layer's identity).",
        { AsPath(Pos("description", "a VIEW description JSON")), AsPath(Pos("content", "the content it reads")), AsPath(Opt("out", "the .vgview listing to write")), AsPath(Opt("more", "more content joined after it, in order (again for each: --more track2.bin --more track3.bin)")), AsPath(Opt("side", "a side input the description reads (again for each more, in order: --side a --side b)")) },
        { "view ls 'ISO9660 view v1.json' disc.iso --out disc.vgview" },
        { "coding::RunView", "coding::ViewListing", "coding::DecodeViewName", "coding::GoodViewPath", "coding::PrintablePath",
          "coding::ValidUtf8Text", "coding::ViewEntry::size" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const auto B = Slurp(Command::Str(A, "description"));
            coding::Description D; std::string Err;
            if (!coding::Read(std::string(B.begin(), B.end()), D, Err)) throw std::runtime_error("the description: " + Err);
            const auto C = ViewContent(A);
            std::vector<coding::ViewEntry> V;
            const double T0 = Now();
            if (!coding::RunView(D, *C, V, Err, 1ull << 32, SideFiles(A))) throw std::runtime_error("the view: " + Err);
            const std::string L = coding::ViewListing(V);
            if (const std::string O = Command::Str(A, "out", ""); !O.empty()) Spit(O, reinterpret_cast<const uint8_t *>(L.data()), L.size());
            uint64_t Files = 0, Bytes = 0;
            for (const auto &E : V) if (!E.dir) { ++Files; Bytes += E.size(); }
            return json{{"name", D.name}, {"entries", V.size()}, {"files", Files}, {"folders", V.size() - Files}, {"bytes", Bytes},
                        {"content", C->size()}, {"listing_bytes", L.size()}, {"seconds", Now() - T0}};
        }, {} });
    Command::Register({
        "view verify", "check a stored .vgview listing: well formed, and what its description lists over its content",
        "Reads the listing as a mount would (refusing anything a listing may not hold), then runs the description over the "
        "content and compares byte for byte.",
        { AsPath(Pos("description", "the VIEW description JSON")), AsPath(Pos("content", "the content it reads")), AsPath(Pos("listing", "the .vgview listing")), AsPath(Opt("more", "more content joined after it, in order (again for each: --more track2.bin --more track3.bin)")), AsPath(Opt("side", "a side input the description reads (again for each more, in order: --side a --side b)")) },
        { "view verify 'ISO9660 view v1.json' disc.iso disc.vgview" },
        { "coding::ReadViewListing" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const auto B = Slurp(Command::Str(A, "description")), Ls = Slurp(Command::Str(A, "listing"));
            coding::Description D; std::string Err;
            if (!coding::Read(std::string(B.begin(), B.end()), D, Err)) throw std::runtime_error("the description: " + Err);
            const auto C = ViewContent(A);
            std::vector<coding::ViewEntry> Stored, V;
            if (!coding::ReadViewListing(std::string(Ls.begin(), Ls.end()), Stored, Err, C->size())) throw std::runtime_error("the listing: " + Err);
            if (!coding::RunView(D, *C, V, Err, 1ull << 32, SideFiles(A))) throw std::runtime_error("the view: " + Err);
            const bool Same = coding::ViewListing(V) == std::string(Ls.begin(), Ls.end());
            if (!Same) throw std::runtime_error("the listing is NOT what the description lists over this content");
            return json{{"entries", Stored.size()}, {"identical", true}};
        }, {} });

    Command::Register({
        "view cat", "write one file of a .vgview listing over its content: its parts in order (content ranges, the bytes the view wrote)",
        "Reads the listing as a mount would and writes the named file's bytes to --out (a cue sheet a disc view writes, a "
        "track, any listed file). The listing is not checked against a run: `view verify` does that.",
        { AsPath(Pos("content", "the content it reads")), AsPath(Pos("listing", "the .vgview listing")), Pos("path", "the listed file"),
          AsPath(Opt("out", "where to write its bytes")), AsPath(Opt("more", "more content joined after it, in order (again for each: --more track2.bin --more track3.bin)")) },
        { "view cat disc.bin disc.vgview 'disc.cue' --more track2.bin --out disc.cue" },
        { "coding::ViewFileBytes", "coding::ViewEntry::written" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const auto Ls = Slurp(Command::Str(A, "listing"));
            const auto C = ViewContent(A);
            std::vector<coding::ViewEntry> V; std::string Err;
            if (!coding::ReadViewListing(std::string(Ls.begin(), Ls.end()), V, Err, C->size())) throw std::runtime_error("the listing: " + Err);
            const std::string Want = Command::Str(A, "path");
            for (const auto &E : V) {
                if (E.path != Want) continue;
                if (E.dir) throw Command::BadArgs("'" + Want + "' is a folder");
                const auto F = coding::ViewFileBytes(E, C);
                std::vector<uint8_t> B((size_t)F->size());
                if (!B.empty() && !F->preadAll(B.data(), B.size(), 0)) throw std::runtime_error("its bytes did not read");
                const std::string O = Command::Str(A, "out", "");
                if (O.empty()) throw Command::BadArgs("--out: where to write its bytes");
                Spit(O, B.data(), B.size());
                uint64_t W = 0; for (size_t i = 0; i < E.extents.size(); ++i) if (E.written(i)) W += E.extents[i].second;
                return json{{"path", Want}, {"bytes", B.size()}, {"written", W}, {"parts", E.extents.size()}};
            }
            throw Command::BadArgs("the listing has no '" + Want + "'");
        }, {} });

    Command::RegisterGroup("tree", "TREE (.vgtz): an install as files over the bytes of its bases (views, archives, files), readable: a zip of TREE.txt, patches and adds");
    Command::Register({
        "tree make", "make a .vgtz: the target install's files read from its bases where they are found, the rest added",
        "--bases: a JSON list, in BASE_SOURCES order: {\"cid\", \"kind\": \"view\"|\"zip\"|\"file\"|\"tree\", \"path\", \"content\" (a view's), \"bases\" (a tree's own, as these)}; a zip's or file's "
        "\"bytes\", and a view's \"content\", may be {\"kind\": \"delta\", \"path\": a .vgdelta, \"bases\": [bytes…]}: read through the delta, never rebuilt; "
        "or {\"kind\": \"coded\", \"plugin\": an encoding (or \"vmdesc\" with \"description\": its file, and \"size\"), \"version\", \"record\", \"content\": bytes, \"sides\": [bytes…]}: made again by its plugin as read. "
        "Each target file is matched whole against every base file (BASE); else against the base file of its own path, of its path below its first folder, or of its name (by the streaming matcher, both files mapped where they lie or spilled once to --work, never loaded whole) "
        "(DELTA: the copy runs the delta matcher finds, the rest added); else ADD. --target: the install, a folder or a STORE zip; or --target-bytes: a JSON file of its bytes (a delta chain, as above). "
        "Files are matched --threads at a time (default: every core); the tree is the same, byte for byte, whatever the count. "
        "The tree is verified file by file against the target before it is named. --work: scratch (the SSD).",
        { AsPath(Pos("tree", "the .vgtz to write")), AsPath(Opt("target", "the install: a folder or a STORE zip")), AsPath(Opt("target-bytes", "the install zip's bytes as JSON (a delta over its bases)")), AsPath(Opt("bases", "the bases JSON")),
          AsPath(Opt("work", "scratch folder (default: beside the tree)")), Opt("threads", "how many files at a time (default: every core)", Type::Int) },
        { "tree make install.vgtz --target install.zip --bases bases.json --work ~/.fastwork/m2/x" },
        { "TreeBytes", "LoadTreeBase", "vgtree::WriteTree", "vgtree::TableText", "vgtree::ReadTable", "vgtree::OpenTree", "vgtree::EntryBytes", "vgtree::InsideLink", "vgtree::PatchInfo", "vgtree::SeekableZstdTo", "vgtree::Lazily", "vgtree::MakePatch", "vgtree::ApplyPatch", "vgtree::TextEncoding", "vgtree::SeekableZstd", "vgtree::SeekableZstdSource",
          "SliceByteSource::pread", "SliceByteSource::prefetch", "SliceByteSource::size" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const double T0 = Now();
            const unsigned Threads = ThreadsOf(A);
            const std::string Out = Command::Str(A, "tree");
            const auto BJ = json::parse(Slurp(Command::Str(A, "bases")));
            if (!BJ.is_array()) throw Command::BadArgs("--bases is a JSON list");
            vgtree::Table T;
            std::vector<TreeBaseFiles> Bases;
            for (const auto &B : BJ) { T.bases.push_back(B.value("cid", std::string())); Bases.push_back(LoadTreeBase(B)); }
            //every base file by (size, hash); by path; by name
            std::map<std::pair<uint64_t, uint64_t>, std::vector<std::pair<uint32_t, size_t>>> ByHash;
            std::map<std::string, std::vector<std::pair<uint32_t, size_t>>> ByPath, ByTail, ByName;
            //a path with its first folder dropped (a release that renames its root folder, wine-mono-7.4.0/… then
            //wine-mono-8.1.0/…: every file at a new path, the same one below it)
            const auto Tail = [](const std::string &P) { const size_t S = P.find('/'); return S == std::string::npos ? std::string() : P.substr(S + 1); };
            uint64_t BaseBytes = 0;
            std::vector<std::pair<uint32_t, size_t>> AllBase;                  // (every base file hashed on every core)
            for (uint32_t i = 0; i < Bases.size(); ++i) for (size_t k = 0; k < Bases[i].files.size(); ++k) AllBase.push_back({ i, k });
            std::vector<uint64_t> BaseHash(AllBase.size());
            ForEach(AllBase.size(), Threads, [&](size_t n, unsigned) { BaseHash[n] = HashOf(*Bases[AllBase[n].first].files[AllBase[n].second].second); });
            for (size_t n = 0; n < AllBase.size(); ++n)
                {
                    const auto [i, k] = AllBase[n];
                    auto &F = Bases[i].files[k];
                    BaseBytes += F.second->size();
                    ByHash[{ F.second->size(), BaseHash[n] }].push_back({ i, k });
                    ByPath[F.first].push_back({ i, k });
                    if (const std::string Tl = Tail(F.first); !Tl.empty()) ByTail[Tl].push_back({ i, k });
                    std::string N = F.first.substr(F.first.rfind('/') == std::string::npos ? 0 : F.first.rfind('/') + 1);
                    for (char &c : N) c = (char)std::tolower((unsigned char)c);
                    ByName[N].push_back({ i, k });
                }
            //the target's files, links and folders
            struct Tf { std::string path; std::shared_ptr<ByteSource> bytes; uint32_t mode = 0; bool dir = false; std::string link; };
            std::vector<Tf> Target;
            const std::string TBytes = Command::Str(A, "target-bytes", std::string());
            const std::string Tp = TBytes.empty() ? Command::Str(A, "target") : std::string();
            std::shared_ptr<ByteSource> TZip;
            if (!Tp.empty() && std::filesystem::is_directory(Tp))
            {
                for (auto It = std::filesystem::recursive_directory_iterator(Tp); It != std::filesystem::recursive_directory_iterator(); ++It)
                {
                    const std::string Rel = It->path().lexically_relative(Tp).generic_string();   // the link itself, never its target
                    Tf X; X.path = Rel;
                    const auto St = It->symlink_status();
                    if (std::filesystem::is_symlink(St)) { X.link = std::filesystem::read_symlink(It->path()).generic_string(); if (X.link.empty() || X.link.size() > 4096) throw std::runtime_error("the target's link " + Rel + " names no target, or one over 4096 bytes"); }
                    else if (std::filesystem::is_directory(St)) X.dir = true;
                    else if (std::filesystem::is_regular_file(St)) { X.bytes = std::make_shared<LazyFile>(It->path().string(), (uint64_t)std::filesystem::file_size(It->path())); X.mode = (uint32_t)St.permissions() & 0777; }
                    else throw std::runtime_error("the target holds " + Rel + ", which is neither a file, a folder nor a link");
                    Target.push_back(std::move(X));
                }
            }
            else
            {
                TZip = TBytes.empty() ? Map(Tp) : TreeBytes(json::parse(Slurp(TBytes)));
                bool Ok = zipscan::WalkCentralDirFull(*TZip, [&](const zipscan::CdEntry &E) {
                    Tf X; X.path = CleanMemberName(E.utf8Name);
                    if (X.path.empty()) return true;
                    const uint32_t Unix = (E.madeBy >> 8) == 3 ? (E.extAttr >> 16) : 0;
                    const uint64_t D = zipscan::LocalDataOffset(*TZip, E.lhOffset);
                    if (E.method != 0 || D == UINT64_MAX) throw std::runtime_error("the target zip's member " + X.path + " is not STORED");
                    if (!E.utf8Name.empty() && E.utf8Name.back() == '/') X.dir = true;
                    else if ((Unix & 0170000) == 0120000)
                    {
                        if (E.uncompSize > 4096) throw std::runtime_error("the target zip's link " + X.path + " names a target over 4096 bytes");
                        std::vector<uint8_t> L((size_t)E.uncompSize);
                        if (L.empty() || !TZip->preadAll(L.data(), L.size(), D)) throw std::runtime_error("the target zip's link " + X.path + " names nothing");
                        X.link.assign(L.begin(), L.end());
                    }
                    else { X.bytes = std::make_shared<SliceByteSource>(TZip, D, E.uncompSize); X.mode = Unix & 0777; }   // permission bits only, as a folder's
                    Target.push_back(std::move(X));
                    return true; });
                if (!Ok) throw std::runtime_error("the target is neither a folder nor a zip");
            }
            std::sort(Target.begin(), Target.end(), [](const Tf &a, const Tf &b) { return a.path < b.path; });   // one order: the same tree every run
            for (size_t i = 1; i < Target.size(); ++i) if (Target[i].path == Target[i - 1].path) throw std::runtime_error("the target lists " + Target[i].path + " twice");
            {   //a tree's links stay inside it (22.18.2): every one that does not, named, before any work
                std::string Out; size_t N = 0;
                for (const Tf &X : Target) if (!X.link.empty() && !vgtree::InsideLink(X.path, X.link)) { if (++N <= 20) Out += "\n  " + X.path + " -> " + X.link; }
                if (N) throw std::runtime_error(std::to_string(N) + " link(s) of the target leave it (absolute, or above its top); a tree cannot hold them:" + Out + (N > 20 ? "\n  …" : ""));
            }
            //each file: whole (BASE), a delta over its counterpart (DELTA), or added (ADD). Files are matched on every
            //core, each into its own slot, its new bytes written to its own room in one scratch file (where they lie
            //there does not matter: the tree holds each file's own); then gathered in path order, the same tree
            //whatever the thread count
            const std::string Work = Command::Str(A, "work", std::filesystem::absolute(Out).parent_path().string());
            std::filesystem::create_directories(Work);
            const std::string AddPath = Work + "/" + std::filesystem::path(Out).filename().string() + ".add";
            Scratch Sc; Sc.paths = { AddPath, Out + ".making" };
            const int AddFd = ::open(AddPath.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (AddFd < 0) throw std::runtime_error("cannot write " + AddPath);
            FdCloser AddC{ AddFd };
            std::atomic<uint64_t> AddLen{ 0 };
            struct AddAt { uint64_t off, len; bool text; };
            enum Kind : uint8_t { KNone, KSame, KPatch, KPieces, KNew };
            struct Slot { vgtree::Entry E; Kind kind = KNone; std::string patch; bool hasAdd = false; AddAt add{}; uint64_t fromBases = 0, added = 0; };
            std::vector<Slot> Slots(Target.size());
            const auto Zero = [](const uint8_t *P, size_t N) { for (size_t i = 0; i < N; ++i) if (P[i]) return false; return true; };
            std::set<std::string> Dirs;
            std::vector<size_t> Files;                                     // (the target's files: the work)
            std::vector<uint64_t> FileSizes;
            for (size_t I = 0; I < Target.size(); ++I)
            {
                const Tf &X = Target[I];
                //every parent a folder, whether the target lists it or not (a zip may imply its folders)
                for (size_t S = X.path.find('/'); S != std::string::npos; S = X.path.find('/', S + 1)) Dirs.insert(X.path.substr(0, S));
                if (X.dir) { Dirs.insert(X.path); continue; }
                if (!X.link.empty()) continue;
                Files.push_back(I); FileSizes.push_back(X.bytes->size());
            }
            MatcherBudget Budget;
            const auto Order = BiggestFirst(FileSizes);
            ForEach(Files.size(), Threads, [&](size_t Fi, unsigned) {
                const size_t I = Files[Fi];
                const Tf &X = Target[I];
                Slot &S = Slots[I];
                vgtree::Entry &E = S.E;
                E.path = X.path;
                const auto Xb = Opened(X.bytes);
                E.size = Xb->size(); E.mode = X.mode;
                const std::string Tag = "m" + Pid() + "-" + std::to_string(I);
                std::optional<Flat> TFlat;                                 // the target flat, made once when first asked
                const auto TargetFlat = [&]() -> const Flat & { if (!TFlat) TFlat = FlatOf(Xb, Work, Tag + "-target"); return *TFlat; };
                bool Done = false;
                if (E.size)                                       // the same bytes in a base: "same"
                    if (const auto It = ByHash.find({ E.size, HashOf(*Xb) }); It != ByHash.end())
                        for (const auto &[i, k] : It->second)
                            if (SameBytes(*Xb, *Bases[i].files[k].second)) { E.op = vgtree::Entry::Same; E.base = i; E.basePath = Bases[i].files[k].first; Done = true; S.kind = KSame; S.fromBases = E.size; break; }
                if (!Done && E.size)
                {   //its counterpart: the base file of its path, else of its path below its first folder (one such), else
                    //of its name (case aside, one such)
                    std::string N = X.path.substr(X.path.rfind('/') == std::string::npos ? 0 : X.path.rfind('/') + 1);
                    for (char &c : N) c = (char)std::tolower((unsigned char)c);
                    const std::vector<std::pair<uint32_t, size_t>> *C = nullptr;
                    const std::string Tl = Tail(X.path);
                    if (const auto P = ByPath.find(X.path); P != ByPath.end()) C = &P->second;
                    else if (const auto Tq = Tl.empty() ? ByTail.end() : ByTail.find(Tl); Tq != ByTail.end() && Tq->second.size() == 1) C = &Tq->second;
                    else if (const auto Q = ByName.find(N); Q != ByName.end() && Q->second.size() == 1) C = &Q->second;
                    if (C && !C->empty())
                    {
                        const auto [i, k] = C->front();
                        const auto &BfS = Bases[i].files[k].second;
                        auto &Bf = *BfS;
                        //the delta matcher's copy runs kept, its literals new, zero runs zero (Bp, Tp: the base's and
                        //the target's bytes, flat): true when it is worth it, a tenth or more of the file from its base
                        const auto FromRuns = [&](const uint8_t *Bp, const uint8_t *Tp, const vgdelta::DeltaByteSource &Ds) {
                            uint64_t Copied = 0;
                            for (const auto &R : Ds.flatRuns()) if (R.kind == vgdelta::KIND_COPY) Copied += R.len;
                            if (Copied * 10 < E.size) return false;
                            //its pieces first (touching ones of a kind joined), then its new bytes added
                            struct Run { vgtree::Piece pc; uint64_t at; };
                            std::vector<Run> Runs;
                            for (const auto &R : Ds.flatRuns())
                            {
                                vgtree::Piece Pc; Pc.len = R.len;
                                const uint8_t *Src = R.kind == vgdelta::KIND_COPY ? Bp + R.srcOff : Tp + R.targetOff;
                                if (Zero(Src, (size_t)R.len)) Pc.kind = vgtree::Piece::Zero;
                                else if (R.kind == vgdelta::KIND_COPY) { Pc.kind = vgtree::Piece::Keep; Pc.off = R.srcOff; }
                                else Pc.kind = vgtree::Piece::New;
                                if (!Runs.empty() && Runs.back().pc.kind == Pc.kind && (Pc.kind != vgtree::Piece::Keep || Runs.back().pc.off + Runs.back().pc.len == Pc.off)) Runs.back().pc.len += Pc.len;
                                else Runs.push_back({ Pc, R.targetOff });
                            }
                            const size_t Kept = (size_t)std::count_if(Runs.begin(), Runs.end(), [](const Run &R) { return R.pc.kind == vgtree::Piece::Keep; });
                            if (!Kept) return false;                       // (its copies all zeros: new)
                            E.base = i; E.basePath = Bases[i].files[k].first;
                            S.kind = KPieces;
                            if (Runs.size() == 1)
                            {   //one run of its base file: a range of it
                                E.op = vgtree::Entry::Range; E.off = Runs[0].pc.off; E.len = Runs[0].pc.len;
                                S.fromBases += E.len;
                                return true;
                            }
                            E.op = vgtree::Entry::Pieces;
                            uint64_t Mine = 0;
                            for (const Run &R : Runs) if (R.pc.kind == vgtree::Piece::New) Mine += R.pc.len;
                            uint64_t At = Mine ? AddLen.fetch_add(Mine) : 0;        // (its new bytes together, in order)
                            if (Mine) { S.hasAdd = true; S.add = { At, Mine, false }; S.added = Mine; }
                            for (const Run &R : Runs)
                            {
                                if (R.pc.kind == vgtree::Piece::Keep) S.fromBases += R.pc.len;
                                if (R.pc.kind == vgtree::Piece::New) { PutAt(AddFd, At, Tp + R.at, (size_t)R.pc.len, AddPath); At += R.pc.len; }
                                E.pieces.push_back(R.pc);
                            }
                            return true;
                        };
                        //a text file: a real patch, when one rebuilds it exactly (both read whole: 16 MiB at most)
                        if (Bf.size() && Bf.size() <= vgtree::kMaxPatch && E.size <= vgtree::kMaxPatch)
                        {
                            const auto Bb = AllOf(Bf), Tb = AllOf(*Xb);
                            std::string Pt;
                            if (vgtree::MakePatch(std::string(Bb.begin(), Bb.end()), std::string(Tb.begin(), Tb.end()), Bases[i].files[k].first, X.path, Pt))
                            {
                                E.op = vgtree::Entry::Patch; E.base = i; E.basePath = Bases[i].files[k].first;
                                S.patch = std::move(Pt); Done = true; S.kind = KPatch;
                            }
                        }
                        if (!Done && Bf.size())
                        {   //the streaming matcher: the base indexed and the target read once, both flat where they lie or
                            //spilled once to the work folder, the delta written to a scratch file of this file's own;
                            //never either of them whole in memory (a game's bulk archive: BioShock 2's 1.8 GB texture files)
                            const Flat BF = FlatOf(BfS, Work, Tag + "-base"), &TF = TargetFlat();
                            const std::string DP = Work + "/.tree-" + Tag + ".vgdelta";
                            Scratch Sd; Sd.paths = { DP };
                            std::string W;
                            bool Made;
                            { const auto Hold = Budget.Take(BF.N); Made = vgdelta::GenerateDeltaToFile(BF.P, BF.N, TF.P, TF.N, DP, W, vgdelta::DEFAULT_BLOCK, Work); }
                            if (Made)
                            {
                                auto DM = std::make_shared<MmapByteSource>();
                                const bool Mapped = DM->Map(DP);
                                std::remove(DP.c_str());
                                auto Ds = Mapped ? vgdelta::DeltaByteSource::Create(DM, BfS, W, false) : nullptr;
                                if (Ds) Done = FromRuns(BF.P, TF.P, *Ds);
                            }
                            else std::fprintf(stderr, "tree make: %s over %s: no delta (%s): stored new\n", X.path.c_str(), Bases[i].files[k].first.c_str(), W.c_str());
                        }
                    }
                }
                if (!Done)
                {   //new: its bytes, readable when they are text (64 MiB at most)
                    E.op = vgtree::Entry::New; S.kind = KNew;
                    if (E.size) {
                        const Flat *TF = E.size <= (64ull << 20) ? &TargetFlat() : nullptr;
                        std::string Enc;
                        const bool Text = TF && vgtree::TextEncoding(TF->P, TF->N, Enc);
                        const uint64_t At = AddLen.fetch_add(E.size);
                        if (TF) PutAt(AddFd, At, TF->P, TF->N, AddPath);
                        else
                        {
                            std::vector<uint8_t> B(4u << 20);
                            for (uint64_t k = 0; k < E.size; k += B.size()) { const size_t n = (size_t)std::min<uint64_t>(B.size(), E.size - k); if (!Xb->preadAll(B.data(), n, k)) throw std::runtime_error("cannot add " + X.path); PutAt(AddFd, At + k, B.data(), n, AddPath); }
                        }
                        S.hasAdd = true; S.add = { At, E.size, Text }; S.added = E.size;
                    }
                }
            }, &Order);
            //gathered in path order
            uint64_t NSame = 0, NPatch = 0, NPieces = 0, NNew = 0, BytesBase = 0, BytesAdded = 0;
            std::map<std::string, AddAt> AddsAt;                 // each file's new bytes: where they lie in the scratch
            std::map<std::string, std::string> Patches;
            for (size_t I = 0; I < Target.size(); ++I)
            {
                const Tf &X = Target[I];
                if (X.dir) continue;
                if (!X.link.empty()) { vgtree::Entry E; E.path = X.path; E.kind = vgtree::Entry::Link; E.link = X.link; T.entries.push_back(std::move(E)); continue; }
                Slot &S = Slots[I];
                NSame += S.kind == KSame; NPatch += S.kind == KPatch; NPieces += S.kind == KPieces; NNew += S.kind == KNew;
                BytesBase += S.fromBases; BytesAdded += S.added;
                if (S.kind == KPatch) Patches[X.path] = std::move(S.patch);
                if (S.hasAdd) AddsAt[X.path] = S.add;
                T.entries.push_back(std::move(S.E));
            }
            std::vector<Slot>().swap(Slots);
            for (const std::string &D : Dirs) { vgtree::Entry E; E.path = D; E.kind = vgtree::Entry::Dir; T.entries.push_back(std::move(E)); }
            std::sort(T.entries.begin(), T.entries.end(), [](const vgtree::Entry &a, const vgtree::Entry &b) { return a.path < b.path; });
            std::string Err;
            {
                auto Add = AddLen ? Map(AddPath) : nullptr;
                const uint8_t *Ap = AddLen ? std::static_pointer_cast<MmapByteSource>(Add)->p : nullptr;
                std::map<std::string, vgtree::AddBytes> Adds;
                for (const auto &[P, At] : AddsAt) Adds[P] = { Ap + At.off, (size_t)At.len, At.text };
                if (!vgtree::WriteTree(Out + ".making", T, Adds, Patches, Err)) throw std::runtime_error("the tree could not be made: " + Err);
            }
            //verified, file by file (on every core), through the same reads a mount makes
            vgtree::Opened Made;
            if (!vgtree::OpenTree(Map(Out + ".making"), Made, Err)) throw std::runtime_error("the tree made does not open: " + Err);
            const vgtree::Table &Back = Made.table;
            std::vector<std::map<std::string, std::shared_ptr<ByteSource>>> ByBase(Bases.size());
            for (size_t i = 0; i < Bases.size(); ++i) for (const auto &F : Bases[i].files) ByBase[i].emplace(F.first, F.second);
            std::map<std::string, const Tf *> ByTarget;
            for (const Tf &X : Target) ByTarget.emplace(X.path, &X);
            const auto BaseFile = [&](uint32_t i, const std::string &P) -> std::shared_ptr<ByteSource> {
                if (i >= ByBase.size()) return nullptr;
                const auto It = ByBase[i].find(P);
                return It == ByBase[i].end() ? nullptr : It->second; };
            std::vector<size_t> ToCheck;
            for (size_t i = 0; i < Back.entries.size(); ++i) if (Back.entries[i].kind == vgtree::Entry::File) ToCheck.push_back(i);
            ForEach(ToCheck.size(), Threads, [&](size_t n, unsigned) {
                const auto &E = Back.entries[ToCheck[n]];
                std::string Why;
                const auto It = ByTarget.find(E.path);
                auto Got = vgtree::EntryBytes(E, BaseFile, Made, Why);
                if (It == ByTarget.end() || !Got || !It->second->bytes || !SameBytes(*Got, *Opened(It->second->bytes))) throw std::runtime_error("the tree does not rebuild " + E.path + (Why.empty() ? "" : ": " + Why));
            });
            const size_t Checked = ToCheck.size();
            std::filesystem::rename(Out + ".making", Out);
            Sc.paths = { AddPath };
            return json{{"entries", Back.entries.size()}, {"files", Checked}, {"same", NSame}, {"patch", NPatch}, {"pieces", NPieces}, {"new", NNew},
                        {"bytes_from_bases", BytesBase}, {"bytes_added", BytesAdded}, {"tree_bytes", std::filesystem::file_size(Out)},
                        {"base_bytes_scanned", BaseBytes}, {"seconds", Now() - T0}, {"verified", true}};
        }, {} });
    Command::Register({
        "tree similar", "for each target file, the base files whose content it is made of (renamed, split, merged): what to zpatch it over, or its pieces",
        "Every base file (--bases, as tree make's) and every target file (--target: a folder or a STORE zip; --paths: only "
        "these of its files, a JSON list) is cut into content-defined chunks (about 4 KiB); a target file's chunks found in "
        "base files say which old files its bytes came from, whatever their names (a chunk of one byte value, padding, says "
        "nothing: it matches no file). For each target file that is not a base "
        "file's bytes already: the base files covering most of it, chosen greedily (the best, then the one covering most of "
        "what is left), at most --max (4), each adding at least 4 KiB; their CIDs in the order to join them and how much of "
        "the file they cover. \"zpatch\" says whether a zpatch over them can hold it (the file at most 2 GiB, its bases 2 "
        "GiB together: zstd's window). Files over 64 MiB are listed only with --pieces: with it, the cover goes on past --max, up "
        "to --max-pieces (256) bases each adding 64 KiB (an archive packed from dozens of old files), and every listed file "
        "gets its pieces over all of them (the delta matcher's copy runs: [base CID, a, b] | [\"new\", n] | [\"zero\", n]; "
        "\"pieces_bases\" and \"pieces_covered\" when they are more than --max), its new bytes written to "
        "<pieces>/<path>.add.zst (seekable zstd), checked by rebuilding the file from them and hashing that to its CID; kept "
        "when 64 KiB or more comes from its bases (whether that beats a zpatch or the file whole is the caller's call). "
        "--target-bytes reads the target as tree make's bytes JSON (a delta chain's zip). The chunk index is a sorted file in the work "
        "folder (--work, else the plan's folder), read mapped, never held in memory. Base files are chunked, and target files "
        "matched, --threads at a time (default: every core), and base files not at all when no target is left to match; "
        "--chunk-cache keeps their chunks for the next run. The plan is the same whatever the thread count. Writes the plan as JSON.",
        { AsPath(Pos("plan", "the plan to write (JSON)")), AsPath(Opt("target", "the target: a folder or a STORE zip")), AsPath(Opt("bases", "the bases JSON (as tree make's)")),
          Opt("max", "at most this many bases per file (default 4): the zpatch's", Type::Int), AsPath(Opt("paths", "only these target files (a JSON list of paths)")),
          Opt("max-pieces", "with --pieces, at most this many bases for its pieces (default 256), each past --max adding 64 KiB", Type::Int),
          AsPath(Opt("target-bytes", "the target as bytes JSON, as tree make's (a delta chain's zip read through it)")),
          AsPath(Opt("pieces", "write each listed file's pieces: its new bytes into this folder")), AsPath(Opt("work", "scratch folder: the chunk index, spills, deltas (default: the plan's folder)")),
          AsPath(Opt("chunk-cache", "keep each base file's chunks here, by its base's CID and path: a chain's later deltas read them, not the file")),
          Opt("threads", "how many files at a time (default: every core)", Type::Int) },
        { "tree similar mc.plan.json --target 1.20.2.jar --bases prev.json", "tree similar big.plan.json --target v2 --bases v1.json --pieces v2.adds --work ~/.fastwork/x" },
        { "Cid::OfContent", "vgdelta::GenerateDeltaToFile", "vgtree::SeekableZstdTo" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const double T0 = Now();
            const unsigned Threads = ThreadsOf(A);
            const size_t MaxBases = (size_t)std::max<long long>(1, Command::Int(A, "max", 4));
            const size_t MaxPieceBases = std::max<size_t>(MaxBases, (size_t)std::max<long long>(1, Command::Int(A, "max-pieces", 256)));
            const std::string PlanPath = Command::Str(A, "plan");
            const bool WithPieces = A.contains("pieces");
            const std::string PiecesDir = WithPieces ? Command::Str(A, "pieces") : std::string();
            const std::string Work = A.contains("work") ? Command::Str(A, "work") : std::filesystem::absolute(PlanPath).parent_path().string();
            std::filesystem::create_directories(Work);
            if (WithPieces) std::filesystem::create_directories(PiecesDir);
            const auto BJ = json::parse(Slurp(Command::Str(A, "bases")));
            if (!BJ.is_array()) throw Command::BadArgs("--bases is a JSON list");
            std::set<std::string> Only; const bool HasOnly = A.contains("paths");   // (an empty list: no target at all)
            if (HasOnly) { const auto P = json::parse(Slurp(Command::Str(A, "paths"))); if (!P.is_array()) throw Command::BadArgs("--paths is a JSON list"); for (const auto &X : P) Only.insert(X.get<std::string>()); }
            //the targets: a folder's files (each mapped only while it is matched), or a STORE zip's stored members
            std::vector<std::pair<std::string, std::shared_ptr<ByteSource>>> Ts;
            const std::string Tp = A.contains("target") ? Command::Str(A, "target") : std::string();
            if (Tp.empty() && !A.contains("target-bytes")) throw Command::BadArgs("--target or --target-bytes");
            if (!Tp.empty() && std::filesystem::is_directory(Tp))
            {
                for (const auto &E : std::filesystem::recursive_directory_iterator(Tp))
                    if (E.is_regular_file() && E.file_size()) Ts.push_back({ std::filesystem::relative(E.path(), Tp).generic_string(), std::make_shared<LazyFile>(E.path().string(), (uint64_t)E.file_size()) });
            }
            else
            {
                auto Z = A.contains("target-bytes") ? TreeBytes(json::parse(Slurp(Command::Str(A, "target-bytes")))) : Map(Tp);
                zipscan::WalkCentralDirFull(*Z, [&](const zipscan::CdEntry &E) {
                    const std::string Pn = CleanMemberName(E.utf8Name);
                    const uint64_t D = zipscan::LocalDataOffset(*Z, E.lhOffset);
                    if (!Pn.empty() && E.method == 0 && D != UINT64_MAX && !(E.utf8Name.size() && E.utf8Name.back() == '/') && E.uncompSize)
                        Ts.push_back({ Pn, std::make_shared<SliceByteSource>(Z, D, E.uncompSize) });
                    return true; });
            }
            if (HasOnly) Ts.erase(std::remove_if(Ts.begin(), Ts.end(), [&](const auto &X) { return !Only.count(X.first); }), Ts.end());
            std::sort(Ts.begin(), Ts.end(), [](const auto &X, const auto &Y) { return X.first < Y.first; });
            //the bases: every file, its chunks (cut --threads files at a time, or read from --chunk-cache), indexed as
            //(chunk, base file) records, 12 bytes each, in a file on the work folder (the SSD): each thread's records
            //sorted in runs, the runs merged into one sorted file, mapped and searched. A whole game's old versions
            //(hundreds of GB, tens of millions of chunks) take no memory but the pages being read. None when no target
            //is left to match.
            struct Bf { std::string name; std::shared_ptr<ByteSource> bytes; std::string cid, key; };
            std::vector<Bf> Bs;
            const auto ListHash = [](const std::vector<std::pair<uint64_t, uint32_t>> &C) { uint64_t H = 1469598103934665603ull; for (const auto &[h, n] : C) H = (H ^ h) * 1099511628211ull; return H; };
            const std::string ChunkDir = A.contains("chunk-cache") ? Command::Str(A, "chunk-cache") : std::string();
            if (!ChunkDir.empty()) std::filesystem::create_directories(ChunkDir);
            if (!Ts.empty())
                for (const auto &B : BJ)
                    for (auto &[P, F] : LoadTreeBase(B).files)
                    {
                        if (!F->size()) continue;
                        const std::string Bc = B.value("cid", std::string());
                        std::string Key;                                    // (a base with no CID: never cached)
                        if (!Bc.empty()) { static const char *Hx = "0123456789abcdef"; for (unsigned char X : Cid::Sha256(Bc + '\0' + P + '\0' + std::to_string(F->size())).substr(0, 16)) { Key += Hx[X >> 4]; Key += Hx[X & 15]; } }
                        Bs.push_back({ Bc + (P.empty() ? "" : "/" + P), F, std::string(), Key });
                    }
            std::vector<std::pair<uint64_t, uint64_t>> WholeOf(Bs.size());   // (size, chunk-list hash) of every base file
            const std::string Tag = Work + "/.similar-" + Pid(), IndexPath = Tag + ".index", RunsPath = Tag + ".runs";
            Scratch Sc; Sc.paths = { IndexPath, RunsPath };
            uint64_t NIx = 0;
            {
                const int Rf = ::open(RunsPath.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                if (Rf < 0) throw std::runtime_error("cannot write " + RunsPath);
                FdCloser RfC{ Rf };
                std::atomic<uint64_t> RunsLen{ 0 };
                std::mutex RunsMu; std::vector<std::pair<uint64_t, uint64_t>> Runs;   // (first record, records)
                std::vector<std::vector<ChunkRec>> Buf(Threads);
                const auto Flush = [&](std::vector<ChunkRec> &B) {
                    if (B.empty()) return;
                    std::sort(B.begin(), B.end(), ChunkRecLess);
                    const uint64_t At = RunsLen.fetch_add(B.size());
                    PutAt(Rf, At * sizeof(ChunkRec), B.data(), B.size() * sizeof(ChunkRec), RunsPath);
                    { std::lock_guard<std::mutex> G(RunsMu); Runs.push_back({ At, B.size() }); }
                    B.clear();
                };
                std::vector<uint64_t> BSz(Bs.size());
                for (size_t I = 0; I < Bs.size(); ++I) BSz[I] = Bs[I].bytes->size();
                const auto BOrder = BiggestFirst(BSz);
                ForEach(Bs.size(), Threads, [&](size_t I, unsigned W) {
                    std::vector<std::pair<uint64_t, uint32_t>> C;
                    bool Have = false;
                    const std::string CF = Bs[I].key.empty() || ChunkDir.empty() ? std::string() : ChunkDir + "/" + Bs[I].key + ".v2.chunks";   // (v2: one-value chunks marked)
                    if (!CF.empty())
                    {   //(hash, length) pairs, 12 bytes each (a one-value chunk's length marked), their lengths adding up to
                        //the file's size, none empty
                        std::ifstream In(CF, std::ios::binary | std::ios::ate);
                        if (In && In.tellg() > 0 && In.tellg() % 12 == 0)
                        {
                            std::vector<char> Raw((size_t)In.tellg()); In.seekg(0); In.read(Raw.data(), (std::streamsize)Raw.size());
                            C.resize(Raw.size() / 12); uint64_t Sum = 0; bool Empty = false;
                            for (size_t k = 0; k < C.size(); ++k) { std::memcpy(&C[k].first, Raw.data() + 12 * k, 8); std::memcpy(&C[k].second, Raw.data() + 12 * k + 8, 4); Sum += ChunkLen(C[k].second); Empty |= !ChunkLen(C[k].second); }
                            Have = In && !Empty && Sum == Bs[I].bytes->size();
                        }
                    }
                    if (!Have)
                    {
                        try { C = ChunksOf(*Bs[I].bytes); }
                        catch (const std::exception &E) { throw std::runtime_error("a base file does not read: " + Bs[I].name + ": " + E.what()); }
                        if (!CF.empty())
                        {
                            std::string Raw(C.size() * 12, '\0');
                            for (size_t k = 0; k < C.size(); ++k) { std::memcpy(&Raw[12 * k], &C[k].first, 8); std::memcpy(&Raw[12 * k + 8], &C[k].second, 4); }
                            const std::string Tmp = CF + ".making." + std::to_string(I);
                            std::ofstream O(Tmp, std::ios::binary | std::ios::trunc); O.write(Raw.data(), (std::streamsize)Raw.size()); O.close();
                            if (O) std::rename(Tmp.c_str(), CF.c_str()); else std::remove(Tmp.c_str());
                        }
                    }
                    WholeOf[I] = { Bs[I].bytes->size(), ListHash(C) };
                    //each chunk once per base file; a one-value chunk (padding) not at all
                    std::sort(C.begin(), C.end());
                    auto &B = Buf[W];
                    for (size_t k = 0; k < C.size(); ++k) if ((!k || C[k].first != C[k - 1].first) && !(C[k].second & kOneValue)) B.push_back({ C[k].first, (uint32_t)I });
                    if (B.size() >= (1u << 20)) Flush(B);
                }, &BOrder);
                for (auto &B : Buf) Flush(B);
                std::vector<std::vector<ChunkRec>>().swap(Buf);
                NIx = RunsLen;
                //the runs merged, smallest record first, into the index
                if (NIx)
                {
                    const auto RM = Map(RunsPath);
                    const uint8_t *Rp = std::static_pointer_cast<MmapByteSource>(RM)->p;
                    const auto RecAt = [&](uint64_t k) { ChunkRec R; std::memcpy(&R, Rp + k * sizeof(ChunkRec), sizeof R); return R; };
                    using Head = std::pair<ChunkRec, size_t>;                // (its next record, its run)
                    const auto Later = [](const Head &X, const Head &Y) { return ChunkRecLess(Y.first, X.first); };
                    std::priority_queue<Head, std::vector<Head>, decltype(Later)> Q(Later);
                    std::vector<uint64_t> Pos(Runs.size());
                    for (size_t r = 0; r < Runs.size(); ++r) { Pos[r] = Runs[r].first; Q.push({ RecAt(Pos[r]), r }); }
                    std::FILE *O = std::fopen(IndexPath.c_str(), "wb");
                    if (!O) throw std::runtime_error("cannot write " + IndexPath);
                    std::vector<char> OB(8u << 20); std::setvbuf(O, OB.data(), _IOFBF, OB.size());
                    bool Ok = true;
                    while (!Q.empty())
                    {
                        const auto [R, r] = Q.top(); Q.pop();
                        Ok &= std::fwrite(&R, sizeof R, 1, O) == 1;
                        if (++Pos[r] < Runs[r].first + Runs[r].second) Q.push({ RecAt(Pos[r]), r });
                    }
                    Ok &= std::fclose(O) == 0;
                    if (!Ok) throw std::runtime_error("cannot write " + IndexPath);
                }
                std::remove(RunsPath.c_str());
            }
            std::set<std::pair<uint64_t, uint64_t>> Whole(WholeOf.begin(), WholeOf.end());
            std::shared_ptr<ByteSource> IxMap = NIx ? Map(IndexPath) : nullptr;
            std::remove(IndexPath.c_str());                                 // (mapped: its pages stay until unmapped)
            const uint8_t *Ix = NIx ? std::static_pointer_cast<MmapByteSource>(IxMap)->p : nullptr;
            const auto IxAt = [&](uint64_t k) { ChunkRec R; std::memcpy(&R, Ix + k * sizeof(ChunkRec), sizeof R); return R; };
            //the records of chunk h: [first, end)
            const auto Holders = [&](uint64_t h) {
                uint64_t Lo = 0, Hi = NIx;
                while (Lo < Hi) { const uint64_t M = Lo + (Hi - Lo) / 2; if (IxAt(M).h < h) Lo = M + 1; else Hi = M; }
                uint64_t E = Lo; while (E < NIx && IxAt(E).h == h) ++E;
                return std::pair<uint64_t, uint64_t>{ Lo, E }; };
            //every target file on its own thread, its result in its own slot; gathered in path order below
            struct Res { uint8_t kind = 0; bool big = false, pieces = false; json F; uint64_t kept = 0, added = 0; };   // kind: 0 over 64 MiB skipped, 1 same, 2 no base, 3 listed
            std::vector<Res> Out(Ts.size());
            std::vector<std::once_flag> CidOnce(Bs.size());
            MatcherBudget Budget;
            std::vector<uint64_t> TSz(Ts.size());
            for (size_t t = 0; t < Ts.size(); ++t) TSz[t] = Ts[t].second->size();
            const auto TOrder = BiggestFirst(TSz);
            ForEach(Ts.size(), Threads, [&](size_t t, unsigned) {
                const std::string &Path = Ts[t].first;
                Res &R0 = Out[t];
                const bool Big = Ts[t].second->size() > (64ull << 20);
                R0.big = Big;
                if (Big && !WithPieces) { R0.kind = 0; return; }
                const auto T = Opened(Ts[t].second);
                const auto C = ChunksOf(*T);
                if (Whole.count({ T->size(), ListHash(C) })) { R0.kind = 1; return; }   // (a base file's bytes already: same)
                //greedy cover: the base file holding most of what is left, again and again
                std::vector<std::pair<uint64_t, uint64_t>> Rng(C.size());
                for (size_t k = 0; k < C.size(); ++k) Rng[k] = C[k].second & kOneValue ? std::pair<uint64_t, uint64_t>{ 0, 0 } : Holders(C[k].first);   // (padding matches nothing)
                std::vector<bool> Covered(C.size(), false);
                //(the first --max picks are what a zpatch joins; with --pieces the cover goes on, up to --max-pieces, while
                //each next base adds 64 KiB: a game archive packed from dozens of old files, DOOM's extras.wad over 44 of
                //the old release's soundtrack files, is pieces over all of them)
                std::vector<uint32_t> Picked; json PickedJ = json::array();
                uint64_t CoveredBytes = 0, Prefix = 0, ZCovered = 0;
                while (Picked.size() < (WithPieces ? MaxPieceBases : MaxBases))
                {
                    std::unordered_map<uint32_t, uint64_t> Gain;
                    for (size_t k = 0; k < C.size(); ++k) if (!Covered[k]) for (uint64_t x = Rng[k].first; x < Rng[k].second; ++x) Gain[IxAt(x).b] += ChunkLen(C[k].second);
                    uint32_t Best = 0; uint64_t G = 0;
                    for (const auto &[b, g] : Gain) if (g > G || (g == G && b < Best)) { Best = b; G = g; }
                    if (G < (Picked.size() < MaxBases ? 4096u : 65536u)) break;
                    for (size_t k = 0; k < C.size(); ++k)
                        if (!Covered[k]) for (uint64_t x = Rng[k].first; x < Rng[k].second; ++x) if (IxAt(x).b == Best) { Covered[k] = true; break; }
                    std::call_once(CidOnce[Best], [&] { Bs[Best].cid = CidOfBytes(*Bs[Best].bytes); });
                    Picked.push_back(Best);
                    CoveredBytes += G;
                    if (Picked.size() <= MaxBases)
                    {
                        PickedJ.push_back({ {"base", Bs[Best].name}, {"cid", Bs[Best].cid}, {"size", Bs[Best].bytes->size()}, {"covers", G} });
                        Prefix += Bs[Best].bytes->size(); ZCovered += G;
                    }
                }
                if (Picked.empty()) { R0.kind = 2; return; }
                R0.kind = 3;
                json F = { {"path", Path}, {"size", T->size()}, {"covered", (double)ZCovered / (double)T->size()},
                           {"zpatch", T->size() <= (2ull << 30) && Prefix <= (2ull << 30)}, {"bases", std::move(PickedJ)} };
                if (Picked.size() > MaxBases) { F["pieces_bases"] = Picked.size(); F["pieces_covered"] = (double)CoveredBytes / (double)T->size(); }
                if (WithPieces)
                {   //the matcher over the bases back to back; its copy runs split where one base ends and the next begins.
                    //Its scratch named for this file: the files matched at once never share one
                    const std::string Mine = Tag + "-" + std::to_string(t), DP = Mine + ".vgdelta", AddScratch = Mine + ".add";
                    Scratch Sm; Sm.paths = { DP, AddScratch };
                    std::vector<Flat> Fl; std::vector<std::pair<const uint8_t *, size_t>> Spans; std::vector<std::shared_ptr<ByteSource>> Parts; std::vector<uint64_t> Start;
                    uint64_t Joined = 0;
                    for (uint32_t b : Picked) { Fl.push_back(FlatOf(Bs[b].bytes, Work, "s" + Pid() + "-" + std::to_string(t) + "-base" + std::to_string(Fl.size()))); Spans.push_back({ Fl.back().P, Fl.back().N }); Parts.push_back(Bs[b].bytes); Start.push_back(Joined); Joined += Fl.back().N; }
                    const Flat TF = FlatOf(T, Work, "s" + Pid() + "-" + std::to_string(t) + "-target");
                    std::string W;
                    std::shared_ptr<vgdelta::DeltaByteSource> Ds;
                    bool Made;
                    { const auto Hold = Budget.Take(Joined); Made = vgdelta::GenerateDeltaToFile(Spans, TF.P, TF.N, DP, W, vgdelta::DEFAULT_BLOCK, Work); }
                    if (Made)
                    {
                        auto DM = std::make_shared<MmapByteSource>();
                        const bool Mapped = DM->Map(DP);
                        std::remove(DP.c_str());
                        if (Mapped) Ds = vgdelta::DeltaByteSource::Create(DM, std::make_shared<ConcatByteSource>(Parts), W, false);
                    }
                    if (!Ds) std::fprintf(stderr, "tree similar: %s: no delta over its bases (%s)\n", Path.c_str(), W.c_str());
                    uint64_t Copied = 0;
                    if (Ds) for (const auto &R : Ds->flatRuns()) if (R.kind == vgdelta::KIND_COPY) Copied += R.len;
                    if (Ds && Copied >= 65536)                          // (whether it beats a zpatch or the file whole: the caller's call)
                    {
                        json Pieces = json::array();
                        std::vector<std::shared_ptr<ByteSource>> Rebuilt;
                        const std::string AddPath = PiecesDir + "/" + Path + ".add.zst";
                        {
                            const auto Dir = std::filesystem::path(AddPath).parent_path();
                            std::error_code Ec; std::filesystem::create_directories(Dir, Ec);   // (another thread may make it first)
                            if (!std::filesystem::is_directory(Dir)) throw std::runtime_error("cannot make " + Dir.string());
                        }
                        std::FILE *AF = std::fopen(AddScratch.c_str(), "wb");
                        if (!AF) throw std::runtime_error("cannot write " + AddScratch);
                        struct Closer { std::FILE *&F; ~Closer() { if (F) std::fclose(F); } } Cl{ AF };
                        uint64_t AddLen = 0, Kept = 0;
                        const auto Push = [&](json Pc) {                     // (touching ones of a kind joined)
                            json &L = Pieces.empty() ? Pieces : Pieces.back();
                            if (!Pieces.empty() && Pc.size() == 3 && L.size() == 3 && L[0] == Pc[0] && L[2] == Pc[1]) L[2] = Pc[2];
                            else if (!Pieces.empty() && Pc.size() == 2 && L.size() == 2 && L[0] == Pc[0]) L[1] = L[1].get<uint64_t>() + Pc[1].get<uint64_t>();
                            else Pieces.push_back(std::move(Pc)); };
                        for (const auto &R : Ds->flatRuns())
                        {
                            if (R.kind == vgdelta::KIND_COPY)
                            {
                                uint64_t Off = R.srcOff, Left = R.len;
                                while (Left)
                                {
                                    const size_t b = (size_t)(std::upper_bound(Start.begin(), Start.end(), Off) - Start.begin()) - 1;
                                    const uint64_t In = Off - Start[b], N = std::min<uint64_t>(Left, Fl[b].N - In);
                                    if (std::all_of(Fl[b].P + In, Fl[b].P + In + N, [](uint8_t c) { return c == 0; })) { Push(json::array({ "zero", N })); Rebuilt.push_back(std::make_shared<ZerosSource>(N)); }
                                    else { Push(json::array({ Bs[Picked[b]].cid, In, In + N })); Rebuilt.push_back(std::make_shared<SliceByteSource>(Parts[b], In, N)); Kept += N; }
                                    Off += N; Left -= N;
                                }
                            }
                            else
                            {
                                //new bytes, in 64 KiB stretches: a stretch of zeros held as zeros (a padded archive's gaps)
                                for (uint64_t k = 0; k < R.len; )
                                {
                                    const uint64_t N = std::min<uint64_t>(65536, R.len - k), At = R.targetOff + k;
                                    const uint8_t *Src = TF.P + At;
                                    if (std::all_of(Src, Src + N, [](uint8_t c) { return c == 0; })) { Push(json::array({ "zero", N })); Rebuilt.push_back(std::make_shared<ZerosSource>(N)); }
                                    else
                                    {
                                        if (std::fwrite(Src, 1, (size_t)N, AF) != N) throw std::runtime_error("cannot write " + AddScratch);
                                        Push(json::array({ "new", N })); Rebuilt.push_back(std::make_shared<SliceByteSource>(T, At, N)); AddLen += N;
                                    }
                                    k += N;
                                }
                            }
                        }
                        const int Cr = std::fclose(AF); AF = nullptr;
                        if (Cr != 0) throw std::runtime_error("cannot write " + AddScratch);
                        //the check: the file from its pieces is the target
                        const std::string TC = CidOfBytes(*T);
                        ConcatByteSource Again(Rebuilt);
                        if (Again.size() != T->size() || CidOfBytes(Again) != TC) throw std::runtime_error("the pieces of " + Path + " do not rebuild it");
                        if (AddLen)
                        {
                            auto AM = std::make_shared<MmapByteSource>();
                            if (!AM->Map(AddScratch)) throw std::runtime_error("cannot map " + AddScratch);
                            std::string Err;
                            std::ofstream O(AddPath, std::ios::binary | std::ios::trunc);
                            if (!O || !vgtree::SeekableZstdTo(AM->p, (size_t)AddLen, [&](const void *P, size_t N) { O.write(static_cast<const char *>(P), (std::streamsize)N); return O.good(); }, Err))
                                throw std::runtime_error("cannot write " + AddPath + (Err.empty() ? "" : ": " + Err));
                        }
                        F["cid"] = TC; F["pieces"] = std::move(Pieces); F["add"] = AddLen ? json(AddPath) : json(nullptr);
                        F["bytes_from_bases"] = Kept; F["bytes_new"] = AddLen;
                        R0.pieces = true; R0.kept = Kept; R0.added = AddLen;
                    }
                }
                R0.F = std::move(F);
            }, &TOrder);
            //gathered in path order: the plan is the same whatever finished first
            json Files = json::array();
            size_t NSame = 0, NBig = 0, NNone = 0, NPieces = 0;
            uint64_t FromBases = 0, NewBytes = 0;
            for (auto &R : Out)
            {
                if (R.kind == 0) { ++NBig; continue; }
                if (R.kind == 1) { ++NSame; continue; }
                if (R.kind == 2) { ++NNone; continue; }
                if (R.big) ++NBig;
                if (R.pieces) { ++NPieces; FromBases += R.kept; NewBytes += R.added; }
                Files.push_back(std::move(R.F));
            }
            json Plan = { {"targets", Ts.size()}, {"same", NSame}, {"over_64_mib", NBig}, {"no_base", NNone}, {"files", Files} };
            if (WithPieces) { Plan["with_pieces"] = NPieces; Plan["bytes_from_bases"] = FromBases; Plan["bytes_new"] = NewBytes; }
            std::ofstream P2(PlanPath, std::ios::binary | std::ios::trunc);
            P2 << Plan.dump(1);
            if (!P2) throw std::runtime_error("cannot write " + PlanPath);
            json Brief = { {"targets", Ts.size()}, {"same", NSame}, {"with_bases", Files.size()}, {"no_base", NNone}, {"over_64_mib", NBig}, {"threads", Threads}, {"seconds", Now() - T0} };
            if (WithPieces) { Brief["with_pieces"] = NPieces; Brief["bytes_from_bases"] = FromBases; Brief["bytes_new"] = NewBytes; }
            return Brief;
        }, {} });

    Command::Register({
        "tree pieces", "one file (a disc image) as runs of its bases' files and new bytes: what a gen 10 tree's pieces line holds",
        "For a target that is ONE file (a disc image a delta made, a track of another pressing): its members, listed by the "
        "plugin that recognises it (ISO 9660, XDVDFS), are each matched whole against every base file and every member of a "
        "base file a listing plugin reads; a match becomes runs of that base file at the member's ranges. Everything else "
        "is new bytes (zero runs kept as zeros), gathered in a scratch file in --work (default: the plan's folder) and "
        "written in order to --add as seekable zstd, held in memory at no point. Writes the plan: the file's "
        "size and CID, its pieces ([base file CID, a, b] | [\"new\", n] | [\"zero\", n]) and each base file's CID, checked "
        "by rebuilding the file from it and hashing that to the target's CID. --bases as `tree make`'s; --target-bytes "
        "as `tree make`'s, or --target a file.",
        { AsPath(Pos("plan", "the plan to write (JSON)")), AsPath(Opt("target", "the file")), AsPath(Opt("target-bytes", "the file's bytes as JSON (as tree make's)")),
          AsPath(Opt("bases", "the bases JSON (as tree make's)")), AsPath(Opt("add", "the new bytes, seekable zstd (default: <plan>.add.zst)")),
          AsPath(Opt("work", "scratch folder: the new bytes before they are compressed (default: the plan's folder)")) },
        { "tree pieces gold.plan.json --target-bytes gold.json --bases bases.json" },
        { "plugins::List", "Cid::OfContent", "vgtree::SeekableZstdTo" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const double T0 = Now();
            const std::string Plan = Command::Str(A, "plan"), AddPath = A.contains("add") ? Command::Str(A, "add") : Plan + ".add.zst";
            if (!A.contains("target") && !A.contains("target-bytes")) throw Command::BadArgs("--target or --target-bytes");
            std::shared_ptr<ByteSource> Tg = A.contains("target") ? Map(Command::Str(A, "target")) : TreeBytes(json::parse(Slurp(Command::Str(A, "target-bytes"))));
            const auto BJ = json::parse(Slurp(Command::Str(A, "bases")));
            if (!BJ.is_array()) throw Command::BadArgs("--bases is a JSON list");
            //every base file, and every member of one a listing plugin reads: (its bytes, its base file, its ranges of it)
            struct Cand { size_t file; std::vector<vg_extent> ext; std::shared_ptr<ByteSource> bytes; };
            std::vector<std::shared_ptr<ByteSource>> Files; std::vector<std::string> FileNames;
            std::vector<Cand> Cands;
            for (const auto &B : BJ)
                for (auto &[P, F] : LoadTreeBase(B).files)
                {
                    const size_t I = Files.size(); Files.push_back(F); FileNames.push_back(B.value("cid", std::string()) + (P.empty() ? "" : "/" + P));
                    if (!F->size()) continue;
                    Cands.push_back({ I, { { 0, F->size() } }, F });
                    for (auto &E : ListedMembers(*F))
                    {
                        std::vector<std::shared_ptr<ByteSource>> Parts;
                        for (const auto &X : E) Parts.push_back(std::make_shared<SliceByteSource>(F, X.at, X.n));
                        Cands.push_back({ I, E, Parts.size() == 1 ? Parts[0] : std::make_shared<ConcatByteSource>(Parts) });
                    }
                }
            std::map<std::pair<uint64_t, uint64_t>, std::vector<size_t>> ByHash;
            for (size_t K = 0; K < Cands.size(); ++K) ByHash[{ Cands[K].bytes->size(), HashOf(*Cands[K].bytes) }].push_back(K);
            //the target's members, each matched whole; a match: runs (at in the target, base file, off in it, len)
            struct Run { uint64_t at, len; size_t file; uint64_t off; };
            std::vector<Run> Runs;
            std::string Lister;
            const auto Members = ListedMembers(*Tg, &Lister);
            size_t Matched = 0;
            for (const auto &E : Members)
            {
                std::vector<std::shared_ptr<ByteSource>> Parts;
                for (const auto &X : E) Parts.push_back(std::make_shared<SliceByteSource>(Tg, X.at, X.n));
                auto Mb = Parts.size() == 1 ? Parts[0] : std::make_shared<ConcatByteSource>(Parts);
                const auto It = ByHash.find({ Mb->size(), HashOf(*Mb) });
                if (It == ByHash.end()) continue;
                for (size_t K : It->second)
                {
                    if (!SameBytes(*Mb, *Cands[K].bytes)) continue;
                    //walk both range lists together: each stretch where neither breaks is one run
                    size_t Ti = 0, Ci = 0; uint64_t To = 0, Co = 0;
                    while (Ti < E.size() && Ci < Cands[K].ext.size())
                    {
                        const uint64_t N = std::min(E[Ti].n - To, Cands[K].ext[Ci].n - Co);
                        Runs.push_back({ E[Ti].at + To, N, Cands[K].file, Cands[K].ext[Ci].at + Co });
                        To += N; Co += N;
                        if (To == E[Ti].n) { ++Ti; To = 0; }
                        if (Co == Cands[K].ext[Ci].n) { ++Ci; Co = 0; }
                    }
                    ++Matched;
                    break;
                }
            }
            std::sort(Runs.begin(), Runs.end(), [](const Run &X, const Run &Y) { return X.at < Y.at; });
            //the pieces, front to back: runs (overlapping ones dropped), and between them new bytes (written to a
            //scratch file on the SSD, mapped once whole) or zeros
            json Pieces = json::array();
            const std::string Work = A.contains("work") ? Command::Str(A, "work") : std::filesystem::absolute(Plan).parent_path().string();
            std::filesystem::create_directories(Work);
            const std::string AddScratch = Work + "/.pieces-" + Pid() + ".add";
            Scratch Sc; Sc.paths = { AddScratch };
            std::FILE *AF = std::fopen(AddScratch.c_str(), "wb");
            if (!AF) throw std::runtime_error("cannot write " + AddScratch);
            struct Closer { std::FILE *&F; ~Closer() { if (F) std::fclose(F); } } Cl{ AF };
            uint64_t AddLen = 0;
            std::set<size_t> Used;
            //the file again, from the plan (the check): each part bytes, or (none) the scratch's at add
            struct Part { std::shared_ptr<ByteSource> src; uint64_t add, len; };
            std::vector<Part> Rebuilt;
            uint64_t At = 0, Kept = 0, Zeros = 0;
            const auto Gap = [&](uint64_t To2) {
                std::vector<uint8_t> B(1u << 20);
                while (At < To2)
                {
                    const size_t N = (size_t)std::min<uint64_t>(B.size(), To2 - At);
                    if (!Tg->preadAll(B.data(), N, At)) throw std::runtime_error("the target does not read");
                    const bool Z = std::all_of(B.begin(), B.begin() + (long)N, [](uint8_t C) { return C == 0; });
                    if (Z) { Zeros += N; if (!Pieces.empty() && Pieces.back()[0] == "zero") Pieces.back()[1] = Pieces.back()[1].get<uint64_t>() + N; else Pieces.push_back(json::array({ "zero", N })); Rebuilt.push_back({ std::make_shared<ZerosSource>(N), 0, N }); }
                    else
                    {
                        if (std::fwrite(B.data(), 1, N, AF) != N) throw std::runtime_error("cannot write " + AddScratch);
                        Rebuilt.push_back({ nullptr, AddLen, N }); AddLen += N;
                        if (!Pieces.empty() && Pieces.back()[0] == "new") Pieces.back()[1] = Pieces.back()[1].get<uint64_t>() + N; else Pieces.push_back(json::array({ "new", N }));
                    }
                    At += N;
                }
            };
            std::vector<std::string> FileCids(Files.size());
            for (const Run &R : Runs)
            {
                if (R.at < At) continue;                                     // (overlaps one kept already)
                Gap(R.at);
                if (FileCids[R.file].empty()) FileCids[R.file] = CidOfBytes(*Files[R.file]);
                Used.insert(R.file);
                json &Last = Pieces.empty() ? Pieces : Pieces.back();
                if (!Pieces.empty() && Last.size() == 3 && Last[0] == FileCids[R.file] && Last[2].get<uint64_t>() == R.off) Last[2] = R.off + R.len;
                else Pieces.push_back(json::array({ FileCids[R.file], R.off, R.off + R.len }));
                Rebuilt.push_back({ std::make_shared<SliceByteSource>(Files[R.file], R.off, R.len), 0, R.len });
                At += R.len; Kept += R.len;
            }
            Gap(Tg->size());
            {
                const int Cr = std::fclose(AF); AF = nullptr;
                if (Cr != 0) throw std::runtime_error("cannot write " + AddScratch);
            }
            const auto AddMap = AddLen ? Map(AddScratch) : nullptr;
            static const uint8_t NoBytes[1] = { 0 };
            const uint8_t *AddP = AddLen ? std::static_pointer_cast<MmapByteSource>(AddMap)->p : NoBytes;
            //the check: the file from the plan (its new bytes read back from the scratch) is the target
            const std::string TC = CidOfBytes(*Tg);
            std::vector<std::shared_ptr<ByteSource>> Parts;
            for (auto &P : Rebuilt) Parts.push_back(P.src ? std::move(P.src) : std::make_shared<SliceByteSource>(AddMap, P.add, P.len));
            std::vector<Part>().swap(Rebuilt);
            ConcatByteSource Again(Parts);
            if (Again.size() != Tg->size() || CidOfBytes(Again) != TC) throw std::runtime_error("the plan does not rebuild the target");
            std::string Err;
            std::ofstream O(AddPath, std::ios::binary | std::ios::trunc);
            if (!O || !vgtree::SeekableZstdTo(AddP, (size_t)AddLen, [&](const void *P, size_t N) { O.write(static_cast<const char *>(P), (std::streamsize)N); return O.good(); }, Err))
                throw std::runtime_error("cannot write " + AddPath + (Err.empty() ? "" : ": " + Err));
            O.close();
            json Bases = json::object();
            for (size_t I : Used) Bases[FileCids[I]] = FileNames[I];
            json Out = { {"size", Tg->size()}, {"cid", TC}, {"listed_by", Lister}, {"members", Members.size()}, {"matched", Matched},
                         {"bytes_from_bases", Kept}, {"bytes_zero", Zeros}, {"bytes_new", AddLen}, {"add", AddPath}, {"bases", Bases}, {"pieces", Pieces} };
            std::ofstream P2(Plan, std::ios::binary | std::ios::trunc);
            P2 << Out.dump(1);
            if (!P2) throw std::runtime_error("cannot write " + Plan);
            json Brief = Out; Brief.erase("pieces"); Brief["pieces"] = Pieces.size(); Brief["seconds"] = Now() - T0;
            return Brief;
        }, {} });

    Command::Register({
        "tree ls", "a .vgtz's table: its bases and every entry, with the op that makes it",
        "", { AsPath(Pos("tree", "the .vgtz")) }, { "tree ls install.vgtz" },
        {}, Needs::Config, false,
        [](Command::Context &, const json &A) {
            vgtree::Opened Tr; std::string Err, Text;
            if (!vgtree::OpenTree(Map(Command::Str(A, "tree")), Tr, Err) || !vgtree::TableText(Tr.table, Text, Err)) throw std::runtime_error(Err);
            const vgtree::Table &T = Tr.table;
            std::fwrite(Text.data(), 1, Text.size(), stdout);
            return json{{"entries", T.entries.size()}, {"bases", T.bases}};
        }, {} });

    Command::Register({
        "tree cid", "the CID of bytes named as tree make's --target-bytes names them (a gen 9 delta chain's build, read through it)",
        "BYTES is a JSON file: a path, or {\"kind\": \"file\", \"path\"}, {\"kind\": \"delta\", \"path\": the .vgdelta, \"bases\": "
        "[bytes…]} or {\"kind\": \"coded\", …}, as tree make's --target-bytes. The bytes are read front to back through it "
        "(a chain of deltas composed into one flat map), never written out, and named as a file of them would be: the "
        "CID a tree's line makes them by (a kept opaque delta's coded line, USER 2026-12-16).",
        { AsPath(Pos("bytes", "the bytes JSON")) }, { "tree cid target.json" },
        { "Cid::OfContent", "Cid::Sha256Stream::Update", "Cid::Sha256Stream::Final" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const auto J = Slurp(Command::Str(A, "bytes"));
            auto S = TreeBytes(json::parse(J.begin(), J.end()));
            const double T0 = Now();
            //read in 8 MiB pieces, the next asked for ahead (a delta chain's runs and ADD blocks fetched while the one
            //before is hashed), as ReadThrough reads
            std::vector<uint8_t> B(8u << 20);
            uint64_t At = 0, Have = 0, Used = 0;
            const std::string C = Cid::OfContent([&](char *Dst, size_t N) -> size_t {
                if (Used == Have)
                {
                    if (At >= S->size()) return 0;
                    Have = std::min<uint64_t>(B.size(), S->size() - At); Used = 0;
                    S->prefetch(At + Have, std::min<uint64_t>(B.size(), S->size() - std::min(S->size(), At + Have)));
                    if (!S->preadAll(B.data(), (size_t)Have, At)) throw std::runtime_error("its bytes do not read at " + std::to_string(At));
                    At += Have;
                }
                const size_t K = (size_t)std::min<uint64_t>(N, Have - Used);
                std::memcpy(Dst, B.data() + Used, K); Used += K; return K; });
            return json{{"cid", C}, {"size", S->size()}, {"seconds", Now() - T0}};
        }, {} });

    Command::Register({
        "coding info", "what a description is: its name, instruction set, size, and the checkpoint spacing it suits",
        "A description is checked as the mount checks one (every op, register and table in bounds; nothing newer than "
        "this build's instruction set). --shipped: the spacing for a stream of that size.",
        { AsPath(Pos("description", "a description JSON, or a node whose CODED layers carry one")), Opt("shipped", "a shipped stream's size in bytes", Type::Int) },
        { "coding info ~/x/BSA105.json --shipped 1073741824" },
        { "coding::Parse", "coding::SuggestedSpacing" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const coding::Description D = Described(Command::Str(A, "description"));
            return json{{"name", D.name}, {"isa", D.isa}, {"this_build_isa", coding::kIsa}, {"ops", D.ops.size()},
                        {"expressions", D.ex.size()}, {"slots", D.nslots}, {"window", D.window}, {"family", coding::UsesPrediction(D)},
                        {"spacing", coding::SuggestedSpacing(D, static_cast<uint64_t>(Command::Int(A, "shipped", 0)))},
                        {"plain_spacing", coding::SuggestedSpacing(D, static_cast<uint64_t>(Command::Int(A, "shipped", 0)), true)}};
        }, {} });

    Command::Register({
        "coding mint", "decode a shipped file into its content and a record, and refuse unless it codes back bit-exact",
        "The content is what the description decodes (an archive's header region and members, a stream's bytes); the record "
        "holds the decisions and checkpoints. Nothing is written unless every shipped byte codes back exactly. A description "
        "with a family mints a PREDICTED record (only what the encoder did otherwise than its family: small, for keeping and "
        "sending; a machine reads its expansion, `coding expand`); --plain mints every decision. --spacing: shipped bytes "
        "between checkpoints (default: what the description suits). --in-memory: hold the content in an ordinary buffer "
        "(small inputs); by default the content file itself, as <content>.part (a sparse file mapped shared, 4 GiB at WIDTH 32 and "
        "1 TiB at 64), and the decisions in a file beside it: a big content and a solid stream fill disk, not memory.",
        { AsPath(Pos("description", "a description JSON, or a node whose CODED layers carry one")), AsPath(Pos("shipped", "the shipped file")), AsPath(Pos("content", "the content to write")),
          AsPath(Pos("record", "the record to write")), Opt("spacing", "shipped bytes between checkpoints", Type::Int),
          Flag("in-memory", "decode into an ordinary buffer"), Flag("plain", "every decision in the record (no family)"), AsPath(Opt("side", "a side input the description reads (again for each more, in order: --side a --side b)")) },
        { "coding mint ~/x/BSA105.json 'Skyrim - Interface.bsa' Interface.content Interface.vgcr" },
        { "coding::MintInto", "coding::Mint", "coding::MaxContent", "coding::UsesPrediction", "coding::SwapPairs", "coding::LzmaKnob", "coding::FlacKnob", "coding::FlacFormat", "coding::UsesFlacFamily", "coding::FlacFamilyHere", "coding::SetMintScratch", "coding::MintScratch", "coding::Lz4hcParser::parse", "coding::ZlibParser::ValidKnob",
          "coding::ZlibParser::ensure", "coding::ZlibParser::at", "coding::ZlibParser::reached", "coding::ZlibParser::lo", "coding::ZlibParser::kept",
          "coding::ZlibParser::tokens" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const coding::Description D = Described(Command::Str(A, "description"));
            MmapByteSource S;
            if (!S.Map(Command::Str(A, "shipped"))) throw Command::BadArgs("cannot read " + Command::Str(A, "shipped"));
            const bool Plain = Command::Bool(A, "plain", false);
            const auto SideF = SideFiles(A);
            const auto Sides = SideSpans(SideF);
            const uint64_t Spacing = A.contains("spacing") ? static_cast<uint64_t>(Command::Int(A, "spacing")) : coding::SuggestedSpacing(D, S.n, Plain);
            std::vector<uint8_t> Rec;
            std::string Err;
            size_t Len = 0;
            const double T0 = Now();
            if (Command::Bool(A, "in-memory", false))
            {
                std::vector<uint8_t> Content;
                const size_t Cap = static_cast<size_t>(std::min<uint64_t>(S.n * 64 + (1u << 20), 0xFFFFFFFFu));
                if (!coding::Mint(D, S.p, static_cast<size_t>(S.n), 0, Cap, Spacing, Content, Rec, Err, !Plain, Sides))
                    throw std::runtime_error("refused: " + Err);
                Len = Content.size();
                Spit(Command::Str(A, "content"), Content.data(), Content.size());
            }
            else
            {   //a file beside the content, mapped shared and sparse, is the buffer (4 GiB at WIDTH 32, 1 TiB at 64), so what the
                //decode fills is page cache written back to disk, never anonymous memory a big content would exhaust; the
                //decisions go to a file beside it too. It becomes the content only once it codes back and is on disk (fsync);
                //on any other end it goes
                const std::string Out = Command::Str(A, "content"), Part = Out + ".part";
                { const auto Sl = Out.find_last_of('/'); coding::SetMintScratch(Sl == std::string::npos ? std::string(".") : Sl == 0 ? std::string("/") : Out.substr(0, Sl)); }
                const size_t Cap = static_cast<size_t>(coding::MaxContent(D));
                struct PartFile { std::string P; int F = -1; bool Keep = false;
                    ~PartFile() { if (F >= 0) ::close(F); if (!Keep) ::unlink(P.c_str()); } } Pf{ Part };
                Pf.F = ::open(Part.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                if (Pf.F < 0) throw std::runtime_error("cannot create " + Part);
                //a full disk shows as SIGBUS in a write through the mapping (the content's size is the decode's to find):
                //twice the shipped stream and 1 GiB free is asked first, so that is a disk this mint was told is too small
                {   std::error_code Ec; const auto Sp = std::filesystem::space(std::filesystem::path(Part).parent_path().empty() ? "." : std::filesystem::path(Part).parent_path(), Ec);
                    const uint64_t Ask = 2 * S.n + 3 * S.n + (1ull << 30);          // the content, and the decisions beside it
                    if (!Ec && Sp.available < Ask) throw std::runtime_error("not enough free disk beside " + Out + " (" + std::to_string(Ask >> 20) + " MiB asked, " + std::to_string(Sp.available >> 20) + " free)"); }
                if (::ftruncate(Pf.F, static_cast<off_t>(Cap)) != 0) throw std::runtime_error("cannot size " + Part + " (a sparse file of " + std::to_string(Cap >> 20) + " MiB: the file system must allow it)");
                void *Buf = ::mmap(nullptr, Cap, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, Pf.F, 0);
                if (Buf == MAP_FAILED) throw std::runtime_error("cannot map " + Part);
                bool Ok = false;
                {   struct Unmap { void *P; size_t N; ~Unmap() { ::munmap(P, N); } } U{ Buf, Cap };
                    Ok = coding::MintInto(D, S.p, static_cast<size_t>(S.n), 0, static_cast<uint8_t *>(Buf), Cap, Spacing, Len, Rec, Err, !Plain, Sides);
                    if (Ok && ::msync(Buf, Len ? Len : 1, MS_SYNC) != 0) throw std::runtime_error("cannot write " + Part + " back to disk"); }
                if (!Ok) throw std::runtime_error("refused: " + Err);
                if (::ftruncate(Pf.F, static_cast<off_t>(Len)) != 0 || ::fsync(Pf.F) != 0) throw std::runtime_error("cannot write " + Part);
                const int Fd = Pf.F; Pf.F = -1;
                if (::close(Fd) != 0) throw std::runtime_error("cannot write " + Part);
                if (::rename(Part.c_str(), Out.c_str()) != 0) throw std::runtime_error("cannot name " + Out);
                Pf.Keep = true;
            }
            Spit(Command::Str(A, "record"), Rec.data(), Rec.size());
            return json{{"description", D.name}, {"shipped", S.n}, {"content", Len}, {"record", Rec.size()},
                        {"record_kind", Rec.size() > 3 && Rec[3] == 'Q' ? "predicted" : "plain"}, {"spacing", Spacing},
                        {"seconds", Now() - T0}, {"codes_back", "bit-exact"},
                        {"warning", coding::UsesFlacFamily(D) && !coding::FlacFamilyHere() ? "this machine cannot make the FLAC family's frames (it needs FMA and the reference build): its FLAC streams were minted plain"
                                    : !coding::MintScratch().empty() && !coding::DebugMintUsedFile() ? "the decisions were kept in memory (no file could be made beside the content)" : ""}};
        }, {} });

    Command::Register({
        "coding twins", "make the plain twins a mount spec's predicted coded layers read (this machine's cache)",
        "What a launch does before it mounts (VfsMount): every coded layer whose record is predicted gets its plain twin in "
        "<data root>/CACHE/coded, made here if it is not there yet, so the first launch does not wait for it. The spec is the "
        "mount spec a launch writes (vidyagodfs.spec.json in its temporary folder) or any spec of that shape. --out: write "
        "the spec with the twins in place.",
        { AsPath(Pos("spec", "a vidyagodfs mount spec (JSON)")), AsPath(Opt("out", "write the spec reading the twins here")),
          Flag("retry", "try again the twins that could not be made before") },
        { "coding twins /tmp/vg/vidyagodfs.spec.json" },
        { "CodedCache::UsePlainRecords", "CodedCache::PlainTwin" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            std::ifstream F(Command::Str(A, "spec"));
            if (!F) throw Command::BadArgs("cannot read " + Command::Str(A, "spec"));
            json Spec = json::parse(F, nullptr, false);
            if (Spec.is_discarded() || !Spec.is_object()) throw Command::BadArgs(Command::Str(A, "spec") + " is not a mount spec");
            const double T0 = Now();
            const size_t N = CodedCache::UsePlainRecords(Spec, AppPaths::DataRoot() / "CACHE" / "coded", Command::Bool(A, "retry", false));
            json Twins = json::array();
            for (const auto &L : Spec.value("layers", json::array()))
                if (L.is_object() && L.value("type", std::string()) == "coded") Twins.push_back({{"name", L.value("name", std::string())}, {"reads", L.value("source", std::string())}});
            if (A.contains("out")) { const std::string D = Spec.dump(2); Spit(Command::Str(A, "out"), reinterpret_cast<const uint8_t *>(D.data()), D.size()); }
            return json{{"twins", N}, {"coded", Twins}, {"seconds", Now() - T0}};
        }, {} });

    Command::Register({
        "coding expand", "a predicted record's plain twin: every decision stored, so reads never run the family",
        "What a machine keeps beside a coded layer's content (VidyaGod does it itself, once per record, in its cache): the "
        "shipped bytes are generated through the predicted record, then minted plain, refused unless they code back "
        "bit-exact from the very same content. Takes about a mint's time. --spacing: as `coding mint`'s, for the plain record.",
        { AsPath(Pos("description", "a description JSON, or a node whose CODED layers carry one")), AsPath(Pos("record", "the predicted record")), AsPath(Pos("content", "the content")),
          AsPath(Pos("out", "the plain record to write")), Opt("spacing", "shipped bytes between checkpoints", Type::Int),
          AsPath(Opt("side", "a side input the description reads (again for each more, in order: --side a --side b)")) },
        { "coding expand ~/x/BSA105.json Textures1.vgcq Textures1.content Textures1.vgcr" },
        { "coding::ExpandInto", "coding::CodedByteSource::predicted", "coding::CodedByteSource::lastError" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const coding::Description D = Described(Command::Str(A, "description"));
            auto Desc = Map(Command::Str(A, "description")), Rec = Map(Command::Str(A, "record")), Con = Map(Command::Str(A, "content"));
            std::string Err;
            const auto SideF = SideFiles(A);
            auto Probe = coding::CodedByteSource::Create(Desc, Rec, Con, 0, Err, SideF);
            if (!Probe) throw std::runtime_error("refused: " + Err);
            const uint64_t Sn = Probe->size(), Cn = Con->size();
            Probe.reset();
            const uint64_t Spacing = A.contains("spacing") ? static_cast<uint64_t>(Command::Int(A, "spacing")) : coding::SuggestedSpacing(D, Sn, true);
            void *Sb = ::mmap(nullptr, Sn + 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            void *Cb = ::mmap(nullptr, Cn + 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (Sb == MAP_FAILED || Cb == MAP_FAILED) throw std::runtime_error("cannot reserve the buffers");
            struct Unmap { void *P; size_t N; ~Unmap() { if (P != MAP_FAILED) ::munmap(P, N); } } U1{ Sb, Sn + 1 }, U2{ Cb, Cn + 1 };
            std::vector<uint8_t> Plain;
            const double T0 = Now();
            if (!coding::ExpandInto(Desc, Rec, Con, static_cast<uint8_t *>(Sb), Sn, static_cast<uint8_t *>(Cb), Cn, Spacing, Plain, Err, SideF))
                throw std::runtime_error("refused: " + Err);
            Spit(Command::Str(A, "out"), Plain.data(), Plain.size());
            return json{{"shipped", Sn}, {"predicted_record", Rec->size()}, {"plain_record", Plain.size()}, {"spacing", Spacing}, {"seconds", Now() - T0}};
        }, {} });

    const auto Coded = [](const json &A, uint64_t Expect) {
        std::string Err;
        auto S = coding::CodedByteSource::Create(Map(Command::Str(A, "description")), Map(Command::Str(A, "record")),
                                                 Map(Command::Str(A, "content")), Expect, Err, SideFiles(A));
        if (!S) throw std::runtime_error("refused: " + Err);
        return S;
    };
    Command::Register({
        "coding verify", "rebuild the shipped bytes through the read path (checkpoints, copy runs, the pool) and compare",
        "Every byte, front to back, as a game reading the mounted file would get it. Exit status says identical or not.",
        { AsPath(Pos("description", "a description JSON, or a node whose CODED layers carry one")), AsPath(Pos("record", "the record")), AsPath(Pos("content", "the content")),
          AsPath(Pos("shipped", "the shipped file to compare with")), AsPath(Opt("side", "a side input the description reads (again for each more, in order: --side a --side b)")) },
        { "coding verify ~/x/BSA105.json Interface.vgcr Interface.content 'Skyrim - Interface.bsa'" },
        { "coding::CodedByteSource::Create", "coding::CodedByteSource::pread", "coding::CodedByteSource::prefetch",
          "coding::CodedByteSource::size", "coding::CodedByteSource::checkpoints", "coding::CodedByteSource::segmentsDecoded",
          "coding::CodedByteSource::bytesGenerated" }, Needs::Config, false,
        [Coded](Command::Context &, const json &A) {
            MmapByteSource W;
            if (!W.Map(Command::Str(A, "shipped"))) throw Command::BadArgs("cannot read " + Command::Str(A, "shipped"));
            auto S = Coded(A, W.n);
            const double T = ReadThrough(*S, W.p, nullptr);
            return json{{"identical", true}, {"bytes", S->size()}, {"seconds", T}, {"mb_per_s", T > 0 ? S->size() / T / 1e6 : 0.0},
                        {"checkpoints", S->checkpoints()}, {"segments_decoded", S->segmentsDecoded()}, {"bytes_generated", S->bytesGenerated()}};
        }, {} });

    Command::Register({
        "coding decoded-mint", "decode a stored stream (a CHD, an RVZ) into what its description decodes, and refuse unless that is the expected file",
        "A DECODED layer (ISA 10) is the bytes its description decodes from a stored stream: the stream is kept as it ships, "
        "the decoded file (the Redump bin a CHD holds) is the layer's. Its record holds only checkpoints (the decoder's state "
        "at MARKs every --spacing decoded bytes, default 1 MiB). Nothing is written unless the decode is the expected file.",
        { AsPath(Pos("description", "a description JSON, or a node whose CODED layers carry one")), AsPath(Pos("stream", "the stored stream")),
          AsPath(Pos("expected", "the file it must decode to")), AsPath(Pos("record", "the record to write")),
          Opt("spacing", "decoded bytes between checkpoints", Type::Int), AsPath(Opt("side", "a side input the description reads (again for each more, in order: --side a --side b)")) },
        { "coding decoded-mint 'CHD v5 CD decoded v1.json' disc.chd 'Disc (Track 1).bin' disc.vgdr" },
        { "coding::MintDecoded" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const coding::Description D = Described(Command::Str(A, "description"));
            MmapByteSource S, E;
            if (!S.Map(Command::Str(A, "stream"))) throw Command::BadArgs("cannot read " + Command::Str(A, "stream"));
            if (!E.Map(Command::Str(A, "expected"))) throw Command::BadArgs("cannot read " + Command::Str(A, "expected"));
            const auto SideF = SideFiles(A); const auto Sides = SideSpans(SideF);
            if (A.contains("spacing") && (Command::Int(A, "spacing") < 1 || Command::Int(A, "spacing") > (64 << 20))) throw Command::BadArgs("--spacing: 1 to 67108864 bytes");
            const uint64_t Spacing = A.contains("spacing") ? static_cast<uint64_t>(Command::Int(A, "spacing")) : (1u << 20);
            //room for the decode: what it must make, and as much again (a format writes then cuts: a track's padding)
            const size_t Cap = static_cast<size_t>(std::min<uint64_t>(coding::MaxContent(D), 2 * E.n + (64u << 20)));
            void *Buf = ::mmap(nullptr, Cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (Buf == MAP_FAILED) throw std::runtime_error("cannot reserve the decode's buffer");
            struct Unmap { void *P; size_t N; ~Unmap() { ::munmap(P, N); } } U{ Buf, Cap };
            std::vector<uint8_t> Rec; std::string Err; size_t Len = 0;
            const double T0 = Now();
            if (!coding::MintDecoded(D, S.p, static_cast<size_t>(S.n), static_cast<uint8_t *>(Buf), Cap, Spacing, E.p, static_cast<size_t>(E.n), Len, Rec, Err, Sides))
                throw std::runtime_error("refused: " + Err);
            Spit(Command::Str(A, "record"), Rec.data(), Rec.size());
            return json{{"description", D.name}, {"stream", S.n}, {"decoded", Len}, {"record", Rec.size()}, {"spacing", Spacing},
                        {"seconds", Now() - T0}, {"decodes_to", "the expected file"}};
        }, {} });

    Command::Register({
        "coding decoded-verify", "read a DECODED layer back through the read path (checkpoints, segments) and compare with the expected file",
        "Every byte, front to back, as a game or an emulator reading the mounted file would get it.",
        { AsPath(Pos("description", "a description JSON, or a node whose CODED layers carry one")), AsPath(Pos("record", "the record")),
          AsPath(Pos("stream", "the stored stream")), AsPath(Pos("expected", "the file it must read as")),
          AsPath(Opt("side", "a side input the description reads (again for each more, in order: --side a --side b)")) },
        { "coding decoded-verify 'CHD v5 CD decoded v1.json' disc.vgdr disc.chd 'Disc (Track 1).bin'" },
        { "coding::DecodedByteSource::Create", "coding::DecodedByteSource::pread", "coding::DecodedByteSource::size",
          "coding::DecodedByteSource::checkpoints", "coding::DecodedByteSource::lastError" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            MmapByteSource E;
            if (!E.Map(Command::Str(A, "expected"))) throw Command::BadArgs("cannot read " + Command::Str(A, "expected"));
            const coding::Description D = Described(Command::Str(A, "description"));
            const auto B = coding::Serialize(D);
            auto Stream = std::make_shared<MmapByteSource>();
            if (!Stream->Map(Command::Str(A, "stream"))) throw Command::BadArgs("cannot read " + Command::Str(A, "stream"));
            std::string Err;
            auto S = coding::DecodedByteSource::Create(std::make_shared<MemByteSource>(B), Map(Command::Str(A, "record")), Stream, Err, SideFiles(A));
            if (!S) throw std::runtime_error("refused: " + Err);
            if (S->size() != E.n) throw std::runtime_error("it decodes to " + std::to_string(S->size()) + " bytes, the expected file is " + std::to_string(E.n));
            std::vector<uint8_t> Bf(8u << 20); const double T0 = Now();
            for (uint64_t O = 0; O < S->size(); O += Bf.size()) {
                const size_t N = static_cast<size_t>(std::min<uint64_t>(Bf.size(), S->size() - O));
                if (!S->preadAll(Bf.data(), N, O)) throw std::runtime_error("read failed at " + std::to_string(O) + ": " + S->lastError());
                if (std::memcmp(Bf.data(), E.p + O, N)) throw std::runtime_error("DIFFERENT in [" + std::to_string(O) + ", " + std::to_string(O + N) + ")");
            }
            const double T = Now() - T0;
            //and cold, from its end: a reader seeking first far into the file (an emulator's FMV) walks from checkpoints
            if (S->size()) {
                auto C = coding::DecodedByteSource::Create(std::make_shared<MemByteSource>(B), Map(Command::Str(A, "record")), Stream, Err, SideFiles(A));
                uint8_t Last = 0;
                if (!C || !C->preadAll(&Last, 1, C->size() - 1) || Last != E.p[E.n - 1]) throw std::runtime_error("a cold read of its last byte fails: " + (C ? C->lastError() : Err));
            }
            return json{{"identical", true}, {"bytes", S->size()}, {"seconds", T}, {"mb_per_s", T > 0 ? S->size() / T / 1e6 : 0.0}, {"checkpoints", S->checkpoints()}};
        }, {} });

    Command::Register({
        "coding cat", "rebuild the shipped bytes into a file",
        "", { AsPath(Pos("description", "a description JSON, or a node whose CODED layers carry one")), AsPath(Pos("record", "the record")), AsPath(Pos("content", "the content")),
              AsPath(Pos("out", "the file to write")), AsPath(Opt("side", "a side input the description reads (again for each more, in order: --side a --side b)")) },
        { "coding cat ~/x/BSA105.json Interface.vgcr Interface.content rebuilt.bsa" },
        { "coding::CodedByteSource::Create" }, Needs::Config, false,
        [Coded](Command::Context &, const json &A) {
            auto S = Coded(A, 0);
            const std::string Path = Command::Str(A, "out"), Tmp = Path + ".part";
            std::FILE *Out = std::fopen(Tmp.c_str(), "wb");
            if (!Out) throw std::runtime_error("cannot write " + Path);
            double T = 0;
            try { T = ReadThrough(*S, nullptr, Out); }
            catch (...) { std::fclose(Out); std::remove(Tmp.c_str()); throw; }
            if (std::fclose(Out) != 0 || std::rename(Tmp.c_str(), Path.c_str()) != 0)
            { std::remove(Tmp.c_str()); throw std::runtime_error("cannot write " + Path); }
            return json{{"bytes", S->size()}, {"seconds", T}};
        }, {} });

    Command::Register({
        "coding deflate-split", "split one raw deflate stream into its decoded content and its decisions (the deflate layer)",
        "The hand-wired deflate layer the mount reads: refused unless the stream is exactly one complete raw deflate stream "
        "and the split rebuilds it byte for byte.",
        { AsPath(Pos("stream", "a raw deflate stream")), AsPath(Pos("decisions", "the decisions to write")), AsPath(Pos("content", "the content to write")) },
        { "coding deflate-split member.deflate member.dec member.content" },
        { "deflatelayer::DeflateDecisions" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const auto S = Slurp(Command::Str(A, "stream"));
            std::vector<uint8_t> Dec, Content;
            std::string Err;
            if (!deflatelayer::DeflateDecisions(S.data(), S.size(), Dec, Content, Err)) throw std::runtime_error("refused: " + Err);
            Spit(Command::Str(A, "decisions"), Dec.data(), Dec.size());
            Spit(Command::Str(A, "content"), Content.data(), Content.size());
            return json{{"stream", S.size()}, {"decisions", Dec.size()}, {"content", Content.size()}};
        }, {} });

    Command::Register({
        "coding deflate-verify", "rebuild a raw deflate stream from its decisions and content through the deflate layer, and compare",
        "", { AsPath(Pos("decisions", "the decisions")), AsPath(Pos("content", "the content")), AsPath(Pos("stream", "the stream to compare with")) },
        { "coding deflate-verify member.dec member.content member.deflate" },
        { "deflatelayer::DeflateByteSource::Create", "deflatelayer::DeflateByteSource::pread", "deflatelayer::DeflateByteSource::size",
          "deflatelayer::DeflateByteSource::blocks" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            MmapByteSource W;
            if (!W.Map(Command::Str(A, "stream"))) throw Command::BadArgs("cannot read " + Command::Str(A, "stream"));
            std::string Err;
            auto S = deflatelayer::DeflateByteSource::Create(Map(Command::Str(A, "decisions")), Map(Command::Str(A, "content")), W.n, Err);
            if (!S) throw std::runtime_error("refused: " + Err);
            const double T = ReadThrough(*S, W.p, nullptr);
            return json{{"identical", true}, {"bytes", S->size()}, {"blocks", S->blocks()}, {"seconds", T}};
        }, {} });
}
