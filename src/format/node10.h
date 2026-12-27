#ifndef NODE10_H
#define NODE10_H

#include <nlohmann/json.hpp>

#include <map>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Node10 — the generation 10 node (MetaPackageFormat 25): one ordered JSON state tree
//   {LABEL, VARIANT, COMMENT, SECTION, INTO, RECOMMENDED, TAKE, FILES, REG, VARS, ENV, DLL, KEEP, EXEC, WHEN, NOTES}
// whose identity is the content CID of its bytes as written (key order kept, nothing sorted).
//
// The engine folds gen 9 layers. A gen 10 node is LOWERED into them once, where it is read (ManifestModel::ParseNode),
// so composition (TAKE as NODE layers, the history rule, grafts) is gen 9's by construction:
//   * TAKE entries   -> NODE layers, in written order (an entry's AT: its place; a {WHEN} entry: the layer's WHEN); a
//                       false entry leaves its address out of every broader entry of the same node in the same TAKE:
//                       the LEAVE of their layers (a take inside it is a layer of its own);
//   * FILES          -> CIDS content layers (files by CID, one per variable-rooted folder: %GameDir%, …, read from the
//                       node's file at launch), then the
//                       removals (null) and the edits (<file>#<ENC>:<unit>, the gen 9 op whole) as EDIT layers in
//                       written order;
//   * REG VARS ENV DLL KEEP EXEC -> their layers;
//   * WHEN subtrees  -> the same, each layer carrying the condition, in written order after the node's own;
//   * INTO, RECOMMENDED -> the INTO layer that opens a part's list.
// ---------------------------------------------------------------------------

namespace Node10
{

//A gen 10 node: an object of gen 10 fields only (a gen 9 node always has LAYERS; a legacy block has TYPE).
bool Is(const nlohmann::ordered_json &J);

//The bytes a gen 10 node's CID is taken over: compact, its keys in the order written.
std::string Canonical(const nlohmann::ordered_json &J);
// The top-level fields of a node, in the order they must come (25.1).
const std::vector<std::string> &FieldOrder();

//"" when the node is well-formed (fields known and in order, every branch of its shape), else why not.
std::string Check(const nlohmann::ordered_json &J);

//The node as gen 9 layers ({LABEL, VARIANT?, COMMENT?, SECTION?, LAYERS}); null (Err) when it does not lower. File:
//the node's file name in its package folder, which each CIDS layer names ({"CIDS": File, "SUB": subtree, "PART": folder,
//"TARGET": "FILES/<folder>"}, with the WHEN of the subtree it lists): the index holds no file lists, the launch reads them.
nlohmann::ordered_json Lower(const nlohmann::ordered_json &J, const std::string &File, std::string &Err);

//The folders a branch's files are listed under, in the order they first come (Sub: -1 the node's own FILES, else its
//Sub-th WHEN subtree in written order): a CIDS layer's PART indexes them.
std::vector<std::string> Roots(const nlohmann::ordered_json &J, int Sub);
//The files one CIDS layer lists ({"SUB": Sub, "PART": Part}: by number, never by a %variable% or condition, which a
//launch substitutes): by their path under the folder as the mount serves it, {path: [size, CID, mode?] | {} |
//{"LINK": target}}. False (Err) when the node has no such list.
bool Listing(const nlohmann::ordered_json &J, int Sub, int Part, nlohmann::ordered_json &Out, std::string &Err, const std::map<std::string, uint64_t> *Numbers = nullptr);

//A gen 10 path component's escapes undone into gen 9's spelling: %23 -> #, %3A -> :, %25 -> %% (a literal percent
//sign, as gen 9 writes it); a %name% or %name:format% variable stays. False when it holds %2F (a '/' inside a name,
//which no file system holds) or a bad escape.
bool Unescape(const std::string &In, std::string &Out);
//A FILES address as a listing serves it: its root (the folders up to the last one holding a variable, "" none) and its
//path below the root as a file system shows it (escapes undone, "%%" a single '%'). False: a bad escape.
bool ServedPath(const std::string &Address, std::string &Root, std::string &Rel);
//SPEC_DELTA3: the address of a file a node lists (its key; "%WHEN<i>%/<key>" under the node's i-th WHEN branch, from 1),
//and every listed file's number in the node's delta: its rank among those addresses, in byte order.
std::string FileAddress(int Sub, const std::string &Key);
std::map<std::string, uint64_t> EntryNumbers(const nlohmann::ordered_json &J);

} // namespace Node10

#endif // NODE10_H
