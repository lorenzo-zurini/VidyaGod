#include "plan.h"

#include "cid.h"
#include "delta3.h"
#include "node10.h"
#include "resolve.h"
#include "state.h"
#include "store.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <functional>
#include <cstdlib>
#include <map>
#include <fstream>

// THE NODE of a commit: given whole (a repack: every CID it names must be made), or built from the source: its state
// (every entry by its gen 10 address), what it lists (all of it, or the diff from its parent) and its facts. And what
// the record needs to know of it: the files it lists, the paths it removes, its folders and links.

namespace Build
{

namespace fs = std::filesystem;
using json = nlohmann::json;
using ojson = nlohmann::ordered_json;

namespace {
std::string CidOfBytes(const std::string &Bytes)
{
    size_t At = 0;
    return Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, Bytes.size() - At); std::memcpy(B, Bytes.data() + At, K); At += K; return K; });
}
}

bool MakeNode(const Plan &P, const Prepared &Prep, Source &Src, const BaseOf &Base, const std::string &Package, const std::string &Label,
              Table *Store, const CommitOptions &O, NodeOf *Out, CommitResult &R, std::string *Error)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    std::error_code Ec;
    std::string &Bytes = Out->Bytes;
    if (!O.NodeBytes.empty())
    {
        const ojson Given = Node10::ParseFlat(O.NodeBytes);
        if (Given.is_discarded() || !Node10::Is(Given)) return Fail(Label + ": the node given is not a gen 10 node");
        std::unordered_set<std::string_view> Made;
        for (const Part &X : P.Parts) if (!X.Dropped) Made.insert(X.Cid);
        std::string Unmade;
        std::function<void(const ojson &)> Walk = [&](const ojson &J) {
            if (J.is_array()) { for (const auto &X : J) Walk(X); return; }
            if (!J.is_object() || !Unmade.empty()) return;
            for (auto It = J.begin(); It != J.end(); ++It)
            {
                if (It.key() == "FILES" && It.value().is_object())
                {
                    for (auto F = It.value().begin(); F != It.value().end() && Unmade.empty(); ++F)
                        if (F.value().is_array() && F.value().size() >= 2 && F.value()[1].is_string())
                        {
                            const std::string C = F.value()[1].get<std::string>();
                            if (!Made.count(C) && !Base.Holds(C)) Unmade = F.key() + " (" + C + ")";
                        }
                }
                else if (It.value().is_object() || It.value().is_array()) Walk(It.value());
            }
        };
        Walk(Given);
        if (!Unmade.empty()) return Fail(Label + ": the node names " + Unmade + ", which no storage makes");
        Bytes = O.NodeBytes;
    }
    else
    {
        std::vector<std::pair<std::string, ojson>> Files;
        for (const Entry &X : Prep.E)
        {
            ojson V;
            if (X.S.K == StateEntry::Folder) V = ojson::object();
            else if (X.S.K == StateEntry::Link) V = ojson{ { "LINK", X.S.Target } };
            else { V = ojson::array({ X.H.Size, X.H.Cid }); if (X.S.Exec) V.push_back("755"); }
            Files.emplace_back(EncName(X.S.Path), std::move(V));
        }
        StateRoot Mine{};
        std::string ParentCid;
        if (Store)
        {
            std::vector<std::pair<std::string, ojson>> ByAddr = Files;
            std::sort(ByAddr.begin(), ByAddr.end(), [](const auto &A, const auto &B) { return A.first < B.first; });
            StateBuilder SB(*Store);
            for (const auto &[K, V] : ByAddr) { StateEntry Se; EntryOfValue(K, V, &Se); SB.Add(Se); }
            Mine = SB.Finish();
            R.State = StateId(Mine);
        }
        if (!O.Parent.empty())
        {
            // what the folder changes of its parent, proven to give the folder back; refused over a parent whose state
            // is not certain, or where a launch would lose a file the folder has (DiffFromParent says which and why)
            std::string PErr;
            ojson D;
            if (!DiffFromParent(*Store, O.Parent, Mine, &ParentCid, &D, &PErr)) return Fail("the parent: " + PErr);
            if (ParentCid != std::string(Base.Ix->Node())) return Fail("the parent: " + O.Parent + " is not the node the base was opened for");
            Files.clear();
            for (auto It = D.begin(); It != D.end(); ++It) Files.emplace_back(It.key(), It.value());
        }
        ojson Node;
        Node["LABEL"] = Label;
        if (!ParentCid.empty()) Node["TAKE"] = ojson{ { ParentCid, true } };
        std::stable_sort(Files.begin(), Files.end(), [](const auto &A, const auto &B) {   // convert10's order: by address, case folded
            std::string La = A.first, Lb = B.first;
            std::transform(La.begin(), La.end(), La.begin(), [](unsigned char C) { return std::tolower(C); });
            std::transform(Lb.begin(), Lb.end(), Lb.begin(), [](unsigned char C) { return std::tolower(C); });
            return La < Lb;
        });
        R.Listed = Files.size();
        if (!Files.empty())
        {
            ojson F = ojson::object();
            for (auto &[K, V] : Files) F[K] = std::move(V);
            Node["FILES"] = std::move(F);
        }
        // the facts the source carries (REG, VARS, ENV, DLL, KEEP, EXEC, WHEN), after FILES in the format's field order
        const ojson Facts = Src.Facts();
        for (const char *K : { "REG", "VARS", "ENV", "DLL", "KEEP", "EXEC", "WHEN", "NOTES" })
            if (Facts.contains(K)) Node[K] = Facts[K];
        for (const char *K : { "VARIANT", "COMMENT", "SECTION" })                  // (these sit before FILES: rebuilt in order)
            if (Facts.contains(K)) { ojson N2; N2["LABEL"] = Node["LABEL"]; N2[K] = Facts[K]; for (auto It = Node.begin(); It != Node.end(); ++It) if (It.key() != "LABEL") N2[It.key()] = It.value(); Node = std::move(N2); }
        std::string NestWhy;                                               // (its files a tree, as a node is written)
        if (!Node10::NestNode(Node, NestWhy)) return Fail("the node is not valid gen 10: " + NestWhy);
        if (const std::string Why = Node10::Check(Node); !Why.empty()) return Fail("the node is not valid gen 10: " + Why);
        Bytes = Node10::Canonical(Node);
    }
    Out->Cid = CidOfBytes(Bytes);

    // ---- what it lists, each at its address (Node10::FileAddress): its own FILES, and each WHEN branch's. The node as
    // written (its order: a branch's number is its place).
    const ojson NO = Node10::ParseFlat(Bytes);
    {
        auto Add = [&](const ojson &Fs, int Sub) {
            if (!Fs.is_object()) return;
            for (auto It = Fs.begin(); It != Fs.end(); ++It)
            {
                if (It.value().is_null()) { if (Sub < 0) Out->Gone.push_back(It.key()); continue; }
                if (It.value().is_array() && It.value().size() >= 2 && It.value()[0].is_number_integer() && It.value()[1].is_string())
                    Out->Files.push_back({ Node10::FileAddress(Sub, It.key()), It.value()[1].get<std::string>(), It.value()[0].get<uint64_t>() });
            }
        };
        if (NO.is_object() && NO.contains("FILES")) Add(NO["FILES"], -1);
        if (NO.is_object() && NO.contains("WHEN") && NO["WHEN"].is_object()) { int W = 0; for (auto It = NO["WHEN"].begin(); It != NO["WHEN"].end(); ++It, ++W) if (It.value().is_object() && It.value().contains("FILES")) Add(It.value()["FILES"], W); }
        std::sort(Out->Files.begin(), Out->Files.end(), [](const NodeOf::Listed &A, const NodeOf::Listed &B) { return A.Path < B.Path; });
    }

    // ---- its whole state, when the builder resolves it: no TAKE, or one whole TAKE of the node this commit is over
    // (its parent, whose state is asked of NodeState: kept in the store or worked out from the node files, the same
    // either way, so that what is written never hangs on what an earlier command left in the store). (A node taking
    // several has none: a launch lays its parts over one another.)
    // Its record stands for that state only when its anchor holds every file of it. Over a node whose own record is
    // its whole state that is so by construction. Over one whose record holds its own files only (it takes several:
    // the nodes it takes hold theirs), it is so when each file of the state is one this commit read, or an entry of
    // its base, with the state's very bytes (a file of the base's own that a node it takes after itself covers is at
    // that address with other bytes); as a commit of a folder has them, or of a diff made from a whole listing. A
    // node given as it is, with a few files of its own, is then written as that parent is: its own files, and no
    // claim of a state.
    if (!Store || !NO.is_object()) return true;
    bool Whole = true;
    std::vector<std::string> Takes;
    StateRoot ListBase{};
    bool HaveListBase = false;
    if (NO.contains("TAKE") && NO["TAKE"].is_object())
    {
        for (auto It = NO["TAKE"].begin(); It != NO["TAKE"].end(); ++It) Takes.push_back(It.key());
        if (Takes.size() == 1 && NO["TAKE"].begin().value().is_boolean() && NO["TAKE"].begin().value().get<bool>() && !NO.contains("INTO") && !NO.contains("WHEN")
            && Base.Ix && std::string(Base.Ix->Node()) == Takes[0] && NodeState(*Store, O.Parent, &ListBase)) HaveListBase = true;
        else Whole = false;
    }
    if (!Whole) return true;
    {
        const ojson Fs = NO.contains("FILES") ? NO["FILES"] : ojson::object();
        std::string SErr;
        const StateRoot Listed = ApplyFiles(*Store, HaveListBase ? &ListBase : nullptr, Fs, &SErr);
        if (!SErr.empty()) return Fail(Label + ": its file list: " + SErr);
        if (R.State.empty()) R.State = StateId(Listed);
        bool BaseWhole = true;
        if (HaveListBase)
        {   // (how the parent's record was written is asked of the record, the delta beside the parent's node: one
            // written with its node's whole state names its roots, or says plain)
            const fs::path Pn(O.Parent);
            std::string Stem = Pn.stem().string();
            while (!Stem.empty() && Stem.front() == '.') Stem.erase(0, 1);
            delta3::Reader Hr;
            delta3::Record Hd;
            std::string HErr;
            Hr.head((Pn.parent_path() / ((Stem.empty() ? std::string("unit") : Stem) + ".vgtz")).string(), Hd, HErr);
            BaseWhole = Hd.plain || !Hd.roots.empty();                 // (a head that does not read says neither)
        }
        bool Held = true;
        if (!BaseWhole)
        {
            std::unordered_map<std::string_view, const Part *> Read;
            for (const Part &X : P.Parts) if (X.What == Part::File && !X.Dropped) Read.emplace(X.Addr, &X);
            StateReader(*Store, Listed).ForEach([&](const StateEntry &Se) {
                if (Se.K != StateEntry::File) return true;
                // (the same CID: the same bytes, and so the same size)
                if (const auto Rd = Read.find(Se.Path); Rd != Read.end()) Held = Rd->second->Cid == Se.Cid;
                else
                {
                    const size_t At = Base.Ix->Find(Se.Path);
                    Held = At != Anchor::None && Base.Ix->At(At).Cid == Se.Cid;
                }
                return Held; });
        }
        if (!Held) return true;
        Out->WantState = true;
        StateReader(*Store, Listed).ForEach([&](const StateEntry &Se) {
            Out->State.push_back({ Se.Path, Se.K == StateEntry::Link ? Se.Target : std::string(), static_cast<uint8_t>(Se.K == StateEntry::File ? 0 : Se.K == StateEntry::Folder ? 1 : 2), Se.K == StateEntry::File ? Se.Size : 0 });
            return true; });
    }
    // (plain: the node and every node it takes hold nothing but LABEL, TAKE and FILES; its records then stand for its chain)
    bool Plain = true;
    for (auto It = NO.begin(); It != NO.end(); ++It) if (It.key() != "LABEL" && It.key() != "TAKE" && It.key() != "FILES") Plain = false;
    if (Plain) for (const std::string &T : Takes)
    {   // (the store remembers it; a store that lost it, a build cut short before its last run was written, is no
        // answer: the taken node's own delta says it in its record's head)
        std::string F;
        if (Store->Get(KeyOf(KindNode, PackageKey(Package, "plain3", T)), &F)) { if (F != "1") Plain = false; continue; }
        delta3::Reader Hr;
        delta3::Record Hd;
        std::string HErr;
        const std::string Td = Hr.storageOf(Package, T, HErr);
        if (Td.empty() || !Hr.head(Td, Hd, HErr) || !Hd.plain) Plain = false;
        else Store->Put(KeyOf(KindNode, PackageKey(Package, "plain3", T)), "1");
    }
    Out->Plain = Plain;
    return true;
}


// The node as it is written to the package: the node MakeNode made (its files; no member) with, under each container
// the commit opened, the members the record's walk found (USER 31 December 2026: "the members describe the state so
// they should be in the node"). The list is in address order, so each container's members are one stretch of it, and
// they are written from the list to the node's file as they are read: neither is ever held whole.
bool FinishNode(NodeOf *Node, const std::string &Members, const std::string &Work, std::string *Error)
{
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    ojson Tree;
    std::string Err;
    if (!Node10::Read(Node->Bytes, &Tree, nullptr, Err)) return Fail("the node does not read: " + Err);
    if (!Node10::NestNode(Tree, Err)) return Fail("the node: " + Err);
    // ---- each container's stretch of the list, by its contents' address ("<file>#<ENC>")
    struct Run { uint64_t At = 0, End = 0; bool Used = false; };
    std::map<std::string, Run> Runs;
    {
        std::ifstream In(Members, std::ios::binary);
        if (!In) return Fail(Members + ": cannot be read back");
        std::string L, Cur;
        Run *R = nullptr;
        uint64_t Pos = 0;
        while (std::getline(In, L))
        {
            const size_t H = L.find('#');
            const size_t C = H == std::string::npos ? H : L.find(':', H);
            if (C == std::string::npos || L.find('\t') < C) return Fail("the list of members holds a line that is none: " + L.substr(0, 200));
            if (!R || Cur.size() != C || L.compare(0, C, Cur) != 0)
            {
                Cur = L.substr(0, C);
                const auto [It, New] = Runs.try_emplace(Cur);
                if (!New) return Fail(Cur + ": its members are not together in the record's order");
                R = &It->second;
                R->At = Pos;
            }
            Pos += L.size() + 1;
            R->End = Pos;
        }
    }
    for (const auto &[A, R] : Runs) if (!Node10::AddContents(Tree, A, Err)) return Fail("the node: " + Err);
    // ---- written
    const std::string Path = Work + "/node.json";
    {
        std::ofstream Out(Path, std::ios::binary | std::ios::trunc);
        std::ifstream In(Members, std::ios::binary);
        if (!Out || !In) return Fail(Path + ": cannot be written");
        struct From : Node10::ContentsSource
        {
            std::map<std::string, Run> &Runs;
            std::ifstream &In;
            const std::string &Members;
            From(std::map<std::string, Run> &R, std::ifstream &I, const std::string &M) : Runs(R), In(I), Members(M) {}
            std::vector<std::string> Of(const std::string &File) override
            {
                std::vector<std::string> Encs;
                for (auto It = Runs.lower_bound(File + "#"); It != Runs.end() && It->first.size() > File.size() && It->first.compare(0, File.size(), File) == 0 && It->first[File.size()] == '#'; ++It)
                    Encs.push_back(It->first.substr(File.size() + 1));
                return Encs;
            }
            bool Write(const std::string &Address, std::ostream &O, std::string &E) override
            {
                const auto It = Runs.find(Address);
                if (It == Runs.end()) { E = Address + ": the node lists contents the commit did not make"; return false; }
                It->second.Used = true;
                In.clear();
                In.seekg(static_cast<std::streamoff>(It->second.At));
                Node10::MemberTree T(O);
                std::string L;
                for (uint64_t Pos = It->second.At; Pos < It->second.End; Pos += L.size() + 1)
                {
                    if (!std::getline(In, L)) { E = Members + ": cut short"; return false; }
                    const size_t T1 = L.find('\t'), T2 = T1 == std::string::npos ? T1 : L.find('\t', T1 + 1);
                    if (T1 == std::string::npos || T1 <= Address.size()) { E = "the list of members holds a line that is none"; return false; }
                    const std::string Member = L.substr(Address.size() + 1, T1 - Address.size() - 1);
                    std::string Why;
                    const bool Ok = T2 == std::string::npos ? T.Add(Member, true, 0, std::string(), Why)
                                                            : T.Add(Member, false, std::strtoull(L.c_str() + T1 + 1, nullptr, 10), L.substr(T2 + 1), Why);
                    if (!Ok) { E = Address + ": " + Why; return false; }
                }
                T.Finish();
                return true;
            }
        } Contents(Runs, In, Members);
        if (!Node10::Write(Out, Tree, &Contents, Err)) return Fail("the node: " + Err);
        Out.flush();
        if (!Out) return Fail(Path + ": the disk is full or failing");
    }
    for (const auto &[A, R] : Runs) if (!R.Used) return Fail(A + ": the commit made its members, and the node has no place for them");
    // ---- its CID: of the file's bytes, read once more
    {
        std::ifstream In(Path, std::ios::binary);
        if (!In) return Fail(Path + ": cannot be read back");
        Node->Cid = Cid::OfContent([&](char *B, size_t N) { In.read(B, static_cast<std::streamsize>(N)); return static_cast<size_t>(In.gcount()); });
    }
    if (Node->Cid.empty()) return Fail(Path + ": no CID could be taken of it");
    Node->File = Path;
    Node->Bytes.clear();
    return true;
}

} // namespace Build
