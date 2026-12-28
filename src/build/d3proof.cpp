#include "d3proof.h"
#include "parallel.h"
#include "vgthreads.h"

#include "cid.h"
#include "delta3.h"
#include "fold.h"
#include "treelayer.h"
#include "node10.h"
#include "nodegraph.h"
#include "nodelower.h"

#include <nlohmann/json.hpp>

#include <algorithm>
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
    const nlohmann::ordered_json J = nlohmann::ordered_json::parse(Bytes, nullptr, false);   // (in its written order: a WHEN branch's number is its place)
    if (Bytes.empty() || !J.is_object()) { Err = NodeFile + ": the node of " + Delta + " does not read"; return nullptr; }
    auto N = std::make_shared<NodeFiles>();
    N->Cid = CidOfBytes(Bytes);
    N->File = NodeFile;
    if (J.contains("TAKE") && J["TAKE"].is_object()) for (auto It = J["TAKE"].begin(); It != J["TAKE"].end(); ++It) N->Takes.emplace_back(It.key(), It.value().is_boolean() && It.value().get<bool>() && It.key().find('/') == std::string::npos);   // (a part of a node, "<CID>/FILES/<folder>", is not the node taken whole)
    // (a node of another package taken whole: nothing of it is in this folder, so this node's delta is over nothing and
    // no map of this folder stands for its state, as for a node that takes several. Wipeout XL, Silent Hill 3)
    for (auto &[Tc, Whole] : N->Takes)
        if (Whole && !NodeHere(D.parent_path().string(), Tc)) Whole = false;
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
    if (J.contains("FILES") && J["FILES"].is_object()) for (auto It = J["FILES"].begin(); It != J["FILES"].end(); ++It) N->Own.emplace_back(It.key(), It.value());
    N->OnlyFiles = true;
    for (auto It = J.begin(); It != J.end(); ++It) if (It.key() != "LABEL" && It.key() != "TAKE" && It.key() != "FILES") N->OnlyFiles = false;
    Nodes[Delta] = N;
    NodeOrder.push_back(Delta);
    while (NodeOrder.size() > kNodesKeep) { Nodes.erase(NodeOrder.front()); NodeOrder.erase(NodeOrder.begin()); }   // (whoever reads one holds it)
    return N;
}

// The state of a node that takes other than one node whole, as a launch composes it, from the folder's node files alone.
// The nodes it reaches are read as the engine's reader lowers them and folded by the engine; then each list of files
// is laid where the launch mounts it, without what the mount hides, over the lists before it (a later layer of a mount
// covers an earlier one), and each removal takes its path and what is under it, in the fold's order. Paths are as a
// mount serves them. Null with WhyNot for what a launch decides, or what cannot be said with certainty.
//
// A REMOVAL IS CERTAIN ONLY WHERE EVERY WAY A LAUNCH MAKES IT GIVES THE SAME FILES. A launch does not make it in its
// turn: where a map stands for a chain (Composer::MapLayers: a chain of single nodes holding files only, reached one
// way), the chain's removals stay inside the map and never reach a file another node gave; where the chain is laid node
// by node, each removal is made after the whole mount (FileEdits::ProcessFileEdits, NodeLower::LowerPlan) and takes the
// path whoever gave it, a node laid later too. Which of the two a launch does depends on the storage on the machine
// and on what else the launch composes. So a composition is worked out only when no removal of it meets a file given
// (a) by any node after it, or (b) before it by a node outside the removing node's own chain (the nodes it reaches).
// Then the removed path is gone in every case. Otherwise it is said, and nothing is guessed.
std::shared_ptr<const Prover::StateMap> Prover::composedOf(const NodeFiles &N, std::string &WhyNot, std::shared_ptr<const PathSet> *Removed)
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
    std::map<size_t, OJ> Mounts;                                              // what the launch mounts of each list, by its place in the fold
    for (auto &[K, Op] : NodeLower::ContentOps(P)) Mounts.emplace(K, std::move(Op));
    ++Composed;
    auto S = std::make_shared<StateMap>();
    std::string Cur;                                                          // the node whose file is held
    OJ J;
    std::vector<std::string> Roots;
    std::set<std::string> Nulls;                                              // the paths it lists as null, as its lowered layers name them
    // (for the rule above: who gave each path, ever; what was removed, and by whom; the nodes each node reaches)
    std::map<std::string, std::vector<const Taken *>> Gave;
    std::map<std::string, const Taken *> RemovedBy;
    std::map<std::string, std::set<std::string>> ReachMemo;
    auto Reaches = [&](const std::string &From) -> const std::set<std::string> & {
        auto M = ReachMemo.find(From);
        if (M != ReachMemo.end()) return M->second;
        std::set<std::string> &R = ReachMemo[From];
        std::vector<std::string> Go{ From };
        while (!Go.empty())
        {
            const std::string C = Go.back();
            Go.pop_back();
            if (!R.insert(C).second) continue;
            if (const auto X = Ns.find(C); X != Ns.end())
                for (const OJ &L : X->second.Lowered["LAYERS"]) if (Fold::TypeOf(L) == "NODE") Go.push_back(L["NODE"].get<std::string>());
        }
        return R;
    };
    const std::string NotCertain = ": what a launch shows there depends on whether a map stands for a chain or its nodes are laid one by one (a removal is made after the mount, or stays inside the map)";
    for (size_t K = 0; K < P.Seq.size(); ++K)
    {
        const Fold::Item &It = P.Seq[K];
        const auto Nd = Ns.find(It.From);
        if (Nd == Ns.end()) return No("the fold names a node that was not read (" + It.From + ")");
        const Taken &T = Nd->second;
        if (It.From != Cur)
        {
            Cur = It.From;
            J = OJ::parse(ReadFile(T.File), nullptr, false);
            if (!J.is_object()) return No(T.Name + " no longer reads");
            Roots = Node10::Roots(J, -1);
            Nulls.clear();
            if (J.contains("FILES") && J["FILES"].is_object())
                for (auto F = J["FILES"].begin(); F != J["FILES"].end(); ++F)
                    if (F.value().is_null() && F.key().find('#') == std::string::npos) { std::string U; if (Node10::Unescape(F.key(), U)) Nulls.insert(U); }
        }
        if (It.Kind == "EDIT")
        {
            // a removal: the EDIT a null lowers to, or an edit of a file its node lists as null, which a launch writes
            // whole (bytes no node lists, so no file of the state, as down a chain). Any other edit changes a file
            // the state holds at launch, and is no entry
            const std::string Written = T.Lowered["LAYERS"][static_cast<size_t>(It.At)].value("TARGET", std::string());
            if (!(Written.rfind("FILES/", 0) == 0 && Nulls.count(Written.substr(6))))
            {   // (an edit of a file the node does not list as null. One whose op is Delete removes its file at launch
                // all the same, and no node says the file is gone: not a state to be sure of)
                for (const OJ &Op : It.Ops)
                    if (Op.is_object() && Op.value("MODE", std::string()) == "Delete")
                        return No(T.Name + " removes " + It.Target + " by an edit (a key with '#' whose op is Delete), not by listing it as null");
                continue;
            }
            if (It.Target.find("%%") != std::string::npos) return No(T.Name + " removes a path with a percent sign in it (" + It.Target + ")");
            if (It.From != N.Cid)
            {   // (b) a file given before it by a node outside its own chain (the node being composed reaches every node)
                const std::set<std::string> &Mine = Reaches(It.From);
                auto Outside = [&](const std::map<std::string, std::vector<const Taken *>>::const_iterator &G) -> const Taken * {
                    for (const Taken *By : G->second) if (!Mine.count(By->Lowered["GEN10"].value("CID", std::string()))) return By;
                    return nullptr; };
                // (the path itself, then what is under it: "a/…" does not follow "a" at once, "a-x" and "a.txt" lie between)
                auto G = Gave.find(It.Target);
                const Taken *By = G == Gave.end() ? nullptr : Outside(G);
                for (G = Gave.lower_bound(It.Target + "/"); !By && G != Gave.end() && G->first.compare(0, It.Target.size() + 1, It.Target + "/") == 0; ++G) By = Outside(G);
                if (By) return No(T.Name + " removes " + It.Target + ", which " + By->Name + ", a node that is not of its chain, gives before it" + NotCertain);
            }
            RemovedBy.emplace(It.Target, &T);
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
        std::vector<std::string> Hide;
        if (M->second.contains("HIDE") && M->second["HIDE"].is_array()) for (const auto &H : M->second["HIDE"]) if (H.is_string()) Hide.push_back(H.get<std::string>());
        if (At.find("%%") != std::string::npos || std::any_of(Hide.begin(), Hide.end(), [](const std::string &H) { return H.find("%%") != std::string::npos; }))
            return No(T.Name + " is mounted at, or hides, a path with a percent sign in it");
        const int64_t Part = It.Files.value("PART", int64_t(0));
        if (It.Files.value("SUB", int64_t(-1)) != -1 || Part < 0 || static_cast<size_t>(Part) >= Roots.size()) return No("the fold names a list " + T.Name + " does not have");
        for (auto F = J["FILES"].begin(); F != J["FILES"].end(); ++F)
        {
            if (F.value().is_null() || F.key().find('#') != std::string::npos) continue;
            std::string Root, Rel;
            if (!Node10::ServedPath(F.key(), Root, Rel) || Root != Roots[static_cast<size_t>(Part)]) continue;   // (another list's)
            const std::string Path = At.empty() ? Rel : At + "/" + Rel;
            const bool Hidden = std::any_of(Hide.begin(), Hide.end(), [&](const std::string &H) { return Path == H || Path.compare(0, H.size() + 1, H + "/") == 0; });
            if (!It.View.is_null())
            {   // (the fold's own word on the address: it leaves out in any case of the letters, the mount hides by the name as written)
                std::string U;
                Node10::Unescape(F.key(), U);
                if (Fold::ThroughView(It.View, "FILES/" + U).has_value() == Hidden)
                    return No(T.Name + ": " + Path + " is left out (false) for the fold and not for the mount, or the reverse (another case of its letters)");
            }
            if (Hidden) continue;
            if (!RemovedBy.empty())
            {   // (a) a path given after a removal of it, or of a folder it is in
                for (size_t Cut = Path.find('/'); ; Cut = Path.find('/', Cut + 1))
                {
                    const auto Rm = RemovedBy.find(Cut == std::string::npos ? Path : Path.substr(0, Cut));
                    if (Rm != RemovedBy.end()) return No(T.Name + " gives " + Path + " after " + Rm->second->Name + " removes " + Rm->first + NotCertain);
                    if (Cut == std::string::npos) break;
                }
            }
            { auto &By = Gave[Path]; if (By.empty() || By.back() != &T) By.push_back(&T); }
            const OJ &V = F.value();
            Row R;
            if (V.is_array() && V.size() >= 2 && V[0].is_number_integer() && V[1].is_string()) { R.Kind = 0; R.Size = V[0].get<uint64_t>(); R.Cid = V[1].get<std::string>(); }
            else if (V.is_object() && V.contains("LINK") && V["LINK"].is_string()) { R.Kind = 2; R.Target = V["LINK"].get<std::string>(); }
            else if (V.is_object()) R.Kind = 1;
            else return No(T.Name + ": " + F.key() + " is neither a file, a folder nor a link");
            (*S)[Path] = std::move(R);
        }
    }
    {   // (what it removed: a node of the chain over it must not give one of these again, stateOf)
        auto Gone = std::make_shared<PathSet>();
        for (const auto &[Path, By] : RemovedBy) Gone->insert(Path);
        *Removed = Gone;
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
    std::shared_ptr<const PathSet> Gone;                                      // (over a composition: the paths removed so far)
    bool Served = false;
    Plain = true;
    auto Keep = [&](const std::string &D, const std::shared_ptr<const StateMap> &S) {
        PlainOf[D] = Plain; ServedOf[D] = Served;
        if (Served) GoneOf[D] = Gone;
        States[D] = S;
        StateOrder.push_back(D);
        while (StateOrder.size() > kStatesKeep) { States.erase(StateOrder.front()); PlainOf.erase(StateOrder.front()); ServedOf.erase(StateOrder.front()); GoneOf.erase(StateOrder.front()); StateOrder.erase(StateOrder.begin()); }
    };
    for (std::string At = Delta;;)
    {
        const auto N = filesOf(At, Err);
        if (!N) return nullptr;
        if (const auto It = States.find(At); It != States.end())
        {   // (known, with whether its chain is plain: nothing below it is read again)
            Plain = PlainOf[At]; Served = ServedOf[At];
            if (Served) Gone = GoneOf[At];
            if (Chain.empty()) return It->second;
            Base = It->second;
            break;
        }
        if (!N->Takes.empty() && (N->Takes.size() != 1 || !N->Takes[0].second))
        {   // it takes other than one node whole: composed as a launch composes it. No record stands for that state
            std::string Why;
            const auto Cs = composedOf(*N, Why, &Gone);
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
        if (Served)
        {   // a chain over a composition is laid node by node by every launch (no record of it says plain, so no map
            // stands for it), and each of its removals is made after the whole mount: a path one of its nodes gives
            // at or under a path removed below it, or by itself, would be lost at launch, whatever the records
            // hold (composedOf, the rule above). Said, not held.
            auto Now = std::make_shared<PathSet>(Gone ? *Gone : PathSet());
            for (const auto &[Address, V] : N.Own)
                if (V.is_null() && Address.find('#') == std::string::npos) { std::string Key; if (MountPath(Address, Key)) Now->insert(Key); }
            Gone = Now;
            if (!Gone->empty())
                for (const auto &[Address, V] : N.Own)
                {
                    std::string Key;
                    if (V.is_null() || Address.find('#') != std::string::npos || !MountPath(Address, Key)) continue;
                    for (size_t Cut = Key.find('/'); ; Cut = Key.find('/', Cut + 1))
                    {
                        const std::string Upto = Cut == std::string::npos ? Key : Key.substr(0, Cut);
                        if (Gone->count(Upto))
                        {
                            if (WhyNot) *WhyNot = fs::path(N.File).filename().string() + " gives " + Key + ", and it or a node below it removes " + Upto + ": its chain is over a node that takes other than one node whole, "
                                                  "so a launch lays it node by node and makes that removal after its mount, losing the file";
                            return nullptr;
                        }
                        if (Cut == std::string::npos) break;
                    }
                }
        }
        for (const auto &[Address, V] : N.Own)
        {
            if (Address.find('#') != std::string::npos) continue;   // (an edit, applied at launch: no entry of the state)
            std::string Key = Address;
            if (Served && !MountPath(Address, Key)) { Err = Chain[K].Delta + ": " + Address + " is no address"; return nullptr; }
            if (V.is_null())
            {   // gone: the path, and everything under it
                S->erase(Key);
                for (auto It = S->lower_bound(Key + "/"); It != S->end() && It->first.compare(0, Key.size() + 1, Key + "/") == 0;) It = S->erase(It);
                continue;
            }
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
    const fs::path NP(NodeFile);
    std::string Stem = NP.stem().string();
    while (!Stem.empty() && Stem.front() == '.') Stem.erase(0, 1);
    const std::string Delta = (NP.parent_path() / ((Stem.empty() ? std::string("unit") : Stem) + ".vgtz")).string();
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
    std::string Stem = NP.stem().string();
    while (!Stem.empty() && Stem.front() == '.') Stem.erase(0, 1);
    const std::string Delta = (NP.parent_path() / ((Stem.empty() ? std::string("unit") : Stem) + ".vgtz")).string();
    const auto Me = filesOf(Delta, Err);
    if (!Me) return false;
    Result R;
    // closed: the record is this node's, over a node it TAKEs (or over a file, or nothing)
    const auto Rec = Rd->record(Delta, Err);
    if (!Rec) return false;
    if (Rec->node != Me->Cid) { Err = Delta + ": its record is of node " + Rec->node + ", not " + Me->Cid; return false; }
    if (Rec->base == 'n' && std::none_of(Me->Takes.begin(), Me->Takes.end(), [&](const auto &T) { return T.first == Rec->baseCid; })) { Err = Delta + ": its base " + Rec->baseCid + " is not a node its node takes"; return false; }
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
    for (const delta3::Entry &E : Rec->entries)
        if (E.kind == 0 && !E.listed) Jobs.push_back({ E.path, E.cid, E.size, false });
    // the node's state, worked out again from the node files; the map's listing must be exactly it
    bool Plain = false;
    std::string WhyNot;
    const auto St = stateOf(Delta, Err, Plain, &WhyNot);
    if (!Err.empty()) return false;
    if (!St) R.NotProven = WhyNot.empty() ? std::string("its state is not worked out") : WhyNot;
    // (a node that takes other than one node whole: its state is a composition, and no record stands for it. A node
    // over such a one: its record stands for its whole state when it was written with it, which is when it names its
    // roots, or holds no file at all; one that lists a few files of its own over that parent is written as its parent
    // is, its own files, and is no claim)
    const bool Several = !Me->Takes.empty() && (Me->Takes.size() != 1 || !Me->Takes[0].second);
    const bool Served = St && ServedOf[Delta];
    if (Rec->plain && (!St || Served)) { Err = Delta + ": its record says its chain is plain, but its node's state is not its files over one node"; return false; }
    bool Hold = St && !Several;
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
    else if (St) R.NotHeld = Several ? "it takes other than one node whole: no record stands for its state, each node it takes is proven with its own delta"
                                      : "its record holds its own files and names no roots: its state is its parent's composition and these files, which no record of its own stands for";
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
