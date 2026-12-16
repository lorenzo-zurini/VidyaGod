#ifndef IPFSWRAPPER_H
#define IPFSWRAPPER_H

#include <string>
#include <vector>
#include <map>
#include <functional>

#include <nlohmann/json.hpp>

#include <QObject>
#include <QString>

// ---------------------------------------------------------------------------
// IpfsWrapper — a thin wrapper around the embedded in-process IPFS node
// (VidyaGodIPFS → libvgipfs.so), called via its C ABI (vgipfsapi.h).
//
// There is NO external Kubo dependency any more: VidyaGod runs its own Boxo-based
// node against a private repo, started once at process startup (VgStart in main).
// FETCH/SEED + status only. The node fetches write-through to a filestore, so the
// destination file is the only on-disk copy (no blockstore duplication).
//
// These are free functions usable off the GUI thread and in headless mode (the
// launch worker calls FetchToPath). The IPFS tab uses the status/pin helpers and
// the IpfsManager signal hub (see ipfsmanager parts) for live transfer display.
// ---------------------------------------------------------------------------
namespace IpfsWrapper {

// Open the embedded node's repo + bring its network up. In the GUI this is DEFERRED to after the window shows (so
// startup isn't blocked) and GATED on the user's "Enable networking" toggle (OFF by default — launching already-
// hydrated games reads files by path through the VFS, no node needed; only download/seed needs the network).
// Headless CLI modes that need the node (--fetch/--seed/--node/…) start it up front. Idempotent. False (+*Error) on
// a repo-open failure.
bool StartNode(const std::string & RepoPath, std::string * Error = nullptr);
// Close the node (network down, repo closed). Called when the user disables networking, and at exit.
void StopNode();

// True if the embedded node started (its repo opened). False before StartNode (e.g. networking disabled).
bool Available();

// True if the embedded node's network stack is up (joined the swarm/DHT). Seeding/fetching peers needs this.
bool DaemonRunning();

// Fetches a CID's content write-through to DestPath (creating parent dirs) and seeds it from there as a filestore
// reference — one copy at the destination, no separate blockstore/cache copy. This is THE fetch primitive:
// everything (game content, runner builds, covers) materializes in place at its local PATH inside the package's
// LIBRARY dir. No-op (returns DestPath) if DestPath already exists. Returns DestPath on success, "" on failure
// (with *Error set when provided). Reports lifecycle/progress through the TransferCallback.
// TimeoutMs>0 makes this WAIT at most that long for the (retry-forever) fetch, then return empty while the fetch
// CONTINUES in the background — for synchronous callers (launch materialization, covers) that must not hang a
// user action. 0 (the default) waits forever, for background downloads. Returns the dest path on success.
std::string FetchToPath(const std::string &Cid, const std::string &DestPath, std::string *Error = nullptr, int TimeoutMs = 0);

// ONE fetch attempt for a CID to Dest via the node (VgFetchOnce). Returns the classified outcome the rolling queue
// dispatches on: 0 = Done, 1 = Retryable (stall / no providers / offline — rotate + back off), 2 = Terminal
// (cancelled / bad CID / disk). Dir fetches a directory (meta) CID. This is the queue's primitive; app code uses the
// queue (EnqueueBatch) or the FetchToPath/FetchDirToPath convenience wrappers, never this directly.
// Verify = refresh semantics for a REUSABLE dest (node files): skip the local "already materialized" shortcut and
// let the node hash-verify the dest against the CID (overwriting a stale file). Default keeps the fast path.
// MaxBytes > 0: the most the file may be (a file a peer's snapshot names, by the size it gives): a larger one, or a DAG
// naming more, is refused in the node before a byte lands — terminal, never retried.
int FetchOnce(const std::string &Cid, const std::string &Dest, bool Dir, std::string *Error = nullptr, bool Verify = false,
              long long MaxBytes = 0);
//A Verify dest is a reusable path (a node file: the same name, another node): when it holds another CID's bytes, they go
//— and their reference, when it was to this file — so the CID asked for lands there. A file that cannot be hashed (the
//node down) is left as it is.
void ClearStaleDest(const std::string &Dest, const std::string &Cid);

// Test seam: override FetchOnce with a scripted outcome (return 0/1/2, optionally sleeping/blocking to simulate a
// slow or stalled attempt). Set to {} to restore the real node-backed path. Production never touches this.
using FetchOnceHook = std::function<int(const std::string &Cid, const std::string &Dest, bool Dir, std::string *Error)>;
void SetFetchOnceHook(FetchOnceHook Hook);
// True when a FetchOnce hook is installed (test mode) — the dir/batch fetch paths bypass their offline-gate then.
bool FetchOnceHookActive();


// Recursively materializes a UnixFS DIRECTORY CID (a folder of dehydrated packages) into DestDir — fetches the whole
// small manifest tree (node JSON + covers, no content bytes) over the network and writes it to disk. Requires the IPFS
// node's networking to be up. Returns DestDir on success, "" on failure (with *Error set). Used to add a package set by
// CID; each package's content hydrates later, on demand, via FetchToPath.
std::string FetchDirToPath(const std::string &Cid, const std::string &DestDir, std::string *Error = nullptr);

// Seeds a local file by adding it to the node's filestore by reference (blocks REFERENCE the file in place — no
// second copy) and returns its content-addressed CID, "" on failure (with *Error set when provided). This is how
// publishing dehydrates a package: each layer's local content is added → its CID is recorded in the manifest.
// Works offline (content enters the local repo); peers receive it once the node is online.
std::string AddNoCopy(const std::string &Path, std::string *Error = nullptr);
// Seeds a file the same way, but only when it IS Want — the CID its node records — reading it once: returns the CID the
// file is ("" on failure, with *Error set), and when that is not Want nothing of it is referenced, pinned or announced.
// What seeding a library's content uses: ComputeCid to check, then AddNoCopy, read every file twice (three times, with
// AddNoCopy's own pin walk). Background: its reads are at the idle IO class (Linux), served after everyone else's — a
// pass reading gigabytes never slows a game loading.
std::string AddNoCopyIf(const std::string &Path, const std::string &Want, std::string *Error = nullptr, bool Background = false);
// Seed a TEXT-ONLY Meta-CID directly from a package dir/collection: references the *.json manifests in place (no
// staging mirror), skipping content + DEFPREFIX/USERDATA. Same CID as adding a JSON-only mirror of the tree.
std::string AddNoCopyMeta(const std::string &Path, std::string *Error = nullptr);

// ----- node blocks and package folders (generation 6: plain files, no IPLD codec) -----
// A node is canonical JSON bytes of at most one 256 KiB chunk; stored as ONE raw leaf its CID is the file CID of
// those bytes — the CID Cid::OfBytes computes locally. A package is a UnixFS folder of its node files.
// BlockPut stores + direct-pins + announces the bytes and returns the CID; BlockGet returns one raw block's bytes
// (fetching over bitswap when remote, bounded); MakeDir builds the folder {name: CID} over blocks the node holds,
// pins it recursively, announces it and returns its CID. Every entry must be held whole (every block, every backing
// file) — unless NotWhole is given: then the folder holds the whole entries and NotWhole names the rest ("" and no
// error when none is whole: no folder).
std::string BlockPut(const std::string &Bytes, std::string *Error = nullptr);
// BlockPut of each, stored as one batch with one flush of their pins and one announcement (a mint's every node: a
// node at a time was ~5 synced writes each). Their CIDs in order; empty, with Error, when any cannot be stored.
std::vector<std::string> BlockPutMany(const std::vector<std::string> &Bytes, std::string *Error = nullptr);
std::string BlockGet(const std::string &Cid, std::string *Error = nullptr);
// The entries of a UnixFS folder this node holds (name → CID), from local blocks only — false when the folder is not
// held (or is not a folder).
bool DirEntries(const std::string &Cid, std::map<std::string, std::string> &Out, std::string *Error = nullptr);
std::string MakeDir(const std::map<std::string, std::string> &Entries, std::string *Error = nullptr,
                    std::vector<std::string> *NotWhole = nullptr);

// ----- concurrency throttle: cap how many FetchToPath calls run at once (configurable) -----
// A single global limit shared across all downloads (every package's hydrate worker draws from it), so the user can
// trade bandwidth/peer-connections against parallelism. Changing it takes effect immediately for fetches not yet
// started. Default 3. SetMaxConcurrentDownloads clamps to [1, 32].
void SetMaxConcurrentDownloads(int N);
int  MaxConcurrentDownloads();

// RAII permit: construct to acquire a slot of the node's one network queue (blocks until one is free; a fetch goes
// ahead of the node's background announcing), destruct to release it. Wrap each FetchToPath in one of these so at
// most MaxConcurrentDownloads() network jobs run at once. Movable so a slot can be
// acquired by a dispatcher then handed to the worker thread that performs the fetch.
class DownloadSlot {
public:
    DownloadSlot();
    ~DownloadSlot();
    DownloadSlot(DownloadSlot &&Other) noexcept : Handle(Other.Handle), Owned(Other.Owned) { Other.Owned = false; }
    DownloadSlot &operator=(const DownloadSlot &) = delete;
    DownloadSlot(const DownloadSlot &) = delete;
private:
    long long Handle = 0;   // the network-queue slot (VgNetAcquire)
    bool Owned = true;      // false after being moved-from, so only the live instance releases on destruction
};

// Keeps the network queue in foreground mode for a job that fetches in waves — a closure landing, a download's whole
// run. Between its fetches no slot is held, and background work (provider walks) took all but one slot at every wave
// boundary, the next wave waiting behind them; held, background gets one. Nests.
class ForegroundHold {
public:
    ForegroundHold();
    ~ForegroundHold();
    ForegroundHold(const ForegroundHold &) = delete;
    ForegroundHold &operator=(const ForegroundHold &) = delete;
private:
    long long Handle = 0;   // VgNetHold
};
bool DebugNetForegroundIdle();   // TEST ONLY: no fetch holds or waits for a slot, nobody holds the foreground
long long DebugNetHolds();       // TEST ONLY: foreground holds taken since start
long long DebugRefScans();       // TEST ONLY: whole-index scans the orphan check (OrphanedRefPaths) has made since start
long long DebugMoveRefScans();   // TEST ONLY: whole-index scans MoveRefs has made since start

// One file to fetch: its CID, the destination path, and whether a failure is tolerable (covers are optional).
struct FetchTarget {
    std::string Cid;
    std::string LocalPath;
    bool        Optional = false;   // a failure is tolerable (covers)
    bool        Dir      = false;   // fetch a UnixFS DIRECTORY (meta) CID rather than a file
    bool        Verify   = false;   // the DEST is reusable (a node file: same path, new CID on re-publish) — never
                                    // trust its presence; the Go fetch verifies dest bytes against the CID and
                                    // overwrites a stale file (refresh semantics)
    bool        Front    = false;   // ahead of every queued job from the moment it is queued (covers on screen) — the
                                    // same rule as PrioritizeDownloads, under the enqueue's own lock: a job prioritized
                                    // after its enqueue could already have had its first turn, and not be bumped
    long long   MaxBytes = 0;       // > 0: a file a peer's snapshot names (a node file, a package's storage), at most the
                                    // size it gives, else refused in the node before a byte lands — terminal, never
                                    // retried. LAST: the positional initialisers ({cid, path, optional, dir, verify,
                                    // front}) keep their meaning
};

// Fetch every target CONCURRENTLY, each bounded by a DownloadSlot, so at most MaxConcurrentDownloads() run at once
// across the whole batch (the dispatcher acquires a slot before spawning each worker; a freed slot starts the next).
// Already-present destinations are skipped by FetchToPath. The FIRST non-optional failure stops dispatching further
// work, makes the call return false, and sets *Error; optional failures are logged and skipped. This is the single
// download pump — one batch can mix a game's content layers AND its runners' build layers so they download together.
bool FetchTargetsConcurrent(const std::vector<FetchTarget> &Targets, std::string *Error = nullptr);

// ----- cancellation: abort an in-flight FetchToPath for a CID at its next checkpoint -----
// RequestCancel marks a CID so a running FetchToPath aborts; ClearCancel un-marks it (call once the import has
// returned, so a later re-download isn't pre-cancelled). Best-effort, thread-safe.
void RequestCancel(const std::string &Cid);
void ClearCancel(const std::string &Cid);

// Register a CID's known payload byte size (the manifest's stamped SOURCE.SIZE) so a gateway-fallback fetch can
// report a real progress % without walking the DAG. Size <= 0 clears it. Idempotent; a pure hint.
void SetExpectedSize(const std::string &Cid, long long Size);

// ----- best-effort status helpers for the IPFS tab (empty/0 when offline) -----

// Number of connected swarm peers, 0 if offline.
int PeerCount();

// Global node throughput in bytes/sec (down = received, up = sent); {0,0} when offline. Rolling rate from the
// libp2p bandwidth counter — the aggregate across all peers/streams (downloads + seeding).
struct BandwidthRates { double DownBps = 0.0; double UpBps = 0.0; };
BandwidthRates Bandwidth();

// Pinned CIDs served to a peer within the last WindowMs — the seeded items being uploaded right now. Empty when offline.
std::vector<std::string> ActiveUploads(int WindowMs);

// Distinct filestore backing paths whose file is gone — orphaned no-copy references the node can't serve. Empty = none.
// Cheap probe (one filestore scan) the app polls to trigger the on-demand orphan heal. Empty when offline.
std::vector<std::string> OrphanedRefPaths();

// One record per filestore entry whose bytes no longer verify against its backing range. Unlike OrphanedRefPaths
// (which only stats paths) this READS the data, so it also catches an entry whose file still exists but changed —
// and unlike VerifyCid it enumerates the WHOLE index, so it finds stale entries no manifest references any more.
// Those are the references that make a requesting peer hang: we advertise the block, then fail to deliver it.
struct UnservableRef { std::string Cid, Path, Err; int Status = 0; };   // Status 12 = contents changed, 11 = file gone
std::vector<UnservableRef> UnservableRefs();

// Human-readable local repo usage — "RepoSize / StorageMax" (e.g. "5.0 GB / 10 GB"), or just the size, "" if
// unknown.
std::string RepoSizeHuman();
// What the store holds: {"fsRefs": filestore references (content served in place), "mainBlocks": blocks in the store}.
nlohmann::json StoreCounts();

// A locally-pinned (seeded) CID.
struct PinEntry { std::string Cid; };

// Recursively-pinned CIDs (`ipfs pin ls --type=recursive`) — the seeded content.
std::vector<PinEntry> Pins();

// CumulativeSize of a CID via `ipfs files stat` (cheap metadata; -1 if unknown).
long long CidSize(const std::string &Cid);       // may fetch over the network (bounded ~35s) — download paths only
long long CidSizeLocal(const std::string &Cid);  // local store only, fast -1 when unreadable — status/refresh paths

// True if a pinned CID's content was seeded by reference but its backing file has since been deleted (orphaned ref).
// Local + cheap (no network); surfaced in the IPFS tab as "Errored: missing files".
bool CidMissing(const std::string &Cid);

// True if the node holds the CID's block locally (a filestore reference or a plain block), without a network fetch.
// An orphaned reference (backing file gone) still counts as held — pair with CidMissing to tell them apart.
bool HasLocal(const std::string &Cid);

// Folders were moved on disk (a received package installed): re-points the filestore references of every file under
// each move's old folder to the same relative path under its new one — the longest old folder holding a file wins —
// in one scan, nothing re-read or re-hashed. Returns the number moved, -1 on error.
long long MoveRefs(const std::vector<std::pair<std::string, std::string>> &Moves, std::string *Error = nullptr);

// True if every block of the CID's DAG is held here and every file it is referenced into is present — what serving it
// needs. HasLocal is the top block only: a seeder held the roots of four library zips, and none of their leaves.
bool HeldWhole(const std::string &Cid);
// HeldWhole of each CID, checked together — on a worker per CPU, each backing file stat'd once — in their order. All
// false when the node is down.
std::vector<bool> HeldWholeMany(const std::vector<std::string> &Cids);
// HeldWhole, and the files the CID's leaves are referenced into (*Files): the files a read of it reads.
bool HeldWholeFiles(const std::string &Cid, std::vector<std::string> *Files);

// Deletes a CID's closure (filestore references + plain blocks) and unpins it, so a subsequent AddNoCopy re-creates
// fresh references against a new backing file (the node's filestore otherwise skips re-adding a block it already has).
bool DropRef(const std::string &Cid);
// DropRef of each, together: one delete batch, one round of unpins and provider writes, one compaction asked (a drop
// per item, in a loop, was each its own). False when the node is down.
bool DropRefs(const std::vector<std::string> &Cids);
long long DebugDropCalls();   // TEST ONLY: reference drops made since start

// Reads every block of a CID out of the local blockstore — the same path bitswap serves from — and returns "" when
// the whole DAG is servable, else the first read error. CidMissing only stats the backing PATH, so it passes a
// reference whose file exists but whose BYTES changed; that ref then makes every requesting peer HANG (we advertise
// a block we cannot deliver) instead of failing over. This is the only check that catches it. I/O-bound: it reads
// the referenced bytes, so use it in an explicit deep pass, never on a background timer.
// "" when this CID looks DELIVERABLE — every backing file present and still the size its references cover —
// else the reason. Cheap (stat only, no content read), so it can run on every status refresh. This is what
// "Seeding" should be claiming: a pin alone proves nothing about whether we can hand a peer the bytes.
// A same-size edit still slips through; only VerifyCid's byte read catches that.
std::string CidServeStatus(const std::string &Cid);
// CidServeStatus and CidMissing of each CID, in one pass over all of them (a block several reach walked once, each
// backing file stat'd once): Err "" when it serves, Gone when a file it is referenced into is gone. Empty when the
// node is down.
struct ServeVerdict { std::string Err; bool Gone = false; };
std::vector<ServeVerdict> CidServeStatusMany(const std::vector<std::string> &Cids);

// Blocks a PEER requested that we could not deliver, since the last call (the list drains). This is the
// uploader-side corruption signal BitTorrent does not have: there only the downloader hashes a piece, so a
// seeder with rotted data serves garbage forever and merely gets banned. Every block here is content-addressed
// and verified on read, so a failed serve is proof — at the exact moment it matters — that we advertised
// something we cannot produce.
struct ServeFailure { std::string Cid, Err; long long When = 0; };
std::vector<ServeFailure> ServeFailures();

std::string VerifyCid(const std::string &Cid);

// The UnixFS FILE size (payload bytes) a CID represents, from the local store; -1 when unknown. Reads only the
// root block, so it is cheap enough to run before every seed. This is the FREE half of "is the file on disk still
// the file we published?": a rebuilt zip or re-authored delta almost never lands on the identical byte count.
// It is a filter, not a proof — a same-size edit still needs VerifyCid's byte read.
long long CidFileSizeLocal(const std::string &Cid);

// What a file's CID WOULD be, WITHOUT seeding it — nothing enters the blockstore, filestore or pinset. Same
// importer settings as AddNoCopy, so it answers "do these bytes still match the CID we published?" (content drift)
// without the side effects of adding. Works with no node started. "" on failure, with *Error set.
std::string ComputeCid(const std::string &Path, std::string *Error = nullptr);

// Purges a CID's locally-CACHED (bitswap) blocks — the partial data left by a cancelled/aborted download — and
// compacts to reclaim the disk. Offline (never fetches); only touches plain cached blocks, not filestore references.
bool DropCached(const std::string &Cid);

// ----- IPNS: the mutable library-address layer (ipns.go) -----
// Resolve /ipns/<Name> (a peer ID / peer code, with or without the /ipns/ prefix) to its current CID. DHT first,
// then the HTTPS-gateway fallback; the record signature is verified against the name, so a forged record is rejected.
// Returns the bare CID ("" on failure) — the "/ipfs/" prefix is stripped for callers that want a plain CID.
std::string IpnsResolve(const std::string &Name, std::string *Error = nullptr);
// Back up / restore the Ed25519 identity key (== your peer code + library address). Loss is PERMANENT (a new key is a
// new address nobody has). ImportIdentity installs the key but the node keeps the old one until RESTARTED — warn hard.
bool ExportIdentity(const std::string &DestPath, std::string *Error = nullptr);
bool ImportIdentity(const std::string &SrcPath, std::string *Error = nullptr);

// ----- peer identity + explicit connectivity (diagnostics + direct peering) -----
// This node's libp2p peer ID ("" if offline).
std::string PeerID();
// Dialable /p2p/ multiaddrs for this node (so another node can connect straight to it).
std::vector<std::string> ListenAddrs();
// Dial + hold a direct connection to a peer at a full /p2p/ multiaddr. True on success.
bool Connect(const std::string &Multiaddr);

// Network availability ("file health"): how many peers announce the CID, via `ipfs routing findprovs`. SLOW (a DHT
// walk) — call off the GUI thread and cache. -1 if no daemon / the query failed; otherwise the provider count.
int ProviderCount(const std::string &Cid);

// Seed announce (3-level schema): hand the node the level-3 collection + level-2 package meta-CIDs; it announces every
// pinned CID to the DHT in 3 ordered passes (collections → packages → content) on start + periodically. Idempotent.
void SetSeedLevels(const std::vector<std::string> &Collections, const std::vector<std::string> &Packages);
// True once a pinned CID's DHT announce has completed (→ "seeding"); false while still "queued for seeding".
bool SeedAnnounced(const std::string &Cid);

// Unpins a CID (`ipfs pin rm`). Returns true on success.
bool Unpin(const std::string &Cid);

// ----- live transfer reporting (so the IPFS tab can show in-flight fetches) -----
// FetchSync (which may run on a worker thread) reports its lifecycle through an optional callback —
// mirrors the Log() callback hook. IpfsManager installs one to marshal events onto the GUI thread.
struct TransferEvent {
    enum Kind { Started, Progress, Finished, Finalizing, Phase } Kind;   // Finalizing: bytes down, re-referencing ("pinning")
    std::string Cid;
    double      Percent = -1.0;   // 0..100 for Progress; -1 if unknown
    bool        Ok = false;       // Finished only
    std::string Error;            // Finished+!Ok: the failure reason (e.g. the ipfs error: "no space left on device")
    std::string Text;             // Phase only: what the transfer is DOING right now, shown verbatim on its row
};
using TransferCallback = std::function<void(const TransferEvent &)>;
void SetTransferCallback(TransferCallback Callback);

// ---------------------------------------------------------------------------
// Peers / multiplayer social layer (VidyaGodIPFS/social.go + peer.go).
// A peer is found by their peer ID (for the node's Ed25519 key the peer ID embeds the public key, so it IS the
// shareable "peer code" and libp2p authenticates the peer for free). Contacts persist in the node's repo
// (<repo>/social.json) independently of the network; the live protocol needs networking to be up.
// ---------------------------------------------------------------------------

// One address-book entry. State is the pairing lifecycle: pending (we asked) / incoming (they asked) /
// accepted (mutual) / blocked. Online + LastSeen come from presence pings.
struct Contact {
    std::string PeerID;
    std::string Nick;
    std::string PicCID;
    std::string State;          // "pending" | "incoming" | "accepted" | "blocked"
    bool        Online   = false;
    long long   LastSeen = 0;   // unix-ms, 0 = never
};
struct Profile { std::string Nick; std::string PicCID; };

// This node's shareable peer code (its libp2p peer ID), "" if offline.
std::string PeerCode();
// This node's own profile (nickname + profile-picture content CID).
Profile GetProfile();
bool SetProfile(const std::string &Nick, const std::string &PicCID, std::string *Error = nullptr);
// Every contact (any state), unordered.
std::vector<Contact> PeerList();
// The VidyaGod devices on our network (mDNS), by the nickname they give (VidyaGodIPFS nearby.go), for one-press
// pairing: State is what each is to us ("" not in the address book, pending, incoming, accepted). Never waits on the
// network: a device not asked yet shows on a later call, so a page may poll it. Empty while offline.
struct NearbyPeer { std::string Peer, Nick, State; };
std::vector<NearbyPeer> NearbyPeers();

// Send a peer request to a peer ID (records it as pending + notifies them with our profile).
bool PeerAdd(const std::string &PeerID, const std::string &Note = std::string(), std::string *Error = nullptr);
// Accept an incoming request (marks accepted + notifies the peer with our profile).
bool PeerAccept(const std::string &PeerID, std::string *Error = nullptr);
// Decline/unpair (removes locally + best-effort notifies the peer).
bool PeerDecline(const std::string &PeerID, std::string *Error = nullptr);
// Block a peer (drops all their traffic; no notification).
bool PeerBlock(const std::string &PeerID, std::string *Error = nullptr);
// Remove a contact entirely (local only).
bool PeerRemove(const std::string &PeerID);
// Actively probe reachability now: 1 online, 0 offline, -1 n/a (offline node).
int PeerPing(const std::string &PeerID);

// Peer library sharing (bilateral, per-(peer,library)). ShareLibrary hands a peer a named library's share
// entries — a JSON array of {cid, node, uid, title, tilecid, tilenode} objects straight from config["Libraries"]
// (the node CID plus the metadata the RECEIVER needs to route each block to its final library path) — the seeder's
// "share" toggle; re-call to update. UnshareLibrary withdraws it; RequestPeerLibraries asks a peer for everything
// they share with us. A peer's shared libraries arrive via PeersManager::peerLibrary.
bool ShareLibrary(const std::string &PeerID, const std::string &Lib, const nlohmann::json &Items, std::string *Error = nullptr);
bool UnshareLibrary(const std::string &PeerID, const std::string &Lib, std::string *Error = nullptr);
bool RequestPeerLibraries(const std::string &PeerID, std::string *Error = nullptr);

// Inbound peer event (mirrors peer.go evPeer*). Delivered on a node thread; the PeersManager marshals it
// to the GUI thread as Qt signals.
struct PeerEvent {
    enum Kind { Request, Accept, Decline, Presence, Profile, Removed, Library, Sent } Kind;   // Sent: our own request
    Contact C;             // the affected contact (Request..Removed); for Removed/Library only PeerID is set
    std::string LibsJson;  // Library: the peer's COMPLETE shared set as {libName:[launchable CIDs]} JSON — a snapshot
                           // to replace wholesale ("{}" = they share nothing / withdrew everything)
    quint64 LibSeq = 0;    // Library: the sender's monotonic snapshot stamp — the receiver keeps only the highest per
                           // peer (last-writer-wins), so a reordered stale snapshot delivered late can't win
};
using PeerCallback = std::function<void(const PeerEvent &)>;
void SetPeerCallback(PeerCallback Callback);

// ---------------------------------------------------------------------------
// Virtual LAN of peers (VidyaGodIPFS/peerlan.go).
// There is NO session/host. Peers share one implicit virtual LAN (10.66.0.0/16); each peer's vIP is a pure function
// of its peer ID, so membership + routing come from the accepted-peers set with zero coordination, and the LAN lives
// ONLY inside a game's sandbox netns (the host stack is never touched).
// ---------------------------------------------------------------------------

// The custom variables to launch a game onto the peer LAN (VIDYAGOD_SANDBOX_NET=isolated, SELF_VIP,
// SUBNET, PEER_VIPS, PEER_NAMES), which a Goldberg-style LAN-emulator content node writes into its config so the
// players find each other over the overlay. Empty if the LAN is unavailable.
std::map<std::string, std::string> LanLaunchVars();

// One peer's virtual-LAN link, as maintained by the node's always-on heartbeat loop (overlaylink.go).
struct LanPeer {
    std::string Peer;    // peer id
    std::string Nick;
    std::string Vip;     // 10.66.x.y (pure function of the peer id)
    bool        Online = false;
    std::string Link;    // "direct" | "relayed" | "connecting" | "down"
    long long   RttMs = -1;
};
// Live per-peer LAN link state (empty when the node/maintainer is down). Poll-friendly (~2s).
std::vector<LanPeer> LanPeers();

// One row of the Settings→Network firewall diagnostic. Status is "ok"/"warn"/"fail"; Detail is the sentence a
// user acts on ("outbound UDP looks BLOCKED ...").
struct NetCheck { std::string Name, Status, Detail; };
// Runs the node's full network sweep (BLOCKS up to ~15s — call from a worker). Empty + *NodeOffline=true when
// the node is not online (there is nothing meaningful to probe without a host).
std::vector<NetCheck> NetworkTest(bool *NodeOffline = nullptr);
// Live health of every Go service (health.go): passive introspection, cheap enough to poll every few seconds.
// Status: "ok" | "warn" | "down" | "off" (off = intentionally idle, e.g. game-time services with no game up).
std::vector<NetCheck> ServiceHealth();
// Replace the GLOBAL LAN roster's excluded set (the launch window's un-ticked members). Immediate, mid-game too.
void SetLanExcluded(const std::vector<std::string> &PeerIds);
// Replace the set of peers we hide our online presence from (the Network tab's per-peer "Presence" toggle, off).
bool SetPresenceDeny(const std::vector<std::string> &PeerIds);

// ----- overlay tunnel (VidyaGodIPFS/overlay.go) -----
// Bring up the peer-LAN: a TUN configured from lanConfig() (each peer's vIP = f(peerID)) forwarding IP packets
// between peers over libp2p, broadcast/multicast fanned out so LAN games discover each other. Returns the TUN name,
// "" on failure. Needs CAP_NET_ADMIN. OverlayStart is a host-netns debug/CLI path; the production launch uses
// OverlayServe. OverlayStop tears it down; OverlayActive reports whether it is forwarding.
std::string OverlayStart(std::string *Error = nullptr);
// Nested-sandbox variant (production): configure the peer-LAN routes and listen on SockPath for the TUN fd that the
// in-sandbox sandbox-init hands back (it creates the TUN inside the game's OWN netns). Non-blocking. True on listen ok.
// Bridge = in-node NAT gateway (internet + real-LAN unicast through the game's TUN); HostRelay = real-LAN
// broadcast reflection both ways. Together with the overlay itself: the TRI-PLANE LAN, all rootless, no helpers.
bool OverlayServe(const std::string &SockPath, bool Bridge, bool HostRelay, std::string *Error = nullptr);
void OverlayStop();
bool OverlayActive();

} // namespace IpfsWrapper

// ---------------------------------------------------------------------------
// IpfsManager — a GUI-thread QObject that relays IpfsWrapper transfer events as Qt signals. A single
// shared instance (instance()) bridges launch-worker fetches to the IPFS tab. Status/pin queries stay
// on IpfsWrapper's free functions; this only carries live transfer notifications.
// ---------------------------------------------------------------------------
class IpfsManager : public QObject
{
    Q_OBJECT
public:
    static IpfsManager * instance();

signals:
    void transferStarted(QString cid);
    void transferProgress(QString cid, double percent);
    void transferFinalizing(QString cid, double percent);         // all bytes down; "pinning" (re-reference) step; percent 0..100, -1 if indeterminate
    void transferFinished(QString cid, bool ok, QString error);   // error is the reason when !ok (else empty)
    void transferPhase(QString cid, QString text);                // the transfer's own narration ("attempt 3 — connecting to providers")
    void queueEnqueued(QString cid);                              // the download queue queued a CID (pre-show it)
    void queueRemoved(QString cid);                              // a still-queued CID was cancelled before starting

private:
    explicit IpfsManager(QObject * parent = nullptr);
};

// ---------------------------------------------------------------------------
// PeersManager — a GUI-thread QObject that relays IpfsWrapper peer events (which fire on a node thread) as Qt
// signals. A single shared instance (instance()) installs the peer callback once; the Peers UI + session layer
// connect to these signals. Mutations go through IpfsWrapper's free functions.
// ---------------------------------------------------------------------------
class PeersManager : public QObject
{
    Q_OBJECT
public:
    static PeersManager * instance();

signals:
    void peerRequest(QString peer, QString nick, QString pic);   // someone wants to be our peer
    void peerRequestSent(QString peer);                          // we asked someone (never auto-accepted)
    void peerAccepted(QString peer, QString nick, QString pic);  // a request we sent was accepted (or crossed)
    void peerDeclined(QString peer);                             // declined / unpaired by the peer
    void peerPresence(QString peer, bool online);                // a peer's reachability changed
    void peerProfile(QString peer, QString nick, QString pic);   // a peer updated their nickname/picture
    void peerRemoved(QString peer);                              // local removal (echoed for UI symmetry)
    void peerLibrary(QString peer, QString libsJson, quint64 seq); // peer's COMPLETE shared set {name:[cids]}; seq orders snapshots

private:
    explicit PeersManager(QObject * parent = nullptr);
};

#endif // IPFSWRAPPER_H
