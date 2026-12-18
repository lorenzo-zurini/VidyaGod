#ifndef BUILD_DECODERS_H
#define BUILD_DECODERS_H

#include "source.h"

#include "pluginsource.h"

#include <memory>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Containers decoded at commit time (spec 29, 6.3): which plugin reads a file, and its content and record proven to
// make the container again, bit for bit, in the same pass.
//
// What decides is data, not code: resources/builder/decoders.json, the rules the gen 10 migration proved in tree2
// (the encodings best first, each 'code' or 'list'; weak signatures limited to their own extensions; what is plain by
// magic or name; what no plugin of this build reads, by magic or name; the side-input rules). A few head-parsing
// exceptions live in decoders.cpp, each with the file that taught it.
// ---------------------------------------------------------------------------

namespace Build
{

struct Candidate
{
    const vg_plugin *P = nullptr;
    std::string Enc;
    uint32_t Version = 0;
    bool ListOnly = false;                 // 'list': its members are ranges of the container itself (an open line)
    std::vector<plugins::Member> Members;
};

struct Detection
{
    enum Kind { Plain, Container, NoPlugin, Refused } K = Plain;
    std::vector<Candidate> Ok;             // Container: who reads it, best first
    std::string Type;                      // NoPlugin: what it seems to be ("BA2", "extension .pak"); Refused: the encoding
    std::string Why;                       // Refused: the plugin's error
};

// What reads the file at Path whose bytes are B (Size bytes). Files under decode_min bytes are Plain.
Detection Detect(const unsigned char *B, uint64_t Size, const std::string &Path);

// A container decoded: its content and record (flat, in scratch files), its members, and the proof.
struct Decoded
{
    std::string Enc;
    uint32_t Version = 0;
    std::shared_ptr<Flat> Content, Record;
    std::vector<plugins::Member> Members;  // VG_IN_CONTENT extents
};

// Decodes the container (its bytes B, its CID Cid) with C into Scratch, and proves it: the plugin's encoder makes the
// container again from content + record, and those bytes must hash to Cid. False (*Error: the plugin's refusal, or
// what the rebuild made instead) leaves the container whole.
bool DecodeProven(const Candidate &C, const unsigned char *B, uint64_t Size, const std::string &Cid, const std::string &Scratch,
                  Decoded *Out, std::string *Error);

// The rules' thresholds.
uint64_t DecodeMin();
unsigned DecodeDepth();

} // namespace Build

#endif // BUILD_DECODERS_H
