#include "plan.h"

#include "parallel.h"
#include "vgdelta.h"

#include <algorithm>
#include <cstring>
#include <filesystem>

#include <fcntl.h>
#include <unistd.h>

// THE STREAM (PLAN_REBUILD 4d, decisions 25 to 27): every part of the version that is stored, in address order, end to
// end, matched over the parent's flat anchor and over the stream's own earlier files. What matches is a copy (of the
// anchor, by place; of an earlier part, by number); the rest is the delta's new bytes.
//
// Nothing is laid end to end on disk (26 December): the stream is its parts' bytes where they lie in the version's
// arena, the anchor its entries' bytes where the versions before left theirs, and the matcher reads both as stretches.
// The new bytes are stretches of the parts too, compressed from there straight into the delta's file.

namespace Build
{

namespace fs = std::filesystem;

// The shortest copy a part takes from the version's own earlier parts: a shorter one is not worth a piece, its bytes
// go with the new ones, where zstd finds what repeats nearby. (Need for Speed: Most Wanted's first version had 2.06
// million copies of 256 to 511 bytes: a record of 211 MB. 24 December)
static constexpr uint64_t kMinOwnCopy = 4096;
// The shortest copy taken from the base's anchor: the same. A copy is a piece of its file, and a piece of the base is
// read where the base keeps it: a frame of a quarter MiB of another delta decompressed, for 256 bytes. (Frostpunk's
// 2025 version over its 2022 one, 27 December: 1,394,589 copies of under 512 bytes, 357 MB of 20 GB saved, one texture
// archive's member in 253,576 pieces; its build of 25 December failed the proof for having more parts than a file
// may. With any match taken, as it was, DOOM II is 0.4% smaller.)
static constexpr uint64_t kMinBaseCopy = 4096;

namespace {
// Stretches back to back, compared in place.
struct Seq
{
    const std::vector<vgdelta::Span> &V;
    std::vector<uint64_t> Start;
    explicit Seq(const std::vector<vgdelta::Span> &V_) : V(V_) { Start.reserve(V.size() + 1); uint64_t T = 0; for (const auto &X : V) { Start.push_back(T); T += X.n; } Start.push_back(T); }
    uint64_t Total() const { return Start.back(); }
    size_t At(uint64_t O) const { return static_cast<size_t>(std::upper_bound(Start.begin(), Start.end() - 1, O) - Start.begin()) - 1; }
};
bool Same(const Seq &A, uint64_t a, const Seq &B, uint64_t b, uint64_t N)
{
    if (!N) return true;
    if (a + N > A.Total() || b + N > B.Total()) return false;
    size_t Ka = A.At(a), Kb = B.At(b);
    while (N)
    {
        while (a - A.Start[Ka] >= A.V[Ka].n) ++Ka;
        while (b - B.Start[Kb] >= B.V[Kb].n) ++Kb;
        const uint64_t Oa = a - A.Start[Ka], Ob = b - B.Start[Kb];
        const uint64_t K = std::min({ N, A.V[Ka].n - Oa, B.V[Kb].n - Ob });
        if (std::memcmp(A.V[Ka].p + Oa, B.V[Kb].p + Ob, static_cast<size_t>(K)) != 0) return false;
        a += K; b += K; N -= K;
    }
    return true;
}
}

bool StoreNew(Plan &P, Source &Src, const BaseOf &Base, const CommitOptions &O, Arena &Ar, Stream *S, CommitResult &R, std::string *Error)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    S->Parts.clear(); S->At.clear(); S->Bytes.clear(); S->Hashes.clear(); S->New.clear(); S->NewN = 0;
    uint64_t Total = 0;
    for (uint32_t I : P.Order)
        if (P.Parts[I].How == Part::Stored && P.Parts[I].Size) { S->Parts.push_back(I); S->At.push_back(Total); Total += P.Parts[I].Size; }
    S->At.push_back(Total);
    if (S->Parts.empty()) return true;
    const size_t N = S->Parts.size();

    // ---- each part's bytes at hand, in the arena: one read out of old storage or decoded is there already; one
    // mapped from a file of its own (a folder's) is copied in, and its mapping let go (a folder of a million files is
    // not a million mappings held to the end)
    S->Bytes.resize(N);
    SetPhase("reading what is stored");
    {
        std::vector<std::string> SErr(N);
        const unsigned T = std::max(1u, O.Threads ? static_cast<unsigned>(std::min<size_t>(N, O.Threads)) : Parallel::Threads(N));
        Parallel::Run<Parallel::NoState>(N, T, [&](Parallel::NoState &, size_t K) {
            Part &X = P.Parts[S->Parts[K]];
            std::shared_ptr<Flat> F = X.Bytes;
            std::string BE;
            bool Fresh = false;
            if (!F && X.S) { F = std::shared_ptr<Flat>(Src.Bytes(*X.S, &BE)); Fresh = true; }
            if (!F) { SErr[K] = X.Addr + ": its bytes do not read" + (BE.empty() ? "" : ": " + BE); return; }
            if (F->N != X.Size) { SErr[K] = X.Addr + ": changed while it was committed"; return; }
            // (a file known by its recipe was not read when the version was prepared: read only now, its bytes are held to
            // the CID they are stored by. Nothing is stored that was not hashed)
            if (Fresh && HashBytes(F->P, F->N, 1, nullptr).Cid != X.Cid) { SErr[K] = X.Addr + ": its source makes other bytes than " + X.Cid; return; }
            unsigned Ln = 0; uint64_t Off = 0;
            if (!Ar.Where(F->P, &Ln, &Off))
            {
                unsigned char *To = Ar.Take(F->N);
                if (!To) { SErr[K] = X.Addr + ": no room on the builder's disk"; return; }
                std::memcpy(To, F->P, static_cast<size_t>(F->N));
                F = std::make_shared<Flat>(To, F->N, -1, false);
            }
            X.Bytes = F;
            S->Bytes[K] = { F->P, F->N };
        });
        for (const std::string &X : SErr) if (!X.empty()) return Fail(X);
    }
    // (where the matcher leaves each part's window hashes: in the arena, kept with the part's bytes for the version's
    // children; 8 bytes a window, a thirty-second of what is stored)
    S->Hashes.assign(N, nullptr);
    for (size_t K = 0; K < N; ++K)
        if (const uint64_t W = S->Bytes[K].n / vgdelta::kWindow)
        {
            S->Hashes[K] = reinterpret_cast<uint64_t *>(Ar.Take(W * 8));
            if (!S->Hashes[K]) return Fail("no room on the builder's disk");
        }
    const std::vector<vgdelta::Span> BaseSpans = Base.Spans();
    const Seq Bq(BaseSpans), Tq(S->Bytes);
    const uint64_t AN = Bq.Total();

    // ---- the match: the stream cut where its parts end, in runs of 4 MiB or more, and inside a part of 16 MiB or
    // more every 8 MiB, so what it finds depends on the bytes and never on the machine or on where they lie
    std::vector<uint64_t> Cuts;
    {
        uint64_t Last = 0;
        for (size_t K = 0; K < N; ++K)
        {
            const uint64_t B0 = S->At[K + 1];
            while (B0 - Last >= (16u << 20)) { Last += 8u << 20; Cuts.push_back(Last); }
            if (B0 - Last >= (4u << 20)) { Cuts.push_back(B0); Last = B0; }
        }
    }
    SetPhase("matching over the base and the version's own files");
    std::vector<uint64_t> Starts(S->At.begin(), S->At.end() - 1);
    std::vector<vgdelta::Match> Found;
    std::string DErr;
    if (!vgdelta::MatchSegments(BaseSpans, S->Bytes, Cuts, O.Threads, Found, DErr, &Starts, &S->Hashes)) return Fail("the anchor match: " + DErr);
    {
        uint64_t MinOwn = kMinOwnCopy, MinBase = kMinBaseCopy;
        if (const char *Ev = std::getenv("VG_MIN_OWN_COPY")) MinOwn = std::strtoull(Ev, nullptr, 10);
        if (const char *Ev = std::getenv("VG_MIN_BASE_COPY")) MinBase = std::strtoull(Ev, nullptr, 10);
        std::vector<vgdelta::Match> Kept;
        Kept.reserve(Found.size());
        for (const vgdelta::Match &M : Found)
        {
            const bool Lit = !M.copy || (M.src >= AN ? M.len < MinOwn : M.len < MinBase);
            if (Lit && !Kept.empty() && !Kept.back().copy) Kept.back().len += M.len;
            else if (Lit) Kept.push_back({ false, M.len, 0 });
            else Kept.push_back(M);
        }
        Found.swap(Kept);
    }

    // ---- every stretch of the stream as a copy or as a place in the new bytes; the new bytes as stretches of the parts
    struct Seg { bool Copy; uint64_t T, N, Src; };
    std::vector<Seg> Segs;
    Segs.reserve(Found.size());
    {
        uint64_t NewAt = 0, At = 0;
        size_t Pk = 0;                                       // (the part the stream's place At is in)
        for (const vgdelta::Match &M : Found)
        {
            uint64_t So = M.src;
            if (M.copy && So + M.len > AN + At) return Fail("the anchor match: a copy past what is before it");
            if (At + M.len > Total) return Fail("the anchor match does not cover the stream");
            if (!M.copy)
            {
                So = NewAt;
                for (uint64_t A = At, Z = At + M.len; A < Z;)
                {
                    while (S->At[Pk + 1] <= A) ++Pk;
                    const uint64_t K = std::min(Z, S->At[Pk + 1]) - A;
                    S->New.push_back({ S->Bytes[Pk].p + (A - S->At[Pk]), K });
                    A += K;
                }
                NewAt += M.len;
            }
            if (M.copy && So < AN && So + M.len > AN)
            {   // (from the anchor's end into the version's own first bytes: cut where the anchor ends)
                const uint64_t N1 = AN - So;
                Segs.push_back({ true, At, N1, So });
                Segs.push_back({ true, At + N1, M.len - N1, AN });
            }
            else Segs.push_back({ M.copy, At, M.len, So });
            At += M.len;
        }
        if (At != Total) return Fail("the anchor match does not cover the stream");
        S->NewN = NewAt;
    }
    SetPhase("checking every copy against its source");
    for (const Seg &G : Segs)                                // (checked as they are made: every copy is the anchor's bytes, or the stream's own before it)
        if (G.Copy && !(G.Src < AN ? Same(Tq, G.T, Bq, G.Src, G.N) : Same(Tq, G.T, Tq, G.Src - AN, G.N)))
            return Fail("the anchor match: a copy that is not the anchor's bytes");

    // ---- each part's pieces
    SetPhase("the pieces of each part");
    size_t S0 = 0;
    std::vector<Piece> Ps;
    for (size_t K = 0; K < N; ++K)
    {
        const uint64_t A0 = S->At[K], B0 = S->At[K + 1];
        while (S0 < Segs.size() && Segs[S0].T + Segs[S0].N <= A0) ++S0;
        Ps.clear();
        auto Put = [&](Piece::Kind Kd, uint32_t Of, uint64_t From, uint64_t To) {
            if (!Ps.empty() && Ps.back().K == Kd && Ps.back().Of == Of && Ps.back().B == From) { Ps.back().B = To; return; }   // (on from the last: one piece)
            Ps.push_back({ Kd, Of, From, To });
        };
        for (size_t J = S0; J < Segs.size() && Segs[J].T < B0; ++J)
        {
            const uint64_t Lo = std::max(A0, Segs[J].T), Hi = std::min(B0, Segs[J].T + Segs[J].N);
            if (Hi <= Lo) continue;
            if (Segs[J].Copy && Segs[J].Src >= AN)
            {   // the version's own bytes, earlier in the stream: by the parts that hold them
                uint64_t Fa = Segs[J].Src - AN + (Lo - Segs[J].T);
                const uint64_t Fb = Fa + (Hi - Lo);
                if (Fb > A0) return Fail(P.Parts[S->Parts[K]].Addr + ": the anchor match copies from the file itself");
                size_t Q = static_cast<size_t>(std::upper_bound(S->At.begin(), S->At.end() - 1, Fa) - S->At.begin()) - 1;
                for (; Fa < Fb; ++Q)
                {
                    const uint64_t E1 = std::min(Fb, S->At[Q + 1]);
                    if (E1 <= Fa) continue;
                    Put(Piece::Own, S->Parts[Q], Fa - S->At[Q], E1 - S->At[Q]);
                    Fa = E1;
                }
                continue;
            }
            const uint64_t From = Segs[J].Src + (Lo - Segs[J].T);
            Put(Segs[J].Copy ? Piece::Flat : Piece::New, 0, From, From + (Hi - Lo));
        }
        P.SetPieces(S->Parts[K], Ps);
    }
    R.Patched = 1;
    return true;
}

} // namespace Build
