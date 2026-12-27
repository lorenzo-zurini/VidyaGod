#include "resolve.h"
#include "cid.h"
#include "node10.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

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

StateRoot ApplyFiles(Table &Store, const StateRoot *Base, const json &Files, std::string *Error)
{
    std::vector<std::pair<std::string, const json *>> Ed;
    // (a key with a '#' is an edit, its value the op: the engine applies it at launch over the file the state holds. It
    // names no bytes of its own, so the state, and the storage made from it, leave it out)
    if (Files.is_object()) for (auto It = Files.begin(); It != Files.end(); ++It) if (It.key().find('#') == std::string::npos) Ed.emplace_back(It.key(), &It.value());
    std::sort(Ed.begin(), Ed.end(), [](const auto &A, const auto &B) { return A.first < B.first; });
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
        std::vector<std::string> Gone;
        for (const auto &[P, V] : Ed) if (V->is_null()) Gone.push_back(P + "/");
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
    if (Store.Get(KeyOf(KindNode, "node:" + C), &P) && fs::exists(P)) return P;
    std::error_code Ec;
    for (const auto &E : fs::directory_iterator(Folder, Ec))
        if (E.path().extension() == ".json" && CidOfBytes(ReadAll(E.path().string())) == C) return E.path().string();
    return std::string();
}

bool Resolve(Table &Store, const std::string &Path, StateRoot *Out, std::string *Error, int Depth)
{
    if (Depth > 4096) { if (Error) *Error = "a TAKE chain deeper than 4096 (or a ring)"; return false; }
    const std::string Bytes = ReadAll(Path);
    const std::string Me = CidOfBytes(Bytes);
    std::string Known;
    if (Store.Get(KeyOf(KindNode, "nodestate:" + Me), &Known) && ParseStateId(Known, Out)) return true;
    const json J = json::parse(Bytes, nullptr, false);
    if (!Node10::Is(J) || !Node10::Check(J).empty()) { if (Error) *Error = Path + ": not a well-formed gen 10 node"; return false; }
    for (const char *K : { "INTO", "WHEN" })
        if (J.contains(K)) { if (Error) *Error = Path + ": " + K + " is not resolved by the builder yet"; return false; }
    StateRoot Base{};
    bool HaveBase = false;
    if (J.contains("TAKE"))
    {
        const json &T = J["TAKE"];
        if (T.size() != 1 || !T.begin().value().is_boolean() || !T.begin().value().get<bool>() || T.begin().key().find('/') != std::string::npos)
        { if (Error) *Error = Path + ": only one whole TAKE of a node is resolved by the builder yet"; return false; }
        const std::string Parent = NodeFileOf(Store, fs::path(Path).parent_path().string(), T.begin().key());
        if (Parent.empty()) { if (Error) *Error = Path + ": the node it takes (" + T.begin().key() + ") is not in its folder"; return false; }
        if (!Resolve(Store, Parent, &Base, Error, Depth + 1)) return false;
        HaveBase = true;
    }
    std::string Err;
    *Out = ApplyFiles(Store, HaveBase ? &Base : nullptr, J.contains("FILES") ? J["FILES"] : json::object(), &Err);
    if (!Err.empty()) { if (Error) *Error = Path + ": " + Err; return false; }
    Store.Put(KeyOf(KindNode, "nodestate:" + Me), StateId(*Out));
    Store.Put(KeyOf(KindNode, "node:" + Me), fs::absolute(Path).string());
    return true;
}

} // namespace

bool NodeState(Table &Store, const std::string &NodePath, StateRoot *Out, std::string *Error)
{
    return Resolve(Store, NodePath, Out, Error, 0);
}

} // namespace Build
