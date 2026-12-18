// The builder's hasher (spec 29, 7.5): eight SHA-256 lanes at once, and CIDs folded from piece digests, must give
// exactly what the scalar code and Cid::OfContent give, for every length that crosses a block, a piece, a batch of
// eight pieces or a tree level (174 links).
#include "vgtest.h"
#include "cid.h"
#include "hasher.h"
#include "sha256x8.h"
#include "unit.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

std::string Bytes(size_t N, uint64_t Seed)
{
    std::string S(N, '\0');
    uint64_t X = Seed * 0x9e3779b97f4a7c15ull + 1;
    for (size_t I = 0; I < N; ++I) { X ^= X << 13; X ^= X >> 7; X ^= X << 17; S[I] = static_cast<char>(X >> 24); }
    return S;
}

std::string Hex(const unsigned char *D) { static const char *H = "0123456789abcdef"; std::string O; for (int I = 0; I < 32; ++I) { O += H[D[I] >> 4]; O += H[D[I] & 15]; } return O; }

std::string OfContentOf(const std::string &S)
{
    size_t At = 0;
    return Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, S.size() - At); std::memcpy(B, S.data() + At, K); At += K; return K; });
}

constexpr size_t P = Cid::PieceBytes;

} // namespace

// Teeth: a wrong word order in the transpose, a missing byte swap, a wrong rotation, the tail padded for 56 bytes as
// one block, or the length in bits counted wrong each fail a lane against the scalar digest.
TEST(sha256x8_matches_scalar_for_every_tail_length)
{
    unsigned char Fast[8][32], Slow[8][32];
    for (size_t Len : { size_t(0), size_t(1), size_t(3), size_t(55), size_t(56), size_t(57), size_t(63), size_t(64), size_t(65),
                        size_t(119), size_t(120), size_t(127), size_t(128), size_t(129), size_t(1000), size_t(4096 + 17), P })
    {
        std::vector<std::string> M;
        const unsigned char *Msg[8];
        for (int L = 0; L < 8; ++L) M.push_back(Bytes(Len, 100 * Len + L));
        for (int L = 0; L < 8; ++L) Msg[L] = reinterpret_cast<const unsigned char *>(M[L].data());
        Build::Sha256x8(Msg, Len, Fast);
        Build::Sha256x8Scalar(Msg, Len, Slow);
        for (int L = 0; L < 8; ++L) CHECK(Hex(Fast[L]) == Hex(Slow[L]));
    }
    const unsigned char *Abc[8];
    for (auto &A : Abc) A = reinterpret_cast<const unsigned char *>("abc");
    Build::Sha256x8(Abc, 3, Fast);
    CHECK(Hex(Fast[7]) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");   // FIPS 180-2 B.1
}

// Teeth: a short batch that keeps a spare lane's digest, or hashes the wrong piece into a lane, breaks a piece here.
TEST(hash_pieces_hashes_each_piece_in_its_slot)
{
    const std::string S = Bytes(17 * P, 7);
    for (size_t N : { size_t(1), size_t(7), size_t(8), size_t(9), size_t(17) })
    {
        std::vector<Build::Digest> D(N);
        Build::HashPieces(reinterpret_cast<const unsigned char *>(S.data()), N, D.data());
        for (size_t I = 0; I < N; ++I)
        {
            unsigned char W[32];
            Cid::Sha256Into(S.data() + I * P, P, W);
            CHECK(Hex(D[I].data()) == Hex(W));
        }
    }
}

// Teeth: the last piece taken as whole, a batch flushed one piece early, the tree folded at 175 links, or a size that
// counts a piece twice each give another CID than OfContent's.
TEST(piece_hasher_and_hash_file_give_of_content_cids)
{
    const std::string Dir = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp");
    for (size_t Len : { size_t(0), size_t(1), P - 1, P, P + 1, 8 * P, 8 * P + 1, 9 * P - 1, 174 * P, 174 * P + 1, 175 * P + 3 })
    {
        const std::string S = Bytes(Len, Len + 3);
        const std::string Want = OfContentOf(S);
        Build::PieceHasher H;
        for (size_t At = 0; At < S.size();) { const size_t K = std::min<size_t>(S.size() - At, 1 + (At * 7919) % 300001); H.Feed(S.data() + At, K); At += K; }
        const Build::Hashed Got = H.Finish();
        CHECK(Got.Cid == Want);
        CHECK(Got.Size == Len);
        CHECK(Got.Pieces.size() == (Len + P - 1) / P);

        const std::string Path = Dir + "/vg_buildhasher_" + std::to_string(::getpid()) + ".bin";
        std::FILE *F = std::fopen(Path.c_str(), "wb");
        CHECK(F != nullptr);
        if (!F) continue;
        std::fwrite(S.data(), 1, S.size(), F);
        std::fclose(F);
        for (unsigned T : { 1u, 3u, 20u })
        {
            std::string Err;
            const Build::Hashed Fh = Build::HashFile(Path, T, &Err);
            CHECK(Err.empty());
            CHECK(Fh.Cid == Want);
            CHECK(Fh.Size == Len);
            CHECK(Fh.Pieces == Got.Pieces);
        }
        std::remove(Path.c_str());
    }
    std::string Err;
    CHECK(Build::HashFile(Dir + "/vg_buildhasher_missing", 1, &Err).Cid.empty());
    CHECK(!Err.empty());
}

// Teeth: OfPieces folding digests that cannot be those bytes' (one piece short, one too many) must say so, not answer.
TEST(of_pieces_refuses_a_count_that_does_not_fit_the_size)
{
    std::vector<std::array<unsigned char, 32>> D(3);
    CHECK(Cid::OfPieces(D, 2 * P).empty());
    CHECK(Cid::OfPieces(D, 3 * P + 1).empty());
    CHECK(!Cid::OfPieces(D, 3 * P).empty());
    CHECK(!Cid::OfPieces(D, 2 * P + 1).empty());
}

// Teeth: a CRC table or slicing step off by anything gives another check value for the standard input.
TEST(crc32_gives_the_standard_check_value)
{
    CHECK(Build::Crc32(0, "123456789", 9) == 0xCBF43926u);
    const std::string S = Bytes(100003, 9);                  // in two calls as in one
    CHECK(Build::Crc32(Build::Crc32(0, S.data(), 40000), S.data() + 40000, S.size() - 40000) == Build::Crc32(0, S.data(), S.size()));
}

// Teeth: the builder's own path (pieces hashed eight at a time, folded by OfPieces) against CIDs Kubo gave (the same
// answers test_nodefiles holds OfContent to): a tree folded at 175 links, or a level folded early, fails here on its
// own, not only through OfContent, which now folds with the same OfPieces.
TEST(the_builders_hasher_gives_kubos_cids)
{
    const auto Gen = [](size_t N) { std::string B(N, '\0'); for (size_t I = 0; I < N; ++I) B[I] = static_cast<char>(((I * 131) ^ (I >> 9)) & 0xff); return B; };
    const std::pair<size_t, const char *> Want[] = {
        {262145, "QmbfhzgF5fqS9wy7fHdhXKHdkNxJmMAG6Yx3xBq9UFi8H1"},
        {174 * 262144, "QmNvMSEf5Vf14MZjtgPytiwaENzrdaVAc6jnCEaHwojQWb"},
        {174 * 262144 + 5, "QmYpu9fMtTrdV6x9AdgU7Vh1CwTxonTjbBVPvYPucsSuRF"},
        {175 * 262144 * 2 + 77, "QmW8ypoibEkW4yAZ7NCHHNzHEfSW5nqi2S2Rj5oas63MSA"} };
    for (const auto &[N, C] : Want)
    {
        const std::string B = Gen(N);
        Build::PieceHasher H;
        H.Feed(B.data(), B.size());
        CHECK(H.Finish().Cid == std::string(C));
    }
}
