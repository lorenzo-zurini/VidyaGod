#include "d3proof.h"
#include "parallel.h"
#include "vgthreads.h"

#include "cid.h"
#include "delta3.h"
#include "treelayer.h"
#include "node10.h"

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
}

// A node as its file says it: what it takes, what it lists (each at its address, in address order: entry i of its delta
// is its i-th listed file), and its own FILES as written (the changes its state makes to its parent's)
struct Prover::NodeFiles
{
    std::string Cid;                                                          // the node's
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

// A node's state, from the node files alone: its parent's (the one node it takes whole), with its own FILES applied.
// Null for a node whose state is not that (it takes several, or under a condition): no map can stand for it.
// Plain: the node and every node below it hold nothing but LABEL, TAKE and FILES.
std::shared_ptr<const Prover::State> Prover::stateOf(const std::string &Delta, std::string &Err, bool &Plain)
{
    struct Step { std::string Delta; std::shared_ptr<NodeFiles> N; };
    std::vector<Step> Chain;
    std::shared_ptr<const State> Base;
    Plain = true;
    for (std::string At = Delta;;)
    {
        const auto N = filesOf(At, Err);
        if (!N) return nullptr;
        if (const auto It = States.find(At); It != States.end())
        {   // (known, with whether its chain is plain: nothing below it is read again)
            Plain = PlainOf[At];
            if (Chain.empty()) return It->second;
            Base = It->second;
            break;
        }
        Chain.push_back({ At, N });
        if (N->Takes.empty()) { Base = std::make_shared<const State>(); break; }
        if (N->Takes.size() != 1 || !N->Takes[0].second) return nullptr;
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
    std::shared_ptr<const State> Cur = Base;
    for (size_t K = Chain.size(); K-- > 0;)
    {
        auto S = std::make_shared<State>(*Cur);
        const NodeFiles &N = *Chain[K].N;
        for (const auto &[Key, V] : N.Own)
        {
            if (Key.find('#') != std::string::npos) continue;   // (an edit, applied at launch: no entry of the state)
            if (V.is_null())
            {   // gone: the path, and everything under it
                S->erase(Key);
                for (auto It = S->lower_bound(Key + "/"); It != S->end() && It->first.compare(0, Key.size() + 1, Key + "/") == 0;) It = S->erase(It);
                continue;
            }
            Row R;
            if (V.is_array() && V.size() >= 2 && V[0].is_number_integer() && V[1].is_string())
            {
                const auto At2 = N.At.find(Key);
                if (At2 == N.At.end()) { Err = Chain[K].Delta + ": " + Key + " is listed without a number"; return nullptr; }
                R.Kind = 0; R.Size = V[0].get<uint64_t>(); R.Owner = Chain[K].Delta; R.I = At2->second;
            }
            else if (V.is_object() && V.contains("LINK") && V["LINK"].is_string()) { R.Kind = 2; R.Target = V["LINK"].get<std::string>(); }
            else if (V.is_object()) R.Kind = 1;
            else { Err = Chain[K].Delta + ": " + Key + " is neither a file, a folder, a link nor a removal"; return nullptr; }
            (*S)[Key] = std::move(R);
        }
        Cur = S;
        Plain = Plain && N.OnlyFiles;
        PlainOf[Chain[K].Delta] = Plain;
        States[Chain[K].Delta] = Cur;
        StateOrder.push_back(Chain[K].Delta);
        while (StateOrder.size() > kStatesKeep) { States.erase(StateOrder.front()); PlainOf.erase(StateOrder.front()); StateOrder.erase(StateOrder.begin()); }
    }
    return Cur;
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
    const auto St = stateOf(Delta, Err, Plain);
    if (!Err.empty()) return false;
    if (Rec->plain && !St) { Err = Delta + ": its record says its chain is plain, but its node's state is not its files over one node"; return false; }
    if (St)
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
