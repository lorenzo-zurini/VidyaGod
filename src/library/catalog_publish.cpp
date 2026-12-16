#include "packagecatalog.h"
#include "noderefs.h"
#include "contentfile.h"
#include "pkgdoc.h"
#include "packagecatalog_p.h"
#include "nodegraph.h"       // ReadTreeJsonBounded — every library-root walker reads bounded
#include "fold.h"            // Fold::TypeOf — a layer's one type key
#include "apppaths.h"
#include "manifestmodel.h"
#include "commonutils.h"
#include "jsonoperations.h"
#include "ipfswrapper.h"
#include "varsubst.h"
#include "launchresolver.h"
#include "launchparams.h"
#include "platform/platform.h"   // FileStamp
#include "storagelisting.h"      // gen 10: a package's storage as shared
#include "cidcache.h"            // gen 10: StorageFiles — what a package folder's storage is

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <atomic>
#include <cstdint>
#include <optional>
#include <map>
#include <mutex>
#include <functional>
#include <optional>
#include <set>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <algorithm>
#include <vector>

using namespace ManifestModel;

// P6 split: the PUBLISH/SEED surface of the catalog service (hydrate->publish, content seeding, meta-CID
// minting, orphan healing) — the query/index/sync/user-settings surface stays in packagecatalog.cpp.

namespace PackageCatalog {

//The file-backed entries of a node (generation 6), as the seed/publish readers see them — raw node JSON, mutated in
//place to record the CID and SIZE: each content layer (its payload key names the file; SOURCE is its CID, SIZE beside
//it) and each tile cover on an entry ({FILE, SOURCE, SIZE}).
struct FileEntry { nlohmann::ordered_json *Holder; std::string File; bool Cover; bool MaySource; };
static std::vector<FileEntry> FileEntriesOf(nlohmann::ordered_json &N)
{
    std::vector<FileEntry> Out;
    if (!ManifestModel::IsNodeObject(N)) return Out;
    for (auto &L : N["LAYERS"])
    {
        if (!L.is_object()) continue;
        const std::string K = Fold::TypeOf(L);
        if ((K == "ZIP" || K == "FILE" || K == "DELTA" || K == "CODED" || K == "VIEW" || K == "TREE" || K == "DIR") && L[K].is_string())
            Out.push_back({ &L, L[K].get<std::string>(), false, K != "DIR" });   // a DIR is local: it carries no SOURCE
        else if (K == "EXEC" && L["EXEC"].is_object())
            for (auto &E : L["EXEC"])
                if (E.is_object() && E.contains("TILE") && E["TILE"].is_object() && E["TILE"].contains("COVER"))
                {
                    auto &C = E["TILE"]["COVER"];
                    Out.push_back({ &C, (C.is_object() && C.contains("FILE") && C["FILE"].is_string()) ? C["FILE"].get<std::string>() : std::string(), true, true });
                }
    }
    return Out;
}
std::vector<std::string> NodeContentCids(const nlohmann::ordered_json &Node)
{
    std::vector<std::string> Out;
    nlohmann::ordered_json N = Node;
    for (const FileEntry &F : FileEntriesOf(N))
    {
        const nlohmann::ordered_json &H = *F.Holder;
        if (!H.is_object() || !H.contains("SOURCE") || !H["SOURCE"].is_string()) continue;
        const std::string C = H["SOURCE"].get<std::string>();
        if (!C.empty() && std::find(Out.begin(), Out.end(), C) == Out.end()) Out.push_back(C);
    }
    return Out;
}

//A runtime-sourced payload (a %variable% that resolves to a live mount at launch) has no package file, by design.
//THE predicate (a matched pair around an identifier) — a URL-escaped name like "100%25%20done.zip" is a real file.
static bool RuntimeSourced(const std::string &File) { return VarSubst::RuntimeSourced(File); }


// ----- import / publish -----

std::string EditorLayoutKey(const std::filesystem::path &BundleDir)
{
    //ABSOLUTE, then normalised, then stripped of a trailing separator. Every step earns its place:
    //  - absolute, because the editor always writes an absolute key while the remint path takes its root from
    //    argv verbatim — `cd ~/.VidyaGod && VidyaGod --remint-library LIBRARY` produced a relative key that
    //    matched nothing, and a missed lookup is indistinguishable from "never arranged";
    //  - lexically_normal, to fold "…/./X" and "…/a/../X";
    //  - the trailing-separator strip, because lexically_normal does NOT remove one ("/a/b/" stays "/a/b/").
    std::error_code Ec;
    std::filesystem::path P = BundleDir.is_absolute() ? BundleDir : std::filesystem::absolute(BundleDir, Ec);
    if (Ec) P = BundleDir;                       // unreadable cwd: a stable key still beats no key
    std::string S = P.lexically_normal().string();
    while (S.size() > 1 && (S.back() == '/' || S.back() == '\\')) S.pop_back();
    return S;
}


// Payload byte size of a layer's local content: a plain file's size, or the recursive sum of a directory's
// regular files. This matches the UnixFS logical size the fetch progress path counts (fetch.go rdr.Size()), so a
// stamped SOURCE.SIZE is directly usable as the download total for progress %/ETA and pre-fetch estimation.
// Instant (local stat/walk, content is on disk at mint); 0 on any error (treated as "unknown" downstream).
static uint64_t LocalPayloadSize(const std::filesystem::path &P)
{
    std::error_code Ec;
    if (std::filesystem::is_directory(P, Ec))
    {
        uint64_t Sum = 0;
        for (auto It = std::filesystem::recursive_directory_iterator(P, Ec);
             !Ec && It != std::filesystem::recursive_directory_iterator(); It.increment(Ec))
        {
            std::error_code Fc;
            if (It->is_regular_file(Fc)) { const auto S = std::filesystem::file_size(It->path(), Fc); if (!Fc) Sum += S; }
        }
        return Sum;
    }
    const auto S = std::filesystem::file_size(P, Ec);
    return Ec ? 0 : static_cast<uint64_t>(S);
}

namespace
{
//Content CIDs found to serve the bytes their node records, with the files a read of each reads, as they were then
//(Platform::FileStamp): Seed & share read every byte of a package back at every publish (a 50 GB game: minutes, the
//editor waiting) to find the same thing again. Kept in CACHE/seedverified.json; a CID one of whose files changed since,
//or that is not held whole any more, is read again.
const char *const kVerifiedShape = "vgseedverified 2";
std::mutex g_VerifiedMu;
std::filesystem::path VerifiedPath() { return AppPaths::DataRoot() / "CACHE" / "seedverified.json"; }
using Stamps = std::map<std::string, std::string>;   // backing file → its stamp

std::atomic<long long> g_VerifiedFileIo{0};

std::map<std::string, Stamps> ReadVerifiedFile()   // cid → the files read, as they were (g_VerifiedMu held)
{
    std::map<std::string, Stamps> Out;
    if (!AppPaths::DataRootSet()) return Out;
    ++g_VerifiedFileIo;
    try
    {
        std::ifstream In(VerifiedPath());
        if (!In) return Out;
        const nlohmann::json J = nlohmann::json::parse(In, nullptr, false);
        if (!J.is_object() || J.value("format", std::string()) != kVerifiedShape) return Out;
        for (const auto &[Cid, Files] : J.at("cids").items())
            for (const auto &[Path, Stamp] : Files.items()) Out[Cid][Path] = Stamp.get<std::string>();
    }
    catch (const std::exception &) { Out.clear(); }
    return Out;
}

void WriteVerifiedFile(const std::map<std::string, Stamps> &M)   // g_VerifiedMu held
{
    if (!AppPaths::DataRootSet()) return;   // a test or tool that set no data dir never writes into ~/.VidyaGod
    ++g_VerifiedFileIo;
    nlohmann::json Cids = nlohmann::json::object();
    for (const auto &[Cid, Files] : M) Cids[Cid] = Files;
    namespace fs = std::filesystem;
    std::error_code Ec;
    const fs::path Path = VerifiedPath();
    fs::create_directories(Path.parent_path(), Ec);
    const fs::path Tmp = Path.string() + "." + std::to_string(QCoreApplication::applicationPid()) + ".tmp";
    {
        std::ofstream Out(Tmp, std::ios::trunc);
        if (!Out) return;
        Out << nlohmann::json{{"format", kVerifiedShape}, {"cids", std::move(Cids)}}.dump();
        if (!Out) { Out.close(); fs::remove(Tmp, Ec); return; }
    }
    fs::rename(Tmp, Path, Ec);
    if (Ec) fs::remove(Tmp, Ec);
}

//The record, read once per data folder (a publish of a package seeds every node: it was read and written whole per
//node), and what this process found since its last write. A pass (a publish, a seed of one node) writes what it found
//when the outermost one on its thread ends, merged into the file as it is then (another process — the CLI beside the
//app — writes it too; neither drops the other's).
std::filesystem::path g_VerifiedRoot;
std::map<std::string, Stamps> g_Verified, g_VerifiedFound;
thread_local int t_VerifiedPasses = 0;

void SyncVerifiedRoot()   // g_VerifiedMu held
{
    const std::filesystem::path Root = AppPaths::DataRootSet() ? AppPaths::DataRoot() : std::filesystem::path();
    if (Root == g_VerifiedRoot && !Root.empty()) return;
    g_VerifiedRoot = Root;
    g_VerifiedFound.clear();
    g_Verified = ReadVerifiedFile();
}

std::optional<Stamps> VerifiedStamps(const std::string &Cid)
{
    std::lock_guard<std::mutex> Lk(g_VerifiedMu);
    SyncVerifiedRoot();
    const auto It = g_Verified.find(Cid);
    if (It == g_Verified.end()) return std::nullopt;
    return It->second;
}

//A file noted under Cid, taken out of every other CID's record: a file is one CID at a time (it was replaced, and found
//to be another). In Record and in what is found: one map of CID → its files.
void MoveFileTo(std::map<std::string, Stamps> &Record, const std::string &Cid, const std::string &File, const std::string &Stamp)
{
    for (auto It = Record.begin(); It != Record.end();)
    {
        if (It->first != Cid) It->second.erase(File);
        It = It->second.empty() && It->first != Cid ? Record.erase(It) : std::next(It);
    }
    Record[Cid][File] = Stamp;
}

//Merged into what is known of the CID, file by file: one CID is often several files (the same bytes in two packages), and
//a record replaced whole lost every copy's stamp but the last one noted. A file noted here leaves any other CID's record.
void NoteVerified(const std::string &Cid, const Stamps &S)
{
    std::lock_guard<std::mutex> Lk(g_VerifiedMu);
    SyncVerifiedRoot();
    for (const auto &[F, St] : S) { MoveFileTo(g_Verified, Cid, F, St); MoveFileTo(g_VerifiedFound, Cid, F, St); }
}

//Every file of Some is in All with the same stamp.
bool StampsWithin(const Stamps &Some, const Stamps &All)
{
    for (const auto &[F, St] : Some) if (const auto It = All.find(F); It == All.end() || It->second != St) return false;
    return true;
}

//What the record says each file was found to be: path → (CID, its stamp then). A file noted under two CIDs (it changed,
//and was found to be another) gives neither: its stamp decides which, and is read again.
std::map<std::string, std::pair<std::string, std::string>> VerifiedFiles()
{
    std::lock_guard<std::mutex> Lk(g_VerifiedMu);
    SyncVerifiedRoot();
    std::map<std::string, std::pair<std::string, std::string>> Out;
    std::set<std::string> Twice;
    for (const auto &[Cid, S] : g_Verified)
        for (const auto &[F, St] : S)
            if (!Out.emplace(F, std::make_pair(Cid, St)).second) Twice.insert(F);
    for (const std::string &F : Twice) Out.erase(F);
    return Out;
}

struct VerifiedPass
{
    VerifiedPass() { ++t_VerifiedPasses; }
    ~VerifiedPass()
    {
        if (--t_VerifiedPasses) return;
        std::lock_guard<std::mutex> Lk(g_VerifiedMu);
        SyncVerifiedRoot();
        if (g_VerifiedFound.empty() || !AppPaths::DataRootSet()) return;
        //Read, merged and written under the file's lock: the app and a CLI call beside it both write it. Held by the
        //other: what this pass found waits for the next one.
        std::error_code Ec;
        std::filesystem::create_directories(VerifiedPath().parent_path(), Ec);
        const Platform::ScopedFileLock FileLock(VerifiedPath().string() + ".lock");
        if (!FileLock.held()) return;
        std::map<std::string, Stamps> M = ReadVerifiedFile();
        for (auto &[Cid, S] : g_VerifiedFound) for (auto &[F, St] : S) MoveFileTo(M, Cid, F, St);
        g_VerifiedFound.clear();
        //A file that is gone (its package deleted, the file replaced under another name) goes from the record, and a CID
        //none of whose files is left with it: the record was only ever added to. The other copies of a CID keep theirs.
        for (auto It = M.begin(); It != M.end();)
        {
            for (auto F = It->second.begin(); F != It->second.end();)
                F = std::filesystem::exists(F->first, Ec) ? std::next(F) : It->second.erase(F);
            It = It->second.empty() ? M.erase(It) : std::next(It);
        }
        WriteVerifiedFile(M);
        g_Verified = std::move(M);
    }
    VerifiedPass(const VerifiedPass &) = delete;
    VerifiedPass &operator=(const VerifiedPass &) = delete;
};

//The files a read of Cid reads, stamped now — empty when it is not held whole (or one cannot be stamped).
Stamps StampsOf(const std::string &Cid)
{
    std::vector<std::string> Files;
    if (!IpfsWrapper::HeldWholeFiles(Cid, &Files) || Files.empty()) return {};
    Stamps Out;
    for (const std::string &F : Files)
    {
        const std::string S = Platform::FileStamp(F);
        if (S.empty()) return {};
        Out[F] = S;
    }
    return Out;
}
}

//A file the seed looks at (a cover holder that is a file, a layer that may carry a SOURCE), and its bytes on disk.
static bool SeedLooksAt(const FileEntry &F) { return F.MaySource && !(F.Cover && (!F.Holder->is_object() || F.File.empty())); }
static unsigned long long SeedBytesOf(const FileEntry &F, const std::filesystem::path &Pkg)
{
    const nlohmann::ordered_json &H = *F.Holder;
    const std::string Recorded = (H.is_object() && H.contains("SOURCE") && H["SOURCE"].is_string()) ? H["SOURCE"].get<std::string>() : std::string();
    std::error_code Ec;
    const auto N = std::filesystem::file_size(ContentFile::Path(Pkg, F.File, Recorded), Ec);
    return Ec ? 0 : (unsigned long long)N;
}

SeedWorkload SeedWork(const nlohmann::ordered_json &Node, const std::filesystem::path &Pkg)
{
    nlohmann::ordered_json N = Node;   // FileEntriesOf hands out holders to write into
    SeedWorkload W;
    for (const FileEntry &F : FileEntriesOf(N))
        if (SeedLooksAt(F)) { ++W.Files; W.Bytes += SeedBytesOf(F, Pkg); }
    return W;
}

bool SeedNodeContent(nlohmann::ordered_json &Node, const std::filesystem::path &Pkg, SeedReport &R, bool &Changed,
                     std::string *Error, const SeedStep &Step)
{
    Changed = false;
    const nlohmann::ordered_json Was = Node;   // a stopped seed leaves the node as it was
    const VerifiedPass Pass;   // what it finds is written when the outermost pass ends
    //A recorded CID that still serves its file is kept (idempotent); a drifted one (the file changed) is re-seeded.
    auto NeedsSeed = [&](const std::string &Cid, const std::filesystem::path &Local) -> bool {
        if (Cid.empty()) return true;
        std::error_code Rc;
        if (!std::filesystem::exists(Local, Rc)) return false;          // CID-only ref, no local bytes to verify
        const Stamps Before = StampsOf(Cid);
        if (const auto Known = VerifiedStamps(Cid); !Before.empty() && Known && StampsWithin(Before, *Known))
            return false;                                               // read before, its files unchanged since, held whole
        ++R.Read;
        const std::string Verr = IpfsWrapper::VerifyCid(Cid);
        if (Verr.empty())
        {
            if (!Before.empty() && StampsOf(Cid) == Before) NoteVerified(Cid, Before);
            return false;
        }
        LogWarn("PackageCatalog::SeedNodeContent", "content drift: '" + Local.filename().string() + "' recorded CID "
                + Cid + " no longer serves its bytes (" + Verr + ") - re-seeding from the file");
        ++R.Repaired;
        return true;
    };
    for (const FileEntry &F : FileEntriesOf(Node))
    {
        nlohmann::ordered_json &H = *F.Holder;
        if (F.Cover && (!H.is_object() || F.File.empty())) { ++R.BadCovers; continue; }   // a cover is {FILE, SOURCE, SIZE}
        ++R.Walked;
        const bool Runtime = RuntimeSourced(F.File);
        const std::string Recorded = (H.is_object() && H.contains("SOURCE") && H["SOURCE"].is_string()) ? H["SOURCE"].get<std::string>() : std::string();
        const std::filesystem::path Local = ContentFile::Path(Pkg, F.File, Recorded);
        std::error_code Sc;
        if (SeedLooksAt(F) && Step && !Step(std::filesystem::path(F.File).filename().string(), SeedBytesOf(F, Pkg)))
        {
            Node = Was;
            Changed = false;
            if (Error) *Error = "stopped";
            return false;
        }
        if (!F.MaySource)
        {   // a DIR layer is local content: no peer can fetch it
            if (!Runtime && std::filesystem::exists(Local, Sc)) R.Unshareable.push_back(Local.string());
            continue;
        }
        const std::string Cid = (H.contains("SOURCE") && H["SOURCE"].is_string()) ? H["SOURCE"].get<std::string>() : std::string();
        if (!NeedsSeed(Cid, Local))
        {
            if (!Cid.empty() && !H.contains("SIZE") && std::filesystem::exists(Local, Sc))
            { H["SIZE"] = LocalPayloadSize(Local); Changed = true; ++R.SizesStamped; }
            continue;
        }
        if (!std::filesystem::exists(Local, Sc)) { if (!Runtime) R.Unfetchable.push_back(Local.string()); continue; }
        std::string Err;
        const std::string NewCid = IpfsWrapper::AddNoCopy(Local.string(), &Err);
        if (NewCid.empty())
        {
            if (F.Cover) { LogWarn("PackageCatalog::SeedNodeContent", "could not seed cover " + Local.string() + " (" + Err + ")"); continue; }
            if (Error) *Error = "could not seed layer " + Local.string() + " (" + Err + ")";
            return false;
        }
        H["SOURCE"] = NewCid;
        H["SIZE"] = LocalPayloadSize(Local);
        Changed = true;
        ++(F.Cover ? R.Covers : R.Seeded);
    }
    return true;
}

bool SeedPackageStorage(const std::filesystem::path &Folder, nlohmann::ordered_json &Listing, std::string *Error, SeedReport *R)
{
    namespace fs = std::filesystem;
    const fs::path Package = fs::absolute(Folder).lexically_normal();   // one spelling: its files' stamps are kept by path
    const auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    const VerifiedPass Pass;   // what it finds is written when the outermost pass ends
    Listing = nlohmann::ordered_json::object();
    //A package a peer listed and not downloaded whole (or one a download is writing into) is not offered: it would be
    //offered short, its missing files listed as nothing.
    if (const auto Gap = StorageListing::Missing(Package, StorageListing::ReceivedName); !Gap.empty())
    {
        if (R) R->Incomplete = true;
        return Fail(Package.filename().string() + " is not downloaded whole yet (" + Gap.front().Path + " is not there)");
    }
    std::error_code Ec;
    const std::vector<fs::path> Files = CidCache::StorageFiles(Package, Ec);
    if (Ec) return Fail("cannot list " + Package.string() + ": " + Ec.message());
    const auto Known = VerifiedFiles();   // path → what it was found to be, and its stamp then
    for (const fs::path &F : Files)
    {
        const std::string Rel = F.lexically_relative(Package).generic_string();
        if (F.extension() == ".part")
            return Fail(Package.filename().string() + "/" + Rel + ": a fetch is writing into the package (or was cut short)");
        if (const std::string Why = StorageListing::PathRefused(Rel); !Why.empty())
            return Fail(Package.filename().string() + "/" + Rel + " is a storage file no peer may take: " + Why);
        const auto Sz = fs::file_size(F, Ec);
        if (Ec) return Fail("cannot read " + F.string() + ": " + Ec.message());
        const long long Size = static_cast<long long>(Sz);
        if (R) ++R->Walked;
        //What it was found to be, kept unread while the file is as it was then (its stamp: size, times, inode) and the
        //node holds the CID whole (another copy of the same bytes may be what serves it) — whoever found it (a seed before
        //the library's lock was taken, a publish before, a seed of another package's copy).
        const std::string Stamp = Platform::FileStamp(F.string());
        std::string Cid;
        if (const auto K = Known.find(F.string()); K != Known.end() && !Stamp.empty() && K->second.second == Stamp
            && StorageListing::CidRefused(K->second.first, Size).empty() && IpfsWrapper::HeldWhole(K->second.first))
            Cid = K->second.first;
        if (Cid.empty())
        {
            std::string AErr;
            Cid = IpfsWrapper::AddNoCopy(F.string(), &AErr);
            //Held in part only (a reference whose file is gone): the node keeps the reference it has rather than add
            //this file's, so the old one goes and this file is added again.
            if (!Cid.empty() && !IpfsWrapper::HeldWhole(Cid)) { IpfsWrapper::DropRef(Cid); Cid = IpfsWrapper::AddNoCopy(F.string(), &AErr); }
            if (Cid.empty()) return Fail("could not seed " + F.string() + (AErr.empty() ? std::string() : " (" + AErr + ")"));
            if (!IpfsWrapper::HeldWhole(Cid)) return Fail("could not seed " + F.string() + ": the node does not hold " + Cid + " whole");
            Stamps Now = StampsOf(Cid);
            Now[F.string()] = Platform::FileStamp(F.string());
            NoteVerified(Cid, Now);
            if (R) { ++R->Seeded; ++R->Read; }
        }
        if (const std::string Why = StorageListing::CidRefused(Cid, Size); !Why.empty())
            return Fail(F.string() + " was seeded as " + Cid + ", which is not its recipe's CID: " + Why);
        Listing[Rel] = nlohmann::ordered_json::array({ Size, Cid });
    }
    return true;
}

std::string StorageDrift(const std::filesystem::path &Folder)
{
    namespace fs = std::filesystem;
    const fs::path Package = fs::absolute(Folder).lexically_normal();
    //A peer's package not downloaded whole: told as such (and told otherwise once it is, so a publish refused for it is
    //tried again).
    if (const auto Gap = StorageListing::Missing(Package, StorageListing::ReceivedName); !Gap.empty())
        return "not downloaded whole yet (" + std::to_string(Gap.size()) + " file(s) to fetch)";
    nlohmann::ordered_json L;
    std::string Why;
    if (!StorageListing::Read(Package, L, &Why)) return Why;
    //Its files as the CID cache walks them (hidden names skipped, linked folders followed once, 31 deep). A .json file is
    //taken for one of its node files unless the listing names it (a loose one added since is seen at the next publish).
    std::set<std::string> OnDisk;
    std::error_code Ec;
    std::set<fs::path> Seen{ fs::canonical(Package, Ec) };
    for (fs::recursive_directory_iterator It(Package, fs::directory_options::follow_directory_symlink | fs::directory_options::skip_permission_denied, Ec), End;
         !Ec && It != End; It.increment(Ec))
    {
        std::error_code Fe;
        const std::string N = It->path().filename().string();
        if (N.empty() || N[0] == '.') { if (It->is_directory(Fe)) It.disable_recursion_pending(); continue; }
        if (It->is_directory(Fe))
        {
            if (It.depth() >= 31 || !Seen.insert(fs::canonical(It->path(), Fe)).second) It.disable_recursion_pending();
            continue;
        }
        if (!It->is_regular_file(Fe)) continue;
        const std::string Rel = It->path().lexically_relative(Package).generic_string();
        if (It->path().extension() == ".json" && !L.contains(Rel)) continue;
        OnDisk.insert(Rel);
    }
    if (Ec) return "cannot list " + Package.string() + ": " + Ec.message();
    for (const StorageListing::Entry &E : StorageListing::Entries(Package, L))
    {
        if (!OnDisk.erase(E.Path)) return E.Path + " is gone";
        const auto Sz = fs::file_size(E.File, Ec);
        if (Ec || static_cast<long long>(Sz) != E.Size) return E.Path + " changed";
        const auto Known = VerifiedStamps(E.Cid);
        const std::string Stamp = Platform::FileStamp(E.File.string());
        if (!Known || !Known->count(E.File.string()) || Known->at(E.File.string()) != Stamp || Stamp.empty())
            return E.Path + " changed since it was seeded";
    }
    if (!OnDisk.empty()) return *OnDisk.begin() + " is new";
    return {};
}

// Share a local package: seed every node's content (SeedNodeContent), then SAVE the package — a generation-6 re-mint,
// since recording a SOURCE changes a node's bytes and so its name — and optionally export a node-files-only copy.
//The file an export leaves in its folder: a folder holding it is an export's, to be replaced by the next one.
static constexpr const char *kExportMarker = ".vgexport";

std::string ExportDestRefused(const std::string &SrcDir, const std::string &DestDir)
{
    namespace fs = std::filesystem;
    std::error_code Ec, Ed;
    const fs::path Src = fs::weakly_canonical(SrcDir, Ec), Dest = fs::weakly_canonical(DestDir, Ed);
    if (Ec || Src.empty()) return "the package folder " + SrcDir + " cannot be read";
    if (Ed || DestDir.empty()) return "the export folder " + DestDir + " cannot be resolved";
    if (Dest == Dest.root_path()) return "the export folder is the root of the disk";
    const auto Under = [](const fs::path &In, const fs::path &Of) {   // In is Of or inside it
        const auto R = In.lexically_relative(Of);
        return !R.empty() && *R.begin() != "..";
    };
    if (Under(Src, Dest)) return "the export folder " + Dest.string() + " holds the package itself";
    if (Under(Dest, Src)) return "the export folder " + Dest.string() + " is inside the package";
    if (const char *Home = std::getenv("HOME"); Home && *Home && Under(fs::weakly_canonical(Home, Ec), Dest))
        return "the export folder " + Dest.string() + " holds the home folder";
    if (fs::exists(Dest, Ec) && !fs::is_empty(Dest, Ec) && !fs::exists(Dest / kExportMarker, Ec))
        return "the export folder " + Dest.string() + " is not empty and no export made it: give an empty or new folder";
    return {};
}

bool PublishPackage(const std::string &PackageDir, const std::string &DehydratedDestDir, std::string *Error,
                    const std::vector<std::filesystem::path> &Roots, const std::string &UserDataRoot)
{
    auto Fail = [&](const std::string &M) -> bool { if (Error) *Error = M; LogErr("PackageCatalog::PublishPackage", M); return false; };
    std::error_code Ec;
    const std::filesystem::path Pkg(PackageDir);
    if (!std::filesystem::is_directory(Pkg, Ec)) return Fail("not a package directory: " + PackageDir);
    //The export folder is replaced whole: refused before anything is minted when it is not one to replace.
    if (!DehydratedDestDir.empty())
        if (const std::string Why = ExportDestRefused(PackageDir, DehydratedDestDir); !Why.empty()) return Fail(Why);
    if (!IpfsWrapper::DaemonRunning())
        LogWarn("PackageCatalog::PublishPackage",
                "IPFS node not online yet - CIDs will be computed but content seeds to peers only once it connects.");
    PkgDoc::Document Doc;
    for (const std::string &Odd : Doc.Load(Pkg)) LogWarn("PackageCatalog::PublishPackage", Odd);
    //A file that does not parse may well have been a node: it is absent from what is published, so it is a gap.
    for (const std::string &F : Doc.Unparseable())
        LogErr("PackageCatalog::PublishPackage", "SKIPPING unparseable " + F + " - if it was a node, it is ABSENT from the "
                                                 "published package.");
    SeedReport R;
    {
    const VerifiedPass Pass;   // the record is written once, for every node
    for (int I = 0; I < Doc.Count(); ++I)
    {
        nlohmann::ordered_json N = Doc.Node(I);
        bool Changed = false;
        std::string Err;
        if (!SeedNodeContent(N, Pkg, R, Changed, &Err)) return Fail(Err);
        if (Changed) Doc.Replace(I, std::move(N));
    }
    }
    const PkgDoc::SaveReport S = Doc.Save(Pkg, Roots, UserDataRoot);
    if (!S.Ok) return Fail("could not save the seeded package: " + S.Error);
    for (const std::string &L : S.Log) LogOut("PackageCatalog::PublishPackage", L);
    for (const std::string &W : S.Warnings) LogErr("PackageCatalog::PublishPackage", W);
    LogSucc("PackageCatalog::PublishPackage", "Seeded " + PackageDir + " (" + std::to_string(R.Seeded)
            + " of " + std::to_string(R.Walked) + " layer(s) + " + std::to_string(R.Covers) + " cover(s) newly seeded"
            + (R.Repaired ? ", " + std::to_string(R.Repaired) + " re-seeded after DRIFT" : "")
            + (R.SizesStamped ? ", " + std::to_string(R.SizesStamped) + " SIZE backfilled" : "")
            + "; " + std::to_string(S.Written) + " node file(s) written, " + std::to_string(S.Cascaded) + " re-minted elsewhere)");
    for (const std::string &P : R.Unfetchable)
        LogErr("PackageCatalog::PublishPackage", "layer '" + P + "' has no CID and no local file - it will be "
                                                 "published as an UNFETCHABLE reference.");
    for (const std::string &P : R.Unshareable)
        LogErr("PackageCatalog::PublishPackage", "DIR layer '" + P + "' is local content - a peer cannot fetch a "
                                                 "directory; ship it as a ZIP.");
    if (R.BadCovers)
        LogErr("PackageCatalog::PublishPackage", std::to_string(R.BadCovers) + " COVER field(s) in " + PackageDir
                   + " are not {FILE, SOURCE, SIZE} objects - cover art in any other shape is never content-addressed.");
    if (!R.Unfetchable.empty() || !R.Unshareable.empty() || R.BadCovers || !Doc.Unparseable().empty())
        LogErr("PackageCatalog::PublishPackage", "PUBLISHED WITH GAPS: " + std::to_string(Doc.Unparseable().size())
                   + " unparseable file(s), " + std::to_string(R.Unfetchable.size())
                   + " unfetchable layer(s), " + std::to_string(R.Unshareable.size()) + " local-only DIR layer(s), "
                   + std::to_string(R.BadCovers) + " unaddressable cover(s) in " + PackageDir + ".");
    if (!DehydratedDestDir.empty())
    {
        std::filesystem::remove_all(DehydratedDestDir, Ec);
        const int Copied = MirrorDehydrated(PackageDir, DehydratedDestDir);
        std::ofstream Mark(std::filesystem::path(DehydratedDestDir) / kExportMarker, std::ios::binary);
        Mark << "an export of " << PackageDir << "\n";
        if (!Mark.flush())
            LogWarn("PackageCatalog::PublishPackage", "could not mark " + DehydratedDestDir + " as an export: the next export there is refused");
        LogSucc("PackageCatalog::PublishPackage", "Exported dehydrated manifest to " + DehydratedDestDir
                + " (" + std::to_string(Copied) + " JSON fragment(s))");
    }
    return true;
}

long long DebugVerifiedFileIo() { return g_VerifiedFileIo.load(); }

int StampNodeCids(const std::filesystem::path &Root,
                  const std::map<std::string, std::string> &HandleToCid, std::string *Error)
{
    namespace fs = std::filesystem;
    std::error_code Ec;
    if (!fs::is_directory(Root, Ec)) return 0;

    // A ref absent from the map is an already-frozen EXTERNAL dep (cross-bundle / shared library) — left as-is,
    // exactly as FreezeNodeJson passes it through (the two share ManifestModel::RemapOverRefs).
    const auto UpdateNode = [&](nlohmann::ordered_json &N) -> bool {
        if (!ManifestModel::IsNodeObject(N)) return false;
        // ONLY touch a locally-AUTHORED node — one that carries a stored "CID" handle. A node with no "CID" is a
        // fetched/received block (its handle was stripped on landing); rewriting its refs would corrupt the block it
        // was fetched as (an installed peer package's shared node) — leave it entirely alone.
        if (!(N.contains("CID") && N["CID"].is_string())) return false;
        bool Ch = false;
        // The node's own handle (its stored last-minted CID) → its fresh CID.
        const auto It = HandleToCid.find(N["CID"].get<std::string>());
        if (It != HandleToCid.end() && It->second != N["CID"].get<std::string>()) { N["CID"] = It->second; Ch = true; }
        // Every OVER ref (plain, any-of member, NOT) through the ONE remapper freeze uses.
        Ch = NodeRefs::Remap(N, [&](const std::string &R) {
            const auto Rt = HandleToCid.find(R);
            return Rt != HandleToCid.end() ? Rt->second : R;
        }) || Ch;
        return Ch;
    };

    // TWO-PHASE so a partial failure can NEVER leave the tree with mixed stale/fresh handles (a referrer pointing at a
    // parent's OLD published CID reads as a valid external dep and would silently pin the previous version — a class the
    // Model C ref form makes silent, unlike a dangling label). Phase 1: write every changed file to a sibling ".vgtmp"
    // (a byte-identical dump(4)); if ANY write fails, remove every tmp and abort with the tree UNCHANGED (still fully
    // consistent — every handle stays at its pre-publish value, which freeze remaps deterministically). Phase 2: rename
    // all tmps into place (a same-dir rename is atomic and, after all the writes succeeded, near-certain).
    std::vector<fs::path> Pending;   // committed tmps awaiting rename → their real path is Tmp without ".vgtmp"
    auto CleanupTmps = [&](const std::vector<fs::path> &Tmps) { for (const fs::path &T : Tmps) { std::error_code Rm; fs::remove(T, Rm); } };

    fs::recursive_directory_iterator It(Root, fs::directory_options::skip_permission_denied, Ec), End;
    for (; It != End; It.increment(Ec))
    {
        if (Ec) { Ec.clear(); continue; }   // a permission-denied subdir mid-walk must not truncate the stamp
        const auto &E = *It;
        if (E.is_directory(Ec) && E.path().filename().string().rfind("_peer_", 0) == 0)
        { It.disable_recursion_pending(); continue; }   // never rewrite a received stub (browse-only, never minted)
        if (!E.is_regular_file(Ec) || E.path().extension() != ".json") continue;
        nlohmann::ordered_json J;
        if (!NodeGraph::ReadTreeJsonBounded(E.path(), J)) continue;
        if (J.is_object() && J.contains("GEN10")) continue;   // a gen 10 node is never written from how it was read (lowered)
        bool Ch = false;
        if (J.is_array()) { for (auto &N : J) Ch = UpdateNode(N) || Ch; }
        else Ch = UpdateNode(J);
        if (!Ch) continue;

        // dump(4), no trailing newline — byte-identical to SaveNodes / the POS+SOURCE stampers, so a stamp doesn't
        // reflow the file (which would change its bytes with no semantic change and re-mint an identical node).
        const fs::path Tmp = E.path().string() + ".vgtmp";
        std::ofstream Out(Tmp, std::ios::binary | std::ios::trunc);
        if (!Out) { if (Error) *Error = "could not write " + Tmp.string(); CleanupTmps(Pending); return -1; }
        Out << J.dump(4);
        Out.flush();
        if (!Out.good())
        { std::error_code Rm; fs::remove(Tmp, Rm);
          if (Error) *Error = "write failed (disk full?) for " + E.path().string();
          CleanupTmps(Pending); return -1; }
        Pending.push_back(Tmp);
    }

    int Rewritten = 0;
    for (const fs::path &Tmp : Pending)
    {
        fs::path Real = Tmp; Real.replace_extension();   // strip ".vgtmp" → the original path (…/x.json.vgtmp → …/x.json)
        std::error_code Rn;
        fs::rename(Tmp, Real, Rn);
        if (Rn)   // extremely unlikely after all writes succeeded; report loudly (some may already be committed)
        { std::error_code Rm; fs::remove(Tmp, Rm);
          LogErr("PackageCatalog::StampNodeCids", "could not commit " + Real.string() + ": " + Rn.message()
                 + " — re-run Verify & Publish"); }
        else ++Rewritten;
    }
    if (Rewritten)
        LogOut("PackageCatalog::StampNodeCids", "wrote fresh CIDs into " + std::to_string(Rewritten) + " node file(s)");
    return Rewritten;
}

std::map<std::string, std::string> SeedTargets(const std::string &Dir, bool CoversOnly)
{
    namespace fs = std::filesystem;
    std::map<std::string, std::string> Out = ManifestTargets(Dir, CoversOnly, true);
    if (CoversOnly) return Out;
    //Gen 10: every package's storage its listings name (what its publish seeded, what a peer listed and a download
    //fetched), the files that are there. Not in ManifestTargets: what a source's upgrade compares is its nodes' own.
    std::error_code Ec;
    for (fs::recursive_directory_iterator It(Dir, fs::directory_options::skip_permission_denied, Ec), End; It != End; It.increment(Ec))
    {
        if (Ec) { Ec.clear(); continue; }
        if (It->is_directory(Ec) && NodeGraph::IsFetchScratchDir(It->path())) { It.disable_recursion_pending(); continue; }
        const std::string N = It->path().filename().string();
        if ((N != StorageListing::FileName && N != StorageListing::ReceivedName) || !It->is_regular_file(Ec)) continue;
        const fs::path Pkg = It->path().parent_path();
        nlohmann::ordered_json L;
        if (StorageListing::Read(Pkg, L, nullptr, nullptr, N.c_str()))
            for (const StorageListing::Entry &E : StorageListing::Entries(Pkg, L))
                if (NodeGraph::PathWithin(Pkg, E.File) && fs::is_regular_file(E.File, Ec)) Out[E.File.generic_string()] = E.Cid;
    }
    return Out;
}

std::map<std::string, std::string> ManifestTargets(const std::string &Dir, bool CoversOnly, bool ExistingOnly)
{
    namespace fs = std::filesystem;
    // Every CID-referenced local file (path → recorded SOURCE CID) across a folder's node JSONs, de-duped by path so a
    // file referenced by several nodes is seeded once. Pure (no IPFS) — the reference source of what SeedDirectory adds.
    std::map<std::string, std::string> ToSeed;
    std::error_code Ec;
    for (fs::recursive_directory_iterator It(Dir, fs::directory_options::skip_permission_denied, Ec), End;
         It != End; It.increment(Ec))
    {
        if (Ec) { Ec.clear(); continue; }
        if (It->is_directory(Ec) && NodeGraph::IsFetchScratchDir(It->path())) { It.disable_recursion_pending(); continue; }
        if (!It->is_regular_file(Ec) || It->path().extension() != ".json") continue;

        nlohmann::ordered_json J;
        if (!NodeGraph::ReadTreeJsonBounded(It->path(), J)) continue;   // bounded: hostile bytes live in the tree now
        const fs::path Bundle = It->path().parent_path();

        //Every file-backed entry recorded with a CID (a content layer's SOURCE, a cover's SOURCE). ExistingOnly is
        //what SEEDING wants (you cannot reference bytes you do not have). An UPGRADE diff wants the recorded targets
        //regardless: the staged new tree is manifests-only, so every content file is absent. generic_string()
        //(forward slashes) NOT string() (native): Windows backslash keys broke cross-platform lookups and de-dup.
        for (const FileEntry &F : FileEntriesOf(J))
        {
            if (CoversOnly && !F.Cover) continue;                          // covers-only skips layers
            const nlohmann::ordered_json &H = *F.Holder;
            if (!H.is_object() || F.File.empty() || RuntimeSourced(F.File)) continue;
            const std::string Cid = (H.contains("SOURCE") && H["SOURCE"].is_string()) ? H["SOURCE"].get<std::string>() : std::string();
            if (Cid.empty()) continue;
            const fs::path Local = ContentFile::Path(Bundle, F.File, Cid);
            //A node names a file of ITS package: an absolute or "../" FILE (a peer's node, landed verbatim) would
            //have seeding read — and pin, and announce — any file on the machine, /dev/zero included (forever).
            if (!NodeGraph::PathWithin(Bundle, Local)) continue;
            if (!ExistingOnly || fs::is_regular_file(Local, Ec)) ToSeed[Local.generic_string()] = Cid;
        }
    }
    return ToSeed;
}

int SeedDirectory(const std::string &Dir,
                  const std::function<void(int, int, const std::string &)> &Progress,
                  int *Mismatched, bool CoversOnly, bool Overwrite, bool Verify,
                  std::vector<SeedFailure> *Failures, const std::atomic<bool> *Stop)
{
    namespace fs = std::filesystem;
    if (Mismatched) *Mismatched = 0;

    // 1) Collect every CID-referenced content file (path → recorded SOURCE CID) from the bundles' node JSONs.
    const std::map<std::string, std::string> ToSeed = SeedTargets(Dir, CoversOnly);

    // 2) Add each by reference (re-hash → filestore ref + pin + reprovide). Count parity matches vs changed files.
    //    Modes: ADDITIVE (default) skips a CID the node already holds with an intact backing file (no re-hash); it
    //    still re-points ORPHANED references (backing file gone — the seed-source moved) and adds new content.
    //    OVERWRITE re-references every file. Either way, a still-held reference is dropped first (the node's filestore
    //    skips re-adding a block it already has, so the stale reference must go before AddNoCopy can re-point it).
    int Seeded = 0, Skipped = 0, Done = 0;
    const int Total = (int)ToSeed.size();
    //Held whole is held, its backing files all there: asked of every target at once (a heal for one moved file walked
    //every leaf of the library one target at a time); only the rest are asked one by one.
    std::vector<std::string> Cids;
    Cids.reserve(ToSeed.size());
    for (const auto &[Path, Cid] : ToSeed) Cids.push_back(Cid);
    const std::vector<bool> Whole = IpfsWrapper::HeldWholeMany(Cids);
    size_t At = 0;
    for (const auto &[Path, Cid] : ToSeed)
    {
        if (Stop && Stop->load()) break;
        const bool IsWhole = Whole[At++];
        const bool Has     = IsWhole || IpfsWrapper::HasLocal(Cid);
        const bool Orphan  = !IsWhole && Has && IpfsWrapper::CidMissing(Cid);

        // SELF-CHECK BEFORE SKIPPING. HasLocal + CidMissing only answer "do we hold it?" and "is the backing file
        // GONE?" — neither reads a byte, so a file whose CONTENTS changed answered has=true, orphan=false and was
        // skipped AND counted as seeded. That is exactly how "Seeded 5/5" was reported over unservable content,
        // and how 933 bad references accumulated unnoticed until a full sweep went looking.
        //
        // The free half of the check: compare the file on disk against the payload size the CID represents (root
        // block only). A rebuilt zip or re-authored delta almost never lands on the identical byte count. It is a
        // filter, not a proof — a same-size edit still needs Verify's byte read — but it costs one stat.
        bool Stale = false;
        if (Has && !Orphan)
        {
            std::error_code Sc;
            const auto OnDisk   = (long long)fs::file_size(Path, Sc);
            const long long Was = IpfsWrapper::CidFileSizeLocal(Cid);
            // ONLY a file that SHRANK is broken. A file that GREW still has every published byte where the
            // references expect it, so the recorded CID stays fully deliverable (verified: appending 4 KiB leaves
            // it servable). Treating "grew" as stale would drop a WORKING reference and re-add under a different
            // CID — actively breaking delivery of the CID peers are asking for, in the name of repairing it.
            if (!Sc && Was >= 0 && OnDisk < Was)
            {
                Stale = true;
                LogWarn("PackageCatalog::SeedDirectory", "backing file truncated (" + std::to_string(Was)
                        + " → " + std::to_string(OnDisk) + " bytes): " + Path);
            }
            else if (!Sc && Was >= 0 && OnDisk > Was)
                LogOut("PackageCatalog::SeedDirectory", "file has grown since publish (" + std::to_string(Was)
                       + " → " + std::to_string(OnDisk) + " bytes) — published bytes still intact: " + Path);
            else if (Verify && !IpfsWrapper::VerifyCid(Cid).empty())
            {
                Stale = true;   // bytes disagree at the same size — only a real read finds this
                LogWarn("PackageCatalog::SeedDirectory", "unservable reference (bytes changed): " + Path);
            }
        }

        if (Has && !Orphan && !Stale && !Overwrite) { ++Skipped; ++Seeded; }   // genuinely intact → leave it
        else
        {
            if (Orphan)                                              // observability: the self-heal case (backing moved/re-created)
                LogOut("PackageCatalog::SeedDirectory", "re-pointing orphaned reference " + Cid + " -> " + Path);
            if (Has) IpfsWrapper::DropRef(Cid);                       // clear the stale/old reference so the re-add isn't deduped
            std::string Err;
            //Added only as its recorded CID, in the one read that checks it: a file that is not its recorded CID must
            //not be pinned and announced under whatever it does hash to.
            const std::string Got = IpfsWrapper::AddNoCopyIf(Path, Cid, &Err);
            // A re-add that yields the SAME CID is a genuine self-heal: the reference was stale, the bytes are the
            // ones we published, and we can serve it again. A DIFFERENT CID is NOT a heal — the file no longer is
            // what we published, and silently accepting it would republish under a new CID while quietly orphaning
            // the one peers are asking for. That is an error for a human, never an automatic fix.
            if (Got == Cid) ++Seeded;
            else
            {
                if (Mismatched) ++*Mismatched;
                if (Failures) Failures->push_back({ Path, Cid, Got });
                LogWarn("PackageCatalog::SeedDirectory", "CID mismatch (file changed since publish?) for " + Path
                        + (Got.empty() ? (" — could not read or add: " + Err) : (" — got " + Got + ", expected " + Cid)));
            }
        }
        ++Done;
        if (Progress) Progress(Done, Total, fs::path(Path).filename().string());
    }
    LogSucc("PackageCatalog::SeedDirectory",
            "Seeded " + std::to_string(Seeded) + "/" + std::to_string(Total) + " referenced file(s) from " + Dir
            + " (" + std::to_string(Skipped) + " already-seeded skipped, mode=" + (Overwrite ? "overwrite" : "additive") + ")");
    return Seeded;
}

std::vector<std::string> SeedRoots(const nlohmann::ordered_json &GlobalConfigJSON)
{
    std::vector<std::string> Roots;
    std::error_code Ec;
    if (const std::string Lib = LibraryRootDir(GlobalConfigJSON); !Lib.empty() && std::filesystem::is_directory(Lib, Ec))
        Roots.push_back(Lib);
    for (const std::string &D : PackageSourceDirs(GlobalConfigJSON))   // a source inside the LIBRARY is walked with it
        if (std::none_of(Roots.begin(), Roots.end(), [&](const std::string &R) { return R == D || NodeGraph::PathWithin(R, D); }))
            Roots.push_back(D);
    return Roots;
}

namespace
{
//Files whose bytes were found not to be the CID their node records, as they were then (Platform::FileStamp): every
//start's seed pass hashed them again, a gigabyte each, to find the same thing. Kept in CACHE/seedmismatch.json;
//a file that changes since, or a node that comes to record another CID, is read again.
struct Mismatch { std::string Stamp, Recorded, Actual; };
const char *const kMismatchShape = "vgseedmismatch 1";
std::mutex g_MismatchMu;

std::filesystem::path MismatchPath() { return AppPaths::DataRoot() / "CACHE" / "seedmismatch.json"; }

std::map<std::string, Mismatch> LoadMismatches()
{
    std::lock_guard<std::mutex> Lk(g_MismatchMu);
    std::map<std::string, Mismatch> Out;
    if (!AppPaths::DataRootSet()) return Out;
    try
    {
        std::ifstream In(MismatchPath());
        if (!In) return Out;
        const nlohmann::json J = nlohmann::json::parse(In, nullptr, false);
        if (!J.is_object() || J.value("format", std::string()) != kMismatchShape) return Out;
        for (const auto &[Path, V] : J.at("files").items())
            Out[Path] = Mismatch{ V.at(0).get<std::string>(), V.at(1).get<std::string>(), V.at(2).get<std::string>() };
    }
    catch (const std::exception &) { Out.clear(); }
    return Out;
}

void SaveMismatches(const std::map<std::string, Mismatch> &M)
{
    if (!AppPaths::DataRootSet()) return;   // a test or tool that set no data dir never writes into ~/.VidyaGod
    std::lock_guard<std::mutex> Lk(g_MismatchMu);
    nlohmann::json Files = nlohmann::json::object();
    for (const auto &[Path, X] : M) Files[Path] = { X.Stamp, X.Recorded, X.Actual };
    namespace fs = std::filesystem;
    std::error_code Ec;
    const fs::path Path = MismatchPath();
    fs::create_directories(Path.parent_path(), Ec);
    const fs::path Tmp = Path.string() + ".tmp";
    {
        std::ofstream Out(Tmp, std::ios::trunc);
        if (!Out) return;
        Out << nlohmann::json{{"format", kMismatchShape}, {"files", std::move(Files)}}.dump();
        if (!Out) { Out.close(); fs::remove(Tmp, Ec); return; }
    }
    fs::rename(Tmp, Path, Ec);
    if (Ec) fs::remove(Tmp, Ec);
}

//Still pinned, and announced, over a file that is gone — and Path, the library's copy, is not those bytes: nothing here
//can serve it, so it stops being offered (what the start's heal did, before the seed pass replaced it). Only a GONE
//file: content whose file is there but incomplete may be a download in progress, writing into it.
void DropIfDead(const std::string &Cid, const std::string &Path)
{
    if (!IpfsWrapper::HasLocal(Cid) || !IpfsWrapper::CidMissing(Cid)) return;
    LogWarn("PackageCatalog::SeedUnheld", "dropped " + Cid + ": its file is gone and " + Path + " is not it");
    IpfsWrapper::DropRef(Cid);
}
} // namespace

int SeedUnheld(const std::string &Dir, std::vector<SeedFailure> *Failures)
{
    namespace fs = std::filesystem;
    //A peer's download of a game containing a library this machine never held stalled on it: the seeder answered
    //"block not found" for DirectShow, LAVFilters, DirectPlay and DxWnd on the replication, and only a pinning
    //gateway saved the download.
    //
    //It reads gigabytes in the background, so its reads yield to everyone else's (a game loading, the user's copy),
    //and it holds the smallest files first: one disc image at the front no longer kept every small file unheld for the
    //twenty minutes it takes, every start — the app was closed sooner, and the next start began it again.
    struct Todo { std::string Path, Cid; std::uintmax_t Size; };
    std::vector<Todo> Unheld;
    std::map<std::string, Mismatch> Known = LoadMismatches();
    bool KnownChanged = false;
    if (!IpfsWrapper::Available()) return 0;                            // no node (adding needs no network, just a node)
    const auto Targets = SeedTargets(Dir);
    //Whole, not merely "has": that seeder HELD each zip's root block — and served it, and announced it — with none of
    //the leaves. Whole also asks the files its references point into (wherever they are: this path or another copy)
    //are there and not cut short. Asked of all of them at once: one at a time, every start read the store's 3.6 M
    //leaf references in a row before the first file was seeded.
    std::vector<std::string> Cids;
    Cids.reserve(Targets.size());
    for (const auto &[Path, Cid] : Targets) Cids.push_back(Cid);
    const std::vector<bool> Whole = IpfsWrapper::HeldWholeMany(Cids);
    size_t At = 0;
    for (const auto &[Path, Cid] : Targets)
    {
        if (Whole[At++]) continue;
        std::error_code Ec;
        const std::uintmax_t Size = fs::file_size(Path, Ec);
        if (const auto K = Known.find(Path); K != Known.end() && K->second.Recorded == Cid && K->second.Stamp == Platform::FileStamp(Path))
        {
            if (Failures) Failures->push_back({ Path, Cid, K->second.Actual });
            DropIfDead(Cid, Path);                                      // its other copy may have gone since
            continue;                                                   // the same bytes found wrong before: not read again
        }
        Unheld.push_back({ Path, Cid, Ec ? 0 : Size });
    }
    std::stable_sort(Unheld.begin(), Unheld.end(), [](const Todo &A, const Todo &B) { return A.Size < B.Size; });
    if (!Unheld.empty())
    {
        std::uintmax_t Total = 0;
        for (const Todo &T : Unheld) Total += T.Size;
        LogOut("PackageCatalog::SeedUnheld", std::to_string(Unheld.size()) + " content file(s) named here are not held whole: "
               + HumanBytes(static_cast<long long>(Total)) + " to read, smallest first, under " + Dir);
    }

    int Added = 0;
    for (const Todo &T : Unheld)
    {
        if (!IpfsWrapper::Available()) break;
        const std::string Stamp = Platform::FileStamp(T.Path);
        std::string Err;
        const std::string Got = IpfsWrapper::AddNoCopyIf(T.Path, T.Cid, &Err, true);   // checked as it is read: wrong bytes are never added
        if (Got == T.Cid) { ++Added; KnownChanged |= Known.erase(T.Path) > 0; continue; }
        if (Failures) Failures->push_back({ T.Path, T.Cid, Got });
        LogWarn("PackageCatalog::SeedUnheld", "not added — " + T.Path + (Got.empty() ? (" could not be read: " + Err) : (" is " + Got + ", its node records " + T.Cid)));
        if (!Got.empty()) DropIfDead(T.Cid, T.Path);
        //Remembered only when what was read is what is there: a file written to while it was read is read again. Saved
        //at once: an app closed before the pass ends (it reads for many minutes) keeps what it found.
        if (!Got.empty() && !Stamp.empty() && Platform::FileStamp(T.Path) == Stamp) { Known[T.Path] = Mismatch{ Stamp, T.Cid, Got }; SaveMismatches(Known); }
    }
    //Entries for files gone go too.
    for (auto It = Known.begin(); It != Known.end(); )
    {
        std::error_code Ec;
        if (fs::exists(It->first, Ec)) ++It;
        else { It = Known.erase(It); KnownChanged = true; }
    }
    if (KnownChanged) SaveMismatches(Known);
    if (Added) LogSucc("PackageCatalog::SeedUnheld", "added " + std::to_string(Added) + " content file(s) this node named but did not hold, under " + Dir);
    return Added;
}

HealReport HealSourceContent(const nlohmann::ordered_json &GlobalConfigJSON, const HealOptions &Options)
{
    HealReport R;
    const std::vector<std::string> Dirs = PackageSourceDirs(GlobalConfigJSON);
    std::set<std::string> Referenced;
    std::map<std::string, std::string> AllTargets;   // path → recorded CID, across every source
    for (const std::string &Dir : Dirs)
    {
        R.Repointed += SeedDirectory(Dir);   // additive: re-points orphaned refs, skips intact CIDs (no re-hash)
        for (const auto &[Path, Cid] : SeedTargets(Dir)) { Referenced.insert(Cid); AllTargets[Path] = Cid; }
    }

    // DEEP: the cheap pass above only stats backing paths, so it cannot see a reference whose file still exists but
    // whose BYTES no longer match — the failure that makes a requesting peer hang forever (we advertise a block we
    // cannot deliver). Read every referenced CID back through the same blockstore path bitswap serves from.
    if (Options.Deep)
    {
        // Scan the WHOLE filestore index, not just the CIDs the manifests record: a stale entry can survive under a
        // CID nothing references any more (a superseded delta, a re-published package), and we keep advertising it.
        // Starting from the recorded CIDs would never reach it, yet it is exactly what hangs a requesting peer.
        LogOut("PackageCatalog::HealSourceContent", "deep verify: reading every filestore reference back…");
        const std::vector<IpfsWrapper::UnservableRef> Bad = IpfsWrapper::UnservableRefs();
        R.Verified = (int)AllTargets.size();

        // Group by backing file: one file's many bad leaves need exactly one drop+re-add, not one per leaf.
        std::map<std::string, std::vector<std::string>> ByPath;   // path → offending CIDs
        for (const IpfsWrapper::UnservableRef &U : Bad)
        {
            LogWarn("PackageCatalog::HealSourceContent",
                    "unservable ref " + U.Cid + " (status " + std::to_string(U.Status) + ") backed by "
                    + U.Path + (U.Err.empty() ? "" : " — " + U.Err));
            ByPath[U.Path].push_back(U.Cid);
        }

        for (const auto &[Path, Cids] : ByPath)
        {
            std::error_code Ec;
            if (Path.empty() || !std::filesystem::exists(Path, Ec))
            {
                // Backing gone and nothing on disk to re-point at: dropping the closure is the whole repair — it
                // stops us advertising a block we can never deliver.
                IpfsWrapper::DropRefs({ Cids.begin(), Cids.end() });
                ++R.PrunedUnservable;
                continue;
            }
            // The file IS there but its bytes no longer match. A plain re-add dedup-skips (the CID is already
            // indexed and boxo will not re-reference it), so the closure MUST be dropped first — this is precisely
            // the step that makes "--seed --overwrite" appear to succeed while changing nothing.
            IpfsWrapper::DropRefs({ Cids.begin(), Cids.end() });
            const auto It = AllTargets.find(Path);
            std::string AddErr;
            const std::string Got = IpfsWrapper::AddNoCopy(Path, &AddErr);
            if (Got.empty())                { R.Unrepaired.push_back(Path + ": re-add failed: " + AddErr); continue; }
            if (It == AllTargets.end())     { ++R.StaleRepaired; continue; }   // not manifest-referenced: dropping was the fix
            if (Got != It->second)
            {
                // The file's real content hashes to something else, so the node JSON has been publishing a CID
                // nobody can ever fetch. Rewriting it here would silently change what this node publishes and
                // invalidate the collection CID, so surface it for a human instead.
                R.Drift.push_back(Path + ": recorded " + It->second + " but content is " + Got);
                continue;
            }
            const std::string Again = IpfsWrapper::VerifyCid(It->second);
            if (Again.empty()) ++R.StaleRepaired;
            else               R.Unrepaired.push_back(Path + " (" + It->second + "): still unservable: " + Again);
        }

        // Recorded CIDs the index has no entry for at all (never seeded under that CID) never surface above, since
        // there is nothing to verify — catch them here so a cold peer's "download hangs forever" becomes visible.
        for (const auto &[Path, Cid] : AllTargets)
            if (!IpfsWrapper::HasLocal(Cid))
                R.Drift.push_back(Path + ": recorded " + Cid + " is not held locally at all (never seeded)");
    }

    // Config-level CIDs (package sources, published package folders) are pinned but never appear inside node JSONs —
    // count them as referenced so the prune below can never touch them.
    if (GlobalConfigJSON.contains("Settings") && GlobalConfigJSON["Settings"].is_object())
    {
        const auto &S = GlobalConfigJSON["Settings"];
        if (S.contains("PackageSources") && S["PackageSources"].is_array())
            for (const auto &Src : S["PackageSources"])
            {
                const std::string Cid = Src.is_object() ? Src.value("CID", std::string())
                                      : (Src.is_string() ? Src.get<std::string>() : std::string());
                if (!Cid.empty()) Referenced.insert(Cid);
            }
    }
    // The published packages' pin folders (their node files + their content), pinned recursively — dropping one
    // unpins the package from every pinning service.
    //And what they hold — the package's node folder and content folder, pinned recursively themselves, and the node
    //files pinned directly: counted unreferenced, a prune unpinned every package's own folders and nodes, and the
    //check of each unreferenced pin walked all of that content again.
    if (GlobalConfigJSON.contains("Pins") && GlobalConfigJSON["Pins"].is_object())
        for (const auto &[Pkg, Pin] : GlobalConfigJSON["Pins"].items())
        {
            if (!Pin.is_string() || Pin.get<std::string>().empty()) continue;
            Referenced.insert(Pin.get<std::string>());
            std::vector<std::string> Folders = { Pin.get<std::string>() };
            for (int Depth = 0; Depth < 3 && !Folders.empty(); ++Depth)
            {
                std::vector<std::string> Next;
                for (const std::string &F : Folders)
                {
                    std::map<std::string, std::string> Entries;
                    if (!IpfsWrapper::DirEntries(F, Entries)) continue;   // not a folder (a file, a node)
                    for (const auto &[Name, Cid] : Entries)
                        if (Referenced.insert(Cid).second && Cid.rfind("bafkrei", 0) != 0) Next.push_back(Cid);   // a raw node: no folder
                }
                Folders = std::move(Next);
            }
        }

    // Prune: a pin that is UNREFERENCED by any source AND UNSERVABLE (a backing file is gone) is the leftover of a
    // superseded publish — a deleted .meta staging mirror, a replaced delta, a re-published package. The re-point pass
    // above can't fix it (nothing records a current path for it), so it would sit as a red "missing files" row and a
    // broken serving promise forever; drop its reference closure + pin. Healthy unreferenced pins (e.g. a manually
    // seeded master folder) are left alone, as is anything still referenced (surfaced, not destroyed — re-seeding the
    // source is the fix there). Skipped entirely when no source yielded targets (a source disk that isn't mounted
    // would make EVERYTHING look unreferenced).
    // Guard on the SCANNED TARGETS, not on Referenced: main.cpp force-seeds the built-in library/runner source CIDs
    // into the config on every launch, so Referenced is never empty even when zero source directories exist on disk.
    // Using it here would let the prune run with no knowledge of what is referenced and delete live content — which
    // is exactly what happened the first time this was tested.
    if (AllTargets.empty()) { LogWarn("PackageCatalog::HealSourceContent",
                                      "no source directory yielded any referenced content — skipping prune"); return R; }
    for (const IpfsWrapper::PinEntry &P : IpfsWrapper::Pins())
    {
        if (Referenced.count(P.Cid)) continue;
        if (IpfsWrapper::CidMissing(P.Cid))
        {
            if (IpfsWrapper::DropRef(P.Cid)) ++R.PrunedUnservable;
        }
        else if (Options.PruneUnreferenced)
        {
            // Healthy, but nothing points at it: a superseded collection/package meta-CID (the IPFS tab's
            // "unknown" rows). Named in the log because this is the one prune that can throw away a hand-seeded
            // folder — which is why it is opt-in rather than part of the background pass.
            LogWarn("PackageCatalog::HealSourceContent", "dropping unreferenced pin " + P.Cid);
            if (IpfsWrapper::Unpin(P.Cid)) ++R.PrunedUnreferenced;
        }
    }
    if (R.PrunedUnservable)
        LogSucc("PackageCatalog::HealSourceContent",
                "pruned " + std::to_string(R.PrunedUnservable) + " stale pin(s) (unreferenced + backing file gone)");
    if (R.PrunedUnreferenced)
        LogSucc("PackageCatalog::HealSourceContent",
                "dropped " + std::to_string(R.PrunedUnreferenced) + " unreferenced pin(s)");
    return R;
}

int MirrorDehydrated(const std::string &SrcDir, const std::string &DestDir)
{
    std::error_code Ec;
    //Into itself it would copy what it copies, again at each run.
    {
        const auto Src = std::filesystem::weakly_canonical(SrcDir, Ec), Dest = std::filesystem::weakly_canonical(DestDir, Ec);
        const auto R = Dest.lexically_relative(Src);
        if (!R.empty() && *R.begin() != "..")
        { LogErr("PackageCatalog::MirrorDehydrated", DestDir + " is inside " + SrcDir + ": nothing mirrored"); return 0; }
    }
    std::filesystem::create_directories(DestDir, Ec);
    const std::filesystem::path Src(SrcDir), Dest(DestDir);
    int Copied = 0;
    // Recursively copy ONLY *.json, preserving the relative tree — this is what makes a Meta-CID text-only: cover PNGs,
    // content zips and runtime dirs (e.g. DEFPREFIX/) are left behind; covers travel as content CIDs in the JSON.
    for (const auto &Entry : std::filesystem::recursive_directory_iterator(Src, Ec))
    {
        if (!Entry.is_regular_file() || Entry.path().extension() != ".json") continue;   // manifests only
        std::error_code Ce;
        const std::filesystem::path Rel = std::filesystem::relative(Entry.path(), Src, Ce);
        if (Ce || Rel.empty()) continue;
        // Skip runtime/artifact subtrees. Only TOP-LEVEL package node fragments are manifests; DEFPREFIX (the wine
        // prefix) and USERDATA (persisted saves + the REGKEYS store) hold per-machine build/runtime state —
        // some of which happens to be .json (e.g. a generated prefix's winevulkan.json) and would otherwise bloat the
        // Meta-CID and make it non-reproducible across machines.
        bool Runtime = false;
        for (const auto &Part : Rel.parent_path())
        {
            const std::string P = Part.string();
            if (P == "DEFPREFIX" || P == "USERDATA") { Runtime = true; break; }
        }
        if (Runtime) continue;
        const std::filesystem::path Out = Dest / Rel;
        std::filesystem::create_directories(Out.parent_path(), Ce);

        std::filesystem::copy_file(Entry.path(), Out, std::filesystem::copy_options::overwrite_existing, Ce);
        if (Ce) LogWarn("PackageCatalog::MirrorDehydrated", "skip " + Entry.path().string() + " (" + Ce.message() + ")");
        else ++Copied;
    }
    return Copied;
}

// Mint a JSON-only Meta-CID for SrcDir (a single bundle OR a collection of bundle subdirs): (1) ensure every package's
// VFS content + covers are content-addressed (idempotent PublishPackage — writes SOURCE.CID into the node JSON);
// (2) AddNoCopyMeta(SrcDir) → the folder CID, seeded IN PLACE from the *.json manifests (no staging mirror; content +
// DEFPREFIX/USERDATA are excluded by the filestore builder itself). The CID is identical to a JSON-only mirror's.
// Returns "" on failure.
std::string PublishMetaCid(const std::string &SrcDir, std::string *Error, const std::vector<std::filesystem::path> &Roots,
                           const std::string &UserDataRoot)
{
    auto Fail = [&](const std::string &M) -> std::string { if (Error) *Error = M; LogErr("PackageCatalog::PublishMetaCid", M); return {}; };
    std::error_code Ec;
    if (!std::filesystem::is_directory(SrcDir, Ec)) return Fail("not a directory: " + SrcDir);

    // 1. Content-address content + covers (idempotent: already-CID'd layers are skipped).
    auto EnsureSeeded = [&](const std::string &PkgDir) -> bool {
        std::string E;
        if (!PublishPackage(PkgDir, "", &E, Roots, UserDataRoot)) { Fail("seed " + PkgDir + ": " + E); return false; }
        return true;
    };
    if (ScanBundleIdentity(SrcDir).Valid) { if (!EnsureSeeded(SrcDir)) return {}; }               // single package
    else                                                                                          // collection of packages
        for (const auto &Sub : std::filesystem::directory_iterator(SrcDir, Ec))
        {
            if (!Sub.is_directory() || !ScanBundleIdentity(Sub.path().string()).Valid) continue;
            if (!EnsureSeeded(Sub.path().string())) return {};
        }

    // 2. Add-by-reference, text-only, IN PLACE → the Meta folder CID (seeds straight from the package tree's *.json).
    std::string E;
    const std::string Cid = IpfsWrapper::AddNoCopyMeta(SrcDir, &E);
    if (Cid.empty()) return Fail("AddNoCopyMeta(" + SrcDir + "): " + E);
    LogSucc("PackageCatalog::PublishMetaCid", "Meta-CID " + Cid + " (text-only, in place) <- " + SrcDir);
    return Cid;
}

} // namespace PackageCatalog
