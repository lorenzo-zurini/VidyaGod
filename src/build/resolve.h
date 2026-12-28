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
// under the node's CID ("nodestate:<cid>"); a chain of builds resolves in time proportional to what each build
// changed, never by composing the chain again.
//
// What the builder writes, one node taken whole and then the node's FILES, is resolved by that rule alone: the
// parent's state, then the FILES over it (later wins, null removes). Any other TAKE is composed by the engine's own
// fold (Fold::Resolve over the nodes as the engine's reader lowers them): which node's files come where is its
// answer, the history rule included (a node two of the taken nodes both carry is composed once, so the older copy
// never covers what a newer node made of it), and each node's files are then laid at the place the fold gave them, in
// its order. Resolved so: several nodes taken whole, the node's own state where its "." puts it, a node taken into a
// place, an address left out (false). Refused, not guessed: a condition (WHEN) or a part (INTO), which a launch
// decides; an address of a node taken on its own; a node taken at several places.
//
// REMOVALS are laid in their turn here, as the format means them and as a chain's map has them: a path one node
// removes and a later one gives again is there. A launch does not make them in their turn (it makes them after its
// whole mount, or keeps them inside a chain's map), so where a removal meets a file another node gives, what a launch
// shows may not be this state. NodeState does not look for that. Over a composition the proof does (D3::Prover says
// such a state is not worked out, and why), and DiffFromParent, where a state is used to write a node, asks the proof
// and refuses. Down a chain of single nodes nothing looks: see DiffFromParent.
// ---------------------------------------------------------------------------

namespace Build
{

namespace D3 { class Prover; }

// The state of the node in the file NodePath (its package folder holds the nodes it takes). False (with *Error) when
// it cannot be resolved yet. *Laid (when asked): the node, or a node down its chain of single whole TAKEs, takes other
// than one node whole, so that its state is a composition laid down here in the fold's order, with each removal in its
// turn: a launch may show other files where one of its removals meets a file another node gives (see REMOVALS above).
bool NodeState(Table &Store, const std::string &NodePath, StateRoot *Out, std::string *Error = nullptr, bool *Laid = nullptr);

// The state Base with Edits applied in path order: each (path, value) of a gen 10 FILES object, value null removing
// the path. Streams Base; holds nothing but Edits.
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
//     the proof of the node written could not hold its state, or would fail after hours of build;
//   - over such a parent, a listing that gives a path which a node below it removes, or which it would remove itself
//     (a file in a folder it removes): every launch lays that chain node by node and makes each removal after its
//     whole mount, so the file would be lost at launch though the state, the records and the proof have it.
// NOT refused: the same listing over a chain of single nodes. It is written as the format means it (a removal in its
// turn), and is right at launch where a map stands for the chain (the chain holds files only and the launch reaches it
// one way, its storage on the machine). Where a launch lays such a chain node by node (a node of it holds a line that is
// no file, the launch reaches into it twice, or its map cannot be opened), the file is lost today: a fault of the engine, written up in ENGINE_REMOVAL_ORDER.md and to
// be fixed there, not hidden here.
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
//     verdict on its state and a removed path given again, is DiffFromParent's, when the parent is there.
bool RepackParents(const std::vector<RepackNode> &Nodes, const std::map<std::string, std::string> &Links, bool DiffNodes,
                   std::vector<std::string> *Parent, std::string *Error = nullptr);

// What a commit knows of the paths a node and its chain remove, kept in the store as the node is made (a node of a
// chain of single nodes: the removals kept for the node it takes, and its own nulls), so that DiffFromParent asks them
// of the store and reads no node file again. A node it does not apply to, or whose parent's are not kept, is left to
// be worked out from the node files when asked.
void NoteRemovals(Table &Store, const std::string &NodeCid, const nlohmann::ordered_json &Node);

// A FILES value (gen 10, 25.1) as a state entry, and back.
bool EntryOfValue(const std::string &Path, const nlohmann::ordered_json &V, StateEntry *E);
nlohmann::ordered_json ValueOfEntry(const StateEntry &E);

} // namespace Build

#endif // BUILD_RESOLVE_H
