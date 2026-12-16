#pragma once
// A package's storage as shared (MetaPackageFormat 26, 27.3): every file of its folder the CID cache reads as storage
// (CidCache::StorageFiles: not a node file, not hidden), listed {path in the folder: [size, CID]} — the CID of its plain
// bytes, the library's recipe (27.1). Two listings of that shape are kept beside a package's nodes (hidden: never storage
// themselves, never nodes), each with its own owner:
//   * <package>/.vgstorage, the PUBLISHED listing: written by this machine's publish, for what it seeded (held whole by
//     its node) — what a peer is offered;
//   * <package>/.vgreceived, the RECEIVED listing: written by a receiver's landing into a peer's package, for what the
//     peer's snapshot says it holds — what a download fetches (bounded by the sizes it gives), what an uninstall takes
//     away again, and, while it names a file the folder does not hold, what makes the package not installed (and not
//     publishable: a package is offered whole or not at all).
// A package of one's own has no received listing: nothing ever fetches into it or takes its files away.
// A storage path is a name only (nodes and trees join storage by CID): a peer's path that is no plain path is refused,
// never repaired.

#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace StorageListing
{

//The listings' file names in a package folder: the published one, the received one.
inline constexpr const char *FileName = ".vgstorage";
inline constexpr const char *ReceivedName = ".vgreceived";

//The most bytes one listing may hold (a peer's: a package of a hundred thousand files is a few MiB).
inline constexpr unsigned long long MaxListingBytes = 64ull << 20;

//"" when Path is a path a package may keep a storage file at and a peer may name: '/' between its parts, at most 4096
//bytes and 31 folders deep (the CID cache's walk); every part plain — not empty, not hidden (a leading '.'), not ending
//in '.' or ' ', no control byte, none of \ : * ? " < > |, valid UTF-8, not a device name. Else why not.
std::string PathRefused(const std::string &Path);

//"" when Cid is a file CID of the library's recipe whose shape fits Size bytes: a raw block ("bafkrei…") up to 256 KiB,
//a file DAG ("Qm…") above. Else why not.
std::string CidRefused(const std::string &Cid, long long Size);

//The listing as kept ({path: [size, cid]}), every entry checked (PathRefused, CidRefused). False (Why) when the
//package has none (Has false), or it does not read or holds an entry that does not check (Has true).
bool Read(const std::filesystem::path &Package, nlohmann::ordered_json &Listing, std::string *Why = nullptr, bool *Has = nullptr,
          const char *Name = FileName);

//The listing kept, replacing what was there (written aside and moved into place). Unchanged bytes are not written.
bool Write(const std::filesystem::path &Package, const nlohmann::ordered_json &Listing, std::string *Error = nullptr,
           const char *Name = FileName);

//One file a listing names: where it lies, its size, its CID.
struct Entry { std::filesystem::path File; std::string Path, Cid; long long Size = 0; };

//What the package's listing names that the folder does not hold: no file at its path, or one of another size. Empty
//when the package has no listing (nothing of it is anyone's to fetch). An entry that does not check is not named.
std::vector<Entry> Missing(const std::filesystem::path &Package, const char *Name = FileName);

//True when the package's received listing names Path (its path in the folder): a file a peer listed as storage, which
//no reader of node files takes for a node, whatever it holds (a node lands only through the node checks).
bool ReceivedAsStorage(const std::filesystem::path &Package, const std::string &Path);

//Every entry of a listing (Package: the folder its paths are under).
std::vector<Entry> Entries(const std::filesystem::path &Package, const nlohmann::ordered_json &Listing);

} // namespace StorageListing
