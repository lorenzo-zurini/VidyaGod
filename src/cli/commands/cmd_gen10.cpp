// `VidyaGod gen10 …` and `VidyaGod cids …` — generation 10 (MetaPackageFormat 25 to 27): a node read and lowered as the
// library index reads it, a package folder's storage by CID (the application's CID cache), and the recipes a launch's
// listings of files by CID read, made and checked against their CIDs.

#include "command.h"
#include "cmdutil.h"
#include "apppaths.h"
#include "bytesource.h"
#include "cid.h"
#include "cidcache.h"
#include "cidstore.h"
#include "node10.h"
#include "nodegraph.h"
#include "pluginsource.h"
#include "progress.h"
#include <fcntl.h>
#include "hostio.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include "memlimit.h"

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace
{
double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

std::string ReadText(const std::string &P)
{
    std::ifstream F(P, std::ios::binary);
    if (!F) throw Command::BadArgs("cannot read " + P);
    return std::string((std::istreambuf_iterator<char>(F)), std::istreambuf_iterator<char>());
}

//--sides a,b: the files a plugin reads beside its container, in its order
std::vector<std::shared_ptr<ByteSource>> SideFiles(const json &A)
{
    std::vector<std::shared_ptr<ByteSource>> Sides;
    if (!A.contains("sides")) return Sides;
    for (std::string Rest = Command::Str(A, "sides"); !Rest.empty();)
    {
        const size_t C = Rest.find(',');
        const std::string S = Rest.substr(0, C);
        Rest = C == std::string::npos ? std::string() : Rest.substr(C + 1);
        if (S.empty()) continue;
        HostIO::Fd Sd = HostIO::Open(S, O_RDONLY);
        if (Sd < 0) throw Command::BadArgs("cannot read " + S);
        HostIO::Stat Ss; HostIO::Fstat(Sd, Ss);
        Sides.push_back(std::make_shared<FdByteSource>(Sd, Ss.size, true));
    }
    return Sides;
}

int ReadSide(void *C, uint64_t At, void *B, size_t N) { return static_cast<ByteSource *>(C)->preadAll(B, N, At) ? VG_OK : VG_ERR; }

// ---- `cids code-batch`: many containers coded (or listed) by one process ----
// One job's bytes: a file ("path"), or extents of it ({"path", "extents": [[at, n], …]}: a member lying in a decoded
// content or in its container, read where it lies, never copied out)
std::shared_ptr<ByteSource> JobBytes(const json &J)
{
    const std::string P = J.is_string() ? J.get<std::string>() : J.value("path", std::string());
    HostIO::Fd Fd = HostIO::Open(P, O_RDONLY);
    if (Fd < 0) throw std::runtime_error("cannot read " + P);
    HostIO::Stat St; HostIO::Fstat(Fd, St);
    std::shared_ptr<ByteSource> F = std::make_shared<FdByteSource>(Fd, St.size, true);
    if (!J.is_object() || !J.contains("extents")) return F;
    std::vector<std::shared_ptr<ByteSource>> Parts;
    for (const auto &E : J["extents"])
    {
        const uint64_t At = E.at(0).get<uint64_t>(), N = E.at(1).get<uint64_t>();
        if (At > F->size() || N > F->size() - At) throw std::runtime_error("extents past the end of " + P);
        Parts.push_back(std::make_shared<SliceByteSource>(F, At, N));
    }
    if (Parts.size() == 1) return Parts[0];
    return std::make_shared<ConcatByteSource>(Parts);
}

std::string CidOf(ByteSource &S)
{
    uint64_t At = 0;
    return Cid::OfContent([&](char *B, size_t N) -> size_t { const ssize_t K = S.pread(B, N, At); if (K <= 0) return 0; At += (uint64_t)K; return (size_t)K; });
}

// A plugin's members as `cids plugins --file` prints them
json MembersJson(const std::vector<plugins::Member> &Ms)
{
    json L = json::array();
    for (const auto &M : Ms)
    {
        json E = json::array(); for (const auto &Ex : M.extents) E.push_back(json::array({ Ex.at, Ex.n }));
        L.push_back({ {"path", M.path}, {"size", M.size}, {"kind", M.kind}, {"in", M.where == VG_IN_CONTAINER ? "container" : "content"}, {"extents", std::move(E)} });
    }
    return L;
}

// op "list": the plugins that recognise the bytes (all, or "enc" [+ "version"] only), each with its members or its
// error, as `cids plugins --file` (only the recognising rows)
json BatchList(const json &J)
{
    auto F = JobBytes(J.at("input"));
    std::vector<std::shared_ptr<ByteSource>> Sides;
    for (const auto &S : J.value("sides", json::array())) Sides.push_back(JobBytes(S));
    const std::string Only = J.value("enc", std::string());
    const uint32_t OnlyV = J.value("version", 0u);
    vg_reader R{ F.get(), F->size(), &ReadSide };
    json Rows = json::array();
    for (const vg_plugin *const *P = vg_plugins; *P; ++P)
    {
        if (!Only.empty() && (Only != (*P)->name || (OnlyV && OnlyV != (*P)->version))) continue;
        if ((*P)->recognise(&R) != 1) continue;
        json X = { {"name", (*P)->name}, {"version", (*P)->version}, {"recognises", true},
                   {"codes", (*P)->nsides ? (*P)->decode_sides != nullptr : (*P)->decode != nullptr}, {"sides", (*P)->nsides} };
        if (Sides.size() != (*P)->nsides)
            X["error"] = std::string((*P)->name) + " reads " + std::to_string((*P)->nsides) + " side input(s); the job gave " + std::to_string(Sides.size());
        else
        {
            std::vector<plugins::Member> Ms; std::string Err;
            if (!plugins::List(**P, *F, Ms, Err, Sides)) X["error"] = Err;
            X["members"] = MembersJson(Ms);
        }
        Rows.push_back(std::move(X));
    }
    return json{{"plugins", std::move(Rows)}};
}

// op "code": as `cids code` (content and record written, their CIDs), then the container made again from them by the
// plugin's encoder, as a coded recipe reads it (plugins::CodedSource), and checked against its CID ("checked")
json BatchCode(const json &J)
{
    const vg_plugin *P = plugins::Find(J.at("enc").get<std::string>(), J.value("version", 1u));
    if (!P) throw std::runtime_error("this build has no plugin " + J.at("enc").get<std::string>() + " " + std::to_string(J.value("version", 1u)));
    if (!(P->nsides ? P->decode_sides != nullptr : P->decode != nullptr)) throw std::runtime_error(std::string(P->name) + " lists only: nothing to code");
    auto F = JobBytes(J.at("input"));
    std::vector<std::shared_ptr<ByteSource>> Sides;
    for (const auto &S : J.value("sides", json::array())) Sides.push_back(JobBytes(S));
    if (Sides.size() != P->nsides) throw std::runtime_error(std::string(P->name) + " reads " + std::to_string(P->nsides) + " side input(s); the job gave " + std::to_string(Sides.size()));
    vg_reader R{ F.get(), F->size(), &ReadSide };
    if (P->recognise(&R) != 1) throw std::runtime_error(std::string("not ") + P->name);
    struct Out { FILE *F = nullptr; static int W(void *C, const void *B, size_t N) { return std::fwrite(B, 1, N, static_cast<Out *>(C)->F) == N ? VG_OK : VG_ERR; } };
    const std::string CP = J.at("content").get<std::string>(), RP = J.at("record").get<std::string>();
    Out Oc{ std::fopen((CP + ".part").c_str(), "wb") }, Or{ std::fopen((RP + ".part").c_str(), "wb") };
    std::error_code Ec;
    auto Drop = [&] { if (Oc.F) std::fclose(Oc.F); if (Or.F) std::fclose(Or.F); Oc.F = Or.F = nullptr; fs::remove(CP + ".part", Ec); fs::remove(RP + ".part", Ec); };
    if (!Oc.F || !Or.F) { Drop(); throw std::runtime_error("cannot write " + CP + " or " + RP); }
    vg_writer Wc{ &Oc, &Out::W }, Wr{ &Or, &Out::W };
    std::vector<vg_reader> Sr;
    for (const auto &X : Sides) Sr.push_back({ X.get(), X->size(), &ReadSide });
    char E[512] = {};
    const int Rc = P->nsides ? P->decode_sides(&R, Sr.data(), &Wc, &Wr, E, sizeof E) : P->decode(&R, &Wc, &Wr, E, sizeof E);
    const bool Closed = std::fclose(Oc.F) == 0 && std::fclose(Or.F) == 0; Oc.F = Or.F = nullptr;
    if (Rc != VG_OK || !Closed) { Drop(); throw std::runtime_error(std::string(P->name) + " refused it: " + (Rc != VG_OK ? E : "a write failed")); }
    fs::rename(CP + ".part", CP, Ec); if (!Ec) fs::rename(RP + ".part", RP, Ec);
    if (Ec) { Drop(); throw std::runtime_error("cannot write " + CP + ": " + Ec.message()); }
    uint64_t Nc = 0, Nr = 0;
    const std::string Ck = CidOf(*F), Cc = Cid::OfFile(CP, &Nc), Cr = Cid::OfFile(RP, &Nr);
    json Res = { {"container", {{"cid", Ck}, {"size", F->size()}}}, {"content", {{"cid", Cc}, {"size", Nc}}}, {"record", {{"cid", Cr}, {"size", Nr}}},
                 {"plugin", P->name}, {"version", P->version} };
    if (J.value("check", true))
    {
        std::string Err;
        auto Src = plugins::CodedSource(*P, JobBytes(json(CP)), JobBytes(json(RP)), Err, Sides);
        const std::string Got = Src ? CidOf(*Src) : std::string();
        Res["checked"] = Src && Got == Ck && Src->size() == F->size();
        if (!Res["checked"].get<bool>()) Res["why"] = Src ? "made other bytes (" + Got + ")" : Err;
    }
    return Res;
}
}

VG_COMMANDS
{
    using Command::Type;
    using Command::Needs;
    using Command::Pos;
    using Command::Opt;
    using Command::Flag;
    using Command::AsPath;
    Command::RegisterGroup("gen10", "generation 10 nodes: one ordered state tree, keyed by the CID of its bytes (MetaPackageFormat 25)");
    Command::RegisterGroup("cids", "files by CID: what a package folder's storage produces, and the recipes a launch reads (MetaPackageFormat 26, 27)");

    Command::Register({
        "gen10 check", "read a gen 10 node file as the library index does: its CID, whether it is well-formed, and its gen 9 layers",
        "A gen 10 node is checked (fields in order, every branch of its shape, canonical bytes) and lowered into the gen 9 "
        "layers the engine folds: TAKE as NODE layers, FILES as CIDS listings by variable-rooted folder (read from the "
        "node's file at launch) and EDIT layers, then its facts and its WHEN subtrees. --listing ROOT: the files one of its "
        "listings serves (--branch: of a WHEN subtree). --unescape: a path as gen 9 spells it.",
        { AsPath(Pos("node", "a gen 10 node file")), Opt("listing", "a folder (\"\", \"%GameDir%\", …) whose files to list"),
          Opt("branch", "the WHEN condition whose subtree --listing reads"), Opt("unescape", "a gen 10 path to unescape") },
        { "gen10 check ~/stage/LIBRARY/VidyaGod/[749]\\ Age\\ of\\ Empires\\ II/Patch\\ 2.0a.json",
          "gen10 check Patch.json --listing %GameDir%" },
        { "Node10::Is", "Node10::Check", "Node10::Canonical", "Node10::Lower", "Node10::Listing", "Node10::Roots", "Node10::Unescape",
          "NodeGraph::ReadNodeBytes", "NodeGraph::Gen10Bytes", "Cid::OfContent" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const std::string P = Command::Str(A, "node");
            const std::string Bytes = ReadText(P);
            const json J = json::parse(Bytes, nullptr, false);
            if (!Node10::Is(J)) return json{{"node", false}, {"problem", Node10::Check(J)}};   // (why it is none)
            const json L = NodeGraph::ReadNodeBytes(Bytes, fs::path(P).filename().string(), fs::absolute(P).string());
            std::string Again, AgainWhy;
            json Out = { {"cid", L.contains("GEN10") ? L["GEN10"].value("CID", std::string()) : std::string()}, {"canonical", Node10::Canonical(J) == Bytes},
                         {"problem", Node10::Check(J)}, {"lowered", L} };
            if (L.contains("GEN10") && L["GEN10"].contains("ERROR")) Out["problem"] = L["GEN10"]["ERROR"];
            Out["file_checked"] = NodeGraph::Gen10Bytes(L, Again, &AgainWhy) ? json(true) : json(AgainWhy);   // what a publish stores
            if (A.contains("listing"))
            {   //the list by its folder and subtree as written (the engine names them by number: SUB, PART)
                int Sub = -1;
                if (A.contains("branch")) { int W = 0; Sub = -2; if (J.contains("WHEN")) for (const auto &[C, T] : J["WHEN"].items()) { if (C == Command::Str(A, "branch")) Sub = W; ++W; } }
                const auto Rs = Node10::Roots(J, Sub);
                const auto It = std::find(Rs.begin(), Rs.end(), Command::Str(A, "listing"));
                json L; std::string Why;
                if (Sub == -2 || It == Rs.end() || !Node10::Listing(J, Sub, static_cast<int>(It - Rs.begin()), L, Why)) Out["listing"] = nullptr;
                else Out["listing"] = L;
                Out["folders"] = Rs;
            }
            if (A.contains("unescape")) { std::string U; Out["unescaped"] = Node10::Unescape(Command::Str(A, "unescape"), U) ? json(U) : json(); }
            return Out;
        }, {} });

    Command::Register({
        "cids folder", "what a package folder's storage produces, by CID (made where its cache is missing or stale)",
        "Every storage file of the folder (all but its node files): its own CID, a STORE zip's stored members, a VGTREE 2 "
        "tree's lines, and the files an `open` line's description lists in a plain file. Kept in <data root>/CACHE/cids, one "
        "file per folder, made again only for files whose size or time changed. --list: every CID with its recipe. judge: the "
        "build whose verdicts the cache keeps (a line found wrong, an open refused); another build asks again.",
        { AsPath(Pos("package", "a package folder")), Flag("list", "every CID and how it is made"),
          AsPath(Opt("file", "the CID of one file (the library's content recipe), nothing else")) },
        { "cids folder ~/.VidyaGod/LIBRARY/VidyaGod/[749]\\ Age\\ of\\ Empires\\ II", "cids folder . --file game.bin" },
        { "CidCache::Folder", "CidCache::ReadFailed", "CidCache::StockRecipes", "CidCache::Judge", "Cid::OfFile" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            if (A.contains("file")) { uint64_t N = 0; const std::string C = Cid::OfFile(Command::Str(A, "file"), &N); if (C.empty()) throw std::runtime_error("cannot read " + Command::Str(A, "file")); return json{{"cid", C}, {"size", N}}; }
            const double T0 = Now();
            std::string Err;
            const auto F = CidCache::Folder(Command::Str(A, "package"), AppPaths::DataRoot() / "CACHE" / "cids", &Err);
            std::map<std::string, size_t> Kinds;
            json List = json::array();
            for (const auto &X : F)
            {
                ++Kinds[X.Recipe.value("kind", std::string())];
                if (Command::Bool(A, "list", false)) List.push_back({ {"cid", X.Cid}, {"recipe", X.Recipe} });
            }
            json Out = { {"produced", F.size()}, {"kinds", Kinds}, {"seconds", Now() - T0}, {"judge", CidCache::Judge()} };
            if (!Err.empty()) Out["error"] = Err;
            if (Command::Bool(A, "list", false)) Out["list"] = std::move(List);
            return Out;
        }, {} });

    Command::Register({
        "cids cat", "a file of a package folder's storage, by its CID, written out (made from its recipes and checked)",
        "Makes one file the folder's storage produces (a node's file, an archive's member, a solid stream, a patch's base) "
        "from the recipes its CID cache chose, writes it to --out and checks it is that CID's bytes. For looking at what the "
        "storage holds: a member to give a plugin, a file to compare.",
        { AsPath(Pos("package", "a package folder")), Pos("cid", "the CID"), AsPath(Opt("out", "where to write it", Type::String, true)) },
        { "cids cat ~/.VidyaGod/LIBRARY/VidyaGod/[749]\\ Age\\ of\\ Empires\\ II QmQbrjKN5vMPn5r6FPZ8x2mgzLJd15PHRGV5m2H6cHDx7P --out file.bin" },
        { "cidstore::Store::get", "cidstore::Store::PartsOf" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const std::string C = Command::Str(A, "cid"), Out = Command::Str(A, "out");
            std::set<std::string> Missing;
            const nlohmann::json Rs = CidCache::Recipes({ Command::Str(A, "package") }, { C }, AppPaths::DataRoot() / "CACHE" / "cids", Missing);
            if (Missing.count(C) || !Rs.is_object()) throw std::runtime_error(C + ": nothing in the folder makes it");
            std::map<std::string, cidstore::Recipe> R;
            for (auto It = Rs.begin(); It != Rs.end(); ++It) { cidstore::Recipe X; std::string E; if (cidstore::ParseRecipe(It.value(), X, E)) R[It.key()] = std::move(X); }
            cidstore::Store St(std::move(R));
            std::string Err;
            auto B = St.get(C, Err);
            if (!B) throw std::runtime_error(C + ": " + Err);
            std::ofstream O(Out, std::ios::binary | std::ios::trunc);
            std::vector<char> Buf(8u << 20);
            for (uint64_t At = 0; At < B->size();)
            {
                const size_t N = static_cast<size_t>(std::min<uint64_t>(Buf.size(), B->size() - At));
                if (!B->preadAll(Buf.data(), N, At) || !O.write(Buf.data(), static_cast<std::streamsize>(N))) throw std::runtime_error(Out + ": not written (" + C + " did not read)");
                At += N;
            }
            O.close();
            const std::string Got = Cid::OfFile(Out);
            if (Got != C) { std::error_code Ec; std::filesystem::remove(Out, Ec); throw std::runtime_error(C + ": made other bytes (" + Got + ")"); }
            std::string PErr;
            return json{ {"cid", C}, {"size", B->size()}, {"out", Out}, {"parts", St.PartsOf(C, PErr)} };   // (stored pieces it reads, composed)
        }, {} });

    Command::Register({
        "cids plugins", "the format plugins built into this build (src/plugins): each encoding, its version, what it does",
        "Generation 10 storage reads containers through format plugins (MetaPackageFormat 26.4): plain C, built in, named by "
        "their encoding and versioned. A tree names one in its enc lines; one this build lacks makes nothing here. "
        "--file: whether a file is one of a plugin's, and its members (name, size, where, and its extents: [at, n] ranges of the "
        "container or of the decoded content); --sides: the files a plugin reads beside it, in its order (Inno Setup's setup program).",
        { Opt("name", "only this encoding"), AsPath(Opt("file", "a container to list with the plugin that recognises it")),
          Opt("sides", "its side inputs, comma-separated paths, in the plugin's order") },
        { "cids plugins", "cids plugins --file disc.iso", "cids plugins --name INNO --file setup-1.bin --sides setup.exe" },
        { "vg_plugin_find", "plugins::Find", "plugins::List", "plugins::CodedSource", "plugins::CapabilityOf" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            json Out = json::array();
            for (const vg_plugin *const *P = vg_plugins; *P; ++P)
            {
                if (A.contains("name") && Command::Str(A, "name") != (*P)->name) continue;
                //(decision 33: a delta names what a record is, "<ENC>/<layout>", never a plugin: the capability this plugin provides)
                json X = { {"name", (*P)->name}, {"version", (*P)->version}, {"capability", (*P)->encode ? json(plugins::CapabilityOf(**P)) : json()}, {"summary", (*P)->summary ? (*P)->summary : ""},
                           {"codes", (*P)->nsides ? (*P)->decode_sides != nullptr : (*P)->decode != nullptr}, {"sides", (*P)->nsides}, {"found", plugins::Find((*P)->name, (*P)->version) == *P} };
                if (A.contains("file"))
                {
                    std::string Err;
                    HostIO::Fd Fd = HostIO::Open(Command::Str(A, "file"), O_RDONLY);
                    if (Fd < 0) throw Command::BadArgs("cannot read " + Command::Str(A, "file"));
                    HostIO::Stat St; HostIO::Fstat(Fd, St);
                    FdByteSource F(Fd, St.size, true);
                    vg_reader R{ &F, F.size(), [](void *C, uint64_t At, void *B, size_t N) { return static_cast<ByteSource *>(C)->preadAll(B, N, At) ? VG_OK : VG_ERR; } };
                    X["recognises"] = (*P)->recognise(&R) == 1;
                    const std::vector<std::shared_ptr<ByteSource>> Sides = SideFiles(A);
                    if (X["recognises"].get<bool>() && Sides.size() != (*P)->nsides)
                        X["error"] = std::string((*P)->name) + " reads " + std::to_string((*P)->nsides) + " side input(s); --sides gave " + std::to_string(Sides.size());
                    else if (X["recognises"].get<bool>())
                    {
                        std::vector<plugins::Member> Ms;
                        if (!plugins::List(**P, F, Ms, Err, Sides)) X["error"] = Err;
                        json L = json::array();
                        for (const auto &M : Ms)
                        {
                            json E = json::array(); for (const auto &Ex : M.extents) E.push_back(json::array({ Ex.at, Ex.n }));
                            L.push_back({ {"path", M.path}, {"size", M.size}, {"kind", M.kind}, {"in", M.where == VG_IN_CONTAINER ? "container" : "content"}, {"extents", std::move(E)} });
                        }
                        X["members"] = std::move(L);
                    }
                }
                Out.push_back(std::move(X));
            }
            return Out;
        }, {} });

    Command::Register({
        "cids code", "a container as its plugin's content and record (what a tree's coded line rebuilds it from)",
        "The plugin of the encoding decodes the container into its CONTENT (the decoded bytes its members are ranges of) and "
        "its RECORD (what encoding needs beyond them), refused unless encoding gives the container back bit for bit (the "
        "plugin checks it). A tree then makes the container with `coded <addr> <size> <CID> <ENC> <record member> <content "
        "CID>`; the content is stored as other files are (plain, or a line of the tree). Prints the three CIDs and sizes.",
        { Pos("encoding", "the plugin's encoding (CAB, CDSECTOR, ZIP, …)"), AsPath(Pos("container", "the container file")),
          AsPath(Pos("content", "the content to write")), AsPath(Pos("record", "the record to write")),
          Opt("version", "the plugin version (default 1)", Type::Int), Opt("sides", "its side inputs, comma-separated paths, in the plugin's order") },
        { "cids code ZIP mod.zip mod.content mod.rec", "cids code CDSECTOR 'Track 1.bin' track1.content track1.rec",
          "cids code INNO setup-1.bin setup-1.content setup-1.rec --sides setup.exe" },
        { "Cid::OfFile" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const vg_plugin *P = plugins::Find(Command::Str(A, "encoding"), static_cast<uint32_t>(Command::Int(A, "version", 1)));
            if (!P) throw Command::BadArgs("this build has no plugin " + Command::Str(A, "encoding") + " " + std::to_string(Command::Int(A, "version", 1)) + " (`cids plugins` lists them)");
            if (!(P->nsides ? P->decode_sides != nullptr : P->decode != nullptr)) throw Command::BadArgs(std::string(P->name) + " lists only: its members are ranges of the container, nothing to code");
            HostIO::Fd Fd = HostIO::Open(Command::Str(A, "container"), O_RDONLY);
            if (Fd < 0) throw Command::BadArgs("cannot read " + Command::Str(A, "container"));
            HostIO::Stat St; HostIO::Fstat(Fd, St);
            FdByteSource F(Fd, St.size, true);
            vg_reader R{ &F, F.size(), [](void *C, uint64_t At, void *B, size_t N) { return static_cast<ByteSource *>(C)->preadAll(B, N, At) ? VG_OK : VG_ERR; } };
            if (P->recognise(&R) != 1) throw Command::BadArgs(Command::Str(A, "container") + " is not " + P->name);
            struct Out { std::ofstream F; static int W(void *C, const void *B, size_t N) { auto *O = static_cast<Out *>(C); O->F.write(static_cast<const char *>(B), static_cast<std::streamsize>(N)); return O->F.good() ? VG_OK : VG_ERR; } };
            const std::string CP = Command::Str(A, "content"), RP = Command::Str(A, "record");
            Out Oc{ std::ofstream(CP + ".part", std::ios::binary | std::ios::trunc) }, Or{ std::ofstream(RP + ".part", std::ios::binary | std::ios::trunc) };
            vg_writer Wc{ &Oc, &Out::W }, Wr{ &Or, &Out::W };
            char E[512] = {};
            const double T0 = Now();
            const std::vector<std::shared_ptr<ByteSource>> Sides = SideFiles(A);
            if (Sides.size() != P->nsides)
                throw Command::BadArgs(std::string(P->name) + " reads " + std::to_string(P->nsides) + " side input(s); --sides gave " + std::to_string(Sides.size()));
            std::vector<vg_reader> Sr;
            for (const auto &X : Sides) Sr.push_back({ X.get(), X->size(), &ReadSide });
            const int Rc = P->nsides ? P->decode_sides(&R, Sr.data(), &Wc, &Wr, E, sizeof E) : P->decode(&R, &Wc, &Wr, E, sizeof E);
            Oc.F.close(); Or.F.close();
            std::error_code Ec;
            if (Rc != VG_OK) { fs::remove(CP + ".part", Ec); fs::remove(RP + ".part", Ec); throw std::runtime_error(std::string(P->name) + " refused it: " + E); }   // (a writer's partial output goes)
            fs::rename(CP + ".part", CP, Ec); fs::rename(RP + ".part", RP, Ec);
            uint64_t Nc = 0, Nr = 0, Nk = 0;
            const std::string Cc = Cid::OfFile(CP, &Nc), Cr = Cid::OfFile(RP, &Nr), Ck = Cid::OfFile(Command::Str(A, "container"), &Nk);
            return json{{"container", {{"cid", Ck}, {"size", Nk}}}, {"content", {{"cid", Cc}, {"size", Nc}}}, {"record", {{"cid", Cr}, {"size", Nr}}},
                        {"plugin", P->name}, {"version", P->version}, {"seconds", Now() - T0}};
        }, {} });

    Command::Register({
        "cids code-batch", "many containers coded (as `cids code`, each checked) or listed (as `cids plugins --file`) by one process",
        "JOBS is a JSON list; each job {\"op\": \"code\" or \"list\", \"input\": BYTES, \"enc\", \"version\", \"sides\": [BYTES, …], "
        "\"content\", \"record\", \"check\"}, BYTES a path or {\"path\", \"extents\": [[at, n], …]} (a member read where it "
        "lies). code: the plugin of enc/version writes the content and record (refused unless its encoder gives the "
        "container back), then (unless \"check\": false) the container is made again from them as a coded recipe reads "
        "it and checked against its CID. list: the plugins that recognise the bytes (all, or enc [version] only, with the "
        "sides given) and their members. Jobs run on --threads threads while their estimated memory (16 MiB and 8 times "
        "their bytes each) fits --mem-mb, in job order; one bigger runs alone. Each job's result is one JSON line of --out "
        "(\"job\": its index, \"ok\", \"error\" or what it made), in the order they finish; it prints the counts.",
        { AsPath(Pos("jobs", "the jobs (a JSON list)")), AsPath(Opt("out", "where each job's result goes (JSON lines)", Type::String, true)),
          Opt("threads", "jobs at once (default 4)", Type::Int), Opt("mem-mb", "what the jobs at once may take, in MiB (default 512)", Type::Int) },
        { "cids code-batch jobs.json --out results.jsonl", "cids code-batch zs.json --out zs.jsonl --threads 8 --mem-mb 1024" },
        { "plugins::List", "plugins::CodedSource", "Cid::OfContent", "Cid::OfFile" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const json Jobs = json::parse(ReadText(Command::Str(A, "jobs")), nullptr, false);
            if (!Jobs.is_array()) throw Command::BadArgs(Command::Str(A, "jobs") + " is not a JSON list of jobs");
            FILE *O = std::fopen(Command::Str(A, "out").c_str(), "wb");
            if (!O) throw Command::BadArgs("cannot write " + Command::Str(A, "out"));
            const size_t T = (size_t)std::clamp<long long>(Command::Int(A, "threads", 4), 1, 64);
            const uint64_t Budget = std::max<uint64_t>(16, std::min<uint64_t>((uint64_t)std::max<long long>(1, Command::Int(A, "mem-mb", 512)), UsableMemory() / 2 >> 20)) << 20;
            const double T0 = Now();
            std::atomic<size_t> Next{ 0 }, Ok{ 0 }, Failed{ 0 }, Unchecked{ 0 };
            std::mutex Mu; std::condition_variable Cv;
            size_t Turn = 0, Running = 0; uint64_t Free = Budget;       // (memory taken in job order: none starves)
            auto Weight = [&](const json &J) -> uint64_t {               // a job's estimate: 16 MiB and 8 times its bytes
                uint64_t N = 0;
                try { const json &I = J.at("input");
                      if (I.is_object() && I.contains("extents")) { for (const auto &E : I["extents"]) N += E.at(1).get<uint64_t>(); }
                      else { std::error_code Ec; N = fs::file_size(I.is_string() ? I.get<std::string>() : I.value("path", std::string()), Ec); if (Ec) N = 0; } }
                catch (const std::exception &) {}
                return std::min<uint64_t>(Budget, (16u << 20) + 8 * N);
            };
            auto Work = [&] {
                for (size_t K; (K = Next.fetch_add(1)) < Jobs.size();)
                {
                    const json &J = Jobs[K];
                    const uint64_t W = Weight(J);
                    uint64_t Took = 0;
                    {
                        std::unique_lock<std::mutex> L(Mu);
                        Cv.wait(L, [&] { return Turn == K && (Free >= W || Running == 0); });
                        Took = std::min(Free, W); Free -= Took; ++Running; ++Turn; Cv.notify_all();
                    }
                    const double S0 = Now();
                    json R;
                    try
                    {
                        const std::string Op = J.value("op", std::string("code"));
                        if (Op == "code") R = BatchCode(J);
                        else if (Op == "list") R = BatchList(J);
                        else throw std::runtime_error("no op '" + Op + "' (code or list)");
                        R["ok"] = true;
                    }
                    catch (const std::exception &E) { R = json{{"ok", false}, {"error", std::string(E.what()).substr(0, 600)}}; }
                    R["job"] = K; R["seconds"] = Now() - S0;
                    (R["ok"].get<bool>() ? Ok : Failed)++;
                    if (R.contains("checked") && !R["checked"].get<bool>()) ++Unchecked;
                    const std::string Line = R.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
                    std::lock_guard<std::mutex> L(Mu);
                    std::fwrite(Line.data(), 1, Line.size(), O); std::fflush(O);   // (each result kept should the process die)
                    Free += Took; --Running; Cv.notify_all();
                }
            };
            std::vector<std::thread> Ts;
            for (size_t I = 0; I < std::min(T, std::max<size_t>(1, Jobs.size())); ++I) Ts.emplace_back(Work);
            for (auto &X : Ts) X.join();
            const bool Written = std::fclose(O) == 0;
            if (!Written) throw std::runtime_error("cannot write " + Command::Str(A, "out"));
            return json{{"jobs", Jobs.size()}, {"ok", Ok.load()}, {"failed", Failed.load()}, {"not_checked", Unchecked.load()},
                        {"threads", Ts.size()}, {"mem_mb", Budget >> 20}, {"seconds", Now() - T0}};
        }, {} });

    Command::Register({
        "cids warm","work out the CID cache of every package folder under a library root, ahead of the launches that read it",
        "A launch reads the cache of the folders it mounts and works out what is missing on the spot (every storage file "
        "hashed once). This does it beforehand, folder by folder: the first launch of a package then mounts at once. Folders "
        "already current cost a stat per file. Default root: <data root>/LIBRARY. --gen10-only: only folders holding a gen 10 node.",
        { AsPath(Command::OptPos("root", "a library root (its packages two levels down: <library>/<package>)")), Flag("gen10-only", "only folders with a gen 10 node") },
        { "cids warm", "cids warm /srv/staged/LIBRARY --gen10-only" },
        { "CidCache::Folder" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            const fs::path Root = A.contains("root") ? fs::path(Command::Str(A, "root")) : AppPaths::DataRoot() / "LIBRARY";
            const double T0 = Now();
            size_t Folders = 0, Produced = 0, Unchecked = 0; json Errors = json::array();
            std::error_code Ec;
            for (const auto &Lib : fs::directory_iterator(Root, Ec))
            {
                std::error_code E2;
                if (!Lib.is_directory(E2)) continue;
                for (const auto &Pkg : fs::directory_iterator(Lib.path(), E2))
                {
                    std::error_code E3;
                    if (!Pkg.is_directory(E3) || Pkg.path().filename().string().rfind('.', 0) == 0) continue;
                    if (Command::Bool(A, "gen10-only", false))
                    {
                        bool Any = false;
                        for (const auto &F : fs::directory_iterator(Pkg.path(), E3))
                            if (F.path().extension() == ".json") { std::ifstream In(F.path(), std::ios::binary); const json J = json::parse(In, nullptr, false); if (Node10::Is(J)) { Any = true; break; } }
                        if (!Any) continue;
                    }
                    std::string Err;
                    const auto P = CidCache::Folder(Pkg.path(), AppPaths::DataRoot() / "CACHE" / "cids", &Err);
                    ++Folders; Produced += P.size();
                    for (const auto &X : P) Unchecked += X.State == 0;
                    if (!Err.empty()) Errors.push_back({ {"folder", Pkg.path().string()}, {"error", Err} });
                }
            }
            if (Ec) throw Command::BadArgs("cannot read " + Root.string());
            return json{{"folders", Folders}, {"produced", Produced}, {"unchecked", Unchecked}, {"errors", Errors}, {"seconds", Now() - T0}};
        }, {} });

    Command::Register({
        "cids recipes", "the recipes a mount spec's listings of files by CID read, made from their packages' storage",
        "What a launch does before it mounts: every \"cids\" layer of the spec (a launch's vidyagodfs.spec.json, or `launch "
        "plan`'s) gets the launch's recipes file, chosen from the CID caches of the folders of its nodes' files. Reports "
        "what nothing makes. --read: make every listed file from its recipes and check it against its CID (slow: every "
        "byte). --out: write the spec reading the recipes. --progress: how far it has come, as JSON lines on stderr (phases "
        "index, gather, check, write, and read with --read; the result on stdout as without it).",
        { AsPath(Pos("spec", "a vidyagodfs mount spec (JSON)")), Flag("read", "make every file and check its CID"),
          AsPath(Opt("out", "write the spec with its recipes here")),
          Flag("progress", "progress as JSON lines on stderr ({\"vgprogress\":1,…}, a last one with \"final\":true)") },
        { "cids recipes /tmp/vg/vidyagodfs.spec.json", "cids recipes spec.json --read", "cids recipes spec.json --progress --json" },
        { "CidCache::UseRecipes", "CidCache::Recipes", "cidstore::ParseRecipe", "cidstore::Store::Store", "cidstore::Store::get",
          "cidstore::Store::recipes", "vgdelta::ScratchDir", "Progress::Phase", "Progress::AddTotal", "Progress::Add",
          "Progress::Finish", "Progress::Nest", "vgdelta::IsPlugin" }, Needs::Config, false,
        [](Command::Context &, const json &A) {
            json Spec = json::parse(ReadText(Command::Str(A, "spec")), nullptr, false);
            if (!Spec.is_object()) throw Command::BadArgs(Command::Str(A, "spec") + " is not a mount spec");
            const bool Read = Command::Bool(A, "read", false);
            std::optional<Progress> Pr;
            if (Command::Bool(A, "progress", false))
                Pr.emplace("cids recipes", Read ? std::vector<std::string>{ "index", "gather", "check", "write", "read" }
                                                : std::vector<std::string>{ "index", "gather", "check", "write" });
            const double T0 = Now();
            const size_t Missing = CidCache::UseRecipes(Spec, AppPaths::DataRoot() / "CACHE", Pr ? &*Pr : nullptr);
            json Out = { {"missing", Missing}, {"seconds", Now() - T0} };
            std::string Recipes;
            for (const auto &L : Spec.value("layers", json::array())) if (L.value("type", std::string()) == "cids") { Recipes = L.value("source", std::string()); break; }
            Out["recipes"] = Recipes;
            if (Read && !Recipes.empty())
            {
                const nlohmann::json R = nlohmann::json::parse(ReadText(Recipes), nullptr, false);
                std::map<std::string, cidstore::Recipe> Rs;
                for (const auto &[C, X] : R.items()) { cidstore::Recipe Y; std::string E; if (!cidstore::ParseRecipe(X, Y, E)) throw std::runtime_error("the recipe of " + C + ": " + E); Rs.emplace(C, std::move(Y)); }
                cidstore::Store St(std::move(Rs));
                size_t Ok = 0, Bad = 0; json First = json::array();
                //(the size a listing gives: [name, size, cid])
                const auto SizeOf = [](const json &F) -> int64_t { return F[1].is_number_unsigned() ? static_cast<int64_t>(F[1].get<uint64_t>()) : 0; };
                if (Pr)
                {
                    int64_t N = 0, B = 0;
                    for (const auto &L : Spec.value("layers", json::array()))
                        for (const auto &F : L.value("files", json::array())) if (F.is_array() && F.size() >= 3) { ++N; B += SizeOf(F); }
                    Pr->Phase("read", N, B);
                }
                for (const auto &L : Spec.value("layers", json::array()))
                    for (const auto &F : L.value("files", json::array()))
                    {
                        if (!F.is_array() || F.size() < 3) continue;
                        const std::string C = F[2].get<std::string>();
                        if (Pr) Pr->Add(0, 0, F[0].is_string() ? F[0].get<std::string>() : C);
                        std::string E;
                        auto S = St.get(C, E);
                        uint64_t At = 0;
                        const std::string Got = S ? Cid::OfContent([&](char *B, size_t N) -> size_t { const ssize_t K = S->pread(B, N, At); if (K <= 0) return 0; At += (uint64_t)K; return (size_t)K; }) : std::string();
                        if (Got == C) ++Ok;
                        else { ++Bad; if (First.size() < 20) First.push_back({ {"file", F[0]}, {"cid", C}, {"why", S ? "made other bytes (" + Got + ")" : E} }); }
                        if (Pr) Pr->Add(1, SizeOf(F));
                    }
                Out["read"] = { {"identical", Ok}, {"wrong", Bad}, {"first", First}, {"recipes", St.recipes()} };
            }
            if (A.contains("out")) { std::ofstream O(Command::Str(A, "out"), std::ios::binary); O << Spec.dump(2); }
            if (Pr) Pr->Finish();
            return Out;
        }, {} });
}
