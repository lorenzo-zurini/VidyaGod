#include "nodefiles.h"
#include "nodestore.h"
#include "nodegraph.h"
#include "cid.h"   // a node's identity: the CID of its canonical bytes

#include <mutex>
#include <unordered_map>
#include "ipfswrapper.h"     // BlockGet, BlockPut
#include "downloadqueue.h"
#include <atomic>   // EnqueueBatch, WaitBatch — the content of a package fetched together
#include "commonutils.h"     // Log*
#include "parallel.h"

#include <algorithm>
#include <deque>
#include <fstream>
#include <set>

// NodeStore — node blocks to and from the embedded node: a frozen closure fetched into an index, a package hydrated from
// its launchable's CID, a working tree minted into stored blocks. The pure transforms these rely on (FreezeNodeJson,
// TopoOrderForMint, VerifyNodeBytes…) are NodeGraph's (nodegraph.h).

namespace NodeStore {
using namespace NodeGraph;

// Untrusted-block guards. A fetched node block's bytes hash to its CID, but the CID is attacker-chosen (pasted),
// so the CONTENT is untrusted: it can be arbitrarily deep JSON. nlohmann's parser is recursive-descent, so a deeply
// nested block overflows the stack before any callback can stop it. JsonDepthWithinLimit is a cheap string-aware
// bracket-depth pre-scan that rejects such a block WITHOUT recursing (run by VerifyNodeBytes; nodegraphpure.cpp —
// shared with GatherWorkingTree, whose scanned files include LANDED received blocks). And a hostile closure can be
// unbounded, so BuildFrozenIndex caps the node count.
static constexpr size_t kMaxClosureNodes = 200000;


NodeIndex BuildFrozenIndex(const std::vector<std::string> &RootCids, std::vector<std::string> *Missing)
{
    NodeIndex Idx;
    std::set<std::string> Seen;
    std::deque<std::string> Q(RootCids.begin(), RootCids.end());
    while (!Q.empty())
    {
        const std::string C = Q.front();
        Q.pop_front();
        if (C.empty() || !Seen.insert(C).second) continue;   // a shared node is reached many times — fetch once
        if (Idx.Nodes.size() >= kMaxClosureNodes)            // a hostile/looping closure must not run unbounded
        {
            LogErr("NodeStore::BuildFrozenIndex", "closure exceeds " + std::to_string(kMaxClosureNodes)
                   + " nodes — stopping (root " + (RootCids.empty() ? "" : RootCids.front()) + ")");
            break;
        }

        std::string Err;
        const std::string Js = IpfsWrapper::BlockGet(C, &Err);
        if (Js.empty())
        {
            LogWarn("NodeStore::BuildFrozenIndex", "cannot fetch node block " + C + ": " + Err);
            if (Missing) Missing->push_back(C);
            continue;
        }
        nlohmann::ordered_json J;
        if (!VerifyNodeBytes(Js, C, J, &Err))   // untrusted bytes: depth-checked, canonical, hashing to C
        {
            LogWarn("NodeStore::BuildFrozenIndex", "node block " + C + " refused: " + Err);
            if (Missing) Missing->push_back(C);
            continue;
        }

        Node N;
        if (!ManifestModel::ParseNode(J, {}, {}, N))   // not a node object
        {
            LogWarn("NodeStore::BuildFrozenIndex", "block " + C + " is not a node");
            continue;
        }
        N.Cid = C;                                     // identity = the block's own CID
        auto [It, Ins] = Idx.Nodes.emplace(C, std::move(N));
        (void)Ins;                                     // Seen already guaranteed uniqueness
        // Its hard links: what it contains (NODE) and what it goes INTO. A condition's CIDs are compared, never
        // fetched; SOURCE/COVER are content CIDs fetched lazily at hydrate — never enqueued here.
        for (const std::string &P : It->second.Refs) Q.push_back(P);
        for (const std::string &P : It->second.Into) Q.push_back(P);
    }
    ManifestModel::DeriveFacts(Idx);
    return Idx;
}
// A single safe path segment: no separators, no leading dots (so a hostile TITLE can't escape DestRoot).
static std::string SanitizeSegment(std::string S)
{
    for (char &C : S) if (C == '/' || C == '\\' || C == '\0') C = '_';
    while (!S.empty() && (S.front() == '.' || S.front() == ' ')) S.erase(S.begin());
    if (S.empty()) S = "package";
    return S;
}

std::string HydratePackage(const std::filesystem::path &DestRoot, const std::string &LaunchableCid, std::string *Error)
{
    namespace fs = std::filesystem;
    std::vector<std::string> Missing;
    NodeIndex Idx = BuildFrozenIndex({LaunchableCid}, &Missing);
    if (!Missing.empty())
    { if (Error) *Error = "cannot fetch node block(s), first: " + Missing.front(); return {}; }
    const Node *Launch = Idx.Find(LaunchableCid);
    if (!Launch)
    { if (Error) *Error = "launchable " + LaunchableCid + " not a node after fetch"; return {}; }

    // Bundle dir name from the tile: "[uid] title" (the pretty layout) — the tile its entries fold (DeriveFacts ran
    // inside BuildFrozenIndex).
    std::string Uid   = Launch->Uid.empty() ? Launch->NodeId : Launch->Uid;
    std::string Title = Launch->Meta.is_object() ? Launch->Meta.value("TITLE", Launch->NodeId) : Launch->NodeId;
    const fs::path Dir    = DestRoot / SanitizeSegment("[" + Uid + "] " + Title);
    const fs::path Marker = Dir / ".vg-hydrating";   // present ⇒ an INCOMPLETE hydrate WE own → resumable, not foreign
    std::error_code Ec;
    if (fs::exists(Dir, Ec) && !fs::is_empty(Dir, Ec) && !fs::exists(Marker, Ec))
    {   // non-empty AND no marker ⇒ an authored / already-hydrated / name-collision dir — never clobber it
        if (Error) *Error = "already exists: " + Dir.string() + " — remove it first to re-download";
        return {};
    }
    fs::create_directories(Dir, Ec);
    if (Ec) { if (Error) *Error = "cannot create " + Dir.string() + ": " + Ec.message(); return {}; }
    { std::ofstream M(Marker); }   // claim the dir as ours so a failed run can be RETRIED (resumes into it), not bricked

    // Write each closure node VERBATIM, named by its label (the block IS the file; BuildFrozenIndex verified it) +
    // fetch its content leaves to their PATHs.
    int Files = 0, Fetched = 0, FetchFailed = 0;
    std::vector<IpfsWrapper::FetchTarget> Content;   // every content file not here: fetched together, after the nodes
    std::map<std::string, nlohmann::ordered_json> Package;
    for (const auto &[C, N] : Idx.Nodes) Package.emplace(C, N.Json);
    const std::map<std::string, std::string> Names = NodeFiles::Names(Package);
    for (const auto &[C, N] : Idx.Nodes)
    {
        std::string Err;
        const std::string Js = IpfsWrapper::BlockGet(C, &Err);
        if (Js.empty()) { if (Error) *Error = "re-fetch " + C + ": " + Err; return {}; }
        { std::ofstream Out(Dir / Names.at(C), std::ios::binary); Out << Js; }
        ++Files;

        // Content leaves: fetch each VFS layer's SOURCE.CID to its local PATH (BundleDir = Dir). Iterate N.ContentLayers
        // with IsVfsLayer — the same shape HydrationMap uses (the flat lowered layers, not a COMPONENTS array).
        if (N.ContentLayers.is_array())
            for (const auto &L : N.ContentLayers)
            {
                if (!L.is_object() || !ManifestModel::IsVfsLayer(ManifestModel::LayerType(L))) continue;
                fs::path Local; std::string Cid;
                ManifestModel::LayerLocator(L, Dir, Local, Cid);
                if (Cid.empty() || Local.empty()) continue;
                if (!PathWithin(Dir, Local))   // hostile PATH / SOURCE.PATH ("../.." or absolute) must not escape the bundle
                {
                    LogWarn("NodeStore::HydratePackage", "refusing out-of-bundle content path " + Local.string());
                    ++FetchFailed;
                    continue;
                }
                std::error_code Fe;
                if (fs::exists(Local, Fe)) continue;                    // already materialized
                std::error_code Pe; fs::create_directories(Local.parent_path(), Pe);
                Content.push_back(IpfsWrapper::FetchTarget{ Cid, Local.string(), /*Optional=*/true, /*Dir=*/false });
            }
    }
    //One batch, one wait: file after file, each waited for in turn, a package's content took its files' fetch times
    //added up. Optional in the queue, so a file that cannot be had is counted below, not the end of the wait for the rest.
    if (!Content.empty())
    {
        std::string FErr;
        IpfsWrapper::WaitBatch(IpfsWrapper::EnqueueBatch(Content), &FErr);
        for (const auto &T : Content)
        {
            std::error_code Fe;
            if (fs::exists(T.LocalPath, Fe)) { ++Fetched; continue; }
            const std::string Why = IpfsWrapper::FailureOf(T.Cid);
            LogWarn("NodeStore::HydratePackage", "content " + T.Cid + " -> " + T.LocalPath + " FAILED"
                    + (!Why.empty() ? ": " + Why : FErr.empty() ? "" : ": " + FErr));
            ++FetchFailed;
        }
    }
    if (FetchFailed)   // an incomplete download is NOT a success — the game would not launch
    {
        // Marker LEFT in place: a later --hydrate/Add-game with the same CID resumes into this dir (the per-file
        // "already materialized" skip keeps what did land) instead of hitting the clobber refusal. One transient
        // blip never bricks the download.
        if (Error) *Error = std::to_string(FetchFailed) + " content file(s) could not be fetched into " + Dir.string()
                          + " — incomplete; re-run to resume";
        return {};
    }
    fs::remove(Marker, Ec);   // complete → the dir is now a normal checkout (a future re-hydrate refuses to clobber it)
    LogSucc("NodeStore::HydratePackage", "hydrated " + Title + " -> " + Dir.string() + " ("
            + std::to_string(Files) + " node(s), " + std::to_string(Fetched) + " content file(s) fetched)");
    return Dir.string();
}

namespace {
//A gen 10 node (read lowered, NodeGraph::ReadNodeBytes) is stored as its file's bytes, never frozen again: true when Raw
//is one (Bytes/Want set, or Want empty and Err why not: its file changed); false for a gen 9 node. One over one block is a
//file DAG ("Qm…", spec 27.1): File is its file, which the node holds by reference (a block is put for the others).
bool Gen10Block(const nlohmann::ordered_json &Raw, std::string &Bytes, std::string &Want, std::string &Err, std::string &File)
{
    File.clear();
    if (!Raw.contains("GEN10")) return false;
    Want.clear();
    if (!NodeGraph::Gen10Bytes(Raw, Bytes, &Err)) return true;
    Want = Raw["GEN10"].value("CID", std::string());
    if (Bytes.size() > Cid::MaxNodeBytes) File = Raw["GEN10"].value("PATH", std::string());
    return true;
}

//A gen 10 node over one block, stored: its file added by reference, only as the CID it must be (read once). The CID it
//was stored as, "" (Err) when it could not be.
std::string StoreLargeNode(const std::string &File, const std::string &Want, std::string &Err)
{
    const std::string Got = IpfsWrapper::AddNoCopyIf(File, Want, &Err);
    if (Got.empty() && Err.empty()) Err = "its file " + File + " could not be added";
    return Got;
}

//Mint, a node at a time: what Mint falls back to when the nodes cannot be stored as one batch.
bool MintEach(const std::map<std::string, nlohmann::ordered_json> &WorkingTree, const std::vector<std::string> &Order,
              MintResult &Out, std::string *Error)
{
    int Skipped = 0;
    for (const std::string &Handle : Order)
    {
        const nlohmann::ordered_json &Raw = WorkingTree.at(Handle);
        std::string Dangling, Err, Bytes, Want, File;
        if (!Gen10Block(Raw, Bytes, Want, Err, File))
        {
            Bytes = Cid::Canonical(FreezeNodeJson(Raw, Out.HandleToCid, &WorkingTree, &Dangling));
            if (!Dangling.empty()) Err = "it references '" + Dangling + "', which did not freeze";
            Want = Dangling.empty() ? Cid::OfBytes(Bytes, &Err) : std::string();
        }
        const std::string Cid = Want.empty() ? std::string() : !File.empty() ? StoreLargeNode(File, Want, Err) : IpfsWrapper::BlockPut(Bytes, &Err);
        if (!Cid.empty() && Cid != Want)
        {   // the node stored something else than the app computes: every reference to it would dangle
            if (Error) *Error = "node '" + Handle + "' stored as " + Cid + " but its bytes hash to " + Want;
            return false;
        }
        if (Cid.empty())
        {
            // Dangling ref / bad link on one node — skip it (and its dependents will skip too), never abort the whole
            // publish. Mirrors FreezeToIndex: degrade per-node, not all-or-nothing.
            LogWarn("NodeStore::Mint", "skipping node '" + Handle + "' (dangling ref / bad link): " + Err);
            Out.Skipped[Handle] = Err.empty() ? std::string("it could not be stored") : Err;
            ++Skipped;
            continue;
        }
        Out.HandleToCid[Handle] = Cid;

        // A playable list root: a variant (on the shelf). This is the LAUNCH axis (launch/CLI).
        if (Raw.contains("VARIANT")) Out.Launchables.push_back(Cid);
    }
    if (Skipped) LogWarn("NodeStore::Mint", "skipped " + std::to_string(Skipped) + " node(s) with dangling/bad refs");
    return true;
}
}

std::atomic<long long> MintBatches{0};
long long DebugMintBatches() { return MintBatches.load(); }

bool Mint(const std::map<std::string, nlohmann::ordered_json> &WorkingTree, MintResult &Out, std::string *Error)
{
    const std::vector<std::string> Order = TopoOrderForMint(WorkingTree);   // deps-first; a cycle's edge is broken

    //Every node frozen first (a node's CID is the hash of its bytes: the ones it contains are named before it), then
    //stored as ONE batch: a node at a time was ~5 synced writes each, a first publish of a library minutes of them. A
    //node that does not freeze is skipped with what contains it, as ever; if the batch cannot be stored, the nodes are
    //stored one at a time instead, each skipped on its own failure.
    MintResult Planned;
    Planned.HandleToCid = Out.HandleToCid;   // what the caller has named already (another package's nodes) is named so
    std::vector<std::string> Handles, Blocks;
    std::vector<std::pair<std::string, std::string>> Large;   // a gen 10 node over one block: (handle, its file)
    int Skipped = 0;
    for (const std::string &Handle : Order)
    {
        const nlohmann::ordered_json &Raw = WorkingTree.at(Handle);
        std::string Dangling, Err, Bytes, Want, File;
        if (!Gen10Block(Raw, Bytes, Want, Err, File))
        {
            Bytes = Cid::Canonical(FreezeNodeJson(Raw, Planned.HandleToCid, &WorkingTree, &Dangling));
            if (!Dangling.empty()) Err = "it references '" + Dangling + "', which did not freeze";
            Want = Dangling.empty() ? Cid::OfBytes(Bytes, &Err) : std::string();
        }
        if (Want.empty())
        {
            LogWarn("NodeStore::Mint", "skipping node '" + Handle + "' (dangling ref / bad link): " + Err);
            Planned.Skipped[Handle] = Err.empty() ? std::string("it could not be stored") : Err;
            ++Skipped;
            continue;
        }
        Planned.HandleToCid[Handle] = Want;
        if (Raw.contains("VARIANT")) Planned.Launchables.push_back(Want);
        if (!File.empty()) { Large.push_back({ Handle, File }); continue; }
        Handles.push_back(Handle);
        Blocks.push_back(Bytes);
    }
    //Those over one block, each its file by reference: one that cannot be stored as the CID it must be is not minted —
    //what names it then names a node nobody can fetch, so the batch below goes a node at a time, as on any failure.
    bool LargeFailed = false;
    for (const auto &[Handle, File] : Large)
        if (std::string Err; StoreLargeNode(File, Planned.HandleToCid[Handle], Err) != Planned.HandleToCid[Handle])
        {
            LogWarn("NodeStore::Mint", "node '" + Handle + "' (over one block) could not be stored: " + Err);
            LargeFailed = true;
        }
    std::string PutErr;
    const std::vector<std::string> Stored = LargeFailed ? std::vector<std::string>() : IpfsWrapper::BlockPutMany(Blocks, &PutErr);
    if (LargeFailed || Stored.size() != Blocks.size())
    {
        LogWarn("NodeStore::Mint", "storing the nodes as one batch failed (" + PutErr + "): one at a time instead");
        if (!MintEach(WorkingTree, Order, Out, Error)) return false;
    }
    else
    {
        ++MintBatches;
        for (size_t I = 0; I < Stored.size(); ++I)
            if (Stored[I] != Planned.HandleToCid[Handles[I]])
            {   // the node stored something else than the app computes: every reference to it would dangle
                if (Error) *Error = "node '" + Handles[I] + "' stored as " + Stored[I] + " but its bytes hash to " + Planned.HandleToCid[Handles[I]];
                return false;
            }
        for (auto &[H, C] : Planned.HandleToCid) Out.HandleToCid[H] = C;
        for (auto &L : Planned.Launchables) Out.Launchables.push_back(L);
        for (auto &[H, E] : Planned.Skipped) Out.Skipped[H] = E;
        if (Skipped) LogWarn("NodeStore::Mint", "skipped " + std::to_string(Skipped) + " node(s) with dangling/bad refs");
    }
    LogSucc("NodeStore::Mint", "froze " + std::to_string(Out.HandleToCid.size()) + " node(s), "
            + std::to_string(Out.Launchables.size()) + " launchable(s)");
    return true;
}

} // namespace NodeStore
