// `VidyaGod build10 …` — the builder (spec 29): gen 10 packages made inside the application, one commit at a time.
// A commit is one node and the unit that makes the CIDs it names that nothing made yet; the content store keeps what
// is known (which unit makes a CID, every piece's digest) on the SSD.

#include "vgthreads.h"
#include "command.h"
#include "cmdutil.h"
#include "apppaths.h"
#include "cid.h"
#include "commit.h"
#include "fold.h"
#include "manifestmodel.h"
#include "nodelower.h"
#include "viewsource.h"
#include "decoders.h"
#include "parallel.h"
#include <thread>
#include <deque>
#include <condition_variable>
#include <future>
#include "storedsource.h"
#include "cidcache.h"
#include "commonutils.h"
#include "node10.h"
#include "resolve.h"
#include "state.h"
#include "cidstore.h"
#include "delta3.h"
#include "treelayer.h"
#include "d3proof.h"
#include "anchor.h"
#include "plan.h"
#include "hasher.h"
#include "sha256x8.h"
#include "store.h"
#include "unit.h"
#include "vgdelta.h"
#include <zstd.h>

#include <chrono>
#include <unistd.h>
#include <fcntl.h>
#include <csignal>
#include <execinfo.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <unordered_set>
#include <sstream>
#include <vector>

// The builder's heap on the SSD (src/cli/ssdheap.cpp, part of the program only: absent in the tests, which keep the C
// library's heap). VG_NO_SSDHEAP=1 leaves it off.
extern "C" bool vg_ssdheap_enable(const char *Dir, char *Why, size_t WhyLen) __attribute__((weak));
extern "C" uint64_t vg_ssdheap_bytes(void) __attribute__((weak));
extern "C" uint64_t vg_ssdheap_memory(void) __attribute__((weak));
extern "C" uint64_t vg_ssdheap_kept(void) __attribute__((weak));
namespace
{
// A fault in a mapping (a full disk under a sparse file written through its mapping, a mapped file cut short under a
// reader) ended a build with a bare signal and nothing in its log: Bloodborne, eight hours in, 25 December. The fault
// now says where: the address, the mapping of /proc/self/maps that holds it (so which file), the free space left, and
// the stack. Then the signal's own action, so the exit is the same.
void FaultReport(int Sig, siginfo_t *Info, void *)
{
    char B[512];
    const unsigned long long A = reinterpret_cast<unsigned long long>(Info ? Info->si_addr : nullptr);
    int N = std::snprintf(B, sizeof B, "\nfault: signal %d code %d at address %llx\n", Sig, Info ? Info->si_code : 0, A);
    if (N > 0) (void)!::write(2, B, static_cast<size_t>(N));
    const int Fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (Fd >= 0)
    {
        static char Buf[1 << 16];
        char Line[1024]; size_t L = 0;
        for (;;)
        {
            const ssize_t R = ::read(Fd, Buf, sizeof Buf);
            if (R <= 0) break;
            for (ssize_t I = 0; I < R; ++I)
            {
                if (Buf[I] != '\n') { if (L + 1 < sizeof Line) Line[L++] = Buf[I]; continue; }
                Line[L] = 0;
                unsigned long long Lo = 0, Hi = 0;
                if (std::sscanf(Line, "%llx-%llx", &Lo, &Hi) == 2 && A >= Lo && A < Hi)
                {
                    (void)!::write(2, "fault: in the mapping ", 22); (void)!::write(2, Line, L); (void)!::write(2, "\n", 1);
                    N = std::snprintf(B, sizeof B, "fault: %llu MiB into it\n", (A - Lo) >> 20);
                    if (N > 0) (void)!::write(2, B, static_cast<size_t>(N));
                }
                L = 0;
            }
        }
        ::close(Fd);
    }
    void *Stack[64];
    const int Depth = ::backtrace(Stack, 64);
    ::backtrace_symbols_fd(Stack, Depth, 2);
    struct sigaction Def {};
    Def.sa_handler = SIG_DFL;
    ::sigaction(Sig, &Def, nullptr);
    ::raise(Sig);
}
void ReportFaults()
{
    static bool Once = false;
    if (Once) return;
    Once = true;
    void *Warm[2]; (void)::backtrace(Warm, 2);               // (loads what backtrace needs now, not inside the handler)
    static char Alt[1 << 16];
    stack_t Ss {}; Ss.ss_sp = Alt; Ss.ss_size = sizeof Alt;
    ::sigaltstack(&Ss, nullptr);                              // (the first thread's; another thread's fault uses its own stack)
    struct sigaction Act {};
    Act.sa_sigaction = FaultReport;
    Act.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    for (int S : { SIGBUS, SIGSEGV }) ::sigaction(S, &Act, nullptr);
}
// What a proof's reader keeps parsed: much when the heap is on the builder's disk (kept there, a record is written
// once; let go and parsed again, it is written again and again), a gibibyte when the heap is memory.
uint64_t ProofTables() { return vg_ssdheap_enable && !std::getenv("VG_NO_SSDHEAP") ? 32ull << 30 : 1ull << 30; }
void HeapOnTheSsd(const std::string &Dir)
{
    ReportFaults();
    if (!vg_ssdheap_enable || std::getenv("VG_NO_SSDHEAP")) return;
    char Why[512] = "";
    if (!vg_ssdheap_enable(Dir.c_str(), Why, sizeof Why)) std::fprintf(stderr, "the heap stays in memory: %s\n", Why);
}
}

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;
using namespace CmdUtil;

namespace
{
double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
std::string StoreDir() { return (AppPaths::DataRoot() / "CACHE" / "store").string(); }
}

VG_COMMANDS
{
    using Command::Pos;
    using Command::Opt;
    using Command::Flag;
    using Command::AsPath;
    using Command::Type;
    Command::RegisterGroup("build10", "the builder: gen 10 packages made in the app, one commit (a node and its storage) at a time (spec 29)");

    Command::Register({
        "build10 hash", "a file's content CID and piece digests, hashed in place eight pieces at a time",
        "The builder's hasher: the file is mapped, never copied, its 256 KiB pieces hashed in batches of eight (AVX2 "
        "SHA-256 lanes) by --threads threads in file order, the pages dropped behind them. The CID is folded from the "
        "piece digests and equals `cids folder --file`'s. --pieces: every piece's digest.",
        { AsPath(Pos("file", "the file to hash")), Opt("threads", "threads (0: as many as the machine has)", Type::Int),
          Flag("pieces", "list every piece's SHA-256"), Flag("fingerprints", "also count its sampled chunk fingerprints (the match index's)") },
        { "build10 hash game.bin", "build10 hash disc.iso --threads 4 --pieces" },
        { "Build::HashFile", "Cid::OfPieces", "Build::SampleFingerprints" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const double T0 = Now();
            std::string Err;
            std::vector<uint64_t> Fp;
            const Build::Hashed H = Build::HashFile(Command::Str(A, "file"), static_cast<unsigned>(A.value("threads", 0)), &Err,
                                                    Command::Bool(A, "fingerprints", false) ? &Fp : nullptr);
            if (H.Cid.empty()) throw std::runtime_error(Err.empty() ? "cannot hash " + Command::Str(A, "file") : Err);
            const double S = Now() - T0;
            json Out = { {"cid", H.Cid}, {"size", H.Size}, {"pieces", H.Pieces.size()}, {"seconds", S}, {"mb_per_s", S > 0 ? H.Size / S / 1e6 : 0.0} };
            if (Command::Bool(A, "fingerprints", false)) Out["fingerprints"] = Fp.size();
            if (Command::Bool(A, "pieces", false))
            {
                static const char *X = "0123456789abcdef";
                json L = json::array();
                for (const auto &D : H.Pieces) { std::string Hx; for (unsigned char C : D) { Hx += X[C >> 4]; Hx += X[C & 15]; } L.push_back(Hx); }
                Out["piece_digests"] = std::move(L);
            }
            return Out;
        }, {} });

    Command::Register({
        "build10 read-bench", "how fast a version is flattened from its records and its files read through the map",
        "What a launch does before the app starts (decision 39): the records down the node's chain folded into one map in "
        "memory, then every file of the version read whole through it. Reports the time to flatten (by stage), the map's "
        "size, the time to first byte and to read everything, and the memory held. Nothing is written.",
        { AsPath(Pos("node", "a node file of the package")),
          Flag("check", "hold every byte against the same file read by the walk down the records (slow on a deep chain)") },
        { "build10 read-bench ~/stage/VidyaGod/[320]\\ Minecraft/mc_15w32a.json" },
        { "delta3::IsDelta", "delta3::Reader::flatten", "delta3::Reader::flatList", "delta3::Reader::openFlat", "delta3::Reader::flatKeep", "delta3::Reader::flatSize",
          "delta3::Reader::openByRecord", "delta3::Reader::lastReadError", "delta3::Reader::newsOf", "delta3::Reader::fileFor", "delta3::Reader::readByRecord" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const fs::path Node = Command::Str(A, "node");
            std::string Err;
            std::string Stem = Node.stem().string();
            while (!Stem.empty() && Stem.front() == '.') Stem.erase(0, 1);
            const fs::path Tree = Node.parent_path() / ((Stem.empty() ? std::string("unit") : Stem) + ".vgtz");
            const std::string NodeCid = Cid::OfFile(Node.string());
            if (!delta3::IsDelta(Tree.string())) throw Command::BadArgs(Tree.string() + ": the node has no version 3 delta beside it");
            // DECISION 39: the version flattened in memory from its records, as a launch does before the app starts; then
            // every file read through the map
            delta3::Reader Rd;
            delta3::Reader::FlatStats Fs;
            const double T0 = Now();
            const auto Fm = Rd.flatten(Tree.string(), Err, NodeCid, &Fs);
            if (!Fm) throw std::runtime_error(Err);
            const double T1 = Now();
            std::vector<delta3::Listed> Es;
            if (!Rd.flatList(Fm, Es, Err)) throw std::runtime_error(Err);
            uint64_t KPaths = 0, KFrag = 0, KBytes = 0;
            {   // (only the version's own files kept: what a launch holds)
                std::vector<std::string> Keep;
                for (const delta3::Listed &E : Es) if (E.kind == 0) Keep.push_back(E.path);
                Rd.flatKeep(Fm, Keep);
                Rd.flatSize(Fm, KPaths, KFrag, KBytes);
            }
            const double T2 = Now();
            auto Peak = [] { long Rss = 0; std::ifstream St("/proc/self/status"); for (std::string L2; std::getline(St, L2);) if (L2.rfind("VmHWM:", 0) == 0) Rss = std::atol(L2.c_str() + 6) / 1024; return Rss; };
            const long RssFlat = Peak();
            const bool Check = Command::Bool(A, "check", false);
            uint64_t Bytes = 0, Files = 0, Same = 0;
            double First = -1;
            std::vector<char> Buf(1u << 20), B2(1u << 20);
            for (const delta3::Listed &E : Es)
            {
                if (E.kind != 0) continue;
                ++Files;
                auto B = Rd.openFlat(Fm, E.path, Err);
                if (!B) throw std::runtime_error(E.path + ": " + Err);
                if (B->size() != E.size) throw std::runtime_error(E.path + ": the map makes " + std::to_string(B->size()) + " bytes, its listing says " + std::to_string(E.size));
                std::shared_ptr<ByteSource> Other;
                if (Check) { Other = Rd.openByRecord(Tree.string(), E.path, Err, NodeCid); if (!Other) throw std::runtime_error(E.path + ": " + Err); }
                bool Eq = true;
                for (uint64_t At = 0; At < B->size();)
                {
                    const size_t N = static_cast<size_t>(std::min<uint64_t>(Buf.size(), B->size() - At));
                    if (!B->preadAll(Buf.data(), N, At)) throw std::runtime_error(E.path + ": does not read through the map");
                    if (Check && (!Other->preadAll(B2.data(), N, At) || std::memcmp(Buf.data(), B2.data(), N) != 0)) Eq = false;
                    if (First < 0) First = Now() - T2;
                    At += N; Bytes += N;
                }
                Same += Eq;
            }
            const double T3 = Now();
            return json{ {"files", Files}, {"entries", Es.size()}, {"bytes", Bytes}, {"flatten_seconds", T1 - T0}, {"list_seconds", T2 - T1}, {"read_seconds", T3 - T2}, {"first_byte_seconds", First},
                         {"mb_per_second", T3 > T2 ? Bytes / 1048576.0 / (T3 - T2) : 0.0},
                         {"records", Fs.records}, {"record_bytes", Fs.recordBytes}, {"record_text_bytes", Fs.textBytes}, {"record_entries", Fs.entries}, {"record_pieces", Fs.pieces},
                         {"map_paths", Fs.paths}, {"map_fragments", Fs.fragments}, {"kept_paths", KPaths}, {"kept_fragments", KFrag}, {"kept_bytes", KBytes},
                         {"stages", { {"chain", Fs.chainS}, {"decompress", Fs.unzS}, {"index", Fs.indexS}, {"fold", Fs.foldS}, {"commit", Fs.commitS} }},
                         {"checked_against_the_walk", Check}, {"files_same", Check ? json(Same) : json()}, {"peak_memory_after_flatten_mb", RssFlat}, {"peak_memory_mb", Peak()} };
        }, {} });

    Command::Register({
        "build10 anchor-probe", "how big a version's delta is when its changed files are matched against its parent's whole content",
        "The anchor delta of PLAN_REBUILD.md 4d, measured before it is built: the parent node's files laid end to end as one "
        "base, the version's changed files (a CID the parent does not hold) end to end as the target, through the gen 9 "
        "encoder (COPY from anywhere in the base, ADD new bytes in zstd blocks). Reports the delta's bytes, its copy and add "
        "segments, the changed files and their raw bytes. Nothing is written.",
        { AsPath(Pos("package", "the package folder holding both nodes")), Pos("node", "the version's node label"),
          Pos("parent", "its parent's node label"),
          AsPath(Opt("from", "other folders whose storage makes files (as build10 repack)")) },
        { "build10 anchor-probe ~/stage/VidyaGod/[320]\\ Minecraft mc_20w07a mc_20w06a --from ~/harvest" },
        { "vgdelta::GenerateDeltaToFile" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const fs::path Pkg = Command::Str(A, "package");
            std::vector<std::string> From{ Pkg.string() };
            if (A.contains("from")) { std::stringstream Fs(Command::Str(A, "from")); for (std::string F; std::getline(Fs, F, ':');) if (!F.empty()) From.push_back(F); }
            const std::string CacheDir = (AppPaths::DataRoot() / "CACHE" / "cids").string();
            auto Load = [&](const std::string &Label, std::unique_ptr<Build::StoredSource> *Src, std::vector<Build::SourceEntry> *L) {
                std::ifstream In(Pkg / (Label + ".json"), std::ios::binary);
                const json J = Node10::ParseFlat(std::string(std::istreambuf_iterator<char>(In), {}));
                if (J.is_discarded()) throw std::runtime_error(Label + ": no such node");
                std::string Err;
                *Src = Build::StoredSource::Open(J, From, CacheDir, Pkg.string() + "/.vgbuild-probe-" + std::to_string(::getpid()) + Label, Label, &Err);
                if (!*Src) throw std::runtime_error(Label + ": " + Err);
                (*Src)->List(L, &Err);
            };
            std::unique_ptr<Build::StoredSource> VS, PS;
            std::vector<Build::SourceEntry> VL, PL;
            Load(Command::Str(A, "node"), &VS, &VL);
            Load(Command::Str(A, "parent"), &PS, &PL);
            std::vector<std::unique_ptr<Build::Flat>> Keep;
            std::vector<std::pair<const uint8_t *, size_t>> Bases;
            std::set<std::string> ParentCids;
            uint64_t BaseBytes = 0;
            std::string Err;
            for (const auto &E : PL)
            {
                if (E.K != Build::StateEntry::File) continue;
                ParentCids.insert(PS->Recipe(E));
                auto F = PS->Bytes(E, &Err);
                if (!F) throw std::runtime_error(E.Path + ": " + Err);
                if (F->N) Bases.emplace_back(F->P, static_cast<size_t>(F->N));
                BaseBytes += F->N;
                Keep.push_back(std::move(F));
            }
            std::string Target;
            uint64_t Changed = 0;
            for (const auto &E : VL)
            {
                if (E.K != Build::StateEntry::File || ParentCids.count(VS->Recipe(E))) continue;
                auto F = VS->Bytes(E, &Err);
                if (!F) throw std::runtime_error(E.Path + ": " + Err);
                Target.append(reinterpret_cast<const char *>(F->P), static_cast<size_t>(F->N));
                ++Changed;
            }
            const double T0 = Now();
            const std::string Out = Pkg.string() + "/.vgbuild-probe-" + std::to_string(::getpid()) + ".vgdelta";
            if (!vgdelta::GenerateDeltaToFile(Bases, reinterpret_cast<const uint8_t *>(Target.data()), Target.size(), Out, Err))
                throw std::runtime_error("the delta: " + Err);
            const double S = Now() - T0;
            std::ifstream D(Out, std::ios::binary);
            const std::string Bytes((std::istreambuf_iterator<char>(D)), {});
            std::error_code Ec;
            fs::remove(Out, Ec);
            for (const char *L : { "node", "parent" }) fs::remove_all(Pkg.string() + "/.vgbuild-probe-" + std::to_string(::getpid()) + Command::Str(A, L), Ec);
            auto U32 = [&](size_t At) { uint32_t V = 0; for (int I = 3; I >= 0; --I) V = V << 8 | static_cast<unsigned char>(Bytes[At + I]); return V; };
            // the same target through zstd at level 19 with the whole base as its prefix (near-copies and the old bytes as
            // context, not only exact copies): what a matcher could reach
            std::string Joined;
            Joined.reserve(static_cast<size_t>(BaseBytes));
            for (const auto &[P0, N0] : Bases) Joined.append(reinterpret_cast<const char *>(P0), N0);
            uint64_t ZBytes = 0;
            {
                ZSTD_CCtx *Cx = ZSTD_createCCtx();
                int WLog = 10;
                while (WLog < 31 && (uint64_t(1) << WLog) < Joined.size() + Target.size()) ++WLog;
                ZSTD_CCtx_setParameter(Cx, ZSTD_c_compressionLevel, 19);
                ZSTD_CCtx_setParameter(Cx, ZSTD_c_windowLog, WLog);
                ZSTD_CCtx_setParameter(Cx, ZSTD_c_enableLongDistanceMatching, 1);
                ZSTD_CCtx_refPrefix(Cx, Joined.data(), Joined.size());
                std::string Zo(ZSTD_compressBound(Target.size()), '\0');
                ZSTD_outBuffer Ob{ Zo.data(), Zo.size(), 0 };
                ZSTD_inBuffer Ib{ Target.data(), Target.size(), 0 };
                if (ZSTD_compressStream2(Cx, &Ob, &Ib, ZSTD_e_end) == 0) ZBytes = Ob.pos;
                ZSTD_freeCCtx(Cx);
            }
            return json{ {"zstd_patch_bytes", ZBytes}, {"base_files", Bases.size()}, {"base_bytes", BaseBytes}, {"changed_files", Changed}, {"changed_bytes", Target.size()},
                         {"delta_bytes", Bytes.size()}, {"segments", Bytes.size() >= 44 ? U32(36) : 0}, {"add_blocks", Bytes.size() >= 44 ? U32(40) : 0},
                         {"seconds", S} };
        }, {} });

    Command::Register({
        "build10 bench", "how fast this machine hashes: scalar SHA-256, eight AVX2 lanes, the stream hasher, CRC-32",
        "Hashes --mib MiB of generated bytes in memory four ways, one thread each: scalar SHA-256 (what Cid::OfContent "
        "used), the eight-lane kernel the builder uses (and whether this CPU runs it), the stream hasher (bytes fed in odd "
        "chunks, as a decoder gives them), and the zip CRC-32 the unit writer computes. Nothing is read from disk.",
        { Opt("mib", "how many MiB to hash (default 256)", Type::Int) },
        { "build10 bench", "build10 bench --mib 64" },
        { "Build::Sha256x8", "Build::Sha256x8Scalar", "Build::Sha256x8Fast", "Build::HashPieces", "Cid::Sha256Into",
          "Build::PieceHasher::Feed", "Build::PieceHasher::Finish", "Build::Crc32" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const size_t N = static_cast<size_t>(std::max(8, A.value("mib", 256))) * 4;   // pieces of 256 KiB
            std::vector<unsigned char> D(N * Cid::PieceBytes);
            for (size_t I = 0; I < D.size(); ++I) D[I] = static_cast<unsigned char>((I * 2654435761u) >> 13);
            std::vector<Build::Digest> Out(N);
            auto Rate = [&](double S) { return S > 0 ? D.size() / S / 1e6 : 0.0; };
            double T0 = Now();
            for (size_t I = 0; I < N; ++I) Cid::Sha256Into(D.data() + I * Cid::PieceBytes, Cid::PieceBytes, Out[I].data());
            const double Scalar = Rate(Now() - T0);
            T0 = Now();
            Build::HashPieces(D.data(), N, Out.data());
            const double Lanes = Rate(Now() - T0);
            const unsigned char *Msg[8]; unsigned char Dg[8][32];
            for (int L = 0; L < 8; ++L) Msg[L] = D.data();
            Build::Sha256x8Scalar(Msg, 64, Dg);                    // (the fallback a CPU without AVX2 runs)
            Build::Sha256x8(Msg, 64, Dg);
            T0 = Now();
            Build::PieceHasher H;
            for (size_t At = 0; At < D.size();) { const size_t K = std::min<size_t>(D.size() - At, 100003); H.Feed(D.data() + At, K); At += K; }
            const Build::Hashed R = H.Finish();
            const double Stream = Rate(Now() - T0);
            T0 = Now();
            const uint32_t Crc = Build::Crc32(0, D.data(), D.size());
            const double CrcRate = Rate(Now() - T0);
            return json{ {"mib", D.size() >> 20}, {"avx2", Build::Sha256x8Fast()}, {"scalar_mb_s", Scalar}, {"lanes_mb_s", Lanes},
                         {"stream_mb_s", Stream}, {"crc32_mb_s", CrcRate}, {"cid", R.Cid}, {"crc32", Crc} };
        }, {} });

    Command::Register({
        "build10 commit", "commit a folder as one gen 10 node and the unit that makes what nothing made yet",
        "The folder's files (folders kept empty, links as links, executables marked 755) become one node, "
        "<package>/<label>.json, listing every file by size and CID; the CIDs no storage makes yet (the content store "
        "says which) become <package>/<label>.vgtz, a VGTREE 2 tree of new lines with seekable zstd adds. The unit is "
        "written first, then the node, then the store learns what they made: a reader never sees one without the "
        "other. --no-store: make every file, record nothing. --level: zstd's (any level reads the same; 3 is fast).",
        { AsPath(Pos("folder", "the folder to commit")), AsPath(Opt("package", "the package folder to write into", Type::String, true)),
          Opt("label", "the node's label (its file name)", Type::String, true), Opt("level", "zstd level for new bytes (default 19)", Type::Int),
          Flag("no-store", "do not use or update the content store"),
          AsPath(Opt("parent", "a node file of the package this build follows: the node TAKEs it and lists only what changed")),
          Opt("max-depth", "a changed file is not patched over a base this many patches deep (default 8)", Type::Int),
          Opt("threads", "at most this many threads (default: the machine's, up to 16)", Type::Int),
          Opt("min-free-gb", "refuse to start unless this much stays free on the package's disk after the commit (default 100)", Type::Int) },
        { "build10 commit ~/Games/Quake --package ~/stage/VidyaGod/[777]\\ Quake --label 'Quake 1.09'",
          "build10 commit ./1.1 --package ./pkg --label 'Game 1.1' --parent './pkg/Game 1.0.json'",
          "build10 commit ./build --package ./pkg --label 'Build 2026-12-18' --level 19" },
        { "Build::CommitFolder", "Build::EncName", "Build::UnitWriter::AddNew", "Build::UnitWriter::Finish", "Build::UnitWriter::Lines",
          "Build::UnitWriter::MemberBytes", "Build::Table::Open", "Build::Table::Put", "Build::Table::Get", "Build::Table::Flush",
          "Build::KeyOfCid", "Build::KeyOf", "Build::StateBuilder::Add", "Build::StateBuilder::Finish", "Build::StateId",
          "Build::FilesDiff", "Build::ApplyFiles", "Build::EntryOfValue",
          // (the commit's steps, plan.h, and what they write with)
          "Build::OpenBase", "Build::PackageKey", "Build::BaseOf::Holds", "Build::BaseOf::FlatP", "Build::BaseOf::FlatN", "Build::DecodeContainers",
          "Build::Resolve", "Build::Plan::Add", "Build::Plan::SetPieces", "Build::StoreNew", "Build::MakeNode", "Build::WriteRecord",
          "Build::KnownByRecipe", "Build::Forget", "Build::Arena::Take", "Build::Arena::Open", "Build::Arena::Writer::Write", "Build::Arena::Writer::Finish",
          "Build::Arena::Where", "Build::Arena::Used", "Build::Arena::Keep", "Build::PlainScratch", "Build::WriteLayout", "Build::ReadLayout", "Build::BaseOf::Spans",
          "Build::Source::WriteInto", "Build::BootId", "Build::AnchorId", "Build::Arena::Release", "Build::Arena::KeepOnly", "Build::Arena::OnDisk", "Build::CloseAgain", "Build::OpenFlat", "Build::CutRings", "Build::FallbackEnc", "Build::RecordKept", "Build::DiscEnc", "Build::ProveDecoded", "Build::JoinSets", "Build::Recognises", "Build::SetPhase", "Build::PhaseNow", "Build::PhaseOwner::PhaseOwner", "Build::PhaseOwner::~PhaseOwner", "Build::Gather::Append", "Build::Gather::Finish", "Build::Gather::Size",
          "Build::Anchor::Node", "Build::Anchor::Under", "Build::Anchor::Find", "Build::Anchor::FindCid", "Build::Anchor::Lower", "Build::Anchor::Laid", "Build::Anchor::LaidBefore", "Build::AnchorWriter::Add", "Build::AnchorWriter::Finish", "Build::StoreAnchor",
          "Build::WriteDelta", "delta3::RecordHead", "delta3::AppendEntry",
          "Build::Commit", "Build::FolderSource::List", "Build::FolderSource::Bytes", "Build::FolderSource::Name", "Build::MapFile",
          "Build::HashBytes", "Build::Source::List", "Build::Source::Bytes", "Build::Source::Facts", "Build::Source::Name" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const double T0 = Now();
            std::unique_ptr<Build::Table> Store;
            std::string Err;
            if (!Command::Bool(A, "no-store", false))
            {
                Store = Build::Table::Open(StoreDir(), &Err);
                if (!Store) throw std::runtime_error(Err);
            }
            Build::CommitResult R;
            Build::CommitOptions O;
            O.Level = A.value("level", 19);
            if (A.contains("parent")) O.Parent = Command::Str(A, "parent");
            O.CacheDir = (AppPaths::DataRoot() / "CACHE" / "cids").string();
            O.MinFree = static_cast<uint64_t>(A.value("min-free-gb", 100)) << 30;
            if (A.contains("max-depth")) O.MaxDepth = static_cast<unsigned>(A.value("max-depth", 8));
            O.Threads = static_cast<unsigned>(A.value("threads", 0));
            if (!Build::CommitFolder(Command::Str(A, "folder"), Command::Str(A, "package"), Command::Str(A, "label"), Store.get(), &R, &Err, O))
                throw std::runtime_error(Err);
            const double S = Now() - T0;
            return json{ {"node", R.Node}, {"node_cid", R.NodeCid}, {"unit", R.Unit.empty() ? json() : json(R.Unit)},
                         {"files", R.Files}, {"bytes", R.Bytes}, {"new_files", R.NewFiles}, {"new_bytes", R.NewBytes},
                         {"unit_bytes", R.UnitBytes}, {"listed", R.Listed}, {"patched", R.Patched}, {"state", R.State.empty() ? json() : json(R.State)},
                         {"seconds", S}, {"mb_per_s", S > 0 ? R.Bytes / S / 1e6 : 0.0} };
        }, {} });

    Command::Register({
        "build10 store", "the content store: what it knows about a CID, its size on disk, and merging its runs",
        "The store keeps the builder's facts in sorted runs on the SSD (<data root>/CACHE/store), newest winning, read "
        "through mmap with a Bloom filter per run. --cid: which unit makes it and how many piece digests are kept. "
        "--forget: drop what it knows of a CID (it is made again on the next commit that needs it). --compact: merge "
        "every run into one. --list N: the first N records.",
        { Opt("cid", "a content CID to look up"), Opt("forget", "a content CID to forget"), Flag("compact", "merge every run into one"),
          Opt("list", "list this many records", Type::Int) },
        { "build10 store", "build10 store --cid QmQbrjKN5vMPn5r6FPZ8x2mgzLJd15PHRGV5m2H6cHDx7P", "build10 store --compact" },
        { "Build::Table::Compact", "Build::Table::RunCount", "Build::Table::ForEach", "Build::Table::Erase", "Build::CidOfKey",
          "Build::Table::RunReads" },
        Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            std::string Err;
            auto T = Build::Table::Open(StoreDir(), &Err);
            if (!T) throw std::runtime_error(Err);
            json Out = { {"folder", StoreDir()} };
            if (A.contains("forget"))
            {
                Build::Key K;
                if (!Build::KeyOfCid(Command::Str(A, "forget"), &K)) throw Command::BadArgs("not a content CID: " + Command::Str(A, "forget"));
                T->Erase(K);
                T->Erase(Build::KeyOf(Build::KindNode, "made:" + Command::Str(A, "forget")));
                Out["forgot"] = Command::Str(A, "forget");
            }
            if (A.contains("cid"))
            {
                const std::string C = Command::Str(A, "cid");
                Build::Key K;
                if (!Build::KeyOfCid(C, &K)) throw Command::BadArgs("not a content CID: " + C);
                std::string P, M;
                json X = { {"cid", Build::CidOfKey(K)} };
                X["pieces"] = T->Get(K, &P) ? json(P.size() / 32) : json();
                X["made_by"] = T->Get(Build::KeyOf(Build::KindNode, "made:" + C), &M) ? json(M) : json();
                Out["lookup"] = X;
            }
            if (Command::Bool(A, "compact", false) && !T->Compact(&Err)) throw std::runtime_error(Err);
            if (A.contains("list"))
            {
                json L = json::array();
                long Left = A.value("list", 0);
                T->ForEach([&](const Build::Key &K, std::string_view V) {
                    const std::string C = Build::CidOfKey(K);
                    L.push_back({ {"key", C.empty() ? "kind " + std::to_string(K.B[0]) : C}, {"bytes", V.size()} });
                    return --Left > 0;
                });
                Out["records"] = std::move(L);
            }
            if (!T->Flush(&Err)) throw std::runtime_error(Err);
            Out["runs"] = T->RunCount();
            Out["run_reads"] = T->RunReads();                    // what this call's lookups cost
            uint64_t Bytes = 0;
            std::error_code Ec;
            for (const auto &E : fs::directory_iterator(StoreDir(), Ec)) if (E.is_regular_file(Ec)) Bytes += E.file_size(Ec);
            Out["bytes"] = Bytes;
            return Out;
        }, {} });

    // ---- SPEC_DELTA3: a delta looked at, read and proven from the command line (its text members printed as they are)
    Command::Register({
        "build10 delta show", "a version 3 delta as text: its record, and with --map the version it makes, flattened",
        "A delta (<name>.vgtz beside its node) makes one node from one base and its own new bytes (SPEC_DELTA3). Its RECORD "
        "is printed as it is written: one line an entry, its bytes as pieces of `new`, of the base (/path) and of this "
        "node's own anchor (./path), or a container closed from its content and record by whatever provides the capability "
        "named; a folder, a link, an entry that is gone. --map: the version flattened as a launch flattens it (the records "
        "down its chain folded into one map): every file, folder and link, and for each file where its bytes finally are.",
        { AsPath(Pos("delta", "a .vgtz file")), Flag("map", "the flattened version too"),
          Opt("limit", "at most this many map entries (default 200)", Type::Int) },
        { "build10 delta show './pkg/Game 1.1.vgtz'", "build10 delta show './pkg/Game 1.1.vgtz' --map --limit 20" },
        { "delta3::IsDelta", "delta3::HasMap", "delta3::Reader::record", "delta3::RecordText", "delta3::ParseRecord", "delta3::ParseHead", "delta3::Reader::head",
          "delta3::Reader::flatParts", "delta3::Roots", "delta3::ServedPath" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const std::string D = Command::Str(A, "delta");
            if (!delta3::IsDelta(D)) throw Command::BadArgs(D + " is not a version 3 delta");
            const uint64_t Limit = static_cast<uint64_t>(std::max<long long>(1, A.contains("limit") ? Command::Int(A, "limit", 200) : 200));
            delta3::Reader Rd;
            std::string Err;
            const auto Rec = Rd.record(D, Err);
            if (!Rec) throw std::runtime_error(Err);
            json Out = { {"delta", D}, {"node", Rec->node}, {"base", Rec->base == 'n' ? json{ {"node", Rec->baseCid} }
                                                             : Rec->base == 'f' ? json{ {"file", Rec->baseCid}, {"size", Rec->baseSize} } : json()},
                         {"plain", Rec->plain}, {"roots", Rec->roots}, {"entries", Rec->entries.size()}, {"record", delta3::RecordText(*Rec)} };
            if (Command::Bool(A, "map", false))
            {
                const auto Fm = Rd.flatten(D, Err, Rec->node);
                if (!Fm) throw std::runtime_error(Err);
                std::vector<delta3::Listed> Ls;
                if (!Rd.flatList(Fm, Ls, Err)) throw std::runtime_error(Err);
                json M = json::array();
                for (size_t I = 0; I < Ls.size() && I < Limit; ++I)
                {
                    std::string Root, Rel;
                    delta3::ServedPath(Ls[I].path, Root, Rel);
                    json X = { {"path", Ls[I].path}, {"root", Root}, {"served", Rel} };
                    if (Ls[I].kind == 1) X["folder"] = true;
                    else if (Ls[I].kind == 2) X["link"] = Ls[I].target;
                    else
                    {
                        X["size"] = Ls[I].size;
                        std::vector<delta3::Reader::FlatPartInfo> Ps;
                        Rd.flatParts(Fm, Ls[I].path, Ps);
                        json Pj = json::array();
                        for (const auto &P : Ps)
                            Pj.push_back(P.kind == 'z' ? json{ {"zeros", P.len} } : P.kind == 'n' ? json{ {"new_bytes_of", fs::path(P.delta).filename().string()}, {"from", P.off}, {"to", P.off + P.len} }
                                         : P.kind == 'f' ? json{ {"file", P.cid}, {"from", P.off}, {"to", P.off + P.len} } : json{ {"closed_by", P.cid} });
                        X["parts"] = std::move(Pj);
                    }
                    M.push_back(std::move(X));
                }
                Out["files"] = Ls.size();
                Out["map"] = std::move(M);
            }
            return Out;
        }, {} });

    Command::Register({
        "build10 delta cat", "one entry of a version 3 delta written out: through the map of its records, or by the walk",
        "The bytes of one anchor path of the delta's node (a file, or a part of a container: 'pak.zip#ZIP:a.png'), made by "
        "the reader from the package folder: the version flattened from its records, as a launch reads it. --walk: by "
        "the walk down the records instead (only the bytes read followed, nothing flattened). Its content CID is given, "
        "to compare with the node's.",
        { AsPath(Pos("delta", "a .vgtz file")), Opt("path", "an anchor path of its node", Type::String, true), Flag("walk", "by the walk down the records, not through the map"),
          AsPath(Opt("out", "the file to write", Type::String, true)) },
        { "build10 delta cat './pkg/Game 1.1.vgtz' --path data/big.bin --out /tmp/big.bin", "build10 delta cat './pkg/Game 1.1.vgtz' --path data/big.bin --walk --out /tmp/big.bin" },
        { "delta3::Reader::openByRecord", "delta3::Reader::flatten", "delta3::Reader::openFlat", "plugins::Provider" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const std::string D = Command::Str(A, "delta");
            delta3::Reader Rd;
            std::string Err;
            std::shared_ptr<ByteSource> S;
            std::shared_ptr<delta3::Reader::Flat> Fm;
            size_t Parts = 0;
            if (Command::Bool(A, "walk", false)) S = Rd.openByRecord(D, Command::Str(A, "path"), Err);
            else
            {
                Fm = Rd.flatten(D, Err);
                if (Fm) { S = Rd.openFlat(Fm, Command::Str(A, "path"), Err); std::vector<delta3::Reader::FlatPartInfo> Ps; if (Rd.flatParts(Fm, Command::Str(A, "path"), Ps)) Parts = Ps.size(); }
            }
            if (!S) throw std::runtime_error(Err);
            std::ofstream O(Command::Str(A, "out"), std::ios::binary | std::ios::trunc);
            std::vector<char> Buf(1u << 20);
            uint64_t At = 0;
            const std::string C = Cid::OfContent([&](char *B, size_t N) -> size_t {
                const size_t K = static_cast<size_t>(std::min<uint64_t>(N, S->size() - At));
                if (!K || !S->preadAll(B, K, At)) return 0;
                O.write(B, static_cast<std::streamsize>(K));
                At += K; return K; });
            if (At != S->size() || !O) throw std::runtime_error(Command::Str(A, "out") + ": not all of it could be read and written");
            return json{ {"bytes", At}, {"cid", C}, {"stored_pieces", Parts}, {"out", Command::Str(A, "out")} };
        }, {} });

    Command::Register({
        "build10 delta prove", "a node proven from its package folder alone: every file made by the reader and hashed against its CID",
        "The proof of SPEC_DELTA3, section 7, the one a repack runs for every node. The node's delta is beside it. Through its "
        "map and located lines (what a launch reads): every file of the node's whole state. Through the records alone: every "
        "file it lists and every part its record makes, each over its base's entries (found right when the base's own node is "
        "proven: give the package folder to prove every node, parents first; --deep walks one node's whole chain). And its "
        "record is its own node's, over a node it TAKEs. Nothing of the builder's is asked.",
        { AsPath(Pos("node", "a gen 10 node file, or a package folder: every node of it, parents first")),
          Flag("deep", "also make every listed file down its whole chain of records, to new bytes (an audit: slower the deeper the chain)"),
          Opt("threads", "at most this many threads (default: the machine's)", Type::Int),
          AsPath(Opt("must-hold", "with a package folder: a file of node names (file names without .json), one a line; the proof of each fails unless its whole state was held against its records (the nodes a repack wrote as a diff from their parent: its result lists them as diff_written)", Type::String)) },
        { "build10 delta prove './pkg/Game 1.1.json'", "build10 delta prove ./pkg", "build10 delta prove ./pkg --deep --threads 8" },
        { "Build::D3::Prover::Node", "delta3::Readable", "delta3::Complete", "Node10::FileAddress", "delta3::Reader::storageOf", "Build::Prepare", "Build::NewHashMemo", "delta3::Reader::baseFile", "delta3::Reader::pieces" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const fs::path N = Command::Str(A, "node");
            Build::D3::Prover P;
            P.KeepTables = ProofTables();
            P.Deep = Command::Bool(A, "deep", false);
            if (A.contains("threads") && A.value("threads", 0) > 0) vgthreads::SetLimit(static_cast<unsigned>(A.value("threads", 0)));   // (a proof beside a build takes its share)
            { std::error_code Hc; HeapOnTheSsd(fs::is_directory(N, Hc) ? N.string() : N.parent_path().empty() ? std::string(".") : N.parent_path().string()); }
            Build::D3::Prover::Result R;
            std::string Err, Why;
            std::error_code Ec;
            if (fs::is_directory(N, Ec))
            {   // a package folder: every node of it, each after the node it takes (a chain is proven parent first, so
                // what one prover keeps serves the next node), with the memory the process holds
                struct Nd { std::string File, Parent; std::vector<size_t> Kids; };
                std::vector<Nd> Ns;
                std::set<std::string> MustHold;
                if (A.contains("must-hold") && A["must-hold"].is_string() && !A["must-hold"].get<std::string>().empty())
                {
                    std::ifstream Mh(A["must-hold"].get<std::string>());
                    if (!Mh) throw std::runtime_error("--must-hold: " + A["must-hold"].get<std::string>() + " does not open");
                    for (std::string L; std::getline(Mh, L);) if (!L.empty()) MustHold.insert(L);
                }
                std::map<std::string, size_t> ByCid;
                std::vector<fs::path> Files;
                for (const auto &E : fs::directory_iterator(N, Ec)) if (E.path().extension() == ".json") Files.push_back(E.path());
                std::sort(Files.begin(), Files.end());
                for (const fs::path &F : Files)
                {
                    std::ifstream In(F, std::ios::binary);
                    const json J = Node10::ParseFlat(std::string(std::istreambuf_iterator<char>(In), {}));
                    if (!J.is_object()) continue;
                    Nd X; X.File = F.string();
                    if (J.contains("TAKE") && J["TAKE"].is_object()) for (auto It = J["TAKE"].begin(); It != J["TAKE"].end(); ++It) if (It.value().is_boolean() && It.value().get<bool>() && X.Parent.empty()) X.Parent = It.key();
                    ByCid[Cid::OfFile(F.string())] = Ns.size();
                    Ns.push_back(std::move(X));
                }
                std::vector<size_t> Stack, Order;
                for (size_t I = Ns.size(); I-- > 0;)
                    if (const auto It = ByCid.find(Ns[I].Parent); It != ByCid.end()) Ns[It->second].Kids.push_back(I);
                    else Stack.push_back(I);
                while (!Stack.empty())
                {
                    const size_t I = Stack.back(); Stack.pop_back();
                    Order.push_back(I);
                    for (const size_t K : Ns[I].Kids) Stack.push_back(K);
                }
                const auto T0 = std::chrono::steady_clock::now();
                uint64_t Done = 0, Files2 = 0, Bytes = 0, ByRecord = 0, Held = 0, NotWorkedOut = 0, NotHeld = 0;
                json NoState = json::array(), NoRecord = json::array();   // proven, but for their whole state: not worked out, or held by no record; each with why (the first fifty)
                long Peak = 0;
                double Said = 0, Before = 0;
                json Bad = json::array();
                for (const size_t I : Order)
                {
                    Build::D3::Prover::Result R2;
                    std::string E2;
                    bool Ok2 = P.Node(Ns[I].File, &R2, E2);
                    // (a node written as a diff from its parent is its parent's state and a few lines: a proof that did not
                    // hold its whole state has proven nothing of it. The repack's own proof says the same of them)
                    if (Ok2 && !R2.StateHeld && MustHold.count(fs::path(Ns[I].File).stem().string()))
                    { Ok2 = false; E2 = "written as a diff from its parent, and its whole state was not held (" + (!R2.NotProven.empty() ? R2.NotProven : R2.NotHeld) + ")"; }
                    if (Ok2)
                    {
                        ++Done; Files2 += R2.Files; Bytes += R2.Bytes; ByRecord += R2.ByRecord; Held += R2.StateHeld;
                        if (!R2.NotProven.empty()) { if (NotWorkedOut++ < 50) NoState.push_back({ {"node", Ns[I].File}, {"not_proven", R2.NotProven} }); }
                        if (!R2.NotHeld.empty()) { if (NotHeld++ < 50) NoRecord.push_back({ {"node", Ns[I].File}, {"not_held", R2.NotHeld} }); }
                    }
                    else Bad.push_back({ {"node", Ns[I].File}, {"error", E2} });
                    long Rss = 0;
                    { std::ifstream St("/proc/self/statm"); long Vm = 0; St >> Vm >> Rss; }
                    Rss = Rss * (::sysconf(_SC_PAGESIZE) / 1024) / 1024;
                    Peak = std::max(Peak, Rss);
                    // (said after every node that took a while, and every 25th: a package of twenty nodes, hours each, said nothing)
                    const double Now2 = std::chrono::duration<double>(std::chrono::steady_clock::now() - T0).count();
                    if ((Done + Bad.size()) % 25 == 0 || Now2 - Said >= 60)
                    {
                        std::fprintf(stderr, "prove %zu/%zu: %s in %.0f s; %.0f s in all, memory %ld MB\n", static_cast<size_t>(Done + Bad.size()), Order.size(),
                                     fs::path(Ns[I].File).stem().string().c_str(), Now2 - Before, Now2, Rss);
                        Said = Now2;
                    }
                    Before = Now2;
                }
                return json{ {"proven", Bad.empty() && Done == Ns.size()}, {"nodes", Ns.size()}, {"nodes_proven", Done}, {"not_proven", Bad}, {"whole_states_held", Held},
                             {"state_not_proven", { {"count", NotWorkedOut}, {"first", NoState} }}, {"state_not_held", { {"count", NotHeld}, {"first", NoRecord} }},
                             {"files", Files2}, {"checked_through_records", ByRecord},
                             {"bytes", Bytes}, {"seconds", std::chrono::duration<double>(std::chrono::steady_clock::now() - T0).count()}, {"peak_memory_mb", Peak} };
            }
            const bool Ok = P.Node(N.string(), &R, Err);
            std::string Stem = N.stem().string();
            while (!Stem.empty() && Stem.front() == '.') Stem.erase(0, 1);
            const bool Reads = delta3::Readable((N.parent_path() / ((Stem.empty() ? std::string("unit") : Stem) + ".vgtz")).string(), std::string(), Why);
            return json{ {"proven", Ok}, {"error", Ok ? json() : json(Err)},
                         // (its whole state, every file a launch would show: held against its records; or not, with why when it could not be worked out)
                         {"whole_state_held", Ok && R.StateHeld}, {"state_not_proven", R.NotProven.empty() ? json() : json("not proven: " + R.NotProven)},
                         {"state_not_held", R.NotHeld.empty() ? json() : json("worked out, and held against no record: " + R.NotHeld)},
                         {"files", R.Files}, {"checked_through_map", R.Checked}, {"checked_through_records", R.ByRecord}, {"parts_checked", R.Parts},
                         {"bytes", R.Bytes}, {"its_sources_are_here", Reads}, {"missing", Reads ? json() : json(Why)} };
        }, {} });

    Command::Register({
        "build10 delta anchor", "a node's anchor index, as the builder keeps it for the node's children: every entry, and where the flat anchor has it",
        "What a child's build starts from (SPEC_DELTA3, section 9b): every addressable entry of the node (files, containers, "
        "their contents, the bytes between members, records, members), with its CID, its size, and whether it is laid in the "
        "flat anchor the matcher reads (and where). Kept in the content store; it can be made again from the package's deltas.",
        { AsPath(Pos("node", "a gen 10 node file")), Opt("limit", "at most this many entries (default 50)", Type::Int), Flag("text", "the whole index as its text") },
        { "build10 delta anchor './pkg/Game 1.1.json'", "build10 delta anchor './pkg/Game 1.1.json' --limit 5" },
        { "Build::FetchAnchor", "Build::Anchor::Open", "Build::AnchorText", "Build::Anchor::Count", "Build::Anchor::At", "Build::Anchor::FlatSize", "Build::Anchor::LaidCount" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            std::string Err;
            auto T = Build::Table::Open(StoreDir(), &Err);
            if (!T) throw std::runtime_error(Err);
            const std::string C = Cid::OfFile(Command::Str(A, "node"));
            if (C.empty()) throw std::runtime_error("the content store has no anchor index of " + Command::Str(A, "node"));
            // (the store's copy, written out to be mapped, and removed when read)
            const std::string Tmp = (fs::temp_directory_path() / ("vg-anchor-" + std::to_string(::getpid()) + ".idx")).string();
            struct Gone { const std::string &P; ~Gone() { std::error_code Ec; fs::remove(P, Ec); } } Gone_{ Tmp };
            // (kept under the node's CID and its delta's own mark: the anchor of the delta beside this node file)
            const std::string Id = Build::AnchorId(C, Command::Str(A, "node"));
            if (Id.empty()) throw std::runtime_error(Command::Str(A, "node") + ": its delta is not beside it");
            if (!Build::FetchAnchor(*T, Id, Tmp, &Err)) throw std::runtime_error(Err);
            const auto X = Build::Anchor::Open(Tmp, &Err);
            if (!X) throw std::runtime_error(Err);
            json Es = json::array();
            const size_t Limit = static_cast<size_t>(std::max<long long>(1, A.contains("limit") ? Command::Int(A, "limit", 50) : 50));
            for (size_t I = 0; I < X->Count() && Es.size() < Limit; ++I)
            {
                const Build::Anchor::Entry E = X->At(I);
                Es.push_back({ {"address", std::string(E.Addr)}, {"cid", std::string(E.Cid)}, {"size", E.Size}, {"laid", E.Laid}, {"flat_at", E.Laid ? json(E.FlatAt) : json()} });
            }
            std::error_code Ec;
            json Out = { {"node", std::string(X->Node())}, {"entries", X->Count()}, {"laid", X->LaidCount()}, {"flat_anchor_bytes", X->FlatSize()}, {"index_bytes", fs::file_size(Tmp, Ec)}, {"first", std::move(Es)} };
            if (Command::Bool(A, "text", false)) Out["text"] = Build::AnchorText(*X);
            return Out;
        }, {} });

    Command::Register({
        "build10 state", "a node's resolved state: its files after TAKE and FILES, read from the content store",
        "A node's state is a Prolly tree in the content store, resolved once and kept under the node's CID (spec 29, "
        "section 5). --get PATH: one entry. --under PREFIX: the entries of a folder's subtree. --diff NODE: what changed "
        "from this node to another, read without opening the chunks they share. --leaves: how many leaf chunks it has.",
        { AsPath(Pos("node", "a gen 10 node file")), Opt("get", "one path (its gen 10 address)"), Opt("under", "a folder's entries (e.g. \"data/\")"),
          AsPath(Opt("diff", "another node file to compare with")), Opt("limit", "list at most this many entries (default 200)", Type::Int),
          Flag("leaves", "count its leaf chunks") },
        { "build10 state './pkg/Game 1.1.json'", "build10 state './pkg/Game 1.1.json' --diff './pkg/Game 1.0.json'",
          "build10 state x.json --under 'data/' --limit 20" },
        { "Build::NodeState", "Build::NodeStateKey", "Build::StateReader::Get", "Build::StateReader::ForEach", "Build::StateReader::ForEachFrom",
          "Build::StateReader::Count", "Build::StateReader::Ok", "Build::StateReader::Leaves", "Build::Diff", "Build::ValueOfEntry",
          "Build::ParseStateId", "Build::StateEntry::operator==" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            std::string Err;
            auto T = Build::Table::Open(StoreDir(), &Err);
            if (!T) throw std::runtime_error(Err);
            Build::StateRoot Root;
            if (!Build::NodeState(*T, Command::Str(A, "node"), &Root, &Err)) throw std::runtime_error(Err);
            Build::StateRoot Back;
            const bool RoundTrips = Build::ParseStateId(Build::StateId(Root), &Back) && Back == Root;
            Build::StateReader R(*T, Root);
            if (!R.Ok()) throw std::runtime_error("the state's root chunk is not in the store");
            json Out = { {"state", Build::StateId(Root)}, {"entries", R.Count()}, {"id_round_trips", RoundTrips} };
            const long Limit = A.value("limit", 200);
            if (A.contains("get"))
            {
                Build::StateEntry E;
                Out["get"] = R.Get(Command::Str(A, "get"), &E) ? Build::ValueOfEntry(E) : json();
            }
            if (A.contains("under"))
            {
                json L = json::object(); long N = 0;
                R.ForEachFrom(Command::Str(A, "under"), [&](const Build::StateEntry &E) { L[E.Path] = Build::ValueOfEntry(E); return ++N < Limit; });
                Out["under"] = std::move(L);
            }
            if (A.contains("diff"))
            {
                Build::StateRoot Other;
                if (!Build::NodeState(*T, Command::Str(A, "diff"), &Other, &Err)) throw std::runtime_error(Err);
                json L = json::object(); long N = 0, Changes = 0;
                Build::Diff(*T, Root, Other, [&](const Build::StateEntry *O, const Build::StateEntry *Nw) {
                    ++Changes;
                    if (N++ < Limit) L[O ? O->Path : Nw->Path] = { {"from", O ? Build::ValueOfEntry(*O) : json()}, {"to", Nw ? Build::ValueOfEntry(*Nw) : json()} };
                });
                Out["changes"] = Changes;
                Out["diff"] = std::move(L);
            }
            if (Command::Bool(A, "leaves", false)) Out["leaves"] = R.Leaves().size();
            if (!T->Flush(&Err)) throw std::runtime_error(Err);
            return Out;
        }, {} });

    Command::Register({
        "build10 view-commit", "commit what any node shows (a gen 9 node, a gen 10 one) as one gen 10 node and its unit",
        "The migration path with no migration code (spec 29, section 16): the node is resolved as a launch resolves it "
        "(Fold::Resolve), lowered into the engine's ops (NodeLower::LowerPlan), and its content ops mounted in-process at "
        "their targets as written (VidyaGodFS, no FUSE), so the view's paths are the node's own addresses. That view is "
        "committed like a folder: hashed once (a recipe the store has seen is not read at all), patched over --parent's "
        "files where smaller. Facts (REG, ENV, EXEC, …) are not raised yet: `plan_facts` says what the node has.",
        { Pos("node", "the node to commit (CID, LABEL, handle or file)"), AsPath(Opt("package", "the package folder to write into", Type::String, true)),
          Opt("label", "the new node's label", Type::String, true), AsPath(Opt("parent", "a node file of the package this one follows")),
          Opt("level", "zstd level for new bytes (default 19)", Type::Int), Opt("min-free-gb", "free space that must remain (default 100)", Type::Int),
          Opt("threads", "at most this many threads (default: the machine's, up to 16)", Type::Int),
          AsPath(Opt("store", "a content store other than the app's (<data root>/CACHE/store): a run apart from it")),
          AsPath(Opt("flat-cache", "a flat cache other than the app's (<data root>/CACHE/flat)")) },
        { "build10 view-commit 'Quake - 2021-09-02 (Depot 2311, Manifest 947628010037664027)' --package ~/gen10/Quake --label 'Quake 2021-09-02'" },
        { "Build::ViewSource::Open", "Build::ViewSource::List", "Build::ViewSource::Bytes", "Build::ViewSource::Recipe", "Build::ViewSource::Facts",
          "Build::ViewSource::Name", "Build::ViewSource::Unread", "Build::ViewSource::WriteInto", "Build::AddressOfViewPath", "Build::Source::Recipe",
          "Build::Detect", "Build::DecodeProven", "Build::SideCandidates", "Build::SideProvider", "Build::DecodeMin", "Build::DecodeDepth", 
          "Node10::FieldOrder", "vgtree::IsSeekZPatch", "vgtree::SeekZPatchSource", "vgdelta::MatchSegments", "vgdelta::IndexMax" }, Command::Needs::Config, false,
        [](Command::Context &C, const json &A) {
            const double T0 = Now();
            const auto I = Index(C);
            const Node &N = *NodeOf(*I, Command::Str(A, "node"));
            const Fold::Plan P = Fold::Resolve(ManifestModel::LibraryOf(*I), N.Key(), {}, {}, {});
            if (!P.Error.empty()) throw std::runtime_error("the node does not resolve: " + P.Error);
            const json Ops = NodeLower::LowerPlan(P);
            const double TResolve = Now() - T0;
            std::string Err;
            auto Store = Build::Table::Open(A.contains("store") ? Command::Str(A, "store") : StoreDir(), &Err);
            if (!Store) throw std::runtime_error(Err);
            const std::string Package = Command::Str(A, "package");
            auto V = Build::ViewSource::Open(Ops, json::object(), Package + "/.vgbuild-view-" + std::to_string(::getpid()), N.NodeId.empty() ? N.Key() : N.NodeId, &Err);
            if (!V) throw std::runtime_error(Err);
            Build::CommitOptions O;
            O.Level = A.value("level", 19);
            if (A.contains("parent")) O.Parent = Command::Str(A, "parent");
            O.CacheDir = (AppPaths::DataRoot() / "CACHE" / "cids").string();
            O.MinFree = static_cast<uint64_t>(A.value("min-free-gb", 100)) << 30;
            O.FlatCache = A.contains("flat-cache") ? Command::Str(A, "flat-cache") : (AppPaths::DataRoot() / "CACHE" / "flat").string();
            O.Threads = static_cast<unsigned>(A.value("threads", 0));
            fs::create_directories(O.FlatCache);
            Build::CommitResult R;
            const bool Ok = Build::Commit(*V, Package, Command::Str(A, "label"), Store.get(), &R, &Err, O);
            std::error_code Ec;
            fs::remove_all(Package + "/.vgbuild-view-" + std::to_string(::getpid()), Ec);
            if (!Ok) throw std::runtime_error(Err);
            const double S = Now() - T0;
            json Facts = { {"reg", P.Reg.size()}, {"dll", P.Dll.size()}, {"env", P.Env.size()}, {"exec", P.Exec.size()}, {"keep", P.Keep.size()} };
            return json{ {"node", R.Node}, {"node_cid", R.NodeCid}, {"unit", R.Unit.empty() ? json() : json(R.Unit)}, {"source", V->Name()},
                         {"files", R.Files}, {"bytes", R.Bytes}, {"known_by_recipe", R.KnownByRecipe}, {"new_files", R.NewFiles},
                         {"new_bytes", R.NewBytes}, {"patched", R.Patched}, {"unit_bytes", R.UnitBytes}, {"listed", R.Listed},
                         {"unread_ops", json(V->Unread())}, {"plan_facts", Facts}, {"resolve_seconds", TResolve}, {"seconds", S},
                         {"decoded", R.Decoded}, {"opened", R.Opened}, {"rejoined", R.Rejoined}, {"members", R.Members}, {"refused", R.Refused}, {"side_missing", R.SideMissing}, {"probed", R.Probed}, {"undecoded", R.Undecoded},
                         {"refused_examples", R.RefusedExamples}, {"undecoded_examples", R.UndecodedExamples},
                         {"inexact_decodes", R.InexactDecodes}, {"inexact_record_bytes", R.InexactRecordBytes}, {"inexact_examples", R.InexactExamples},
                         {"phases", { {"list", R.ListS}, {"hash", R.HashS}, {"decode", R.DecodeS}, {"bases", R.BasesS}, {"store_new", R.StoreS}, {"node", R.NodeS}, {"translate", R.TranslateS}, {"write", R.WriteS} }},
                         {"mb_per_s", S > 0 ? R.Bytes / S / 1e6 : 0.0} };
        }, {} });

    Command::Register({
        "build10 renode", "a package written before members were listed in nodes, written as it is now: nothing decoded",
        "Until 31 December 2026 a node listed its files as full paths, and the members of an opened container stood only in "
        "its delta's record, each with its size and CID. Now a node lists its files as a tree with the members under their "
        "container, and a record names a member without size and CID. This writes a package of the first kind as the "
        "second, into an empty folder: every node, every record, and each delta's new bytes copied as they are. Every "
        "node has another CID after it, so whatever names a node (a TAKE, an INTO, a condition, a record's head) is "
        "pointed at the new one; --renamed carries those across packages (the packages a package takes from first): it is "
        "added to as soon as the package is written, so whoever proves the package afterwards gives a copy and keeps its "
        "lines only when the proof holds.",
        { AsPath(Pos("package", "the package folder to write anew")), AsPath(Opt("into", "the new package folder (must not exist yet, or be empty)", Type::String, true)),
          AsPath(Opt("renamed", "a file of lines <CID> TAB <CID>: the nodes of packages written anew before this one, by the CID they had and the CID they have; this package's are added to it")),
          AsPath(Opt("also", "a file of lines <CID> TAB <node file name>: other CIDs that stand for a node of this package (a staged node's, which a take of an address may still name); each is pointed at that node as written")) },
        { "build10 renode ~/.VidyaGod/LIBRARY/VidyaGod/[777]\\ Quake --into ~/renode/[777]\\ Quake" },
        { "Build::Renode", "Build::RewriteDelta", "Build::ReadDeltaRecord", "Build::PointNode", "Build::PointText", "Build::FinishNode", "Build::CopyFileAtomic", "Build::GoneWalk::Lists",
          "Node10::ParseFlat", "Node10::NestNode", "Node10::Write", "Node10::MemberTree::Add", "Node10::MemberTree::Finish", "Node10::AddContents", "Node10::IsMemberAddress", "delta3::Reader::head" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const double T0 = Now();
            const fs::path Old = Command::Str(A, "package"), Into = Command::Str(A, "into");
            std::error_code Ec;
            if (!fs::is_directory(Old, Ec)) throw Command::BadArgs(Old.string() + ": not a folder");
            if (fs::exists(Into, Ec) && !fs::is_empty(Into, Ec)) throw Command::BadArgs(Into.string() + ": not empty");
            std::map<std::string, std::string> Renamed;
            if (A.contains("renamed"))
            {
                std::ifstream Rf(Command::Str(A, "renamed"));
                for (std::string L; std::getline(Rf, L);)
                    if (const size_t T = L.find('\t'); T != std::string::npos && T > 0 && T + 1 < L.size()) Renamed[L.substr(0, T)] = L.substr(T + 1);
            }
            std::map<std::string, std::string> Also;
            if (A.contains("also"))
            {
                std::ifstream Af(Command::Str(A, "also"));
                if (!Af) throw Command::BadArgs(Command::Str(A, "also") + ": cannot be read");
                for (std::string L; std::getline(Af, L);)
                    if (const size_t T = L.find('\t'); T != std::string::npos && T > 0 && T + 1 < L.size()) Also[L.substr(0, T)] = L.substr(T + 1);
            }
            Build::RenodeResult R;
            std::string Err;
            if (!Build::Renode(Old.string(), Into.string(), &Renamed, &R, &Err, Also)) throw std::runtime_error(Err);
            if (A.contains("renamed"))
            {
                std::string Add;
                for (const auto &[Was, Is] : R.Renamed) Add += Was + "\t" + Is + "\n";
                std::ofstream Rf(Command::Str(A, "renamed"), std::ios::app | std::ios::binary);
                Rf << Add;
                Rf.flush();
                if (!Rf) throw std::runtime_error(Command::Str(A, "renamed") + ": could not be written");
            }
            return json{ {"package", Old.string()}, {"into", Into.string()}, {"nodes", R.Nodes}, {"members", R.Members},
                         {"node_bytes_before", R.NodeBytesBefore}, {"node_bytes_after", R.NodeBytesAfter},
                         {"unit_bytes_before", R.UnitBytesBefore}, {"unit_bytes_after", R.UnitBytesAfter}, {"seconds", Now() - T0} };
        }, {} });

    Command::Register({
        "build10 repack", "a gen 10 package's storage made again by the builder, its nodes kept byte for byte",
        "Every node of the package, in the order its nodes take each other (then by name), is committed from the files it "
        "names, their bytes made by the old folder's storage through the engine's own recipes (no old storage format is "
        "read as such): every container decoded and proven where a plugin reads it, changed files patched over what the "
        "same address held in the node before, each node's unit beside its file in --into. The node files are copied as "
        "they are, so every plan is the same by construction. The proof, right after each node: the engine's CID cache, over --into alone, "
        "makes and hashes every file every node names. A progress line per node goes to the log.",
        { AsPath(Pos("package", "the package folder to repack")), AsPath(Opt("into", "the new package folder (must not exist yet, or be empty)", Type::String, true)),
          Opt("level", "zstd level for new bytes (default 19)", Type::Int), Opt("min-free-gb", "free space that must remain (default 100)", Type::Int),
          Opt("threads", "at most this many threads (default: the machine's, up to 16)", Type::Int),
          AsPath(Opt("store", "a content store other than the app's (<data root>/CACHE/store)")),
          AsPath(Opt("flat-cache", "a flat cache other than the app's (<data root>/CACHE/flat)")),
          AsPath(Opt("from", "another folder whose storage may make the files the package's own does not (its original files; several between ':', as in PATH)")),
          Flag("resume", "go on where a run into the same --into stopped: a node already written there as it is is done"),
          Opt("ahead", "how many versions after the one being committed are opened and hashed ahead, on other threads (0: none; default: half the cores, at most 8). What is written does not depend on it", Type::Int),
          Opt("nodes", "only the first N nodes in build order (a sample: the same nodes a whole run builds first)", Type::Int),
          Opt("write-limit", "stop when the run has sent more than N times what it had to write to the disk, past the first 30 GB (default 3; 0: never)", Type::Int),
          AsPath(Opt("parents", "a file of lines <node> TAB <parent node> (labels): each node's parent, where its nodes do not TAKE it (a package's real version history)")),
          AsPath(Opt("renamed", "a file of lines <CID> TAB <CID>: the nodes of packages built before this one, each by the CID it was staged with and the CID it was written with; a node of this package that names one is pointed at it, and this package's own nodes are added to the file when it is built")),
          AsPath(Opt("other-nodes", "a file of lines <CID> TAB <node file>: the nodes of other packages, where a node of this one takes from them. Read only to hold a node rewritten as takes of members to its listing: the node files it reaches are looked at, nothing of them is written")),
          Flag("diff-nodes", "write each node that lists its files whole as a diff from its parent (TAKE it, list only what changed), every other node pointed at the new nodes' CIDs; proven before written"),
          Flag("no-proof", "skip the check of the new folder"),
          Flag("no-reuse", "decode every container again, even one the old storage holds decoded by the same plugin version"),
          Flag("stop-at-gap", "stop after the first node in which a container was refused or made again with kept bytes (a plugin gap): the result names the node, nothing after it is built, and the folder is not a whole package"), },
        { "build10 repack ~/.VidyaGod/LIBRARY/VidyaGod/[777]\\ Quake --into ~/repack/[777]\\ Quake" },
        { "Build::Arena::InVain", "Build::Arena::Vain", "Build::Arena::Writer::Written", "Build::StoredFiles::Bytes", "Build::StoredFiles::Coded",
          "Build::StoredFiles::Decoded", "Build::StoredFiles::KeepDecoded", "Build::StoredFiles::Loaded", "Build::StoredFiles::Makes", "Build::Table::Folder",
          "cidstore::Store::decodedBytes", "cidstore::Store::decodedFiles", "cidstore::Store::flattenedBytes", "cidstore::Store::keepDecoded", "cidstore::Store::refused",
          "cidstore::Table::cid", "cidstore::Table::drop", "cidstore::Table::has", "cidstore::Table::held", "cidstore::Table::put",
          "cidstore::Table::range", "cidstore::Table::size",
          "Build::StoredSource::Open", "Build::StoredSource::List", "Build::StoredSource::Bytes", "Build::StoredSource::Recipe",
          "Build::StoredSource::Cids", "Build::StoredSource::Name", "Build::D3::Prover::Node", "Build::D3::Prover::State", "Build::DiffFromParent", "Build::RepackParents", "Build::IsPlain", "delta3::Compress", "delta3::Seekable",
          "Node10::ServedPath",
          "Build::TakeMembers", "Build::AnchorWriter::SetNode", "Build::GoneWalk::Node10IsMember", "Node10::ContentsSource::Of", "Node10::ContentsSource::Write",
          "Node10::FlatFiles", "Node10::FlattenNode", "Node10::IsContents", "Node10::ListOf", "Node10::MemberKeyFault", "Node10::MembersTaken", "Node10::Nest",
          "Node10::Read", "Node10::ReadFlat", "Node10::Under", "Build::EachNodeName", "Build::NodeReferences", "Build::StateIsTheProofs",
          "Node10::SameName::Forget", "Node10::SameName::Member", "Node10::SameName::Folder",
          "Build::Source::BytesOfCid", "Build::Source::KnownDecode", "Build::StoredSource::BytesOfCid", "Build::StoredSource::KnownDecode", "Build::StoredSource::WriteInto",
          "CidCache::Lookup::Open", "CidCache::Lookup::Of", "CidCache::RecipeInputs", "cidstore::Store::coded",
          "delta3::Reader::letGo", "delta3::Reader::keepTables", "vgthreads::Limit", "vgthreads::SetLimit", "vgthreads::Slot", "vgthreads::Borrow", "vgthreads::Busy", "vgthreads::Helped", "vgthreads::Lent", "vgthreads::Return", "vgthreads::WideReads", "vgtree::SetFrameKeep", "vgtree::SetStandAloneFrameKeep" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const double T0 = Now();
            const fs::path Old = Command::Str(A, "package"), Into = Command::Str(A, "into");
            std::error_code Ec;
            if (!fs::is_directory(Old, Ec)) throw Command::BadArgs(Old.string() + ": not a folder");
            const bool Resume = Command::Bool(A, "resume", false);
            if (fs::exists(Into, Ec) && !fs::is_empty(Into, Ec) && !Resume) throw Command::BadArgs(Into.string() + ": not empty (--resume goes on where a run stopped)");
            if (Resume)                                          // (what a run cut short left: its scratch)
                for (const auto &X : fs::directory_iterator(Into, Ec))
                    if (X.path().filename().string().rfind(".vgbuild-", 0) == 0) fs::remove_all(X.path(), Ec);
            fs::create_directories(Into, Ec);
            // the nodes: every gen 10 node file (a name may begin with a dot: ".NET Runtime 10.0.14.json"; a tool's own
            // JSON beside them, .decoders.json, is no gen 10 node and is left out by that test alone)
            // (only names and CIDs are kept: a node is read and parsed again when its turn comes, never held, since a
            // package of a thousand big nodes would hold gigabytes of parsed JSON)
            struct N { std::string File, Stem, Cid; std::set<std::string> Takes, Names; json Shape; bool Lists = false; };   // (Shape: the node but for its FILES; Names: every node of the package it names, for the order)
            std::vector<N> Ns;
            uint64_t OldBytes = 0;
            std::vector<fs::path> Files;
            for (const auto &X : fs::directory_iterator(Old, Ec)) Files.push_back(X.path());
            std::sort(Files.begin(), Files.end());
            auto ReadNode = [&](const std::string &F, std::string *Bytes, json *J) {
                std::ifstream In(Old / F, std::ios::binary);
                Bytes->assign(std::istreambuf_iterator<char>(In), {});
                *J = Node10::ParseFlat(*Bytes);
                return !J->is_discarded() && Node10::Is(*J);
            };
            {   // (read, parsed and hashed on every core: a thousand nodes of a few hundred KB each)
                std::vector<fs::path> Js;
                for (const fs::path &P : Files)
                {
                    const std::string F = P.filename().string();
                    std::error_code E2;
                    if (F.empty() || !fs::is_regular_file(P, E2) || F.rfind(".vgbuild-", 0) == 0) continue;
                    if (P.extension() != ".json") { OldBytes += fs::file_size(P, E2); continue; }
                    Js.push_back(P);
                }
                std::vector<N> Got(Js.size());
                Parallel::Run<Parallel::NoState>(Js.size(), Parallel::Threads(Js.size()), [&](Parallel::NoState &, size_t I) {
                    const std::string F = Js[I].filename().string();
                    std::string Bytes;
                    json J;
                    if (!ReadNode(F, &Bytes, &J)) return;
                    N &X = Got[I]; X.File = F; X.Stem = Js[I].stem().string();
                    size_t At = 0;
                    X.Cid = Cid::OfContent([&](char *B, size_t K) { const size_t Y = std::min(K, Bytes.size() - At); std::memcpy(B, Bytes.data() + At, Y); At += Y; return Y; });
                });
                for (N &X : Got) if (!X.File.empty()) Ns.push_back(std::move(X));
            }
            if (Ns.empty()) throw Command::BadArgs(Old.string() + ": no gen 10 node");
            // what each node takes of the others (any key naming one of them, its WHEN subtrees' TAKEs too)
            std::map<std::string, size_t> ByCid;
            for (size_t I = 0; I < Ns.size(); ++I) ByCid[Ns[I].Cid] = I;
            Parallel::Run<Parallel::NoState>(Ns.size(), Parallel::Threads(Ns.size()), [&](Parallel::NoState &, size_t Ni) {
                N &X = Ns[Ni];
                std::string Bytes;
                json J;
                if (!ReadNode(X.File, &Bytes, &J)) return;
                std::function<void(const json &)> Walk = [&](const json &V) {
                    if (V.is_array()) { for (const auto &E : V) Walk(E); return; }
                    if (!V.is_object()) return;
                    for (auto It = V.begin(); It != V.end(); ++It) { if (ByCid.count(It.key()) && It.key() != X.Cid) X.Takes.insert(It.key()); Walk(It.value()); }
                };
                Walk(J);
                // every node of the package it NAMES, wherever (a take of an address "<CID>/FILES/…", an INTO, a
                // condition): each is written before it, so that the name is pointed at the CID that node was written
                // with. (Until 31 December only whole takes ordered the build: a node taking a part of another could be
                // written first and kept the staged CID: 203 takes in 18 packages of the migrated library.) Its FILES
                // name no node.
                Build::EachNodeName(J, [&](const std::string &Tok) { if (ByCid.count(Tok) && Tok != X.Cid) X.Names.insert(Tok); });
                X.Lists = J.contains("FILES") && J["FILES"].is_object();
                J.erase("FILES");
                X.Shape = std::move(J);
            });
            // each node's parent (decision 22: its bases, and with --diff-nodes what it is a diff from): --parents, else the
            // one package node it TAKEs
            std::map<std::string, std::string> ParentOf;
            if (A.contains("parents"))
            {
                std::ifstream Pf(Command::Str(A, "parents"));
                if (!Pf) throw Command::BadArgs(Command::Str(A, "parents") + ": cannot be read");
                for (std::string L; std::getline(Pf, L);)
                    if (const size_t T = L.find('\t'); T != std::string::npos && T > 0 && T + 1 < L.size()) ParentOf[L.substr(0, T)] = L.substr(T + 1);
            }
            std::map<std::string, size_t> ByStem;
            for (size_t I = 0; I < Ns.size(); ++I) ByStem[Ns[I].Stem] = I;
            // each node's parent, by one rule (Build::RepackParents), and what is certain to stop the run said now, before
            // anything is built: a link whose child takes other than its linked parent, and with --diff-nodes a parent
            // whose state cannot resolve (a node its composition reaches is not in this folder, a condition, a part, an
            // address taken on its own)
            const bool DiffNodes = Command::Bool(A, "diff-nodes", false);
            const bool StopAtGap = Command::Bool(A, "stop-at-gap", false);
            std::string StoppedAt;                                   // the node a --stop-at-gap run stopped after
            std::vector<std::string> ParentStemOf;                         // (each node's parent in the package: its stem, "" none)
            std::vector<std::string> SourceStemOf;                         // (a node it is linked to and not built over: its members may be taken)
            {
                std::vector<Build::RepackNode> Rn;
                for (const N &X : Ns) Rn.push_back({ X.Stem, X.Cid, X.Takes, X.Shape, X.Lists });
                std::string PErr;
                if (!Build::RepackParents(Rn, ParentOf, DiffNodes, &ParentStemOf, &PErr, &SourceStemOf)) throw std::runtime_error(PErr);
            }
            // in order: a node after what it takes and after its parent, then by name
            std::vector<size_t> Order;
            std::set<size_t> Done;
            while (Order.size() < Ns.size())
            {
                bool Any = false;
                for (size_t I = 0; I < Ns.size(); ++I)
                {
                    if (Done.count(I)) continue;
                    if (std::any_of(Ns[I].Takes.begin(), Ns[I].Takes.end(), [&](const std::string &C) { return !Done.count(ByCid[C]); })) continue;
                    if (std::any_of(Ns[I].Names.begin(), Ns[I].Names.end(), [&](const std::string &C) { return !Done.count(ByCid[C]); })) continue;
                    if (const std::string &Ps = ParentStemOf[I]; !Ps.empty() && !Done.count(ByStem[Ps])) continue;
                    if (const std::string &Ss = SourceStemOf[I]; !Ss.empty() && !Done.count(ByStem[Ss])) continue;
                    Order.push_back(I); Done.insert(I); Any = true;
                    break;
                }
                if (!Any) throw std::runtime_error(Old.string() + ": its nodes take each other in a ring");
            }
            if (A.contains("nodes") && A.value("nodes", 0) > 0 && Order.size() > static_cast<size_t>(A.value("nodes", 0))) Order.resize(static_cast<size_t>(A.value("nodes", 0)));
            std::string Err;
            auto Store = Build::Table::Open(A.contains("store") ? Command::Str(A, "store") : StoreDir(), &Err);
            if (!Store) throw std::runtime_error(Err);
            Build::CommitOptions O;
            O.Level = A.value("level", 19);
            O.CacheDir = (AppPaths::DataRoot() / "CACHE" / "cids").string();
            O.MinFree = static_cast<uint64_t>(A.value("min-free-gb", 100)) << 30;
            O.FlatCache = A.contains("flat-cache") ? Command::Str(A, "flat-cache") : (AppPaths::DataRoot() / "CACHE" / "flat").string();
            O.Threads = static_cast<unsigned>(A.value("threads", 0));
            fs::create_directories(O.FlatCache, Ec);
            json Rows = json::array();
            uint64_t Bytes = 0, Units = 0, Decoded = 0, Opened = 0, Members = 0, Refused = 0, SideMissing = 0, Undecoded = 0, Patched = 0;
            uint64_t Inexact = 0, InexactBytes = 0;
            std::vector<std::string> RefusedEx, UndecodedEx, InexactEx;
            // the proof, node by node, right after each is made: the engine's cache over the new folder alone makes and
            // hashes every file the node names (what nothing there makes, or makes wrong, is missing). Nothing is
            // gathered across nodes: a repack's memory is one node's, whatever the package's size.
            const bool Prove = !Command::Bool(A, "no-proof", false);
            uint64_t Named = 0, Proven = 0;
            double ProofS = 0;
            std::vector<std::string> NotMade;
            std::string ProofErr;
            // the proof (SPEC_DELTA3, section 7; d3proof.h): each node proven from the new folder alone, by the reader. Every
            // file of its whole state made through its map and located lines, as a launch reads it, and every file it lists
            // made through the records alone, each hashed against the CID its node lists. The builder is asked nothing.
            Build::D3::Prover Prover3;
            Prover3.KeepTables = ProofTables();
            // nodes whose own files are proven and whose whole state is not: not worked out (why), or worked out and held
            // by no record (why). Each a count, and the first fifty
            std::vector<std::string> StateNotProven, StateNotHeld;
            uint64_t StatesHeld = 0, StatesNotProven = 0, StatesNotHeld = 0;
            auto ProveNode = [&](const json &J, const std::string &NodeFile, bool MustHold = false) {
                std::set<std::string> Need;
                std::function<void(const json &)> Walk = [&](const json &V) {
                    if (V.is_array()) { for (const auto &E : V) Walk(E); return; }
                    if (!V.is_object()) return;
                    for (auto It = V.begin(); It != V.end(); ++It)
                    {
                        if (It.key() == "FILES" && It.value().is_object())
                        { for (const auto &[P, E] : It.value().items()) if (E.is_array() && E.size() >= 2 && E[1].is_string()) Need.insert(E[1].get<std::string>()); }
                        else Walk(It.value());
                    }
                };
                Walk(J);
                Named += Need.size();
                if (!Prove) return;
                const double T2 = Now();
                Build::D3::Prover::Result Pr;
                std::string PErr;
                bool Ok = Prover3.Node(NodeFile, &Pr, PErr);
                // (a node written as a diff from its parent is its parent's state and a few lines: a proof that did not
                // hold its whole state to what a launch composes has proven nothing of it)
                if (Ok && MustHold && !Pr.StateHeld) { Ok = false; PErr = "written as a diff from its parent, and its whole state was not held" + (Pr.NotProven.empty() ? std::string() : " (" + Pr.NotProven + ")"); }
                if (Ok)
                {
                    Proven += Need.size(); StatesHeld += Pr.StateHeld;
                    if (!Pr.NotProven.empty()) { if (StatesNotProven++ < 50) StateNotProven.push_back(fs::path(NodeFile).filename().string() + ": " + Pr.NotProven); }
                    if (!Pr.NotHeld.empty()) { if (StatesNotHeld++ < 50) StateNotHeld.push_back(fs::path(NodeFile).filename().string() + ": " + Pr.NotHeld); }
                }
                else { if (ProofErr.empty()) ProofErr = NodeFile + ": " + PErr; if (NotMade.size() < 10) NotMade.push_back(NodeFile); }
                ProofS += Now() - T2;
            };
            size_t Resumed = 0;
            uint64_t ReusedAll = 0;
            uint64_t RejoinedAll = 0;
            if (A.contains("threads") && A.value("threads", 0) > 0) vgthreads::SetLimit(static_cast<unsigned>(A.value("threads", 0)));   // (every pool of the process, not only the commit's)
            std::mutex ElseMu;
            bool ElseRead = false;
            uint64_t ElseSeq = 0;
            std::map<std::string, std::tuple<std::string, std::string, uint64_t, std::string>> Elsewhere;   // a file's address, lowered -> (address, CID, size)
            vgtree::SetFrameKeep(256ull << 20);                    // (the old storage's frames: a fixed quarter GiB, not the app's 1 GiB)
            // (the rewrites' own prover, this thread's, kept for the run: a chain of versions written over one composition
            // works each parent out from the one before. The proofs' thread has its own)
            Build::D3::Prover DiffProver;
            DiffProver.KeepTables = ProofTables();
            std::map<std::string, std::string> WrittenCid;              // a node's stem -> its CID as written (its anchor's name)
            std::map<std::string, std::string> Renamed;              // a node's CID -> its CID as written (a diff, or pointed anew)
            // (other packages' nodes, built before this one: a runner or a library this package takes from)
            std::map<std::string, std::string> RenamedBefore;
            if (A.contains("renamed"))
            {
                std::ifstream Rf(Command::Str(A, "renamed"));
                for (std::string L; std::getline(Rf, L);)
                    if (const size_t T = L.find('\t'); T != std::string::npos && T > 0 && T + 1 < L.size()) { Renamed[L.substr(0, T)] = L.substr(T + 1); RenamedBefore[L.substr(0, T)] = L.substr(T + 1); }
            }
            std::set<std::string> Diffed;                            // the nodes written as a diff from their parent: their proof must hold their whole state
            std::map<std::string, std::string> OtherNodes;           // (--other-nodes: a node of another package, by its CID: its file)
            if (A.contains("other-nodes"))
            {
                std::ifstream Nf(Command::Str(A, "other-nodes"));
                for (std::string L; std::getline(Nf, L);)
                    if (const size_t T = L.find('\t'); T != std::string::npos && T > 0 && T + 1 < L.size()) OtherNodes[L.substr(0, T)] = L.substr(T + 1);
            }
            std::vector<std::string> MembersTaken, MembersNotTaken;  // the nodes written as takes of their linked node's members; those that could not be, and why
            uint64_t MembersTakenBytes = 0;
            uint64_t NodeBytesBefore = 0, NodeBytesAfter = 0;
            // AHEAD: the versions after the one being committed are opened, listed and hashed on other threads (the half
            // of a commit that needs nothing of the versions before it); BEHIND: each version written is proven on a
            // thread of its own, in order, while the next is committed. What is written is what one version at a time writes.
            std::vector<std::string> FromAll{ Old.string() };
            if (A.contains("from"))
            {
                std::stringstream Fs(Command::Str(A, "from"));
                for (std::string F; std::getline(Fs, F, ':');) if (!F.empty()) FromAll.push_back(F);
            }
            const auto OldFiles = std::make_shared<Build::StoredFiles>(FromAll, O.CacheDir);   // (every version's source reads through it)
            if (Store->RunCount() > 48) { std::string CErr; if (!Store->Compact(&CErr)) throw std::runtime_error("the store does not compact: " + CErr); }
            const std::string ScratchRoot = Into.string() + "/.vgbuild-repack-" + std::to_string(::getpid());
            HeapOnTheSsd(Into.string());
            const size_t Window = static_cast<size_t>(std::max(0, A.value("ahead", static_cast<int>(std::clamp(vgthreads::Limit() / 2, 1u, 8u)))));
            struct AheadOf { std::unique_ptr<Build::StoredSource> Src; std::shared_ptr<Build::Prepared> P; std::string Err; };
            const auto Memo = Build::NewHashMemo();
            std::mutex OpenMu;                                        // (a source's recipes come through the app's cache: one at a time)
            std::set<size_t> Started;
            struct Behind
            {   // (one thread, the proofs in the order given; at most four waiting)
                std::mutex Mu; std::condition_variable Cv; std::deque<std::function<void()>> Q; bool End = false, Busy = false; std::thread T;
                Behind() : T([this] { for (;;) { std::function<void()> F; { std::unique_lock<std::mutex> L(Mu); Cv.wait(L, [&] { return End || !Q.empty(); }); if (Q.empty()) return; F = std::move(Q.front()); Q.pop_front(); Busy = true; } F(); { std::lock_guard<std::mutex> L(Mu); Busy = false; } Cv.notify_all(); } }) {}
                void Post(std::function<void()> F) { std::unique_lock<std::mutex> L(Mu); Cv.wait(L, [&] { return Q.size() < 4; }); Q.push_back(std::move(F)); Cv.notify_all(); }
                void Drain() { std::unique_lock<std::mutex> L(Mu); Cv.wait(L, [&] { return Q.empty() && !Busy; }); }
                ~Behind() { { std::lock_guard<std::mutex> L(Mu); End = true; } Cv.notify_all(); if (T.joinable()) T.join(); }
            };
            std::map<size_t, std::future<AheadOf>> InHand;            // (declared before the proofs' thread: it ends first)
            Behind Proofs;
            // A version is prepared ahead only while what it has to read is little: what is read ahead lies in its arena
            // until its turn, and three large versions prepared ahead were three versions' files on the builder's disk at
            // once (Fallout 3, 26 December: 36 GB of them). A large one is read at its turn, once.
            const uint64_t AheadOne = 2ull << 30, AheadAll = 4ull << 30;
            std::map<size_t, uint64_t> AheadBytes, UnreadOf;
            uint64_t InHandBytes = 0;
            auto Unread = [&](size_t J) -> uint64_t {
                if (const auto It = UnreadOf.find(J); It != UnreadOf.end()) return It->second;
                std::string B2; json J2;
                uint64_t U = 0;
                if (ReadNode(Ns[Order[J]].File, &B2, &J2))
                {
                    std::function<void(const json &)> Walk = [&](const json &V) {
                        if (V.is_array()) { for (const auto &E : V) Walk(E); return; }
                        if (!V.is_object()) return;
                        for (auto It = V.begin(); It != V.end(); ++It)
                        {
                            if (It.key() == "FILES" && It.value().is_object())
                            {
                                for (const auto &[P2, E] : It.value().items())
                                    if (E.is_array() && E.size() >= 2 && E[0].is_number_unsigned() && E[1].is_string())
                                    { Build::Hashed H; if (!Build::KnownByRecipe(*Store, "cid:" + E[1].get<std::string>(), E[0].get<uint64_t>(), &H)) U += E[0].get<uint64_t>(); }
                            }
                            else Walk(It.value());
                        }
                    };
                    Walk(J2);
                }
                return UnreadOf[J] = U;
            };
            auto Start = [&](size_t J) {
                if (Started.count(J)) return;
                const N &Y = Ns[Order[J]];
                std::error_code E3;
                if (Resume && fs::exists(Into / (Y.Stem + ".json"), E3)) { Started.insert(J); return; }   // (written already: nothing to make)
                const uint64_t U = Unread(J);
                if (U > AheadOne) { Started.insert(J); return; }           // (read at its turn)
                if (InHandBytes + U > AheadAll) return;                     // (asked again when one in hand is taken)
                Started.insert(J);
                AheadBytes[J] = U; InHandBytes += U;
                InHand.emplace(J, std::async(std::launch::async, [&, J] {
                    AheadOf R2;
                    const N &Z = Ns[Order[J]];
                    std::string B2;
                    json J2;
                    if (!ReadNode(Z.File, &B2, &J2)) { R2.Err = Z.File + ": no longer reads as a gen 10 node"; return R2; }
                    {
                        std::lock_guard<std::mutex> G(OpenMu);
                        R2.Src = Build::StoredSource::Open(J2, OldFiles, ScratchRoot + "-" + std::to_string(J), Z.Stem, &R2.Err);
                    }
                    if (!R2.Src) return R2;
                    Build::CommitOptions Po;
                    Po.Threads = std::min(4u, std::max(1u, vgthreads::Limit() / 2)); Po.Memo = Memo.get(); Po.FlatCache = O.FlatCache;
                    R2.P = Build::Prepare(*R2.Src, Store.get(), &R2.Err, Po);
                    return R2; }));
            };
            // WRITTEN ONCE (2 January 2027; USER: "we're gonna fry the SSD soon"): what each version had to write (its scratch,
            // its delta, its index and node, and what reading the old package decoded) is added up, and a run that has sent the
            // disk several times that stops and says so. Kerbal Space Program's wrote 4.1 TB for 0.5 and nobody was told.
            const uint64_t WriteLimit = static_cast<uint64_t>(std::max(0, A.value("write-limit", 3)));
            uint64_t HadTo = 0;
            for (size_t K = 0; K < Order.size(); ++K)
            {
                const N &X = Ns[Order[K]];
                const double T1 = Now();
                for (size_t J = K + 1; J <= K + Window && J < Order.size(); ++J) Start(J);
                std::string XBytes;
                json XJ;
                if (!ReadNode(X.File, &XBytes, &XJ)) throw std::runtime_error(X.File + ": no longer reads as a gen 10 node");
                json Whole = XJ;                                      // (the node as it was: the storage it needs)
                NodeBytesBefore += XBytes.size();
                std::string ParentStem = ParentStemOf[Order[K]];
                bool AsMembers = false;                               // (written as takes of its linked node's members)
                // Every node is written anew since 31 December 2026 (its files a tree, its containers' members listed in
                // it), so every node has another CID than the staged one, and everything that names a node is pointed at
                // the CID it was written with: a TAKE key (the node whole, or an address of it), an INTO, a condition.
                {
                    XJ = Build::PointNode(std::move(XJ), Renamed);
                    const std::string LinkStem = !ParentStem.empty() ? ParentStem : SourceStemOf[Order[K]];
                    if (DiffNodes && !LinkStem.empty() && XJ.contains("FILES") && XJ["FILES"].is_object() && !XJ["FILES"].empty())
                    {
                        const fs::path Pp = Into / (LinkStem + ".json");
                        // a node listing its files whole, linked to a parent: the diff from that parent, proven to give
                        // them back. Refused, and the build stops, over a parent whose state the builder or the proof
                        // does not work out, and where a launch would lose a file the diff gives (Build::DiffFromParent
                        // says which and why)
                        const bool CanDiff = !ParentStem.empty() && !XJ.contains("TAKE");
                        const auto BytesOf = [](const json &Fs) { uint64_t B2 = 0; for (auto F = Fs.begin(); F != Fs.end(); ++F) if (F.value().is_array() && F.value().size() >= 2 && F.value()[0].is_number_unsigned()) B2 += F.value()[0].get<uint64_t>(); return B2; };
                        const uint64_t Total = BytesOf(XJ["FILES"]);
                        uint64_t Kept = 0;                            // (the bytes a diff from the parent would not list again)
                        std::string PCid, DErr;
                        json D;
                        if (CanDiff)
                        {
                            if (!Build::DiffFromParent(*Store, Pp.string(), XJ["FILES"], &PCid, &D, &DErr, &DiffProver)) throw std::runtime_error(X.Stem + ": its parent " + ParentStem + ": " + DErr);
                            const uint64_t Listed = BytesOf(D);
                            Kept = Total > Listed ? Total - Listed : 0;
                        }
                        // The files that are members of the linked node's containers, taken from it (spec 25.2; USER 31
                        // December 2026: the next node takes the members and places them at a path): where a diff is not
                        // possible, or would still list most of the node's bytes, and the takes leave less. The node
                        // written with them is held to the node as it was before anything is stored: both composed by
                        // the builder's resolver from node files, and the same state.
                        if (!CanDiff || Kept * 2 < Total)
                        {
                            Build::MemberTakes Mt;
                            std::string MCid, MErr;
                            if (!Build::TakeMembers(Pp.string(), XJ["FILES"], &MCid, &Mt, &MErr)) throw std::runtime_error(X.Stem + ": its link to " + LinkStem + ": " + MErr);
                            if (!Mt.Take.empty() && Mt.Bytes > Kept)
                            {
                                json Cand = json::object();
                                bool Clash = false;
                                const auto Takes = [&](json &T2) { for (auto &[K2, V2] : Mt.Take) { if (T2.contains(K2)) Clash = true; T2[K2] = V2; } };
                                for (const std::string &F2 : Node10::FieldOrder())
                                {
                                    if (F2 == "TAKE")
                                    {
                                        json T2 = json::object();
                                        bool Put = false;
                                        if (XJ.contains("TAKE") && XJ["TAKE"].is_object())
                                            for (auto T3 = XJ["TAKE"].begin(); T3 != XJ["TAKE"].end(); ++T3)
                                            {   // (before the node's own state, where it has a place among its takes)
                                                if (T3.key() == "." && !Put) { Takes(T2); Put = true; }
                                                T2[T3.key()] = T3.value();
                                            }
                                        if (!Put) Takes(T2);
                                        Cand["TAKE"] = std::move(T2);
                                    }
                                    else if (F2 == "FILES") { if (!Mt.Rest.empty()) Cand["FILES"] = Mt.Rest; }
                                    else if (XJ.contains(F2)) Cand[F2] = XJ[F2];
                                }
                                const auto StateOfNode = [&](const json &Flat, Build::StateRoot *St, std::string *Why, bool AndTheProofs) {
                                    // (in a folder of its own, beside every node written so far: nothing of it is left in the package)
                                    const fs::path Td = fs::path(ScratchRoot + "-takecheck");
                                    std::error_code E3;
                                    fs::remove_all(Td, E3);
                                    fs::create_directories(Td, E3);
                                    for (const auto &Nf : fs::directory_iterator(Into, E3))
                                        if (Nf.path().extension() == ".json") { std::error_code E4; fs::create_hard_link(Nf.path(), Td / Nf.path().filename(), E4); if (E4) fs::copy_file(Nf.path(), Td / Nf.path().filename(), E4); }
                                    // (and the nodes of other packages it reaches, by --other-nodes: each named node, and what that one names)
                                    if (!OtherNodes.empty())
                                    {
                                        std::vector<std::string> Todo = Build::NodeReferences(Flat);
                                        std::set<std::string> Got;
                                        while (!Todo.empty() && Got.size() < 4096)
                                        {
                                            const std::string C = std::move(Todo.back());
                                            Todo.pop_back();
                                            const auto On = OtherNodes.find(C);
                                            if (On == OtherNodes.end() || !Got.insert(C).second) continue;
                                            std::ifstream Of(On->second, std::ios::binary);
                                            const std::string Ob((std::istreambuf_iterator<char>(Of)), {});
                                            if (Ob.empty()) continue;
                                            { std::ofstream Oc(Td / ("other-" + std::to_string(Got.size()) + ".json"), std::ios::binary | std::ios::trunc); Oc << Ob; }
                                            const json Oj = Node10::ParseFlat(Ob);
                                            if (Oj.is_object()) for (std::string &R : Build::NodeReferences(Oj)) Todo.push_back(std::move(R));
                                        }
                                    }
                                    json Tree = json::object();
                                    for (const std::string &F3 : Node10::FieldOrder()) if (Flat.contains(F3)) Tree[F3] = Flat[F3];
                                    bool Ok2 = Node10::NestNode(Tree, *Why);
                                    if (Ok2) { *Why = Node10::Check(Tree); Ok2 = Why->empty(); }
                                    if (Ok2)
                                    {
                                        const fs::path Nf = Td / ".takecheck.json";
                                        { std::ofstream Of(Nf, std::ios::binary | std::ios::trunc); Of << Node10::Canonical(Tree); }
                                        Ok2 = Build::NodeState(*Store, Nf.string(), St, Why);
                                        // (and by the proof, which lays a node's layers as a launch does and shares none of
                                        // the builder's code: the two must compose the same files)
                                        if (Ok2 && AndTheProofs) Ok2 = Build::StateIsTheProofs(*Store, *St, Nf.string(), nullptr, Why);
                                    }
                                    fs::remove_all(Td, E3);
                                    return Ok2;
                                };
                                Build::StateRoot Was{}, NowS{};
                                std::string SErr;
                                if (Clash) MembersNotTaken.push_back(X.Stem + ": it takes one of those addresses already");
                                else if (!StateOfNode(XJ, &Was, &SErr, false) || !StateOfNode(Cand, &NowS, &SErr, true)) MembersNotTaken.push_back(X.Stem + ": " + SErr);
                                else if (!(Was == NowS)) MembersNotTaken.push_back(X.Stem + ": written with takes of " + LinkStem + "'s members it would not be the same files");
                                else
                                {
                                    XJ = std::move(Cand);
                                    AsMembers = true;
                                    Whole = XJ;                       // (the storage it needs now: its own files, what no member gives)
                                    // (its delta stays over the node it takes from: what it still holds of its own is stored as
                                    // what differs from that node's bytes. Stored over nothing, God of War's build for the PC
                                    // grew by 3.7 GB on 1 January: files close to the disc's, and not the same, stored whole)
                                    ParentStem = LinkStem;
                                    MembersTaken.push_back(X.Stem);
                                    MembersTakenBytes += Mt.Bytes;
                                }
                            }
                        }
                        if (!AsMembers && CanDiff)
                        {
                            XJ["TAKE"] = json{ { PCid, true } };
                            if (D.empty()) XJ.erase("FILES");
                            else XJ["FILES"] = std::move(D);
                            Diffed.insert(X.Stem);
                        }
                    }
                    json Ordered = json::object();                    // (the fields in gen 10's order)
                    for (const std::string &F2 : Node10::FieldOrder()) if (XJ.contains(F2)) Ordered[F2] = XJ[F2];
                    if (Ordered.size() != XJ.size()) throw std::runtime_error(X.Stem + ": a field gen 10 does not have");
                    std::string NestWhy;                              // (its files a tree, as a node is written)
                    if (!Node10::NestNode(Ordered, NestWhy)) throw std::runtime_error(X.Stem + ": the node rewritten is not valid gen 10: " + NestWhy);
                    if (const std::string Why = Node10::Check(Ordered); !Why.empty()) throw std::runtime_error(X.Stem + ": the node rewritten is not valid gen 10: " + Why);
                    XBytes = Node10::Canonical(Ordered);
                }
                NodeBytesAfter += XBytes.size();
                if (Resume)
                {   // a node written as it is was committed whole (the unit is written before the node); a unit with no
                    // node is what a run cut short left, made again
                    std::string Us = X.Stem;
                    while (!Us.empty() && Us.front() == '.') Us.erase(0, 1);   // (the unit's name, as Commit gives it)
                    const fs::path Nf = Into / (X.Stem + ".json"), Uf = Into / ((Us.empty() ? std::string("unit") : Us) + ".vgtz");
                    // (the node in the new folder is this node with its members: the same once they are passed over)
                    std::ifstream In(Nf, std::ios::binary);
                    const std::string OnDisk = In ? std::string(std::istreambuf_iterator<char>(In), {}) : std::string();
                    json DiskShallow;
                    std::string DiskErr;
                    if (!OnDisk.empty() && Node10::Read(OnDisk, &DiskShallow, nullptr, DiskErr) && Node10::Canonical(DiskShallow) == XBytes)
                    {
                        ++Resumed;
                        size_t Na = 0;
                        const std::string NewCid = Cid::OfContent([&](char *B, size_t N2) { const size_t K2 = std::min(N2, OnDisk.size() - Na); std::memcpy(B, OnDisk.data() + Na, K2); Na += K2; return K2; });
                        (void)Uf;
                        Proofs.Post([&ProveNode, Whole, F = Nf.string(), Must = Diffed.count(X.Stem) != 0] { ProveNode(Whole, F, Must); });
                        if (NewCid != X.Cid) Renamed[X.Cid] = NewCid;
                        WrittenCid[X.Stem] = NewCid;
                        continue;
                    }
                    if (!fs::exists(Nf, Ec)) fs::remove(Uf, Ec);
                }
                std::unique_ptr<Build::StoredSource> Src;
                O.Ready.reset();
                if (const auto Ih = InHand.find(K); Ih != InHand.end())
                {   // (prepared ahead; one that failed there is made here, and says here why)
                    AheadOf Got = Ih->second.get();
                    InHand.erase(Ih);
                    if (const auto Ab = AheadBytes.find(K); Ab != AheadBytes.end()) { InHandBytes -= Ab->second; AheadBytes.erase(Ab); }
                    // (what was prepared ahead is of the node as it was: one now written as takes needs only its own files)
                    if (Got.Src && Got.P && !AsMembers) { Src = std::move(Got.Src); O.Ready = std::move(Got.P); }
                }
                // (a step that lasts is said while it lasts, every two minutes: which step, for how long. From here on:
                // opening a version's old storage indexes its folder, and that checks every file the folder makes; a
                // disc kept as its decoded cabinets is made again through the exact encoder for it. Rise of Nations
                // spent half an hour there in silence, 27 December)
                std::atomic<bool> Done{ false };
                std::thread Ticker([&Done, K, Total = Order.size(), Stem = X.Stem] {
                    double Said = 0;
                    const char *Was = nullptr;
                    while (!Done.load())
                    {
                        for (int I = 0; I < 50 && !Done.load(); ++I) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        double S = 0;
                        const char *W = Build::PhaseNow(&S);
                        if (W != Was) { Was = W; Said = 0; }
                        if (W && S >= Said + 120) { Said = S; std::fprintf(stderr, "\nrepack %zu/%zu %s: %s, for %.0f s now\n", K + 1, Total, Stem.c_str(), W, S); }
                    }
                });
                struct TickerEnd { std::atomic<bool> &D; std::thread &T; ~TickerEnd() { D.store(true); if (T.joinable()) T.join(); } } TickerGuard{ Done, Ticker };
                if (!Src)
                {
                    std::lock_guard<std::mutex> G(OpenMu);
                    Build::PhaseOwner Opening;
                    Build::SetPhase("opening its old storage: the folder indexed, every file it makes checked");
                    Src = Build::StoredSource::Open(Whole, OldFiles, ScratchRoot + "-" + std::to_string(K), X.Stem, &Err);
                }
                if (!Src) throw std::runtime_error(Err);
                O.Memo = Memo.get();
                O.NodeBytes = XBytes;
                // its parent, for its bases (decision 22: a version's bytes are patched over its ancestors only): the one
                // node of the package it TAKEs, already written into the new folder (a node taking none, or several, has none)
                O.Parent = ParentStem.empty() ? std::string() : (Into / (ParentStem + ".json")).string();
                O.KeepAnchors.clear();                                // (the anchors of nodes whose children come later)
                for (size_t J = K; J < Order.size(); ++J)
                    if (const std::string &Ps = !ParentStemOf[Order[J]].empty() ? ParentStemOf[Order[J]] : SourceStemOf[Order[J]]; !Ps.empty())
                        if (const auto W = WrittenCid.find(Ps); W != WrittenCid.end()) O.KeepAnchors.insert(W->second);
                // (its own anchor is laid flat only when a node still to come is built over it: for the last version of
                // a chain it was a whole copy of the version written for nobody, 12% of the migration's time)
                O.ReuseDecodes = !Command::Bool(A, "no-reuse", false);
                O.ElsewhereSide = [&](const std::string &Path, std::string *Cid, uint64_t *Size, std::string *Real, std::shared_ptr<Build::Flat> *Bytes) {
                    // (every file every node of the package lists, by its address in any case: read once, when first asked)
                    std::lock_guard<std::mutex> G(ElseMu);
                    if (!ElseRead)
                    {
                        ElseRead = true;
                        for (const N &Y : Ns)
                        {
                            std::string Yb; json Yj;
                            if (!ReadNode(Y.File, &Yb, &Yj) || !Yj.contains("FILES") || !Yj["FILES"].is_object()) continue;
                            for (const auto &[Fp, Fv] : Yj["FILES"].items())
                                if (Fp.find('#') == std::string::npos && Fv.is_array() && Fv.size() >= 2 && Fv[0].is_number_unsigned() && Fv[1].is_string())
                                {
                                    std::string Lo = Fp; std::transform(Lo.begin(), Lo.end(), Lo.begin(), [](unsigned char C) { return std::tolower(C); });
                                    Elsewhere.emplace(Lo, std::make_tuple(Fp, Fv[1].get<std::string>(), Fv[0].get<uint64_t>(), Y.File));
                                }
                        }
                    }
                    std::string Lo = Path; std::transform(Lo.begin(), Lo.end(), Lo.begin(), [](unsigned char C) { return std::tolower(C); });
                    const auto It = Elsewhere.find(Lo);
                    if (It == Elsewhere.end()) return false;
                    *Real = std::get<0>(It->second); *Cid = std::get<1>(It->second); *Size = std::get<2>(It->second);
                    // (its bytes, made by the old storage of the node that lists it: this node's source knows only its own files)
                    std::string Yb, YErr; json Yj;
                    if (!ReadNode(std::get<3>(It->second), &Yb, &Yj)) return false;
                    auto Ys = Build::StoredSource::Open(Yj, OldFiles, ScratchRoot + "-side-" + std::to_string(ElseSeq++), "side", &YErr);
                    if (!Ys) return false;
                    std::vector<Build::SourceEntry> Ye;
                    if (!Ys->List(&Ye, &YErr)) return false;
                    for (const Build::SourceEntry &E2 : Ye)
                        if (E2.Path == *Real) { *Bytes = std::shared_ptr<Build::Flat>(Ys->Bytes(E2, &YErr)); return *Bytes != nullptr; }
                    return false;
                };
                O.WriteAnchor = false;
                for (size_t J = K + 1; J < Order.size() && !O.WriteAnchor; ++J) O.WriteAnchor = ParentStemOf[Order[J]] == X.Stem || SourceStemOf[Order[J]] == X.Stem;
                Build::CommitResult R;
                const double PrepS = Now() - T1;                      // (the node read, its diff worked out, its source opened)
                const bool Ahead = O.Ready != nullptr;
                const double Tc0 = Now();
                const bool Ok = Build::Commit(*Src, Into.string(), X.Stem, Store.get(), &R, &Err, O);
                Done.store(true);
                Ticker.join();
                // (what the commit took beyond its phases: what it lets go of when it ends; then the version's source and
                // what was prepared of it let go; then the store's runs merged. Each said when it is over a second: Deus
                // Ex's last version took 277 s of which its phases were 17, 26 December)
                const double CommitS = Now() - Tc0, EndS = CommitS - (R.DecodeS + R.BasesS + R.StoreS + R.NodeS + R.TranslateS + R.WriteS + (Ahead ? 0 : R.ListS + R.HashS));
                const double Tl0 = Now();
                O.Ready.reset();
                Src.reset();
                const double LetGoS = Now() - Tl0;
                const double Tm0 = Now();
                // (the store's runs merged as they pile up: a read looks at every run, so a long repack would slow with
                // each version it writes)
                if (Ok && Store->RunCount() > 48) { std::string CErr; if (!Store->Compact(&CErr)) throw std::runtime_error("the store does not compact: " + CErr); }
                if (!Ok) throw std::runtime_error(X.Stem + ": " + Err);
                const double CompactS = Now() - Tm0;
                const double S = Now() - T1;
                std::string Extra;
                { char B2[160]; B2[0] = 0; if (EndS > 1 || LetGoS > 1 || CompactS > 1) std::snprintf(B2, sizeof B2, " [beyond its phases: ending %.1f, letting go %.1f, the store %.1f]", EndS, LetGoS, CompactS); Extra = B2; }
                {   // (what reading the old package wrote to the disk so far: patched files decoded, and what they are patched over)
                    char B2[120];
                    std::snprintf(B2, sizeof B2, ", from old storage %llu MB decoded and %llu MB put together", static_cast<unsigned long long>(cidstore::Store::decodedBytes() >> 20),
                                  static_cast<unsigned long long>(cidstore::Store::flattenedBytes() >> 20));
                    Extra += B2;
                }
                {   // (what decoders wrote for nothing, when it is much: the worst first)
                    uint64_t All = 0;
                    std::vector<std::pair<uint64_t, std::string>> By;
                    for (const auto &[W, B3] : R.Vain) { All += B3; By.push_back({ B3, W }); }
                    std::sort(By.rbegin(), By.rend());
                    if (All > (64u << 20))
                    {
                        Extra += " [decoded in vain " + std::to_string(All >> 20) + " MB:";
                        for (size_t I = 0; I < By.size() && I < 4; ++I) Extra += " " + By[I].second + " " + std::to_string(By[I].first >> 20);
                        Extra += "]";
                    }
                }
                {   // (the CID it was written with: of the node with its members, which the commit made)
                    const std::string NewCid = R.NodeCid;
                    if (NewCid.empty()) throw std::runtime_error(X.Stem + ": committed, and its node has no CID");
                    if (NewCid != X.Cid) Renamed[X.Cid] = NewCid;
                    WrittenCid[X.Stem] = NewCid;
                }
                ReusedAll += R.ReusedDecodes;
                RejoinedAll += R.Rejoined;
                Bytes += R.Bytes; Units += R.UnitBytes; Decoded += R.Decoded; Opened += R.Opened; Members += R.Members;
                Refused += R.Refused; SideMissing += R.SideMissing; Undecoded += R.Undecoded; Patched += R.Patched;
                for (const auto &E : R.RefusedExamples) if (RefusedEx.size() < 10) RefusedEx.push_back(E);
                for (const auto &E : R.UndecodedExamples) if (UndecodedEx.size() < 10) UndecodedEx.push_back(E);
                Inexact += R.InexactDecodes; InexactBytes += R.InexactRecordBytes;
                for (const auto &E : R.InexactExamples) if (InexactEx.size() < 10) InexactEx.push_back(E);
                Rows.push_back({ {"node", X.Stem}, {"seconds", S}, {"files", R.Files}, {"bytes", R.Bytes}, {"known_by_recipe", R.KnownByRecipe},
                                 {"new_files", R.NewFiles}, {"patched", R.Patched}, {"unit_bytes", R.UnitBytes}, {"scratch_bytes", R.ScratchBytes}, {"scratch_peak", R.ScratchPeak}, {"decoded", R.Decoded},
                                 {"opened", R.Opened}, {"rejoined", R.Rejoined}, {"members", R.Members}, {"refused", R.Refused}, {"side_missing", R.SideMissing},
                                 {"undecoded", R.Undecoded}, {"proven_decodes", R.ProvenDecodes}, {"joined_sets", R.JoinedSets}, {"prepared_ahead", Ahead},
                                 {"phases", { {"hash", R.HashS}, {"decode", R.DecodeS}, {"bases", R.BasesS}, {"store_new", R.StoreS}, {"node", R.NodeS}, {"translate", R.TranslateS}, {"write", R.WriteS} }} });
                // (proven behind, on the proofs' thread: every file of the version, its map's whole state; then its line
                // of progress on stderr, with the memory the process holds: a repack must stay small)
                Proofs.Post([&, Whole, R, S, PrepS, Ahead, K, Extra, Stem = X.Stem, Count = Order.size(), Must = Diffed.count(X.Stem) != 0] {
                    const uint64_t NotBefore = Named - Proven;
                    const double T3 = Now();
                    ProveNode(Whole, R.Node, Must);
                    // (memory that is the process's own, and pages of mapped files, its scratch and the bases it reads, which
                    // the kernel takes back whenever it wants memory: the two were one number, and read as all its own)
                    unsigned long long RssOwn = 0, RssFiles = 0;
                    { std::ifstream St("/proc/self/status"); for (std::string Kx; St >> Kx;) { if (Kx == "RssAnon:") St >> RssOwn; else if (Kx == "RssFile:" || Kx == "RssShmem:") { unsigned long long V = 0; St >> V; RssFiles += V; } } }
                    // (what the whole run has sent to the disk so far, the kernel's count: a build that writes its data more
                    // than once shows here)
                    unsigned long long Wrote = 0;
                    { std::ifstream Io("/proc/self/io"); for (std::string Kx; Io >> Kx;) { unsigned long long V = 0; Io >> V; if (Kx == "write_bytes:") Wrote = V; } }
                    std::fprintf(stderr, "repack %zu/%zu %s: %.1f s [prep %.1f list %.1f hash %.1f%s decode %.1f bases %.1f store %.1f node %.1f translate %.1f write %.1f; prove %.1f behind], %llu files (%llu decoded, %llu read in place, %llu looked into, %llu known), unit %llu MB, scratch %llu MB (at most %llu MB at once), %s, memory %llu MB of its own and %llu MB of mapped files, heap %llu MB in memory and %llu MB on the SSD, tables kept there %llu MB, written in all %llu MB%s\n", K + 1, Count, Stem.c_str(), S,
                                 PrepS, R.ListS, R.HashS, Ahead ? " (ahead)" : "", R.DecodeS, R.BasesS, R.StoreS, R.NodeS, R.TranslateS, R.WriteS, Now() - T3,
                                 static_cast<unsigned long long>(R.Files), static_cast<unsigned long long>(R.Decoded), static_cast<unsigned long long>(R.Opened),
                                 static_cast<unsigned long long>(R.Probed), static_cast<unsigned long long>(R.KnownByRecipe),
                                 static_cast<unsigned long long>(R.UnitBytes >> 20), static_cast<unsigned long long>(R.ScratchBytes >> 20),
                                 static_cast<unsigned long long>(R.ScratchPeak >> 20),
                                 !Prove ? "not proven" : Named - Proven == NotBefore ? "proven" : "NOT PROVEN", RssOwn >> 10, RssFiles >> 10,
                                 static_cast<unsigned long long>(vg_ssdheap_memory ? vg_ssdheap_memory() >> 20 : 0),
                                 static_cast<unsigned long long>(vg_ssdheap_bytes ? vg_ssdheap_bytes() >> 20 : 0),
                                 static_cast<unsigned long long>(vg_ssdheap_kept ? vg_ssdheap_kept() >> 20 : 0), Wrote >> 20,
                                 (Extra + std::string(R.AnchorMissing.empty() ? "" : ", NO ANCHOR for its parent " + R.AnchorMissing) +
                                  (R.AnchorNotWritten.empty() ? "" : ", ITS ANCHOR NOT WRITTEN: " + R.AnchorNotWritten) +
                                  (R.MapNotWritten.empty() ? "" : ", NO MAP: " + R.MapNotWritten)).c_str());
                });
                LogOut("build10 repack", std::to_string(K + 1) + "/" + std::to_string(Order.size()) + " " + X.Stem + ": " + std::to_string(static_cast<int>(S)) +
                       " s, " + std::to_string(R.Bytes >> 20) + " MB, unit " + std::to_string(R.UnitBytes >> 20) + " MB, " + std::to_string(R.Decoded) + " decoded");
                {
                    HadTo += R.ScratchBytes + R.UnitBytes + R.BaseMade + 2 * R.IndexBytes;
                    std::error_code E5;
                    if (const auto Nb = fs::file_size(R.Node, E5); !E5) HadTo += 3 * Nb;       // (its members' list, the record's text, the node)
                    const uint64_t Must = HadTo + cidstore::Store::decodedBytes() + cidstore::Store::flattenedBytes();
                    uint64_t Sent = 0;
                    { std::ifstream Io("/proc/self/io"); for (std::string Kx; Io >> Kx;) { unsigned long long V = 0; Io >> V; if (Kx == "write_bytes:") Sent = V; } }
                    if (WriteLimit && Sent > Must * WriteLimit + (30ull << 30))
                        throw std::runtime_error(X.Stem + ": stopped, for it wears the disk: " + std::to_string(Sent / 1000000000) + " GB written so far where " +
                                                 std::to_string(Must / 1000000000) + " GB had to be (--write-limit " + std::to_string(WriteLimit) + ")");
                }
                // (a package with a plugin gap is not kept by whoever asked for this: the nodes after the first gap are hours
                // of work thrown away. The node's own gaps are all in the result; the folder is left as far as it got)
                if (StopAtGap && (Refused || Inexact) && K + 1 < Order.size()) { StoppedAt = X.Stem; break; }
            }
            const double Built = Now() - T0;
            json Proof;
            Proofs.Drain();
            if (Prove) Proof = { {"named", Named}, {"made_and_checked", Proven}, {"not", NotMade}, {"error", ProofErr.empty() ? json() : json(ProofErr)}, {"seconds", ProofS},
                                 {"whole_states_held", StatesHeld}, {"state_not_proven", { {"count", StatesNotProven}, {"first", StateNotProven} }},
                                 {"state_not_held", { {"count", StatesNotHeld}, {"first", StateNotHeld} }} };
            // every line of the new folder's units checked once (made and hashed): a stronger proof than the nodes' files
            // alone, and the CID cache left complete, so a later scan on this machine checks nothing again
            double ScanS = 0;
            std::string ScanErr;

            if (A.contains("renamed") && StoppedAt.empty())
            {   // (appended whole, after the last node: a package stopped at a gap adds nothing; whoever runs the repack
                // gives it a copy and keeps the lines only of a package that passed its gate)
                std::string Add;
                // (every node whose CID is not the one the file had for it: a node never written before, and one written
                // again. A package built a second time has its nodes in the file already, under the CIDs of its first build:
                // left there, whoever takes from it would be pointed at nodes that are gone. 1 January: Thrones and Patriots)
                for (const auto &[Was, Now2] : Renamed)
                    if (const auto Rb = RenamedBefore.find(Was); Rb == RenamedBefore.end() || Rb->second != Now2) Add += Was + "\t" + Now2 + "\n";
                std::ofstream Rf(Command::Str(A, "renamed"), std::ios::app | std::ios::binary);
                Rf << Add;
                Rf.flush();
                if (!Rf) throw std::runtime_error(Command::Str(A, "renamed") + ": could not be written");
            }
            return json{ {"package", Old.string()}, {"into", Into.string()}, {"nodes", Order.size()}, {"scan_seconds", ScanS}, {"scan_error", ScanErr}, {"node_bytes_before", NodeBytesBefore}, {"node_bytes", NodeBytesAfter}, {"resumed", Resumed}, {"seconds", Now() - T0}, {"build_seconds", Built},
                         {"bytes", Bytes}, {"old_storage_bytes", OldBytes}, {"unit_bytes", Units}, {"decoded", Decoded}, {"decodes_reused", ReusedAll}, {"opened", Opened}, {"rejoined", RejoinedAll},
                         {"members", Members}, {"patched", Patched}, {"refused", Refused}, {"side_missing", SideMissing}, {"undecoded", Undecoded},
                         {"refused_examples", RefusedEx}, {"undecoded_examples", UndecodedEx},
                         {"inexact_decodes", Inexact}, {"inexact_record_bytes", InexactBytes}, {"inexact_examples", InexactEx},
                         {"stopped_at_gap", StoppedAt.empty() ? json() : json(StoppedAt)}, {"members_taken", MembersTaken}, {"members_taken_bytes", MembersTakenBytes}, {"members_not_taken", MembersNotTaken}, {"diff_written", std::vector<std::string>(Diffed.begin(), Diffed.end())}, {"proof", Proof}, {"by_node", Rows} };
        }, {} });

    Command::Register({
        "build10 harvest", "find files by CID inside what a package's nodes show, containers opened, and keep each once",
        "For a package whose files some storage no longer makes as such (a gen 9 package's jars are deltas over each other, "
        "its gen 10 nodes name what is inside them): every node of the package is resolved and mounted as a launch would "
        "(the view view-commit reads), every file hashed, every container opened by its plugin (members, members of "
        "members, down to decode_depth) and every file whose CID --need names kept once: each view's finds become one "
        "unit in --into (a VGTREE 2 of new lines, never a file per CID: millions of small files fill a disk's metadata). "
        "That folder is then storage like any other (build10 repack --from). Containers are decoded without the proof: "
        "each file kept is checked by its own CID. Stops when every CID is found.",
        { AsPath(Pos("package", "the package folder whose nodes are read")), AsPath(Opt("need", "a file of CIDs, one per line", Type::String, true)),
          AsPath(Opt("into", "the folder the files found go to (named by CID)", Type::String, true)) },
        { "build10 harvest ~/.VidyaGod/LIBRARY/VidyaGod/[320]\\ Minecraft --need need.txt --into ~/harvest/minecraft" },
        { }, Command::Needs::Config, false,
        [](Command::Context &C, const json &A) {
            const double T0 = Now();
            const fs::path Pkg = fs::path(Command::Str(A, "package")).lexically_normal();
            const std::string Into = Command::Str(A, "into");
            std::error_code Ec;
            fs::create_directories(Into, Ec);
            std::set<std::string> Need;
            { std::ifstream In(Command::Str(A, "need")); for (std::string L; std::getline(In, L);) { while (!L.empty() && std::isspace(static_cast<unsigned char>(L.back()))) L.pop_back(); if (!L.empty()) Need.insert(L); } }
            const size_t Wanted = Need.size();
            const auto I = Index(C);
            std::vector<const Node *> Ns;
            const fs::path Want = fs::weakly_canonical(Pkg, Ec);  // (the library may be reached through a link)
            for (const auto &[K, N] : I->Nodes) { std::error_code E2; if (fs::weakly_canonical(N.BundleDir, E2) == Want) Ns.push_back(&N); }
            std::sort(Ns.begin(), Ns.end(), [](const Node *X, const Node *Y) { return X->NodeId < Y->NodeId; });
            std::mutex Mu;
            std::set<std::string> Seen;                          // containers opened already (by CID)
            std::unordered_set<std::string> Recipes;             // files read already (by how a view makes them)
            uint64_t Found = 0, Files = 0, Opened = 0, Views = 0;
            std::vector<std::string> Errors;
            const std::string Scratch = Into + "/.vgbuild-harvest-" + std::to_string(::getpid());
            std::unique_ptr<Build::UnitWriter> U;                // the current view's finds
            std::string UErr;
            // a file: kept when needed; opened when it is a container nobody opened yet
            std::function<void(const unsigned char *, uint64_t, const std::string &, unsigned)> Visit = [&](const unsigned char *P, uint64_t N, const std::string &Path, unsigned Depth) {
                const Build::Hashed H = Build::HashBytes(P, N, 1);
                bool Keep = false, Open = false;
                {
                    std::lock_guard<std::mutex> G(Mu);
                    ++Files;
                    if (Need.erase(H.Cid)) { Keep = true; ++Found; }
                    Open = N >= Build::DecodeMin() && Depth < Build::DecodeDepth() && !Need.empty() && Seen.insert(H.Cid).second;
                }
                if (Keep)
                {
                    std::string E;
                    if (!U->AddNew(Path, H, P, &E, 1)) { std::lock_guard<std::mutex> G(Mu); if (Errors.size() < 10) Errors.push_back(Path + ": " + E); }
                }
                if (!Open) return;
                const Build::Detection D = Build::Detect(P, N, Path);
                if (D.K != Build::Detection::Container) return;
                for (const Build::Candidate &Cd : D.Ok)
                {
                    Build::Arena Ar(Scratch);                // (this container's own: gone when its members were looked at)
                    Build::Decoded Dd;
                    std::string E;
                    if (!Cd.ListOnly && !Build::DecodeProven(Cd, P, N, std::string(), Ar, &Dd, &E)) continue;
                    { std::lock_guard<std::mutex> G(Mu); ++Opened; }
                    for (const plugins::Member &M : Cd.ListOnly ? Cd.Members : Dd.Members)
                    {
                        if (M.kind != VG_FILE) continue;
                        const unsigned char *Base = M.where == VG_IN_CONTENT && Dd.Content ? Dd.Content->P : P;
                        const uint64_t Lim = M.where == VG_IN_CONTENT && Dd.Content ? Dd.Content->N : N;
                        const std::string Mp = Path + "#" + Cd.Enc + ":" + M.path;
                        if (M.extents.size() == 1) { if (M.extents[0].at + M.extents[0].n <= Lim) Visit(Base + M.extents[0].at, M.extents[0].n, Mp, Depth + 1); continue; }
                        std::string Bytes;                       // (a member in several runs: joined once)
                        bool Ok = true;
                        for (const vg_extent &X : M.extents) { if (X.at + X.n > Lim) { Ok = false; break; } Bytes.append(reinterpret_cast<const char *>(Base + X.at), static_cast<size_t>(X.n)); }
                        if (Ok) Visit(reinterpret_cast<const unsigned char *>(Bytes.data()), Bytes.size(), Mp, Depth + 1);
                    }
                    break;
                }
            };
            for (const Node *Nd : Ns)
            {
                { std::lock_guard<std::mutex> G(Mu); if (Need.empty()) break; }
                const Fold::Plan P = Fold::Resolve(ManifestModel::LibraryOf(*I), Nd->Key(), {}, {}, {});
                if (!P.Error.empty()) { if (Errors.size() < 10) Errors.push_back(Nd->NodeId + ": " + P.Error); continue; }
                std::string Err;
                auto V = Build::ViewSource::Open(NodeLower::LowerPlan(P), json::object(), Scratch + "/view", Nd->NodeId, &Err);
                if (!V) { if (Errors.size() < 10) Errors.push_back(Nd->NodeId + ": " + Err); continue; }
                std::vector<Build::SourceEntry> L;
                if (!V->List(&L, &Err)) { if (Errors.size() < 10) Errors.push_back(Nd->NodeId + ": " + Err); continue; }
                ++Views;
                U = std::make_unique<Build::UnitWriter>(Scratch + "/unit", 3);
                Parallel::Run<Parallel::NoState>(L.size(), std::max(1u, Parallel::Threads(L.size())), [&](Parallel::NoState &, size_t K) {
                    if (L[K].K != Build::StateEntry::File) return;
                    // (a file another view made the same way was read there: the versions share most of their files)
                    const std::string Rc = V->Recipe(L[K]);
                    if (!Rc.empty()) { std::lock_guard<std::mutex> G(Mu); if (!Recipes.insert(Rc).second) return; }
                    std::string BE;
                    auto F = V->Bytes(L[K], &BE);
                    if (F) Visit(F->P, F->N, L[K].Path, 0);
                });
                LogOut("build10 harvest", std::to_string(Views) + "/" + std::to_string(Ns.size()) + " " + Nd->NodeId + ": " +
                       std::to_string(Found) + " of " + std::to_string(Wanted) + " found, " + std::to_string(Files) + " files read");
                // the view's finds, one unit named by the view's order (a resumed harvest adds units, never rewrites one)
                const std::string Out = Into + "/harvest-" + std::to_string(::getpid()) + "-" + std::to_string(Views) + ".vgtz";
                if (!U->Finish(Out, &UErr) && !UErr.empty() && Errors.size() < 10) Errors.push_back(Nd->NodeId + ": " + UErr);
                U.reset();
            }
            fs::remove_all(Scratch, Ec);
            return json{ {"package", Pkg.string()}, {"index_nodes", I->Nodes.size()}, {"nodes", Ns.size()}, {"views", Views}, {"wanted", Wanted}, {"found", Found},
                         {"missing", json(std::vector<std::string>(Need.begin(), std::next(Need.begin(), std::min<size_t>(Need.size(), 10))))},
                         {"missing_count", Need.size()}, {"files_read", Files}, {"containers_opened", Opened}, {"errors", Errors}, {"seconds", Now() - T0} };
        }, {} });

    Command::Register({
        "build10 extract", "one file from inside containers inside a file, by the plugins, to a file",
        "Walks --path, steps between '#', each '<ENC>:<member>' (or '<ENC>' alone: a stream's one member): the file is "
        "listed by that encoding's plugin and the member taken as a range of the container where the plugin says it "
        "lies there, else from the decoded content (decoded, not proven: the file you get is what the plugin reads). The "
        "addresses the builder writes ('game.pk3#ZIP:maps/e1m1.bsp') are such paths. Nothing is held in memory: the "
        "file and every container on the way are mapped, a content written to the SSD only when a step needs it.",
        { AsPath(Pos("file", "the outermost file")), Opt("path", "the steps, e.g. 'NCA:fs1/romfs.bin#ROMFS:Sound/a.bars.zs#ZSTD'", Type::String, true),
          AsPath(Opt("out", "where the file found is written", Type::String, true)) },
        { "build10 extract game.nca --path 'NCA:romfs#ROMFS:Sound/Resource/a.bars.zs#ZSTD' --out a.bars" },
        { }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            std::string Err;
            std::shared_ptr<Build::Flat> Cur(Build::MapFile(Command::Str(A, "file"), &Err).release());
            if (!Cur) throw std::runtime_error(Err);
            Build::Arena Scratch(fs::path(Command::Str(A, "out")).parent_path().string());   // (before what looks into it)
            std::vector<std::shared_ptr<Build::Flat>> Keep{ Cur };
            std::string Where = fs::path(Command::Str(A, "file")).filename().string();
            std::stringstream Ps(Command::Str(A, "path"));
            json Steps = json::array();
            for (std::string Step; std::getline(Ps, Step, '#');)
            {
                const size_t Colon = Step.find(':');
                const std::string Enc = Step.substr(0, Colon), Want = Colon == std::string::npos ? std::string() : Step.substr(Colon + 1);
                // only the plugin the step names (its newest version) reads the file: never every plugin over a big one
                Build::Candidate Cd;
                for (const vg_plugin *const *Pp = vg_plugins; *Pp; ++Pp) if (Enc == (*Pp)->name && (!Cd.P || (*Pp)->version > Cd.P->version)) Cd.P = *Pp;
                if (!Cd.P) throw std::runtime_error(Enc + ": no plugin of that name in this build");
                Cd.Enc = Enc; Cd.Version = Cd.P->version;
                struct Mem : ByteSource {
                    const unsigned char *P; uint64_t N;
                    Mem(const unsigned char *Pp, uint64_t Nn) : P(Pp), N(Nn) {}
                    ssize_t pread(void *B, size_t K, uint64_t Off) override { if (Off >= N) return 0; const size_t C = static_cast<size_t>(std::min<uint64_t>(K, N - Off)); std::memcpy(B, P + Off, C); return static_cast<ssize_t>(C); }
                    uint64_t size() const override { return N; }
                } Ms(Cur->P, Cur->N);
                if (!plugins::List(*Cd.P, Ms, Cd.Members, Err)) throw std::runtime_error(Where + ": " + Enc + " does not read it (" + Err + ")");
                const Build::Candidate *C = &Cd;
                const plugins::Member *M = nullptr;
                size_t Files = 0;
                for (const auto &X : C->Members) if (X.kind == VG_FILE) { ++Files; if (Want.empty() ? Files == 1 : X.path == Want) M = &X; }
                if (Want.empty() && Files != 1) M = nullptr;
                if (!M) throw std::runtime_error(Where + ": " + Enc + " lists no " + (Want.empty() ? std::string("single file") : "'" + Want + "'"));
                std::shared_ptr<Build::Flat> Base = Cur;
                if (M->where == VG_IN_CONTENT)
                {   // only now is anything decoded: the member lies in what decoding makes
                    Build::Decoded Dd;
                    if (!Build::DecodeProven(*C, Cur->P, Cur->N, std::string(), Scratch, &Dd, &Err)) throw std::runtime_error(Where + ": " + Err);
                    Base = Dd.Content;
                    for (const auto &X : Dd.Members) if (X.path == M->path && X.kind == VG_FILE) { static plugins::Member Hold; Hold = X; M = &Hold; break; }
                }
                Keep.push_back(Base);
                if (M->extents.size() == 1) Cur = std::make_shared<Build::Flat>(Base->P + M->extents[0].at, M->extents[0].n, -1, false);
                else
                {
                    auto Buf = std::make_shared<std::string>();
                    for (const vg_extent &X : M->extents) Buf->append(reinterpret_cast<const char *>(Base->P + X.at), static_cast<size_t>(X.n));
                    Cur = std::shared_ptr<Build::Flat>(new Build::Flat(reinterpret_cast<const unsigned char *>(Buf->data()), Buf->size(), -1, false), [Buf](Build::Flat *F) { delete F; });
                }
                Keep.push_back(Cur);
                Steps.push_back({ {"enc", Enc}, {"member", M->path}, {"size", M->size}, {"decoded", M->where == VG_IN_CONTENT} });
                Where += "#" + Enc + ":" + M->path;
            }
            std::ofstream O(Command::Str(A, "out"), std::ios::binary);
            O.write(reinterpret_cast<const char *>(Cur->P), static_cast<std::streamsize>(Cur->N));
            if (!O) throw std::runtime_error(Command::Str(A, "out") + ": cannot be written");
            return json{ {"out", Command::Str(A, "out")}, {"bytes", Cur->N}, {"steps", Steps} };
        }, {} });

    Command::Register({
        "build10 audit", "where a gen 10 package's bytes go, against the floor of its files compressed as one",
        "Every distinct file the package's nodes name, made by the engine from the package's storage, in node order, is "
        "compressed as one solid zstd stream (level 19, a 2 GiB long-distance window): the FLOOR no storage of these files "
        "can much beat. Its storage is attributed byte by byte (each unit's members by the lines that use them: solid "
        "streams, files stored whole, patches, container records, the bytes between a container's members, the table; zip "
        "overhead; the node files, raw and as they would compress), and probed for redundancy it does not remove: content "
        "chunks (about 8 KiB, cut by content) repeated across distinct files, and files over 64 KiB that zstd cannot shrink "
        "and no plugin decoded (compressed data of a format unknown to the rules). Nothing is written.",
        { AsPath(Pos("package", "the package folder")), Opt("level", "zstd level for the floor (default 19)", Type::Int),
          AsPath(Opt("from", "other folders whose storage makes files the package's own does not (as build10 repack)")) },
        { "build10 audit ~/Storage/tmp/gen10/repacked/LIBRARY/VidyaGod/[777]\\ Quake" },
        { }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const double T0 = Now();
            const fs::path Pkg = Command::Str(A, "package");
            std::error_code Ec;
            const std::string CacheDir = (AppPaths::DataRoot() / "CACHE" / "cids").string();
            std::vector<std::string> From{ Pkg.string() };
            if (A.contains("from")) { std::stringstream Fs(Command::Str(A, "from")); for (std::string F; std::getline(Fs, F, ':');) if (!F.empty()) From.push_back(F); }
            // the node files, and the storage files
            std::vector<fs::path> Nodes, Units, Plain;
            for (const auto &X : fs::directory_iterator(Pkg, Ec))
            {
                if (!X.is_regular_file(Ec)) continue;
                const std::string F = X.path().filename().string();
                if (F.rfind(".vgbuild-", 0) == 0) continue;
                if (X.path().extension() == ".json") Nodes.push_back(X.path());
                else if (X.path().extension() == ".vgtz") Units.push_back(X.path());
                else Plain.push_back(X.path());
            }
            std::sort(Nodes.begin(), Nodes.end());
            // the floor, and the probes over the same bytes
            ZSTD_CCtx *Cx = ZSTD_createCCtx();
            ZSTD_CCtx_setParameter(Cx, ZSTD_c_compressionLevel, A.value("level", 19));
            ZSTD_CCtx_setParameter(Cx, ZSTD_c_windowLog, 31);
            ZSTD_CCtx_setParameter(Cx, ZSTD_c_enableLongDistanceMatching, 1);
            ZSTD_CCtx_setParameter(Cx, ZSTD_c_nbWorkers, 8);
            std::vector<char> OutBuf(ZSTD_CStreamOutSize());
            uint64_t FloorBytes = 0, Raw = 0, NFiles = 0, NodeRaw = 0;
            std::set<std::string> Seen;
            std::unordered_set<uint64_t> Chunks;
            uint64_t ChunkBytes = 0, DupChunkBytes = 0, Incompressible = 0, IncompressibleFiles = 0;
            std::vector<std::string> IncompressibleEx;
            // probable archives no plugin reads (G3, 12-19: HoMM3's .snd and .vid were not even recognised): a file of a
            // MiB or more, not a program, that no plugin recognises, holding other files' signatures at sixteen places or
            // more, or one whose type is known but has no plugin
            uint64_t ProbableBytes = 0;
            std::vector<std::pair<uint64_t, json>> Probable;
            // what the storage decodes: made by a coded line, or the source its members' lines are ranges of (a plugin
            // that recognises a file the build refused leaves it neither)
            std::unordered_set<std::string> Decoded;
            {
                std::string FErr;
                for (const auto &X : CidCache::Folder(Pkg, CacheDir, &FErr, false))
                {
                    const std::string K = X.Recipe.value("kind", std::string());
                    if (K == "coded") Decoded.insert(X.Cid);
                    else if ((K == "range" || K == "pieces") && X.Recipe.contains("src") && X.Recipe["src"].is_string()) Decoded.insert(X.Recipe["src"].get<std::string>());
                    if (K == "pieces" && X.Recipe.contains("pieces"))
                        for (const auto &P2 : X.Recipe["pieces"]) if (P2.is_array() && P2.size() == 3 && P2[0].is_string()) Decoded.insert(P2[0].get<std::string>());
                }
            }
            std::map<std::string, uint64_t> RawByKind;
            auto Feed = [&](const unsigned char *P, size_t N, ZSTD_EndDirective E) {
                ZSTD_inBuffer In{ P, N, 0 };
                for (;;)
                {
                    ZSTD_outBuffer Ou{ OutBuf.data(), OutBuf.size(), 0 };
                    const size_t Left = ZSTD_compressStream2(Cx, &Ou, &In, E);
                    FloorBytes += Ou.pos;
                    if (ZSTD_isError(Left)) throw std::runtime_error("the floor does not compress");
                    if (E == ZSTD_e_end ? Left == 0 : In.pos == In.size) break;
                }
            };
            // gear hash content chunks (about 8 KiB): bytes in chunks seen before, in another distinct file
            uint64_t Gear[256];
            { uint64_t X = 0x9E3779B97F4A7C15ull; for (auto &G : Gear) { X ^= X << 13; X ^= X >> 7; X ^= X << 17; G = X; } }
            auto Chunk = [&](const unsigned char *P, uint64_t N) {
                uint64_t H = 0, Start = 0;
                for (uint64_t I = 0; I < N; ++I)
                {
                    H = (H << 1) + Gear[P[I]];
                    if (((H & 0x1FFF) == 0 && I - Start >= 2048) || I - Start >= 65536 || I + 1 == N)
                    {
                        const uint64_t L = I + 1 - Start;
                        const uint64_t K = std::hash<std::string_view>{}(std::string_view(reinterpret_cast<const char *>(P + Start), static_cast<size_t>(L))) ^ (L * 0x9E3779B97F4A7C15ull);
                        ChunkBytes += L;
                        if (!Chunks.insert(K).second) DupChunkBytes += L;
                        Start = I + 1;
                    }
                }
            };
            ZSTD_CCtx *Probe = ZSTD_createCCtx();
            std::vector<char> PBuf(ZSTD_compressBound(1 << 20));
            const auto OldFiles = std::make_shared<Build::StoredFiles>(From, CacheDir);
            for (const fs::path &Nf : Nodes)
            {
                std::ifstream In(Nf, std::ios::binary);
                const std::string Bytes((std::istreambuf_iterator<char>(In)), {});
                NodeRaw += Bytes.size();
                const json J = Node10::ParseFlat(Bytes);
                if (J.is_discarded() || !Node10::Is(J)) continue;
                std::string Err;
                auto Src = Build::StoredSource::Open(J, OldFiles, Pkg.string() + "/.vgbuild-audit-" + std::to_string(::getpid()), Nf.stem().string(), &Err);
                if (!Src) throw std::runtime_error(Nf.filename().string() + ": " + Err);
                std::vector<Build::SourceEntry> L;
                Src->List(&L, &Err);
                for (const auto &E : L)
                {
                    const std::string C = Src->Recipe(E);
                    if (!Seen.insert(C).second) continue;
                    auto F = Src->Bytes(E, &Err);
                    if (!F) throw std::runtime_error(E.Path + ": " + Err);
                    ++NFiles; Raw += F->N;
                    const size_t D = E.Path.rfind('.'), Sl = E.Path.rfind('/');
                    RawByKind[D != std::string::npos && (Sl == std::string::npos || D > Sl) ? E.Path.substr(D) : std::string("(none)")] += F->N;
                    Feed(F->P, static_cast<size_t>(F->N), ZSTD_e_continue);
                    Chunk(F->P, F->N);
                    if (F->N >= (64u << 10))
                    {   // does zstd shrink its first MiB? if not, and no plugin decoded it, it is compressed data we do not read
                        const size_t K = static_cast<size_t>(std::min<uint64_t>(F->N, 1u << 20));
                        const size_t Z = ZSTD_compressCCtx(Probe, PBuf.data(), PBuf.size(), F->P, K, 1);
                        const std::string R0 = Src->Recipe(E);
                        const bool WasDecoded = R0.rfind("cid:", 0) == 0 && Decoded.count(R0.substr(4));   // (a coded container: decoded)
                        if (!WasDecoded && !ZSTD_isError(Z) && Z * 100 >= K * 97) { Incompressible += F->N; ++IncompressibleFiles; if (IncompressibleEx.size() < 25) IncompressibleEx.push_back(E.Path); }
                    }
                    if (F->N >= (1u << 20))
                    {
                        const Build::Detection Dt = Build::Detect(F->P, F->N, E.Path);
                        const std::string Me = Src->Recipe(E).rfind("cid:", 0) == 0 ? Src->Recipe(E).substr(4) : std::string();
                        if (Dt.K == Build::Detection::Refused || Dt.K == Build::Detection::SideMissing ||
                            (Dt.K == Build::Detection::Container && !Me.empty() && !Decoded.count(Me)))
                        {   // recognised, not decoded: a plugin (or the build's proof) refused it (G2), or a side input is missing
                            ProbableBytes += F->N;
                            Probable.emplace_back(F->N, json{ {"path", E.Path}, {"bytes", F->N},
                                {"type", Dt.K == Build::Detection::Container && !Dt.Ok.empty() ? Dt.Ok[0].Enc : Dt.Type},
                                {"refused", Dt.K == Build::Detection::Container ? std::string("recognised, not decoded by the build") : Dt.Why.substr(0, 200)} });
                        }
                        auto Starts = [&](const char *M, size_t K) { return F->N >= K && std::memcmp(F->P, M, K) == 0; };
                        const bool Exe = Starts("MZ", 2) || Starts("\x7F" "ELF", 4) || Starts("\xCF\xFA\xED\xFE", 4) || Starts("\xCE\xFA\xED\xFE", 4)
                            || Starts("\xCA\xFE\xBA\xBE", 4);   // (programs stay plain, decision 10: Windows, Linux, macOS, fat macOS)
                        if ((Dt.K == Build::Detection::Plain && !Exe) || Dt.K == Build::Detection::NoPlugin)
                        {
                            static const std::vector<std::pair<std::string, std::string>> Sigs = {
                                { "RIFF", "RIFF" }, { "OggS", "OggS" }, { "BIKi", "Bink" }, { "BIKf", "Bink" }, { "BIKh", "Bink" }, { "KB2", "Bink 2" },
                                { "SMK2", "Smacker" }, { "SMK4", "Smacker" }, { std::string("\x89PNG", 4), "PNG" }, { "DDS ", "DDS" },
                                { std::string("PK\x03\x04", 4), "zip" }, { "MThd", "MIDI" }, { "fLaC", "FLAC" }, { "GIF8", "GIF" },
                                { std::string("\xFF\xD8\xFF\xE0", 4), "JPEG" }, { "8BPS", "PSD" } };
                            // (4-byte signatures only: shorter ones turn up by chance in compressed bytes; the file's own
                            // signature not counted: an Ogg stream's pages, a RIFF's chunks are its own structure)
                            json Hits = json::object();
                            unsigned Total = 0;
                            for (const auto &[Sig, Name] : Sigs)
                            {
                                if (F->N >= Sig.size() && std::memcmp(F->P, Sig.data(), Sig.size()) == 0) continue;
                                unsigned N = 0;
                                const unsigned char *P0 = F->P + 1, *End = F->P + F->N;
                                while (N < 1000 && P0 < End)
                                {
                                    const void *X = ::memmem(P0, static_cast<size_t>(End - P0), Sig.data(), Sig.size());
                                    if (!X) break;
                                    ++N; P0 = static_cast<const unsigned char *>(X) + Sig.size();
                                }
                                if (N) { Hits[Name] = Hits.value(Name, 0u) + N; Total += N; }
                            }
                            if (Total >= 16 || Dt.K == Build::Detection::NoPlugin)   // (an archive: one per member)
                            {
                                ProbableBytes += F->N;
                                json R2 = { {"path", E.Path}, {"bytes", F->N}, {"embedded", Hits} };
                                if (Dt.K == Build::Detection::NoPlugin) R2["type"] = Dt.Type;
                                Probable.emplace_back(F->N, std::move(R2));
                            }
                        }
                    }
                }
            }
            Feed(nullptr, 0, ZSTD_e_end);
            ZSTD_freeCCtx(Cx); ZSTD_freeCCtx(Probe);
            fs::remove_all(Pkg.string() + "/.vgbuild-audit-" + std::to_string(::getpid()), Ec);
            // the node files as they would compress together
            uint64_t NodeZ = 0;
            {
                ZSTD_CCtx *Nx = ZSTD_createCCtx();
                ZSTD_CCtx_setParameter(Nx, ZSTD_c_compressionLevel, 19);
                ZSTD_CCtx_setParameter(Nx, ZSTD_c_windowLog, 27);
                ZSTD_CCtx_setParameter(Nx, ZSTD_c_enableLongDistanceMatching, 1);
                std::vector<char> O(ZSTD_CStreamOutSize());
                for (size_t I = 0; I < Nodes.size(); ++I)
                {
                    std::ifstream In(Nodes[I], std::ios::binary);
                    const std::string B((std::istreambuf_iterator<char>(In)), {});
                    ZSTD_inBuffer Ib{ B.data(), B.size(), 0 };
                    const ZSTD_EndDirective E = I + 1 == Nodes.size() ? ZSTD_e_end : ZSTD_e_continue;
                    for (;;) { ZSTD_outBuffer Ob{ O.data(), O.size(), 0 }; const size_t Left = ZSTD_compressStream2(Nx, &Ob, &Ib, E); NodeZ += Ob.pos; if (ZSTD_isError(Left) || (E == ZSTD_e_end ? Left == 0 : Ib.pos == Ib.size)) break; }
                }
                ZSTD_freeCCtx(Nx);
            }
            // the storage, byte by byte: each unit's members by the lines that use them
            std::map<std::string, uint64_t> By;
            uint64_t UnitTotal = 0, PlainTotal = 0;
            for (const fs::path &P : Plain) PlainTotal += fs::file_size(P, Ec);
            for (const fs::path &U : Units)
            {
                std::ifstream In(U, std::ios::binary);
                const std::string Z((std::istreambuf_iterator<char>(In)), {});
                UnitTotal += Z.size();
                auto U16 = [&](size_t At) { return static_cast<uint32_t>(static_cast<unsigned char>(Z[At]) | static_cast<unsigned char>(Z[At + 1]) << 8); };
                auto U32 = [&](size_t At) { return U16(At) | U16(At + 2) << 16; };
                std::map<std::string, uint64_t> Mem;                 // member name -> its bytes
                std::string Table;
                for (size_t At = 0; At + 30 <= Z.size() && U32(At) == 0x04034b50;)
                {
                    uint64_t Size = U32(At + 18);
                    const uint32_t NL = U16(At + 26), EL = U16(At + 28);
                    const std::string Name = Z.substr(At + 30, NL);
                    if (Size == 0xFFFFFFFFu && EL >= 20) Size = static_cast<uint64_t>(U32(At + 30 + NL + 4)) | static_cast<uint64_t>(U32(At + 30 + NL + 8)) << 32;
                    const size_t D = At + 30 + NL + EL;
                    Mem[Name] = Size;
                    if (Name == "TREE.txt") Table = Z.substr(D, static_cast<size_t>(Size));
                    if (Name == "TREE.txt.zst") { const std::string C = Z.substr(D, static_cast<size_t>(Size)); Table.assign(ZSTD_getFrameContentSize(C.data(), C.size()), '\0'); Table.resize(ZSTD_decompress(Table.data(), Table.size(), C.data(), C.size())); }
                    At = D + static_cast<size_t>(Size);
                }
                uint64_t Members = 0;
                for (const auto &[N, S] : Mem) Members += S;
                By["zip headers and directory"] += Z.size() - Members;
                By["table"] += Mem.count("TREE.txt.zst") ? Mem["TREE.txt.zst"] : Mem["TREE.txt"];
                std::stringstream Ts(Table);
                for (std::string L; std::getline(Ts, L);)
                {
                    std::vector<std::string> F;
                    std::stringstream Ls(L);
                    for (std::string X; std::getline(Ls, X, '\t');) F.push_back(X);
                    if (F.size() < 5) continue;
                    std::string Kind;
                    if (F[0] == "new") Kind = F[1] == "#solid" ? "solid stream, whole" : "files stored whole";
                    else if (F[0] == "zpatch") Kind = F[1] == "#solid" ? "solid stream, patched" : "files patched";
                    else if (F[0] == "coded") Kind = "container records";
                    else if (F[0] == "pieces") Kind = "bytes between a container's members";
                    else continue;
                    for (size_t I = 4; I < F.size(); ++I) if (const auto It = Mem.find(F[I]); It != Mem.end()) { By[Kind] += It->second; Mem.erase(It); }
                }
            }
            json Kinds = json::array();
            for (const auto &[K, B] : RawByKind) Kinds.push_back({ K, B });
            std::sort(Kinds.begin(), Kinds.end(), [](const json &X, const json &Y) { return X[1].get<uint64_t>() > Y[1].get<uint64_t>(); });
            if (Kinds.size() > 12) Kinds.erase(Kinds.begin() + 12, Kinds.end());
            const uint64_t Stored = UnitTotal + PlainTotal;
            return json{ {"package", Pkg.string()}, {"nodes", Nodes.size()}, {"distinct_files", NFiles}, {"raw_bytes", Raw},
                         {"floor_bytes", FloorBytes}, {"storage_bytes", Stored}, {"storage_over_floor", FloorBytes ? double(Stored) / double(FloorBytes) : 0.0},
                         {"node_files_bytes", NodeRaw}, {"node_files_compressed_together", NodeZ},
                         {"storage_by_kind", By}, {"plain_storage_files_bytes", PlainTotal},
                         {"chunks_repeated_across_files_bytes", DupChunkBytes}, {"chunked_bytes", ChunkBytes},
                         {"incompressible_undecoded_bytes", Incompressible}, {"incompressible_undecoded_files", IncompressibleFiles},
                         {"incompressible_examples", IncompressibleEx},
                         {"probable_archives_bytes", ProbableBytes}, {"probable_archives", [&] {
                             std::sort(Probable.begin(), Probable.end(), [](const auto &X, const auto &Y) { return X.first > Y.first; });
                             json O = json::array(); for (size_t I = 0; I < Probable.size() && I < 50; ++I) O.push_back(Probable[I].second); return O; }()}, {"raw_by_extension", Kinds}, {"seconds", Now() - T0} };
        }, {} });
}
