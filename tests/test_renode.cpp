// Build::Renode: a package of the final format as it was written before 31 December 2026 (files as full paths, the
// members of a container only in the record, each with its size and CID) written as the builder writes it now, with
// nothing decoded. Held to the builder itself: a package the builder writes is taken back to the old form here, and
// Renode must give the builder's own files again, byte for byte.

#include <cstring>
#include "vgtest.h"
#include "cid.h"
#include "commit.h"
#include "d3proof.h"
#include "delta3.h"
#include "node10.h"
#include "plan.h"
#include "resolve.h"
#include "store.h"
#include "unit.h"

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <zip.h>
#include <zstd.h>

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {

fs::path Fresh(const char *Tag)
{
    fs::path D = fs::temp_directory_path() / (std::string("vg_renode_") + Tag);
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

std::string Slurp(const fs::path &P) { std::ifstream In(P, std::ios::binary); return std::string((std::istreambuf_iterator<char>(In)), {}); }

void StoreZip(const fs::path &P, const std::vector<std::pair<std::string, std::string>> &Members)
{
    std::error_code Ec;
    fs::create_directories(P.parent_path(), Ec);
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

// A node and its delta as the builder writes them now, taken back to the form of before: the node its flat lists with
// no member, the record each member's line with its size and CID again, every name of a node the old node's.
// NewToOld: the nodes taken back so far. Mangle: a change to the record's text before it is written (a fault to try).
bool TakeBack(const fs::path &New, const fs::path &Old, const fs::path &Work, const std::string &Stem, std::map<std::string, std::string> &NewToOld,
              const std::function<void(std::string &)> &Mangle = nullptr)
{
    const std::string Bytes = Slurp(New / (Stem + ".json"));
    std::string Err;
    std::map<std::string, std::pair<uint64_t, std::string>> Members;
    json Flat;
    if (!Node10::ReadFlat(Bytes, Flat, [&](const std::string &A, bool Gone, uint64_t Size, const std::string &C) { if (!Gone) Members[A] = { Size, C }; return true; }, Err)) return false;
    Flat = Build::PointNode(Flat, NewToOld);
    const std::string OldBytes = Flat.dump();
    Put(Old / (Stem + ".json"), OldBytes);
    NewToOld[CidOf(Bytes)] = CidOf(OldBytes);
    if (!Build::ReadDeltaRecord((New / (Stem + ".vgtz")).string(), (Work / "new.txt").string(), &Err)) return false;
    std::istringstream In(Slurp(Work / "new.txt"));
    std::string Text, L;
    bool Head = true;
    while (std::getline(In, L))
    {
        if (Head)
        {
            if (L.empty()) Head = false;
            else if (L.rfind("node\t", 0) == 0) L = "node\t" + NewToOld[L.substr(5)];
            else if (L.rfind("base\tnode\t", 0) == 0) L = "base\tnode\t" + NewToOld[L.substr(10)];
        }
        else if (const size_t T = L.find('\t'); T != std::string::npos && L.compare(T + 1, 1, "=") == 0 && (T + 2 == L.size() || L[T + 2] == '\t') && Node10::IsMemberAddress(L.substr(0, T)))
        {
            const auto M = Members.find(L.substr(0, T));
            if (M == Members.end()) return false;
            L = L.substr(0, T) + "\t" + std::to_string(M->second.first) + "\t" + M->second.second + L.substr(T);
        }
        Text += L + "\n";
    }
    if (Mangle) Mangle(Text);
    Put(Work / "old.txt", Text);
    return Build::RewriteDelta((Old / (Stem + ".vgtz")).string(), (Work / "old.txt").string(), (New / (Stem + ".vgtz")).string(), &Err);
}

} // namespace

//Two versions the builder writes (a zip of members; then one member changed, one gone, a file added) are taken back to
//the old form and written anew: the builder's own files, byte for byte, and proven. Teeth: leave a member's size or
//CID in the record, lose a member that is gone, list one under a container that went with it, keep the old node's CID
//in a record's head or in a TAKE, recompress the new bytes, or write a node in another order than the builder's; let by
//a delta beside no node, a delta whose new bytes are not the ones its header counted, a delta holding a third member
//(written anew it would lose it), or a record whose frame is cut short.
TEST(a_package_written_before_members_were_in_nodes_is_written_as_the_builder_writes_it_now)
{
    const fs::path D = Fresh("new"), Old = Fresh("old"), Out = Fresh("out"), W = Fresh("work");
    std::string Err;
    {
        auto Store = Build::Table::Open((W / "store").string());
        const std::string A = std::string(5000, 'a') + "A", B = std::string(40000, 'b') + "B", C = std::string(3000, 'c') + "C";
        StoreZip(W / "v0" / "data" / "disc.zip", { {"pc/a.txt", A}, {"pc/sub/b.bin", B}, {"pc/gone.txt", C}, {"other/c.txt", C + "2"} });
        StoreZip(W / "v0" / "old.zip", { {"x.txt", A + "x"}, {"y.txt", B + "y"} });
        Put(W / "v0" / "readme.txt", "beside the zips");
        StoreZip(W / "v1" / "data" / "disc.zip", { {"pc/a.txt", A + " changed"}, {"pc/sub/b.bin", B}, {"other/c.txt", C + "2"} });   // a.txt changed, gone.txt gone
        Put(W / "v1" / "readme.txt", "beside the zips");                                                                             // old.zip gone, with its members
        Put(W / "v1" / "added.txt", "a file of the second version");
        Build::CommitOptions O; O.CacheDir = (W / "cache").string(); O.FlatCache = (W / "flat").string();
        Build::CommitResult R0, R1;
        CHECK(Build::CommitFolder((W / "v0").string(), D.string(), "v0", Store.get(), &R0, &Err, O));
        O.Parent = R0.Node;
        CHECK(Build::CommitFolder((W / "v1").string(), D.string(), "v1", Store.get(), &R1, &Err, O));
        CHECK(Err.empty());
    }
    //what the builder wrote: members in the nodes (v1: the one changed, and the one gone as null; none of old.zip's,
    //which went with its file), none of their sizes in the records
    size_t Listed = 0, Null = 0;
    std::string V1Members;
    CHECK(Node10::Read(Slurp(D / "v1.json"), nullptr, [&](const std::string &A, bool Gone, uint64_t, const std::string &) { V1Members += A + (Gone ? " gone\n" : "\n"); ++(Gone ? Null : Listed); return true; }, Err));
    CHECK_EQ(V1Members, std::string("data/disc.zip#ZIP:pc/a.txt\ndata/disc.zip#ZIP:pc/gone.txt gone\n"));
    std::map<std::string, std::string> NewToOld;
    CHECK(TakeBack(D, Old, W, "v0", NewToOld));
    CHECK(TakeBack(D, Old, W, "v1", NewToOld));
    CHECK(Slurp(Old / "v0.json").find("#ZIP") == std::string::npos);                               // (the old node: no member)
    CHECK(Slurp(Old / "v0.json").find("\"data/disc.zip\":[") != std::string::npos);                // (and full paths)
    std::map<std::string, std::string> Renamed;
    Build::RenodeResult Res;
    CHECK(Build::Renode(Old.string(), Out.string(), &Renamed, &Res, &Err));
    CHECK_EQ(Err, std::string());
    for (const char *F : { "v0.json", "v0.vgtz", "v1.json", "v1.vgtz" }) CHECK(!Slurp(D / F).empty() && Slurp(Out / F) == Slurp(D / F));
    size_t Files = 0;
    for (const auto &X : fs::directory_iterator(Out)) { (void)X; ++Files; }
    CHECK_EQ(Files, size_t(4));                                                                     // (and nothing of its work left)
    CHECK_EQ(Res.Nodes, size_t(2));
    CHECK_EQ(Res.Members, uint64_t(6 + 2));                                                         // v0's six; v1's one changed, one gone
    CHECK_EQ(Renamed.size(), size_t(2));
    for (const auto &[NewCid, OldCid] : NewToOld) CHECK(Renamed.count(OldCid) && Renamed[OldCid] == NewCid && OldCid != NewCid);
    //proven, from its folder alone
    {
        Build::D3::Prover Pr;
        Build::D3::Prover::Result Rr;
        Pr.Deep = true;
        CHECK(Pr.Node((Out / "v1.json").string(), &Rr, Err));
        CHECK_EQ(Err, std::string());
    }
    //refused: a folder that is not empty; a file that is neither node nor delta; a member's name with a percent sign
    CHECK(!Build::Renode(Old.string(), Out.string(), &Renamed, &Res, &Err));
    Put(Old / "cover.jpg", "a picture");
    const fs::path Out2 = Fresh("out2");
    CHECK(!Build::Renode(Old.string(), Out2.string(), &Renamed, &Res, &Err));
    CHECK(Err.find("cover.jpg") != std::string::npos);
    fs::remove(Old / "cover.jpg");
    //a member's name with a percent sign: a '%' stood as itself then and is "%25" now, in the record and in the node
    const fs::path Old3 = Fresh("old3"), Out3 = Fresh("out3");
    std::map<std::string, std::string> N3;
    CHECK(TakeBack(D, Old3, W, "v0", N3, [](std::string &T) { for (size_t At = 0; (At = T.find("pc/sub/b.bin", At)) != std::string::npos; At += 13) T.replace(At, 12, "pc/sub/b%.bin"); }));
    CHECK(TakeBack(D, Old3, W, "v1", N3));
    std::map<std::string, std::string> R3;
    CHECK(Build::Renode(Old3.string(), Out3.string(), &R3, &Res, &Err));
    CHECK_EQ(Err, std::string());
    std::string M3;
    CHECK(Node10::Read(Slurp(Out3 / "v0.json"), nullptr, [&](const std::string &A, bool, uint64_t, const std::string &) { M3 += A + "\n"; return true; }, Err));
    CHECK(M3.find("data/disc.zip#ZIP:pc/sub/b%25.bin\n") != std::string::npos && M3.find("b%.bin") == std::string::npos);
    CHECK(Build::ReadDeltaRecord((Out3 / "v0.vgtz").string(), (W / "r3.txt").string(), &Err));
    CHECK(Slurp(W / "r3.txt").find("\ndata/disc.zip#ZIP:pc/sub/b%25.bin\t=\t") != std::string::npos && Slurp(W / "r3.txt").find("b%.bin") == std::string::npos);
    //where the new spelling puts two lines the other way round (an escaped '#' beside a '%' after the same letters: "q#"
    //sorted after "q%1" then, and "q%23" sorts before "q%251" now), they are written in their new order
    const fs::path Old4 = Fresh("old4"), Out4 = Fresh("out4");
    std::map<std::string, std::string> N4, R4;
    CHECK(TakeBack(D, Old4, W, "v0", N4, [](std::string &T) {
        for (size_t At = 0; (At = T.find("pc/a.txt", At)) != std::string::npos; At += 7) T.replace(At, 8, "pc/q%23");
        for (size_t At = 0; (At = T.find("pc/gone.txt", At)) != std::string::npos; At += 6) T.replace(At, 11, "pc/q%1"); }));
    CHECK(TakeBack(D, Old4, W, "v1", N4));
    CHECK(Build::Renode(Old4.string(), Out4.string(), &R4, &Res, &Err));
    CHECK_EQ(Err, std::string());
    std::string M4;
    CHECK(Node10::Read(Slurp(Out4 / "v0.json"), nullptr, [&](const std::string &A, bool, uint64_t, const std::string &) { if (A.find("pc/q") != std::string::npos) M4 += A + "\n"; return true; }, Err));
    CHECK_EQ(M4, std::string("data/disc.zip#ZIP:pc/q%23\ndata/disc.zip#ZIP:pc/q%251\n"));
    CHECK(Build::ReadDeltaRecord((Out4 / "v0.vgtz").string(), (W / "r4.txt").string(), &Err));
    {
        const std::string R4t = Slurp(W / "r4.txt");
        const size_t A1 = R4t.find("\ndata/disc.zip#ZIP:pc/q%23\t=\t"), A2 = R4t.find("\ndata/disc.zip#ZIP:pc/q%251\t=\t");
        CHECK(A1 != std::string::npos && A2 != std::string::npos && A1 < A2);
    }
    for (const fs::path &P : { Old4, Out4 }) fs::remove_all(P);
    //refused too: a delta beside no node; a delta whose new bytes are not the ones its own header counted
    const fs::path Old5 = Fresh("old5"), Out5 = Fresh("out5"), Out6 = Fresh("out6");
    {
        fs::copy(Old, Old5, fs::copy_options::recursive);
        fs::copy_file(Old5 / "v0.vgtz", Old5 / "orphan.vgtz");
        std::map<std::string, std::string> R5;
        CHECK(!Build::Renode(Old5.string(), Out5.string(), &R5, &Res, &Err));
        CHECK(Err.find("orphan.vgtz") != std::string::npos && Err.find("beside no node") != std::string::npos);
        fs::remove(Old5 / "orphan.vgtz");
        //(the new bytes are the delta's last member: their last byte lies just before the directory, whose place the
        //zip's end record says)
        std::string Z = Slurp(Old5 / "v0.vgtz");
        const size_t End = Z.rfind(std::string("PK\x05\x06", 4));
        CHECK(End != std::string::npos && End + 22 <= Z.size());
        if (End != std::string::npos && End + 22 <= Z.size())
        {
            size_t Dir = 0;
            for (int I = 3; I >= 0; --I) Dir = (Dir << 8) | static_cast<unsigned char>(Z[End + 16 + static_cast<size_t>(I)]);
            CHECK(Dir > 0 && Dir < End && Z.compare(Dir, 4, std::string("PK\x01\x02", 4)) == 0);
            Z[Dir - 1] = static_cast<char>(Z[Dir - 1] ^ 0x01);
            Put(Old5 / "v0.vgtz", Z);
            R5.clear();
            CHECK(!Build::Renode(Old5.string(), Out6.string(), &R5, &Res, &Err));
            CHECK(Err.find("v0.vgtz") != std::string::npos && Err.find("damaged") != std::string::npos);
            CHECK(!fs::exists(Out6 / "v0.vgtz") && !fs::exists(Out6 / "v0.json"));
        }
    }
    //the delta's own reading and writing, held alone on a small delta: a record that is one whole frame reads, and the
    //delta written anew holds it and its new bytes; a record whose frame is cut short does not read; a delta holding
    //anything beside its record and its new bytes is not written anew
    {
        const fs::path A = W / "alone";
        const std::string Text = "VGDELTA 3\nnode\tbafkreinode\n\nf\t=\tnew\t0..4\n", New = "four";
        std::string Frame(ZSTD_compressBound(Text.size()), '\0');
        Frame.resize(ZSTD_compress(Frame.data(), Frame.size(), Text.data(), Text.size(), 3));
        StoreZip(A / "whole.vgtz", { {delta3::kRecord, Frame}, {delta3::kNew, New} });
        CHECK(Build::ReadDeltaRecord((A / "whole.vgtz").string(), (A / "whole.txt").string(), &Err));
        CHECK_EQ(Slurp(A / "whole.txt"), Text);
        CHECK(Build::RewriteDelta((A / "again.vgtz").string(), (A / "whole.txt").string(), (A / "whole.vgtz").string(), &Err));
        CHECK(Build::ReadDeltaRecord((A / "again.vgtz").string(), (A / "again.txt").string(), &Err) && Slurp(A / "again.txt") == Text);
        CHECK(Slurp(A / "again.vgtz").find(New) != std::string::npos);
        StoreZip(A / "cut.vgtz", { {delta3::kRecord, Frame.substr(0, Frame.size() - 3)}, {delta3::kNew, New} });
        CHECK(!Build::ReadDeltaRecord((A / "cut.vgtz").string(), (A / "cut.txt").string(), &Err));
        CHECK(Err.find("does not decompress") != std::string::npos);
        StoreZip(A / "third.vgtz", { {delta3::kRecord, Frame}, {delta3::kNew, New}, {"EXTRA.bin", "kept by nothing"} });
        CHECK(!Build::RewriteDelta((A / "lost.vgtz").string(), (A / "whole.txt").string(), (A / "third.vgtz").string(), &Err));
        CHECK(Err.find("EXTRA.bin") != std::string::npos);
        CHECK(!fs::exists(A / "lost.vgtz"));
    }
    for (const fs::path &P : { D, Old, Out, W, Out2, Old3, Out3, Old5, Out5, Out6 }) fs::remove_all(P);
}
