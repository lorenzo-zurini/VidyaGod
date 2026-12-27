#include "plan.h"
#include "keptheap.h"

#include <algorithm>
#include <cctype>
#include <numeric>
#include <string_view>

// RESOLVE: how each part of the version is made, decided once.
//
// In this order, for every part of the anchor, in address order:
//   1. the base holds its bytes at its address              it STAYS: no entry
//   2. the base holds its bytes at another address          FROM THE BASE, whole
//   3. it was found made of other parts                      as found: closed by a plugin, joined from its parts, ranges
//                                                            of the container it is in
//   4. another part of the version has the same bytes       a COPY of it: of the part that is closed or joined, else of
//                                                            the first that is stored, else of the first that is ranges
//   5. otherwise                                             STORED: its bytes go into the version's stream
// A copy of a file or a member brings that part's own parts with it, each at its address under the copy (a container
// found at two paths has its members at both).
//
// Nothing is made of itself: every making names parts by number, so the graph is walked once, and a copy that would
// close a ring is stored instead.

namespace Build
{

uint32_t Plan::Add(Part &&X, uint32_t Up)
{
    // (copied, not moved: the table's own entry, its address and its CID are taken from the heap as kept; what found
    // the part took its strings among buffers that come and go)
    { KeptHere Kept; Parts.push_back(static_cast<const Part &>(X)); }
    X = Part();
    const uint32_t I = static_cast<uint32_t>(Parts.size() - 1);
    Parts[I].Up = Up;
    if (Up != NoPart) { Parts[I].Next = Parts[Up].Child; Parts[Up].Child = I; }
    return I;
}

void Plan::SetPieces(uint32_t I, const std::vector<Piece> &Ps)
{
    Parts[I].P0 = static_cast<uint32_t>(Pieces.size());
    Parts[I].Pn = static_cast<uint32_t>(Ps.size());
    Pieces.insert(Pieces.end(), Ps.begin(), Ps.end());
}

// '%', '#' and ':' escaped; a %variable% (%NAME% or %NAME:word%) left whole.
std::string EncName(const std::string &S)
{
    if (S.find_first_of("%#:") == std::string::npos) return S;
    auto Start = [](char C) { return std::isalpha(static_cast<unsigned char>(C)) || C == '_'; };
    auto Word = [](char C) { return std::isalnum(static_cast<unsigned char>(C)) || C == '_'; };
    std::string Out;
    Out.reserve(S.size() + 8);
    for (size_t I = 0; I < S.size();)
    {
        const char C = S[I];
        if (C == '%')
        {
            size_t J = I + 1;
            if (J < S.size() && Start(S[J]))
            {
                while (J < S.size() && Word(S[J])) ++J;
                if (J < S.size() && S[J] == ':')
                {
                    size_t K = J + 1;
                    while (K < S.size() && Word(S[K])) ++K;
                    if (K > J + 1 && K < S.size() && S[K] == '%') J = K;
                }
                if (J < S.size() && S[J] == '%') { Out.append(S, I, J - I + 1); I = J + 1; continue; }
            }
            Out += "%25";
        }
        else if (C == '#') Out += "%23";
        else if (C == ':') Out += "%3A";
        else Out += C;
        ++I;
    }
    return Out;
}

namespace {

bool Fail(std::string *Error, const std::string &Why) { if (Error) *Error = Why; return false; }

// The anchor's parts in address order; of two at one address with the same bytes, the first found stays and whatever
// named the other names it. Two at one address with different bytes: an archive that lists a name twice.
bool SortParts(Plan &P, std::string *Error)
{
    P.Order.clear();
    for (uint32_t I = 0; I < P.Parts.size(); ++I) if (!P.Parts[I].Dropped) P.Order.push_back(I);
    std::stable_sort(P.Order.begin(), P.Order.end(), [&](uint32_t A, uint32_t B) { return P.Parts[A].Addr < P.Parts[B].Addr; });
    std::unordered_map<uint32_t, uint32_t> Alias;
    size_t W = 0;
    for (size_t K = 0; K < P.Order.size(); ++K)
    {
        const uint32_t I = P.Order[K];
        if (W && P.Parts[P.Order[W - 1]].Addr == P.Parts[I].Addr)
        {
            const uint32_t First = P.Order[W - 1];
            if (P.Parts[First].Cid != P.Parts[I].Cid) return Fail(Error, P.Parts[I].Addr + ": two entries at one address with different bytes");
            P.Parts[I].Dropped = true;
            Alias.emplace(I, First);
            continue;
        }
        P.Order[W++] = I;
    }
    P.Order.resize(W);
    if (Alias.empty()) return true;
    auto Fix = [&](uint32_t &X) { if (const auto A = Alias.find(X); A != Alias.end()) X = A->second; };
    for (Piece &X : P.Pieces) if (X.K == Piece::Own) Fix(X.Of);
    for (Closing &C : P.Closings) for (uint32_t &A : C.Args) Fix(A);
    for (Part &X : P.Parts) if (X.How == Part::Copy) Fix(X.Ref);
    return true;
}

// A copy's own parts: everything under the part it copies, at the same place under the copy.
struct Mirrors
{
    Plan &P;
    const BaseOf &Base;
    std::vector<uint8_t> State;                             // 0 not done, 1 under way, 2 done

    uint32_t Make(uint32_t Under, std::string Addr, std::string_view Cid, uint64_t Size)
    {
        Part T;
        T.Addr = std::move(Addr); T.Cid.assign(Cid); T.Size = Size; T.What = Part::Mirror;
        T.Depth = static_cast<uint8_t>(P.Parts[Under].Depth + 1); T.TopLen = P.Parts[Under].TopLen;
        return P.Add(std::move(T), Under);
    }
    // the base's entries under an address, as parts under X (one X has already is left)
    void OfBase(std::string_view From, uint32_t X, const std::unordered_set<std::string> &Has)
    {
        const auto [A, B] = Base.Ix->Under(From);
        for (size_t E = A; E < B; ++E)
        {
            const Anchor::Entry En = Base.Ix->At(E);
            std::string T = P.Parts[X].Addr;
            T.append(En.Addr.substr(From.size()));
            if (Has.count(T)) continue;
            const uint32_t I = Make(X, std::move(T), En.Cid, En.Size);
            P.Parts[I].How = Part::FromBase; P.Parts[I].Ref = static_cast<uint32_t>(E);
        }
    }
    void OfOwn(uint32_t S, uint32_t X, const std::unordered_set<std::string> &Has)
    {
        std::vector<uint32_t> Kids;
        for (uint32_t C = P.Parts[S].Child; C != NoPart; C = P.Parts[C].Next) if (!P.Parts[C].Dropped) Kids.push_back(C);
        for (auto It = Kids.rbegin(); It != Kids.rend(); ++It)
        {
            const uint32_t C = *It;
            Do(C);                                           // (its own copies first: they are parts under it by then)
            std::string T = P.Parts[X].Addr;
            T.append(P.Parts[C].Addr, P.Parts[S].Addr.size(), std::string::npos);
            if (Has.count(T)) continue;
            const uint32_t I = Make(X, std::move(T), P.Parts[C].Cid, P.Parts[C].Size);
            const bool Based = P.Parts[C].How == Part::Stays || P.Parts[C].How == Part::FromBase;
            P.Parts[I].How = Based ? Part::FromBase : Part::Copy;
            P.Parts[I].Ref = Based ? P.Parts[C].Ref : C;
            static const std::unordered_set<std::string> None;
            OfOwn(C, I, None);
            // (what stays of the base under a part that stays is under the copy too)
            if (P.Parts[C].How == Part::Stays && (P.Parts[C].What == Part::File || P.Parts[C].What == Part::Member))
            {
                std::unordered_set<std::string> Made;
                for (uint32_t K = P.Parts[I].Child; K != NoPart; K = P.Parts[K].Next) Made.insert(P.Parts[K].Addr);
                OfBase(Base.Ix->At(P.Parts[C].Ref).Addr, I, Made);
            }
        }
    }
    void Do(uint32_t X)
    {
        if (X >= State.size()) State.resize(P.Parts.size(), 0);
        if (State[X]) return;
        State[X] = 1;
        const Part::Way How = P.Parts[X].How;
        // (a copy inside the part it copies, a member that is all of its container, has nothing to bring: that part's
        // own parts are where it is already, and laid under it they would hold themselves without end)
        bool Inside = false;
        if (How == Part::Copy) for (uint32_t U = P.Parts[X].Up; U != NoPart && !Inside; U = P.Parts[U].Up) Inside = U == P.Parts[X].Ref;
        if (!Inside && (P.Parts[X].What == Part::File || P.Parts[X].What == Part::Member) && (How == Part::Copy || How == Part::FromBase))
        {
            std::unordered_set<std::string> Has;
            for (uint32_t C = P.Parts[X].Child; C != NoPart; C = P.Parts[C].Next) if (!P.Parts[C].Dropped) Has.insert(P.Parts[C].Addr);
            if (How == Part::FromBase) OfBase(Base.Ix->At(P.Parts[X].Ref).Addr, X, Has);
            else OfOwn(P.Parts[X].Ref, X, Has);
        }
        if (X >= State.size()) State.resize(P.Parts.size(), 0);
        State[X] = 2;
    }
};

// What a part reads: Fn(part) for each.
template <class Fn> void EachInput(const Plan &P, uint32_t I, Fn &&F)
{
    const Part &X = P.Parts[I];
    switch (X.How)
    {
    case Part::Ranges: case Part::Joined:
        for (uint32_t J = X.P0; J < X.P0 + X.Pn; ++J) if (P.Pieces[J].K == Piece::Own) F(P.Pieces[J].Of);
        break;
    case Part::Closed: for (uint32_t A : P.Closings[X.Ref].Args) F(A); break;
    case Part::Copy: F(X.Ref); break;
    default: break;
    }
}

} // namespace

// Nothing made of itself: every ring among the parts is cut where a copy is on it (the copy with the highest number is
// stored instead), in ONE walk of the plan. A ring found, the walk goes back to below the part that was cut and on
// from there; what it had finished stays finished (nothing finished reaches a part still open, so no ring goes
// through it, cut or not). The rings come in the order a walk begun again after each cut would find them, and so do
// the cuts: begun again it was, until 26 December, and every stream of one member (its content is that member, the
// member a copy of the content) is a ring: Bloodborne's tens of thousands of them, times a plan of a million parts.
// False (*Why): a ring with no copy on it.
bool CutRings(Plan &P, std::string *Why)
{
    std::vector<uint8_t> Color(P.Parts.size(), 0);           // 0 not seen, 1 open (on the stack), 2 finished
    struct Frame { uint32_t I; std::vector<uint32_t> In; size_t At; };
    std::vector<Frame> Stack;
    auto Open = [&](uint32_t I) { Frame F{ I, {}, 0 }; EachInput(P, I, [&](uint32_t J) { F.In.push_back(J); }); Color[I] = 1; Stack.push_back(std::move(F)); };
    for (uint32_t Root : P.Order)
        while (!Color[Root])                                 // (again when the root itself was cut: it is a part with no inputs now)
        {
            Open(Root);
            while (!Stack.empty())
            {
                Frame &F = Stack.back();
                if (F.At == F.In.size()) { Color[F.I] = 2; Stack.pop_back(); continue; }
                const uint32_t J = F.In[F.At++];
                if (Color[J] == 2) continue;
                if (Color[J] == 0) { Open(J); continue; }
                // a ring: the stack from J up
                uint32_t Cut = NoPart;
                size_t K = Stack.size();
                while (K-- > 0)
                {
                    const uint32_t I = Stack[K].I;
                    if (P.Parts[I].How == Part::Copy && (Cut == NoPart || I > Cut)) Cut = I;
                    if (I == J) break;
                }
                if (Cut == NoPart) { if (Why) *Why = P.Parts[J].Addr + " is made of itself"; return false; }
                P.Parts[Cut].How = Part::Stored; P.Parts[Cut].Ref = NoPart; P.Parts[Cut].Pn = 0;
                // back to below the cut: it and what was opened through it are not seen yet, and the part that led to
                // it comes to it again
                while (!Stack.empty())
                {
                    const uint32_t I = Stack.back().I;
                    Color[I] = 0;
                    Stack.pop_back();
                    if (I == Cut) break;
                }
                if (!Stack.empty()) --Stack.back().At;
            }
        }
    return true;
}

bool Resolve(Plan &P, const BaseOf &Base, bool Addressed, CommitResult &R, std::string *Error)
{
    // ---- what is of the anchor: a part inside a provider the package made already only when something reads it
    for (Part &X : P.Parts)
    {
        if (X.Probe && !P.SideUsed.count(X.Cid)) X.Dropped = true;
        // an address as the node writes it: its file's gen 10 address, then what places it inside (a source that lists
        // a node given whole names its files by their addresses already: escaped once, not twice)
        if (!Addressed && !X.Dropped && X.Addr.find_first_of("%#:") < X.TopLen)
            X.Addr = X.TopLen >= X.Addr.size() ? EncName(X.Addr) : EncName(X.Addr.substr(0, X.TopLen)) + X.Addr.substr(X.TopLen);
    }
    P.ByLower.clear(); P.MembersOf.clear(); P.Opens.clear();    // (the decoding's tables: done with)
    SetPhase("the plan: sorting its parts");
    if (!SortParts(P, Error)) return false;
    SetPhase("the plan: what the base holds, what is stored, what is a copy");

    // ---- 1 and 2: what the base holds
    if (Base.Ix)
        for (uint32_t I : P.Order)
        {
            Part &X = P.Parts[I];
            const size_t At = Base.Ix->Find(X.Addr);
            if (At != Anchor::None && Base.Ix->At(At).Cid == X.Cid) { X.How = Part::Stays; X.Ref = static_cast<uint32_t>(At); continue; }
            if (!X.Size) continue;
            const size_t El = Base.Ix->FindCid(X.Cid);
            if (El != Anchor::None) { X.How = Part::FromBase; X.Ref = static_cast<uint32_t>(El); }
        }

    // ---- 3 to 5: the version's own bytes
    {
        std::unordered_map<std::string_view, uint32_t> Derived, StoredAt, RangesAt;
        for (uint32_t I : P.Order)
        {
            const Part &X = P.Parts[I];
            if (X.How == Part::Closed || X.How == Part::Joined) Derived.emplace(X.Cid, I);
            else if (X.How == Part::Ranges) RangesAt.emplace(X.Cid, I);
        }
        for (uint32_t I : P.Order)
        {
            Part &X = P.Parts[I];
            if (X.How != Part::Found) continue;
            X.Pn = 0;
            if (!X.Size) { X.How = Part::Stored; continue; }
            if (const auto D = Derived.find(X.Cid); D != Derived.end()) { X.How = Part::Copy; X.Ref = D->second; continue; }
            if (const auto S = StoredAt.find(X.Cid); S != StoredAt.end()) { X.How = Part::Copy; X.Ref = S->second; continue; }
            if (const auto G = RangesAt.find(X.Cid); G != RangesAt.end()) { X.How = Part::Copy; X.Ref = G->second; continue; }
            X.How = Part::Stored;
            StoredAt.emplace(X.Cid, I);
        }
    }

    // ---- nothing made of itself: a copy on a ring is stored instead
    {
        SetPhase("the plan: cutting rings");
        std::string Why;
        if (!CutRings(P, &Why)) return Fail(Error, Why);
    }
    SetPhase("the plan: the parts of copies");

    // ---- a copy's own parts
    {
        Mirrors M{ P, Base, {} };
        const std::vector<uint32_t> Now = P.Order;
        for (uint32_t I : Now) M.Do(I);
        if (P.Parts.size() > M.State.size() || std::any_of(P.Parts.begin(), P.Parts.end(), [](const Part &X) { return X.What == Part::Mirror; }))
        {
            // (a copy's part the base holds at that very address stays, like any part)
            if (Base.Ix)
                for (Part &X : P.Parts)
                    if (X.What == Part::Mirror)
                        if (const size_t At = Base.Ix->Find(X.Addr); At != Anchor::None && Base.Ix->At(At).Cid == X.Cid) { X.How = Part::Stays; X.Ref = static_cast<uint32_t>(At); }
            if (!SortParts(P, Error)) return false;
        }
    }

    // ---- what is laid in the flat anchor: the bytes stored here, and what the base laid that is taken from it
    for (uint32_t I : P.Order)
    {
        Part &X = P.Parts[I];
        X.Laid = (X.How == Part::Stored && X.Size) || (X.How == Part::FromBase && Base.Ix->At(X.Ref).Laid);
        if (X.How == Part::Stored && X.What != Part::Mirror) { ++R.NewFiles; R.NewBytes += X.Size; }
    }
    return true;
}

} // namespace Build
