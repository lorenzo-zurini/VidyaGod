#include "ipfswrapper.h"
#include "downloadqueue.h"   // SetQueueCallback (queue → IpfsManager signal relay)
#include "commonutils.h"
#include "vgipfsapi.h"

#include <QString>
#include <QFileInfo>
#include <QCoreApplication>

#include <nlohmann/json.hpp>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <string>
#include <utility>
#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <chrono>
#include <vector>
#include <cstdlib>
#include <unordered_map>

// IpfsWrapper now drives the embedded in-process IPFS node (VidyaGodIPFS → libvgipfs.so) via its C ABI
// (vgipfsapi.h) instead of shelling out to the external Kubo `ipfs` CLI. The public API and the IpfsManager signal
// hub are unchanged, so every call site (hydration, launch-time layer fetch, cover cache, publish, the IPFS tab)
// is untouched. The node is started once at process startup in main.cpp (VgStart) and torn down at exit.

namespace IpfsWrapper {

// VG_FETCH_DEBUG: mirror the node's [fetchdbg] tracing on the C++ side (transfer events + FetchToPath entry/exit) so
// the GUI-facing phases interleave with the Go phases in one stderr stream. Zero-cost when the env var is unset.
static const bool g_FetchDbg = std::getenv("VG_FETCH_DEBUG") != nullptr;
static void FetchDbg(const std::string &Msg)
{
    if (!g_FetchDbg) return;
    const auto Now = std::chrono::system_clock::now();
    const auto T   = std::chrono::system_clock::to_time_t(Now);
    const auto Ms  = std::chrono::duration_cast<std::chrono::milliseconds>(Now.time_since_epoch()).count() % 1000;
    char Ts[16]; std::strftime(Ts, sizeof Ts, "%H:%M:%S", std::localtime(&T));
    std::fprintf(stderr, "[cppdbg %s.%03lld] %s\n", Ts, static_cast<long long>(Ms), Msg.c_str());
    std::fflush(stderr);
}

//Optional sink for transfer lifecycle events (installed by IpfsManager). Invoked on whatever thread the node's
//fetch runs on — the installed callback is responsible for marshalling to the GUI thread.
static TransferCallback g_TransferCb;
void SetTransferCallback(TransferCallback Callback) { g_TransferCb = std::move(Callback); }
static void Emit(const TransferEvent &E) { if (g_TransferCb) g_TransferCb(E); }

// Bridge installed into the node (VgSetTransferCb): the node reports a fetch's Started/Progress/Finished through
// this C callback; we repackage it as a TransferEvent and fan it out through Emit → the IpfsManager-installed
// callback (which marshals to the GUI thread). C linkage so it matches the node's function-pointer type.
extern "C" void IpfsNodeTransferCb(const char *cid, int kind, double percent, int ok, const char *err)
{
    TransferEvent E;
    E.Kind = kind == 0 ? TransferEvent::Started
           : kind == 1 ? TransferEvent::Progress
           : kind == 3 ? TransferEvent::Finalizing
           : kind == 4 ? TransferEvent::Phase
                       : TransferEvent::Finished;
    E.Cid     = cid ? cid : "";
    E.Percent = percent;
    E.Ok      = ok != 0;
    if (E.Kind == TransferEvent::Phase) E.Text = err ? err : "";   // the phase text rides the err parameter
    else                                E.Error = err ? err : "";
    if (g_FetchDbg) {
        const char *K = E.Kind == TransferEvent::Started    ? "Started"
                      : E.Kind == TransferEvent::Progress    ? "Progress"
                      : E.Kind == TransferEvent::Finalizing  ? "Finalizing"
                      : E.Kind == TransferEvent::Phase       ? "Phase"
                                                             : "Finished";
        char Buf[256];
        std::snprintf(Buf, sizeof Buf, "TransferEvent %s cid=%s pct=%.1f ok=%d %s=%s",
                      K, E.Cid.c_str(), E.Percent, E.Ok ? 1 : 0,
                      E.Kind == TransferEvent::Phase ? "text" : "err",
                      E.Kind == TransferEvent::Phase ? E.Text.c_str() : E.Error.c_str());
        FetchDbg(Buf);
    }
    Emit(E);
}

// Take ownership of a char* the node returned through an out-param: copy into std::string and free it.
static std::string TakeStr(char *S) { std::string R = S ? S : std::string(); if (S) VgFree(S); return R; }

// Format a byte count the way `ipfs repo stat --human` used to, for the IPFS tab.
// ----- download concurrency: the one network queue -----
// A fetch job takes one slot of the IPFS node's network queue (VidyaGodIPFS netq.go) — the SAME queue the node's
// provider walks and announcements take theirs from, at lower priority — so the user's limit bounds everything that
// opens new connections, not only the fetches. The limit is mirrored here for the settings page.
static std::atomic<int> g_MaxConcurrent{3};   // default; overridden from Settings at startup

void SetMaxConcurrentDownloads(int N)
{
    g_MaxConcurrent = std::clamp(N, 1, 32);
    VgSetNetSlots(g_MaxConcurrent);
}

int MaxConcurrentDownloads() { return g_MaxConcurrent; }

DownloadSlot::DownloadSlot() : Handle(VgNetAcquire()) {}

DownloadSlot::~DownloadSlot()
{
    if (Owned) VgNetRelease(Handle);   // moved-from: the slot now lives in another instance
}

ForegroundHold::ForegroundHold() : Handle(VgNetHold()) {}
ForegroundHold::~ForegroundHold() { VgNetRelease(Handle); }
bool DebugNetForegroundIdle() { return VgDebugNetForegroundIdle() != 0; }
long long DebugNetHolds() { return VgDebugNetHolds(); }
long long DebugRefScans() { return VgDebugRefScans(); }
long long DebugMoveRefScans() { return VgDebugMoveRefScans(); }

void RequestCancel(const std::string &Cid) { VgRequestCancel(Cid.c_str()); }
void ClearCancel(const std::string &Cid)   { VgClearCancel(Cid.c_str()); }
void SetExpectedSize(const std::string &Cid, long long Size) { VgSetExpectedSize(Cid.c_str(), Size); }

// Whether a node is open — so the exit hook calls into Go only when there is something to close. A call into the Go
// runtime from an atexit handler, after the host has torn down the thread's alternate signal stack, dies if a Go
// preemption signal (SIGURG) lands meanwhile: "no signal stack" → abort. QtTest removes its fatal-signal stack at the
// end of a run, and the unconditional atexit(VgStop) re-entered Go right after it — test binaries whose every test had
// passed aborted under load (cores: runtime.noSignalStack sig=23 inside cgocallback VgStop). A node already stopped
// needs no call at all.
static std::atomic<bool> g_NodeOpen{false};
static void StopNodeAtExit() { if (g_NodeOpen.exchange(false)) VgStop(); }

bool StartNode(const std::string &RepoPath, std::string *Error)
{
#ifndef _WIN32
    //A write to a connection the other side closed ends in SIGPIPE, whose default is to end the process: the node's
    //sockets (and any other) are then the whole app's life. Ignored, the write fails with EPIPE and the connection is
    //dropped as any other (test_packagecatalog died of it under a busy network, the build before this as well).
    std::signal(SIGPIPE, SIG_IGN);
#endif
    char *Err = nullptr;
    if (VgStart(RepoPath.c_str(), &Err) != 0)
    {
        const std::string E = TakeStr(Err);
        const std::string Msg = E.empty() ? ("node failed to start at " + RepoPath) : E;
        if (Error) *Error = Msg;
        LogErr("IpfsWrapper::StartNode", Msg);
        return false;
    }
    g_NodeOpen = true;
    static bool AtexitSet = false;
    if (!AtexitSet) { std::atexit(StopNodeAtExit); AtexitSet = true; }   // clean leveldb shutdown on any exit path
    LogSucc("IpfsWrapper::StartNode", "embedded IPFS node started at " + RepoPath);
    return true;
}

void StopNode() { g_NodeOpen = false; VgStop(); }

bool Available()
{
    // The node is compiled in; "available" means it actually opened its repo (StartNode succeeded). False before that
    // (deferred start) or after StopNode (networking disabled).
    return VgStarted() != 0;
}

bool DaemonRunning()
{
    // There is no external daemon any more — this reports whether the in-process node's network stack is up.
    return VgOnline() != 0;
}

std::string AddNoCopy(const std::string &PathStr, std::string *Error)
{
    if (PathStr.empty()) { if (Error) *Error = "empty path"; return std::string(); }
    char *Cid = nullptr, *Err = nullptr;
    const int Rc = VgAddNoCopy(PathStr.c_str(), &Cid, &Err);
    const std::string CidS = TakeStr(Cid);
    const std::string ErrS = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? ("add failed: " + PathStr) : ErrS; return std::string(); }
    return CidS;
}

std::string AddNoCopyIf(const std::string &PathStr, const std::string &Want, std::string *Error, bool Background)
{
    if (PathStr.empty() || Want.empty()) { if (Error) *Error = PathStr.empty() ? "empty path" : "no CID to add it as"; return std::string(); }
    char *Cid = nullptr, *Err = nullptr;
    const int Rc = VgAddNoCopyIf(PathStr.c_str(), Want.c_str(), Background ? 1 : 0, &Cid, &Err);
    const std::string CidS = TakeStr(Cid);
    const std::string ErrS = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? ("add failed: " + PathStr) : ErrS; return std::string(); }
    return CidS;
}

std::string AddNoCopyMeta(const std::string &PathStr, std::string *Error)
{
    if (PathStr.empty()) { if (Error) *Error = "empty path"; return std::string(); }
    char *Cid = nullptr, *Err = nullptr;
    const int Rc = VgAddNoCopyMeta(PathStr.c_str(), &Cid, &Err);
    const std::string CidS = TakeStr(Cid);
    const std::string ErrS = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? ("meta add failed: " + PathStr) : ErrS; return std::string(); }
    return CidS;
}

// ---- dag-json node graph (the gigagraph: one node = one dag-json block, identity = CID) ----
std::string BlockPut(const std::string &Bytes, std::string *Error)
{
    if (Bytes.empty()) { if (Error) *Error = "empty block"; return std::string(); }
    if (Bytes.find('\0') != std::string::npos) { if (Error) *Error = "a node block is text: it cannot hold NUL"; return std::string(); }
    char *Cid = nullptr, *Err = nullptr;
    const int Rc = VgBlockPut(Bytes.c_str(), &Cid, &Err);
    const std::string CidS = TakeStr(Cid);
    const std::string ErrS = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? "block put failed" : ErrS; return std::string(); }
    return CidS;
}

std::vector<std::string> BlockPutMany(const std::vector<std::string> &Bytes, std::string *Error)
{
    if (Bytes.empty()) return {};
    for (const std::string &B : Bytes)
        if (B.empty() || B.find('\0') != std::string::npos) { if (Error) *Error = "a node block is text, and not empty"; return {}; }
    std::string In;
    try { In = nlohmann::json(Bytes).dump(); }
    catch (const std::exception &E) { if (Error) *Error = std::string("a node block is not UTF-8: ") + E.what(); return {}; }
    char *Out = nullptr, *Err = nullptr;
    const int Rc = VgBlockPutMany(In.c_str(), &Out, &Err);
    const std::string OutS = TakeStr(Out), ErrS = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? "block put failed" : ErrS; return {}; }
    const nlohmann::json J = nlohmann::json::parse(OutS, nullptr, false);
    if (!J.is_array() || J.size() != Bytes.size()) { if (Error) *Error = "the node answered the wrong number of CIDs"; return {}; }
    std::vector<std::string> Cids;
    for (const auto &C : J) Cids.push_back(C.is_string() ? C.get<std::string>() : std::string());
    return Cids;
}

std::string BlockGet(const std::string &Cid, std::string *Error)
{
    if (Cid.empty()) { if (Error) *Error = "empty CID"; return std::string(); }
    char *Bytes = nullptr, *Err = nullptr;
    const int Rc = VgBlockGet(Cid.c_str(), &Bytes, &Err);
    const std::string BytesS = TakeStr(Bytes);
    const std::string ErrS   = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? ("block get failed: " + Cid) : ErrS; return std::string(); }
    return BytesS;
}

bool DirEntries(const std::string &Cid, std::map<std::string, std::string> &Out, std::string *Error)
{
    Out.clear();
    if (Cid.empty()) { if (Error) *Error = "empty CID"; return false; }
    char *Json = nullptr, *Err = nullptr;
    const int Rc = VgDirEntries(Cid.c_str(), &Json, &Err);
    const std::string JsonS = TakeStr(Json);
    const std::string ErrS  = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? ("dir entries failed: " + Cid) : ErrS; return false; }
    const nlohmann::json J = nlohmann::json::parse(JsonS, nullptr, false);
    if (!J.is_object()) { if (Error) *Error = "dir entries: bad listing for " + Cid; return false; }
    for (const auto &[Name, C] : J.items()) if (C.is_string()) Out[Name] = C.get<std::string>();
    return true;
}

std::string MakeDir(const std::map<std::string, std::string> &Entries, std::string *Error, std::vector<std::string> *NotWhole)
{
    nlohmann::json E = nlohmann::json::object();
    for (const auto &[Name, Cid] : Entries) E[Name] = Cid;
    char *Cid = nullptr, *Err = nullptr, *Nw = nullptr;
    const int Rc = NotWhole ? VgMakeWholeDir(E.dump().c_str(), &Cid, &Nw, &Err) : VgMakeDir(E.dump().c_str(), &Cid, &Err);
    const std::string CidS = TakeStr(Cid);
    const std::string ErrS = TakeStr(Err);
    const std::string NwS = TakeStr(Nw);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? "make dir failed" : ErrS; return std::string(); }
    if (NotWhole)
    {
        NotWhole->clear();
        const nlohmann::json J = nlohmann::json::parse(NwS, nullptr, /*allow_exceptions=*/false);
        if (J.is_array()) for (const auto &N : J) if (N.is_string()) NotWhole->push_back(N.get<std::string>());
    }
    return CidS;
}

// FetchOnce — the rolling queue's node primitive: ONE fetch attempt, classified. FetchToPath/FetchDirToPath (the
// blocking convenience wrappers) and the batch entry point now live in downloadqueue.cpp and route through the queue,
// whose dispatcher calls THIS to run each attempt and reads the rc to decide Done / rotate-and-retry / fail.
static std::mutex     g_FetchOnceHookMu;
static FetchOnceHook g_FetchOnceHook;
void SetFetchOnceHook(FetchOnceHook Hook)
{
    std::lock_guard<std::mutex> Lk(g_FetchOnceHookMu);
    g_FetchOnceHook = std::move(Hook);
}

// True when a scripted FetchOnce hook is installed (test mode). The dir/batch fetch paths consult this to bypass their
// DaemonRunning() offline-gate — under a hook there is no daemon, but the hook services the fetch. Production: false.
bool FetchOnceHookActive()
{
    std::lock_guard<std::mutex> Lk(g_FetchOnceHookMu);
    return static_cast<bool>(g_FetchOnceHook);
}

void ClearStaleDest(const std::string &Dest, const std::string &Cid)
{
    if (!QFileInfo::exists(QString::fromStdString(Dest))) return;
    std::string CErr;
    const std::string Have = ComputeCid(Dest, &CErr);
    if (Have.empty() || Have == Cid) return;                           // unhashed (the node down), or the node asked for
    std::error_code Ec;
    std::filesystem::remove(Dest, Ec);
    if (CidMissing(Have)) DropRef(Have);
}

int FetchOnce(const std::string &Cid, const std::string &Dest, bool Dir, std::string *Error, bool Verify, long long MaxBytes)
{
    // Copy the hook under the lock, invoke it OUTSIDE — a detached worker must never read the std::function while a
    // test swaps it (check-then-call UB). No-op in production (hook unset).
    FetchOnceHook Hook;
    { std::lock_guard<std::mutex> Lk(g_FetchOnceHookMu); Hook = g_FetchOnceHook; }
    if (Hook) return Hook(Cid, Dest, Dir, Error);
    if (Cid.empty())  { if (Error) *Error = "empty CID";              return 2; }
    if (Dest.empty()) { if (Error) *Error = "empty destination path"; return 2; }

    // File already materialized (and not a crashed mid-finalize, which leaves a `<dest>.part`) → Done with no node
    // call. A rotated job can re-enter here after another dest of the same CID landed it. Dir fetches always call in
    // (a partial tree has no single-file marker). A Verify job NEVER takes this shortcut: its dest is reusable, so
    // presence proves nothing — the node hash-verifies (and overwrites a stale file).
    if (!Dir && !Verify && QFileInfo::exists(QString::fromStdString(Dest))
        && !QFileInfo::exists(QString::fromStdString(Dest + ".part")))
        return 0;
    //The node takes a dest that is there for done when it holds the CID asked for: a Verify dest is checked first.
    if (!Dir && Verify && !QFileInfo::exists(QString::fromStdString(Dest + ".part"))) ClearStaleDest(Dest, Cid);

    FetchDbg("FetchOnce ENTER cid=" + Cid + " dest=" + Dest + (Dir ? " [dir]" : ""));
    char *Err = nullptr;
    const int Rc = VgFetchOnce(Cid.c_str(), Dest.c_str(), Dir ? 1 : 0, Dir ? 0 : MaxBytes, &Err);   // a peer's file: bounded by its size
    const std::string ErrS = TakeStr(Err);
    FetchDbg("FetchOnce RETURN rc=" + std::to_string(Rc) + " err='" + ErrS + "' cid=" + Cid);
    if (Rc != 0 && Error) *Error = ErrS.empty() ? ("fetch failed for CID " + Cid) : ErrS;
    return Rc;   // 0/1/2 straight through to the dispatcher
}

// FetchTargetsConcurrent now lives in downloadqueue.cpp — it enqueues the batch into the shared CID-addressed
// DownloadQueue (dedup by CID + already-seeded, cross-dest single-fetch, priority dispatch) and waits for it.

int PeerCount()
{
    return VgPeerCount();
}

BandwidthRates Bandwidth()
{
    BandwidthRates R;
    VgBandwidthRates(&R.DownBps, &R.UpBps);
    return R;
}

std::vector<std::string> ActiveUploads(int WindowMs)
{
    std::vector<std::string> Result;
    char *J = nullptr;
    const int Rc = VgActiveUploads(WindowMs, &J);
    const std::string Js = TakeStr(J);
    if (Rc != 0) return Result;
    try {
        for (const auto &C : nlohmann::json::parse(Js)) Result.push_back(C.get<std::string>());
    } catch (const std::exception &E) { LogWarn("IpfsWrapper::ActiveUploads", std::string("bad JSON from node: ") + E.what()); }
    return Result;
}

std::vector<UnservableRef> UnservableRefs()
{
    std::vector<UnservableRef> Result;
    char *J = nullptr;
    const int Rc = VgUnservableRefs(&J);
    const std::string Js = TakeStr(J);
    if (Rc != 0) return Result;
    try {
        for (const auto &E : nlohmann::json::parse(Js))
            Result.push_back({ E.value("cid", std::string()), E.value("path", std::string()),
                               E.value("err", std::string()), E.value("status", 0) });
    } catch (const std::exception &E) { LogWarn("IpfsWrapper::UnservableRefs", std::string("bad JSON from node: ") + E.what()); }
    return Result;
}

std::vector<std::string> OrphanedRefPaths()
{
    std::vector<std::string> Result;
    char *J = nullptr;
    const int Rc = VgOrphanedRefPaths(&J);
    const std::string Js = TakeStr(J);
    if (Rc != 0) return Result;
    try {
        for (const auto &P : nlohmann::json::parse(Js)) Result.push_back(P.get<std::string>());
    } catch (const std::exception &E) { LogWarn("IpfsWrapper::OrphanedRefPaths", std::string("bad JSON from node: ") + E.what()); }
    return Result;
}

nlohmann::json StoreCounts()
{
    char *J = nullptr;
    const int Rc = VgDebugCounts(&J);
    const std::string Js = TakeStr(J);
    if (Rc != 0) return nlohmann::json::object();
    nlohmann::json D = nlohmann::json::parse(Js, nullptr, false);
    return D.is_object() ? D : nlohmann::json::object();
}

std::string RepoSizeHuman()
{
    char *J = nullptr, *Err = nullptr;
    const int Rc = VgRepoStat(&J, &Err);
    const std::string Js = TakeStr(J);
    TakeStr(Err);
    if (Rc != 0) return std::string();
    try {
        const auto D = nlohmann::json::parse(Js);
        const long long Size = D.value("RepoSize",  (long long)-1);
        const long long Max  = D.value("StorageMax", (long long)-1);
        if (Size < 0) return std::string();
        const std::string S = HumanBytes(Size);
        return Max >= 0 ? (S + " / " + HumanBytes(Max)) : S;
    } catch (const std::exception &E) { LogWarn("IpfsWrapper::RepoUsage", std::string("bad JSON from node: ") + E.what()); return std::string(); }
}

long long CidSize(const std::string &Cid)
{
    if (Cid.empty()) return -1;
    return VgCidSize(Cid.c_str());
}

long long CidSizeLocal(const std::string &Cid)
{
    if (Cid.empty()) return -1;
    return VgCidSizeLocal(Cid.c_str());
}

int ProviderCount(const std::string &Cid)
{
    if (Cid.empty()) return -1;
    // "How replicated" signal via the DHT — a slow walk, so cap it at a short deadline (mirrors the old findprovs).
    return VgProviderCount(Cid.c_str(), 8000);
}

void SetSeedLevels(const std::vector<std::string> &Collections, const std::vector<std::string> &Packages)
{
    const nlohmann::ordered_json C = Collections, P = Packages;   // JSON arrays of CID strings
    VgSetSeedLevels(C.dump().c_str(), P.dump().c_str());
}

bool SeedAnnounced(const std::string &Cid)
{
    return !Cid.empty() && VgSeedAnnounced(Cid.c_str()) == 1;
}

bool CidMissing(const std::string &Cid)
{
    if (Cid.empty()) return false;
    return VgCidMissing(Cid.c_str()) == 1;
}

std::string ComputeCid(const std::string &Path, std::string *Error)
{
    if (Path.empty()) { if (Error) *Error = "empty path"; return std::string(); }
    char *Cid = nullptr, *Err = nullptr;
    const int Rc = VgComputeCid(Path.c_str(), &Cid, &Err);
    const std::string CidS = TakeStr(Cid), ErrS = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? ("could not hash " + Path) : ErrS; return std::string(); }
    return CidS;
}

long long CidFileSizeLocal(const std::string &Cid)
{
    if (Cid.empty()) return -1;
    return VgCidFileSizeLocal(Cid.c_str());
}

std::vector<ServeVerdict> CidServeStatusMany(const std::vector<std::string> &Cids)
{
    if (Cids.empty()) return {};
    char *Res = nullptr;
    if (VgCidServeStatusMany(nlohmann::json(Cids).dump().c_str(), &Res) != 0) { TakeStr(Res); return {}; }
    const nlohmann::json J = nlohmann::json::parse(TakeStr(Res), nullptr, false);
    if (!J.is_array() || J.size() != Cids.size()) return {};
    std::vector<ServeVerdict> Out;
    Out.reserve(J.size());
    for (const auto &V : J) Out.push_back({ V.value("err", std::string()), V.value("gone", false) });
    return Out;
}

std::string CidServeStatus(const std::string &Cid)
{
    if (Cid.empty()) return "empty cid";
    return TakeStr(VgCidServeStatus(Cid.c_str()));
}

std::vector<ServeFailure> ServeFailures()
{
    std::vector<ServeFailure> Result;
    char *J = nullptr;
    const int Rc = VgServeFailures(&J);
    const std::string Js = TakeStr(J);
    if (Rc != 0) return Result;
    try {
        for (const auto &E : nlohmann::json::parse(Js))
            Result.push_back({ E.value("cid", std::string()), E.value("err", std::string()), E.value("when", 0LL) });
    } catch (const std::exception &E) { LogWarn("IpfsWrapper::ServeFailures", std::string("bad JSON: ") + E.what()); }
    return Result;
}

std::string VerifyCid(const std::string &Cid)
{
    if (Cid.empty()) return "empty cid";
    return TakeStr(VgVerifyCid(Cid.c_str()));
}

bool HasLocal(const std::string &Cid)
{
    if (Cid.empty()) return false;
    return VgHasLocal(Cid.c_str()) == 1;
}

bool HeldWhole(const std::string &Cid) { return !Cid.empty() && VgHeldWhole(Cid.c_str()) == 1; }

bool HeldWholeFiles(const std::string &Cid, std::vector<std::string> *Files)
{
    if (Files) Files->clear();
    if (Cid.empty()) return false;
    char *Res = nullptr;
    const int Rc = VgHeldWholeFiles(Cid.c_str(), &Res);
    const std::string J = TakeStr(Res);
    if (Rc != 1) return false;
    const nlohmann::json A = nlohmann::json::parse(J, nullptr, false);
    if (Files && A.is_array()) for (const auto &F : A) if (F.is_string()) Files->push_back(F.get<std::string>());
    return true;
}

std::vector<bool> HeldWholeMany(const std::vector<std::string> &Cids)
{
    std::vector<bool> Out(Cids.size(), false);
    if (Cids.empty()) return Out;
    char *Res = nullptr;
    if (VgHeldWholeMany(nlohmann::json(Cids).dump().c_str(), &Res) != 0) { TakeStr(Res); return Out; }
    const nlohmann::json J = nlohmann::json::parse(TakeStr(Res), nullptr, false);
    if (J.is_array() && J.size() == Cids.size())
        for (size_t I = 0; I < Out.size(); ++I) Out[I] = J[I].is_boolean() && J[I].get<bool>();
    return Out;
}

long long MoveRefs(const std::vector<std::pair<std::string, std::string>> &Moves, std::string *Error)
{
    nlohmann::json J = nlohmann::json::array();
    for (const auto &[From, To] : Moves) J.push_back({From, To});
    char *Err = nullptr;
    const long long N = VgMoveRefs(J.dump().c_str(), &Err);
    const std::string E = TakeStr(Err);
    if (N < 0 && Error) *Error = E;
    return N;
}


bool DropRef(const std::string &Cid)
{
    if (Cid.empty()) return false;
    char *Err = nullptr;
    const int Rc = VgDropRef(Cid.c_str(), &Err);
    TakeStr(Err);
    return Rc == 0;
}

bool DropRefs(const std::vector<std::string> &Cids)
{
    std::vector<std::string> Some;
    for (const std::string &C : Cids) if (!C.empty()) Some.push_back(C);
    if (Some.empty()) return true;
    char *Err = nullptr;
    const int Rc = VgDropRefs(nlohmann::json(Some).dump().c_str(), &Err);
    TakeStr(Err);
    return Rc == 0;
}

long long DebugDropCalls() { return VgDebugDropCalls(); }

bool DropCached(const std::string &Cid)
{
    if (Cid.empty()) return false;
    char *Err = nullptr;
    const int Rc = VgDropCached(Cid.c_str(), &Err);
    TakeStr(Err);
    return Rc == 0;
}

std::string IpnsResolve(const std::string &Name, std::string *Error)
{
    if (Name.empty()) { if (Error) *Error = "empty IPNS name"; return {}; }
    char *Out = nullptr, *Err = nullptr;
    const int Rc = VgIpnsResolve(Name.c_str(), &Out, &Err);
    const std::string ErrS = TakeStr(Err);
    std::string Path = TakeStr(Out);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? ("IPNS resolve failed for " + Name) : ErrS; return {}; }
    // The node returns a full "/ipfs/<cid>" path; hand callers the bare CID (the first path segment after /ipfs/).
    const std::string Prefix = "/ipfs/";
    if (Path.rfind(Prefix, 0) == 0) Path = Path.substr(Prefix.size());
    if (const auto Slash = Path.find('/'); Slash != std::string::npos) Path = Path.substr(0, Slash);
    return Path;
}

bool ExportIdentity(const std::string &DestPath, std::string *Error)
{
    if (DestPath.empty()) { if (Error) *Error = "empty destination path"; return false; }
    char *Err = nullptr;
    const int Rc = VgExportIdentity(DestPath.c_str(), &Err);
    const std::string ErrS = TakeStr(Err);
    if (Rc != 0 && Error) *Error = ErrS.empty() ? "identity export failed" : ErrS;
    return Rc == 0;
}

bool ImportIdentity(const std::string &SrcPath, std::string *Error)
{
    if (SrcPath.empty()) { if (Error) *Error = "empty source path"; return false; }
    char *Err = nullptr;
    const int Rc = VgImportIdentity(SrcPath.c_str(), &Err);
    const std::string ErrS = TakeStr(Err);
    if (Rc != 0 && Error) *Error = ErrS.empty() ? "identity import failed" : ErrS;
    return Rc == 0;
}

std::string PeerID()
{
    char *Id = nullptr;
    if (VgPeerID(&Id) != 0) { TakeStr(Id); return {}; }
    return TakeStr(Id);
}

std::vector<std::string> ListenAddrs()
{
    char *J = nullptr;
    if (VgListenAddrs(&J) != 0) { TakeStr(J); return {}; }
    const std::string Js = TakeStr(J);
    std::vector<std::string> Out;
    try { for (const auto &A : nlohmann::json::parse(Js)) Out.push_back(A.get<std::string>()); }
    catch (const std::exception &E) { LogWarn("IpfsWrapper::ListenAddrs", std::string("bad JSON from node: ") + E.what()); }
    return Out;
}

bool Connect(const std::string &Multiaddr)
{
    if (Multiaddr.empty()) return false;
    char *Err = nullptr;
    const int Rc = VgConnect(Multiaddr.c_str(), &Err);
    TakeStr(Err);
    return Rc == 0;
}

std::vector<PinEntry> Pins()
{
    std::vector<PinEntry> Result;
    char *J = nullptr, *Err = nullptr;
    const int Rc = VgPinLs(&J, &Err);
    const std::string Js = TakeStr(J);
    TakeStr(Err);
    if (Rc != 0) return Result;
    try {
        for (const auto &C : nlohmann::json::parse(Js))
            Result.push_back({ C.get<std::string>() });
    } catch (const std::exception &E) { LogWarn("IpfsWrapper::Peers", std::string("bad JSON from node: ") + E.what()); }
    return Result;
}

bool Unpin(const std::string &Cid)
{
    if (Cid.empty()) return false;
    char *Err = nullptr;
    const int Rc = VgPinRm(Cid.c_str(), &Err);
    TakeStr(Err);
    return Rc == 0;
}

// ----- peers / multiplayer social layer -----

// Parse one contact JSON object ({peer,nick,pic,state,online,seen}) into a Contact.
static Contact ContactFromJson(const nlohmann::json &J)
{
    Contact C;
    C.PeerID   = J.value("peer",  std::string());
    C.Nick     = J.value("nick",  std::string());
    C.PicCID   = J.value("pic",   std::string());
    C.State    = J.value("state", std::string());
    C.Online   = J.value("online", false);
    C.LastSeen = J.value("seen",  (long long)0);
    return C;
}

// Sink for inbound peer events (installed by PeersManager). Invoked on a node thread.
static PeerCallback g_PeerCb;
void SetPeerCallback(PeerCallback Callback) { g_PeerCb = std::move(Callback); }

// Bridge installed into the node (VgSetPeerCb): repackage the node's (kind, json) event as a PeerEvent and fan
// it out through the installed callback. C linkage so it matches the node's function-pointer type.
extern "C" void IpfsNodePeerCb(int kind, const char *json)
{
    if (!g_PeerCb) return;
    PeerEvent E;
    //UNKNOWN kinds are DROPPED, never defaulted. The catch-all used to be `: Removed`, so the first event kind a
    //newer Go build adds would arrive as a contact REMOVAL and quietly delete contacts — a documented historical
    //bug this mapping re-armed once already (adversarial M4). Kind 5 is matched explicitly; anything else logs.
    // EVERY kind is mapped EXPLICITLY; anything with no case is DROPPED, never defaulted. The catch-all used to be
    // `: Removed`, so the first event kind a newer Go build adds would arrive as a contact REMOVAL and quietly delete
    // contacts — a documented historical bug (adversarial M4). A ternary catch-all for Library re-armed the same trap
    // (M7): the NEXT new kind would masquerade as a library event. So switch, no fall-through default.
    switch (kind)
    {
    case 0: E.Kind = PeerEvent::Request;  break;
    case 1: E.Kind = PeerEvent::Accept;   break;
    case 2: E.Kind = PeerEvent::Decline;  break;
    case 3: E.Kind = PeerEvent::Presence; break;
    case 4: E.Kind = PeerEvent::Profile;  break;
    case 5: E.Kind = PeerEvent::Removed;  break;
    case 6: E.Kind = PeerEvent::Library;  break;
    case 7: E.Kind = PeerEvent::Sent;     break;
    default:
        LogWarn("IpfsWrapper::PeerEventTrampoline", "unknown peer event kind " + std::to_string(kind) + " — dropped");
        return;
    }
    try
    {
        const nlohmann::json J = nlohmann::json::parse(json ? json : "{}");
        if (E.Kind == PeerEvent::Library)
        {
            // {peer, libs:{name:[cid,…]}, seq} — a peer's COMPLETE shared set (a snapshot we replace wholesale), not
            // a contact. Carry the libs object verbatim as JSON; AppModel parses + replaces its record for this peer,
            // ordered by seq (last-writer-wins) so a stale snapshot delivered late can't overwrite a fresher one.
            E.C.PeerID = J.value("peer", std::string());
            E.LibsJson = (J.contains("libs") && J["libs"].is_object()) ? J["libs"].dump() : "{}";
            if (J.contains("seq") && J["seq"].is_number_unsigned()) E.LibSeq = J["seq"].get<quint64>();
        }
        else E.C = ContactFromJson(J);
    }
    catch (const std::exception &Ex) { LogWarn("IpfsWrapper::PeerEventTrampoline", std::string("bad JSON from node: ") + Ex.what()); }
    g_PeerCb(E);
}

std::string PeerCode()
{
    char *Id = nullptr;
    if (VgPeerCode(&Id) != 0) { TakeStr(Id); return {}; }
    return TakeStr(Id);
}

Profile GetProfile()
{
    Profile P;
    char *J = nullptr;
    if (VgGetProfile(&J) != 0) { TakeStr(J); return P; }
    const std::string Js = TakeStr(J);
    try { const auto D = nlohmann::json::parse(Js); P.Nick = D.value("nick", std::string()); P.PicCID = D.value("pic", std::string()); }
    catch (const std::exception &E) { LogWarn("IpfsWrapper::GetProfile", std::string("bad JSON from node: ") + E.what()); }
    return P;
}

bool SetProfile(const std::string &Nick, const std::string &PicCID, std::string *Error)
{
    char *Err = nullptr;
    const int Rc = VgSetProfile(Nick.c_str(), PicCID.c_str(), &Err);
    const std::string E = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = E.empty() ? "set profile failed" : E; return false; }
    return true;
}

std::vector<Contact> PeerList()
{
    std::vector<Contact> Out;
    char *J = nullptr;
    if (VgPeerList(&J) != 0) { TakeStr(J); return Out; }
    const std::string Js = TakeStr(J);
    try { for (const auto &E : nlohmann::json::parse(Js)) Out.push_back(ContactFromJson(E)); }
    catch (const std::exception &Ex) { LogWarn("IpfsWrapper::PeerList", std::string("bad JSON from node: ") + Ex.what()); }
    return Out;
}

std::vector<NearbyPeer> NearbyPeers()
{
    std::vector<NearbyPeer> Out;
    char *J = nullptr;
    if (VgNearbyPeers(&J) != 0) { TakeStr(J); return Out; }
    const std::string Js = TakeStr(J);
    try
    {
        for (const auto &E : nlohmann::json::parse(Js))
            Out.push_back({ E.value("peer", std::string()), E.value("nick", std::string()), E.value("state", std::string()) });
    }
    catch (const std::exception &Ex) { LogWarn("IpfsWrapper::NearbyPeers", std::string("bad JSON from node: ") + Ex.what()); }
    return Out;
}

// Small helper for the fallible peer-ID mutators that return 0/-1 with an errOut.
static bool PeerCall(int Rc, char *Err, std::string *Error, const char *What)
{
    const std::string E = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = E.empty() ? What : E; return false; }
    return true;
}

bool PeerAdd(const std::string &PeerID, const std::string &Note, std::string *Error)
{
    if (PeerID.empty()) { if (Error) *Error = "empty peer id"; return false; }
    char *Err = nullptr;
    return PeerCall(VgPeerAdd(PeerID.c_str(), Note.c_str(), &Err), Err, Error, "peer request failed");
}

bool PeerAccept(const std::string &PeerID, std::string *Error)
{
    char *Err = nullptr;
    return PeerCall(VgPeerAccept(PeerID.c_str(), &Err), Err, Error, "accept failed");
}

bool PeerDecline(const std::string &PeerID, std::string *Error)
{
    char *Err = nullptr;
    return PeerCall(VgPeerDecline(PeerID.c_str(), &Err), Err, Error, "decline failed");
}

bool PeerBlock(const std::string &PeerID, std::string *Error)
{
    char *Err = nullptr;
    return PeerCall(VgPeerBlock(PeerID.c_str(), &Err), Err, Error, "block failed");
}

bool PeerRemove(const std::string &PeerID)
{
    if (PeerID.empty()) return false;
    return VgPeerRemove(PeerID.c_str()) == 0;
}

int PeerPing(const std::string &PeerID)
{
    if (PeerID.empty()) return -1;
    return VgPeerPing(PeerID.c_str());
}

bool ShareLibrary(const std::string &PeerID, const std::string &Lib, const nlohmann::json &Items, std::string *Error)
{
    char *Err = nullptr;
    const int Rc = VgShareLibrary(PeerID.c_str(), Lib.c_str(), Items.dump().c_str(), &Err);
    const std::string ErrS = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? "share library failed" : ErrS; return false; }
    return true;
}

bool UnshareLibrary(const std::string &PeerID, const std::string &Lib, std::string *Error)
{
    char *Err = nullptr;
    const int Rc = VgUnshareLibrary(PeerID.c_str(), Lib.c_str(), &Err);
    const std::string ErrS = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? "unshare library failed" : ErrS; return false; }
    return true;
}

bool RequestPeerLibraries(const std::string &PeerID, std::string *Error)
{
    char *Err = nullptr;
    const int Rc = VgRequestPeerLibraries(PeerID.c_str(), &Err);
    const std::string ErrS = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = ErrS.empty() ? "request peer libraries failed" : ErrS; return false; }
    return true;
}

// ----- virtual LAN of peers (host-less; each peer's vIP is a pure function of its peer ID — peerlan.go) -----

std::map<std::string, std::string> LanLaunchVars()
{
    std::map<std::string, std::string> Out;
    char *J = nullptr;
    if (VgLanLaunchVars(&J) != 0) { TakeStr(J); return Out; }
    const std::string Js = TakeStr(J);
    //The parsed value is NAMED: items() refers into it, and a temporary in the range-init outlives the loop only
    //under C++23's lifetime extension (GCC 16 has it, CI's GCC 12 does not: every value read as freed memory).
    try { const nlohmann::json Vars = nlohmann::json::parse(Js); for (const auto &[K, V] : Vars.items()) Out[K] = V.get<std::string>(); }
    catch (const std::exception &E) { LogWarn("IpfsWrapper::LanLaunchVars", std::string("bad JSON from node: ") + E.what() + " in " + Js.substr(0, 300)); }
    return Out;
}

std::vector<LanPeer> LanPeers()
{
    std::vector<LanPeer> Out;
    char *J = nullptr;
    if (VgLanPeers(&J) != 0) { TakeStr(J); return Out; }
    const std::string Js = TakeStr(J);
    try
    {
        for (const auto &E : nlohmann::json::parse(Js))
        {
            LanPeer P;
            P.Peer   = E.value("peer", std::string());
            P.Nick   = E.value("nick", std::string());
            P.Vip    = E.value("vip", std::string());
            P.Online = E.value("online", false);
            P.Link   = E.value("link", std::string("down"));
            P.RttMs  = E.value("rttMs", -1LL);
            Out.push_back(std::move(P));
        }
    }
    catch (const std::exception &E) { LogWarn("IpfsWrapper::LanPeers", std::string("bad JSON from node: ") + E.what()); }
    return Out;
}

std::vector<NetCheck> NetworkTest(bool *NodeOffline)
{
    std::vector<NetCheck> Out;
    if (NodeOffline) *NodeOffline = false;
    char *J = nullptr;
    if (VgNetworkTest(&J) != 0)
    {
        TakeStr(J);
        if (NodeOffline) *NodeOffline = true;
        return Out;
    }
    const std::string Js = TakeStr(J);
    try
    {
        for (const auto &E : nlohmann::json::parse(Js))
            Out.push_back({E.value("name", std::string()), E.value("status", std::string("fail")),
                           E.value("detail", std::string())});
    }
    catch (const std::exception &E) { LogWarn("IpfsWrapper::NetworkTest", std::string("bad JSON from node: ") + E.what()); }
    return Out;
}

std::vector<NetCheck> ServiceHealth()
{
    std::vector<NetCheck> Out;
    char *J = nullptr;
    if (VgHealth(&J) != 0) { TakeStr(J); return Out; }
    const std::string Js = TakeStr(J);
    try
    {
        for (const auto &E : nlohmann::json::parse(Js))
            Out.push_back({E.value("name", std::string()), E.value("status", std::string("down")),
                           E.value("detail", std::string())});
    }
    catch (const std::exception &E) { LogWarn("IpfsWrapper::ServiceHealth", std::string("bad JSON from node: ") + E.what()); }
    return Out;
}

void SetLanExcluded(const std::vector<std::string> &PeerIds)
{
    std::string Csv;
    for (const std::string &P : PeerIds) { if (!Csv.empty()) Csv += ","; Csv += P; }
    VgLanSetExcluded(Csv.c_str());
}

bool SetPresenceDeny(const std::vector<std::string> &PeerIds)
{
    nlohmann::json Arr = nlohmann::json::array();
    for (const std::string &P : PeerIds) Arr.push_back(P);
    return VgSetPresenceDeny(Arr.dump().c_str()) == 0;
}

// ----- overlay tunnel -----

std::string OverlayStart(std::string *Error)
{
    char *Name = nullptr, *Err = nullptr;
    const int Rc = VgOverlayStart(&Name, &Err);
    const std::string N = TakeStr(Name);
    const std::string E = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = E.empty() ? "overlay start failed" : E; return std::string(); }
    LogSucc("IpfsWrapper::OverlayStart", "peer-LAN overlay up on " + N);
    return N;
}

bool OverlayServe(const std::string &SockPath, bool Bridge, bool HostRelay, std::string *Error)
{
    char *Err = nullptr;
    const int Rc = VgOverlayServe(SockPath.c_str(), Bridge ? 1 : 0, HostRelay ? 1 : 0, &Err);
    const std::string E = TakeStr(Err);
    if (Rc != 0) { if (Error) *Error = E.empty() ? "overlay serve failed" : E; return false; }
    return true;
}

void OverlayStop() { VgOverlayStop(); }
bool OverlayActive() { return VgOverlayActive() != 0; }

} // namespace IpfsWrapper

// ---------------------------------------------------------------------------
// IpfsManager
// ---------------------------------------------------------------------------
namespace {
// Per-CID last narration line, for dedup of consecutive identical phase events. Entries live ONLY while a transfer
// is in flight (forgotten on Started and Finished), so the map is bounded and a retry is never deduped against the
// previous run. Touched from the node's fetch threads.
std::mutex g_PhaseMu;
std::unordered_map<std::string, std::string> g_LastPhase;
bool phaseChanged(const std::string & Cid, const std::string & Text)
{
    std::lock_guard<std::mutex> Lk(g_PhaseMu);
    auto It = g_LastPhase.find(Cid);
    if (It != g_LastPhase.end() && It->second == Text) return false;
    g_LastPhase[Cid] = Text;
    return true;
}
void phaseForget(const std::string & Cid) { std::lock_guard<std::mutex> Lk(g_PhaseMu); g_LastPhase.erase(Cid); }
} // namespace

IpfsManager::IpfsManager(QObject * parent) : QObject(parent)
{
    //Relay backend transfer events (which fire on the node's fetch thread) onto this object's thread
    //(the GUI thread) as Qt signals, via a queued invocation.
    IpfsWrapper::SetTransferCallback([this](const IpfsWrapper::TransferEvent &E) {
        const QString Cid = QString::fromStdString(E.Cid);
        switch (E.Kind)
        {
        case IpfsWrapper::TransferEvent::Started:
            phaseForget(E.Cid);   // a new lifecycle narrates from scratch (a retry's first line must not be deduped
                                  // against the previous run's last one — Started just cleared the row's activity)
            QMetaObject::invokeMethod(this, [this, Cid]{ emit transferStarted(Cid); }, Qt::QueuedConnection);
            break;
        case IpfsWrapper::TransferEvent::Progress: {
            const double Pct = E.Percent;
            // Throttle progress to ~4/sec PER CID. The node emits per network chunk (many/sec); without this every
            // consumer (Catalog overlay card-scan, IPFS table row + speed calc, progress averaging) runs per chunk.
            // 100% is always let through (so the bar reaches full before Finished); Started/Finalizing/Finished are
            // never throttled. Runs on the node's fetch thread(s), so the per-CID timestamps are mutex-guarded.
            {
                static std::mutex ProgMu;
                static std::unordered_map<std::string, long long> LastMs;
                const long long Now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch()).count();
                std::lock_guard<std::mutex> Lk(ProgMu);
                auto It = LastMs.find(E.Cid);
                if (Pct < 100.0 && It != LastMs.end() && Now - It->second < 250) break;   // drop this tick
                LastMs[E.Cid] = Now;
            }
            QMetaObject::invokeMethod(this, [this, Cid, Pct]{ emit transferProgress(Cid, Pct); }, Qt::QueuedConnection);
            break; }
        case IpfsWrapper::TransferEvent::Phase: {
            // One narration line per STATE CHANGE: consecutive identical texts per CID are dropped here so a
            // re-emitting loop can never spam the GUI queue. Runs on the node's fetch thread(s).
            const QString Text = QString::fromStdString(E.Text);
            if (!phaseChanged(E.Cid, E.Text)) break;
            QMetaObject::invokeMethod(this, [this, Cid, Text]{ emit transferPhase(Cid, Text); }, Qt::QueuedConnection);
            break; }
        case IpfsWrapper::TransferEvent::Finalizing: {
            const double Pct = E.Percent;
            QMetaObject::invokeMethod(this, [this, Cid, Pct]{ emit transferFinalizing(Cid, Pct); }, Qt::QueuedConnection);
            break; }
        case IpfsWrapper::TransferEvent::Finished: {
            phaseForget(E.Cid);   // no per-CID residue: the map is bounded by transfers currently IN FLIGHT
            const bool Ok = E.Ok;
            const QString Err = QString::fromStdString(E.Error);
            QMetaObject::invokeMethod(this, [this, Cid, Ok, Err]{ emit transferFinished(Cid, Ok, Err); }, Qt::QueuedConnection);
            break; }
        }
    });

    //Route the embedded node's fetch lifecycle into the callback just installed (→ these signals).
    VgSetTransferCb(&IpfsWrapper::IpfsNodeTransferCb);

    //Relay the download QUEUE's queued/removed events (fire on the enqueue/cancel thread) as Qt signals too.
    IpfsWrapper::SetQueueCallback([this](const std::string & cid, bool queued) {
        const QString Cid = QString::fromStdString(cid);
        QMetaObject::invokeMethod(this, [this, Cid, queued]{
            if (queued) emit queueEnqueued(Cid); else emit queueRemoved(Cid);
        }, Qt::QueuedConnection);
    });
}

IpfsManager * IpfsManager::instance()
{
    //Parented to the application so it outlives any tab rebuild and is created on the GUI thread.
    static IpfsManager * Inst = new IpfsManager(qApp);
    return Inst;
}

// ---------------------------------------------------------------------------
// PeersManager
// ---------------------------------------------------------------------------
PeersManager::PeersManager(QObject * parent) : QObject(parent)
{
    //Relay backend peer events (which fire on a node thread) onto this object's (GUI) thread as Qt signals.
    IpfsWrapper::SetPeerCallback([this](const IpfsWrapper::PeerEvent &E) {
        const QString Peer = QString::fromStdString(E.C.PeerID);
        const QString Nick = QString::fromStdString(E.C.Nick);
        const QString Pic  = QString::fromStdString(E.C.PicCID);
        const bool    On   = E.C.Online;
        switch (E.Kind)
        {
        case IpfsWrapper::PeerEvent::Request:
            QMetaObject::invokeMethod(this, [this, Peer, Nick, Pic]{ emit peerRequest(Peer, Nick, Pic); }, Qt::QueuedConnection);
            break;
        case IpfsWrapper::PeerEvent::Sent:
            QMetaObject::invokeMethod(this, [this, Peer]{ emit peerRequestSent(Peer); }, Qt::QueuedConnection);
            break;
        case IpfsWrapper::PeerEvent::Accept:
            QMetaObject::invokeMethod(this, [this, Peer, Nick, Pic]{ emit peerAccepted(Peer, Nick, Pic); }, Qt::QueuedConnection);
            break;
        case IpfsWrapper::PeerEvent::Decline:
            QMetaObject::invokeMethod(this, [this, Peer]{ emit peerDeclined(Peer); }, Qt::QueuedConnection);
            break;
        case IpfsWrapper::PeerEvent::Presence:
            QMetaObject::invokeMethod(this, [this, Peer, On]{ emit peerPresence(Peer, On); }, Qt::QueuedConnection);
            break;
        case IpfsWrapper::PeerEvent::Profile:
            QMetaObject::invokeMethod(this, [this, Peer, Nick, Pic]{ emit peerProfile(Peer, Nick, Pic); }, Qt::QueuedConnection);
            break;
        case IpfsWrapper::PeerEvent::Removed:
            QMetaObject::invokeMethod(this, [this, Peer]{ emit peerRemoved(Peer); }, Qt::QueuedConnection);
            break;
        case IpfsWrapper::PeerEvent::Library:
        {
            const QString LibsJson = QString::fromStdString(E.LibsJson);
            const quint64 Seq = E.LibSeq;
            QMetaObject::invokeMethod(this, [this, Peer, LibsJson, Seq]{ emit peerLibrary(Peer, LibsJson, Seq); }, Qt::QueuedConnection);
            break;
        }
        }
    });

    //Route the embedded node's peer events into the callback just installed (→ these signals).
    VgSetPeerCb(&IpfsWrapper::IpfsNodePeerCb);
}

PeersManager * PeersManager::instance()
{
    static PeersManager * Inst = new PeersManager(qApp);
    return Inst;
}

