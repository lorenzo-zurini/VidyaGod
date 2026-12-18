#ifndef BUILD_HASHER_H
#define BUILD_HASHER_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// The builder's hasher (spec 29, 7.5): bytes to their content CID, piece by piece.
//
// A CID is a Merkle tree over 256 KiB pieces (Cid::PieceBytes). The pieces are hashed eight at a time (Sha256x8) and
// kept: a piece's digest is what the index records, what sharing fetches and checks, and what a mount verifies as it
// reads, so the builder hashes each byte once and never again. The CID is folded from the digests by Cid::OfPieces:
// the same answer as Cid::OfContent, which the tests hold it to.
// ---------------------------------------------------------------------------

namespace Build
{

using Digest = std::array<unsigned char, 32>;

// What hashing some bytes gives: their CID, their size, and the digest of every piece.
struct Hashed
{
    std::string Cid;
    uint64_t Size = 0;
    std::vector<Digest> Pieces;
};

// Hashes N whole pieces at Data (N * Cid::PieceBytes bytes) into Out[0..N), eight at a time.
void HashPieces(const unsigned char *Data, size_t N, Digest *Out);

// Bytes given in any chunks (a decoder's output, a network stream): it keeps at most eight pieces (2 MiB) and hashes
// them as a batch when they are full.
class PieceHasher
{
public:
    PieceHasher();
    void Feed(const void *Data, size_t N);
    // The result. The hasher is spent after this.
    Hashed Finish();
private:
    std::vector<unsigned char> Batch;   // up to eight pieces
    size_t Have = 0;                    // bytes in Batch
    Hashed Out;
};

// A file, hashed in place: it is mapped (never copied), its pieces hashed in batches of eight by up to Threads
// threads (0: as many as the machine has) in near file order, and the pages dropped behind them so a big file never
// fills the page cache. "" in Cid (with *Error) when it cannot be read. Fingerprints (optional): in the same pass, the
// file's content-defined chunks (a gear hash cuts about every 8 KiB, never across a piece) fingerprinted, one in
// eight kept (SampleFingerprints), in file order: what the match index finds a moved or renamed file's base by.
Hashed HashFile(const std::string &Path, unsigned Threads = 0, std::string *Error = nullptr, std::vector<uint64_t> *Fingerprints = nullptr);

// Bytes already in memory (a source's Flat), hashed as HashFile hashes a file. DropMappedPages: the bytes are a file's
// mapping, whose pages are dropped behind each batch (never for anything else: it would zero anonymous memory).
Hashed HashBytes(const unsigned char *P, uint64_t N, unsigned Threads = 0, std::vector<uint64_t> *Fingerprints = nullptr, bool DropMappedPages = false);

// The sampled chunk fingerprints of N bytes at P (one piece or less: chunks restart at every piece), appended to Out.
void SampleFingerprints(const unsigned char *P, size_t N, std::vector<uint64_t> &Out);

} // namespace Build

#endif // BUILD_HASHER_H
