#ifndef BUILD_STOREDSOURCE_H
#define BUILD_STOREDSOURCE_H

#include "source.h"

#include <nlohmann/json.hpp>

#include <map>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <memory>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// The files a gen 10 node names, their bytes made by a package's storage (spec 29, 16: a repack). Every [size, CID]
// entry of a FILES object anywhere in the node (its own, its WHEN subtrees') is a file of this source at its FILES
// address; the same address naming other bytes in another subtree is listed again under "%WHEN<n>%/<address>". The
// bytes are made by the engine's own recipes (the CID cache over the folders given, VidyaGodFS's store), one file at a
// time, into unlinked scratch files on the SSD: a repack needs no old storage format, only what the engine reads.
// ---------------------------------------------------------------------------

struct ByteSource;
namespace cidstore { class Store; }
namespace CidCache { class Lookup; }

namespace Build
{

// THE PACKAGE'S OLD STORAGE, ONE FOR ALL ITS VERSIONS (2 January 2027). What makes each file, the recipes of everything
// that is made of, and the files decoded on the way (a file patched over the version before, over the one before that) are
// looked up, held and decoded once, for whichever version asks first. Each version had its own, built again from nothing:
// Kerbal Space Program's 2.9 million recipes were loaded 98 million times, into a table on the builder's disk, and its
// build wrote 4.1 TB for 0.5 TB of data. Shared by sources on any threads.
class StoredFiles
{
public:
    // Folders, CacheDir: as StoredSource::Open. Nothing is read before a file is asked for.
    StoredFiles(std::vector<std::string> Folders, std::string CacheDir);
    ~StoredFiles();
    StoredFiles(const StoredFiles &) = delete;
    bool Makes(const std::string &Cid);                      // something in the folders is said to make it
    std::shared_ptr<ByteSource> Bytes(const std::string &Cid, std::string *Error);   // null: nothing makes it, or it does not open
    // as Source::KnownDecode: the container's content and record as the folders hold them
    bool Coded(const std::string &Cid, const std::string &Enc, uint32_t Version, const std::vector<std::string> &Sides,
               std::shared_ptr<ByteSource> *Content, std::shared_ptr<ByteSource> *Record);

    // What was done so far: recipes loaded, patched files decoded, and how much of those to keep (tests, the repack's report).
    uint64_t Loaded();
    uint64_t Decoded();
    void KeepDecoded(uint64_t Most);

private:
    std::vector<std::string> Folders;
    std::string CacheDir;
    uint64_t Loads = 0;
    std::unique_ptr<CidCache::Lookup> Own, All;              // its own folder's; every folder's, opened when the first does not make a CID
    std::mutex Mu;
    std::unordered_set<std::string> Lost;                    // the CIDs nothing makes (what something makes: the store has it)
    std::unordered_set<std::string> Said;                    // the CIDs something is said to make, asked before
    std::vector<nlohmann::json> Candidates(const std::string &Cid);   // (Mu held)
    bool Ensure(const std::string &Cid);
    std::unique_ptr<cidstore::Store> S;
};

class StoredSource : public Source
{
public:
    // Node: the node's JSON. Folders: the folders whose storage makes its files, the package's own first (the others are
    // read only for what it does not make). CacheDir: the app's CID cache.
    // Scratch: an SSD folder (made; removed with the object). Null (*Error) when a file the node names is made by nothing
    // there, or the node names none.
    static std::unique_ptr<StoredSource> Open(const nlohmann::ordered_json &Node, const std::vector<std::string> &Folders,
                                              const std::string &CacheDir, std::string Scratch, std::string Name, std::string *Error);
    // The same over a package's storage held by the caller, for every version it opens.
    static std::unique_ptr<StoredSource> Open(const nlohmann::ordered_json &Node, std::shared_ptr<StoredFiles> Files,
                                              std::string Scratch, std::string Name, std::string *Error);
    ~StoredSource() override;

    std::string Name() const override { return N; }
    bool List(std::vector<SourceEntry> *Out, std::string *Error) override;
    std::unique_ptr<Flat> Bytes(const SourceEntry &E, std::string *Error) override;
    void WriteInto(Arena *A) override { Ar = A; }
    // "cid:<CID>": a CID the content store hashed before is not made or read again
    std::string Recipe(const SourceEntry &E) override;
    std::shared_ptr<Flat> BytesOfCid(const std::string &Cid) override;
    bool KnownDecode(const std::string &Cid, const std::string &Enc, uint32_t Version, const std::vector<std::string> &Sides,
                     std::shared_ptr<Flat> *Content, std::shared_ptr<Flat> *Record) override;

    // The CIDs the node names, once each.
    std::vector<std::string> Cids() const;

private:
    StoredSource();
    std::string N, Scratch;
    Arena *Ar = nullptr;                                     // the version's arena, when its build gave one
    std::shared_ptr<StoredFiles> Files;
    std::vector<SourceEntry> Entries;
    std::map<std::string, std::string> CidOf;                // address -> CID
};

} // namespace Build

#endif // BUILD_STOREDSOURCE_H
