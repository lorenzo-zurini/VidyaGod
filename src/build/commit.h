#ifndef BUILD_COMMIT_H
#define BUILD_COMMIT_H

#include <cstdint>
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
    uint64_t KnownByRecipe = 0;    // files not read at all: the store knew their source recipe's CID
    uint64_t Decoded = 0, Opened = 0, Members = 0;      // containers decoded (coded lines), read in place (open), members found
    uint64_t Refused = 0, Undecoded = 0;                // containers kept whole: a plugin refused it / no plugin reads it
    uint64_t SideMissing = 0;                           // containers kept whole: a side input no file of the build is (counted in Refused)
    uint64_t Probed = 0;                                // side providers the package made already, opened again for their members
    std::vector<std::string> RefusedExamples, UndecodedExamples;
    double ListS = 0, HashS = 0, DecodeS = 0, BasesS = 0, StoreS = 0, WriteS = 0;   // where the time went, by phase
    std::string State;             // the node's resolved state (StateId), when there is a store
};

// The gen 10 address of a relative path: '%', '#' and ':' escaped as convert10.py and spec 25.1 escape them, a
// %variable% left whole.
std::string EncName(const std::string &Path);

struct CommitOptions
{
    int Level = 19;                // zstd's for new bytes (USER 12-19: maximum; level 22 gains nothing at 8 MiB frames)
    std::string Parent;            // a node file of the package this build follows (needs the store)
    std::string CacheDir;          // the app's CID cache (<data root>/CACHE/cids): how a parent's bytes are read back
    unsigned MaxDepth = 8;         // a zpatch over a base this many patches deep is not made: the file is stored whole
    std::string FlatCache;         // an SSD folder keeping the new files a commit made, flat, by CID: the next build's
    uint64_t FlatCacheBytes = 16ull << 30;   // bases are read from it, not made again (oldest dropped past this)
    unsigned Threads = 0;          // at most this many threads (0: the machine's, at most 16)
    uint64_t KeepCopies = 4ull << 30;   // scratch copies a source made, kept from hashing to storing, at most (the rest made again)
    // A node given whole (its file's bytes, written as they are): the commit makes its storage only. Every CID the node
    // names must then be made (by the package already, or by this unit); the source lists what it names. A repack.
    std::string NodeBytes;
    uint64_t MinFree = 0;          // refuse to start when the package's disk would have less free than this after the
                                   // commit's own bytes (the CLI sets 100 GB: the root SSD must never fill again)
};

// Folder's files as the node Label in the package folder Package: <Label>.json and <Label>.vgtz. Store (may be
// nullptr) is the content store: a CID it says this package makes already needs no line, and what this commit makes
// is recorded there, with the node's resolved state. With a Parent the node TAKEs it whole and lists only what differs
// (null for what is gone), and a changed file is stored as a zstd patch over the parent's version of it when that is
// smaller (its bytes read back from the package's own storage, CacheDir), so a new build costs what it changed. False
// (with *Error) and nothing written when anything fails.
bool CommitFolder(const std::string &Folder, const std::string &Package, const std::string &Label, Table *Store,
                  CommitResult *Out, std::string *Error = nullptr, const CommitOptions &O = CommitOptions());

// The same commit from any source (spec 29, section 16): a folder, an archive, a mounted view of an old package. The
// node gets the source's facts after its FILES; everything else is as CommitFolder.
bool Commit(Source &Src, const std::string &Package, const std::string &Label, Table *Store,
            CommitResult *Out, std::string *Error = nullptr, const CommitOptions &O = CommitOptions());

} // namespace Build

#endif // BUILD_COMMIT_H
