#ifndef BUILD_UNIT_H
#define BUILD_UNIT_H

#include "hasher.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

// ---------------------------------------------------------------------------
// A unit (spec 29, 6.1): the storage one commit adds, a VGTREE 2 tree (spec 26) that makes exactly the CIDs the
// commit brought that nothing made before. Written once, never changed; a repack replaces it whole.
//
// Deterministic to the byte: the table's lines in bytewise address order, members in the spec's order (TREE.txt, then
// add/, patch/, rec/, desc/, each by name), a STORE zip dated 1980-01-01 with no extra field but ZIP64's. New bytes are
// seekable zstd (256 KiB frames, each checksummed), compressed by every thread at once and written in order; the zip's
// CRCs are computed as the bytes go out, so nothing is read back.
// ---------------------------------------------------------------------------

namespace Build
{

class UnitWriter
{
public:
    // Work: a scratch folder on the SSD for the members as they are made. Level: zstd's (the format reads any level;
    // a repack may raise it later without changing a CID). Threads: 0 for as many as the machine has.
    UnitWriter(std::string Work, int Level = 3, unsigned Threads = 0);
    ~UnitWriter();
    UnitWriter(const UnitWriter &) = delete;
    UnitWriter &operator=(const UnitWriter &) = delete;

    // A `new` line: the file whose H.Size bytes are at P (already hashed as H) is made from its own bytes, at Address.
    // A CID the unit already makes is not made twice (the first address given stays). Thread-safe: many files may be
    // added at once, each compressed by Threads threads (0: the writer's).
    // Frame: the seekable frames' size (decompressed). FrameWhole for a file a game reads whole (bigger frames compress
    // better: 8 MiB stores 5% less than 256 KiB; the solid stream of small files too); FrameSeek for one read by seeking
    // (a container kept whole): a read decodes no more than its frame.
    static constexpr size_t FrameSeek = 256u << 10, FrameWhole = 8u << 20;
    bool AddNew(const std::string &Address, const Hashed &H, const unsigned char *P, std::string *Error = nullptr, unsigned Threads = 0,
                size_t Frame = FrameWhole);

    // The smaller of a `new` line and a `zpatch` line over BaseCid (its bytes flat in BaseFile: one zstd frame with the
    // base as its prefix, what `zstd --patch-from` writes and VidyaGodFS reads): both are made, the bigger dropped.
    // *Patched: whether the zpatch won. Thread-safe like AddNew; the zpatch frame runs on one thread.
    bool AddBest(const std::string &Address, const Hashed &H, const unsigned char *P, const std::string &BaseCid,
                 const std::string &BaseFile, bool *Patched, std::string *Error = nullptr, unsigned Threads = 0, size_t Frame = FrameWhole,
                 uint64_t WholeBase = 32u << 20);   // a base up to this size is every frame's prefix whole

    // The lines a decoded container needs (spec 26.2): its encoding declared once ("enc <ENC> <plugin> <version>"); a
    // container a list-only plugin reads in place ("open <CID> <ENC>"); a coded container, made by its plugin from its
    // content and its record ("coded <addr> <size> <CID> <ENC> rec/… <content CID>"; the record stored as a member);
    // and its content, assembled from its members' bytes and the bytes between them ("pieces <addr> <size> <CID>
    // add/…|- <pieces>": Gap holds the in-between bytes in order, Pieces the text joined by ", ").
    void AddEnc(const std::string &Enc, uint32_t Version);
    // Sides: the CIDs of the plugin's side inputs, in its order ("<CID>,<side CID>…"; spec 26.2).
    void AddOpen(const std::string &Cid, const std::string &Enc, const std::vector<std::string> &Sides = {});
    bool AddCoded(const std::string &Address, uint64_t Size, const std::string &Cid, const std::string &Enc,
                  const unsigned char *Record, uint64_t RecordSize, const std::string &ContentCid,
                  const std::vector<std::string> &Sides = {}, std::string *Error = nullptr, const std::string &RecCid = std::string());
    bool AddPieces(const std::string &Address, uint64_t Size, const std::string &Cid, const unsigned char *Gap, uint64_t GapSize,
                   const std::string &Pieces, std::string *Error = nullptr);
    // DECISION 27, the work in the delta: a second line for a file the unit makes, its bytes as ranges of the package's
    // stored files ("flat <addr> <size> <CID> - <CID a..b, …>"), however deep its history; the reader takes it when those
    // files are there, its canonical line (over the parent's anchor) otherwise.
    void AddFlat(const std::string &Address, uint64_t Size, const std::string &Cid, const std::string &Runs);
    // The lines written so far (address, text), for working out each one's flat form before the unit is finished.
    std::vector<std::pair<std::string, std::string>> LineTexts() const;
    // A file that is bytes [A, B) of another file (spec 26.2: "range <src CID> <a>..<b>"): no member of its own.
    void AddRange(const std::string &Address, uint64_t Size, const std::string &Cid, const std::string &SrcCid, uint64_t A, uint64_t B);
    // Whether the unit makes this CID already (a line was added for it).
    bool Makes(const std::string &Cid) const { std::lock_guard<std::mutex> G(Mu); return Made.count(Cid) != 0; }

    // How many lines, and how many bytes of members, so far.
    size_t Lines() const { std::lock_guard<std::mutex> G(Mu); return Table.size(); }
    uint64_t MemberBytes() const;

    // Writes the tree to Out (a temporary name beside it, synced, renamed). An empty unit is not written: false with
    // *Error empty means there was nothing to write.
    bool Finish(const std::string &Out, std::string *Error = nullptr);

private:
    struct Line { std::string Address, Text; };              // Text: the whole line, "\n" included
    std::vector<std::string> Encs, Opens;                    // the declaration lines, kept apart (they come first)
    struct Member { std::string Name, Path; uint64_t Size = 0; uint32_t Crc = 0; };
    std::string Work;
    int Level;
    unsigned Threads;
    std::vector<Line> Table;
    std::vector<Member> Members;
    std::unordered_set<std::string> Made;                    // the CIDs this unit makes
    mutable std::mutex Mu;                                   // guards Table, Members, Made
};

// The CRC-32 (zip's, IEEE 802.3) of N bytes continuing from Crc (start at 0).
uint32_t Crc32(uint32_t Crc, const void *Data, size_t N);

// The seekable zpatch the unit writer would make of P (N bytes) over B (BN bytes) in frames of Frame bytes: its size in
// *Bytes, nothing written (`build10 patch-probe`: frame sizes and stretches measured on real files).
bool PatchProbe(const unsigned char *P, uint64_t N, const unsigned char *B, uint64_t BN, int Level, unsigned Threads, size_t Frame,
                uint64_t *Bytes, std::string *Error = nullptr);

} // namespace Build

#endif // BUILD_UNIT_H
