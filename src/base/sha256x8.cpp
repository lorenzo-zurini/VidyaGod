#include "sha256x8.h"
#include "cid.h"

#include <cstdint>
#include <cstring>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define VG_SHA_X86 1
#endif

namespace Build
{

void Sha256x8Scalar(const unsigned char *const Msg[8], size_t Len, unsigned char Out[8][32])
{
    for (int L = 0; L < 8; ++L) Cid::Sha256Into(Msg[L], Len, Out[L]);
}

#ifdef VG_SHA_X86
namespace {

alignas(32) const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define VG_AVX2 __attribute__((target("avx2")))

VG_AVX2 inline __m256i Rotr(__m256i X, int N) { return _mm256_or_si256(_mm256_srli_epi32(X, N), _mm256_slli_epi32(X, 32 - N)); }

// Rows R[0..7] (lane L's eight words) become columns (word J of every lane), in place.
VG_AVX2 inline void Transpose8(__m256i R[8])
{
    const __m256i T0 = _mm256_unpacklo_epi32(R[0], R[1]), T1 = _mm256_unpackhi_epi32(R[0], R[1]);
    const __m256i T2 = _mm256_unpacklo_epi32(R[2], R[3]), T3 = _mm256_unpackhi_epi32(R[2], R[3]);
    const __m256i T4 = _mm256_unpacklo_epi32(R[4], R[5]), T5 = _mm256_unpackhi_epi32(R[4], R[5]);
    const __m256i T6 = _mm256_unpacklo_epi32(R[6], R[7]), T7 = _mm256_unpackhi_epi32(R[6], R[7]);
    const __m256i U0 = _mm256_unpacklo_epi64(T0, T2), U1 = _mm256_unpackhi_epi64(T0, T2);
    const __m256i U2 = _mm256_unpacklo_epi64(T1, T3), U3 = _mm256_unpackhi_epi64(T1, T3);
    const __m256i U4 = _mm256_unpacklo_epi64(T4, T6), U5 = _mm256_unpackhi_epi64(T4, T6);
    const __m256i U6 = _mm256_unpacklo_epi64(T5, T7), U7 = _mm256_unpackhi_epi64(T5, T7);
    R[0] = _mm256_permute2x128_si256(U0, U4, 0x20); R[4] = _mm256_permute2x128_si256(U0, U4, 0x31);
    R[1] = _mm256_permute2x128_si256(U1, U5, 0x20); R[5] = _mm256_permute2x128_si256(U1, U5, 0x31);
    R[2] = _mm256_permute2x128_si256(U2, U6, 0x20); R[6] = _mm256_permute2x128_si256(U2, U6, 0x31);
    R[3] = _mm256_permute2x128_si256(U3, U7, 0x20); R[7] = _mm256_permute2x128_si256(U3, U7, 0x31);
}

// One 64-byte block of each lane: P[L] points at lane L's block.
VG_AVX2 void Compress(__m256i H[8], const unsigned char *const P[8])
{
    const __m256i Swap = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,
                                          3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    __m256i W[16], Lo[8], Hi[8];
    for (int L = 0; L < 8; ++L)
    {
        Lo[L] = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(P[L]));
        Hi[L] = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(P[L] + 32));
    }
    Transpose8(Lo);
    Transpose8(Hi);
    for (int J = 0; J < 8; ++J) { W[J] = _mm256_shuffle_epi8(Lo[J], Swap); W[J + 8] = _mm256_shuffle_epi8(Hi[J], Swap); }

    __m256i A = H[0], B = H[1], C = H[2], D = H[3], E = H[4], F = H[5], G = H[6], Hh = H[7];
    for (int I = 0; I < 64; ++I)
    {
        __m256i Wi;
        if (I < 16) Wi = W[I];
        else
        {
            const __m256i W15 = W[(I - 15) & 15], W2 = W[(I - 2) & 15];
            const __m256i S0 = _mm256_xor_si256(_mm256_xor_si256(Rotr(W15, 7), Rotr(W15, 18)), _mm256_srli_epi32(W15, 3));
            const __m256i S1 = _mm256_xor_si256(_mm256_xor_si256(Rotr(W2, 17), Rotr(W2, 19)), _mm256_srli_epi32(W2, 10));
            Wi = _mm256_add_epi32(_mm256_add_epi32(W[I & 15], S0), _mm256_add_epi32(W[(I - 7) & 15], S1));
            W[I & 15] = Wi;
        }
        const __m256i S1 = _mm256_xor_si256(_mm256_xor_si256(Rotr(E, 6), Rotr(E, 11)), Rotr(E, 25));
        const __m256i Ch = _mm256_xor_si256(_mm256_and_si256(E, F), _mm256_andnot_si256(E, G));
        const __m256i T1 = _mm256_add_epi32(_mm256_add_epi32(_mm256_add_epi32(Hh, S1), _mm256_add_epi32(Ch, _mm256_set1_epi32(static_cast<int>(K[I])))), Wi);
        const __m256i S0 = _mm256_xor_si256(_mm256_xor_si256(Rotr(A, 2), Rotr(A, 13)), Rotr(A, 22));
        const __m256i Mj = _mm256_or_si256(_mm256_and_si256(A, B), _mm256_and_si256(C, _mm256_or_si256(A, B)));
        const __m256i T2 = _mm256_add_epi32(S0, Mj);
        Hh = G; G = F; F = E; E = _mm256_add_epi32(D, T1); D = C; C = B; B = A; A = _mm256_add_epi32(T1, T2);
    }
    H[0] = _mm256_add_epi32(H[0], A); H[1] = _mm256_add_epi32(H[1], B); H[2] = _mm256_add_epi32(H[2], C); H[3] = _mm256_add_epi32(H[3], D);
    H[4] = _mm256_add_epi32(H[4], E); H[5] = _mm256_add_epi32(H[5], F); H[6] = _mm256_add_epi32(H[6], G); H[7] = _mm256_add_epi32(H[7], Hh);
}

VG_AVX2 void Sha256x8Avx2(const unsigned char *const Msg[8], size_t Len, unsigned char Out[8][32])
{
    static const uint32_t Init[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    __m256i H[8];
    for (int J = 0; J < 8; ++J) H[J] = _mm256_set1_epi32(static_cast<int>(Init[J]));
    const size_t Full = Len / 64;
    const unsigned char *P[8];
    for (size_t Bk = 0; Bk < Full; ++Bk)
    {
        for (int L = 0; L < 8; ++L) P[L] = Msg[L] + Bk * 64;
        Compress(H, P);
    }
    // The tail: the rest of each message, 0x80, zeros, the bit length (one or two blocks, the same count for all lanes).
    alignas(32) unsigned char Tail[8][128];
    const size_t Rest = Len - Full * 64;
    const size_t TailLen = Rest + 1 + 8 <= 64 ? 64 : 128;
    const uint64_t Bits = uint64_t(Len) * 8;
    for (int L = 0; L < 8; ++L)
    {
        std::memset(Tail[L], 0, sizeof Tail[L]);
        if (Rest) std::memcpy(Tail[L], Msg[L] + Full * 64, Rest);
        Tail[L][Rest] = 0x80;
        for (int J = 0; J < 8; ++J) Tail[L][TailLen - 1 - J] = static_cast<unsigned char>(Bits >> (8 * J));
        P[L] = Tail[L];
    }
    Compress(H, P);
    if (TailLen == 128)
    {
        for (int L = 0; L < 8; ++L) P[L] = Tail[L] + 64;
        Compress(H, P);
    }
    alignas(32) uint32_t Lanes[8][8];            // [word][lane]
    for (int J = 0; J < 8; ++J) _mm256_store_si256(reinterpret_cast<__m256i *>(Lanes[J]), H[J]);
    for (int L = 0; L < 8; ++L)
        for (int J = 0; J < 8; ++J)
            for (int B = 0; B < 4; ++B) Out[L][4 * J + B] = static_cast<unsigned char>(Lanes[J][L] >> (24 - 8 * B));
}

} // namespace
#endif

bool Sha256x8Fast()
{
#ifdef VG_SHA_X86
    static const bool Fast = __builtin_cpu_supports("avx2");
    return Fast;
#else
    return false;
#endif
}

void Sha256x8(const unsigned char *const Msg[8], size_t Len, unsigned char Out[8][32])
{
#ifdef VG_SHA_X86
    if (Sha256x8Fast()) { Sha256x8Avx2(Msg, Len, Out); return; }
#endif
    Sha256x8Scalar(Msg, Len, Out);
}

} // namespace Build
