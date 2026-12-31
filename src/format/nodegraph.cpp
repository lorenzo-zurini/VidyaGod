#include "nodegraph.h"
#include <cstring>
#include "node10.h"
#include "noderefs.h"
#include "cid.h"
#include "storagelisting.h"   // a peer's storage .json is never read as a node
#include "commonutils.h"   // LogWarn/LogErr — surface duplicate-handle conflicts (never silent)
#include "parallel.h"

#include <algorithm>
#include <deque>
#include <fstream>
#include <functional>
#include <set>

// nodegraphpure.cpp — the gigagraph's PURE transforms: no IPFS, no Qt, no disk. Split out from nodegraph.cpp so they
// can be unit-tested with teeth (tests/test_nodegraph.cpp) without linking the embedded node. See nodegraph.h.

namespace NodeGraph {

bool JsonDepthWithinLimit(const std::string &S, int MaxDepth)
{
    int Depth = 0;
    bool InStr = false, Esc = false;
    for (const char C : S)
    {
        if (InStr) { if (Esc) Esc = false; else if (C == '\\') Esc = true; else if (C == '"') InStr = false; continue; }
        if (C == '"') InStr = true;
        else if (C == '{' || C == '[') { if (++Depth > MaxDepth) return false; }
        else if (C == '}' || C == ']') --Depth;
    }
    return true;
}

bool VerifyNodeBytes(const std::string &Bytes, const std::string &ExpectCid, nlohmann::ordered_json &J, std::string *Error)
{
    const auto No = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    if (Bytes.size() > Cid::MaxNodeBytes) return No("over the 256 KiB a node may be");
    if (Cid::OfBytes(Bytes) != ExpectCid) return No("its bytes do not hash to " + ExpectCid);
    if (!JsonDepthWithinLimit(Bytes, 64)) return No("nested too deep");
    J = nlohmann::ordered_json::parse(Bytes, nullptr, false);
    if (J.is_discarded() || !J.is_object()) return No("not a JSON object");
    if (!ManifestModel::IsNodeObject(J)) return No("not a node");
    //An honest node's bytes are canonical — and canonical bytes never carry its own handle ("CID") or canvas
    //coordinates ("POS"): the canonical form strips both, so bytes holding either fail here too. A handle in received
    //bytes would hijack a local node's name once the package is installed — refused, not repaired.
    if (Cid::Canonical(J) != Bytes) return No("not in canonical form (or carries a working-tree field: CID, POS)");
    return true;
}

namespace {
//A node's JSON is never dense: a real node spends tens of bytes on every value (an address, a size, a CID). Bytes whose
//values come every few bytes ("[0,0,0,…]") would make a parse tree tens of times their size: a peer's 256 MiB of them,
//its own CID, gigabytes. Counted before anything is parsed (string-aware, as the depth scan).
bool DenseLikeANode(const std::string &S)
{
    size_t Values = 0;
    bool InStr = false, Esc = false;
    for (const char C : S)
    {
        if (InStr) { if (Esc) Esc = false; else if (C == '\\') Esc = true; else if (C == '"') InStr = false; continue; }
        if (C == '"') InStr = true;
        else if (C == ',' || C == ':' || C == '[' || C == '{') ++Values;
    }
    return Values <= S.size() / 8 + 4096;
}

//How deep a gen 10 node may nest: its files are a tree of folders, and a container's members a tree inside it (the
//readers of a node go down it by recursion; 64, the bound of everything else, is less than a deep folder).
constexpr int kNode10Depth = 1024;

//The gen 10 checks over bytes whose CID was checked: nesting, density, one parse, a gen 10 node in its canonical form.
bool Gen10Checks(const std::string &Bytes, nlohmann::ordered_json &J, std::string *Error)
{
    const auto No = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    if (!JsonDepthWithinLimit(Bytes, kNode10Depth)) return No("nested too deep");
    if (!DenseLikeANode(Bytes)) return No("denser than any node (a value every few bytes)");
    // (one pass, its members checked as they go by and never held: J is the node without its containers' contents)
    std::string RErr;
    bool Canonical = false;
    if (!Node10::Read(Bytes, &J, nullptr, RErr, &Canonical)) return No("not a well-formed node: " + RErr);
    if (!J.is_object()) return No("not a JSON object");
    if (!Node10::Is(J)) return No("not a gen 10 node");
    if (!Canonical) return No("not in canonical form (compact, its keys as written)");
    if (const std::string Why = Node10::Check(J); !Why.empty()) return No("not a well-formed node: " + Why);
    return true;
}

std::string ContentCidOf(const std::string &Bytes)
{
    size_t At = 0;
    return Cid::OfContent([&](char *B, size_t N) {
        const size_t K = std::min(N, Bytes.size() - At); std::memcpy(B, Bytes.data() + At, K); At += K; return K; });
}
}

bool VerifyGen10Bytes(const std::string &Bytes, const std::string &ExpectCid, nlohmann::ordered_json &J, std::string *Error)
{
    const auto No = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    if (Bytes.size() > MaxNodeFileBytes) return No("over the 256 MiB a node file may be");
    if (ContentCidOf(Bytes) != ExpectCid) return No("its bytes do not hash to " + ExpectCid);
    return Gen10Checks(Bytes, J, Error);
}

bool VerifyLanded(const std::filesystem::path &File, const std::string &ExpectCid, nlohmann::ordered_json *Out, std::string *Error)
{
    std::ifstream In(File, std::ios::binary);
    if (!In) { if (Error) *Error = "not on disk"; return false; }
    std::string Bytes;
    char Buf[65536];
    while (In.read(Buf, sizeof Buf) || In.gcount() > 0)
    {
        Bytes.append(Buf, static_cast<size_t>(In.gcount()));
        if (Bytes.size() > MaxNodeFileBytes) { if (Error) *Error = "over the 256 MiB a node file may be"; return false; }
    }
    nlohmann::ordered_json J;
    //Its CID first, nothing parsed before it: bytes that are not the CID's are refused for what they are. Then one parse:
    //a gen 9 node always has LAYERS and is one block (its own checks), anything else is checked as gen 10.
    if (ContentCidOf(Bytes) != ExpectCid) { if (Error) *Error = "its bytes do not hash to " + ExpectCid; return false; }
    const bool Gen9 = Bytes.size() <= Cid::MaxNodeBytes && Bytes.find("\"LAYERS\"") != std::string::npos;
    if (Gen9 && VerifyNodeBytes(Bytes, ExpectCid, J, nullptr)) { if (Out) *Out = std::move(J); return true; }
    if (!Gen10Checks(Bytes, J, Error)) return false;
    if (Out) *Out = std::move(J);
    return true;
}

// True iff P resolves within Base (no `..` escape, not an absolute path elsewhere). Guards hydrate against a hostile
// content PATH / SOURCE.PATH writing outside the checkout dir. Works on not-yet-existent paths (weakly_canonical).
bool PathWithin(const std::filesystem::path &Base, const std::filesystem::path &P)
{
    std::error_code Ec;
    std::filesystem::path B = std::filesystem::weakly_canonical(Base, Ec); if (Ec) B = Base.lexically_normal();
    std::filesystem::path Q = std::filesystem::weakly_canonical(P, Ec);    if (Ec) Q = P.lexically_normal();
    const std::filesystem::path Rel = Q.lexically_relative(B);
    if (Rel.empty()) return false;                       // unrelated / not under Base
    return *Rel.begin() != "..";                         // first COMPONENT ".." ⇒ escapes (a leading-dot NAME like .wine is fine)
}

nlohmann::ordered_json FreezeNodeJson(nlohmann::ordered_json Raw,
                                      const std::map<std::string, std::string> &HandleToCid,
                                      const std::map<std::string, nlohmann::ordered_json> *Tree,
                                      std::string *Dangling)
{
    Raw.erase("POS");   // blueprint-canvas coordinates — non-semantic; never part of identity
    if (Raw.contains("GEN10")) return Raw;   // a gen 10 node is its file's bytes, already frozen: its refs are CIDs as written
    Raw.erase("CID");   // the node's OWN last-minted CID: a working-tree handle only (the block is ADDRESSED by its
                        // CID, so storing it inside would be circular). Stripped like POS → identity stays purely
                        // the hash of {TYPE, refs→CIDs, LABEL, payload}; the stored CID is never shipped.

    // Remap references (old handle CID → freshly-minted CID) as the cascade climbs. A ref absent from HandleToCid is
    // an already-frozen EXTERNAL dep (a shared library / cross-bundle node referenced by CID) — pass it through.
    // ONE remapper (NodeRefs::Remap) walks NODE, ANY and NOT refs alike, shared with the CID
    // write-back so the two can never disagree on where refs live. Every reference stays a plain CID string: there
    // are no links — what VidyaGod follows is decided by the field (NODE, SOURCE, TILE.COVER), not by the encoding.
    NodeRefs::Remap(Raw, [&](const std::string &Ref) {
        const auto It = HandleToCid.find(Ref);
        if (It != HandleToCid.end()) return It->second;
        if (Tree && Dangling && Dangling->empty() && Tree->count(Ref)) *Dangling = Ref;   // a tree node that did not freeze
        return Ref;
    });
    return Raw;
}

// The intra-tree node refs a node depends on (must be frozen first): every OVER ref — plain, any-of member AND
// NOT (a NOT names a CID too, so the excluded node's fresh CID must exist before this node freezes) — that names
// a node in the working tree. Refs outside the tree are external (already frozen) and impose no order.
static std::vector<std::string> IntraTreeDeps(const nlohmann::ordered_json &Node,
                                              const std::map<std::string, nlohmann::ordered_json> &Tree)
{
    std::vector<std::string> Deps;
    std::vector<std::string> Nots;
    for (const std::string &P : NodeRefs::Contained(Node, &Nots)) if (Tree.count(P)) Deps.push_back(P);
    for (const std::string &P : Nots) if (Tree.count(P)) Deps.push_back(P);
    return Deps;
}

nlohmann::ordered_json ReadNodeBytes(const std::string &Bytes, const std::string &FileName, const std::string &Path)
{
    //A gen 10 node is read in one pass that never holds its containers' members (FILES is a tree since 31 December 2026:
    //a node of a million members is its few hundred files to a launch). Anything else is read as it always was.
    nlohmann::ordered_json J;
    bool Canonical = false;
    std::string RErr;
    if (!JsonDepthWithinLimit(Bytes, kNode10Depth) || !Node10::Read(Bytes, &J, nullptr, RErr, &Canonical) || !Node10::Is(J))
    {
        // (what the one pass refused is parsed whole only when it is small: a node of any other generation is; a gen 10
        // node of a million members that the pass refused is not held whole to be told so again)
        if (Bytes.size() > (64u << 20)) return nlohmann::ordered_json(nlohmann::ordered_json::value_t::discarded);
        J = ParseBounded(Bytes);
        if (J.is_discarded() || !J.is_object()) return J;
        if (J.contains("LAYERS")) { J.erase("GEN10"); return J; }   // gen 9: a marker only the reader below writes
        if (!Node10::Is(J)) return J;
        Canonical = Node10::Canonical(J) == Bytes;
    }
    //Gen 10: its CID is its bytes' (as written, which must be its canonical form); lowered to gen 9 layers here, so
    //nothing downstream holds its file list (its CIDS layers name this file instead), the CID kept as its handle.
    const std::string Cid = Cid::OfContent([&, At = size_t(0)](char *B, size_t N) mutable {
        const size_t K = std::min(N, Bytes.size() - At); std::memcpy(B, Bytes.data() + At, K); At += K; return K; });
    std::string Err;
    if (!Canonical) Err = "not in canonical form (compact, its keys as written)";
    nlohmann::ordered_json L = Err.empty() ? Node10::Lower(J, FileName, Err) : nlohmann::ordered_json();
    if (L.is_null()) { L = { {"LAYERS", nlohmann::ordered_json::array()} }; if (J.contains("LABEL") && J["LABEL"].is_string()) L["LABEL"] = J["LABEL"]; }
    nlohmann::ordered_json M = { {"CID", Cid}, {"FILE", FileName} };
    if (!Path.empty()) M["PATH"] = Path;
    if (!Err.empty()) M["ERROR"] = Err;
    L["GEN10"] = std::move(M);                                       // (no "CID": that is a gen 9 working-tree handle)
    return L;
}

nlohmann::ordered_json ParseBounded(const std::string &Bytes)
{
    if (!JsonDepthWithinLimit(Bytes, 64)) return nlohmann::ordered_json(nlohmann::ordered_json::value_t::discarded);
    nlohmann::ordered_json J = nlohmann::ordered_json::parse(Bytes, nullptr, false);
    if (J.is_object()) J.erase("GEN10");                             // only ReadNodeBytes writes one, from the bytes it read
    return J;
}

bool Gen10Bytes(const nlohmann::ordered_json &Node, std::string &Bytes, std::string *Err)
{
    const auto No = [&](const std::string &W) { if (Err) *Err = W; return false; };
    if (!Node.contains("GEN10") || !Node["GEN10"].is_object()) return No("not a gen 10 node");
    const std::string P = Node["GEN10"].value("PATH", std::string()), C = Node["GEN10"].value("CID", std::string());
    if (P.empty() || C.empty()) return No("a gen 10 node read without its file");
    std::ifstream In(P, std::ios::binary);
    if (!In) return No("cannot read " + P);
    Bytes.assign((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    size_t At = 0;
    if (Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, Bytes.size() - At); std::memcpy(B, Bytes.data() + At, K); At += K; return K; }) != C)
        return No(P + " changed since the library was read");
    return true;
}

bool ReadTreeJsonBounded(const std::filesystem::path &File, nlohmann::ordered_json &J)
{
    std::error_code Ec;
    const auto Sz = std::filesystem::file_size(File, Ec);
    if (Ec) return false;
    if (Sz > (256u << 20)) { LogWarn("NodeGraph::ReadTreeJsonBounded", "skipping " + File.string() + ": over 256 MiB, no node is"); return false; }
    std::ifstream In(File, std::ios::binary);
    if (!In) return false;
    std::string Bytes((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    if (!JsonDepthWithinLimit(Bytes, 64)) { LogWarn("NodeGraph::ReadTreeJsonBounded", "skipping too-deep JSON " + File.string()); return false; }
    J = ReadNodeBytes(Bytes, File.filename().string(), File.string());
    return !J.is_discarded();
}

std::vector<std::filesystem::path> ListTreeFiles(const std::filesystem::path &Root, bool SkipReserved)
{
    namespace fs = std::filesystem;
    std::error_code Ec;
    std::vector<fs::path> Files;
    if (!fs::is_directory(Root, Ec)) return Files;
    // error_code iteration with explicit increment: the range-for's operator++ THROWS (a permission-denied subdir
    // mid-walk would terminate the GUI thread). skip_permission_denied + increment(Ec) walks defensively.
    std::map<fs::path, std::set<std::string>> Received;   // a folder → the names its received storage listing gives
    fs::recursive_directory_iterator It(Root, fs::directory_options::skip_permission_denied, Ec), End;
    for (; !Ec && It != End; It.increment(Ec))
    {
        const auto &E = *It;
        // Reserved received-stub dirs ("_peer_*"): never descend when SkipReserved (PublishLibrary must not mint a
        // peer's stub, and a hostile stub NODE_ID must not shadow our handle by winning first-seen).
        if (SkipReserved && E.is_directory(Ec) && E.path().filename().string().rfind("_peer_", 0) == 0)
        { It.disable_recursion_pending(); continue; }
        if (E.is_directory(Ec) && IsFetchScratchDir(E.path())) { It.disable_recursion_pending(); continue; }
        if (!E.is_regular_file(Ec) || E.path().extension() != ".json") continue;
        Ec.clear();
        //A .json a peer listed as a package's storage is never read as a node of it (a node lands only through the node
        //checks). Each folder's received listing read once.
        const auto Dir = E.path().parent_path();
        auto R = Received.find(Dir);
        if (R == Received.end())
        {
            std::set<std::string> Names;
            nlohmann::ordered_json L;
            if (StorageListing::Read(Dir, L, nullptr, nullptr, StorageListing::ReceivedName))
                for (const auto &[P, V] : L.items()) Names.insert(P);
            R = Received.emplace(Dir, std::move(Names)).first;
        }
        if (R->second.count(E.path().filename().string())) continue;
        Files.push_back(E.path());
    }
    return Files;
}

bool ReadTreeFile(const std::filesystem::path &File, nlohmann::ordered_json &Node)
{
    return ReadTreeJsonBounded(File, Node) && ManifestModel::IsNodeObject(Node);
}

void GatherWorkingTree(const std::filesystem::path &Root,
                       std::map<std::string, nlohmann::ordered_json> &Tree,
                       std::map<std::string, std::filesystem::path> &Dirs,
                       bool SkipReserved, bool TrustStoredCid, const TreeFileReader *Read)
{
    namespace fs = std::filesystem;
    // 1. The walk, in its order (first-seen decides below): every .json file the scan reads.
    const std::vector<fs::path> Files = ListTreeFiles(Root, SkipReserved);
    // 2. Read and parse them on every core (each file is independent). UNTRUSTED bytes can live in the tree (a
    // received share's block, landed verbatim by the fetch queue), so the scan gets the same guards every fetched
    // block gets — size cap + depth pre-scan BEFORE the recursive parse, or a hostile deep block becomes a stack
    // overflow that crashes EVERY startup scan.
    std::vector<nlohmann::ordered_json> Parsed(Files.size());
    std::vector<char> Ok(Files.size(), 0);
    Parallel::For(Files.size(), [&](std::size_t I) { Ok[I] = Read ? (*Read)(Files[I], Parsed[I]) : ReadTreeFile(Files[I], Parsed[I]); });
    // 3. Into the tree, in walk order.
    for (std::size_t F = 0; F < Files.size(); ++F)
    {
        if (!Ok[F]) continue;
        const nlohmann::ordered_json &N = Parsed[F];  // a file is ONE node: the file is the node's block
        // From an UNTRUSTED root (received CATALOG stubs), the stored "CID" is attacker-controlled — ignore it so
        // the node is synthetic-keyed (browse-only, never a resolvable handle). An honest stub has none anyway.
        std::string Handle = (TrustStoredCid && N.contains("CID") && N["CID"].is_string()) ? N["CID"].get<std::string>() : std::string();
        if (TrustStoredCid && N.contains("GEN10") && N["GEN10"].is_object()) Handle = N["GEN10"].value("CID", std::string());   // gen 10: worked out from its bytes here
        // A real CID handle is base32/base58 — no control bytes. Reject a handle carrying any (< 0x20) as
        // handle-less (→ synthetic key): the synthetic key is control-byte-prefixed, so a hostile working-tree
        // "CID":"<path>#N" could otherwise forge exactly that key and evict a local node.
        for (unsigned char c : Handle) if (c < 0x20) { Handle.clear(); break; }
        // A node with no stored CID (a never-minted local draft, or a malformed file) still gathers/freezes/indexes,
        // but under a unique SYNTHETIC per-file key so it is never referenceable as a parent and never collides.
        const std::string Id = !Handle.empty()
                                   ? Handle
                                   : (std::string("\x01") + Files[F].string() + "#1");
        std::string Key = Id;
        const auto Prev = Tree.find(Key);
        if (Prev != Tree.end())
        {
            if (Prev->second == N) continue;   // identical → same node; keep one (the multi-seeder normal)
            // Same CID handle, DIFFERENT content: a CID is a content hash, so this only happens when a node's
            // stored "CID" is STALE (edited, not yet re-minted) or FORGED (a received block claiming a local CID).
            // Keep FIRST-SEEN — BuildCatalogIndex scans LIBRARY before CATALOG, so a local node always wins over a
            // later-scanned received one (a received block can never shadow a local handle by order, and received
            // nodes are browse-only, never minted). The loser is NOT dropped (that would vanish a real node) —
            // re-key it under a unique SYNTHETIC key so it still gathers/indexes by its own CID at freeze.
            LogWarn("NodeGraph::GatherWorkingTree", "duplicate node handle '" + Id + "' (" + Files[F].string()
                    + ") — stale-or-forged stored CID; first-seen keeps the handle, this one indexes on its own CID");
            Key = std::string("\x01") + Files[F].string() + "#1";   // unique → never dropped
            if (Tree.count(Key)) continue;     // same file re-scanned (overlapping roots) → truly identical slot
        }
        Tree[Key] = std::move(Parsed[F]);
        Dirs[Key] = Files[F].parent_path();
    }
}

std::vector<int> TopoLevels(const std::map<std::string, nlohmann::ordered_json> &WorkingTree, const std::vector<std::string> &Order)
{
    std::map<std::string, std::size_t> Pos;
    for (std::size_t I = 0; I < Order.size(); ++I) Pos.emplace(Order[I], I);
    std::vector<int> Level(Order.size(), 0);
    for (std::size_t I = 0; I < Order.size(); ++I)
        for (const std::string &Dep : IntraTreeDeps(WorkingTree.at(Order[I]), WorkingTree))
            if (const auto It = Pos.find(Dep); It != Pos.end() && It->second < I) Level[I] = std::max(Level[I], Level[It->second] + 1);
    return Level;
}

std::vector<std::string> TopoOrderForMint(const std::map<std::string, nlohmann::ordered_json> &WorkingTree)
{
    std::vector<std::string> Order;
    std::set<std::string> Visited, OnStack;
    int Broken = 0;

    // A content-addressed cycle (A→B→A) is unfreezable — each node's CID needs the other's first — so it must NOT
    // abort the whole order (that empties the entire library on one self-referential typo). Instead BREAK the back
    // edge: the cyclic nodes still enter the order but fail at freeze (each references a node that has not frozen —
    // FreezeNodeJson reports it) and are SKIPPED per-node, while every acyclic package orders and freezes normally.
    std::function<void(const std::string &)> Visit = [&](const std::string &Handle) {
        if (Visited.count(Handle)) return;
        if (OnStack.count(Handle)) { ++Broken; return; }   // back edge → break the cycle, don't recurse
        OnStack.insert(Handle);
        for (const std::string &Dep : IntraTreeDeps(WorkingTree.at(Handle), WorkingTree))
            Visit(Dep);
        OnStack.erase(Handle);
        Visited.insert(Handle);
        Order.push_back(Handle);   // post-order ⇒ deps before dependents
    };

    for (const auto &[Handle, Doc] : WorkingTree) { (void)Doc; Visit(Handle); }
    if (Broken)
        LogWarn("NodeGraph::TopoOrderForMint", std::to_string(Broken)
                + " cycle edge(s) broken — cyclic node(s) will be dropped at freeze; the rest is intact");
    return Order;
}


NodeIndex FreezeToIndex(const std::map<std::string, nlohmann::ordered_json> &WorkingTree,
                        const std::map<std::string, std::filesystem::path> &Dirs)
{
    const std::vector<std::string> Order = TopoOrderForMint(WorkingTree);

    NodeIndex Idx;
    std::map<std::string, std::string> HandleToCid;
    std::set<std::string> AuthoredCids;   // CIDs whose index slot came from a LOCAL (non-synthetic) handle
    int Skipped = 0;
    //A refused node is recorded where it lives, so validation can name it rather than only its container's dangling
    //ref. A handle-less node was gathered under "\x01<file>#<n>": that IS its file.
    const auto Refuse = [&](const std::string &Handle, const std::string &Why, bool TooLarge)
    {
        NodeIndex::Refused R;
        R.Why = Why;
        R.TooLarge = TooLarge;
        if (const auto D = Dirs.find(Handle); D != Dirs.end()) R.BundleDir = D->second;
        if (!Handle.empty() && Handle[0] == '\x01') R.File = Handle.substr(1, Handle.rfind('#') - 1);
        else R.Handle = Handle;
        Idx.RefusedNodes.push_back(std::move(R));
        ++Skipped;
    };
    // Freeze (resolve handles→CIDs), derive the CID — the hash of the canonical bytes, computed here: pure, local, the
    // same on every machine (Cid::OfNode) — and parse, level by level: a level's nodes link only lower levels, so they
    // run on every core at once against the CIDs the levels below settled. The outcomes are then taken in Order, one
    // by one, exactly as a sequential pass would.
    struct Frozen { std::string Cid, Err; bool TooLarge = false, Parsed = false; Node N; };
    std::vector<Frozen> Out(Order.size());
    const std::vector<int> Level = TopoLevels(WorkingTree, Order);
    std::vector<std::vector<std::size_t>> ByLevel;
    for (std::size_t I = 0; I < Order.size(); ++I)
    {
        if (ByLevel.size() <= static_cast<std::size_t>(Level[I])) ByLevel.resize(static_cast<std::size_t>(Level[I]) + 1);
        ByLevel[static_cast<std::size_t>(Level[I])].push_back(I);
    }
    for (const auto &Items : ByLevel)
    {
        Parallel::For(Items.size(), [&](std::size_t K) {
            Frozen &F = Out[Items[K]];
            const std::string &Handle = Order[Items[K]];
            std::string Dangling;
            const nlohmann::ordered_json J = FreezeNodeJson(WorkingTree.at(Handle), HandleToCid, &WorkingTree, &Dangling);
            if (!Dangling.empty()) { F.Err = "it references '" + Dangling + "', which did not freeze"; return; }
            const std::string Bytes = J.contains("GEN10") ? std::string() : Cid::Canonical(J);
            F.Cid = J.contains("GEN10") ? J["GEN10"].value("CID", std::string()) : Cid::OfBytes(Bytes, &F.Err);   // gen 10: its file's CID
            F.TooLarge = Bytes.size() > Cid::MaxNodeBytes;
            if (!F.Cid.empty()) F.Parsed = ManifestModel::ParseNode(J, {}, {}, F.N);
        });
        for (const std::size_t I : Items) if (!Out[I].Cid.empty()) HandleToCid[Order[I]] = Out[I].Cid;
    }
    for (std::size_t I = 0; I < Order.size(); ++I)
    {
        const std::string &Handle = Order[I];
        Frozen &F = Out[I];
        const std::string &Cid = F.Cid;
        if (Cid.empty())
        {
            // A per-node failure: SKIP this node, never abort the whole index — one bad node must not empty the
            // library. Validation names it, and its referrers' ref to a CID nothing holds.
            LogWarn("NodeGraph::FreezeToIndex", "skipping node '" + Handle + "': " + F.Err);
            Refuse(Handle, F.Err, F.TooLarge);
            continue;
        }
        if (!F.Parsed) { Refuse(Handle, "it is not a node", false); continue; }
        Node N = std::move(F.N);
        N.Cid = Cid;
        if (!Handle.empty() && (unsigned char)Handle[0] >= 0x20) N.Handle = Handle;   // the working tree's name for it
        const auto It = Dirs.find(Handle);
        if (It != Dirs.end()) N.BundleDir = It->second;   // on-disk content home → launch mounts from here
        // A handle-less node was gathered under "\x01<file>#<n>": that IS its file — the received-stub pruner needs it.
        if (!Handle.empty() && Handle[0] == '\x01')
            if (const size_t Hash = Handle.rfind('#'); Hash != std::string::npos) N.File = Handle.substr(1, Hash - 1);
        // Two copies of one node (same content ⇒ same CID) can both be present: a LOCAL authored/installed one and a
        // RECEIVED one inside a just-hydrated peer package's closure. They are byte-identical, but their BundleDir
        // differs and launch mounts/seeds from BundleDir — so the LOCAL copy must win regardless of topo order. A
        // received/synthetic-gathered node has a control-byte ('\x01') handle; an authored/local one does not.
        //A node has one home: a second folder holding it is recorded for the validator, never a second source.
        const bool Authored = !Handle.empty() && (unsigned char)Handle[0] >= 0x20;
        const auto Ex = Idx.Nodes.find(Cid);
        if (Ex == Idx.Nodes.end()) { Idx.Nodes.emplace(Cid, std::move(N)); if (Authored) AuthoredCids.insert(Cid); continue; }
        std::filesystem::path Other = N.BundleDir;
        if (Authored && !AuthoredCids.count(Cid))   // replace a received entry with the authored one (once)
        { std::swap(Other, Ex->second.BundleDir); Ex->second = std::move(N); AuthoredCids.insert(Cid); }
        // else: keep first-seen (existing authored, or both received)
        if (Other != Ex->second.BundleDir)
        {
            auto &D = Idx.Duplicates[Cid];
            if (std::find(D.begin(), D.end(), Other) == D.end()) D.push_back(Other);
        }
    }
    if (Skipped) LogWarn("NodeGraph::FreezeToIndex", "skipped " + std::to_string(Skipped)
                         + " node(s) the index refused (validation names each) — the rest of the library is intact");
    ManifestModel::DeriveFacts(Idx);
    return Idx;
}


} // namespace NodeGraph
