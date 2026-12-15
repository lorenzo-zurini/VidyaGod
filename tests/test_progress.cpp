// Progress — a long command's --progress lines on stderr: their exact format, how often they come, the last one; and
// `cids recipes`' work (CidCache::UseRecipes) told through them without changing what it does.

#include <cstring>
#include "vgtest.h"
#include "progress.h"
#include "cidcache.h"
#include "cid.h"
#include "treelayer.h"   // VidyaGodFS: vgtree::SeekableZstd

#include <algorithm>
#include <filesystem>
#include <map>
#include <mutex>
#include <fstream>
#include <thread>
#include <zip.h>

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

struct Lines
{
    std::vector<std::string> All;
    Progress::Sink Sink() { return [this](const std::string &L) { All.push_back(L); }; }
    json At(size_t I) const { return json::parse(All.at(I)); }
    json Last() const { return json::parse(All.back()); }
};

//every line one JSON object, ending in its newline, with the keys in this order (and "final" only on the last one)
bool WellFormed(const std::vector<std::string> &All)
{
    static const std::vector<std::string> Keys = { "vgprogress", "cmd", "phase", "phase_n", "phase_total", "done", "total",
                                                   "bytes_done", "bytes_total", "current", "t" };
    for (size_t I = 0; I < All.size(); ++I)
    {
        const std::string &L = All[I];
        if (L.empty() || L.back() != '\n' || std::count(L.begin(), L.end(), '\n') != 1) return false;
        const json J = json::parse(L, nullptr, false);
        if (!J.is_object()) return false;
        std::vector<std::string> Got;
        for (const auto &[K, V] : J.items()) Got.push_back(K);
        std::vector<std::string> Want = Keys;
        if (I + 1 == All.size() && J.contains("final")) Want.push_back("final");
        if (Got != Want || J["vgprogress"] != 1) return false;
    }
    return true;
}

fs::path Fresh(const char *Tag)
{
    fs::path D = fs::temp_directory_path() / (std::string("vg_progress_") + Tag);
    fs::remove_all(D);
    fs::create_directories(D);
    return D;
}

std::string CidOf(const std::string &B)
{
    size_t At = 0;
    return Cid::OfContent([&](char *O, size_t N) { const size_t K = std::min(N, B.size() - At); std::memcpy(O, B.data() + At, K); At += K; return K; });
}

void Put(const fs::path &P, const std::string &B) { std::error_code Ec; fs::create_directories(P.parent_path(), Ec); std::ofstream(P, std::ios::binary) << B; }

void StoreZip(const fs::path &P, const std::vector<std::pair<std::string, std::string>> &Members)
{
    int E = 0;
    zip_t *Z = zip_open(P.string().c_str(), ZIP_CREATE | ZIP_TRUNCATE, &E);
    for (const auto &[N, B] : Members)
    {
        zip_source_t *S = zip_source_buffer(Z, B.data(), B.size(), 0);
        const zip_int64_t I = zip_file_add(Z, N.c_str(), S, ZIP_FL_OVERWRITE);
        zip_set_file_compression(Z, static_cast<zip_uint64_t>(I), ZIP_CM_STORE, 0);
    }
    zip_close(Z);
}

} // namespace

//The start line is written when the work starts, in the exact format a script parses (keys in order, -1 for what is not
//known, seconds to the millisecond, never in the locale's decimal comma); the last one carries "final":true, once, and
//nothing comes after it. Teeth: start without a line; drop a key or reorder them; let a second Finish (or the
//destructor) write again; write t as the locale would.
TEST(progress_lines_have_the_exact_format_a_start_line_and_one_final_line)
{
    Lines Ls;
    double T = 100.0;
    {
        Progress P("cids recipes", { "index", "gather", "check", "write" }, Ls.Sink(), [&] { return T; }, 0.3);
        CHECK_EQ(Ls.All.size(), size_t(1));
        CHECK_EQ(Ls.All.at(0), std::string("{\"vgprogress\":1,\"cmd\":\"cids recipes\",\"phase\":\"index\",\"phase_n\":1,\"phase_total\":4,"
                                           "\"done\":0,\"total\":-1,\"bytes_done\":0,\"bytes_total\":-1,\"current\":\"\",\"t\":0.000}\n"));
        T = 102.5;
        P.Phase("check", 10, 2048);
        CHECK_EQ(Ls.Last()["phase_n"], json(3));
        CHECK_EQ(Ls.Last()["total"], json(10));
        CHECK_EQ(Ls.Last()["bytes_total"], json(2048));
        CHECK(Ls.All.back().find("\"t\":2.500}") != std::string::npos);
        T = 103.0;
        P.Add(4, 512, "bafkreiabc");
        P.Finish();
        P.Finish();
        P.Add(1, 1, "after");
        P.Phase("write");
    }
    CHECK_EQ(Ls.All.size(), size_t(4));
    CHECK(WellFormed(Ls.All));
    const json F = Ls.Last();
    CHECK(F.value("final", false));
    CHECK_EQ(F["done"], json(4));
    CHECK_EQ(F["bytes_done"], json(512));
    CHECK_EQ(F["current"], json("bafkreiabc"));
    CHECK_EQ(F["phase"], json("check"));
    for (size_t I = 0; I + 1 < Ls.All.size(); ++I) CHECK(!Ls.At(I).contains("final"));
}

//Between phase changes a line comes at most once per interval, however many items are added (only the clock is read);
//a phase change always writes one, starting the new phase's counts at 0 (the same phase again keeps them), after the
//phase before's last counts when they moved since its last line. Teeth: write a line per Add; skip the line at a phase
//change; carry the counts into the next phase; leave the phase before short of its last counts or totals, or write
//them twice.
TEST(progress_lines_are_rate_limited_but_every_phase_change_is_written)
{
    Lines Ls;
    double T = 0;
    Progress P("x", { "a", "b" }, Ls.Sink(), [&] { return T; }, 0.3);
    for (int I = 0; I < 1000; ++I) { T = 0.0001 * I; P.Add(1, 10, "f"); }    // all within 0.1 s
    CHECK_EQ(Ls.All.size(), size_t(1));
    T = 0.31; P.Add(1, 10);
    CHECK_EQ(Ls.All.size(), size_t(2));
    CHECK_EQ(Ls.Last()["done"], json(1001));
    CHECK_EQ(Ls.Last()["bytes_done"], json(10010));
    CHECK_EQ(Ls.Last()["current"], json("f"));                                // (an Add without one keeps the last)
    T = 0.40; P.Add(1);
    CHECK_EQ(Ls.All.size(), size_t(2));
    T = 0.41; P.Phase("a", 5000, -1);                                       // the same phase: its total became known
    CHECK_EQ(Ls.All.size(), size_t(3));
    CHECK_EQ(Ls.Last()["done"], json(1002));
    CHECK_EQ(Ls.Last()["total"], json(5000));
    T = 0.42; P.Phase("b");
    CHECK_EQ(Ls.All.size(), size_t(4));
    CHECK_EQ(Ls.Last()["phase"], json("b"));
    CHECK_EQ(Ls.Last()["phase_n"], json(2));
    CHECK_EQ(Ls.Last()["done"], json(0));
    CHECK_EQ(Ls.Last()["bytes_done"], json(0));
    CHECK_EQ(Ls.Last()["total"], json(-1));
    T = 0.80; P.Add(2, 0, "g");
    CHECK_EQ(Ls.All.size(), size_t(5));
    T = 0.85; P.Add(3);
    CHECK_EQ(Ls.All.size(), size_t(5));
    T = 0.86; P.Phase("a");
    CHECK_EQ(Ls.All.size(), size_t(7));
    CHECK_EQ(Ls.At(5)["phase"], json("b"));
    CHECK_EQ(Ls.At(5)["done"], json(5));
    CHECK_EQ(Ls.At(6)["phase"], json("a"));
    CHECK_EQ(Ls.At(6)["done"], json(0));
    T = 0.87; P.Phase("b");                                                 // (nothing moved in a: no line for it)
    CHECK_EQ(Ls.All.size(), size_t(8));
    T = 0.88; P.Phase("b", 10, -1);
    P.AddTotal(-4);                                                         // (a total that settled lower: written before the next phase)
    T = 0.89; P.Phase("a");
    CHECK_EQ(Ls.All.size(), size_t(11));
    CHECK_EQ(Ls.At(9)["phase"], json("b"));
    CHECK_EQ(Ls.At(9)["total"], json(6));
    CHECK(WellFormed(Ls.All));
}

//Nested work (a package's recipes inside validate's completeness) changes neither the caller's phase nor its totals,
//and adds its bytes but not its items; totals not known stay so when more is found. A path that is not UTF-8 is written
//replaced, never thrown. Teeth: let a nested Phase through; count nested items; make -1 grow.
TEST(progress_nested_work_adds_bytes_only_and_odd_paths_never_throw)
{
    Lines Ls;
    double T = 0;
    Progress P("catalog validate", { "index", "nodes", "completeness" }, Ls.Sink(), [&] { return T; }, 0);
    P.Phase("completeness", 3);
    P.Nest(true);
    P.Phase("check", 99, 99);
    P.AddTotal(5, 5);
    P.Add(7, 4096, std::string("pkg/\xff\xfe.bin"));
    P.Nest(false);
    P.Add(1, 0, "Pkg");
    P.AddTotal(2, 100);
    P.Finish();
    CHECK(WellFormed(Ls.All));
    const json F = Ls.Last();
    CHECK_EQ(F["phase"], json("completeness"));
    CHECK_EQ(F["total"], json(5));
    CHECK_EQ(F["bytes_total"], json(-1));
    CHECK_EQ(F["done"], json(1));
    CHECK_EQ(F["bytes_done"], json(4096));
    bool Odd = false;
    for (const auto &L : Ls.All) Odd = Odd || L.find("pkg/") != std::string::npos;
    CHECK(Odd);
}

//Workers add at once (validate checks nodes on every core): every item counted, every line whole. Teeth: drop the lock.
TEST(progress_counts_every_item_added_from_many_threads)
{
    std::mutex M;
    std::vector<std::string> All;
    {
        Progress P("x", { "a" }, [&](const std::string &L) { std::lock_guard<std::mutex> G(M); All.push_back(L); }, {}, 0);
        std::vector<std::thread> Ts;
        for (int K = 0; K < 4; ++K) Ts.emplace_back([&P] { for (int I = 0; I < 20000; ++I) P.Add(1, 2, "f"); });
        for (auto &X : Ts) X.join();
    }
    CHECK(WellFormed(All));
    const json F = json::parse(All.back());
    CHECK_EQ(F["done"], json(80000));
    CHECK_EQ(F["bytes_done"], json(160000));
}

//`cids recipes --progress`: UseRecipes tells its phases (index over every file of the folders with their sizes, gather,
//check over the recipes it checks by making their bytes, write over the recipes it writes) and does exactly what it does
//without them (the same missing count, the same recipes file). Teeth: count a file twice or not at all; leave a check
//uncounted; tell write a count other than the recipes written.
TEST(progress_cids_recipes_tells_its_phases_and_changes_nothing)
{
    const fs::path D = Fresh("pkg"), C1 = Fresh("cache1"), C2 = Fresh("cache2");
    const std::string A = "a file a tree line makes", Plain = "a plain file";
    std::string Err;
    const std::string ZA = vgtree::SeekableZstd(reinterpret_cast<const uint8_t *>(A.data()), A.size(), Err);
    StoreZip(D / "s.vgtz", { {"TREE.txt", "VGTREE 2\nnew\ta.dat\t" + std::to_string(A.size()) + "\t" + CidOf(A) + "\tadd/a.zst\n"}, {"add/a.zst", ZA} });
    Put(D / "p.bin", Plain);
    const int64_t Bytes = static_cast<int64_t>(fs::file_size(D / "s.vgtz") + fs::file_size(D / "p.bin"));
    json Sj = { {"layers", json::array({ { {"type", "cids"}, {"folders", json::array({ D.string() })}, {"files", json::array({
        json::array({ "a.dat", A.size(), CidOf(A) }), json::array({ "p.bin", Plain.size(), CidOf(Plain) }), json::array({ "lost", 4, "bafkreinothingmakesthis" }) })} } })} };
    json Plainly = Sj;
    const size_t Without = CidCache::UseRecipes(Plainly, C1);
    Lines Ls;
    size_t With = 0;
    {
        Progress P("cids recipes", { "index", "gather", "check", "write" }, Ls.Sink(), {}, 0);
        With = CidCache::UseRecipes(Sj, C2, &P);
        P.Finish();
    }
    CHECK_EQ(With, Without);
    CHECK_EQ(With, size_t(1));
    CHECK_EQ(fs::path(Sj["layers"][0]["source"].get<std::string>()).filename(), fs::path(Plainly["layers"][0]["source"].get<std::string>()).filename());
    CHECK(WellFormed(Ls.All));
    std::map<std::string, json> LastOf;                                      // each phase's last line
    std::vector<std::string> Order;
    for (size_t I = 0; I < Ls.All.size(); ++I)
    {
        const json J = Ls.At(I);
        const std::string Ph = J["phase"].get<std::string>();
        if (Order.empty() || Order.back() != Ph) Order.push_back(Ph);
        LastOf[Ph] = J;
    }
    CHECK(Order == std::vector<std::string>({ "index", "gather", "check", "write" }));
    CHECK_EQ(Ls.At(0)["done"], json(0));
    CHECK_EQ(LastOf["index"]["done"], json(2));
    CHECK_EQ(LastOf["index"]["total"], json(2));
    CHECK_EQ(LastOf["index"]["bytes_done"], json(Bytes));
    CHECK_EQ(LastOf["index"]["bytes_total"], json(Bytes));
    CHECK_EQ(LastOf["check"]["done"], json(1));                              // a.dat's line, made and hashed
    CHECK_EQ(LastOf["check"]["total"], json(1));
    CHECK_EQ(LastOf["check"]["bytes_done"], json(static_cast<int64_t>(A.size())));
    CHECK_EQ(LastOf["write"]["done"], json(2));                              // a.dat and p.bin
    CHECK_EQ(LastOf["write"]["total"], json(2));
    CHECK(LastOf["write"]["bytes_done"].get<int64_t>() == static_cast<int64_t>(fs::file_size(Sj["layers"][0]["source"].get<std::string>())) - 2);   // (all but its braces)
    CHECK(Ls.Last().value("final", false));
    //a spec with no listing by CID: the start line and the last one, nothing else to do
    Lines E;
    {
        json Empty = { {"layers", json::array()} };
        Progress P("cids recipes", { "index", "gather", "check", "write" }, E.Sink(), {}, 0);
        CHECK_EQ(CidCache::UseRecipes(Empty, C2, &P), size_t(0));
        P.Finish();
    }
    CHECK_EQ(E.All.size(), size_t(2));
    CHECK(WellFormed(E.All));
    CHECK(E.Last().value("final", false));
    fs::remove_all(D); fs::remove_all(C1); fs::remove_all(C2);
}
