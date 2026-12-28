#include "resolve.h"
#include "cid.h"
#include "d3proof.h"
#include "fold.h"
#include "node10.h"
#include "nodegraph.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>

namespace Build
{

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

bool EntryOfValue(const std::string &Path, const json &V, StateEntry *E)
{
    E->Path = Path; E->Size = 0; E->Cid.clear(); E->Mode.clear(); E->Target.clear();
    if (V.is_array() && (V.size() == 2 || V.size() == 3) && V[0].is_number_integer() && V[0].get<int64_t>() >= 0 && V[1].is_string())
    {
        E->K = StateEntry::File; E->Size = V[0].is_number_unsigned() ? V[0].get<uint64_t>() : static_cast<uint64_t>(V[0].get<int64_t>()); E->Cid = V[1].get<std::string>();
        if (V.size() == 3) { if (!V[2].is_string()) return false; E->Mode = V[2].get<std::string>(); }
        return true;
    }
    if (V.is_object() && V.empty()) { E->K = StateEntry::Folder; return true; }
    if (V.is_object() && V.size() == 1 && V.contains("LINK") && V["LINK"].is_string()) { E->K = StateEntry::Link; E->Target = V["LINK"].get<std::string>(); return true; }
    return false;
}

json ValueOfEntry(const StateEntry &E)
{
    if (E.K == StateEntry::Folder) return json::object();
    if (E.K == StateEntry::Link) return json{ { "LINK", E.Target } };
    json V = json::array({ E.Size, E.Cid });
    if (!E.Mode.empty()) V.push_back(E.Mode);
    return V;
}

namespace {

// The state Base with edits applied: each a path and its FILES value, null removing the path. Given in the order they
// are made: a path given twice is what it was given last (and a null among them still removes what the base holds
// under it). Streams Base; holds nothing but the edits.
StateRoot ApplyEdits(Table &Store, const StateRoot *Base, std::vector<std::pair<std::string, const json *>> &Ed, std::string *Error)
{
    std::stable_sort(Ed.begin(), Ed.end(), [](const auto &A, const auto &B) { return A.first < B.first; });
    std::vector<std::string> Removed;
    for (const auto &[P, V] : Ed) if (V->is_null()) Removed.push_back(P + "/");
    {   // (the last of each path: what the path is once every edit is made)
        size_t N = 0;
        for (size_t K = 0; K < Ed.size(); ++K)
            if (K + 1 == Ed.size() || Ed[K + 1].first != Ed[K].first) { if (N != K) Ed[N] = std::move(Ed[K]); ++N; }
        Ed.resize(N);
    }
    StateBuilder Out(Store);
    size_t I = 0;
    bool Ok = true;
    auto Emit = [&](const std::string &Path, const json &V) {
        if (V.is_null()) return;
        StateEntry E;
        if (!EntryOfValue(Path, V, &E)) { Ok = false; if (Error) *Error = "a FILES value the builder does not resolve: " + Path; return; }
        Out.Add(E);
    };
    auto Flush = [&](const std::string *Upto) {           // edits before Upto (or all)
        while (I < Ed.size() && (!Upto || Ed[I].first < *Upto)) { Emit(Ed[I].first, *Ed[I].second); ++I; }
    };
    if (Base)
    {
        // a null removes the path and, a folder, everything below it the base holds (a file the edits add inside it stays:
        // the edits are emitted as they come); the folders removed so far, in path order, so a prefix check suffices
        std::vector<std::string> Gone = std::move(Removed);
        std::sort(Gone.begin(), Gone.end());
        auto Below = [&](const std::string &Path) {
            auto It = std::upper_bound(Gone.begin(), Gone.end(), Path);
            while (It != Gone.begin()) { --It; if (Path.compare(0, It->size(), *It) == 0) return true; if (Path.compare(0, 1, *It, 0, 1) != 0) break; }
            return false;
        };
        StateReader R(Store, *Base);
        R.ForEach([&](const StateEntry &E) {
            Flush(&E.Path);
            if (I < Ed.size() && Ed[I].first == E.Path) { Emit(E.Path, *Ed[I].second); ++I; }   // replaced, or removed by null
            else if (!Below(E.Path)) Out.Add(E);
            return Ok;
        });
    }
    Flush(nullptr);
    return Out.Finish();
}

// The paths a composition removes, kept as a state of their own (each a folder entry): Base's, and More. Nothing in
// it can fail: a path is only ever added.
StateRoot WithRemoved(Table &Store, const StateRoot *Base, std::vector<std::string> More)
{
    std::sort(More.begin(), More.end());
    More.erase(std::unique(More.begin(), More.end()), More.end());
    StateBuilder Out(Store);
    size_t I = 0;
    auto Add = [&](const std::string &Path) { StateEntry E; E.Path = Path; E.K = StateEntry::Folder; Out.Add(E); };
    if (Base)
        StateReader(Store, *Base).ForEach([&](const StateEntry &E) {
            for (; I < More.size() && More[I] < E.Path; ++I) Add(More[I]);
            if (I < More.size() && More[I] == E.Path) ++I;
            Add(E.Path);
            return true; });
    for (; I < More.size(); ++I) Add(More[I]);
    return Out.Finish();
}

} // namespace

StateRoot ApplyFiles(Table &Store, const StateRoot *Base, const json &Files, std::string *Error)
{
    std::vector<std::pair<std::string, const json *>> Ed;
    // (a key with a '#' is an edit, its value the op: the engine applies it at launch over the file the state holds. It
    // names no bytes of its own, so the state, and the storage made from it, leave it out)
    if (Files.is_object()) for (auto It = Files.begin(); It != Files.end(); ++It) if (It.key().find('#') == std::string::npos) Ed.emplace_back(It.key(), &It.value());
    return ApplyEdits(Store, Base, Ed, Error);
}

json FilesDiff(const Table &Store, const StateRoot &Parent, const StateRoot &Child)
{
    json F = json::object();
    Diff(Store, Parent, Child, [&](const StateEntry *Old, const StateEntry *New) {
        if (New) F[New->Path] = ValueOfEntry(*New);
        else F[Old->Path] = nullptr;
    });
    return F;
}

namespace {

std::string ReadAll(const std::string &P)
{
    std::ifstream I(P, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(I), {});
}

std::string CidOfBytes(const std::string &B)
{
    size_t At = 0;
    return Cid::OfContent([&](char *D, size_t N) { const size_t K = std::min(N, B.size() - At); std::memcpy(D, B.data() + At, K); At += K; return K; });
}

// The node file in Folder whose bytes have this CID (the store remembers where each committed node is).
std::string NodeFileOf(Table &Store, const std::string &Folder, const std::string &C)
{
    std::string P;
    // (a remembered path is taken only while the file there is still that node: one written again since is asked of the folder)
    if (Store.Get(KeyOf(KindNode, "node:" + C), &P) && fs::exists(P) && CidOfBytes(ReadAll(P)) == C) return P;
    std::error_code Ec;
    for (const auto &E : fs::directory_iterator(Folder, Ec))
        if (E.path().extension() == ".json" && CidOfBytes(ReadAll(E.path().string())) == C) return E.path().string();
    return std::string();
}

bool Resolve(Table &Store, const std::string &Path, StateRoot *Out, std::string *Error, int Depth);
bool Removals(Table &Store, const std::string &Path, StateRoot *Gone, bool *Laid, std::string *Error, int Depth);

// The paths a node's own FILES remove (its nulls; a key with a '#' is an edit).
std::vector<std::string> NullsOf(const json &Node)
{
    std::vector<std::string> Out;
    if (Node.contains("FILES") && Node["FILES"].is_object())
        for (auto F = Node["FILES"].begin(); F != Node["FILES"].end(); ++F)
            if (F.value().is_null() && F.key().find('#') == std::string::npos) Out.push_back(F.key());
    return Out;
}

// What a chain of builds is made of, resolved by the chain's own rule: no TAKE, or one node taken whole, then the FILES.
bool IsChain(const json &J)
{
    return !J.contains("INTO") && !J.contains("WHEN")
        && (!J.contains("TAKE") || (J["TAKE"].size() == 1 && J["TAKE"].begin().key() != "." && J["TAKE"].begin().key().find('/') == std::string::npos
                                    && J["TAKE"].begin().value().is_boolean() && J["TAKE"].begin().value().get<bool>()));
}

// Where the fold put an address of a node. Own: the address as the node has it; Placed: as the fold gave it (Fold's
// Place: under the places of the TAKEs it came through, a path anchored at a %variable% or a drive staying where it
// is). *Under: the folders it went under ("" when it stayed). False when Placed is neither.
bool PlaceOf(const std::string &Own, const std::string &Placed, std::string *Under)
{
    Under->clear();
    if (Placed == Own) return true;
    if (Own.empty()) { *Under = Placed; return true; }
    if (Placed.size() <= Own.size() + 1 || Placed.compare(Placed.size() - Own.size(), Own.size(), Own) != 0 || Placed[Placed.size() - Own.size() - 1] != '/') return false;
    *Under = Placed.substr(0, Placed.size() - Own.size() - 1);
    return true;
}

// Whether a view (Fold::Item::View: [TAKE, TARGET, LEAVE] steps, innermost first) leaves an address out by its name as
// written: what a mount hides (a layer's hide list, NodeLower::ContentOps). The fold's own answer (Fold::ThroughView,
// LeaveMatch) takes any case of the letters.
bool LeftOutAsWritten(const Fold::json &View, std::string Addr)
{
    for (const auto &St : View)
    {
        if (!St.is_array() || St.size() < 2) continue;
        if (St.size() == 3 && St[2].is_array())
            for (const auto &L : St[2])
            {
                std::string S = L.is_string() ? L.get<std::string>() : std::string();
                while (!S.empty() && S.back() == '/') S.pop_back();
                if (!S.empty() && (Addr == S || Addr.compare(0, S.size() + 1, S + "/") == 0)) return true;
            }
        if (St[1].is_string() && !St[1].get<std::string>().empty() && Addr.size() >= 6) Addr = "FILES/" + Fold::PlaceUnder(Addr.substr(6), St[1].get<std::string>());
    }
    return false;
}

// Why a node's shape is not resolved ("" when it is), from its layers as the engine lowers them: what a launch decides,
// and what the builder does not lay down yet. *Takes: the nodes it takes, added. One rule for the composer, which
// refuses as it reads the nodes, and for a repack's look at the node files before it builds anything.
std::string ShapeRefused(const Fold::json &Layers, std::vector<std::string> *Takes)
{
    std::set<std::string> Once;
    for (const auto &L : Layers)
    {
        const std::string T = Fold::TypeOf(L);
        if (T == "INTO") return "a part (INTO) has no state of its own, a launch applies it onto what it goes into: not resolved by the builder";
        if (L.contains("WHEN")) return "what it holds under a condition (WHEN) is decided at launch, by the options: not resolved by the builder";
        if (T != "NODE") continue;
        const std::string Ref = L["NODE"].get<std::string>();
        if (L.contains("TAKE")) return "it takes an address of " + Ref + ", not the node whole: not resolved by the builder yet";
        if (!Once.insert(Ref).second) return "it takes " + Ref + " at several places: not resolved by the builder yet";
        if (L.contains("TARGET"))
        {   // (a whole node's place goes into the fold as written, Node10's LowerBranches: one with an escape in
            // it would name another folder there than its address means)
            const std::string At = L["TARGET"].get<std::string>();
            std::string Plain;
            if (At.rfind("FILES/", 0) != 0 || !Node10::Unescape(At.substr(6), Plain) || Plain != At.substr(6))
                return "it takes " + Ref + " into " + At + ", a place with an escaped character: not resolved by the builder yet";
        }
        Takes->push_back(Ref);
    }
    return std::string();
}

// One node of a composition: its file, and its layers as the engine's reader lowers them (it holds no file list).
struct Taken { std::string Path; Fold::json Lowered; };

bool SameItem(const Fold::Item &A, const Fold::Item &B)
{
    return A.Kind == B.Kind && A.From == B.From && A.At == B.At && A.Target == B.Target && A.Own == B.Own && A.View == B.View
        && A.Files == B.Files && A.Ops == B.Ops && A.Except == B.Except;
}

// THE COMPOSITION of a node whose TAKE is more than one node taken whole. The engine's, not the builder's: the nodes it
// reaches are read as the engine reads them (NodeGraph::ReadNodeBytes: Node10::Lower's layers), folded by the engine
// (Fold::Resolve: Composer::Compose and Combine, the history rule), and what the fold gives, each node's lists of files
// and removals in the order and at the places they apply, is laid down in that order: a list's files over what is
// there (a later layer of a mount covers an earlier one), a removal taking its path and what is under it.
// *Gone: every path a node of the composition removes, as a state of its own (each a folder entry): what DiffFromParent
// asks before it lets a node give one of them again.
bool Compose(Table &Store, const std::string &Path, const std::string &Me, std::string Mine, StateRoot *Out, StateRoot *Gone, std::string *Error, int Depth)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    const std::string Folder = fs::path(Path).parent_path().string();

    // ---- the nodes it reaches, each lowered. What a state cannot say, or the builder does not lay down yet, is
    // refused here by name, whichever node of the composition holds it.
    std::map<std::string, Taken> Nodes;                       // (a map: the fold's library points into it)
    std::vector<std::string> Todo{ Me };
    while (!Todo.empty())
    {
        const std::string C = std::move(Todo.back());
        Todo.pop_back();
        if (Nodes.count(C)) continue;
        std::string File = C == Me ? Path : NodeFileOf(Store, Folder, C);
        std::string Bytes = C == Me ? std::move(Mine) : File.empty() ? std::string() : ReadAll(File);
        if (C != Me && (File.empty() || CidOfBytes(Bytes) != C))
        {   // (the store remembers a file that has since been written again: the folder is asked)
            File.clear();
            std::error_code Ec;
            for (const auto &E : fs::directory_iterator(Folder, Ec))
                if (E.path().extension() == ".json" && CidOfBytes(Bytes = ReadAll(E.path().string())) == C) { File = E.path().string(); break; }
            if (File.empty()) return Fail(Path + ": a node it takes (" + C + ") is not in its folder");
        }
        Taken &N = Nodes[C];
        N.Path = File;
        N.Lowered = NodeGraph::ReadNodeBytes(Bytes, fs::path(File).filename().string());
        if (N.Lowered.is_discarded() || !N.Lowered.is_object() || !N.Lowered.contains("GEN10")) return Fail(File + ": not a gen 10 node");
        if (N.Lowered["GEN10"].contains("ERROR")) return Fail(File + ": the engine reads no layers from it: " + N.Lowered["GEN10"]["ERROR"].get<std::string>());
        if (const std::string Why = ShapeRefused(N.Lowered["LAYERS"], &Todo); !Why.empty()) return Fail(File + ": " + Why);
    }

    // ---- folded. (No folder is given with a node: the fold then never stands a chain's map in for the chain, Composer::
    // MapLayers, and every node's own lists come out. A map is the same chain, stored.)
    Fold::Library Lib;
    for (const auto &[C, N] : Nodes) Lib.Nodes.emplace(C, Fold::Library::Entry{ &N.Lowered, std::string() });
    const Fold::Plan P = Fold::Resolve(Lib, Me);
    if (!P.Error.empty()) return Fail(Path + ": the engine does not compose it: " + P.Error);
    for (const auto &[What, Who] : P.Events)
        if (What == "cycle" || What == "missing") return Fail(Path + ": " + (What == "cycle" ? "its TAKEs go round in a ring through " : "a node it takes is not in its folder: ") + Who);

    // ---- where to start. A node taken first, whole and where it is, whose own composition is still what this one
    // begins with (nothing taken after it brought one of its nodes again): its state is kept, or made once and kept,
    // and only what follows it is laid over it.
    StateRoot State{}, GoneBelow{};
    bool Have = false, Over = false;                          // (Over: it starts from the first node's kept state)
    size_t From = 0;
    static const json Null;                                   // (a removal's value among the edits)
    std::vector<std::string> GoneHere;                        // (what is removed as it is laid down)
    if (const auto &Ls = Nodes[Me].Lowered["LAYERS"]; !Ls.empty() && Fold::TypeOf(Ls[0]) == "NODE" && !Ls[0].contains("TARGET") && !Ls[0].contains("LEAVE"))
    {
        const std::string First = Ls[0]["NODE"].get<std::string>();
        const Fold::Plan Pf = Fold::Resolve(Lib, First);
        bool Same = Pf.Error.empty() && Pf.Seq.size() <= P.Seq.size();
        for (size_t K = 0; Same && K < Pf.Seq.size(); ++K) Same = SameItem(Pf.Seq[K], P.Seq[K]);
        if (Same)
        {
            bool Laid = false;
            if (!Resolve(Store, Nodes[First].Path, &State, Error, Depth + 1) || !Removals(Store, Nodes[First].Path, &GoneBelow, &Laid, Error, Depth + 1)) return false;
            Have = Over = true;
            From = Pf.Seq.size();
        }
    }

    // ---- laid down, a node's run of lists at a time (one node's file is held, never the composition's)
    std::string Cur;                                          // the node whose file is held
    json J;
    std::vector<std::string> Roots;                           // its lists' folders, by number (Node10::Roots)
    std::map<std::string, std::string> Nulls;                 // the paths it removes, as its lowered layers name them -> its keys
    std::vector<std::pair<std::string, const json *>> Ed;
    bool Put = false;
    std::string AErr;
    auto Lay = [&] {
        if (Ed.empty()) return true;
        State = ApplyEdits(Store, Have ? &State : nullptr, Ed, &AErr);
        Have = true; Put = false;
        Ed.clear();
        return AErr.empty();
    };
    for (size_t K = From; K < P.Seq.size(); ++K)
    {
        const Fold::Item &It = P.Seq[K];
        const auto Nd = Nodes.find(It.From);
        if (Nd == Nodes.end()) return Fail(Path + ": the fold names a node that was not read (" + It.From + ")");
        if (It.From != Cur)
        {
            if (!Lay()) return Fail(Path + ": " + AErr);
            Cur = It.From;
            J = json::parse(ReadAll(Nd->second.Path), nullptr, false);
            if (!J.is_object()) return Fail(Nd->second.Path + ": no longer reads");
            Roots = Node10::Roots(J, -1);
            Nulls.clear();
            if (J.contains("FILES") && J["FILES"].is_object())
                for (auto F = J["FILES"].begin(); F != J["FILES"].end(); ++F)
                    if (F.value().is_null() && F.key().find('#') == std::string::npos) { std::string U; if (Node10::Unescape(F.key(), U)) Nulls[U] = F.key(); }
        }
        const json &Layer = Nd->second.Lowered["LAYERS"][static_cast<size_t>(It.At)];
        std::string Under;
        if (It.Kind == "EDIT")
        {
            // (a removal is the EDIT a null lowers to; an edit of a file the node lists as null writes it whole at
            // launch, bytes no state holds, so the path goes as it does in ApplyFiles. Any other edit is applied at
            // launch over the file the state holds, and is no entry)
            const std::string At = Layer.value("TARGET", std::string());
            const std::string Own = At.rfind("FILES/", 0) == 0 ? At.substr(6) : std::string();
            const auto Nl = Nulls.find(Own);
            if (Nl == Nulls.end())
            {   // (an edit: no entry of the state. But one whose op is Delete removes its file at launch, and the node
                // does not say the file is gone: the state down a chain keeps such a file, a launch does not)
                for (const auto &Op : It.Ops)
                    if (Op.is_object() && Op.value("MODE", std::string()) == "Delete")
                        return Fail(Nd->second.Path + ": it removes " + Own + " by an edit (a key with '#' whose op is Delete), not by listing it as null: not resolved by the builder");
                continue;
            }
            if (!PlaceOf(Own, It.Target, &Under)) return Fail(Path + ": the fold places " + Own + " of " + It.From + " at " + It.Target);
            if (Put && !Lay()) return Fail(Path + ": " + AErr);                // (a removal after files: of what is there by then)
            Ed.emplace_back(Under.empty() ? Nl->second : Under + "/" + Nl->second, &Null);
            GoneHere.push_back(Ed.back().first);
            continue;
        }
        if (It.Kind != "CIDS") return Fail(Path + ": the fold gives a " + It.Kind + " layer of " + It.From + ", which is no gen 10 node's list of files");
        // (a copy the fold provides again while leaving places of it to what is below: Combine's ExceptFor)
        if (!It.Except.empty()) return Fail(Path + ": " + It.From + " is taken again over a node that changed it (it would leave " + It.Except.front() + " as below): not resolved by the builder yet");
        const int64_t Part = It.Files.value("PART", int64_t(0));
        if (It.Files.value("SUB", int64_t(-1)) != -1 || Part < 0 || static_cast<size_t>(Part) >= Roots.size() || Roots[static_cast<size_t>(Part)] != It.Own)
            return Fail(Path + ": the fold names a list " + It.From + " does not have");
        const std::string &Root = Roots[static_cast<size_t>(Part)];
        if (!PlaceOf(Root, It.Target, &Under)) return Fail(Path + ": the fold places " + Root + " of " + It.From + " at " + It.Target);
        for (auto F = J["FILES"].begin(); F != J["FILES"].end(); ++F)
        {
            if (F.value().is_null() || F.key().find('#') != std::string::npos) continue;
            std::string R, Rel;
            if (!Node10::ServedPath(F.key(), R, Rel) || R != Root) continue;   // (another list's: Node10::Listing)
            if (!It.View.is_null())
            {   // (through a TAKE that leaves addresses out: where the root sees it, or nowhere)
                std::string U;
                Node10::Unescape(F.key(), U);
                const std::optional<std::string> Seen = Fold::ThroughView(It.View, "FILES/" + U);
                if (!Seen)
                {   // (left out. The fold leaves an address out in any case of its letters, a mount hides it by its
                    // name as written: where the two differ, what a launch shows is not the fold's to say)
                    if (!LeftOutAsWritten(It.View, "FILES/" + U))
                        return Fail(Path + ": " + U + " of " + It.From + " is left out (false) only in another case of its letters, where the fold and the mount differ: not resolved by the builder");
                    continue;
                }
                if (*Seen != "FILES/" + (Under.empty() ? U : Under + "/" + U)) return Fail(Path + ": the fold places " + U + " of " + It.From + " under " + Under + ", its view at " + *Seen);
            }
            Ed.emplace_back(Under.empty() ? F.key() : Under + "/" + F.key(), &F.value());
            Put = true;
        }
    }
    if (!Lay()) return Fail(Path + ": " + AErr);
    *Out = Have ? State : StateBuilder(Store).Finish();       // (nothing in it: the empty state)
    *Gone = WithRemoved(Store, Over ? &GoneBelow : nullptr, std::move(GoneHere));
    return true;
}

bool Resolve(Table &Store, const std::string &Path, StateRoot *Out, std::string *Error, int Depth)
{
    if (Depth > 4096) { if (Error) *Error = "a TAKE chain deeper than 4096 (or a ring)"; return false; }
    std::string Bytes = ReadAll(Path);
    const std::string Me = CidOfBytes(Bytes);
    std::string Known;
    if (Store.Get(KeyOf(KindNode, "nodestate:" + Me), &Known) && ParseStateId(Known, Out)) return true;
    bool Chain = false;
    {
        const json J = json::parse(Bytes, nullptr, false);
        if (!Node10::Is(J) || !Node10::Check(J).empty()) { if (Error) *Error = Path + ": not a well-formed gen 10 node"; return false; }
        Chain = IsChain(J);
        if (Chain)
        {
            StateRoot Base{};
            bool HaveBase = false;
            if (J.contains("TAKE"))
            {
                const json &T = J["TAKE"];
                const std::string Parent = NodeFileOf(Store, fs::path(Path).parent_path().string(), T.begin().key());
                if (Parent.empty()) { if (Error) *Error = Path + ": the node it takes (" + T.begin().key() + ") is not in its folder"; return false; }
                if (!Resolve(Store, Parent, &Base, Error, Depth + 1)) return false;
                HaveBase = true;
            }
            std::string Err;
            *Out = ApplyFiles(Store, HaveBase ? &Base : nullptr, J.contains("FILES") ? J["FILES"] : json::object(), &Err);
            if (!Err.empty()) { if (Error) *Error = Path + ": " + Err; return false; }
        }
    }
    // (any other TAKE: composed by the engine's fold, from the node's bytes as the engine's reader takes them)
    if (!Chain)
    {
        StateRoot Gone{};
        if (!Compose(Store, Path, Me, std::move(Bytes), Out, &Gone, Error, Depth)) return false;
        Store.Put(KeyOf(KindNode, "noderemoved:" + Me), StateId(Gone) + "\t1");
    }
    Store.Put(KeyOf(KindNode, "nodestate:" + Me), StateId(*Out));
    Store.Put(KeyOf(KindNode, "node:" + Me), fs::absolute(Path).string());
    return true;
}

// What is kept of a node's removals ("noderemoved:<cid>": the state's id, a tab, whether it is laid node by node).
bool KeptRemovals(const Table &Store, const std::string &Cid, StateRoot *Gone, bool *Laid)
{
    std::string Known;
    if (!Store.Get(KeyOf(KindNode, "noderemoved:" + Cid), &Known) || Known.size() < 3 || Known[Known.size() - 2] != '\t' || !ParseStateId(Known.substr(0, Known.size() - 2), Gone)) return false;
    *Laid = Known.back() == '1';
    return true;
}

// Every path the nodes of a node's composition remove (*Gone: a state of folder entries, kept under the node's CID as
// its state is), and whether a launch lays the node's chain node by node whatever its storage: it, or a node down its
// chain of single whole TAKEs, takes otherwise (*Laid). No map ever stands for such a chain (a record says plain only
// over one node, down to the first), so each of those removals reaches a launch as a removal of its own.
bool Removals(Table &Store, const std::string &Path, StateRoot *Gone, bool *Laid, std::string *Error, int Depth)
{
    if (Depth > 4096) { if (Error) *Error = "a TAKE chain deeper than 4096 (or a ring)"; return false; }
    std::string Bytes = ReadAll(Path);
    const std::string Me = CidOfBytes(Bytes);
    if (KeptRemovals(Store, Me, Gone, Laid)) return true;
    const json J = json::parse(Bytes, nullptr, false);
    if (!Node10::Is(J) || !Node10::Check(J).empty()) { if (Error) *Error = Path + ": not a well-formed gen 10 node"; return false; }
    if (!IsChain(J))
    {   // (composed: its state and its removals are worked out together, and kept together)
        StateRoot State{};
        if (!Compose(Store, Path, Me, std::move(Bytes), &State, Gone, Error, Depth)) return false;
        *Laid = true;
        Store.Put(KeyOf(KindNode, "nodestate:" + Me), StateId(State));
        Store.Put(KeyOf(KindNode, "node:" + Me), fs::absolute(Path).string());
    }
    else
    {
        StateRoot Below{};
        bool HaveBelow = false;
        *Laid = false;
        if (J.contains("TAKE"))
        {
            const std::string Parent = NodeFileOf(Store, fs::path(Path).parent_path().string(), J["TAKE"].begin().key());
            if (Parent.empty()) { if (Error) *Error = Path + ": the node it takes (" + J["TAKE"].begin().key() + ") is not in its folder"; return false; }
            if (!Removals(Store, Parent, &Below, Laid, Error, Depth + 1)) return false;
            HaveBelow = true;
        }
        *Gone = WithRemoved(Store, HaveBelow ? &Below : nullptr, NullsOf(J));
    }
    Store.Put(KeyOf(KindNode, "noderemoved:" + Me), StateId(*Gone) + (*Laid ? "\t1" : "\t0"));
    return true;
}

} // namespace

bool NodeState(Table &Store, const std::string &NodePath, StateRoot *Out, std::string *Error, bool *Laid)
{
    if (!Resolve(Store, NodePath, Out, Error, 0)) return false;
    StateRoot Gone{};
    return !Laid || Removals(Store, NodePath, &Gone, Laid, Error, 0);
}

void NoteRemovals(Table &Store, const std::string &NodeCid, const json &Node)
{
    if (!Node.is_object() || !IsChain(Node)) return;          // (a node composed by the fold: with its state, when that is asked)
    StateRoot Below{};
    bool Laid = false, Have = false;
    if (Node.contains("TAKE"))
    {   // (nothing kept for the node it takes: worked out from the node files when asked)
        if (!KeptRemovals(Store, Node["TAKE"].begin().key(), &Below, &Laid)) return;
        Have = true;
    }
    const StateRoot Gone = WithRemoved(Store, Have ? &Below : nullptr, NullsOf(Node));
    Store.Put(KeyOf(KindNode, "noderemoved:" + NodeCid), StateId(Gone) + (Laid ? "\t1" : "\t0"));
}

bool DiffFromParent(Table &Store, const std::string &ParentFile, const json &Files, std::string *ParentCid, json *Diff, std::string *Error, D3::Prover *Kept)
{
    std::string Err;
    const StateRoot Mine = ApplyFiles(Store, nullptr, Files, &Err);
    if (!Err.empty()) { if (Error) *Error = "its files: " + Err; return false; }
    return DiffFromParent(Store, ParentFile, Mine, ParentCid, Diff, Error, Kept);
}

bool DiffFromParent(Table &Store, const std::string &ParentFile, const StateRoot &Mine, std::string *ParentCid, json *Diff, std::string *Error, D3::Prover *Kept)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    const std::string PB = ReadAll(ParentFile);
    if (PB.empty()) return Fail(ParentFile + ": not written yet");
    StateRoot PS{};
    std::string Err;
    if (!NodeState(Store, ParentFile, &PS, &Err)) return Fail(Err);        // (which names the node and the shape)
    const json D = FilesDiff(Store, PS, Mine);
    // proof before anything is written: the parent with this diff is exactly the listing
    const StateRoot Again = ApplyFiles(Store, &PS, D, &Err);
    if (!Err.empty() || !(Again == Mine)) return Fail(ParentFile + ": the diff from it does not give the files back");
    StateRoot Gone{};
    bool Laid = false;
    if (!Removals(Store, ParentFile, &Gone, &Laid, &Err, 0)) return Fail(Err);
    if (Laid)
    {
        // Over a composition the builder's state of the parent is the engine's fold, laid down by the builder. The
        // node written from it is proven against the same fold laid down by the proof (d3proof.h), which shares none
        // of the builder's code: the two are held to each other here, before a byte is stored, and a parent the proof
        // does not work out is refused, since the node's own proof could then not hold its state.
        // (the caller's prover, kept for its run: the next node of a chain then costs its parent's own lines, not the
        // chain and the composition under it again)
        D3::Prover Fresh;
        D3::Prover &Proof = Kept ? *Kept : Fresh;
        std::map<std::string, D3::Prover::Seen> Seen;
        std::string Why;
        if (!Proof.State(ParentFile, &Seen, Why)) return Fail(ParentFile + ": the proof does not work out its state (" + Why + "), so a node written as a diff from it could not be proven");
        uint64_t Same = 0;
        std::string Differs;
        StateReader(Store, PS).ForEach([&](const StateEntry &E) {
            std::string Root, Rel;
            if (!Node10::ServedPath(E.Path, Root, Rel)) { Differs = E.Path + " is no address"; return false; }
            const auto It = Seen.find(Root.empty() ? Rel : Root + "/" + Rel);
            if (It == Seen.end()) { Differs = E.Path + " is in the builder's, not in the proof's"; return false; }
            const D3::Prover::Seen &W = It->second;
            if (W.Kind != (E.K == StateEntry::File ? 0 : E.K == StateEntry::Folder ? 1 : 2) || (E.K == StateEntry::File && (W.Size != E.Size || W.Cid != E.Cid)) || (E.K == StateEntry::Link && W.Target != E.Target))
            { Differs = E.Path + " is " + (E.K == StateEntry::File ? E.Cid : std::string("a folder or a link")) + " in the builder's, " + (W.Kind == 0 ? W.Cid : std::string("a folder or a link")) + " in the proof's"; return false; }
            ++Same;
            return true; });
        if (Differs.empty() && Same != Seen.size()) Differs = "the proof's has " + std::to_string(Seen.size()) + " paths, the builder's " + std::to_string(Same);
        if (!Differs.empty()) return Fail(ParentFile + ": the builder's state of it is not the proof's (" + Differs + ")");
        // A launch lays such a chain node by node, and applies every removal after its whole mount (FileEdits::
        // ProcessFileEdits: a Delete runs only in the pass after the mount; NodeLower::LowerPlan): a path a node below
        // removes and this node gives again would be removed from under this node too. The state, the records and the
        // proof all have the file; the launch would not. Not written until the engine applies a removal in its turn.
        // (the same of a file the node gives inside a folder it removes itself, as when an empty folder gets its first file)
        const StateReader G(Store, Gone);
        std::set<std::string> Own;
        for (auto It = D.begin(); It != D.end(); ++It) if (It.value().is_null()) Own.insert(It.key());
        for (auto It = D.begin(); It != D.end(); ++It)
        {
            if (It.value().is_null()) continue;
            const std::string &K = It.key();
            StateEntry E;
            for (size_t At = K.find('/'); ; At = K.find('/', At + 1))
            {
                const std::string Upto = At == std::string::npos ? K : K.substr(0, At);
                const bool Itself = Own.count(Upto) != 0;
                if (Itself || G.Get(Upto, &E))
                    return Fail(ParentFile + ": the node gives " + K + ", which " + (Itself ? "it removes itself" : "a node below it removes") + " (" + Upto + "), and its chain comes to a node that takes other than one node whole: a launch lays "
                                "such a chain node by node and applies removals after its mount, so the file would be lost. Not written as a diff");
                if (At == std::string::npos) break;
            }
        }
    }
    *ParentCid = CidOfBytes(PB);
    // (in convert10's order, as a commit writes it: by address, case folded)
    std::vector<std::pair<std::string, json>> Fs;
    for (auto It = D.begin(); It != D.end(); ++It) Fs.emplace_back(It.key(), It.value());
    auto Low = [](std::string S2) { std::transform(S2.begin(), S2.end(), S2.begin(), [](unsigned char C) { return std::tolower(C); }); return S2; };
    std::stable_sort(Fs.begin(), Fs.end(), [&](const auto &P1, const auto &P2) { return Low(P1.first) < Low(P2.first); });
    *Diff = json::object();
    for (auto &[K2, V2] : Fs) (*Diff)[K2] = std::move(V2);
    return true;
}

bool RepackParents(const std::vector<RepackNode> &Nodes, const std::map<std::string, std::string> &Links, bool DiffNodes, std::vector<std::string> *Parent, std::string *Error)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    std::map<std::string, size_t> ByStem, ByCid;
    for (size_t I = 0; I < Nodes.size(); ++I) { ByStem[Nodes[I].Stem] = I; ByCid[Nodes[I].Cid] = I; }
    Parent->assign(Nodes.size(), std::string());
    auto TakeOf = [&](size_t I) -> const json * { return Nodes[I].Node.contains("TAKE") && Nodes[I].Node["TAKE"].is_object() ? &Nodes[I].Node["TAKE"] : nullptr; };
    for (size_t I = 0; I < Nodes.size(); ++I)
    {
        const RepackNode &X = Nodes[I];
        const auto L = Links.find(X.Stem);
        const auto Lp = L == Links.end() ? ByStem.end() : ByStem.find(L->second);
        if (Lp == ByStem.end() || Lp->second == I)
        {   // (no link: the one package node it names)
            if (X.Takes.size() == 1 && ByCid.count(*X.Takes.begin())) (*Parent)[I] = Nodes[ByCid[*X.Takes.begin()]].Stem;
            continue;
        }
        const RepackNode &Up = Nodes[Lp->second];
        if (const json *T = TakeOf(I); T && !(T->contains(Up.Cid) && (*T)[Up.Cid].is_boolean() && (*T)[Up.Cid].get<bool>()))
        {
            std::string What;
            for (auto K = T->begin(); K != T->end(); ++K)
            {
                const std::string C = K.key().substr(0, K.key().find('/'));
                const auto N = ByCid.find(C);
                What += (What.empty() ? "" : ", ") + (K.key() == "." ? std::string("itself") : (N == ByCid.end() ? C : "'" + Nodes[N->second].Stem + "'")
                                                                                              + (K.key().find('/') == std::string::npos && K.value().is_boolean() && K.value().get<bool>() ? " whole" : ", not whole"));
            }
            return Fail("the parent given for '" + X.Stem + "' is '" + Up.Stem + "', but the node has a TAKE that does not take that node whole (it takes " + What + "): its delta would be over a node it does not take, "
                        "and its proof would refuse it after the whole build. Take the line out of the parents file, or let the node take that parent");
        }
        (*Parent)[I] = Up.Stem;
    }
    if (!DiffNodes) return true;
    // ---- what --diff-nodes will write as a diff from its parent (a node with a parent, no TAKE and a list of files):
    // its parent's state must resolve, and what would refuse it for its shape is known from the node files now, before
    // a parent is built for nothing. (A parent that is itself written as a diff takes its own parent whole, and is
    // looked at as a child in its turn: its TAKEs as they are in its file are all there is to follow here.)
    auto Rewritten = [&](size_t I) { return !(*Parent)[I].empty() && !TakeOf(I) && Nodes[I].Lists; };
    auto Refused = [&](size_t Top) -> std::string {          // why a node's state does not resolve ("": it does, as far as its shape says)
        std::string Why;
        std::set<size_t> Seen;
        std::vector<size_t> Todo{ Top };
        while (Why.empty() && !Todo.empty())
        {
            const size_t I = Todo.back();
            Todo.pop_back();
            if (!Seen.insert(I).second) continue;
            std::string LErr;
            const json Lowered = Node10::Lower(Nodes[I].Node, Nodes[I].Stem + ".json", LErr);
            std::vector<std::string> Takes;
            if (Lowered.is_null()) Why = "'" + Nodes[I].Stem + "' is not a well-formed gen 10 node (" + LErr + ")";
            else if (const std::string Shape = ShapeRefused(Lowered["LAYERS"], &Takes); !Shape.empty()) Why = "'" + Nodes[I].Stem + "': " + Shape;
            for (const std::string &C : Takes)
            {
                const auto T = ByCid.find(C);
                if (T == ByCid.end()) { if (Why.empty()) Why = "'" + Nodes[I].Stem + "' takes " + C + ", which is not a node of the package's folder"; }
                else Todo.push_back(T->second);
            }
        }
        return Why;
    };
    for (size_t I = 0; I < Nodes.size(); ++I)
    {
        if (!Rewritten(I)) continue;
        if (const std::string Why = Refused(ByStem[(*Parent)[I]]); !Why.empty())
            return Fail("'" + Nodes[I].Stem + "' would be written as a diff from its parent '" + (*Parent)[I] + "', whose state does not resolve: " + Why + ". Nothing was built");
    }
    return true;
}

} // namespace Build
