#include "plan.h"

#include "delta3.h"
#include "node10.h"

#include <algorithm>
#include <cstdio>
#include <set>

// THE RECORD (SPEC_DELTA3; decision 38: the records are the read path, and the whole of it) and the node's ANCHOR
// INDEX, written together in one pass over the base's index and the version's parts, both in address order:
//
//   in the base only, and the node still has it        into the index, as it is
//   in the base only, and the node no longer has it    a line of the record: gone
//   a part that stays                                  into the index, as the base has it
//   any other part                                     a line of the record (how it is made), and into the index
//
// with the folders and links the node adds, changes or drops as lines in their place. Each line is written as it is
// reached: neither the record nor the index is ever held whole.

namespace Build
{

namespace {

// A text file written in stretches.
struct TextOut
{
    std::FILE *F = nullptr;
    std::string T;
    bool Bad = false;
    explicit TextOut(const std::string &Path) : F(std::fopen(Path.c_str(), "wb")) { Bad = !F; }
    ~TextOut() { if (F) std::fclose(F); }
    void Flush() { if (F && !T.empty() && std::fwrite(T.data(), 1, T.size(), F) != T.size()) Bad = true; T.clear(); }
    void Line(const delta3::Entry &E) { delta3::AppendEntry(T, E); if (T.size() >= (4u << 20)) Flush(); }
    bool Close() { Flush(); if (F && std::fclose(F) != 0) Bad = true; F = nullptr; return !Bad; }
};

void Push(std::vector<delta3::Piece> &Out, delta3::Piece &&X)
{
    if (X.b <= X.a) return;
    if (!Out.empty() && Out.back().k == X.k && Out.back().path == X.path && (X.k == delta3::Piece::Zero || Out.back().b == X.a))
    { if (X.k == delta3::Piece::Zero) Out.back().b += X.b - X.a; else Out.back().b = X.b; return; }
    Out.push_back(std::move(X));
}

} // namespace

bool GoneWalk::Node10IsMember(std::string_view Addr) { return Node10::IsMemberAddress(Addr); }

bool WriteRecord(const Plan &P, const BaseOf &Base, NodeOf &Node, const Stream &S, const std::string &Work, std::string *Text,
                 AnchorWriter &Index, std::map<std::string, std::pair<uint8_t, std::string>> *Kinds, std::vector<LaidAt> *Laid,
                 CommitResult &, std::string *Error, uint64_t MaxPieces)
{
    if (!MaxPieces) MaxPieces = delta3::kMaxPieces;
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    using delta3::Piece;
    const Anchor *B = Base.Ix.get();
    const size_t Bn = B ? B->Count() : 0, On = P.Order.size();

    // ---- which of the base's entries the node no longer has: what it removes (a folder: everything under it), and
    // what a part replaces, with everything under it; a part that stays keeps its entry and what is under it. Parts in
    // address order, so a part inside another is decided after it.
    std::vector<bool> Drop(Bn, false);
    if (B)
    {
        auto Fill = [&](size_t A, size_t Z, bool V) { std::fill(Drop.begin() + static_cast<long>(A), Drop.begin() + static_cast<long>(Z), V); };
        for (const std::string &G : Node.Gone)
        {
            if (const size_t At = B->Find(G); At != Anchor::None) Drop[At] = true;
            const auto [U0, U1] = B->Under(G);
            Fill(U0, U1, true);
            Fill(B->Lower(G + "/"), B->Lower(G + "0"), true);        // ('/' + 1)
        }
        // and, where the node's whole state is known, every file of the base that the state does not have, whether or
        // not the node says so with a null. Down a chain of single nodes the two are one (the node's nulls are what its
        // parent's state has and it has not, and the base's record is that state). Over a node that takes several they
        // are not: the base's record holds that node's own files, and one of them may be covered or removed by a node
        // it takes after itself, so no null of this node names it. The record is of the files the commit read: a node
        // that does not compose to them is then caught by its proof, which holds the two to each other.
        if (Node.WantState)
        {
            size_t Si2 = 0;
            for (size_t Bi2 = 0; Bi2 < Bn; ++Bi2)
            {
                const std::string_view A = B->At(Bi2).Addr;
                if (A.find('#') != std::string_view::npos || A.compare(0, 5, "%WHEN") == 0) continue;   // (a part of a container; a file under a condition)
                while (Si2 < Node.State.size() && std::string_view(Node.State[Si2].Path) < A) ++Si2;
                if (Si2 < Node.State.size() && std::string_view(Node.State[Si2].Path) == A && Node.State[Si2].Kind == 0) continue;   // (a folder or a link there is no file)
                Drop[Bi2] = true;
                const auto [U0, U1] = B->Under(A);
                Fill(U0, U1, true);
            }
        }
        for (uint32_t I : P.Order)
        {
            const Part &X = P.Parts[I];
            const bool Stays = X.How == Part::Stays;
            const size_t At = Stays ? X.Ref : B->Find(X.Addr);
            if (At != Anchor::None) Drop[At] = !Stays;
            const auto [U0, U1] = B->Under(X.Addr);
            Fill(U0, U1, !Stays);
        }
    }

    // ---- the node's folders and links: the lines for what it adds, changes or drops
    std::map<std::string, delta3::Entry> KindLines;
    delta3::Record Head;
    Head.node = Node.Cid;
    if (B) { Head.base = 'n'; Head.baseCid = std::string(B->Node()); }
    *Kinds = Base.Kinds;
    if (Node.WantState)
    {
        Kinds->clear();
        std::string Prev;
        std::set<std::string> RootSeen;
        for (const NodeOf::StateLine &S : Node.State)
        {
            if (!Prev.empty() && !(Prev < S.Path)) return Fail("the node's state is not in path order at " + S.Path);
            Prev = S.Path;
            if (S.Kind == 0)
            {
                std::string Root, Rel;
                if (delta3::ServedPath(S.Path, Root, Rel) && RootSeen.insert(Root).second) Head.roots.push_back(Root);
                continue;
            }
            (*Kinds)[S.Path] = { S.Kind, S.Target };
        }
        Head.plain = Node.Plain;
        for (const auto &[Pt, K] : *Kinds)
        {
            const auto W = Base.Kinds.find(Pt);
            if (W != Base.Kinds.end() && W->second == K) continue;
            delta3::Entry E; E.path = Pt; E.kind = K.first; E.target = K.second;
            KindLines.emplace(Pt, std::move(E));
        }
        for (const auto &[Pt, K] : Base.Kinds)
            if (!Kinds->count(Pt)) { delta3::Entry E; E.path = Pt; E.kind = 3; KindLines.emplace(Pt, std::move(E)); }
    }

    // (a file that is now a folder or a link at the same path: the node writes the new value over it, never null, so
    // it is not among what the node removes. The base's entry goes all the same, with everything under it; the line
    // that says what the path is now stands for it, as a reader takes it.)
    if (B)
        for (const auto &[Pt, E] : KindLines)
        {
            if (E.kind == 3) continue;
            if (const size_t At = B->Find(Pt); At != Anchor::None) Drop[At] = true;
            const auto [U0, U1] = B->Under(Pt);
            std::fill(Drop.begin() + static_cast<long>(U0), Drop.begin() + static_cast<long>(U1), true);
        }

    // ---- the walk
    // (the entries first, in a file of their own: the head names the node by its CID, and the node lists the members
    // this walk finds, so its CID is known only at the end)
    const std::string TextPath = Work + "/RECORD.txt", BodyPath = Work + "/RECORD.body", MembersPath = Work + "/members.txt";
    TextOut Out(BodyPath);
    if (Out.Bad) return Fail(BodyPath + ": cannot be written");
    TextOut Mem(MembersPath);
    if (Mem.Bad) return Fail(MembersPath + ": cannot be written");
    // a member of the node: one the record makes (its size and CID are the node's from here on), or one that is gone
    // while its container stays (under a file or a member that is gone itself, it goes without saying)
    GoneWalk Removed;
    auto MemberMade = [&](std::string_view Addr, uint64_t Size, std::string_view Cid) {
        Mem.T.append(Addr); Mem.T += '\t'; Mem.T += std::to_string(Size); Mem.T += '\t'; Mem.T.append(Cid); Mem.T += '\n';
        if (Mem.T.size() >= (4u << 20)) Mem.Flush();
    };
    auto Gone = [&](std::string_view Addr) {
        if (!Removed.Lists(Addr)) return;
        Mem.T.append(Addr); Mem.T += "\t-\n";
        if (Mem.T.size() >= (4u << 20)) Mem.Flush();
    };
    auto KL = KindLines.begin();
    size_t Fi = 0, Si = 0;                                   // (the node's listed files; its state's lines)
    std::string Err;
    // a line of the record at Path (Made: a file's entry or a gone line; null: none, the entry only passes by)
    auto Kinds_ = [&](const std::string_view Path, bool Made) -> bool {
        for (; KL != KindLines.end() && std::string_view(KL->first) < Path; ++KL) Out.Line(KL->second);
        if (KL != KindLines.end() && std::string_view(KL->first) == Path && Made)
        {
            if (KL->second.kind != 3) { Err = KL->first + ": a folder or a link where the delta makes a file"; return false; }
            ++KL;                                            // (dropped as a folder or a link: the line here says what it is now)
        }
        return true;
    };
    // an entry of the node's anchor at Path passes: what the node lists and what its state says are held to it
    auto Passes = [&](std::string_view Path, std::string_view Cid, uint64_t Size, bool *Listed) -> bool {
        *Listed = false;
        for (; Fi < Node.Files.size() && std::string_view(Node.Files[Fi].Path) < Path; ++Fi) { Err = Node.Files[Fi].Path + ": the node lists it, but the commit made no entry for it"; return false; }
        if (Fi < Node.Files.size() && std::string_view(Node.Files[Fi].Path) == Path)
        {
            if (Node.Files[Fi].Cid != Cid || Node.Files[Fi].Size != Size) { Err = Node.Files[Fi].Path + ": the node lists other bytes than the commit read"; return false; }
            *Listed = true; ++Fi;
        }
        if (Node.WantState)
        {
            for (; Si < Node.State.size() && (Node.State[Si].Kind != 0 || std::string_view(Node.State[Si].Path) < Path); ++Si)
                if (Node.State[Si].Kind == 0) { Err = Node.State[Si].Path + ": the node's state has it, its anchor does not"; return false; }
            if (Si < Node.State.size() && std::string_view(Node.State[Si].Path) == Path)
            {
                if (Node.State[Si].Size != Size) { Err = Node.State[Si].Path + ": the node's state has it, its anchor does not"; return false; }
                ++Si;
            }
        }
        return true;
    };
    // bytes [A, Z) of the base's flat anchor, as pieces of its entries
    auto FlatPieces = [&](const std::string &For, uint64_t A, uint64_t Z, std::vector<Piece> &Ps) -> bool {
        size_t K = B ? B->LaidBefore(A) : Anchor::None;
        if (K == Anchor::None || Z > B->FlatSize()) { Err = For + " copies past the end of its base's anchor"; return false; }
        for (; A < Z && K < B->LaidCount(); ++K)
        {
            const Anchor::Entry En = B->At(B->Laid(K));
            const uint64_t End = En.FlatAt + En.Size;
            if (A >= End) continue;
            Piece Q; Q.k = Piece::Base; Q.path.assign(En.Addr); Q.a = A - En.FlatAt; Q.b = std::min(Z, End) - En.FlatAt;
            Push(Ps, std::move(Q));
            A = std::min(Z, End);
        }
        if (A < Z) { Err = For + " copies past the end of its base's anchor"; return false; }
        return true;
    };
    auto OwnPiece = [&](const std::string &For, uint32_t Of, uint64_t A, uint64_t Z, std::vector<Piece> &Ps) -> bool {
        const Part &S = P.Parts[Of];
        if (S.Dropped) { Err = For + " is made of " + S.Addr + ", which is no entry of this node's anchor"; return false; }
        if (Z > S.Size) { Err = For + " reads past the end of " + S.Addr; return false; }
        Piece Q; Q.k = Piece::Own; Q.path = S.Addr; Q.a = A; Q.b = Z;
        Push(Ps, std::move(Q));
        return true;
    };
    auto Entry = [&](const Part &X, bool Listed) -> bool {
        delta3::Entry E;
        // (a member is listed by the node as a file is: FinishNode writes it there, with its size and CID)
        const bool Member = !Listed && Node10::IsMemberAddress(X.Addr);
        E.path = X.Addr; E.size = X.Size; E.cid = X.Cid; E.listed = Listed || Member;
        if (Member) MemberMade(X.Addr, X.Size, X.Cid);
        std::vector<Piece> &Ps = E.m.pieces;
        switch (X.How)
        {
        case Part::Stays:                                    // (listed although the base has it as it is: an entry all the same)
            if (X.Size) { Piece Q; Q.k = Piece::Base; Q.path = X.Addr; Q.a = 0; Q.b = X.Size; Ps.push_back(std::move(Q)); }
            break;
        case Part::FromBase:
            if (X.Size) { Piece Q; Q.k = Piece::Base; Q.path.assign(B->At(X.Ref).Addr); Q.a = 0; Q.b = X.Size; Ps.push_back(std::move(Q)); }
            break;
        case Part::Copy:
            if (X.Size && !OwnPiece(X.Addr, X.Ref, 0, X.Size, Ps)) return false;
            break;
        case Part::Closed:
        {
            const Closing &C = P.Closings[X.Ref];
            E.m.enc = C.Enc + "/" + std::to_string(C.Version);
            E.m.encSize = X.Size;
            for (uint32_t A : C.Args)
            {
                if (P.Parts[A].Dropped) { Err = X.Addr + ": its plugin reads " + P.Parts[A].Addr + ", which is no entry of this node's anchor"; return false; }
                delta3::Ref Rf; Rf.path = P.Parts[A].Addr;
                E.m.args.push_back(std::move(Rf));
            }
            break;
        }
        case Part::Stored: case Part::Ranges: case Part::Joined:
            for (uint32_t J = X.P0; J < X.P0 + X.Pn; ++J)
            {
                const Build::Piece &Pc = P.Pieces[J];
                if (Pc.K == Build::Piece::New) { Piece Q; Q.k = Piece::New; Q.a = Pc.A; Q.b = Pc.B; Push(Ps, std::move(Q)); }
                else if (Pc.K == Build::Piece::Zero) { Piece Q; Q.k = Piece::Zero; Q.a = 0; Q.b = Pc.B - Pc.A; Push(Ps, std::move(Q)); }
                else if (Pc.K == Build::Piece::Flat) { if (!FlatPieces(X.Addr, Pc.A, Pc.B, Ps)) return false; }
                else if (Pc.K == Build::Piece::Base)
                {
                    const Anchor::Entry En = B->At(Pc.Of);
                    if (Pc.B > En.Size) { Err = X.Addr + " reads past the end of " + std::string(En.Addr); return false; }
                    Piece Q; Q.k = Piece::Base; Q.path.assign(En.Addr); Q.a = Pc.A; Q.b = Pc.B; Push(Ps, std::move(Q));
                }
                else if (!OwnPiece(X.Addr, Pc.Of, Pc.A, Pc.B, Ps)) return false;
            }
            break;
        default:
            Err = X.Addr + " (" + X.Cid + "): nothing in this delta or its base makes it";
            return false;
        }
        if (X.How != Part::Closed)
        {   // (every entry adds up to its size: a line that does not is a builder's fault, caught here and not by a reader)
            uint64_t Sum = 0;
            for (const Piece &Q : Ps) Sum += Q.b - Q.a;
            if (Sum != X.Size) { Err = X.Addr + ": its pieces add up to " + std::to_string(Sum) + " bytes, not its " + std::to_string(X.Size); return false; }
            // (and is one a reader takes: Oblivion.esm, 1.17 million records, was written whole and then refused by the proof)
            if (Ps.size() > MaxPieces) { Err = X.Addr + ": in " + std::to_string(Ps.size()) + " pieces, more than a reader takes (" + std::to_string(MaxPieces) + ")"; return false; }
        }
        Out.Line(E);
        return true;
    };

    // where each laid entry's bytes are: an entry of the parent's flat anchor, or a part of the stream
    size_t Sk = 0;                                           // (the stream's parts are in this walk's order)
    auto LayBase = [&](const Anchor::Entry &En) -> bool {
        if (!En.Size) return true;
        const size_t K = B->LaidBefore(En.FlatAt);
        if (K == Anchor::None || B->At(B->Laid(K)).FlatAt != En.FlatAt) { Err = std::string(En.Addr) + ": laid, but not where its base's anchor has it"; return false; }
        Laid->push_back({ false, K });
        return true;
    };
    auto LayPart = [&](uint32_t I, const Part &X) -> bool {
        if (!X.Laid || !X.Size) return true;
        if (X.How == Part::FromBase) return LayBase(B->At(X.Ref));
        while (Sk < S.Parts.size() && S.Parts[Sk] != I) ++Sk;
        if (Sk >= S.Parts.size()) { Err = X.Addr + ": laid, but not in the stream"; return false; }
        Laid->push_back({ true, Sk });
        return true;
    };
    size_t Bi = 0, Oi = 0;
    bool Ok = true, Listed = false;
    while (Ok && (Bi < Bn || Oi < On))
    {
        const Anchor::Entry Be = Bi < Bn ? B->At(Bi) : Anchor::Entry{};
        const Part *X = Oi < On ? &P.Parts[P.Order[Oi]] : nullptr;
        const int C = !X ? -1 : Bi >= Bn ? 1 : Be.Addr.compare(X->Addr);
        if (C < 0)
        {   // in the base only
            if (Drop[Bi])
            {
                // (now a folder or a link: that line, which comes next, is the path's)
                const auto Now = KindLines.find(std::string(Be.Addr));
                if (Now != KindLines.end() && Now->second.kind != 3) Ok = Kinds_(Be.Addr, false);
                else
                {
                    Ok = Kinds_(Be.Addr, true);
                    if (Ok) { delta3::Entry E; E.path.assign(Be.Addr); E.kind = 3; Out.Line(E); Gone(Be.Addr); }
                }
            }
            else
            {
                Ok = Passes(Be.Addr, Be.Cid, Be.Size, &Listed) && Kinds_(Be.Addr, Listed) && Index.Add(Be.Addr, Be.Cid, Be.Size, Be.Laid);
                if (Ok && Be.Laid) Ok = LayBase(Be);
                if (Ok && Listed)
                {   // (the node lists it though the base has it as it is, and the commit did not look at it)
                    delta3::Entry E; E.path.assign(Be.Addr); E.size = Be.Size; E.cid.assign(Be.Cid); E.listed = true;
                    if (Be.Size) { Piece Q; Q.k = Piece::Base; Q.path = E.path; Q.a = 0; Q.b = Be.Size; E.m.pieces.push_back(std::move(Q)); }
                    Out.Line(E);
                }
            }
            ++Bi;
            continue;
        }
        Ok = Passes(X->Addr, X->Cid, X->Size, &Listed);
        if (Ok && X->How == Part::Stays)
        {
            if (C != 0 || Drop[Bi]) { Err = X->Addr + ": it stays, but the base's entry does not"; Ok = false; break; }
            Ok = Kinds_(X->Addr, Listed) && Index.Add(Be.Addr, Be.Cid, Be.Size, Be.Laid) && (!Listed || Entry(*X, true));
            if (Ok && Be.Laid) Ok = LayBase(Be);
        }
        else if (Ok) Ok = Kinds_(X->Addr, true) && Entry(*X, Listed) && Index.Add(X->Addr, X->Cid, X->Size, X->Laid) && LayPart(P.Order[Oi], *X);
        if (C == 0) ++Bi;
        ++Oi;
    }
    if (Ok)
    {
        for (; KL != KindLines.end(); ++KL) Out.Line(KL->second);
        if (Fi < Node.Files.size()) { Err = Node.Files[Fi].Path + ": the node lists it, but the commit made no entry for it"; Ok = false; }
        for (; Ok && Si < Node.State.size(); ++Si) if (Node.WantState && Node.State[Si].Kind == 0) { Err = Node.State[Si].Path + ": the node's state has it, its anchor does not"; Ok = false; }
    }
    if (!Ok) return Fail(Err.empty() ? std::string("the anchor index could not be written") : Err);
    if (!Out.Close() || !Mem.Close()) return Fail(BodyPath + ": the disk is full or failing");
    // ---- the node, with its members; then the record: its head, which names the node, and the entries
    std::string WErr;
    if (!FinishNode(&Node, MembersPath, Work, &WErr)) return Fail(WErr);
    Head.node = Node.Cid;
    Index.SetNode(Node.Cid);
    {
        TextOut Whole(TextPath);
        if (Whole.Bad) return Fail(TextPath + ": cannot be written");
        Whole.T = delta3::RecordHead(Head);
        std::FILE *Bf = std::fopen(BodyPath.c_str(), "rb");
        if (!Bf) return Fail(BodyPath + ": cannot be read back");
        std::string Buf(4u << 20, '\0');
        for (size_t N; (N = std::fread(Buf.data(), 1, Buf.size(), Bf)) > 0;) { Whole.T.append(Buf.data(), N); Whole.Flush(); }
        const bool ReadBad = std::ferror(Bf) != 0;
        std::fclose(Bf);
        if (ReadBad || !Whole.Close()) return Fail(TextPath + ": the disk is full or failing");
    }
    std::remove(BodyPath.c_str());
    std::remove(MembersPath.c_str());
    if (!Index.Finish(&WErr)) return Fail(WErr);
    *Text = TextPath;
    return true;
}

} // namespace Build
