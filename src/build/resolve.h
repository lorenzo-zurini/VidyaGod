#ifndef BUILD_RESOLVE_H
#define BUILD_RESOLVE_H

#include "state.h"

#include <nlohmann/json.hpp>

#include <map>
#include <set>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// A node's resolved state (spec 29, section 5): its files after TAKE and its own FILES, as a state tree.
//
// Resolving is a pure function of the node's bytes and of the nodes it takes, so it is done once and kept in the store
// under the node's CID (NodeStateKey); a chain of builds resolves in time proportional to what each build changed,
// never by composing the chain again.
//
// What the builder writes, one node taken whole and then the node's FILES, is resolved by that rule alone: the
// parent's state, then the FILES over it (later wins, null removes). Any other TAKE is composed by the engine's own
// fold (Fold::Resolve over the nodes as the engine's reader lowers them): which node's files come where is its
// answer, the history rule included (a node two of the taken nodes both carry is composed once, so the older copy
// never covers what a newer node made of it), and each node's files are then laid at the place the fold gave them, in
// its order. Resolved so: several nodes taken whole, the node's own state where its "." puts it, a node taken into a
// place, an address left out (false). Refused, not guessed: a condition (WHEN) or a part (INTO), which a launch
// decides; an address of a node taken on its own; a node taken at several places.
// A composition that is resolved is the engine's whole fold of every node it reaches, laid in the fold's order. A state
// nothing asks for is never made: a commit of a node that takes several resolves nothing, and its composition is
// folded only when a node is built on it or its state is asked for.
//
// REMOVALS are laid in their turn, here as at launch: a null takes what the nodes before it gave at its path, and what
// its own node or a later one gives there is there. (A launch hides the path in every layer beneath the removal; a map
// that stands for a chain carries the chain's removals to what lies before it. NodeLower::ContentOps, Fold's MapLayers.)
// An edit whose op is Delete (a key with a '#') is such a removal too, made where the edits come, after its node's own
// files; one an option decides (a WHEN on the op) is an edit as any other, no entry of a state. What the node keeps for
// the user (KEEP) changes none of it: the user's copy lies above the package's layers.
// Refused, since a launch would show other files than any state says: a file one edit deletes and another edits; a
// file listed as null and edited whose first edit does not write it whole (an Overwrite no option decides).
// ---------------------------------------------------------------------------

namespace Build
{

namespace D3 { class Prover; }

// The state of the node in the file NodePath (its package folder holds the nodes it takes). False (with *Error) when
// it cannot be resolved yet.
bool NodeState(Table &Store, const std::string &NodePath, StateRoot *Out, std::string *Error = nullptr);

// The store's key for a node's state, by the node's CID. Named anew whenever what a state means changes ("nodestate2:"
// since an edit's Delete became a removal, 29 December 2026), so that what an older builder left in a store is never
// taken for a state of this one.
Key NodeStateKey(const std::string &NodeCid);

// The state Base with Edits applied in path order: each (path, value) of a gen 10 FILES object, value null removing
// the path, and the files its edits delete removed after them. Streams Base; holds nothing but Edits. With *Error for
// a value that is no entry, and for edits the builder does not resolve (above).
StateRoot ApplyFiles(Table &Store, const StateRoot *Base, const nlohmann::ordered_json &Files, std::string *Error = nullptr);

// The FILES object that takes Parent to Child: every path added or changed with its value, every path removed as null.
nlohmann::ordered_json FilesDiff(const Table &Store, const StateRoot &Parent, const StateRoot &Child);

// A node that lists its files whole (Files), as what it changes of a parent instead: the parent's CID to TAKE, and the
// FILES that take the parent's state to the listing's (what is added or changed, null for what is gone; in the order a
// commit writes them), proven to give the listing back. What `build10 repack --diff-nodes` writes.
// Refused, with *Error naming the parent and why:
//   - a parent whose state the builder does not resolve (NodeState's refusal: the node and the shape);
//   - a parent whose chain comes to a node that takes other than one node whole, when the proof (D3::Prover::State,
//     which shares no code with the builder) does not work its state out, or works out another than the builder's:
//     the proof of the node written could not hold its state, or would fail after hours of build.
// A listing that gives a path which a node below removed, or a file in a folder the node itself removes, is written as
// any other: the removal is made in its turn, and the file is there, in the state, in the records and at launch.
// Kept: a prover the caller keeps for its run (one thread's: never the proof thread's own), so that a chain of nodes
// written one after the other over a composition works each parent out from the one before; null: one made here.
bool DiffFromParent(Table &Store, const std::string &ParentFile, const nlohmann::ordered_json &Files, std::string *ParentCid,
                    nlohmann::ordered_json *Diff, std::string *Error = nullptr, D3::Prover *Kept = nullptr);
// The same for a listing already made a state (a commit of a folder over a parent: the folder's state).
bool DiffFromParent(Table &Store, const std::string &ParentFile, const StateRoot &Mine, std::string *ParentCid,
                    nlohmann::ordered_json *Diff, std::string *Error = nullptr, D3::Prover *Kept = nullptr);

// A node of a package as a repack sees it: its file's name without its ending, its CID, the package's nodes it names
// anywhere (as keys), the node itself but for its FILES (no shape hangs on them), and whether it lists files.
struct RepackNode { std::string Stem, Cid; std::set<std::string> Takes; nlohmann::ordered_json Node; bool Lists = false; };
// Each node's parent in a repack, what its delta is over (*Parent: by the node's place, the parent's stem; "" none):
// the parent a link gives it (Links: a node's stem -> its parent's, `build10 repack --parents`; a link to a node that
// is not of the package, or to the node itself, is none), else the one node of the package it names.
// False with *Error, before anything is built:
//   - for a link whose child has a TAKE that does not take the linked parent whole: its delta would be over a node it
//     does not take, which its proof refuses. (A child with no TAKE is given one by --diff-nodes; a child whose TAKE
//     takes the parent whole, among others, keeps it.)
//   - with DiffNodes, for a node that will be written as a diff from a parent whose state is certain not to resolve,
//     as the node files alone say: a node its composition reaches is not in the package's folder, or holds a
//     condition (WHEN), is a part (INTO), takes an address of a node on its own, or a node at several places (the
//     refusals NodeState makes for a shape, by the same rule). What only the written parent can say, the proof's
//     verdict on its state, is DiffFromParent's, when the parent is there.
bool RepackParents(const std::vector<RepackNode> &Nodes, const std::map<std::string, std::string> &Links, bool DiffNodes,
                   std::vector<std::string> *Parent, std::string *Error = nullptr);

// A FILES value (gen 10, 25.1) as a state entry, and back.
bool EntryOfValue(const std::string &Path, const nlohmann::ordered_json &V, StateEntry *E);
nlohmann::ordered_json ValueOfEntry(const StateEntry &E);

} // namespace Build

#endif // BUILD_RESOLVE_H
