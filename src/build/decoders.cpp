#include "decoders.h"
#include "plan.h"
#include "hasher.h"
#include "decoders_json.h"                                  // (generated: resources/builder/decoders.json as a string)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <cstring>
#include <map>
#include <regex>
#include <set>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace Build
{

namespace {

struct Rules
{
    uint64_t Min = 4096;
    unsigned Depth = 8;
    std::vector<std::pair<std::string, bool>> Decoders;       // (encoding, list-only), best first
    std::map<std::string, std::set<uint32_t>> Versions;       // an encoding whose row names its versions: only those are tried
    std::map<std::string, std::vector<std::string>> EncExt;
    std::vector<std::string> PlainMagic, PlainExt, UndecodedExt;
    std::vector<std::pair<std::string, std::string>> Unreadable;
    // (a format's mark and its name; "also": further fixed marks the format has, each at its place in the first 64
    // bytes. MechWarrior 2's project is "PROJ" and "DDIT" at 12: "PROJ" alone also opens a help text)
    struct Mark { std::string Head, Type; std::vector<std::pair<size_t, std::string>> Also; };
    std::vector<Mark> UndecodedMagic;
    std::set<std::string> ImageEncs, SideAbsentNone;
    std::set<std::string> FallbackEncs;
    struct JoinRow { std::regex Pattern; std::vector<std::string> Next; uint64_t Start = 2, End = UINT64_MAX; };
    std::vector<std::pair<std::string, std::vector<JoinRow>>> Joins;   // (encoding, its rows in order), in the file's order
    struct SideRule { std::regex Pattern; std::vector<std::vector<std::string>> Slots; bool ByName = false; };   // (ByName: the plugin cannot tell its file by its bytes; the name picks it)
    std::map<std::string, SideRule> Sides;                   // encoding -> where its side inputs are
    std::vector<std::regex> SideProviders;
    Rules()
    {
        const nlohmann::json J = nlohmann::json::parse(DecodersJson);
        auto Unhex = [](const std::string &H) { std::string B; for (size_t I = 0; I + 1 < H.size(); I += 2) B += static_cast<char>(std::stoi(H.substr(I, 2), nullptr, 16)); return B; };
        Min = J["decode_min"].get<uint64_t>();
        Depth = J["decode_depth"].get<unsigned>();
        for (const auto &D : J["decoders"])
        {
            Decoders.emplace_back(D["enc"].get<std::string>(), D["mode"] == "list");
            // ("versions": the plugin versions the builder may use. USER 12-28: no fallback. A version that models or keeps
            // what it cannot make again is not tried behind a newer one that is exact or refuses: ZSTD 1 behind ZSTD 2)
            if (D.contains("versions")) for (const auto &V : D["versions"]) Versions[D["enc"].get<std::string>()].insert(V.get<uint32_t>());
        }
        for (auto It = J["enc_ext"].begin(); It != J["enc_ext"].end(); ++It) EncExt[It.key()] = It.value().get<std::vector<std::string>>();
        for (const auto &H : J["plain_magic_hex"]) PlainMagic.push_back(Unhex(H.get<std::string>()));
        PlainExt = J["plain_ext"].get<std::vector<std::string>>();
        UndecodedExt = J["undecoded_ext"].get<std::vector<std::string>>();
        for (const auto &M : J["undecoded_magic"])
        {
            Mark K{ Unhex(M["hex"].get<std::string>()), M["type"].get<std::string>(), {} };
            if (M.contains("also")) for (const auto &A : M["also"]) K.Also.emplace_back(A["at"].get<size_t>(), Unhex(A["hex"].get<std::string>()));
            UndecodedMagic.push_back(std::move(K));
        }
        for (const auto &U : J["unreadable"]) Unreadable.emplace_back(U["enc"].get<std::string>(), U["message"].get<std::string>());
        for (const auto &E : J["image_encs"]) ImageEncs.insert(E.get<std::string>());
        for (const auto &E : J["fallback_encs"]) FallbackEncs.insert(E.get<std::string>());
        // (Python's re syntax as the migration proved it; these patterns read alike as ECMAScript)
        for (auto It = J["side_rules"].begin(); It != J["side_rules"].end(); ++It)
            Sides[It.key()] = { std::regex(It.value()["pattern"].get<std::string>(), std::regex::icase),
                                It.value()["candidates"].get<std::vector<std::vector<std::string>>>(),
                                It.value().contains("by_name") && It.value()["by_name"].is_boolean() && It.value()["by_name"].get<bool>() };
        for (const auto &X : J["side_providers"]) SideProviders.emplace_back(X.get<std::string>(), std::regex::icase);
        for (const auto &X : J["side_absent_none"]) SideAbsentNone.insert(X.get<std::string>());
        if (J.contains("join_rules"))
            for (auto It = J["join_rules"].begin(); It != J["join_rules"].end(); ++It)
            {
                std::vector<JoinRow> Rows;
                for (const auto &X : It.value())
                {
                    JoinRow Rw{ std::regex(X["pattern"].get<std::string>(), std::regex::icase), X["next"].get<std::vector<std::string>>() };
                    if (X.contains("start")) Rw.Start = X["start"].get<uint64_t>();
                    if (X.contains("end")) Rw.End = X["end"].get<uint64_t>();
                    Rows.push_back(std::move(Rw));
                }
                Joins.emplace_back(It.key(), std::move(Rows));
            }
    }
};
const Rules &R() { static const Rules X; return X; }

std::string Lower(std::string S) { std::transform(S.begin(), S.end(), S.begin(), [](unsigned char C) { return std::tolower(C); }); return S; }
bool EndsWith(const std::string &S, const std::string &E) { return S.size() >= E.size() && S.compare(S.size() - E.size(), E.size(), E) == 0; }
bool StartsWith(const unsigned char *H, size_t N, const std::string &M) { return N >= M.size() && std::memcmp(H, M.data(), M.size()) == 0; }
uint64_t U(const unsigned char *H, size_t At, int K) { uint64_t V = 0; for (int I = 0; I < K; ++I) V |= uint64_t(H[At + I]) << (8 * I); return V; }

// An AppImage's ELF (a container: its SquashFS), tree2's appimage_type: the magic at 8 ("AI" type 1 or 2).
bool AppImage(const unsigned char *H, size_t N) { return N >= 11 && H[0] == 0x7f && H[1] == 'E' && H[8] == 'A' && H[9] == 'I' && (H[10] == 1 || H[10] == 2); }

// tree2's plain_head: a file no plugin is asked about, by its first bytes or its name. An FMOD bank (RIFF "FEV ") and
// an XMemCompress'd Xbox file wear a plain magic and are containers; a plain magic is no answer for a file named as a
// container (a Troika VPK begins with its first member's bytes).
bool PlainHead(const unsigned char *H, size_t N, const std::string &Path)
{
    const std::string L = Lower(Path);
    if ((N >= 12 && std::memcmp(H + 8, "FEV ", 4) == 0) || (N >= 4 && std::memcmp(H, "\x0f\xf5\x12\xee", 4) == 0)) return false;
    bool Named = false;
    for (const auto &E : R().UndecodedExt) if (EndsWith(L, E)) { Named = true; break; }
    bool Magic = false;
    for (const auto &M : R().PlainMagic) if (StartsWith(H, N, M)) { Magic = true; break; }
    if (Magic && !AppImage(H, N) && !Named) return true;
    for (const auto &E : R().PlainExt) if (EndsWith(L, E)) return true;
    return false;
}

// posixpath.normpath of a relative path ("." when nothing is left)
std::string NormPath(const std::string &P)
{
    std::vector<std::string> Out;
    size_t I = 0;
    while (I <= P.size())
    {
        size_t J = P.find('/', I);
        if (J == std::string::npos) J = P.size();
        const std::string Part = P.substr(I, J - I);
        if (Part == "..") { if (!Out.empty() && Out.back() != "..") Out.pop_back(); else Out.push_back(Part); }
        else if (!Part.empty() && Part != ".") Out.push_back(Part);
        I = J + 1;
    }
    std::string R;
    for (const std::string &X : Out) { if (!R.empty()) R += '/'; R += X; }
    return R.empty() ? std::string(".") : R;
}

// A rule's template with Python's \g<N> groups put in
std::string Expand(const std::string &T, const std::smatch &M)
{
    std::string R;
    for (size_t I = 0; I < T.size();)
    {
        if (T.compare(I, 3, "\\g<") == 0)
        {
            const size_t E = T.find('>', I);
            if (E != std::string::npos) { const size_t G = std::stoul(T.substr(I + 3, E - I - 3)); if (G < M.size()) R += M[G].str(); I = E + 1; continue; }
        }
        R += T[I++];
    }
    return R;
}

struct BytesSource : ByteSource                              // a Flat as the plugins read it
{
    const unsigned char *P; uint64_t N;
    BytesSource(const unsigned char *Pp, uint64_t Nn) : P(Pp), N(Nn) {}
    ssize_t pread(void *Buf, size_t K, uint64_t Off) override
    {
        if (Off >= N) return 0;
        const size_t C = static_cast<size_t>(std::min<uint64_t>(K, N - Off));
        std::memcpy(Buf, P + Off, C);
        return static_cast<ssize_t>(C);
    }
    uint64_t size() const override { return N; }
};

struct FlatSource : BytesSource                             // a side file, its mapping kept alive
{
    std::shared_ptr<Flat> F;
    explicit FlatSource(std::shared_ptr<Flat> X) : BytesSource(X->P, X->N), F(std::move(X)) {}
};
std::vector<std::shared_ptr<ByteSource>> SideSources(const std::vector<SideFile> &S)
{
    std::vector<std::shared_ptr<ByteSource>> R;
    for (const SideFile &X : S) R.push_back(std::make_shared<FlatSource>(X.Bytes));
    return R;
}

int ReadFrom(void *Src, uint64_t At, void *Buf, size_t N)     // vg_reader's read
{
    return static_cast<ByteSource *>(Src)->preadAll(Buf, N, At) ? VG_OK : VG_ERR;
}

} // namespace

// How much of a member's address names each container it is in, innermost first: through each "#ENC:" from the last
// back to the first, then 0 (the package's root; the only one for a file that is no member)
static std::vector<size_t> MemberRoots(const std::string &Path)
{
    std::vector<size_t> Out;
    for (size_t H = Path.rfind('#'); H != std::string::npos; H = H ? Path.rfind('#', H - 1) : std::string::npos)
    {
        size_t C = H + 1;
        while (C < Path.size() && (std::isupper(static_cast<unsigned char>(Path[C])) || std::isdigit(static_cast<unsigned char>(Path[C])) || Path[C] == '_')) ++C;
        if (C > H + 1 && C < Path.size() && Path[C] == ':') Out.push_back(C + 1);
    }
    Out.push_back(0);
    return Out;
}

std::optional<std::vector<std::vector<std::string>>> SideCandidates(const std::string &Enc, const std::string &Path)
{
    const auto It = R().Sides.find(Enc);
    if (It == R().Sides.end()) return std::nullopt;
    const size_t Slash = Path.rfind('/');
    const std::string Dir = Slash == std::string::npos ? std::string() : Path.substr(0, Slash);
    const std::string Name = Slash == std::string::npos ? Path : Path.substr(Slash + 1);
    std::smatch M;
    if (!std::regex_search(Name, M, It->second.Pattern)) return std::nullopt;
    std::vector<std::vector<std::string>> Out;
    for (const auto &Slot : It->second.Slots)
    {
        std::vector<std::string> Qs;
        for (const std::string &T : Slot)
        {
            const std::string X = Expand(T, M);
            const size_t H = X.find('#');
            const std::string File = X.substr(0, H), Mem = H == std::string::npos ? std::string() : X.substr(H);
            auto Ask = [&](const std::string &Q) { if (std::find(Qs.begin(), Qs.end(), Q + Mem) == Qs.end()) Qs.push_back(Q + Mem); };   // (one place named two ways is asked once)
            if (File.compare(0, 2, ":/") == 0)
            {   // ":/x": from the root of each container the file is inside, the innermost first (a console image's file
                // system holds its own dictionary, Tears of the Kingdom 12-28; a file in a pack in that file system finds
                // it one container out), then from the package's root
                const std::string In = NormPath(File.substr(2));
                if (In == "." || In == ".." || In.compare(0, 3, "../") == 0) continue;   // (never out of the container)
                for (size_t Root : MemberRoots(Path)) Ask(Path.substr(0, Root) + In);
                continue;
            }
            const std::string Q = NormPath(!File.empty() && File[0] == '/' ? File.substr(1) : Dir.empty() ? File : Dir + "/" + File);
            if (Q == "." || Q == ".." || Q.compare(0, 3, "../") == 0) continue;   // (never above the root)
            Ask(Q);
        }
        Out.push_back(std::move(Qs));
    }
    return Out;
}

bool SideProvider(const std::string &Path)
{
    return std::any_of(R().SideProviders.begin(), R().SideProviders.end(), [&](const std::regex &X) { return std::regex_search(Path, X); });
}

bool IsPlain(const unsigned char *Head, size_t N, const std::string &Path) { return PlainHead(Head, N, Path); }

bool FallbackEnc(const std::string &Enc) { return R().FallbackEncs.count(Enc) != 0; }

std::vector<JoinSet> JoinSets(const std::string &Name, size_t Most)
{
    std::vector<JoinSet> Out;
    for (const auto &[Enc, Rows] : R().Joins)
        for (const auto &Rw : Rows)
        {
            std::smatch M;
            if (!std::regex_match(Name, M, Rw.Pattern)) continue;
            JoinSet Js;
            Js.Enc = Enc;
            for (const std::string &T : Rw.Next)
            {   // (each template runs the volume number from start to end, then hands over to the next one)
                for (uint64_t N = Rw.Start; N <= Rw.End && Js.Next.size() < Most; ++N)
                {
                    std::string S;
                    for (size_t I = 0; I < T.size();)
                    {
                        if (T.compare(I, 3, "\\g<") == 0)
                        {   // \g<k>: capture group k of the first volume's name
                            const size_t E = T.find('>', I);
                            if (E == std::string::npos) { S += T[I++]; continue; }
                            const unsigned G = static_cast<unsigned>(std::stoul(T.substr(I + 3, E - I - 3)));
                            if (G < M.size()) S += M[G].str();
                            I = E + 1;
                        }
                        else if (T.compare(I, 2, "{n") == 0 && T.find('}', I) != std::string::npos)
                        {   // {n}, {n:2} (padded to 2 digits), {n:w2} (padded to the width of group 2)
                            const size_t E = T.find('}', I);
                            const std::string Spec = T.substr(I + 2, E - I - 2);
                            size_t Width = 0;
                            if (Spec.size() > 2 && Spec[0] == ':' && Spec[1] == 'w') { const unsigned G = static_cast<unsigned>(std::stoul(Spec.substr(2))); Width = G < M.size() ? static_cast<size_t>(M[G].length()) : 0; }
                            else if (Spec.size() > 1 && Spec[0] == ':') Width = std::stoul(Spec.substr(1));
                            std::string Num = std::to_string(N);
                            if (Num.size() < Width) Num.insert(0, Width - Num.size(), '0');
                            S += Num;
                            I = E + 1;
                        }
                        else S += T[I++];
                    }
                    Js.Next.push_back(std::move(S));
                    if (Rw.End == UINT64_MAX && Js.Next.size() >= Most) break;
                }
            }
            Out.push_back(std::move(Js));
            break;                                           // (this encoding's first row that matches)
        }
    return Out;
}

bool Recognises(const std::string &Enc, const unsigned char *B, uint64_t Size)
{
    BytesSource Bs(B, Size);
    vg_reader Rd{ &Bs, Size, &ReadFrom };
    for (const vg_plugin *const *P = vg_plugins; *P; ++P) if (Enc == (*P)->name && (*P)->recognise(&Rd) == 1) return true;
    return false;
}
// The bytes of a record that are kept stream, parse, model or corrections, as the plugin that wrote it counts them
// (vg_plugin::record_kept, plugin ABI 2): 0 for a record of layout and parameters only; every bit set for a record
// its own plugin does not read, which counts as kept in full. Nothing: this plugin version cannot say.
std::optional<uint64_t> RecordKept(const std::string &Enc, uint32_t Version, const unsigned char *Rec, uint64_t Size)
{
    const vg_plugin *Pl = plugins::Find(Enc, Version);
    if (!Pl || !Pl->record_kept) return std::nullopt;
    BytesSource Bs(Rec, Size);
    vg_reader Rd{ &Bs, Size, &ReadFrom };
    return Pl->record_kept(&Rd);
}
bool DiscEnc(const std::string &Enc) { return R().ImageEncs.count(Enc) != 0; }

namespace {
bool Named(const std::string &Enc, const std::string &Path)
{
    const auto It = R().Sides.find(Enc);
    if (It == R().Sides.end() || !It->second.ByName) return false;
    const size_t Slash = Path.rfind('/');
    return std::regex_search(Slash == std::string::npos ? Path : Path.substr(Slash + 1), It->second.Pattern);
}
}

uint64_t DecodeMin() { return R().Min; }
unsigned DecodeDepth() { return R().Depth; }

Detection Detect(const unsigned char *B, uint64_t Size, const std::string &Path, const SideFinder &Find, const std::string &SelfCid, bool Force)
{
    Detection D;
    if ((Size < R().Min && !Force) || PlainHead(B, static_cast<size_t>(std::min<uint64_t>(Size, 64)), Path)) return D;
    const std::string L = Lower(Path);
    BytesSource Bs(B, Size);
    vg_reader Rd{ &Bs, Size, &ReadFrom };
    std::vector<std::string> Errors;
    std::string Missing;                                      // the first side input not found (a rule's encoding and slot)
    std::set<std::string> Recognised;
    bool Settled = false;                                     // some version read it and found no container in it
    for (const auto &[Enc, ListOnly] : R().Decoders)
    {
        // (what this encoding's versions say is weighed together: when one of them reads the file and finds nothing in
        // it, or refuses it as a file its format cannot be, another version's missing side input or refusal is no gap.
        // An InstallShield volume that is only a header: ISCAB 2 lists it empty, ISCAB 1 wants a .hdr it has not got)
        std::vector<std::string> EncErrors;
        std::string EncMissing;
        bool EncSettled = false;
        if (const auto It = R().EncExt.find(Enc); It != R().EncExt.end())
            if (std::none_of(It->second.begin(), It->second.end(), [&](const std::string &E) { return EndsWith(L, E); })) continue;
        // every version of this encoding the build has, newest first
        std::vector<const vg_plugin *> Ps;
        const auto Allowed = R().Versions.find(Enc);
        for (const vg_plugin *const *P = vg_plugins; *P; ++P)
            if (Enc == (*P)->name && (Allowed == R().Versions.end() || Allowed->second.count((*P)->version))) Ps.push_back(*P);
        std::sort(Ps.begin(), Ps.end(), [](const vg_plugin *A, const vg_plugin *X) { return A->version > X->version; });
        for (const vg_plugin *P : Ps)
        {
            // (a format with no mark of its own, Far Cry 2's .dat beside its .fat, a VGAGRAPH beside its VGAHEAD, is
            // picked by its name: its side files and its listing then decide)
            const bool ByBytes = P->recognise(&Rd) == 1;
            if (!ByBytes && !Named(Enc, Path)) continue;
            Recognised.insert(Enc);
            if (!ListOnly && !(P->nsides ? P->decode_sides != nullptr : P->decode != nullptr)) continue;
            // the sets of side files to try (one empty set for a format without them), best first
            std::vector<std::vector<SideFile>> Sets(1);
            if (P->nsides)
            {
                const auto Cands = SideCandidates(Enc, Path);
                if (!Cands) { if (!R().Sides.count(Enc)) EncErrors.push_back(Enc + ": reads side inputs and no rule says where"); continue; }
                if (Cands->size() != P->nsides) { EncErrors.push_back(Enc + ": its rule names " + std::to_string(Cands->size()) + " side inputs, the plugin reads " + std::to_string(P->nsides)); continue; }
                if (!Find) { EncErrors.push_back(Enc + ": reads side inputs and none were offered"); continue; }
                std::vector<std::vector<SideFile>> Slots;
                for (size_t S = 0; S < Cands->size(); ++S)
                {
                    std::vector<SideFile> Got;
                    std::set<std::string> Seen{ SelfCid };
                    for (const std::string &Q : (*Cands)[S])
                        for (SideFile &X : Find(Q)) if (X.Bytes && Seen.insert(X.Cid).second) Got.push_back(std::move(X));
                    if (Got.empty())
                    {
                        std::string Or;
                        for (const std::string &Q : (*Cands)[S]) Or += (Or.empty() ? "" : " or ") + Q;
                        if (EncMissing.empty() && !R().SideAbsentNone.count(Enc)) EncMissing = Enc + ": side input " + std::to_string(S + 1) + " not found (" + (Or.empty() ? "no place" : Or) + ")";
                        Slots.clear();
                        break;
                    }
                    Slots.push_back(std::move(Got));
                }
                if (Slots.empty()) continue;
                // their combinations in order (the first slot's best with the second's best first), at most 8
                Sets.clear();
                std::vector<size_t> At(Slots.size(), 0);
                while (Sets.size() < 8)
                {
                    std::vector<SideFile> Set;
                    for (size_t S = 0; S < Slots.size(); ++S) Set.push_back(Slots[S][At[S]]);
                    Sets.push_back(std::move(Set));
                    size_t S = Slots.size();
                    while (S-- > 0) { if (++At[S] < Slots[S].size()) break; At[S] = 0; }
                    if (S == static_cast<size_t>(-1)) break;
                }
            }
            for (std::vector<SideFile> &Set : Sets)
            {
            Candidate C; C.P = P; C.Enc = Enc; C.Version = P->version; C.ListOnly = ListOnly;
            std::string Err;
            if (!plugins::List(*P, Bs, C.Members, Err, SideSources(Set)))
            {
                bool Unread = false;
                for (const auto &[E, M] : R().Unreadable) if (E == Enc && Err.find(M) != std::string::npos) Unread = true;
                // (a format picked by its file's name alone that refuses the file: the file is not that format, Far Cry
                // Instincts' .dat beside a .fat of another kind)
                if (Unread) EncSettled = true; else if (ByBytes) EncErrors.push_back(Enc + ": " + Err);
                continue;
            }
            // a listing none of whose members holds a byte is no container (tree2's 12-16 rule)
            if (std::none_of(C.Members.begin(), C.Members.end(), [](const plugins::Member &M) { return M.size > 0; })) { EncSettled = true; continue; }
            C.Sides = std::move(Set);
            D.Ok.push_back(std::move(C));
            break;                                            // (the first set of side files the plugin takes)
            }
        }
        if (EncSettled) Settled = true;
        else
        {
            if (Missing.empty()) Missing = EncMissing;
            Errors.insert(Errors.end(), EncErrors.begin(), EncErrors.end());
        }
    }
    D.Missing = Missing;
    if (!D.Ok.empty()) { D.K = Detection::Container; return D; }
    if (!Missing.empty()) { D.K = Detection::SideMissing; D.Why = Missing; D.Type = Missing.substr(0, Missing.find(':')); return D; }
    if (!Errors.empty()) { D.K = Detection::Refused; D.Why = Errors.front(); D.Type = D.Why.substr(0, D.Why.find(':')); return D; }
    // (a file some version read and found empty of files is plain; so is an InstallShield header no cabinet read as
    // its side input: it is a list of files, not a container of them)
    if (Settled || EndsWith(L, ".hdr")) return D;
    const size_t Head = static_cast<size_t>(std::min<uint64_t>(Size, 64));
    for (const auto &M : R().UndecodedMagic)
    {
        if (!StartsWith(B, Head, M.Head)) continue;
        if (!std::all_of(M.Also.begin(), M.Also.end(), [&](const std::pair<size_t, std::string> &A)
                { return A.first <= Head && StartsWith(B + A.first, Head - A.first, A.second); })) continue;
        D.K = Detection::NoPlugin; D.Type = M.Type; return D;
    }
    return D;
}

std::shared_ptr<Flat> CloseAgain(const std::string &Enc, uint32_t Version, const std::vector<std::shared_ptr<Flat>> &Args,
                                 uint64_t Size, Arena &Scratch)
{
    const vg_plugin *Pl = plugins::Find(Enc, Version);
    if (!Pl || Args.size() < 2) return nullptr;
    for (const auto &X : Args) if (!X) return nullptr;
    std::vector<std::shared_ptr<ByteSource>> Sides;
    for (size_t K = 2; K < Args.size(); ++K) Sides.push_back(std::make_shared<FlatSource>(Args[K]));
    std::string Err;
    const auto Src = plugins::CodedSource(*Pl, std::make_shared<FlatSource>(Args[0]), std::make_shared<FlatSource>(Args[1]), Err, Sides);
    if (!Src || Src->size() != Size) return nullptr;
    if (!Size) return std::make_shared<Flat>(nullptr, 0, -1, false);
    unsigned char *To = Scratch.Take(Size);
    if (!To) return nullptr;
    for (uint64_t At = 0; At < Size;)
    {
        const size_t K = static_cast<size_t>(std::min<uint64_t>(8u << 20, Size - At));
        if (!Src->preadAll(reinterpret_cast<char *>(To) + At, K, At)) { Scratch.Release(To, Size); return nullptr; }
        At += K;
    }
    return std::make_shared<Flat>(To, Size, -1, false);
}

bool DecodeProven(const Candidate &C, const unsigned char *B, uint64_t Size, const std::string &Cid, Arena &Scratch,
                  Decoded *Out, std::string *Error)
{
    // (what the plugin writes goes straight into the version's arena, each of the two in a lane of its own while it
    // is written: its length is known only when the plugin is done)
    struct Sink { Arena::Writer *W; static int Put(void *U, const void *Bf, size_t N) { return static_cast<Sink *>(U)->W->Write(Bf, N) ? VG_OK : VG_ERR; } };
    auto Fail = [&](const std::string &Why) { if (Error) *Error = Why; return false; };
    std::unique_ptr<Arena::Writer> Ws[2];
    if (!Scratch.Open(Ws, 2)) return Fail("no room on the builder's disk");
    Sink Fc{ Ws[0].get() }, Fr{ Ws[1].get() };
    BytesSource Bs(B, Size);
    vg_reader Rd{ &Bs, Size, &ReadFrom };
    vg_writer Wc{ &Fc, &Sink::Put }, Wr{ &Fr, &Sink::Put };
    char E[512] = {};
    const auto Sides = SideSources(C.Sides);
    std::vector<vg_reader> SideRd;
    for (const auto &X : Sides) SideRd.push_back({ X.get(), X->size(), &ReadFrom });
    if (SideRd.size() != C.P->nsides) return Fail(C.Enc + ": reads " + std::to_string(C.P->nsides) + " side input(s), " + std::to_string(SideRd.size()) + " given");
    if ((C.P->nsides ? C.P->decode_sides(&Rd, SideRd.data(), &Wc, &Wr, E, sizeof E) : C.P->decode(&Rd, &Wc, &Wr, E, sizeof E)) != VG_OK)
    {
        Scratch.InVain(C.Enc + "/" + std::to_string(C.Version), Ws[0]->Written() + Ws[1]->Written());
        return Fail(C.Enc + " refused it: " + E);
    }
    auto Content = Ws[0]->Finish(), Record = Ws[1]->Finish();
    Ws[0].reset(); Ws[1].reset();                            // (their lanes are free for the next container)
    if (!Content || !Record) { if (Error) *Error = "the decoded content does not fit the builder's disk"; return false; }
    // (a decode that is then refused gives its bytes back to the disk at once: a container several plugins take for
    // theirs left each one's whole decode in the arena until the commit ended)
    auto Refuse = [&] { Scratch.InVain(C.Enc + "/" + std::to_string(C.Version), Content->N + Record->N); Scratch.Release(Content->P, Content->N); Scratch.Release(Record->P, Record->N); return false; };
    // the proof: the plugin's encoder makes the container again from content + record; its bytes must be Cid's
    // (Cid empty: decoded only, for reading what is inside; nothing made from it is stored as the container)
    if (Cid.empty()) { Out->Enc = C.Enc; Out->Version = C.Version; Out->Content = std::move(Content); Out->Record = std::move(Record); Out->Members = C.Members; return true; }
    Decoded D;
    D.Enc = C.Enc; D.Version = C.Version; D.Content = Content; D.Record = Record;
    if (!ProveDecoded(C, D, Size, Cid, Error)) return Refuse();
    // the members as they lie in the content (list again over the container: its VG_IN_CONTENT extents)
    Out->Enc = C.Enc; Out->Version = C.Version; Out->Content = std::move(Content); Out->Record = std::move(Record);
    Out->Members = C.Members;
    return true;
}

bool ProveDecoded(const Candidate &C, const Decoded &D, uint64_t Size, const std::string &Cid, std::string *Error, std::atomic<uint64_t> *Made)
{
    if (!D.Content || !D.Record) { if (Error) *Error = C.Enc + ": nothing decoded to prove"; return false; }
    const auto Sides = SideSources(C.Sides);
    std::string Err;
    auto Src = plugins::CodedSource(*C.P, std::make_shared<BytesSource>(D.Content->P, D.Content->N), std::make_shared<BytesSource>(D.Record->P, D.Record->N), Err, Sides);
    if (!Src) { if (Error) *Error = C.Enc + ": the rebuild does not start: " + Err; return false; }
    if (Src->size() != Size) { if (Error) *Error = C.Enc + ": the rebuild has " + std::to_string(Src->size()) + " bytes, not " + std::to_string(Size); return false; }
    PieceHasher H;
    std::vector<char> Buf(8 << 20);
    for (uint64_t At = 0; At < Size;)
    {
        const size_t K = static_cast<size_t>(std::min<uint64_t>(Buf.size(), Size - At));
        if (!Src->preadAll(Buf.data(), K, At)) { if (Error) *Error = C.Enc + ": the rebuild does not read"; return false; }
        H.Feed(Buf.data(), K);
        At += K;
    }
    const Hashed Got = H.Finish();
    if (Got.Cid != Cid) { if (Error) *Error = C.Enc + ": the rebuild made other bytes (" + Got.Cid + ")"; return false; }
    if (Made) Made->fetch_add(1);
    return true;
}

} // namespace Build
