#ifndef BUILD_RESOLVE_H
#define BUILD_RESOLVE_H

#include "state.h"

#include <nlohmann/json.hpp>

#include <string>

// ---------------------------------------------------------------------------
// A node's resolved state (spec 29, section 5): its files after TAKE and its own FILES, as a state tree.
//
// Resolving is a pure function of the node's bytes and the states of the nodes it takes, so it is done once and kept
// in the store under the node's CID ("nodestate:<cid>"); a chain of builds resolves in time proportional to what each
// build changed, never by composing the chain again. This first resolver knows what the builder writes: whole TAKEs
// of nodes in the same package folder, then the node's FILES (later wins, null removes). A node with a TAKE of an
// address, a condition (WHEN) or a part (INTO) is refused, not guessed.
// ---------------------------------------------------------------------------

namespace Build
{

// The state of the node in the file NodePath (its package folder holds the nodes it takes). False (with *Error) when
// it cannot be resolved yet.
bool NodeState(Table &Store, const std::string &NodePath, StateRoot *Out, std::string *Error = nullptr);

// The state Base with Edits applied in path order: each (path, value) of a gen 10 FILES object, value null removing
// the path. Streams Base; holds nothing but Edits.
StateRoot ApplyFiles(Table &Store, const StateRoot *Base, const nlohmann::ordered_json &Files, std::string *Error = nullptr);

// The FILES object that takes Parent to Child: every path added or changed with its value, every path removed as null.
nlohmann::ordered_json FilesDiff(const Table &Store, const StateRoot &Parent, const StateRoot &Child);

// A FILES value (gen 10, 25.1) as a state entry, and back.
bool EntryOfValue(const std::string &Path, const nlohmann::ordered_json &V, StateEntry *E);
nlohmann::ordered_json ValueOfEntry(const StateEntry &E);

} // namespace Build

#endif // BUILD_RESOLVE_H
