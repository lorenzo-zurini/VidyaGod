#include "node10.h"

#include <algorithm>
#include <istream>
#include <iterator>
#include <memory>
#include <ostream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

// Node10's FILES as a tree (spec 25.3, USER 31 December 2026: "the members describe the state so they should be in the
// node", "files and members should be listed as a nested tree"): the flat view every older reader of FILES works on,
// the tree of a flat list, a node read in one pass without holding its members, and a node written with them.

using nlohmann::ordered_json;

namespace Node10
{

namespace
{

bool EncOk(const std::string &E)
{
    if (E.empty()) return false;
    for (char X : E) if (!((X >= 'A' && X <= 'Z') || (X >= '0' && X <= '9') || X == '_')) return false;
    return true;
}

bool IsLink(const ordered_json &V) { return V.is_object() && V.size() == 1 && V.contains("LINK") && V["LINK"].is_string(); }

//A folder as FILES writes it: an object that is neither empty (a folder that must exist), nor a link
bool IsFolder(const std::string &K, const ordered_json &V) { return K.find('#') == std::string::npos && V.is_object() && !V.empty() && !IsLink(V); }

void Flatten(const ordered_json &T, const std::string &At, FlatList &Out)
{
    //(the folder's own removal first, wherever its "." is written: it is applied before its children)
    if (!At.empty() && T.contains(".")) Out.emplace_back(At, T["."]);
    for (const auto &[K, V] : T.items())
    {
        if (K == ".") continue;
        const std::string A = At.empty() ? K : At + "/" + K;
        if (K.find('#') != std::string::npos) { if (!IsContents(K)) Out.emplace_back(A, V); continue; }
        if (IsFolder(K, V)) { Flatten(V, A, Out); continue; }
        Out.emplace_back(A, V);
    }
}

// ---- the tree of a flat list
struct Dir;
struct Kid
{
    ordered_json Leaf;
    std::unique_ptr<Dir> D;
    Kid();
    ~Kid();
    Kid(Kid &&) noexcept;
};
struct Dir
{
    std::vector<std::string> Names;                          // its children, in the order they first came
    std::vector<Kid> Kids;
    std::unordered_map<std::string, size_t> At;
    bool Cleared = false;                                    // ".": null
    Kid *Find(const std::string &K) { const auto I = At.find(K); return I == At.end() ? nullptr : &Kids[I->second]; }
    Kid *Add(const std::string &K) { At.emplace(K, Kids.size()); Names.push_back(K); Kids.emplace_back(); return &Kids.back(); }
};
Kid::Kid() = default;
Kid::~Kid() = default;
Kid::Kid(Kid &&) noexcept = default;

ordered_json TreeOf(Dir &D)
{
    ordered_json::object_t O;
    O.reserve(D.Kids.size() + (D.Cleared ? 1 : 0));
    if (D.Cleared) O.emplace_back(".", nullptr);
    for (size_t I = 0; I < D.Kids.size(); ++I) O.emplace_back(D.Names[I], D.Kids[I].D ? TreeOf(*D.Kids[I].D) : std::move(D.Kids[I].Leaf));
    return ordered_json(std::move(O));
}

std::string Quoted(const std::string &S) { return ordered_json(S).dump(); }                     // (throws: not UTF-8)

} // namespace

bool IsMemberAddress(std::string_view A)
{
    const size_t H = A.rfind('#');                            // (a '#' in a name is written %23: every '#' is the format's)
    return H != std::string_view::npos && A.find(':', H) != std::string_view::npos;
}

namespace
{
//What follows a name in a contents key: one encoding, or several one after another ("JOIN#ZIP": the contents of a
//volume set joined from its first volume), each [A-Z0-9_]+
bool EncRun(std::string_view U)
{
    for (size_t A = 0;;)
    {
        const size_t B = U.find('#', A);
        if (!EncOk(std::string(U.substr(A, B == std::string_view::npos ? std::string_view::npos : B - A)))) return false;
        if (B == std::string_view::npos) return true;
        A = B + 1;
    }
}
}

void SameName::Forget(const std::string &Key)
{
    //(a member stays in mind while the keys that follow are its name and a byte that sorts no later than '/': its own
    //contents, a longer name, the folder of its name; it is forgotten once a key sorts past "<name>/")
    while (!Members.empty())
    {
        const std::string &C = Members.back();
        if (Key.size() > C.size() && Key.compare(0, C.size(), C) == 0 && static_cast<unsigned char>(Key[C.size()]) <= '/') break;
        Members.pop_back();
    }
}

bool IsContents(const std::string &Key)
{
    const size_t H = Key.find('#');
    if (H == std::string::npos || H == 0) return false;
    const std::string U = Key.substr(H + 1);
    return U != "TEXT" && EncRun(U);                         // (an edit has a ':' or is #TEXT; an encoding holds no ':')
}

std::string MemberKeyFault(const std::string &K)
{
    const size_t H = K.find('#');
    std::string N = K.substr(0, H);
    if (H == std::string::npos && N.size() > 1 && N.back() == '/') N.pop_back();   // (a folder of the name of a member beside it)
    if (N.empty() || N == "." || N == "..") return "an empty, '.' or '..' name";
    for (unsigned char C : N) if (C < 0x20 || C == 0x7f || C == '\\' || C == '/') return "a name with a '/', a backslash or a control byte";
    if (H != std::string::npos && !EncRun(std::string_view(K).substr(H + 1))) return "a '#' in a member's name is written %23 (a container's contents are <name>#<ENC>)";
    return std::string();
}

FlatList FlatFiles(const ordered_json &Files)
{
    FlatList Out;
    if (Files.is_object()) Flatten(Files, std::string(), Out);
    return Out;
}

FlatList ListOf(const ordered_json &FlatObject)
{
    FlatList Out;
    if (FlatObject.is_object()) { Out.reserve(FlatObject.size()); for (const auto &[K, V] : FlatObject.items()) Out.emplace_back(K, V); }
    return Out;
}

bool Nest(const FlatList &Flat, ordered_json &Out, std::string &Err)
{
    Dir Root;
    for (const auto &[Addr, V] : Flat)
    {
        //the names of its path (an edit's unit is its last name's, whole: it is never split)
        const size_t H = Addr.find('#');
        const std::string Path = Addr.substr(0, H), Unit = H == std::string::npos ? std::string() : Addr.substr(H);
        if (Path.empty() || Path.front() == '/' || Path.back() == '/') { Err = "'" + Addr + "': a path with an empty part"; return false; }
        Dir *D = &Root;
        size_t A = 0;
        for (;;)
        {
            const size_t B = Path.find('/', A);
            const std::string Name = Path.substr(A, B == std::string::npos ? std::string::npos : B - A);
            if (Name.empty() || Name == "." || Name == "..") { Err = "'" + Addr + "': a path with an empty, '.' or '..' part"; return false; }
            if (B == std::string::npos)
            {
                const std::string Key = Name + Unit;
                Kid *X = D->Find(Key);
                if (!X) { D->Add(Key)->Leaf = V; break; }
                if (!X->D) { X->Leaf = V; break; }                                // (the same address twice: the later one)
                if (V.is_null()) X->D->Cleared = true;                           // the folder emptied, and filled in this node
                else if (!(V.is_object() && V.empty())) { Err = "'" + Addr + "': a file where the node has a folder"; return false; }
                break;
            }
            Kid *X = D->Find(Name);
            if (!X) { X = D->Add(Name); X->D = std::make_unique<Dir>(); }
            else if (!X->D)
            {
                if (!X->Leaf.is_null() && !(X->Leaf.is_object() && X->Leaf.empty())) { Err = "'" + Addr + "': under '" + Name + "', which the node lists as a file"; return false; }
                X->D = std::make_unique<Dir>();
                X->D->Cleared = X->Leaf.is_null();
                X->Leaf = nullptr;
            }
            D = X->D.get();
            A = B + 1;
        }
    }
    Out = TreeOf(Root);
    return true;
}

bool NestNode(ordered_json &Node, std::string &Err)
{
    const auto One = [&](ordered_json &Holder) {
        if (!Holder.is_object() || !Holder.contains("FILES") || !Holder["FILES"].is_object()) return true;
        ordered_json T;
        if (!Nest(ListOf(Holder["FILES"]), T, Err)) return false;
        Holder["FILES"] = std::move(T);
        return true;
    };
    if (!One(Node)) return false;
    if (Node.is_object() && Node.contains("WHEN") && Node["WHEN"].is_object())
        for (auto It = Node["WHEN"].begin(); It != Node["WHEN"].end(); ++It) if (!One(It.value())) return false;
    return true;
}

void FlattenNode(ordered_json &Node)
{
    const auto One = [](ordered_json &Holder) {
        if (!Holder.is_object() || !Holder.contains("FILES") || !Holder["FILES"].is_object()) return;
        FlatList L = FlatFiles(Holder["FILES"]);
        ordered_json::object_t O;                              // (filled without a search for each key: an address comes once)
        O.reserve(L.size());
        for (auto &[K, V] : L) O.emplace_back(std::move(K), std::move(V));
        Holder["FILES"] = ordered_json(std::move(O));
    };
    One(Node);
    if (Node.is_object() && Node.contains("WHEN") && Node["WHEN"].is_object())
        for (auto It = Node["WHEN"].begin(); It != Node["WHEN"].end(); ++It) One(It.value());
}

// ---------------------------------------------------------------------------------------------- a node read in one pass
namespace
{

struct Sax
{
    using number_integer_t = ordered_json::number_integer_t;
    using number_unsigned_t = ordered_json::number_unsigned_t;
    using number_float_t = ordered_json::number_float_t;
    using string_t = ordered_json::string_t;
    using binary_t = ordered_json::binary_t;

    const bool Dom;
    const MemberFn &Fn;
    std::string Err;
    bool Stopped = false;
    ordered_json Root;
    //what is open, outside any contents: its place in the DOM, the key it is under, whether it is a folder of a FILES
    //tree (or the tree's root), and the names it holds so far
    struct Open { ordered_json *J = nullptr; std::string Key; bool Tree = false; bool Obj = false; bool Dropped = false; std::unordered_set<std::string> Names; };
    std::vector<Open> St;
    std::string Key;
    size_t TreeAt = 0;                                       // (in a tree) St's index of the tree's root
    int Sub = -1, When = -1;                                 // (in a tree) the branch it is of; the WHEN branches seen
    //inside a container's contents
    int M = 0;                                               // how many of its objects are open
    std::string MBase;                                       // the contents' address ("…/Meshes.bsa#BSA")
    std::vector<std::string> MKeys;                          // the member folders and inner contents open
    //The members of a container are written in the bytewise order of their addresses, each once (25.3): held by the
    //last key of each open folder (a folder's with its '/', an inner container's with its ':'), never by a set of all
    //its names: a folder of a million members is read in the memory of one name.
    std::vector<std::string> MLast;
    std::vector<SameName> MSame;                             // (per open folder: the members a folder of their name may follow)
    std::string MKey;
    int Arr = -1;                                            // (a member's list is open) how many values it has
    uint64_t Size = 0;
    std::string Cid;

    //(when Src is given) whether the bytes read are the compact form of what they say: each token as Canonical would
    //write it, held to the bytes at the place it must be
    const std::string *Src = nullptr;
    size_t Pos = 0;
    bool Canon = true;
    struct In { bool Obj; bool First; };
    std::vector<In> Cs;
    void Tok(const std::string &T) { if (!Src || !Canon) return; if (Src->compare(Pos, T.size(), T) != 0) Canon = false; Pos += T.size(); }
    void Val() { if (Src && !Cs.empty() && !Cs.back().Obj) { if (!Cs.back().First) Tok(","); Cs.back().First = false; } }
    void Opens(bool Obj) { if (!Src) return; Val(); Tok(Obj ? "{" : "["); Cs.push_back({ Obj, true }); }
    void Closes(bool Obj) { if (!Src) return; Tok(Obj ? "}" : "]"); if (!Cs.empty()) Cs.pop_back(); }
    void Scalar(const ordered_json &V) { if (!Src) return; Val(); if (Canon) Tok(V.dump()); }

    Sax(bool D, const MemberFn &F) : Dom(D), Fn(F) {}
    bool Fail(const std::string &W) { if (Err.empty()) Err = W; return false; }

    std::string Address() const
    {
        std::string A = MBase;
        bool Colon = true;                                   // (after a contents key: ':', after a folder: '/')
        for (size_t I = 0; I <= MKeys.size(); ++I)
        {
            const std::string &K = I < MKeys.size() ? MKeys[I] : MKey;
            A += Colon ? ':' : '/';
            A += K;
            Colon = K.find('#') != std::string::npos;
        }
        return A;
    }
    //the key of the value at hand, as its addresses sort: after the one before it in its folder, or refused
    bool InOrder(const std::string &Sorts)
    {
        if (!MLast.back().empty() && !(MLast.back() < Sorts)) return Fail("'" + Address() + "': a container's members are written in the order of their addresses, each once");
        MLast.back() = Sorts;
        return true;
    }
    bool Member(bool Gone)
    {
        if (MKey.find('#') != std::string::npos) return Fail("'" + Address() + "': a container's contents are a tree");
        if (MKey.size() > 1 && MKey.back() == '/') return Fail("'" + Address() + "': a key that ends in '/' is a folder of members");
        if (!InOrder(MKey)) return false;
        MSame.back().Member(MKey);
        if (Fn && !Fn(Address(), Gone, Gone ? 0 : Size, Gone ? std::string() : Cid)) { Stopped = true; return false; }
        return true;
    }
    //a value outside any contents
    bool Put(ordered_json V, bool Opens, bool Obj)
    {
        ordered_json *Where = nullptr;
        if (Dom)
        {
            if (St.empty()) { Root = std::move(V); Where = &Root; }
            else if (St.back().Obj) { auto &O = St.back().J->get_ref<ordered_json::object_t &>(); O.emplace_back(Key, std::move(V)); Where = &O.back().second; }
            else { St.back().J->push_back(std::move(V)); Where = &St.back().J->back(); }
        }
        if (!Opens) return true;
        Open N; N.J = Where; N.Key = Key; N.Obj = Obj;
        if (Obj && !St.empty() && St.back().Obj)
        {
            const bool AtRoot = St.size() == 1, InWhen = St.size() == 3 && St[1].Key == "WHEN";
            if (Key == "FILES" && (AtRoot || InWhen)) { N.Tree = true; TreeAt = St.size(); Sub = InWhen ? When : -1; }
            else if (St.back().Tree && Key.find('#') == std::string::npos) N.Tree = true;
        }
        St.push_back(std::move(N));
        return true;
    }

    bool key(string_t &K)
    {
        if (Src) { if (!Cs.empty()) { if (!Cs.back().First) Tok(","); Cs.back().First = false; } if (Canon) Tok(Quoted(K) + ":"); }
        if (M > 0)
        {
            if (const std::string W = MemberKeyFault(K); !W.empty()) return Fail("'" + MBase + "': " + W);
            MKey = K;
            return true;
        }
        if (!St.back().Names.insert(K).second) return Fail("'" + K + "' twice in one object");
        if (St.size() == 2 && St[1].Key == "WHEN" && St[1].Obj) ++When;
        Key = K;
        return true;
    }
    bool start_object(std::size_t)
    {
        Opens(true);
        if (M > 0)
        {
            if (Arr >= 0) return Fail("'" + Address() + "': a member is [size, CID], a folder or null");
            if (MKey.find('#') != std::string::npos) { if (!InOrder(MKey + ':')) return false; MSame.back().Forget(MKey); }
            else
            {   // (a folder: its key ends in '/' exactly when a member of its name is beside it)
                const bool Slash = MKey.size() > 1 && MKey.back() == '/';
                if (Slash) MKey.pop_back();
                if (MSame.back().Folder(MKey) != Slash) return Fail("'" + Address() + "': a folder of members is written \"<name>/\" beside a member of its name, and only then");
                if (!InOrder(MKey + '/')) return false;
            }
            MKeys.push_back(MKey); MLast.emplace_back(); MSame.emplace_back(); ++M;
            return true;
        }
        if (!St.empty() && St.back().Obj && St.back().Tree && IsContents(Key))
        {
            std::string A;
            for (size_t I = TreeAt + 1; I < St.size(); ++I) { A += St[I].Key; A += '/'; }
            if (const std::string W = MemberKeyFault(Key); !W.empty()) return Fail("'" + A + Key + "': " + W);   // (its file's name: no part of the node read holds it)
            MBase = FileAddress(Sub, A + Key);
            M = 1; MKeys.clear(); MLast.clear(); MLast.emplace_back(); MSame.clear(); MSame.emplace_back(); MKey.clear();
            St.back().Dropped = true;                           // (the folder holds contents the node read does not)
            return true;
        }
        return Put(ordered_json::object(), true, true);
    }
    bool end_object()
    {
        Closes(true);
        if (M > 0)
        {
            MLast.pop_back(); MSame.pop_back();
            if (--M > 0) { MKey = MKeys.back(); MKeys.pop_back(); }
            return true;
        }
        //A folder that held nothing but contents is no folder of the node read: left there empty it would say "a folder
        //that must exist" ({}), which the node does not say. It goes, and the folder above it is looked at the same way.
        const Open Was = std::move(St.back());
        St.pop_back();
        if (Dom && Was.Tree && Was.Dropped && St.size() > TreeAt && Was.J && Was.J->empty() && St.back().Obj)
        {
            auto &O = St.back().J->get_ref<ordered_json::object_t &>();
            if (!O.empty() && &O.back().second == Was.J) { O.pop_back(); St.back().Names.erase(Was.Key); St.back().Dropped = true; }
        }
        return true;
    }
    bool start_array(std::size_t)
    {
        Opens(false);
        if (M > 0) { if (Arr >= 0) return Fail("'" + Address() + "': a member is [size, CID], a folder or null"); Arr = 0; return true; }
        return Put(ordered_json::array(), true, false);
    }
    bool end_array()
    {
        Closes(false);
        if (M > 0)
        {
            if (Arr != 2) return Fail("'" + Address() + "': a member is [size, CID]");
            Arr = -1;
            return Member(false);
        }
        St.pop_back();
        return true;
    }
    bool null() { Scalar(nullptr); if (M > 0) return Arr >= 0 ? Fail("'" + Address() + "': a member is [size, CID]") : Member(true); return Put(nullptr, false, false); }
    bool boolean(bool V) { Scalar(V); if (M > 0) return Fail("'" + Address() + "': a member is [size, CID], a folder or null"); return Put(V, false, false); }
    bool number_integer(number_integer_t V) { Scalar(V); if (M > 0) return Fail("'" + Address() + "': a size is a whole number, not negative"); return Put(V, false, false); }
    bool number_unsigned(number_unsigned_t V)
    {
        Scalar(V);
        if (M > 0) { if (Arr != 0) return Fail("'" + Address() + "': a member is [size, CID], a folder or null"); Size = V; Arr = 1; return true; }
        return Put(V, false, false);
    }
    bool number_float(number_float_t V, const string_t &) { Scalar(V); if (M > 0) return Fail("'" + Address() + "': a size is a whole number"); return Put(V, false, false); }
    bool string(string_t &V)
    {
        Scalar(V);
        if (M > 0) { if (Arr != 1 || V.empty()) return Fail("'" + Address() + "': a member is [size, CID], a folder or null"); Cid = V; Arr = 2; return true; }
        return Put(std::move(V), false, false);
    }
    bool binary(binary_t &) { return Fail("a binary value"); }
    bool parse_error(std::size_t At, const std::string &, const nlohmann::detail::exception &) { return Fail("not JSON (it stops reading as such at byte " + std::to_string(At) + ")"); }
};

} // namespace

bool Read(std::istream &In, ordered_json *Shallow, const MemberFn &OnMember, std::string &Err)
{
    Sax H(Shallow != nullptr, OnMember);
    const bool Ok = ordered_json::sax_parse(In, &H);
    if (!Ok && !H.Stopped) { Err = H.Err.empty() ? std::string("not JSON") : H.Err; return false; }
    if (Shallow) *Shallow = std::move(H.Root);
    return true;
}

bool Read(const std::string &Bytes, ordered_json *Shallow, const MemberFn &OnMember, std::string &Err, bool *Canonical)
{
    Sax H(Shallow != nullptr, OnMember);
    if (Canonical) H.Src = &Bytes;
    const bool Ok = ordered_json::sax_parse(Bytes.begin(), Bytes.end(), &H);
    if (!Ok && !H.Stopped) { Err = H.Err.empty() ? std::string("not JSON") : H.Err; return false; }
    if (Shallow) *Shallow = std::move(H.Root);
    if (Canonical) *Canonical = !H.Stopped && H.Canon && H.Pos == Bytes.size();
    return true;
}

bool ReadFlat(const std::string &Bytes, ordered_json &FlatNode, const MemberFn &OnMember, std::string &Err)
{
    if (!Read(Bytes, &FlatNode, OnMember, Err)) return false;
    FlattenNode(FlatNode);
    return true;
}

ordered_json ParseFlat(const std::string &Bytes, std::string *Why)
{
    ordered_json J;
    std::string Err;
    if (!Read(Bytes, &J, nullptr, Err)) { if (Why) *Why = Err; return ordered_json(ordered_json::value_t::discarded); }
    if (Why)
    {
        ordered_json Tree = J;                               // (checked as the tree it is, or the tree of its flat lists)
        if (!Is(Tree)) *Why = "not a gen 10 node";
        else if (!NestNode(Tree, *Why)) {}
        else *Why = Check(Tree);
    }
    FlattenNode(J);
    return J;
}

namespace
{
//Whether an address ends in a container's contents ("…#<ENC>"): what a ':' may follow
bool EndsInContents(std::string_view A)
{
    const size_t H = A.rfind('#');
    if (H == std::string_view::npos || H + 1 >= A.size()) return false;
    for (size_t I = H + 1; I < A.size(); ++I) if (!((A[I] >= 'A' && A[I] <= 'Z') || (A[I] >= '0' && A[I] <= '9') || A[I] == '_')) return false;
    return true;
}
}

bool Under(std::string_view A, std::string_view Of)
{
    if (A.size() <= Of.size() || A.compare(0, Of.size(), Of) != 0) return false;
    return A[Of.size()] == '/' || (A[Of.size()] == ':' && EndsInContents(Of));
}

bool MembersTaken(std::istream &Node, const std::vector<std::pair<std::string, std::string>> &Takes, const std::vector<std::string> &Leave,
                  const TakenFn &Fn, std::string &Err)
{
    std::unordered_map<std::string, std::vector<size_t>> By;                         // an address taken: the takes of it
    for (size_t I = 0; I < Takes.size(); ++I) By[Takes[I].first].push_back(I);
    std::unordered_set<std::string> Left(Leave.begin(), Leave.end());
    const auto Place = [&](const std::string &A, size_t Cut, uint64_t Size, const std::string &Cid) {
        //(Cut: where the taken address ends in A; A.size(): the member itself is what is taken)
        const auto It = By.find(A.substr(0, Cut));
        if (It == By.end()) return;
        const std::string Rest = Cut < A.size() ? A.substr(Cut + 1) : std::string();
        if (Rest.find('#') != std::string::npos) return;                           // (inside a container that is itself taken as a file)
        std::string Rel;
        for (size_t I = 0; I < Rest.size(); ++I)
        {
            if (Rest[I] == '%' && Rest.compare(I, 3, "%23") == 0) { Rel += '#'; I += 2; }
            else if (Rest[I] == '%' && Rest.compare(I, 3, "%25") == 0) { Rel += '%'; I += 2; }
            else Rel += Rest[I];
        }
        for (size_t T : It->second)
        {
            const std::string &Name = Takes[T].second;
            Fn(Name.empty() ? Rel : Rel.empty() ? Name : Name + "/" + Rel, Size, Cid, A, T);
        }
    };
    return Read(Node, nullptr, [&](const std::string &A, bool Gone, uint64_t Size, const std::string &Cid) {
        if (Gone) return true;
        //every address A is under (each '/' and each ':' after a contents key), and A itself; left out wherever one
        //of them, or A, is left out
        std::vector<size_t> Cuts;
        for (size_t I = 0; I < A.size(); ++I)
            if (A[I] == '/' || (A[I] == ':' && EndsInContents(std::string_view(A).substr(0, I)))) Cuts.push_back(I);
        Cuts.push_back(A.size());
        //(25.2: the most specific key decides. A take gives A unless something between the taken address and A, or A
        //itself, is left out: a take of what lies inside a place that is left out brings it back)
        size_t LeftAt = 0;
        bool AnyLeft = false;
        if (!Left.empty()) for (size_t C : Cuts) if (Left.count(A.substr(0, C))) { LeftAt = C; AnyLeft = true; }
        for (size_t C : Cuts) if (!AnyLeft || C >= LeftAt) { if (AnyLeft && C == LeftAt) continue; Place(A, C, Size, Cid); }
        return true; }, Err);
}

// ------------------------------------------------------------------------------------------------- a node written
bool MemberTree::Add(const std::string &Path, bool Gone, uint64_t Size, const std::string &Cid, std::string &Err)
{
    if (!Prev.empty() && !(Prev < Path)) { Err = "members are not in order ('" + Path + "' after '" + Prev + "')"; return false; }
    Prev = Path;
    //its keys: the names of its path, an inner container's "<member>#<ENC>" among them
    std::vector<std::string> Keys;
    for (size_t At = 0;;)
    {
        const size_t H = Path.find('#', At);
        const std::string Seg = Path.substr(At, H == std::string::npos ? std::string::npos : H - At);
        for (size_t A = 0;;)
        {
            const size_t B = Seg.find('/', A);
            Keys.push_back(Seg.substr(A, B == std::string::npos ? std::string::npos : B - A));
            if (B == std::string::npos) break;
            A = B + 1;
        }
        if (H == std::string::npos) break;
        const size_t C = Path.find(':', H + 1);              // (every '#' up to it is the format's: "#JOIN#ZIP")
        if (C == std::string::npos) { Err = "'" + Path + "' is no member (a member is <container>#<ENC>:<path>)"; return false; }
        Keys.back() += Path.substr(H, C - H);
        At = C + 1;
    }
    for (const std::string &K : Keys) if (const std::string W = MemberKeyFault(K); !W.empty()) { Err = "'" + Path + "': " + W; return false; }
    if (Keys.back().find('#') != std::string::npos) { Err = "'" + Path + "' is no member"; return false; }
    if (!Started) { O << '{'; Started = true; First = true; }
    size_t Same = 0;
    while (Same < Open.size() && Same + 1 < Keys.size() && Open[Same] == Keys[Same]) ++Same;
    for (; Open.size() > Same; Open.pop_back()) { O << '}'; Beside.pop_back(); }   // (what is closed held a member: First is false already)
    if (Beside.empty()) Beside.emplace_back();
    try
    {
        for (size_t I = Same; I + 1 < Keys.size(); ++I)
        {
            if (!First) O << ',';
            // (a folder of the name of a member beside it: its key ends in '/', so that no two keys are the same)
            const bool Inner = Keys[I].find('#') != std::string::npos;
            const bool Slash = !Inner && Beside.back().Folder(Keys[I]);
            if (Inner) Beside.back().Forget(Keys[I]);
            O << Quoted(Slash ? Keys[I] + "/" : Keys[I]) << ":{";
            Open.push_back(Keys[I]); Beside.emplace_back(); First = true;
        }
        if (!First) O << ',';
        O << Quoted(Keys.back()) << ':';
        if (Gone) O << "null"; else O << '[' << Size << ',' << Quoted(Cid) << ']';
        Beside.back().Member(Keys.back());
        First = false;
    }
    catch (const std::exception &) { Err = "'" + Path + "': a name that is not UTF-8"; return false; }
    return true;
}

void MemberTree::Finish()
{
    if (!Started) { O << "{}"; Started = true; return; }
    for (; !Open.empty(); Open.pop_back()) O << '}';
    O << '}';
}

bool AddContents(ordered_json &Node, const std::string &Address, std::string &Err)
{
    //the FILES it is in: the node's own, or a WHEN branch's by its number
    std::string A = Address;
    ordered_json *Holder = &Node;
    if (A.rfind("%WHEN", 0) == 0)
    {
        const size_t E = A.find("%/", 5);
        size_t N = 0;
        for (size_t I = 5; E != std::string::npos && I < E; ++I) { if (A[I] < '0' || A[I] > '9') { N = 0; break; } N = N * 10 + static_cast<size_t>(A[I] - '0'); }
        if (!N || !Node.contains("WHEN") || !Node["WHEN"].is_object() || N > Node["WHEN"].size()) { Err = "'" + Address + "': the node has no such WHEN branch"; return false; }
        auto It = Node["WHEN"].begin();
        std::advance(It, static_cast<long>(N - 1));
        Holder = &It.value();
        A = A.substr(E + 2);
    }
    if (!Holder->is_object()) { Err = "'" + Address + "': not in a node"; return false; }
    if (!Holder->contains("FILES"))
    {   //(its fields stay in the format's order)
        ordered_json R = ordered_json::object();
        bool Put = false;
        const auto &Order = FieldOrder();
        const auto Rank = [&](const std::string &K) { return std::find(Order.begin(), Order.end(), K) - Order.begin(); };
        for (auto &[K, V] : Holder->items()) { if (!Put && Rank(K) > Rank("FILES")) { R["FILES"] = ordered_json::object(); Put = true; } R[K] = V; }
        if (!Put) R["FILES"] = ordered_json::object();
        *Holder = std::move(R);
    }
    ordered_json *T = &(*Holder)["FILES"];
    const size_t H = A.find('#');
    if (H == std::string::npos || !IsContents(A.substr(A.rfind('/', H) == std::string::npos ? 0 : A.rfind('/', H) + 1))) { Err = "'" + Address + "' is no container's contents"; return false; }
    for (size_t At = 0;;)
    {
        const size_t B = A.find('/', At);
        if (B == std::string::npos || B > H)
        {
            const std::string Key = A.substr(At), Name = A.substr(At, H - At);
            auto &O = T->get_ref<ordered_json::object_t &>();
            for (const auto &Kv : O)
            {
                if (Kv.first == Key) return true;                                // (there already)
                if (Kv.first == Name && Kv.second.is_array()) return true;       // (listed: its contents are written after it)
            }
            O.emplace_back(Key, ordered_json::object());
            return true;
        }
        const std::string Name = A.substr(At, B - At);
        if (!T->contains(Name)) (*T)[Name] = ordered_json::object();
        ordered_json &Next = (*T)[Name];
        if (!Next.is_object() || IsLink(Next)) { Err = "'" + Address + "': '" + Name + "' is no folder in the node"; return false; }
        T = &Next;
        At = B + 1;
    }
}

namespace
{

bool WriteTree(std::ostream &O, const ordered_json &T, const std::string &At, int Sub, ContentsSource *C, std::string &Err)
{
    O << '{';
    bool First = true;
    for (const auto &[K, V] : T.items())
    {
        if (!First) O << ',';
        First = false;
        O << Quoted(K) << ':';
        const std::string A = At.empty() ? K : At + "/" + K;
        if (IsFolder(K, V) && K != ".") { if (!WriteTree(O, V, A, Sub, C, Err)) return false; continue; }
        if (C && IsContents(K)) { if (!C->Write(FileAddress(Sub, A), O, Err)) return false; continue; }
        O << V.dump();
        if (C && V.is_array() && K.find('#') == std::string::npos)
            for (const std::string &Enc : C->Of(FileAddress(Sub, A)))
            {
                O << ',' << Quoted(K + "#" + Enc) << ':';
                if (!C->Write(FileAddress(Sub, A) + "#" + Enc, O, Err)) return false;
            }
    }
    O << '}';
    return true;
}

} // namespace

bool Write(std::ostream &O, const ordered_json &J, ContentsSource *Contents, std::string &Err)
{
    try
    {
        if (!J.is_object()) { O << J.dump(); return true; }
        O << '{';
        bool First = true;
        for (const auto &[K, V] : J.items())
        {
            if (!First) O << ',';
            First = false;
            O << Quoted(K) << ':';
            if (K == "FILES" && V.is_object()) { if (!WriteTree(O, V, std::string(), -1, Contents, Err)) return false; }
            else if (K == "WHEN" && V.is_object())
            {
                O << '{';
                int W = 0;
                for (const auto &[Cond, T] : V.items())
                {
                    if (W) O << ',';
                    O << Quoted(Cond) << ':';
                    if (!T.is_object()) { O << T.dump(); ++W; continue; }
                    O << '{';
                    bool F2 = true;
                    for (const auto &[K2, V2] : T.items())
                    {
                        if (!F2) O << ',';
                        F2 = false;
                        O << Quoted(K2) << ':';
                        if (K2 == "FILES" && V2.is_object()) { if (!WriteTree(O, V2, std::string(), W, Contents, Err)) return false; }
                        else O << V2.dump();
                    }
                    O << '}';
                    ++W;
                }
                O << '}';
            }
            else O << V.dump();
        }
        O << '}';
    }
    catch (const std::exception &) { Err = "the node holds a text that is not UTF-8"; return false; }
    return true;
}

} // namespace Node10
