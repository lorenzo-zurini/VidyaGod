#include "resolve.h"
#include "cid.h"
#include "d3proof.h"
#include "fold.h"
#include "node10.h"
#include "nodegraph.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <deque>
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

// An edit's op that removes its file in its turn: a Delete no option decides (NodeLower's MadeInTurn).
bool RemovesInTurn(const json &Op) { return Op.is_object() && Op.value("MODE", std::string()) == "Delete" && !Op.contains("WHEN"); }

// What a node's edits (the keys of its FILES with a '#': each an op on the file named before the '#') make of its
// state. An edit is made at launch over the file the state holds: it names no bytes of its own, and is no entry. But
// one that RemovesInTurn is a removal of its file, made in its turn as a null's is (*Deleted: those files, as written).
// Returned, why the builder does not say the state ("" when it does):
//   - a file one edit removes so and another edits: a launch hides the file and then writes it, bytes no node lists;
//   - a file the node lists as null and edits, when its first edit is not an Overwrite that no option decides: such a
//     null is not lowered to a removal (Node10: its edits are to write the file whole), so a launch would show the
//     file below it, edited or not, where the state has none;
//   - a file the node gives and its own edit removes (the file, or a folder above it): the node's record makes the
//     file, and a launch does not show it.
// The proof has the same rule in its own code (d3proof.cpp, EditsNotSure): what one refuses, the other does.
// Files: a FILES object (a listing is not always a checked node's: an edit that is no op is none).
std::string EditsRefused(const json &Files, std::vector<std::string> *Deleted)
{
    struct Of { size_t Ops = 0; bool Removes = false, WritesWhole = false; };
    std::map<std::string, Of> Edited;
    std::vector<std::string> Order;                           // (as written: the first refusal, and *Deleted, hang on no map's order)
    std::set<std::string> Gone;
    for (auto It = Files.begin(); It != Files.end(); ++It)
    {
        const size_t H = It.key().find('#');
        if (H == std::string::npos) continue;
        const json &Op = It.value();
        Of &E = Edited[It.key().substr(0, H)];
        if (!E.Ops++) { Order.push_back(It.key().substr(0, H)); E.WritesWhole = Op.is_object() && Op.value("MODE", std::string()) == "Overwrite" && !Op.contains("WHEN"); }
        if (RemovesInTurn(Op)) E.Removes = true;
    }
    for (const std::string &File : Order)
    {
        const Of &E = Edited[File];
        if (E.Removes && E.Ops > 1) return File + " is deleted by one edit and edited by another, so a launch writes bytes there that no node lists: not resolved by the builder";
        if (Files.contains(File) && Files[File].is_null() && !E.WritesWhole)
            return File + " is listed as null and edited, and its first edit does not write it whole (an Overwrite no option decides), so a launch shows the file below it: not resolved by the builder";
        if (E.Removes) { Gone.insert(File); if (Deleted) Deleted->push_back(File); }
    }
    if (!Gone.empty())
        for (auto It = Files.begin(); It != Files.end(); ++It)
        {
            const std::string &Path = It.key();
            if (It.value().is_null() || Path.find('#') != std::string::npos) continue;
            for (size_t Cut = Path.find('/'); ; Cut = Path.find('/', Cut + 1))
            {
                if (Gone.count(Cut == std::string::npos ? Path : Path.substr(0, Cut))) return Path + " is given by the node and deleted by its own edit, so its record would make a file no launch shows: not resolved by the builder";
                if (Cut == std::string::npos) break;
            }
        }
    return std::string();
}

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

} // namespace

StateRoot ApplyFiles(Table &Store, const StateRoot *Base, const json &Files, std::string *Error)
{
    std::vector<std::pair<std::string, const json *>> Ed;
    static const json Null;
    // (a key with a '#' is an edit: no entry, but for the files its edits remove in their turn, removed as a null
    // removes: EditsRefused)
    std::vector<std::string> Gone;
    if (Files.is_object())
    {
        if (const std::string Why = EditsRefused(Files, &Gone); !Why.empty()) { if (Error) *Error = Why; return StateRoot{}; }
        for (auto It = Files.begin(); It != Files.end(); ++It)
            if (It.key().find('#') == std::string::npos) Ed.emplace_back(It.key(), &It.value());
    }
    for (const std::string &File : Gone) Ed.emplace_back(File, &Null);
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
    std::set<std::string> Once, MembersOf;
    for (const auto &L : Layers)
    {
        const std::string T = Fold::TypeOf(L);
        if (T == "INTO") return "a part (INTO) has no state of its own, a launch applies it onto what it goes into: not resolved by the builder";
        if (L.contains("WHEN")) return "what it holds under a condition (WHEN) is decided at launch, by the options: not resolved by the builder";
        if (T == "CIDS" && L.contains("MEMBERS") && L["MEMBERS"].is_object() && L["MEMBERS"].contains("NODE") && L["MEMBERS"]["NODE"].is_string())
        {   // (members taken out of a container of another node: that node is read, for the members it lists)
            const std::string Of = L["MEMBERS"]["NODE"].get<std::string>();
            if (MembersOf.insert(Of).second && !Once.count(Of)) Takes->push_back(Of);
            continue;
        }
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
// there (a later layer of a mount covers an earlier one), a removal taking its path and what is under it, in its turn,
// as a launch makes it (the mount hides the path in every layer beneath the removal: NodeLower::ContentOps).
bool Compose(Table &Store, const std::string &Path, const std::string &Me, std::string Mine, StateRoot *Out, std::string *Error, int Depth)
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

    // ---- folded, whole: every node it reaches, by the engine. (No folder is given with a node: the fold then never
    // stands a chain's map in for the chain, Composer::MapLayers, and every node's own lists come out. A map is the
    // same chain, stored.)
    Fold::Library Lib;
    for (const auto &[C, N] : Nodes) Lib.Nodes.emplace(C, Fold::Library::Entry{ &N.Lowered, std::string() });
    const Fold::Plan P = Fold::Resolve(Lib, Me);
    if (!P.Error.empty()) return Fail(Path + ": the engine does not compose it: " + P.Error);
    for (const auto &[What, Who] : P.Events)
        if (What == "cycle" || What == "missing") return Fail(Path + ": " + (What == "cycle" ? "its TAKEs go round in a ring through " : "a node it takes is not in its folder: ") + Who);

    // ---- where to start laying it down. A node taken first, whole and where it is, whose own fold is, item for item,
    // what this fold begins with (the two are compared: nothing taken after it changed one of its layers): its state is
    // kept, or made once and kept, and only what follows it in the fold is laid over it. Nothing is kept from the fold
    // on that account: what a later TAKE lays again of a node the first one reached, at whatever place, is in the
    // fold after it, and is laid.
    StateRoot State{};
    bool Have = false;
    size_t From = 0;
    static const json Null;                                   // (a removal's value among the edits)
    if (const auto &Ls = Nodes[Me].Lowered["LAYERS"]; !Ls.empty() && Fold::TypeOf(Ls[0]) == "NODE" && !Ls[0].contains("TARGET") && !Ls[0].contains("LEAVE"))
    {
        const std::string First = Ls[0]["NODE"].get<std::string>();
        const Fold::Plan Pf = Fold::Resolve(Lib, First);
        bool Same = Pf.Error.empty() && Pf.Seq.size() <= P.Seq.size();
        for (size_t K = 0; Same && K < Pf.Seq.size(); ++K) Same = SameItem(Pf.Seq[K], P.Seq[K]);
        if (Same)
        {
            if (!Resolve(Store, Nodes[First].Path, &State, Error, Depth + 1)) return false;
            Have = true;
            From = Pf.Seq.size();
        }
    }

    // ---- laid down, a node's run of lists at a time (one node's file is held, never the composition's)
    std::string Cur;                                          // the node whose file is held
    json J;
    std::vector<std::string> Roots;                           // its lists' folders, by number (Node10::Roots)
    std::map<std::string, std::string> Keys;                  // the paths its FILES name, as its lowered layers name them -> as it writes them
    std::set<std::string> Nulls;                              // those it lists as null
    std::vector<std::pair<std::string, const json *>> Ed;
    std::deque<json> Taken;                                   // (the members a take places: values Ed points at)
    std::string AErr;
    auto Lay = [&] {
        if (Ed.empty()) return true;
        State = ApplyEdits(Store, Have ? &State : nullptr, Ed, &AErr);
        Have = true;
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
            J = Node10::ParseFlat(ReadAll(Nd->second.Path));
            if (!J.is_object()) return Fail(Nd->second.Path + ": no longer reads");
            Roots = Node10::Roots(J, -1);
            Keys.clear(); Nulls.clear();
            if (J.contains("FILES") && J["FILES"].is_object())
            {
                if (const std::string Why = EditsRefused(J["FILES"], nullptr); !Why.empty()) return Fail(Nd->second.Path + ": " + Why);
                for (auto F = J["FILES"].begin(); F != J["FILES"].end(); ++F)
                {   // (a key with a '#': the file it edits)
                    const std::string File = F.key().substr(0, F.key().find('#'));
                    std::string U;
                    if (!Node10::Unescape(File, U)) continue;
                    Keys[U] = File;
                    if (F.value().is_null()) Nulls.insert(U);
                }
            }
        }
        const json &Layer = Nd->second.Lowered["LAYERS"][static_cast<size_t>(It.At)];
        std::string Under;
        if (It.Kind == "EDIT")
        {
            // (a removal: the Delete a null lowers to, or one written as an edit, which a launch makes in its turn all
            // the same; or an edit of a file the node lists as null, which a launch writes whole: bytes no state
            // holds, so the path goes as it does in ApplyFiles. Any other edit is applied at launch over the file
            // the state holds, and is no entry. A node's removals take nothing the node gives itself, EditsRefused,
            // so they are laid with its files, the files of the nodes before it being what they take)
            const std::string At = Layer.value("TARGET", std::string());
            const std::string Own = At.rfind("FILES/", 0) == 0 ? At.substr(6) : std::string();
            const auto Ky = Keys.find(Own);
            const bool Removal = std::any_of(It.Ops.begin(), It.Ops.end(), RemovesInTurn);
            if (Ky == Keys.end() || !(Removal || Nulls.count(Own))) continue;
            if (!PlaceOf(Own, It.Target, &Under)) return Fail(Path + ": the fold places " + Own + " of " + It.From + " at " + It.Target);
            Ed.emplace_back(Under.empty() ? Ky->second : Under + "/" + Ky->second, &Null);
            continue;
        }
        if (It.Kind != "CIDS") return Fail(Path + ": the fold gives a " + It.Kind + " layer of " + It.From + ", which is no gen 10 node's list of files");
        // (a copy the fold provides again while leaving places of it to what is below: Combine's ExceptFor)
        if (!It.Except.empty()) return Fail(Path + ": " + It.From + " is taken again over a node that changed it (it would leave " + It.Except.front() + " as below): not resolved by the builder yet");
        if (It.Files.contains("MEMBERS") && It.Files["MEMBERS"].is_object())
        {   // members taken out of a container of another node, placed as files (spec 25.2): the members that node's
            // file lists under the address, as a launch lists them (ManifestModel::MakeVfsSpecLayer), each at the
            // address a node would list it at (its names escaped as a node writes them)
            const json &Mm = It.Files["MEMBERS"];
            std::string TFile = Mm.value("FILE", std::string());
            if (const auto Tn = Nodes.find(Mm.value("NODE", std::string())); TFile.empty() && Tn != Nodes.end()) TFile = Tn->second.Path;   // (read here, with no folder given to the fold)
            if (TFile.empty()) return Fail(Path + ": takes members of " + Mm.value("NODE", std::string()) + ", a node that is not among those read");
            if (It.Target.find("%%") != std::string::npos) return Fail(Path + ": members are placed at a path with a percent sign in it (" + It.Target + ")");
            // (a layer of its own, as a launch lays it: what came before is laid first, and the node's own removals and
            // files, which come after its takes, are laid over it. In one batch with them a removal of the node's would
            // spare a taken file that a launch removes)
            if (!Lay()) return Fail(Path + ": " + AErr);
            std::vector<std::pair<std::string, std::string>> Takes;
            if (Mm.contains("TAKES") && Mm["TAKES"].is_array())
                for (const auto &Tk : Mm["TAKES"]) if (Tk.is_array() && Tk.size() == 2 && Tk[0].is_string() && Tk[1].is_string()) Takes.emplace_back(Tk[0].get<std::string>(), Tk[1].get<std::string>());
            std::vector<std::string> Leave;
            if (Mm.contains("LEAVE") && Mm["LEAVE"].is_array()) for (const auto &Lv : Mm["LEAVE"]) if (Lv.is_string()) Leave.push_back(Lv.get<std::string>());
            const auto Escaped = [](const std::string &P) {
                std::string O;
                for (char C : P) { if (C == '%') O += "%25"; else if (C == '#') O += "%23"; else if (C == ':') O += "%3A"; else O += C; }
                return O; };
            std::ifstream In(TFile, std::ios::binary);
            std::string RErr, NoName;
            std::vector<bool> Gave(Takes.size(), false);
            std::map<std::string, std::pair<size_t, json>> Placed;       // (the later take's file where two place one path)
            if (!In || !Node10::MembersTaken(In, Takes, Leave, [&](const std::string &P, uint64_t Size, const std::string &C, const std::string &, size_t Tk) {
                    Gave[Tk] = true;
                    if (P.empty()) { NoName = Takes[Tk].first; return; }
                    auto [Pl, New] = Placed.try_emplace(It.Target.empty() ? Escaped(P) : It.Target + "/" + Escaped(P), Tk, json());
                    if (!New && Pl->second.first > Tk) return;
                    Pl->second = { Tk, json::array({ Size, C }) };
                }, RErr))
                return Fail(Path + ": the node whose members it takes (" + TFile + ") does not read" + (RErr.empty() ? std::string() : ": " + RErr));
            if (!NoName.empty()) return Fail(Path + ": takes the one member " + NoName + " to a place that names no file");
            for (size_t Tk = 0; Tk < Takes.size(); ++Tk) if (!Gave[Tk]) return Fail(Path + ": takes " + Takes[Tk].first + ", under which the node it names lists no member");
            for (auto &[Pp, V] : Placed) { Taken.push_back(std::move(V.second)); Ed.emplace_back(Pp, &Taken.back()); }
            if (!Lay()) return Fail(Path + ": " + AErr);
            Taken.clear();
            continue;
        }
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
        }
    }
    if (!Lay()) return Fail(Path + ": " + AErr);
    *Out = Have ? State : StateBuilder(Store).Finish();       // (nothing in it: the empty state)
    return true;
}

bool Resolve(Table &Store, const std::string &Path, StateRoot *Out, std::string *Error, int Depth)
{
    if (Depth > 4096) { if (Error) *Error = "a TAKE chain deeper than 4096 (or a ring)"; return false; }
    std::string Bytes = ReadAll(Path);
    const std::string Me = CidOfBytes(Bytes);
    std::string Known;
    if (Store.Get(NodeStateKey(Me), &Known) && ParseStateId(Known, Out)) return true;
    bool Chain = false;
    {
        std::string NWhy;
        const json J = Node10::ParseFlat(Bytes, &NWhy);
        if (!NWhy.empty()) { if (Error) *Error = Path + ": not a well-formed gen 10 node (" + NWhy + ")"; return false; }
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
    if (!Chain && !Compose(Store, Path, Me, std::move(Bytes), Out, Error, Depth)) return false;
    Store.Put(NodeStateKey(Me), StateId(*Out));
    Store.Put(KeyOf(KindNode, "node:" + Me), fs::absolute(Path).string());
    return true;
}

// Whether a node's state is a composition: it, or a node down its chain of single whole TAKEs, takes other than one
// node whole. Kept under the node's CID ("nodelaid:<cid>").
bool OverComposition(Table &Store, const std::string &Path, bool *Is, std::string *Error, int Depth)
{
    if (Depth > 4096) { if (Error) *Error = "a TAKE chain deeper than 4096 (or a ring)"; return false; }
    const std::string Bytes = ReadAll(Path);
    const std::string Me = CidOfBytes(Bytes);
    std::string Known;
    if (Store.Get(KeyOf(KindNode, "nodelaid:" + Me), &Known)) { *Is = Known == "1"; return true; }
    std::string NWhy;
    const json J = Node10::ParseFlat(Bytes, &NWhy);
    if (!NWhy.empty()) { if (Error) *Error = Path + ": not a well-formed gen 10 node (" + NWhy + ")"; return false; }
    *Is = !IsChain(J);
    if (!*Is && J.contains("TAKE"))
    {
        const std::string Parent = NodeFileOf(Store, fs::path(Path).parent_path().string(), J["TAKE"].begin().key());
        if (Parent.empty()) { if (Error) *Error = Path + ": the node it takes (" + J["TAKE"].begin().key() + ") is not in its folder"; return false; }
        if (!OverComposition(Store, Parent, Is, Error, Depth + 1)) return false;
    }
    Store.Put(KeyOf(KindNode, "nodelaid:" + Me), *Is ? "1" : "0");
    return true;
}

} // namespace

Key NodeStateKey(const std::string &NodeCid) { return KeyOf(KindNode, "nodestate2:" + NodeCid); }

bool NodeState(Table &Store, const std::string &NodePath, StateRoot *Out, std::string *Error)
{
    return Resolve(Store, NodePath, Out, Error, 0);
}

// Whether a state the builder composed for a node is the state the proof composes for it (d3proof.h, which shares none
// of the builder's code and lays a node's layers as a launch does): every path, each file with its size and CID.
bool StateIsTheProofs(Table &Store, const StateRoot &PS, const std::string &NodeFile, D3::Prover *Kept, std::string *Why)
{
    D3::Prover Fresh;
    D3::Prover &Proof = Kept ? *Kept : Fresh;
    std::map<std::string, D3::Prover::Seen> Seen;
    std::string W2;
    if (!Proof.State(NodeFile, &Seen, W2)) { *Why = "the proof does not work out its state (" + W2 + ")"; return false; }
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
    if (!Differs.empty()) { *Why = "the builder's state of it is not the proof's (" + Differs + ")"; return false; }
    return true;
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
    bool Over = false;
    if (!OverComposition(Store, ParentFile, &Over, &Err, 0)) return Fail(Err);
    if (Over)
    {
        // Over a composition the builder's state of the parent is the engine's fold, laid down by the builder. The
        // node written from it is proven against the same fold laid down by the proof (d3proof.h), which shares none
        // of the builder's code: the two are held to each other here, before a byte is stored, and a parent the proof
        // does not work out is refused, since the node's own proof could then not hold its state.
        // (the caller's prover, kept for its run: the next node of a chain then costs its parent's own lines, not the
        // chain and the composition under it again)
        std::string PWhy;
        if (!StateIsTheProofs(Store, PS, ParentFile, Kept, &PWhy)) return Fail(ParentFile + ": " + PWhy + (PWhy.rfind("the proof does not work out", 0) == 0 ? ", so a node written as a diff from it could not be proven" : std::string()));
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

void EachNodeName(const json &Node, const std::function<void(const std::string &)> &Fn)
{
    const auto Text = [&](const std::string &T) {
        for (size_t I = 0; I < T.size();)
        {
            size_t J = I;
            while (J < T.size() && std::isalnum(static_cast<unsigned char>(T[J]))) ++J;
            if (J == I) { ++I; continue; }
            if (J - I >= 46) Fn(T.substr(I, J - I));
            I = J;
        }
    };
    std::function<void(const json &, bool)> Walk = [&](const json &V, bool Files) {
        if (V.is_string()) { Text(V.get<std::string>()); return; }
        if (V.is_array()) { if (!Files) for (const auto &E : V) Walk(E, false); return; }   // (a file's [size, CID] names no node)
        if (!V.is_object()) return;
        for (auto It = V.begin(); It != V.end(); ++It)
        {
            if (Files) { if (It.value().is_object()) Walk(It.value(), false); continue; }   // (in FILES: only what an edit's op says)
            Text(It.key());
            Walk(It.value(), It.key() == "FILES");
        }
    };
    Walk(Node, false);
}

std::vector<std::string> NodeReferences(const json &Node)
{
    std::vector<std::string> Out;
    const auto Cids = [&](const std::string &T) {                                   // (in a condition: what is spelled as a CID)
        for (size_t I = 0; I < T.size();)
        {
            size_t J = I;
            while (J < T.size() && std::isalnum(static_cast<unsigned char>(T[J]))) ++J;
            if (J == I) { ++I; continue; }
            if ((J - I == 46 && T.compare(I, 2, "Qm") == 0) || (J - I >= 59 && T.compare(I, 3, "baf") == 0)) Out.push_back(T.substr(I, J - I));
            I = J;
        }
    };
    const auto Take = [&](const json &T) {
        if (!T.is_object()) return;
        for (auto It = T.begin(); It != T.end(); ++It)
        {
            if (It.key() != ".") Out.push_back(It.key().substr(0, It.key().find('/')));
            const auto When = [&](const json &E) { if (E.is_object() && E.contains("WHEN") && E["WHEN"].is_string()) Cids(E["WHEN"].get<std::string>()); };
            if (It.value().is_array()) { for (const auto &E : It.value()) When(E); } else When(It.value());
        }
    };
    const auto Ops = [&](const json &F) {
        if (!F.is_object()) return;
        for (auto It = F.begin(); It != F.end(); ++It) if (It.value().is_object() && It.value().contains("WHEN") && It.value()["WHEN"].is_string()) Cids(It.value()["WHEN"].get<std::string>());
    };
    if (!Node.is_object()) return Out;
    if (Node.contains("TAKE")) Take(Node["TAKE"]);
    if (Node.contains("FILES")) Ops(Node["FILES"]);
    if (Node.contains("INTO"))
    {
        std::function<void(const json &)> In = [&](const json &V) { if (V.is_string()) Out.push_back(V.get<std::string>()); else if (V.is_array()) for (const auto &E : V) In(E); };
        In(Node["INTO"]);
    }
    if (Node.contains("WHEN") && Node["WHEN"].is_object())
        for (auto It = Node["WHEN"].begin(); It != Node["WHEN"].end(); ++It)
        {
            Cids(It.key());
            if (It.value().is_object() && It.value().contains("TAKE")) Take(It.value()["TAKE"]);
            if (It.value().is_object() && It.value().contains("FILES")) Ops(It.value()["FILES"]);
        }
    return Out;
}

std::string PointText(const std::string &S2, const std::map<std::string, std::string> &Renamed)
{
    if (Renamed.empty() || S2.size() < 46) return S2;
    std::string Out2;
    bool Any = false;
    for (size_t I2 = 0; I2 < S2.size();)
    {
        size_t J2 = I2;
        while (J2 < S2.size() && std::isalnum(static_cast<unsigned char>(S2[J2]))) ++J2;
        if (J2 == I2) { Out2 += S2[I2++]; continue; }
        const auto R2 = J2 - I2 >= 46 ? Renamed.find(S2.substr(I2, J2 - I2)) : Renamed.end();
        if (R2 != Renamed.end()) { Out2 += R2->second; Any = true; } else Out2.append(S2, I2, J2 - I2);
        I2 = J2;
    }
    return Any ? Out2 : S2;
}

json PointNode(json Node, const std::map<std::string, std::string> &Renamed)
{
    if (Renamed.empty() || !Node.is_object()) return Node;
    std::function<json(const json &)> Point = [&](const json &V) -> json {
        if (V.is_string()) return json(PointText(V.get<std::string>(), Renamed));
        if (V.is_array()) { json O2 = json::array(); for (const auto &E2 : V) O2.push_back(Point(E2)); return O2; }
        if (!V.is_object()) return V;
        json::object_t O2;                                     // (filled without a search for each key)
        O2.reserve(V.size());
        for (auto It = V.begin(); It != V.end(); ++It) O2.emplace_back(PointText(It.key(), Renamed), Point(It.value()));
        return json(std::move(O2));
    };
    // (its files name no node: left as they are, a list of a hundred thousand is not copied for nothing)
    json Files;
    const bool HasFiles = Node.contains("FILES");
    if (HasFiles) { Files = std::move(Node["FILES"]); Node["FILES"] = nullptr; }
    Node = Point(Node);
    if (HasFiles)
    {   // (but an edit's op, which may hold a condition naming a node)
        if (Files.is_object())
            for (auto It = Files.begin(); It != Files.end(); ++It)
                if (It.value().is_object() && !It.value().empty()) It.value() = Point(It.value());
        Node["FILES"] = std::move(Files);
    }
    return Node;
}

bool RepackParents(const std::vector<RepackNode> &Nodes, const std::map<std::string, std::string> &Links, bool DiffNodes, std::vector<std::string> *Parent, std::string *Error,
                   std::vector<std::string> *Source)
{
    if (Source) Source->assign(Nodes.size(), std::string());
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
            // (not built over that node; what it lists of that node's members may be taken from it)
            if (Source && DiffNodes && Nodes[I].Lists) { (*Source)[I] = Up.Stem; continue; }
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
            json Tree = Nodes[I].Node;                           // (read as flat lists; lowered as the tree it is on disk)
            const json Lowered = Node10::NestNode(Tree, LErr) ? Node10::Lower(Tree, Nodes[I].Stem + ".json", LErr) : json();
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
        {
            // (no diff from it, then; the files the node lists that are members of that node's containers may still
            // be taken from it: an Xbox image held by a node that also takes its emulator from another package)
            if (Source) { (*Source)[I] = (*Parent)[I]; (*Parent)[I].clear(); continue; }
            return Fail("'" + Nodes[I].Stem + "' would be written as a diff from its parent '" + (*Parent)[I] + "', whose state does not resolve: " + Why + ". Nothing was built");
        }
    }
    return true;
}

} // namespace Build
