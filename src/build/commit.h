#ifndef BUILD_COMMIT_H
#define BUILD_COMMIT_H

#include <cstdint>
#include <string>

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

struct CommitResult
{
    std::string Node, Unit;        // the files written (Unit "" when the commit needed no storage)
    std::string NodeCid;           // the node's CID (its canonical bytes')
    uint64_t Files = 0, Bytes = 0; // what the folder holds
    uint64_t NewFiles = 0, NewBytes = 0, UnitBytes = 0;   // what the unit had to make, and its size on disk
    uint64_t Listed = 0;           // FILES entries the node lists (all of them, or the diff from its parent)
    std::string State;             // the node's resolved state (StateId), when there is a store
};

// The gen 10 address of a relative path: '%', '#' and ':' escaped as convert10.py and spec 25.1 escape them, a
// %variable% left whole.
std::string EncName(const std::string &Path);

// Folder's files as the node Label in the package folder Package: <Label>.json and <Label>.vgtz. Store (may be
// nullptr) is the content store: a CID it says is made already needs no line, and what this commit makes is recorded
// there, with the node's resolved state. Parent (a node file of the package, needs Store): the node TAKEs it whole
// and lists only what differs from it (null for what is gone), so a new build costs what it changed. Level: zstd's
// for new bytes. False (with *Error) and nothing written when anything fails.
bool CommitFolder(const std::string &Folder, const std::string &Package, const std::string &Label, Table *Store,
                  CommitResult *Out, std::string *Error = nullptr, int Level = 3, const std::string &Parent = std::string());

} // namespace Build

#endif // BUILD_COMMIT_H
