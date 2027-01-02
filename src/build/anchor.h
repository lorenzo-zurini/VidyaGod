#ifndef BUILD_ANCHOR_H
#define BUILD_ANCHOR_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// A node's ANCHOR INDEX (SPEC_DELTA3, section 9): every addressable entry of the node's anchor, in address order: a
// file, a container's content ("<file>#<ENC>"), its record ("…#rec"), the bytes between its members ("…#gap"), a member
// ("<file>#<ENC>:<member>"). It is the one thing the builder keeps per node, for its children's builds: a child's commit
// asks it what the parent holds at an address, where the parent holds a CID, and which entry a place of the parent's
// flat anchor falls in.
//
// THE FLAT ANCHOR is the bytes a version's deltas are matched over: the laid entries end to end, in address order. An
// entry is laid when its bytes were stored for it (a new file, a member, the bytes between members), in the version
// that stored it and in every version that still has it; an entry made of other entries (a copy, a content joined from
// its members, a container a plugin closes, a range of a container) is not: its bytes are laid where they were stored.
//
// The index is a file on the builder's disk, mapped: a version of two million members costs no memory to open, and a
// child's index is written in one pass over its parent's and the version's own entries, both in address order. (It was
// a std::map of strings parsed from text, copied whole for every version: half of a large commit's memory.)
// The content store keeps each node's index compressed; it could be made again from the package's deltas.
// ---------------------------------------------------------------------------

namespace Build
{

class Table;

class Anchor
{
public:
    static constexpr size_t None = ~size_t(0);
    struct Entry
    {
        std::string_view Addr, Cid;
        uint64_t Size = 0;
        bool Laid = false;         // its bytes are in the flat anchor (a member's are in its container's content)
        uint64_t FlatAt = 0;       // (laid) where
    };
    // Null with *Error: no such file, or one that is not an index (nothing it says is trusted: every offset is checked here).
    static std::shared_ptr<Anchor> Open(const std::string &Path, std::string *Error);
    ~Anchor();
    Anchor(const Anchor &) = delete;

    std::string_view Node() const { return NodeCid; }
    size_t Count() const { return N; }
    Entry At(size_t I) const;
    size_t Find(std::string_view Addr) const;                // None: the anchor has no such address
    size_t Lower(std::string_view Addr) const;               // the first entry at or after Addr (Count(): none)
    // The entries under an address's parts: [first, last) of those whose address starts with Addr + "#".
    std::pair<size_t, size_t> Under(std::string_view Addr) const;
    size_t FindCid(std::string_view Cid) const;              // the first address, in order, that holds it (None)
    uint64_t FlatSize() const { return Flat; }
    size_t LaidCount() const { return NLaid; }
    size_t Laid(size_t K) const { return LaidIx[K]; }        // the K-th laid entry (they are in address order)
    // The last laid entry that starts at or before a place of the flat anchor, as a number among the laid (None: none).
    size_t LaidBefore(uint64_t Off) const;

private:
    Anchor() = default;
    struct Rec;
    const unsigned char *Map = nullptr;
    size_t MapLen = 0;
    std::string NodeCid;
    size_t N = 0, NLaid = 0;
    uint64_t Flat = 0;
    const Rec *Recs = nullptr;
    const uint32_t *CidIx = nullptr, *LaidIx = nullptr;
    const char *Blob = nullptr;
    size_t BlobLen = 0;
    friend class AnchorWriter;
};

// An index written: its entries given in address order (strictly ascending), then Finish. Written
// where it stays, beside Path until it is whole; a writer let go without Finish leaves nothing.
class AnchorWriter
{
public:
    // Most: the most entries there can be (room is left for them: one more is refused).
    AnchorWriter(std::string Path, std::string Node, size_t Most);
    ~AnchorWriter();
    AnchorWriter(const AnchorWriter &) = delete;
    bool Add(std::string_view Addr, std::string_view Cid, uint64_t Size, bool Laid);
    // (the node's CID is known only once its members are: it is written with them, after the record's walk)
    void SetNode(std::string NodeCid) { Node = std::move(NodeCid); }
    bool Finish(std::string *Error);

private:
    std::string Path, Node, Last;
    void *Fe = nullptr, *Fb = nullptr;                     // (FILE *: the entries; their addresses and CIDs)
    size_t N = 0, NLaid = 0, Most = 0;
    uint64_t BlobStart = 0, BlobAt = 0, Flat = 0;
    bool Bad = false;
};

// The store's copy of a node's index (compressed), written from and to a file.
bool StoreAnchor(Table &Store, const std::string &NodeCid, const std::string &Path, std::string *Error);
bool FetchAnchor(const Table &Store, const std::string &NodeCid, const std::string &ToPath, std::string *Error);

// An index as text, a line an entry (`build10 delta index --text`; tests).
std::string AnchorText(const Anchor &X);

} // namespace Build

#endif // BUILD_ANCHOR_H
