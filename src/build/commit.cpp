#include "commit.h"
#include "vgdelta.h"
#include <zstd.h>
#include "decoders.h"
#include "cid.h"
#include "hasher.h"
#include "node10.h"
#include "parallel.h"
#include "bases.h"
#include "resolve.h"
#include "source.h"
#include "state.h"
#include "store.h"
#include "unit.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <chrono>
#include <thread>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include <fcntl.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Build
{

namespace fs = std::filesystem;

std::string EncName(const std::string &S)
{
    static const std::regex Tok("%[A-Za-z_][A-Za-z0-9_]*(?::[A-Za-z0-9_]+)?%");
    auto Esc = [](const std::string &P) {
        std::string O;
        for (char C : P) { if (C == '%') O += "%25"; else if (C == '#') O += "%23"; else if (C == ':') O += "%3A"; else O += C; }
        return O;
    };
    std::string Out;
    size_t I = 0;
    for (auto It = std::sregex_iterator(S.begin(), S.end(), Tok); It != std::sregex_iterator(); ++It)
    {
        Out += Esc(S.substr(I, static_cast<size_t>(It->position()) - I));
        Out += It->str();
        I = static_cast<size_t>(It->position() + It->length());
    }
    return Out + Esc(S.substr(I));
}

namespace {

struct Entry
{
    SourceEntry S;                 // as the source lists it
    Hashed H;
    std::vector<uint64_t> Fp;      // sampled chunk fingerprints (files of 64 KiB and more)
    std::string Recipe;            // how the source makes it, when it said and the file was read (to remember)
    std::shared_ptr<Flat> Bytes;   // its bytes as read to hash them, kept for the unit (a delta-made file is not made twice)
};

bool SafeLabel(const std::string &L)
{
    if (L.empty() || L.size() > 120 || L.front() == '.' || L.find('/') != std::string::npos) return false;
    return std::none_of(L.begin(), L.end(), [](char C) { return static_cast<unsigned char>(C) < 0x20 || std::strchr("\\:*?\"<>|", C); });
}

bool WriteFileAtomic(const std::string &Path, const std::string &Bytes, std::string *Error)
{
    const std::string Tmp = Path + ".tmp";
    const int Fd = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool Ok = Fd >= 0;
    for (size_t At = 0; Ok && At < Bytes.size();)
    {
        const ssize_t W = ::write(Fd, Bytes.data() + At, Bytes.size() - At);
        if (W < 0 && errno == EINTR) continue;
        if (W <= 0) Ok = false; else At += static_cast<size_t>(W);
    }
    Ok = Ok && ::fsync(Fd) == 0;
    if (Fd >= 0) ::close(Fd);
    if (!Ok || ::rename(Tmp.c_str(), Path.c_str()) != 0) { ::unlink(Tmp.c_str()); if (Error) *Error = Path + ": cannot be written"; return false; }
    return true;
}

} // namespace

bool CommitFolder(const std::string &Folder, const std::string &Package, const std::string &Label, Table *Store,
                  CommitResult *Out, std::string *Error, const CommitOptions &O)
{
    std::error_code Ec;
    if (!fs::is_directory(Folder, Ec)) { if (Error) *Error = Folder + ": not a folder"; return false; }
    FolderSource Src(Folder);
    return Commit(Src, Package, Label, Store, Out, Error, O);
}

bool Commit(Source &Src, const std::string &Package, const std::string &Label, Table *Store,
            CommitResult *Out, std::string *Error, const CommitOptions &O)
{
    const std::string &Parent = O.Parent;
    const int Level = O.Level;
    if (!Parent.empty() && !Store) { if (Error) *Error = "a commit over a parent needs the content store"; return false; }
    CommitResult R;
    // (a node given whole keeps the file name it has, a leading dot included: ".NET Runtime 10.0.14 (Linux x64)")
    if (!SafeLabel(Label) && !(!O.NodeBytes.empty() && Label.size() > 1 && Label.front() == '.' && SafeLabel(Label.substr(1))))
    { if (Error) *Error = "a label that cannot name a file: " + Label; return false; }
    std::error_code Ec;
    R.Node = Package + "/" + Label + ".json";
    // (the unit is joined to the node by CIDs, never by name: a label with a leading dot, ".NET Runtime 10.0.14", names
    // a unit without it, since the engine's cache, like every listing of a folder, leaves hidden files out)
    std::string UnitName = Label;
    while (!UnitName.empty() && UnitName.front() == '.') UnitName.erase(0, 1);
    const std::string UnitPath = Package + "/" + (UnitName.empty() ? std::string("unit") : UnitName) + ".vgtz";
    if (fs::exists(R.Node, Ec) || fs::exists(UnitPath, Ec)) { if (Error) *Error = Label + ": the package has a node or unit of that name"; return false; }

    auto Clock = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    double Tp = Clock();
    auto Lap = [&](double &Into) { const double N = Clock(); Into += N - Tp; Tp = N; };
    // items in parallel, as many threads as there are items up to Threads (Parallel::For keeps small counts on one
    // thread, which is right for small items, not for a few big files or containers)
    auto Par = [&](size_t N, auto &&F) {
        const unsigned T = std::max(1u, O.Threads ? static_cast<unsigned>(std::min<size_t>(N, O.Threads)) : Parallel::Threads(N));
        Parallel::Run<Parallel::NoState>(N, T, [&](Parallel::NoState &, size_t I) { F(I); });
    };
    // 1. the source's entries, in path order
    std::vector<SourceEntry> Listed;
    if (!Src.List(&Listed, Error)) return false;
    fs::create_directories(Package, Ec);
    std::vector<Entry> E(Listed.size());
    for (size_t I = 0; I < Listed.size(); ++I) E[I].S = std::move(Listed[I]);
    Lap(R.ListS);

    // 2. every file hashed once (files in parallel; each read in place, pages dropped behind)
    std::vector<std::string> Errs(E.size());
    std::atomic<uint64_t> Known{ 0 };
    std::atomic<size_t> Kept{ 0 };
    std::atomic<uint64_t> CopyBytes{ 0 };
    Par(E.size(), [&](size_t I) {
        if (E[I].S.K != StateEntry::File) return;
        // a recipe the store has seen: the same bytes as then, nothing read (a build's untouched files, every version)
        const std::string Rc = Store ? Src.Recipe(E[I].S) : std::string();
        if (!Rc.empty())
        {
            std::string V, Pc;
            Key K;
            if (Store->Get(KeyOf(KindAnswer, "recipe:" + Rc), &V) && V.size() > 1 && KeyOfCid(V, &K) && Store->Get(K, &Pc) && Pc.size() % 32 == 0)
            {
                E[I].H.Cid = V; E[I].H.Size = E[I].S.Size;
                E[I].H.Pieces.resize(Pc.size() / 32);
                for (size_t J = 0; J < E[I].H.Pieces.size(); ++J) std::memcpy(E[I].H.Pieces[J].data(), Pc.data() + J * 32, 32);
                if (Cid::OfPieces(E[I].H.Pieces, E[I].H.Size) == V) { Known.fetch_add(1); return; }   // (checked, not trusted)
                E[I].H = Hashed{};
            }
        }
        auto F = Src.Bytes(E[I].S, &Errs[I]);
        if (!F) { if (Errs[I].empty()) Errs[I] = E[I].S.Path + ": its bytes do not read"; return; }
        E[I].H = HashBytes(F->P, F->N, 1, F->N >= (64u << 10) && Store ? &E[I].Fp : nullptr);
        if (!Rc.empty()) E[I].Recipe = Rc;
        // (kept for the steps after: at most 256 mappings, and scratch copies only up to KeepCopies bytes in all)
        if (F->Copy) { if (CopyBytes.fetch_add(F->N) + F->N > O.KeepCopies) return; }
        if (Kept.fetch_add(1) < 256) E[I].Bytes = std::move(F);
    });
    R.KnownByRecipe = Known.load();
    Lap(R.HashS);
    for (const std::string &X : Errs) if (!X.empty()) { if (Error) *Error = X; return false; }
    if (O.MinFree)
    {   // the most this commit can write: every file's bytes once (members), plus the scratch it reads bases into
        uint64_t Most = 0;
        for (const Entry &X : E) Most += X.H.Size;
        const auto Sp = fs::space(fs::absolute(Package, Ec), Ec);
        if (!Ec && Sp.available < Most + O.MinFree)
        { if (Error) *Error = "not enough room: " + std::to_string(Sp.available >> 30) + " GB free, this commit may write up to " + std::to_string(Most >> 30) + " GB and " + std::to_string(O.MinFree >> 30) + " GB must stay free"; return false; }
    }

    // 3. the unit: a line for each CID nothing makes yet. Items are the source's files, then the members found in the
    //    containers decoded among them (spec 29, 6.3), each placed alike: made already, a patch, or new.
    const std::string Work = Package + "/.vgbuild-" + std::to_string(::getpid());
    UnitWriter U(Work, Level);
    const std::string PkgAbs = fs::absolute(Package, Ec).lexically_normal().string();
    auto MadeHere = [&](const std::string &C) {
        std::string By;
        return Store && Store->Get(KeyOf(KindNode, "made:" + C), &By) && fs::path(By).parent_path() == fs::path(PkgAbs) && fs::exists(By, Ec);
    };
    struct Item
    {
        std::string Addr;                  // its path, or <container's address>#<ENC>:<member>
        Hashed H;
        std::shared_ptr<Flat> Bytes;
        const SourceEntry *S = nullptr;    // a file of the source (its bytes read again when not kept)
        std::vector<uint64_t> Fp;
        unsigned Depth = 0;
        bool Coded = false, InOpen = false;   // made by a coded line / by an open line's container
        bool Provider = false;                // holds side inputs (decoders.json side_providers), or is inside one
        bool Probe = false;                   // inside a provider the package made already: looked at, no line written
        std::string MadeBy;                   // a member that is a range of its coded container: the pieces over it
        bool Gap = false;                     // the bytes between a coded content's members, or its record: stored, never decoded
        bool SeekRead = false;                // a container kept whole (no plugin, refused): read by seeking, stored in small frames
    };
    std::deque<Item> Items;
    for (Entry &X : E)
        if (X.S.K == StateEntry::File)
        {
            ++R.Files; R.Bytes += X.H.Size;
            Item I; I.Addr = X.S.Path; I.H = X.H; I.Bytes = X.Bytes; I.S = &X.S; I.Fp = X.Fp;
            Items.push_back(std::move(I));
        }
    // 3a. containers: what a plugin reads is decoded and proven here, its members become items of their own
    std::vector<std::shared_ptr<Flat>> Held;                // contents the members' bytes are windows into
    std::vector<std::shared_ptr<std::string>> GapHeld;      // the gap files' bytes
    // a coded container's content (its CID and bytes) and the CIDs its pieces name, in order: its part of the anchor
    std::map<std::string, std::string> ContentOf;           // container CID -> content CID
    std::map<std::string, std::vector<std::string>> PiecesOf;   // content CID -> the CIDs of its pieces, first seen order
    std::map<std::string, std::shared_ptr<Flat>> ContentBytes;
    std::map<std::string, std::string> GapOf, RecOf;        // container CID -> its gap file's, its record's CID (files of their own)
    std::vector<std::string> CodedCids;                     // containers and contents the unit makes by coded/pieces lines
    std::unordered_set<std::string> Looked, SideUsed;       // (SideUsed: CIDs a coded or open line names as a side input)
    auto MemberAddr = [](const std::string &A, const std::string &Enc, const std::string &P) {
        std::string M;
        for (char C : P) { if (C == '#') M += "%23"; else if (C == '\t' || C == '\n' || C == '\r') M += ' '; else M += C; }
        return A + "#" + Enc + ":" + M;
    };
    auto Lower = [](std::string X) { std::transform(X.begin(), X.end(), X.begin(), [](unsigned char C) { return std::tolower(C); }); return X; };
    // where side inputs are looked for (spec 26.4): every item by its address, any case (the first in path order wins),
    // and each decoded container's members
    std::map<std::string, size_t> ByLower;
    std::unordered_map<std::string, std::vector<size_t>> MembersOf;   // "<container address>#<ENC>" -> its members
    for (size_t I = 0; I < Items.size(); ++I) { Items[I].Provider = SideProvider(Items[I].Addr); ByLower.emplace(Lower(Items[I].Addr), I); }
    auto Push = [&](Item &&Mi, const std::string &Of) {
        Items.push_back(std::move(Mi));
        const size_t I = Items.size() - 1;
        ByLower.emplace(Lower(Items[I].Addr), I);
        MembersOf[Of].push_back(I);
    };
    // a side file's bytes, kept on its item once read (side files are few; the plans of a wave ask in parallel)
    std::array<std::mutex, 64> BytesMu;
    auto BytesOf = [&](size_t I) -> std::shared_ptr<Flat> {
        std::lock_guard<std::mutex> G(BytesMu[I % BytesMu.size()]);
        Item &X = Items[I];
        if (!X.Bytes && X.S) { std::string BErr; X.Bytes = Src.Bytes(*X.S, &BErr); }
        return X.Bytes && X.Bytes->N == X.H.Size ? X.Bytes : nullptr;
    };
    const SideFinder Find = [&](const std::string &Q) {
        std::vector<SideFile> Found;
        const size_t H = Q.find('#');
        const std::string File = Lower(Q.substr(0, H));
        std::vector<size_t> Hits;
        if (File.find_first_of("*?[") == std::string::npos) { if (const auto It = ByLower.find(File); It != ByLower.end()) Hits.push_back(It->second); }
        else
        {   // a wildcard: as many folders deep (fnmatch's '*' crosses '/' as Python's does), in path order
            const auto Slashes = std::count(File.begin(), File.end(), '/'), Hashes = std::count(File.begin(), File.end(), '#');
            for (const auto &[A, I] : ByLower)
                if (std::count(A.begin(), A.end(), '/') == Slashes && std::count(A.begin(), A.end(), '#') == Hashes && ::fnmatch(File.c_str(), A.c_str(), FNM_NOESCAPE) == 0)
                    Hits.push_back(I);
        }
        for (size_t Cur : Hits)
        {   // then "#ENC:member" (or "#ENC": a stream's one member) into what was decoded, part by part
            bool Ok = true;
            for (size_t P = H; Ok && P != std::string::npos;)
            {
                const size_t N = Q.find('#', P + 1);
                const std::string Part = Q.substr(P + 1, N == std::string::npos ? std::string::npos : N - P - 1);
                const size_t Colon = Part.find(':');
                const std::string Enc = Part.substr(0, Colon);
                const auto M = MembersOf.find(Items[Cur].Addr + "#" + Enc);
                Ok = false;
                if (M != MembersOf.end())
                {
                    if (Colon == std::string::npos) { if (M->second.size() == 1) { Cur = M->second[0]; Ok = true; } }
                    else
                    {
                        const std::string Want = MemberAddr(Items[Cur].Addr, Enc, Part.substr(Colon + 1));
                        for (size_t J : M->second) if (Items[J].Addr == Want) { Cur = J; Ok = true; break; }
                    }
                }
                P = N;
            }
            if (!Ok) continue;
            if (auto B = BytesOf(Cur)) Found.push_back({ Items[Cur].Addr, Items[Cur].H.Cid, std::move(B) });
        }
        return Found;
    };
    auto CidsOf = [](const std::vector<SideFile> &S) { std::vector<std::string> V; for (const SideFile &X : S) V.push_back(X.Cid); return V; };
    auto Example = [](std::vector<std::string> &V, const std::string &X) { if (V.size() < 5) V.push_back(X); };

    // One container looked at, in two halves. Plan: detection, decoding, the proof, its members hashed (in parallel with
    // the rest of its wave; nothing shared is written, the items it reads do not change during a wave). Apply: its lines,
    // counts and members, in item order, so the unit is the same whatever the threads.
    enum class Way { Skip, Waits, Whole, Opened, Coded, Probed };
    struct Outcome
    {
        Way K = Way::Skip;
        std::string Why;                                    // Waits: the side input waited for; Whole: why it is kept whole
        bool Undecoded = false, SideMissing = false;        // (Whole: no plugin reads it / a side input not found)
        std::vector<std::string> Refusals;                  // candidates refused before the one taken
        std::string Enc;
        uint32_t Version = 0;
        std::vector<std::string> Sides;
        std::shared_ptr<Flat> Bytes, Content, Record;       // Opened: the container (its members are windows into it)
        std::vector<Item> Ms;
        Hashed Ch;
        std::string Pieces;
        std::shared_ptr<std::string> Gap;                   // the bytes between the content's members
        Hashed GapH;                                        // ... their CID, when the pieces line names it (GapRef)
        std::vector<uint64_t> GapFp;
        Hashed RecH;                                        // the record's CID (a file of its own)
        std::vector<uint64_t> RecFp;
        bool OneMember = false, GapRef = false;
    };
    // Final: no more items will come, so what a side input was waited for is decided with the sides found (or kept whole).
    auto Plan = [&](size_t K, bool Probe, bool Final) -> Outcome {
        Outcome Oc;
        const Item &It = Items[K];
        std::shared_ptr<Flat> B = It.Bytes;
        if (!B && It.S) { std::string BErr; B = Src.Bytes(*It.S, &BErr); }   // (not kept on the item: one mapping per container in flight)
        if (!B || B->N != It.H.Size) return Oc;
        const Detection D = Detect(B->P, It.H.Size, It.Addr, Find, It.H.Cid, It.Provider);
        // (a provider never waits: what others wait for is inside it, and a side inside itself is no side of its own)
        if (!Final && !It.Provider && !D.Missing.empty()) { Oc.K = Way::Waits; Oc.Why = D.Missing; return Oc; }
        if (D.K == Detection::SideMissing) { if (!Probe) { Oc.K = Way::Whole; Oc.SideMissing = true; Oc.Why = It.Addr + ": " + D.Why; } return Oc; }
        if (Probe && D.K != Detection::Container) return Oc;
        if (D.K == Detection::NoPlugin) { Oc.K = Way::Whole; Oc.Undecoded = true; Oc.Why = It.Addr + " (" + D.Type + ")"; return Oc; }
        if (D.K == Detection::Refused) { Oc.K = Way::Whole; Oc.Why = It.Addr + ": " + D.Why; return Oc; }
        if (D.K != Detection::Container) return Oc;
        for (const Candidate &C : D.Ok)
        {
            std::vector<Item> Ms;
            auto Member = [&](const std::string &Path) {
                Item Mi; Mi.Addr = MemberAddr(It.Addr, C.Enc, Path); Mi.Depth = It.Depth + 1; Mi.Probe = Probe;
                Mi.Provider = It.Provider || SideProvider(Mi.Addr);
                return Mi;
            };
            Oc.Enc = C.Enc; Oc.Version = C.Version; Oc.Sides = CidsOf(C.Sides);
            if (C.ListOnly)
            {   // read in place: the container stays a file; each member a range of it (or pieces, in several runs), its
                // line written here so no reader lists and hashes the container again (the work built into the unit)
                for (const plugins::Member &M : C.Members)
                {
                    if (M.kind != VG_FILE || M.where != VG_IN_CONTAINER || M.extents.empty()) continue;
                    bool Out = false;
                    uint64_t Len = 0;
                    std::string By;
                    for (const vg_extent &X : M.extents)
                    {
                        if (X.at + X.n > It.H.Size || X.n == 0) { Out = true; break; }
                        By += (By.empty() ? "" : ", ") + It.H.Cid + " " + std::to_string(X.at) + ".." + std::to_string(X.at + X.n);
                        Len += X.n;
                    }
                    if (Out || Len == 0) continue;
                    Item Mi = Member(M.path); Mi.InOpen = true;
                    if (M.extents.size() == 1) Mi.Bytes = std::make_shared<Flat>(B->P + M.extents[0].at, M.extents[0].n, -1, false);
                    else
                    {
                        auto Buf = std::make_shared<std::string>();
                        Buf->reserve(static_cast<size_t>(Len));
                        for (const vg_extent &X : M.extents) Buf->append(reinterpret_cast<const char *>(B->P + X.at), static_cast<size_t>(X.n));
                        Mi.Bytes = std::shared_ptr<Flat>(new Flat(reinterpret_cast<const unsigned char *>(Buf->data()), Buf->size(), -1, false), [Buf](Flat *F) { delete F; });
                    }
                    Mi.H = HashBytes(Mi.Bytes->P, Mi.Bytes->N, 1);
                    Mi.MadeBy = std::move(By);
                    Ms.push_back(std::move(Mi));
                }
                Oc.K = Probe ? Way::Probed : Way::Opened; Oc.Bytes = B; Oc.Ms = std::move(Ms);
                return Oc;
            }
            Decoded Dd;
            std::string DErr;
            if (!DecodeProven(C, B->P, It.H.Size, It.H.Cid, Work, &Dd, &DErr)) { if (!Probe) Oc.Refusals.push_back(It.Addr + ": " + DErr); continue; }
            // the members, as windows into the content (a member in several runs is copied once, flat)
            struct Run { uint64_t At, N, MemberAt; size_t Member; };
            std::vector<Run> Runs;
            bool Bad = false;
            for (const plugins::Member &M : Dd.Members)
            {
                if (M.kind != VG_FILE) continue;
                if (M.where == VG_IN_CONTAINER)
                {   // a range of the container as it is (a zip's stored member): its bytes are in the content's in-between
                    // bytes already, so a pieces line over the container's own CID makes it, nothing stored twice
                    Item Mi = Member(M.path);
                    std::string By;
                    uint64_t Len = 0;
                    for (const vg_extent &X : M.extents)
                    {
                        if (X.at + X.n > It.H.Size) { Bad = true; break; }
                        if (!X.n) continue;
                        By += (By.empty() ? "" : ", ") + It.H.Cid + " " + std::to_string(X.at) + ".." + std::to_string(X.at + X.n);
                        Len += X.n;
                    }
                    if (Bad) break;
                    if (M.extents.size() == 1) Mi.Bytes = std::make_shared<Flat>(B->P + M.extents[0].at, M.extents[0].n, -1, false);
                    else
                    {
                        auto Buf = std::make_shared<std::string>();
                        Buf->reserve(static_cast<size_t>(Len));
                        for (const vg_extent &X : M.extents) Buf->append(reinterpret_cast<const char *>(B->P + X.at), static_cast<size_t>(X.n));
                        Mi.Bytes = std::shared_ptr<Flat>(new Flat(reinterpret_cast<const unsigned char *>(Buf->data()), Buf->size(), -1, false), [Buf](Flat *F) { delete F; });
                    }
                    Mi.H = HashBytes(Mi.Bytes->P, Mi.Bytes->N, 1, Mi.Bytes->N >= (64u << 10) && Store && !Probe ? &Mi.Fp : nullptr);
                    if (Len) Mi.MadeBy = std::move(By);
                    Ms.push_back(std::move(Mi));
                    continue;
                }
                if (M.where != VG_IN_CONTENT) { Bad = true; break; }
                Item Mi = Member(M.path);
                uint64_t Off = 0;
                for (const vg_extent &X : M.extents)
                {
                    if (X.at + X.n > Dd.Content->N) { Bad = true; break; }
                    Runs.push_back({ X.at, X.n, Off, Ms.size() });
                    Off += X.n;
                }
                if (Bad) break;
                if (M.extents.size() == 1) Mi.Bytes = std::make_shared<Flat>(Dd.Content->P + M.extents[0].at, M.extents[0].n, -1, false);
                else
                {   // a member in several runs: its bytes joined once (the Flat keeps the buffer alive)
                    auto Buf = std::make_shared<std::string>();
                    Buf->reserve(static_cast<size_t>(Off));
                    for (const vg_extent &X : M.extents) Buf->append(reinterpret_cast<const char *>(Dd.Content->P + X.at), static_cast<size_t>(X.n));
                    Mi.Bytes = std::shared_ptr<Flat>(new Flat(reinterpret_cast<const unsigned char *>(Buf->data()), Buf->size(), -1, false),
                                                     [Buf](Flat *F) { delete F; });
                }
                Mi.H = HashBytes(Mi.Bytes->P, Mi.Bytes->N, 1, Mi.Bytes->N >= (64u << 10) && Store && !Probe ? &Mi.Fp : nullptr);
                Ms.push_back(std::move(Mi));
            }
            if (Bad) { if (!Probe) Oc.Refusals.push_back(It.Addr + ": " + C.Enc + " lists a member outside its content"); continue; }
            {   // (a range member with the same bytes as a member of the content is made by that one's line: a range line
                // would make a CID the content is assembled from, out of the container made from that content)
                std::unordered_set<std::string> InContent;
                for (const Run &X : Runs) InContent.insert(Ms[X.Member].H.Cid);
                for (Item &Mi : Ms) if (!Mi.MadeBy.empty() && InContent.count(Mi.H.Cid)) Mi.MadeBy.clear();
            }
            if (Probe) { Oc.K = Way::Probed; Oc.Content = Dd.Content; Oc.Bytes = B; Oc.Ms = std::move(Ms); return Oc; }   // (looked at; made already)
            // the content: its members' runs in order, the bytes between them as one add
            std::sort(Runs.begin(), Runs.end(), [](const Run &A, const Run &X) { return A.At < X.At; });
            // (the bytes between members are a file of their own, its CID written as \x01 until it is known: stored or
            // patched like any file, its previous build found by its address; Inline is the same line with them as the
            // line's own add, for the one case the file cannot be used)
            std::string Pieces, Inline, Gap;
            size_t NPieces = 0;
            uint64_t At = 0;
            auto Sep = [&] { if (NPieces++) Pieces += ", "; };
            for (const Run &X : Runs)
            {   // (members sharing bytes, a cabinet's duplicates: a run covered already adds only the part that is not)
                uint64_t S0 = X.At, Mo = X.MemberAt, N0 = X.N;
                if (S0 + N0 <= At) continue;
                if (S0 < At) { Mo += At - S0; N0 -= At - S0; S0 = At; }
                if (S0 > At)
                {
                    const bool First = !NPieces; Sep();
                    if (!First) Inline += ", ";
                    Pieces += "\x01 " + std::to_string(Gap.size()) + ".." + std::to_string(Gap.size() + S0 - At); Inline += "new " + std::to_string(S0 - At);
                    Gap.append(reinterpret_cast<const char *>(Dd.Content->P + At), static_cast<size_t>(S0 - At));
                }
                if (N0)
                {
                    const bool First = !NPieces; Sep();
                    if (!First) Inline += ", ";
                    const std::string Pc = Ms[X.Member].H.Cid + " " + std::to_string(Mo) + ".." + std::to_string(Mo + N0);
                    Pieces += Pc; Inline += Pc;
                }
                At = S0 + N0;
            }
            if (At < Dd.Content->N)
            {
                const bool First = !NPieces; Sep();
                if (!First) Inline += ", ";
                Pieces += "\x01 " + std::to_string(Gap.size()) + ".." + std::to_string(Gap.size() + Dd.Content->N - At); Inline += "new " + std::to_string(Dd.Content->N - At);
                Gap.append(reinterpret_cast<const char *>(Dd.Content->P + At), static_cast<size_t>(Dd.Content->N - At));
            }
            Oc.Ch = HashBytes(Dd.Content->P, Dd.Content->N, 1);
            Oc.RecH = HashBytes(Dd.Record->P, Dd.Record->N, 1, Dd.Record->N >= (64u << 10) && Store ? &Oc.RecFp : nullptr);
            if (!Gap.empty())
            {
                Oc.GapH = HashBytes(reinterpret_cast<const unsigned char *>(Gap.data()), Gap.size(), 1, Gap.size() >= (64u << 10) && Store ? &Oc.GapFp : nullptr);
                // (a gap that is the container itself would make it from itself: kept in the line)
                if (Oc.GapH.Cid == It.H.Cid) Pieces = std::move(Inline);
                else
                {
                    for (size_t P0; (P0 = Pieces.find('\x01')) != std::string::npos;) Pieces.replace(P0, 1, Oc.GapH.Cid);
                    Oc.GapRef = true;
                }
            }
            // (a content that is one of its members, a stream's: that member's own line makes it, no pieces line over itself)
            Oc.OneMember = std::any_of(Ms.begin(), Ms.end(), [&](const Item &Mi) { return Mi.H.Cid == Oc.Ch.Cid; });
            Oc.K = Way::Coded; Oc.Content = Dd.Content; Oc.Record = Dd.Record; Oc.Ms = std::move(Ms);
            if (std::any_of(Oc.Ms.begin(), Oc.Ms.end(), [](const Item &Mi) { return !Mi.MadeBy.empty(); })) Oc.Bytes = B;   // (their windows)
            Oc.Pieces = Pieces.empty() ? std::string("new 0") : std::move(Pieces);
            Oc.Gap = std::make_shared<std::string>(std::move(Gap));
            return Oc;
        }
        return Oc;
    };
    auto Apply = [&](size_t K, Outcome &Oc) -> bool {
        for (const std::string &X : Oc.Refusals) { ++R.Refused; Example(R.RefusedExamples, X); }
        auto Members = [&] { const std::string Of = Items[K].Addr + "#" + Oc.Enc; for (Item &Mi : Oc.Ms) Push(std::move(Mi), Of); };
        switch (Oc.K)
        {
        case Way::Whole:
            Items[K].SeekRead = true;
            if (Oc.Undecoded) { ++R.Undecoded; Example(R.UndecodedExamples, Oc.Why); }
            else { ++R.Refused; if (Oc.SideMissing) ++R.SideMissing; Example(R.RefusedExamples, Oc.Why); }
            return true;
        case Way::Opened:
        {   // (its encoding declared: the table says what the container is; its members' lines, not an open line)
            U.AddEnc(Oc.Enc, Oc.Version);
            for (Item &Mi : Oc.Ms)
            {
                std::string LErr;
                if (Mi.H.Cid == Items[K].H.Cid || MadeHere(Mi.H.Cid) || U.Makes(Mi.H.Cid)) continue;   // (one member that is all of it: its own file)
                const bool Ok = Mi.MadeBy.find(", ") == std::string::npos
                    ? (U.AddRange(Mi.Addr, Mi.H.Size, Mi.H.Cid, Items[K].H.Cid, std::stoull(Mi.MadeBy.substr(Mi.MadeBy.rfind(' ') + 1)),
                                  std::stoull(Mi.MadeBy.substr(Mi.MadeBy.find("..") + 2))), true)
                    : U.AddPieces(Mi.Addr, Mi.H.Size, Mi.H.Cid, nullptr, 0, Mi.MadeBy, &LErr);
                if (!Ok) { if (Error) *Error = LErr; return false; }
            }
            for (const std::string &X : Oc.Sides) SideUsed.insert(X);
            ++R.Opened;
            Held.push_back(Oc.Bytes);
            Members();
            return true;
        }
        case Way::Probed:
            ++R.Probed;
            if (Oc.Content) Held.push_back(Oc.Content);
            if (Oc.Bytes) Held.push_back(Oc.Bytes);
            Members();
            return true;
        case Way::Coded:
        {
            std::string LErr;
            // (a content that is the container itself, bit for bit: a coded line would make the CID from itself; the
            // pieces line over its members makes it, or, when it is one member too, that member's own line does)
            const bool Itself = Oc.Ch.Cid == Items[K].H.Cid;
            if (Itself && Oc.OneMember) { Members(); return true; }
            if (!Itself) U.AddEnc(Oc.Enc, Oc.Version);
            // (the gap file the pieces line names: an item of its own, stored with the new files; one that is the whole
            // content needs no pieces line, its own line makes the content)
            const bool WantPieces = !Oc.OneMember && !MadeHere(Oc.Ch.Cid);
            const bool GapIsContent = Oc.GapRef && Oc.GapH.Cid == Oc.Ch.Cid;
            const bool InlineGap = !Oc.GapRef && Oc.Gap;
            // (the record a file of its own too: compressed, and patched over the container's last build; one that is the
            // container or its content would make it from itself, kept in the unit as it is)
            const bool RecFile = !Itself && Oc.RecH.Size && Oc.RecH.Cid != Items[K].H.Cid && Oc.RecH.Cid != Oc.Ch.Cid;
            if ((!Itself && !U.AddCoded(Items[K].Addr, Items[K].H.Size, Items[K].H.Cid, Oc.Enc, Oc.Record->P, Oc.Record->N, Oc.Ch.Cid, Oc.Sides, &LErr,
                                        RecFile ? Oc.RecH.Cid : std::string())) ||
                (WantPieces && !GapIsContent &&
                 !U.AddPieces(Items[K].Addr + "#" + Oc.Enc, Oc.Ch.Size, Oc.Ch.Cid, InlineGap ? reinterpret_cast<const unsigned char *>(Oc.Gap->data()) : nullptr,
                              InlineGap ? Oc.Gap->size() : 0, Oc.Pieces, &LErr)))
            { if (Error) *Error = LErr; return false; }
            if (RecFile && !U.Makes(Oc.RecH.Cid) && !MadeHere(Oc.RecH.Cid))
            {
                Item Ri;
                Ri.Addr = Items[K].Addr + "#" + Oc.Enc + "#rec";
                Ri.H = Oc.RecH; Ri.Fp = std::move(Oc.RecFp); Ri.Depth = Items[K].Depth + 1; Ri.Gap = true; Ri.Bytes = Oc.Record;
                Items.push_back(std::move(Ri));
            }
            if (WantPieces && Oc.GapRef)
            {
                Item Gi;
                Gi.Addr = Items[K].Addr + "#" + Oc.Enc + "#gap";
                Gi.H = Oc.GapH; Gi.Fp = std::move(Oc.GapFp); Gi.Depth = Items[K].Depth + 1; Gi.Gap = true;
                GapHeld.push_back(Oc.Gap);
                Gi.Bytes = std::make_shared<Flat>(reinterpret_cast<const unsigned char *>(Oc.Gap->data()), Oc.Gap->size(), -1, false);
                Items.push_back(std::move(Gi));
            }
            for (const std::string &X : Oc.Sides) SideUsed.insert(X);
            for (Item &Mi : Oc.Ms)                                        // members that are ranges of the container
                if (!Mi.MadeBy.empty())
                {
                    if (!MadeHere(Mi.H.Cid) && !U.Makes(Mi.H.Cid) &&
                        !U.AddPieces(Mi.Addr, Mi.H.Size, Mi.H.Cid, nullptr, 0, Mi.MadeBy, &LErr)) { if (Error) *Error = LErr; return false; }
                    Mi.Coded = true;
                }
            Items[K].Coded = true;
            ++R.Decoded; R.Members += Oc.Ms.size();
            if (!Itself)
            {
                ContentOf[Items[K].H.Cid] = Oc.Ch.Cid;
                ContentBytes[Oc.Ch.Cid] = Oc.Content;
                if (Oc.GapRef && Oc.GapH.Cid != Oc.Ch.Cid)
                {   // (its bytes kept alive with the view: the anchor is written at the end of the commit)
                    GapOf[Items[K].H.Cid] = Oc.GapH.Cid;
                    GapHeld.push_back(Oc.Gap);
                    ContentBytes[Oc.GapH.Cid] = std::make_shared<Flat>(reinterpret_cast<const unsigned char *>(Oc.Gap->data()), Oc.Gap->size(), -1, false);
                }
                if (RecFile) { RecOf[Items[K].H.Cid] = Oc.RecH.Cid; ContentBytes[Oc.RecH.Cid] = Oc.Record; }
                std::vector<std::string> &Pc = PiecesOf[Oc.Ch.Cid];
                if (!Oc.OneMember)
                {
                    std::set<std::string> Seen;
                    for (size_t P0 = 0; P0 < Oc.Pieces.size();)
                    {
                        size_t P1 = Oc.Pieces.find(", ", P0); if (P1 == std::string::npos) P1 = Oc.Pieces.size();
                        const std::string Piece = Oc.Pieces.substr(P0, P1 - P0);
                        const std::string C = Piece.substr(0, Piece.find(' '));
                        if (C != "new" && C != "zero" && Seen.insert(C).second) Pc.push_back(C);
                        P0 = P1 + 2;
                    }
                }
            }
            Held.push_back(Oc.Content);
            if (Oc.Bytes) Held.push_back(Oc.Bytes);
            CodedCids.push_back(Items[K].H.Cid); CodedCids.push_back(Oc.Ch.Cid);
            Members();
            return true;
        }
        default: return true;
        }
    };
    // A wave: the items named (each container decided once by CID: a copy follows its first), planned in parallel, applied
    // in order. A plan that waits for a side input goes to Waiting, its copies with it, stamped with how many items it saw.
    struct Wait { size_t I; size_t Stamp; };
    std::vector<Wait> Waiting;
    auto Wave = [&](const std::vector<size_t> &Idx, bool Final) -> bool {
        const size_t Seen = Items.size();
        std::vector<size_t> Todo;
        std::vector<char> Probe;
        std::vector<std::string> Keys;
        std::unordered_map<std::string, std::vector<size_t>> Copies;   // a key planned in this wave -> the items that share it
        for (size_t K : Idx)
        {
            const Item &It = Items[K];
            if (It.Gap) continue;                                                          // (stored as it is)
            bool P = It.Probe;
            if (!P && MadeHere(It.H.Cid)) { if (!It.Provider) continue; P = true; }       // made already: nothing to do
            if ((It.H.Size < DecodeMin() && !It.Provider) || It.Depth >= DecodeDepth() || (It.InOpen && It.Depth == 0)) continue;
            std::string Key = It.H.Cid + (P ? "?" : "");
            if (!Looked.insert(Key).second) { if (const auto C = Copies.find(Key); C != Copies.end()) C->second.push_back(K); continue; }
            Copies[Key];
            Todo.push_back(K); Probe.push_back(P); Keys.push_back(std::move(Key));
        }
        std::vector<Outcome> Plans(Todo.size());
        Par(Todo.size(), [&](size_t J) { Plans[J] = Plan(Todo[J], Probe[J] != 0, Final); });
        for (size_t J = 0; J < Todo.size(); ++J)
        {
            if (Plans[J].K == Way::Waits)
            {
                Looked.erase(Keys[J]);
                Waiting.push_back({ Todo[J], Seen });
                for (size_t C : Copies[Keys[J]]) Waiting.push_back({ C, Seen });
            }
            else if (!Apply(Todo[J], Plans[J])) return false;
            Plans[J] = Outcome{};                                                          // (its members are items now)
        }
        return true;
    };
    // Every item, wave by wave, members after their containers. A container waiting for a side input not among the items
    // yet is planned again once items were added since (its side may be a member of a container decoded later: TotK's
    // dictionaries); when nothing more comes for any, they are decided with what was found, and whatever that adds goes on.
    for (size_t K = 0;;)
    {
        while (K < Items.size())
        {
            std::vector<size_t> Idx;
            for (; K < Items.size(); ++K) Idx.push_back(K);
            if (!Wave(Idx, false)) { fs::remove_all(Work, Ec); return false; }
        }
        if (Waiting.empty()) break;
        std::vector<Wait> Again;
        Again.swap(Waiting);
        std::vector<size_t> Idx;
        bool Final = false;
        for (const Wait &W : Again) { if (W.Stamp < Items.size()) Idx.push_back(W.I); else Waiting.push_back(W); }
        if (Idx.empty()) { Final = true; for (const Wait &W : Waiting) Idx.push_back(W.I); Waiting.clear(); }
        if (!Wave(Idx, Final)) { fs::remove_all(Work, Ec); return false; }
    }

    Lap(R.DecodeS);

    // 3b. what needs storage: every item no line makes yet (not decoded, not read in place), first address each
    std::vector<Item *> New;
    {
        std::unordered_set<std::string> Seen;
        for (Item &It : Items)
        {
            // (a probed member is stored only when a line names it as a side input and nothing makes it)
            if (It.Probe ? !SideUsed.count(It.H.Cid) : (It.Coded || It.InOpen)) continue;
            if (MadeHere(It.H.Cid) || U.Makes(It.H.Cid)) continue;
            if (!Seen.insert(It.H.Cid).second) continue;
            New.push_back(&It);
            ++R.NewFiles; R.NewBytes += It.H.Size;
        }
    }
    // THE ANCHOR (PLAN_REBUILD 4d, decisions 25 and 26): with the parent's anchor at hand (its files in address order, a
    // coded container's content in its place, kept flat by the parent's build), every new item of this version goes into
    // one stream, in address order, compressed with the parent's anchor as each frame's prefix: whatever a file was in
    // the parent, under any name, its bytes are found. The stream's base is named "@<parent node CID>".
    std::string AnchorParent, AnchorFlat;
    if (!Parent.empty() && Store && !O.FlatCache.empty())
    {
        std::ifstream Pi(Parent, std::ios::binary);
        const std::string PBytes((std::istreambuf_iterator<char>(Pi)), {});
        size_t Pa = 0;
        const std::string PC = PBytes.empty() ? std::string() : Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, PBytes.size() - Pa); std::memcpy(B, PBytes.data() + Pa, K); Pa += K; return K; });
        if (!PC.empty() && fs::exists(O.FlatCache + "/anchor-" + PC, Ec)) { AnchorParent = PC; AnchorFlat = O.FlatCache + "/anchor-" + PC; }
    }
    const bool AnchorMode = !AnchorParent.empty();
    // Small new files go into one SOLID stream (sorted by kind, then path), each a range of it: compressed together
    // (one file's bytes help the next), patched over an earlier stream of the package (version to version, wherever a
    // file moved), with no member or zip entry per file. A file of the stream is read by decoding the stream.
    constexpr uint64_t SolidMax = 256u << 10;
    constexpr uint64_t SolidBaseMax = 128u << 20;           // the recent streams a new stream is patched over, joined
    std::vector<Item *> Solid;
    std::unique_ptr<Item> SolidItem;
    std::vector<std::pair<uint64_t, uint64_t>> SolidAt;     // each solid file's place in the stream
    {
        std::vector<Item *> Rest;
        for (Item *X : New) (X->H.Size > 0 && (AnchorMode || X->H.Size < SolidMax) ? Solid : Rest).push_back(X);
        if (Solid.size() < (AnchorMode ? 1u : 2u)) Solid.clear();
        else
        {
            auto Kind = [](const std::string &A) { const size_t S = A.rfind('/'), D = A.rfind('.'); return D != std::string::npos && (S == std::string::npos || D > S) ? A.substr(D) : std::string(); };
            if (AnchorMode) std::stable_sort(Solid.begin(), Solid.end(), [&](const Item *X, const Item *Y) { return X->Addr < Y->Addr; });
            else std::stable_sort(Solid.begin(), Solid.end(), [&](const Item *X, const Item *Y) { const std::string Kx = Kind(X->Addr), Ky = Kind(Y->Addr); return Kx != Ky ? Kx < Ky : X->Addr < Y->Addr; });
            fs::create_directories(Work, Ec);
            const std::string SP = Work + "/solid.bin";
            const int Fd = ::open(SP.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (Fd < 0) { if (Error) *Error = SP + ": cannot be written"; return false; }
            uint64_t At = 0;
            for (Item *X : Solid)
            {
                std::shared_ptr<Flat> F = X->Bytes;
                std::string BE;
                if (!F && X->S) F = std::shared_ptr<Flat>(Src.Bytes(*X->S, &BE));
                if (!F || F->N != X->H.Size) { ::close(Fd); if (Error) *Error = X->Addr + ": its bytes do not read" + (BE.empty() ? "" : ": " + BE); return false; }
                for (uint64_t W = 0; W < F->N;) { const ssize_t K = ::write(Fd, F->P + W, static_cast<size_t>(std::min<uint64_t>(F->N - W, 8u << 20))); if (K <= 0) { ::close(Fd); if (Error) *Error = SP + ": the disk is full or failing"; return false; } W += static_cast<uint64_t>(K); }
                SolidAt.emplace_back(At, At + F->N);
                At += F->N;
            }
            ::close(Fd);
            auto M = MapFile(SP, Error);
            if (!M) return false;
            SolidItem = std::make_unique<Item>();
            SolidItem->Addr = AnchorMode ? "#anchor" : "#solid";
            SolidItem->H = HashBytes(M->P, M->N, 0);
            SolidItem->Bytes = std::shared_ptr<Flat>(M.release());
            Rest.push_back(SolidItem.get());
            New = std::move(Rest);
        }
    }
    // A changed item's base comes from its version's ancestors only (USER 12-19: "the deltas have to reflect the actual
    // version structure"): a file's from the parent's state at its path; an archive member's (and a container's gap and
    // record) from the parent's member state at its address; the solid stream's from the ancestors' streams, parent
    // first; a moved file's from the parent's files and members by shared chunks. Only when that is worth a patch and
    // not MaxDepth patches deep already (spec 29, 6.2). No parent: no base.
    std::vector<std::string> BaseOf(New.size());
    StateRoot ParentState{};
    const bool HaveParent = !Parent.empty() && NodeState(*Store, Parent, &ParentState, nullptr);
    std::string ParentCid;
    if (HaveParent)
    {
        std::ifstream Pi(Parent, std::ios::binary);
        const std::string PBytes((std::istreambuf_iterator<char>(Pi)), {});
        size_t Pa = 0;
        ParentCid = Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, PBytes.size() - Pa); std::memcpy(B, PBytes.data() + Pa, K); Pa += K; return K; });
    }
    StateRoot ParentMembers{};
    bool HaveMembers = false;
    if (HaveParent && Store)
    {
        std::string Id;
        HaveMembers = Store->Get(KeyOf(KindNode, "mstate:" + ParentCid), &Id) && ParseStateId(Id, &ParentMembers);
    }
    std::unique_ptr<Bases> Bs;
    if (Store && !O.CacheDir.empty())
    {
        std::unique_ptr<StateReader> PR, MR;
        if (HaveParent) PR = std::make_unique<StateReader>(*Store, ParentState);
        if (HaveMembers) MR = std::make_unique<StateReader>(*Store, ParentMembers);
        std::set<std::string> Need;
        auto Usable = [&](const std::string &C, uint64_t Size, const std::string &Self) {
            if (C.empty() || C == Self || Size < (64u << 10) || !MadeHere(C)) return false;
            std::string D;
            return !(Store->Get(KeyOf(KindNode, "depth:" + C), &D) && std::stoul(D) >= O.MaxDepth);
        };
        for (size_t I = 0; I < New.size(); ++I)
        {
            if (New[I] == SolidItem.get() && AnchorMode) { BaseOf[I] = "@" + AnchorParent; continue; }   // (no depth bound: reads flatten)
            if (New[I]->H.Size < (64u << 10)) continue;
            StateEntry Pe;
            if (PR && New[I]->S && PR->Get(EncName(New[I]->Addr), &Pe) && Pe.K == StateEntry::File && Usable(Pe.Cid, Pe.Size, New[I]->H.Cid))
            { BaseOf[I] = Pe.Cid; Need.insert(Pe.Cid); continue; }
            std::string Prev;
            if (New[I] == SolidItem.get())
            {   // the ancestors' streams joined, parent first (each stream holds only the files new in its build, so a
                // file's last version is usually in an older one): up to 16 under the depth bound, SolidBaseMax bytes in
                // all, the oldest first so the newest is nearest. Measured on Minecraft: 2.5 times smaller than over one.
                std::vector<std::string> Picked;
                uint64_t Total = 0;
                std::string At = ParentCid;
                for (unsigned Hop = 0; !At.empty() && Hop < 4096 && Picked.size() < 16; ++Hop)
                {
                    std::string C, Up;
                    const bool Has = Store->Get(KeyOf(KindNode, "solid:" + At), &C);
                    if (!Store->Get(KeyOf(KindNode, "anc:" + At), &Up)) Up.clear();
                    At = Up;
                    if (!Has) continue;
                    {
                        std::string Sz;
                        const uint64_t N = Store->Get(KeyOf(KindNode, "size:" + C), &Sz) ? std::stoull(Sz) : 0;
                        if (!Usable(C, 1u << 20, New[I]->H.Cid) || (!Picked.empty() && Total + N > SolidBaseMax)) continue;
                        Picked.push_back(C); Total += N; Need.insert(C);
                    }
                }
                for (auto It = Picked.rbegin(); It != Picked.rend(); ++It) BaseOf[I] += (BaseOf[I].empty() ? "" : "+") + *It;
                continue;
            }
            StateEntry Me;
            if (MR && New[I]->Addr.find('#') != std::string::npos && MR->Get(New[I]->Addr, &Me) && Usable(Me.Cid, 1u << 20, New[I]->H.Cid))
            { BaseOf[I] = Me.Cid; Need.insert(Me.Cid); }
        }
        // an item with no counterpart at its address (moved, renamed, split): the match index votes for the CID it
        // shares most chunks with, among the parent's files and members (its ancestry: never a sibling's bytes)
        std::unordered_set<std::string> Ancestral;
        bool AncestralRead = false;
        for (size_t I = 0; I < New.size(); ++I)
        {
            if (!BaseOf[I].empty() || New[I]->Fp.size() < 4 || !PR) continue;
            if (!AncestralRead)
            {
                AncestralRead = true;
                PR->ForEach([&](const StateEntry &E) { if (E.K == StateEntry::File) Ancestral.insert(E.Cid); return true; });
                if (MR) MR->ForEach([&](const StateEntry &E) { Ancestral.insert(E.Cid); return true; });
            }
            std::map<std::string, size_t> Votes;
            for (uint64_t F : New[I]->Fp)
            {
                std::string C;
                if (Store->Get(KeyOf(KindChunk, std::string(reinterpret_cast<const char *>(&F), 8)), &C) && C != New[I]->H.Cid && Ancestral.count(C)) ++Votes[C];
            }
            const auto Best = std::max_element(Votes.begin(), Votes.end(), [](const auto &A, const auto &B) { return A.second < B.second; });
            if (Best == Votes.end() || Best->second * 10 < New[I]->Fp.size() || Best->second < 4) continue;
            if (!Usable(Best->first, 1u << 20, New[I]->H.Cid)) continue;
            BaseOf[I] = Best->first;
            Need.insert(Best->first);
        }
        if (!Need.empty())
        {
            Bs = std::make_unique<Bases>(Work + "/bases", O.CacheDir, O.FlatCache);
            std::string BErr;
            const std::set<std::string> Missing = Bs->Prepare({ Package }, Need, &BErr);
            for (std::string &B : BaseOf)                                           // not made here: stored whole (a
            {                                                                       // joined base: without that part)
                std::string Kept;
                for (size_t P0 = 0, P1; P0 < B.size(); P0 = P1 + 1)
                { P1 = B.find('+', P0); if (P1 == std::string::npos) P1 = B.size(); const std::string C = B.substr(P0, P1 - P0); if (!Missing.count(C)) Kept += (Kept.empty() ? "" : "+") + C; }
                B = std::move(Kept);
            }
        }
    }
    Lap(R.BasesS);
    // a joined base's flat: its parts' flats one after another, in the line's order (made once, in the scratch folder)
    std::mutex JoinMu;
    auto JoinedFlat = [&](const std::string &Joined, std::string *E) -> std::string {
        std::lock_guard<std::mutex> G(JoinMu);
        const std::string To = Work + "/joined-" + std::to_string(std::hash<std::string>()(Joined));
        std::error_code E2;
        if (fs::exists(To, E2)) return To;
        const int W = ::open(To.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        bool Ok = W >= 0;
        for (size_t P0 = 0, P1; Ok && P0 < Joined.size(); P0 = P1 + 1)
        {
            P1 = Joined.find('+', P0); if (P1 == std::string::npos) P1 = Joined.size();
            const std::string Part = Bs->Flat(Joined.substr(P0, P1 - P0), E);
            auto M = Part.empty() ? nullptr : MapFile(Part, E);
            if (!M) { Ok = false; break; }
            for (uint64_t At = 0; Ok && At < M->N;) { const ssize_t X = ::write(W, M->P + At, static_cast<size_t>(std::min<uint64_t>(M->N - At, 8u << 20))); if (X <= 0) Ok = false; else At += static_cast<uint64_t>(X); }
        }
        if (W >= 0) ::close(W);
        if (!Ok) { ::unlink(To.c_str()); return std::string(); }
        return To;
    };
    std::vector<std::string> AddErr(New.size());
    std::vector<char> WasPatched(New.size(), 0);
    auto KeepFlat = [&](size_t I, const Flat &F) {              // the next build's base, kept flat
        if (O.FlatCache.empty() || F.N < (64u << 10)) return;
        const std::string To = O.FlatCache + "/" + New[I]->H.Cid;
        std::error_code E2;
        if (fs::exists(To, E2)) return;
        const std::string Tmp = To + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(I);
        const int W = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        bool Ok = W >= 0;
        for (uint64_t At = 0; Ok && At < F.N;) { const ssize_t X = ::write(W, F.P + At, static_cast<size_t>(std::min<uint64_t>(F.N - At, 8u << 20))); if (X <= 0) Ok = false; else At += static_cast<uint64_t>(X); }
        if (W >= 0) ::close(W);
        if (!Ok || ::rename(Tmp.c_str(), To.c_str()) != 0) ::unlink(Tmp.c_str());
    };
    // DECISION 27 (PLAN_REBUILD 4d): the stream of a version's new items over its parent's anchor, through gen 9's encoder
    // (copies from anywhere in the anchor, new bytes); each item becomes a pieces line of copies ("@<parent node> a..b",
    // the anchor by offset) and new bytes (ranges of the version's one new-bytes file, "#new"). Composed at read time into
    // one list of the files that hold the bytes: depth costs nothing.
    std::string NewBytesCid;
    auto CopyAdd = [&](const Flat &T, unsigned Th, std::string *E) -> bool {
        std::string FE;
        auto AF = MapFile(AnchorFlat, &FE);
        if (!AF) { *E = AnchorFlat + ": " + FE; return false; }
        const std::string Dp = Work + "/anchor.vgdelta";
        std::string DErr;
        if (!vgdelta::GenerateDeltaToFile(AF->P, static_cast<size_t>(AF->N), T.P, static_cast<size_t>(T.N), Dp, DErr, vgdelta::DEFAULT_BLOCK, Work))
        { *E = "the anchor delta: " + DErr; return false; }
        auto DF = MapFile(Dp, &FE);
        if (!DF || DF->N < 60) { *E = Dp + ": does not read"; return false; }
        auto Le = [&](uint64_t At, int K) { uint64_t V = 0; for (int I2 = K - 1; I2 >= 0; --I2) V = V << 8 | DF->P[At + static_cast<uint64_t>(I2)]; return V; };
        const uint64_t NSeg = Le(36, 4), SegComp = Le(44, 8), SegRaw = Le(52, 8);
        if (60 + SegComp > DF->N || SegRaw != NSeg * 17) { *E = Dp + ": its segment table does not read"; return false; }
        std::string Recs(static_cast<size_t>(SegRaw), '\0');
        {
            ZSTD_DStream *Ds = ZSTD_createDStream();
            ZSTD_inBuffer In{ DF->P + 60, static_cast<size_t>(SegComp), 0 };
            ZSTD_outBuffer Ob{ Recs.data(), Recs.size(), 0 };
            size_t Rz = 1;
            while (In.pos < In.size && Ob.pos < Ob.size && !ZSTD_isError(Rz)) Rz = ZSTD_decompressStream(Ds, &Ob, &In);
            ZSTD_freeDStream(Ds);
            if (ZSTD_isError(Rz) || Ob.pos != Ob.size) { *E = Dp + ": its segments do not decompress"; return false; }
        }
        struct Seg { bool Copy; uint64_t T, N, Src; };
        std::vector<Seg> Segs;
        std::string NewBuf;
        uint64_t At = 0;
        for (uint64_t K = 0; K < NSeg; ++K)
        {
            const unsigned char *Rp = reinterpret_cast<const unsigned char *>(Recs.data()) + K * 17;
            uint64_t L = 0, So = 0;
            for (int I2 = 7; I2 >= 0; --I2) { L = L << 8 | Rp[1 + I2]; So = So << 8 | Rp[9 + I2]; }
            const bool Copy = Rp[0] == vgdelta::KIND_COPY;
            if (Copy && So + L > AF->N) { *E = Dp + ": a copy past the anchor's end"; return false; }
            if (!Copy) { So = NewBuf.size(); NewBuf.append(reinterpret_cast<const char *>(T.P + At), static_cast<size_t>(L)); }
            Segs.push_back({ Copy, At, L, So });
            At += L;
        }
        if (At != T.N) { *E = Dp + ": its segments do not cover the stream"; return false; }
        if (!NewBuf.empty())
        {
            const Hashed NH = HashBytes(reinterpret_cast<const unsigned char *>(NewBuf.data()), NewBuf.size(), Th ? Th : 0);
            NewBytesCid = NH.Cid;
            if (!U.AddNew("#new", NH, reinterpret_cast<const unsigned char *>(NewBuf.data()), E, Th, UnitWriter::FrameWhole)) return false;
        }
        size_t S0 = 0;
        for (size_t K = 0; K < Solid.size(); ++K)
        {
            const uint64_t A0 = SolidAt[K].first, B0 = SolidAt[K].second;
            while (S0 < Segs.size() && Segs[S0].T + Segs[S0].N <= A0) ++S0;
            std::string Pieces, Src;
            uint64_t PA = 0, PB = 0;
            auto Flush = [&] { if (Src.empty()) return; Pieces += (Pieces.empty() ? "" : ", ") + Src + " " + std::to_string(PA) + ".." + std::to_string(PB); Src.clear(); };
            for (size_t J = S0; J < Segs.size() && Segs[J].T < B0; ++J)
            {
                const uint64_t Lo = std::max(A0, Segs[J].T), Hi = std::min(B0, Segs[J].T + Segs[J].N);
                if (Hi <= Lo) continue;
                const std::string S1 = Segs[J].Copy ? "@" + AnchorParent : NewBytesCid;
                const uint64_t From = Segs[J].Src + (Lo - Segs[J].T), To = From + (Hi - Lo);
                if (S1 == Src && From == PB) { PB = To; continue; }   // (contiguous in the same source: one piece)
                Flush();
                Src = S1; PA = From; PB = To;
            }
            Flush();
            if (!U.AddPieces(Solid[K]->Addr, Solid[K]->H.Size, Solid[K]->H.Cid, nullptr, 0, Pieces, E)) return false;
        }
        return true;
    };
    // (the solid stream in 8 MiB frames too: measured on two of Minecraft's streams, its patch was 2% bigger in 256 KiB
    // frames and took fifteen times as long; small files are read together, at a game's start or a jar's rebuild)
    auto FrameOf = [&](size_t I) { return New[I]->SeekRead ? UnitWriter::FrameSeek : UnitWriter::FrameWhole; };
    auto Add = [&](size_t I, unsigned Th) {
        std::shared_ptr<Flat> F = New[I]->Bytes;
        if (!F && New[I]->S) F = std::shared_ptr<Flat>(Src.Bytes(*New[I]->S, &AddErr[I]));
        if (!F) { if (AddErr[I].empty()) AddErr[I] = New[I]->Addr + ": its bytes do not read"; return; }
        if (F->N != New[I]->H.Size) { AddErr[I] = New[I]->Addr + ": changed while it was committed"; return; }
        if (!BaseOf[I].empty() && BaseOf[I][0] == '@')
        {   // DECISION 27: the version's new items as sparse partial files over the parent's anchor: copies of its bytes
            // by offset, and new bytes (all of them in one file of the version); the stream itself is not stored
            if (CopyAdd(*F, Th, &AddErr[I])) WasPatched[I] = 1;
            return;
        }
        if (Bs && !BaseOf[I].empty())
        {
            std::string FErr;
            std::string Flat = BaseOf[I].find('+') == std::string::npos ? Bs->Flat(BaseOf[I], &FErr) : JoinedFlat(BaseOf[I], &FErr);
            const uint64_t Whole = New[I] == SolidItem.get() ? SolidBaseMax : (32u << 20);
            if (!Flat.empty()) { bool P = false; if (U.AddBest(New[I]->Addr, New[I]->H, F->P, BaseOf[I], Flat, &P, &AddErr[I], Th, FrameOf(I), Whole)) { WasPatched[I] = P; KeepFlat(I, *F); } return; }
        }
        if (U.AddNew(New[I]->Addr, New[I]->H, F->P, &AddErr[I], Th, FrameOf(I))) KeepFlat(I, *F);
    };
    // Small items in parallel, one thread each; big ones one at a time, each by every thread (its frames in parallel).
    constexpr uint64_t Big = 8u << 20;
    Par(New.size(), [&](size_t I) { if (New[I]->H.Size < Big) Add(I, 1); });
    {   // big items patched over a base: a patch frame runs on one thread, so up to four of them at once (each holds
        // its base and target mapped and zstd's tables, a few hundred MB: four stay well inside the memory budget)
        std::vector<size_t> Patch;
        for (size_t I = 0; I < New.size(); ++I) if (New[I]->H.Size >= Big && !BaseOf[I].empty() && (Bs || BaseOf[I][0] == '@')) Patch.push_back(I);
        std::atomic<size_t> Next{ 0 };
        std::vector<std::thread> Pool;
        for (size_t T = 0; T < std::min<size_t>(4, Patch.size()); ++T)
            Pool.emplace_back([&] { for (size_t K; (K = Next.fetch_add(1)) < Patch.size();) Add(Patch[K], 4); });
        for (auto &Th : Pool) Th.join();
    }
    for (size_t I = 0; I < New.size(); ++I)                 // big items stored whole: one at a time, every thread on its frames
        if (New[I]->H.Size >= Big && !(!BaseOf[I].empty() && (Bs || BaseOf[I][0] == '@'))) Add(I, 0);
    for (const std::string &X : AddErr) if (!X.empty()) { Bs.reset(); fs::remove_all(Work, Ec); if (Error) *Error = X; return false; }
    if (!AnchorMode)
        for (size_t I = 0; I < Solid.size(); ++I)
            U.AddRange(Solid[I]->Addr, Solid[I]->H.Size, Solid[I]->H.Cid, SolidItem->H.Cid, SolidAt[I].first, SolidAt[I].second);
    Bs.reset();
    for (size_t I = 0; I < New.size(); ++I) R.Patched += WasPatched[I];
    Lap(R.StoreS);

    std::vector<std::string> NewCids = CodedCids;           // what this unit makes (the store learns only these)
    for (const Item *X : New) if (!(AnchorMode && X == SolidItem.get())) NewCids.push_back(X->H.Cid);   // (the stream is not stored)
    if (!NewBytesCid.empty()) NewCids.push_back(NewBytesCid);
    for (const Item *X : Solid) NewCids.push_back(X->H.Cid);

    // 4. the node: given whole (a repack: every CID it names must be made), or built from the source: its state (every
    //    entry by its gen 10 address), what it lists (all of it, or the diff from its parent) and its facts
    std::string Bytes;
    if (!O.NodeBytes.empty())
    {
        const nlohmann::ordered_json Given = nlohmann::ordered_json::parse(O.NodeBytes, nullptr, false);
        if (Given.is_discarded() || !Node10::Is(Given)) { fs::remove_all(Work, Ec); if (Error) *Error = Label + ": the node given is not a gen 10 node"; return false; }
        std::unordered_set<std::string> Made;
        for (const Item &It : Items) if (!It.Probe || SideUsed.count(It.H.Cid)) Made.insert(It.H.Cid);
        std::string Unmade;
        std::function<void(const nlohmann::ordered_json &)> Walk = [&](const nlohmann::ordered_json &J) {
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
                            if (!Made.count(C) && !MadeHere(C)) Unmade = F.key() + " (" + C + ")";
                        }
                }
                else if (It.value().is_object() || It.value().is_array()) Walk(It.value());
            }
        };
        Walk(Given);
        if (!Unmade.empty()) { fs::remove_all(Work, Ec); if (Error) *Error = Label + ": the node names " + Unmade + ", which no storage makes"; return false; }
        Bytes = O.NodeBytes;
    }
    else
    {
        std::vector<std::pair<std::string, nlohmann::ordered_json>> Files;
        for (const Entry &X : E)
        {
            nlohmann::ordered_json V;
            if (X.S.K == StateEntry::Folder) V = nlohmann::ordered_json::object();
            else if (X.S.K == StateEntry::Link) V = nlohmann::ordered_json{ { "LINK", X.S.Target } };
            else { V = nlohmann::ordered_json::array({ X.H.Size, X.H.Cid }); if (X.S.Exec) V.push_back("755"); }
            Files.emplace_back(EncName(X.S.Path), std::move(V));
        }
        StateRoot Mine{};
        std::string ParentCid;
        if (Store)
        {
            std::vector<std::pair<std::string, nlohmann::ordered_json>> ByAddr = Files;
            std::sort(ByAddr.begin(), ByAddr.end(), [](const auto &A, const auto &B) { return A.first < B.first; });
            StateBuilder SB(*Store);
            for (const auto &[K, V] : ByAddr) { StateEntry Se; EntryOfValue(K, V, &Se); SB.Add(Se); }
            Mine = SB.Finish();
            R.State = StateId(Mine);
        }
        if (!Parent.empty())
        {
            StateRoot Base{};
            std::string PErr;
            if (!NodeState(*Store, Parent, &Base, &PErr)) { fs::remove_all(Work, Ec); if (Error) *Error = "the parent: " + PErr; return false; }
            std::ifstream Pi(Parent, std::ios::binary);
            const std::string PBytes((std::istreambuf_iterator<char>(Pi)), {});
            size_t Pa = 0;
            ParentCid = Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, PBytes.size() - Pa); std::memcpy(B, PBytes.data() + Pa, K); Pa += K; return K; });
            const nlohmann::ordered_json D = FilesDiff(*Store, Base, Mine);
            // proof before anything is written: the parent with this diff is exactly the folder
            std::string AErr;
            const StateRoot Again = ApplyFiles(*Store, &Base, D, &AErr);
            if (!AErr.empty() || !(Again == Mine)) { fs::remove_all(Work, Ec); if (Error) *Error = "the diff from the parent does not give the folder back" + (AErr.empty() ? std::string() : ": " + AErr); return false; }
            Files.clear();
            for (auto It = D.begin(); It != D.end(); ++It) Files.emplace_back(It.key(), It.value());
        }
        nlohmann::ordered_json Node;
        Node["LABEL"] = Label;
        if (!ParentCid.empty()) Node["TAKE"] = nlohmann::ordered_json{ { ParentCid, true } };
        std::stable_sort(Files.begin(), Files.end(), [](const auto &A, const auto &B) {   // convert10's order: by address, case folded
            std::string La = A.first, Lb = B.first;
            std::transform(La.begin(), La.end(), La.begin(), [](unsigned char C) { return std::tolower(C); });
            std::transform(Lb.begin(), Lb.end(), Lb.begin(), [](unsigned char C) { return std::tolower(C); });
            return La < Lb;
        });
        R.Listed = Files.size();
        if (!Files.empty())
        {
            nlohmann::ordered_json F = nlohmann::ordered_json::object();
            for (auto &[K, V] : Files) F[K] = std::move(V);
            Node["FILES"] = std::move(F);
        }
        // the facts the source carries (REG, VARS, ENV, DLL, KEEP, EXEC, WHEN), after FILES in the format's field order
        const nlohmann::ordered_json Facts = Src.Facts();
        for (const char *K : { "REG", "VARS", "ENV", "DLL", "KEEP", "EXEC", "WHEN", "NOTES" })
            if (Facts.contains(K)) Node[K] = Facts[K];
        for (const char *K : { "VARIANT", "COMMENT", "SECTION" })                  // (these sit before FILES: rebuilt in order)
            if (Facts.contains(K)) { nlohmann::ordered_json N2; N2["LABEL"] = Node["LABEL"]; N2[K] = Facts[K]; for (auto It = Node.begin(); It != Node.end(); ++It) if (It.key() != "LABEL") N2[It.key()] = It.value(); Node = std::move(N2); }
        if (const std::string Why = Node10::Check(Node); !Why.empty()) { fs::remove_all(Work, Ec); if (Error) *Error = "the node is not valid gen 10: " + Why; return false; }
        Bytes = Node10::Canonical(Node);

    }

    // 4b. DECISION 27, the work in the delta: each line's bytes as ranges of the package's stored files (a new, patch or
    // coded line's file is one; a range or pieces line resolves through its sources, "@<parent>" through the parent's
    // anchor runs its build kept), written as a second, flat line beside a pieces line, so a reader resolves only stored
    // files however deep the history; the canonical line stays (enter-anywhere). Recorded per CID for later builds.
    struct Run { std::string Leaf; uint64_t A = 0, N = 0; };
    auto ParseRuns = [](const std::string &T, std::vector<Run> &Out) {
        for (size_t P0 = 0; P0 < T.size();)
        {
            size_t P1 = T.find(", ", P0); if (P1 == std::string::npos) P1 = T.size();
            const std::string Pc = T.substr(P0, P1 - P0);
            const size_t Sp = Pc.find(' '), Dd = Pc.find("..");
            if (Sp == std::string::npos || Dd == std::string::npos) return false;
            const uint64_t A = std::stoull(Pc.substr(Sp + 1, Dd - Sp - 1)), B = std::stoull(Pc.substr(Dd + 2));
            Out.push_back({ Pc.substr(0, Sp), A, B - A });
            P0 = P1 + 2;
        }
        return true;
    };
    auto PushRun = [](std::vector<Run> &Out, const Run &R2) {
        if (!R2.N) return;
        if (!Out.empty() && Out.back().Leaf == R2.Leaf && Out.back().A + Out.back().N == R2.A) { Out.back().N += R2.N; return; }
        Out.push_back(R2);
    };
    auto Sub = [&](const std::vector<Run> &In, uint64_t A, uint64_t N, std::vector<Run> &Out) {
        uint64_t At = 0;
        for (const Run &R2 : In)
        {
            if (!N) return true;
            if (At + R2.N <= A) { At += R2.N; continue; }
            const uint64_t In0 = A > At ? A - At : 0, Take = std::min<uint64_t>(N, R2.N - In0);
            PushRun(Out, { R2.Leaf, R2.A + In0, Take });
            A += Take; N -= Take; At += R2.N;
        }
        return N == 0;
    };
    auto RunsText = [](const std::vector<Run> &R2) { std::string T; for (const Run &X : R2) T += (T.empty() ? "" : ", ") + X.Leaf + " " + std::to_string(X.A) + ".." + std::to_string(X.A + X.N); return T; };
    std::map<std::string, std::string> FlatText;            // CID -> its runs (this unit's lines)
    {
        std::vector<Run> ParentRuns;
        if (AnchorMode)
        {
            std::ifstream Rf(O.FlatCache + "/anchor-" + AnchorParent + ".runs");
            std::string Lf; uint64_t Ra = 0, Rn = 0;
            while (Rf >> Lf >> Ra >> Rn) ParentRuns.push_back({ Lf, Ra, Rn });
        }
        struct Ln { std::string Kind, Addr, Cid, Src, Range, Add, Pieces; uint64_t Size = 0; };
        std::map<std::string, Ln> ByCid;
        for (const auto &[Ad, T] : U.LineTexts())
        {
            std::vector<std::string> F;
            for (size_t P0 = 0; P0 <= T.size();) { size_t P1 = T.find('\t', P0); if (P1 == std::string::npos) P1 = T.find('\n', P0) == std::string::npos ? T.size() : T.find('\n', P0); F.push_back(T.substr(P0, P1 - P0)); if (P1 >= T.size() || T[P1] == '\n') break; P0 = P1 + 1; }
            if (F.size() < 5 || F[0] == "flat") continue;
            Ln X; X.Kind = F[0]; X.Addr = F[1]; X.Cid = F[3]; X.Size = std::stoull(F[2]);
            if (X.Kind == "range" && F.size() >= 6) { X.Src = F[4]; X.Range = F[5]; }
            if (X.Kind == "pieces" && F.size() >= 6) { X.Add = F[4]; X.Pieces = F[5]; }
            ByCid.emplace(X.Cid, std::move(X));
        }
        std::map<std::string, std::vector<Run>> Memo;
        std::set<std::string> Failed;
        std::function<const std::vector<Run> *(const std::string &, int)> Resolve = [&](const std::string &C, int Depth) -> const std::vector<Run> * {
            if (const auto M = Memo.find(C); M != Memo.end()) return &M->second;
            if (Failed.count(C) || Depth > 256) return nullptr;
            std::vector<Run> Out;
            bool Ok = true;
            const auto L = ByCid.find(C);
            if (L == ByCid.end())
            {   // a file an earlier build made: its runs as that build recorded them
                std::string T;
                Ok = Store && Store->Get(KeyOf(KindNode, "flat:" + C), &T) && ParseRuns(T, Out);
            }
            else if (L->second.Kind == "range")
            {
                const size_t Dd = L->second.Range.find("..");
                const uint64_t A = std::stoull(L->second.Range.substr(0, Dd)), B = std::stoull(L->second.Range.substr(Dd + 2));
                const auto *S2 = Resolve(L->second.Src, Depth + 1);
                Ok = S2 && Sub(*S2, A, B - A, Out);
            }
            else if (L->second.Kind == "pieces" && L->second.Add == "-")
            {
                std::vector<Run> Ps;
                Ok = ParseRuns(L->second.Pieces, Ps);
                for (size_t K = 0; Ok && K < Ps.size(); ++K)
                {
                    if (Ps[K].Leaf == "new" || Ps[K].Leaf == "zero") { Ok = false; break; }
                    if (Ps[K].Leaf[0] == '@') { Ok = AnchorMode && Ps[K].Leaf.substr(1) == AnchorParent && !ParentRuns.empty() && Sub(ParentRuns, Ps[K].A, Ps[K].N, Out); continue; }
                    const auto *S2 = Resolve(Ps[K].Leaf, Depth + 1);
                    Ok = S2 && Sub(*S2, Ps[K].A, Ps[K].N, Out);
                }
            }
            else Out.push_back({ C, 0, L->second.Size });           // (a stored file: a new, patch, coded line's, or pieces with its own add)
            if (!Ok) { Failed.insert(C); return nullptr; }
            return &(Memo[C] = std::move(Out));
        };
        for (const auto &[C, L] : ByCid)
        {
            const auto *R2 = Resolve(C, 0);
            if (!R2) continue;
            const std::string T = RunsText(*R2);
            FlatText[C] = T;
            if (L.Kind == "pieces" && L.Add == "-" && T != L.Pieces) U.AddFlat(L.Addr, L.Size, C, T);
        }
    }

    // 5. write: the unit, then the node (a node never names a CID nothing makes), then the store
    std::string UErr;
    if (U.Finish(UnitPath, &UErr)) { R.Unit = UnitPath; R.UnitBytes = fs::file_size(UnitPath, Ec); }
    else if (!UErr.empty()) { fs::remove_all(Work, Ec); if (Error) *Error = UErr; return false; }
    fs::remove_all(Work, Ec);
    if (!WriteFileAtomic(R.Node, Bytes, Error)) { if (!R.Unit.empty()) fs::remove(R.Unit, Ec); return false; }
    {
        const int D = ::open(Package.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (D >= 0) { ::fsync(D); ::close(D); }
    }
    size_t At = 0;
    R.NodeCid = Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, Bytes.size() - At); std::memcpy(B, Bytes.data() + At, K); At += K; return K; });
    if (Store)
    {
        for (const Entry &X : E)
        {
            if (X.S.K != StateEntry::File) continue;
            std::string P;
            P.reserve(X.H.Pieces.size() * 32);
            for (const Digest &D : X.H.Pieces) P.append(reinterpret_cast<const char *>(D.data()), 32);
            Key K;
            if (KeyOfCid(X.H.Cid, &K)) Store->Put(K, P);                       // pieces: its piece digests
        }
        for (size_t I = 0; I < New.size(); ++I)                                 // depth: how many patches deep a read goes
            if (WasPatched[I])
            {
                unsigned Below = 0;                                             // (a joined base: its deepest part)
                for (size_t P0 = 0, P1; P0 < BaseOf[I].size(); P0 = P1 + 1)
                {
                    P1 = BaseOf[I].find('+', P0); if (P1 == std::string::npos) P1 = BaseOf[I].size();
                    std::string D;
                    if (Store->Get(KeyOf(KindNode, "depth:" + BaseOf[I].substr(P0, P1 - P0)), &D)) Below = std::max(Below, static_cast<unsigned>(std::stoul(D)));
                }
                Store->Put(KeyOf(KindNode, "depth:" + New[I]->H.Cid), std::to_string(Below + 1));
            }
        {   // this node's ancestry records (decision 22): its parent; its solid stream; its members by address (the
            // parent's, overlaid with this build's: a state tree, sharing what did not change)
            size_t Na = 0;
            const std::string NodeCid = Cid::OfContent([&](char *B, size_t N) { const size_t K = std::min(N, Bytes.size() - Na); std::memcpy(B, Bytes.data() + Na, K); Na += K; return K; });
            if (!ParentCid.empty()) Store->Put(KeyOf(KindNode, "anc:" + NodeCid), ParentCid);
            if (SolidItem)
            {
                Store->Put(KeyOf(KindNode, "solid:" + NodeCid), SolidItem->H.Cid);
                Store->Put(KeyOf(KindNode, "size:" + SolidItem->H.Cid), std::to_string(SolidItem->H.Size));
            }
            // this version's anchor (PLAN_REBUILD 4d), kept flat for its children's builds: its files in address order,
            // a coded container's content in its place (and a coded member's content after it), as the engine resolves
            // "@<node>"; each coded container's part recorded for later builds (anchorpart:)
            std::function<void(const std::string &, std::vector<std::string> &, int)> Part = [&](const std::string &C, std::vector<std::string> &Out, int Depth) {
                const auto Co = ContentOf.find(C);
                if (Co == ContentOf.end())
                {
                    std::string Rec;
                    if (Store->Get(KeyOf(KindNode, "anchorpart:" + C), &Rec) && !Rec.empty())
                    { for (size_t P0 = 0, P1; P0 < Rec.size(); P0 = P1 + 1) { P1 = Rec.find(' ', P0); if (P1 == std::string::npos) P1 = Rec.size(); Out.push_back(Rec.substr(P0, P1 - P0)); } return; }
                    Out.push_back(C);
                    return;
                }
                if (Depth > 64) { Out.push_back(C); return; }
                Out.push_back(Co->second);
                if (const auto G = GapOf.find(C); G != GapOf.end()) Out.push_back(G->second);
                if (const auto Rc = RecOf.find(C); Rc != RecOf.end()) Out.push_back(Rc->second);
                for (const std::string &P2 : PiecesOf[Co->second])
                {
                    std::vector<std::string> Sub;
                    Part(P2, Sub, Depth + 1);
                    if (!(Sub.size() == 1 && Sub[0] == P2)) Out.insert(Out.end(), Sub.begin(), Sub.end());
                }
            };
            for (const auto &[C, T] : FlatText) Store->Put(KeyOf(KindNode, "flat:" + C), T);   // (each CID's stored ranges)
            for (const auto &[C, Ct] : ContentOf)
            {
                std::vector<std::string> L;
                Part(C, L, 0);
                std::string Rec;
                for (const std::string &X : L) Rec += (Rec.empty() ? "" : " ") + X;
                Store->Put(KeyOf(KindNode, "anchorpart:" + C), Rec);
            }
            if (!O.FlatCache.empty())
            {
                std::vector<std::pair<std::string, std::string>> Fs;   // (address, CID) of this version's files
                for (const Entry &X : E) if (X.S.K == StateEntry::File) Fs.emplace_back(EncName(X.S.Path), X.H.Cid);
                std::sort(Fs.begin(), Fs.end());
                std::vector<std::string> A;
                for (const auto &[K, C] : Fs) Part(C, A, 0);
                std::unordered_map<std::string, const Item *> ByCid;
                for (const Item &It : Items) ByCid.emplace(It.H.Cid, &It);
                std::unordered_map<std::string, std::pair<uint64_t, uint64_t>> InParent;   // the parent's anchor: CID -> (at, size)
                std::unique_ptr<Flat> PF;
                if (AnchorMode)
                {
                    std::ifstream Ix(AnchorFlat + ".idx");
                    std::string C2; uint64_t At2 = 0, N2 = 0;
                    while (Ix >> C2 >> At2 >> N2) InParent.emplace(C2, std::make_pair(At2, N2));
                    std::string FE;
                    PF = MapFile(AnchorFlat, &FE);
                }
                fs::create_directories(O.FlatCache, Ec);
                const std::string To = O.FlatCache + "/anchor-" + NodeCid, Tmp = To + ".tmp." + std::to_string(::getpid());
                const int W = ::open(Tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                bool Ok = W >= 0;
                std::string Idx;
                uint64_t At = 0;
                constexpr uint64_t AnchorMax = 1ull << 30;           // (a bigger anchor is not kept flat: its children fall back)
                for (const std::string &C : A)
                {
                    if (!Ok) break;
                    std::shared_ptr<Flat> F;
                    const unsigned char *P0 = nullptr; uint64_t N0 = 0;
                    if (const auto Ip = InParent.find(C); Ip != InParent.end() && PF && Ip->second.first + Ip->second.second <= PF->N)
                    { P0 = PF->P + Ip->second.first; N0 = Ip->second.second; }
                    else if (const auto Cb = ContentBytes.find(C); Cb != ContentBytes.end() && Cb->second) { P0 = Cb->second->P; N0 = Cb->second->N; }
                    else if (const auto Bi = ByCid.find(C); Bi != ByCid.end())
                    {
                        F = Bi->second->Bytes;
                        std::string BE;
                        if (!F && Bi->second->S) F = std::shared_ptr<Flat>(Src.Bytes(*Bi->second->S, &BE));
                        if (F) { P0 = F->P; N0 = F->N; }
                    }
                    if (!P0 && N0 == 0 && !(ByCid.count(C) && ByCid.at(C)->H.Size == 0)) { Ok = false; break; }   // (its bytes not at hand)
                    if (At + N0 > AnchorMax) { Ok = false; break; }
                    for (uint64_t Wn = 0; Wn < N0;) { const ssize_t K = ::write(W, P0 + Wn, static_cast<size_t>(std::min<uint64_t>(N0 - Wn, 8u << 20))); if (K <= 0) { Ok = false; break; } Wn += static_cast<uint64_t>(K); }
                    Idx += C + " " + std::to_string(At) + " " + std::to_string(N0) + "\n";
                    At += N0;
                }
                if (W >= 0) ::close(W);
                if (Ok) { std::ofstream Io(To + ".idx", std::ios::trunc); Io << Idx; Io.close(); Ok = ::rename(Tmp.c_str(), To.c_str()) == 0; }
                if (!Ok) ::unlink(Tmp.c_str());
                if (Ok)
                {   // its anchor as ranges of the stored files (its children's flat lines resolve "@<this node>" through it)
                    std::string Runs;
                    bool Have = true;
                    for (const std::string &C : A)
                    {
                        std::string T;
                        if (const auto Ft = FlatText.find(C); Ft != FlatText.end()) T = Ft->second;
                        else if (!Store->Get(KeyOf(KindNode, "flat:" + C), &T)) { Have = false; break; }
                        std::vector<Run> Rr;
                        if (!ParseRuns(T, Rr)) { Have = false; break; }
                        for (const Run &X : Rr) Runs += X.Leaf + " " + std::to_string(X.A) + " " + std::to_string(X.N) + "\n";
                    }
                    if (Have) { std::ofstream Ro(To + ".runs", std::ios::trunc); Ro << Runs; }
                    else ::unlink((To + ".runs").c_str());
                }
            }
            std::map<std::string, StateEntry> Ms;
            if (HaveMembers) StateReader(*Store, ParentMembers).ForEach([&](const StateEntry &E) { Ms[E.Path] = E; return true; });
            for (const Item &It : Items)
                if (It.Addr.find('#') != std::string::npos && !It.Probe)
                { StateEntry E; E.Path = It.Addr; E.K = StateEntry::File; E.Size = It.H.Size; E.Cid = It.H.Cid; Ms[It.Addr] = E; }
            if (!Ms.empty())
            {
                StateBuilder SB(*Store);
                for (const auto &[K, E] : Ms) SB.Add(E);
                Store->Put(KeyOf(KindNode, "mstate:" + NodeCid), StateId(SB.Finish()));
            }
        }
        for (const Item *X : New)                                               // match: its chunks, for later builds
            for (uint64_t F : X->Fp) Store->Put(KeyOf(KindChunk, std::string(reinterpret_cast<const char *>(&F), 8)), X->H.Cid);
        for (const std::string &C : NewCids)                                   // made: which unit makes it
            Store->Put(KeyOf(KindNode, "made:" + C), (fs::absolute(Package).lexically_normal() / fs::path(R.Unit).filename()).string());
        for (const Entry &X : E)                                               // recipe: its CID, for the next view
            if (!X.Recipe.empty()) Store->Put(KeyOf(KindAnswer, "recipe:" + X.Recipe), X.H.Cid);
        Store->Put(KeyOf(KindNode, "node:" + R.NodeCid), fs::absolute(R.Node).string());
        if (!R.State.empty()) Store->Put(KeyOf(KindNode, "nodestate:" + R.NodeCid), R.State);
        if (!Store->Flush(Error)) return false;
    }
    if (!O.FlatCache.empty())                               // the flat cache stays under its size: oldest used go first
    {
        std::vector<std::pair<fs::file_time_type, fs::path>> Fs;
        uint64_t Total = 0;
        for (const auto &X : fs::directory_iterator(O.FlatCache, Ec))
            if (X.is_regular_file(Ec) && X.path().string().find(".tmp.") == std::string::npos) { Total += X.file_size(Ec); Fs.emplace_back(X.last_write_time(Ec), X.path()); }
        std::sort(Fs.begin(), Fs.end());
        for (const auto &[T, P] : Fs) { if (Total <= O.FlatCacheBytes) break; const uint64_t N = fs::file_size(P, Ec); fs::remove(P, Ec); Total -= N; }
    }
    Lap(R.WriteS);
    if (Out) *Out = std::move(R);
    return true;
}

} // namespace Build
