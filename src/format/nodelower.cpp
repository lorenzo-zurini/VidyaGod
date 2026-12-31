#include "nodelower.h"

#include <optional>
#include "contentfile.h"
#include "commonutils.h"
#include "fold.h"
#include "varsubst.h"
#include "keynames.h"
#include "coding.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <vector>

using nlohmann::ordered_json;

namespace NodeLower
{

namespace {

std::string Str(const ordered_json &V) { return V.is_string() ? V.get<std::string>() : std::string(); }

std::string LowerAscii(std::string S)
{
    std::transform(S.begin(), S.end(), S.begin(), [](unsigned char C) { return static_cast<char>(std::tolower(C)); });
    return S;
}

//The FILES address of a layer's TARGET, namespace stripped ("FILES/C:/x" -> "C:/x", "FILES" -> "").
std::string FilesPath(const ordered_json &L)
{
    const std::string T = L.contains("TARGET") ? Str(L["TARGET"]) : std::string("FILES");
    if (T == "FILES") return std::string();
    return T.rfind("FILES/", 0) == 0 ? T.substr(6) : T;
}

const char *VfsType(const std::string &T)
{
    if (T == "ZIP")   return "VFSZipLayer";
    if (T == "DIR")   return "VFSDirLayer";
    if (T == "FILE")  return "VFSFileLayer";
    if (T == "DELTA") return "VFSDeltaLayer";
    if (T == "CODED") return "VFSCodedLayer";
    if (T == "VIEW")  return "VFSViewLayer";
    if (T == "TREE")  return "VFSTreeLayer";
    if (T == "CIDS")  return "VFSCidsLayer";   // gen 10: files by CID, made from the library's storage (node10.h)
    if (T == "MAP")   return "VFSMapLayer";    // gen 10: a node's whole files, read from its own tree (delta3.h)
    return nullptr;
}

bool IsBinaryMode(const std::string &M) { return M == "Replace" || M == "ReplaceAll" || M == "Cave" || M == "Poke" || M == "Or"; }

//One hive tree -> a RegEdit per key path that carries values (or is an empty object: "create this key").
//A REG layer's keys (07: a path tree, its KEY in front) -> one RegEdit per key: its values (a null deletes, and is the
//fold's, not an op's); a key with no values is created.
void EmitRegPaths(const ordered_json &L, const ordered_json &Arch, ordered_json &Out)
{
    const std::string Base = L.contains("KEY") ? Str(L["KEY"]) : std::string();
    for (const auto &[P0, Vals] : L["REG"].items())
    {
        if (!Vals.is_object()) continue;
        const std::string P = Base.empty() ? P0 : (P0.empty() ? Base : Base + "\\" + P0);
        ordered_json Values = ordered_json::object();
        for (const auto &[K, V] : Vals.items()) if (!V.is_null()) Values[K] = V;
        if (Values.empty() && !Vals.empty()) continue;
        ordered_json Op = { {"TYPE", "RegEdit"}, {"REGPATH", P}, {"KEYVALUES", Values} };
        if (!Arch.is_null()) Op["ARCHITECTURE"] = Arch;
        Out.push_back(std::move(Op));
    }
}

ordered_json ContentOp(const std::string &Kind, const std::string &Payload, const std::string &Target,
                       const ordered_json &Source, const ordered_json &Size, const ordered_json &Submounts,
                       const ordered_json &BaseSources = ordered_json(), const ordered_json &Description = ordered_json(),
                       const std::string &Name = std::string(), const ordered_json &Sides = ordered_json(), bool Decoded = false)
{
    ordered_json L = { {"TYPE", VfsType(Kind)}, {"PATH", Payload} };
    if ((Kind == "CODED" || Kind == "VIEW") && Sides.is_array() && !Sides.empty()) L["SIDES"] = Sides;   // its side inputs, by SOURCE CID, in order (a view's: names only, hidden with it)
    if (!Target.empty()) L["TARGET"] = Target;
    if (BaseSources.is_array()) L["BASE_SOURCES"] = BaseSources;   // a delta's bases, by SOURCE CID, in order
    //a coded stream: its description (the layer's own, carried whole) and the name it appears by
    if (Kind == "CODED") { L["DESCRIPTION"] = Description; L["NAME"] = Name; if (Decoded) L["DECODED"] = true; }   // (a DECODED one: its base the stored stream)
    if (Source.is_string())
    {
        L["SOURCE"] = { {"TYPE", "ipfs"}, {"CID", Source} };
        if (Size.is_number()) L["SOURCE"]["SIZE"] = Size;
    }
    if (Submounts.is_array() && !Submounts.empty()) L["SUBMOUNTS"] = Submounts;
    return L;
}

//An EDIT op -> the engine op (FileEdit for text, BinaryPatch for bytes) on File.
ordered_json EditOp(const ordered_json &Op, const std::string &File)
{
    ordered_json L = Op;
    L["TYPE"] = IsBinaryMode(Str(Op.value("MODE", ordered_json()))) ? "BinaryPatch" : "FileEdit";
    L["FILE"] = File;
    return L;
}

//A KEEP address -> a DeclarePersist (the persistence engine's primitive).
ordered_json PersistOp(const std::string &Address, const ordered_json &Val)
{
    const size_t S = Address.find('/');
    const std::string Ns = Address.substr(0, S), Rest = S == std::string::npos ? std::string() : Address.substr(S + 1);
    ordered_json P = { {"TYPE", "DeclarePersist"} };
    if (Ns == "REG")
    {
        //a key (backslashes, 07): only keys persist (a value is kept with its key; CheckLayer refuses keeping one alone)
        P["SCOPE"] = "registry";
        P["PATH"] = Rest;
    }
    else
    {
        P["SCOPE"] = "file";
        P["PATH"] = Rest;
    }
    if (Val.is_object())
    {
        if (Val.contains("NAME")) P["TARGET"] = Val["NAME"];
        if (Val.contains("CLOUD")) P["CLOUD"] = Val["CLOUD"];
    }
    return P;
}

//A KEEP entry's DeclarePersists: a registry key kept for both views is two keys in the hive, one per ARCH.
std::vector<ordered_json> PersistOps(const std::string &Address, const ordered_json &Val)
{
    const ordered_json P = PersistOp(Address, Val);
    if (P["SCOPE"] != "registry" || !Val.is_object() || !Val.contains("ARCH")) return { P };
    std::vector<ordered_json> Out;
    for (const auto &A : Val["ARCH"])
    {
        ordered_json O = P;
        O["ARCHITECTURE"] = A;
        Out.push_back(std::move(O));
    }
    return Out;
}

// ---- the vocabulary ------------------------------------------------------------------------------------------
bool StrArray(const ordered_json &V)
{
    if (!V.is_array()) return false;
    for (const auto &E : V) if (!E.is_string()) return false;
    return true;
}

//A package file name: relative to the node's own package dir, or a runtime path anchored at a %VARIABLE%. A node
//arrives from a peer — an absolute name or a ".." would make a DOWNLOAD write outside the package. "" if fine.
std::string FileNameFault(const std::string &F)
{
    for (size_t A = 0, B; A <= F.size(); A = B + 1)
    {
        B = F.find_first_of("/\\", A);
        if (B == std::string::npos) B = F.size();
        if (F.compare(A, B - A, "..") == 0) return "file name must stay inside the package (no \"..\")";
    }
    const bool Anchored = !F.empty() && F.front() == '%';
    const bool Absolute = !F.empty() && (F.front() == '/' || F.front() == '\\' || (F.size() >= 2 && F[1] == ':'));
    if (Absolute && !Anchored) return "file name must be relative to the package (or anchored at a %VARIABLE%)";
    return std::string();
}

std::string CheckLayer(const ordered_json &L)
{
    if (!L.is_object()) return "is not an object";
    const std::string T = Fold::TypeOf(L);
    if (T.empty()) return "needs exactly one type key (ZIP FILE DELTA CODED VIEW TREE CIDS MAP DIR NODE EDIT REG VARS ENV DLL EXEC KEEP INTO)";
    static const std::map<std::string, std::set<std::string>> Allowed = {
        {"ZIP",   {"SOURCE", "SIZE", "TARGET"}}, {"FILE",  {"SOURCE", "SIZE", "TARGET"}},
        {"DELTA", {"SOURCE", "SIZE", "TARGET", "BASE_SOURCES"}}, {"DIR",   {"TARGET"}},
        {"CODED", {"SOURCE", "SIZE", "TARGET", "BASE_SOURCES", "DESCRIPTION", "NAME", "SIDES", "DECODED"}},
        {"VIEW",  {"SOURCE", "SIZE", "TARGET", "BASE_SOURCES", "DESCRIPTION", "SIDES"}},
        {"TREE",  {"SOURCE", "SIZE", "TARGET", "BASE_SOURCES"}}, {"CIDS", {"TARGET", "SUB", "PART", "MEMBERS"}}, {"MAP", {"TARGET", "PART"}},
        {"NODE",  {"TAKE", "TARGET", "LEAVE"}}, {"EDIT", {"TARGET"}}, {"REG", {"ARCH", "KEY"}},
        {"VARS", {}}, {"ENV", {}}, {"DLL", {}}, {"EXEC", {}}, {"KEEP", {}}, {"INTO", {"TAKE", "RECOMMENDED"}},
    };
    for (const auto &[K, V] : L.items())
    {
        if (K == T || K == "WHEN" || K == "COMMENT" || K == "LABEL" || K == "SECTION") continue;
        if (!Allowed.at(T).count(K)) return T + " layer has an unknown field '" + K + "'";
    }
    if (L.contains("WHEN") && !L["WHEN"].is_string()) return "WHEN must be a string (a condition)";
    if (L.contains("COMMENT") && !L["COMMENT"].is_string()) return "COMMENT must be a string";
    //LABEL + SECTION: what the layer is called and where it sits in the editor's tree ('/' nests). Presentation only —
    //the fold never reads them. Absent, the editor names the layer from its WHEN variable's UI facet (else its payload).
    if (L.contains("LABEL") && (!L["LABEL"].is_string() || L["LABEL"].get<std::string>().empty()))
        return "LABEL must be a non-empty string";
    if (L.contains("SECTION") && (!L["SECTION"].is_string() || L["SECTION"].get<std::string>().empty()))
        return "SECTION must be a non-empty path";
    if (L.contains("TARGET"))
    {
        const std::string Tg = Str(L["TARGET"]);
        if (!L["TARGET"].is_string()) return "TARGET must be a string";
        if (T != "NODE" && Tg != "FILES" && Tg.rfind("FILES/", 0) != 0) return T + " TARGET must name a FILES address";
    }
    //A delta names what it was built over: the SOURCE CIDs of the layers whose bytes, concatenated in order, are its
    //base. Required — there is no implicit base — and a CID named twice is a concatenation nobody built. An EMPTY list
    //is a delta over nothing: the file's own bytes, zstd-compressed with random access (a file stored compressed).
    if (T == "DELTA")
    {
        if (!L.contains("BASE_SOURCES")) return "DELTA needs BASE_SOURCES: the SOURCE CIDs of the layers it was built over ([] for none)";
        const auto &B = L["BASE_SOURCES"];
        if (!StrArray(B)) return "BASE_SOURCES must be a list of CIDs";
        std::set<std::string> Seen;
        for (const auto &E : B)
        {
            const std::string C = E.get<std::string>();
            if (C.empty()) return "BASE_SOURCES has an empty CID";
            if (!Seen.insert(C).second) return "BASE_SOURCES names '" + C + "' twice";
        }
    }
    //A coded stream (04, 22): exactly one base (its content), its format's description (inline: data that must read and
    //validate here, so a package never carries one the engine would refuse at mount time), and the one file name it
    //appears by.
    if (T == "CODED")
    {
        if (!L.contains("BASE_SOURCES") || !StrArray(L["BASE_SOURCES"]) || L["BASE_SOURCES"].size() != 1 || L["BASE_SOURCES"][0].get<std::string>().empty())
            return "CODED needs BASE_SOURCES: exactly one CID, its content";
        if (!L.contains("DESCRIPTION") || !L["DESCRIPTION"].is_object() || L["DESCRIPTION"].empty())
            return "CODED needs DESCRIPTION: its format's coding description (an object, 22.16)";
        {   coding::Description D; std::string Why;
            if (!coding::Read(L["DESCRIPTION"].dump(), D, Why)) return "CODED DESCRIPTION — " + Why; }
        if (!L.contains("NAME") || !L["NAME"].is_string()) return "CODED needs NAME: the file name it appears by";
        if (const std::string Why = FileNameFault(L["NAME"].get<std::string>()); !Why.empty()) return "CODED NAME " + Why;
        if (L["NAME"].get<std::string>().find('/') != std::string::npos) return "CODED NAME is one file name, not a path";
        if (L.contains("DECODED") && (!L["DECODED"].is_boolean() || !L["DECODED"].get<bool>())) return "CODED DECODED is true (a decoded layer) or left out";
        if (L.contains("DECODED")) { coding::Description D; std::string Why;
            if (coding::Read(L["DESCRIPTION"].dump(), D, Why) && D.isa < 10) return "CODED DECODED needs a description of ISA 10"; }
    }
    //Side inputs (ISA 10): the files a description reads beside its stream (or content), by SOURCE CID, as many as its
    //"SIDES" declares beyond the stream itself
    if (T == "CODED" || T == "VIEW")
    {
        uint32_t Want = 0;
        { coding::Description D; std::string Why; if (L.contains("DESCRIPTION") && coding::Read(L["DESCRIPTION"].dump(), D, Why) && D.sides) Want = D.sides - 1u; }
        const size_t Got = L.contains("SIDES") ? (StrArray(L["SIDES"]) ? L["SIDES"].size() : SIZE_MAX) : 0;
        if (Got == SIZE_MAX) return T + " SIDES must be a list of CIDs";
        if (Got != Want) return T + " SIDES names " + std::to_string(Got) + " side input(s); its DESCRIPTION reads " + std::to_string(Want);
        std::set<std::string> Seen;
        for (const auto &E : L.contains("SIDES") ? L["SIDES"] : ordered_json::array())
        {
            const std::string C = E.get<std::string>();
            if (C.empty()) return "SIDES has an empty CID";
            if (!Seen.insert(C).second) return "SIDES names '" + C + "' twice";
        }
    }
    //A view (04, 22.17): the files its listing (the payload, a .vgview) finds in its content (BASE_SOURCES, joined), and the
    //VIEW description that lists them (inline: provenance, what `view verify` runs; the mount reads the listing).
    if (T == "VIEW")
    {
        if (!L.contains("BASE_SOURCES") || !StrArray(L["BASE_SOURCES"]) || L["BASE_SOURCES"].empty())
            return "VIEW needs BASE_SOURCES: its content's CID, or several joined in order (a disc's tracks)";
        //(a CID may come again: a disc whose tracks repeat, the Golden Pass's NetMech, 2026-11-29: joined in order)
        for (const auto &E : L["BASE_SOURCES"]) if (E.get<std::string>().empty()) return "BASE_SOURCES has an empty CID";
        if (!L.contains("DESCRIPTION") || !L["DESCRIPTION"].is_object() || L["DESCRIPTION"].empty())
            return "VIEW needs DESCRIPTION: the VIEW description that lists its files (an object, 22.17)";
        {   coding::Description D; std::string Why;
            if (!coding::Read(L["DESCRIPTION"].dump(), D, Why)) return "VIEW DESCRIPTION — " + Why;
            if (!D.view) return "VIEW DESCRIPTION is a codec (MODE \"VIEW\" lists files)"; }
        if (L["VIEW"].is_string() && L["VIEW"].get<std::string>().size() < 8) return "VIEW names its listing: <name>.vgview";
        if (L["VIEW"].is_string()) { const std::string V = L["VIEW"].get<std::string>(); if (V.compare(V.size() - 7, 7, ".vgview") != 0) return "VIEW names its listing: <name>.vgview"; }
    }
    //A tree (04, 22.18): an install as files over its bases (archives, views, trees, single files, by CID, in its table's
    //order; none: a tree of its own bytes only), its .vgtz the payload.
    if (T == "TREE")
    {
        if (!L.contains("BASE_SOURCES") || !StrArray(L["BASE_SOURCES"])) return "TREE needs BASE_SOURCES: the CIDs its files are read from, in its table's order ([] for none)";
        std::set<std::string> Seen;
        for (const auto &E : L["BASE_SOURCES"])
        {
            const std::string C = E.get<std::string>();
            if (C.empty()) return "BASE_SOURCES has an empty CID";
            if (!Seen.insert(C).second) return "BASE_SOURCES names '" + C + "' twice";
        }
        if (L["TREE"].is_string()) { const std::string V = L["TREE"].get<std::string>(); if (V.size() < 6 || V.compare(V.size() - 5, 5, ".vgtz") != 0) return "TREE names its file: <name>.vgtz"; }
    }
    const ordered_json &P = L[T];
    //gen 10's files by CID (Node10::Lower writes it; never on disk): the node's own file, the folder of its listing, and
    //the WHEN subtree it lists ("" its own FILES)
    if (T == "CIDS" && (!L.contains("SUB") || !L["SUB"].is_number_integer() || !L.contains("PART") || !L["PART"].is_number_integer()))
        return "CIDS names its list by SUB and PART (numbers)";
    if (T == "MAP" && (!L.contains("PART") || !L["PART"].is_number_integer()))
        return "MAP names its root by PART (a number)";
    if (VfsType(T))
    {
        if (!P.is_string() || P.get<std::string>().empty()) return T + " needs a file name";
        if (const std::string Why = FileNameFault(P.get<std::string>()); !Why.empty()) return T + " " + Why;
        if (L.contains("SOURCE") && !L["SOURCE"].is_string()) return "SOURCE must be a CID (a string)";
        if (L.contains("SIZE") && !L["SIZE"].is_number()) return "SIZE must be a number";
    }
    //A TAKE (a NODE's: what it brings in; an INTO's: what of the part goes into the end — its footprint), checked alike
    if ((T == "NODE" || T == "INTO") && L.contains("TAKE"))
    {
        {
            if (!L["TAKE"].is_array()) return "TAKE must be a list";
            //Where each named selection lands (a leaf keeps its last segment; a pair lands at its new name): two landing
            //on one address would leave the winner to match order. A whole namespace or a folder's contents lands many
            //addresses, merged like any other layers, and is not a collision.
            std::map<std::string, std::string> Landed;
            for (const auto &S : L["TAKE"])
            {
                if (!S.is_string() && !(S.is_array() && S.size() == 2 && S[0].is_string() && S[1].is_string()))
                    return "a TAKE selection is an address or an [address, new name] pair";
                const std::string Src = Str(S.is_array() ? S[0] : S);
                const std::string Ns = Src.substr(0, Src.find('/'));
                //a part's footprint places its FILES: its facts (options, DLL overrides, entries) are its own, never selected
                if (T == "INTO" && Ns != "FILES") return "an INTO's TAKE (the part's footprint) selects files only: '" + Src + "'";
                std::string At;
                //REG is taken by key, where it is (07, D13): a registry rename has no meaning to the hives it is written to
                if (S.is_array() && Ns == "REG") return "a TAKE pair cannot rename a registry key ('" + Src + "'): REG is taken where it is";
                if (S.is_array())
                {
                    At = Str(S[1]);
                    if (At.compare(0, Ns.size() + 1, Ns + "/") != 0) At = Ns + "/" + At;
                }
                else if (T == "INTO" && Src.find('/') != std::string::npos && Src.back() != '/')
                    At = Src;                                            // a footprint keeps a file it names where it is
                else if (Ns != "FILES")
                    At = Src;                                            // a fact lands at its own address (never re-rooted)
                else if (Src.find('/') != std::string::npos && Src.back() != '/')
                    At = Ns + "/" + Src.substr(Src.rfind('/') + 1);
                while (!At.empty() && At.back() == '/') At.pop_back();
                if (At.empty()) continue;
                if (Ns == "FILES" || Ns == "REG") At = LowerAscii(At);   // file systems and the registry ignore case
                if (const auto [It, Fresh] = Landed.emplace(At, Src); !Fresh)
                    return "TAKE selections '" + It->second + "' and '" + Src + "' both land at " + At;
            }
        }
    }
    if (T == "NODE")
    {
        if (!P.is_string() || P.get<std::string>().empty()) return "NODE must be a node CID";
        if (L.contains("TARGET") && Str(L["TARGET"]) != "FILES" && Str(L["TARGET"]).rfind("FILES/", 0) != 0)
            return "a NODE TARGET places files — it must name a FILES address";
        //LEAVE (gen 10's TAKE false, 25.2): the addresses of the node the layer does not bring — a file or a folder, a
        //registry key or value (REG/[<arch>/]<key>[#<value>]), a fact's entry or a part of one, a kept address. A
        //selection of the layer's own TAKE inside one would be taken and left out at once: refused (a take inside
        //what is left out is its own NODE layer).
        if (L.contains("LEAVE"))
        {
            if (!L["LEAVE"].is_array() || L["LEAVE"].empty()) return "LEAVE is a list of the addresses the layer leaves out";
            static const std::set<std::string> Ns = { "FILES", "REG", "VARS", "ENV", "DLL", "EXEC", "KEEP" };
            for (const auto &A : L["LEAVE"])
            {
                const std::string S = A.is_string() ? A.get<std::string>() : std::string();
                const size_t Sl = S.find('/');
                if (!Ns.count(S.substr(0, Sl)) || (Sl != std::string::npos && Sl + 1 >= S.size()))
                    return "a LEAVE entry is an address (FILES/…, REG/…, VARS[/…], ENV[/…], DLL[/…], EXEC[/…], KEEP[/…]): '" + S + "'";
                //a path stays inside the tree it names: no empty, "." or ".." part, no leading '/' (it becomes a HIDE place)
                if (const std::string Pth = S.rfind("FILES/", 0) == 0 ? S.substr(6) : S.rfind("KEEP/FILES/", 0) == 0 ? S.substr(11) : std::string(); !Pth.empty() || S == "KEEP/FILES/")
                {
                    std::string Tp = Pth; while (!Tp.empty() && Tp.back() == '/') Tp.pop_back();
                    for (size_t Pa = 0, Pb; Pa <= Tp.size(); Pa = Pb + 1)
                    {
                        Pb = Tp.find('/', Pa); if (Pb == std::string::npos) Pb = Tp.size();
                        const std::string C = Tp.substr(Pa, Pb - Pa);
                        if (C.empty() || C == "." || C == "..") return "a LEAVE path has an empty, '.' or '..' part: '" + S + "'";
                    }
                }
                if (L.contains("TAKE") && L["TAKE"].is_array())
                    for (const auto &Sel : L["TAKE"])
                    {
                        std::string Src = Str(Sel.is_array() && !Sel.empty() ? Sel[0] : Sel), B = S;
                        while (!Src.empty() && Src.back() == '/') Src.pop_back();
                        while (!B.empty() && B.back() == '/') B.pop_back();
                        if (Src.rfind("REG/", 0) == 0 && (B.rfind("REG/32/", 0) == 0 || B.rfind("REG/64/", 0) == 0)) B = "REG/" + B.substr(7);
                        const bool Reg = Src.rfind("REG/", 0) == 0;
                        const bool Ci = Reg || Src.rfind("FILES", 0) == 0 || Src.rfind("DLL", 0) == 0 || Src.rfind("KEEP", 0) == 0;   // (any ASCII case)
                        const std::string X = Ci ? LowerAscii(Src) : Src, Y = Ci ? LowerAscii(B) : B;
                        if (X == Y || X.rfind(Y + (Reg ? "\\" : "/"), 0) == 0 || (Reg && X.rfind(Y + "#", 0) == 0))
                            return "TAKE selects '" + Src + "' inside what LEAVE leaves out ('" + S + "')";
                    }
            }
        }
    }
    else if (T == "EDIT")
    {
        if (!P.is_array() || P.empty()) return "EDIT needs a non-empty list of ops";
        if (!L.contains("TARGET") || FilesPath(L).empty()) return "EDIT needs a TARGET file";
        for (const auto &O : P)
        {
            if (!O.is_object() || !O.contains("MODE") || !O["MODE"].is_string()) return "every EDIT op needs a MODE";
            static const std::set<std::string> Text = { "MODE", "OFFSET", "EXPECT", "REPLACE", "VALUE", "PAYLOAD", "CAVE",
                                                        "ANCHOR", "KEY", "SECTION", "ABSENT", "APPLY", "COMMENT", "WHEN" };
            for (const auto &[K, V] : O.items())
            {
                if (Text.count(K) && !V.is_string()) return "EDIT op field '" + K + "' must be a string";
                if (!V.is_string() && !V.is_boolean() && !V.is_number()) return "EDIT op field '" + K + "' must be a scalar";
            }
            //IF_EXISTS: a text op that skips a file the game has not made yet, instead of creating it (or failing). A
            //binary op patches a file the package provides, so there it would be read by nothing.
            if (O.contains("IF_EXISTS"))
            {
                if (!O["IF_EXISTS"].is_boolean()) return "EDIT op field 'IF_EXISTS' must be true or false";
                if (O["IF_EXISTS"] == true && IsBinaryMode(Str(O["MODE"])))
                    return "IF_EXISTS goes on a text op (a binary op patches a file the package provides)";
            }
            //LineFlag: the line KEY is there when VALUE is 1 and gone when it is 0 — its presence is the setting.
            if (O["MODE"] == "LineFlag")
            {
                const std::string K = O.contains("KEY") ? Str(O["KEY"]) : std::string();
                if (K.find_first_not_of(" \t\r") == std::string::npos || K.find('\n') != std::string::npos)
                    return "a LineFlag op needs a KEY: the one line whose presence is the setting";
                //No VALUE reads as "", which is neither: one rule refuses a missing and a wrong literal VALUE alike.
                if (const std::string V = O.contains("VALUE") ? Str(O["VALUE"]) : std::string();
                    V.find('%') == std::string::npos && V != "1" && V != "0")
                    return "a LineFlag VALUE is 1 (the line is there) or 0 (it is not), not '" + V + "'";
            }
            //SECTION: a ConfigWrite's section, its header line as the file spells it ("[Graphics]", "[display.quality]").
            if (O.contains("SECTION"))
            {
                const std::string Sx = Str(O["SECTION"]);
                const size_t F = Sx.find_first_not_of(" \t"), B = Sx.find_last_not_of(" \t");
                if (O["MODE"] != "ConfigWrite") return "SECTION goes on a ConfigWrite (the section its KEY is in)";
                const std::string In = F == std::string::npos ? std::string() : Sx.substr(F, B - F + 1);
                const bool Double = In.rfind("[[", 0) == 0 && In.size() > 4 && In.compare(In.size() - 2, 2, "]]") == 0;
                const std::string Name = In.size() > 2 ? In.substr(Double ? 2 : 1, In.size() - (Double ? 4 : 2)) : std::string();
                if (In.size() < 3 || In.front() != '[' || In.back() != ']' || Sx.find('\n') != std::string::npos
                    || Name.find_first_not_of(" \t") == std::string::npos || Name.find_first_of("[]") != std::string::npos)
                    return "a ConfigWrite SECTION is its header line, a name in brackets ([Graphics], [display.quality]), not '" + Sx + "'";
            }
            //ABSENT: what a keyed op's value is while its key is not in the file (the game left it out at its default).
            if (O.contains("ABSENT") && O["MODE"] != "ConfigWrite" && O["MODE"] != "JsonSet" && O["MODE"] != "XmlSet")
                return "ABSENT goes on a ConfigWrite, JsonSet or XmlSet (what its key's absence means)";
            //Delete removes the TARGET (a file or a folder) and nothing else: a value or a site would be read by nothing.
            if (O["MODE"] == "Delete")
                for (const auto &[K, V] : O.items())
                    if (K != "MODE" && K != "COMMENT" && K != "WHEN")
                        return "a Delete op takes no '" + K + "' (it removes its TARGET; only COMMENT and WHEN go with it)";
        }
    }
    else if (T == "REG")
    {
        if (!P.is_object()) return "REG must be a path tree: {\"HKCU\\\\Software\\\\X\": {value: data}}";
        //ARCH is mandatory: without it a 32-bit game's HKLM\Software keys land in the 64-bit view and the game never
        //sees them (Thief 3 hung, RollerCoaster Tycoon 2 asked for its CD, Colin McRae 2005 crashed, 2026-10-26).
        if (!L.contains("ARCH")) return "REG needs ARCH: the bitness of the program that reads it ([\"32\"] and/or [\"64\"])";
        if (!StrArray(L["ARCH"]) || L["ARCH"].empty()) return "ARCH must be a list of \"32\"/\"64\"";
        for (const auto &A : L["ARCH"]) if (A != "32" && A != "64") return "ARCH must be a list of \"32\"/\"64\"";
        if (L.contains("KEY") && (!L["KEY"].is_string() || L["KEY"].get<std::string>().empty()))
            return "REG KEY must be the key path its paths are under";
        const std::string Base = L.contains("KEY") ? Str(L["KEY"]) : std::string();
        for (const auto &[K, Vals] : P.items())
        {
            const std::string Path = Base.empty() ? K : (K.empty() ? Base : Base + "\\" + K);
            if (Path.empty()) return "REG names an empty key path";
            std::vector<std::string> Seg;
            for (size_t S0 = 0, E; S0 <= Path.size(); S0 = E + 1) { E = Path.find('\\', S0); if (E == std::string::npos) E = Path.size(); Seg.push_back(LowerAscii(Path.substr(S0, E - S0))); }
            static const std::set<std::string> Hives = {"hkcu", "hklm", "hkcr", "hku", "hkey_current_user", "hkey_local_machine", "hkey_classes_root", "hkey_users"};
            if (!Hives.count(Seg[0])) return "REG key '" + Path + "' must start at a hive (HKCU, HKLM, HKCR, HKU)";
            for (const auto &G : Seg)
                if (G.empty()) return "REG key '" + Path + "' has an empty key name";
            //ARCH ["32"] puts a 32-bit program's Software keys under Software\Wow6432Node itself; elsewhere the name is a
            //real key (Software\Classes\Wow6432Node: a codec's 32-bit class registrations, written by the 64-bit view)
            if (Seg.size() >= 3 && Seg[1] == "software" && Seg[2] == "wow6432node")
                return "REG must not name Software\\Wow6432Node (ARCH [\"32\"] puts the keys there)";
            if (Vals.is_null()) continue;                          // the key deleted, and all below it
            if (!Vals.is_object()) return "REG key '" + Path + "' must map to its values {name: data}, {} or null";
            for (const auto &[V, D] : Vals.items())
                if (D.is_object() || D.is_array())
                    return "REG is a path tree: a key's values are data, not keys — write \"" + Path + "\\\\" + V + "\": {…}";
        }
    }
    else if (T == "VARS")
    {
        if (!P.is_object()) return "VARS must be {KEY: declaration}";
        for (const auto &[K, D] : P.items())
        {
            if (K.empty() || !D.is_object()) return "VARS." + K + " must be a declaration object";
            for (const char *F : {"DEFAULT", "COMMENT", "WHEN"})
                if (D.contains(F) && !D[F].is_string()) return "VARS." + K + "." + F + " must be a string";
            if (D.contains("UI") && !D["UI"].is_object()) return "VARS." + K + ".UI must be an object";
            if (D.contains("UI") && D["UI"].contains("SECTION") && !D["UI"]["SECTION"].is_string())
                return "VARS." + K + ".UI.SECTION must be a path string";
            if (D.contains("UI") && D["UI"].contains("CONTROL"))
            {
                static const std::set<std::string> Controls = {"bool", "int", "float", "text", "enum", "secret", "key"};
                const auto &C = D["UI"]["CONTROL"];
                if (!C.is_string() || !Controls.count(C.get<std::string>()))
                    return "VARS." + K + ".UI.CONTROL must be one of bool, int, float, text, enum, secret, key";
                //A key option holds a key name (spec 08 §8.3); a computed DEFAULT is checked at launch.
                const std::string Def = D.value("DEFAULT", std::string());
                if (C == "key" && Def.find('%') == std::string::npos && !KeyNames::IsValue(Def))
                    return "VARS." + K + ".DEFAULT '" + Def + "' is not a key name (spec 08 §8.3)";
            }
            if (D.contains("EVAL") && !D["EVAL"].is_boolean()) return "VARS." + K + ".EVAL must be true or false";
            //A MAP table (spec 08 §8.3): strings to strings, read through %KEY:map:TABLE%. It is data, never an option.
            if (D.contains("MAP"))
            {
                if (!D["MAP"].is_object()) return "VARS." + K + ".MAP must be {value: mapped value}";
                for (const auto &[E, V] : D["MAP"].items())
                    if (!V.is_string()) return "VARS." + K + ".MAP." + E + " must be a string";
                if (D.contains("UI")) return "VARS." + K + " is a MAP table: a table has no UI";
            }
            if (D.contains("ELSE") && (!D["ELSE"].is_string() || !D.contains("MAP")))
                return "VARS." + K + ".ELSE must be a string, on a MAP table";
        }
    }
    else if (T == "ENV" || T == "DLL")
    {
        if (!P.is_object()) return T + " must be {name: value}";
        for (const auto &[K, V] : P.items())
        {
            if (K.empty()) return T + " has an entry with no name";      // a DLL "" overrides nothing; an ENV "" sets nothing
            if (!V.is_string() && !V.is_null()) return T + "." + K + " must be a string or null";
        }
    }
    else if (T == "EXEC")
    {
        if (!P.is_object() || P.empty()) return "EXEC must be {label: entry} (09: the label is the entry's address)";
        for (const auto &[Lab, E] : P.items())
        {
            if (Lab.empty()) return "an EXEC entry needs a label";
            //'/' separates an entry's address (EXEC/<label>/TILE/COVER): a label holding one could never be taken whole
            if (Lab.find('/') != std::string::npos) return "EXEC label '" + Lab + "' holds a '/', which separates an entry's address (EXEC/<label>/…)";
            if (E.is_null()) continue;                                 // deletes an entry beneath (a label renamed)
            if (!E.is_object()) return "EXEC '" + Lab + "' must be an entry object (or null, deleting it)";
            if (E.contains("LABEL")) return "EXEC '" + Lab + "': the label is the entry's key, not a field";
            if (E.contains("RECOMMENDED") && !E["RECOMMENDED"].is_boolean()) return "EXEC '" + Lab + "' RECOMMENDED must be true or false";
            for (const char *F : {"HOST", "EXE", "WORKDIR", "CONTENT_ROOT", "RECOMMENDEDRUNNER"})
                if (E.contains(F) && !E[F].is_string()) return std::string("EXEC ") + F + " must be a string";
            if (E.contains("RECOMMENDEDRUNNER") && E.contains("GUEST") && E["GUEST"].is_array() && !E["GUEST"].empty())
                return "EXEC RECOMMENDEDRUNNER is a game's: a runner entry recommends no runner";
            for (const char *F : {"GUEST", "ARGS"})
                if (E.contains(F) && !E[F].is_null() && !StrArray(E[F])) return std::string("EXEC ") + F + " must be a list of strings";
            for (const char *F : {"PREFIX_GENERATE", "UNIFIED_RUNTIME"})
                if (E.contains(F) && !E[F].is_boolean()) return std::string("EXEC ") + F + " must be true or false";
            //A prefix runner's guest: GUEST_ROOTS {%Anchor%: the guest (Windows) path} — what a package's %GameDir%,
            //%SysDir32%, … are inside it — and DRIVES {drive: layout path}, where each drive letter lives in its layout.
            for (const char *F : {"GUEST_ROOTS", "DRIVES"})
                if (E.contains(F))
                {
                    if (!E[F].is_object()) return std::string(F) + " must be an object of paths";
                    for (const auto &[K, V] : E[F].items())
                        if (!V.is_string()) return std::string(F) + "." + K + " must be a path";
                }
            if (E.contains("GUEST_ROOTS"))
                for (const auto &[K, V] : E["GUEST_ROOTS"].items())
                {
                    if (K.size() < 3 || K.front() != '%' || K.back() != '%') return "GUEST_ROOTS keys are %Anchor%s ('" + K + "' is not)";
                    //A guest path is on a drive (C:\x), or spelled from a variable: %RuntimePath% for a guest that IS the
                    //runtime, another anchor, a VAR. Anything else ("n64/x", "/opt/x") is no place in any guest.
                    const std::string G = V.get<std::string>();
                    const bool OnDrive = G.size() >= 2 && std::isalpha(static_cast<unsigned char>(G[0])) && G[1] == ':';
                    if (!OnDrive && (G.empty() || G.front() != '%'))
                        return "GUEST_ROOTS " + K + " is '" + G + "' — a guest path is on a drive DRIVES lays out (C:\\…) or starts at %RuntimePath%";
                    //An anchor on a drive the runner does not lay out would land at a literal "E:" folder.
                    if (OnDrive)
                    {
                        bool Mapped = false;
                        if (E.contains("DRIVES"))
                            for (const auto &[D, To] : E["DRIVES"].items())
                                Mapped |= D.size() == 2 && D[1] == ':' && std::tolower(static_cast<unsigned char>(D[0])) == std::tolower(static_cast<unsigned char>(G[0]));
                        if (!Mapped) return "GUEST_ROOTS " + K + " is on drive " + G.substr(0, 2) + ", which DRIVES does not lay out";
                    }
                }
            //Anchors may be spelled from each other, never in a circle: "%A%" = "%A%\\x" (or A from B from A) has no
            //place — resolving it would only grow. A runner is shared JSON; refuse it here, before any launch reads it.
            if (E.contains("GUEST_ROOTS"))
            {
                const auto &Roots = E["GUEST_ROOTS"];
                std::map<std::string, int> State;                          // 1 = on the path, 2 = done
                std::string Cycle;
                std::function<bool(const std::string &)> Acyclic = [&](const std::string &A) -> bool {
                    State[A] = 1;
                    for (const std::string &Dep : VarSubst::TokenKeys(Roots[A].get<std::string>()))
                    {
                        const std::string D = "%" + Dep + "%";
                        if (!Roots.contains(D)) continue;
                        if (State[D] == 1) { Cycle = A + " → " + D; return false; }
                        if (State[D] == 0 && !Acyclic(D)) return false;
                    }
                    State[A] = 2;
                    return true;
                };
                for (const auto &[K, V] : Roots.items())
                    if (State[K] == 0 && !Acyclic(K)) return "GUEST_ROOTS anchors are spelled from each other in a circle (" + Cycle + ")";
            }
            if (E.contains("TILE"))
            {
                const auto &Ti = E["TILE"];
                if (!Ti.is_object()) return "TILE must be an object";
                for (const char *F : {"UID", "PARENTUID", "TITLE"})
                    if (Ti.contains(F) && !Ti[F].is_string()) return std::string("TILE.") + F + " must be a string";
                if (Ti.contains("META") && !Ti["META"].is_object()) return "TILE.META must be an object";
                if (Ti.contains("COVER") && !Ti["COVER"].is_object()) return "TILE.COVER must be {FILE, SOURCE, SIZE}";
                if (Ti.contains("COVER"))
                {
                    //A cover folds whole (one image), so it names its file itself.
                    const ordered_json &C = Ti["COVER"];
                    if (!C.contains("FILE")) return "TILE.COVER needs its FILE (a cover replaces the one beneath it whole)";
                    if (C.contains("FILE") && (!C["FILE"].is_string() || C["FILE"].get<std::string>().empty()))
                        return "TILE.COVER.FILE must be a file name";
                    if (C.contains("FILE"))
                        if (const std::string Why = FileNameFault(C["FILE"].get<std::string>()); !Why.empty()) return "TILE.COVER " + Why;
                    if (C.contains("SOURCE") && !C["SOURCE"].is_string()) return "TILE.COVER.SOURCE must be a CID (a string)";
                }
            }
        }
    }
    else if (T == "KEEP")
    {
        if (!P.is_object()) return "KEEP must be {address: true | false | options}";
        for (const auto &[K, V] : P.items())
        {
            //What a package keeps is the user's files and registry. A variable's value is never kept: what a user
            //picks lives in the instance, so a VARS/ address has nothing to keep.
            const std::string Ns = K.substr(0, K.find('/'));
            if (Ns != "FILES" && Ns != "REG") return "KEEP address '" + K + "' must be in FILES or REG";
            if (!V.is_boolean() && !V.is_object()) return "KEEP." + K + " must be true, false or {NAME, CLOUD, ARCH}";
            //ARCH: the bitness of the program that reads the key, as on a REG layer. A 32-bit program's HKLM\Software
            //is a different key (under Wow6432Node), so a key kept there names its view; without it nothing is kept.
            if (V.is_object() && V.contains("ARCH"))
            {
                const auto &Ar = V["ARCH"];
                if (Ns != "REG") return "KEEP address '" + K + "': ARCH is for a registry key";
                if (!StrArray(Ar) || Ar.empty() || Ar.size() > 2) return "KEEP." + K + ".ARCH must be a list of \"32\" and/or \"64\"";
                for (const auto &A : Ar) if (A != "32" && A != "64") return "KEEP." + K + ".ARCH must be a list of \"32\" and/or \"64\"";
                if (Ar.size() == 2 && Ar[0] == Ar[1]) return "KEEP." + K + ".ARCH names one bitness twice";
            }
            if (Ns == "REG")
            {
                //A key (backslashes, as on a REG layer, 07) or a value of it (<key>#<value>, 13), from a hive.
                std::string Key = K.size() > 4 ? K.substr(4) : std::string();
                if (const size_t H = Key.rfind('#'); H != std::string::npos) Key = Key.substr(0, H);
                std::vector<std::string> Seg;
                for (size_t S0 = 0, E; S0 <= Key.size(); S0 = E + 1)
                {
                    E = Key.find('\\', S0);
                    if (E == std::string::npos) E = Key.size();
                    Seg.push_back(LowerAscii(Key.substr(S0, E - S0)));
                }
                static const std::set<std::string> Hives = {"hkcu", "hklm", "hkcr", "hku", "hkey_current_user", "hkey_local_machine", "hkey_classes_root", "hkey_users"};
                //A value is kept with its key: at value level a KEEP only takes back (false), never keeps (13 §13.1).
                if (K.find('#', K.rfind('\\') == std::string::npos ? 0 : K.rfind('\\')) != std::string::npos
                    && !(V.is_boolean() && !V.get<bool>()))
                    return "KEEP address '" + K + "' keeps one value: a value is kept with its key (KEEP the key; take values back with false)";
                //(REG alone, the whole registry, is the validator's to refuse, with its reason)
                if (!Key.empty() && !Hives.count(Seg[0]))
                    return "KEEP address '" + K + "' must start at a hive, keys separated by backslashes (REG/HKCU\\Software\\X)";
                for (const std::string &G : Seg)
                    if (G.empty() && !Key.empty()) return "KEEP address '" + K + "' has an empty key name";
                //ARCH places the 32-bit view, as on a REG layer; a kept address never names it by hand.
                if (Seg.size() >= 3 && Seg[1] == "software" && Seg[2] == "wow6432node")
                    return "KEEP address '" + K + "' must not name Software\\Wow6432Node (ARCH [\"32\"] keeps the key there)";
                if (!(V.is_boolean() && !V.get<bool>()) && !(V.is_object() && V.contains("ARCH"))
                    && Seg.size() >= 2 && (Seg[0] == "hklm" || Seg[0] == "hkey_local_machine") && Seg[1] == "software")
                    return "KEEP address '" + K + "' needs ARCH ([\"32\"] for a 32-bit program, as on its REG layer): "
                           "a 32-bit program's HKLM\\Software is a different key";
            }
            //A pattern (* or ?) names files in ONE folder: only a FILES address, only in its last segment.
            if (HasWildcard(K))
            {
                if (K.rfind("FILES/", 0) != 0) return "KEEP address '" + K + "': a pattern (* ?) is only for FILES";
                std::string Parent = K.substr(0, K.find_last_of('/'));
                if (HasWildcard(Parent)) return "KEEP address '" + K + "': a pattern (* ?) may only be in the last segment";
                if (K.back() == '/') return "KEEP address '" + K + "': a pattern names files, not a folder";
            }
        }
    }
    else if (T == "INTO")
    {
        if (!StrArray(P) || P.empty()) return "INTO must be a non-empty list of node CIDs (what the part goes into)";
        if (L.contains("RECOMMENDED") && !L["RECOMMENDED"].is_boolean()) return "INTO RECOMMENDED must be true or false (the part ticked by default there)";
        for (const auto &M : P) if (M.get<std::string>().empty()) return "INTO names an empty node CID";
    }
    return std::string();
}

} // namespace

std::string CheckNode(const nlohmann::ordered_json &J, const std::string &NodeId, const std::string &Label)
{
    const std::string Tag = "node '" + NodeId + "'" + (Label.empty() || Label == NodeId ? std::string() : " (" + Label + ")");
    if (!J.is_object()) return Tag + ": not an object";
    static const std::set<std::string> Fields = { "CID", "LABEL", "POS", "COMMENT", "VARIANT", "SECTION", "LAYERS", "GEN10" };
    //a gen 10 node, lowered as it was read (NodeGraph::ReadNodeBytes): why it did not read, when it did not
    if (J.contains("GEN10") && J["GEN10"].is_object() && J["GEN10"].contains("ERROR")) return Tag + ": " + Str(J["GEN10"]["ERROR"]);
    if (J.contains("RECOMMENDED"))
        return Tag + ": RECOMMENDED is the entry's (\"RECOMMENDED\": true on its EXEC entry) or, for a part, its INTO layer's";
    for (const auto &[K, V] : J.items())
        if (!Fields.count(K)) return Tag + ": unknown field '" + K + "' (a node is CID LABEL VARIANT SECTION LAYERS)";
    if (J.contains("LABEL") && !J["LABEL"].is_string()) return Tag + ": LABEL must be a string";
    if (J.contains("VARIANT") && (!J["VARIANT"].is_string() || J["VARIANT"].get<std::string>().empty()))
        return Tag + ": VARIANT must be a non-empty name";
    //SECTION: where a graft sits in the pre-launch graft tree, a path ("Soundtrack", "Mods/Graphics"; '/' nests).
    if (J.contains("SECTION") && (!J["SECTION"].is_string() || J["SECTION"].get<std::string>().empty()))
        return Tag + ": SECTION must be a non-empty path";
    if (!J.contains("LAYERS") || !J["LAYERS"].is_array()) return Tag + ": LAYERS must be a list";
    if (!J.contains("GEN10"))                                              // CIDS: gen 10's, written only by its reader
        for (const auto &L : J["LAYERS"]) if (L.is_object() && (L.contains("CIDS") || L.contains("MAP"))) return Tag + ": a CIDS or MAP layer is gen 10's (a node file never holds one)";
    for (size_t I = 0; I < J["LAYERS"].size(); ++I)
    {
        const std::string Why = CheckLayer(J["LAYERS"][I]);
        if (!Why.empty()) return Tag + ": layer " + std::to_string(I) + " — " + Why;
    }
    //A part's INTO layers open its list (what it goes into comes before what it brings): an INTO after any other layer
    //would read as a part that is half applied before it knows where.
    bool Leading = true;
    for (size_t I = 0; I < J["LAYERS"].size(); ++I)
    {
        const bool Into = Fold::TypeOf(J["LAYERS"][I]) == "INTO";
        if (Into && !Leading) return Tag + ": layer " + std::to_string(I) + " — INTO layers must open the list (what a part goes into comes first)";
        Leading = Leading && Into;
    }
    return std::string();
}

nlohmann::ordered_json LowerNode(const nlohmann::ordered_json &J, const std::string &NodeId)
{
    ordered_json Out = ordered_json::array();
    if (!CheckNode(J, NodeId).empty()) return Out;
    for (const auto &L : J["LAYERS"])
    {
        const std::string T = Fold::TypeOf(L);
        ordered_json Ops = ordered_json::array();
        if (VfsType(T))
        {
            Ops.push_back(ContentOp(T, Str(L[T]), FilesPath(L), L.value("SOURCE", ordered_json()),
                                    L.value("SIZE", ordered_json()), ordered_json(), L.value("BASE_SOURCES", ordered_json()),
                                    L.value("DESCRIPTION", ordered_json()), Str(L.value("NAME", ordered_json())), ordered_json(),
                                    L.contains("DECODED") && L["DECODED"].is_boolean() && L["DECODED"].get<bool>()));
            if (T == "CIDS") Ops.back()["CIDS"] = { {"SUB", L.value("SUB", -1)}, {"PART", L.value("PART", 0)}, {"NODE", NodeId} };
            if (T == "CIDS" && L.contains("MEMBERS")) Ops.back()["CIDS"]["MEMBERS"] = L["MEMBERS"];   // (members taken out of a container of another node)
            if (T == "MAP") Ops.back()["MAP"] = { {"PART", L.value("PART", 0)}, {"NODE", NodeId} };
        }
        else if (T == "EDIT")
            for (const auto &O : L["EDIT"]) Ops.push_back(EditOp(O, FilesPath(L)));
        else if (T == "REG")
        {
            //No ARCH (a node folded without being checked: CheckLayer requires one) is the key as named.
            const ordered_json Arches = (L.contains("ARCH") && !L["ARCH"].empty()) ? L["ARCH"] : ordered_json::array({ nullptr });
            for (const auto &A : Arches) EmitRegPaths(L, A, Ops);
        }
        else if (T == "DLL")
        {
            for (const auto &[N, O] : L["DLL"].items())
                if (O.is_string()) Ops.push_back({ {"TYPE", "DllOverride"}, {"DLLOVERRIDE", N + "=" + O.get<std::string>()} });
        }
        else if (T == "VARS")
        {
            for (const auto &[K, D] : L["VARS"].items())
            {
                ordered_json V = { {"TYPE", "CustomVar"}, {"KEY", K} };
                for (const auto &[F, X] : D.items()) V[F] = X;
                Ops.push_back(std::move(V));
            }
        }
        else if (T == "KEEP")
        {
            for (const auto &[A, V] : L["KEEP"].items())
                if (!V.is_boolean() || V.get<bool>()) for (auto &O : PersistOps(A, V)) Ops.push_back(std::move(O));
        }
        for (auto &O : Ops)
        {
            if (L.contains("WHEN") && O.value("TYPE", std::string()) != "CustomVar") O["WHEN"] = L["WHEN"];
            Out.push_back(std::move(O));
        }
    }
    return Out;
}

nlohmann::ordered_json LowerEntry(const nlohmann::ordered_json &E, const std::string &Label)
{
    ordered_json L = ordered_json::object();
    if (!E.is_object()) return L;
    if (!Label.empty()) L["LABEL"] = Label;                          // the entry's key (09): the engine names it so
    const bool Runner = E.contains("GUEST") && E["GUEST"].is_array() && !E["GUEST"].empty();
    if (Runner)
    {
        L["HOST"] = E.value("HOST", ordered_json(""));
        L["GUEST"] = E["GUEST"];
        L["EXECUTABLE"] = E.value("EXE", ordered_json(""));
        L["ARGS"] = E.contains("ARGS") && E["ARGS"].is_array() ? E["ARGS"] : ordered_json::array();
        for (const char *F : {"CONTENT_ROOT", "PREFIX_GENERATE", "UNIFIED_RUNTIME", "GUEST_ROOTS", "DRIVES", "WORKDIR"})
            if (E.contains(F)) L[F] = E[F];
    }
    else
    {
        L["PLATFORM"] = E.value("HOST", ordered_json(""));
        if (E.contains("EXE")) L["CONTENTPATH"] = E["EXE"];
        if (E.contains("ARGS") && E["ARGS"].is_array()) L["EXEARGS"] = E["ARGS"];
        for (const char *F : {"WORKDIR", "RECOMMENDEDRUNNER"})
            if (E.contains(F)) L[F] = E[F];
    }
    return L;
}

bool UserOwned(const nlohmann::ordered_json &Keep, const std::string &Address)
{
    if (!Keep.is_object()) return false;
    const std::string A = LowerAscii(Address);
    size_t Best = 0;
    bool Owned = false, Any = false;
    for (const auto &[K, V] : Keep.items())
    {
        std::string Kl = LowerAscii(K);
        while (!Kl.empty() && Kl.back() == '/') Kl.pop_back();
        const std::string Hashless = A.substr(0, A.find('#'));
        //A registry key holds its values (#) and its subkeys (\): REG/<key>\<subkey>#<value>.
        const bool Covers = A == Kl || A.rfind(Kl + "/", 0) == 0 || A.rfind(Kl + "#", 0) == 0
                         || (A.rfind("reg/", 0) == 0 && A.rfind(Kl + "\\", 0) == 0)
                         || (HasWildcard(Kl) && Kl.rfind('/') != std::string::npos && Hashless.rfind('/') != std::string::npos
                             && Kl.substr(0, Kl.rfind('/')) == Hashless.substr(0, Hashless.rfind('/'))
                             && WildcardMatch(Kl.substr(Kl.rfind('/') + 1), Hashless.substr(Hashless.rfind('/') + 1)));   // a pattern keep: player*.hki, files in its own folder
        if (!Covers || (Any && Kl.size() < Best)) continue;
        Best = Kl.size(); Any = true;
        Owned = !(V.is_boolean() && !V.get<bool>());
    }
    return Owned;
}

std::string KeptUnder(const nlohmann::ordered_json &Keep, const std::string &Address)
{
    if (!Keep.is_object()) return std::string();
    //Normalised first ("a/../Saves", "./Saves", "a//b" are the places they name); the launch judges the RESOLVED path
    //again (FileEdits::KeptPathMet), which also sees a place spelled from another anchor or a variable.
    std::string A = LowerAscii(std::filesystem::path(Address).lexically_normal().generic_string());
    while (!A.empty() && A.back() == '/') A.pop_back();
    for (const auto &[K, V] : Keep.items())
    {
        if (V.is_boolean() && !V.get<bool>()) continue;                  // a take-back keeps nothing
        std::string Kl = LowerAscii(K);
        while (!Kl.empty() && Kl.back() == '/') Kl.pop_back();
        Kl = Kl.substr(0, Kl.find('#'));                                  // a kept key lives in its file
        if (HasWildcard(Kl))
        {
            //A pattern keeps matching files in one folder: the Delete meets it on one of those files, or on that
            //folder or anything holding it.
            const std::string Dir = Kl.substr(0, Kl.rfind('/'));
            const size_t S = A.rfind('/');
            if ((S != std::string::npos && A.substr(0, S) == Dir && WildcardMatch(Kl.substr(Kl.rfind('/') + 1), A.substr(S + 1)))
                || A == Dir || Dir.rfind(A + "/", 0) == 0)
                return K;
            continue;
        }
        //The kept address itself, anything inside it (a kept folder is served live, taken back or not), or a folder
        //holding it.
        if (A == Kl || A.rfind(Kl + "/", 0) == 0 || Kl.rfind(A + "/", 0) == 0) return K;
    }
    return std::string();
}

std::string EditAddress(const nlohmann::ordered_json &Op, const std::string &Target)
{
    const std::string Mode = Str(Op.value("MODE", ordered_json()));
    //A keyed op's address names its key — a ConfigWrite's within its section: FILES/<file>#[section]KEY.
    const std::string Section = Mode == "ConfigWrite" ? Str(Op.value("SECTION", ordered_json())) : std::string();
    return "FILES/" + Target + (Mode == "ConfigWrite" || Mode == "JsonSet" || Mode == "XmlSet" || Mode == "LineFlag"
                                ? "#" + Section + Str(Op.value("KEY", ordered_json())) : std::string());
}

namespace {

//A removal made in its turn (a Delete: how gen 10 lowers a node's "path": null, 25.3) is the mount's, not an edit after it:
//every layer beneath it hides its path (as a LEAVE hides what it leaves out), so what the removing node gives at that path
//(after the Delete, inside a folder it removes) and what later layers give stay, and a chain laid layer by layer shows the
//files the format means. Under a kept address too: the hidden places are the package's own layers beneath, and the user's
//copy lives in the write layer above them, so a removal in its turn touches nothing of the user's (a Delete made through
//the mount would land in their store: that is what the launch refuses). Not a Delete an option decides at launch (its
//WHEN): an edit after the mount, as before, marked KEPT (and refused) where it reaches the user's state.
bool MadeInTurn(const ordered_json &O)
{
    return O.is_object() && Str(O.value("MODE", ordered_json())) == "Delete" && !O.contains("WHEN");
}

//Path into a list of removed places, unless one of them already covers it: itself, or a folder above it, by the name as
//written. (Exact, as the builder, the proof and the mount on Linux match names: a folder "Data" does not cover
//"data/x.txt", nor "README.TXT" "readme.txt". Letter case is to be decided as a whole.) Held: the places held.
void HideAlso(std::vector<std::string> &Hide, std::set<std::string> &Held, const std::string &Path)
{
    std::string L = Path;
    while (!L.empty() && L.back() == '/') L.pop_back();
    if (L.empty()) return;
    for (size_t S = 0;; ++S)
    {
        S = L.find('/', S);
        if (Held.count(L.substr(0, S))) return;
        if (S == std::string::npos) break;
    }
    Held.insert(L);
    Hide.push_back(Path);
}

//A content layer seen through one TAKE, as mounts: (the path inside the layer, the FILES address it lands at, what of it
//is hidden). Each selection keeps the part of the layer it covers — the whole layer when it lies inside the selection,
//the selection alone when that lies inside the layer — named as TAKE names it (left-stripped, renamed). Empty: nothing
//is taken. Hide: the addresses below Addr a LEAVE left out (gen 10's TAKE false), carried to where the take puts them;
//a selection inside one of them takes nothing.
struct Mount
{
    std::string Src, Addr;
    std::vector<std::string> Hide;
};

//A at Base or below it, in any ASCII case (as files are matched: a LEAVE spelt "data/v.txt" leaves out "Data/v.txt")
bool Under(const std::string &A, const std::string &Base)
{
    const std::string La = LowerAscii(A), Lb = LowerAscii(Base);
    return La == Lb || La.rfind(Lb + "/", 0) == 0;
}

std::vector<Mount> ApplyTake(const std::vector<Mount> &In, const ordered_json &Take)
{
    if (Take.is_null()) return In;                                       // (no TAKE: all; an empty one: nothing)
    std::vector<Mount> Out;
    const auto Add = [&](Mount M) {
        for (auto &O : Out)
            if (O.Src == M.Src && O.Addr == M.Addr)
            {
                for (auto &H : M.Hide) if (std::find(O.Hide.begin(), O.Hide.end(), H) == O.Hide.end()) O.Hide.push_back(std::move(H));
                return;
            }
        Out.push_back(std::move(M));
    };
    for (const auto &M : In)
    {
        const std::string &Src = M.Src, &A = M.Addr;
        for (const auto &Sel : Take)
        {
            const bool Pair = Sel.is_array() && Sel.size() == 2;
            const std::string S = Pair ? Str(Sel[0]) : Sel.is_string() ? Sel.get<std::string>() : std::string();
            const std::string Ns = S.substr(0, S.find('/'));
            if (Ns != "FILES") continue;                                    // facts are not files
            std::string Base = S;
            while (!Base.empty() && Base.back() == '/') Base.pop_back();
            const bool Contents = !Pair && Base.size() != S.size();
            const ordered_json One = ordered_json::array({ Sel });
            //what the mount hides, where this selection puts it (a hidden place it does not take is not shown anyway);
            //spelt below the selection as the selection spells it, so a hide in another case maps like the files it hides
            const auto Hides = [&](const std::string &Within) {
                std::vector<std::string> H;
                for (const auto &X : M.Hide)
                    if (Under(X, Within))
                        if (auto T = Fold::TakeView(One, Within + X.substr(Within.size()))) H.push_back(*T);
                return H;
            };
            if (A == Base || A.rfind(Base + "/", 0) == 0)                   // the layer lies inside the selection
            {
                if (Contents && A == Base) Add({ Src, Ns, Hides(A) });
                else if (auto T = Fold::TakeView(One, A)) Add({ Src, *T, Hides(A) });
            }
            else if (Base.rfind(A + "/", 0) == 0)                           // the selection lies inside the layer
            {
                if (std::any_of(M.Hide.begin(), M.Hide.end(), [&](const std::string &X) { return Under(Base, X); })) continue;   // left out
                const std::string Rest = Base.substr(A.size() + 1);
                std::string To;
                if (Pair)
                {
                    To = Str(Sel[1]);
                    if (To.rfind(Ns + "/", 0) != 0) To = Ns + "/" + To;
                }
                else To = Contents ? Ns : Ns + "/" + Base.substr(Base.rfind('/') + 1);
                Add({ Src.empty() ? Rest : Src + "/" + Rest, To, Hides(Base) });
            }
        }
    }
    return Out;
}

//A LEAVE (gen 10's TAKE false) over the mounts: one lying inside a left-out place is gone; a left-out place inside one
//is hidden in it (VidyaGodFS's per-layer hide: the layers below show there).
std::vector<Mount> ApplyLeave(std::vector<Mount> In, const ordered_json &Leave)
{
    std::vector<Mount> Out;
    for (auto &M : In)
    {
        bool Gone = false;
        for (const auto &L : Leave)
        {
            std::string B = L.is_string() ? L.get<std::string>() : std::string();
            while (!B.empty() && B.back() == '/') B.pop_back();
            if (B != "FILES" && B.rfind("FILES/", 0) != 0) continue;        // facts are not files
            if (Under(M.Addr, B)) { Gone = true; break; }
            if (Under(B, M.Addr) && std::none_of(M.Hide.begin(), M.Hide.end(), [&](const std::string &X) { return Under(B, X); }))
                M.Hide.push_back(B);
        }
        if (!Gone) Out.push_back(std::move(M));
    }
    return Out;
}

//Through a whole view ([TAKE, TARGET(, LEAVE)] steps, innermost first): each step's leave-out, its take, then its
//placement — the addresses (and what is hidden) end in the root's namespace.
std::vector<Mount> ApplyView(std::vector<Mount> Ms, const ordered_json &View)
{
    const auto Placed = [](const std::string &A, const std::string &At) { return "FILES/" + Fold::PlaceUnder(A.size() > 6 ? A.substr(6) : std::string(), At); };
    for (const auto &Step : View)
    {
        if (Step.size() == 3 && Step[2].is_array()) Ms = ApplyLeave(std::move(Ms), Step[2]);
        Ms = ApplyTake(Ms, Step[0]);
        const std::string At = Str(Step[1]);
        if (At.empty()) continue;
        for (auto &M : Ms)
        {
            M.Addr = Placed(M.Addr, At);
            for (auto &H : M.Hide) H = Placed(H, At);
        }
    }
    return Ms;
}

} // namespace

std::vector<std::pair<size_t, nlohmann::ordered_json>> ContentOps(const Fold::Plan &P, bool RemovalHides)
{
    std::vector<std::pair<size_t, ordered_json>> Out;
    const auto Cid = [](const Fold::Item &I) { return I.Source.is_string() ? I.Source.get<std::string>() : std::string(); };
    //What a delta can be built over (named by its SOURCE): a zip, a delta's rebuilt archive, a single file (a disc image).
    const auto Carries = [](const Fold::Item &I) { return I.Kind == "ZIP" || I.Kind == "DELTA" || I.Kind == "FILE" || I.Kind == "CODED"; };
    //Where each content item mounts: whole at its target, or (seen through a TAKE) the submounts its takes leave —
    //none when nothing of it is taken.
    struct Shape { std::string Path; std::optional<ordered_json> Mounts; bool Shown = true; std::vector<std::string> Hide; };
    std::vector<Shape> Sh(P.Seq.size());
    for (size_t J = 0; J < P.Seq.size(); ++J)
    {
        const Fold::Item &I = P.Seq[J];
        if (I.Kind == "EDIT") continue;
        Sh[J].Path = (VarSubst::RuntimeSourced(I.Payload) || I.Dir.empty())
                   ? I.Payload
                   : ContentFile::Path(I.Dir, I.Payload, Cid(I)).generic_string();   // '/' on every host: the plan is
                                                                                    // data; a bumped name when versions share it
        if (I.View.is_null()) continue;
        //Seen through TAKE: only what is taken mounts, where TAKE puts it — as submounts (the FS's "src:dst" view of
        //a source). A FILE's submount places the file itself at a path ("its name:the path"), so a TAKE can rename it.
        const std::string Name = std::filesystem::path(I.Payload).filename().string();
        const std::string OwnAddr = I.Own.empty() ? std::string("FILES") : "FILES/" + I.Own;
        std::vector<Mount> Ms;
        //The source is the file as it sits on disk (a bumped name when versions share it); the address keeps the
        //name the node gives it, which is what TAKE selects and places.
        if (I.Kind == "FILE") Ms.push_back({ std::filesystem::path(Sh[J].Path).filename().string(), OwnAddr + "/" + Name, {} });
        else if (I.Kind == "VIEW" || I.Kind == "TREE") Ms.push_back({ std::string(), OwnAddr, {} });   // a folder of files, like an archive
        else if (I.Kind == "CODED")
        {   //one file, its NAME: taken or not (a coded stream is mounted whole, at its own target)
            Sh[J].Shown = !ApplyView({ { std::string(), OwnAddr + "/" + I.Name, {} } }, I.View).empty();
            continue;
        }
        else Ms.push_back({ std::string(), OwnAddr, {} });
        Ms = ApplyView(Ms, I.View);
        Sh[J].Shown = !Ms.empty();
        //what a LEAVE hides of it (guest paths, like a submount's destination)
        for (const auto &M : Ms)
            for (const auto &H : M.Hide)
            {
                const std::string G = H.size() > 6 ? H.substr(6) : std::string();
                if (!G.empty() && std::find(Sh[J].Hide.begin(), Sh[J].Hide.end(), G) == Sh[J].Hide.end()) Sh[J].Hide.push_back(G);
            }
        //seen through leave-outs alone (no step takes): it mounts whole at its target, as it would with none
        if (std::none_of(I.View.begin(), I.View.end(), [](const ordered_json &St) { return St.is_array() && !St.empty() && !St[0].is_null(); })) continue;
        ordered_json Mounts = ordered_json::array();
        for (const auto &M : Ms)
            Mounts.push_back(M.Src + ":" + (M.Addr.size() > 6 ? M.Addr.substr(6) : std::string()));   // strip "FILES/"
        Sh[J].Mounts = std::move(Mounts);
    }
    //A file a delta in this launch reads is mounted even when no TAKE shows it — for its bytes only, once, unless it
    //is shown somewhere already (one CID is one file). A zip, a delta or a single file has bytes a delta can read.
    std::set<std::string> Have;
    for (size_t J = 0; J < P.Seq.size(); ++J) if ((Carries(P.Seq[J]) || P.Seq[J].Kind == "VIEW" || P.Seq[J].Kind == "TREE") && Sh[J].Shown && !Cid(P.Seq[J]).empty()) Have.insert(Cid(P.Seq[J]));
    std::vector<bool> BytesOnly(P.Seq.size(), false);
    std::vector<std::string> Want;
    //What a coded stream names (its content) is bytes and never a file of the game (04): every layer
    //carrying one of those CIDs mounts for its bytes only, wherever it is placed, whatever a TAKE would show — for every
    //coded layer of the launch, shown or not (an earlier build's stream, read only as a later delta's base, still names
    //its own content). Only what coded layers name directly: a content that is a delta keeps its bases as any delta does.
    std::set<std::string> CodedNames;
    const auto Named = [&](const Fold::Item &I, std::vector<std::string> &To) {
        if (I.BaseSources.is_array()) for (const auto &C : I.BaseSources) if (C.is_string()) To.push_back(C.get<std::string>());
        if (I.Kind == "CODED" && I.Sides.is_array()) for (const auto &C : I.Sides) if (C.is_string()) To.push_back(C.get<std::string>());   // its side inputs: bytes, read
    };
    for (size_t J = 0; J < P.Seq.size(); ++J)
        if (P.Seq[J].Kind == "CODED" && P.Seq[J].BaseSources.is_array())     // (its content only: a side input may be a file of the game too)
            for (const auto &C : P.Seq[J].BaseSources) if (C.is_string()) CodedNames.insert(C.get<std::string>());
    for (size_t J = 0; J < P.Seq.size(); ++J)
        if (Carries(P.Seq[J]) && CodedNames.count(Cid(P.Seq[J]))) { Sh[J].Shown = false; Have.erase(Cid(P.Seq[J])); }   // a stream inside a stream too
    //A view a tree of the launch reads is that tree's file source, never a folder of its own (a disc's files appear as
    //the install the tree makes of them, not beside it)
    std::set<std::string> TreeNames;
    for (size_t J = 0; J < P.Seq.size(); ++J)
        if (P.Seq[J].Kind == "TREE" && Sh[J].Shown) { std::vector<std::string> T; Named(P.Seq[J], T); TreeNames.insert(T.begin(), T.end()); }   // (a tree a TAKE leaves out hides nothing)
    for (size_t J = 0; J < P.Seq.size(); ++J)
        if (P.Seq[J].Kind == "VIEW" && TreeNames.count(Cid(P.Seq[J]))) { Sh[J].Shown = false; Have.erase(Cid(P.Seq[J])); }
    for (size_t J = 0; J < P.Seq.size(); ++J)
        if ((P.Seq[J].Kind == "DELTA" || P.Seq[J].Kind == "CODED" || P.Seq[J].Kind == "VIEW" || P.Seq[J].Kind == "TREE") && Sh[J].Shown) Named(P.Seq[J], Want);   // a view reads its content, a tree its bases
    while (!Want.empty())
    {
        const std::string C = Want.back();
        Want.pop_back();
        if (!Have.insert(C).second) continue;
        for (size_t J = 0; J < P.Seq.size(); ++J)
            if ((Carries(P.Seq[J]) || P.Seq[J].Kind == "VIEW" || P.Seq[J].Kind == "TREE") && Cid(P.Seq[J]) == C)
            {
                BytesOnly[J] = true;                                         // (a view or a tree: read for its files)
                //a delta read for its bytes needs its bases; a coded stream or a view, its content; a tree, its bases
                if (P.Seq[J].Kind == "DELTA" || P.Seq[J].Kind == "CODED" || P.Seq[J].Kind == "VIEW" || P.Seq[J].Kind == "TREE") Named(P.Seq[J], Want);
                break;
            }
    }
    //The removals made in their turn, where each is in the sequence (MadeInTurn, and a map's: its chain's, Fold's Removes):
    //the layers beneath each hide its path.
    std::vector<std::pair<size_t, std::string>> Removals;
    for (size_t J = 0; RemovalHides && J < P.Seq.size(); ++J)
        if (P.Seq[J].Kind == "EDIT" && P.Seq[J].Ops.is_array()
            && std::any_of(P.Seq[J].Ops.begin(), P.Seq[J].Ops.end(), [](const ordered_json &O) { return MadeInTurn(O); }))
            Removals.emplace_back(J, P.Seq[J].Target);
        else if (P.Seq[J].Kind == "MAP")                                     //a map stands for its chain: what its chain removes
            for (const std::string &R : P.Seq[J].Removes) Removals.emplace_back(J, R);
    for (size_t J = 0; J < P.Seq.size(); ++J)
    {
        const Fold::Item &I = P.Seq[J];
        if (I.Kind == "EDIT") continue;
        if (!Sh[J].Shown)
        {
            if (!BytesOnly[J]) continue;                                      // nothing of it is taken, nothing reads it
            ordered_json L = ContentOp(I.Kind, Sh[J].Path, I.Target, I.Source, I.Size, ordered_json(), I.BaseSources, I.Description, I.Name, I.Sides, I.Decoded);
            L["BYTES_ONLY"] = true;
            Out.emplace_back(J, std::move(L));
            continue;
        }
        ordered_json L = ContentOp(I.Kind, Sh[J].Path, I.Target, I.Source, I.Size, Sh[J].Mounts ? *Sh[J].Mounts : ordered_json(),
                                   I.BaseSources, I.Description, I.Name, I.Sides, I.Decoded);
        if (I.Kind == "CIDS") { L["CIDS"] = I.Files; L["CIDS"]["NODE"] = I.From; L["CIDS"]["FOLDERS"] = P.Dirs; }   // gen 10: which of the node file's lists; where storage is
        if (I.Kind == "MAP") { L["MAP"] = I.Files; L["MAP"]["NODE"] = I.From; }   // gen 10: which root of the node's map
        //A re-provided copy (05 §5.4): the places later layers of its composition rewrite stay with the layers below it.
        //Guest paths, like a submount's destination (substituted with it).
        //And what a LEAVE leaves out of it (gen 10's TAKE false): those places too show what is below.
        std::vector<std::string> Hide = I.Except;
        for (const auto &H : Sh[J].Hide) if (std::find(Hide.begin(), Hide.end(), H) == Hide.end()) Hide.push_back(H);
        if (!Hide.empty()) L["HIDE"] = Hide;
        Out.emplace_back(J, std::move(L));
    }
    //Each removal once, on the content op laid last before it (REMOVES: gone from every layer of this plan up to and with that
    //op, never from one laid after it), the plan's first op marked PLAN_START: the mount's spec holds them as one list
    //(VidyaGodFS layerspec.h Removal, ManifestModel::SpecRemovals), not a copy in every layer beneath. A removal with nothing
    //laid before it removes nothing. (A path a folder removed at the same place already covers is not named again.)
    if (!Out.empty() && !Removals.empty())
    {
        Out.front().second["PLAN_START"] = true;
        std::map<size_t, std::pair<std::vector<std::string>, std::set<std::string>>> On;   // carrier (index in Out) -> its removals
        for (const auto &[R, Path] : Removals)
        {
            const auto It = std::lower_bound(Out.begin(), Out.end(), R, [](const auto &E, size_t V) { return E.first < V; });
            if (It == Out.begin()) continue;
            auto &[List, Held] = On[static_cast<size_t>(std::prev(It) - Out.begin())];
            HideAlso(List, Held, Path);
        }
        for (auto &[K, V] : On) Out[K].second["REMOVES"] = V.first;
    }
    return Out;
}

nlohmann::ordered_json LowerPlan(const Fold::Plan &P, bool RemovalHides)
{
    ordered_json Out = ordered_json::array();

    //Package-owned inside a user-owned subtree: re-applied after the user's state is restored. A registry value is
    //inside its key (REG/<key>#<value>) and inside every key above it (\).
    const auto TakenBack = [&](const std::string &Address) {
        std::string Parent = Address;
        const bool Reg = Address.rfind("REG/", 0) == 0;
        const size_t Hash = Reg ? Parent.rfind('#') : Parent.find('#');
        if (Hash != std::string::npos) Parent = Parent.substr(0, Hash);
        const std::string Pl = LowerAscii(Parent);
        bool Inside = false;
        for (const auto &[K, V] : P.Keep.items())
        {
            std::string Kl = LowerAscii(K);
            while (!Kl.empty() && Kl.back() == '/') Kl.pop_back();
            if (V.is_boolean() && !V.get<bool>()) continue;
            if (Pl.rfind(Kl + "/", 0) == 0 || (Reg && Hash != std::string::npos && (Pl == Kl || Pl.rfind(Kl + "\\", 0) == 0)))
                Inside = true;
        }
        return Inside && !UserOwned(P.Keep, Address);
    };

    std::map<size_t, ordered_json> Content;           // a content item's op, by its place in the sequence
    for (auto &[J, Op] : ContentOps(P, RemovalHides)) Content.emplace(J, std::move(Op));
    for (size_t J = 0; J < P.Seq.size(); ++J)
    {
        const Fold::Item &I = P.Seq[J];
        if (I.Kind == "EDIT")
        {
            for (const auto &O : I.Ops)
            {
                ordered_json L = EditOp(O, I.Target);
                const std::string Addr = EditAddress(O, I.Target);
                //An EDIT applies to the value beneath it: the composed files, so after the mount. On a user-owned
                //address it is the package's default — applied while the user has no saved copy of the file.
                //(A BinaryPatch always runs after the mount.) A removal made in its turn is not an edit: the layers
                //beneath it hide its path in the mount (ContentOps), so nothing laid after it is removed with them.
                if (L["TYPE"] == "FileEdit")
                {
                    if (MadeInTurn(O)) continue;
                    L["OVERRIDE"] = true;
                    //A Delete never reaches the user's state (a removal in a kept folder would be stored with their
                    //saves): one that would is carried with the kept address it meets, and the launch refuses it.
                    if (Str(O.value("MODE", ordered_json())) == "Delete")
                    {
                        if (const std::string K = KeptUnder(P.Keep, Addr); !K.empty()) L["KEPT"] = K;
                    }
                    else if (UserOwned(P.Keep, Addr)) L["IF_UNSAVED"] = true;
                }
                Out.push_back(std::move(L));
            }
            continue;
        }
        if (const auto It = Content.find(J); It != Content.end()) Out.push_back(std::move(It->second));
    }
    //The folded registry, one RegEdit per (architecture, key, ownership) — values in fold order within a key. A value
    //is judged by its own address (REG/<key>#<value>): one the package takes back inside a kept key (UserPatch's
    //options in a key whose volumes are the user's) goes to the key's OVERRIDE RegEdit, re-applied after the user's
    //state is restored.
    std::map<std::string, ordered_json> ByKey;
    std::vector<std::string> KeyOrder;
    for (const auto &[K, V] : P.Reg)
    {
        const std::string Arch = V.Arch.is_null() ? std::string() : Str(V.Arch);
        const std::string A = "REG/" + V.Path + "#" + V.Name;
        const bool Over = TakenBack(A);
        const std::string Kk = Arch + '\x1f' + LowerAscii(V.Path) + '\x1f' + (Over ? "o" : "b");
        auto It = ByKey.find(Kk);
        if (It == ByKey.end())
        {
            ordered_json R = { {"TYPE", "RegEdit"}, {"REGPATH", V.Path}, {"KEYVALUES", ordered_json::object()} };
            if (!V.Arch.is_null()) R["ARCHITECTURE"] = V.Arch;
            if (Over) R["OVERRIDE"] = true;
            It = ByKey.emplace(Kk, std::move(R)).first;
            KeyOrder.push_back(Kk);
        }
        It->second["KEYVALUES"][V.Name] = V.Value;
    }
    for (const auto &[K, V] : P.RegKeys)
    {
        const std::string Arch = V.first.is_null() ? std::string() : Str(V.first);
        const std::string Kk = Arch + '\x1f' + LowerAscii(V.second) + '\x1f' + "b";
        if (ByKey.count(Kk) || ByKey.count(Kk.substr(0, Kk.size() - 1) + "o")) continue;
        ordered_json R = { {"TYPE", "RegEdit"}, {"REGPATH", V.second}, {"KEYVALUES", ordered_json::object()} };
        if (!V.first.is_null()) R["ARCHITECTURE"] = V.first;
        ByKey.emplace(Kk, std::move(R));
        KeyOrder.push_back(Kk);
    }
    for (const auto &K : KeyOrder) Out.push_back(ByKey[K]);
    for (const auto &[N, O] : P.Dll.items())
        if (O.is_string()) Out.push_back({ {"TYPE", "DllOverride"}, {"DLLOVERRIDE", N + "=" + O.get<std::string>()} });
    for (const auto &[K, D] : P.Decls.items())
    {
        ordered_json V = { {"TYPE", "CustomVar"}, {"KEY", K} };
        if (D.is_object()) for (const auto &[F, X] : D.items()) V[F] = X;
        Out.push_back(std::move(V));
    }
    for (const auto &[A, V] : P.Keep.items())
        if (!V.is_boolean() || V.get<bool>()) for (auto &O : PersistOps(A, V)) Out.push_back(std::move(O));
    return Out;
}

} // namespace NodeLower
