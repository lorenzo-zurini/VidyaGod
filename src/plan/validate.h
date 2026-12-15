#ifndef VALIDATE_H
#define VALIDATE_H

#include "manifestmodel.h"   // NodeIndex

#include <filesystem>
#include <set>
#include <string>
#include <functional>
#include <vector>

class Progress;   // progress.h

// Validate — what a library holds that would not work: the format's rules, each launchable as a launch would meet it,
// the shelf. Read-only, but for FixCaseConflicts, which rewrites the zips it is asked to.
namespace Validate
{

// Validate the node graph (generation 6): refs resolve, no cycles, one type key per layer, well-typed payloads,
// STORE zips, BinaryPatch shape, WHEN grammar and the phase rule, undefined %KEY%s, KEEP lint, a VARIANT presents a
// tiled entry, RECOMMENDED names a presented tile, and — per variant, over its resolved plan — no EDIT beneath a
// layer that replaces its file, and every DELTA sits on content. OnlyNodes scopes it (the rest of Idx is consulted).
// Pr (--progress): the phase "nodes", each node in scope counted as it is checked, named by its package.
void Nodes(const NodeIndex &Idx, std::vector<std::string> &Errors, std::vector<std::string> &Warnings,
           const std::set<std::string> *OnlyNodes = nullptr, Progress *Pr = nullptr);

// Gen 10 completeness (MetaPackageFormat 27.3): every file a package's gen 10 nodes list (under every condition) is made
// by its own storage or the storage of the packages of the nodes it takes from, through this machine's CID cache
// (CacheDir: <data root>/CACHE/cids; worked out where missing, so a first run reads every storage file once). An error
// per file nothing makes, at most 20 per package. OnlyNodes: only packages one of those nodes is in.
// Pr (--progress): the phase "completeness", each package counted when done; its bytes are those the CID cache read
// again or knew by their stamps and the recipes it checked (CidCache::Recipes, nested), its current item theirs.
void Completeness(const NodeIndex &Idx, const std::filesystem::path &CacheDir, std::vector<std::string> &Errors,
                  const std::set<std::string> *OnlyNodes = nullptr, Progress *Pr = nullptr);

// What `catalog validate --scope S` checks: a node id, its closure; a package (a UID one of its nodes presents, or its
// folder's name), its closure and EVERY node in its folder, named by a row or not (a node that does not lower presents
// no UID and is in no closure). Empty: S matched nothing.
std::set<std::string> ScopeOf(const NodeIndex &Idx, const std::string &S);

// The shelf's view of the tiles, which no single node shows: a tile no variant presents (its card has no row to
// launch; a graft's card is exempt, its rows are the versions it applies onto), and a tile whose presentation — its
// recommended variant's folded tile, docs/09 §9.3 — has no TITLE (the card is named by a CID). OnlyNodes: only tiles
// one of those nodes presents. Part of Nodes' warnings, and of --audit-packages.
std::vector<std::string> Shelf(const NodeIndex &Idx, const std::set<std::string> *OnlyNodes = nullptr);

// Resolves cross-layer case conflicts (the FindCrossLayerCaseCollisions errors) by canonicalizing the
// higher-priority layers' zip entries to the base layer's case (unpack→rename→repackage STORE, same
// structure; the base zip is never touched). Canonicalization always uses the full index (correct base-case
// resolution); ScopeDir, if given, restricts which zips are actually rewritten to those under that directory
// (so the Package Editor button fixes only the open bundle). Returns the number of zips rewritten; Log gets a
// human report. Used by --fix-case-conflicts and the Package Editor "Fix case conflicts" action.
// Step (if given) is told each zip before it is rewritten (its name, n of m, bytes of the zips before it of all of
// them): false stops there — the zips before it stay rewritten, none is left half done.
using FixStep = std::function<bool(const std::string &Zip, int Done, int Total, unsigned long long Bytes, unsigned long long TotalBytes)>;
int FixCaseConflicts(const NodeIndex &Idx, std::vector<std::string> &Log,
                     const std::filesystem::path *ScopeDir = nullptr, const FixStep &Step = {});

} // namespace Validate

#endif // VALIDATE_H
