#ifndef BUILD_STORE_H
#define BUILD_STORE_H

#include <array>
#include <atomic>
#include <functional>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// ---------------------------------------------------------------------------
// The content store (spec 29, section 9): facts kept on the SSD, not in RAM.
//
// A table is a set of immutable runs, each a file of records sorted by a 33-byte key (a kind byte and a 32-byte
// digest: a CID's multihash, or the SHA-256 of a composite key), with a Bloom filter in front. A lookup maps the runs
// (mmap) and checks them newest first, so the kernel keeps what is used and the process holds almost nothing.
// Writes gather in a small buffer and become a new run when it fills or on Flush; Compact merges every run into one.
// A run is written to a temporary name, synced and renamed into place, so a crash leaves the table as it was.
// ---------------------------------------------------------------------------

namespace Build
{

struct Key
{
    std::array<unsigned char, 33> B{};
    bool operator<(const Key &O) const { return B < O.B; }
    bool operator==(const Key &O) const { return B == O.B; }
};

// Key kinds. A CID's kind is its codec (raw leaf or dag-pb root); anything else is hashed under its own kind.
enum KeyKind : unsigned char { KindRaw = 0x55, KindDagPb = 0x70, KindNode = 0xA0, KindAnswer = 0xA1, KindChunk = 0xA2 };

// The key of a content CID ("bafkrei…" or "Qm…"); false when it is not a sha2-256 content CID.
bool KeyOfCid(std::string_view Cid, Key *Out);
// The CID a key of kind KindRaw or KindDagPb names.
std::string CidOfKey(const Key &K);
// A key for anything else: Kind, and the SHA-256 of Bytes.
Key KeyOf(unsigned char Kind, std::string_view Bytes);

class Table
{
public:
    // The table kept in Dir (made if missing). nullptr (with *Error) when it cannot be.
    static std::unique_ptr<Table> Open(const std::string &Dir, std::string *Error = nullptr);
    const std::string &Folder() const { return Dir; }        // (an anchor's index is kept beside the runs: StoreAnchor)
    ~Table();
    Table(const Table &) = delete;
    Table &operator=(const Table &) = delete;

    // Sets Key to Value (the newest Put wins). Thread-safe. The buffer becomes a run past BufferBytes.
    void Put(const Key &K, std::string_view Value);
    // Removes Key (a tombstone until the next Compact).
    void Erase(const Key &K);
    // The newest value of Key. Thread-safe, and lock-free for the runs.
    bool Get(const Key &K, std::string *Value) const;

    // Writes the buffer as a run (synced, renamed into place). False (with *Error) when it cannot.
    bool Flush(std::string *Error = nullptr);
    // Merges every run (and the buffer) into one, dropping overwritten values and tombstones.
    bool Compact(std::string *Error = nullptr);

    // Every live key and value in key order (a merge over the runs, newest winning): F returns false to stop.
    template <typename Fn> void ForEach(Fn &&F) const;

    size_t RunCount() const;
    // How many Gets have read a run so far (what a reader costs: Diff and prefix reads are held to it).
    uint64_t RunReads() const { return Reads.load(); }
    static constexpr size_t BufferBytes = 4 << 20;

    struct Run;   // one mapped run file (store.cpp)
private:
    explicit Table(std::string Dir);
    bool Load(std::string *Error);
    void Scan(const std::function<bool(const Key &, bool, std::string_view)> &F, bool WithBuffer = true) const;

    std::string Dir;
    mutable std::mutex Mu;                                   // guards Buffer, BufferSize, Runs (the list), NextSeq
    std::map<Key, std::pair<bool, std::string>> Buffer;     // key -> (live, value)
    size_t BufferSize = 0;
    std::shared_ptr<const std::vector<std::shared_ptr<const Run>>> Runs;   // newest first
    uint64_t NextSeq = 1;
    int LockFd = -1;
    mutable std::atomic<uint64_t> Reads{ 0 };
};

template <typename Fn> void Table::ForEach(Fn &&F) const
{
    Scan([&](const Key &K, bool Live, std::string_view V) { return Live ? F(K, V) : true; });
}

} // namespace Build

#endif // BUILD_STORE_H
