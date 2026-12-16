#ifndef VGIPFSAPI_H
#define VGIPFSAPI_H

// C ABI for the embedded Boxo IPFS node (VidyaGodIPFS → libvgipfs.so), linked in-process and called via
// this hand-mirrored declaration of its cgo //export surface (see VidyaGodIPFS/api.go). It replaces the
// external Kubo `ipfs` CLI. Convention: fallible calls return 0 on success / -1 on failure; results and error
// reasons come back through char** out-params allocated by the library and freed with VgFree.

extern "C" {

// Transfer lifecycle callback: kind 0=Started 1=Progress 2=Finished 3=Finalizing 4=Phase. err carries the
// failure reason on a failed Finished — and, for kind 4, the phase TEXT (what the transfer is doing right now).
// Mirrors IpfsWrapper::TransferEvent. Invoked on the calling (worker) thread; the C++ side marshals to the GUI.
typedef void (*VgTransferCb)(const char *cid, int kind, double percent, int ok, const char *err);

void VgSetLogVerbose(int on);   // flip the node's verbose diagnostic log (vglog.go) on/off at runtime
int  VgHealth(char **outJson);  // live service health: [{name,status,detail}], status ok|warn|down|off (cheap; pollable)
int  VgStart(const char *repoPath, char **errOut);   // open/create the private repo; idempotent
void VgStop(void);
int  VgStarted(void);   // 1 if the node repo is open
int  VgOnline(void);    // 1 if the node's network stack is up (joined the swarm/DHT)

int  VgAddNoCopy(const char *path, char **outCid, char **errOut);   // seed a file by reference (filestore --nocopy)
int  VgAddNoCopyIf(const char *path, const char *want, int background, char **outCid, char **errOut);   // seed it only when it is want; read once
int  VgAddNoCopyMeta(const char *path, char **outCid, char **errOut); // seed a TEXT-ONLY Meta-CID in place (*.json only, no staging)
int  VgFetchOnce(const char *cid, const char *dest, int isDir, long long maxBytes, char **errOut); // ONE attempt; rc 0=Done 1=Retryable 2=Terminal; maxBytes > 0 bounds the file
// The one network queue (netq.go): a fetch job's slot (blocks; release the handle once), and its size.
long long VgNetAcquire(void);
void VgNetRelease(long long handle);
long long VgNetHold(void);             // foreground mode for a multi-wave job (background at most one slot); release with VgNetRelease
int VgDebugNetForegroundIdle(void);   // tests only: 1 when no fetch holds/waits for a slot and nobody holds the foreground
long long VgDebugNetHolds(void);      // tests only: foreground holds taken since start
long long VgDebugRefScans(void);      // tests only: whole-index scans the orphan check has made
long long VgDebugMoveRefScans(void);
long long VgDebugDropCalls(void);     // tests only: reference drops made (many asked together are one)  // tests only: whole-index scans moving references has made
void VgSetNetSlots(int n);

int  VgPinLs(char **outJson, char **errOut);   // JSON array of recursively-pinned CIDs
int  VgPinRm(const char *cid, char **errOut);
long long VgCidSize(const char *cid);          // CumulativeSize, -1 if unknown (may fetch: bitswap 15s + gateway 20s bounds)
long long VgCidSizeLocal(const char *cid);     // CumulativeSize from the LOCAL store only — fast -1 when unreadable
int  VgCidMissing(const char *cid);            // 1 if a pinned CID's backing file is gone (orphaned ref), 0 ok, -1 n/a
int  VgComputeCid(const char *path, char **outCid, char **errOut); // a file's CID with NO side effects (nothing seeded/pinned)
// Node blocks and package folders (blocks.go): a node is ONE raw leaf (its CID = the file CID of its bytes), a
// package is a UnixFS folder of node files.
int  VgBlockPut(const char *bytes, char **outCid, char **errOut);   // store one raw leaf (direct-pinned + announced) -> its CID
int  VgDropRefs(const char *cidsJson, char **errOut);   // VgDropRef of each, together
int  VgBlockPutMany(const char *bytesJson, char **outJson, char **errOut);   // many, one batch → JSON array of CIDs
int  VgBlockGet(const char *cid, char **outBytes, char **errOut);   // one raw block's bytes (fetches over bitswap if remote)
int  VgDirEntries(const char *cid, char **outJson, char **errOut);  // a held UnixFS folder's {name: CID} (local blocks only)
int  VgMakeDir(const char *entriesJson, char **outCid, char **errOut); // folder of {name: CID} over held blocks (pinned) -> its CID
int  VgHeldWhole(const char *cid);                 // 1 = every block held and every backing file present
int  VgHeldWholeMany(const char *cidsJson, char **outJson);
int  VgHeldWholeFiles(const char *cid, char **outJson);   // 1 held whole (+ its backing files, JSON), 0 not, -1 node down // VgHeldWhole of each, checked together → JSON bool array; -1 node down
int  VgMakeWholeDir(const char *entriesJson, char **outCid, char **outNotWhole, char **errOut); // …of the entries held whole; the rest named (JSON)
long long VgCidFileSizeLocal(const char *cid);   // UnixFS FILE size (payload bytes) from the local store, -1 unknown
char *VgCidServeStatus(const char *cid); // "" if deliverable (cheap: stat only), else the reason (caller frees)
int   VgCidServeStatusMany(const char *cidsJson, char **outJson); // [{err, gone}] for each, one pass; -1 node down
int  VgServeFailures(char **outJson); // JSON [{cid,err,when}] of blocks a PEER asked for that we could not deliver (drains)
char *VgVerifyCid(const char *cid);            // "" if the whole DAG READS back cleanly, else first read error (caller frees).
                                               // Catches what VgCidMissing cannot: backing file present but bytes changed.
int  VgHasLocal(const char *cid);              // 1 if the node holds the block locally (ref or block), 0 no, -1 n/a
int  VgPeerID(char **outId);                   // this node's libp2p peer ID
// IPNS (ipns.go): the peer's identity key (== peer code) signs a tiny mutable record pointing its NAME at a CID.
int  VgIpnsResolve(const char *name, char **out, char **errOut);    // /ipns/<name or peer code> -> /ipfs/<cid>; DHT then HTTPS-gateway fallback, signature-verified
int  VgExportIdentity(const char *destPath, char **errOut);         // back up identity.key (== peer code + library address) — loss is permanent
int  VgImportIdentity(const char *srcPath, char **errOut);          // install a backed-up identity.key; RESTART required to re-key
int  VgListenAddrs(char **outJson);            // JSON array of dialable /p2p/ multiaddrs (for peering/diagnostics)
int  VgConnect(const char *multiaddr, char **errOut); // dial + hold a connection to a peer at a full /p2p/ multiaddr
long long VgMoveRefs(const char *movesJson, char **errOut); // [[oldDir,newDir],…]: re-point refs of moved files (longest oldDir wins), one scan; count or -1
int  VgDropRef(const char *cid, char **errOut);// delete a CID's closure (filestore refs + blocks) + unpin, so it can be re-referenced
int  VgDropCached(const char *cid, char **errOut);// purge a CID's locally-CACHED (bitswap) blocks — a cancelled download's partial — + compact

int  VgPeerCount(void);                         // M3
int  VgRepoStat(char **outJson, char **errOut); // M3 — {"RepoSize":n,"StorageMax":n}
int  VgDebugCounts(char **outJson);                     // {"fsRefs", "mainBlocks"}: what the store holds
int  VgProviderCount(const char *cid, int timeoutMs); // M3
int  VgSetSeedLevels(const char *collectionsJson, const char *packagesJson); // record meta-CID levels + start the 3-pass seed announce
int  VgSeedAnnounced(const char *cid);                // 1 if the pinned CID's DHT announce has completed (seeding), 0 if still queued
void VgBandwidthRates(double *inBps, double *outBps); // global down/up throughput (bytes/sec); 0 when offline
int  VgActiveUploads(int windowMs, char **outJson);   // JSON array of pinned CIDs served to a peer within windowMs
int  VgOrphanedRefPaths(char **outJson);              // JSON array of distinct filestore backing paths that are gone (orphans to heal)
int  VgUnservableRefs(char **outJson);                // JSON [{cid,path,status,err}] for every filestore entry whose bytes FAIL to verify
                                                      // (status 12 = contents changed, 11 = file gone) — refs we advertise but cannot serve

void VgRequestCancel(const char *cid);
void VgClearCancel(const char *cid);
void VgSetExpectedSize(const char *cid, long long size); // manifest SOURCE.SIZE hint → real gateway progress %; size<=0 clears
void VgSetTransferCb(VgTransferCb cb);

// ---- peers / multiplayer social layer (see VidyaGodIPFS/social.go + peer.go) ----
// Inbound peer event: kind mirrors peer.go's evPeer* (0=request 1=accept 2=decline 3=presence 4=profile
// 5=removed); json is the affected contact ({peer,nick,pic,state,online,seen}). Unknown kinds must be DROPPED
// by the receiver, never defaulted. Invoked on a node goroutine — the C++ side marshals to the GUI thread.
typedef void (*VgPeerCb)(int kind, const char *json);

int  VgPeerCode(char **outId);                       // this node's shareable peer code (= its peer ID)
int  VgSetProfile(const char *nick, const char *picCid, char **errOut);
int  VgGetProfile(char **outJson);                     // {"nick":..,"pic":..}
int  VgPeerList(char **outJson);                     // JSON array of contacts ({peer,nick,pic,state,online,seen,added})
int  VgNearbyPeers(char **outJson);                    // JSON array of the VidyaGod devices on our network ({peer,nick,state}); never blocks

int  VgPeerAdd(const char *peerID, const char *note, char **errOut);   // send a peer request
int  VgPeerAccept(const char *peerID, char **errOut);
int  VgPeerDecline(const char *peerID, char **errOut);
int  VgPeerBlock(const char *peerID, char **errOut);
int  VgPeerRemove(const char *peerID);
int  VgPeerPing(const char *peerID);                 // 1 reachable, 0 not, -1 n/a
// Peer library sharing (bilateral, per-(peer,library)): the seeder shares a named library's launchable CIDs with a
// peer; the leecher requests them. A peer's shared libraries arrive as peer-callback events (kind 6, evPeerLibrary).
int  VgShareLibrary(const char *peerID, const char *lib, const char *cidsJson, char **errOut);  // cidsJson = JSON string array
int  VgUnshareLibrary(const char *peerID, const char *lib, char **errOut);
int  VgRequestPeerLibraries(const char *peerID, char **errOut);
int  VgSetPresenceDeny(const char *jsonArr);           // peers we hide our online presence from (JSON string array)
void VgSetPeerCb(VgPeerCb cb);

// ---- virtual LAN of peers (see VidyaGodIPFS/peerlan.go) ----
// There is NO session/host. Peers share one implicit virtual LAN (10.66.0.0/16); each peer's vIP is a pure function
// of its peer ID, so membership + routing come from the accepted-peers set with zero coordination.
// The launch vars {VIDYAGOD_SANDBOX_NET=isolated, SELF_VIP, SELF_NAME, SUBNET, PEER_VIPS,
// PEER_NAMES} for a sandboxed game launch that joins the LAN. PEER_VIPS/PEER_NAMES are positionally parallel and
// ordered by peer id (deterministic across calls). -1 if the LAN is unavailable.
int  VgLanLaunchVars(char **outJson);
// Per-peer LAN link state for the UI: [{peer,nick,vip,online,link:"direct"|"relayed"|"connecting"|"down",rttMs}].
int  VgLanPeers(char **outJson);
// Full network/firewall diagnostic sweep (~15s, concurrent, read-only): [{"name","status","detail"}...].
// -1 when the node is offline.
int  VgNetworkTest(char **outJson);
// Replace the GLOBAL LAN roster's excluded set (comma-separated peer ids). Applies immediately, mid-game included.
void VgLanSetExcluded(const char *csv);

// ---- overlay tunnel (see VidyaGodIPFS/overlay.go) ----
// Bring up a TUN configured from the peer LAN (lanConfig) and forward IP packets between peers over libp2p —
// broadcast/multicast fanned out so LAN games discover each other. Needs CAP_NET_ADMIN in the current netns (holds
// inside a bubblewrap userns netns). The production path is VgOverlayServe: the TUN lives in the game's OWN sandbox
// netns (the host stack is never touched); VgOverlayStart is a host-netns debug/CLI path.
int  VgOverlayStart(char **outName, char **errOut);
// bridge≠0 → in-node NAT gateway (internet + real-LAN unicast); hostRelay≠0 → real-LAN broadcast reflector.
int  VgOverlayServe(const char *sockPath, int bridge, int hostRelay, char **errOut); // nested: listen for the sandbox's TUN fd
void VgOverlayStop(void);
int  VgOverlayActive(void);   // 1 if forwarding on an attached TUN, else 0

void VgFree(char *p);   // free a char* returned through an out-param

} // extern "C"

#endif // VGIPFSAPI_H
