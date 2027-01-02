#include <sys/stat.h>
// delta3 — the gen 10 delta, version 3 (SPEC_DELTA3): its text, and a chain read through its map and through its records.

#include "vgtest.h"
#include "delta3.h"
#include "plugins/sha256.h"

#include <filesystem>
#include <fstream>
#include <zip.h>

namespace fs = std::filesystem;

namespace {

fs::path Fresh3(const char *Tag)
{
    fs::path D = fs::temp_directory_path() / (std::string("vg_delta3_") + Tag);
    fs::remove_all(D);
    fs::create_directories(D);
    return D;
}

void Zip3(const fs::path &P, const std::vector<std::pair<std::string, std::string>> &Members)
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

void Spit3(const fs::path &P, const std::string &B) { std::ofstream(P, std::ios::binary) << B; }
std::string All(const std::shared_ptr<ByteSource> &S)
{
    if (!S) return "<none>";
    std::string B(static_cast<size_t>(S->size()), '\0');
    return S->preadAll(B.data(), B.size(), 0) ? B : "<short>";
}

delta3::Piece Pc(delta3::Piece::Kind K, uint64_t A, uint64_t B, const std::string &Path = std::string(), uint32_t N = 0, uint64_t I = 0)
{
    delta3::Piece P; P.k = K; P.a = A; P.b = B; P.path = Path; P.n = N; P.i = I; return P;
}
delta3::Entry En(const std::string &Path, uint64_t Size, std::vector<delta3::Piece> Ps)
{
    delta3::Entry E; E.path = Path; E.size = Size; E.m.pieces = std::move(Ps); return E;
}

// Three versions, each a record and its new bytes: v0 a root (a.txt "hello", b.txt "world"); v1 changes a.txt to "heLLO!"
// (two bytes of the base's, four new); v2 renames b.txt to c.txt (all the base's b.txt) and adds a folder and a link.
struct Chain3
{
    fs::path Dir;
    const std::string N0 = "bafkreinode0", N1 = "bafkreinode1", N2 = "bafkreinode2";
    explicit Chain3(const char *Tag) : Dir(Fresh3(Tag))
    {
        using P = delta3::Piece;
        {
            delta3::Record R; R.node = N0;
            R.entries = { En("a.txt", 5, { Pc(P::New, 0, 5) }), En("b.txt", 5, { Pc(P::New, 5, 10) }) };
            Zip3(Dir / "v0.vgtz", { { delta3::kRecord, delta3::Compress(delta3::RecordText(R)) }, { delta3::kNew, delta3::Seekable({ "helloworld" }) } });
        }
        {
            delta3::Record R; R.node = N1; R.base = 'n'; R.baseCid = N0;
            R.entries = { En("a.txt", 6, { Pc(P::Base, 0, 2, "a.txt"), Pc(P::New, 0, 4) }) };
            Zip3(Dir / "v1.vgtz", { { delta3::kRecord, delta3::Compress(delta3::RecordText(R)) }, { delta3::kNew, delta3::Seekable({ "LLO!" }) } });
        }
        {   // (b.txt gone, its bytes c.txt's; a folder and a link: the record says all of it)
            delta3::Record R; R.node = N2; R.base = 'n'; R.baseCid = N1; R.plain = true; R.roots = { "" };
            delta3::Entry Gone; Gone.path = "b.txt"; Gone.kind = 3;
            delta3::Entry Fo; Fo.path = "d"; Fo.kind = 1;
            delta3::Entry Li; Li.path = "d/l"; Li.kind = 2; Li.target = "../a.txt";
            R.entries = { Gone, En("c.txt", 5, { Pc(P::Base, 0, 5, "b.txt") }), Fo, Li };
            Zip3(Dir / "v2.vgtz", { { delta3::kRecord, delta3::Compress(delta3::RecordText(R)) } });
        }
    }
    std::string At(const char *N) const { return (Dir / N).string(); }
};

}

TEST(a_delta3_record_reads_back_as_it_was_written_and_says_what_it_is_made_of)
{
    using P = delta3::Piece;
    delta3::Record R;
    R.node = "bafkreinode"; R.base = 'f'; R.baseCid = "bafkreidisc"; R.baseSize = 700;
    R.entries.push_back(En("empty", 0, {}));
    R.entries.push_back(En("game.exe", 9, { Pc(P::Base, 4, 9, "disc.iso#ISO:data1.cab#CAB:game.exe"), Pc(P::New, 0, 2), Pc(P::Zero, 0, 2) }));
    delta3::Entry M = En("pak.zip#ZIP:a", 3, { Pc(P::Own, 10, 13, "pak.zip") }); M.listed = false; M.cid = "bafkreimember";
    delta3::Entry C; C.path = "pak.zip"; C.m.enc = "ZIP/4"; C.m.encSize = 77; C.m.args = { { "pak.zip#ZIP", 0, 0 }, { "pak.zip#ZIP#rec", 0, 0 } };
    R.entries.push_back(C); R.entries.push_back(M);
    const std::string T = delta3::RecordText(R);
    CHECK(T.find("game.exe\t=\t/disc.iso#ISO:data1.cab#CAB:game.exe\t4..9\tnew\t0..2\tzero\t0..2\n") != std::string::npos);
    CHECK(T.find("pak.zip\t=\tZIP/4\t77\tpak.zip#ZIP\tpak.zip#ZIP#rec\n") != std::string::npos);   // (what closes it by what its record is, and how big it comes out)
    CHECK(T.find("pak.zip#ZIP:a\t3\tbafkreimember\t=\t./pak.zip\t10..13\n") != std::string::npos);
    delta3::Record Q;
    std::string Err;
    CHECK(delta3::ParseRecord(T, Q, Err));
    CHECK_EQ(Err, std::string());
    CHECK_EQ(delta3::RecordText(Q), T);
    CHECK(T.find("\nbase\tfile\tbafkreidisc\t700\n") != std::string::npos);   // (a base by what it is: no file's name)
    CHECK_EQ(Q.baseSize, uint64_t(700));
    CHECK_EQ(Q.entries.size(), size_t(4));
    CHECK(!Q.entries[3].listed);
    CHECK_EQ(Q.entries[2].m.enc, std::string("ZIP/4"));           // (what the record is, never who closes it)
}

TEST(a_delta3_record_that_reaches_outside_or_does_not_add_up_is_refused)
{
    const std::string Head = "VGDELTA 3\nnode\tbafkreinode\n\n";
    auto Bad = [&](const std::string &Lines) { delta3::Record Q; std::string Err; return !delta3::ParseRecord(Head + Lines, Q, Err) && !Err.empty(); };
    delta3::Record Q; std::string Err;
    CHECK(delta3::ParseRecord(Head + "a\t=\tnew\t0..3\n", Q, Err));
    CHECK(Bad("a\t=\t/../etc/passwd\t0..3\n"));                 // a path out of the anchor
    CHECK(Bad("a\t=\t//abs\t0..3\n"));
    CHECK(Bad("a\t=\tnew\t3..3\n"));                            // an empty range
    CHECK(Bad("a\t=\tnew\t0..3\textra\n"));                     // pieces that do not pair up
    CHECK(Bad("a\t=\t7\t0..3\n"));                              // a WHERE source in a record
    CHECK(Bad("b\t=\tnew\t0..1\na\t=\tnew\t1..2\n"));           // out of path order
    CHECK(Bad("m\t4\tbafkreim\t=\tnew\t0..3\n"));               // three bytes for a member of four
    CHECK(Bad("a\t=\tZIP/4\tcontent\n"));                       // a closing line without its record
    CHECK(Bad("a\t=\tZIP\tcontent\trecord\n"));                 // a plugin's name, not a capability
    CHECK(Bad("plugin\tZIP\t4\na\t=\tnew\t0..3\n"));            // a delta never names a plugin
    CHECK(Bad("a\t=\tnew\t0..3"));                              // no line end
    delta3::Record W; Err.clear();
    CHECK(!delta3::ParseRecord("VGDELTA 2\nnode\tbafkreinode\n", W, Err));
}

// Decisions 38 and 39: a version is what its records add up to down its chain. Flattened, it lists its files, folders
// and links (a file gone is gone) and every file reads as its bytes, each in parts of the deltas' new bytes alone; the
// walk reads the same without flattening.
TEST(a_delta3_chain_flattens_to_its_version_and_reads_by_the_map_and_by_the_walk)
{
    const Chain3 C("chain");
    std::vector<delta3::Listed> Ls;
    std::string Err;
    CHECK(delta3::List(C.At("v2.vgtz"), C.N2, Ls, Err));
    CHECK_EQ(Err, std::string());
    CHECK_EQ(Ls.size(), size_t(4));
    delta3::Reader Rd;
    if (Ls.size() == 4)
    {
        CHECK_EQ(Ls[0].path, std::string("a.txt")); CHECK_EQ(Ls[0].size, uint64_t(6));
        CHECK_EQ(All(Rd.openListed(Ls[0], Err)), std::string("heLLO!"));
        CHECK_EQ(Ls[1].path, std::string("c.txt"));
        CHECK_EQ(All(Rd.openListed(Ls[1], Err)), std::string("world"));
        CHECK_EQ(int(Ls[2].kind), 1); CHECK_EQ(Ls[2].path, std::string("d"));
        CHECK_EQ(int(Ls[3].kind), 2); CHECK_EQ(Ls[3].target, std::string("../a.txt"));
    }
    // every part is final: a file changed in v1 over v0 is two parts (v0's new bytes, v1's), never a chain
    {
        const auto Fm = Rd.flatten(C.At("v1.vgtz"), Err, C.N1);
        CHECK(Fm != nullptr);
        std::vector<delta3::Reader::FlatPartInfo> Ps;
        if (Fm) { CHECK(Rd.flatParts(Fm, "a.txt", Ps)); CHECK_EQ(Ps.size(), size_t(2)); }
        if (Ps.size() == 2) { CHECK(Ps[0].delta == C.At("v0.vgtz") && Ps[0].off == 0 && Ps[0].len == 2); CHECK(Ps[1].delta == C.At("v1.vgtz") && Ps[1].len == 4); }
        std::vector<delta3::Listed> L1;
        if (Fm) { CHECK(Rd.flatList(Fm, L1, Err)); CHECK_EQ(L1.size(), size_t(2)); }   // (v1 still has b.txt, and no folder yet)
    }
    // the walk, from any version down: an unchanged path is the base's, a renamed file its old bytes
    CHECK_EQ(All(Rd.openByRecord(C.At("v2.vgtz"), "a.txt", Err, C.N2)), std::string("heLLO!"));
    CHECK_EQ(All(Rd.openByRecord(C.At("v2.vgtz"), "c.txt", Err, C.N2)), std::string("world"));
    CHECK_EQ(All(Rd.openByRecord(C.At("v1.vgtz"), "b.txt", Err, C.N1)), std::string("world"));
    Err.clear();
    CHECK(!Rd.openByRecord(C.At("v2.vgtz"), "nothing.txt", Err, C.N2));
    CHECK(Err.find("nothing.txt") != std::string::npos);
    // its head alone says what it is: plain, its roots, its base
    delta3::Record Hd;
    CHECK(Rd.head(C.At("v2.vgtz"), Hd, Err) && Hd.plain && Hd.roots == std::vector<std::string>({ "" }) && Hd.base == 'n' && Hd.baseCid == C.N1);
    std::string Mc; bool Plain = false;
    CHECK(delta3::HasMap(C.At("v2.vgtz"), &Mc, &Plain) && Plain && Mc == C.N2);
    CHECK(!delta3::HasMap(C.At("v1.vgtz"), &Mc, &Plain));
    std::string Why;
    CHECK(delta3::Complete(C.At("v2.vgtz"), C.N2, Why));
}

TEST(a_delta3_of_another_node_or_with_a_delta_gone_is_refused_and_says_which)
{
    const Chain3 C("refused");
    std::vector<delta3::Listed> Ls;
    std::string Err;
    CHECK(!delta3::List(C.At("v2.vgtz"), "bafkreiother", Ls, Err));
    CHECK(Err.find("bafkreiother") != std::string::npos);
    delta3::Reader Rd;
    Err.clear();
    CHECK(Rd.flatten(C.At("v1.vgtz"), Err, "bafkreiother") == nullptr && Err.find("bafkreiother") != std::string::npos);
    Err.clear();
    {
        const auto Fm = Rd.flatten(C.At("v1.vgtz"), Err, C.N1);
        CHECK(Fm != nullptr && Rd.openFlat(Fm, "no-such.txt", Err) == nullptr);   // no such entry
    }
    // v0 put under v1's name: v2's base is then not node 1's delta
    fs::copy_file(C.Dir / "v0.vgtz", C.Dir / "v1.vgtz", fs::copy_options::overwrite_existing);
    delta3::Reader Rd2;
    Err.clear();
    {   // (the walk follows only the bytes asked for: what is wrong below shows when they are read, and says which node)
        const auto S = Rd2.openByRecord(C.At("v2.vgtz"), "c.txt", Err, C.N2);
        std::string G(S ? static_cast<size_t>(S->size()) : 1, '\0');
        CHECK(!S || !S->preadAll(G.data(), G.size(), 0));
        CHECK((S ? Rd2.lastReadError() : Err).find(C.N1) != std::string::npos);
        std::string FE;
        CHECK(Rd2.flatten(C.At("v2.vgtz"), FE, C.N2) == nullptr && FE.find(C.N1) != std::string::npos);   // (and the map is not made)
    }
    const Chain3 D("gone");
    fs::remove(D.Dir / "v0.vgtz");
    std::string Why;
    CHECK(!delta3::Complete(D.At("v2.vgtz"), D.N2, Why));
    CHECK(Why.find(D.N0) != std::string::npos);                             // (which node has no storage: no file's name)
}

// ---------------------------------------------------------------------------------------------------------------
// The builder's last steps (plan.h): a version's parts resolved, and its record and anchor index written from them.
#include "plan.h"
#include "cid.h"
#include <cstring>
#include <fstream>
#include <zstd.h>

namespace {
//The CID of a node file's bytes, as the library takes it (Cid::OfContent): what a record's "node" line must name.
std::string Cid3(const std::string &B)
{
    size_t At = 0;
    return Cid::OfContent([&](char *O, size_t N) { const size_t K = std::min(N, B.size() - At); std::memcpy(O, B.data() + At, K); At += K; return K; });
}
std::string Unz3(const std::string &Z)
{
    std::string O(static_cast<size_t>(ZSTD_getFrameContentSize(Z.data(), Z.size())), '\0');
    ZSTD_decompress(O.data(), O.size(), Z.data(), Z.size());
    return O;
}
// One version made with the builder's own steps: its node as the commit made it (NodeBytes: without the members of its
// containers), its parts named, resolved over its base, the stored ones given the pieces the stream step would give
// them, then the record and the index written. The record's walk finds the members and FinishNode writes the node with
// them (NodeFile), whose CID (Node.Cid) the record's head and the index name: a node's CID is never given, it is taken.
struct V3
{
    std::string NodeBytes, NodeFile;
    Build::Plan P;
    Build::BaseOf Base;
    Build::NodeOf Node;
    Build::Stream S;
    fs::path Dir;
    std::string RecordZ, Ix, Err;
    std::vector<Build::LaidAt> Laid;
    uint64_t MaxPieces = 0;
    explicit V3(const fs::path &D, const std::string &Bytes, const std::string &BaseIx = std::string()) : NodeBytes(Bytes), Dir(D)
    {
        if (!BaseIx.empty()) Base.Ix = Build::Anchor::Open(BaseIx, &Err);
    }
    uint32_t Part(const std::string &Addr, const std::string &Cid, uint64_t Size)
    {
        Build::Part X; X.Addr = Addr; X.Cid = Cid; X.Size = Size; X.TopLen = static_cast<uint32_t>(Addr.size());
        Node.Files.push_back({ Addr, Cid, Size });
        return P.Add(std::move(X), Build::NoPart);
    }
    bool Resolve() { Build::CommitResult R; return Build::Resolve(P, Base, true, R, &Err); }
    bool Write(const std::string &Name)
    {
        std::sort(Node.Files.begin(), Node.Files.end(), [](const auto &A, const auto &B) { return A.Path < B.Path; });
        uint64_t At = 0;
        for (uint32_t I : P.Order) if (P.Parts[I].How == Build::Part::Stored && P.Parts[I].Size) { S.Parts.push_back(I); S.At.push_back(At); At += P.Parts[I].Size; }
        S.At.push_back(At);
        Ix = (Dir / (Name + ".idx")).string();
        Node.Bytes = NodeBytes; Node.Cid.clear(); Node.File.clear(); NodeFile.clear();   // (as MakeNode leaves it: no CID yet)
        Build::AnchorWriter W(Ix, Node.Cid, 1u << 16);
        std::string TextPath;
        std::map<std::string, std::pair<uint8_t, std::string>> Kinds;
        Laid.clear();
        Build::CommitResult R;
        S.Parts.clear(); S.At.clear();                       // (written again: the stream is laid out afresh)
        At = 0;
        for (uint32_t I : P.Order) if (P.Parts[I].How == Build::Part::Stored && P.Parts[I].Size) { S.Parts.push_back(I); S.At.push_back(At); At += P.Parts[I].Size; }
        S.At.push_back(At);
        if (!Build::WriteRecord(P, Base, Node, S, Dir.string(), &TextPath, W, &Kinds, &Laid, R, &Err, MaxPieces)) return false;
        { std::ifstream Nf(Node.File, std::ios::binary); NodeFile.assign((std::istreambuf_iterator<char>(Nf)), {}); }
        std::ifstream F(TextPath, std::ios::binary);
        const std::string Text((std::istreambuf_iterator<char>(F)), {});
        RecordZ.assign(ZSTD_compressBound(Text.size()), '\0');     // (as a delta holds it: one frame that says its size)
        RecordZ.resize(ZSTD_compress(RecordZ.data(), RecordZ.size(), Text.data(), Text.size(), 3));
        return true;
    }
};
// A root (a.txt, b.txt in one stream) and a child over it: a.txt changed (two bytes of the anchor, four new), b.txt
// renamed to c.txt, d.txt a second copy of the new a.txt.
struct Built3
{
    fs::path Dir = Fresh3("built-steps");
    //the two nodes, as their files must be (neither has a member: written as the commit made them), and their CIDs
    const std::string RootNode = R"({"LABEL":"root","FILES":{"a.txt":[5,"cidA"],"b.txt":[5,"cidB"]}})", RootCid = Cid3(RootNode);
    const std::string ChildNode = R"({"LABEL":"child","TAKE":{")" + RootCid + R"(":true},"FILES":{"a.txt":[6,"cidA2"],"b.txt":null,"c.txt":[5,"cidB"],"d.txt":[6,"cidA2"]}})";
    const std::string ChildCid = Cid3(ChildNode);
    V3 Root{ Dir, RootNode };
    std::unique_ptr<V3> Child;
    std::string Err;
    bool Ok = false;
    Built3()
    {
        const uint32_t A = Root.Part("a.txt", "cidA", 5), B = Root.Part("b.txt", "cidB", 5);
        Root.Node.WantState = true; Root.Node.State = { { "a.txt", "", 0, 5 }, { "b.txt", "", 0, 5 } };
        if (!Root.Resolve()) { Err = Root.Err; return; }
        Root.P.SetPieces(A, { { Build::Piece::New, 0, 0, 5 } });
        Root.P.SetPieces(B, { { Build::Piece::New, 0, 5, 10 } });
        if (!Root.Write("v0")) { Err = Root.Err; return; }
        Child = std::make_unique<V3>(Dir, ChildNode, Root.Ix);
        const uint32_t A2 = Child->Part("a.txt", "cidA2", 6);
        Child->Part("c.txt", "cidB", 5);
        Child->Part("d.txt", "cidA2", 6);
        Child->Node.Gone = { "b.txt" };
        Child->Node.WantState = true; Child->Node.State = { { "a.txt", "", 0, 6 }, { "c.txt", "", 0, 5 }, { "d.txt", "", 0, 6 } };
        if (!Child->Resolve()) { Err = Child->Err; return; }
        // (the anchor is a.txt then b.txt: places 0..5 and 5..10)
        Child->P.SetPieces(A2, { { Build::Piece::Flat, 0, 0, 2 }, { Build::Piece::New, 0, 0, 4 } });
        Ok = Child->Write("v1");
        if (!Ok) Err = Child->Err;
    }
};
}

TEST(a_commit_becomes_a_delta3_whose_record_names_only_new_bytes_and_its_base_by_path)
{
    const Built3 B;
    CHECK(B.Ok);
    CHECK_EQ(B.Err, std::string());
    if (!B.Ok) return;
    // each node's file is the node the commit made (no member to add), and its CID is its bytes': the record names it
    CHECK_EQ(B.Root.NodeFile, B.RootNode); CHECK_EQ(B.Root.Node.Cid, B.RootCid);
    CHECK_EQ(B.Child->NodeFile, B.ChildNode); CHECK_EQ(B.Child->Node.Cid, B.ChildCid);
    CHECK_EQ(Unz3(B.Root.RecordZ), std::string("VGDELTA 3\nnode\t" + B.RootCid + "\nroot\n\na.txt\t=\tnew\t0..5\nb.txt\t=\tnew\t5..10\n"));
    // how each part is made was decided by address: the changed file is stored, the renamed one is the base's, the
    // second copy is the first's
    CHECK(B.Child->P.Parts[0].How == Build::Part::Stored);
    CHECK(B.Child->P.Parts[1].How == Build::Part::FromBase);
    CHECK(B.Child->P.Parts[2].How == Build::Part::Copy);
    // a changed file is bytes of the base's file and new bytes; a renamed file is the base's file under its old name; a
    // second copy is the first, by its path. No CID of anything stored, no offset into everything.
    CHECK_EQ(Unz3(B.Child->RecordZ), std::string("VGDELTA 3\nnode\t" + B.ChildCid + "\nbase\tnode\t" + B.RootCid + "\nroot\n\n"
                                                 "a.txt\t=\t/a.txt\t0..2\tnew\t0..4\nb.txt\t-\nc.txt\t=\t/b.txt\t0..5\nd.txt\t=\t./a.txt\t0..6\n"));   // (and what is gone is said gone)
    // the index a child's build starts from: every entry by its address, with its CID and size, and where the flat
    // anchor has the ones laid in it (what was stored here, and what the base laid that is still held)
    std::string Err;
    const auto X = Build::Anchor::Open(B.Child->Ix, &Err);
    CHECK(X != nullptr);
    if (!X) return;
    CHECK_EQ(std::string(X->Node()), B.ChildCid);
    CHECK_EQ(Build::AnchorText(*X), std::string("VGANCHOR 4\nnode\t" + B.ChildCid + "\na.txt\tcidA2\t6\tL\nc.txt\tcidB\t5\tL\nd.txt\tcidA2\t6\t-\n"));
    CHECK_EQ(X->Find("b.txt"), Build::Anchor::None);                         // (gone from the state: gone from the index)
    CHECK_EQ(X->FlatSize(), uint64_t(11));
    CHECK_EQ(X->FindCid("cidA2"), X->Find("a.txt"));                         // (a CID's first address, in order)
    CHECK_EQ(X->At(X->Laid(X->LaidBefore(7))).Addr, std::string_view("c.txt"));
    CHECK_EQ(X->Under("a.txt").first, X->Under("a.txt").second);            // (nothing under a plain file)
}

TEST(a_record_that_does_not_add_up_or_reads_outside_is_refused_by_the_builder)
{
    const Built3 B;
    CHECK(B.Ok);
    if (!B.Ok) return;
    // a stored part whose pieces are not its size
    {
        V3 C(B.Dir, R"({"LABEL":"x","FILES":{"x.txt":[3,"cidX"]}})", B.Root.Ix);
        const uint32_t X = C.Part("x.txt", "cidX", 3);
        CHECK(C.Resolve());
        C.P.SetPieces(X, { { Build::Piece::New, 0, 0, 2 } });
        CHECK(!C.Write("x1"));
        CHECK(C.Err.find("x.txt") != std::string::npos);
    }
    // a copy from past the end of the base's flat anchor (10 bytes)
    {
        V3 C(B.Dir, R"({"LABEL":"x","FILES":{"x.txt":[3,"cidX"]}})", B.Root.Ix);
        const uint32_t X = C.Part("x.txt", "cidX", 3);
        CHECK(C.Resolve());
        C.P.SetPieces(X, { { Build::Piece::Flat, 0, 8, 11 } });
        CHECK(!C.Write("x2"));
        CHECK(C.Err.find("past the end") != std::string::npos);
    }
    // bytes of another part past its end
    {
        V3 C(B.Dir, R"({"LABEL":"x","FILES":{"x.txt":[3,"cidX"],"y.txt":[2,"cidY"]}})", B.Root.Ix);
        const uint32_t X = C.Part("x.txt", "cidX", 3), Y = C.Part("y.txt", "cidY", 2);
        CHECK(C.Resolve());
        C.P.SetPieces(X, { { Build::Piece::New, 0, 0, 3 } });
        C.P.SetPieces(Y, { { Build::Piece::Own, X, 2, 4 } });
        CHECK(!C.Write("x3"));
        CHECK(C.Err.find("past the end of x.txt") != std::string::npos);
    }
    // more pieces than a reader takes (the limit given here, to try it: a reader's own is sixteen million)
    {
        V3 C(B.Dir, R"({"LABEL":"x","FILES":{"x.txt":[3,"cidX"]}})", B.Root.Ix);
        const uint32_t X = C.Part("x.txt", "cidX", 3);
        CHECK(C.Resolve());
        C.P.SetPieces(X, { { Build::Piece::New, 0, 0, 1 }, { Build::Piece::New, 0, 5, 6 }, { Build::Piece::New, 0, 9, 10 } });
        C.MaxPieces = 2;
        CHECK(!C.Write("x5"));
        CHECK(C.Err.find("3 pieces") != std::string::npos);
        C.MaxPieces = 3;
        CHECK(C.Write("x6"));
    }
    // a file the node lists that the commit has no entry for
    {
        V3 C(B.Dir, R"({"LABEL":"x","FILES":{"nowhere.txt":[1,"cidZ"]}})", B.Root.Ix);
        C.Node.Files.push_back({ "nowhere.txt", "cidZ", 1 });
        CHECK(C.Resolve());
        CHECK(!C.Write("x4"));
        CHECK(C.Err.find("nowhere.txt") != std::string::npos);
    }
}

TEST(a_commits_delta3_reads_back_through_its_map_and_through_its_records)
{
    const Built3 B;
    CHECK(B.Ok);
    if (!B.Ok) return;
    const fs::path Dir = Fresh3("built");
    Zip3(Dir / "v0.vgtz", { { delta3::kRecord, B.Root.RecordZ }, { delta3::kNew, delta3::Seekable({ "helloworld" }) } });
    Zip3(Dir / "v1.vgtz", { { delta3::kRecord, B.Child->RecordZ }, { delta3::kNew, delta3::Seekable({ "LLO!" }) } });
    std::vector<delta3::Listed> Ls;
    std::string Err;
    CHECK(delta3::List((Dir / "v1.vgtz").string(), B.ChildCid, Ls, Err));
    CHECK_EQ(Err, std::string());
    CHECK_EQ(Ls.size(), size_t(3));
    delta3::Reader Rd;
    std::vector<std::string> Want{ "heLLO!", "world", "heLLO!" };
    for (size_t I = 0; I < Ls.size() && I < 3; ++I)
    {
        CHECK_EQ(All(Rd.openListed(Ls[I], Err)), Want[I]);
        CHECK_EQ(All(Rd.openByRecord((Dir / "v1.vgtz").string(), Ls[I].path, Err, B.ChildCid)), Want[I]);
    }
    std::string Why;
    CHECK(delta3::Complete((Dir / "v1.vgtz").string(), B.ChildCid, Why));
}

// Oblivion.esm, decoded, is 1.17 million records: its content is that many pieces. The reader took a million, so the
// version was written whole and then refused by its proof (26 December).
TEST(a_file_of_over_a_million_pieces_is_written_and_reads_back)
{
    const fs::path Dir = Fresh3("million");
    const std::string MillionNode = R"({"LABEL":"million","FILES":{"big.esm":[1200000,"cidBig"]}})", MillionCid = Cid3(MillionNode);
    V3 C(Dir, MillionNode);
    const uint64_t N = 1200000;
    const uint32_t X = C.Part("big.esm", "cidBig", N);
    C.Node.WantState = true; C.Node.State = { { "big.esm", "", 0, N } };
    CHECK(C.Resolve());
    std::vector<Build::Piece> Ps;
    std::string Want;
    Ps.reserve(N); Want.reserve(N);
    for (uint64_t I = 0; I < N; ++I)                  // (never on from the last: each stays a piece of its own)
    {
        const uint64_t A = (I * 7 + (I % 2) * 3) % 26;
        if (!Ps.empty() && Ps.back().B == A) { Ps.push_back({ Build::Piece::New, 0, A + 1, A + 2 }); Want.push_back(static_cast<char>('a' + (A + 1) % 28)); continue; }
        Ps.push_back({ Build::Piece::New, 0, A, A + 1 });
        Want.push_back(static_cast<char>('a' + A));
    }
    C.P.SetPieces(X, Ps);
    CHECK(C.Write("v0"));
    CHECK_EQ(C.Err, std::string());
    CHECK_EQ(C.Node.Cid, MillionCid);
    Zip3(Dir / "v0.vgtz", { { delta3::kRecord, C.RecordZ }, { delta3::kNew, delta3::Seekable({ "abcdefghijklmnopqrstuvwxyz{|" }) } });
    std::vector<delta3::Listed> Ls;
    std::string Err;
    CHECK(delta3::List((Dir / "v0.vgtz").string(), MillionCid, Ls, Err));
    CHECK_EQ(Err, std::string());
    CHECK_EQ(Ls.size(), size_t(1));
    if (Ls.size() != 1) return;
    delta3::Reader Rd;
    CHECK(All(Rd.openListed(Ls[0], Err)) == Want);
    CHECK(All(Rd.openByRecord((Dir / "v0.vgtz").string(), "big.esm", Err, MillionCid)) == Want);
    CHECK_EQ(Err, std::string());
}

// ---------------------------------------------------------------------------------------------------------------
// The builder's bytes (26 December): nothing is laid end to end to be matched; a version's scratch is written once.

// Teeth: the matcher reads its base and its target as stretches of separate files. What it finds must be what it finds
// when the same bytes are one buffer each, whatever the stretches (one of a byte, one empty, a window across two): a
// stretch boundary that hides a match, shifts a copy, or lets a copy reach the file being made, fails here.
TEST(the_matcher_finds_the_same_in_stretches_as_in_one_buffer)
{
    auto Rnd = [](size_t N, uint32_t Seed) { std::string S(N, '\0'); uint32_t X = Seed * 2654435761u + 7; for (char &C : S) { X = X * 1664525u + 1013904223u; C = static_cast<char>(X >> 24); } return S; };
    auto U = [](const std::string &S) { return reinterpret_cast<const uint8_t *>(S.data()); };
    {   // to the byte: three new bytes, then 3,000 of the base from its 100th on, the base in stretches of 700 (a copy
        // reaches back before the window that found it and forward across every stretch's end)
        const std::string Bs = Rnd(4096, 77), Tg = "XYZ" + Bs.substr(100, 3000);
        std::vector<std::string> Hold;
        for (size_t At = 0; At < Bs.size(); At += 700) Hold.push_back(Bs.substr(At, 700));
        std::vector<vgdelta::Span> Vb;
        for (const std::string &H : Hold) Vb.push_back({ U(H), H.size() });
        std::vector<vgdelta::Match> M;
        std::string Err;
        CHECK(vgdelta::MatchSegments(Vb, { { U(Tg), 1 }, { U(Tg) + 1, Tg.size() - 1 } }, {}, 1, M, Err));
        CHECK_EQ(M.size(), size_t(2));
        if (M.size() == 2) CHECK(!M[0].copy && M[0].len == 3 && M[1].copy && M[1].len == 3000 && M[1].src == 100);
        // (from the base's 650th byte: past the first stretch's last whole window, so the window that finds it is the
        // second stretch's first, and the copy reaches back fifty bytes into the stretch before)
        const std::string Tg2 = "XYZ" + Bs.substr(650, 2000);
        std::vector<vgdelta::Match> M2;
        CHECK(vgdelta::MatchSegments(Vb, { { U(Tg2), Tg2.size() } }, {}, 1, M2, Err));
        CHECK_EQ(M2.size(), size_t(2));
        if (M2.size() == 2) CHECK(!M2[0].copy && M2[0].len == 3 && M2[1].copy && M2[1].len == 2000 && M2[1].src == 650);
        // (and back across several: the base's first 700 bytes in stretches of 100, none long enough for a window; the
        // target, itself in stretches of 90, starts at the 250th: found by the eighth stretch's first window, the copy
        // reaches back 450 bytes through five stretches of the base and as many of the target)
        std::vector<std::string> Hb, Ht;
        for (size_t At = 0; At < 700; At += 100) Hb.push_back(Bs.substr(At, 100));
        Hb.push_back(Bs.substr(700));
        const std::string Tg3 = "XYZ" + Bs.substr(250, 2500);
        for (size_t At = 0; At < Tg3.size(); At += 90) Ht.push_back(Tg3.substr(At, 90));
        std::vector<vgdelta::Span> Vb3, Vt3;
        for (const std::string &H : Hb) Vb3.push_back({ U(H), H.size() });
        for (const std::string &H : Ht) Vt3.push_back({ U(H), H.size() });
        std::vector<vgdelta::Match> M3;
        CHECK(vgdelta::MatchSegments(Vb3, Vt3, {}, 1, M3, Err));
        CHECK_EQ(M3.size(), size_t(2));
        if (M3.size() == 2) CHECK(!M3[0].copy && M3[0].len == 3 && M3[1].copy && M3[1].len == 2500 && M3[1].src == 250);
    }
    const std::string A = Rnd(70000, 1), B2 = Rnd(30000, 2), C = Rnd(5000, 3);
    const std::string Base = A + B2 + C;
    // the target's files: a piece of the base moved, new bytes, a file that repeats an earlier file of the target, a
    // file the base holds whole, a short tail
    const std::vector<std::string> Files = { A.substr(1000, 40000) + Rnd(3000, 9), Rnd(20000, 4), Rnd(20000, 4).substr(500, 15000) + C, B2, Rnd(200, 5) };
    std::string Target;
    std::vector<uint64_t> Starts, Cuts;
    for (const std::string &F : Files) { Starts.push_back(Target.size()); Target += F; }
    Cuts = { Starts[2], Starts[4] };
    for (int Self = 0; Self < 2; ++Self)
    {
        std::vector<vgdelta::Match> One, Many;
        std::string Err;
        CHECK(vgdelta::MatchSegments(U(Base), Base.size(), U(Target), Target.size(), Cuts, 3, One, Err, Self ? &Starts : nullptr));
        // the same bytes cut into stretches of every kind, each a copy of its own (nothing lies beside its neighbour)
        auto Cut = [&](const std::string &S, std::vector<std::string> &Hold, uint32_t Seed) {
            std::vector<vgdelta::Span> V;
            uint32_t X = Seed;
            for (size_t At = 0; At < S.size();)
            {
                X = X * 1103515245u + 12345u;
                const size_t Ns[] = { 1, 0, 255, 256, 257, 1000, 4096, 9001 };
                const size_t N = std::min(S.size() - At, Ns[(X >> 16) % 8]);
                Hold.push_back(S.substr(At, N));
                At += N;
            }
            for (const std::string &H : Hold) V.push_back({ U(H), H.size() });
            return V;
        };
        std::vector<std::string> Hb, Ht;
        const auto Vb = Cut(Base, Hb, 11), Vt = Cut(Target, Ht, 12);
        CHECK(Vb.size() > 20 && Vt.size() > 20);
        CHECK(vgdelta::MatchSegments(Vb, Vt, Cuts, 2, Many, Err, Self ? &Starts : nullptr));
        CHECK_EQ(One.size(), Many.size());
        bool Same = One.size() == Many.size();
        for (size_t I = 0; Same && I < One.size(); ++I) Same = One[I].copy == Many[I].copy && One[I].len == Many[I].len && One[I].src == Many[I].src;
        CHECK(Same);
        // (and it found what is there: the moved piece, the file the base holds, and with self the repeated file)
        uint64_t Copied = 0, OwnCopied = 0;
        for (const vgdelta::Match &M : One) if (M.copy) { Copied += M.len; if (M.src >= Base.size()) OwnCopied += M.len; }
        CHECK(Copied >= 40000 + 30000 + 5000 - 1024);
        CHECK(Self ? OwnCopied >= 14000 : OwnCopied == 0);
    }
}

// Teeth: a stretch's window hashes, kept from the call that stored it, stand for its bytes when it is a base: what is
// found with them is what is found without, and a base given with its hashes is not read to be indexed (its bytes here
// are pages that cannot be read: only a window of the target that hashes to one of the base's may touch them, and this
// target has none). A matcher that reads the whole base all the same, or trusts hashes without comparing bytes, fails.
#include <sys/mman.h>
TEST(a_base_given_with_its_window_hashes_is_not_read_to_be_indexed)
{
    auto Rnd = [](size_t N, uint32_t Seed) { std::string S(N, '\0'); uint32_t X = Seed * 2654435761u + 7; for (char &C : S) { X = X * 1664525u + 1013904223u; C = static_cast<char>(X >> 24); } return S; };
    auto U = [](const std::string &S) { return reinterpret_cast<const uint8_t *>(S.data()); };
    const std::vector<std::string> Stored = { Rnd(50000, 1), Rnd(300, 2), Rnd(100, 3), Rnd(70000, 4) };
    // stored once: the matcher leaves each file's hashes where it is told
    std::vector<vgdelta::Span> Tv;
    std::vector<std::vector<uint64_t>> Hold(Stored.size());
    std::vector<uint64_t *> Keep;
    std::vector<uint64_t> Starts;
    uint64_t At = 0;
    for (size_t K = 0; K < Stored.size(); ++K)
    {
        Tv.push_back({ U(Stored[K]), Stored[K].size() });
        Hold[K].assign(Stored[K].size() / vgdelta::kWindow, 0);
        Keep.push_back(Hold[K].empty() ? nullptr : Hold[K].data());
        Starts.push_back(At); At += Stored[K].size();
    }
    std::vector<vgdelta::Match> M0;
    std::string Err;
    CHECK(vgdelta::MatchSegments({}, Tv, {}, 2, M0, Err, &Starts, &Keep));
    CHECK(Hold[0].size() == 195 && Hold[1].size() == 1 && Hold[2].empty() && Hold[3].size() == 273);
    CHECK(std::any_of(Hold[0].begin(), Hold[0].end(), [](uint64_t H) { return H != 0; }));
    // a child's files over them: one a piece of the first stored file moved, one new
    const std::vector<std::string> Next = { "abc" + Stored[0].substr(700, 30000), Rnd(9000, 9) };
    std::vector<vgdelta::Span> Nv, Plain, WithH;
    std::vector<uint64_t> NStarts;
    At = 0;
    for (const std::string &F : Next) { Nv.push_back({ U(F), F.size() }); NStarts.push_back(At); At += F.size(); }
    for (size_t K = 0; K < Stored.size(); ++K) { Plain.push_back({ U(Stored[K]), Stored[K].size() }); WithH.push_back({ U(Stored[K]), Stored[K].size(), Keep[K] }); }
    std::vector<vgdelta::Match> A, B;
    CHECK(vgdelta::MatchSegments(Plain, Nv, {}, 2, A, Err, &NStarts));
    CHECK(vgdelta::MatchSegments(WithH, Nv, {}, 2, B, Err, &NStarts));
    CHECK(A.size() == B.size() && A.size() >= 3);
    for (size_t I = 0; I < A.size() && I < B.size(); ++I) CHECK(A[I].copy == B[I].copy && A[I].len == B[I].len && A[I].src == B[I].src);
    CHECK(A.size() >= 2 && !A[0].copy && A[0].len == 3 && A[1].copy && A[1].len == 30000 && A[1].src == 700);
    // hashes that are not the bytes' find nothing wrong: every candidate is compared
    {
        std::vector<vgdelta::Span> Lied = WithH;
        std::vector<uint64_t> Other(Hold[3].begin(), Hold[3].begin() + 195);
        Lied[0].h = Other.data();
        std::vector<vgdelta::Match> C;
        CHECK(vgdelta::MatchSegments(Lied, Nv, {}, 2, C, Err, &NStarts));
        uint64_t Covered = 0;
        for (const vgdelta::Match &X : C)
        {
            if (X.copy && X.src < 50000) CHECK(std::memcmp(Stored[0].data() + X.src, (Covered < Next[0].size() ? Next[0].data() + Covered : Next[1].data() + (Covered - Next[0].size())), static_cast<size_t>(X.len)) == 0);
            Covered += X.len;
        }
        CHECK_EQ(Covered, uint64_t(Next[0].size() + Next[1].size()));
    }
    // the base's bytes out of reach, its hashes at hand, a target that shares nothing with it: nothing of the base is read
    {
        const size_t Len = 1u << 20;
        void *Mem = ::mmap(nullptr, Len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(Mem != MAP_FAILED);
        if (Mem == MAP_FAILED) return;
        const std::string Big = Rnd(Len, 21);
        std::memcpy(Mem, Big.data(), Len);
        std::vector<uint64_t> Hs(Len / vgdelta::kWindow, 0);
        std::vector<uint64_t *> K1{ Hs.data() };
        std::vector<vgdelta::Match> M1, M2;
        std::vector<uint64_t> S1{ 0 };
        CHECK(vgdelta::MatchSegments({}, { { static_cast<const uint8_t *>(Mem), Len } }, {}, 2, M1, Err, &S1, &K1));
        CHECK(::mprotect(Mem, Len, PROT_NONE) == 0);
        const std::string Unrelated = Rnd(200000, 22);
        CHECK(vgdelta::MatchSegments({ { static_cast<const uint8_t *>(Mem), Len, Hs.data() } }, { { U(Unrelated), Unrelated.size() } }, {}, 2, M2, Err, &S1));
        CHECK(M2.size() == 1 && !M2[0].copy && M2[0].len == Unrelated.size());
        ::munmap(Mem, Len);
    }
}

// Teeth: the arena gives every taker bytes of its own, a writer's bytes one stretch however they came, says where a
// pointer lies, and a lane kept is a file of what was used with the wanted bytes in their places. A lane handed to two
// writers at once, a stretch moved, or a kept file with other bytes at a place its layout names, fails here.
TEST(the_arena_keeps_what_was_written_once_where_it_was_written)
{
    const fs::path D = Fresh3("arena");
    std::string KeptName;
    std::string A1(5000, 'a'), W1, W2;
    uint64_t OffA = 0, OffW = 0;
    unsigned LaneA = 99, LaneW = 99;
    {
        Build::Arena Ar(D.string());
        unsigned char *P1 = Ar.Take(A1.size()), *P2 = Ar.Take(100);
        CHECK(P1 && P2 && P1 != P2);
        if (!P1 || !P2) return;
        std::memcpy(P1, A1.data(), A1.size());
        std::memset(P2, 'b', 100);
        std::unique_ptr<Build::Arena::Writer> Ws[2];
        CHECK(Ar.Open(Ws, 2));
        if (!Ws[0] || !Ws[1]) return;
        for (int I = 0; I < 3000; ++I)                        // (written turn about, as a plugin writes a content and a record)
        {
            const std::string X = "content " + std::to_string(I) + "\n", Y = "rec" + std::to_string(I);
            CHECK(Ws[0]->Write(X.data(), X.size()) && Ws[1]->Write(Y.data(), Y.size()));
            W1 += X; W2 += Y;
        }
        // (a third writer while the two are writing: a lane of its own, never one of theirs)
        std::unique_ptr<Build::Arena::Writer> W3[1];
        CHECK(Ar.Open(W3, 1));
        const std::string Third(4000, 't');
        CHECK(W3[0] && W3[0]->Write(Third.data(), Third.size()));
        CHECK(Ws[0]->Write("!", 1)); W1 += "!";
        const auto F3 = W3[0] ? W3[0]->Finish() : nullptr;
        CHECK(F3 && F3->N == Third.size() && std::string(reinterpret_cast<const char *>(F3->P), F3->N) == Third);
        const auto F1 = Ws[0]->Finish(), F2 = Ws[1]->Finish();
        { unsigned La = 0, Lb = 0, Lc = 0; uint64_t O1 = 0; CHECK(F3 && Ar.Where(F3->P, &Lc, &O1) && Ar.Where(F1->P, &La, &O1) && Ar.Where(F2->P, &Lb, &O1) && Lc != La && Lc != Lb); }
        CHECK(std::string(reinterpret_cast<const char *>(F1->P), F1->N) == W1);   // (and what the first wrote is as it wrote it)
        CHECK(F1 && F2 && F1->N == W1.size() && F2->N == W2.size());
        if (!F1 || !F2) return;
        CHECK(std::string(reinterpret_cast<const char *>(F1->P), F1->N) == W1);
        CHECK(std::string(reinterpret_cast<const char *>(F2->P), F2->N) == W2);
        Ws[0].reset(); Ws[1].reset();
        unsigned L2 = 99; uint64_t O2 = 0;
        CHECK(Ar.Where(P1, &LaneA, &OffA) && Ar.Where(F1->P, &LaneW, &OffW) && Ar.Where(F2->P, &L2, &O2));
        CHECK(LaneA == 0 && LaneW != 0 && L2 != 0 && L2 != LaneW);       // (each writer had a lane to itself)
        unsigned char Elsewhere = 0; unsigned Lx; uint64_t Ox;
        CHECK(!Ar.Where(&Elsewhere, &Lx, &Ox));
        CHECK(Ar.Used(LaneW) >= W1.size() && Ar.Used() >= A1.size() + 100 + W1.size() + W2.size());
        // kept: the content's lane, wanted whole; the first lane, only its first block wanted
        std::string Err;
        CHECK(Ar.Keep(LaneW, (D / "kept.w").string(), { { OffW, W1.size() } }, &Err));
        CHECK(Ar.Keep(0, (D / "kept.0").string(), { { OffA, A1.size() } }, &Err));
        CHECK_EQ(Err, std::string());
        CHECK(Ar.Take(10) == nullptr);                                    // (a kept lane gives nothing more)
        // bytes let go: their whole pages are gone from the lane (read back as nothing), their neighbours as written
        {
            Build::Arena Ar2(D.string());
            const std::string Big(3u << 20, 'x'), Next(5000, 'n');
            unsigned char *Pb = Ar2.Take(Big.size()), *Pn = Ar2.Take(Next.size());
            CHECK(Pb && Pn);
            if (!Pb || !Pn) return;
            std::memcpy(Pb, Big.data(), Big.size()); std::memcpy(Pn, Next.data(), Next.size());
            Ar2.Release(Pb, Big.size());
            CHECK(Pb[1u << 20] == 0 && Pb[(3u << 20) - 5000] == 0);        // (inside: no longer what was written)
            CHECK(std::string(reinterpret_cast<const char *>(Pn), Next.size()) == Next);
            unsigned Lz = 0; uint64_t Oz = 0;
            CHECK(Ar2.Where(Pn, &Lz, &Oz));
            CHECK(Ar2.Keep(0, (D / "kept.r").string(), { { Oz, Next.size() } }, &Err));
        }
        CHECK(fs::exists(D / "kept.r"));
        fs::remove(D / "kept.r");
        CHECK_EQ(fs::file_size(D / "kept.w"), Ar.Used(LaneW));
    }
    // an arena whose disk must keep more free than it has gives nothing, and says so by giving nothing: bytes written
    // into a mapped file past what the disk holds would end the process, not the call
    {
        Build::Arena Tight(D.string(), ~0ull >> 2);
        CHECK(Tight.Take(100) == nullptr);
        std::unique_ptr<Build::Arena::Writer> Wt[1];
        if (Tight.Open(Wt, 1)) CHECK(!Wt[0]->Write("x", 1));
    }
    // (read back after the arena is gone: the files stand on their own)
    auto Slurp = [](const fs::path &P) { std::ifstream I(P, std::ios::binary); return std::string(std::istreambuf_iterator<char>(I), {}); };
    const std::string Kw = Slurp(D / "kept.w"), K0 = Slurp(D / "kept.0");
    CHECK(Kw.size() >= OffW + W1.size() && Kw.compare(OffW, W1.size(), W1) == 0);
    CHECK(K0.size() >= OffA + A1.size() && K0.compare(OffA, A1.size(), A1) == 0);
    size_t Left = 0;
    for (const auto &X : fs::directory_iterator(D)) { (void)X; ++Left; }
    CHECK_EQ(Left, size_t(2));                                            // (the lanes not kept left nothing behind)
    fs::remove_all(D);
}

// Teeth: a layout is read back as it was written, and one that is cut short, names a file outside the cache, or
// places an entry in a file it does not name, is no layout (the base is then made again from the package).
TEST(a_layout_reads_back_and_one_that_does_not_add_up_is_refused)
{
    const fs::path D = Fresh3("layout");
    Build::Layout L, Back;
    L.Files = { { "bytes-a.0", 1000 }, { "bytes-b.3", 77 } };
    for (uint64_t K = 0; K < 5000; ++K) { Build::Layout::Place X; X.File = static_cast<uint32_t>(K % 2); X.At = K * 3; if (K % 3) { X.HashFile = static_cast<uint32_t>((K + 1) % 2); X.HashAt = K * 8; } L.At.push_back(X); }
    std::string Err;
    const std::string P = (D / "x.lay").string();
    CHECK(Build::WriteLayout(P, L, &Err));
    CHECK(Build::ReadLayout(P, &Back));
    CHECK(Back.Files == L.Files && Back.At == L.At);
    Build::Layout Names;
    CHECK(Build::ReadLayout(P, &Names, true) && Names.Files == L.Files && Names.At.empty());
    std::ifstream In(P, std::ios::binary);
    const std::string Bytes((std::istreambuf_iterator<char>(In)), {});
    auto Refused = [&](std::string B) { std::ofstream(D / "bad.lay", std::ios::binary) << B; Build::Layout X; return !Build::ReadLayout((D / "bad.lay").string(), &X); };
    CHECK(Refused(Bytes.substr(0, Bytes.size() - 8)));                    // cut short
    CHECK(Refused(Bytes + std::string(16, '\0')));                        // more than it counts
    { std::string B = Bytes; B[0] = 'X'; CHECK(Refused(B)); }             // not a layout
    { std::string B = Bytes; B[Bytes.size() - 32] = 9; CHECK(Refused(B)); }   // an entry in a file it does not name
    { std::string B = Bytes; B[Bytes.size() - 16] = 9; CHECK(Refused(B)); }   // its hashes in a file it does not name
    { Build::Layout Out2 = L; Out2.Files[0].first = "../x"; CHECK(Build::WriteLayout((D / "o.lay").string(), Out2, &Err)); Build::Layout X; CHECK(!Build::ReadLayout((D / "o.lay").string(), &X)); }
    CHECK(!Build::ReadLayout((D / "none.lay").string(), &Back));
    fs::remove_all(D);
}

// ---------------------------------------------------------------------------------------------------------------
// The builder end to end: folders committed, the deltas proven from the package folder alone.
#include "commit.h"
#include "store.h"
#include "d3proof.h"

namespace {
void Put3(const fs::path &P, const std::string &B) { std::error_code Ec; fs::create_directories(P.parent_path(), Ec); std::ofstream(P, std::ios::binary) << B; }
std::string Noise3(size_t N, unsigned Seed) { std::string S(N, '\0'); uint32_t X = Seed * 2654435761u + 1; for (char &C : S) { X = X * 1664525u + 1013904223u; C = static_cast<char>(X >> 24); } return S; }
std::string Slurp3(const fs::path &P) { std::ifstream I(P, std::ios::binary); return std::string(std::istreambuf_iterator<char>(I), {}); }
}

TEST(a_chain_of_commits_is_proven_from_its_package_folder_alone_by_map_and_by_records)
{
    const fs::path R = Fresh3("commits");
    const std::string Big = Noise3(300000, 7);
    Put3(R / "v0/readme.txt", "hello, world\n");
    Put3(R / "v0/data/big.bin", Big);
    Put3(R / "v0/data/small.bin", Noise3(900, 3));
    auto Store = Build::Table::Open((R / "store").string());
    CHECK(Store != nullptr);
    Build::CommitOptions O; O.FlatCache = (R / "flat").string();
    Build::CommitResult R0, R1, R2;
    std::string Err;
    const bool Ok0 = Build::CommitFolder((R / "v0").string(), (R / "pkg").string(), "v0", Store.get(), &R0, &Err, O);
    if (!Ok0) std::fprintf(stderr, "    v0: %s\n", Err.c_str());
    CHECK(Ok0);
    if (!Ok0) return;
    // v1: the big file changed in the middle, the small one renamed, a new file, the readme gone
    std::string Big1 = Big; Big1.replace(150000, 10, "0123456789");
    Put3(R / "v1/data/big.bin", Big1);
    Put3(R / "v1/data/renamed.bin", Noise3(900, 3));
    Put3(R / "v1/new.txt", "brand new\n");
    O.Parent = R0.Node;
    const bool Ok1 = Build::CommitFolder((R / "v1").string(), (R / "pkg").string(), "v1", Store.get(), &R1, &Err, O);
    if (!Ok1) std::fprintf(stderr, "    v1: %s\n", Err.c_str());
    CHECK(Ok1);
    if (!Ok1) return;
    // v2: nothing but one byte of the big file
    Big1[10] ^= 1;
    Put3(R / "v2/data/big.bin", Big1);
    Put3(R / "v2/data/renamed.bin", Noise3(900, 3));
    Put3(R / "v2/new.txt", "brand new\n");
    O.Parent = R1.Node;
    const bool Ok2 = Build::CommitFolder((R / "v2").string(), (R / "pkg").string(), "v2", Store.get(), &R2, &Err, O);
    if (!Ok2) std::fprintf(stderr, "    v2: %s\n", Err.c_str());
    CHECK(Ok2);
    if (!Ok2) return;
    Build::D3::Prover P;
    for (const std::string &N : { R0.Node, R1.Node, R2.Node })
    {
        Build::D3::Prover::Result Res;
        std::string PErr;
        const bool Ok = P.Node(N, &Res, PErr);
        if (!Ok) std::fprintf(stderr, "    proof of %s: %s\n", N.c_str(), PErr.c_str());
        CHECK(Ok);
    }
    // the child's record: the changed file is its parent's file by path and a few new bytes; the renamed one its old name
    delta3::Reader Rd;
    const auto Rec = Rd.record(R1.Unit, Err);
    CHECK(Rec != nullptr);
    if (Rec)
    {
        const std::string T = delta3::RecordText(*Rec);
        CHECK(T.find("data/renamed.bin\t=\t/data/small.bin\t0..900\n") != std::string::npos);
        CHECK(T.find("data/big.bin\t=\t/data/big.bin\t0..") != std::string::npos);
        CHECK(T.find("\nreadme.txt\t-\n") != std::string::npos);             // (gone: the record says so, as the node does)
        CHECK(R1.UnitBytes < 20000);                                        // (300,000 bytes changed by ten: a few new bytes)
    }
    // through the map, the files of v2 are the folder's
    std::vector<delta3::Listed> Ls;
    CHECK(delta3::List(R2.Unit, R2.NodeCid, Ls, Err));
    CHECK_EQ(Ls.size(), size_t(3));                                         // (data/big.bin, data/renamed.bin, new.txt)
    for (const delta3::Listed &L : Ls)
        if (L.kind == 0) CHECK_EQ(All(Rd.openListed(L, Err)), Slurp3(R / "v2" / L.path));
}

// A delta over a file (a disc image): its record names the file by CID and size, no name; the reader finds it beside
// the delta by its size and knows it by the pieces the delta holds, whatever it is called, and checks every piece a read
// touches. (Teeth: a reader that takes the first file of that size, or reads without checking, fails one of these.)
TEST(a_delta_over_a_file_finds_it_by_its_pieces_and_checks_what_it_reads)
{
    const fs::path D = Fresh3("filebase");
    std::string Err;
    std::string Img(5 * 262144 - 1000, '\0');                                 // (five pieces, the last short)
    { uint32_t X = 12345; for (auto &C : Img) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); } }
    auto Digests = [](const std::string &B) {
        std::vector<std::array<unsigned char, 32>> Ds((B.size() + 262143) / 262144);
        for (size_t I = 0; I < Ds.size(); ++I) vg_sha256_of(B.data() + I * 262144, std::min<size_t>(262144, B.size() - I * 262144), Ds[I].data());
        return Ds;
    };
    const std::string Sz = std::to_string(Img.size());
    const std::string Record = "VGDELTA 3\nnode\tbafkreinode\nbase\tfile\tbafkreidisc\t" + Sz + "\n\na\t=\t/\t100..300000\tnew\t0..4\nb\t=\t/\t1100000..1200000\n";
    auto Make = [&](bool WithPieces, const std::string &Pieces) {
        std::vector<std::pair<std::string, std::string>> Ms{ { delta3::kRecord, delta3::Compress(Record) }, { delta3::kNew, delta3::Seekable({ "0123456789" }) },
                                                              };
        if (WithPieces) Ms.emplace_back(delta3::kPieces, Pieces);
        Zip3(D / "d.vgtz", Ms);
        return (D / "d.vgtz").string();
    };
    const std::string Good = delta3::EncodePieces("bafkreidisc", Img.size(), Digests(Img));
    std::string Decoy = Img; Decoy[5] ^= 1;                                   // the same size, another file, and first by name
    Spit3(D / "aaa-decoy.bin", Decoy);
    Spit3(D / "pressing 2 (any name).bin", Img);
    const std::string WantA = Img.substr(100, 299900) + "0123", WantB = Img.substr(1100000, 100000);
    {
        const std::string T = Make(true, Good);
        delta3::Reader Rd;
        CHECK_EQ(All(Rd.openByRecord(T, "a", Err)), WantA);                    // (by the record: "/" is the file)
        CHECK_EQ(All(Rd.openByRecord(T, "b", Err)), WantB);
        {   // (and flattened: the map's parts of "a" are a range of the file and four new bytes)
            std::string FE;
            const auto Fm = Rd.flatten(T, FE);
            CHECK(Fm != nullptr);
            if (Fm) { CHECK_EQ(All(Rd.openFlat(Fm, "a", FE)), WantA); CHECK_EQ(All(Rd.openFlat(Fm, "b", FE)), WantB); CHECK(Rd.openFlat(Fm, "nope", FE) == nullptr); }
        }
        std::string Fc; uint64_t Fs = 0; std::vector<std::array<unsigned char, 32>> Ds;
        CHECK(Rd.pieces(T, Fc, Fs, Ds, Err) && Fc == "bafkreidisc" && Fs == Img.size() && Ds == Digests(Img));
    }
    {   // a byte wrong in a piece nothing looked at when the file was found: the read that touches it fails, the others do not
        std::string Bad = Img; Bad[262144 + 77] ^= 0x40;
        Spit3(D / "pressing 2 (any name).bin", Bad);
        delta3::Reader Rd;
        std::string FE;
        const auto Fm = Rd.flatten(Make(true, Good), FE);
        CHECK(Fm != nullptr);
        const auto A = Fm ? Rd.openFlat(Fm, "a", FE) : nullptr;                // (bytes 100..300000: pieces 0 and 1)
        std::string G(1000, '\0');
        CHECK(A != nullptr && !A->preadAll(G.data(), G.size(), 262144));
        if (Fm) CHECK_EQ(All(Rd.openFlat(Fm, "b", FE)), WantB);                // (piece 4 only)
        Spit3(D / "pressing 2 (any name).bin", Img);
    }
    {   // no pieces: the file cannot be known, and is not read
        delta3::Reader Rd;
        const auto S = Rd.openByRecord(Make(false, ""), "a", Err); std::string G(10, '\0');
        CHECK(S && !S->preadAll(G.data(), G.size(), 0) && Rd.lastReadError().find("holds the pieces") != std::string::npos);
    }
    {   // pieces that are not as many as the file's size makes
        auto Ds = Digests(Img); Ds.pop_back();
        delta3::Reader Rd;
        CHECK(Rd.openByRecord(Make(true, delta3::EncodePieces("bafkreidisc", Img.size(), Ds)), "a", Err) == nullptr && Err.find("as many") != std::string::npos);
    }
    {   // the file gone: it says which file, by what it is
        fs::remove(D / "pressing 2 (any name).bin");
        delta3::Reader Rd;
        const auto S = Rd.openByRecord(Make(true, Good), "a", Err); std::string G(10, '\0');
        CHECK(S && !S->preadAll(G.data(), G.size(), 0) && Rd.lastReadError().find("bafkreidisc") != std::string::npos && Rd.lastReadError().find("not beside it") != std::string::npos);
    }
}

// The adversary's review of 22 December: what a hostile delta must not do to the reader.
TEST(a_delta3_that_would_crash_or_hang_the_reader_is_refused)
{
    const fs::path D = Fresh3("hostile");
    std::string Err;
    const std::string New = delta3::Seekable({ "0123456789" });
    auto Put = [&](const std::string &Record) {
        Zip3(D / "a.vgtz", { { delta3::kRecord, delta3::Compress(Record) }, { delta3::kNew, New } });
        return (D / "a.vgtz").string();
    };
    const std::string Head = "VGDELTA 3\nnode\tbafkreinode\n\n";
    const std::string Rec = Head + "f\t=\tnew\t0..4\n";
    {   // a ring of records: a is b, b is a; and with two pieces each, which doubled at every step
        const std::string T = Put(Head + "a\t=\t./b\t0..1\t./b\t0..1\nb\t=\t./a\t0..1\t./a\t0..1\n");
        delta3::Reader Rd;
        // (the walk gives up after its steps; the map refuses the ring outright)
        const auto S = Rd.openByRecord(T, "a", Err); std::string G(2, '\0');
        CHECK(!S || !S->preadAll(G.data(), 2, 0));
        std::string FE;
        CHECK(Rd.flatten(T, FE) == nullptr && FE.find("made of itself") != std::string::npos);
    }
    {   // a record whose base is itself: a path it does not list is asked of itself, for ever
        const std::string T = Put("VGDELTA 3\nnode\tbafkreinode\nbase\tnode\tbafkreinode\n\nf\t=\tnew\t0..4\n");
        delta3::Reader Rd;
        CHECK(Rd.openByRecord(T, "g", Err) == nullptr && Err.find("made of itself") != std::string::npos);
        auto B = Rd.openByRecord(T, "f", Err); std::string G(4, '\0');
        CHECK(B && B->preadAll(G.data(), 4, 0) && G == "0123");
        std::string FE;
        CHECK(Rd.flatten(T, FE) == nullptr && FE.find("ring") != std::string::npos);
    }
    {   // a container closed from more inputs than any has, from itself, from what nothing makes; one with no size
        std::string Many = Head + "c\t=\tZIP/4\t9";
        for (int K = 0; K < 70; ++K) Many += "\tf";
        Many += "\nf\t=\tnew\t0..4\n";
        delta3::Reader Rd;
        std::string FE;
        CHECK(Rd.flatten(Put(Many), FE) == nullptr && FE.find("inputs no container has") != std::string::npos);
        delta3::Reader Rd2;
        CHECK(Rd2.flatten(Put(Head + "c\t=\tZIP/4\t9\tc\tf\nf\t=\tnew\t0..4\n"), FE) == nullptr && FE.find("closed from itself") != std::string::npos);
        delta3::Reader Rd3;
        CHECK(Rd3.flatten(Put(Head + "c\t=\tZIP/4\t9\tf\tnowhere\nf\t=\tnew\t0..4\n"), FE) == nullptr && FE.find("which nothing makes") != std::string::npos);
        delta3::Reader Rd4;
        CHECK(Rd4.flatten(Put(Head + "c\t=\tZIP/4\tf\tf\nf\t=\tnew\t0..4\n"), FE) == nullptr && FE.find("size") != std::string::npos);
        delta3::Record Q;
        CHECK(!delta3::ParseRecord(Head + "c\t=\tZIP/4\tf\tf\nf\t=\tnew\t0..4\n", Q, FE));
    }
    {   // a copy from what its base does not have, past the end of what it has, and a removal: the map says which
        Zip3(D / "base.vgtz", { { delta3::kRecord, delta3::Compress("VGDELTA 3\nnode\tbafkreibase\n\nf\t=\tnew\t0..4\ng\t=\tnew\t4..8\n") }, { delta3::kNew, New } });
        auto Child = [&](const std::string &Lines) {
            Zip3(D / "child.vgtz", { { delta3::kRecord, delta3::Compress("VGDELTA 3\nnode\tbafkreichild\nbase\tnode\tbafkreibase\n\n" + Lines) }, { delta3::kNew, New } });
            return (D / "child.vgtz").string();
        };
        std::string FE;
        { delta3::Reader Rd; CHECK(Rd.flatten(Child("h\t=\t/nope\t0..2\n"), FE) == nullptr && FE.find("nope") != std::string::npos && FE.find("does not have") != std::string::npos); }
        { delta3::Reader Rd; CHECK(Rd.flatten(Child("h\t=\t/f\t0..9\n"), FE) == nullptr && FE.find("past the end") != std::string::npos); }
        {   // g gone, h a copy of f, a folder, a link: the version is f, h, the folder and the link
            delta3::Reader Rd;
            const auto Fm = Rd.flatten(Child("d/\ng\t-\nh\t=\t/f\t1..3\nl\t->\tf\n"), FE);
            CHECK(Fm != nullptr);
            std::vector<delta3::Listed> Ls;
            if (Fm) { CHECK(Rd.flatList(Fm, Ls, FE)); CHECK_EQ(Ls.size(), size_t(4)); CHECK(Rd.openFlat(Fm, "g", FE) == nullptr); CHECK_EQ(All(Rd.openFlat(Fm, "h", FE)), std::string("12")); }
            if (Ls.size() == 4) { CHECK(Ls[0].path == "d" && Ls[0].kind == 1); CHECK(Ls[1].path == "f" && Ls[1].size == 4); CHECK(Ls[2].path == "h" && Ls[2].size == 2); CHECK(Ls[3].path == "l" && Ls[3].kind == 2 && Ls[3].target == "f"); }
        }
        {   // a file where a link was, a link where a file was: whatever the path was before, it is the last thing said
            delta3::Reader Rd;
            Zip3(D / "base.vgtz", { { delta3::kRecord, delta3::Compress("VGDELTA 3\nnode\tbafkreibase\n\nf\t=\tnew\t0..4\nl\t->\tf\n") }, { delta3::kNew, New } });
            const auto Fm = Rd.flatten(Child("f\t->\tl\nl\t=\tnew\t0..3\n"), FE);
            CHECK(Fm != nullptr);
            std::vector<delta3::Listed> Ls;
            if (Fm) { CHECK(Rd.flatList(Fm, Ls, FE)); CHECK_EQ(Ls.size(), size_t(2)); }
            if (Ls.size() == 2) { CHECK(Ls[0].path == "f" && Ls[0].kind == 2 && Ls[0].target == "l"); CHECK(Ls[1].path == "l" && Ls[1].kind == 0 && Ls[1].size == 3); }
        }
    }
    {   // records fourteen thousand deep (a file changed in each of that many versions is as deep): read; and a file
        // that is twice a file that is twice a file, thirty times: 2^30 parts, refused by the map long before
        std::string Deep = Head;
        char Name[16];
        for (int K = 0; K < 14000; ++K) { std::snprintf(Name, sizeof Name, "a%05d", K); Deep += Name; std::snprintf(Name, sizeof Name, "a%05d", K + 1); Deep += std::string("\t=\t./") + Name + "\t0..1\n"; }
        Deep += "a14000\t=\tnew\t3..4\n";
        const std::string T = Put(Deep);
        delta3::Reader Rd;
        auto B = Rd.openByRecord(T, "a00000", Err); std::string G(1, '\0');
        CHECK(B && B->preadAll(G.data(), 1, 0) && G == "3");
        {   // (and flattened: fourteen thousand entries each made of the next, without recursion)
            std::string FE;
            const auto Fm = Rd.flatten(T, FE);
            CHECK(Fm != nullptr);
            if (Fm) CHECK_EQ(All(Rd.openFlat(Fm, "a00000", FE)), std::string("3"));
        }
        std::string Twice = Head;
        std::vector<uint64_t> Sz(31, 3);                                       // (b30 is three bytes; each above it twice the next and one)
        for (int K = 29; K >= 0; --K) Sz[K] = 2 * Sz[K + 1] + 1;
        for (int K = 0; K < 30; ++K)
        {
            std::snprintf(Name, sizeof Name, "b%02d", K); Twice += Name;
            std::snprintf(Name, sizeof Name, "b%02d", K + 1);
            const std::string Whole = std::string("\t./") + Name + "\t0.." + std::to_string(Sz[K + 1]);
            Twice += "\t=" + Whole + "\tzero\t0..1" + Whole + "\n";
        }
        Twice += "b30\t=\tnew\t0..1\tzero\t0..1\tnew\t2..3\n";
        delta3::Reader Rd4;
        // (the walk reads only what is asked: one byte of two billion costs thirty steps; the map, which would hold
        // every part of every entry, refuses lists that double)
        const std::string Tw = Put(Twice);
        const auto S = Rd4.openByRecord(Tw, "b00", Err); std::string G1(1, '\0');
        CHECK(S && S->size() == Sz[0] && S->preadAll(G1.data(), 1, 0) && G1 == "0");
        std::string FE;
        CHECK(Rd4.flatten(Tw, FE) == nullptr && FE.find("more parts") != std::string::npos);
    }
    {   // a record a real one's size: its head is read from its first block alone (the verify's regression: its node
        // was read from the first 4 KB, where a block of zstd rarely ends)
        std::string Real = Head;
        uint32_t X = 12345;                                                     // (names that do not compress to nothing)
        Real += "dir/f00002.dat\t=\tnew\t2..6\n";
        for (int K = 0; K < 3000; ++K) { char Nm[48]; X = X * 1664525u + 1013904223u; std::snprintf(Nm, sizeof Nm, "dir/g%05d-%08x.dat", K, X); Real += std::string(Nm) + "\t=\tnew\t" + std::to_string(K % 6) + ".." + std::to_string(K % 6 + 4) + "\n"; }
        Zip3(D / "big.vgtz", { { delta3::kRecord, delta3::Compress(Real) }, { delta3::kNew, New } });
        CHECK(delta3::Compress(Real).size() > 4096);
        delta3::Reader Rd;
        auto B = Rd.openByRecord((D / "big.vgtz").string(), "dir/f00002.dat", Err, "bafkreinode"); std::string G(4, '\0');
        CHECK(B && B->preadAll(G.data(), 4, 0) && G == "2345");
        delta3::Record Hd;
        CHECK(Rd.head((D / "big.vgtz").string(), Hd, Err) && Hd.node == "bafkreinode");
        // ... and a storage of a node is found by what its head says, never by its name
        CHECK_EQ(Rd.storageOf(D.string(), "bafkreinode", Err), (D / "big.vgtz").string());   // (the one this reader has opened; a.vgtz is of it too)
        CHECK(Rd.storageOf(D.string(), "bafkreiother", Err).empty());
    }
    {   // a delta is one node's: asked for as another's, it is not taken
        Zip3(D / "r.vgtz", { { delta3::kRecord, delta3::Compress(Rec) }, { delta3::kNew, New } });
        delta3::Reader Rd;
        CHECK(Rd.openByRecord((D / "r.vgtz").string(), "f", Err, "bafkreiother") == nullptr && Err.find("bafkreiother") != std::string::npos);
        CHECK(delta3::IsDelta((D / "r.vgtz").string()));
        // a head that does not end, a second base, a head line that is none
        delta3::Record Q; size_t Body = 0;
        CHECK(!delta3::ParseHead("VGDELTA 3\nnode\tbafkreinode\n", Q, Body, Err));
        delta3::Record Q2;
        CHECK(!delta3::ParseHead("VGDELTA 3\nnode\tbafkreinode\nbase\tnode\tbafkreia\nbase\tnode\tbafkreib\n\n", Q2, Body, Err));
        delta3::Record Q3;
        CHECK(!delta3::ParseHead("VGDELTA 3\nnode\tbafkreinode\nplugin\tZIP\t4\n\n", Q3, Body, Err));
    }
    fs::remove_all(D);
}

// A file a node lists under a WHEN branch, unchanged from its base, still gets an entry: the launch numbers every
// listed file (Node10::EntryNumbers), so one left out would shift every entry after it (the review's H4).
TEST(a_listed_file_unchanged_from_the_base_keeps_its_number)
{
    const fs::path Dir = Fresh3("listed-stays");
    //(k.cfg is the file of the node's first WHEN branch: its address there is "%WHEN1%/k.cfg")
    const std::string RootNode = R"({"LABEL":"root","FILES":{"a.txt":[5,"cidA"]},"WHEN":{"%k%==1":{"FILES":{"k.cfg":[3,"cidK"]}}}})", RootCid = Cid3(RootNode);
    V3 Root(Dir, RootNode);
    const uint32_t K = Root.Part("%WHEN1%/k.cfg", "cidK", 3), A = Root.Part("a.txt", "cidA", 5);
    CHECK(Root.Resolve());
    Root.P.SetPieces(K, { { Build::Piece::New, 0, 0, 3 } });
    Root.P.SetPieces(A, { { Build::Piece::New, 0, 3, 8 } });
    CHECK(Root.Write("v0"));
    CHECK_EQ(Root.Err, std::string());
    CHECK_EQ(Root.Node.Cid, RootCid);
    // the child changes a.txt and lists the same WHEN block again; the commit looked at both files
    const std::string ChildNode = R"({"LABEL":"child","TAKE":{")" + RootCid + R"(":true},"FILES":{"a.txt":[2,"cidA2"]},"WHEN":{"%k%==1":{"FILES":{"k.cfg":[3,"cidK"]}}}})";
    V3 Child(Dir, ChildNode, Root.Ix);
    const uint32_t K2 = Child.Part("%WHEN1%/k.cfg", "cidK", 3), A2 = Child.Part("a.txt", "cidA2", 2);
    CHECK(Child.Resolve());
    CHECK(Child.P.Parts[K2].How == Build::Part::Stays);
    Child.P.SetPieces(A2, { { Build::Piece::New, 0, 0, 2 } });
    CHECK(Child.Write("v1"));
    CHECK_EQ(Child.Err, std::string());
    CHECK_EQ(Child.NodeFile, ChildNode);
    CHECK_EQ(Unz3(Child.RecordZ), std::string("VGDELTA 3\nnode\t" + Cid3(ChildNode) + "\nbase\tnode\t" + RootCid + "\n\n%WHEN1%/k.cfg\t=\t/%WHEN1%/k.cfg\t0..3\na.txt\t=\tnew\t0..2\n"));
    // a folder the node removes: everything under it leaves the index (a child may not copy from what its base lost)
    //(the fixture's own removal of everything at "%WHEN1%": no node says that of a branch, so its node only lists a.txt)
    const std::string GoneNode = R"({"LABEL":"gone","TAKE":{")" + RootCid + R"(":true},"FILES":{"a.txt":[2,"cidA2"]}})";
    V3 Gone(Dir, GoneNode, Root.Ix);
    const uint32_t A3 = Gone.Part("a.txt", "cidA2", 2);
    Gone.Node.Gone = { "%WHEN1%" };
    CHECK(Gone.Resolve());
    Gone.P.SetPieces(A3, { { Build::Piece::New, 0, 0, 2 } });
    CHECK(Gone.Write("v2"));
    std::string Err;
    const auto X = Build::Anchor::Open(Gone.Ix, &Err);
    CHECK(X != nullptr);
    if (X) CHECK_EQ(X->Find("%WHEN1%/k.cfg"), Build::Anchor::None);
    CHECK_EQ(Unz3(Gone.RecordZ), std::string("VGDELTA 3\nnode\t" + Cid3(GoneNode) + "\nbase\tnode\t" + RootCid + "\n\n%WHEN1%/k.cfg\t-\na.txt\t=\tnew\t0..2\n"));
}

// Teeth: a record written an entry at a time, to a file, then compressed from that file, is the frame of its whole
// text: its size said in the frame's head (a reader sizes its buffer by it), every entry in it, none twice (RecordHead,
// AppendEntry, WriteDelta: how the builder writes a record of many MiB without ever holding it).
TEST(a_record_written_an_entry_at_a_time_is_its_whole_text)
{
    using P = delta3::Piece;
    delta3::Record R; R.node = "bafkreibig"; R.base = 'n'; R.baseCid = "bafkreibase"; R.plain = true; R.roots = { "", "%GameDir%" };
    for (int K = 0; K < 60000; ++K)
    {
        char Nm[64]; std::snprintf(Nm, sizeof Nm, "dir/%05d/a file with a longer name %08x.dat", K, static_cast<unsigned>(K) * 2654435761u);
        R.entries.push_back(En(Nm, 7, { Pc(P::New, static_cast<uint64_t>(K) * 7, static_cast<uint64_t>(K) * 7 + 3), Pc(P::Base, 0, 4, "old/thing.dat") }));
    }
    { delta3::Entry G; G.path = "zz gone"; G.kind = 3; R.entries.push_back(G); }
    { delta3::Entry F; F.path = "zz/folder"; F.kind = 1; R.entries.push_back(F); }
    { delta3::Entry L; L.path = "zz/link"; L.kind = 2; L.target = "../dir"; R.entries.push_back(L); }
    const std::string T = delta3::RecordText(R);
    CHECK(T.size() > (3u << 20));
    const fs::path D = Fresh3("record-file");
    {
        std::ofstream O(D / "RECORD.txt", std::ios::binary);
        std::string Buf = delta3::RecordHead(R);
        for (const delta3::Entry &E : R.entries) { delta3::AppendEntry(Buf, E); if (Buf.size() > 100000) { O << Buf; Buf.clear(); } }
        O << Buf;
    }
    // (compressed straight into the delta's file: its member's header, written over the room left for it, says the
    // size and the CRC of what followed it)
    std::string Err;
    CHECK(Build::WriteDelta((D / "v.vgtz").string(), (D / "RECORD.txt").string(), {}, 0, 19, 2, &Err));
    CHECK_EQ(Err, std::string());
    {   // (a record over what a reader takes is refused at the writing, with its size: BioShock Infinite's was found
        // by the proof an hour later, 28 December)
        std::string Big;
        CHECK(!Build::WriteDelta((D / "big.vgtz").string(), (D / "RECORD.txt").string(), {}, 0, 19, 2, &Big, 1u << 20));
        CHECK(Big.find("MiB of text") != std::string::npos && !fs::exists(D / "big.vgtz"));
    }
    std::ifstream F(D / "v.vgtz", std::ios::binary);
    const std::string Zip((std::istreambuf_iterator<char>(F)), {});
    auto Le4 = [&](size_t At) { uint32_t V = 0; for (int I = 0; I < 4; ++I) V |= static_cast<uint32_t>(static_cast<unsigned char>(Zip[At + I])) << (8 * I); return V; };
    CHECK(Zip.size() > 44 && Le4(0) == 0x04034b50u && Zip.compare(30, 14, "RECORD.txt.zst") == 0);
    if (Zip.size() <= 44) return;
    CHECK_EQ(Le4(18), Le4(22));                                             // (stored: both sizes are its size)
    const std::string Z = Zip.substr(44, Le4(18));
    CHECK_EQ(Le4(14), Build::Crc32(0, Z.data(), Z.size()));
    CHECK_EQ(Le4(44 + Z.size()), 0x02014b50u);                              // (the directory follows: one member, no new bytes)
    CHECK_EQ(ZSTD_getFrameContentSize(Z.data(), Z.size()), static_cast<unsigned long long>(T.size()));
    CHECK_EQ(ZSTD_findFrameCompressedSize(Z.data(), Z.size()), Z.size());
    CHECK(Unz3(Z) == T);
    delta3::Record Back;
    CHECK(delta3::ParseRecord(Unz3(Z), Back, Err));
    CHECK_EQ(Back.entries.size(), R.entries.size());
    fs::remove_all(D);
}

// Teeth: the anchor index is a file read back by a later build: one cut short, changed or out of order is refused where
// it is opened, never followed (every offset checked: Anchor::Open), and a writer given addresses out of order refuses.
TEST(an_anchor_index_reads_back_and_one_that_does_not_add_up_is_refused)
{
    const fs::path D = Fresh3("anchor-file");
    const std::string Ix = (D / "a.idx").string();
    std::string Err;
    {
        Build::AnchorWriter W(Ix, "bafkreinode", 1u << 16);
        // (' ' sorts before '#': what is under "A" is not everything that starts with it)
        CHECK(W.Add("A", "cid1", 10, true));
        CHECK(W.Add("A b", "cid2", 3, true));
        CHECK(W.Add("A#Z", "cid3", 20, false));
        CHECK(W.Add("A#Z:x", "cid2", 3, false));
        CHECK(W.Add("A$", "cid4", 0, true));
        CHECK(W.Add("B", "cid5", 7, true));
        CHECK(W.Finish(&Err));
    }
    const auto X = Build::Anchor::Open(Ix, &Err);
    CHECK(X != nullptr);
    if (!X) return;
    CHECK_EQ(X->Count(), size_t(6));
    CHECK_EQ(X->FlatSize(), uint64_t(20));
    CHECK_EQ(X->LaidCount(), size_t(4));
    CHECK_EQ(X->Find("A b"), size_t(1));
    CHECK_EQ(X->Find("A "), Build::Anchor::None);
    CHECK_EQ(X->Under("A").first, size_t(2));
    CHECK_EQ(X->Under("A").second, size_t(4));
    CHECK_EQ(X->FindCid("cid2"), size_t(1));                                // (the first address that holds it)
    CHECK_EQ(X->FindCid("cid9"), Build::Anchor::None);
    CHECK_EQ(X->At(3).Cid, std::string_view("cid2"));
    CHECK_EQ(X->At(5).FlatAt, uint64_t(13));
    CHECK_EQ(X->Laid(X->LaidBefore(0)), size_t(0));
    CHECK_EQ(X->Laid(X->LaidBefore(12)), size_t(1));
    CHECK_EQ(X->Laid(X->LaidBefore(13)), size_t(5));                        // (the empty entry laid at 13 is before it: the last that starts there)
    CHECK_EQ(X->Lower("A#"), size_t(2));
    CHECK_EQ(X->Lower("C"), size_t(6));
    // a writer given an address out of order, or the same one twice, refuses, and writes nothing
    {
        Build::AnchorWriter W((D / "b.idx").string(), "n", 16);
        CHECK(W.Add("b", "c", 1, true));
        CHECK(!W.Add("a", "c", 1, true));
        CHECK(!W.Finish(&Err));
        Build::AnchorWriter W2((D / "c.idx").string(), "n", 16);
        CHECK(W2.Add("a", "c", 1, true));
        CHECK(!W2.Add("a", "c", 1, true));
        // (room was left for so many entries: one more would run into the addresses)
        Build::AnchorWriter W3((D / "d.idx").string(), "n", 1);
        CHECK(W3.Add("a", "c", 1, true));
        CHECK(!W3.Add("b", "c", 1, true));
        CHECK(!W3.Finish(&Err));
    }
    CHECK(!fs::exists(D / "d.idx") && !fs::exists(D / "d.idx.tmp"));
    {   // (exactly as many as there was room for, past a page of them; and none at all)
        Build::AnchorWriter W4((D / "e.idx").string(), "n", 500);
        for (int I = 0; I < 500; ++I) CHECK(W4.Add("f" + std::to_string(1000 + I), "c" + std::to_string(I), 2, I % 2 == 0));
        W4.SetNode("bafkreianothernodeslongername");
        CHECK(W4.Finish(&Err));
        const auto Y = Build::Anchor::Open((D / "e.idx").string(), &Err);
        CHECK(Y && Y->Count() == 500 && Y->Node() == "bafkreianothernodeslongername" && Y->At(499).Addr == "f1499" && Y->At(499).Cid == "c499" && Y->FlatSize() == 500);
        CHECK(Y && Y->FindCid("c321") == 321);
        {   // the store's copy of one with room for many more: read back the same, and the room is a hole there too
            Build::AnchorWriter W6((D / "g.idx").string(), "n", 200000);
            for (int I = 0; I < 500; ++I) CHECK(W6.Add("f" + std::to_string(1000 + I), "c" + std::to_string(I), 2, true));
            CHECK(W6.Finish(&Err));
            const auto St = Build::Table::Open((D / "store").string(), &Err);
            CHECK(St && Build::StoreAnchor(*St, "some-node", (D / "g.idx").string(), &Err) && Build::FetchAnchor(*St, "some-node", (D / "h.idx").string(), &Err));
            CHECK(!Build::FetchAnchor(*St, "another-node", (D / "i.idx").string(), &Err));
            const auto Bytes = [](const fs::path &P) { std::ifstream F(P, std::ios::binary); return std::string((std::istreambuf_iterator<char>(F)), {}); };
            CHECK_EQ(fs::file_size(D / "g.idx"), fs::file_size(D / "h.idx"));
            CHECK(Bytes(D / "g.idx") == Bytes(D / "h.idx"));
            CHECK(fs::file_size(D / "h.idx") > (6u << 20));
            struct stat S0{};
            CHECK(::stat((D / "h.idx").c_str(), &S0) == 0 && S0.st_blocks * 512 < (1 << 20));
        }
        Build::AnchorWriter W5((D / "f.idx").string(), "n", 0);
        CHECK(W5.Finish(&Err));
        const auto Z = Build::Anchor::Open((D / "f.idx").string(), &Err);
        CHECK(Z && Z->Count() == 0);
    }
    CHECK(!fs::exists(D / "b.idx"));
    // the file changed: each of these is refused at Open
    std::string Good;
    { std::ifstream F(Ix, std::ios::binary); Good.assign((std::istreambuf_iterator<char>(F)), {}); }
    auto Opens = [&](const std::string &Bytes) {
        const std::string P = (D / "bad.idx").string();
        { std::ofstream O(P, std::ios::binary | std::ios::trunc); O << Bytes; }
        std::string E2;
        return Build::Anchor::Open(P, &E2) != nullptr;
    };
    CHECK(Opens(Good));
    CHECK(!Opens(Good.substr(0, Good.size() - 1)));                        // cut short
    CHECK(!Opens(Good.substr(0, 40)));
    CHECK(!Opens(std::string()));
    { std::string B = Good; B[0] = 'X'; CHECK(!Opens(B)); }                 // not one
    { std::string B = Good; B[8] = static_cast<char>(B[8] + 1); CHECK(!Opens(B)); }      // one more entry than the file holds
    { std::string B = Good; B[9] = '\x7f'; CHECK(!Opens(B)); }             // a count past the file
    { std::string B = Good; B[32] = static_cast<char>(B[32] + 1); CHECK(!Opens(B)); }    // a flat size its entries do not add up to
    { std::string B = Good; B[40] = 1; CHECK(!Opens(B)); }                 // the addresses not at a page
    { std::string B = Good; B[41] = 0; B[42] = 0; CHECK(!Opens(B)); }      // the addresses in the head's page
    { std::string B = Good; B[45] = 1; CHECK(!Opens(B)); }                 // the addresses past the file
    // (the entries start at the second page. Each is 32 bytes: where its
    // address starts, its size, its place in the flat anchor, then the lengths of its address and CID, and its flags)
    { std::string B = Good; B[4096 + 32] = '\x7f'; B[4096 + 33] = '\x7f'; CHECK(!Opens(B)); }   // the second entry's address past the strings
    { std::string B = Good; std::swap(B[4096], B[4096 + 32]); CHECK(!Opens(B)); }             // the first two entries' addresses swapped: out of order
    { std::string B = Good; B[4096 + 16] = 1; CHECK(!Opens(B)); }            // the first entry laid somewhere else
    { std::string B = Good; B[4096 + 24] = '\x7f'; B[4096 + 27] = '\x7f'; CHECK(!Opens(B)); }   // an address longer than the strings
    fs::remove_all(D);
}

// Teeth: an archive that holds a file with its own bytes (a container joined from a member that would be its copy):
// the copy would make the container of itself. The member is stored instead, and nothing else changes.
TEST(a_copy_that_would_close_a_ring_is_stored_instead)
{
    const fs::path D = Fresh3("ring");
    V3 C(D, R"({"LABEL":"ring","FILES":{"k.pak":[8,"cidK"],"other.bin":[8,"cidK"]}})");
    Build::Part K; K.Addr = "k.pak"; K.Cid = "cidK"; K.Size = 8; K.TopLen = 5;
    const uint32_t Ki = C.P.Add(std::move(K), Build::NoPart);
    Build::Part M; M.Addr = "k.pak#PAK:k.pak"; M.Cid = "cidK"; M.Size = 8; M.TopLen = 5; M.What = Build::Part::Member;
    const uint32_t Mi = C.P.Add(std::move(M), Ki);
    Build::Part G; G.Addr = "other.bin"; G.Cid = "cidK"; G.Size = 8; G.TopLen = 9;
    const uint32_t Gi = C.P.Add(std::move(G), Build::NoPart);
    C.P.Parts[Ki].How = Build::Part::Joined;
    C.P.SetPieces(Ki, { { Build::Piece::Own, Mi, 0, 8 } });
    C.Node.Files = { { "k.pak", "cidK", 8 }, { "other.bin", "cidK", 8 } };
    CHECK(C.Resolve());
    CHECK(C.P.Parts[Ki].How == Build::Part::Joined);
    CHECK(C.P.Parts[Mi].How == Build::Part::Stored);                        // (not a copy of the container it makes)
    CHECK(C.P.Parts[Gi].How == Build::Part::Copy && C.P.Parts[Gi].Ref == Ki);   // (a file outside it is its copy, as ever)
    C.P.SetPieces(Mi, { { Build::Piece::New, 0, 0, 8 } });
    CHECK(C.Write("ring"));
    CHECK_EQ(C.Err, std::string());
    const std::string T = Unz3(C.RecordZ);
    CHECK(T.find("k.pak\t=\t./k.pak#PAK:k.pak\t0..8\n") != std::string::npos);
    // the member is named by the record without its size and CID, which the node lists beside its container (25.3)
    CHECK(T.find("\nk.pak#PAK:k.pak\t=\tnew\t0..8\n") != std::string::npos);
    CHECK(T.find("\tcidK") == std::string::npos);
    // (the copy's too: a copy of a container has the container's parts under it, each the first's by its path)
    CHECK(T.find("\nother.bin#PAK:k.pak\t=\t./k.pak#PAK:k.pak\t0..8\n") != std::string::npos);
    const std::string RingNode = R"({"LABEL":"ring","FILES":{"k.pak":[8,"cidK"],"k.pak#PAK":{"k.pak":[8,"cidK"]},"other.bin":[8,"cidK"],"other.bin#PAK":{"k.pak":[8,"cidK"]}}})";
    CHECK_EQ(C.NodeFile, RingNode);
    CHECK(T.rfind("VGDELTA 3\nnode\t" + Cid3(RingNode) + "\n", 0) == 0);
    CHECK(T.find("other.bin\t=\t./k.pak\t0..8\n") != std::string::npos);
    fs::remove_all(D);
}

// Teeth (the review, 26 December): a member that is all of its container is the container's copy, and lies inside it.
// Bringing the container's parts under the copy brought the copy under itself, without end.
TEST(a_copy_inside_the_part_it_copies_brings_nothing_under_itself)
{
    const fs::path D = Fresh3("copy-inside");
    V3 C(D, R"({"LABEL":"inside","FILES":{"disc.img":[8,"cidK"]}})");
    Build::Part K; K.Addr = "disc.img"; K.Cid = "cidK"; K.Size = 8; K.TopLen = 8;
    const uint32_t Ki = C.P.Add(std::move(K), Build::NoPart);
    Build::Part M; M.Addr = "disc.img#IMG:track 1"; M.Cid = "cidK"; M.Size = 8; M.TopLen = 8; M.What = Build::Part::Member;
    const uint32_t Mi = C.P.Add(std::move(M), Ki);
    C.Node.Files = { { "disc.img", "cidK", 8 } };
    CHECK(C.Resolve());
    CHECK_EQ(C.P.Parts.size(), size_t(2));                                   // (no part made under the copy)
    CHECK(C.P.Parts[Ki].How == Build::Part::Stored && C.P.Parts[Mi].How == Build::Part::Copy);
    C.P.SetPieces(Ki, { { Build::Piece::New, 0, 0, 8 } });
    CHECK(C.Write("inside"));
    CHECK_EQ(C.Err, std::string());
    // (the member's line names it without its size and CID: the node lists them, in its container's contents)
    CHECK(Unz3(C.RecordZ).find("\ndisc.img#IMG:track 1\t=\t./disc.img\t0..8\n") != std::string::npos);
    CHECK(Unz3(C.RecordZ).find("\tcidK") == std::string::npos);
    const std::string InsideNode = R"({"LABEL":"inside","FILES":{"disc.img":[8,"cidK"],"disc.img#IMG":{"track 1":[8,"cidK"]}}})";
    CHECK_EQ(C.NodeFile, InsideNode);
    CHECK(Unz3(C.RecordZ).rfind("VGDELTA 3\nnode\t" + Cid3(InsideNode) + "\n", 0) == 0);
    fs::remove_all(D);
}

// A BASE OF ANY SIZE. Past IndexMax windows the matcher's index holds every second window, then every fourth, and so
// on: its table stays a few GiB whatever is matched, and a copy at least that many windows (and one) long is still
// found, wherever it lies. Teeth: a bound past which a base is not matched at all (there was one: 48 GiB of anchor,
// past which every later version of a game was stored unmatched; Bloodborne's first version is 80 GB decoded), a
// window found at the wrong place once windows are skipped, or a copy that is not the base's bytes.
TEST(a_base_past_the_index_s_size_is_matched_by_every_nth_window)
{
    auto Rnd = [](size_t N, uint32_t Seed) { std::string S(N, '\0'); uint32_t X = Seed * 2654435761u + 7; for (char &C : S) { X = X * 1664525u + 1013904223u; C = static_cast<char>(X >> 24); } return S; };
    auto U = [](const std::string &S) { return reinterpret_cast<const uint8_t *>(S.data()); };
    const std::string Base = Rnd(1u << 20, 5);              // 4096 windows
    // the target: new bytes, a long stretch of the base from an odd place, new bytes, another, in two stretches
    const std::string Tg = Rnd(1000, 6) + Base.substr(123457, 300000) + Rnd(777, 7) + Base.substr(700001, 200000);
    // (the base in stretches whose lengths are no multiple of a window: a stretch's windows are counted from its start)
    std::vector<std::string> Hold;
    for (size_t At = 0; At < Base.size(); At += 100003) Hold.push_back(Base.substr(At, 100003));
    std::vector<vgdelta::Span> Vb;
    for (const std::string &H : Hold) Vb.push_back({ U(H), H.size() });
    const std::vector<vgdelta::Span> Vt = { { U(Tg), 250000 }, { U(Tg) + 250000, Tg.size() - 250000 } };
    auto Run = [&](uint64_t Max, std::vector<vgdelta::Match> &M) {
        const uint64_t Was = vgdelta::IndexMax().exchange(Max);
        std::string Err;
        const bool Ok = vgdelta::MatchSegments(Vb, Vt, {}, 2, M, Err);
        vgdelta::IndexMax().store(Was);
        return Ok;
    };
    auto Made = [&](const std::vector<vgdelta::Match> &M, uint64_t *Copied) {
        std::string Out;
        uint64_t At = 0;
        *Copied = 0;
        for (const vgdelta::Match &X : M)
        {
            if (X.copy) { if (X.src + X.len > Base.size()) return std::string("a copy past the base"); Out += Base.substr(X.src, X.len); *Copied += X.len; }
            else Out += Tg.substr(At, X.len);
            At += X.len;
        }
        return Out;
    };
    std::vector<vgdelta::Match> All, Eighth, Sparse;
    uint64_t Ca = 0, Ce = 0, Cs = 0;
    CHECK(Run(1u << 28, All) && Made(All, &Ca) == Tg);
    CHECK(Ca == 500000);                                    // (every window indexed: both stretches found to the byte)
    CHECK(Run(512, Eighth) && Made(Eighth, &Ce) == Tg);     // (4096 windows over 512: every eighth)
    CHECK(Ce == 500000);                                    // (a copy of 300,000 bytes holds many eighth windows: found whole, backwards too)
    CHECK(Run(16, Sparse) && Made(Sparse, &Cs) == Tg);      // (every 256th window, 65,536 bytes apart: still found)
    CHECK(Cs == 500000);
    // a copy shorter than the step may be missed, never mistaken: the target is made either way
    const std::string Short = Rnd(500, 8) + Base.substr(300000, 3000) + Rnd(500, 9);
    const uint64_t Was = vgdelta::IndexMax().exchange(16);
    std::vector<vgdelta::Match> Ms;
    std::string Err;
    CHECK(vgdelta::MatchSegments(Vb, { { U(Short), Short.size() } }, {}, 1, Ms, Err));
    vgdelta::IndexMax().store(Was);
    std::string Out;
    uint64_t At = 0;
    for (const vgdelta::Match &X : Ms) { Out += X.copy ? Base.substr(X.src, X.len) : Short.substr(At, X.len); At += X.len; }
    CHECK(Out == Short);
}

// The same with the target as its own base (a version's files copying from the files before them), every eighth
// window indexed: a file that is an earlier file again is still a copy of it, never of itself or of a later one.
TEST(a_version_matched_over_its_own_earlier_files_by_every_nth_window)
{
    auto Rnd = [](size_t N, uint32_t Seed) { std::string S(N, '\0'); uint32_t X = Seed * 2654435761u + 7; for (char &C : S) { X = X * 1664525u + 1013904223u; C = static_cast<char>(X >> 24); } return S; };
    auto U = [](const std::string &S) { return reinterpret_cast<const uint8_t *>(S.data()); };
    const std::string Base = Rnd(300000, 21), A = Rnd(400000, 22), B = Rnd(1000, 23) + Base.substr(50001, 200000), C = Rnd(300, 24) + A.substr(1234, 350000) + Rnd(99, 25);
    const std::vector<vgdelta::Span> Vb = { { U(Base), Base.size() } }, Vt = { { U(A), A.size() }, { U(B), B.size() }, { U(C), C.size() } };
    const std::vector<uint64_t> Starts = { 0, A.size(), A.size() + B.size() };
    const std::string All = Base + A + B + C;                // (a copy's source: the base, then the version's own files)
    for (uint64_t Max : { uint64_t(1) << 28, uint64_t(512), uint64_t(64) })
    {
        const uint64_t Was = vgdelta::IndexMax().exchange(Max);
        std::vector<vgdelta::Match> M;
        std::string Err;
        CHECK(vgdelta::MatchSegments(Vb, Vt, {}, 2, M, Err, &Starts));
        vgdelta::IndexMax().store(Was);
        std::string Out;
        uint64_t At = 0, Copied = 0;
        bool Before = true;
        const std::string Tg = A + B + C;
        for (const vgdelta::Match &X : M)
        {
            if (X.copy)
            {
                // (a source lies before the file being made: in the base, or in the version's files before it)
                const uint64_t FileStart = *(std::upper_bound(Starts.begin(), Starts.end(), At) - 1);
                Before = Before && X.src + X.len <= Base.size() + FileStart;
                Out += All.substr(X.src, X.len); Copied += X.len;
            }
            else Out += Tg.substr(At, X.len);
            At += X.len;
        }
        CHECK(Out == Tg && Before);
        CHECK(Copied == 550000);                              // (B's 200,000 of the base and C's 350,000 of A, whatever the step)
    }
}
