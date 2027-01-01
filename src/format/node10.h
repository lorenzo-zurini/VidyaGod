#ifndef NODE10_H
#define NODE10_H

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <iosfwd>
#include <map>
#include <string>
#include <string_view>
#include <utility>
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

// ---- FILES is a tree (25.3, USER 31 December 2026): a folder and a container's contents hold their children by name.
// Everything else speaks in ADDRESSES (25.4), the flat spelling of a place in the tree: the names joined by '/', and
// inside a container "#<ENC>" (its contents) or "#<ENC>:<member path>", to any depth.

//Whether an address is a member's ("…#<ENC>:<path>"): a part of a container a node lists. Not one: a file, a
//container's content stream ("…#<ENC>"), the bytes between members or a plugin's closing data ("…#<ENC>#gap", "#rec").
bool IsMemberAddress(std::string_view Address);
//Whether a FILES key is a container's contents ("<name>#<ENC>": a tree of members) and not an edit ("<name>#TEXT",
//"<name>#<ENC>:<unit>").
bool IsContents(const std::string &Key);
//A FILES tree as its addresses, in the order a walk of the tree gives them: files, empty folders, links, removals (a
//folder's ".": null is the folder's address, null, before its children) and edits. No member: a container's contents
//are passed over (the mount serves the container; Read gives its members).
//(A list, not an object: an ordered object finds a key by looking at every key before it.)
using FlatList = std::vector<std::pair<std::string, nlohmann::ordered_json>>;
FlatList FlatFiles(const nlohmann::ordered_json &Files);
//A flat object's entries as a list (a node written before FILES was a tree: {"<address>": value}).
FlatList ListOf(const nlohmann::ordered_json &FlatObject);
//The tree of a flat list of addresses (what FlatFiles gives: no member). False (Err): a file where a folder is.
bool Nest(const FlatList &Flat, nlohmann::ordered_json &Out, std::string &Err);
//A node whose FILES (its own and each WHEN branch's) are flat lists, as nodes were written before 31 December 2026 and
//as the staged library's are, made a node of trees. A FILES that is a tree already (no key holds a '/') stays.
bool NestNode(nlohmann::ordered_json &Node, std::string &Err);
//The other way: a node whose FILES are trees made a node of flat lists ({"<address>": value}, no member), which is
//what every rule that goes by address reads. A FILES that is flat already stays as it is.
void FlattenNode(nlohmann::ordered_json &Node);
//The builder's reading of a node file, of the final format or a staged one: the node as flat lists (ReadFlat, its
//members passed over), discarded when the bytes are no JSON. Why (when given): "" when it is a well-formed node, its
//FILES a tree or, as the staged library's are, a flat list; else what is wrong with it.
nlohmann::ordered_json ParseFlat(const std::string &Bytes, std::string *Why = nullptr);
//"" when Key may be a name inside a container's contents (a member, a folder of members, or an inner container's
//"<member>#<ENC>"), else why not.
std::string MemberKeyFault(const std::string &Key);

//One member of a container a node lists: its address, and its size and CID, or Gone (the node lists it null).
using MemberFn = std::function<bool(const std::string &Address, bool Gone, uint64_t Size, const std::string &Cid)>;
//A node's bytes read in one pass, whatever they weigh. Shallow (may be null): the node without any container's
//contents, which is all a launch needs (a node of a million members is its few hundred files). OnMember (may be
//empty): every member, in written order, at its address (a member of a WHEN branch's file under FileAddress's
//"%WHEN<i>%/"); false from it stops the read. False (Err): not JSON, or a contents tree that is not one (25.3).
bool Read(std::istream &In, nlohmann::ordered_json *Shallow, const MemberFn &OnMember, std::string &Err);
//Canonical (when given): whether Bytes are the node's canonical form, compact with its keys as written (what Canonical
//gives of the whole node), found in the same pass.
bool Read(const std::string &Bytes, nlohmann::ordered_json *Shallow, const MemberFn &OnMember, std::string &Err, bool *Canonical = nullptr);
//Read, then FlattenNode: a node as its addresses, its members passed to OnMember and never held. The builder and its
//proof read every node this way, a staged one (flat as written) and one of the final format alike.
bool ReadFlat(const std::string &Bytes, nlohmann::ordered_json &FlatNode, const MemberFn &OnMember, std::string &Err);

//Whether address A is strictly below address Of inside a container: after Of comes a '/' (a folder of members), or
//a ':' where Of is a container's contents ("…#<ENC>"). (A ':' is otherwise a letter of a member's name.)
bool Under(std::string_view A, std::string_view Of);
//The members a node lists under addresses inside its containers (25.4: a container's contents "…#<ENC>", a folder of
//members, or one member), as the files takes of those addresses place. Takes: each address with the name it is
//placed under ("" none: a folder's members keep their paths; one member needs a name). Leave: addresses left out,
//with everything under them. Fn: a placed file: its path (the name, then its path below the address, its escapes
//undone), its size and CID, its own address as the node's delta names it, and which take placed it (where two takes
//place a file at one path, the later take's is the file). A member of a container that is itself a member is its
//container's, not a file of the folder, and a member listed as gone is none. One pass over the node, whatever the
//number of takes.
using TakenFn = std::function<void(const std::string &Path, uint64_t Size, const std::string &Cid, const std::string &Address, size_t Take)>;
bool MembersTaken(std::istream &Node, const std::vector<std::pair<std::string, std::string>> &Takes, const std::vector<std::string> &Leave,
                  const TakenFn &Fn, std::string &Err);

//Inside a container a member and a folder of members may have one name (an MPQ holds "a" and "a\\b"). The folder's
//key is then written "<name>/", and only then, so that no two keys of one object are the same. This keeps, as the keys
//of one folder go by in the order of their addresses, the members a folder of their name may still follow.
struct SameName
{
    std::vector<std::string> Members;
    void Forget(const std::string &Key);
    void Member(const std::string &Name) { Forget(Name); Members.push_back(Name); }
    bool Folder(const std::string &Name) { Forget(Name + "/"); return !Members.empty() && Members.back() == Name; }
};

//A container's contents written as a tree ("{…}"), from its members given in the bytewise order of their addresses.
//Path: a member's address after its contents' ("meshes/rock.nif" of "…/Meshes.bsa#BSA"; "DATA1.CAB#ISCAB:a.txt": a
//member of a container that is itself a member).
class MemberTree
{
public:
    explicit MemberTree(std::ostream &Out) : O(Out) {}
    bool Add(const std::string &Path, bool Gone, uint64_t Size, const std::string &Cid, std::string &Err);
    void Finish();                       // ("{}" when it had no member)
private:
    std::ostream &O;
    std::string Prev;
    std::vector<std::string> Open;       // the keys of the objects that are open inside the contents
    std::vector<SameName> Beside;        // (per open object, the root's first: the members a folder of their name may follow)
    bool Started = false, First = true;  // (nothing written in the innermost open object yet)
};
//Where a node's members come from when it is written: asked file by file, never held.
struct ContentsSource
{
    virtual ~ContentsSource() = default;
    //The encodings a file's contents are listed under ("BSA"), in the order they are written; none: not opened.
    virtual std::vector<std::string> Of(const std::string &FileAddress) = 0;
    //The contents at Address ("<file>#<ENC>") written as their tree (a MemberTree).
    virtual bool Write(const std::string &Address, std::ostream &Out, std::string &Err) = 0;
};
//A place made in a node (one without contents, as Read gives it) for the contents of a container the node does NOT
//list as a file (one its parent has, opened only now): the key "<name>#<ENC>", last in its folder, the folders made as
//needed, holding {}. Nothing to do for a file the node lists: Write puts its contents after it. Address: the contents'
//("%GameDir%/Data/Meshes.bsa#BSA"; under a WHEN branch FileAddress's "%WHEN<i>%/…"). False (Err): no such branch, or
//a file where a folder must be.
bool AddContents(nlohmann::ordered_json &Node, const std::string &Address, std::string &Err);
//A node's bytes written: compact, as Canonical writes them; after each file it lists, the contents Contents has for
//it; and for each contents key the node holds itself (AddContents), what Contents writes there. With no Contents, the
//node as it is. False (Err): a name that is not UTF-8.
bool Write(std::ostream &Out, const nlohmann::ordered_json &Node, ContentsSource *Contents, std::string &Err);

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
