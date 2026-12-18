// A commit (spec 29, section 4): a folder becomes one gen 10 node and the unit that makes the CIDs nothing made yet.
// The engine's own CID cache, which knows nothing of the builder, must find every file the node names made by the unit
// and checked (made and hashed); a second commit of the same bytes must need no storage at all; and the same folder
// must give the same bytes twice.
#include "vgtest.h"
#include "cid.h"
#include "cidcache.h"
#include "commit.h"
#include "node10.h"
#include "store.h"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

std::string Root(const char *Name)
{
    const std::string D = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") + "/vg_commit_" + Name + "_" + std::to_string(::getpid());
    fs::remove_all(D);
    fs::create_directories(D);
    return D;
}

void Put(const std::string &Path, const std::string &Bytes)
{
    fs::create_directories(fs::path(Path).parent_path());
    std::ofstream(Path, std::ios::binary) << Bytes;
}

std::string Noise(size_t N, unsigned Seed)
{
    std::string S(N, '\0');
    uint32_t X = Seed * 2654435761u + 1;
    for (auto &C : S) { X ^= X << 13; X ^= X >> 17; X ^= X << 5; C = static_cast<char>(X); }
    return S;
}

std::string Read(const std::string &P) { std::ifstream I(P, std::ios::binary); return std::string(std::istreambuf_iterator<char>(I), {}); }

std::string MakeFolder(const std::string &R)
{
    const std::string F = R + "/src";
    Put(F + "/readme.txt", "hello\n");
    Put(F + "/empty.dat", "");
    Put(F + "/data/big.bin", Noise(3 * Cid::PieceBytes + 1234, 1));       // four pieces
    Put(F + "/data/copy.bin", Noise(3 * Cid::PieceBytes + 1234, 1));      // the same bytes: one line makes both
    Put(F + "/Data/Mixed Case.TXT", "case\n");
    Put(F + "/odd/a#b:c%d.txt", "escaped\n");
    Put(F + "/bin/run.sh", "#!/bin/sh\necho hi\n");
    fs::permissions(F + "/bin/run.sh", fs::perms::owner_exec, fs::perm_options::add);
    fs::create_directories(F + "/saves");                                  // an empty folder the game expects
    fs::create_symlink("../readme.txt", F + "/data/readme-link");
    return F;
}

} // namespace

// Teeth: a node naming a CID its unit does not make (a skipped line, a wrong add member, a seek table or zip CRC
// off by a byte), an escape missed in an address, a mode, folder or link dropped, or a node not in canonical bytes:
// each fails here, because the engine's cache, not the builder, is the judge.
TEST(commit_folder_makes_every_file_the_engine_can_produce_and_check)
{
    const std::string R = Root("make");
    const std::string F = MakeFolder(R);
    auto Store = Build::Table::Open(R + "/store");
    CHECK(Store != nullptr);
    Build::CommitResult Res;
    std::string Err;
    CHECK(Build::CommitFolder(F, R + "/pkg", "Game 1.0", Store.get(), &Res, &Err));
    CHECK(Err.empty());
    CHECK(Res.Files == 7);
    CHECK(Res.NewFiles == 6);                                              // copy.bin is big.bin's bytes
    CHECK(!Res.Unit.empty() && fs::exists(Res.Unit));

    const std::string Bytes = Read(Res.Node);
    const auto Node = nlohmann::ordered_json::parse(Bytes);
    CHECK(Node10::Check(Node).empty());
    CHECK(Node10::Canonical(Node) == Bytes);
    const auto &Files = Node["FILES"];
    CHECK(Files["odd/a%23b%3Ac%25d.txt"].is_array());
    CHECK(Files["bin/run.sh"].size() == 3 && Files["bin/run.sh"][2] == "755");
    CHECK(Files["saves"].is_object() && Files["saves"].empty());
    CHECK(Files["data/readme-link"]["LINK"] == "../readme.txt");
    CHECK(Files["data/big.bin"][1] == Cid::OfFile(F + "/data/big.bin"));

    std::set<std::string> Need;
    for (const auto &[K, V] : Files.items()) if (V.is_array()) Need.insert(V[1].get<std::string>());
    std::string CErr;
    const auto Produced = CidCache::Folder(R + "/pkg", R + "/cache", &CErr, true);
    CHECK(CErr.empty());
    std::map<std::string, int> State;
    for (const auto &P : Produced) State[P.Cid] = std::max(State[P.Cid], P.State);
    for (const std::string &C : Need) CHECK(State.count(C) && State[C] == 1);

    // A second commit of the same bytes: the store knows they are made, so no unit at all.
    Build::CommitResult Again;
    CHECK(Build::CommitFolder(F, R + "/pkg", "Game 1.0 again", Store.get(), &Again, &Err));
    CHECK(Again.Unit.empty());
    CHECK(Again.NewFiles == 0);
    CHECK(!fs::exists(R + "/pkg/Game 1.0 again.vgtz"));
    CHECK(Build::CommitFolder(F, R + "/pkg", "Game 1.0", Store.get(), &Again, &Err) == false);   // never overwrites
    fs::remove_all(R);
}

// Teeth: thread timing leaking into the bytes (frames written out of order, a member order that follows a hash map,
// a table not sorted) makes two commits of one folder differ.
TEST(commit_folder_is_deterministic)
{
    const std::string R = Root("same");
    const std::string F = MakeFolder(R);
    Build::CommitResult A, B;
    std::string Err;
    CHECK(Build::CommitFolder(F, R + "/a", "X", nullptr, &A, &Err));
    CHECK(Build::CommitFolder(F, R + "/b", "X", nullptr, &B, &Err));
    CHECK(Read(A.Node) == Read(B.Node));
    CHECK(Read(A.Unit) == Read(B.Unit));
    CHECK(A.NodeCid == B.NodeCid && !A.NodeCid.empty());
    fs::remove_all(R);
}

TEST(commit_folder_refuses_a_label_that_cannot_be_a_file)
{
    const std::string R = Root("label");
    const std::string F = MakeFolder(R);
    std::string Err;
    for (const char *L : { "", "a/b", ".hidden", "x:y" }) CHECK(!Build::CommitFolder(F, R + "/pkg", L, nullptr, nullptr, &Err));
    CHECK(!fs::exists(R + "/pkg") || fs::is_empty(R + "/pkg"));
    fs::remove_all(R);
}
