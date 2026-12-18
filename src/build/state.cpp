#include "state.h"

#include <cstring>

namespace Build
{

namespace {

constexpr char ChunkMagic[4] = { 'V', 'G', 'S', '1' };
constexpr unsigned char KindState = 0xA3;                    // store kind of a state chunk (store.h's kinds go to 0xA2)
constexpr uint64_t Fanout = 64;                              // about one entry in 64 ends a chunk
constexpr size_t MaxChunk = 64 << 10;                        // and never past 64 KiB

void Varint(std::string &O, uint64_t V) { while (V >= 0x80) { O += static_cast<char>(V | 0x80); V >>= 7; } O += static_cast<char>(V); }
bool ReadVarint(std::string_view &S, uint64_t *V)
{
    uint64_t R = 0; int Shift = 0;
    while (!S.empty() && Shift < 64)
    {
        const auto B = static_cast<unsigned char>(S[0]); S.remove_prefix(1);
        R |= uint64_t(B & 0x7f) << Shift; Shift += 7;
        if (!(B & 0x80)) { *V = R; return true; }
    }
    return false;
}
bool ReadBytes(std::string_view &S, std::string_view *Out)
{
    uint64_t N;
    if (!ReadVarint(S, &N) || N > S.size()) return false;
    *Out = S.substr(0, N); S.remove_prefix(N);
    return true;
}

uint64_t Fnv(std::string_view K, uint64_t Salt)
{
    uint64_t H = 0xcbf29ce484222325ull ^ (Salt * 0x9e3779b97f4a7c15ull);
    for (unsigned char C : K) { H ^= C; H *= 0x100000001b3ull; }
    H ^= H >> 33; H *= 0xff51afd7ed558ccdull; H ^= H >> 33;
    return H;
}

std::string EncodeValue(const StateEntry &E)
{
    std::string V(1, static_cast<char>(E.K));
    if (E.K == StateEntry::File)
    {
        Varint(V, E.Size);
        Key K;
        if (KeyOfCid(E.Cid, &K)) { V += '\x01'; V.append(reinterpret_cast<const char *>(K.B.data()), 33); }
        else { V += '\x00'; Varint(V, E.Cid.size()); V += E.Cid; }            // (a CID the store does not key: kept as text)
        Varint(V, E.Mode.size()); V += E.Mode;
    }
    else if (E.K == StateEntry::Link) { Varint(V, E.Target.size()); V += E.Target; }
    return V;
}

bool DecodeValue(std::string_view Key_, std::string_view V, StateEntry *E)
{
    E->Path.assign(Key_);
    if (V.empty()) return false;
    E->K = static_cast<StateEntry::Kind>(V[0]); V.remove_prefix(1);
    E->Size = 0; E->Cid.clear(); E->Mode.clear(); E->Target.clear();
    std::string_view S;
    if (E->K == StateEntry::File)
    {
        if (!ReadVarint(V, &E->Size) || V.empty()) return false;
        const char How = V[0]; V.remove_prefix(1);
        if (How == '\x01') { if (V.size() < 33) return false; Key K; std::memcpy(K.B.data(), V.data(), 33); E->Cid = CidOfKey(K); V.remove_prefix(33); }
        else { if (!ReadBytes(V, &S)) return false; E->Cid.assign(S); }
        if (!ReadBytes(V, &S)) return false;
        E->Mode.assign(S);
        return true;
    }
    if (E->K == StateEntry::Link) { if (!ReadBytes(V, &S)) return false; E->Target.assign(S); return true; }
    return E->K == StateEntry::Folder;
}

// A decoded chunk: its level and its entries (views into the bytes it holds).
struct Chunk
{
    std::string Bytes;
    unsigned Level = 0;
    std::vector<std::pair<std::string_view, std::string_view>> E;
    bool Load(const Table &S, const Key &K)
    {
        if (!S.Get(K, &Bytes) || Bytes.size() < 5 || std::memcmp(Bytes.data(), ChunkMagic, 4) != 0) return false;
        Level = static_cast<unsigned char>(Bytes[4]);
        E.clear();
        std::string_view R(Bytes);
        R.remove_prefix(5);
        while (!R.empty())
        {
            std::string_view K_, V;
            if (!ReadBytes(R, &K_) || !ReadBytes(R, &V)) return false;
            E.emplace_back(K_, V);
        }
        return true;
    }
};

bool ChildOf(std::string_view V, Key *K, uint64_t *Below)
{
    if (V.size() < 33) return false;
    std::memcpy(K->B.data(), V.data(), 33);
    V.remove_prefix(33);
    return ReadVarint(V, Below);
}

} // namespace

std::string StateId(const StateRoot &R)
{
    static const char *X = "0123456789abcdef";
    std::string O = "state:";
    for (size_t I = 1; I < 33; ++I) { O += X[R.B[I] >> 4]; O += X[R.B[I] & 15]; }
    return O;
}

bool ParseStateId(const std::string &Id, StateRoot *R)
{
    if (Id.size() != 6 + 64 || Id.compare(0, 6, "state:") != 0) return false;
    R->B[0] = KindState;
    for (size_t I = 0; I < 32; ++I)
    {
        auto H = [](char C) { return C >= '0' && C <= '9' ? C - '0' : C >= 'a' && C <= 'f' ? C - 'a' + 10 : -1; };
        const int A = H(Id[6 + 2 * I]), B = H(Id[7 + 2 * I]);
        if (A < 0 || B < 0) return false;
        R->B[1 + I] = static_cast<unsigned char>(A * 16 + B);
    }
    return true;
}

// ---- building ------------------------------------------------------------------------------------------------------

StateBuilder::StateBuilder(Table &Store) : S(Store) {}

void StateBuilder::Put(size_t L, const std::string &K, const std::string &V, uint64_t Below)
{
    if (Levels.size() <= L) Levels.resize(L + 1);
    Level &Lv = Levels[L];
    if (Lv.Entries == 0) { Lv.Bytes.assign(ChunkMagic, 4); Lv.Bytes += static_cast<char>(L); Lv.FirstKey = K; Lv.Below = 0; }
    Varint(Lv.Bytes, K.size()); Lv.Bytes += K;
    Varint(Lv.Bytes, V.size()); Lv.Bytes += V;
    ++Lv.Entries; Lv.Below += Below;
    if (Fnv(K, L) % Fanout == 0 || Lv.Bytes.size() >= MaxChunk) Seal(L);
}

std::string StateBuilder::Seal(size_t L)
{
    Level &Lv = Levels[L];
    const Key K = KeyOf(KindState, Lv.Bytes);
    S.Put(K, Lv.Bytes);
    const std::string First = Lv.FirstKey;
    const uint64_t Below = Lv.Below;
    Lv.Entries = 0; Lv.Bytes.clear();
    std::string V(reinterpret_cast<const char *>(K.B.data()), 33);
    Varint(V, Below);
    Put(L + 1, First, V, Below);
    return First;
}

bool StateBuilder::Add(const StateEntry &E)
{
    if (Bad || (N > 0 && !(Last < E.Path))) { Bad = true; return false; }
    Last = E.Path; ++N;
    Put(0, E.Path, EncodeValue(E), 1);
    return true;
}

StateRoot StateBuilder::Finish()
{
    // Seal every level's open chunk from the bottom up; the root is the one chunk left at the top. (A top level whose
    // only entry names one chunk is that chunk: a tree never has a chunk with a single child above the leaves.)
    if (Levels.empty())
    {
        std::string Empty(ChunkMagic, 4); Empty += '\0';
        const Key K = KeyOf(KindState, Empty);
        S.Put(K, Empty);
        return K;
    }
    for (size_t L = 0;; ++L)
    {
        const bool Top = L + 1 == Levels.size();
        Level &Lv = Levels[L];
        if (Top)
        {
            if (L > 0 && Lv.Entries == 1)
            {   // its one entry is the root
                std::string_view R(Lv.Bytes); R.remove_prefix(5);
                std::string_view K_, V; ReadBytes(R, &K_); ReadBytes(R, &V);
                Key K; uint64_t Below; ChildOf(V, &K, &Below);
                return K;
            }
            if (Lv.Entries == 0)
            {   // the level above was made by the last seal of this one... cannot happen for the top; treat as empty
                std::string Empty(ChunkMagic, 4); Empty += static_cast<char>(L);
                const Key K = KeyOf(KindState, Empty); S.Put(K, Empty); return K;
            }
            const Key K = KeyOf(KindState, Lv.Bytes);
            S.Put(K, Lv.Bytes);
            return K;
        }
        if (Lv.Entries > 0) Seal(L);
    }
}

// ---- reading -------------------------------------------------------------------------------------------------------

StateReader::StateReader(const Table &Store, const StateRoot &R) : S(Store), Root(R)
{
    Chunk C;
    if (!C.Load(S, Root)) return;
    Good = true;
    if (C.Level == 0) { Total = C.E.size(); return; }
    for (const auto &[K, V] : C.E) { Key Ck; uint64_t Below = 0; if (ChildOf(V, &Ck, &Below)) Total += Below; }
}

bool StateReader::Get(const std::string &Path, StateEntry *Out) const
{
    Key K = Root;
    for (int Guard = 0; Guard < 64; ++Guard)
    {
        Chunk C;
        if (!C.Load(S, K)) return false;
        if (C.Level == 0)
        {
            for (const auto &[Kk, V] : C.E) if (Kk == Path) return DecodeValue(Kk, V, Out);
            return false;
        }
        size_t Pick = 0;                                      // the last child whose first key is not after Path
        for (size_t I = 0; I < C.E.size(); ++I) { if (C.E[I].first <= Path) Pick = I; else break; }
        uint64_t Below;
        if (C.E.empty() || !ChildOf(C.E[Pick].second, &K, &Below)) return false;
    }
    return false;
}

std::vector<Key> StateReader::Leaves() const
{
    // Only chunks above the leaves are read: a chunk at level 1 names its leaves, which are listed unopened.
    std::vector<Key> Out;
    std::function<void(const Key &)> Walk = [&](const Key &K) {
        Chunk C;
        if (!C.Load(S, K)) return;
        if (C.Level == 0) { Out.push_back(K); return; }      // (only the root can be a leaf read here)
        for (const auto &[Kk, V] : C.E)
        {
            Key Ck; uint64_t Below;
            if (!ChildOf(V, &Ck, &Below)) continue;
            if (C.Level == 1) Out.push_back(Ck); else Walk(Ck);
        }
    };
    if (Good) Walk(Root);
    return Out;
}

void StateReader::ForEach(const std::function<bool(const StateEntry &)> &F) const
{
    ForEachFrom(std::string(), F);
}

void StateReader::ForEachFrom(const std::string &Prefix, const std::function<bool(const StateEntry &)> &F) const
{
    bool Stop = false;
    std::function<void(const Key &)> Walk = [&](const Key &K) {
        Chunk C;
        if (Stop || !C.Load(S, K)) return;
        if (C.Level == 0)
        {
            for (const auto &[Kk, V] : C.E)
            {
                if (Kk < Prefix) continue;
                if (Kk.compare(0, Prefix.size(), Prefix) != 0) { Stop = true; return; }
                StateEntry E;
                if (DecodeValue(Kk, V, &E) && !F(E)) { Stop = true; return; }
            }
            return;
        }
        for (size_t I = 0; I < C.E.size() && !Stop; ++I)
        {
            // skip children that end before Prefix: the next child's first key is still before it
            if (I + 1 < C.E.size() && C.E[I + 1].first < Prefix) continue;
            Key Ck; uint64_t Below;
            if (ChildOf(C.E[I].second, &Ck, &Below)) Walk(Ck);
        }
    };
    if (Good) Walk(Root);
}

void Diff(const Table &Store, const StateRoot &A, const StateRoot &B,
          const std::function<void(const StateEntry *, const StateEntry *)> &F)
{
    const std::vector<Key> La = StateReader(Store, A).Leaves(), Lb = StateReader(Store, B).Leaves();
    size_t Ia = 0, Ib = 0, Pa = 0, Pb = 0;                   // leaf index and entry position on each side
    Chunk Ca, Cb;
    bool HaveA = false, HaveB = false;
    StateEntry Ea, Eb;
    for (;;)
    {
        // Both sides at the start of a chunk they share: skip it whole, unread.
        while (Pa == 0 && Pb == 0 && Ia < La.size() && Ib < Lb.size() && La[Ia] == Lb[Ib]) { ++Ia; ++Ib; HaveA = HaveB = false; }
        if (Ia < La.size() && !HaveA) { HaveA = Ca.Load(Store, La[Ia]); if (!HaveA) { ++Ia; continue; } }
        if (Ib < Lb.size() && !HaveB) { HaveB = Cb.Load(Store, Lb[Ib]); if (!HaveB) { ++Ib; continue; } }
        const bool MoreA = Ia < La.size(), MoreB = Ib < Lb.size();
        if (!MoreA && !MoreB) return;
        auto StepA = [&] { if (++Pa >= Ca.E.size()) { Pa = 0; ++Ia; HaveA = false; } };
        auto StepB = [&] { if (++Pb >= Cb.E.size()) { Pb = 0; ++Ib; HaveB = false; } };
        if (MoreA && Ca.E.empty()) { Pa = 0; ++Ia; HaveA = false; continue; }
        if (MoreB && Cb.E.empty()) { Pb = 0; ++Ib; HaveB = false; continue; }
        if (MoreA && (!MoreB || Ca.E[Pa].first < Cb.E[Pb].first))
        { DecodeValue(Ca.E[Pa].first, Ca.E[Pa].second, &Ea); F(&Ea, nullptr); StepA(); }
        else if (MoreB && (!MoreA || Cb.E[Pb].first < Ca.E[Pa].first))
        { DecodeValue(Cb.E[Pb].first, Cb.E[Pb].second, &Eb); F(nullptr, &Eb); StepB(); }
        else
        {
            if (Ca.E[Pa].second != Cb.E[Pb].second)
            { DecodeValue(Ca.E[Pa].first, Ca.E[Pa].second, &Ea); DecodeValue(Cb.E[Pb].first, Cb.E[Pb].second, &Eb); F(&Ea, &Eb); }
            StepA(); StepB();
        }
    }
}

} // namespace Build
