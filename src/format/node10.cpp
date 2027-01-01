#include "node10.h"

#include <algorithm>
#include <map>
#include <set>
#include <vector>

using nlohmann::ordered_json;

namespace Node10
{
namespace
{

//The fields of a node, in the order they must come (25.1)
const std::vector<std::string> &Fields()
{
    static const std::vector<std::string> F = { "LABEL", "VARIANT", "COMMENT", "SECTION", "INTO", "RECOMMENDED", "TAKE",
                                                "FILES", "REG", "VARS", "ENV", "DLL", "KEEP", "EXEC", "WHEN", "NOTES" };
    return F;
}
//What a WHEN subtree may hold, in order (25.5)
const std::vector<std::string> &Branches()
{
    static const std::vector<std::string> B = { "TAKE", "FILES", "REG", "VARS", "ENV", "DLL", "KEEP", "EXEC" };
    return B;
}

bool InOrder(const ordered_json &J, const std::vector<std::string> &Order, std::string &Why, const std::string &Where)
{
    size_t At = 0;
    for (const auto &[K, V] : J.items())
    {
        size_t I = 0;
        while (I < Order.size() && Order[I] != K) ++I;
        if (I == Order.size()) { Why = Where + "unknown field '" + K + "'"; return false; }
        if (I < At) { Why = Where + "'" + K + "' comes after '" + Order[At] + "' (fields come in the order 25.1 gives)"; return false; }
        At = I;
    }
    return true;
}

bool IsVarChar(char C) { return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z') || (C >= '0' && C <= '9') || C == '_'; }

//Length of a %name% or %name:format% variable starting at I (0: none there)
size_t VarAt(const std::string &S, size_t I)
{
    if (S[I] != '%') return 0;
    //a name starts with a letter or '_': every escape (%23 %25 %2F %3A) starts with a digit, so the two never meet
    if (I + 1 >= S.size() || (S[I + 1] >= '0' && S[I + 1] <= '9')) return 0;
    size_t J = I + 1;
    while (J < S.size() && IsVarChar(S[J])) ++J;
    if (J == I + 1 || J >= S.size()) return 0;
    if (S[J] == ':')
    {
        const size_t F = ++J;
        while (J < S.size() && IsVarChar(S[J])) ++J;
        if (J == F || J >= S.size()) return 0;
    }
    return S[J] == '%' ? J - I + 1 : 0;
}

bool HasVar(const std::string &S) { for (size_t I = 0; I < S.size(); ++I) if (VarAt(S, I)) return true; return false; }

//A FILES path: no leading or trailing '/', no empty, "." or ".." component, no '\\' or control byte
std::string PathFault(const std::string &P)
{
    if (P.empty()) return "an empty path";
    if (P.front() == '/') return "a path starts with '/' (it is %Anchor%/… or relative to where the node is placed)";
    if (P.back() == '/') return "a path ends with '/'";
    for (size_t A = 0, B; A <= P.size(); A = B + 1)
    {
        B = P.find('/', A);
        if (B == std::string::npos) B = P.size();
        const std::string C = P.substr(A, B - A);
        if (C.empty() || C == "." || C == "..") return "a path with an empty, '.' or '..' part";
    }
    for (unsigned char C : P) if (C < 0x20 || C == '\\') return "a path with a control byte or a backslash";
    for (size_t I = 0; I < P.size(); ++I)                               // ':' is written %3A, but inside a variable's format
    {
        if (const size_t V = VarAt(P, I)) { I += V - 1; continue; }
        if (P[I] == ':') return "a ':' in a name is written %3A";
    }
    return std::string();
}

bool IsFileValue(const ordered_json &V)
{
    if (!V.is_array() || V.size() < 2 || V.size() > 3) return false;
    if (!V[0].is_number_unsigned() || !V[1].is_string() || V[1].get<std::string>().empty()) return false;
    if (V.size() == 3)
    {
        if (!V[2].is_string() || V[2].get<std::string>().empty() || V[2].get<std::string>().size() > 4) return false;
        for (char C : V[2].get<std::string>()) if (C < '0' || C > '7') return false;
    }
    return true;
}

//A container's contents (25.3): members [size, CID], folders of members, inner containers' contents, null
std::string CheckMembers(const ordered_json &T, const std::string &At)
{
    std::string Last;                                                  // (in the order of their addresses, each once: 25.3)
    for (const auto &[K, V] : T.items())
    {
        if (const std::string Why = MemberKeyFault(K); !Why.empty()) return "'" + At + "': '" + K + "': " + Why;
        const bool Inner = K.find('#') != std::string::npos;
        const bool Slash = !Inner && K.size() > 1 && K.back() == '/';
        const std::string Name = Slash ? K.substr(0, K.size() - 1) : K;
        if (Slash && !V.is_object()) return "'" + At + "': '" + K + "': a key that ends in '/' is a folder of members";
        // (a folder's key ends in '/' exactly when a member of its name is beside it: no two keys are the same)
        if (Slash && !(T.contains(Name) && !T[Name].is_object())) return "'" + At + "': '" + K + "': a folder of members is written \"<name>/\" only beside a member of its name";
        const std::string Sorts = V.is_object() ? Name + (Inner ? ':' : '/') : K;
        if (!Last.empty() && !(Last < Sorts)) return "'" + At + "': '" + K + "': a container's members are written in the order of their addresses, each once";
        Last = Sorts;
        if (V.is_object()) { if (const std::string Why = CheckMembers(V, At + (At.back() != ':' ? "/" : "") + Name + (Inner ? ":" : "")); !Why.empty()) return Why; continue; }
        if (Inner) return "'" + At + "': '" + K + "': a container's contents are a tree";
        if (V.is_null()) continue;
        if (!V.is_array() || V.size() != 2 || !V[0].is_number_unsigned() || !V[1].is_string() || V[1].get<std::string>().empty())
            return "'" + At + "': '" + K + "': a member is [size, CID], a folder of members, or null";
    }
    return std::string();
}

//FILES is a tree (25.3): At is the address of the folder T is ("" the root)
std::string CheckTree(const ordered_json &T, const std::string &At, const std::string &Where)
{
    for (const auto &[K, V] : T.items())
    {
        const std::string A = At.empty() ? K : At + "/" + K;
        if (K == ".")
        {
            if (At.empty() || !V.is_null()) return Where + "FILES '" + A + "': \".\" is null, inside a folder (what the parents gave there is removed first)";
            continue;
        }
        const size_t H = K.find('#');
        const std::string Name = K.substr(0, H);
        if (Name.find('/') != std::string::npos) return Where + "FILES '" + A + "': a key is one name (FILES is a tree of folders, 25.3)";
        if (const std::string Why = PathFault(Name); !Why.empty()) return Where + "FILES '" + A + "': " + Why;
        std::string Plain;
        if (!Unescape(Name, Plain)) return Where + "FILES '" + A + "': a bad escape, or a '/' inside a name";
        if (H != std::string::npos && IsContents(K))
        {
            if (!V.is_object()) return Where + "FILES '" + A + "': a container's contents are a tree of its members";
            if (const std::string Why = CheckMembers(V, A + ":"); !Why.empty()) return Where + "FILES " + Why;
            continue;
        }
        if (H != std::string::npos)
        {
            const std::string U = K.substr(H + 1);
            const size_t C = U.find(':');
            const std::string Enc = U.substr(0, C);
            bool EncOk = !Enc.empty();
            for (char X : Enc) if (!((X >= 'A' && X <= 'Z') || (X >= '0' && X <= '9') || X == '_')) EncOk = false;
            if (!EncOk) return Where + "FILES '" + A + "': an encoding is [A-Z0-9_]+";
            if (U.find('#') != std::string::npos) return Where + "FILES '" + A + "': an address inside a member is not built yet";
            if (!V.is_object() || !V.contains("MODE") || !V["MODE"].is_string()) return Where + "FILES '" + A + "': an edit is its op (with its MODE)";
            continue;
        }
        if (V.is_null() || IsFileValue(V)) continue;
        if (V.is_object() && V.empty()) continue;                                  // a folder that exists empty
        if (V.is_object() && V.size() == 1 && V.contains("LINK") && V["LINK"].is_string())
        {
            if (V["LINK"].get<std::string>().empty()) return Where + "FILES '" + A + "': a link names its target";
            continue;
        }
        if (V.is_object()) { if (const std::string Why = CheckTree(V, A, Where); !Why.empty()) return Why; continue; }
        return Where + "FILES '" + A + "': a file is [size, CID] (or [size, CID, mode]), null, a folder {…}, {} or {\"LINK\": target}";
    }
    return std::string();
}

std::string CheckFiles(const ordered_json &F, const std::string &Where)
{
    if (!F.is_object()) return Where + "FILES is an object";
    return CheckTree(F, std::string(), Where);
}

std::string CheckTake(const ordered_json &T, const std::string &Where)
{
    if (!T.is_object()) return Where + "TAKE is an object";
    for (const auto &[K, V] : T.items())
    {
        if (K == ".")                                                     // where the node's own state goes (25.2)
        {
            if (!Where.empty()) return Where + "TAKE: \".\" (the node's own state) is the node's TAKE's, not a subtree's";
            if (V != true) return Where + "TAKE: \".\" is true";
            continue;
        }
        const size_t S = K.find('/');
        if (K.empty() || S == 0) return Where + "TAKE: a key is rooted at a node's CID";
        if (S != std::string::npos)
        {
            const std::string A = K.substr(S + 1);
            const std::string Ns = A.substr(0, A.find('/'));
            static const std::set<std::string> Known = { "FILES", "REG", "VARS", "ENV", "DLL", "KEEP", "EXEC" };
            static const std::set<std::string> Whole = { "VARS", "ENV", "DLL", "KEEP", "EXEC" };   // a fact namespace taken whole (gen 9's "VARS")
            if (!Known.count(Ns) || (A.size() <= Ns.size() + 1 && !(A == Ns && Whole.count(Ns))))
                return Where + "TAKE '" + K + "': an address is FILES/…, REG/<arch>/…, VARS[/…], ENV[/…], DLL[/…], KEEP[/…] or EXEC[/…]";
            if (Ns == "REG")
            {
                const std::string R = A.substr(4);
                if (R.rfind("32/", 0) != 0 && R.rfind("64/", 0) != 0) return Where + "TAKE '" + K + "': a registry address names its ARCH (REG/32/… or REG/64/…)";
            }
        }
        if (V.is_boolean())                                                // true takes it, false leaves it out (25.2)
        {
            //a false is a path as any other: it becomes a NODE layer's LEAVE and a mount's hidden place
            if (!V.get<bool>() && S != std::string::npos && K.compare(S + 1, 6, "FILES/") == 0)
            {
                const std::string P = K.substr(S + 7).substr(0, K.substr(S + 7).find('#'));   // (what is inside a container is its members' names)
                if (const std::string Why = PathFault(P); !Why.empty()) return Where + "TAKE '" + K + "': " + Why;
                std::string U; if (!Unescape(P, U)) return Where + "TAKE '" + K + "': a bad escape";
            }
            continue;
        }
        if (V.is_array())                                                  // placed at several places: each a place, or {WHEN, AT}
        {
            if (V.size() < 2) return Where + "TAKE '" + K + "': a list of places has two or more (one is written as itself)";
            for (const auto &E : V)
            {
                if (!E.is_string() && !E.is_object()) return Where + "TAKE '" + K + "': a list holds places or {WHEN, AT}";
                ordered_json One = ordered_json::object(); One[K] = E;
                if (const std::string Why = CheckTake(One, Where); !Why.empty()) return Why;
            }
            for (size_t I = 0; I < V.size(); ++I) for (size_t J = I + 1; J < V.size(); ++J)
                if (V[I] == V[J]) return Where + "TAKE '" + K + "': the same place twice";
            continue;
        }
        if (V.is_string())
        {
            const std::string A = V.get<std::string>();
            if (A.rfind("FILES", 0) != 0 || (A.size() > 5 && A[5] != '/')) return Where + "TAKE '" + K + "': a place is a FILES address";
            if (A.size() > 6) { if (const std::string Why = PathFault(A.substr(6)); !Why.empty()) return Where + "TAKE '" + K + "': " + Why; }
            continue;
        }
        if (V.is_object())
        {
            for (const auto &[F, X] : V.items())
            {
                if (F != "WHEN" && F != "AT") return Where + "TAKE '" + K + "': an entry is {WHEN, AT}";
                if (!X.is_string() || X.get<std::string>().empty()) return Where + "TAKE '" + K + "': " + F + " is a string";
            }
            if (!V.contains("WHEN")) return Where + "TAKE '" + K + "': an entry object takes it WHEN a condition holds";
            continue;
        }
        return Where + "TAKE '" + K + "': true, a place, {WHEN, AT}, or a list of places";
    }
    return std::string();
}

std::string CheckBranches(const ordered_json &J, const std::string &Where)
{
    if (J.contains("TAKE")) if (std::string Why = CheckTake(J["TAKE"], Where); !Why.empty()) return Why;
    if (J.contains("FILES")) if (std::string Why = CheckFiles(J["FILES"], Where); !Why.empty()) return Why;
    if (J.contains("REG"))
    {
        if (!J["REG"].is_object()) return Where + "REG is an object, by ARCH";
        for (const auto &[A, T] : J["REG"].items())
        {
            if (A != "32" && A != "64") return Where + "REG: an ARCH is \"32\" or \"64\"";
            if (!T.is_object()) return Where + "REG/" + A + " is an object of keys";
            for (const auto &[Key, Vals] : T.items()) if (!Vals.is_object()) return Where + "REG/" + A + "/" + Key + ": a key is an object of values";
        }
    }
    for (const char *B : { "VARS", "ENV", "DLL", "KEEP", "EXEC" })
        if (J.contains(B) && !J[B].is_object()) return Where + B + " is an object";
    return std::string();
}

std::string Str(const ordered_json &J) { return J.is_string() ? J.get<std::string>() : std::string(); }

//The folder a file's listing is placed at: every leading part that holds a variable (the launch substitutes a layer's
//TARGET, never the names inside it). "%GameDir%/%sub%/a/b" -> "%GameDir%/%sub%", "a/b"; "a/b" -> "", "a/b".
std::pair<std::string, std::string> SplitRoot(const std::string &P)
{
    size_t Cut = 0;                                                     // the end of the last part holding a variable
    for (size_t A = 0, B; A < P.size(); A = B + 1)
    {
        B = P.find('/', A);
        if (B == std::string::npos) break;                              // (a file name is never a place)
        if (HasVar(P.substr(A, B - A))) Cut = B;
    }
    if (Cut == 0) return { std::string(), P };
    return { P.substr(0, Cut), P.substr(Cut + 1) };
}

//An escaped path as a name the mount serves (no variables inside a listing: they are a TARGET's): %% -> %
std::string Served(const std::string &G9)
{
    std::string O;
    for (size_t I = 0; I < G9.size(); ++I) { O.push_back(G9[I]); if (G9[I] == '%' && I + 1 < G9.size() && G9[I + 1] == '%') ++I; }
    return O;
}

std::string Folded(std::string S)
{
    for (auto &C : S) C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
    return S;
}

//A gen 10 TAKE address strictly below another of the same node: a file in a folder, a registry key's subkey or value
//(of either ARCH), a part of an entry ("" is the node whole: everything is below it).
bool Below(const std::string &A, const std::string &Of)
{
    if (Of.empty()) return !A.empty();
    if (A.size() <= Of.size()) return false;
    if (Of.rfind("REG/", 0) == 0)
    {   //(any ARCH: a gen 9 take of a key is of every ARCH, so what is left out of one is below it)
        const auto NoArch = [](const std::string &X) { return X.size() > 7 && (X.compare(4, 3, "32/") == 0 || X.compare(4, 3, "64/") == 0) ? "REG/" + X.substr(7) : X; };
        const std::string La = Folded(NoArch(A)), Lo = Folded(NoArch(Of));
        if (La.size() <= Lo.size()) return false;
        return La.compare(0, Lo.size(), Lo) == 0 && (La[Lo.size()] == '\\' || La[Lo.size()] == '#');
    }
    if (Of.rfind("VARS", 0) == 0 || Of.rfind("ENV", 0) == 0 || Of.rfind("EXEC", 0) == 0) return A.compare(0, Of.size(), Of) == 0 && A[Of.size()] == '/';
    return Folded(A).compare(0, Of.size(), Folded(Of)) == 0 && A[Of.size()] == '/';   // (files and DLL names: any ASCII case)
}

//A false entry's address as a NODE layer's LEAVE names it: a path unescaped, a registry address with its ARCH kept (a
//leave-out of one arch leaves the other's key), anything else as written.
bool LeaveAddress(const std::string &Addr, std::string &Out)
{
    if (Addr.rfind("FILES/", 0) != 0) { Out = Addr; return true; }
    std::string P; if (!Unescape(Addr.substr(6), P)) return false;
    Out = "FILES/" + P;
    return true;
}

//One branch set (a node's own, or a WHEN subtree's) as gen 9 layers, appended to Out, each carrying When when given
//(Tree: the whole TAKE the entries in Take come from, when "." splits it)
bool LowerBranches(const ordered_json &J, const std::string &When, int Sub, const std::string &File, ordered_json &Out, std::string &Err, const ordered_json *Take, bool Own = true, const ordered_json *Tree = nullptr)
{
    const auto Push = [&](ordered_json L) { if (!When.empty()) L["WHEN"] = When; Out.push_back(std::move(L)); };
    //TAKE: one NODE layer per run of entries of one node (whole, or the addresses it takes, each kept where it is or
    //placed), in written order (Take: the entries this call lowers; the node's own "." splits them, Lower)
    if (Take && !Take->empty())
    {
        //What the tree's TAKE leaves out (false, 25.2), by node: the most specific entry of a node decides, so a false
        //leaves its address out of every broader entry of the same node in the same TAKE (Tree: the whole of it, both
        //sides of its "."): a NODE layer's LEAVE. Nothing broader: it leaves out what nothing takes, and is nothing. A
        //node taken whole at a place of its own is another copy, and competes with nothing (Development 12-01): its
        //layer leaves nothing out.
        std::map<std::string, std::vector<std::string>> Falses;          // node -> its false addresses (gen 10)
        for (const auto &[K, V] : (Tree ? *Tree : *Take).items())
            if (V.is_boolean() && !V.get<bool>() && K.find('/') != std::string::npos) Falses[K.substr(0, K.find('/'))].push_back(K.substr(K.find('/') + 1));
        std::vector<std::string> CurAddrs;                                // the run's addresses (gen 10)
        std::string Cur; ordered_json CurTake = ordered_json::array(); std::string CurWhen; bool Open = false, Whole = false; std::string Target;
        bool Failed = false;
        const auto Flush = [&]() {
            if (!Open) return;
            ordered_json L = { {"NODE", Cur} };
            if (!Whole) L["TAKE"] = CurTake;
            if (!Target.empty()) L["TARGET"] = Target;
            ordered_json Leave = ordered_json::array();
            if (const auto F = Falses.find(Cur); F != Falses.end() && (!Whole || Target.empty()))
                for (const std::string &A : F->second)
                {
                    if (!Whole && std::none_of(CurAddrs.begin(), CurAddrs.end(), [&](const std::string &T) { return Below(A, T); })) continue;
                    std::string G; if (!LeaveAddress(A, G)) { Err = "TAKE '" + Cur + "/" + A + "': a bad escape"; Failed = true; }
                    if (std::find(Leave.begin(), Leave.end(), ordered_json(G)) == Leave.end()) Leave.push_back(G);
                }
            if (!Leave.empty()) L["LEAVE"] = std::move(Leave);
            if (!CurWhen.empty()) L["WHEN"] = When.empty() ? CurWhen : "(" + When + ")&&(" + CurWhen + ")";
            else if (!When.empty()) L["WHEN"] = When;
            Out.push_back(std::move(L));
            Open = false; CurTake = ordered_json::array(); Whole = false; Target.clear(); CurWhen.clear(); CurAddrs.clear();
        };
        //a list of places: the same take once per place, each its own NODE layer (in the list's order)
        std::vector<std::pair<std::string, const ordered_json *>> Entries; std::vector<bool> Fresh;
        for (const auto &[K, V] : Take->items())
        {
            if (V.is_array()) { bool First = true; for (const auto &E : V) { Entries.push_back({ K, &E }); Fresh.push_back(!First); First = false; } }
            else { Entries.push_back({ K, &V }); Fresh.push_back(false); }
        }
        bool MemberRun = false;                                          // (the last layer written is a list of members still being added to)
        for (size_t Ei = 0; Ei < Entries.size(); ++Ei)
        {
            const std::string &K = Entries[Ei].first; const ordered_json &V = *Entries[Ei].second;
            if (K == ".") continue;
            if (V.is_boolean() && !V.get<bool>()) continue;                  // a leave-out: the LEAVE of the node's layers
            if (Fresh[Ei]) Flush();
            const size_t S = K.find('/');
            const std::string C = K.substr(0, S);
            const std::string Addr = S == std::string::npos ? std::string() : K.substr(S + 1);
            const std::string W = V.is_object() ? Str(V["WHEN"]) : std::string();
            const std::string At = V.is_string() ? V.get<std::string>() : V.is_object() ? Str(V.value("AT", ordered_json())) : std::string();
            //An address inside a container (25.4; USER 31 December 2026: "the next node takes that and places it at a
            //path", "taking a directory takes all inside it"): the members under it, placed as files. A list of this
            //node's own: which members it holds is read from the taken node's file at launch, their bytes from that
            //node's delta. What the same TAKE leaves out below the address (false) is its LEAVE.
            if (Addr.rfind("FILES/", 0) == 0 && Addr.find('#') != std::string::npos)
            {
                Flush();
                if (At != "FILES" && At.rfind("FILES/", 0) != 0) { Err = "TAKE '" + K + "': what is taken out of a container is placed at a path (\"FILES/…\")"; return false; }
                std::string Q;
                if (!Unescape(At.size() > 6 ? At.substr(6) : std::string(), Q)) { Err = "TAKE '" + K + "': a bad escape in its place"; return false; }
                size_t Cut = 0;                                              // (the place's root: up to its last part holding a variable)
                for (size_t A = 0, B; A < Q.size(); A = B + 1)
                {
                    B = Q.find('/', A);
                    if (B == std::string::npos) B = Q.size();
                    if (HasVar(Q.substr(A, B - A))) Cut = B;
                }
                const std::string Root = Q.substr(0, Cut), Rel = Cut >= Q.size() ? std::string() : Q.substr(Cut ? Cut + 1 : 0);
                const std::string Target2 = Root.empty() ? std::string("FILES") : "FILES/" + Root;
                const std::string When2 = !W.empty() ? (When.empty() ? W : "(" + When + ")&&(" + W + ")") : When;
                //(a run of takes out of one node's containers into one root, under one condition, is one list: a launch
                //then reads that node's file once for all of them)
                const bool Joins = !Out.empty() && Out.back().contains("MEMBERS") && Out.back()["MEMBERS"].value("NODE", std::string()) == C
                                   && Out.back().value("TARGET", std::string()) == Target2 && Out.back().value("WHEN", std::string()) == When2 && MemberRun;
                if (!Joins)
                {
                    ordered_json M = { {"NODE", C}, {"TAKES", ordered_json::array()} };
                    ordered_json Leave = ordered_json::array();
                    if (const auto Fs = Falses.find(C); Fs != Falses.end())
                        for (const std::string &A : Fs->second) if (A.rfind("FILES/", 0) == 0 && A.find('#') != std::string::npos) Leave.push_back(A.substr(6));
                    if (!Leave.empty()) M["LEAVE"] = std::move(Leave);
                    ordered_json L = { {"CIDS", File}, {"SUB", Sub}, {"PART", 0}, {"MEMBERS", std::move(M)} };
                    L["TARGET"] = Target2;
                    if (!When2.empty()) L["WHEN"] = When2;
                    Out.push_back(std::move(L));
                }
                Out.back()["MEMBERS"]["TAKES"].push_back(ordered_json::array({ Addr.substr(6), Served(Rel) }));
                MemberRun = true;
                continue;
            }
            MemberRun = false;
            //an address taken inside what the same node's TAKE leaves out (the most specific entry decides) is a layer
            //of its own: the run around it leaves the outer address out, and this brings it back
            const auto F = Falses.find(C);
            const bool Inside = !Addr.empty() && F != Falses.end() && std::any_of(F->second.begin(), F->second.end(), [&](const std::string &A) { return Below(Addr, A); });
            //a run continues while the node, its condition and its kind (whole or by address) stay the same
            if (!Open || C != Cur || W != CurWhen || Whole || Addr.empty() || Inside) Flush();
            if (Open && !CurAddrs.empty())
            {   //(a run holding an address inside a leave-out holds nothing else)
                const auto Fc = Falses.find(Cur);
                if (Fc != Falses.end() && std::any_of(Fc->second.begin(), Fc->second.end(), [&](const std::string &A) { return Below(CurAddrs.front(), A); })) Flush();
            }
            Open = true; Cur = C; CurWhen = W;
            if (!Addr.empty()) CurAddrs.push_back(Addr);
            if (Addr.empty()) { Whole = true; if (!At.empty() && At != "FILES") Target = At; continue; }
            std::string G9 = Addr;
            if (G9.rfind("REG/", 0) == 0) G9 = "REG/" + G9.substr(7);                      // gen 9: a key, every ARCH
            if (G9.rfind("FILES/", 0) == 0)
            {
                std::string P; if (!Unescape(G9.substr(6), P)) { Err = "TAKE '" + K + "': a bad escape"; return false; }
                G9 = "FILES/" + P;
                std::string Place = G9;                                                      // a taken file keeps its path
                if (!At.empty()) { std::string Q; if (!Unescape(At.size() > 6 ? At.substr(6) : std::string(), Q)) { Err = "TAKE '" + K + "': a bad escape in its place"; return false; } Place = "FILES" + (Q.empty() ? std::string() : "/" + Q); }
                CurTake.push_back(ordered_json::array({ G9, Place }));
            }
            else
            {
                if (!At.empty()) { Err = "TAKE '" + K + "': only files are placed"; return false; }
                if (std::find(CurTake.begin(), CurTake.end(), ordered_json(G9)) == CurTake.end()) CurTake.push_back(G9);
            }
        }
        Flush();
        if (Failed) return false;
    }
    if (!Own) return true;
    //FILES, in the order of 25.3's meaning: first what the node removes from what its parents gave (null: a file or a
    //folder, so a file the node adds inside a removed folder stays), then its files by CID as listings placed at their
    //variable-rooted folder (in the order the folders first come; each names the node's file and its folder: the index
    //never holds the files, Listing reads them at launch), then its edits in written order (one EDIT layer per run of a
    //file's own). A null file that its own edits write whole is not removed first.
    if (J.contains("FILES"))
    {
        const FlatList Files = FlatFiles(J["FILES"]);                       // (its addresses: every rule below is by address)
        std::set<std::string> Edited;
        for (const auto &[K, V] : Files) if (K.find('#') != std::string::npos) Edited.insert(K.substr(0, K.find('#')));
        std::string Run; ordered_json Ops = ordered_json::array();
        const auto FlushEdits = [&]() { if (!Run.empty()) Push({ {"EDIT", Ops}, {"TARGET", "FILES/" + Run} }); Run.clear(); Ops = ordered_json::array(); };
        for (const auto &[K, V] : Files)
        {
            if (K.find('#') != std::string::npos || !V.is_null() || Edited.count(K)) continue;
            std::string P; Unescape(K, P);
            Push({ {"EDIT", ordered_json::array({ { {"MODE", "Delete"} } })}, {"TARGET", "FILES/" + P} });
        }
        std::vector<std::string> Roots; std::set<std::string> Seen;
        for (const auto &[K, V] : Files)
        {
            if (K.find('#') != std::string::npos || V.is_null()) continue;
            std::string P; Unescape(K, P);
            const std::string Root = SplitRoot(P).first;
            if (Seen.insert(Root).second) Roots.push_back(Root);
        }
        //which list it is by NUMBER (the subtree, -1 the node's own; the folder, in the order folders first come): the
        //launch substitutes variables in every text of a plan, and a %GameDir% or a WHEN condition read back substituted
        //would name no list
        for (size_t I = 0; I < Roots.size(); ++I)
        {
            const std::string &R = Roots[I];
            ordered_json L = { {"CIDS", File}, {"SUB", Sub}, {"PART", static_cast<int64_t>(I)} };
            L["TARGET"] = R.empty() ? std::string("FILES") : "FILES/" + R;
            Push(std::move(L));
        }
        for (const auto &[K, V] : Files)
        {
            const size_t H = K.find('#');
            if (H == std::string::npos) continue;
            std::string P; Unescape(K.substr(0, H), P);
            if (P != Run) FlushEdits();
            Run = P;
            Ops.push_back(V);
        }
        FlushEdits();
    }
    if (J.contains("REG"))
        for (const auto &[A, T] : J["REG"].items())
            if (!T.empty()) Push({ {"REG", T}, {"ARCH", ordered_json::array({ A })} });
    for (const char *B : { "VARS", "ENV", "DLL", "KEEP", "EXEC" })
        if (J.contains(B) && !J[B].empty()) Push({ {B, J[B]} });
    return true;
}

} // namespace

bool ServedPath(const std::string &Address, std::string &Root, std::string &Rel)
{
    std::string P;
    if (!Unescape(Address, P)) return false;
    const auto [R, X] = SplitRoot(P);
    Root = R; Rel = Served(X);
    return true;
}

bool Is(const ordered_json &J)
{
    //every key a gen 10 field (an object holding anything else is no node: a legacy block, a stray JSON file)
    if (!J.is_object() || J.empty()) return false;
    for (const auto &[K, V] : J.items()) if (std::find(Fields().begin(), Fields().end(), K) == Fields().end()) return false;
    return true;
}

std::string Canonical(const ordered_json &J) { return J.dump(); }

const std::vector<std::string> &FieldOrder() { return Fields(); }

bool Unescape(const std::string &In, std::string &Out)
{
    Out.clear();
    for (size_t I = 0; I < In.size(); ++I)
    {
        if (In[I] != '%') { Out.push_back(In[I]); continue; }
        if (const size_t V = VarAt(In, I)) { Out.append(In, I, V); I += V - 1; continue; }
        if (I + 2 >= In.size()) return false;
        const std::string E = In.substr(I + 1, 2);
        if (E == "23") Out.push_back('#');
        else if (E == "3A") Out.push_back(':');
        else if (E == "25") Out.append("%%");
        else return false;                                                 // %2F (a '/' inside a name) or no escape at all
        I += 2;
    }
    return true;
}

std::string Check(const ordered_json &J)
{
    if (!J.is_object() || J.contains("LAYERS")) return "not a gen 10 node";   // (an unknown field is named below)
    std::string Why;
    if (!InOrder(J, Fields(), Why, std::string())) return Why;
    for (const char *F : { "LABEL", "COMMENT" }) if (J.contains(F) && !J[F].is_string()) return std::string(F) + " is a string";
    for (const char *F : { "VARIANT", "SECTION" }) if (J.contains(F) && (!J[F].is_string() || J[F].get<std::string>().empty())) return std::string(F) + " is a non-empty string";
    if (J.contains("INTO"))
    {
        //a list of the nodes it may go into (alternatives), or a list of such lists: it goes into one of each (gen 9's
        //INTO layers, one per list: HD Mod's Horn of the Abyss mode into the game AND into HotA)
        static const std::string Bad = "INTO is a list of the node CIDs it goes into, or a list of such lists (one of each)";
        if (!J["INTO"].is_array() || J["INTO"].empty()) return Bad;
        const bool Groups = J["INTO"][0].is_array();
        for (const auto &G : J["INTO"])
        {
            if (Groups != G.is_array()) return Bad;
            for (const auto &C : Groups ? G : ordered_json::array({ G }))
                if (!C.is_string() || C.get<std::string>().empty()) return Bad;
            if (Groups && G.empty()) return Bad;
        }
    }
    if (J.contains("RECOMMENDED") && (!J["RECOMMENDED"].is_boolean() || !J.contains("INTO"))) return "RECOMMENDED is true or false, on a graft (a node with INTO)";
    if (std::string W = CheckBranches(J, std::string()); !W.empty()) return W;
    if (J.contains("WHEN"))
    {
        if (!J["WHEN"].is_object()) return "WHEN is an object of conditions";
        for (const auto &[C, T] : J["WHEN"].items())
        {
            const std::string Where = "WHEN '" + C + "': ";
            if (C.empty() || !T.is_object()) return Where + "a condition maps to a subtree";
            if (!InOrder(T, Branches(), Why, Where)) return Why;
            if (std::string W = CheckBranches(T, Where); !W.empty()) return W;
        }
    }
    //a node taken whole where its addresses go too (in any of the node's TAKEs, its WHEN subtrees' too): the most specific
    //entry decides (25.2), which gen 9's NODE layers cannot say yet (they would take those addresses twice). A node taken
    //whole at a place of its own (an AT: Shadow Warrior's Redux depot copied whole into an archive folder besides some of
    //its files in the game) is another copy, its own NODE layer, and its addresses taken besides go where they say, as
    //gen 9 placed them. A taken address is placed at a path, never at FILES itself.
    {
        std::vector<const ordered_json *> Takes;
        if (J.contains("TAKE")) Takes.push_back(&J["TAKE"]);
        if (J.contains("WHEN")) for (const auto &[C, T] : J["WHEN"].items()) if (T.contains("TAKE")) Takes.push_back(&T["TAKE"]);
        const auto AtRoot = [](const ordered_json &E) {                    // (a whole take placed where the node's own files go)
            const std::string A = E.is_string() ? E.get<std::string>() : E.is_object() && E.contains("AT") && E["AT"].is_string() ? E["AT"].get<std::string>() : std::string();
            return A.empty() || A == "FILES"; };
        std::set<std::string> Whole;
        for (const ordered_json *T : Takes) for (const auto &[K, V] : T->items())
            if (K.find('/') == std::string::npos && K != "." && V != false)      // (a whole false is nothing)
            {
                bool Root = false;
                if (V.is_array()) { for (const auto &E : V) Root |= AtRoot(E); } else Root = AtRoot(V);
                if (Root) Whole.insert(K);
            }
        //A false leaves its address out of a broader entry of the same node in the same TAKE (a WHEN subtree's TAKE is
        //its own); one that no broader entry covers would leave out nothing — refused, as a typo would be. A copy at a
        //place of its own competes with nothing, so it covers no false.
        for (const ordered_json *T : Takes)
            for (const auto &[K, V] : T->items())
            {
                const size_t S = K.find('/');
                if (V != false || S == std::string::npos) continue;
                const std::string C = K.substr(0, S), A = K.substr(S + 1);
                bool Covered = false;
                for (const auto &[K2, V2] : T->items())
                {
                    if (V2 == false || K2 == "." || K2.substr(0, K2.find('/')) != C) continue;
                    if (K2.find('/') != std::string::npos)
                    {
                        const std::string O2 = K2.substr(S + 1);                    // (inside a container: its names as written)
                        const bool Member = O2.find('#') != std::string::npos && Under(A, O2);
                        Covered = Covered || Member || Below(A, O2);
                        continue;
                    }
                    bool Here = false;                                          // a whole take where the node's files go
                    if (V2.is_array()) { for (const auto &E : V2) Here |= AtRoot(E); } else Here = AtRoot(V2);
                    Covered = Covered || Here;
                }
                if (!Covered)
                    return "TAKE '" + K + "': false leaves out what no broader entry of this TAKE takes (a node taken whole where its "
                           "files go, or a folder or key above it; a WHEN subtree's TAKE is its own) — it would leave out nothing";
            }
        for (const ordered_json *T : Takes)
            for (const auto &[K, V] : T->items())
            {
                const size_t S = K.find('/');
                if (S == std::string::npos || V == false) continue;            // a leave-out is no take (25.2)
                if (Whole.count(K.substr(0, S))) return "TAKE '" + K + "': a node taken whole and an address of it too is not built yet";
                const std::string At = V.is_string() ? V.get<std::string>() : V.is_object() && V.contains("AT") ? V["AT"].get<std::string>() : std::string();
                if (At == "FILES" && K.find('#') == std::string::npos) return "TAKE '" + K + "': an address is placed at a path under FILES, not FILES itself";
                if (K.find('#') != std::string::npos && K.compare(S + 1, 6, "FILES/") == 0)
                {   // (each place it is taken to: one, or a list of them)
                    const auto NoPlace = [](const ordered_json &E) { return !(E.is_string() || (E.is_object() && E.contains("AT") && E["AT"].is_string())); };
                    bool Missing = V.is_array() ? std::any_of(V.begin(), V.end(), NoPlace) : NoPlace(V);
                    if (Missing) return "TAKE '" + K + "': what is taken out of a container is placed at a path (it has none of its own)";
                }
            }
    }
    if (J.contains("NOTES"))
    {
        if (!J["NOTES"].is_object()) return "NOTES is an object of texts by address";
        for (const auto &[A, T] : J["NOTES"].items()) if (!T.is_string()) return "NOTES '" + A + "' is a text";
    }
    return std::string();
}

ordered_json Lower(const ordered_json &J, const std::string &File, std::string &Err)
{
    Err = Check(J);
    if (!Err.empty()) return nullptr;
    ordered_json Out = ordered_json::object();
    for (const char *F : { "LABEL", "VARIANT", "COMMENT", "SECTION" }) if (J.contains(F)) Out[F] = J[F];
    ordered_json Ls = ordered_json::array();
    if (J.contains("INTO"))
    {
        //one INTO layer per list of alternatives (gen 9: the part goes into all of its INTO layers, any one node of each)
        const bool Groups = J["INTO"].is_array() && !J["INTO"].empty() && J["INTO"][0].is_array();
        bool First = true;
        for (const auto &G : Groups ? J["INTO"] : ordered_json::array({ J["INTO"] }))
        {
            ordered_json In = { {"INTO", G} };
            if (First && J.contains("RECOMMENDED")) In["RECOMMENDED"] = J["RECOMMENDED"];
            Ls.push_back(std::move(In)); First = false;
        }
    }
    //the node's own state (its branches, then its WHEN subtrees) goes where its TAKE's "." is: what is taken before it
    //is composed first, what after it last; no "." puts every TAKE entry first (25.2)
    ordered_json Before = ordered_json::object(), After = ordered_json::object();
    if (J.contains("TAKE")) { bool Past = false; for (const auto &[K, V] : J["TAKE"].items()) { if (K == ".") { Past = true; continue; } (Past ? After : Before)[K] = V; } }
    const ordered_json *Tree = J.contains("TAKE") ? &J["TAKE"] : nullptr;   // (a false on either side of "." is the whole TAKE's)
    if (!LowerBranches(J, std::string(), -1, File, Ls, Err, &Before, true, Tree)) return nullptr;
    if (J.contains("WHEN"))
    {
        int W = 0;
        for (const auto &[C, T] : J["WHEN"].items())
            if (!LowerBranches(T, C, W++, File, Ls, Err, T.contains("TAKE") ? &T["TAKE"] : nullptr)) { Err = "WHEN '" + C + "': " + Err; return nullptr; }
    }
    if (!After.empty() && !LowerBranches(J, std::string(), -1, File, Ls, Err, &After, /*Own=*/false, Tree)) return nullptr;
    Out["LAYERS"] = std::move(Ls);
    return Out;
}

namespace {
const ordered_json *FilesOf(const ordered_json &J, int Sub)
{
    if (Sub < 0) return J.contains("FILES") && J["FILES"].is_object() ? &J["FILES"] : nullptr;
    if (!J.contains("WHEN") || !J["WHEN"].is_object()) return nullptr;
    int W = 0;
    for (const auto &[C, T] : J["WHEN"].items()) if (W++ == Sub) return T.contains("FILES") && T["FILES"].is_object() ? &T["FILES"] : nullptr;
    return nullptr;
}
}

std::vector<std::string> Roots(const ordered_json &J, int Sub)
{
    std::vector<std::string> Out; std::set<std::string> Seen;
    const ordered_json *F = FilesOf(J, Sub);
    if (!F) return Out;
    for (const auto &[K, V] : FlatFiles(*F))
    {
        if (K.find('#') != std::string::npos || V.is_null()) continue;
        std::string P; Unescape(K, P);
        const std::string R = SplitRoot(P).first;
        if (Seen.insert(R).second) Out.push_back(R);
    }
    return Out;
}

std::string FileAddress(int Sub, const std::string &Key) { return Sub < 0 ? Key : "%WHEN" + std::to_string(Sub + 1) + "%/" + Key; }

std::map<std::string, uint64_t> EntryNumbers(const ordered_json &J)
{
    std::map<std::string, uint64_t> Out;
    auto Add = [&](const ordered_json *F, int Sub) {
        if (!F) return;
        for (const auto &[K, V] : FlatFiles(*F))
            if (V.is_array() && V.size() >= 2 && V[0].is_number_integer() && V[1].is_string()) Out.emplace(FileAddress(Sub, K), 0);
    };
    Add(FilesOf(J, -1), -1);
    if (J.contains("WHEN") && J["WHEN"].is_object()) for (int W = 0; W < static_cast<int>(J["WHEN"].size()); ++W) Add(FilesOf(J, W), W);
    uint64_t N = 0;
    for (auto &[A, I] : Out) I = N++;                                         // (a map: in byte order)
    return Out;
}

bool Listing(const ordered_json &J, int Sub, int Part, ordered_json &Out, std::string &Err, const std::map<std::string, uint64_t> *Numbers)
{
    Out = ordered_json::object();
    const ordered_json *F = FilesOf(J, Sub);
    const auto Rs = Roots(J, Sub);
    if (!F || Part < 0 || static_cast<size_t>(Part) >= Rs.size()) { Err = "the node has no list " + std::to_string(Sub) + "/" + std::to_string(Part); return false; }
    const std::string &Root = Rs[static_cast<size_t>(Part)];
    for (const auto &[K, V] : FlatFiles(*F))
    {
        if (K.find('#') != std::string::npos || V.is_null()) continue;
        std::string P; if (!Unescape(K, P)) continue;
        const auto [R, Rel] = SplitRoot(P);
        if (R != Root) continue;
        Out[Served(Rel)] = V;
        if (Numbers && V.is_array())
            if (const auto N = Numbers->find(FileAddress(Sub, K)); N != Numbers->end()) { Out[Served(Rel)].push_back(N->second); Out[Served(Rel)].push_back(N->first); }   // (after its size, CID and mode: its entry's number, then its address in the node's anchor: what the run-time map knows it by)
    }
    return true;
}

} // namespace Node10
