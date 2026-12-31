#ifndef BUILD_UNIT_H
#define BUILD_UNIT_H

#include "hasher.h"
#include "vgdelta.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

// ---------------------------------------------------------------------------
// Two writers of storage.
//
// THE DELTA'S FILE (below): what a commit writes, a version 3 delta.
//
// A UNIT (UnitWriter): a VGTREE 2 tree (spec 26) of files stored whole, each by its CID. What `build10 harvest` writes
// (files found in an old package, kept to be storage for a repack); a commit no longer writes one.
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
    // Frame: the seekable frames' size (decompressed), the same for every file stored: a later version's file is pieces
    // of any stored file (its flat line, PLAN_REBUILD 4d), so a read of a few hundred bytes must decode no more than its
    // frame. Measured 21 December on Minecraft's 930th version: 79 s to read it in 8 MiB frames, 4.0 s in 1 MiB, 2.1 s
    // in 256 KiB, for 4.7% more storage (gen 6's deltas used 256 KiB blocks for the same reason). PatchFrame: a zpatch's
    // frames, each compressed over its stretch of the base (a zpatch is decoded whole where it is read).
    static constexpr size_t Frame = 256u << 10, PatchFrame = 8u << 20;
    bool AddNew(const std::string &Address, const Hashed &H, const unsigned char *P, std::string *Error = nullptr, unsigned Threads = 0,
                size_t Frame = UnitWriter::Frame);

    // How many lines, and how many bytes of members, so far.
    size_t Lines() const { std::lock_guard<std::mutex> G(Mu); return Table.size(); }
    uint64_t MemberBytes() const;

    // Writes the tree to Out (a temporary name beside it, synced, renamed). A unit with no line and no member of its
    // own is not written: false with *Error empty means there was nothing to write.
    bool Finish(const std::string &Out, std::string *Error = nullptr);

private:
    struct Line { std::string Address, Text; };              // Text: the whole line, "\n" included
    struct Member { std::string Name, Path; uint64_t Size = 0; uint32_t Crc = 0; };
    std::string Work;
    int Level;
    unsigned Threads;
    std::vector<Line> Table;
    std::vector<Member> Members;
    std::unordered_set<std::string> Made;                    // the CIDs this unit makes
    mutable std::mutex Mu;                                   // guards Table, Members, Made
};

// ---- THE DELTA'S FILE (SPEC_DELTA3): <name>.vgtz, a STORE zip of RECORD.txt.zst and, when the version has new bytes,
// NEW.zst (seekable zstd: 256 KiB frames, each checksummed, compressed by Threads threads, written in order). Each
// member is compressed straight into its place in the file: the record from its text (a file), the new bytes from the
// stretches they lie in (New, NewN bytes in all). Written beside its name, synced, renamed.
// A member is written the ZIP64 way when the most it could be is 4 GiB or more: decided from its plain size, before a
// byte is compressed, so the same bytes make the same file (the record never is: its text is delta3::kMaxText at most,
// and a record over that is refused here, saying so. MaxText: another bound, for the tests; 0 is the reader's).
bool WriteDelta(const std::string &Out, const std::string &RecordText, const std::vector<vgdelta::Span> &New, uint64_t NewN,
                int Level, unsigned Threads, std::string *Error = nullptr, uint64_t MaxText = 0);

// A delta written anew: another record, and the new bytes of an existing delta copied as they are (their member, byte
// for byte: nothing is decompressed). The same file WriteDelta gives for that record and those new bytes.
bool RewriteDelta(const std::string &Out, const std::string &RecordText, const std::string &OldDelta, std::string *Error = nullptr);
// A delta's record written out as its text (a file), without holding it.
bool ReadDeltaRecord(const std::string &Delta, const std::string &TextOut, std::string *Error = nullptr);

// The CRC-32 (zip's, IEEE 802.3) of N bytes continuing from Crc (start at 0).
uint32_t Crc32(uint32_t Crc, const void *Data, size_t N);

} // namespace Build

#endif // BUILD_UNIT_H
