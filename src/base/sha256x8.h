#ifndef SHA256X8_H
#define SHA256X8_H

#include <cstddef>

// ---------------------------------------------------------------------------
// Sha256x8 — eight SHA-256 digests at once, one message per 32-bit lane of an AVX2 register (spec 29, 7.5).
//
// A CID is a Merkle tree over 256 KiB pieces, and the pieces are independent: the builder hashes them eight at a time.
// This CPU family (Comet Lake) has no SHA instructions, so lanes are how SHA-256 goes fast: one core runs eight
// compressions in the time scalar code runs about one and a half. Same digests as Cid::Sha256Into, byte for byte.
// ---------------------------------------------------------------------------

namespace Build
{

// True when this CPU runs the AVX2 kernel (checked once). False: Sha256x8 runs the scalar code eight times.
bool Sha256x8Fast();

// The SHA-256 of eight messages of the same length Len: Msg[L] is lane L's message, Out[L] its 32-byte digest.
// Lanes may repeat a message (a short batch fills its spare lanes with any of its own messages).
void Sha256x8(const unsigned char *const Msg[8], size_t Len, unsigned char Out[8][32]);

// The scalar loop the fast path must equal, eight Cid::Sha256Into calls: the tests and a CPU without AVX2 use it.
void Sha256x8Scalar(const unsigned char *const Msg[8], size_t Len, unsigned char Out[8][32]);

} // namespace Build

#endif // SHA256X8_H
