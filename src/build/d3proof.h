#ifndef BUILD_D3PROOF_H
#define BUILD_D3PROOF_H

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// The proof of a version 3 delta (SPEC_DELTA3, section 7): nothing of the builder's is trusted. From the package folder
// alone (the node files and the deltas beside them):
//   - the record is its own node's, over a node its node TAKEs;
//   - the node's state is worked out again from the node files down its chain (each node's FILES over its parent's,
//     removals honoured), and the delta's MAP must be exactly that: every path, its kind, its size, a link's target,
//     and for a file the node that last wrote it and its number there;
//   - where the chain comes to a node that takes other than one node whole, that node's state is composed as a launch
//     composes it: the folder's nodes as the engine's reader lowers them (NodeGraph::ReadNodeBytes), folded
//     (Fold::Resolve), each list laid where the launch mounts it and each removal made in its turn, in the fold's order
//     (a removal is the fold's to say, by where it stands in the sequence); and the places the mount hides of a list
//     for what its TAKE leaves out are held to the fold's view, file by file. A node over it whose record holds its
//     whole state (it names roots) is then held to that state path by path, each file by its CID. Nothing of the
//     builder's is asked: no function of src/build/resolve.cpp is called here;
//   - a state that cannot be worked out (a condition, a part, an address of a node taken on its own, a node taken at
//     several places, a node that is not in the folder, edits or a letter case that leave what a launch shows unsure)
//     is said in the result, with why: never passed in silence;
//   - every file of that state is made through WHERE (what a launch reads) and hashed against the CID its own node
//     lists; so is every file the node lists itself, under a WHEN branch too;
//   - every file the node lists is made through the records alone (what enter-anywhere rests on) and hashed;
//   - a copy of a base file names a file the base's state has;
//   - every source its WHERE names is the node or a node below it in its chain.
// ---------------------------------------------------------------------------

#include "delta3.h"

namespace Build::D3
{

class Prover
{
public:
    Prover();
    ~Prover();
    struct Result
    {
        uint64_t Files = 0, Checked = 0, ByRecord = 0, Parts = 0, Bytes = 0;
        // The node's whole state, every file a launch would show, was held against its records: every path, each
        // file's size and CID, its bytes made and hashed. When it was not, one of the two below says why: the files
        // the node lists are proven all the same.
        bool StateHeld = false;
        // Why the node's whole state could not be worked out here ("" when it was, or when it was not asked for:
        // below).
        std::string NotProven;
        // Why the state was held against no record ("" when it was held, or could not be worked out): the node takes
        // other than one node whole, or one node of another folder (no record stands for such a state, so it is not
        // even worked out: each node it takes is proven with its own delta), or its record holds its own files only,
        // over such a node.
        std::string NotHeld;
    };
    // Every file a node lists also made down its whole chain of records, to new bytes (what a proof otherwise shows a
    // step at a time: each entry of a record over the entries of its base, themselves proven with their node). An audit:
    // its cost grows with the chain's depth.
    bool Deep = false;
    // How many states of nodes that take other than one node whole this prover has composed (each a fold of the
    // folder's nodes): a prover kept for a run composes a node once, and the nodes over it from its state.
    uint64_t Composed = 0;
    // What the reader's parsed records may weigh together before the ones asked for longest ago go (1 GiB unless
    // said). A proof goes down every chain of the package: what it has parsed it will want again, and a record let go
    // is parsed again whole. Large where the heap is on the builder's disk: kept there, it is written once.
    uint64_t KeepTables = 1ull << 30;
    // The node file's delta beside it. False with Err naming the first thing that is not as it must be.
    bool Node(const std::string &NodeFile, Result *Out, std::string &Err);
    // A node's whole state as the prover works it out from the folder (the node files, and the records its chain is
    // held to): each path as a mount serves it (its root's folders, then its name with its escapes undone), a file with
    // its size and CID, a link with its target. False with WhyNot when it cannot be worked out.
    struct Seen { uint8_t Kind = 0; uint64_t Size = 0; std::string Cid, Target; };   // (Kind: 0 a file, 1 a folder, 2 a link)
    bool State(const std::string &NodeFile, std::map<std::string, Seen> *Out, std::string &WhyNot);
private:
    struct NodeFiles;
    struct Row { uint8_t Kind = 0; uint64_t Size = 0, I = 0; std::string Target, Owner, Cid; };
    using StateMap = std::map<std::string, Row>;
    std::shared_ptr<NodeFiles> filesOf(const std::string &Delta, std::string &Err);
    std::shared_ptr<const StateMap> stateOf(const std::string &Delta, std::string &Err, bool &Plain, std::string *WhyNot = nullptr);
    std::shared_ptr<const StateMap> composedOf(const NodeFiles &N, std::string &WhyNot);
    std::unique_ptr<delta3::Reader> Rd;
    bool NodeHere(const std::string &Folder, const std::string &Cid);
    std::map<std::string, std::set<std::string>> HereOf;      // a folder's node CIDs
    std::map<std::string, std::map<std::string, std::string>> FileOf;   // and each one's file
    std::map<std::string, bool> ServedOf;                     // (with each state kept: its paths are as a mount serves them, not addresses: it is over a composition)
    std::set<std::string> Held;                               // the deltas whose whole state was held here
    std::map<std::string, std::string> HereCid;               // a node file (name, size, time) -> its CID
    // What is kept between nodes is bounded, whatever the package's size:
    std::set<std::string> Whole;                                              // the deltas proven here (one name a node)
    std::map<std::string, std::shared_ptr<NodeFiles>> Nodes;                  // the node files read lately
    std::vector<std::string> NodeOrder;
    std::map<std::string, std::shared_ptr<const StateMap>> States;            // the states worked out lately (a chain is proven parent first)
    std::vector<std::string> StateOrder;
    std::map<std::string, bool> PlainOf;                                      // (with each state kept: whether its chain is plain)
    std::map<std::string, std::shared_ptr<delta3::Reader::Flat>> Flats;       // the maps made lately: a child folds its record onto its parent's
    std::vector<std::string> FlatOrder;
    std::map<std::string, uint64_t> FlatBytes;                                // (what each kept map weighs)
};

} // namespace Build::D3

#endif // BUILD_D3PROOF_H
