#include "resolve.h"

#include "cid.h"
#include "node10.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <string_view>
#include <unordered_map>

// A NODE'S FILES TAKEN FROM THE MEMBERS OF ANOTHER NODE'S CONTAINERS (spec 25.2; USER 31 December 2026: "The first
// node, with its image, completely describes the image, and all its members, including its decoded ones, into a
// tree… the next node takes that and places it at a path", "taking a directory takes all inside it", and no special
// case for a disc). Given the node that holds the containers (written, with its members listed) and the files another
// node lists, this finds which of those files are members and writes the takes that place them: a folder of members
// where it lines up with a folder of the files (what the folder holds and the node does not have is left out, false),
// single members for what is left. What it gives is a proposal: the caller holds the node written with it to the
// node's own listing before anything is stored.
namespace Build
{
using json = nlohmann::ordered_json;

namespace
{
struct Mem { std::string Addr, Cid; uint64_t Size = 0; };

// A member's path, as its container spells it (%23 '#', %25 '%'), in the spelling a node's FILES key has (25.4)
std::string NodeSpelled(std::string_view P)
{
    std::string O;
    for (size_t I = 0; I < P.size(); ++I)
    {
        char C = P[I];
        if (C == '%' && P.compare(I, 3, "%23") == 0) { C = '#'; I += 2; }
        else if (C == '%' && P.compare(I, 3, "%25") == 0) { C = '%'; I += 2; }
        if (C == '%') O += "%25"; else if (C == '#') O += "%23"; else if (C == ':') O += "%3A"; else O += C;
    }
    return O;
}

std::vector<std::string_view> Split(std::string_view P)
{
    std::vector<std::string_view> Out;
    for (size_t A = 0;;)
    {
        const size_t B = P.find('/', A);
        Out.push_back(P.substr(A, B == std::string_view::npos ? std::string_view::npos : B - A));
        if (B == std::string_view::npos) break;
        A = B + 1;
    }
    return Out;
}

// Where a member's innermost container's contents end in its address ("…#<ENC>": the ':' after it), or npos
size_t ContentsEnd(std::string_view A)
{
    const size_t H = A.rfind('#');
    return H == std::string_view::npos ? H : A.find(':', H);
}
} // namespace

bool TakeMembers(const std::string &ParentFile, const json &Files, std::string *ParentCid, MemberTakes *Out, std::string *Error)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    *Out = MemberTakes();
    // ---- the members the parent lists, in address order
    std::vector<Mem> Ms;
    {
        std::ifstream In(ParentFile, std::ios::binary);
        if (!In) return Fail(ParentFile + ": not written yet");
        std::string Err;
        // (a member of a file the parent holds under a condition is there only when the condition holds: not taken)
        if (!Node10::Read(In, nullptr, [&](const std::string &A, bool Gone, uint64_t Size, const std::string &C) { if (!Gone && A.compare(0, 5, "%WHEN") != 0) Ms.push_back({ A, C, Size }); return true; }, Err))
            return Fail(ParentFile + ": " + Err);
        In.clear();
        In.seekg(0);
        *ParentCid = Cid::OfContent([&](char *B, size_t N) { In.read(B, static_cast<std::streamsize>(N)); return static_cast<size_t>(In.gcount()); });
    }
    if (Ms.empty() || !Files.is_object()) { Out->Rest = Files; return true; }
    std::sort(Ms.begin(), Ms.end(), [](const Mem &A, const Mem &B) { return A.Addr < B.Addr; });
    std::unordered_map<std::string_view, std::vector<uint32_t>> ByCid;
    for (uint32_t I = 0; I < Ms.size(); ++I) ByCid[Ms[I].Cid].push_back(I);
    // ---- the node's files: the ones a member can stand for (a plain [size, CID]); every path it lists
    struct Have { const json *V = nullptr; bool Plain = false; std::string_view Cid; uint64_t Size = 0; int64_t By = -1; };   // By: the member that covers it
    std::unordered_map<std::string, Have> Child;
    std::vector<const std::string *> Order;
    for (auto It = Files.begin(); It != Files.end(); ++It)
    {
        Have H;
        H.V = &It.value();
        if (It.value().is_array() && It.value().size() == 2 && It.value()[0].is_number_unsigned() && It.value()[1].is_string() && It.key().find('#') == std::string::npos)
        { H.Plain = true; H.Cid = It.value()[1].get_ref<const std::string &>(); H.Size = It.value()[0].get<uint64_t>(); }
        const auto [At, New] = Child.emplace(It.key(), H);
        if (New) Order.push_back(&At->first);
    }
    // A file under a folder the node itself removes (null) stays the node's own: a take is laid before the node's own
    // removals, which would take the file away again, while its own file is laid after them.
    {
        std::set<std::string> Nulls;
        for (const auto &[K, H] : Child) if (H.V->is_null()) Nulls.insert(K);
        if (!Nulls.empty())
            for (auto &[K, H] : Child)
            {
                if (!H.Plain) continue;
                for (size_t Cut = K.find('/'); Cut != std::string::npos && H.Plain; Cut = K.find('/', Cut + 1)) if (Nulls.count(K.substr(0, Cut))) H.Plain = false;
            }
    }
    // ---- where a folder of members lines up with a folder of the node: each file a member matches votes, with its
    // bytes, for every pair of folders they share a tail of names under
    std::map<std::pair<std::string, std::string>, uint64_t> Votes;
    for (const std::string *K : Order)
    {
        const Have &H = Child[*K];
        if (!H.Plain) continue;
        const auto C = ByCid.find(H.Cid);
        if (C == ByCid.end()) continue;
        const std::vector<std::string_view> Fc = Split(*K);
        size_t Tried = 0;
        for (uint32_t Mi : C->second)
        {
            const Mem &M = Ms[Mi];
            if (M.Size != H.Size) continue;
            if (++Tried > 64) break;                                 // (a file of bytes that are everywhere: enough folders heard)
            const size_t E = ContentsEnd(M.Addr);
            if (E == std::string::npos) continue;
            const std::string Mp = NodeSpelled(std::string_view(M.Addr).substr(E + 1));
            const std::vector<std::string_view> Mc = Split(Mp), Raw = Split(std::string_view(M.Addr).substr(E + 1));
            size_t Same = 0;
            while (Same < Mc.size() && Same < Fc.size() && Mc[Mc.size() - 1 - Same] == Fc[Fc.size() - 1 - Same]) ++Same;
            for (size_t J = 1; J <= Same; ++J)
            {
                std::string Mf = M.Addr.substr(0, E), Ff;
                for (size_t I = 0; I + J < Raw.size(); ++I) { Mf += I ? '/' : ':'; Mf.append(Raw[I]); }
                for (size_t I = 0; I + J < Fc.size(); ++I) { if (I) Ff += '/'; Ff.append(Fc[I]); }
                Votes[{ std::move(Mf), std::move(Ff) }] += H.Size + 1;
            }
        }
    }
    std::vector<std::pair<uint64_t, std::pair<std::string, std::string>>> Pairs;
    for (auto &[P, V] : Votes) Pairs.emplace_back(V, P);
    std::sort(Pairs.begin(), Pairs.end(), [](const auto &A, const auto &B) {
        if (A.first != B.first) return A.first > B.first;
        if (A.second.first.size() != B.second.first.size()) return A.second.first.size() < B.second.first.size();
        return A.second < B.second; });
    // ---- the takes: the best folders first; a member a take needs is never left out by a later one, and a member
    // left out is no longer there for a later take
    std::vector<std::pair<std::string, std::string>> Takes;         // (a member address, a place), in the order written
    std::set<std::string> Left, Used;
    std::vector<std::string> LeftOrder;
    auto IsLeft = [&](const std::string &A) { return Left.count(A) != 0; };   // (what is left out is always one member, never a folder)
    for (const auto &[Vote, P] : Pairs)
    {
        const std::string &Mf = P.first, &Ff = P.second;
        const std::string Pre = Mf + (Mf.find(':', Mf.rfind('#')) == std::string::npos ? ":" : "/");
        std::vector<std::pair<uint32_t, std::string>> Match;        // (a member, the file it gives)
        std::vector<uint32_t> Extra;
        bool Blocked = false;
        for (auto It = std::lower_bound(Ms.begin(), Ms.end(), Pre, [](const Mem &M, const std::string &S) { return M.Addr < S; });
             It != Ms.end() && It->Addr.compare(0, Pre.size(), Pre) == 0; ++It)
        {
            const std::string_view Rest = std::string_view(It->Addr).substr(Pre.size());
            if (Rest.find('#') != std::string_view::npos) continue;  // (inside a container that is itself a file of the folder)
            if (IsLeft(It->Addr)) continue;                          // (left out already: the take does not give it)
            const uint32_t Mi = static_cast<uint32_t>(It - Ms.begin());
            const std::string Path = Ff.empty() ? NodeSpelled(Rest) : Ff + "/" + NodeSpelled(Rest);
            const auto C = Child.find(Path);
            if (C == Child.end()) { if (Used.count(It->Addr)) { Blocked = true; break; } Extra.push_back(Mi); continue; }
            const Have &H = C->second;
            const bool Right = H.Plain && H.Cid == It->Cid && H.Size == It->Size;
            if (Right) { if (H.By < 0) Match.emplace_back(Mi, Path); continue; }   // (given already: the same bytes again)
            // other bytes at that path: the node's own file is laid over what is taken, unless an earlier take gives the
            // path (this one, later, would lay its own over it), or the node has no plain file there
            if (H.By >= 0 || !H.V->is_array()) { if (Used.count(It->Addr)) { Blocked = true; break; } Extra.push_back(Mi); }
        }
        if (Blocked || Match.empty() || Extra.size() > Match.size()) continue;
        Takes.emplace_back(Mf, Ff);
        for (const auto &[Mi, Path] : Match) { Child[Path].By = Mi; Used.insert(Ms[Mi].Addr); Out->Bytes += Ms[Mi].Size; ++Out->Files; }
        for (uint32_t Mi : Extra) if (Left.insert(Ms[Mi].Addr).second) LeftOrder.push_back(Ms[Mi].Addr);
    }
    // ---- what no folder gave: one member, placed at the file's own path (where the bytes are worth a line of the node)
    for (const std::string *K : Order)
    {
        Have &H = Child[*K];
        if (!H.Plain || H.By >= 0 || H.Size < 1024) continue;
        const auto C = ByCid.find(H.Cid);
        if (C == ByCid.end()) continue;
        for (uint32_t Mi : C->second)
        {
            const Mem &M = Ms[Mi];
            if (M.Size != H.Size || IsLeft(M.Addr)) continue;
            Takes.emplace_back(M.Addr, *K);
            H.By = Mi; Used.insert(M.Addr); Out->Bytes += M.Size; ++Out->Files;
            break;
        }
    }
    // ---- written: each address once (one taken to several places lists them), then what is left out; the files no
    // member gave stay the node's own
    std::vector<std::string> Keys;
    std::map<std::string, std::vector<std::string>> Places;
    for (const auto &[A, F] : Takes)
    {
        std::vector<std::string> &Ps = Places[A];
        if (Ps.empty()) Keys.push_back(A);
        const std::string Place = F.empty() ? std::string("FILES") : "FILES/" + F;
        if (std::find(Ps.begin(), Ps.end(), Place) == Ps.end()) Ps.push_back(Place);
    }
    for (const std::string &A : Keys)
    {
        const std::vector<std::string> &Ps = Places[A];
        Out->Take.emplace_back(*ParentCid + "/FILES/" + A, Ps.size() == 1 ? json(Ps[0]) : json(Ps));
    }
    for (const std::string &A : LeftOrder) Out->Take.emplace_back(*ParentCid + "/FILES/" + A, json(false));
    json::object_t Rest;
    for (const std::string *K : Order) if (const Have &H = Child[*K]; H.By < 0) Rest.emplace_back(*K, *H.V);
    Out->Rest = json(std::move(Rest));
    return true;
}

} // namespace Build
