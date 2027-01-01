#include "d3proof.h"
#include "parallel.h"
#include "vgthreads.h"

#include "cid.h"
#include "delta3.h"
#include "fold.h"
#include "treelayer.h"
#include "node10.h"
#include "plan.h"
#include "nodegraph.h"
#include "nodelower.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace Build::D3
{

namespace {
std::string ReadFile(const std::string &P) { std::ifstream I(P, std::ios::binary); return std::string(std::istreambuf_iterator<char>(I), {}); }
std::string CidOfBytes(const std::string &B)
{
    size_t At = 0;
    return Cid::OfContent([&](char *O, size_t N) { const size_t K = std::min(N, B.size() - At); std::memcpy(O, B.data() + At, K); At += K; return K; });
}
// The CID of what a source holds, read through
// (read 32 MiB at a time: a read that wide over a file of many parts is made on the threads the process has to spare,
// delta3's wide reads; the hasher takes it from there a piece at a time)
std::string CidOfSource(ByteSource &S)
{
    const uint64_t Size = S.size();
    std::vector<char> Buf(static_cast<size_t>(std::min<uint64_t>(Size, 32u << 20)));
    uint64_t At = 0;
    size_t Have = 0, Used = 0;
    return Cid::OfContent([&](char *O, size_t N) {
        size_t Got = 0;
        while (Got < N)
        {
            if (Used == Have)
            {
                const size_t K = static_cast<size_t>(std::min<uint64_t>(Buf.size(), Size - At));
                if (!K || !S.preadAll(Buf.data(), K, At)) break;
                At += K; Have = K; Used = 0;
            }
            const size_t K = std::min(N - Got, Have - Used);
            std::memcpy(O + Got, Buf.data() + Used, K);
            Got += K; Used += K;
        }
        return Got; });
}
// An address as a mount serves it: its root's folders (a layer is placed there), then its name with its escapes undone.
bool MountPath(const std::string &Address, std::string &Out)
{
    std::string Root, Rel;
    if (!delta3::ServedPath(Address, Root, Rel)) return false;
    Out = Root.empty() ? Rel : Root + "/" + Rel;
    return true;
}

// The delta beside a node file: its name without its leading dots, or "unit" when nothing is left.
std::string DeltaBeside(const std::string &NodeFile)
{
    const fs::path NP(NodeFile);
    std::string Stem = NP.stem().string();
    while (!Stem.empty() && Stem.front() == '.') Stem.erase(0, 1);
    return (NP.parent_path() / ((Stem.empty() ? std::string("unit") : Stem) + ".vgtz")).string();
}

// Where a launch mounts each list of a fold, by the list's place in the fold: its op, with the place it mounts at
// (TARGET) and the places its TAKE leaves out of it (HIDE). The one question the proof asks of the lowering, and it is
// asked without the removals (NodeLower::ContentOps, RemovalHides false): what a removal takes is the fold's own
// sequence to say (composedOf).
std::map<size_t, nlohmann::ordered_json> ListPlaces(const Fold::Plan &P)
{
    std::map<size_t, nlohmann::ordered_json> Out;
    for (auto &[K, Op] : NodeLower::ContentOps(P, false)) Out.emplace(K, std::move(Op));
    return Out;
}

// What a node's edits (the keys of its FILES with a '#': each an op on the file named before the '#') mean for a state.
// An edit is made at launch over the file the state holds, and is no entry. But a Delete that no option decides (no
// WHEN on it) is a removal of its file, made in its turn as a null's is, where the edits come: *Deleted, those files, as
// written. Returned, why a state is not sure ("" when it is):
//   - a file one edit deletes so and another edits: the launch hides the file and then writes it, bytes no node lists;
//   - a file the node lists as null and edits, when its first edit is not an Overwrite that no option decides: the
//     engine's reader drops such a null (the edits are to write the file whole), so a launch shows the file below it;
//   - a file the node gives and its own edit deletes (the file, or a folder above it): its record makes the file, and a
//     launch does not show it.
// The proof's own reading of the rule the builder has in src/build/resolve.cpp (EditsRefused). Files: a FILES object.
std::string EditsNotSure(const nlohmann::ordered_json &Files, std::vector<std::string> *Deleted)
{
    struct Of { size_t Ops = 0; bool Deletes = false, WritesWhole = false; };
    std::map<std::string, Of> Edited;
    std::vector<std::string> Order;
    std::set<std::string> Gone;
    for (auto It = Files.begin(); It != Files.end(); ++It)
    {
        const size_t H = It.key().find('#');
        if (H == std::string::npos) continue;
        const std::string File = It.key().substr(0, H);
        const auto &Op = It.value();
        const std::string Mode = Op.is_object() ? Op.value("MODE", std::string()) : std::string();   // (a node file is read as it is: an edit that is no op is none)
        const bool Sure = !Op.contains("WHEN");
        Of &E = Edited[File];
        if (!E.Ops++) { Order.push_back(File); E.WritesWhole = Sure && Mode == "Overwrite"; }
        if (Sure && Mode == "Delete") E.Deletes = true;
    }
    for (const std::string &File : Order)
    {
        const Of &E = Edited[File];
        if (E.Deletes && E.Ops > 1) return File + " is deleted by one edit and edited by another: a launch writes bytes there that no node lists";
        if (Files.contains(File) && Files[File].is_null() && !E.WritesWhole)
            return File + " is listed as null and edited, and its first edit does not write it whole (an Overwrite no option decides): a launch shows the file below it";
        if (E.Deletes) { Gone.insert(File); if (Deleted) Deleted->push_back(File); }
    }
    for (auto It = Files.begin(); It != Files.end() && !Gone.empty(); ++It)
    {
        if (It.value().is_null() || It.key().find('#') != std::string::npos) continue;
        for (size_t Cut = It.key().find('/'); ; Cut = It.key().find('/', Cut + 1))
        {
            if (Gone.count(Cut == std::string::npos ? It.key() : It.key().substr(0, Cut))) return It.key() + " is given by the node and deleted by its own edit: its record would make a file no launch shows";
            if (Cut == std::string::npos) break;
        }
    }
    return std::string();
}
}

// A node as its file says it: what it takes, what it lists (each at its address, in address order: entry i of its delta
// is its i-th listed file), and its own FILES as written (the changes its state makes to its parent's)
struct Prover::NodeFiles
{
    std::string Cid;                                                          // the node's
    std::string File;                                                         // its file
    std::vector<std::pair<std::string, bool>> Takes;                          // (CID, taken whole: `true`)
    struct F { std::string Path, Cid; uint64_t Size = 0; };
    std::vector<F> Listed;
    std::map<std::string, uint64_t> At;                                       // a listed address: its number
    std::vector<std::pair<std::string, nlohmann::ordered_json>> Own;          // its FILES, in its order
    std::string Away;                                                         // the one node it takes, whole, when that node is not in the folder
    std::vector<std::string> Deleted;                                         // the files its edits remove in their turn (EditsNotSure)
    std::string NotSure;                                                      // why its edits leave its state unsure ("": they do not)
    bool OnlyFiles = false;                                                   // nothing but LABEL, TAKE and FILES
};

// What a prover keeps between nodes: the node files read lately, the chains' node sets, the entries found right.
// What is kept between nodes: the node files and states of the last versions seen, and the maps of the last proven, by
// what they weigh. A package's versions are not one chain but several in turn (a depot each: Dishonored has seven),
// and a version's map is folded onto its parent's only while the parent's is still kept: with the last three kept,
// each version of seven chains found its parent's gone, made its map from the bottom of its chain and proved every
// file of its state again, not what it changed (332 s for a version of 4 MB, 26 December). A map used as a parent's
// stays the longest.
constexpr size_t kNodesKeep = 64, kStatesKeep = 32, kFlatsMin = 3, kFlatsMax = 64;
constexpr uint64_t kFlatsBytes = 2ull << 30;

Prover::Prover() : Rd(std::make_unique<delta3::Reader>()) {}
Prover::~Prover() = default;

// Whether a node of this CID has its file in the folder (every node file's CID, worked out once a folder).
bool Prover::NodeHere(const std::string &Folder, const std::string &Cid)
{
    // (read again when the node is not among those read before: a repack writes a version's parent into the folder
    // while the proof runs behind it. DOOM II, 24 December: a parent written after the first look was "not here")
    for (int Pass = 0; Pass < 2; ++Pass)
    {
        auto It = HereOf.find(Folder);
        if (It == HereOf.end() || Pass)
        {
            std::set<std::string> Cs;
            std::error_code Ec;
            for (const auto &X : fs::directory_iterator(Folder, Ec))
                if (X.path().extension() == ".json")
                {
                    // (a node file read before is not hashed again: by its name, size and time)
                    std::error_code E2;
                    const std::string Key = X.path().string() + "\t" + std::to_string(fs::file_size(X.path(), E2)) + "\t" + std::to_string(fs::last_write_time(X.path(), E2).time_since_epoch().count());
                    auto Kn = HereCid.find(Key);
                    if (Kn == HereCid.end()) { const std::string B = ReadFile(X.path().string()); if (B.empty()) continue; Kn = HereCid.emplace(Key, CidOfBytes(B)).first; }
                    Cs.insert(Kn->second);
                    FileOf[Folder][Kn->second] = X.path().string();
                }
            HereOf[Folder] = std::move(Cs);
            It = HereOf.find(Folder);
        }
        if (It->second.count(Cid)) return true;
    }
    return false;
}

std::shared_ptr<Prover::NodeFiles> Prover::filesOf(const std::string &Delta, std::string &Err)
{
    if (const auto It = Nodes.find(Delta); It != Nodes.end()) return It->second;
    // (the node beside the delta: <name>.json, or .<name>.json for a label with a leading dot)
    const fs::path D(Delta);
    std::string NodeFile = (D.parent_path() / (D.stem().string() + ".json")).string();
    std::error_code Ec;
    if (!fs::exists(NodeFile, Ec)) NodeFile = (D.parent_path() / ("." + D.stem().string() + ".json")).string();
    const std::string Bytes = ReadFile(NodeFile);
    auto N = std::make_shared<NodeFiles>();
    // (its members are passed over here: the proof of a node reads them for that node alone, Prover::Node)
    const nlohmann::ordered_json J = Node10::ParseFlat(Bytes);
    // (its files by address, in its written order: a WHEN branch's number is its place)
    if (Bytes.empty() || !J.is_object()) { Err = NodeFile + ": the node of " + Delta + " does not read"; return nullptr; }
    N->Cid = CidOfBytes(Bytes);
    N->File = NodeFile;
    if (J.contains("TAKE") && J["TAKE"].is_object()) for (auto It = J["TAKE"].begin(); It != J["TAKE"].end(); ++It) N->Takes.emplace_back(It.key(), It.value().is_boolean() && It.value().get<bool>() && It.key().find('/') == std::string::npos);   // (a part of a node, "<CID>/FILES/<folder>", is not the node taken whole)
    // (a node of another package taken whole: nothing of it is in this folder, so this node's delta is over nothing and
    // no map of this folder stands for its state, as for a node that takes several. Wipeout XL, Silent Hill 3)
    for (auto &[Tc, Whole] : N->Takes)
        if (Whole && !NodeHere(D.parent_path().string(), Tc)) { Whole = false; if (N->Takes.size() == 1) N->Away = Tc; }
    // (its own files at their keys, a file under its i-th WHEN branch at "%WHEN<i>%/<key>": Node10::FileAddress)
    auto Add = [&](const nlohmann::ordered_json &F, int Sub) {
        if (!F.is_object()) return;
        for (auto It = F.begin(); It != F.end(); ++It)
            if (It.value().is_array() && It.value().size() >= 2 && It.value()[0].is_number_integer() && It.value()[1].is_string())
                N->Listed.push_back({ Node10::FileAddress(Sub, It.key()), It.value()[1].get<std::string>(), It.value()[0].get<uint64_t>() });
    };
    if (J.contains("FILES")) Add(J["FILES"], -1);
    if (J.contains("WHEN") && J["WHEN"].is_object()) { int W = 0; for (auto It = J["WHEN"].begin(); It != J["WHEN"].end(); ++It, ++W) if (It.value().is_object() && It.value().contains("FILES")) Add(It.value()["FILES"], W); }
    std::sort(N->Listed.begin(), N->Listed.end(), [](const NodeFiles::F &A, const NodeFiles::F &B) { return A.Path < B.Path; });
    for (size_t I = 0; I < N->Listed.size(); ++I) N->At.emplace(N->Listed[I].Path, I);
    if (J.contains("FILES") && J["FILES"].is_object())
    {
        for (auto It = J["FILES"].begin(); It != J["FILES"].end(); ++It) N->Own.emplace_back(It.key(), It.value());
        N->NotSure = EditsNotSure(J["FILES"], &N->Deleted);
    }
    N->OnlyFiles = true;
    for (auto It = J.begin(); It != J.end(); ++It) if (It.key() != "LABEL" && It.key() != "TAKE" && It.key() != "FILES") N->OnlyFiles = false;
    Nodes[Delta] = N;
    NodeOrder.push_back(Delta);
    while (NodeOrder.size() > kNodesKeep) { Nodes.erase(NodeOrder.front()); NodeOrder.erase(NodeOrder.begin()); }   // (whoever reads one holds it)
    return N;
}

// The state of a node that takes other than one node whole, as a launch composes it, from the folder's node files alone.
// The nodes it reaches are read as the engine's reader lowers them and folded by the engine; then, in the fold's order,
// each list of files is laid where the launch mounts it, over the lists before it (a later layer of a mount covers an
// earlier one), and each removal takes its path and what is under it, in its turn: of what the lists before it gave, so
// what its own node or a later one gives there is there. Paths are as a mount serves them.
//
// A removal is the fold's to say, by where it stands in the sequence; it is counted there, once, and asked of nothing
// else: it takes the path by its name as written, as down a chain. What a TAKE leaves out is the fold's to say too (its
// view), and there the mount is held to it: the lowering's hidden places of a list (ListPlaces) must hide exactly the
// files the view leaves out, and a file they hide or not by the case of its letters alone is not a state to be sure of.
// Null with WhyNot for what a launch decides, or where the fold and the mount do not agree.
//
// Nothing but the node files is read: no record, no delta (a node of the composition whose delta is gone is composed
// all the same). It is the engine's whole fold, of every node reached: no node's state is taken from elsewhere to
// stand for a part of it.
// Held while it works: the lowered layers of every node reached and the fold's plan (an entry for each list and each
// removal: what the engine's fold itself needs); one op for each list (ListPlaces); one node file at a time; and the
// state as it stands. Nothing that grows with lists times removals.
std::shared_ptr<const Prover::StateMap> Prover::composedOf(const NodeFiles &N, std::string &WhyNot)
{
    using OJ = nlohmann::ordered_json;
    auto No = [&](const std::string &Why) { WhyNot = Why; return nullptr; };
    const std::string Folder = fs::path(N.File).parent_path().string();
    struct Taken { std::string File, Name; OJ Lowered; };
    std::map<std::string, Taken> Ns;                                          // (a map: the fold's library points into it)
    std::vector<std::string> Todo{ N.Cid };
    while (!Todo.empty())
    {
        const std::string C = Todo.back();
        Todo.pop_back();
        if (Ns.count(C)) continue;
        std::string File = C == N.Cid ? N.File : std::string();
        if (File.empty() && NodeHere(Folder, C)) File = FileOf[Folder][C];
        if (File.empty()) return No("it takes " + C + ", which is no node of its folder");
        Taken &T = Ns[C];
        T.File = File;
        T.Name = fs::path(File).filename().string();
        T.Lowered = NodeGraph::ReadNodeBytes(ReadFile(File), T.Name);
        if (!T.Lowered.is_object() || !T.Lowered.contains("GEN10") || T.Lowered["GEN10"].value("CID", std::string()) != C) return No(T.Name + " is not the gen 10 node " + C);
        if (T.Lowered["GEN10"].contains("ERROR")) return No(T.Name + ": the engine reads no layers from it (" + T.Lowered["GEN10"]["ERROR"].get<std::string>() + ")");
        std::set<std::string> Once;
        for (const OJ &L : T.Lowered["LAYERS"])
        {
            const std::string Kind = Fold::TypeOf(L);
            if (L.contains("WHEN")) return No(T.Name + " holds something under a condition (WHEN): a launch decides it by its options");
            if (Kind == "INTO") return No(T.Name + " is a part (INTO): a launch applies it onto what it goes into");
            if (Kind == "CIDS" && L.contains("MEMBERS") && L["MEMBERS"].is_object() && L["MEMBERS"].contains("NODE") && L["MEMBERS"]["NODE"].is_string())
            {   // (members taken out of a container of another node: that node is read, for the members it lists)
                Todo.push_back(L["MEMBERS"]["NODE"].get<std::string>());
                continue;
            }
            if (Kind != "NODE") continue;
            const std::string Ref = L["NODE"].get<std::string>();
            if (L.contains("TAKE")) return No(T.Name + " takes an address of " + Ref + " on its own, not the node whole");
            if (!Once.insert(Ref).second) return No(T.Name + " takes " + Ref + " at several places");
            if (L.contains("TARGET"))
            {
                const std::string At = L["TARGET"].get<std::string>();
                std::string Plain;
                if (At.rfind("FILES/", 0) != 0 || !Node10::Unescape(At.substr(6), Plain) || Plain != At.substr(6)) return No(T.Name + " takes " + Ref + " into a place with an escaped character (" + At + ")");
            }
            Todo.push_back(Ref);
        }
    }
    // (no folder is given with a node: a chain's map then never stands in for the chain, and every node's own lists come out)
    Fold::Library Lib;
    for (const auto &[C, T] : Ns) Lib.Nodes.emplace(C, Fold::Library::Entry{ &T.Lowered, std::string() });
    const Fold::Plan P = Fold::Resolve(Lib, N.Cid);
    if (!P.Error.empty()) return No("the engine does not compose it: " + P.Error);
    for (const auto &[What, Who] : P.Events)
        if (What == "cycle" || What == "missing") return No(What == "cycle" ? "its TAKEs go round in a ring through " + Who : "it takes " + Who + ", which is no node of its folder");
    auto Removes = [](const Fold::Item &It) { return It.Kind == "EDIT" && It.Ops.is_array() && std::any_of(It.Ops.begin(), It.Ops.end(), [](const OJ &O) { return O.is_object() && O.value("MODE", std::string()) == "Delete" && !O.contains("WHEN"); }); };
    auto Folded = [](std::string X) { for (char &C : X) if (C >= 'A' && C <= 'Z') C = static_cast<char>(C - 'A' + 'a'); return X; };
    // (a path, or a folder above it, in a set: how a hidden place covers what is under it)
    auto Covers = [](const std::set<std::string> &Set, const std::string &Path) {
        for (size_t Cut = Path.find('/'); ; Cut = Path.find('/', Cut + 1))
        {
            if (Set.count(Cut == std::string::npos ? Path : Path.substr(0, Cut))) return true;
            if (Cut == std::string::npos) return false;
        }
    };
    const std::map<size_t, OJ> Mounts = ListPlaces(P);                        // what the launch mounts of each list, by its place in the fold
    ++Composed;
    auto S = std::make_shared<StateMap>();
    std::string Cur;                                                          // the node whose file is held
    OJ J;
    std::vector<std::string> Roots;
    std::set<std::string> Nulls;                                              // the paths it lists as null, as its lowered layers name them
    for (size_t K = 0; K < P.Seq.size(); ++K)
    {
        const Fold::Item &It = P.Seq[K];
        const auto Nd = Ns.find(It.From);
        if (Nd == Ns.end()) return No("the fold names a node that was not read (" + It.From + ")");
        const Taken &T = Nd->second;
        if (It.From != Cur)
        {
            Cur = It.From;
            J = Node10::ParseFlat(ReadFile(T.File));                    // (its files by address: FILES is a tree on disk)
            if (!J.is_object()) return No(T.Name + " no longer reads");
            Roots = Node10::Roots(J, -1);
            Nulls.clear();
            if (J.contains("FILES") && J["FILES"].is_object())
            {
                if (const std::string Why = EditsNotSure(J["FILES"], nullptr); !Why.empty()) return No(T.Name + ": " + Why);
                for (auto F = J["FILES"].begin(); F != J["FILES"].end(); ++F)
                    if (F.value().is_null() && F.key().find('#') == std::string::npos) { std::string U; if (Node10::Unescape(F.key(), U)) Nulls.insert(U); }
            }
        }
        if (It.Kind == "EDIT")
        {
            // a removal (the Delete a null lowers to, or one written as an edit: the launch makes both in their turn);
            // or an edit of a file its node lists as null, which a launch writes whole (bytes no node lists, so no file
            // of the state, as down a chain). Any other edit changes a file the state holds at launch, and is no entry
            const std::string Written = T.Lowered["LAYERS"][static_cast<size_t>(It.At)].value("TARGET", std::string());
            if (!Removes(It) && !(Written.rfind("FILES/", 0) == 0 && Nulls.count(Written.substr(6)))) continue;
            if (It.Target.find("%%") != std::string::npos) return No(T.Name + " removes a path with a percent sign in it (" + It.Target + ")");
            S->erase(It.Target);
            for (auto X = S->lower_bound(It.Target + "/"); X != S->end() && X->first.compare(0, It.Target.size() + 1, It.Target + "/") == 0;) X = S->erase(X);
            continue;
        }
        if (It.Kind != "CIDS") return No("the fold gives a " + It.Kind + " layer of " + T.Name + ", which is no gen 10 node's list of files");
        const auto M = Mounts.find(K);
        if (M == Mounts.end()) continue;                                       // (not mounted: the list lies inside a place its TAKE leaves out)
        if (M->second.contains("SUBMOUNTS") || M->second.value("BYTES_ONLY", false)) return No(T.Name + " is mounted in part only");
        if (!It.Except.empty()) return No(T.Name + " is taken again over a node that changed it (it leaves " + It.Except.front() + " to what is below)");
        const std::string At = M->second.value("TARGET", std::string());
        std::set<std::string> Hide, HideFolded;                                // the places its TAKE leaves out, as written and with their letters folded
        if (M->second.contains("HIDE") && M->second["HIDE"].is_array())
            for (const auto &H : M->second["HIDE"])
            {
                std::string X = H.is_string() ? H.get<std::string>() : std::string();
                while (!X.empty() && X.back() == '/') X.pop_back();
                if (X.find("%%") != std::string::npos) return No(T.Name + " hides a path with a percent sign in it (" + X + ")");
                Hide.insert(X); HideFolded.insert(Folded(X));
            }
        if (At.find("%%") != std::string::npos) return No(T.Name + " is mounted at a path with a percent sign in it (" + At + ")");
        if (It.Files.contains("MEMBERS") && It.Files["MEMBERS"].is_object())
        {   // members taken out of a container of another node, placed as files (spec 25.2): the members that node's
            // file lists under the address, as a launch lists them (ManifestModel::MakeVfsSpecLayer)
            const OJ &Mm = It.Files["MEMBERS"];
            std::string TFile = Mm.value("FILE", std::string());
            if (const auto Tn = Ns.find(Mm.value("NODE", std::string())); TFile.empty() && Tn != Ns.end()) TFile = Tn->second.File;   // (read here, with no folder given to the fold)
            if (TFile.empty()) return No(T.Name + " takes members of " + Mm.value("NODE", std::string()) + ", a node that is not among those read");
            std::vector<std::pair<std::string, std::string>> Takes;
            if (Mm.contains("TAKES") && Mm["TAKES"].is_array())
                for (const auto &Tk : Mm["TAKES"]) if (Tk.is_array() && Tk.size() == 2 && Tk[0].is_string() && Tk[1].is_string()) Takes.emplace_back(Tk[0].get<std::string>(), Tk[1].get<std::string>());
            std::vector<std::string> Leave;
            if (Mm.contains("LEAVE") && Mm["LEAVE"].is_array()) for (const auto &Lv : Mm["LEAVE"]) if (Lv.is_string()) Leave.push_back(Lv.get<std::string>());
            std::ifstream In(TFile, std::ios::binary);
            std::string RErr, NoName;
            std::vector<bool> Gave(Takes.size(), false);
            std::map<std::string, std::pair<size_t, Row>> Placed;              // (the later take's file where two place one path)
            if (!In || !Node10::MembersTaken(In, Takes, Leave, [&](const std::string &P, uint64_t Size, const std::string &C, const std::string &, size_t Tk) {
                    Gave[Tk] = true;
                    if (P.empty()) { NoName = Takes[Tk].first; return; }
                    const std::string Path = At.empty() ? P : At + "/" + P;
                    auto [Pl, New] = Placed.try_emplace(Path, Tk, Row());
                    if (!New && Pl->second.first > Tk) return;
                    Row R; R.Kind = 0; R.Size = Size; R.Cid = C;
                    Pl->second = { Tk, std::move(R) };
                }, RErr))
                return No(T.Name + ": the node whose members it takes (" + TFile + ") does not read" + (RErr.empty() ? std::string() : ": " + RErr));
            if (!NoName.empty()) return No(T.Name + " takes the one member " + NoName + " to a place that names no file");
            for (size_t Tk = 0; Tk < Takes.size(); ++Tk) if (!Gave[Tk]) return No(T.Name + " takes " + Takes[Tk].first + ", under which the node it names lists no member");
            for (auto &[Path, V] : Placed) if (!Covers(Hide, Path)) (*S)[Path] = std::move(V.second);
            continue;
        }
        const int64_t Part = It.Files.value("PART", int64_t(0));
        if (It.Files.value("SUB", int64_t(-1)) != -1 || Part < 0 || static_cast<size_t>(Part) >= Roots.size()) return No("the fold names a list " + T.Name + " does not have");
        for (auto F = J["FILES"].begin(); F != J["FILES"].end(); ++F)
        {
            if (F.value().is_null() || F.key().find('#') != std::string::npos) continue;
            std::string Root, Rel;
            if (!Node10::ServedPath(F.key(), Root, Rel) || Root != Roots[static_cast<size_t>(Part)]) continue;   // (another list's)
            const std::string Path = At.empty() ? Rel : At + "/" + Rel;
            // the mount's word, by the name as written; the fold's: left out by its TAKE (in any case of the letters,
            // the fold's own rule)
            const bool Hidden = Covers(Hide, Path);
            bool LeftOut = false;
            if (!It.View.is_null()) { std::string U; Node10::Unescape(F.key(), U); LeftOut = !Fold::ThroughView(It.View, "FILES/" + U).has_value(); }
            if (Hidden != Covers(HideFolded, Folded(Path)))
                return No(T.Name + ": " + Path + " is hidden or not by the case of its letters alone: the mount's word on it is not sure");
            if (Hidden != LeftOut)
                return No(T.Name + ": the mount " + (Hidden ? "hides " : "shows ") + Path + ", and by the fold it is " + (LeftOut ? "left out" : "there"));
            if (LeftOut) continue;
            const OJ &V = F.value();
            Row R;
            if (V.is_array() && V.size() >= 2 && V[0].is_number_integer() && V[1].is_string()) { R.Kind = 0; R.Size = V[0].get<uint64_t>(); R.Cid = V[1].get<std::string>(); }
            else if (V.is_object() && V.contains("LINK") && V["LINK"].is_string()) { R.Kind = 2; R.Target = V["LINK"].get<std::string>(); }
            else if (V.is_object()) R.Kind = 1;
            else return No(T.Name + ": " + F.key() + " is neither a file, a folder nor a link");
            (*S)[Path] = std::move(R);
        }
    }
    return S;
}

// A node's state, from the node files alone: its parent's (the one node it takes whole), with its own FILES applied;
// where the chain comes to a node that takes otherwise, that node's state as a launch composes it (composedOf), the
// paths then as a mount serves them. Null for a state that cannot be worked out: with Err when the package is not as it
// must be, else with *WhyNot.
// Plain: the node and every node below it hold nothing but LABEL, TAKE and FILES.
std::shared_ptr<const Prover::StateMap> Prover::stateOf(const std::string &Delta, std::string &Err, bool &Plain, std::string *WhyNot)
{
    struct Step { std::string Delta; std::shared_ptr<NodeFiles> N; };
    std::vector<Step> Chain;
    std::shared_ptr<const StateMap> Base;
    bool Served = false;
    Plain = true;
    auto Keep = [&](const std::string &D, const std::shared_ptr<const StateMap> &S) {
        PlainOf[D] = Plain; ServedOf[D] = Served;
        States[D] = S;
        StateOrder.push_back(D);
        while (StateOrder.size() > kStatesKeep) { States.erase(StateOrder.front()); PlainOf.erase(StateOrder.front()); ServedOf.erase(StateOrder.front()); StateOrder.erase(StateOrder.begin()); }
    };
    for (std::string At = Delta;;)
    {
        const auto N = filesOf(At, Err);
        if (!N) return nullptr;
        if (const auto It = States.find(At); It != States.end())
        {   // (known, with whether its chain is plain: nothing below it is read again)
            Plain = PlainOf[At]; Served = ServedOf[At];
            if (Chain.empty()) return It->second;
            Base = It->second;
            break;
        }
        if (!N->Takes.empty() && (N->Takes.size() != 1 || !N->Takes[0].second))
        {   // it takes other than one node whole: composed as a launch composes it. No record stands for that state
            std::string Why;
            const auto Cs = composedOf(*N, Why);
            if (!Cs) { if (WhyNot) *WhyNot = Why; return nullptr; }
            Plain = false; Served = true;
            Keep(At, Cs);
            if (Chain.empty()) return Cs;
            Base = Cs;
            break;
        }
        Chain.push_back({ At, N });
        if (N->Takes.empty()) { Base = std::make_shared<const StateMap>(); break; }
        const auto Rec = Rd->record(At, Err);
        if (!Rec) return nullptr;
        if (Rec->base != 'n' || Rec->baseCid != N->Takes[0].first) { Err = At + ": its record is not over the node its node takes"; return nullptr; }
        At = Rd->storageOf(fs::path(At).parent_path().string(), Rec->baseCid, Err);
        if (At.empty()) return nullptr;
        {   // (the delta its record names as its base must be that node's: the node file beside it has that CID)
            const auto Bn = filesOf(At, Err);
            if (!Bn) return nullptr;
            if (Bn->Cid != Rec->baseCid) { Err = Chain.back().Delta + ": the storage found for its base, " + At + ", is beside node " + Bn->Cid + ", not " + Rec->baseCid; return nullptr; }
        }
        if (Chain.size() > 100000) { Err = Delta + ": its chain goes round in a ring"; return nullptr; }
    }
    std::shared_ptr<const StateMap> Cur = Base;
    for (size_t K = Chain.size(); K-- > 0;)
    {
        auto S = std::make_shared<StateMap>(*Cur);
        const NodeFiles &N = *Chain[K].N;
        auto Gone = [&](const std::string &Key) {                  // the path, and everything under it
            S->erase(Key);
            for (auto It = S->lower_bound(Key + "/"); It != S->end() && It->first.compare(0, Key.size() + 1, Key + "/") == 0;) It = S->erase(It);
        };
        // (what a launch decides of its edits is no state to be sure of: EditsNotSure)
        if (!N.NotSure.empty()) { if (WhyNot) *WhyNot = fs::path(N.File).filename().string() + ": " + N.NotSure; return nullptr; }
        auto KeyOf = [&](const std::string &Address, std::string &Key) {
            Key = Address;
            if (!Served || MountPath(Address, Key)) return true;
            Err = Chain[K].Delta + ": " + Address + " is no address";
            return false;
        };
        // In the order a launch makes them, whatever the order they are written in (Node10's lowering): what the node
        // removes of its parent's (its nulls, and the files its edits delete: a file it gives inside a folder it lists
        // as null stays), then what it gives.
        for (const auto &[Written, V] : N.Own)
        {
            std::string Key;
            if (!V.is_null() || Written.find('#') != std::string::npos) continue;
            if (!KeyOf(Written, Key)) return nullptr;
            Gone(Key);
        }
        for (const std::string &Address : N.Deleted)
        {
            std::string Key;
            if (!KeyOf(Address, Key)) return nullptr;
            Gone(Key);
        }
        for (const auto &[Address, V] : N.Own)
        {
            // (a key with a '#' is an edit, applied at launch: no entry of the state)
            if (V.is_null() || Address.find('#') != std::string::npos) continue;
            std::string Key;
            if (!KeyOf(Address, Key)) return nullptr;
            Row R;
            if (V.is_array() && V.size() >= 2 && V[0].is_number_integer() && V[1].is_string())
            {
                const auto At2 = N.At.find(Address);
                if (At2 == N.At.end()) { Err = Chain[K].Delta + ": " + Address + " is listed without a number"; return nullptr; }
                R.Kind = 0; R.Size = V[0].get<uint64_t>(); R.Owner = Chain[K].Delta; R.I = At2->second; R.Cid = V[1].get<std::string>();
            }
            else if (V.is_object() && V.contains("LINK") && V["LINK"].is_string()) { R.Kind = 2; R.Target = V["LINK"].get<std::string>(); }
            else if (V.is_object()) R.Kind = 1;
            else { Err = Chain[K].Delta + ": " + Address + " is neither a file, a folder, a link nor a removal"; return nullptr; }
            (*S)[Key] = std::move(R);
        }
        Cur = S;
        Plain = Plain && N.OnlyFiles;
        Keep(Chain[K].Delta, Cur);
    }
    return Cur;
}

bool Prover::State(const std::string &NodeFile, std::map<std::string, Seen> *Out, std::string &WhyNot)
{
    if (Rd) { Rd->keepTables(KeepTables); Rd->letGo(); } // (between states, as between nodes: a prover kept for a run of diffs holds a bounded set of deltas and records)
    const std::string Delta = DeltaBeside(NodeFile);
    std::string Err;
    bool Plain = false;
    WhyNot.clear();
    const auto St = stateOf(Delta, Err, Plain, &WhyNot);
    if (!St) { if (WhyNot.empty()) WhyNot = Err.empty() ? std::string("its state is not worked out") : Err; return false; }
    const bool Served = ServedOf[Delta];
    Out->clear();
    for (const auto &[K, R] : *St)
    {
        std::string P = K;
        if (!Served && !MountPath(K, P)) { WhyNot = K + " is no address"; return false; }
        (*Out)[P] = Seen{ R.Kind, R.Size, R.Cid, R.Target };
    }
    return true;
}

bool Prover::Node(const std::string &NodeFile, Result *Out, std::string &Err)
{
    Err.clear();                                          // (what is said here is this proof's: an error left in the caller's string was taken for one of its own)
    // (a proof reads the same frames of a chain's older deltas node after node: a quarter GiB of them kept, at any depth)
    static const bool Kept = (vgtree::SetStandAloneFrameKeep(256ull << 20), true); (void)Kept;
    // (a proof reads whole files: the parts of a wide read on every idle thread. For this proof only: what the process
    // reads afterwards, a launch's files, stays on the thread that asks)
    struct Wide_ { bool Was = vgthreads::WideReads().exchange(true); ~Wide_() { vgthreads::WideReads().store(Was); } } Wide__;
    if (Rd) { Rd->keepTables(KeepTables); Rd->letGo(); } // (between nodes: the reader keeps a bounded set of deltas and records)
    const fs::path NP(NodeFile);
    const std::string Delta = DeltaBeside(NodeFile);
    const auto Me = filesOf(Delta, Err);
    if (!Me) return false;
    Result R;
    // closed: the record is this node's, over a node it TAKEs (or over a file, or nothing)
    const auto Rec = Rd->record(Delta, Err);
    if (!Rec) return false;
    if (Rec->node != Me->Cid) { Err = Delta + ": its record is of node " + Rec->node + ", not " + Me->Cid; return false; }
    // (a node it takes whole, or takes an address of: a game that takes its files out of its disc's image is stored over
    // that disc, so that what it holds of its own is stored as what differs from the disc's)
    if (Rec->base == 'n' && std::none_of(Me->Takes.begin(), Me->Takes.end(), [&](const auto &T) { return T.first.compare(0, T.first.find('/'), Rec->baseCid) == 0; })) { Err = Delta + ": its base " + Rec->baseCid + " is not a node its node takes"; return false; }
    if (Rec->base == 0 && !Me->Takes.empty() && Me->Takes.size() == 1 && Me->Takes[0].second) { Err = Delta + ": its node takes " + Me->Takes[0].first + ", its record is over nothing"; return false; }
    // over a file: the pieces it holds are that file's (they fold to the CID its record names; the reader then holds
    // every byte it reads of the file against them)
    if (Rec->base == 'f')
    {
        std::string Fc;
        uint64_t Fs = 0;
        std::vector<std::array<unsigned char, 32>> Ds;
        if (!Rd->pieces(Delta, Fc, Fs, Ds, Err)) return false;
        if (Fc != Rec->baseCid || Fs != Rec->baseSize) { Err = Delta + ": its pieces are of " + Fc + " (" + std::to_string(Fs) + " bytes), its record starts from " + Rec->baseCid + " (" + std::to_string(Rec->baseSize) + ")"; return false; }
        if (Cid::OfPieces(Ds, Fs) != Fc) { Err = Delta + ": its pieces are not those of the file it names (" + Fc + ")"; return false; }
    }
    // THE MAP (decision 39), as a launch makes it: this node's record folded onto its base's map (the base's own, made
    // when the base was proven here; else the whole chain's records, bottom up). The fold itself refuses a record that
    // copies from what its base does not have, or that is not closed over it.
    std::string BaseDelta;
    if (Rec->base == 'n')
    {
        BaseDelta = Rd->storageOf(NP.parent_path().string(), Rec->baseCid, Err);
        if (BaseDelta.empty()) return false;
        const auto Bn = filesOf(BaseDelta, Err);
        if (!Bn) return false;
        if (Bn->Cid != Rec->baseCid) { Err = Delta + ": the storage found for its base, " + BaseDelta + ", is beside node " + Bn->Cid + ", not " + Rec->baseCid; return false; }
    }
    std::shared_ptr<delta3::Reader::Flat> Fm;
    const auto Bf = BaseDelta.empty() ? Flats.end() : Flats.find(BaseDelta);
    const bool OverProven = Bf != Flats.end();
    Fm = OverProven ? Rd->flatten(Delta, Err, Me->Cid, nullptr, nullptr, Bf->second) : Rd->flatten(Delta, Err, Me->Cid);
    if (!Fm) return false;
    // what is to be made and hashed, gathered, then made on every core
    struct Job { std::string Path, Cid; uint64_t Size = 0; bool Listed = false, Walk = false; };
    std::vector<Job> Jobs;
    // every file the node lists (under a WHEN branch too), at its address
    for (const NodeFiles::F &F : Me->Listed) Jobs.push_back({ F.Path, F.Cid, F.Size, true });
    // every other entry its record makes (a container's content, its members, what lies between them), by the CID its line names
    // A member is the node's (since 31 December 2026): its line in the record names no size and no CID, the node lists
    // both. The two are held to each other both ways: every member the record makes is one the node lists, and is made
    // and hashed against the node's CID; every member the node lists has its line; a member the record removes is null
    // in the node exactly where the builder's walk lists it (GoneWalk: not under a file or a member that is gone
    // itself), and a null of the node is a removal of the record. A member's line that still carries a size and a CID
    // of its own is refused: nothing would hold the node's word on that member.
    {
        struct M { std::string Cid; uint64_t Size = 0; };
        std::unordered_map<std::string, M> Members;
        std::unordered_set<std::string> GoneMembers;
        {
            std::ifstream Nf(Me->File, std::ios::binary);
            std::string RErr;
            if (!Nf || !Node10::Read(Nf, nullptr, [&](const std::string &A, bool Gone, uint64_t Size, const std::string &C) {
                    if (Gone) GoneMembers.insert(A); else Members[A] = { C, Size };
                    return true; }, RErr))
            { Err = Me->File + ": its members do not read" + (RErr.empty() ? std::string() : " (" + RErr + ")"); return false; }
        }
        size_t MembersMade = 0, MembersGone = 0;
        GoneWalk Removed;
        for (const delta3::Entry &E : Rec->entries)
        {
            if (E.kind == 3)
            {
                if (!Removed.Lists(E.path)) continue;
                if (!GoneMembers.count(E.path)) { Err = Delta + ": its record removes the member " + E.path + ", which its node does not list as gone"; return false; }
                ++MembersGone;
                continue;
            }
            if (E.kind != 0) continue;
            const bool Member = Node10::IsMemberAddress(E.path);
            if (!E.listed)
            {
                if (Member) { Err = Delta + ": its record gives the member " + E.path + " a size and a CID of its own: a member's are its node's"; return false; }
                Jobs.push_back({ E.path, E.cid, E.size, false });
                continue;
            }
            if (!Member) continue;
            const auto Mb = Members.find(E.path);
            if (Mb == Members.end()) { Err = Delta + ": its record makes " + E.path + ", a member its node does not list"; return false; }
            Jobs.push_back({ E.path, Mb->second.Cid, Mb->second.Size, false });
            ++MembersMade;
        }
        if (MembersMade != Members.size())
            for (const auto &[A, Mb] : Members)
                if (const auto At = Rec->at.find(A); At == Rec->at.end() || Rec->entries[At->second].kind != 0)
                { Err = Delta + ": its node lists the member " + A + ", which its record does not make"; return false; }
        if (MembersGone != GoneMembers.size())
            for (const std::string &A : GoneMembers)
                if (const auto At = Rec->at.find(A); At == Rec->at.end() || Rec->entries[At->second].kind != 3)
                { Err = Delta + ": its node lists the member " + A + " as gone, and its record does not say so"; return false; }
        if (MembersGone != GoneMembers.size()) { Err = Delta + ": its node lists a member as gone that lies under something gone itself"; return false; }
    }
    // the node's state, worked out again from the node files; the map's listing must be exactly it.
    // A node that takes other than one node whole: its state is a composition, a fold of every node it reaches, and no
    // record stands for it. Nothing here would be held to it, so it is not made (the ends of a long chain would each
    // fold the chain for a word in the result): it is made where a state is needed, for a node over it and for State.
    // A node over such a one: its record stands for its whole state when it was written with it, which is when it
    // names its roots, or holds no file at all; one that lists a few files of its own over that parent is written as
    // its parent is, its own files, and is no claim.
    const bool Several = !Me->Takes.empty() && (Me->Takes.size() != 1 || !Me->Takes[0].second);
    bool Plain = false;
    std::string WhyNot;
    const auto St = Several ? nullptr : stateOf(Delta, Err, Plain, &WhyNot);
    if (!Err.empty()) return false;
    if (!St && !Several) R.NotProven = WhyNot.empty() ? std::string("its state is not worked out") : WhyNot;
    const bool Served = St && ServedOf[Delta];
    if (Rec->plain && (!St || Served)) { Err = Delta + ": its record says its chain is plain, but its node's state is not its files over one node"; return false; }
    bool Hold = St != nullptr;
    if (Hold && Served && Rec->roots.empty() && std::any_of(St->begin(), St->end(), [](const auto &X) { return X.second.Kind == 0; })) Hold = false;
    if (Hold && !Served)
    {
        if (Rec->plain != Plain) { Err = Delta + ": its record says its chain is " + (Rec->plain ? "plain" : "not plain") + ", the nodes say otherwise"; return false; }
        std::vector<delta3::Listed> Ls;
        if (!Rd->flatList(Fm, Ls, Err)) return false;
        auto It = St->begin();
        for (const delta3::Listed &L : Ls)
        {
            if (It == St->end() || It->first != L.path) { Err = Delta + ": the map of its records has " + L.path + (It == St->end() ? ", past the node's last file" : ", where the node's state has " + It->first); return false; }
            const Row &W = It->second;
            if (W.Kind != L.kind) { Err = L.path + ": the records and the node disagree on what it is"; return false; }
            if (W.Kind == 2 && W.Target != L.target) { Err = L.path + ": the records link it to " + L.target + ", the node to " + W.Target; return false; }
            if (W.Kind == 0)
            {
                if (W.Size != L.size) { Err = L.path + ": " + std::to_string(L.size) + " bytes by the records, " + std::to_string(W.Size) + " in the node"; return false; }
                ++R.Files;
                // (a file a node below wrote: found right with that node, when that node was proven here; else now)
                if (W.Owner != Delta && !(OverProven && Whole.count(W.Owner)))
                {
                    const auto Of = filesOf(W.Owner, Err);
                    if (!Of) return false;
                    if (W.I >= Of->Listed.size() || Of->Listed[static_cast<size_t>(W.I)].Path != L.path) { Err = L.path + ": the node that last wrote it does not list it"; return false; }
                    Jobs.push_back({ L.path, Of->Listed[static_cast<size_t>(W.I)].Cid, W.Size, true });
                }
            }
            ++It;
        }
        if (It != St->end()) { Err = Delta + ": the map of its records leaves out " + It->first; return false; }
        if (Rec->plain && Rec->roots != delta3::Roots(Ls)) { Err = Delta + ": the roots its record names are not its files' roots"; return false; }
    }
    else if (Hold)
    {
        // over a composition: the state is what a launch composes (its paths as a mount serves them), and the records
        // must make exactly it. Each file by the CID the composition gives it: an entry of this node's own record
        // names its CID (the node's, or the record's line), and its bytes are hashed against that above; a file a
        // record below makes is made here and hashed against the composition's CID, unless the node below was held
        // to the same file of the same CID here, and this map is folded onto its own
        std::vector<delta3::Listed> Ls;
        if (!Rd->flatList(Fm, Ls, Err)) return false;
        std::map<std::string, const delta3::Listed *> By;
        for (const delta3::Listed &L : Ls)
        {
            std::string P;
            if (!MountPath(L.path, P)) { Err = Delta + ": " + L.path + " is no address"; return false; }
            if (!By.emplace(P, &L).second) { Err = Delta + ": its records make two files a mount serves as " + P; return false; }
        }
        const auto Below = OverProven && Held.count(BaseDelta) && ServedOf.count(BaseDelta) && ServedOf[BaseDelta] ? States.find(BaseDelta) : States.end();
        auto It = St->begin();
        for (const auto &[P, Lp] : By)
        {
            const delta3::Listed &L = *Lp;
            if (It == St->end() || It->first != P) { Err = Delta + ": the map of its records has " + P + (It == St->end() || P < It->first ? ", which a launch of its node does not show" : ", and leaves out " + It->first + ", which a launch of its node shows"); return false; }
            const Row &W = It->second;
            if (W.Kind != L.kind) { Err = P + ": the records and a launch of the node disagree on what it is"; return false; }
            if (W.Kind == 2 && W.Target != L.target) { Err = P + ": the records link it to " + L.target + ", the node to " + W.Target; return false; }
            if (W.Kind == 0)
            {
                if (W.Size != L.size) { Err = P + ": " + std::to_string(L.size) + " bytes by the records, " + std::to_string(W.Size) + " as a launch of the node shows it"; return false; }
                ++R.Files;
                if (const auto Mine = Rec->at.find(L.path); Mine != Rec->at.end())
                {
                    const delta3::Entry &E = Rec->entries[Mine->second];
                    const auto Ln = Me->At.find(L.path);
                    const std::string Made = E.listed ? (Ln == Me->At.end() ? std::string() : Me->Listed[static_cast<size_t>(Ln->second)].Cid) : E.cid;
                    if (Made != W.Cid) { Err = P + ": its record makes " + Made + ", a launch of the node shows " + W.Cid; return false; }
                }
                else
                {
                    const auto Was = Below == States.end() ? St->end() : Below->second->find(P);
                    if (Below == States.end() || Was == Below->second->end() || Was->second.Kind != 0 || Was->second.Cid != W.Cid || Was->second.Size != W.Size)
                        Jobs.push_back({ L.path, W.Cid, W.Size, true });
                }
            }
            ++It;
        }
        if (It != St->end()) { Err = Delta + ": the map of its records leaves out " + It->first + ", which a launch of its node shows"; return false; }
    }
    else R.Files += Me->Listed.size();
    {
        // (deep: each listed file is made a second time, by the walk. A job of its own, so that a large file's two
        // makings run side by side: one after the other on one thread, a 900 MB archive of compressed images, each
        // closed again by its plugin, held a proof to that one thread for twice as long. World of Goo 2, 26 December)
        if (Deep)
            for (size_t K = 0, N0 = Jobs.size(); K < N0; ++K)
                if (Jobs[K].Listed) { Job W = Jobs[K]; W.Walk = true; Jobs.push_back(std::move(W)); }
        // (the largest first: the one that takes longest starts at once, and is not what the others end up waiting for)
        std::vector<size_t> Turn(Jobs.size());
        for (size_t K = 0; K < Turn.size(); ++K) Turn[K] = K;
        std::stable_sort(Turn.begin(), Turn.end(), [&](size_t A, size_t B) { return Jobs[A].Size > Jobs[B].Size; });
        std::vector<std::string> Errs(Jobs.size());
        Parallel::Run<Parallel::NoState>(Jobs.size(), Parallel::Threads(Jobs.size()), [&](Parallel::NoState &, size_t Q) {
            const size_t K = Turn[Q];
            const Job &J = Jobs[K];
            const vgthreads::Working AtWork;                 // (a job's thread is one of the process's: what is idle is to spare)
            std::string OErr;
            if (J.Walk)
            {   // (the walk: only the bytes read followed down the chain, nothing kept)
                const auto W2 = Rd->openByRecord(Delta, J.Path, OErr, Me->Cid);
                if (!W2) { Errs[K] = J.Path + ": the walk does not open it: " + OErr; return; }
                if (W2->size() != J.Size || CidOfSource(*W2) != J.Cid)
                {
                    const std::string Why = Rd->lastReadError(W2.get());
                    Errs[K] = J.Path + ": its bytes through the walk are not " + J.Cid + (Why.empty() ? std::string() : " (" + Why + ")");
                }
                return;
            }
            const auto S = Rd->openFlat(Fm, J.Path, OErr);
            if (!S) { Errs[K] = J.Path + ": " + OErr; return; }
            if (S->size() != J.Size) { Errs[K] = J.Path + ": made " + std::to_string(S->size()) + " bytes, " + std::to_string(J.Size) + " are listed"; return; }
            if (CidOfSource(*S) != J.Cid) { Errs[K] = J.Path + ": its bytes through the map of its records are not " + J.Cid; return; }
        });
        for (size_t K = 0; K < Jobs.size(); ++K)
        {
            if (!Errs[K].empty()) { Err = Errs[K]; return false; }               // (the first in order, whichever thread met it)
            if (Jobs[K].Walk) { ++R.ByRecord; continue; }
            R.Bytes += Jobs[K].Size;
            ++(Jobs[K].Listed ? R.Checked : R.Parts);
        }
    }
    R.StateHeld = Hold;
    if (Hold) Held.insert(Delta);
    else if (Several) R.NotHeld = Me->Away.empty() ? "it takes other than one node whole: no record stands for its state, each node it takes is proven with its own delta"
                                                   : "it takes " + Me->Away + ", which is no node of its folder: no record here stands for its state";
    else if (St) R.NotHeld = "its record holds its own files and names no roots: its state is its parent's composition and these files, which no record of its own stands for";
    // (kept for the nodes over it: the last few maps)
    Whole.insert(Delta);
    Flats[Delta] = Fm;
    { uint64_t Fp = 0, Ff = 0, Fb = 0; Rd->flatSize(Fm, Fp, Ff, Fb); FlatBytes[Delta] = Fb; }
    FlatOrder.erase(std::remove(FlatOrder.begin(), FlatOrder.end(), Delta), FlatOrder.end());
    FlatOrder.push_back(Delta);
    if (OverProven)
    {   // (its parent's was of use: it goes behind the ones that were not, another child of it may come)
        const auto It = std::find(FlatOrder.begin(), FlatOrder.end(), BaseDelta);
        if (It != FlatOrder.end()) { FlatOrder.erase(It); FlatOrder.insert(FlatOrder.end() - 1, BaseDelta); }
    }
    auto Weigh = [&] { uint64_t T = 0; for (const std::string &X : FlatOrder) T += FlatBytes[X]; return T; };
    while (FlatOrder.size() > kFlatsMax || (FlatOrder.size() > kFlatsMin && Weigh() > kFlatsBytes))
    { Flats.erase(FlatOrder.front()); FlatBytes.erase(FlatOrder.front()); FlatOrder.erase(FlatOrder.begin()); }
    if (Out) *Out = R;
    return true;
}

} // namespace Build::D3
