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
    struct Result { uint64_t Files = 0, Checked = 0, ByRecord = 0, Parts = 0, Bytes = 0; };
    // Every file a node lists also made down its whole chain of records, to new bytes (what a proof otherwise shows a
    // step at a time: each entry of a record over the entries of its base, themselves proven with their node). An audit:
    // its cost grows with the chain's depth.
    bool Deep = false;
    // What the reader's parsed records may weigh together before the ones asked for longest ago go (1 GiB unless
    // said). A proof goes down every chain of the package: what it has parsed it will want again, and a record let go
    // is parsed again whole. Large where the heap is on the builder's disk: kept there, it is written once.
    uint64_t KeepTables = 1ull << 30;
    // The node file's delta beside it. False with Err naming the first thing that is not as it must be.
    bool Node(const std::string &NodeFile, Result *Out, std::string &Err);
private:
    struct NodeFiles;
    struct Row { uint8_t Kind = 0; uint64_t Size = 0, I = 0; std::string Target, Owner; };
    using State = std::map<std::string, Row>;
    std::shared_ptr<NodeFiles> filesOf(const std::string &Delta, std::string &Err);
    std::shared_ptr<const State> stateOf(const std::string &Delta, std::string &Err, bool &Plain);
    std::unique_ptr<delta3::Reader> Rd;
    bool NodeHere(const std::string &Folder, const std::string &Cid);
    std::map<std::string, std::set<std::string>> HereOf;      // a folder's node CIDs
    std::map<std::string, std::string> HereCid;               // a node file (name, size, time) -> its CID
    // What is kept between nodes is bounded, whatever the package's size:
    std::set<std::string> Whole;                                              // the deltas proven here (one name a node)
    std::map<std::string, std::shared_ptr<NodeFiles>> Nodes;                  // the node files read lately
    std::vector<std::string> NodeOrder;
    std::map<std::string, std::shared_ptr<const State>> States;               // the states worked out lately (a chain is proven parent first)
    std::vector<std::string> StateOrder;
    std::map<std::string, bool> PlainOf;                                      // (with each state kept: whether its chain is plain)
    std::map<std::string, std::shared_ptr<delta3::Reader::Flat>> Flats;       // the maps made lately: a child folds its record onto its parent's
    std::vector<std::string> FlatOrder;
    std::map<std::string, uint64_t> FlatBytes;                                // (what each kept map weighs)
};

} // namespace Build::D3

#endif // BUILD_D3PROOF_H
