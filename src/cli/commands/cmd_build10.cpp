// `VidyaGod build10 …` — the builder (spec 29): gen 10 packages made inside the application, one commit at a time.
// A commit is one node and the unit that makes the CIDs it names that nothing made yet; the content store keeps what
// is known (which unit makes a CID, every piece's digest) on the SSD.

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
#include "storedsource.h"
#include "cidcache.h"
#include "commonutils.h"
#include "node10.h"
#include "resolve.h"
#include "state.h"
#include "cidstore.h"
#include "hasher.h"
#include "sha256x8.h"
#include "store.h"
#include "unit.h"
#include "vgdelta.h"
#include <zstd.h>

#include <chrono>
#include <unistd.h>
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
        "build10 read-bench", "how fast a version's files read from the storage, against the same bytes read plain",
        "Every file a node names (its TAKE chain resolved), made from the folder's storage as a launch would (recipes chosen, "
        "pieces composed) and read whole, then the same bytes read again from memory: the storage's throughput, the time "
        "to set up the reads and to first byte. Nothing is written. DECISION 27: a version deep in a chain must read at full speed.",
        { AsPath(Pos("node", "a node file of the package")) },
        { "build10 read-bench ~/stage/VidyaGod/[320]\\ Minecraft/mc_15w32a.json" },
        { "Build::NodeState" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            const fs::path Node = Command::Str(A, "node");
            std::string Err;
            auto Store = Build::Table::Open(StoreDir(), &Err);
            if (!Store) throw std::runtime_error(Err);
            Build::StateRoot Root{};
            if (!Build::NodeState(*Store, Node.string(), &Root, &Err)) throw std::runtime_error(Err);
            std::set<std::string> Need;
            uint64_t Files = 0;
            Build::StateReader(*Store, Root).ForEach([&](const Build::StateEntry &E) { if (E.K == Build::StateEntry::File && E.Size) { Need.insert(E.Cid); ++Files; } return true; });
            const double T0 = Now();
            std::set<std::string> Missing;
            const nlohmann::json Rs = CidCache::Recipes({ Node.parent_path() }, Need, (AppPaths::DataRoot() / "CACHE" / "cids").string(), Missing);
            std::map<std::string, cidstore::Recipe> M;
            for (auto It = Rs.begin(); It != Rs.end(); ++It) { cidstore::Recipe X; std::string E; if (cidstore::ParseRecipe(It.value(), X, E)) M[It.key()] = std::move(X); }
            cidstore::Store St(std::move(M));
            const double T1 = Now();
            uint64_t Bytes = 0, Parts = 0, Deepest = 0;
            double First = -1;
            std::vector<char> Buf(1u << 20);
            for (const std::string &C : Need)
            {
                if (Missing.count(C)) continue;
                auto B = St.get(C, Err);
                if (!B) throw std::runtime_error(C + ": " + Err);
                std::string PErr;
                const uint64_t P = St.PartsOf(C, PErr);
                Parts += P; Deepest = std::max(Deepest, P);
                for (uint64_t At = 0; At < B->size();)
                {
                    const size_t N = static_cast<size_t>(std::min<uint64_t>(Buf.size(), B->size() - At));
                    if (!B->preadAll(Buf.data(), N, At)) throw std::runtime_error(C + ": does not read");
                    if (First < 0) First = Now() - T1;
                    At += N; Bytes += N;
                }
            }
            const double T2 = Now();
            return json{ {"files", Files}, {"distinct", Need.size()}, {"missing", Missing.size()}, {"bytes", Bytes},
                         {"setup_seconds", T1 - T0}, {"first_byte_seconds", First}, {"read_seconds", T2 - T1},
                         {"mb_per_second", (T2 > T1) ? Bytes / 1048576.0 / (T2 - T1) : 0.0},
                         {"composed_parts", Parts}, {"most_parts_in_a_file", Deepest} };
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
                const json J = json::parse(std::string(std::istreambuf_iterator<char>(In), {}), nullptr, false);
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
        "build10 patch-probe", "how big and how slow a seekable patch of one file over another is, at a frame size",
        "Runs the unit writer's seekable zpatch on two files (each frame compressed over the stretch of the base its chunks "
        "are found in) and reports the patch's size and the seconds it took; nothing is written. For measuring frame sizes "
        "and stretches on real files.",
        { AsPath(Pos("target", "the new file")), AsPath(Pos("base", "the file it is patched over")),
          Opt("frame", "frame size in KiB (default 8192)", Type::Int), Opt("level", "zstd level (default 19)", Type::Int),
          Opt("threads", "threads (default 16)", Type::Int) },
        { "build10 patch-probe new.bin old.bin --frame 2048" },
        { "Build::PatchProbe" }, Command::Needs::Config, false,
        [](Command::Context &, const json &A) {
            std::string E1, E2;
            auto T = Build::MapFile(Command::Str(A, "target"), &E1), B = Build::MapFile(Command::Str(A, "base"), &E2);
            if (!T || !B) throw std::runtime_error(!T ? E1 : E2);
            const double T0 = Now();
            uint64_t Bytes = 0;
            std::string Err;
            if (!Build::PatchProbe(T->P, T->N, B->P, B->N, A.value("level", 19), static_cast<unsigned>(A.value("threads", 16)),
                                   static_cast<size_t>(A.value("frame", 8192)) << 10, &Bytes, &Err)) throw std::runtime_error(Err.empty() ? "the patch did not compress" : Err);
            return json{ {"target_bytes", T->N}, {"base_bytes", B->N}, {"patch_bytes", Bytes}, {"seconds", Now() - T0} };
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
          "Build::FilesDiff", "Build::ApplyFiles", "Build::EntryOfValue", "Build::UnitWriter::AddBest", "Build::Bases::Prepare", "Build::Bases::Flat",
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
        { "Build::NodeState", "Build::StateReader::Get", "Build::StateReader::ForEach", "Build::StateReader::ForEachFrom",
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
          "Build::ViewSource::Name", "Build::ViewSource::Unread", "Build::AddressOfViewPath", "Build::Source::Recipe",
          "Build::Detect", "Build::DecodeProven", "Build::SideCandidates", "Build::SideProvider", "Build::DecodeMin", "Build::DecodeDepth", "Build::UnitWriter::AddEnc", "Build::UnitWriter::AddOpen",
          "Build::UnitWriter::AddCoded", "Build::UnitWriter::AddPieces", "Build::UnitWriter::AddRange", "Build::UnitWriter::AddFlat", "Build::UnitWriter::LineTexts", "Node10::FieldOrder", "cidstore::Store::TrimFlat", "vgtree::IsSeekZPatch", "vgtree::SeekZPatchSource", "Build::UnitWriter::Makes" }, Command::Needs::Config, false,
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
                         {"decoded", R.Decoded}, {"opened", R.Opened}, {"members", R.Members}, {"refused", R.Refused}, {"side_missing", R.SideMissing}, {"probed", R.Probed}, {"undecoded", R.Undecoded},
                         {"refused_examples", R.RefusedExamples}, {"undecoded_examples", R.UndecodedExamples},
                         {"phases", { {"list", R.ListS}, {"hash", R.HashS}, {"decode", R.DecodeS}, {"bases", R.BasesS}, {"store_new", R.StoreS}, {"write", R.WriteS} }},
                         {"mb_per_s", S > 0 ? R.Bytes / S / 1e6 : 0.0} };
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
          Opt("nodes", "only the first N nodes in build order (a sample: the same nodes a whole run builds first)", Type::Int),
          AsPath(Opt("parents", "a file of lines <node> TAB <parent node> (labels): each node's parent, where its nodes do not TAKE it (a package's real version history)")),
          Flag("diff-nodes", "write each node that lists its files whole as a diff from its parent (TAKE it, list only what changed), every other node pointed at the new nodes' CIDs; proven before written"),
          Flag("no-proof", "skip the engine's check of the new folder") },
        { "build10 repack ~/.VidyaGod/LIBRARY/VidyaGod/[777]\\ Quake --into ~/repack/[777]\\ Quake" },
        { "Build::StoredSource::Open", "Build::StoredSource::List", "Build::StoredSource::Bytes", "Build::StoredSource::Recipe",
          "Build::StoredSource::Cids", "Build::StoredSource::Name" }, Command::Needs::Config, false,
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
            struct N { std::string File, Stem, Cid; std::set<std::string> Takes; };
            std::vector<N> Ns;
            uint64_t OldBytes = 0;
            std::vector<fs::path> Files;
            for (const auto &X : fs::directory_iterator(Old, Ec)) Files.push_back(X.path());
            std::sort(Files.begin(), Files.end());
            auto ReadNode = [&](const std::string &F, std::string *Bytes, json *J) {
                std::ifstream In(Old / F, std::ios::binary);
                Bytes->assign(std::istreambuf_iterator<char>(In), {});
                *J = json::parse(*Bytes, nullptr, false);
                return !J->is_discarded() && Node10::Is(*J);
            };
            for (const fs::path &P : Files)
            {
                const std::string F = P.filename().string();
                if (F.empty() || !fs::is_regular_file(P, Ec) || F.rfind(".vgbuild-", 0) == 0) continue;
                if (P.extension() != ".json") { OldBytes += fs::file_size(P, Ec); continue; }
                std::string Bytes;
                json J;
                if (!ReadNode(F, &Bytes, &J)) continue;
                N X; X.File = F; X.Stem = P.stem().string();
                size_t At = 0;
                X.Cid = Cid::OfContent([&](char *B, size_t K) { const size_t Y = std::min(K, Bytes.size() - At); std::memcpy(B, Bytes.data() + At, Y); At += Y; return Y; });
                Ns.push_back(std::move(X));
            }
            if (Ns.empty()) throw Command::BadArgs(Old.string() + ": no gen 10 node");
            // what each node takes of the others (any key naming one of them, its WHEN subtrees' TAKEs too)
            std::map<std::string, size_t> ByCid;
            for (size_t I = 0; I < Ns.size(); ++I) ByCid[Ns[I].Cid] = I;
            for (N &X : Ns)
            {
                std::string Bytes;
                json J;
                if (!ReadNode(X.File, &Bytes, &J)) continue;
                std::function<void(const json &)> Walk = [&](const json &V) {
                    if (V.is_array()) { for (const auto &E : V) Walk(E); return; }
                    if (!V.is_object()) return;
                    for (auto It = V.begin(); It != V.end(); ++It) { if (ByCid.count(It.key()) && It.key() != X.Cid) X.Takes.insert(It.key()); Walk(It.value()); }
                };
                Walk(J);
            }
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
                    if (const auto P = ParentOf.find(Ns[I].Stem); P != ParentOf.end() && ByStem.count(P->second) && P->second != Ns[I].Stem && !Done.count(ByStem[P->second])) continue;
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
            std::vector<std::string> RefusedEx, UndecodedEx;
            // the proof, node by node, right after each is made: the engine's cache over the new folder alone makes and
            // hashes every file the node names (what nothing there makes, or makes wrong, is missing). Nothing is
            // gathered across nodes: a repack's memory is one node's, whatever the package's size.
            const bool Prove = !Command::Bool(A, "no-proof", false);
            uint64_t Named = 0, Proven = 0;
            double ProofS = 0;
            std::vector<std::string> NotMade;
            std::string ProofErr;
            auto ProveNode = [&](const json &J) {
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
                if (!Prove || Need.empty()) { Proven += Prove ? Need.size() : 0; return; }
                const double T2 = Now();
                std::set<std::string> Missing;
                CidCache::Recipes({ Into }, Need, O.CacheDir, Missing, false);
                Proven += Need.size() - Missing.size();
                for (const std::string &C : Missing) if (NotMade.size() < 10) NotMade.push_back(C);
                ProofS += Now() - T2;
            };
            size_t Resumed = 0;
            const bool DiffNodes = Command::Bool(A, "diff-nodes", false);
            std::map<std::string, std::string> Renamed;              // a node's CID -> its CID as written (a diff, or pointed anew)
            uint64_t NodeBytesBefore = 0, NodeBytesAfter = 0;
            for (size_t K = 0; K < Order.size(); ++K)
            {
                const N &X = Ns[Order[K]];
                const double T1 = Now();
                std::string XBytes;
                json XJ;
                if (!ReadNode(X.File, &XBytes, &XJ)) throw std::runtime_error(X.File + ": no longer reads as a gen 10 node");
                const json Whole = XJ;                                // (the node as it was: the storage it needs)
                NodeBytesBefore += XBytes.size();
                std::string ParentStem;
                if (const auto P = ParentOf.find(X.Stem); P != ParentOf.end() && ByStem.count(P->second) && P->second != X.Stem) ParentStem = P->second;
                else if (X.Takes.size() == 1) ParentStem = Ns[ByCid[*X.Takes.begin()]].Stem;
                if (DiffNodes || !Renamed.empty())
                {
                    std::function<json(const json &)> Point = [&](const json &V) -> json {
                        if (V.is_string()) { const auto R2 = Renamed.find(V.get<std::string>()); return R2 == Renamed.end() ? V : json(R2->second); }
                        if (V.is_array()) { json O2 = json::array(); for (const auto &E2 : V) O2.push_back(Point(E2)); return O2; }
                        if (!V.is_object()) return V;
                        json O2 = json::object();
                        for (auto It = V.begin(); It != V.end(); ++It) { const auto R2 = Renamed.find(It.key()); O2[R2 == Renamed.end() ? It.key() : R2->second] = Point(It.value()); }
                        return O2;
                    };
                    XJ = Point(XJ);
                    if (DiffNodes && !ParentStem.empty() && !XJ.contains("TAKE") && XJ.contains("FILES") && XJ["FILES"].is_object())
                    {   // a node listing its files whole: the diff from its parent, proven to give them back
                        const fs::path Pp = Into / (ParentStem + ".json");
                        std::ifstream Pi(Pp, std::ios::binary);
                        const std::string PB((std::istreambuf_iterator<char>(Pi)), {});
                        if (PB.empty()) throw std::runtime_error(X.Stem + ": its parent " + ParentStem + " is not written yet");
                        Build::StateRoot PS{};
                        std::string SErr;
                        if (!Build::NodeState(*Store, Pp.string(), &PS, &SErr)) throw std::runtime_error(X.Stem + ": its parent: " + SErr);
                        const nlohmann::ordered_json Mf = nlohmann::ordered_json::parse(XJ["FILES"].dump());
                        const Build::StateRoot Mine = Build::ApplyFiles(*Store, nullptr, Mf, &SErr);
                        if (!SErr.empty()) throw std::runtime_error(X.Stem + ": its files: " + SErr);
                        const nlohmann::ordered_json D = Build::FilesDiff(*Store, PS, Mine);
                        const Build::StateRoot Again = Build::ApplyFiles(*Store, &PS, D, &SErr);
                        if (!SErr.empty() || !(Again == Mine)) throw std::runtime_error(X.Stem + ": the diff from " + ParentStem + " does not give its files back");
                        size_t Pa = 0;
                        const std::string PCid = Cid::OfContent([&](char *B, size_t N2) { const size_t K2 = std::min(N2, PB.size() - Pa); std::memcpy(B, PB.data() + Pa, K2); Pa += K2; return K2; });
                        XJ["TAKE"] = json{ { PCid, true } };
                        if (D.empty()) XJ.erase("FILES");
                        else
                        {   // (in convert10's order, as commit writes it: by address, case folded)
                            std::vector<std::pair<std::string, json>> Fs;
                            for (auto It = D.begin(); It != D.end(); ++It) Fs.emplace_back(It.key(), It.value());
                            auto Low = [](std::string S2) { std::transform(S2.begin(), S2.end(), S2.begin(), [](unsigned char C) { return std::tolower(C); }); return S2; };
                            std::stable_sort(Fs.begin(), Fs.end(), [&](const auto &P1, const auto &P2) { return Low(P1.first) < Low(P2.first); });
                            json F2 = json::object();
                            for (auto &[K2, V2] : Fs) F2[K2] = std::move(V2);
                            XJ["FILES"] = std::move(F2);
                        }
                    }
                    json Ordered = json::object();                    // (the fields in gen 10's order)
                    for (const std::string &F2 : Node10::FieldOrder()) if (XJ.contains(F2)) Ordered[F2] = XJ[F2];
                    if (Ordered.size() != XJ.size()) throw std::runtime_error(X.Stem + ": a field gen 10 does not have");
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
                    std::ifstream In(Nf, std::ios::binary);
                    if (In && std::string(std::istreambuf_iterator<char>(In), {}) == XBytes)
                    {
                        ProveNode(Whole);
                        ++Resumed;
                        size_t Na = 0;
                        const std::string NewCid = Cid::OfContent([&](char *B, size_t N2) { const size_t K2 = std::min(N2, XBytes.size() - Na); std::memcpy(B, XBytes.data() + Na, K2); Na += K2; return K2; });
                        if (NewCid != X.Cid) Renamed[X.Cid] = NewCid;
                        continue;
                    }
                    if (!fs::exists(Nf, Ec)) fs::remove(Uf, Ec);
                }
                const std::string Scratch = Into.string() + "/.vgbuild-repack-" + std::to_string(::getpid());
                std::vector<std::string> From{ Old.string() };
                if (A.contains("from"))
                {
                    std::stringstream Fs(Command::Str(A, "from"));
                    for (std::string F; std::getline(Fs, F, ':');) if (!F.empty()) From.push_back(F);
                }
                auto Src = Build::StoredSource::Open(Whole, From, O.CacheDir, Scratch, X.Stem, &Err);
                if (!Src) throw std::runtime_error(Err);
                O.NodeBytes = XBytes;
                // its parent, for its bases (decision 22: a version's bytes are patched over its ancestors only): the one
                // node of the package it TAKEs, already written into the new folder (a node taking none, or several, has none)
                O.Parent = ParentStem.empty() ? std::string() : (Into / (ParentStem + ".json")).string();
                Build::CommitResult R;
                const bool Ok = Build::Commit(*Src, Into.string(), X.Stem, Store.get(), &R, &Err, O);
                Src.reset();
                if (!Ok) throw std::runtime_error(X.Stem + ": " + Err);
                const double S = Now() - T1;
                const uint64_t NotBefore = Named - Proven;
                ProveNode(Whole);                                     // (every file of the version, as before: a diff names fewer)
                {
                    size_t Na = 0;
                    const std::string NewCid = Cid::OfContent([&](char *B, size_t N2) { const size_t K2 = std::min(N2, XBytes.size() - Na); std::memcpy(B, XBytes.data() + Na, K2); Na += K2; return K2; });
                    if (NewCid != X.Cid) Renamed[X.Cid] = NewCid;
                }
                Bytes += R.Bytes; Units += R.UnitBytes; Decoded += R.Decoded; Opened += R.Opened; Members += R.Members;
                Refused += R.Refused; SideMissing += R.SideMissing; Undecoded += R.Undecoded; Patched += R.Patched;
                for (const auto &E : R.RefusedExamples) if (RefusedEx.size() < 10) RefusedEx.push_back(E);
                for (const auto &E : R.UndecodedExamples) if (UndecodedEx.size() < 10) UndecodedEx.push_back(E);
                Rows.push_back({ {"node", X.Stem}, {"seconds", S}, {"files", R.Files}, {"bytes", R.Bytes}, {"known_by_recipe", R.KnownByRecipe},
                                 {"new_files", R.NewFiles}, {"patched", R.Patched}, {"unit_bytes", R.UnitBytes}, {"decoded", R.Decoded},
                                 {"opened", R.Opened}, {"members", R.Members}, {"refused", R.Refused}, {"side_missing", R.SideMissing},
                                 {"undecoded", R.Undecoded},
                                 {"phases", { {"hash", R.HashS}, {"decode", R.DecodeS}, {"bases", R.BasesS}, {"store_new", R.StoreS}, {"write", R.WriteS} }} });
                {   // (progress on stderr, with the memory the process holds: a repack must stay small)
                    long Rss = 0;
                    { std::ifstream St("/proc/self/statm"); long Vm = 0; St >> Vm >> Rss; }
                    std::fprintf(stderr, "repack %zu/%zu %s: %.1f s, %llu files, unit %llu MB, %s, memory %ld MB\n", K + 1, Order.size(), X.Stem.c_str(), S,
                                 static_cast<unsigned long long>(R.Files), static_cast<unsigned long long>(R.UnitBytes >> 20),
                                 !Prove ? "not proven" : Named - Proven == NotBefore ? "proven" : "NOT PROVEN", Rss * (::sysconf(_SC_PAGESIZE) / 1024) / 1024);
                }
                LogOut("build10 repack", std::to_string(K + 1) + "/" + std::to_string(Order.size()) + " " + X.Stem + ": " + std::to_string(static_cast<int>(S)) +
                       " s, " + std::to_string(R.Bytes >> 20) + " MB, unit " + std::to_string(R.UnitBytes >> 20) + " MB, " + std::to_string(R.Decoded) + " decoded");
            }
            const double Built = Now() - T0;
            json Proof;
            if (Prove) Proof = { {"named", Named}, {"made_and_checked", Proven}, {"not", NotMade}, {"error", ProofErr.empty() ? json() : json(ProofErr)}, {"seconds", ProofS} };
            // every line of the new folder's units checked once (made and hashed): a stronger proof than the nodes' files
            // alone, and the CID cache left complete, so a later scan on this machine checks nothing again
            double ScanS = 0;
            std::string ScanErr;
            if (Prove) { const double T3 = Now(); CidCache::Folder(Into, O.CacheDir, &ScanErr, true); ScanS = Now() - T3; }
            return json{ {"package", Old.string()}, {"into", Into.string()}, {"nodes", Order.size()}, {"scan_seconds", ScanS}, {"scan_error", ScanErr}, {"node_bytes_before", NodeBytesBefore}, {"node_bytes", NodeBytesAfter}, {"resumed", Resumed}, {"seconds", Now() - T0}, {"build_seconds", Built},
                         {"bytes", Bytes}, {"old_storage_bytes", OldBytes}, {"unit_bytes", Units}, {"decoded", Decoded}, {"opened", Opened},
                         {"members", Members}, {"patched", Patched}, {"refused", Refused}, {"side_missing", SideMissing}, {"undecoded", Undecoded},
                         {"refused_examples", RefusedEx}, {"undecoded_examples", UndecodedEx}, {"proof", Proof}, {"by_node", Rows} };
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
                    Build::Decoded Dd;
                    std::string E;
                    if (!Cd.ListOnly && !Build::DecodeProven(Cd, P, N, std::string(), Scratch, &Dd, &E)) continue;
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
            std::vector<std::shared_ptr<Build::Flat>> Keep{ Cur };
            const std::string Scratch = fs::path(Command::Str(A, "out")).parent_path().string();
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
            for (const fs::path &Nf : Nodes)
            {
                std::ifstream In(Nf, std::ios::binary);
                const std::string Bytes((std::istreambuf_iterator<char>(In)), {});
                NodeRaw += Bytes.size();
                const json J = json::parse(Bytes, nullptr, false);
                if (J.is_discarded() || !Node10::Is(J)) continue;
                std::string Err;
                auto Src = Build::StoredSource::Open(J, From, CacheDir, Pkg.string() + "/.vgbuild-audit-" + std::to_string(::getpid()), Nf.stem().string(), &Err);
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
