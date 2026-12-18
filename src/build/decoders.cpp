#include "decoders.h"
#include "hasher.h"
#include "decoders_json.h"                                  // (generated: resources/builder/decoders.json as a string)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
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
    std::map<std::string, std::vector<std::string>> EncExt;
    std::vector<std::string> PlainMagic, PlainExt, UndecodedExt;
    std::vector<std::pair<std::string, std::string>> UndecodedMagic, Unreadable;
    std::set<std::string> ImageEncs, SideRuled;
    Rules()
    {
        const nlohmann::json J = nlohmann::json::parse(DecodersJson);
        auto Unhex = [](const std::string &H) { std::string B; for (size_t I = 0; I + 1 < H.size(); I += 2) B += static_cast<char>(std::stoi(H.substr(I, 2), nullptr, 16)); return B; };
        Min = J["decode_min"].get<uint64_t>();
        Depth = J["decode_depth"].get<unsigned>();
        for (const auto &D : J["decoders"]) Decoders.emplace_back(D["enc"].get<std::string>(), D["mode"] == "list");
        for (auto It = J["enc_ext"].begin(); It != J["enc_ext"].end(); ++It) EncExt[It.key()] = It.value().get<std::vector<std::string>>();
        for (const auto &H : J["plain_magic_hex"]) PlainMagic.push_back(Unhex(H.get<std::string>()));
        PlainExt = J["plain_ext"].get<std::vector<std::string>>();
        UndecodedExt = J["undecoded_ext"].get<std::vector<std::string>>();
        for (const auto &M : J["undecoded_magic"]) UndecodedMagic.emplace_back(Unhex(M["hex"].get<std::string>()), M["type"].get<std::string>());
        for (const auto &U : J["unreadable"]) Unreadable.emplace_back(U["enc"].get<std::string>(), U["message"].get<std::string>());
        for (const auto &E : J["image_encs"]) ImageEncs.insert(E.get<std::string>());
        for (auto It = J["side_rules"].begin(); It != J["side_rules"].end(); ++It) SideRuled.insert(It.key());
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

// tree2's _cut_short for a CAB or ZIP signature: a file cut short is no container (TimeSplitters' mime fixtures).
bool CutShort(const std::string &Enc, const unsigned char *B, uint64_t Size)
{
    if (Enc == "CAB") return Size >= 12 && std::memcmp(B, "MSCF", 4) == 0 && U(B, 8, 4) > Size;
    if (Enc == "ZIP")
    {   // no end-of-central-directory record in its last 64 KiB + 22 bytes
        if (Size < 22) return true;
        const uint64_t From = Size > 65558 ? Size - 65558 : 0;
        for (uint64_t I = Size - 4 + 1; I-- > From;) if (std::memcmp(B + I, "PK\x05\x06", 4) == 0) return false;
        return true;
    }
    return false;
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

int ReadFrom(void *Src, uint64_t At, void *Buf, size_t N)     // vg_reader's read
{
    return static_cast<ByteSource *>(Src)->preadAll(Buf, N, At) ? VG_OK : VG_ERR;
}

} // namespace

uint64_t DecodeMin() { return R().Min; }
unsigned DecodeDepth() { return R().Depth; }

Detection Detect(const unsigned char *B, uint64_t Size, const std::string &Path)
{
    Detection D;
    if (Size < R().Min || PlainHead(B, static_cast<size_t>(std::min<uint64_t>(Size, 64)), Path)) return D;
    const std::string L = Lower(Path);
    BytesSource Bs(B, Size);
    vg_reader Rd{ &Bs, Size, &ReadFrom };
    std::vector<std::string> Errors;
    std::set<std::string> Recognised;
    for (const auto &[Enc, ListOnly] : R().Decoders)
    {
        if (const auto It = R().EncExt.find(Enc); It != R().EncExt.end())
            if (std::none_of(It->second.begin(), It->second.end(), [&](const std::string &E) { return EndsWith(L, E); })) continue;
        // every version of this encoding the build has, newest first
        std::vector<const vg_plugin *> Ps;
        for (const vg_plugin *const *P = vg_plugins; *P; ++P) if (Enc == (*P)->name) Ps.push_back(*P);
        std::sort(Ps.begin(), Ps.end(), [](const vg_plugin *A, const vg_plugin *X) { return A->version > X->version; });
        for (const vg_plugin *P : Ps)
        {
            if (P->recognise(&Rd) != 1) continue;
            Recognised.insert(Enc);
            if (P->nsides) { Errors.push_back(Enc + " reads side inputs (not yet given by the builder)"); continue; }
            if (!ListOnly && !P->decode) continue;
            if (CutShort(Enc, B, Size)) continue;
            Candidate C; C.P = P; C.Enc = Enc; C.Version = P->version; C.ListOnly = ListOnly;
            std::string Err;
            if (!plugins::List(*P, Bs, C.Members, Err))
            {
                bool Unread = false;
                for (const auto &[E, M] : R().Unreadable) if (E == Enc && Err.find(M) != std::string::npos) Unread = true;
                if (!Unread) Errors.push_back(Enc + ": " + Err);
                continue;
            }
            // a listing none of whose members holds a byte is no container (tree2's 12-16 rule)
            if (std::none_of(C.Members.begin(), C.Members.end(), [](const plugins::Member &M) { return M.size > 0; })) continue;
            D.Ok.push_back(std::move(C));
        }
    }
    if (!D.Ok.empty()) { D.K = Detection::Container; return D; }
    if (!Errors.empty()) { D.K = Detection::Refused; D.Why = Errors.front(); D.Type = D.Why.substr(0, D.Why.find(':')); return D; }
    for (const auto &[M, T] : R().UndecodedMagic)
        if (StartsWith(B, static_cast<size_t>(std::min<uint64_t>(Size, 64)), M)) { D.K = Detection::NoPlugin; D.Type = T; return D; }
    return D;
}

bool DecodeProven(const Candidate &C, const unsigned char *B, uint64_t Size, const std::string &Cid, const std::string &Scratch,
                  Decoded *Out, std::string *Error)
{
    static std::atomic<uint64_t> Seq{ 0 };
    const std::string Base = Scratch + "/dec-" + std::to_string(::getpid()) + "-" + std::to_string(Seq.fetch_add(1));
    struct File { int Fd = -1; static int W(void *U, const void *Bf, size_t N) {
        const auto *P = static_cast<const char *>(Bf);
        while (N) { const ssize_t X = ::write(static_cast<File *>(U)->Fd, P, N); if (X <= 0) return VG_ERR; P += X; N -= static_cast<size_t>(X); }
        return VG_OK; } };
    File Fc, Fr;
    Fc.Fd = ::open((Base + ".content").c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    Fr.Fd = ::open((Base + ".record").c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    ::unlink((Base + ".content").c_str()); ::unlink((Base + ".record").c_str());   // (gone with their mappings)
    auto Fail = [&](const std::string &Why) { if (Fc.Fd >= 0) ::close(Fc.Fd); if (Fr.Fd >= 0) ::close(Fr.Fd); if (Error) *Error = Why; return false; };
    if (Fc.Fd < 0 || Fr.Fd < 0) return Fail(Scratch + ": cannot be written");
    BytesSource Bs(B, Size);
    vg_reader Rd{ &Bs, Size, &ReadFrom };
    vg_writer Wc{ &Fc, &File::W }, Wr{ &Fr, &File::W };
    char E[512] = {};
    if (C.P->decode(&Rd, &Wc, &Wr, E, sizeof E) != VG_OK) return Fail(C.Enc + " refused it: " + E);
    auto MapFd = [](int Fd) -> std::shared_ptr<Flat> {
        const off_t N = ::lseek(Fd, 0, SEEK_END);
        if (N <= 0) { return std::make_shared<Flat>(nullptr, 0, Fd, false); }
        void *M = ::mmap(nullptr, static_cast<size_t>(N), PROT_READ, MAP_PRIVATE, Fd, 0);
        if (M == MAP_FAILED) { ::close(Fd); return nullptr; }
        return std::make_shared<Flat>(static_cast<const unsigned char *>(M), static_cast<uint64_t>(N), Fd, true);
    };
    auto Content = MapFd(Fc.Fd), Record = MapFd(Fr.Fd);
    Fc.Fd = Fr.Fd = -1;
    if (!Content || !Record) { if (Error) *Error = "the decoded content does not map"; return false; }
    // the proof: the plugin's encoder makes the container again from content + record; its bytes must be Cid's
    std::string Err;
    auto Src = plugins::CodedSource(*C.P, std::make_shared<BytesSource>(Content->P, Content->N), std::make_shared<BytesSource>(Record->P, Record->N), Err);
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
    // the members as they lie in the content (list again over the container: its VG_IN_CONTENT extents)
    Out->Enc = C.Enc; Out->Version = C.Version; Out->Content = std::move(Content); Out->Record = std::move(Record);
    Out->Members = C.Members;
    return true;
}

} // namespace Build
