#include "fold.h"
#include "varsubst.h"   // EvaluateCondition / RenderValue — the one condition grammar and render formats

#include <algorithm>
#include <deque>
#include <cctype>
#include <optional>
#include <set>
#include <tuple>
#include <unordered_set>

namespace Fold
{

MapProbeFn &MapProbe() { static MapProbeFn F; return F; }

namespace
{

const std::vector<std::string> &TypeKeys()
{
    static const std::vector<std::string> K = { "ZIP", "FILE", "DELTA", "CODED", "VIEW", "TREE", "CIDS", "MAP", "DIR", "NODE", "EDIT", "REG", "VARS", "ENV",
                                                "DLL", "EXEC", "KEEP", "INTO" };
    return K;
}

bool IsContent(const std::string &T) { return T == "ZIP" || T == "FILE" || T == "DELTA" || T == "CODED" || T == "VIEW" || T == "TREE" || T == "CIDS" || T == "MAP" || T == "DIR"; }

std::string Lower(std::string S)
{
    std::transform(S.begin(), S.end(), S.begin(), [](unsigned char C) { return static_cast<char>(std::tolower(C)); });
    return S;
}

std::string Str(const json &V)
{
    if (V.is_string()) return V.get<std::string>();
    if (V.is_null()) return std::string();
    return V.dump();
}

//%KEY% / %KEY:format% substitution; an unknown token stays as written, an unmatched '%' ends substitution. The
//same grammar as VarSubst::StringVariableSubstitution, without its per-token logging: the fixpoint below meets
//not-yet-resolved tokens on every pass by design.
std::string Subst(const std::string &S, const Vars &V)
{
    std::string Out;
    size_t Pos = 0;
    while (Pos < S.size())
    {
        const size_t A = S.find('%', Pos);
        if (A == std::string::npos) { Out += S.substr(Pos); break; }
        const size_t B = S.find('%', A + 1);
        if (B == std::string::npos) { Out += S.substr(Pos); break; }
        Out += S.substr(Pos, A - Pos);
        if (B == A + 1) { Out += "%%"; Pos = B + 1; continue; }   // a literal '%', kept for the final substitution
        const std::string Tok = S.substr(A + 1, B - A - 1);
        const size_t C = Tok.find(':');
        const std::string Key = C == std::string::npos ? Tok : Tok.substr(0, C);
        const std::string Fmt = C == std::string::npos ? std::string() : Tok.substr(C + 1);
        const auto It = V.find(Key);
        if (It != V.end()) Out += VarSubst::RenderInsert(It->second, Fmt, V, /*KeepEscapes=*/true);
        else { Out += '%'; Out += Tok; Out += '%'; }
        Pos = B + 1;
    }
    return Out;
}

//A layer WHEN that may name node CIDs: a named node holds when it is in the composition (beneath this point, or one of
//the parts selected for the launch).
bool When(const json &Expr, const Vars &V, const VarSubst::Presence &Present)
{
    return !Expr.is_string() || VarSubst::EvaluateCondition(Expr.get<std::string>(), V, Present);
}

std::pair<std::string, std::string> NsPath(const std::string &Addr)
{
    const size_t S = Addr.find('/');
    if (S == std::string::npos) return { Addr, std::string() };
    return { Addr.substr(0, S), Addr.substr(S + 1) };
}

//An anchored path (a %Anchor% or a drive) stays where it is; anything else is relative to its placement.
bool IsAbsolute(const std::string &P)
{
    std::string Head;
    if (P.size() >= 2 && P[0] == '%')
    {
        const size_t E = P.find('%', 1);
        if (E == std::string::npos || E == 1) return false;
        Head = P.substr(0, E + 1);
    }
    else if (P.size() >= 2 && std::isalpha(static_cast<unsigned char>(P[0])) && P[1] == ':') Head = P.substr(0, 2);
    else return false;
    return P.size() == Head.size() || P[Head.size()] == '/';
}

std::string Place(const std::string &P, const std::string &Prefix)
{
    if (Prefix.empty() || IsAbsolute(P)) return P;
    return Prefix + (P.empty() ? std::string() : "/" + P);
}

std::optional<std::string> TakeMatch(const std::string &Addr, const std::string &Sel)
{
    //the EXEC tree (09): a subtree is kept at its own address; REG addresses are one key path, its keys separated by
    //backslashes (07): a key selects itself and every key below it; facts are never re-rooted
    if (Addr.compare(0, 5, "EXEC/") == 0 && Sel.compare(0, 5, "EXEC/") == 0)
    {
        std::string B = Sel; while (!B.empty() && B.back() == '/') B.pop_back();
        if (Addr == B || Addr.compare(0, B.size() + 1, B + "/") == 0) return Addr.substr(5);
        return std::nullopt;
    }
    if (Addr.compare(0, 4, "REG/") == 0 && Sel.compare(0, 4, "REG/") == 0)
    {
        std::string B = Sel; while (!B.empty() && (B.back() == '/' || B.back() == '\\')) B.pop_back();
        const std::string LA = Lower(Addr), LB = Lower(B);
        if (B == "REG" || LA == LB || LA.compare(0, LB.size() + 1, LB + "\\") == 0) return Addr.substr(4);
        return std::nullopt;
    }
    if (Sel == Addr)
    {
        const size_t S = Addr.rfind('/');
        return S == std::string::npos ? std::string() : Addr.substr(S + 1);
    }
    const bool Contents = !Sel.empty() && Sel.back() == '/';
    const std::string Base = Contents ? Sel.substr(0, Sel.size() - 1) : Sel;
    if (Addr.compare(0, Base.size() + 1, Base + "/") == 0)
    {
        const std::string Rest = Addr.substr(Base.size() + 1);
        if (Contents || Base.find('/') == std::string::npos) return Rest;       // contents, or a whole namespace
        return Base.substr(Base.rfind('/') + 1) + "/" + Rest;                    // a directory keeps its own name
    }
    return std::nullopt;
}

//What one TAKE keeps of an address, renamed; nullopt = not taken.
std::optional<std::string> Taken(const json &Take, const std::string &Addr)
{
    if (Take.is_null()) return Addr;                                     // (no TAKE: all; an empty one: nothing)
    for (const auto &Sel : Take)
    {
        if (Sel.is_array() && Sel.size() == 2)
        {
            const std::string Src = Str(Sel[0]);
            std::string Dst = Str(Sel[1]);
            const std::string Ns = Src.substr(0, Src.find('/'));
            if (Dst.compare(0, Ns.size() + 1, Ns + "/") != 0) Dst = Ns + "/" + Dst;
            if (Addr == Src) return Dst;
            std::string S2 = Src;
            while (!S2.empty() && S2.back() == '/') S2.pop_back();
            if (Addr.compare(0, S2.size() + 1, S2 + "/") == 0) return Dst + Addr.substr(S2.size());
        }
        else if (Sel.is_string())
        {
            const std::string S = Sel.get<std::string>();
            if (auto R = TakeMatch(Addr, S)) return S.substr(0, S.find('/')) + (R->empty() ? std::string() : "/" + *R);
        }
    }
    return std::nullopt;
}

//Gen 10's TAKE false (25.2: "false leaves it out"), lowered to a NODE layer's LEAVE: an address of the node the layer
//does not bring. An entry is an address as TAKE writes one: a file or a folder (FILES/<path>: it and everything below
//it), a registry key (REG/[<arch>/]<key>: the key, its subkeys and its values; REG/[<arch>/]<key>#<value>: that value
//alone; without an arch, every arch), an entry of a fact (VARS/<name>, ENV/<name>, DLL/<name>, EXEC/<label>[/<field>…])
//or a kept address (KEEP/<address>). Arch: the bitness a registry address is written for ("" when there is none: any).
//Files, the registry and DLL names ignore ASCII case, as the file system, the validator and the reference resolver do
//(a hide in VidyaGodFS is matched without case too); an option, a variable and an entry are their names exactly.
bool LeaveMatch(std::string Sel, const std::string &Addr, const std::string &Arch)
{
    while (!Sel.empty() && Sel.back() == '/') Sel.pop_back();
    if (Sel.empty()) return false;
    //below a registry key: its subkeys (\\) and its values (#); a value selects itself alone
    const auto RegUnder = [](const std::string &K, const std::string &A) {
        const std::string LK = Lower(K), LA = Lower(A);
        if (LA == LK) return true;
        if (LK.find('#') != std::string::npos) return false;
        return LA.compare(0, LK.size() + 1, LK + "\\") == 0 || LA.compare(0, LK.size() + 1, LK + "#") == 0;
    };
    if (Sel == "REG" || Sel.compare(0, 4, "REG/") == 0)
    {
        if (Addr.compare(0, 4, "REG/") != 0) return false;
        std::string K = Sel.size() > 4 ? Sel.substr(4) : std::string();
        if (K == "32" || K == "64" || K.compare(0, 3, "32/") == 0 || K.compare(0, 3, "64/") == 0)
        {
            if (!Arch.empty() && K.compare(0, 2, Arch) != 0) return false;
            K = K.size() > 3 ? K.substr(3) : std::string();
        }
        return K.empty() || RegUnder(K, Addr.substr(4));
    }
    if (Sel.compare(0, 9, "KEEP/REG/") == 0)
        return Addr.compare(0, 9, "KEEP/REG/") == 0 && RegUnder(Sel.substr(9), Addr.substr(9));
    const bool Ci = Sel.compare(0, 5, "FILES") == 0 || Sel.compare(0, 3, "DLL") == 0 || Sel.compare(0, 4, "KEEP") == 0;
    const std::string S = Ci ? Lower(Sel) : Sel, A = Ci ? Lower(Addr) : Addr;
    return A == S || A.compare(0, S.size() + 1, S + "/") == 0;
}

bool LeaveHas(const json &Leave, const std::string &Addr, const std::string &Arch)
{
    if (!Leave.is_array()) return false;
    for (const auto &L : Leave) if (L.is_string() && LeaveMatch(L.get<std::string>(), Addr, Arch)) return true;
    return false;
}

//A VIEW is how an occurrence's addresses reach the root: its [TAKE, TARGET] steps, innermost first — the NODE layer
//that brought it in, then that node's own view. Facts go through the takes only (never re-rooted); FILES addresses
//go through each take and then its placement, so an outer TAKE sees an inner node's files where they landed. A view
//is a shared list (one step per expansion, like the occurrence chain): chains 900 deep must not copy it per level.
struct Step
{
    const json *Take;                       // the NODE layer's TAKE (nullptr: none)
    std::string At;                         // its TARGET's path ("" = placed where the container is)
    std::shared_ptr<const Step> Next;       // the container's view
    bool AnyTake;                           // this step or one outside it takes (or leaves something out)
    bool FilesOnly = false;                 // a part's footprint (its INTO's TAKE): it places files, never filters facts
    const json *Leave = nullptr;            // the NODE layer's LEAVE: the addresses of the node it does not bring
};
using View = std::shared_ptr<const Step>;

//(an empty TAKE takes NOTHING: USER 2026-11-27 "no TAKE = all, TAKE = exactly that"; a NODE so named is read for its bytes
// only, a FLAC holder's disc: the Golden Pass, 2026-11-29)
bool Takes(const json *T) { return T && !T->is_null(); }

//A NODE layer's LEAVE (gen 10's TAKE false under a broader take, 25.2): the list, or nullptr when it has none.
const json *LeaveOf(const json &L)
{
    return L.contains("LEAVE") && L["LEAVE"].is_array() && !L["LEAVE"].empty() ? &L["LEAVE"] : nullptr;
}

View Within(const View &V, const json *Take, std::string At, bool FilesOnly = false, const json *Leave = nullptr)
{
    return std::make_shared<const Step>(Step{ Take, std::move(At), V, Takes(Take) || Leave || (V && V->AnyTake), FilesOnly, Leave });
}

bool ViewTakes(const View &V) { return V && V->AnyTake; }

//A footprint's TAKE as a NODE's would read it: a file or a folder it names STAYS where it is (a NODE's TAKE left-strips
//it under its TARGET; a footprint has no TARGET: what it does not rename keeps its place), so each such selection is
//the pair that names it as itself; the whole namespace and pairs stay as they are.
json FootprintTake(const json &Take)
{
    json Out = json::array();
    for (const auto &Sel : Take)
    {
        if (!Sel.is_string()) { Out.push_back(Sel); continue; }
        std::string S = Sel.get<std::string>();
        while (!S.empty() && S.back() == '/') S.pop_back();
        if (S.find('/') == std::string::npos) Out.push_back(S);            // "FILES": every file, where it is
        else Out.push_back(json::array({ S, S }));
    }
    return Out;
}

std::string ViewKey(const View &V)
{
    if (!ViewTakes(V)) return std::string();
    std::string K;
    for (const Step *S = V.get(); S; S = S->Next.get())
    {
        K += S->FilesOnly ? "F" : ""; K += Takes(S->Take) ? S->Take->dump() : "-"; K += '\x1e'; K += S->At;
        if (S->Leave) { K += '\x1e'; K += S->Leave->dump(); }
        K += '\x1d';
    }
    return K;
}

json ViewJson(const View &V)
{
    json A = json::array();
    for (const Step *S = V.get(); S; S = S->Next.get())
    {
        json St = json::array({ Takes(S->Take) ? *S->Take : json(), S->At });
        if (S->Leave) St.push_back(*S->Leave);                          // [TAKE, TARGET, LEAVE]
        A.push_back(std::move(St));
    }
    return A;
}

//Is Addr (in the step's node's coordinates) left out by the step's LEAVE? Kept: Addr is a KEEP's address and this the
//rest of it (a value's "#<name>"): a KEEP entry leaves it out, and so does its file left out (the reference resolver
//places a KEEP of a node's files where its files go). A footprint leaves nothing out.
bool LeftOut(const Step &S, const std::string &Addr, const std::string &Arch, const std::string *Kept)
{
    if (!S.Leave || S.FilesOnly) return false;
    if (!Kept) return LeaveHas(*S.Leave, Addr, Arch);
    return LeaveHas(*S.Leave, "KEEP/" + Addr + *Kept, std::string()) || (Addr.compare(0, 6, "FILES/") == 0 && LeaveHas(*S.Leave, Addr, std::string()));
}

//Is Addr left out anywhere along the view? For the addresses a take never renames: a registry value, a part of an entry.
bool LeavesOut(const View &V, const std::string &Addr, const std::string &Arch)
{
    for (const Step *S = V.get(); S; S = S->Next.get()) if (LeftOut(*S, Addr, Arch, nullptr)) return true;
    return false;
}

//An EXEC value at Addr without the parts of it the view leaves out (a field, a nested one).
json Pruned(const View &V, const std::string &Addr, json Value)
{
    if (!Value.is_object()) return Value;
    bool Any = false;
    for (const Step *S = V.get(); S && !Any; S = S->Next.get()) Any = S->Leave && !S->FilesOnly;
    if (!Any) return Value;
    json Out = json::object();
    for (const auto &[F, X] : Value.items())
        if (!LeavesOut(V, Addr + "/" + F, std::string())) Out[F] = Pruned(V, Addr + "/" + F, X);
    return Out;
}

std::optional<std::string> MapFact(const View &V, std::string Addr, const std::string &Arch = std::string(), const std::string *Kept = nullptr)
{
    if (!ViewTakes(V)) return Addr;
    for (const Step *S = V.get(); S; S = S->Next.get())
    {
        if (LeftOut(*S, Addr, Arch, Kept)) return std::nullopt;
        if (!Takes(S->Take) || S->FilesOnly) continue;                    // a footprint never filters facts
        const auto A = Taken(*S->Take, Addr);
        if (!A) return std::nullopt;
        Addr = *A;
    }
    return Addr;
}

//Prefix: the view's placements composed — a view with no take places by it alone.
std::optional<std::string> MapFiles(const View &V, std::string Addr, const std::string &Prefix, const std::string *Kept = nullptr)
{
    if (!ViewTakes(V)) return "FILES/" + Place(NsPath(Addr).second, Prefix);
    for (const Step *S = V.get(); S; S = S->Next.get())
    {
        if (LeftOut(*S, Addr, std::string(), Kept)) return std::nullopt;
        if (Takes(S->Take))
        {
            const auto A = Taken(*S->Take, Addr);
            if (A) Addr = *A;
            else if (!S->FilesOnly) return std::nullopt;
            //a footprint selects the part's CONTENT (NodeLower mounts it through the view); an edit's file or a kept folder
            //it does not name is the part's still, where it is — a footprint renames such an address, never drops it
        }
        if (!S->At.empty()) Addr = "FILES/" + Place(NsPath(Addr).second, S->At);
    }
    return Addr;
}

void Put(json &Obj, const std::string &K, const json &V)          // a later writer moves to the end (python dict)
{
    Obj.erase(K);
    Obj[K] = V;
}

// ---- composition (gen 9, MetaPackageFormat 05 §5.4) -------------------------------------------------------------
//Each occurrence (CID, TAKE view, TARGET prefix) is composed once, from its own list: its own layers are PROVIDED; a
//child's own layers are provided to the parent (everything a NODE layer with a TAKE takes is); anything deeper is
//CARRIED. Laid over what is composed so far: a carried slot already present is a stale copy (skipped); a provided one
//already present moves to the later place (later wins), except what CARRIED slots after it in its item rewrite (its
//old place kept, the moved copy excepting those addresses); anything new is appended.
struct Slot
{
    std::string Kind;
    const json *Layer = nullptr;
    int At = 0;
    std::string Owner;         // the occurrence whose own layer this is
    std::string From, Dir, Prefix;
    View Through;
    int Depth = 0;             // how many NODE layers in, where it was first composed (the editor's fold view)
    std::string Ref;           // NODE (only shown): the node the library does not hold; INTO is shown too
    std::vector<std::string> Exc;   // a re-provided copy: the addresses it leaves to what is below (sorted)
};

//A composition being built: its slots in order, those a later re-provided copy replaced marked dead in place (nothing is moved
//or copied per layer), and an index of the live ones by identity (newest last). It is handed down a chain whole, not built
//again for every layer: a chain of N layers costs N, not N squared (a laid chain of 900 nodes and 600,000 removals).
struct Comp
{
    std::vector<Slot> S;
    std::vector<char> Dead;                                         // 1: replaced by a later copy (2: in the Combine that replaces it)
    std::unordered_map<std::string, std::vector<size_t>> Live;      // identity -> its live slots, oldest first
    size_t Gone = 0;
    bool Empty() const { return S.size() == Gone; }
    //The live slots, in order
    std::vector<Slot> Slots() &&
    {
        if (!Gone) return std::move(S);
        std::vector<Slot> Out;
        Out.reserve(S.size() - Gone);
        for (size_t I = 0; I < S.size(); ++I) if (!Dead[I]) Out.push_back(std::move(S[I]));
        return Out;
    }
};

std::string OccKey(const std::string &Cid, const View &V, const std::string &Prefix) { return Cid + '\x1f' + ViewKey(V) + '\x1f' + Prefix; }

std::string ArchKey(const json &Arch) { return Arch.is_null() ? std::string() : Str(Arch); }

//A REG layer's path tree with its KEY (the key its paths are under, 07) put in front.
json RegTree(const json &L)
{
    const std::string Base = L.contains("KEY") ? Str(L["KEY"]) : std::string();
    if (Base.empty() || !L["REG"].is_object()) return L["REG"];
    json Out = json::object();
    for (const auto &[P, V] : L["REG"].items()) Out[P.empty() ? Base : Base + "\\" + P] = V;
    return Out;
}

//The TAKE graph of one launch (its end and its parts), for decision 29's maps: a node's chain may be mounted as its map
//only when it is PRIVATE, the node reached from one parent and every node below it reached only from inside it (a node another path also reaches is composed
//as before: the history rule, a carried value never overriding a newer version of itself, needs its slots). Every NODE
//layer counts, whatever its WHEN (more sharing, fewer maps: never a wrong one).
struct ChainGraph
{
    std::unordered_map<std::string, std::vector<std::string>> Kids;
    std::unordered_map<std::string, std::set<std::string>> Parents;
    std::unordered_map<std::string, std::vector<std::string>> Below;     // a node's private chain (nodes below it); absent: not private
    std::unordered_set<std::string> Shared;
    std::unordered_map<std::string, int> Refs;                          // how many NODE layers (and roots) name a node
    ChainGraph(const Library &Lib, const std::vector<std::string> &Roots)
    {
        std::vector<std::string> Todo = Roots;
        std::unordered_set<std::string> Seen(Roots.begin(), Roots.end());
        for (const std::string &R : Roots) ++Refs[R];
        while (!Todo.empty())
        {
            const std::string C = std::move(Todo.back()); Todo.pop_back();
            const Library::Entry *E = Lib.Find(C);
            if (!E || !E->Node || !E->Node->contains("LAYERS")) continue;
            for (const auto &L : (*E->Node)["LAYERS"])
            {
                if (!L.is_object() || !L.contains("NODE") || !L["NODE"].is_string()) continue;
                const std::string K = L["NODE"].get<std::string>();
                Kids[C].push_back(K);
                Parents[K].insert(C);
                ++Refs[K];
                if (Seen.insert(K).second) Todo.push_back(K);
            }
        }
    }
    //The nodes below Cid when its chain is private (else null)
    const std::vector<std::string> *Private(const std::string &Cid)
    {
        if (const auto B = Below.find(Cid); B != Below.end()) return &B->second;
        if (Shared.count(Cid)) return nullptr;
        if (const auto Ps = Parents.find(Cid); Ps != Parents.end() && Ps->second.size() > 1) { Shared.insert(Cid); return nullptr; }   // (itself reached two ways)
        std::vector<std::string> Sub;
        std::unordered_set<std::string> In{ Cid };
        std::vector<std::string> Todo{ Cid };
        while (!Todo.empty())
        {
            const std::string C = std::move(Todo.back()); Todo.pop_back();
            if (const auto K = Kids.find(C); K != Kids.end())
                for (const std::string &X : K->second) if (In.insert(X).second) { Sub.push_back(X); Todo.push_back(X); }
        }
        for (const std::string &X : Sub)
            for (const std::string &P : Parents[X]) if (!In.count(P)) { Shared.insert(Cid); return nullptr; }
        return &(Below[Cid] = std::move(Sub));
    }
};

class Composer
{
public:
    ChainGraph *Graph = nullptr;                                            // (decision 29: set by the resolve)
    Composer(const Library &L, const Vars &Wv, bool ExecOnly, const std::set<std::string> *Members, const std::set<std::string> *Selected)
        : Lib(L), Wv(Wv), ExecOnly(ExecOnly), Members(Members), Selected(Selected) {}

    //A layer WHEN, read against the variables (and recorded: the variables it names are what phase 1's fixpoint compares)
    bool Holds(const json &Expr, const VarSubst::Presence &Pres)
    {
        if (Expr.is_string()) WhensRead.insert(Expr.get<std::string>());
        return When(Expr, Wv, Pres);
    }

    //A WHEN naming a node CID reads the FINAL composition (phase 0's members) or a part selected for the launch.
    bool Present(const std::string &Cid) const { return (Members && Members->count(Cid)) || (Selected && Selected->count(Cid)); }

    static std::string Identity(const Slot &S)
    {
        const json &L = *S.Layer;
        //Content by what it is: its SOURCE — and, for a layer rebuilt over bases (a delta, a coded stream, a view, a tree),
        //its BASE_SOURCES too: the same bytes over other bases are another value (a per-file chain's record unchanged
        //while its content moved on) — at its placed target, through its view.
        if (IsContent(S.Kind) && L.contains("SOURCE") && L["SOURCE"].is_string() && !Str(L["SOURCE"]).empty())
            return "C\x1f" + S.Kind + '\x1f' + Str(L["SOURCE"]) + '\x1f' + (L.contains("BASE_SOURCES") ? L["BASE_SOURCES"].dump() : std::string())
                 + (L.contains("SIDES") ? "\x1fS" + L["SIDES"].dump() : std::string())
                 + '\x1f' + (L.contains("TARGET") ? Str(L["TARGET"]) : std::string("FILES")) + '\x1f' + S.Prefix + '\x1f' + ViewKey(S.Through);
        return "W\x1f" + S.Owner + '\x1f' + std::to_string(S.At);
    }

    //The addresses a slot writes, as (raw, mapped): raw in the slot's own coordinates (what the fold checks an except
    //against), mapped where its view lands it (what coverage compares). EXEC is one coordinate (its restore works on
    //mapped paths). Content has none (an archive's insides are not the resolver's to know). resolve.py _addr_pairs.
    static std::vector<std::pair<std::string, std::string>> AddrPairs(const Slot &S)
    {
        std::vector<std::pair<std::string, std::string>> Out;
        const json &L = *S.Layer;
        const auto Same = [&](const std::string &A) { Out.emplace_back(A, A); };
        if (S.Kind == "EDIT") Same("FILES/" + Place(NsPath(Str(L["TARGET"])).second, S.Prefix));
        else if (S.Kind == "REG" && L["REG"].is_object())
        {
            //REG is taken where it is: the view only filters (a key or a value of one arch left out stays in the others)
            const json Arches = (L.contains("ARCH") && L["ARCH"].is_array() && !L["ARCH"].empty()) ? L["ARCH"] : json::array({ nullptr });
            const auto Brought = [&](const std::string &A, bool Value) {
                for (const auto &Ar : Arches)
                    if (Value ? !LeavesOut(S.Through, A, ArchKey(Ar)) : MapFact(S.Through, A, ArchKey(Ar)).has_value()) return true;
                return false;
            };
            for (const auto &[P, Vals] : RegTree(L).items())
            {
                if (!Brought("REG/" + P, false)) continue;
                if (!Vals.is_object() || Vals.empty()) Same("REG/" + Lower(P));
                if (Vals.is_object()) for (const auto &[V, X] : Vals.items()) if (Brought("REG/" + P + "#" + V, true)) Same("REG/" + Lower(P) + "#" + Lower(V));
            }
        }
        else if ((S.Kind == "DLL" || S.Kind == "ENV" || S.Kind == "VARS") && L[S.Kind].is_object())
        {
            for (const auto &[N, X] : L[S.Kind].items())
                if (const auto A = MapFact(S.Through, S.Kind + "/" + N))
                {
                    if (S.Kind == "DLL") Out.emplace_back("DLL/" + Lower(N), "DLL/" + Lower(A->substr(A->find('/') + 1)));
                    else Out.emplace_back(S.Kind + "/" + N, *A);
                }
        }
        else if (S.Kind == "KEEP" && L["KEEP"].is_object())
        {
            for (const auto &[A00, X] : L["KEEP"].items())             // mapped as the fold maps it (FILES placed, REG by key)
            {
                std::string Inner = A00, Unit;
                bool IsValue = false;
                if (NsPath(Inner).first == "REG" && Inner.find('#') != std::string::npos)
                { const size_t H = Inner.rfind('#'); Unit = Inner.substr(H + 1); Inner = Inner.substr(0, H); IsValue = true; }
                const std::string Rest = IsValue ? "#" + Unit : std::string();
                const auto M = NsPath(Inner).first == "FILES" ? MapFiles(S.Through, Inner, S.Prefix, &Rest) : MapFact(S.Through, Inner, std::string(), &Rest);
                if (M) Out.emplace_back("KEEP/" + A00, "KEEP/" + *M + Rest);
            }
        }
        else if (S.Kind == "EXEC" && L["EXEC"].is_object())
        {
            const std::function<void(const std::string &, const json &)> Walk = [&](const std::string &Addr, const json &V) {
                if (const auto A = MapFact(S.Through, Addr)) { Same(*A); return; }
                if (V.is_object()) for (const auto &[F, W] : V.items()) Walk(Addr + "/" + F, W);
            };
            for (const auto &[N, X] : L["EXEC"].items()) Walk("EXEC/" + N, X);
        }
        return Out;
    }

    //Where a slot's writes land (mapped).
    static std::set<std::string> Addrs(const Slot &S)
    {
        std::set<std::string> Out;
        for (const auto &[R, M] : AddrPairs(S)) Out.insert(M);
        return Out;
    }

    //Address A covers M: the same, or A holds it (a key its values and subkeys, an entry its fields).
    static bool Covers(const std::string &A, const std::string &M)
    {
        if (A == M) return true;
        const auto Starts = [&](const std::string &P) { return M.size() > P.size() && M.compare(0, P.size(), P) == 0; };
        return Starts(A + "/") || (A.rfind("REG/", 0) == 0 && (Starts(A + "#") || Starts(A + "\\")));
    }

    static std::string ContentTarget(const Slot &S)
    {
        const json &L = *S.Layer;
        return Place(NsPath(L.contains("TARGET") ? Str(L["TARGET"]) : std::string("FILES")).second, S.Prefix);
    }

    //Does re-providing X change what wins: something after its old place writes where it writes?
    static bool Overrides(const Slot &X, const Comp &C, size_t From)
    {
        const std::vector<Slot> &Cur = C.S;
        if (IsContent(X.Kind))
        {
            const std::string T = Lower(ContentTarget(X));
            const auto Under = [&](std::string U) {
                U = Lower(U);
                return T.empty() || U.empty() || U == T || U.compare(0, T.size() + 1, T + "/") == 0 || T.compare(0, U.size() + 1, U + "/") == 0;
            };
            for (size_t I = From; I < Cur.size(); ++I)
            {
                if (C.Dead[I] == 1) continue;                            // (replaced before: not in the composition)
                const Slot &Y = Cur[I];
                if (IsContent(Y.Kind) && Under(ContentTarget(Y))) return true;
                if (Y.Kind == "EDIT" && Under(Place(NsPath(Str((*Y.Layer)["TARGET"])).second, Y.Prefix))) return true;
            }
            return false;
        }
        const auto Mine = Addrs(X);
        for (size_t I = From; I < Cur.size(); ++I)
            if (C.Dead[I] != 1)
            for (const auto &A : Addrs(Cur[I]))
                for (const auto &M : Mine) if (Covers(A, M) || Covers(M, A)) return true;
        return false;
    }

    //What a moved slot X must not re-provide: what CARRIED slots after it in its item rewrite — an address of X's they
    //write or hold (a key deleted over X's value), or a part of an address X writes whole (the tile of an entry X
    //writes): that part stays as below.
    static std::set<std::string> ExceptFor(const Slot &X, const std::vector<const Slot *> &Later)
    {
        std::set<std::string> Out;
        if (IsContent(X.Kind))
        {
            const std::string T = "FILES/" + ContentTarget(X);
            std::string Tr = T; while (!Tr.empty() && Tr.back() == '/') Tr.pop_back();
            for (const Slot *Y : Later)
                if (Y->Kind == "EDIT")
                    for (const auto &A : Addrs(*Y))
                        if (A == T || A.compare(0, Tr.size() + 1, Tr + "/") == 0 || T == "FILES/") Out.insert(A);
            return Out;
        }
        const auto Mine = AddrPairs(X);
        for (const Slot *Y : Later)
            for (const auto &A : Addrs(*Y))
                for (const auto &[R, M] : Mine)
                {
                    if (Covers(A, M)) Out.insert(R);                      // the fold skips X's own address (raw)
                    //X writes the whole of it: an entry keeps that part from below (mapped: its restore path); a registry
                    //key written whole stays below whole; anything else, X's own address
                    else if (Covers(M, A)) Out.insert(M.rfind("EXEC/", 0) == 0 ? A : R);
                }
        return Out;
    }

    //An item's composition laid over what was composed BEFORE it: its slots are matched against that only, never
    //against each other (an item's composition is already decided — its own re-provided copy among it). The index is the
    //composition's own, kept up to date here (a slot replaced leaves it, a new one joins it once the item is laid), so a
    //layer costs its own slots, never the whole composition again.
    Comp Combine(Comp Cur, const std::vector<const Slot *> &Sub, const std::string &Owner, bool TakeAll)
    {
        std::vector<size_t> Replaced;                                   // live at the start, replaced by this item
        std::vector<std::pair<size_t, std::string>> Added;
        for (size_t J = 0; J < Sub.size(); ++J)
        {
            Slot X = *Sub[J];
            std::string K = Identity(X);
            const bool Provided = TakeAll || X.Owner == Owner;
            const auto It = Cur.Live.find(K);
            //(the newest live slot of that identity when this item began: one this item replaced already is no match)
            if (It != Cur.Live.end() && !It->second.empty() && Cur.Dead[It->second.back()] == 0)
            {
                const size_t At = It->second.back();
                if (!Provided) continue;
                if (Overrides(X, Cur, At + 1))
                {
                    const std::pair<std::string, std::string> Ev{ "raise", X.From };
                    if (std::find(Events.begin(), Events.end(), Ev) == Events.end()) Events.push_back(Ev);
                }
                std::vector<const Slot *> Later;
                for (size_t L2 = J + 1; L2 < Sub.size(); ++L2) if (!(TakeAll || Sub[L2]->Owner == Owner)) Later.push_back(Sub[L2]);
                auto Exc = ExceptFor(X, Later);
                bool Drop = true;
                if (!Exc.empty())
                {
                    Exc.insert(X.Exc.begin(), X.Exc.end());
                    X.Exc.assign(Exc.begin(), Exc.end());
                    const Slot &Prev = Cur.S[At];                    // an earlier re-provided copy this one covers goes
                    Drop = !Prev.Exc.empty() && std::includes(X.Exc.begin(), X.Exc.end(), Prev.Exc.begin(), Prev.Exc.end());
                }
                if (Drop) { Cur.Dead[At] = 2; Replaced.push_back(At); }
            }
            Added.emplace_back(Cur.S.size(), std::move(K));
            Cur.S.push_back(std::move(X));
            Cur.Dead.push_back(0);
        }
        for (const size_t At : Replaced)                                // (each was the newest of its identity: no new one joined yet)
        {
            Cur.Dead[At] = 1;
            ++Cur.Gone;
            auto It = Cur.Live.find(Identity(Cur.S[At]));
            It->second.pop_back();
            if (It->second.empty()) Cur.Live.erase(It);
        }
        for (auto &[At, K] : Added) Cur.Live[std::move(K)].push_back(At);
        return Cur;
    }
    Comp Combine(Comp Cur, const std::vector<Slot> &Sub, const std::string &Owner, bool TakeAll)
    {
        std::vector<const Slot *> P;
        P.reserve(Sub.size());
        for (const Slot &X : Sub) P.push_back(&X);
        return Combine(std::move(Cur), P, Owner, TakeAll);
    }
    //A composition laid over another: over nothing, it is that composition, taken whole (a chain's first layer, its parent)
    Comp Combine(Comp Cur, Comp Sub, const std::string &Owner, bool TakeAll)
    {
        if (Cur.Empty()) return Sub;
        std::vector<const Slot *> P;
        P.reserve(Sub.S.size() - Sub.Gone);
        for (size_t I = 0; I < Sub.S.size(); ++I) if (!Sub.Dead[I]) P.push_back(&Sub.S[I]);
        return Combine(std::move(Cur), P, Owner, TakeAll);
    }

    //The composition of a node, kept (Memo) when more than one NODE layer names it — a node named once is composed once
    //and handed to its parent whole, not copied: a chain keeps no copy of itself per node.
    Comp Compose(const std::string &Cid, View Through, const std::string &Prefix, int Depth = 0)
    {
        const std::string Key = OccKey(Cid, Through, Prefix);
        if (auto M = Memo.find(Key); M != Memo.end()) return M->second;
        if (OnPath.count(Cid)) { Events.push_back({ "cycle", Cid }); return {}; }
        const Library::Entry *E = Lib.Find(Cid);
        if (!E) { Events.push_back({ "missing", Cid }); return {}; }
        const json &Layers = E->Node->contains("LAYERS") ? (*E->Node)["LAYERS"] : Empty();
        const VarSubst::Presence Pres = [this](const std::string &C) { return Present(C); };
        //A part whose INTO does not hold here is not applied at all, not partly, and is not in the composition.
        for (const json *In : IntoLayers(Layers))
            if (In->contains("WHEN") && !Holds((*In)["WHEN"], Pres)) { Events.push_back({ "into-off", Cid }); Memo[Key] = {}; return {}; }
        //A part's FOOTPRINT (23 §23.4): its INTO layers' TAKEs place its files, in layer order (the first innermost).
        {
            const auto Ins = IntoLayers(Layers);
            for (auto It = Ins.rbegin(); It != Ins.rend(); ++It)
                if ((*It)->contains("TAKE")) { Footprints.push_back(FootprintTake((**It)["TAKE"])); Through = Within(Through, &Footprints.back(), std::string(), true); }
        }
        if (!InOrder.count(Key)) { InOrder.insert(Key); Order.push_back({ Key, Cid }); }
        ++Count[Cid];
        ++OnPath[Cid];
        struct Leave { std::unordered_map<std::string, int> &M; const std::string &C; ~Leave() { if (--M[C] == 0) M.erase(C); } } L_{ OnPath, Cid };
        Comp Res;
        const auto Keep = [&]() {
            bool Again = true;                                           // (unknown: kept, as before)
            if (Graph) { const auto R = Graph->Refs.find(Cid); Again = R == Graph->Refs.end() || R->second > 1; }
            if (Again) Memo[Key] = Res;
        };
        //GEN 10 (PLAN_REBUILD 4d, decision 29): a node whose tree carries its whole map, its chain holding nothing but files
        //and private to it (ChainGraph), is one MAP layer per root of it: its chain is not composed nor its lists read from its
        //nodes' files (a thousand versions deep: a thousand layers otherwise); the library's nodes are still walked in
        //memory (Phase1Walk, ChainGraph), and its chain's nodes counted as in the launch
        const std::vector<std::string> *Chain = Graph ? Graph->Private(Cid) : nullptr;
        //(a map's own word that its chain is plain is a peer's: the chain's nodes are here, in the library, and are asked.
        //A chain with anything but files in it, REG, VARS, ENV, EXEC, a condition, is composed node by node, or those
        //would be dropped without a word)
        const auto PlainOf = [&](const std::string &C) {
            const Library::Entry *N = Lib.Find(C);
            if (!N || !N->Node || !N->Node->contains("LAYERS") || !(*N->Node)["LAYERS"].is_array()) return false;   // (not here: not known plain)
            for (const json &L : (*N->Node)["LAYERS"])
            {
                // what LABEL, TAKE and FILES lower to, and nothing else: a NODE taken whole (with what the node's own
                // FILES remove of it), the node's own files (not a WHEN branch's), a file its FILES remove
                const std::string T = TypeOf(L);
                if (L.contains("WHEN")) return false;
                if (T == "NODE" && !L.contains("TAKE") && !L.contains("TARGET")) continue;
                if (T == "CIDS" && L.contains("MEMBERS")) return false;      // (members taken out of another node's container: no record of this chain holds them)
                if (T == "CIDS" && !(L.contains("SUB") && L["SUB"].is_number_integer() && L["SUB"].get<int64_t>() >= 0)) continue;
                if (T == "EDIT" && L["EDIT"].is_array() && L["EDIT"].size() == 1 && L["EDIT"][0].is_object() && L["EDIT"][0].size() == 1 && L["EDIT"][0].value("MODE", std::string()) == "Delete"
                    && L.contains("TARGET") && L["TARGET"].is_string() && L["TARGET"].get<std::string>().rfind("FILES/", 0) == 0) continue;
                return false;
            }
            return true;
        };
        const auto PlainNode = [&](const std::string &C) {
            if (const auto M = Plain.find(C); M != Plain.end()) return M->second;   // (asked once a node: a chain asks each node below it)
            bool &Is = Plain[C];
            Is = PlainOf(C);
            return Is;
        };
        //(a map can stand for a chain only where a tree may map it: a folder and the probe, else nothing is asked)
        const bool PlainChain = Chain && MapProbe() && !E->Dir.empty() && PlainNode(Cid) && std::all_of(Chain->begin(), Chain->end(), PlainNode);
        if (const std::vector<json> *Ms = PlainChain ? MapLayers(*E, Cid, *Chain) : nullptr)
        {
            for (const std::string &A : *Chain) ++Count[A];                  // (its chain's nodes are in the launch: WHEN, INTO)
            if (!ExecOnly)
                for (size_t I = 0; I < Ms->size(); ++I)
                    Res = Combine(std::move(Res), { Slot{ "MAP", &(*Ms)[I], static_cast<int>(I), Key, Cid, E->Dir, Prefix, Through, Depth, {}, {} } }, Key, true);
            Keep();
            return Res;
        }
        for (int I = 0; I < static_cast<int>(Layers.size()); ++I)
        {
            const json &L = Layers[I];
            if (L.contains("WHEN") && !Holds(L["WHEN"], Pres)) continue;
            const std::string T = TypeOf(L);
            if (T.empty()) { Error = "node " + Cid + " layer " + std::to_string(I) + " has no single type key"; continue; }
            if (T == "NODE")
            {
                std::string Sub = Prefix, At;
                if (L.contains("TARGET"))
                {
                    const auto [Ns, P] = NsPath(Str(L["TARGET"]));
                    if (Ns != "FILES") { Error = "node " + Cid + ": NODE TARGET outside FILES"; continue; }
                    Sub = Place(P, Prefix);
                    At = P;
                }
                const std::string Ref = Str(L["NODE"]);
                const View V = Within(Through, L.contains("TAKE") ? &L["TAKE"] : nullptr, At, false, LeaveOf(L));
                if (!ExecOnly && !Lib.Find(Ref)) Res = Combine(std::move(Res), { Slot{ T, &L, I, Key, Cid, E->Dir, Prefix, V, Depth, Ref, {} } }, Key, true);
                Res = Combine(std::move(Res), Compose(Ref, V, Sub, Depth + 1), OccKey(Ref, V, Sub), L.contains("TAKE"));
            }
            else if (T == "INTO")
            {
                //What a part goes into must be in the FINAL composition (judged after it, ResolveImpl), or selected.
                IntoChecks.push_back({ Cid, &L["INTO"] });
                if (!ExecOnly) Res = Combine(std::move(Res), { Slot{ T, &L, I, Key, Cid, E->Dir, Prefix, Through, Depth, {}, {} } }, Key, true);
            }
            else if (!ExecOnly || T == "EXEC" || T == "VARS")          // (the declarations: what the layer WHENs read, settled)
                Res = Combine(std::move(Res), { Slot{ T, &L, I, Key, Cid, E->Dir, Prefix, Through, Depth, {}, {} } }, Key, true);
        }
        Keep();
        return Res;
    }

    //A gen 10 node's MAP layers, when its tree (its file's name, the leading dots dropped, .vgtz, beside it) maps this very
    //node whole and files only (MapProbe: the application's, delta3.h), else null. Made once per node. The first carries
    //what its chain removes (REMOVES: each removal's TARGET, as the node and the nodes below it write it): laid layer by
    //layer, each of those removals hides its path in everything beneath it, so the map's place hides them in what comes
    //before it (NodeLower::ContentOps), and a map and its chain laid show the same files.
    const std::vector<json> *MapLayers(const Library::Entry &E, const std::string &Cid, const std::vector<std::string> &Chain)
    {
        if (const auto M = Maps.find(Cid); M != Maps.end()) return M->second.empty() ? nullptr : &M->second;
        std::vector<json> &Out = Maps[Cid];
        if (!E.Node || !E.Node->contains("GEN10") || !(*E.Node)["GEN10"].contains("FILE") || E.Dir.empty()) return nullptr;
        const std::string File = Str((*E.Node)["GEN10"]["FILE"]);
        std::string Stem = File.size() > 5 && File.compare(File.size() - 5, 5, ".json") == 0 ? File.substr(0, File.size() - 5) : File;
        while (!Stem.empty() && Stem.front() == '.') Stem.erase(0, 1);
        std::vector<std::string> Roots;
        if (Stem.empty() || !MapProbe() || !MapProbe()(E.Dir + "/" + Stem + ".vgtz", Cid, Roots)) return nullptr;
        for (size_t I = 0; I < Roots.size(); ++I)
            Out.push_back({ {"MAP", File}, {"PART", static_cast<int64_t>(I)}, {"TARGET", Roots[I].empty() ? std::string("FILES") : "FILES/" + Roots[I]} });
        if (Out.empty()) Out.push_back({ {"MAP", File}, {"PART", 0}, {"TARGET", "FILES"} });   // (no file at all: an empty layer)
        json Removes = json::array();
        std::vector<std::string> Nodes{ Cid };
        Nodes.insert(Nodes.end(), Chain.begin(), Chain.end());
        for (const std::string &C : Nodes)
            if (const Library::Entry *N = Lib.Find(C); N && N->Node && N->Node->contains("LAYERS"))
                for (const json &L : (*N->Node)["LAYERS"])
                    if (TypeOf(L) == "EDIT" && L.contains("TARGET") && L["TARGET"].is_string()) Removes.push_back(L["TARGET"]);   // (a plain chain's EDITs are its removals)
        if (!Removes.empty()) Out.front()["REMOVES"] = std::move(Removes);
        return &Out;
    }

    const Library &Lib;
    const Vars &Wv;
    const bool ExecOnly;
    std::unordered_map<std::string, std::vector<json>> Maps;                 // a node's MAP layers (empty: none)
    const std::set<std::string> *Members;                                   // phase 0: the composition's nodes
    const std::set<std::string> *Selected;                                  // the parts selected for the launch (WHEN presence)
    std::unordered_map<std::string, int> Count;                             // compositions per node
    std::deque<json> Footprints;            // the footprints views point into (a deque: they never move)
    std::unordered_map<std::string, Comp> Memo;
    std::unordered_map<std::string, bool> Plain;                             // a node holds nothing but files (decision 29's maps)
    std::unordered_map<std::string, int> OnPath;                             // nodes being composed right now (cycle guard)
    std::unordered_set<std::string> InOrder;
    std::vector<std::pair<std::string, std::string>> Order;                  // (occurrence key, cid), first composition order
    std::vector<std::pair<std::string, const json *>> IntoChecks;            // (part, its INTO members)
    std::vector<std::pair<std::string, std::string>> Events;
    std::set<std::string> WhensRead;                                         // every layer WHEN evaluated
    std::string Error;

private:
    static const json &Empty() { static const json E = json::array(); return E; }
};

//REG is a path tree (07): key path (backslashes, the hive first) -> {value name: value}; {} creates the key; null deletes
//the key and all below it; a value null deletes the value. Addresses: REG/<key path> (a value: REG/<key path>#<value>).
void FoldReg(const json &Tree, const json &Arch, const View &V, Plan &P, const std::set<std::string> &Exc)
{
    if (!Tree.is_object()) return;
    for (const auto &[Pth, Vals] : Tree.items())
    {
        if (!MapFact(V, "REG/" + Pth, ArchKey(Arch)) || Exc.count("REG/" + Lower(Pth))) continue;
        const std::string A = ArchKey(Arch) + '\x1f';
        if (Vals.is_null())
        {
            const std::string Sub = Lower(Pth);
            const auto Under = [&](const std::string &Key) {     // Key = A + path-lower [+ \x1f name]
                if (Key.compare(0, A.size() + Sub.size(), A + Sub) != 0) return false;
                const size_t E = A.size() + Sub.size();
                return E == Key.size() || Key[E] == '\x1f' || Key[E] == '\\';
            };
            for (auto It = P.Reg.begin(); It != P.Reg.end();) It = Under(It->first) ? P.Reg.erase(It) : std::next(It);
            for (auto It = P.RegKeys.begin(); It != P.RegKeys.end();) It = Under(It->first) ? P.RegKeys.erase(It) : std::next(It);
            continue;
        }
        if (!Vals.is_object()) continue;
        if (Vals.empty()) { P.RegKeys[A + Lower(Pth)] = { Arch, Pth }; continue; }
        for (const auto &[K, Val] : Vals.items())
        {
            if (Exc.count("REG/" + Lower(Pth) + "#" + Lower(K)) || LeavesOut(V, "REG/" + Pth + "#" + K, ArchKey(Arch))) continue;
            if (Val.is_null()) P.Reg.erase(A + Lower(Pth) + '\x1f' + Lower(K));
            else P.Reg[A + Lower(Pth) + '\x1f' + Lower(K)] = { Arch, Pth, K, Val };
        }
    }
}

//An entry's file paths go where the node's files went.
json PlaceEntryPaths(json E, const View &V, const std::string &Prefix)
{
    if ((!Prefix.empty() || ViewTakes(V)) && E.is_object())
        for (const char *F : { "EXE", "WORKDIR" })
            if (E.contains(F) && E[F].is_string())
            {
                const auto M = MapFiles(V, "FILES/" + Str(E[F]), Prefix);
                E[F] = M ? NsPath(*M).second : Place(Str(E[F]), Prefix);
            }
    return E;
}

//Write Value at EXEC address Addr (whole), as the view maps it (09 §9.2: nothing folds); where the view takes only parts
//of it, each taken subtree lands at its own (possibly renamed) address.
//Cur at Parts back to what it was in Before (removed where Before had none), in place.
void RestorePath(json &Cur, const json &Before, const std::vector<std::string> &Parts)
{
    if (Parts.empty()) return;
    const json *Src = &Before;
    for (const auto &Q : Parts) { if (!Src->is_object() || !Src->contains(Q)) { Src = nullptr; break; } Src = &(*Src)[Q]; }
    json *N = &Cur;
    for (size_t I = 0; I + 1 < Parts.size(); ++I)
    {
        if (!N->is_object() || !N->contains(Parts[I]) || !(*N)[Parts[I]].is_object())
        {
            if (!Src) return;
            (*N)[Parts[I]] = json::object();
        }
        N = &(*N)[Parts[I]];
    }
    if (!Src) { if (N->is_object()) N->erase(Parts.back()); }
    else (*N)[Parts.back()] = *Src;
}

std::vector<std::string> Split(const std::string &S, char C)
{
    std::vector<std::string> Out;
    for (size_t B = 0, E; B <= S.size(); B = E + 1) { E = S.find(C, B); if (E == std::string::npos) E = S.size(); Out.push_back(S.substr(B, E - B)); }
    return Out;
}

void FoldExec(json &Exec, const std::string &Addr, const json &Value, const View &V, const std::string &Prefix)
{
    if (const auto A = MapFact(V, Addr))
    {
        std::vector<std::string> Parts;
        for (size_t S = A->find('/') + 1, E; S <= A->size(); S = E + 1) { E = A->find('/', S); if (E == std::string::npos) E = A->size(); Parts.push_back(A->substr(S, E - S)); }
        if (Parts.size() == 1)
        {
            if (Value.is_null()) { Exec.erase(Parts[0]); return; }   // null deletes the entry (an inherited label renamed)
            Put(Exec, Parts[0], PlaceEntryPaths(Pruned(V, Addr, Value), V, Prefix));
            return;
        }
        json Val = Pruned(V, Addr, Value);
        if ((Parts[1] == "EXE" || Parts[1] == "WORKDIR") && Val.is_string() && (!Prefix.empty() || ViewTakes(V)))
        {
            const auto M = MapFiles(V, "FILES/" + Str(Val), Prefix);
            Val = M ? NsPath(*M).second : Place(Str(Val), Prefix);
        }
        if (!Exec.contains(Parts[0]) || !Exec[Parts[0]].is_object()) Exec[Parts[0]] = json::object();
        json *N = &Exec[Parts[0]];
        for (size_t I = 1; I + 1 < Parts.size(); ++I)
        {
            if (!N->contains(Parts[I]) || !(*N)[Parts[I]].is_object()) (*N)[Parts[I]] = json::object();
            N = &(*N)[Parts[I]];
        }
        (*N)[Parts.back()] = Val;
        return;
    }
    if (Value.is_object())
        for (const auto &[F, X] : Value.items()) FoldExec(Exec, Addr + "/" + F, X, V, Prefix);
}

// Phase 1: the declarations a layer WHEN may read — ungated VARS, through ungated NODE layers, honouring TAKE.
void Phase1Walk(const Library &Lib, const std::string &Cid, const View &V, std::set<std::string> &Seen, json &Decls)
{
    const std::string Key = Cid + '\x1f' + ViewKey(V);
    const Library::Entry *E = Lib.Find(Cid);
    if (!E || !Seen.insert(Key).second) return;
    if (!E->Node->contains("LAYERS")) return;
    for (const auto &L : (*E->Node)["LAYERS"])
    {
        if (L.contains("WHEN")) continue;
        if (L.contains("NODE")) Phase1Walk(Lib, Str(L["NODE"]), Within(V, L.contains("TAKE") ? &L["TAKE"] : nullptr, std::string(), false, LeaveOf(L)), Seen, Decls);
        else if (L.contains("VARS") && L["VARS"].is_object())
            for (const auto &[K, D] : L["VARS"].items())
                if (auto A = MapFact(V, "VARS/" + K)) Put(Decls, A->substr(A->find('/') + 1), D);
    }
}

} // namespace

std::string PlaceUnder(const std::string &Path, const std::string &Prefix) { return Place(Path, Prefix); }
std::optional<std::string> TakeView(const json &Take, const std::string &Addr) { return Taken(Take, Addr); }
bool LeaveCovers(const std::string &Entry, const std::string &Addr, const std::string &Arch) { return LeaveMatch(Entry, Addr, Arch); }

std::optional<std::string> ThroughView(const json &View, std::string Addr)
{
    if (!View.is_array()) return Addr;
    for (const auto &St : View)
    {
        if (!St.is_array() || St.size() < 2 || St.size() > 3) continue;
        if (St.size() == 3 && LeaveHas(St[2], Addr, std::string())) return std::nullopt;   // [TAKE, TARGET, LEAVE]
        if (Takes(&St[0]))
        {
            const auto A = Taken(St[0], Addr);
            if (!A) return std::nullopt;
            Addr = *A;
        }
        if (const std::string At = Str(St[1]); !At.empty()) Addr = "FILES/" + Place(NsPath(Addr).second, At);
    }
    return Addr;
}

std::string TypeOf(const json &Layer)
{
    std::string Found;
    if (!Layer.is_object()) return Found;
    for (const auto &K : TypeKeys())
        if (Layer.contains(K)) { if (!Found.empty()) return std::string(); Found = K; }
    return Found;
}

bool OwnsGameEntry(const json &Node)
{
    if (!Node.is_object() || !Node.contains("LAYERS") || !Node["LAYERS"].is_array()) return false;
    for (const auto &L : Node["LAYERS"])
        if (L.is_object() && L.contains("EXEC") && L["EXEC"].is_object())
            for (const auto &[Lab, E] : L["EXEC"].items())
                if (E.is_object() && !(E.contains("GUEST") && E["GUEST"].is_array() && !E["GUEST"].empty())) return true;
    return false;
}

std::vector<const json *> IntoLayers(const json &Layers)
{
    std::vector<const json *> Out;
    if (!Layers.is_array()) return Out;
    for (const json &L : Layers)
    {
        if (TypeOf(L) != "INTO" || !L["INTO"].is_array()) break;
        Out.push_back(&L);
    }
    return Out;
}

Vars ResolveVars(const json &Decls, const Vars &Builtins, const Vars &Instance)
{
    std::vector<std::string> Keys;
    Vars Src;
    std::map<std::string, std::string> Gate;
    std::set<std::string> Eval;
    if (Decls.is_object())
        for (const auto &[K, D] : Decls.items())
        {
            if (!Src.count(K)) Keys.push_back(K);
            if (D.is_object() && D.contains("EVAL") && D["EVAL"].is_boolean() && D["EVAL"].get<bool>()) Eval.insert(K); else Eval.erase(K);
            const auto It = Instance.find(K);
            Src[K] = It != Instance.end() ? It->second : (D.is_object() && D.contains("DEFAULT") ? Str(D["DEFAULT"]) : std::string());
            std::string W = D.is_object() ? Str(D.value("WHEN", json())) : std::string();
            if (W.empty() && D.is_object() && D.contains("UI") && D["UI"].is_object()) W = Str(D["UI"].value("WHEN", json()));
            if (!W.empty()) Gate[K] = W;
            for (const auto &[E, V] : VarSubst::TableEntries(K, D))           // a MAP table: its entries, gated with it
            {
                if (!Src.count(E)) Keys.push_back(E);
                Src[E] = V;
                if (!W.empty()) Gate[E] = W; else Gate.erase(E);
            }
        }
    for (const auto &[K, V] : Instance) if (!Src.count(K)) { Src[K] = V; Keys.push_back(K); }
    Vars Cur = Src;
    for (int Pass = 0; Pass < 16; ++Pass)
    {
        Vars M = Builtins;
        for (const auto &[K, V] : Cur) M[K] = V;
        Vars Next;
        for (const auto &K : Keys)
        {
            const auto G = Gate.find(K);
            Next[K] = (G != Gate.end() && !VarSubst::EvaluateCondition(G->second, M)) ? std::string() : Subst(Src[K], M);
            long long N;
            if (Eval.count(K) && VarSubst::EvaluateInteger(Next[K], N)) Next[K] = std::to_string(N);   // EVAL: an integer
        }
        if (Next == Cur) break;
        Cur = std::move(Next);
    }
    return Cur;
}

std::string ToLayout(const std::string &Path, const json &Drives)
{
    if (!Drives.is_object()) return Path;
    std::vector<std::string> Anchors;
    for (const auto &[A, V] : Drives.items()) Anchors.push_back(A);
    std::stable_sort(Anchors.begin(), Anchors.end(), [](const std::string &A, const std::string &B) { return A.size() > B.size(); });
    const std::string Pl = Lower(Path);
    for (const auto &A : Anchors)
    {
        const std::string Al = Lower(A);
        if (Pl == Al || Pl.compare(0, Al.size() + 1, Al + "/") == 0) return Str(Drives[A]) + Path.substr(A.size());
    }
    return Path;
}

std::string ToAnchors(const std::string &Value, const std::map<std::string, std::string> &Anchors)
{
    auto Flat = [](std::string X) {                                      // case and separator, position for position
        for (char &C : X) C = C == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
        return X;
    };
    auto Norm = [&](const std::string &G) {
        std::string X = Flat(G);
        while (X.size() > 3 && X.back() == '/') X.pop_back();          // "C:\\" stays a drive root
        return X;
    };
    std::vector<std::pair<std::string, std::string>> By;                // normalized guest path -> anchor, longest first
    for (const auto &[A, G] : Anchors)
        if (G.size() >= 2 && std::isalpha(static_cast<unsigned char>(G[0])) && G[1] == ':') By.emplace_back(Norm(G), A);
    std::stable_sort(By.begin(), By.end(), [](const auto &X, const auto &Y) { return X.first.size() > Y.first.size(); });
    const std::string L = Flat(Value);
    //A separator in the guest path matches a RUN of them in the value: a typed registry string ("str(2):\"C:\\x\"") is
    //the raw .reg payload, its backslashes escaped — "C:\\Program Files" is still C:\Program Files.
    auto MatchEnd = [&](size_t I, const std::string &G) -> size_t {
        size_t J = I;
        for (size_t K = 0; K < G.size(); ++K)
        {
            if (J >= L.size() || L[J] != G[K]) return std::string::npos;
            ++J;
            if (G[K] == '/') while (J < L.size() && L[J] == '/') ++J;
        }
        return J;
    };
    std::string Out;
    size_t I = 0;
    while (I < Value.size())
    {
        //a path starts at the value's start, after a non-word character, or after a multi-string's "\0" separator
        const bool Start = std::isalpha(static_cast<unsigned char>(Value[I])) && I + 1 < Value.size() && Value[I + 1] == ':'
                        && (I == 0 || !std::isalnum(static_cast<unsigned char>(Value[I - 1]))
                            || (I >= 2 && Value[I - 1] == '0' && Value[I - 2] == '\\'));
        bool Hit = false;
        if (Start)
            for (const auto &[G, A] : By)
            {
                const size_t E = MatchEnd(I, G);
                if (E == std::string::npos) continue;
                const char N = E < Value.size() ? Value[E] : '\0';
                if (N != '\0' && N != '\\' && N != '/' && N != '"' && N != '\'' && N != ',' && N != ';') continue;   // C:\\8020 is not C:\\802
                Out += A;
                I = E;
                Hit = true;
                break;
            }
        if (!Hit) Out += Value[I++];
    }
    return Out;
}

namespace {
//The variables a condition names (%name% or %name:format%).
std::set<std::string> VarsNamed(const std::string &E)
{
    std::set<std::string> Out;
    for (size_t A = E.find('%'); A != std::string::npos; )
    {
        const size_t B = E.find('%', A + 1);
        if (B == std::string::npos) break;
        if (B == A + 1) { A = B; continue; }                          // "%%": the second '%' may open a name
        const std::string T = E.substr(A + 1, B - A - 1);
        Out.insert(T.substr(0, T.find(':')));
        A = E.find('%', B + 1);
    }
    return Out;
}

//The declarations a composition folds to (the fold's VARS, as ResolveImpl's fold writes P.Decls).
json DeclsOf(const std::vector<Slot> &Res)
{
    json D = json::object();
    for (const Slot &S : Res)
    {
        if (S.Kind != "VARS" || !(*S.Layer)["VARS"].is_object()) continue;
        const std::set<std::string> Exc(S.Exc.begin(), S.Exc.end());
        for (const auto &[N, X] : (*S.Layer)["VARS"].items())
            if (!Exc.count("VARS/" + N))
                if (const auto A = MapFact(S.Through, "VARS/" + N)) Put(D, A->substr(A->find('/') + 1), X);
    }
    return D;
}
} // namespace

static Plan ResolveImpl(const Library &Lib, const std::string &Root, const Vars &Instance, const Vars &Builtins,
                        const std::vector<std::string> &Grafts, bool ExecOnly, const std::vector<std::string> *Selection = nullptr)
{
    Plan P;
    // phase 1
    json Decls1 = json::object();
    std::set<std::string> Seen;
    Phase1Walk(Lib, Root, nullptr, Seen, Decls1);
    //Grafts follow the variant in the list, so their plain declarations count too — a graft's own options (UserPatch's
    //installer features) gate its own layers.
    for (const auto &G : Grafts) Phase1Walk(Lib, G, nullptr, Seen, Decls1);
    Vars Wv = Builtins;
    for (const auto &[K, V] : ResolveVars(Decls1, Builtins, Instance)) Wv[K] = V;
    // phase 0 + composition: a WHEN naming a node CID reads the FINAL composition — composed again until its members
    // are stable; members that come back are conditions contradicting each other (refused)
    const std::vector<std::string> &Sel = Selection ? *Selection : Grafts;
    const std::set<std::string> Selected(Sel.begin(), Sel.end());
    std::set<std::string> Members;
    std::vector<std::set<std::string>> Before;
    std::unique_ptr<Composer> X;
    std::vector<Slot> Res;
    constexpr int MembershipRounds = 64;   // the fixpoint's bound (12 §12.1): beyond it, refused (resolve.py MEMBERSHIP_ROUNDS)
    //The variables a layer WHEN reads are the FINAL ones: those the composed declarations resolve to, every applied
    //part's included, gated or not (HoMM3's HD Mod graft turns off its end's own ddraw redirect, on Complete only).
    //Phase 1's are the first guess; composed with them, the declarations folded give the final values; while a
    //variable a layer WHEN read has another value there, it is composed again with those. Values that never settle (a
    //declaration that is on only while its own condition is off) are refused, naming the variables.
    std::vector<Vars> VarsBefore;
    std::vector<std::string> GraphRoots{ Root };
    GraphRoots.insert(GraphRoots.end(), Grafts.begin(), Grafts.end());
    ChainGraph Chains(Lib, GraphRoots);
    for (int VarRound = 0;; ++VarRound)
    {
        Members.clear(); Before.clear();
        bool Settled = false;
        for (int Round = 0; Round < MembershipRounds; ++Round)
        {
            X.reset();                                                   // (the last round's composer and composition go first:
            std::vector<Slot>().swap(Res);                               // a round never holds two compositions of a long chain)
            X = std::make_unique<Composer>(Lib, Wv, ExecOnly, &Members, &Selected);
            X->Graph = &Chains;
            Comp R = X->Compose(Root, nullptr, std::string());
            //Parts follow the end, each after what it goes into (ApplyGrafts' order: a part after its target, siblings by CID).
            for (const auto &G : Grafts) R = X->Combine(std::move(R), X->Compose(G, nullptr, std::string()), OccKey(G, nullptr, std::string()), true);
            Res = std::move(R).Slots();
            std::set<std::string> Got;
            for (const auto &[C, N] : X->Count) Got.insert(C);
            if (Got == Members) { Settled = true; break; }
            if (std::find(Before.begin(), Before.end(), Got) != Before.end())
            {
                std::string Diff;
                std::vector<std::string> Sym;
                std::set_symmetric_difference(Got.begin(), Got.end(), Members.begin(), Members.end(), std::back_inserter(Sym));
                for (const auto &C : Sym) Diff += (Diff.empty() ? "" : ", ") + C;
                P.Error = "the conditions naming nodes contradict each other: " + Diff;
                Settled = true;
                break;
            }
            Before.push_back(Members);
            Members = std::move(Got);
        }
        if (!Settled) P.Error = "the conditions naming nodes did not settle in " + std::to_string(MembershipRounds) + " rounds";
        if (!P.Error.empty()) break;
        Vars Final = Builtins;
        for (const auto &[K, V] : ResolveVars(DeclsOf(Res), Builtins, Instance)) Final[K] = V;
        std::set<std::string> Read;
        for (const std::string &E : X->WhensRead) for (const std::string &N : VarsNamed(E)) Read.insert(N);
        std::string Moved;
        for (const std::string &N : Read)
        {
            const auto A = Wv.find(N), B = Final.find(N);
            if ((A == Wv.end()) != (B == Final.end()) || (A != Wv.end() && A->second != B->second)) Moved += (Moved.empty() ? "" : ", ") + N;
        }
        if (Moved.empty()) break;
        if (std::find(VarsBefore.begin(), VarsBefore.end(), Final) != VarsBefore.end() || VarRound + 1 >= MembershipRounds)
        {
            P.Error = "the variables layer conditions read never settle (a declaration on only while its own condition is off): " + Moved;
            break;
        }
        VarsBefore.push_back(Wv);
        Wv = std::move(Final);
    }
    P.WhenVars = Wv;
    P.Parts = Grafts;
    if (P.Error.empty()) P.Error = X->Error;
    for (const auto &[Part, In] : X->IntoChecks)                           // INTO judged on the final composition
    {
        bool Met = false;
        if (In->is_array()) for (const auto &M : *In) if (X->Count.count(Str(M)) || Selected.count(Str(M))) { Met = true; break; }
        if (!Met) X->Events.push_back({ "into-unmet", Part });
    }
    // the fold
    for (const Slot &S : Res)
    {
        const json &L = *S.Layer;
        const std::set<std::string> Exc(S.Exc.begin(), S.Exc.end());
        if (!ExecOnly) P.Steps.push_back({ S.From, S.At, S.Kind, S.Depth, ViewTakes(S.Through) ? ViewJson(S.Through) : json(), S.Ref });
        if (S.Kind == "NODE" || S.Kind == "INTO") continue;   // shown only
        if (IsContent(S.Kind))
        {
            Item It;
            It.Kind = S.Kind; It.Payload = Str(L[S.Kind]); It.Dir = S.Dir; It.From = S.From; It.At = S.At;
            if (ViewTakes(S.Through)) It.View = ViewJson(S.Through);
            It.Source = L.contains("SOURCE") ? L["SOURCE"] : json();
            It.Size = L.contains("SIZE") ? L["SIZE"] : json();
            It.Own = NsPath(L.contains("TARGET") ? Str(L["TARGET"]) : std::string("FILES")).second;
            It.Target = Place(It.Own, S.Prefix);
            if ((S.Kind == "DELTA" || S.Kind == "CODED" || S.Kind == "VIEW" || S.Kind == "TREE") && L.contains("BASE_SOURCES")) It.BaseSources = L["BASE_SOURCES"];
            if ((S.Kind == "CODED" || S.Kind == "VIEW") && L.contains("SIDES")) It.Sides = L["SIDES"];
            if (S.Kind == "CIDS") It.Files = { {"SUB", L.value("SUB", -1)}, {"PART", L.value("PART", 0)} };   // gen 10: which list of its node's file
            if (S.Kind == "CIDS" && L.contains("MEMBERS") && L["MEMBERS"].is_object())
            {   // members taken out of a container of another node: that node's file is where they are listed
                It.Files["MEMBERS"] = L["MEMBERS"];
                if (const Library::Entry *Te = Lib.Find(Str(L["MEMBERS"].value("NODE", json()))); Te && Te->Node && Te->Node->contains("GEN10"))
                {
                    const json &G = (*Te->Node)["GEN10"];
                    if (G.contains("PATH") && G["PATH"].is_string()) It.Files["MEMBERS"]["FILE"] = G["PATH"];
                    else if (G.contains("FILE") && !Te->Dir.empty()) It.Files["MEMBERS"]["FILE"] = Te->Dir + "/" + Str(G["FILE"]);
                }
            }
            if (S.Kind == "MAP") It.Files = { {"PART", L.value("PART", 0)} };   // gen 10: which root of its node's map
            if (S.Kind == "MAP" && L.contains("REMOVES"))                      // what its chain removes, placed as an EDIT is
                for (const auto &R : L["REMOVES"])
                    if (const auto A = MapFiles(S.Through, "FILES/" + NsPath(Str(R)).second, S.Prefix)) It.Removes.push_back(NsPath(*A).second);
            if (S.Kind == "CODED")
            {   //a coded stream: its format's description (the layer's own) and the name it appears by
                It.Description = L.contains("DESCRIPTION") ? L["DESCRIPTION"] : json();
                It.Name = L.contains("NAME") ? Str(L["NAME"]) : std::string();
                It.Decoded = L.contains("DECODED") && L["DECODED"].is_boolean() && L["DECODED"].get<bool>();
            }
            for (const auto &A : S.Exc) It.Except.push_back(NsPath(A).second);   // a re-provided copy: these stay below
            P.Seq.push_back(std::move(It));
        }
        else if (S.Kind == "EDIT")
        {
            const auto A = MapFiles(S.Through, "FILES/" + NsPath(Str(L["TARGET"])).second, S.Prefix);
            if (!A) continue;
            Item It;
            It.Kind = "EDIT"; It.Ops = L["EDIT"]; It.Target = NsPath(*A).second; It.From = S.From; It.At = S.At;
            P.Seq.push_back(std::move(It));
        }
        else if (S.Kind == "REG")
        {
            const json Arches = (L.contains("ARCH") && L["ARCH"].is_array() && !L["ARCH"].empty()) ? L["ARCH"] : json::array({ nullptr });
            const json Tree = RegTree(L);
            for (const auto &Arch : Arches) FoldReg(Tree, Arch, S.Through, P, Exc);
        }
        else if (S.Kind == "DLL")
        {
            for (const auto &[N, O] : L["DLL"].items())
            {
                if (Exc.count("DLL/" + Lower(N))) continue;
                const auto A = MapFact(S.Through, "DLL/" + N);
                if (!A) continue;
                const std::string N2 = Lower(A->substr(A->find('/') + 1));
                P.Dll.erase(N2);
                if (!O.is_null()) P.Dll[N2] = O;
            }
        }
        else if (S.Kind == "ENV")
        {
            for (const auto &[N, V] : L["ENV"].items())
                if (!Exc.count("ENV/" + N))
                    if (const auto A = MapFact(S.Through, "ENV/" + N)) Put(P.Env, A->substr(A->find('/') + 1), V);
        }
        else if (S.Kind == "VARS")
        {
            for (const auto &[N, D] : L["VARS"].items())
                if (!Exc.count("VARS/" + N))
                    if (const auto A = MapFact(S.Through, "VARS/" + N)) Put(P.Decls, A->substr(A->find('/') + 1), D);
        }
        else if (S.Kind == "EXEC")
        {
            if (L["EXEC"].is_object())
            {
                const bool Keep = std::any_of(Exc.begin(), Exc.end(), [](const std::string &A) { return A.rfind("EXEC/", 0) == 0; });
                const json Before = Keep ? P.Exec : json();
                for (const auto &[Lab, E] : L["EXEC"].items()) FoldExec(P.Exec, "EXEC/" + Lab, E, S.Through, S.Prefix);
                for (const std::string &A : Exc)                 // a re-provided copy: these parts stay as below
                    if (A.rfind("EXEC/", 0) == 0) RestorePath(P.Exec, Before, Split(A.substr(5), '/'));
            }
        }
        else if (S.Kind == "KEEP")
        {
            for (const auto &[A00, V] : L["KEEP"].items())
            {
                if (Exc.count("KEEP/" + A00)) continue;
                std::string A0 = A00, Unit;
                bool IsValue = false;   // a value: <key>#<value> (13) — the default value is the empty name, "<key>#"
                if (NsPath(A0).first == "REG" && A0.find('#') != std::string::npos)
                {
                    const size_t H = A0.rfind('#');
                    Unit = A0.substr(H + 1); A0 = A0.substr(0, H); IsValue = true;
                }
                const std::string Rest = IsValue ? "#" + Unit : std::string();
                auto A = NsPath(A0).first == "FILES" ? MapFiles(S.Through, A0, S.Prefix, &Rest) : MapFact(S.Through, A0, std::string(), &Rest);
                if (!A) continue;
                *A += Rest;
                Put(P.Keep, *A, V);
            }
        }
    }
    for (const auto &O : X->Order) P.Order.push_back(O.second);
    for (const std::string &C : P.Order)                                   // the composition's package folders, once each
        if (const Library::Entry *E = Lib.Find(C); E && std::find(P.Dirs.begin(), P.Dirs.end(), E->Dir) == P.Dirs.end()) P.Dirs.push_back(E->Dir);
    P.Events = X->Events;
    return P;
}

Plan Resolve(const Library &Lib, const std::string &Root, const Vars &Instance, const Vars &Builtins,
             const std::vector<std::string> &Grafts, const std::vector<std::string> *Selection)
{
    return ResolveImpl(Lib, Root, Instance, Builtins, Grafts, false, Selection);
}

Plan ResolveEntries(const Library &Lib, const std::string &Root)
{
    return ResolveImpl(Lib, Root, {}, {}, {}, true);
}

GraftIndex BuildGraftIndex(const Library &Lib)
{
    //Keyed by the members of a part's FIRST INTO layer: every part names at least one there, and the offer checks the rest.
    GraftIndex Idx;
    for (const auto &[H, E] : Lib.Nodes)
    {
        if (!E.Node->contains("LAYERS")) continue;
        const auto In = IntoLayers((*E.Node)["LAYERS"]);
        if (In.empty()) continue;
        for (const auto &M : (*In[0])["INTO"]) Idx[Str(M)].push_back(H);
    }
    return Idx;
}

namespace
{
std::vector<const json *> IntoOf(const Library &Lib, const std::string &G)
{
    const auto *E = Lib.Find(G);
    if (!E || !E->Node->contains("LAYERS")) return {};
    return IntoLayers((*E->Node)["LAYERS"]);
}
//How many INTO steps a part is from an end (a part into an end: 1, a part into that part: 2, …): the order parts are
//shown and applied in, so a part always follows what it goes into. Siblings have no order of their own.
int PartDepth(const Library &Lib, const std::string &G, std::set<std::string> &Seen)
{
    const auto In = IntoOf(Lib, G);
    if (In.empty() || !Seen.insert(G).second) return 0;
    int D = 0;
    for (const json *L : In) for (const auto &M : (*L)["INTO"]) D = std::max(D, PartDepth(Lib, Str(M), Seen));
    Seen.erase(G);
    return D + 1;
}
}

Offer OfferedGrafts(const Library &Lib, const GraftIndex &Idx, const Plan &P, const std::string &FaceUid)
{
    //THE HARD LINK (MetaPackageFormat 12 §12.5): a part is offered where what it goes INTO is the end being launched
    //(the root, the first occurrence) or a part applied to it — never because that node merely occurs somewhere
    //beneath (a version under a later version, a game under a derived end). Parts off the end's path are discarded.
    std::set<std::string> Points;
    if (!P.Order.empty()) Points.insert(P.Order.front());
    Points.insert(P.Parts.begin(), P.Parts.end());
    std::set<std::string> Set;
    for (const auto &C : Points)
        if (auto It = Idx.find(C); It != Idx.end()) Set.insert(It->second.begin(), It->second.end());
    //Several INTO layers: the part goes into ALL of them (a patch between two mods), each layer naming alternatives. It
    //is offered only once every layer has a member that is the end or an applied part.
    for (auto It = Set.begin(); It != Set.end();)
    {
        bool All = true;
        for (const json *L : IntoOf(Lib, *It))
        {
            bool One = false;
            for (const auto &M : (*L)["INTO"]) if (Points.count(Str(M))) { One = true; break; }
            if (!One) { All = false; break; }
        }
        It = All ? std::next(It) : Set.erase(It);
    }
    //A part a node of the row contains (FE holds UserPatch in a NODE layer) is part of it, not an option; an applied
    //part sits at the top, contained by nothing, and stays offered.
    for (const auto &C : P.Order)
        if (const auto *E = Lib.Find(C); E && E->Node->contains("LAYERS") && (*E->Node)["LAYERS"].is_array())
            for (const auto &L : (*E->Node)["LAYERS"])
                if (L.is_object() && L.contains("NODE")) Set.erase(Str(L["NODE"]));
    //No order is chosen between parts (none can exist: it would need knowledge of every mod): the list shows a part
    //after what it goes into, then by LABEL, then CID — a presentation, never a fold order.
    auto Label = [&](const std::string &G) { const auto *E = Lib.Find(G); return E ? Str(E->Node->value("LABEL", json())) : std::string(); };
    std::vector<std::pair<std::tuple<int, std::string, std::string>, std::string>> Keyed;
    for (const auto &G : Set) { std::set<std::string> Seen; Keyed.push_back({ { PartDepth(Lib, G, Seen), Label(G), G }, G }); }
    std::sort(Keyed.begin(), Keyed.end());
    Offer O;
    for (const auto &K : Keyed) O.Offered.push_back(K.second);
    //Pre-ticked: a part whose INTO layer naming what it goes into here says RECOMMENDED — never one carrying an entry of
    //its own (a graft card or row is launched from its own face, 09 / 23).
    (void)FaceUid;
    for (const auto &G : O.Offered)
    {
        const auto *E = Lib.Find(G);
        if (!E || !E->Node->contains("LAYERS") || !(*E->Node)["LAYERS"].is_array()) continue;
        if (OwnsGameEntry(*E->Node)) continue;
        for (const json *L : IntoOf(Lib, G))
        {
            if (!(L->contains("RECOMMENDED") && (*L)["RECOMMENDED"].is_boolean() && (*L)["RECOMMENDED"].get<bool>())) continue;
            bool Here = false;
            for (const auto &M : (*L)["INTO"]) if (Points.count(Str(M))) { Here = true; break; }
            if (Here) { O.Ticked.push_back(G); break; }
        }
    }
    return O;
}

int Unsatisfied(const Plan &P)
{
    int N = 0;
    for (const auto &E : P.Events) if (E.first == "into-unmet") ++N;
    return N;
}

std::vector<std::string> ApplyGrafts(const Library &Lib, const GraftIndex &Idx, const std::string &Root, const Vars &Instance,
                                     const Vars &Builtins, const std::string &FaceUid,
                                     const std::vector<std::string> *Requested, std::vector<std::string> *Dropped, bool EveryOffered)
{
    //The selection is a SET. Parts are applied in rounds: each round applies every selected part that is offered on the
    //end with the parts before it applied (a part after what it goes into), siblings by CID — the order the fold reads
    //them in, never a preference. A part whose INTO does not hold (its WHEN), or that leaves a requirement unmet, is
    //dropped and reported.
    std::vector<std::string> Applied;
    std::set<std::string> Refused;
    const auto Has = [](const std::vector<std::string> &V, const std::string &X) { return std::find(V.begin(), V.end(), X) != V.end(); };
    std::vector<std::string> Want;
    if (Requested) { for (const auto &G : *Requested) if (!Has(Want, G)) Want.push_back(G); }
    Plan P = Resolve(Lib, Root, Instance, Builtins, Applied);
    //Judged on the whole selection: a part's WHEN sees every selected part as present (presence is the selection's).
    const auto Trial = [&](const std::string &G, const std::vector<std::string> &Selection) {
        std::vector<std::string> T = Applied; T.push_back(G);
        std::vector<std::string> Sel = Selection; for (const auto &X : T) if (!Has(Sel, X)) Sel.push_back(X);
        return Resolve(Lib, Root, Instance, Builtins, T, &Sel);   // expands T; a WHEN reads the selection
    };
    for (;;)
    {
        std::vector<std::string> Round;
        const Offer O = OfferedGrafts(Lib, Idx, P, FaceUid);
        if (Requested) { for (const auto &G : O.Offered) if (Has(Want, G) && !Has(Applied, G) && !Refused.count(G)) Round.push_back(G); }
        else for (const auto &G : EveryOffered ? O.Offered : O.Ticked) if (!Has(Applied, G) && !Refused.count(G)) Round.push_back(G);
        std::sort(Round.begin(), Round.end());
        if (Round.empty()) break;
        bool Any = false;
        for (const auto &G : Round)
        {
            //judged beside what can be present: the parts offered this round and those applied — never a requested part
            //that is not offered here (it will not be in the launch); the final pass below settles later rounds
            Plan T = Trial(G, Round);
            bool Off = false;
            for (const auto &E : T.Events) if (E.second == G && (E.first == "into-off" || E.first == "into-unmet")) Off = true;
            if (!Off && Unsatisfied(T) <= Unsatisfied(P)) { Applied.push_back(G); P = std::move(T); Any = true; }
            else { Refused.insert(G); if (Dropped) Dropped->push_back(G); }
        }
        if (!Any) break;
    }
    //Judged once more as it will launch: the composition is what is applied (a requested part not offered here is not
    //present). A part off or unmet there goes, until nothing changes — else a part judged beside a part that never
    //came would launch off, or leave the row blocked.
    for (;;)
    {
        const Plan F = Resolve(Lib, Root, Instance, Builtins, Applied, &Applied);
        std::set<std::string> Bad;
        for (const auto &E : F.Events)
            if ((E.first == "into-off" || E.first == "into-unmet") && Has(Applied, E.second)) Bad.insert(E.second);
        if (Bad.empty()) break;
        std::vector<std::string> Kept;
        for (const auto &G : Applied) if (!Bad.count(G)) Kept.push_back(G);
        Applied = std::move(Kept);
        for (const auto &G : Bad) { Refused.insert(G); if (Dropped) Dropped->push_back(G); }
    }
    if (Requested && Dropped)
        for (const auto &G : Want) if (!Has(Applied, G) && !Refused.count(G)) Dropped->push_back(G);   // never offered here
    return Applied;
}

json PlanToJson(const Plan &P)
{
    json J = json::object();
    json Seq = json::array();
    for (const Item &I : P.Seq)
    {
        json E = json::object();
        E["kind"] = I.Kind;
        if (I.Kind == "EDIT") E["ops"] = I.Ops;
        else
        {
            E["payload"] = I.Payload; E["dir"] = I.Dir; E["source"] = I.Source; E["size"] = I.Size;
            E["view"] = I.View;
            if (!I.BaseSources.is_null()) E["base_sources"] = I.BaseSources;
            if (!I.Sides.is_null()) E["sides"] = I.Sides;
            if (I.Kind == "CODED") { E["description"] = I.Description; E["name"] = I.Name; }
            if (!I.Except.empty()) E["except"] = I.Except;
        }
        E["target"] = I.Target; E["from"] = I.From; E["at"] = I.At;
        Seq.push_back(std::move(E));
    }
    J["seq"] = Seq;
    json Reg = json::array();
    for (const auto &[K, V] : P.Reg)
        Reg.push_back(json::array({ V.Arch, Lower(V.Path), Lower(V.Name), V.Path, V.Name, V.Value }));
    J["reg"] = Reg;
    json Keys = json::array();
    for (const auto &[K, V] : P.RegKeys) Keys.push_back(json::array({ V.first, Lower(V.second), V.second }));
    J["regkeys"] = Keys;
    auto Pairs = [](const json &Obj) { json A = json::array(); for (const auto &[K, V] : Obj.items()) A.push_back(json::array({ K, V })); return A; };
    J["dll"] = Pairs(P.Dll); J["env"] = Pairs(P.Env); J["exec"] = Pairs(P.Exec); J["keep"] = Pairs(P.Keep); J["decls"] = Pairs(P.Decls);
    J["order"] = P.Order;
    J["parts"] = P.Parts;
    json Ev = json::array();
    for (const auto &[K, C] : P.Events) Ev.push_back(json::array({ K, C }));
    J["events"] = Ev;
    json Wv = json::object();
    for (const auto &[K, V] : P.WhenVars) Wv[K] = V;
    J["when_vars"] = Wv;
    J["error"] = P.Error;
    return J;
}

} // namespace Fold
