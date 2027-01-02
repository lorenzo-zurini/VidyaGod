#ifndef BUILD_COMMIT_H
#define BUILD_COMMIT_H

#include "source.h"
#include <map>
#include <cstdint>
#include <set>
#include <memory>
#include <functional>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// A commit (spec 29, section 4): the only write the builder makes. One node, and the unit that makes the CIDs it
// names that no storage makes yet, written so that a reader never sees one without the other: the unit is renamed into
// place first, then the node, then the store learns what they made.
//
// This first kind of commit takes a folder and makes it one node that lists every file (its state, whole). Commits of
// a child (TAKE the parent, FILES the diff), of containers decoded, and of deltas come with the next milestones.
// ---------------------------------------------------------------------------

namespace Build
{

class Table;
class Source;

struct CommitResult
{
    std::string Node, Unit;        // the files written (Unit "" when the commit needed no storage)
    std::string NodeCid;           // the node's CID (its canonical bytes')
    uint64_t Files = 0, Bytes = 0; // what the folder holds
    uint64_t NewFiles = 0, NewBytes = 0, UnitBytes = 0;   // what the unit had to make, and its size on disk
    uint64_t Listed = 0;           // FILES entries the node lists (all of them, or the diff from its parent)
    uint64_t Patched = 0;          // new files stored as a zpatch over their parent's version
    uint64_t SidesElsewhere = 0;   // side inputs taken from another version of the package (stored here, unlisted)
    uint64_t ReusedDecodes = 0;    // containers not decoded again: the source held them decoded by the same plugin version
    uint64_t ProvenDecodes = 0;    // containers decoded here and made again by their plugin's encoder, their bytes held to their CID (every decode kept that was not reused)
    size_t Rejoined = 0;          // containers read in place made of their members instead: one of them was decoded
    uint64_t KnownByRecipe = 0;    // files not read at all: the store knew their source recipe's CID
    uint64_t BaseMade = 0;         // its base's bytes made again from the package, where the flat cache did not have them
    uint64_t IndexBytes = 0;       // its anchor's index, as large as the version's listing
    std::map<std::string, uint64_t> Vain;   // bytes decoders wrote that were not wanted, by decoder (Arena::InVain)
    uint64_t ScratchPeak = 0;      // the most of the builder's disk its arena held at once
    uint64_t ScratchHeld = 0;      // what it held once only what is stored was left in it
    uint64_t ScratchBytes = 0;     // what the build wrote to the builder's disk beside the delta: its arena
    uint64_t Decoded = 0, Opened = 0, Members = 0;      // containers decoded (coded lines), read in place (open), members found
    uint64_t Refused = 0, Undecoded = 0;                // containers kept whole: a plugin refused it / no plugin reads it
    uint64_t SideMissing = 0;                           // containers kept whole: a side input no file of the build is (counted in Refused)
    uint64_t Probed = 0;                                // side providers the package made already, opened again for their members
    uint64_t JoinedSets = 0;                            // sets of volumes joined into one entry and decoded as one (an installer's slices, a RAR's volumes)
    std::vector<std::string> RefusedExamples, UndecodedExamples;
    // PLUGIN GAPS (USER 12-28: "remove the fallback ... consider such a case a plugin gap"): containers decoded with a
    // record that holds the original's bytes, its parse or its choices, because no encoder of the plugin makes the
    // container again. The plugin counts the kept bytes of its own record (record_kept); for a plugin version that
    // cannot, a record over 4 KiB and over 2% of the container by an encoding with such a fallback
    // (decoders.json fallback_encs) counts, and a large record of any other encoding is layout. Counted and named until the
    // plugins have no such fallback left (archives_1221/GAPS_1228.md).
    uint64_t InexactDecodes = 0, InexactRecordBytes = 0;
    std::vector<std::string> InexactExamples;
    double ListS = 0, HashS = 0, DecodeS = 0, BasesS = 0, StoreS = 0, NodeS = 0, TranslateS = 0, WriteS = 0;   // where the time went, by phase
    std::string State;             // the node's resolved state (StateId), when there is a store
    std::string AnchorNotWritten;  // why this version's anchor was not kept flat for its children ("": it was, or no cache)
    std::string MapNotWritten;     // why its tree carries no map (PLAN_REBUILD 4d; "": it does, or no store): its launch reads
                                   // its chain
    std::string AnchorMissing;     // the parent's CID, when it had a parent but its anchor was not in the flat cache
                                   // (its new items then stored without the anchor: the repack says so)
};

// The gen 10 address of a relative path: '%', '#' and ':' escaped as convert10.py and spec 25.1 escape them, a
// %variable% left whole.
std::string EncName(const std::string &Path);

struct Prepared;
struct HashMemo;

struct CommitOptions
{
    int Level = 19;                // zstd's for new bytes (USER 12-19: maximum; level 22 gains nothing at 8 MiB frames)
    std::string Parent;            // a node file of the package this build follows (needs the store)
    std::string CacheDir;          // the app's CID cache (<data root>/CACHE/cids): how a parent's bytes are read back
    unsigned MaxDepth = 8;         // a zpatch over a base this many patches deep is not made: the file is stored whole
    std::string FlatCache;         // an SSD folder keeping the new files a commit made, flat, by CID: the next build's
    std::set<std::string> KeepAnchors;     // node CIDs whose anchors stay in the flat cache whatever its size (a
                                           // repack: the nodes whose children are not built yet)
    // A side input a container's rule names that this version does not hold: asked of the package's other versions by its
    // path (a depot's bulk files beside the catalog another depot ships: BioShock, Metro 2033). True with the file's
    // CID, size and path as that version writes it; its bytes are then read from the source by CID and stored in this
    // version's delta as an entry no node lists, so the delta stays closed over its own base.
    std::function<bool(const std::string &Path, std::string *Cid, uint64_t *Size, std::string *RealPath, std::shared_ptr<Flat> *Bytes)> ElsewhereSide;
    bool ReuseDecodes = true;      // take a container's content and record from a source that holds them (Source::KnownDecode)
    bool WriteAnchor = true;       // false: no version follows this one in the run, so its anchor is not laid flat (a
                                   // child built later makes it from the package: the cache is only a saving)
    uint64_t FlatCacheBytes = 16ull << 30;   // bases are read from it, not made again (oldest dropped past this)
    unsigned FlatCacheGrace = 600; // seconds a file of the flat cache that no layout names is left alone: it may be
                                   // another build's, under way, whose layout is not there to be read yet
    unsigned Threads = 0;          // at most this many threads (0: the machine's, at most 16)
    // A node given whole (its file's bytes, written as they are): the commit makes its storage only. Every CID the node
    // names must then be made (by the package already, or by this unit); the source lists what it names. A repack.
    std::string NodeBytes;
    // A repack of a chain prepares the versions ahead on other threads while one is committed (Prepare, below): the
    // commit then takes what was prepared (Ready), and the versions in hand share the files they hash (Memo).
    std::shared_ptr<Prepared> Ready;
    HashMemo *Memo = nullptr;
    uint64_t MinFree = 0;          // refuse to start when the package's disk would have less free than this after the
                                   // commit's own bytes (the CLI sets 100 GB: the root SSD must never fill again)
};

// The first half of a commit, which needs nothing of the package nor of the versions before it: the source listed and
// every file hashed (one the store knows by its recipe is not read). Thread-safe beside other Prepares and a Commit on
// the same store. What a commit makes with it is, byte for byte, what it makes alone.
struct Prepared;
struct HashMemo;
std::shared_ptr<HashMemo> NewHashMemo();
// Scratch: where the version's arena goes when there is no flat cache (the flat cache when there is one: a version
// with children to come keeps its arena there, and a file is kept by a link only on its own file system).
std::shared_ptr<Prepared> Prepare(Source &Src, Table *Store, std::string *Error = nullptr, const CommitOptions &O = CommitOptions(),
                                  const std::string &Scratch = std::string());

// Folder's files as the node Label in the package folder Package: <Label>.json and <Label>.vgtz. Store (may be
// nullptr) is the content store: a CID it says this package makes already needs no line, and what this commit makes
// is recorded there, with the node's resolved state. With a Parent the node TAKEs it whole and lists only what differs
// (null for what is gone), and a changed file is stored as a zstd patch over the parent's version of it when that is
// smaller (its bytes read back from the package's own storage, CacheDir), so a new build costs what it changed. False
// (with *Error) and nothing written when anything fails.
// WHAT A COMMIT IS DOING NOW, for whoever watches a long one (26 December: a rebuild that sat on one thread for half an
// hour said nothing of where). Said by the commit's own thread at each step (a word that lasts: a string literal);
// read from any thread with how long it has been at it. Null: no commit under way.
void SetPhase(const char *What);
const char *PhaseNow(double *Seconds);
struct PhaseOwner { PhaseOwner(); ~PhaseOwner(); bool Mine; };   // the thread of a commit (the outermost one on it)

bool CommitFolder(const std::string &Folder, const std::string &Package, const std::string &Label, Table *Store,
                  CommitResult *Out, std::string *Error = nullptr, const CommitOptions &O = CommitOptions());

// The same commit from any source (spec 29, section 16): a folder, an archive, a mounted view of an old package. The
// node gets the source's facts after its FILES; everything else is as CommitFolder.
bool Commit(Source &Src, const std::string &Package, const std::string &Label, Table *Store,
            CommitResult *Out, std::string *Error = nullptr, const CommitOptions &O = CommitOptions());

} // namespace Build

#endif // BUILD_COMMIT_H
