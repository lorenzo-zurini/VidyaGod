#ifndef CID_H
#define CID_H

#include <nlohmann/json.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Cid — a node's identity (MetaPackageFormat generation 6, §1.7): the CID its CANONICAL bytes get as an IPFS file
// with Kubo's parameters. Canonical = UTF-8 JSON, object keys sorted, arrays in order, no insignificant whitespace,
// the node's own CID and POS left out. A node of ≤ 256 KiB is one raw block: CIDv1, raw codec (0x55), sha2-256,
// base32 multibase ("bafkrei…"). Pure: no IPFS, no Qt — the same bytes always give the same CID, on every machine.
// ---------------------------------------------------------------------------

namespace Cid
{

//The canonical bytes of a node (its CID and POS dropped).
std::string Canonical(const nlohmann::ordered_json &Node);

//The most canonical bytes a node may have (§2.3): one raw block. A larger node is refused, never chunked.
constexpr size_t MaxNodeBytes = 256 * 1024;

//The Kubo-parity CID of Bytes as one raw block. "" (with *Error) past MaxNodeBytes — a node that large is refused.
std::string OfBytes(const std::string &Bytes, std::string *Error = nullptr);

//Canonical + OfBytes.
std::string OfNode(const nlohmann::ordered_json &Node, std::string *Error = nullptr);

//GEN 10: the content CID of any bytes, the library's recipe (spec 27.1): up to 256 KiB the raw block's CIDv1
//("bafkrei…"); bigger, 256 KiB raw leaves under balanced UnixFS dag-pb nodes of at most 174 links, the root as CIDv0
//("Qm…"): what `ipfs add --raw-leaves` gives. Read is called until it returns 0; *Size gets the length.
std::string OfContent(const std::function<size_t(char *, size_t)> &Read, uint64_t *Size = nullptr);
//OfContent over a file ("" when it does not open).
std::string OfFile(const std::string &Path, uint64_t *Size = nullptr);

//SHA-256 of Bytes (raw 32-byte digest). Exposed for the known-answer tests.
std::string Sha256(const std::string &Bytes);
//SHA-256 of N bytes at Data into Out (32 bytes), allocating nothing: the builder's scalar path.
void Sha256Into(const void *Data, size_t N, unsigned char Out[32]);

//The size of a content piece: a CID's raw leaf (spec 27.1), the unit the builder hashes, shares and checks.
constexpr size_t PieceBytes = 256 * 1024;
//GEN 10: the content CID of Total bytes whose pieces were hashed elsewhere (the builder hashes them eight at a time):
//Digests[I] is the raw SHA-256 of piece I; every piece is PieceBytes but the last. The same answer OfContent gives
//for those bytes; "" when the digests cannot be those bytes' (a count that does not match Total).
std::string OfPieces(const std::vector<std::array<unsigned char, 32>> &Digests, uint64_t Total);

//SHA-256 of bytes given piece by piece (a file written as it is made, named by its content): Final gives what Sha256
//gives for all of them at once.
class Sha256Stream
{
public:
    Sha256Stream();
    void Update(const void *Data, size_t N);
    std::string Final();
private:
    std::array<uint32_t, 8> H;
    unsigned char Buf[64] = {};
    size_t Have = 0;
    uint64_t Total = 0;
};

} // namespace Cid

#endif // CID_H
