#ifndef BUILD_DECODERS_H
#define BUILD_DECODERS_H

#include "source.h"

#include "pluginsource.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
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

// A file a container's side input may be (spec 26.4 SIDE INPUTS): Label says where it was found, Cid is what the coded
// or open line names, Bytes are read by the plugin.
struct SideFile
{
    std::string Label, Cid;
    std::shared_ptr<Flat> Bytes;
};
// The files one side-input candidate names (decoders.json side_rules: a path from the container's folder, or from the
// root after '/', maybe a wildcard, maybe "#ENC:member#ENC…" into a container decoded already), best first.
using SideFinder = std::function<std::vector<SideFile>(const std::string &Query)>;

// Where an encoding's side inputs may be for a container at Path: per side input, its candidate queries in rule order.
// None when the encoding has no rule or Path is not one of its containers.
std::optional<std::vector<std::vector<std::string>>> SideCandidates(const std::string &Enc, const std::string &Path);
// Whether the file at Path holds what other containers' side inputs are made of (decoders.json side_providers): looked
// into even when the package made it already.
bool SideProvider(const std::string &Path);

struct Candidate
{
    const vg_plugin *P = nullptr;
    std::string Enc;
    uint32_t Version = 0;
    bool ListOnly = false;                 // 'list': its members are ranges of the container itself (an open line)
    std::vector<plugins::Member> Members;
    std::vector<SideFile> Sides;           // the plugin's side inputs, in its order (none for most formats)
};

struct Detection
{
    // SideMissing: a plugin recognises it but a side input is not among the files found so far (Why names the rule)
    enum Kind { Plain, Container, NoPlugin, Refused, SideMissing } K = Plain;
    std::vector<Candidate> Ok;             // Container: who reads it, best first
    std::string Type;                      // NoPlugin: what it seems to be ("BA2", "extension .pak"); Refused: the encoding
    std::string Why;                       // Refused: the plugin's error; SideMissing: the side input not found
    std::string Missing;                   // (any kind) a format that recognised it waits for a side input not found yet:
                                           // a Container may be read better once it is there (ZSTDDICT before ZSTD)
};

// What reads the file at Path whose bytes are B (Size bytes, its CID SelfCid). Files under decode_min bytes are Plain
// (Force: not that rule, for a side provider). A format with side inputs is tried with the files Find gives (at most
// 8 sets of them, best first; never the container itself); without Find it is refused.
Detection Detect(const unsigned char *B, uint64_t Size, const std::string &Path, const SideFinder &Find = {},
                 const std::string &SelfCid = std::string(), bool Force = false);

// A container decoded: its content and record (flat, in the version's arena), its members, and the proof.
struct Decoded
{
    std::string Enc;
    uint32_t Version = 0;
    std::shared_ptr<Flat> Content, Record;
    std::vector<plugins::Member> Members;  // VG_IN_CONTENT extents
};

// Decodes the container (its bytes B, its CID Cid) with C into Scratch, and proves it: the plugin's encoder makes the
// container again from content + record, and those bytes must hash to Cid. False (*Error: the plugin's refusal, or
// what the rebuild made instead) leaves the container whole. Cid empty: decoded without the proof, to read what is inside
// (each file found is checked by its own CID by whoever keeps it), never to store the container by.
// A container made again by its plugin's encoder from its content, its record and its side inputs (Args, in a closing's
// order), into the arena. Null: this build has no such plugin, or it does not make Size bytes.
std::shared_ptr<Flat> CloseAgain(const std::string &Enc, uint32_t Version, const std::vector<std::shared_ptr<Flat>> &Args,
                                 uint64_t Size, Arena &Scratch);

bool DecodeProven(const Candidate &C, const unsigned char *B, uint64_t Size, const std::string &Cid, Arena &Scratch,
                  Decoded *Out, std::string *Error);
// The proof alone, of a container decoded without one (DecodeProven with an empty Cid): its plugin's encoder makes the
// container again from D's content and record, and the bytes must hash to Cid. D's buffers are left to the caller.
bool ProveDecoded(const Candidate &C, const Decoded &D, uint64_t Size, const std::string &Cid, std::string *Error,
                  std::atomic<uint64_t> *Made = nullptr);   // (Made: counted there, by the proof itself, when it holds)

// Whether a file is a picture, a sound, a film or a font: by its first bytes (H, N of them; decoders.json
// media_magic_hex) or by its name (media_ext). Such a file is itself whatever wraps it: a container that holds one of
// them and no other file is no archive, and stays whole (USER 12-18 and 12-27: only archives get decoded).
bool Media(const unsigned char *H, size_t N, const std::string &Path);
// The two halves of it: by the first bytes alone, and by the name alone (a name decides only for a file no plugin opens:
// "x.mod" is a tracker module or a Neverwinter Nights archive).
bool MediaBytes(const unsigned char *H, size_t N);
bool MediaName(const std::string &Path);
// Whether an encoding is, by what it is, one picture or one sound in a costume (decoders.json media_encs: a picture
// codec, a head around a sound file): its files are recognised and left whole, without being decoded.
bool MediaEnc(const std::string &Enc);
// Whether an encoding is a stream (decoders.json stream_encs): one file under compression, encryption or a head, with
// no name of its own. Only a stream around one picture is that picture in a costume; an archive of one file is an
// archive (USER 12-28).
bool StreamEnc(const std::string &Enc);
// Whether an encoding has, in some version, a closing that keeps the original's bytes, its parse, a model or
// corrections when no encoder of the plugin makes the container again (decoders.json fallback_encs). A large record
// from one of them is a plugin gap (USER 12-28); from any other it is layout.
bool FallbackEnc(const std::string &Enc);
// Whether an encoding is a disc image's (decoders.json image_encs): a disc is absorbed whatever it holds.
bool DiscEnc(const std::string &Enc);

// A set of volumes a first volume may begin (decoders.json join_rules): the encoding that reads the volumes back to back,
// and the names the next volumes would have, in order (the builder takes those that exist, up to the first that does
// not). Name: the first volume's file name, without its folder. For each encoding, its first row whose pattern matches.
struct JoinSet { std::string Enc; std::vector<std::string> Next; };
std::vector<JoinSet> JoinSets(const std::string &Name, size_t Most = 1024);
// Whether a version of the encoding's plugin takes these bytes for its own.
bool Recognises(const std::string &Enc, const unsigned char *B, uint64_t Size);

// The rules' thresholds.
uint64_t DecodeMin();
unsigned DecodeDepth();

} // namespace Build

#endif // BUILD_DECODERS_H
