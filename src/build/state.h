#ifndef BUILD_STATE_H
#define BUILD_STATE_H

#include "store.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// A node's state (spec 29, section 5): every path it holds, as a content-addressed tree in the content store.
//
// The tree is a Prolly tree: entries sorted by path, cut into chunks where a hash of the path says so (about one entry
// in 64, never past 64 KiB), each chunk stored under the hash of its bytes, and a level of chunks above naming the
// chunks below, up to one root. The cut depends only on the paths, so two states that differ in a few paths share
// every chunk but the few around them: a new build's state costs a handful of chunks, and comparing two states skips
// every chunk they share. Nothing is held in memory but one chunk per level.
// ---------------------------------------------------------------------------

namespace Build
{

struct StateEntry
{
    enum Kind : uint8_t { File = 0, Folder = 1, Link = 2 };
    std::string Path;              // the gen 10 address (EncName'd), the tree's key
    Kind K = File;
    uint64_t Size = 0;             // a file's
    std::string Cid;               // a file's
    std::string Mode;              // a file's ("" or e.g. "755")
    std::string Target;            // a link's
    bool operator==(const StateEntry &O) const { return Path == O.Path && K == O.K && Size == O.Size && Cid == O.Cid && Mode == O.Mode && Target == O.Target; }
};

// A state's root: the store key of its top chunk (an empty state has a fixed root too).
using StateRoot = Key;
std::string StateId(const StateRoot &R);              // "state:<hex>", for logs and the CLI
bool ParseStateId(const std::string &Id, StateRoot *R);

// Builds a state from entries given in strictly increasing path order.
class StateBuilder
{
public:
    explicit StateBuilder(Table &Store);
    // False (and the builder spent) when Path is not after the previous one.
    bool Add(const StateEntry &E);
    StateRoot Finish();
private:
    struct Level { std::string Bytes; uint32_t Entries = 0; std::string FirstKey; uint64_t Below = 0; };
    void Put(size_t L, const std::string &Key, const std::string &Value, uint64_t Below);
    std::string Seal(size_t L);
    Table &S;
    std::vector<Level> Levels;
    std::string Last;
    uint64_t N = 0;
    bool Bad = false;
};

class StateReader
{
public:
    StateReader(const Table &Store, const StateRoot &Root);
    bool Ok() const { return Good; }
    uint64_t Count() const { return Total; }
    bool Get(const std::string &Path, StateEntry *Out) const;
    // Every entry in path order; F returns false to stop.
    void ForEach(const std::function<bool(const StateEntry &)> &F) const;
    // The entries whose path starts with Prefix, in order (a folder's subtree: Prefix "dir/").
    void ForEachFrom(const std::string &Prefix, const std::function<bool(const StateEntry &)> &F) const;
    // The leaf chunks in order: their store keys (Diff skips the ones two states share).
    std::vector<Key> Leaves() const;
private:
    const Table &S;
    StateRoot Root;
    bool Good = false;
    uint64_t Total = 0;
};

// What changed from A to B, in path order: F(old, new) with old null for an added path and new null for a removed
// one. Leaf chunks both states share are skipped whole without being read.
void Diff(const Table &Store, const StateRoot &A, const StateRoot &B,
          const std::function<void(const StateEntry *Old, const StateEntry *New)> &F);

} // namespace Build

#endif // BUILD_STATE_H
