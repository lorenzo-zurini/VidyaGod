#ifndef BUILD_STOREDSOURCE_H
#define BUILD_STOREDSOURCE_H

#include "source.h"

#include <nlohmann/json.hpp>

#include <map>
#include <unordered_map>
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

namespace cidstore { class Store; }
namespace CidCache { class Lookup; }

namespace Build
{

class StoredSource : public Source
{
public:
    // Node: the node's JSON. Folders: the folders whose storage makes its files, the package's own first (the others are
    // read only for what it does not make). CacheDir: the app's CID cache.
    // Scratch: an SSD folder (made; removed with the object). Null (*Error) when a file the node names is made by nothing
    // there, or the node names none.
    static std::unique_ptr<StoredSource> Open(const nlohmann::ordered_json &Node, const std::vector<std::string> &Folders,
                                              const std::string &CacheDir, std::string Scratch, std::string Name, std::string *Error);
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
    // The package's storage, asked a CID at a time: a file's recipe, and those of what it is made of, are looked up when
    // the file is first read (Ensure), not for everything the node names when it is opened.
    std::vector<std::string> Folders;
    std::string CacheDir;
    std::unique_ptr<CidCache::Lookup> Own, All;              // its own folder's; every folder's, opened when the first does not make a CID
    std::mutex Mu;
    std::unordered_map<std::string, bool> Known;             // a CID: its recipe is in the store (true), or nothing makes it
    std::vector<nlohmann::json> Candidates(const std::string &Cid);
    bool Ensure(const std::string &Cid);
    std::vector<SourceEntry> Entries;
    std::map<std::string, std::string> CidOf;                // address -> CID
    std::unique_ptr<cidstore::Store> S;
};

} // namespace Build

#endif // BUILD_STOREDSOURCE_H
