#include "resolve.h"

#include "cid.h"
#include "delta3.h"
#include "node10.h"
#include "plan.h"
#include "unit.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

// A PACKAGE OF THE FINAL FORMAT AS IT WAS WRITTEN BEFORE 31 DECEMBER 2026, WRITTEN AS IT IS NOW (USER, that day: "the
// members describe the state so they should be in the node", "the same information is now in the deltas. can we move
// it? and keep the functionality?"). Then a node listed its files as full paths and a container's members stood only in
// its delta's record, each with its size and CID. Now the node lists its files as a tree with the members under their
// container, and the record names a member without its size and CID. Nothing is decoded and no stored byte is read
// beyond the record: each delta's new bytes are copied as they are. What changes with the node is its CID, so the
// record's head and everything that names a node (a TAKE, an INTO, a condition) are pointed at the new one.
// The same files a repack of the staged package by this builder writes, where nothing else differs.
namespace Build
{
namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace
{
std::string ReadAll(const std::string &P)
{
    std::ifstream In(P, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(In)), {});
}

std::string CidOfBytes(const std::string &B)
{
    size_t At = 0;
    return Cid::OfContent([&](char *O, size_t N) { const size_t K = std::min(N, B.size() - At); std::memcpy(O, B.data() + At, K); At += K; return K; });
}

// A delta's name beside its node's file (a label with leading dots has them in the node's name only)
std::string UnitOf(const fs::path &Node)
{
    std::string Stem = Node.stem().string();
    while (!Stem.empty() && Stem.front() == '.') Stem.erase(0, 1);
    return (Node.parent_path() / ((Stem.empty() ? std::string("unit") : Stem) + ".vgtz")).string();
}

// A line of a record with every member's name spelled as it is now: a '%' of a name is "%25" (until 31 December 2026 a
// member's name escaped only '#', as "%23", and a '%' stood as itself; the builder's MemberAddr). Inside a field, what
// follows its first '#' is inside a container; a file's own path, before it, is a node's address and stays. A link's
// target is no address. False: nothing to respell.
bool Respell(std::string &L)
{
    if (L.find('%') == std::string::npos || L.find('#') == std::string::npos) return false;
    if (const size_t T = L.find('\t'); T != std::string::npos && L.compare(T + 1, 3, "->\t") == 0) return false;
    std::string O;
    bool Inside = false, Any = false;
    for (size_t I = 0; I < L.size(); ++I)
    {
        const char C = L[I];
        if (C == '\t') Inside = false;
        else if (C == '#') Inside = true;
        if (C == '%' && Inside && L.compare(I, 3, "%23") != 0) { O += "%25"; Any = true; }
        else O += C;
    }
    if (Any) L = std::move(O);
    return Any;
}

// A line's path as the record orders its lines by (a folder's line ends in '/')
std::string_view KeyOf(const std::string &L)
{
    std::string_view K(L.data(), std::min(L.find('\t'), L.size()));
    if (!K.empty() && K.back() == '/') K.remove_suffix(1);
    return K;
}
} // namespace

bool Renode(const std::string &Old, const std::string &Into, std::map<std::string, std::string> *Renamed, RenodeResult *Res, std::string *Error,
            const std::map<std::string, std::string> &Also)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    if (Error) Error->clear();
    std::error_code Ec;
    struct N { fs::path File; std::string Unit, Cid, Base; json J; std::set<std::string> After; };
    std::vector<N> Ns;
    std::vector<fs::path> Files;
    for (const auto &X : fs::directory_iterator(Old, Ec)) Files.push_back(X.path());
    std::sort(Files.begin(), Files.end());
    delta3::Reader Rd;
    for (const fs::path &F : Files)
    {
        if (F.extension() == ".vgtz") continue;
        if (F.extension() != ".json") return Fail(F.string() + ": neither a node nor a delta: a package written anew would lose it");
        N X;
        X.File = F;
        const std::string Bytes = ReadAll(F.string());
        std::string Why;
        X.J = Node10::ParseFlat(Bytes, &Why);
        if (X.J.is_discarded() || !Why.empty()) return Fail(F.string() + ": not a gen 10 node (" + Why + ")");
        X.Cid = CidOfBytes(Bytes);
        X.Unit = UnitOf(F);
        delta3::Record Hd;
        std::string HErr;
        if (!Rd.head(X.Unit, Hd, HErr)) return Fail(X.Unit + ": " + HErr);
        if (Hd.node != X.Cid) return Fail(X.Unit + ": the delta of node " + Hd.node + ", beside " + X.Cid);
        if (Hd.base == 'f') return Fail(X.Unit + ": a delta over a file is not written anew yet");
        if (Hd.base == 'n') X.Base = Hd.baseCid;
        Ns.push_back(std::move(X));
    }
    for (const fs::path &F : Files)
        if (F.extension() == ".vgtz" && std::none_of(Ns.begin(), Ns.end(), [&](const N &X) { return X.Unit == F.string(); })) return Fail(F.string() + ": a delta beside no node");
    // ---- in order: a node after the nodes of the package it names (what it takes, what its delta starts from)
    std::map<std::string, size_t> ByCid;
    for (size_t I = 0; I < Ns.size(); ++I) ByCid[Ns[I].Cid] = I;
    std::map<size_t, std::vector<std::string>> Stands;       // a node: the other CIDs that name it (Also)
    for (const auto &[C, Name] : Also)
    {
        const auto It = std::find_if(Ns.begin(), Ns.end(), [&](const N &X) { return X.File.filename().string() == Name; });
        if (It == Ns.end()) return Fail(Old + ": " + C + " is said to stand for its node " + Name + ", which it does not have");
        if (ByCid.count(C)) continue;                         // (the node's own CID: nothing to say)
        ByCid[C] = static_cast<size_t>(It - Ns.begin());
        Stands[static_cast<size_t>(It - Ns.begin())].push_back(C);
    }
    for (N &X : Ns)
    {
        if (!X.Base.empty()) { if (!ByCid.count(X.Base)) return Fail(X.Unit + ": starts from node " + X.Base + ", which is not in the package"); X.After.insert(X.Base); }
        // (every node of the package it names, wherever: a take of it or of an address of it, an INTO, a condition)
        EachNodeName(X.J, [&](const std::string &C) { if (const auto It = ByCid.find(C); It != ByCid.end() && &Ns[It->second] != &X) X.After.insert(C); });
        // and every node it certainly names is one that is written: of this package, or written before it (Renamed).
        // A name of anything else would be carried into the new library naming nothing.
        for (const std::string &C : NodeReferences(X.J))
            if (!ByCid.count(C) && !Renamed->count(C))
                return Fail(X.File.string() + ": names the node " + C + ", which is neither of its package nor among the nodes written before it");
    }
    std::vector<size_t> Order;
    std::set<size_t> Done;
    while (Order.size() < Ns.size())
    {
        bool Any = false;
        for (size_t I = 0; I < Ns.size(); ++I)
        {
            if (Done.count(I)) continue;
            if (std::any_of(Ns[I].After.begin(), Ns[I].After.end(), [&](const std::string &C) { return !Done.count(ByCid[C]); })) continue;
            Order.push_back(I); Done.insert(I); Any = true;
            break;
        }
        if (!Any) return Fail(Old + ": its nodes name each other in a ring");
    }
    fs::create_directories(Into, Ec);
    if (!fs::is_empty(Into, Ec)) return Fail(Into + ": not empty");
    const std::string Work = Into + "/.vgbuild-renode";
    fs::create_directories(Work, Ec);
    struct Tidy { std::string W; ~Tidy() { std::error_code E; fs::remove_all(W, E); } } TidyWork{ Work };
    *Res = RenodeResult();
    for (size_t I : Order)
    {
        N &X = Ns[I];
        // ---- the node: every name of a node pointed at what it was written as, its files a tree
        json Pointed = PointNode(X.J, *Renamed);
        json Tree = json::object();
        for (const std::string &F : Node10::FieldOrder()) if (Pointed.contains(F)) Tree[F] = Pointed[F];
        std::string Why;
        if (Tree.size() != Pointed.size()) return Fail(X.File.string() + ": a field gen 10 does not have");
        if (!Node10::NestNode(Tree, Why)) return Fail(X.File.string() + ": " + Why);
        if (Why = Node10::Check(Tree); !Why.empty()) return Fail(X.File.string() + ": " + Why);
        NodeOf Node;
        Node.Bytes = Node10::Canonical(Tree);
        // ---- the record: its entries as they are, but a member's line without its size and CID, which go to the
        // list the node is written from; a member that is gone goes there too (GoneWalk: as the builder's walk has it)
        const std::string OldText = Work + "/old.txt", Body = Work + "/RECORD.body", Members = Work + "/members.txt", Text = Work + "/RECORD.txt";
        std::string Err;
        if (!ReadDeltaRecord(X.Unit, OldText, &Err)) return Fail(Err);
        std::vector<std::string> Head;
        uint64_t MembersHere = 0;
        {
            std::ifstream In(OldText, std::ios::binary);
            std::ofstream B(Body, std::ios::binary | std::ios::trunc), M(Members, std::ios::binary | std::ios::trunc);
            if (!In || !B || !M) return Fail(Work + ": cannot be written");
            std::string L;
            bool InHead = true;
            GoneWalk Removed;
            // A member's name with a '%' is spelled another way now ("%25"). The record's lines are in the order of their
            // paths, and so are the builder's by the new spelling. The two orders differ only where a '%' of a name
            // stands beside an escaped '#' ("%23") after the same letters (Fallout 2 holds wa%1xxx1.acm and wa#1xxx1.acm):
            // the lines that share everything up to such a '%' are held together and put in their new order.
            std::string PrevNew;                                     // (the path of the line written last)
            const auto One = [&](const std::string &L) -> bool {
                const std::string NowKey(KeyOf(L));
                if (!PrevNew.empty() && NowKey < PrevNew) return Fail(X.Unit + ": its record's lines are not in the order of their paths at " + NowKey.substr(0, 200));
                PrevNew = NowKey;
                const size_t T1 = L.find('\t');
                if (T1 == std::string::npos) { B << L << '\n'; return true; }                          // (a folder)
                const std::string_view Path(L.data(), T1);
                const size_t T2 = L.find('\t', T1 + 1);
                const std::string_view F1(L.data() + T1 + 1, (T2 == std::string::npos ? L.size() : T2) - T1 - 1);
                if (F1 == "-" && T2 == std::string::npos) { if (Removed.Lists(Path)) { M << Path << "\t-\n"; ++MembersHere; } B << L << '\n'; return true; }
                if (F1 == "=" || F1 == "->")
                {
                    if (F1 == "=" && Node10::IsMemberAddress(Path)) return Fail(X.Unit + ": written in the new form already (" + std::string(Path) + ")");
                    B << L << '\n';
                    return true;
                }
                const size_t T3 = T2 == std::string::npos ? T2 : L.find('\t', T2 + 1);
                if (T3 == std::string::npos || L.compare(T3 + 1, 1, "=") != 0 || (T3 + 2 < L.size() && L[T3 + 2] != '\t')) return Fail(X.Unit + ": a line of its record does not read: " + L.substr(0, 200));
                if (!Node10::IsMemberAddress(Path)) { B << L << '\n'; return true; }                   // (a container's content, what lies between its members, its closing data)
                M << std::string_view(L.data(), T3) << '\n';                                       // address, size, CID
                ++MembersHere;
                B << Path << std::string_view(L.data() + T3, L.size() - T3) << '\n';
                return true;
            };
            //(what a line shares with the lines it may change places with: its path up to the first '%' inside a container)
            const auto Shares = [](const std::string &L) -> std::string {
                const size_t T = std::min(L.find('\t'), L.size()), H = L.find('#');
                if (H == std::string::npos || H >= T) return std::string();
                const size_t P = L.find('%', H);
                return P == std::string::npos || P >= T ? std::string() : L.substr(0, P + 1);
            };
            std::vector<std::string> Held;
            std::string HeldBy;
            const auto Flush = [&]() -> bool {
                std::stable_sort(Held.begin(), Held.end(), [](const std::string &A, const std::string &B2) { return KeyOf(A) < KeyOf(B2); });
                for (const std::string &H : Held) if (!One(H)) return false;
                Held.clear(); HeldBy.clear();
                return true;
            };
            while (std::getline(In, L))
            {
                if (InHead) { if (L.empty()) InHead = false; else Head.push_back(L); continue; }
                const std::string By = Shares(L);                    // (of the line as it was: every line of a group has it)
                Respell(L);
                if (By.empty() || By != HeldBy) { if (!Flush()) return false; }
                if (By.empty()) { if (!One(L)) return false; continue; }
                HeldBy = By;
                Held.push_back(std::move(L));
            }
            if (!Flush()) return false;
            if (InHead) return Fail(X.Unit + ": its record has no end of its head");
            B.flush(); M.flush();
            if (!B || !M) return Fail(Work + ": the disk is full or failing");
        }
        if (!FinishNode(&Node, Members, Work, &Err)) return Fail(X.File.string() + ": " + Err);
        {
            std::ofstream T(Text, std::ios::binary | std::ios::trunc);
            bool SawNode = false;
            for (const std::string &H : Head)
            {
                if (H.rfind("node\t", 0) == 0) { T << "node\t" << Node.Cid << '\n'; SawNode = true; }
                else if (H.rfind("base\tnode\t", 0) == 0)
                {
                    const auto R = Renamed->find(H.substr(10));
                    if (R == Renamed->end()) return Fail(X.Unit + ": starts from node " + H.substr(10) + ", which was not written anew before it");
                    T << "base\tnode\t" << R->second << '\n';
                }
                else T << H << '\n';
            }
            if (!SawNode) return Fail(X.Unit + ": its record names no node");
            T << '\n';
            std::ifstream B(Body, std::ios::binary);
            std::string Buf(4u << 20, '\0');                        // (a stream given an empty buffer to insert calls that a failure)
            while (B.read(Buf.data(), static_cast<std::streamsize>(Buf.size())) || B.gcount() > 0) T.write(Buf.data(), B.gcount());
            T.flush();
            if (!T) return Fail(Text + ": the disk is full or failing");
        }
        const std::string NewUnit = (fs::path(Into) / fs::path(X.Unit).filename()).string(), NewNode = (fs::path(Into) / X.File.filename()).string();
        if (!RewriteDelta(NewUnit, Text, X.Unit, &Err)) return Fail(Err);
        if (!CopyFileAtomic(Node.File, NewNode, &Err)) return Fail(Err);
        (*Renamed)[X.Cid] = Node.Cid;
        Res->Renamed.emplace_back(X.Cid, Node.Cid);
        if (const auto St = Stands.find(I); St != Stands.end())
            for (const std::string &C : St->second) { (*Renamed)[C] = Node.Cid; Res->Renamed.emplace_back(C, Node.Cid); }
        ++Res->Nodes;
        Res->Members += MembersHere;
        Res->NodeBytesBefore += fs::file_size(X.File, Ec);
        Res->NodeBytesAfter += fs::file_size(NewNode, Ec);
        Res->UnitBytesBefore += fs::file_size(X.Unit, Ec);
        Res->UnitBytesAfter += fs::file_size(NewUnit, Ec);
    }
    return true;
}

} // namespace Build
