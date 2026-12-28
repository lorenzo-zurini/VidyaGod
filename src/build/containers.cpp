#include "plan.h"
#include "keptheap.h"

#include "decoders.h"
#include "parallel.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <set>

#include <fnmatch.h>

// CONTAINERS (spec 29, 6.3): every file a plugin reads is looked into, and what is inside becomes parts of the plan at
// addresses of their own, which are looked into in turn.
//
// What a container becomes is decided here, by address, and nowhere else:
//   closed       a plugin makes it again from its content and its record, both parts of their own; the content is its
//                members and the bytes between them, end to end; each member a part
//   read in place it stays the file it is; each member is ranges of it
//   rejoined     read in place, but one of its members was itself decoded: it is then made of its members and the bytes
//                between them, so the decoded member's bytes are not kept twice
// How a part's BYTES are then held (stored, a copy, the base's) is Resolve's to decide (plan.cpp).

namespace Build
{

namespace {

std::string Lower(std::string X) { std::transform(X.begin(), X.end(), X.begin(), [](unsigned char C) { return std::tolower(C); }); return X; }

std::string MemberAddr(const std::string &A, const std::string &Enc, const std::string &P)
{
    std::string M;
    for (char C : P) { if (C == '#') M += "%23"; else if (C == '\t' || C == '\n' || C == '\r') M += ' '; else M += C; }
    return A + "#" + Enc + ":" + M;
}

std::shared_ptr<Flat> WindowOf(const unsigned char *P, uint64_t N) { return std::make_shared<Flat>(P, N, -1, false); }

// A member as its container's plan finds it, before it is a part of the table.
struct FoundMember
{
    Part P;
    std::vector<std::pair<uint64_t, uint64_t>> Ext;          // ranges of the container, as (at, length): none, a member of the content
};

enum class Verdict { Skip, Waits, Whole, Opened, Coded, Probed, Media };

struct Outcome
{
    Verdict K = Verdict::Skip;
    std::string Why;                                         // Waits: the side input waited for; Whole: why it is kept whole
    bool Undecoded = false, SideMissing = false;             // (Whole: no plugin reads it / a side input not found)
    std::vector<std::string> Refusals;                       // candidates refused before the one taken
    std::string Enc;
    uint32_t Version = 0;
    std::vector<std::pair<std::string, std::string>> Sides;  // its side inputs: (the address found at, CID), in the plugin's order
    std::shared_ptr<Flat> Bytes, Content, Record, Gap;       // the container; its content and record; the bytes between members
    std::vector<FoundMember> Ms;
    std::string ContentCid, RecCid, GapCid;
    // The content, end to end: bytes [A, B) of member Member (a number in Ms), or of the bytes between (NoPart).
    struct Run { uint32_t Member; uint64_t A, B; };
    std::vector<Run> Runs;
    bool OneMember = false;                                  // the content is one of its members, whole
    bool NoRuns = false;                                     // no member lies in the content: all are ranges of the container
    std::vector<std::shared_ptr<Flat>> Trash;                // bytes made while looking into it that nothing keeps (given back when it is applied)
};

class Decoder
{
public:
    Decoder(Plan &P_, Source &Src_, const BaseOf &Base_, const CommitOptions &O_, Arena &Scratch_, CommitResult &R_, std::string *Error_)
        : P(P_), Src(Src_), Base(Base_), O(O_), Scratch(Scratch_), R(R_), Error(Error_) {}
    bool Run();

private:
    Plan &P;
    Source &Src;
    const BaseOf &Base;
    const CommitOptions &O;
    Arena &Scratch;
    CommitResult &R;
    std::string *Error;

    std::unordered_set<std::string> Looked;                  // containers decided, by CID (a copy follows its first)
    std::vector<std::pair<std::string, std::string>> UndecodedSeen;   // (CID, what it is) of each file that looks like a container no plugin reads
    std::array<std::mutex, 64> BytesMu;
    std::mutex WantMu;
    std::set<std::string> Wanted, Asked;                     // side inputs not among the parts: asked of the package's other versions
    std::unordered_map<std::string, uint32_t> FoundAt;       // (WantMu) a side file's address as Find gave it: its part
    std::unordered_map<uint32_t, size_t> OpenOf;             // a container read in place: its entry of P.Opens
    std::atomic<uint64_t> Reused{ 0 };
    std::atomic<uint64_t> Proved{ 0 };                       // decodes the builder proved itself (ProveDecoded)
    struct Wait { uint32_t I; size_t Stamp; };
    std::vector<Wait> Waiting;
    // ---- bytes given back while the version is decoded (26 December; see LetGo)
    std::vector<std::pair<const unsigned char *, uint64_t>> Dead;   // stretches of the arena nothing is made from any more
    std::vector<uint32_t> Again;                             // (WantMu) parts whose bytes were read or made a second time
    std::string MakeFailed;                                  // (WantMu) a part let go that was asked for and not made again: the commit's end
    std::recursive_mutex MakeMu;

    bool Fail(const std::string &Why) { if (Error) *Error = Why; return false; }
    void Example(std::vector<std::string> &V, const std::string &X) { if (V.size() < 5) V.push_back(X); }
    template <class Fn> void Par(size_t N, Fn &&F)
    {
        const unsigned T = std::max(1u, O.Threads ? static_cast<unsigned>(std::min<size_t>(N, O.Threads)) : Parallel::Threads(N));
        Parallel::Run<Parallel::NoState>(N, T, [&](Parallel::NoState &, size_t I) { F(I); });
    }

    std::shared_ptr<Flat> BytesOf(uint32_t I);
    std::shared_ptr<Flat> Make(uint32_t I, unsigned Depth);
    void Gone(const std::shared_ptr<Flat> &F) { if (F && F->N) Dead.emplace_back(F->P, F->N); }
    void LetGo(uint32_t K);
    void Sweep();
    std::vector<SideFile> Find(const std::string &Q);
    std::shared_ptr<Flat> Join(const unsigned char *From, const std::vector<vg_extent> &Ext);
    Outcome PlanOne(uint32_t K, bool Probe, bool Final);
    bool OneMedia(const std::string &Enc, const std::vector<plugins::Member> &Listed, const std::vector<FoundMember> &Ms, std::vector<std::shared_ptr<Flat>> &Trash);
    void MediaAround(uint32_t K, std::string Enc);
    void Joins(const std::vector<uint32_t> &Idx);
    void Unjoin();
    std::unordered_map<uint32_t, std::string> JoinFirst;     // a joined set's part: its first volume's address (what it is detected, and its side rules matched, by)
    std::unordered_map<uint32_t, std::vector<uint32_t>> JoinVols;   // a joined set's part: its volumes, in order
    std::unordered_map<uint32_t, uint32_t> SetOf;            // a volume: the joined set's part it is a range of
    std::unordered_set<uint32_t> WasRange;                   // the volumes that were ranges of a container read in place when their set was joined
    std::unordered_set<uint32_t> Claimed;                    // the volumes of joined sets: never looked at on their own (by part, not by CID: a member with a volume's bytes is still looked into)
    std::unordered_map<std::string, std::string> MediaKeys;   // a container left whole as media, by CID: the encoding that read it (its copies follow)
    bool MediaInside(const std::shared_ptr<Flat> &B, const std::string &Addr, const std::string &Cid, unsigned Depth, std::vector<std::shared_ptr<Flat>> &Trash);
    bool Apply(uint32_t K, Outcome &Oc);
    bool Wave(const std::vector<uint32_t> &Idx, bool Final);
    void AskElsewhere();
    void Rejoin();
    uint32_t Push(FoundMember &&M, uint32_t K, const std::string &Of);
};

// A side file's bytes, kept on its part once read (side files are few; the plans of a wave ask in parallel). One that
// was let go is read again from the source, or made again from what it is made of.
std::shared_ptr<Flat> Decoder::BytesOf(uint32_t I)
{
    {
        std::lock_guard<std::mutex> G(BytesMu[I % BytesMu.size()]);
        Part &X = P.Parts[I];
        if (!X.Bytes && X.S)
        {
            std::string BErr;
            X.Bytes = Src.Bytes(*X.S, &BErr);
            if (X.Bytes) { std::lock_guard<std::mutex> W(WantMu); Again.push_back(I); }
        }
        if (X.Bytes || X.S) return X.Bytes && X.Bytes->N == X.Size ? X.Bytes : nullptr;
    }
    return Make(I, 0);
}

// THE BYTES LET GO (26 December). A container that was decoded is made of other parts from then on: closed by its
// plugin from its content and its record, or joined from its members and the bytes between them. Its own bytes are
// read by nothing more, so they go back to the disk when the wave that decoded it ends, all but the stretches that
// parts still at hand lie in (a content's members are windows into it). A package inside an image inside a package
// lay whole on the builder's disk at every level until the version was committed: Bloodborne's 22 GB held 87.
//
// A part let go that a later container asks for as its side input is made again, from what the plan says it is made
// of, and held to its CID: nothing is decided differently because bytes were given back.
void Decoder::LetGo(uint32_t K)
{
    std::shared_ptr<Flat> B;
    { std::lock_guard<std::mutex> G(BytesMu[K % BytesMu.size()]); B.swap(P.Parts[K].Bytes); }
    Gone(B);
}

std::shared_ptr<Flat> Decoder::Make(uint32_t I, unsigned Depth)
{
    std::lock_guard<std::recursive_mutex> G(MakeMu);
    const Part &X = P.Parts[I];
    auto At = [&](uint32_t J) { std::lock_guard<std::mutex> L(BytesMu[J % BytesMu.size()]); return P.Parts[J].Bytes; };
    if (auto B = At(I)) return B->N == X.Size ? B : nullptr;
    // (a part let go that is not made again ends the commit, saying why: left out, the container that asked for it
    // would be kept whole "for want of a side input", and what is decided would depend on what was given back)
    auto No = [&](const std::string &Why) -> std::shared_ptr<Flat> {
        std::lock_guard<std::mutex> W(WantMu);
        if (MakeFailed.empty()) MakeFailed = X.Addr + " was given back to the disk, is read again, and " + Why;
        return nullptr;
    };
    if (Depth > 64) return No("is made of parts over 64 deep");
    auto Of = [&](uint32_t J) -> std::shared_ptr<Flat> {
        if (J >= P.Parts.size()) return nullptr;
        if (P.Parts[J].S || At(J)) return BytesOf(J);
        return Make(J, Depth + 1);
    };
    std::shared_ptr<Flat> F;
    if (X.How == Part::Joined)
    {
        Gather Gt(Scratch);
        std::vector<std::shared_ptr<Flat>> Hold;
        for (uint32_t J = X.P0; J < X.P0 + X.Pn; ++J)
        {
            const Piece &Pc = P.Pieces[J];
            if (Pc.K != Piece::Own) return No("is not made of this version's parts alone");
            const auto B = Of(Pc.Of);
            if (!B || Pc.A > Pc.B || Pc.B > B->N) return No("a part it is made of does not read");
            Gt.Append(B->P + Pc.A, Pc.B - Pc.A);
            Hold.push_back(B);
        }
        if (Gt.Size() != X.Size) return No("its parts do not add up to its size");
        F = Gt.Finish();
        if (!F) return No("the builder's disk has no room for it");
    }
    else if (X.How == Part::Closed && X.Ref < P.Closings.size())
    {
        const Closing &Cl = P.Closings[X.Ref];
        std::vector<std::shared_ptr<Flat>> Args;
        for (uint32_t J : Cl.Args) { Args.push_back(Of(J)); if (!Args.back()) return No("what its plugin closes it from does not read"); }
        F = CloseAgain(Cl.Enc, Cl.Version, Args, X.Size, Scratch);
        if (!F) return No("its plugin (" + Cl.Enc + ") does not close it again, or the builder's disk has no room for it");
    }
    else return nullptr;                                     // (never decoded: a part with no bytes at hand and no source; not a side input)
    if (F->N != X.Size || HashBytes(F->P, F->N, 1, nullptr).Cid != X.Cid) { Scratch.Release(F->P, F->N); return No("comes out as other bytes"); }
    { std::lock_guard<std::mutex> L(BytesMu[I % BytesMu.size()]); P.Parts[I].Bytes = F; }
    { std::lock_guard<std::mutex> W(WantMu); Again.push_back(I); }
    return F;
}

// What was let go given back to the disk: every stretch of it that no part's bytes at hand lie in. Between waves,
// when nothing reads: the plans of the wave are parts by now.
void Decoder::Sweep()
{
    for (uint32_t I : Again) if (P.Parts[I].How == Part::Closed || P.Parts[I].How == Part::Joined) LetGo(I);
    Again.clear();
    if (Dead.empty()) return;
    R.ScratchPeak = std::max(R.ScratchPeak, Scratch.OnDisk());
    using Stretch = std::pair<uintptr_t, uintptr_t>;
    std::vector<Stretch> Live;
    auto Keep = [&](const std::shared_ptr<Flat> &B) {
        if (B && B->N) Live.emplace_back(reinterpret_cast<uintptr_t>(B->P), reinterpret_cast<uintptr_t>(B->P) + B->N);
    };
    for (const Part &X : P.Parts) Keep(X.Bytes);
    // (a container read in place is read once more when the waves end, to be rejoined)
    for (const Plan::Open &Op : P.Opens) if (!Op.Void && P.Parts[Op.K].How != Part::Joined) Keep(Op.Bytes);
    std::sort(Live.begin(), Live.end());
    size_t W = 0;
    for (const Stretch &L : Live)
    {
        if (W && L.first <= Live[W - 1].second) Live[W - 1].second = std::max(Live[W - 1].second, L.second);
        else Live[W++] = L;
    }
    Live.resize(W);
    for (const auto &[D0, N] : Dead)
    {
        uintptr_t Cur = reinterpret_cast<uintptr_t>(D0);
        const uintptr_t End = Cur + N;
        // (the first live stretch that ends after Cur: they are apart and in order, so their ends are in order too)
        auto It = std::upper_bound(Live.begin(), Live.end(), Cur, [](uintptr_t V, const Stretch &L) { return V < L.second; });
        for (; It != Live.end() && It->first < End; ++It)
        {
            if (It->first > Cur) Scratch.Release(reinterpret_cast<const unsigned char *>(Cur), It->first - Cur);
            Cur = std::max(Cur, It->second);
        }
        if (Cur < End) Scratch.Release(reinterpret_cast<const unsigned char *>(Cur), End - Cur);
    }
    Dead.clear();
    Dead.shrink_to_fit();
}

// Where side inputs are looked for (spec 26.4): every part by its address, any case (the first found wins), and each
// decoded container's members.
std::vector<SideFile> Decoder::Find(const std::string &Q)
{
    std::vector<SideFile> Out;
    const size_t H = Q.find('#');
    const std::string File = Lower(Q.substr(0, H));
    std::vector<uint32_t> Hits;
    if (File.find_first_of("*?[") == std::string::npos)
    {
        if (const auto It = P.ByLower.find(File); It != P.ByLower.end()) Hits.push_back(It->second);
        // (not here: asked of the package's other versions between waves, where parts may be added)
        else if (H == std::string::npos && O.ElsewhereSide) { std::lock_guard<std::mutex> G(WantMu); Wanted.insert(Q); }
    }
    else
    {   // a wildcard: as many folders deep (fnmatch's '*' crosses '/' as Python's does), in path order
        const auto Slashes = std::count(File.begin(), File.end(), '/'), Hashes = std::count(File.begin(), File.end(), '#');
        for (const auto &[A, I] : P.ByLower)
            if (std::count(A.begin(), A.end(), '/') == Slashes && std::count(A.begin(), A.end(), '#') == Hashes && ::fnmatch(File.c_str(), A.c_str(), FNM_NOESCAPE) == 0)
                Hits.push_back(I);
    }
    for (uint32_t Cur : Hits)
    {   // then "#ENC:member" (or "#ENC": a stream's one member) into what was decoded, part by part
        bool Ok = true;
        for (size_t At = H; Ok && At != std::string::npos;)
        {
            const size_t N = Q.find('#', At + 1);
            const std::string Step = Q.substr(At + 1, N == std::string::npos ? std::string::npos : N - At - 1);
            const size_t Colon = Step.find(':');
            const std::string Enc = Step.substr(0, Colon);
            const auto M = P.MembersOf.find(P.Parts[Cur].Addr + "#" + Enc);
            Ok = false;
            if (M != P.MembersOf.end())
            {
                if (Colon == std::string::npos) { if (M->second.size() == 1) { Cur = M->second[0]; Ok = true; } }
                else
                {
                    // (any case, as files at the top are found; a wildcard matches members as it does files)
                    const std::string WantL = Lower(MemberAddr(P.Parts[Cur].Addr, Enc, Step.substr(Colon + 1)));
                    const bool Wild = Step.find_first_of("*?[", Colon + 1) != std::string::npos;
                    for (uint32_t J : M->second)
                        if (Wild ? ::fnmatch(WantL.c_str(), Lower(P.Parts[J].Addr).c_str(), FNM_NOESCAPE) == 0 : Lower(P.Parts[J].Addr) == WantL) { Cur = J; Ok = true; break; }
                }
            }
            At = N;
        }
        if (!Ok) continue;
        if (auto B = BytesOf(Cur))
        {
            { std::lock_guard<std::mutex> G(WantMu); FoundAt.emplace(P.Parts[Cur].Addr, Cur); }
            Out.push_back({ P.Parts[Cur].Addr, P.Parts[Cur].Cid, std::move(B) });
        }
    }
    return Out;
}

// A member's bytes: a window where it lies in one run, else its runs joined once on the builder's disk (a member in
// many runs was joined in memory, a blank Xbox disk image's 8 GiB in one allocation, 23 December). Null: no room.
std::shared_ptr<Flat> Decoder::Join(const unsigned char *From, const std::vector<vg_extent> &Ext)
{
    if (Ext.size() == 1) return WindowOf(From + Ext[0].at, Ext[0].n);
    Gather G(Scratch);
    for (const vg_extent &X : Ext) G.Append(From + X.at, X.n);
    return G.Finish();
}

// ONLY ARCHIVES ARE DECODED (USER 12-18, again 12-27: "images (as in pictures, not disk images) whole, only archives get
// decoded"). A container whose files are one picture, one sound, one film or one font and nothing else is that file in a
// costume: a head and a compressed stream (World of Goo 2's .image: a head, a zstd frame, a KTX texture), a texture
// pack of one texture, a sound export around one .ogg. It is left whole, as the game ships it: nobody replaces a
// member of it, and reading it must not cost its codec. Media is told by its first bytes or its name (decoders.json
// media_magic_hex, media_ext), or by the encoding that reads it being a picture or sound codec (media_encs). The one
// file is looked for through layers read in place here, without decoding anything; a layer that has to be decoded is
// decided when its own turn comes, and the layers read in place around it are then closed again (Apply, Verdict::Media).
// A disc image is absorbed whatever it holds. Two files or more make an archive, of pictures or not.
// Not undone: a layer already DECODED around one that turns out to be media (a gzip of a zstd of a picture): the outer
// stays decoded, the inner whole.
// The one payload of a stream. A stream is one file under compression, encryption or a head, with no name of its own
// (decoders.json stream_encs: zstd, gzip, Yaz0, a head around a zstd frame). An archive names its files, and is an
// archive with one file as with many (USER 12-28: "an archive with just one file is still an archive", then "only real
// archives": a pack holding a single .png is opened, a compressed stream around one texture stays whole). Null: no
// stream, or one that lists no file or several.
static const plugins::Member *StreamPayload(const std::string &Enc, const std::vector<plugins::Member> &Listed)
{
    if (!StreamEnc(Enc)) return nullptr;
    const plugins::Member *One = nullptr;
    for (const plugins::Member &M : Listed) if (M.kind == VG_FILE) { if (One) return nullptr; One = &M; }
    return One;
}

bool Decoder::OneMedia(const std::string &Enc, const std::vector<plugins::Member> &Listed, const std::vector<FoundMember> &Ms, std::vector<std::shared_ptr<Flat>> &Trash)
{
    // (Listed: the files its plugin lists, whatever became of them here: a stream whose payload the disk refused is
    // not looked at)
    if (DiscEnc(Enc) || !StreamPayload(Enc, Listed) || Ms.size() != 1 || !Ms[0].P.Bytes) return false;
    return MediaInside(Ms[0].P.Bytes, Ms[0].P.Addr, Ms[0].P.Cid, 1, Trash);
}

// Whether the file of bytes B at Addr is media, or a container read in place of one file that is. (Bytes joined to
// look go to Trash.)
bool Decoder::MediaInside(const std::shared_ptr<Flat> &B, const std::string &Addr, const std::string &Cid, unsigned Depth, std::vector<std::shared_ptr<Flat>> &Trash)
{
    if (!B || !B->N) return false;
    if (MediaBytes(B->P, static_cast<size_t>(std::min<uint64_t>(B->N, 64)))) return true;
    if (Depth >= DecodeDepth()) return false;
    const Detection D = Detect(B->P, B->N, Addr, [this](const std::string &Q) { return Find(Q); }, Cid, false);
    // (its name says media only where nothing opens it: "x.mod" is a tracker module, or a Neverwinter Nights archive
    // that the ERF plugin reads; one that looks like an archive nobody opens is no picture either)
    if (D.K == Detection::Plain) return MediaName(Addr);
    if (D.K != Detection::Container || D.Ok.empty()) return false;
    const Candidate &C = D.Ok.front();
    if (MediaEnc(C.Enc)) return true;
    if (DiscEnc(C.Enc)) return false;
    const plugins::Member *One = StreamPayload(C.Enc, C.Members);   // (an archive inside, of one file or of many: no picture)
    if (!One || One->where != VG_IN_CONTAINER || One->extents.empty()) return false;   // (in a content not made yet: its own turn decides)
    for (const vg_extent &X : One->extents) if (X.at > B->N || X.n > B->N - X.at) return false;
    const std::shared_ptr<Flat> Mb = Join(B->P, One->extents);
    if (!Mb) return false;
    Trash.push_back(Mb);
    return MediaInside(Mb, MemberAddr(Addr, C.Enc, One->path), HashBytes(Mb->P, Mb->N, 1, nullptr).Cid, Depth + 1, Trash);
}

// One container looked at: detection, decoding, the proof, its members hashed. In parallel with the rest of its wave:
// nothing shared is written, and the parts it reads do not change during a wave. Final: no more parts will come, so a
// container that waited for a side input is decided with the sides found (or kept whole).
Outcome Decoder::PlanOne(uint32_t K, bool Probe, bool Final)
{
    Outcome Oc;
    const Part &It = P.Parts[K];
    std::shared_ptr<Flat> B;
    { std::lock_guard<std::mutex> G(BytesMu[K % BytesMu.size()]); B = It.Bytes; }   // (another plan of the wave may be reading it as its side input: BytesOf)
    if (!B && It.S)
    {
        std::string BErr;
        B = Src.Bytes(*It.S, &BErr);
        // (bytes the source wrote into the arena stay on the part: they are there to the end, and are never made a second
        // time. A file mapped where it is is not kept: one mapping per container in flight)
        unsigned Ln = 0; uint64_t Off = 0;
        if (B && B->N && Scratch.Where(B->P, &Ln, &Off)) { std::lock_guard<std::mutex> G(BytesMu[K % BytesMu.size()]); if (!P.Parts[K].Bytes) P.Parts[K].Bytes = B; else B = P.Parts[K].Bytes; }
    }
    if (!B || B->N != It.Size) return Oc;
    // (a joined set of volumes is what its first volume's name says: the encoding's name gates and side rules are matched
    // against that path)
    const auto Jf = JoinFirst.find(K);
    const Detection D = Detect(B->P, It.Size, Jf == JoinFirst.end() ? It.Addr : Jf->second, [this](const std::string &Q) { return Find(Q); }, It.Cid, It.Provider);
    // (a provider never waits: what others wait for is inside it, and a side inside itself is no side of its own)
    if (!Final && !It.Provider && !D.Missing.empty()) { Oc.K = Verdict::Waits; Oc.Why = D.Missing; return Oc; }
    if (D.K == Detection::SideMissing) { if (!Probe) { Oc.K = Verdict::Whole; Oc.SideMissing = true; Oc.Why = It.Addr + ": " + D.Why; } return Oc; }
    if (Probe && D.K != Detection::Container) return Oc;
    if (D.K == Detection::NoPlugin) { Oc.K = Verdict::Whole; Oc.Undecoded = true; Oc.Why = It.Addr + " (" + D.Type + ")"; return Oc; }
    if (D.K == Detection::Refused) { Oc.K = Verdict::Whole; Oc.Why = It.Addr + ": " + D.Why; return Oc; }
    if (D.K != Detection::Container) return Oc;
    for (const Candidate &C : D.Ok)
    {
        std::vector<FoundMember> Ms;
        auto Member = [&](const std::string &Path) {
            FoundMember M;
            M.P.Addr = MemberAddr(It.Addr, C.Enc, Path); M.P.Depth = static_cast<uint8_t>(It.Depth + 1); M.P.Probe = Probe; M.P.TopLen = It.TopLen;
            M.P.What = Part::Member;
            M.P.Provider = It.Provider || SideProvider(M.P.Addr);
            return M;
        };
        auto Hash = [](FoundMember &M) { const Hashed H = HashBytes(M.P.Bytes->P, M.P.Bytes->N, 1, nullptr); M.P.Cid = H.Cid; M.P.Size = H.Size; };
        Oc.Enc = C.Enc; Oc.Version = C.Version;
        Oc.Sides.clear();
        if (!Probe && MediaEnc(C.Enc)) { Oc.K = Verdict::Media; return Oc; }
        for (const SideFile &X : C.Sides) Oc.Sides.emplace_back(X.Label, X.Cid);
        if (C.ListOnly)
        {   // read in place: the container stays a file, each member ranges of it
            for (const plugins::Member &M : C.Members)
            {
                if (M.kind != VG_FILE || M.where != VG_IN_CONTAINER || M.extents.empty()) continue;
                bool Outside = false;
                uint64_t Len = 0;
                for (const vg_extent &X : M.extents) { if (X.at + X.n > It.Size || X.n == 0) { Outside = true; break; } Len += X.n; }
                if (Outside || Len == 0) continue;
                FoundMember Mi = Member(M.path);
                Mi.P.Bytes = Join(B->P, M.extents);
                if (!Mi.P.Bytes) continue;                   // (the disk refused it: the member is left out, as one out of range is)
                for (const vg_extent &X : M.extents) Mi.Ext.emplace_back(X.at, X.n);
                Hash(Mi);
                Ms.push_back(std::move(Mi));
            }
            if (!Probe && OneMedia(C.Enc, C.Members, Ms, Oc.Trash))
            {
                for (const FoundMember &Mi : Ms) Oc.Trash.push_back(Mi.P.Bytes);   // (a member of several ranges was joined into the arena)
                Oc.K = Verdict::Media;
                return Oc;
            }
            Oc.K = Probe ? Verdict::Probed : Verdict::Opened; Oc.Bytes = B; Oc.Ms = std::move(Ms);
            return Oc;
        }
        Decoded Dd;
        std::string DErr;
        // (a repack of storage the same plugin version made: its content and record as they are. The delta's proof
        // makes the container from them and holds it against its CID, as it does for a fresh decode)
        bool Known = false;
        if (!Probe && O.ReuseDecodes)
        {
            std::vector<std::string> Sc;
            for (const SideFile &X : C.Sides) Sc.push_back(X.Cid);
            Known = Src.KnownDecode(It.Cid, C.Enc, C.Version, Sc, &Dd.Content, &Dd.Record);
            if (Known) { Dd.Enc = C.Enc; Dd.Version = C.Version; Dd.Members = C.Members; Reused.fetch_add(1); }
        }
        // (decoded first; proven below, once it is known to be kept: a picture in a stream is not made a second time
        // through its codec only to be left whole)
        if (!Known && !DecodeProven(C, B->P, It.Size, std::string(), Scratch, &Dd, &DErr)) { if (!Probe) Oc.Refusals.push_back(It.Addr + ": " + DErr); continue; }
        // the members: windows into the content, or ranges of the container as it is
        struct MRun { uint64_t At, N, MemberAt; uint32_t Member; };
        std::vector<MRun> Runs;
        struct Kept { uint64_t At, N; uint32_t Member; };    // (a range member in one run: where it lies in the container)
        std::vector<Kept> Stored;
        bool InB = false, Bad = false, NoRoom = false;
        for (const plugins::Member &M : Dd.Members)
        {
            if (M.kind != VG_FILE) continue;
            if (M.where == VG_IN_CONTAINER)
            {   // a range of the container as it is (a zip's stored member)
                FoundMember Mi = Member(M.path);
                uint64_t Len = 0;
                for (const vg_extent &X : M.extents) { if (X.at + X.n > It.Size) { Bad = true; break; } Len += X.n; }
                if (Bad) break;
                Mi.P.Bytes = Join(B->P, M.extents);
                if (!Mi.P.Bytes) { Bad = NoRoom = true; break; }
                Hash(Mi);
                if (Len) for (const vg_extent &X : M.extents) if (X.n) Mi.Ext.emplace_back(X.at, X.n);
                InB = true;
                if (Len && M.extents.size() == 1) Stored.push_back({ M.extents[0].at, M.extents[0].n, static_cast<uint32_t>(Ms.size()) });
                Ms.push_back(std::move(Mi));
                continue;
            }
            if (M.where != VG_IN_CONTENT) { Bad = true; break; }
            FoundMember Mi = Member(M.path);
            uint64_t Off = 0;
            for (const vg_extent &X : M.extents)
            {
                if (X.at + X.n > Dd.Content->N) { Bad = true; break; }
                Runs.push_back({ X.at, X.n, Off, static_cast<uint32_t>(Ms.size()) });
                Off += X.n;
            }
            if (Bad) break;
            Mi.P.Bytes = Join(Dd.Content->P, M.extents);
            if (!Mi.P.Bytes) { Bad = NoRoom = true; break; }
            Hash(Mi);
            Ms.push_back(std::move(Mi));
        }
        if (Bad) { if (!Probe) Oc.Refusals.push_back(It.Addr + ": " + (NoRoom ? std::string("no room on the builder's disk for its members") : C.Enc + " lists a member outside its content")); if (Dd.Content) Scratch.Release(Dd.Content->P, Dd.Content->N); if (Dd.Record) Scratch.Release(Dd.Record->P, Dd.Record->N); continue; }
        if (!Probe && OneMedia(C.Enc, Dd.Members, Ms, Oc.Trash))
        {   // (one picture or sound and nothing else: whole. What the decode wrote is given back)
            Oc.Trash.push_back(Dd.Content); Oc.Trash.push_back(Dd.Record);
            for (const FoundMember &Mi : Ms) Oc.Trash.push_back(Mi.P.Bytes);
            if (Known) Reused.fetch_sub(1);                  // (not reused after all)
            Oc.K = Verdict::Media;
            return Oc;
        }
        if (!Known && !ProveDecoded(C, Dd, It.Size, It.Cid, &DErr, &Proved))
        {   // (the plugin's encoder does not make the container again: left whole, its decode given back)
            if (!Probe) Oc.Refusals.push_back(It.Addr + ": " + DErr);
            // (a decode that is refused gives its bytes back to the disk at once, not at the wave's end: a container
            // several plugins take for theirs would hold each one's whole decode until then)
            for (const FoundMember &Mi : Ms) Oc.Trash.push_back(Mi.P.Bytes);
            Scratch.Release(Dd.Content->P, Dd.Content->N); Scratch.Release(Dd.Record->P, Dd.Record->N);
            continue;
        }
        // (25 December) a range member of a container that is closed (a zip's stored member among deflated ones): its
        // bytes lie in the content as they are, between the other members, so it is found there and becomes a member
        // of the content like them: a part of its own, decoded if it is a container, shared with any part of the same
        // bytes. As a range of the container its bytes stayed in the bytes between members, and a member decoded
        // inside was stored twice. A content that is the container itself is left alone: that one is read in place.
        if (!Probe && !Stored.empty() && !(Dd.Content->N == It.Size && !memcmp(Dd.Content->P, B->P, static_cast<size_t>(It.Size))))
        {
            std::sort(Stored.begin(), Stored.end(), [](const Kept &A, const Kept &X) { return A.At < X.At; });
            // (looked for only between the other members: a stored member with a deflated twin would be found inside the
            // twin's bytes, its own left in the bytes between; and a run of zeros inside a member is stepped over whole)
            std::vector<std::pair<uint64_t, uint64_t>> Cover;
            for (const MRun &X : Runs) if (X.N) Cover.push_back({ X.At, X.At + X.N });
            std::sort(Cover.begin(), Cover.end());
            auto Covered = [&](uint64_t Pos, uint64_t N) -> uint64_t {   // (the end of a member's run [Pos, Pos + N) touches, or 0)
                auto It2 = std::upper_bound(Cover.begin(), Cover.end(), std::make_pair(Pos, UINT64_MAX));
                if (It2 != Cover.begin() && std::prev(It2)->second > Pos) return std::prev(It2)->second;
                if (It2 != Cover.end() && It2->first < Pos + N) return It2->second;
                return 0;
            };
            uint64_t Cur = 0;
            int Miss = 0;                                    // (misses in a row)
            for (const Kept &S : Stored)
            {
                if (Miss >= 8) break;                        // (this plugin's content does not hold them: no more scans)
                if (S.N < 32) continue;
                const unsigned char *Need = B->P + S.At;
                const size_t Head = static_cast<size_t>(std::min<uint64_t>(S.N, 256));
                uint64_t Pos = 0;
                bool Hit = false;
                uint64_t From = Cur;
                for (int Tries = 0; Tries < 64 && From + S.N <= Dd.Content->N;)
                {
                    const void *F = memmem(Dd.Content->P + From, static_cast<size_t>(Dd.Content->N - From), Need, Head);
                    if (!F) break;
                    Pos = static_cast<uint64_t>(static_cast<const unsigned char *>(F) - Dd.Content->P);
                    if (Pos + S.N > Dd.Content->N) break;
                    if (const uint64_t End = Covered(Pos, S.N)) { From = End; continue; }
                    if (!memcmp(Dd.Content->P + Pos, Need, static_cast<size_t>(S.N))) { Hit = true; break; }
                    From = Pos + 1; ++Tries;
                }
                if (!Hit) { ++Miss; continue; }
                Miss = 0;
                Runs.push_back({ Pos, S.N, 0, S.Member });
                Ms[S.Member].P.Bytes = WindowOf(Dd.Content->P + Pos, S.N);
                Ms[S.Member].Ext.clear();
                Cover.insert(std::upper_bound(Cover.begin(), Cover.end(), std::make_pair(Pos, UINT64_MAX)), { Pos, Pos + S.N });
                Cur = Pos + S.N;
            }
        }
        {   // (a range member with the same bytes as a member of the content is that member's copy: read as a range it
            // would be read by closing the whole container)
            std::unordered_set<std::string> InContent;
            for (const MRun &X : Runs) InContent.insert(Ms[X.Member].P.Cid);
            for (FoundMember &Mi : Ms) if (!Mi.Ext.empty() && InContent.count(Mi.P.Cid)) Mi.Ext.clear();
        }
        if (Probe) { Oc.K = Verdict::Probed; Oc.Content = Dd.Content; Oc.Bytes = B; Oc.Ms = std::move(Ms); return Oc; }   // (looked at; made already)
        // the content: its members' runs in order, the bytes between them gathered as they come
        std::sort(Runs.begin(), Runs.end(), [](const MRun &A, const MRun &X) { return A.At < X.At; });
        Gather Gap(Scratch);
        Oc.Runs.clear();
        uint64_t At = 0;
        auto Between = [&](uint64_t To) {
            if (To <= At) return;
            Oc.Runs.push_back({ NoPart, Gap.Size(), Gap.Size() + (To - At) });
            Gap.Append(Dd.Content->P + At, To - At);
        };
        for (const MRun &X : Runs)
        {   // (members sharing bytes, a cabinet's duplicates: a run covered already adds only the part that is not)
            uint64_t S0 = X.At, Mo = X.MemberAt, N0 = X.N;
            if (S0 + N0 <= At) continue;
            if (S0 < At) { Mo += At - S0; N0 -= At - S0; S0 = At; }
            Between(S0);
            if (N0) Oc.Runs.push_back({ X.Member, Mo, Mo + N0 });
            At = S0 + N0;
        }
        Between(Dd.Content->N);
        Oc.ContentCid = HashBytes(Dd.Content->P, Dd.Content->N, 1).Cid;
        Oc.RecCid = HashBytes(Dd.Record->P, Dd.Record->N, 1, nullptr).Cid;
        Oc.Gap = Gap.Finish();
        if (!Oc.Gap) { Oc.Refusals.push_back(It.Addr + ": the bytes between its members do not fit the builder's disk"); continue; }
        if (Oc.Gap->N) Oc.GapCid = HashBytes(Oc.Gap->P, Oc.Gap->N, 1, nullptr).Cid;
        Oc.OneMember = std::any_of(Ms.begin(), Ms.end(), [&](const FoundMember &Mi) { return Mi.P.Cid == Oc.ContentCid; });
        Oc.NoRuns = Runs.empty();
        Oc.K = Verdict::Coded; Oc.Content = Dd.Content; Oc.Record = Dd.Record; Oc.Ms = std::move(Ms);
        if (InB) Oc.Bytes = B;                               // (the range members' windows look into it)
        return Oc;
    }
    return Oc;
}

// A part found to be one picture, sound, film or font in a costume (Verdict::Media), or a copy of one: it stays a file.
// A STREAM read in place around it (decoders.json stream_encs) is the same file in one more costume: closed
// again, its member no entry, and so on upward; an archive that holds it, alone or not, stays open. (World of Goo 2's .image: the head's plugin lists the zstd frame, the frame holds the
// texture.) A disc image is never closed again, nor a container some other container reads a side input from.
void Decoder::MediaAround(uint32_t K, std::string Enc)
{
    uint32_t Top = K;
    while (P.Parts[Top].What == Part::Member && P.Parts[Top].How == Part::Ranges && !P.Parts[Top].Probe && !P.Parts[Top].Dropped
           && P.Parts[Top].Up != NoPart && !P.SideUsed.count(P.Parts[Top].Cid))
    {
        const uint32_t U = P.Parts[Top].Up;
        const auto Oi = OpenOf.find(U);
        if (Oi == OpenOf.end() || P.Opens[Oi->second].Void || DiscEnc(P.Opens[Oi->second].Enc)) break;
        Plan::Open *Op = &P.Opens[Oi->second];
        const std::string UpOf = P.Parts[U].Addr + "#" + Op->Enc;
        const auto Mf = P.MembersOf.find(UpOf);
        if (Mf == P.MembersOf.end() || Mf->second.size() != 1 || Mf->second[0] != Top) break;
        if (!StreamEnc(Op->Enc)) break;                      // (an archive's one file: the archive stays open)
        P.Parts[Top].Dropped = true;
        P.ByLower.erase(Lower(P.Parts[Top].Addr));
        P.MembersOf.erase(Mf);
        if (Op->Coded) { --R.Decoded; --R.Members; } else --R.Opened;
        Enc = Op->Enc;
        Op->Void = true; Op->Bytes.reset();
        Top = U;
    }
    ++R.MediaWhole; Example(R.MediaExamples, P.Parts[Top].Addr + " (" + Enc + ")");
}

// VOLUME SETS (27 December; archives_1221/JOIN_DESIGN_1227.md). An installer in slices (Baldur's Gate II's
// setup-1.bin and -2.bin), a RAR in volumes (.rar, .r00, ...): the plugin reads the volumes back to back as ONE
// container, and the builder used to look at one file at a time ("INNO: data entry 144 names slices 0..1 of 1").
// Before a wave, each part whose NAME begins a set by decoders.json join_rules, and whose bytes that encoding takes
// for its own, gathers the next volumes that exist beside it, in order, up to the first that does not. The volumes
// joined (on the builder's disk, never in memory) are a part of their own, "<first volume>#JOIN", which the next wave
// decodes like any container; each volume is then a range of it, and is not looked at on its own.
void Decoder::Joins(const std::vector<uint32_t> &Idx)
{
    for (uint32_t K : Idx)
    {
        const Part &It = P.Parts[K];
        // (a file, a member with bytes of its own, or a member of a container read in place, still the ranges of it that
        // it was listed as: a disc image holding DATA2.CAB and DATA3.CAB, Grand Theft Auto: San Andreas, 28 December)
        auto Takes = [](const Part &X) { return X.How == Part::Found || (X.How == Part::Ranges && X.What == Part::Member && X.Rn && X.P0 == X.R0 && X.Pn == X.Rn); };
        if ((It.What != Part::File && It.What != Part::Member) || !Takes(It) || It.Probe || It.Dropped || !It.Size) continue;
        if (Claimed.count(K) || It.Depth + 1 >= DecodeDepth()) continue;
        const size_t Cut = It.Addr.find_last_of("/:");
        const std::string Dir = Cut == std::string::npos ? std::string() : It.Addr.substr(0, Cut + 1), Name = It.Addr.substr(Dir.size());
        if (Name.find('#') != std::string::npos) continue;
        const std::vector<JoinSet> Sets = JoinSets(Name);
        if (Sets.empty()) continue;
        std::shared_ptr<Flat> B0;                            // (read once a next volume is there: not every "x-1.bin" begins a set)
        for (const JoinSet &Js : Sets)
        {
            // the next volumes that are parts beside it, in order (the same folder of the same tree; no volume in two sets)
            std::vector<uint32_t> Vols{ K };
            for (const std::string &Nx : Js.Next)
            {
                const auto F = P.ByLower.find(Lower(Dir + Nx));
                if (F == P.ByLower.end()) break;
                const Part &V = P.Parts[F->second];
                if (V.Up != It.Up || V.How != It.How || !Takes(V) || V.Probe || V.Dropped || !V.Size || Claimed.count(F->second)) break;
                if (std::find(Vols.begin(), Vols.end(), F->second) != Vols.end()) break;
                Vols.push_back(F->second);
            }
            if (Vols.size() < 2) continue;                   // (a set of one is the file itself)
            // (a set the base holds whole is the base's: nothing to do. One with a volume that changed is joined anew, the
            // first volume's change or not: a later volume read alone would be refused)
            if (std::all_of(Vols.begin(), Vols.end(), [&](uint32_t V) { return Base.Holds(P.Parts[V].Cid); })) continue;
            if (!B0) B0 = BytesOf(K);
            if (!B0 || B0->N != It.Size) break;
            Gather G(Scratch);
            std::vector<std::shared_ptr<Flat>> Hold;
            bool Have = true;
            for (uint32_t V : Vols)
            {
                std::shared_ptr<Flat> Vb = V == K ? B0 : BytesOf(V);
                if (!Vb || Vb->N != P.Parts[V].Size) { Have = false; break; }
                G.Append(Vb->P, Vb->N);
                Hold.push_back(std::move(Vb));
            }
            std::shared_ptr<Flat> All = Have ? G.Finish() : nullptr;
            if (!All) break;                                 // (a volume not read, or no room on the builder's disk: each stays a file)
            // (the encoding must take the JOINED bytes for its own: a zip is known by its end, which the first volume has not)
            if (!Recognises(Js.Enc, All->P, All->N)) { Scratch.Release(All->P, All->N); continue; }
            Part Jp;
            Jp.Addr = It.Addr + "#JOIN"; Jp.What = Part::Member; Jp.Depth = static_cast<uint8_t>(It.Depth + 1); Jp.TopLen = It.TopLen;
            Jp.Provider = It.Provider;
            const Hashed H = HashBytes(All->P, All->N, 0, nullptr);
            Jp.Cid = H.Cid; Jp.Size = H.Size; Jp.Bytes = All;
            const std::string First = It.Addr;
            const uint32_t J = P.Add(std::move(Jp), K);
            P.ByLower.emplace(Lower(P.Parts[J].Addr), J);
            uint64_t At = 0;
            for (uint32_t V : Vols)
            {   // (each volume: a range of the joined set, and no container of its own)
                if (P.Parts[V].How == Part::Ranges) WasRange.insert(V);
                SetOf[V] = J;
                P.Parts[V].How = Part::Ranges;
                P.SetPieces(V, { { Piece::Own, J, At, At + P.Parts[V].Size } });
                At += P.Parts[V].Size;
                Claimed.insert(V);
                std::lock_guard<std::mutex> Gd(BytesMu[V % BytesMu.size()]);
                // (a file is read again from the source if ever asked for. A member of a decoded container has no source:
                // its bytes are the only ones, and a set taken apart again needs them)
                if (P.Parts[V].S) P.Parts[V].Bytes.reset();
            }
            JoinFirst.emplace(J, First);
            JoinVols.emplace(J, std::move(Vols));
            ++R.JoinedSets;
            break;
        }
    }
}

// A joined set no plugin decoded in the end (refused, or the set was short): each volume is a file again, the joined
// part no entry. The volumes are not looked at on their own after it: the refusal is the set's, said once.
void Decoder::Unjoin()
{
    for (const auto &[J, Vols] : JoinVols)
    {
        const Part &Jp = P.Parts[J];
        const auto Oi = OpenOf.find(J);
        const bool ReadInPlace = Oi != OpenOf.end() && !P.Opens[Oi->second].Void;
        if (Jp.How == Part::Closed || Jp.How == Part::Joined || ReadInPlace) continue;
        for (uint32_t V : Vols)
        {   // (a member of a container read in place is the ranges of it that it was; any other, a file of its own again)
            Part &Vp = P.Parts[V];
            if (WasRange.count(V)) { Vp.How = Part::Ranges; Vp.P0 = Vp.R0; Vp.Pn = Vp.Rn; }
            else { Vp.How = Part::Found; Vp.Pn = 0; }
            SetOf.erase(V);
        }
        P.Parts[J].Dropped = true;
        Gone(P.Parts[J].Bytes);                              // (the joined copy goes back to the builder's disk now)
        P.Parts[J].Bytes.reset();
        P.ByLower.erase(Lower(Jp.Addr));
        --R.JoinedSets;
    }
}

uint32_t Decoder::Push(FoundMember &&M, uint32_t K, const std::string &Of)
{
    const uint32_t I = P.Add(std::move(M.P), K);
    const std::string Low = Lower(P.Parts[I].Addr);
    KeptHere Kept;                                           // (the plan's tables: kept to the commit's end)
    P.ByLower.emplace(std::string(Low.data(), Low.size()), I);
    P.MembersOf[std::string(Of.data(), Of.size())].push_back(I);
    return I;
}

// A plan applied: the container's making, its content, record and gap as parts, its members as parts. In part order,
// one at a time, so the table is the same whatever the threads.
bool Decoder::Apply(uint32_t K, Outcome &Oc)
{
    for (const std::string &X : Oc.Refusals) { ++R.Refused; Example(R.RefusedExamples, X); }
    const std::string Of = P.Parts[K].Addr + "#" + Oc.Enc;
    const std::string KCid = P.Parts[K].Cid;
    const uint64_t KSize = P.Parts[K].Size;
    for (const std::shared_ptr<Flat> &T : Oc.Trash) Gone(T);     // (decoded only to see what is inside)
    Oc.Trash.clear();
    // the members as parts; a range member is ranges of the container when RangesOf says so
    auto Members = [&](bool Ranges) {
        std::vector<uint32_t> Ix;
        for (FoundMember &Mi : Oc.Ms)
        {
            std::vector<Piece> Ps;
            if (Ranges) for (const auto &[At, N] : Mi.Ext) Ps.push_back({ Piece::Own, K, At, At + N });
            const uint32_t I = Push(std::move(Mi), K, Of);
            if (!Ps.empty()) { P.Parts[I].How = Part::Ranges; P.SetPieces(I, Ps); P.Parts[I].R0 = P.Parts[I].P0; P.Parts[I].Rn = P.Parts[I].Pn; }
            Ix.push_back(I);
        }
        return Ix;
    };
    auto Side = [&](const std::string &Label, const std::string &Cid, uint32_t *Out) {
        const auto F = FoundAt.find(Label);
        if (F == FoundAt.end() || P.Parts[F->second].Cid != Cid) return false;
        *Out = F->second;
        return true;
    };
    auto NewPart = [&](Part::Kind What, const std::string &Addr, const std::string &Cid, const std::shared_ptr<Flat> &Bytes) {
        Part X;
        X.Addr = Addr; X.Cid = Cid; X.Size = Bytes ? Bytes->N : 0; X.What = What; X.Depth = static_cast<uint8_t>(P.Parts[K].Depth + 1);
        X.TopLen = P.Parts[K].TopLen; X.Bytes = Bytes;
        return P.Add(std::move(X), K);
    };
    // the content's runs as pieces of the members' parts and of the gap's
    auto Joined = [&](const std::vector<uint32_t> &Ix, uint32_t GapPart) {
        std::vector<Piece> Ps;
        for (const Outcome::Run &X : Oc.Runs) Ps.push_back({ Piece::Own, X.Member == NoPart ? GapPart : Ix[X.Member], X.A, X.B });
        return Ps;
    };
    switch (Oc.K)
    {
    case Verdict::Whole:
        if (Oc.Undecoded) UndecodedSeen.emplace_back(KCid, Oc.Why);   // (counted once every container is done: a side input read by one is no gap)
        else { ++R.Refused; if (Oc.SideMissing) ++R.SideMissing; Example(R.RefusedExamples, Oc.Why); }
        return true;
    case Verdict::Media:
        MediaKeys.emplace(KCid, Oc.Enc);
        MediaAround(K, Oc.Enc);
        return true;
    case Verdict::Opened:
        if (!P.Parts[K].Probe && Oc.Bytes) { OpenOf[K] = P.Opens.size(); P.Opens.push_back({ K, Oc.Enc, Oc.Bytes }); }
        for (const auto &[L, C] : Oc.Sides) P.SideUsed.insert(C);
        ++R.Opened;
        P.Held.push_back(Oc.Bytes);
        Members(true);
        return true;
    case Verdict::Probed:
        ++R.Probed;
        if (Oc.Content) { P.Held.push_back(Oc.Content); Gone(Oc.Content); Gone(Oc.Record); }   // (its members' windows stay)
        if (Oc.Bytes) P.Held.push_back(Oc.Bytes);
        Members(false);
        return true;
    case Verdict::Coded:
    {
        // (a content that is the container itself, bit for bit, closes nothing: the container is its members and the
        // bytes between them, or, when it is one member too, simply the same bytes as that member)
        const bool Itself = Oc.ContentCid == KCid;
        if (Itself && Oc.OneMember) { P.Held.push_back(Oc.Content); if (Oc.Bytes) P.Held.push_back(Oc.Bytes); Members(false); Gone(Oc.Record); Gone(Oc.Gap); return true; }
        // (a record that is the container itself closes nothing: the container stays a file)
        if (!Itself && Oc.RecCid == KCid)
        {
            ++R.Refused; Example(R.RefusedExamples, P.Parts[K].Addr + ": its record is the container itself");
            Gone(Oc.Content); Gone(Oc.Record); Gone(Oc.Gap);
            return true;
        }
        if (!Itself && Oc.Record && FallbackEnc(Oc.Enc) && Oc.Record->N > 4096 && Oc.Record->N * 50 > P.Parts[K].Size)
        {   // (a plugin gap: commit.h, InexactDecodes)
            ++R.InexactDecodes; R.InexactRecordBytes += Oc.Record->N;
            Example(R.InexactExamples, P.Parts[K].Addr + " (" + Oc.Enc + ": a record of " + std::to_string(Oc.Record->N * 100 / std::max<uint64_t>(1, P.Parts[K].Size)) + "% of it)");
        }
        // (25 December) A container whose content is itself, with no member in that content (a zip of stored members
        // only: World of Goo 2's res.goo), is a container read in place, and is treated as one.
        const bool InPlace = Itself && Oc.NoRuns;
        P.Held.push_back(Oc.Content);
        if (Oc.Bytes) P.Held.push_back(Oc.Bytes);
        for (const auto &[L, C] : Oc.Sides) P.SideUsed.insert(C);
        ++R.Decoded; R.Members += Oc.Ms.size();
        if (InPlace)
        {
            if (!P.Parts[K].Probe && Oc.Bytes) { OpenOf[K] = P.Opens.size(); P.Opens.push_back({ K, Oc.Enc, Oc.Bytes, true }); }
            Members(true);
            Gone(Oc.Content); Gone(Oc.Record); Gone(Oc.Gap);     // (the container a second time, and nothing reads it)
            return true;
        }
        // (a range member of a closed container is read by closing it: only where its bytes were not found in the content)
        const std::vector<uint32_t> Ix = Members(true);
        const bool HasRuns = std::any_of(Oc.Runs.begin(), Oc.Runs.end(), [](const Outcome::Run &X) { return X.Member != NoPart; });
        // the bytes between the members: a part of their own, unless the base holds the content whole and not them
        uint32_t GapPart = NoPart;
        if (HasRuns && Oc.Gap->N && (Itself || !Base.Holds(Oc.ContentCid) || Base.Holds(Oc.GapCid)))
            GapPart = NewPart(Part::Gap, Of + "#gap", Oc.GapCid, Oc.Gap);
        else Gone(Oc.Gap);
        const bool Whole = HasRuns && (GapPart != NoPart || !Oc.Gap->N);   // (every run names a part)
        if (Itself)
        {   // made of its members and the bytes between them (which are windows into the content: all else of it goes)
            Gone(Oc.Content); Gone(Oc.Record);
            if (!Whole) return true;
            P.Parts[K].How = Part::Joined;
            P.SetPieces(K, Joined(Ix, GapPart));
            LetGo(K);
            return true;
        }
        const uint32_t C = NewPart(Part::Content, Of, Oc.ContentCid, Oc.Content);
        if (Whole) { P.Parts[C].How = Part::Joined; P.SetPieces(C, Joined(Ix, GapPart)); LetGo(C); }
        const uint32_t Rc = NewPart(Part::Rec, Of + "#rec", Oc.RecCid, Oc.Record);
        Closing Cl;
        Cl.Enc = Oc.Enc; Cl.Version = Oc.Version;
        Cl.Args = { C, Rc };
        for (const auto &[L, Sc] : Oc.Sides)
        {
            uint32_t Sp = NoPart;
            if (!Side(L, Sc, &Sp)) return Fail(P.Parts[K].Addr + ": its plugin reads " + Sc + " (" + L + "), which is no part of this version");
            Cl.Args.push_back(Sp);
        }
        P.Parts[K].How = Part::Closed;
        P.Parts[K].Ref = static_cast<uint32_t>(P.Closings.size());
        P.Closings.push_back(std::move(Cl));
        // (its own bytes are not wanted again: it is made from its content and its record. Whatever it is, a file of
        // the source or a member three containers deep; a member that is a range of it keeps its own stretch)
        LetGo(K);
        return true;
    }
    default: return true;
    }
}

// A wave: the parts named (each container decided once by CID: a copy follows its first), planned in parallel, applied
// in order. A plan that waits for a side input goes to Waiting, its copies with it, stamped with how many parts it saw.
bool Decoder::Wave(const std::vector<uint32_t> &Idx, bool Final)
{
    if (!Final) Joins(Idx);                                  // (volume sets among these parts: joined, to be decoded as one in the next round)
    const size_t Seen = P.Parts.size();
    std::vector<uint32_t> Todo;
    std::vector<char> Probe;
    std::vector<std::string> Keys;
    std::unordered_map<std::string, std::vector<uint32_t>> Copies;   // a key planned in this wave -> the parts that share it
    for (uint32_t K : Idx)
    {
        const Part &It = P.Parts[K];
        if (It.What == Part::Content || It.What == Part::Gap || It.What == Part::Rec) continue;   // (stored as they are)
        if (Claimed.count(K)) continue;                      // (a volume of a joined set: the set is what is looked into)
        bool Pr = It.Probe;
        if (!Pr && Base.Holds(It.Cid)) { if (!It.Provider) continue; Pr = true; }   // the base holds it: nothing to do
        if ((It.Size < DecodeMin() && !It.Provider) || It.Depth >= DecodeDepth()) continue;
        std::string Key = It.Cid + (Pr ? "?" : "");
        if (!Looked.insert(Key).second)
        {
            if (const auto C = Copies.find(Key); C != Copies.end()) C->second.push_back(K);
            else if (const auto Mk = MediaKeys.find(It.Cid); Mk != MediaKeys.end() && !Pr) MediaAround(K, Mk->second);   // (decided in an earlier wave: the same file in the same costume)
            continue;
        }
        Copies[Key];
        Todo.push_back(K); Probe.push_back(Pr); Keys.push_back(std::move(Key));
    }
    std::vector<Outcome> Plans(Todo.size());
    SetPhase("decoding containers: looking into a round of them");
    Par(Todo.size(), [&](size_t J) { Plans[J] = PlanOne(Todo[J], Probe[J] != 0, Final); });
    {   // (a part given back that could not be had again: nothing is decided without it)
        std::lock_guard<std::mutex> W(WantMu);
        if (!MakeFailed.empty()) return Fail(MakeFailed);
    }
    SetPhase("decoding containers: their members into the plan");
    for (size_t J = 0; J < Todo.size(); ++J)
    {
        if (Plans[J].K == Verdict::Waits)
        {
            Looked.erase(Keys[J]);
            Waiting.push_back({ Todo[J], Seen });
            for (uint32_t C : Copies[Keys[J]]) Waiting.push_back({ C, Seen });
        }
        else
        {
            const bool WasMedia = Plans[J].K == Verdict::Media;
            const std::string En = Plans[J].Enc;
            if (!Apply(Todo[J], Plans[J])) return false;
            if (WasMedia && !Probe[J]) for (uint32_t C : Copies[Keys[J]]) MediaAround(C, En);
        }
        Plans[J] = Outcome{};                                // (its members are parts now)
    }
    SetPhase("decoding containers: giving decoded bytes back");
    Sweep();
    return true;
}

// The side inputs asked for and not found here: from another version of the package, as parts of this one.
void Decoder::AskElsewhere()
{
    std::set<std::string> Ask;
    { std::lock_guard<std::mutex> G(WantMu); Ask.swap(Wanted); }
    for (const std::string &Q : Ask)
    {
        if (!Asked.insert(Q).second) continue;
        std::string Sc, Real;
        uint64_t Sn = 0;
        std::shared_ptr<Flat> Sb;
        if (!O.ElsewhereSide(Q, &Sc, &Sn, &Real, &Sb) || P.ByLower.count(Lower(Real))) continue;
        if (!Sb) Sb = Src.BytesOfCid(Sc);
        if (!Sb || Sb->N != Sn) continue;
        Part Si;
        // (25 December: at "<its path>#side", a part and no file of this version. At its bare path the version had, by
        // its records, a file its node does not list: Metro 2033's content.vfi, in the other depot)
        Si.Addr = Real + "#side"; Si.What = Part::Side;
        const Hashed H = HashBytes(Sb->P, Sb->N, 1);
        if (H.Cid != Sc) continue;                           // (not the file its node names: no side input)
        Si.Cid = H.Cid; Si.Size = H.Size; Si.Bytes = Sb; Si.Probe = true; Si.TopLen = static_cast<uint32_t>(Real.size());
        const uint32_t I = P.Add(std::move(Si), NoPart);
        P.ByLower.emplace(Lower(Real), I);
        ++R.SidesElsewhere;
    }
}

// The containers read in place with a member that was decoded, deepest first: each becomes its members and the bytes
// between them, every member a part with bytes of its own, so that what the decoded member is made of is kept once
// (24 December, World of Goo 2: a zip of stored images, each a zstd stream; the zip kept whole held every image twice).
void Decoder::Rejoin()
{
    // (a CID some part is closed or joined from: a member with those bytes need not be kept as it is)
    std::unordered_set<std::string> Derived;
    for (const Part &X : P.Parts) if (X.How == Part::Closed || X.How == Part::Joined) Derived.insert(X.Cid);
    // (... or that the base holds decoded: an unchanged member of a container that changed is not looked into again,
    // but it is no less decoded. World of Goo 2's second version, 25 December)
    auto BaseDecoded = [&](const std::string &Cid) {
        if (!Base.Ix) return false;
        const size_t E = Base.Ix->FindCid(Cid);
        if (E == Anchor::None) return false;
        const auto [A, Z] = Base.Ix->Under(Base.Ix->At(E).Addr);
        return A != Z;
    };
    std::vector<size_t> Order(P.Opens.size());
    for (size_t I = 0; I < Order.size(); ++I) Order[I] = I;
    std::stable_sort(Order.begin(), Order.end(), [&](size_t A, size_t B) { return P.Parts[P.Opens[A].K].Depth > P.Parts[P.Opens[B].K].Depth; });
    for (size_t Oi : Order)
    {
        const Plan::Open &Op = P.Opens[Oi];
        if (Op.Void) continue;
        const uint32_t K = Op.K;
        const std::string KCid = P.Parts[K].Cid, Of = P.Parts[K].Addr + "#" + Op.Enc;
        const uint64_t KSize = P.Parts[K].Size;
        const auto Mf = P.MembersOf.find(Of);
        if (Mf == P.MembersOf.end() || Base.Holds(KCid) || Derived.count(KCid)) continue;
        if (P.Parts[K].How != Part::Found && P.Parts[K].How != Part::Ranges) continue;
        {   // (ranges of a closed container, at any depth: its bytes are that container's, left)
            bool UnderClosed = false;
            for (uint32_t U = K; P.Parts[U].How == Part::Ranges && P.Parts[U].Up != NoPart; U = P.Parts[U].Up)
                if (P.Parts[P.Parts[U].Up].How == Part::Closed) { UnderClosed = true; break; }
            if (UnderClosed) continue;
        }
        struct Ext { uint64_t At, N, Off; uint32_t I; };
        std::vector<Ext> Xs;
        bool Any = false, Skip = false;
        for (uint32_t I : Mf->second)
        {
            const Part &Mi = P.Parts[I];
            if (Mi.Cid == KCid) { Skip = true; break; }
            if (!Mi.Rn) continue;                                // (no range of it: its bytes stay in between)
            if (Derived.count(Mi.Cid) || BaseDecoded(Mi.Cid)) Any = true;   // (decoded: itself, a part of the same bytes, or in the base)
            if (SetOf.count(I)) Any = true;                      // (a volume of a joined set: its bytes are the set's from here on, kept once)
            uint64_t Off = 0;
            for (uint32_t J = Mi.R0; J < Mi.R0 + Mi.Rn; ++J)
            {
                const Piece &Pc = P.Pieces[J];
                if (Pc.K != Piece::Own || Pc.Of != K || Pc.B < Pc.A || Pc.B > KSize) { Skip = true; break; }
                Xs.push_back({ Pc.A, Pc.B - Pc.A, Off, I });
                Off += Pc.B - Pc.A;
            }
            if (Skip) break;
        }
        if (Skip || !Any || Xs.empty() || !Op.Bytes || Op.Bytes->N != KSize) continue;
        std::stable_sort(Xs.begin(), Xs.end(), [](const Ext &A, const Ext &B) { return A.At < B.At; });
        std::vector<Piece> Ps;
        std::vector<size_t> GapPieces;
        Gather Gap(Scratch);
        uint64_t At = 0;
        std::unordered_set<uint32_t> Named;
        auto Between = [&](uint64_t To) {
            if (To <= At) return;
            GapPieces.push_back(Ps.size());
            Ps.push_back({ Piece::Own, NoPart, Gap.Size(), Gap.Size() + (To - At) });
            Gap.Append(Op.Bytes->P + At, To - At);
        };
        for (const Ext &X : Xs)
        {   // (members sharing bytes: a run covered already adds only the part that is not)
            uint64_t S0 = X.At, Mo = X.Off, N0 = X.N;
            if (S0 + N0 <= At) continue;
            if (S0 < At) { Mo += At - S0; N0 -= At - S0; S0 = At; }
            Between(S0);
            if (N0) { Ps.push_back({ Piece::Own, X.I, Mo, Mo + N0 }); Named.insert(X.I); }
            At = S0 + N0;
        }
        Between(KSize);
        const std::shared_ptr<Flat> Gf = Gap.Finish();
        if (!Gf) continue;                                   // (the disk refused it: the container stays whole)
        uint32_t GapPart = NoPart;
        if (Gf->N)
        {
            const Hashed GapH = HashBytes(Gf->P, Gf->N, 1, nullptr);
            bool Same = GapH.Cid == KCid;                    // (bytes between that are the container, or one of its members: left whole)
            for (uint32_t I : Named) Same = Same || P.Parts[I].Cid == GapH.Cid;
            if (Same) continue;
            Part Gi;
            Gi.Addr = Of + "#gap"; Gi.Cid = GapH.Cid; Gi.Size = GapH.Size; Gi.What = Part::Gap; Gi.Depth = static_cast<uint8_t>(P.Parts[K].Depth + 1);
            Gi.TopLen = P.Parts[K].TopLen; Gi.Bytes = Gf;
            GapPart = P.Add(std::move(Gi), K);
            for (size_t G : GapPieces) Ps[G].Of = GapPart;
        }
        // its members named: each has bytes of its own from here on (no longer ranges of what is now made of them)
        // (a volume of a joined set stays the range of its set that the join made it)
        for (uint32_t I : Named) if (P.Parts[I].How == Part::Ranges && !SetOf.count(I)) { P.Parts[I].How = Part::Found; P.Parts[I].Pn = 0; }
        P.Parts[K].How = Part::Joined;
        P.SetPieces(K, Ps);
        LetGo(K);                                            // (its members' stretches stay: each is a part's bytes)
        Derived.insert(KCid);
        ++R.Rejoined;
    }
}

// Every part, wave by wave, members after their containers. A container waiting for a side input not among the parts
// yet is planned again once parts were added since (its side may be a member of a container decoded later: TotK's
// dictionaries); when nothing more comes for any, they are decided with what was found, and whatever that adds goes on.
bool Decoder::Run()
{
    for (uint32_t I = 0; I < P.Parts.size(); ++I) { P.Parts[I].Provider = SideProvider(P.Parts[I].Addr); P.ByLower.emplace(Lower(P.Parts[I].Addr), I); }
    for (size_t K = 0;;)
    {
        while (K < P.Parts.size())
        {
            std::vector<uint32_t> Idx;
            for (; K < P.Parts.size(); ++K) Idx.push_back(static_cast<uint32_t>(K));
            if (!Wave(Idx, false)) return false;
        }
        if (O.ElsewhereSide) AskElsewhere();
        if (K < P.Parts.size()) continue;                    // (what was added is looked at, and whoever waited sees it)
        if (Waiting.empty()) break;
        std::vector<Wait> Again;
        Again.swap(Waiting);
        std::vector<uint32_t> Idx;
        bool Final = false;
        for (const Wait &W : Again) { if (W.Stamp < P.Parts.size()) Idx.push_back(W.I); else Waiting.push_back(W); }
        if (Idx.empty()) { Final = true; for (const Wait &W : Waiting) Idx.push_back(W.I); Waiting.clear(); }
        if (!Wave(Idx, Final)) return false;
    }
    Unjoin();
    SetPhase("decoding containers: rejoining those read in place");
    Rejoin();
    Sweep();
    // (a file that looks like a container and that a decoded container read as its side input, an InstallShield header
    // beside its cabinets, is what that plugin reads it as: no gap)
    for (const auto &[Uc, Why] : UndecodedSeen) if (!P.SideUsed.count(Uc)) { ++R.Undecoded; Example(R.UndecodedExamples, Why); }
    R.ReusedDecodes = Reused.load();
    R.ProvenDecodes = Proved.load();
    return true;
}

} // namespace

bool DecodeContainers(Plan &P, Source &Src, const BaseOf &Base, const CommitOptions &O, Arena &Scratch,
                      CommitResult &R, std::string *Error)
{
    return Decoder(P, Src, Base, O, Scratch, R, Error).Run();
}

} // namespace Build
