#include "cidcache.h"

#include "bytesource.h"     // VidyaGodFS: FdByteSource, SliceByteSource
#include "cid.h"            // Cid::OfContent: the library's content recipe
#include "cidstore.h"       // VidyaGodFS: the recipes a mount reads, made here to check them
#include "commonutils.h"    // Log*
#include "hostio.h"         // VidyaGodFS: HostIO::Open
#include "node10.h"         // Node10::Is: a folder's node files are not storage
#include "pluginsource.h"    // VidyaGodFS: native format plugins (src/plugins): open and coded lines by them
#include "ziplayer.h"       // VidyaGodFS: BuildZipIndex, ZipDataOffset
#include "viewmode.h"       // VidyaGodFS: RunView, ViewFileBytes (an `open` line's members)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using nlohmann::json;

namespace CidCache
{
int RecipeSaveSeconds = 60;
std::function<void()> OnRecipesSaved;

namespace
{

#ifndef VIDYAGOD_VERSION
#define VIDYAGOD_VERSION "dev"
#endif
//A recipe found WRONG is wrong for the build that judged it: an engine fixed since (a recipe kind it did not know, a
//decoder it got wrong) must judge it again, so a wrong verdict carries its build and counts for that build only.
const char *const kJudge = VIDYAGOD_VERSION;
constexpr int kVersion = 4;   // (3: open lines keep their plugin, version and side inputs; 4: and the files their views write)
//a tree comes from a peer (26.3)
constexpr size_t kMaxLines = 1u << 22, kMaxPieces = 1u << 24, kMaxAddress = 4096;
constexpr uint64_t kMaxTable = 256ull << 20;

std::string Hex(const std::string &B)
{
    static const char *D = "0123456789abcdef";
    std::string O;
    for (unsigned char C : B) { O.push_back(D[C >> 4]); O.push_back(D[C & 15]); }
    return O;
}

std::shared_ptr<ByteSource> OpenSource(const fs::path &P, std::string &Err)
{
    HostIO::Fd Fd = HostIO::Open(P.string(), O_RDONLY);
    if (Fd < 0) { Err = "cannot open " + P.string(); return nullptr; }
    HostIO::Stat St;
    if (HostIO::Fstat(Fd, St) != 0) { HostIO::Close(Fd); Err = "cannot stat " + P.string(); return nullptr; }
    return std::make_shared<FdByteSource>(Fd, St.size, true);
}

//The CID of every byte of S ("" when they do not all read: a disk failing mid-file never gives a prefix's CID)
std::string CidOfSource(ByteSource &S)
{
    uint64_t At = 0;
    bool Bad = false;
    const std::string C = Cid::OfContent([&](char *B, size_t N) -> size_t {
        if (At >= S.size()) return 0;
        const size_t Want = static_cast<size_t>(std::min<uint64_t>(N, S.size() - At));
        if (!S.preadAll(B, Want, At)) { Bad = true; return 0; }
        At += Want;
        return Want;
    });
    return Bad || At != S.size() ? std::string() : C;
}

bool ReadMember(const std::shared_ptr<ZipIndex> &Z, const std::string &Name, std::string &Out, uint64_t Max = 64u << 20)
{
    const auto It = Z->byName.find(Name);
    if (It == Z->byName.end() || !It->second.stored || It->second.size > Max) return false;
    const uint64_t D = ZipDataOffset(*Z, It->second);
    if (D == UINT64_MAX) return false;
    Out.assign(static_cast<size_t>(It->second.size), '\0');
    return Out.empty() || Z->src->preadAll(Out.data(), Out.size(), D);
}

std::vector<std::string> Split(const std::string &S, const std::string &By)
{
    std::vector<std::string> O;
    for (size_t A = 0, B; A <= S.size(); A = B + By.size()) { B = S.find(By, A); if (B == std::string::npos) B = S.size(); O.push_back(S.substr(A, B - A)); }
    return O;
}

bool U64(const std::string &S, uint64_t &V)
{
    if (S.empty() || S.size() > 19) return false;
    V = 0;
    for (char C : S) { if (C < '0' || C > '9') return false; V = V * 10 + static_cast<uint64_t>(C - '0'); }
    return true;
}

bool Range(const std::string &S, uint64_t &A, uint64_t &B)
{
    const size_t D = S.find("..");
    return D != std::string::npos && U64(S.substr(0, D), A) && U64(S.substr(D + 2), B) && B >= A;
}

//an `open` line: a file's CID and what reads it, a VIEW description (vmdesc 1) or a native plugin
struct Open { std::string Cid, Plugin; uint32_t Version = 0; std::string Desc; std::vector<std::string> Sides; };
using Opens = std::vector<Open>;

//A VGTREE 2 table (26.2): what each line makes, and how. Name: the tree's file name in its folder. Within 26.3's limits;
//a line whose recipe does not add up (a range or pieces of another size) refuses the table.
bool TreeLines(const std::string &T, const std::shared_ptr<ZipIndex> &Z, const std::string &Name, std::vector<Produced> &Out, Opens &Op, std::string &Err)
{
    std::istringstream In(T);
    std::string L;
    if (!std::getline(In, L) || L != "VGTREE 2") { Err = "not a VGTREE 2 table"; return false; }
    struct Enc { std::string Plugin; uint32_t Version = 0; std::string Desc; };
    std::map<std::string, Enc> Encs;
    size_t N = 1, Lines = 0, Pieces = 0;
    while (std::getline(In, L))
    {
        ++N;
        const auto F = Split(L, "\t");
        const auto Bad = [&](const std::string &Why) { Err = "line " + std::to_string(N) + ": " + Why; return false; };
        if (F.empty() || F[0].empty()) return Bad("an empty line");
        if ((F[0] == "enc" || F[0] == "open") && Lines) return Bad("an " + F[0] + " line after the lines a tree makes");   // (declared first, 26.2)
        if (F[0] == "enc")
        {
            if (F.size() < 4 || F.size() > 5) return Bad("enc <NAME> <plugin> <version> [description member]");
            uint64_t V = 0; if (!U64(F[3], V) || V > UINT32_MAX) return Bad("a version is a number");
            Enc E{ F[2], static_cast<uint32_t>(V), F.size() == 5 ? F[4] : std::string() };
            if (E.Plugin == "vmdesc" && (E.Desc.empty() || !Z->byName.count(E.Desc))) return Bad("a vmdesc encoding's description member is not in the tree");
            Encs[F[1]] = std::move(E);
            continue;
        }
        if (F[0] == "open")                                              // a file read through a plugin (its members: Folder)
        {
            if (F.size() != 3 || F[1].empty()) return Bad("open <CID>[+<CID>…][,<side CID>…] <ENC>");
            auto Ins = Split(F[1], ",");
            const std::string Opened = Ins[0];                             // (several files joined in order: CIDs between '+')
            for (const auto &X : Split(Opened, "+")) if (X.empty()) return Bad("an empty file among what an open line joins");
            std::vector<std::string> SideCids(Ins.begin() + 1, Ins.end());
            for (const auto &X : SideCids) if (X.empty()) return Bad("an empty side input");
            const auto E = Encs.find(F[2]);
            if (E == Encs.end()) return Bad("an encoding not declared: " + F[2]);
            if (E->second.Plugin == "vmdesc")
            {
                if (E->second.Version != 1) { LogWarn("CidCache::Folder", Name + ": an open line by vmdesc " + std::to_string(E->second.Version) + ", which this build does not have"); continue; }
                std::string D;
                if (!ReadMember(Z, E->second.Desc, D)) return Bad("its description does not read");
                Op.push_back({ Opened, "vmdesc", 1, std::move(D), SideCids });   // (its side inputs: as many as the description reads, checked when it runs)
            }
            else if (const vg_plugin *Pl = plugins::Find(E->second.Plugin, E->second.Version))
            {
                if (SideCids.size() != Pl->nsides) return Bad(E->second.Plugin + " reads " + std::to_string(Pl->nsides) + " side input(s), the line names " + std::to_string(SideCids.size()));
                Op.push_back({ Opened, E->second.Plugin, E->second.Version, std::string(), SideCids });
            }
            else LogWarn("CidCache::Folder", Name + ": an open line by plugin " + E->second.Plugin + " " + std::to_string(E->second.Version) + ", which this build does not have");
            continue;
        }
        if (++Lines > kMaxLines) return Bad("more lines than a tree may hold");
        if (F.size() < 5) return Bad("<op> <address> <size> <CID> <fields>");
        if (F[1].empty() || F[1].size() > kMaxAddress) return Bad("an address is 1 to 4096 bytes");
        for (unsigned char C : F[1]) if (C < 0x20) return Bad("an address with a control byte");
        uint64_t Size = 0; if (!U64(F[2], Size)) return Bad("a size is a number");
        const std::string &C = F[3];
        if (C.empty()) return Bad("a line makes a CID");
        json R = { {"size", Size} };
        if (F[0] == "new")
        {
            R["kind"] = "new";
            if (F.size() != 5) return Bad("new <add member or ->");
            if (F[4] != "-") { R["file"] = Name; R["member"] = F[4]; }
            else if (Size) return Bad("new bytes of no member");
        }
        else if (F[0] == "range")
        {
            uint64_t A = 0, B = 0;
            if (F.size() != 6 || !Range(F[5], A, B)) return Bad("range <src CID> <a>..<b>");
            if (B - A != Size) return Bad("a range of another size than its line's");
            R["kind"] = "range"; R["src"] = F[4]; R["a"] = A; R["b"] = B;
        }
        else if (F[0] == "pieces")
        {
            if (F.size() != 6) return Bad("pieces <add member or -> <pieces>");
            R["kind"] = "pieces"; R["file"] = Name;
            if (F[4] != "-") R["add"] = F[4];
            json Ps = json::array();
            uint64_t Sum = 0;
            for (const std::string &P : Split(F[5], ", "))
            {
                if (++Pieces > kMaxPieces) return Bad("more pieces than a tree may hold");
                const size_t Sp = P.find(' ');
                if (Sp == std::string::npos) return Bad("a malformed piece");
                const std::string H = P.substr(0, Sp), Rest = P.substr(Sp + 1);
                uint64_t A = 0, B = 0, K = 0;
                if ((H == "new" || H == "zero") && U64(Rest, K) && K) { Ps.push_back(json::array({ H, K })); Sum += K; }
                else if (H != "new" && H != "zero" && Range(Rest, A, B) && B > A) { Ps.push_back(json::array({ H, A, B })); Sum += B - A; }
                else return Bad("a malformed piece");
            }
            if (Sum != Size) return Bad("pieces that do not add up to the line's size");
            R["pieces"] = std::move(Ps);
        }
        else if (F[0] == "patch")
        {
            if (F.size() != 6) return Bad("patch <base CID> <patch member>");
            R["kind"] = "patch"; R["file"] = Name; R["src"] = F[4]; R["member"] = F[5];
        }
        else if (F[0] == "zpatch")                                       // one zstd frame over its base as prefix (--patch-from)
        {
            if (F.size() != 6) return Bad("zpatch <base CID>[+<base CID>…] <patch member>");
            R["kind"] = "zpatch"; R["file"] = Name; R["member"] = F[5];
            //its base: one file, or several joined in order (a file merged from parts of others, renamed)
            const auto Bs = Split(F[4], "+");
            for (const auto &X : Bs) if (X.empty()) return Bad("an empty base among what a zpatch joins");
            if (Bs.size() == 1) R["src"] = F[4]; else R["srcs"] = Bs;
        }
        else if (F[0] == "coded")
        {
            if (F.size() != 7) return Bad("coded <ENC> <rec member> <content CID>[,<side CID>…]");
            const auto E = Encs.find(F[4]);
            if (E == Encs.end()) return Bad("an encoding not declared: " + F[4]);
            const auto Ins = Split(F[6], ",");
            R["kind"] = "coded"; R["file"] = Name; R["member"] = F[5]; R["src"] = Ins[0];
            R["plugin"] = E->second.Plugin; R["version"] = E->second.Version;
            if (!E->second.Desc.empty()) R["desc"] = E->second.Desc;   // (vmdesc: the member, read once per tree)
            json Sides = json::array(); for (size_t I = 1; I < Ins.size(); ++I) Sides.push_back(Ins[I]);
            R["sides"] = std::move(Sides);
        }
        else return Bad("an unknown op '" + F[0] + "'");
        Out.push_back({ C, std::move(R), 0 });
    }
    return true;
}

//What one storage file produces: its own CID; a STORE zip's stored members; a tree's lines (all, or none)
bool Produce(const fs::path &P, const std::string &Name, std::vector<Produced> &Out, Opens &Op, std::string &Err)
{   //(Name: its path in the package folder, '/' between parts: a library's libraries/<maven path>/x.jar)
    auto Src = OpenSource(P, Err);
    if (!Src) return false;
    const std::string Own = CidOfSource(*Src);
    if (Own.empty()) { Err = "its bytes do not read"; return false; }
    Out.push_back({ Own, { {"kind", "plain"}, {"size", Src->size()}, {"file", Name} }, 1 });
    char Magic[4] = {};
    if (Src->size() < 22 || !Src->preadAll(Magic, 4, 0) || std::memcmp(Magic, "PK\x03\x04", 4) != 0) return true;
    auto Z = BuildZipIndex(Src, P.string());
    if (!Z) return true;                                                  // not a zip after all: a plain file
    std::string T;
    //A tree whose table is over the limit does not read: an error, never a fall back to its zip's stored members (which
    //made none of its lines' files: Dishonored's 274 MB base tree, 12-07, left every later build's unchanged files made
    //by nothing, and passed its gate). The converter splits such a tree into parts under the limits.
    if (P.extension() == ".vgtz")
        if (const auto It = Z->byName.find("TREE.txt"); It != Z->byName.end() && It->second.size > kMaxTable)
        {
            Out.resize(1); Op.clear();
            Err = "its table is " + std::to_string(It->second.size) + " bytes, over the " + std::to_string(kMaxTable)
                + " a tree may hold (split the tree into parts)";
            return false;
        }
    if (P.extension() == ".vgtz" && ReadMember(Z, "TREE.txt", T, kMaxTable) && T.rfind("VGTREE 2\n", 0) == 0)
    {
        if (TreeLines(T, Z, Name, Out, Op, Err)) return true;
        Out.resize(1); Op.clear();                                        // a tree that does not read makes nothing
        Err = "its table: " + Err;
        return false;
    }
    for (const auto &[M, E] : Z->byName)
    {
        if (E.isDir || E.symlink || !E.stored) continue;                 // (a deflated member: made a tree first)
        const uint64_t D = ZipDataOffset(*Z, E);
        if (D == UINT64_MAX) continue;
        SliceByteSource S(Z->src, D, E.size);
        const std::string C = CidOfSource(S);
        if (!C.empty()) Out.push_back({ C, { {"kind", "zipmember"}, {"size", E.size}, {"src", Own}, {"member", M} }, 1 });
    }
    return true;
}

//A folder's node file (gen 9 or gen 10) is no storage; any other .json is (a loose file kept as it is)
bool IsNodeFile(const fs::path &P)
{
    std::error_code Ec;
    if (fs::file_size(P, Ec) > (256u << 20) || Ec) return false;
    std::ifstream In(P, std::ios::binary);
    const std::string B((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    for (size_t I = 0, D = 0; I < B.size(); ++I) { if (B[I] == '{' || B[I] == '[') { if (++D > 64) return false; } else if (B[I] == '}' || B[I] == ']') { if (D) --D; } }   // (bounded, as every node read)
    const json J = json::parse(B, nullptr, false);
    if (!J.is_object()) return false;
    if (J.contains("LAYERS")) return true;
    return Node10::Is(nlohmann::ordered_json(J));
}

fs::path CacheFile(const fs::path &Package, const fs::path &Dir)
{
    std::error_code Ec;
    const fs::path A = fs::weakly_canonical(Package, Ec);
    return Dir / (Hex(Cid::Sha256((Ec ? Package : A).string())).substr(0, 32) + ".json");
}

//What a cached record is kept by: size, change time, inode and status change time (a replaced file whose size and
//time were kept, `cp -p`, still reads as another file)
json Stamp(const fs::path &P)
{
    struct stat St {};
    if (::stat(P.c_str(), &St) != 0) return nullptr;
#if defined(__APPLE__)
    const int64_t M = int64_t(St.st_mtimespec.tv_sec) * 1000000000 + St.st_mtimespec.tv_nsec, C = int64_t(St.st_ctimespec.tv_sec) * 1000000000 + St.st_ctimespec.tv_nsec;
#else
    const int64_t M = int64_t(St.st_mtim.tv_sec) * 1000000000 + St.st_mtim.tv_nsec, C = int64_t(St.st_ctim.tv_sec) * 1000000000 + St.st_ctim.tv_nsec;
#endif
    return json::array({ static_cast<uint64_t>(St.st_size), M, static_cast<uint64_t>(St.st_ino), C });
}

std::mutex &CacheLock() { static std::mutex M; return M; }

void WriteAtomically(const fs::path &F, const std::string &Bytes)
{
    static std::atomic<unsigned> N{0};
    std::error_code Ec;
    fs::create_directories(F.parent_path(), Ec);
    const fs::path Tmp = F.string() + "." + std::to_string(::getpid()) + "." + std::to_string(++N) + ".tmp";
    { std::ofstream O(Tmp, std::ios::binary | std::ios::trunc); O << Bytes; if (!O.good()) { fs::remove(Tmp, Ec); return; } }
    fs::rename(Tmp, F, Ec);
    if (Ec) fs::remove(Tmp, Ec);
}

json Absolute(json R, const fs::path &Package)
{
    if (R.contains("file") && R["file"].is_string()) R["file"] = (Package / R["file"].get<std::string>()).string();
    return R;
}

std::vector<std::string> Deps(const json &R)
{
    std::vector<std::string> O;
    const std::string K = R.value("kind", std::string());
    if ((K == "zipmember" || K == "range" || K == "patch" || K == "zpatch" || K == "coded" || K == "view") && R.contains("src") && R["src"].is_string()) O.push_back(R["src"].get<std::string>());
    if ((K == "view" || K == "zpatch") && R.contains("srcs")) for (const auto &S : R["srcs"]) if (S.is_string()) O.push_back(S.get<std::string>());
    if ((K == "coded" || K == "view") && R.contains("sides")) for (const auto &S : R["sides"]) if (S.is_string()) O.push_back(S.get<std::string>());
    if (K == "pieces" && R.contains("pieces"))
        for (const auto &P : R["pieces"]) if (P.is_array() && P.size() == 3 && P[0].is_string()) O.push_back(P[0].get<std::string>());
    return O;
}

int Preference(const json &R)
{
    static const std::vector<std::string> K = { "plain", "zipmember", "new", "range", "pieces", "patch", "zpatch", "coded", "view" };
    const auto It = std::find(K.begin(), K.end(), R.value("kind", std::string()));
    return static_cast<int>(It - K.begin());
}


//Does recipe R (paths absolute) make the bytes of C, over what St already makes? (St keeps it when it does.) Wrong: it
//does not, for good (it does not parse, or it makes other bytes); a read that fails is neither, and is tried again later.
enum class Made { Yes, Wrong, Unread };
Made Makes(cidstore::Store &St, const std::string &C, const json &R, std::string &Why)
{
    cidstore::Recipe X;
    if (!cidstore::ParseRecipe(R, X, Why)) return Made::Unread;        // (another build's, perhaps: never recorded as wrong)
    St.put(C, std::move(X));
    auto B = St.get(C, Why);
    const std::string Got = B ? CidOfSource(*B) : std::string();
    if (Got == C) return Made::Yes;
    St.drop(C);
    if (!B)
    {   //not made: when every input it reads is made, the recipe itself is wrong (a record that does not read); else a
        //read failed, which is tried again later
        for (const std::string &D : Deps(R)) { std::string W; if (!St.get(D, W)) return Made::Unread; }
        if (R.contains("file") && R["file"].is_string() && !std::ifstream(R["file"].get<std::string>(), std::ios::binary).good()) return Made::Unread;
        return Made::Wrong;
    }
    if (Got.empty()) { Why = "its bytes do not read"; return Made::Unread; }
    Why = "it makes other bytes (" + Got + ")";
    return Made::Wrong;
}

//What a check of a recipe holds for: the recipe, and the stamp of the tree it reads (inputs are named by CID, which no
//change can make other bytes; a tree changed in place makes other bytes from the same text)
std::string RecipeKey(const std::string &C, const json &R)
{
    std::string K = R.dump();
    if (R.contains("file") && R["file"].is_string()) K += "\n" + Stamp(R["file"].get<std::string>()).dump();
    return C + " " + Hex(Cid::Sha256(K)).substr(0, 24);
}

//The least fixpoint, round by round: a CID is producible in the first round where one of its recipes' inputs all are
//(from earlier rounds); that recipe is the one chosen, and one not yet checked is checked then (its bytes made and
//hashed, over the recipes chosen before it: a recipe that does not make its CID is never handed a mount). What is
//chosen never goes round in a circle; at most kMaxDepth rounds (deeper chains are not made).
struct Candidate { const json *R; int *State; };
std::map<std::string, const json *> Choose(std::map<std::string, std::vector<Candidate>> &By, const std::function<void(const std::string &, const json &, Made, const std::string &)> &Checked)
{
    std::map<std::string, const json *> Chosen;
    cidstore::Store St({});
    for (int Round = 0; Round < cidstore::Store::kMaxDepth; ++Round)
    {
        std::vector<std::pair<std::string, const json *>> Now;
        for (auto &[C, Rs] : By)
        {
            if (Chosen.count(C)) continue;
            for (Candidate &X : Rs)
            {
                if (*X.State < 0) continue;
                const auto D = Deps(*X.R);
                if (!std::all_of(D.begin(), D.end(), [&](const std::string &Y) { return Chosen.count(Y) > 0; })) continue;
                std::string Why;
                if (*X.State == 1) { cidstore::Recipe Y; if (!cidstore::ParseRecipe(*X.R, Y, Why)) continue; St.put(C, std::move(Y)); }   // (this build cannot read it: left as it was)
                else
                {
                    const Made M = Makes(St, C, *X.R, Why);
                    if (M == Made::Wrong) *X.State = -1;
                    if (M == Made::Yes) *X.State = 1;
                    Checked(C, *X.R, M, Why);
                    if (M != Made::Yes) continue;
                }
                Now.push_back({ C, X.R });
                break;
            }
        }
        if (Now.empty()) break;
        for (const auto &[C, R] : Now) Chosen[C] = R;
        St.forget();                                                     // (its files closed between rounds: a folder of thousands)
    }
    return Chosen;
}

} // namespace

//A produced record whose recipe is a range of its own CID: what an older build kept for a member that is its whole
//opened file (never a way to make it).
bool MadeOfItself(const json &X)
{
    return X[1].is_object() && X[1].value("kind", std::string()) == "range" && X[0].is_string() && X[1].value("src", std::string()) == X[0].get<std::string>();
}

std::vector<Produced> Folder(const fs::path &Package, const fs::path &Dir, std::string *Err, bool CheckLines)
{
    std::lock_guard<std::mutex> G(CacheLock());
    const fs::path CF = CacheFile(Package, Dir);
    json Old = json::object();
    { std::ifstream In(CF, std::ios::binary); if (In) { Old = json::parse(In, nullptr, false); if (!Old.is_object() || Old.value("version", 0) != kVersion) Old = json::object(); } }
    //(moved out, never copied: a record-level plugin's package holds millions of recipes, each a JSON object; copies
    // of them held at once took Oblivion's validate past 8 GB, 12-09)
    json OldFiles = Old.contains("files") && Old["files"].is_object() ? std::move(Old["files"]) : json::object();
    if (Old.value("judge", std::string()) != kJudge)                  // another build's wrong verdicts: judged again
        for (auto &[N, Rec] : OldFiles.items()) if (Rec.contains("produced") && Rec["produced"].is_array())
            for (auto &X : Rec["produced"]) if (X.is_array() && X.size() == 3 && X[2].is_number_integer() && X[2].get<int>() < 0) X[2] = 0;
    const auto FromRecords = [](json &Files) {                    // (its recipes moved out: Files is spent after)
        std::vector<Produced> O;
        for (auto &[N, Rec] : Files.items())
            if (Rec.contains("produced")) for (auto &X : Rec["produced"])
                if (X.is_array() && X.size() == 3 && X[0].is_string() && X[1].is_object() && X[2].is_number_integer() && X[2].get<int>() >= 0) O.push_back({ X[0].get<std::string>(), std::move(X[1]), X[2].get<int>() });
        return O;
    };
    std::error_code Ec;
    std::vector<fs::path> Es;
    //every file of the package, its folders' too (a library kept as libraries/<maven path>/x.jar; a linked folder into the
    //live library, as the stage keeps unchanged storage): followed, each folder once (a link that comes back is not
    //walked again), at most 32 deep; hidden names are scratch, never storage
    {
        std::set<fs::path> Seen;
        { std::error_code Ce; Seen.insert(fs::canonical(Package, Ce)); }
        fs::recursive_directory_iterator It(Package, fs::directory_options::follow_directory_symlink | fs::directory_options::skip_permission_denied, Ec), End;
        for (; !Ec && It != End; It.increment(Ec))
        {
            std::error_code Fe;
            const std::string N = It->path().filename().string();
            if (N.empty() || N[0] == '.') { if (It->is_directory(Fe)) It.disable_recursion_pending(); continue; }
            if (It->is_directory(Fe))
            {
                std::error_code Ce;
                if (It.depth() >= 31 || !Seen.insert(fs::canonical(It->path(), Ce)).second) It.disable_recursion_pending();
                continue;
            }
            if (!It->is_regular_file(Fe)) continue;
            Es.push_back(It->path());
        }
    }
    if (Ec)                                                               // a folder that does not list: what was known stays
    {
        if (Err) *Err = "cannot list " + Package.string() + ": " + Ec.message();
        return FromRecords(OldFiles);
    }
    std::sort(Es.begin(), Es.end());
    json Files = json::object();
    bool Changed = !Old.contains("files");
    for (const fs::path &P : Es)
    {
        const std::string N = P.lexically_relative(Package).generic_string();   // (its path in the folder: names repeat across folders)
        const json S = Stamp(P);
        json Rec;
        if (OldFiles.contains(N) && OldFiles[N].value("stamp", json()) == S && !S.is_null()) Rec = std::move(OldFiles[N]);
        else if (P.extension() == ".json" && IsNodeFile(P)) { Changed = true; Rec = { {"stamp", S}, {"node", true} }; }   // a node file: no storage (kept, so not parsed again)
        else
        {
            Changed = true;
            std::vector<Produced> Pr; Opens Op; std::string Why;
            const auto T0 = std::chrono::steady_clock::now();
            Rec = { {"stamp", S} };
            if (!Produce(P, N, Pr, Op, Why)) { Rec["error"] = Why; LogWarn("CidCache::Folder", P.string() + ": " + Why); }
            json Ps = json::array(); for (auto &X : Pr) Ps.push_back(json::array({ X.Cid, std::move(X.Recipe), X.State }));
            Rec["produced"] = std::move(Ps);
            if (!Op.empty()) { json O = json::array(); for (auto &X : Op) O.push_back(json::array({ X.Cid, X.Plugin, X.Version, X.Desc, X.Sides })); Rec["opens"] = std::move(O); }
            const double Sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - T0).count();
            if (Sec > 5) LogOut("CidCache::Folder", "hashed " + P.string() + " in " + std::to_string(static_cast<int>(Sec)) + " s");
        }
        Files[N] = std::move(Rec);
    }
    //`open` lines: a file of this folder (a plain file, or one its storage makes: a disc's cooked user data) read through
    //a VIEW description or a native plugin; each member listed as ranges of it is a range (or pieces) of it, hashed as
    //it is listed. A member a plugin lists in its decoded content is made only by a tree's coded line (the container
    //from content + record), never here. Kept by what was opened: a plain file's stamp, else its CID.
    {
        std::map<std::string, std::string> PlainName;                    // CID -> its plain file here
        for (const auto &[N, Rec] : Files.items()) if (Rec.contains("produced")) for (const auto &X : Rec["produced"])
            if (X[1].value("kind", std::string()) == "plain") PlainName.emplace(X[0].get<std::string>(), X[1].value("file", std::string()));
        Opens Want;
        for (const auto &[N, Rec] : Files.items()) if (Rec.contains("opens") && Rec["opens"].is_array()) for (const auto &O : Rec["opens"])
            if (O.is_array() && O.size() == 5 && O[0].is_string() && O[1].is_string() && O[2].is_number_unsigned() && O[3].is_string() && O[4].is_array())
                Want.push_back({ O[0].get<std::string>(), O[1].get<std::string>(), O[2].get<uint32_t>(), O[3].get<std::string>(), O[4].get<std::vector<std::string>>() });
        std::unique_ptr<cidstore::Store> Made;                           // the folder's recipes, for an opened file no plain file holds
        for (const Open &Op : Want)
        {
            const std::string &C = Op.Cid;
            std::string SideKey; for (const auto &X : Op.Sides) SideKey += "," + X;
            const std::string Key = "\x01open " + C + SideKey + " " + Op.Plugin + " " + std::to_string(Op.Version) + " " + Hex(Cid::Sha256(Op.Desc)).substr(0, 16);
            const auto Pn = PlainName.find(C);
            const json Of = Pn != PlainName.end() ? json::array({ Pn->second, Files[Pn->second].value("stamp", json()) }) : json(C);
            json Rec;
            //(an open that failed is tried again by another build: the failure may be this one's, a ring among the
            //folder's recipes in Vagrant Story's case)
            if (OldFiles.contains(Key) && OldFiles[Key].value("of", json()) == Of && (!OldFiles[Key].contains("error") || OldFiles[Key].value("judge", std::string()) == kJudge)) { Files[Key] = OldFiles[Key]; continue; }
            Changed = true;
            Rec = { {"of", Of} };
            std::string Why;
            //a file the folder holds: its plain file, else made from the folder's recipes (and checked to be its bytes)
            const auto Bytes = [&](const std::string &Want2, std::string &W) -> std::shared_ptr<ByteSource> {
                if (const auto It = PlainName.find(Want2); It != PlainName.end()) return OpenSource(Package / It->second, W);
                if (!Made)
                {
                    std::map<std::string, cidstore::Recipe> Rs;
                    for (const auto &[N, R0] : Files.items()) if (R0.contains("produced") && R0["produced"].is_array()) for (const auto &X : R0["produced"])
                        if (X.is_array() && X.size() == 3 && X[2].is_number_integer() && X[2].get<int>() >= 0 && !MadeOfItself(X))
                        { cidstore::Recipe Y; std::string W2; if (cidstore::ParseRecipe(Absolute(X[1], Package), Y, W2)) Rs.emplace(X[0].get<std::string>(), std::move(Y)); }
                    Made = std::make_unique<cidstore::Store>(std::move(Rs));
                }
                auto B = Made->get(Want2, W);
                if (B && CidOfSource(*B) != Want2) { B = nullptr; W = "what the folder makes of it is not its bytes"; }
                return B;
            };
            //what it opens: one file, or several joined in order (a disc's tracks: a CUE view's content is all of them)
            const std::vector<std::string> Parts = Split(C, "+");
            std::vector<std::pair<std::string, uint64_t>> PartAt;            // each part's CID and where it starts in the whole
            std::shared_ptr<ByteSource> Src;
            {
                std::vector<std::shared_ptr<ByteSource>> Ps0; uint64_t At = 0;
                for (const std::string &P : Parts)
                {
                    auto B = Bytes(P, Why);
                    if (!B) { Ps0.clear(); if (Parts.size() > 1) Why = P + ": " + Why; break; }
                    PartAt.push_back({ P, At }); At += B->size(); Ps0.push_back(std::move(B));
                }
                if (!Ps0.empty()) Src = Ps0.size() == 1 ? Ps0[0] : std::make_shared<ConcatByteSource>(Ps0);
            }
            std::vector<std::shared_ptr<ByteSource>> SideBytes;
            for (const auto &X : Op.Sides) { if (!Src) break; auto B = Bytes(X, Why); if (!B) { Src = nullptr; Why = "its side input " + X + ": " + Why; break; } SideBytes.push_back(std::move(B)); }
            json Ps = json::array();
            //a member, by ranges of what it opens: hashed, and kept as a range or pieces of the files it lies in (a range
            //over joined files is split where they meet, each piece named by its own file's CID)
            const auto Keep = [&](const std::vector<std::pair<uint64_t, uint64_t>> &Ext, uint64_t Size, const std::shared_ptr<ByteSource> &Bytes) {
                const std::string MC = Bytes ? CidOfSource(*Bytes) : std::string();
                if (MC.empty()) return;
                json P2 = json::array();
                for (const auto &[A0, Ln0] : Ext)
                    for (uint64_t A = A0, Ln = Ln0; Ln;)
                    {
                        size_t I = PartAt.size() - 1;
                        while (I > 0 && PartAt[I].second > A) --I;
                        const uint64_t End = I + 1 < PartAt.size() ? PartAt[I + 1].second : Src->size();
                        const uint64_t N = std::min(Ln, End - A), Off = A - PartAt[I].second;
                        if (!P2.empty() && P2.back()[0] == PartAt[I].first && P2.back()[2].get<uint64_t>() == Off) P2.back()[2] = Off + N;
                        else P2.push_back(json::array({ PartAt[I].first, Off, Off + N }));
                        A += N; Ln -= N;
                    }
                //the whole opened file (a one-track disc's cue view lists its track as all of the disc): that file
                //itself, no recipe of it; a range of itself would make it from itself, a ring
                if (P2.size() == 1 && P2[0][0] == MC) return;
                json R = { {"size", Size} };
                if (Size == 0) R["kind"] = "new";
                else if (P2.size() == 1) { R["kind"] = "range"; R["src"] = P2[0][0]; R["a"] = P2[0][1]; R["b"] = P2[0][2]; }
                else { R["kind"] = "pieces"; R["pieces"] = std::move(P2); }
                Ps.push_back(json::array({ MC, std::move(R), 1 }));
            };
            if (!Src) { Rec["error"] = Why; LogWarn("CidCache::Folder", Package.string() + ": opening " + C + ": " + Why); }
            else if (Op.Plugin == "vmdesc")
            {
                coding::Description D;
                std::vector<coding::ViewEntry> Es2;
                bool Ok = coding::Read(Op.Desc, D, Why) && D.view;
                if (Ok)
                {   //side 0 is the opened file itself; the line names the others, in the description's order
                    const size_t Reads = D.sides ? D.sides - 1u : 0u;
                    if (SideBytes.size() != Reads) { Ok = false; Why = "its description reads " + std::to_string(Reads) + " side input(s), the line names " + std::to_string(SideBytes.size()); }
                }
                if (Ok) Ok = coding::RunView(D, *Src, Es2, Why, 1ull << 32, SideBytes);
                if (!Ok) { if (Why.empty()) Why = "its description is no VIEW"; Rec["error"] = Why; LogWarn("CidCache::Folder", Package.string() + ": opening " + C + ": " + Why); }
                else
                    for (const auto &E : Es2)
                    {
                        if (E.dir) continue;
                        if (std::none_of(E.fromData.begin(), E.fromData.end(), [](bool B) { return B; })) { Keep(E.extents, E.size(), coding::ViewFileBytes(E, Src)); continue; }
                        //bytes the view writes (a cue sheet from a disc's table of contents: never stored): made by the
                        //view each time, a member of its listing. Its description goes inline, the very text run here (a
                        //tree renamed or rewritten later leaves this record standing: it names no tree)
                        const auto B = coding::ViewFileBytes(E, Src);
                        const std::string MC = B ? CidOfSource(*B) : std::string();
                        if (MC.empty()) continue;
                        json R = { {"kind", "view"}, {"size", E.size()}, {"path", E.path}, {"description", Op.Desc}, {"sides", Op.Sides} };
                        if (Parts.size() == 1) R["src"] = C; else R["srcs"] = Parts;
                        Ps.push_back(json::array({ MC, std::move(R), 1 }));
                    }
            }
            else
            {
                const vg_plugin *P = plugins::Find(Op.Plugin, Op.Version);
                std::vector<plugins::Member> Ms;
                size_t Coded = 0;
                if (!P || !plugins::List(*P, *Src, Ms, Why, SideBytes))
                { if (Why.empty()) Why = "no plugin " + Op.Plugin; Rec["error"] = Why; LogWarn("CidCache::Folder", Package.string() + ": opening " + C + ": " + Why); }
                else
                    for (const auto &M : Ms)
                    {
                        if (M.kind != VG_FILE) continue;
                        if (M.where != VG_IN_CONTAINER) { ++Coded; continue; }
                        std::vector<std::pair<uint64_t, uint64_t>> Ext;
                        std::vector<std::shared_ptr<ByteSource>> Parts;
                        uint64_t Sum = 0; bool Bad = false;
                        for (const auto &E : M.extents)
                        {
                            if (E.at > Src->size() || E.n > Src->size() - E.at) { Bad = true; break; }
                            Ext.push_back({ E.at, E.n }); Sum += E.n;
                            Parts.push_back(std::make_shared<SliceByteSource>(Src, E.at, E.n));
                        }
                        if (Bad || Sum != M.size) { LogWarn("CidCache::Folder", Package.string() + ": " + Op.Plugin + " lists " + M.path + " out of its container"); continue; }
                        Keep(Ext, M.size, Parts.empty() ? std::make_shared<MemByteSource>(std::vector<uint8_t>()) : Parts.size() == 1 ? Parts[0] : std::make_shared<ConcatByteSource>(Parts));
                    }
                if (Coded) LogOut("CidCache::Folder", Package.string() + ": " + std::to_string(Coded) + " member(s) of " + C + " are coded: a tree's coded line makes them");
            }
            Rec["produced"] = std::move(Ps);
            if (Rec.contains("error")) Rec["judge"] = kJudge;
            Files[Key] = std::move(Rec);
        }
    }
    //every line not yet checked whose inputs this folder makes: made and hashed now, once (what needs another folder's
    //storage is checked when a launch first chooses it, Recipes)
    {
        std::vector<json> Abs;                                           // (stable addresses for the candidates)
        std::map<std::string, std::vector<Candidate>> By;
        std::vector<std::pair<std::string, int *>> Slots;
        size_t Unchecked = 0;
        for (auto &[N, Rec] : Files.items()) if (Rec.contains("produced")) for (auto &X : Rec["produced"]) Unchecked += X[2].get<int>() == 0;
        if (Unchecked && CheckLines)
        {
            std::vector<int> States;
            std::vector<std::pair<json *, size_t>> Where;
            for (auto &[N, Rec] : Files.items()) if (Rec.contains("produced")) for (auto &X : Rec["produced"]) { Abs.push_back(Absolute(X[1], Package)); States.push_back(X[2].get<int>()); Where.push_back({ &X, Abs.size() - 1 }); }
            size_t I = 0;
            for (auto &[N, Rec] : Files.items()) if (Rec.contains("produced")) for (auto &X : Rec["produced"]) { By[X[0].get<std::string>()].push_back({ &Abs[I], &States[I] }); ++I; }
            for (auto &[C, Rs] : By) std::stable_sort(Rs.begin(), Rs.end(), [](const Candidate &A, const Candidate &B) { return Preference(*A.R) < Preference(*B.R); });
            Choose(By, [&](const std::string &C, const json &, Made M, const std::string &Why) {
                if (M != Made::Yes) LogWarn("CidCache::Folder", Package.string() + ": a line that should make " + C + (M == Made::Wrong ? " does not: " : " does not read now: ") + Why); });
            for (size_t K = 0; K < Where.size(); ++K) if ((*Where[K].first)[2].get<int>() != States[K]) { (*Where[K].first)[2] = States[K]; Changed = true; }
        }
    }
    if (OldFiles.size() != Files.size()) Changed = true;                 // a file gone
    if (Changed)
    {
        json Doc = { {"version", kVersion}, {"judge", kJudge}, {"package", Package.string()} };
        Doc["files"] = std::move(Files);
        WriteAtomically(CF, Doc.dump());
        Files = std::move(Doc["files"]);
    }
    return FromRecords(Files);
}

json Recipes(const std::vector<fs::path> &Packages, const std::set<std::string> &Need, const fs::path &Dir, std::set<std::string> &Missing, bool WantRecipes)
{
    std::vector<json> Abs; std::vector<int> States; std::vector<std::string> Cids;
    std::set<fs::path> Seen;
    for (const fs::path &P : Packages)
    {
        if (!Seen.insert(P).second) continue;
        for (auto &X : Folder(P, Dir, nullptr, /*CheckLines=*/false)) { Cids.push_back(X.Cid); Abs.push_back(Absolute(std::move(X.Recipe), P)); States.push_back(X.State); }
    }
    //what was checked across folders before (a line over another package's storage): kept by CID and recipe
    const fs::path VF = Dir / "checked.json";
    json Checked = json::object();
    { std::lock_guard<std::mutex> G(CacheLock()); std::ifstream In(VF, std::ios::binary); if (In) { Checked = json::parse(In, nullptr, false); if (!Checked.is_object()) Checked = json::object(); } }
    bool NewChecks = false;
    for (size_t I = 0; I < Abs.size(); ++I)
        if (States[I] == 0) if (auto It = Checked.find(RecipeKey(Cids[I], Abs[I])); It != Checked.end())
        {   //true: made; {"wrong": build}: wrong for that build only (another build judges it again); anything else: unchecked
            if (It->is_boolean() && It->get<bool>()) States[I] = 1;
            else if (It->is_object() && It->value("wrong", std::string()) == kJudge) States[I] = -1;
        }
    std::map<std::string, std::vector<Candidate>> By;
    for (size_t I = 0; I < Abs.size(); ++I) By[Cids[I]].push_back({ &Abs[I], &States[I] });
    for (auto &[C, Rs] : By) std::stable_sort(Rs.begin(), Rs.end(), [](const Candidate &A, const Candidate &B) { return Preference(*A.R) < Preference(*B.R); });
    json Fresh = json::object();
    //What was checked is kept as it goes (every minute), not only at the end: a check cut short (a validate killed at its
    //memory limit, 12-08 TotK after an hour of checks) starts again where it stopped, each recipe still checked once.
    //Read again under the lock and merged: two launches checking at once keep both.
    auto LastSave = std::chrono::steady_clock::now();
    const auto Save = [&]() {
        if (Fresh.empty()) return;
        std::lock_guard<std::mutex> G(CacheLock());
        json Now = json::object();
        { std::ifstream In(VF, std::ios::binary); if (In) { Now = json::parse(In, nullptr, false); if (!Now.is_object()) Now = json::object(); } }
        for (const auto &[K, V] : Fresh.items()) Now[K] = V;
        WriteAtomically(VF, Now.dump());
        Fresh = json::object();
        LastSave = std::chrono::steady_clock::now();
        if (OnRecipesSaved) OnRecipesSaved();
    };
    const auto Chosen = Choose(By, [&](const std::string &C, const json &R, Made M, const std::string &Why) {
        if (M != Made::Unread) { Fresh[RecipeKey(C, R)] = M == Made::Yes ? json(true) : json({ {"wrong", kJudge} }); NewChecks = true; }   // (a read that failed: tried again)
        if (M != Made::Yes) LogWarn("CidCache::Recipes", "a recipe that should make " + C + (M == Made::Wrong ? " does not: " : " does not read now: ") + Why);
        if (std::chrono::steady_clock::now() - LastSave >= std::chrono::seconds(RecipeSaveSeconds)) Save(); });
    if (NewChecks) Save();
    json Out = json::object();
    std::vector<std::string> Todo(Need.begin(), Need.end());
    while (!Todo.empty())
    {
        const std::string C = Todo.back(); Todo.pop_back();
        if (Out.contains(C)) continue;
        const auto It = Chosen.find(C);
        if (It == Chosen.end()) { Missing.insert(C); continue; }
        if (!WantRecipes) { Out[C] = true; for (const std::string &D : Deps(*It->second)) Todo.push_back(D); continue; }   // (what nothing makes, only)
        Out[C] = *It->second;
        for (const std::string &D : Deps(*It->second)) Todo.push_back(D);
    }
    return Out;
}

size_t UseRecipes(nlohmann::ordered_json &Spec, const fs::path &Dir)
{
    if (!Spec.contains("layers") || !Spec["layers"].is_array()) return 0;
    std::set<std::string> Need;
    std::vector<fs::path> Packages;
    std::vector<size_t> Layers;
    for (size_t I = 0; I < Spec["layers"].size(); ++I)
    {
        auto &L = Spec["layers"][I];
        if (!L.is_object() || L.value("type", std::string()) != "cids") continue;
        Layers.push_back(I);
        if (L.contains("node") && L["node"].is_string()) Packages.push_back(fs::path(L["node"].get<std::string>()).parent_path());
        if (L.contains("folders") && L["folders"].is_array()) for (const auto &F : L["folders"]) if (F.is_string()) Packages.push_back(F.get<std::string>());
        if (L.contains("files") && L["files"].is_array())
            for (const auto &F : L["files"]) if (F.is_array() && F.size() >= 3 && F[2].is_string()) Need.insert(F[2].get<std::string>());
    }
    if (Layers.empty()) return 0;
    std::set<std::string> Missing;
    const json R = Recipes(Packages, Need, Dir / "cids", Missing);
    const std::string Bytes = R.dump();
    const fs::path File = Dir / "recipes" / (Hex(Cid::Sha256(Bytes)).substr(0, 32) + ".json");
    std::error_code Ec;
    if (!fs::exists(File, Ec)) WriteAtomically(File, Bytes);
    for (size_t I : Layers) Spec["layers"][I]["source"] = File.string();
    size_t N = 0;
    for (size_t I : Layers)                                               // a listing that did not read (its node file changed)
        if (Spec["layers"][I].contains("error")) { ++N; LogErr("CidCache::UseRecipes", "a listing of " + Spec["layers"][I].value("node", std::string()) + " did not read: " + Spec["layers"][I].value("error", std::string())); }
    for (size_t I : Layers)
        for (const auto &F : Spec["layers"][I]["files"])
            if (F.is_array() && F.size() >= 3 && F[2].is_string() && Missing.count(F[2].get<std::string>()))
            {
                if (++N <= 20) LogErr("CidCache::UseRecipes", "nothing in its packages makes " + F[0].get<std::string>() + " (" + F[2].get<std::string>() + ")");
            }
    if (N > 20) LogErr("CidCache::UseRecipes", std::to_string(N - 20) + " more files nothing makes");
    return N;
}

} // namespace CidCache
