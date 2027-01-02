#ifndef BUILD_PLAN_H
#define BUILD_PLAN_H

#include "anchor.h"
#include "commit.h"
#include "hasher.h"
#include "source.h"
#include "unit.h"
#include "vgdelta.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// ---------------------------------------------------------------------------
// THE PLAN of a commit: this version's anchor, entry by entry, and how each entry is made. Every step of a commit
// reads and fills this one table; the record and the node's anchor index are written straight from it.
//
//   Prepare          the source listed, every file hashed                                  (prepare.cpp)
//   OpenBase         the parent's anchor index and its flat anchor                         (base.cpp)
//   DecodeContainers each container a plugin reads becomes parts of its own                (containers.cpp)
//   Resolve          how each part is made, decided once, by address                       (plan.cpp)
//   StoreNew         the parts to store laid end to end and matched over the base          (stream.cpp)
//   MakeNode         the node, given whole or built from the source                        (nodefile.cpp)
//   WriteRecord      the delta's record and the node's anchor index, in one pass           (record.cpp)
//   Commit           the steps in order, then the files and the store                      (commit.cpp)
//
// A part is known by its ADDRESS from the moment it is found; what makes it names other parts by their number in the
// table, never by a CID to be looked up again. (The builder used to write every part as a line of text keyed by CID and
// then translate the lines back into addresses: every table held twice over, and a family of repairs for the cases
// where a CID had more than one address.)
// ---------------------------------------------------------------------------

namespace Build
{

class Table;

constexpr uint32_t NoPart = 0xFFFFFFFFu;

// Bytes [A, B) of something.
struct Piece
{
    enum Kind : uint8_t
    {
        New,       // of this delta's new bytes
        Zero,      // B - A zero bytes
        Flat,      // of the base's flat anchor (turned into its entries when the record is written)
        Base,      // of the base's entry number Of
        Own        // of this version's part number Of
    };
    Kind K = New;
    uint32_t Of = 0;
    uint64_t A = 0, B = 0;
};

struct Part
{
    std::string Addr;              // its path, or <container's address>#<ENC>:<member>, …#<ENC>, …#gap, …#rec
    std::string Cid;
    uint64_t Size = 0;
    uint32_t Up = NoPart;          // the part it was found in (a member: its container; a content, a gap, a record: theirs)
    uint32_t Child = NoPart, Next = NoPart;   // the parts found in it, newest first
    uint32_t TopLen = 0;           // how much of Addr is its file's path (all of it: a file of the source)
    uint8_t Depth = 0;

    enum Kind : uint8_t { File, Member, Content, Gap, Rec, Side, Mirror };
    Kind What = File;

    // How it is made. Found: nothing decided yet (Resolve decides). The first three are decided where the part is found;
    // the rest by Resolve.
    enum Way : uint8_t
    {
        Found,
        Ranges,    // ranges of the container it is a member of, which stays a file (Pieces: Own)
        Joined,    // its parts end to end: a content of its members and the bytes between them (Pieces: Own)
        Closed,    // a plugin closes it from its content, its record and its side inputs (Ref: Plan::Closings)
        Stored,    // its bytes go into the version's stream (Pieces: what the matcher made of them)
        Copy,      // the same bytes as another part of this version (Ref: the part)
        FromBase,  // the base holds these bytes at another address (Ref: the base's entry)
        Stays      // the base holds these bytes at this address: no entry at all (Ref: the base's entry)
    };
    Way How = Found;
    bool Provider = false;         // holds side inputs (decoders.json side_providers), or is inside one
    bool Probe = false;            // inside a provider the package made already: looked at, kept only if used as a side input
    bool Dropped = false;          // no entry of the anchor (a probe nothing used; a second member of the same name and bytes)
    bool Laid = false;             // its bytes are in the flat anchor
    uint32_t P0 = 0, Pn = 0;       // its pieces, in Plan::Pieces
    uint32_t R0 = 0, Rn = 0;       // (a member found as ranges of its container) those ranges, whatever it became since
    uint32_t Ref = NoPart;

    std::shared_ptr<Flat> Bytes;   // its bytes, when at hand
    const SourceEntry *S = nullptr;   // a file of the source (its bytes read again when not kept)
};

struct Closing
{
    std::string Enc;
    uint32_t Version = 0;
    std::vector<uint32_t> Args;    // the parts the plugin reads: the content, the record, then its side inputs
};

struct Plan
{
    std::deque<Part> Parts;        // (a deque: a part never moves once found, so the steps may hold on to one)
    std::vector<Piece> Pieces;
    std::vector<Closing> Closings;
    std::vector<uint32_t> Order;   // (after Resolve) the anchor's parts in address order

    // ---- while containers are decoded
    std::map<std::string, uint32_t> ByLower;                             // a part by its address, any case (the first found wins)
    std::unordered_map<std::string, std::vector<uint32_t>> MembersOf;    // "<container address>#<ENC>" -> its members
    struct Open { uint32_t K; std::string Enc; std::shared_ptr<Flat> Bytes; bool Coded = false; };   // (Coded: counted as decoded, its content being itself)
    std::vector<Open> Opens;                                             // containers read in place
    std::unordered_set<std::string> SideUsed;                            // CIDs some container reads as a side input
    std::vector<std::shared_ptr<Flat>> Held;                             // bytes the parts' windows look into

    uint32_t Add(Part &&P, uint32_t Up);
    void SetPieces(uint32_t I, const std::vector<Piece> &Ps);
};

// ---- scratch on the builder's disk (scratch.cpp) -------------------------------------------------------------------
// The version's arena: every byte its build makes that is as big as the data it reads (a file read out of old storage,
// a container's decoded content, the bytes between its members) is written once, into a few sparse files on the
// builder's disk ("lanes"), each mapped once: a buffer is a stretch of that mapping, so its pages are the file's.
// Nothing is copied out of it again; a version with children to come keeps its lanes for their matcher (Keep).
class Arena
{
public:
    static constexpr uint64_t LaneCap = 1ull << 38;          // (address space and a sparse file's size, not bytes used)
    static constexpr unsigned MaxLanes = 64;
    // (the lanes are made in Dir when first used. Floor: bytes of Dir's disk that stay free: past that the arena gives
    // nothing more, and the commit ends saying so. What it gives is the disk's already: a lane's blocks are asked of
    // the file system, 16 MiB at a time, before a byte of them is handed out, so a disk that has no more says so then.
    // A mapped file written past what the disk holds does not fail a call: it kills the process.)
    explicit Arena(const std::string &Dir, uint64_t Floor = 1ull << 30);
    ~Arena();
    Arena(const Arena &) = delete;
    unsigned char *Take(uint64_t N);                         // N bytes, never moved, never given twice; null: no room
    struct Lane;
    // Bytes of a length not known ahead (what a plugin decodes), written as they come, one stretch when finished.
    class Writer
    {
    public:
        ~Writer();
        bool Write(const void *P, size_t N);
        std::shared_ptr<Flat> Finish();                      // null when the arena refused them
        uint64_t Written() const { return N; }
    private:
        friend class Arena;
        Writer() = default;
        Arena *A = nullptr;
        Lane *L = nullptr;
        uint64_t At0 = 0, N = 0;
        bool Bad = false, Done = false;
    };
    // N writers at once (a plugin writes a content and a record together), each with a lane of its own until it goes.
    // False: no room.
    bool Open(std::unique_ptr<Writer> *W, unsigned N);
    // Bytes given out that are not wanted again: their whole pages go back to the disk now (the stretch stays given:
    // nothing else is put there, and what is read of it after is not what was written).
    void Release(const unsigned char *P, uint64_t N);
    void KeepOnly(const std::vector<std::pair<const unsigned char *, uint64_t>> &Live);   // every other byte given back
    // Bytes a decoder wrote and that were then not wanted (it refused the file part way, or its rebuild was other bytes):
    // counted by the decoder, for the version's report. They wore the disk as much as any.
    void InVain(const std::string &What, uint64_t N);
    std::map<std::string, uint64_t> Vain() const;
    uint64_t OnDisk() const;                                 // what it holds of the disk now
    // Where a pointer into the arena lies: its lane and its place there. False: not this arena's.
    bool Where(const unsigned char *P, unsigned *Lane, uint64_t *Off) const;
    uint64_t Used(unsigned Lane) const;                      // bytes given out of a lane (its file's length when kept)
    uint64_t Used() const;
    // A lane kept as the file To (replaced): cut to what was used, the stretches outside Live ((at, length), in order)
    // given back to the disk. Nothing more is taken from it.
    bool Keep(unsigned Lane, const std::string &To, const std::vector<std::pair<uint64_t, uint64_t>> &Live, std::string *Error);
private:
    Lane *Get(unsigned I);
    bool Reserve(Lane *L, uint64_t End);                     // (the lane's blocks up to End are the disk's; false: no room)
    std::string Dir;
    uint64_t Floor = 0;
    std::atomic<bool> Full{ false };
    mutable std::mutex Vm;
    std::map<std::string, uint64_t> Vn;                      // (Vm)
    std::mutex Mk, Fm;                                       // (Fm: which lanes have a writer)
    std::condition_variable Fc;
    std::atomic<Lane *> Ls[MaxLanes] = {};
    std::atomic<unsigned> Count{ 0 };
};
// A scratch file made plain: no copy-on-write, no compression (asked of an empty file; best effort).
void PlainScratch(int Fd);
// Bytes gathered from stretches of mapped files: only noted as they come, and written once, to the scratch.
class Gather
{
public:
    explicit Gather(Arena &A) : Ar(A) {}
    uint64_t Size() const { return N; }
    void Append(const unsigned char *P, uint64_t K) { if (K) { Spans.emplace_back(P, K); N += K; } }
    std::shared_ptr<Flat> Finish();                          // null when the scratch refused them
private:
    Arena &Ar;
    std::vector<std::pair<const unsigned char *, uint64_t>> Spans;
    uint64_t N = 0;
};

// ---- prepare.cpp ---------------------------------------------------------------------------------------------------
struct Entry
{
    SourceEntry S;                 // as the source lists it
    Hashed H;
    std::string Recipe;            // how the source makes it, when it said and the file was read (to remember)
    std::shared_ptr<Flat> Bytes;   // its bytes as read to hash them, kept for the steps after
    bool Maybe = false;            // hashed though it has a recipe: by the time it is committed the store may know it
};
struct Prepared
{
    std::shared_ptr<Arena> Scratch;                          // the version's arena (before E: the entries' bytes look into it)
    std::vector<Entry> E;
    double ListS = 0, HashS = 0;
    uint64_t Known = 0;
};
// What the store knows a recipe makes: its CID and piece digests, checked against each other. False: not known.
bool KnownByRecipe(const Table &Store, const std::string &Recipe, uint64_t Size, Hashed *H);
void Forget(HashMemo &M, const std::vector<Entry> &E);

// ---- base.cpp ------------------------------------------------------------------------------------------------------
// A FLAT ANCHOR is never a file of its own (26 December): it is its laid entries' bytes, in the anchor's order, each
// where the build of the version that stored it left it on the builder's disk: in that version's kept lanes, files of
// the flat cache named "bytes-<node CID>.<lane>". A node's LAYOUT ("anchor-<node CID>.lay", beside its index) says, for
// each laid entry, which file and where. A child's layout is written from its parent's and its own arena, and no byte
// is copied. (The flat anchor was one file per version, the parent's copied whole into every child's.)
// Beside each entry's bytes, the hashes of its windows (vgdelta::kWindow bytes each, counted from its start), as the
// matcher made them when the entry was stored: a child's matcher takes them as they are, and reads the anchor's bytes
// only where a window of the child's hashes to one of them. (A version used to read its whole base to index it.)
struct Layout
{
    static constexpr uint32_t None = 0xFFFFFFFFu;
    // The boot of the machine that wrote it (BootId). The files it names are kept as they are, not forced to the disk:
    // while the machine has not started again since, what they hold is what was written, on the disk or not. After
    // that, a file of the right length may hold pages that never reached the disk; a layout of another boot is then no
    // layout, and the base is made again from the package. (Never trusted on its length alone: a child matched
    // against such pages would copy from bytes its parent does not have.)
    std::string Boot;
    struct Place
    {
        uint32_t File = 0;         // its bytes: a file (a number in Files) and where in it
        uint64_t At = 0;
        uint32_t HashFile = None;  // its windows' hashes, 8 bytes each (None: not kept; the matcher works them out)
        uint64_t HashAt = 0;
        bool operator==(const Place &O) const { return File == O.File && At == O.At && HashFile == O.HashFile && HashAt == O.HashAt; }
    };
    std::vector<std::pair<std::string, uint64_t>> Files;     // a file of the flat cache by its name, and its length
    std::vector<Place> At;                                   // the K-th laid entry
};
bool WriteLayout(const std::string &Path, const Layout &L, std::string *Error);
// (FilesOnly: the files it names and no more)
bool ReadLayout(const std::string &Path, Layout *L, bool FilesOnly = false);
struct BaseOf
{
    std::shared_ptr<Anchor> Ix;    // the parent's anchor index (null: a root)
    bool HasFlat = false;          // its flat anchor is at hand (false: over the bound, or a root)
    Layout Lay;                    // ... its layout
    std::vector<std::shared_ptr<Flat>> Maps;   // ... and its files, mapped
    std::map<std::string, std::pair<uint8_t, std::string>> Kinds;   // the parent's folders (1) and links (2, its target)
    std::vector<std::string> MadeHere;   // files this commit made in the flat cache to have its base (gone again if the commit fails)
    std::string Id, Pc;            // the parent's anchor id and its node's CID (OpenBase; OpenFlat reads them)
    bool Holds(const std::string &Cid) const { return Ix && Ix->FindCid(Cid) != Anchor::None; }
    uint64_t FlatN() const { return HasFlat && Ix ? Ix->FlatSize() : 0; }
    std::vector<vgdelta::Span> Spans() const;                // the flat anchor: the laid entries' bytes, in order
};
// This start of the machine, as the kernel names it ("": not told; a layout then never outlives the process's trust).
std::string BootId();
// What a node's anchor is kept under, in the flat cache and in the store: its CID and its delta's own mark (its
// record's checksum and the file's length), so that the anchor of another build of the same node, a package repacked
// by other plugins, is never taken for this one's. "": the node's delta is not beside it, or does not read.
std::string AnchorId(const std::string &NodeCid, const std::string &NodeFile);
// The parent (a node file of the package): its index from the flat cache or the store, its flat anchor from the cache
// or made again from the package through the reader. Parent "": a root, nothing to open.
bool OpenBase(const std::string &Parent, const std::string &Package, const std::string &Work, Table *Store, const CommitOptions &O,
              BaseOf *Out, CommitResult &R, std::string *Error);
// Its flat anchor, when the commit comes to match over it (base.cpp). Need: what the commit will still write.
bool OpenFlat(const std::string &Package, const std::string &Work, const CommitOptions &O, uint64_t Need, BaseOf *Out,
              CommitResult &R, std::string *Error);
// Where the builder keeps a node's records for its children, in its store (this package's, by its folder).
std::string PackageKey(const std::string &Package, const char *Kind, const std::string &Id);

// ---- containers.cpp ------------------------------------------------------------------------------------------------
bool DecodeContainers(Plan &P, Source &Src, const BaseOf &Base, const CommitOptions &O, Arena &Scratch,
                      CommitResult &R, std::string *Error);

// ---- plan.cpp ------------------------------------------------------------------------------------------------------
// Addressed: the source names its files by their gen 10 addresses already (a node given whole).
bool Resolve(Plan &P, const BaseOf &Base, bool Addressed, CommitResult &R, std::string *Error);
// Every ring among the parts of P.Order cut where a copy is on it (that copy is stored instead), in one walk. False
// (*Why): a ring with no copy on it. Resolve's; its own name for its test.
bool CutRings(Plan &P, std::string *Why);

// ---- stream.cpp ----------------------------------------------------------------------------------------------------
struct Stream
{
    std::vector<uint32_t> Parts;   // the stored parts, in address order
    std::vector<uint64_t> At;      // where each starts in the stream (one more: its end)
    std::vector<vgdelta::Span> Bytes;   // each part's bytes, in the version's arena
    std::vector<uint64_t *> Hashes;     // ... and its windows' hashes there, as the matcher made them (null: shorter than a window)
    std::vector<vgdelta::Span> New;     // the delta's new bytes, in order: stretches of the parts' bytes
    uint64_t NewN = 0;             // ... how many
};
bool StoreNew(Plan &P, Source &Src, const BaseOf &Base, const CommitOptions &O, Arena &Scratch, Stream *S,
              CommitResult &R, std::string *Error);

// ---- nodefile.cpp --------------------------------------------------------------------------------------------------
struct NodeOf
{
    std::string Bytes, Cid;        // the node's file, and its CID. Until the record's walk is done: the node without
                                   // the members of its containers, and no CID (FinishNode writes both)
    std::string File;              // (after FinishNode, when set) the node's bytes are this file, not Bytes: a node of
                                   // a million members is never held
    struct Listed { std::string Path, Cid; uint64_t Size = 0; };
    std::vector<Listed> Files;     // what it lists (FILES not null, each WHEN branch's too), by address
    std::vector<std::string> Gone; // the paths it removes (FILES null)
    bool WantState = false;        // its whole state is known (State follows): the record lists its folders and links
    bool Plain = false;            // the node and its whole chain hold nothing but LABEL, TAKE and FILES
    struct StateLine { std::string Path, Target; uint8_t Kind = 0; uint64_t Size = 0; };   // 0 file, 1 folder, 2 link
    std::vector<StateLine> State;
};
bool MakeNode(const Plan &P, const Prepared &Prep, Source &Src, const BaseOf &Base, const std::string &Package, const std::string &Label,
              Table *Store, const CommitOptions &O, NodeOf *Out, CommitResult &R, std::string *Error);

// ---- record.cpp ----------------------------------------------------------------------------------------------------
// The delta's record (its text, a file in Work: *Text) and the node's anchor index (Index, finished here), from the plan
// and the base in one pass in address order. Kinds: this node's folders and links, for its children.
// Laid: where each laid entry of the node's anchor has its bytes, in the anchor's order: an entry of the parent's flat
// anchor (its number among the parent's laid), or a part of the version's stream (its number there).
struct LaidAt { bool Own = false; uint64_t K = 0; };
// MaxPieces: the most pieces an entry may be made of (what a reader takes; another number only to try the refusal).
// Which removals of a record a node lists as a member gone (null): a member whose container stays. One under a file or
// a member that is gone itself goes without saying (and is not listed). Removals are given in the record's order (by
// path); what was removed stays in mind until the walk is past everything under it.
struct GoneWalk
{
    std::vector<std::string> Above;
    bool Lists(std::string_view Addr)
    {
        while (!Above.empty())
        {
            const std::string &G = Above.back();
            if (Addr.size() > G.size() && Addr.compare(0, G.size(), G) == 0 && Addr[G.size()] == '#') return false;   // (under it)
            if (Addr.compare(0, G.size(), G) == 0 && Addr.size() > G.size() && Addr[G.size()] < '#') break;          // (a name that sorts before what is under it)
            Above.pop_back();                                                                                         // (past it)
        }
        Above.emplace_back(Addr);
        return Node10IsMember(Addr);
    }
    static bool Node10IsMember(std::string_view Addr);
};
// A file put at Path whole or not at all, from a file of the builder's own.
bool CopyFileAtomic(const std::string &From, const std::string &Path, std::string *Error);

// The node's members are what the walk finds (a member the base does not have as it is, or has and the node does not):
// they are written to a list in Work in address order, FinishNode writes the node with them and gives its CID, and only
// then is the record's head written (USER 31 December 2026: members are listed in the node, not in the record).
// The node with the members of its containers, from the node without them (Node->Bytes) and the list the record's walk
// wrote (a line each: address, size, CID; or address, "-": gone). Node->File, Node->Cid.
bool FinishNode(NodeOf *Node, const std::string &Members, const std::string &Work, std::string *Error);
bool WriteRecord(const Plan &P, const BaseOf &Base, NodeOf &Node, const Stream &S, const std::string &Work, std::string *Text,
                 AnchorWriter &Index, std::map<std::string, std::pair<uint8_t, std::string>> *Kinds, std::vector<LaidAt> *Laid,
                 CommitResult &R, std::string *Error, uint64_t MaxPieces = 0);

} // namespace Build

#endif // BUILD_PLAN_H
