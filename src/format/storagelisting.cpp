#include "storagelisting.h"
#include "nodegraph.h"   // JsonDepthWithinLimit: a listing may be a peer's bytes

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <set>

namespace StorageListing
{
namespace fs = std::filesystem;

namespace
{
bool ValidUtf8(const std::string &S)
{
    for (size_t I = 0; I < S.size();)
    {
        const unsigned char C = static_cast<unsigned char>(S[I]);
        const size_t N = C < 0x80 ? 1 : (C >> 5) == 0x6 ? 2 : (C >> 4) == 0xE ? 3 : (C >> 3) == 0x1E ? 4 : 0;
        if (N == 0 || I + N > S.size()) return false;
        for (size_t K = 1; K < N; ++K) if ((static_cast<unsigned char>(S[I + K]) >> 6) != 0x2) return false;
        const unsigned char D = N > 1 ? static_cast<unsigned char>(S[I + 1]) : 0;
        if (N == 2 && C < 0xC2) return false;                                     // overlong
        if (N == 3 && ((C == 0xE0 && D < 0xA0) || (C == 0xED && D >= 0xA0))) return false;   // overlong, a surrogate
        if (N == 4 && (C > 0xF4 || (C == 0xF0 && D < 0x90) || (C == 0xF4 && D >= 0x90))) return false;   // overlong, past U+10FFFF
        I += N;
    }
    return true;
}

std::string PartRefused(const std::string &P)
{
    if (P.empty()) return "an empty part";
    if (P.size() > 255) return "a part over 255 bytes";
    if (P[0] == '.') return "a hidden part ('" + P + "')";
    if (P.back() == '.' || P.back() == ' ') return "a part ending in '.' or ' ' ('" + P + "')";
    for (const char Ch : P)
    {
        const unsigned char C = static_cast<unsigned char>(Ch);
        if (C < 0x20 || C == 0x7F) return "a control byte";
        if (std::string("\\:*?\"<>|").find(Ch) != std::string::npos) return std::string("a '") + Ch + "' in '" + P + "'";
    }
    if (!ValidUtf8(P)) return "a part that is not UTF-8";
    std::string Stem = P.substr(0, P.find('.'));
    while (!Stem.empty() && Stem.back() == ' ') Stem.pop_back();
    for (char &C : Stem) C = static_cast<char>(std::toupper(static_cast<unsigned char>(C)));
    static const std::set<std::string> Devices = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9" };
    if (Devices.count(Stem)) return "a device name ('" + P + "')";
    return {};
}
} // namespace

std::string PathRefused(const std::string &Path)
{
    if (Path.empty()) return "an empty path";
    if (Path.size() > 4096) return "a path over 4096 bytes";
    size_t Parts = 0;
    for (size_t A = 0;;)
    {
        const size_t B = Path.find('/', A);
        const std::string Part = Path.substr(A, B == std::string::npos ? std::string::npos : B - A);
        if (const std::string Why = PartRefused(Part); !Why.empty()) return Why;
        if (++Parts > 32) return "more than 31 folders deep";
        if (B == std::string::npos) break;
        A = B + 1;
    }
    return {};
}

std::string CidRefused(const std::string &Cid, long long Size)
{
    if (Size < 0) return "no size";
    const auto All = [&](size_t From, const char *Alphabet) {
        return std::all_of(Cid.begin() + static_cast<long>(From), Cid.end(), [&](char C) { return std::strchr(Alphabet, C) && C; });
    };
    //A raw block, CIDv1 base32 sha2-256: "bafkrei" and 52 more; a file DAG's root, CIDv0: "Qm" and 44 more (base58btc).
    if (Cid.size() == 59 && Cid.rfind("bafkrei", 0) == 0 && All(7, "abcdefghijklmnopqrstuvwxyz234567"))
        return Size <= 262144 ? std::string() : "a raw block (" + Cid + ") for " + std::to_string(Size) + " bytes, over one block";
    if (Cid.size() == 46 && Cid.rfind("Qm", 0) == 0 && All(2, "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"))
        return Size > 262144 ? std::string() : "a file DAG (" + Cid + ") for " + std::to_string(Size) + " bytes, one block's worth";
    return "'" + Cid.substr(0, 64) + "' is no file CID of the library's recipe";
}

bool Read(const fs::path &Package, nlohmann::ordered_json &Listing, std::string *Why, bool *Has, const char *Name)
{
    const auto No = [&](const std::string &W) { if (Why) *Why = W; return false; };
    Listing = nlohmann::ordered_json::object();
    if (Has) *Has = false;
    std::error_code Ec;
    const fs::path F = Package / Name;
    if (!fs::is_regular_file(F, Ec)) return No("no listing");
    if (Has) *Has = true;
    if (fs::file_size(F, Ec) > MaxListingBytes || Ec) return No("its listing is over " + std::to_string(MaxListingBytes >> 20) + " MiB");
    std::ifstream In(F, std::ios::binary);
    const std::string Bytes((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    if (!NodeGraph::JsonDepthWithinLimit(Bytes, 4)) return No("its listing is nested too deep");
    nlohmann::ordered_json J = nlohmann::ordered_json::parse(Bytes, nullptr, false);
    if (!J.is_object()) return No("its listing is not a JSON object");
    for (const auto &[P, V] : J.items())
    {
        if (const std::string W = PathRefused(P); !W.empty()) return No("its listing names " + P + ": " + W);
        if (!V.is_array() || V.size() != 2 || !V[0].is_number_integer() || !V[1].is_string())
            return No("its listing's entry for " + P + " is not [size, CID]");
        if (const std::string W = CidRefused(V[1].get<std::string>(), V[0].get<long long>()); !W.empty())
            return No("its listing's entry for " + P + ": " + W);
    }
    Listing = std::move(J);
    return true;
}

bool Write(const fs::path &Package, const nlohmann::ordered_json &Listing, std::string *Error, const char *Name)
{
    const fs::path F = Package / Name;
    const std::string Bytes = Listing.dump();
    {
        std::ifstream In(F, std::ios::binary);
        if (In && std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>()) == Bytes) return true;
    }
    const fs::path Tmp = F.string() + ".tmp";
    {
        std::ofstream Out(Tmp, std::ios::binary | std::ios::trunc);
        Out << Bytes;
        if (!Out.flush()) { if (Error) *Error = "cannot write " + Tmp.string(); std::error_code Rm; fs::remove(Tmp, Rm); return false; }
    }
    std::error_code Ec;
    fs::rename(Tmp, F, Ec);
    if (Ec) { if (Error) *Error = "cannot put " + F.string() + " in place: " + Ec.message(); fs::remove(Tmp, Ec); return false; }
    return true;
}

bool ReceivedAsStorage(const fs::path &Package, const std::string &Path)
{
    std::error_code Ec;
    if (!fs::is_regular_file(Package / ReceivedName, Ec)) return false;
    nlohmann::ordered_json L;
    bool Has = false;
    //A received listing that does not read names nothing: its .json files are read as nodes (and checked as such).
    return Read(Package, L, nullptr, &Has, ReceivedName) && L.contains(Path);
}

std::vector<Entry> Entries(const fs::path &Package, const nlohmann::ordered_json &Listing)
{
    std::vector<Entry> Out;
    if (!Listing.is_object()) return Out;
    for (const auto &[P, V] : Listing.items())
    {
        if (!V.is_array() || V.size() != 2 || !V[0].is_number_integer() || !V[1].is_string()) continue;
        if (!PathRefused(P).empty() || !CidRefused(V[1].get<std::string>(), V[0].get<long long>()).empty()) continue;
        Out.push_back({ Package / fs::path(P), P, V[1].get<std::string>(), V[0].get<long long>() });
    }
    return Out;
}

std::vector<Entry> Missing(const fs::path &Package, const char *Name)
{
    nlohmann::ordered_json L;
    if (!Read(Package, L, nullptr, nullptr, Name)) return {};
    std::vector<Entry> Out;
    for (Entry &E : Entries(Package, L))
    {
        std::error_code Ec;
        const auto Sz = fs::file_size(E.File, Ec);
        if (Ec || static_cast<long long>(Sz) != E.Size) Out.push_back(std::move(E));
    }
    return Out;
}

} // namespace StorageListing
