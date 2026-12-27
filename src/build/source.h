#ifndef BUILD_SOURCE_H
#define BUILD_SOURCE_H

#include "state.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// What a commit is made from (spec 29, section 16): anything that can list entries and hand over a file's bytes.
//
// The builder knows no package generation but the one it writes: a folder is a source, an archive or a disc image is
// one (through the plugins), and a mounted view of any node the engine can launch is one (that adapter lives in the
// engine layer, which owns planning and mounting). A source's facts (REG, VARS, ENV, DLL, KEEP, EXEC, WHEN) come as
// gen 10 fields already; its files come flat: mapped where they are one file on disk, never copied into RAM.
// ---------------------------------------------------------------------------

namespace Build
{

class Arena;

struct SourceEntry
{
    std::string Path;              // relative, '/' separated, as the source names it (not yet escaped)
    StateEntry::Kind K = StateEntry::File;
    uint64_t Size = 0;             // a file's
    bool Exec = false;             // a file marked executable
    std::string Target;            // a link's
};

// A file's bytes, flat: P[0..N) stays valid until the object goes (it unmaps, and drops the pages it read).
class Flat
{
public:
    Flat() = default;
    Flat(const unsigned char *Data, uint64_t Size, int Fd, bool Owned);
    // A window of a larger mapping: [Data, Data + Size) inside the mapping at MapBase of MapLen bytes, which it unmaps.
    Flat(const unsigned char *Data, uint64_t Size, void *MapBase, uint64_t MapLen);
    ~Flat();
    Flat(const Flat &) = delete;
    Flat &operator=(const Flat &) = delete;
    const unsigned char *P = nullptr;
    uint64_t N = 0;
    bool Drop = true;              // when it goes, the pages it read are dropped from the kernel's cache (false: left to the kernel)
private:
    int Fd = -1;
    bool Mapped = false;
    void *Base = nullptr;          // a window's mapping
    uint64_t BaseLen = 0;
};

// A file on disk, mapped read-only (a zero-length file gives an empty Flat); nullptr (with *Error) when it cannot be.
// Once: a file read through once and let go (a source's file hashed and stored): read ahead, its pages dropped behind.
// Not Once: a file read here and there, again by the next build (a kept lane of the flat cache): the kernel's to keep.
std::unique_ptr<Flat> MapFile(const std::string &Path, std::string *Error = nullptr, bool Once = true);

class Source
{
public:
    virtual ~Source() = default;
    // What it is, for messages ("folder /games/x", "view of Patch 2.0a").
    virtual std::string Name() const = 0;
    // Every entry, in path order. An empty folder is an entry; a folder with entries in it is not.
    virtual bool List(std::vector<SourceEntry> *Out, std::string *Error) = 0;
    // A file's bytes. Thread-safe: a commit asks for many at once.
    virtual std::unique_ptr<Flat> Bytes(const SourceEntry &E, std::string *Error) = 0;
    // The version's arena (plan.h): a source that has to make a file's bytes (out of old storage, through a delta)
    // writes them there once, where the whole build reads them; one that maps its files where they are has no use for
    // it. Told once, before any file is asked for; the arena outlives every Flat the source then hands out.
    virtual void WriteInto(Arena *) {}
    // What the node carries beyond its files, as gen 10 fields (an object; empty for a folder).
    virtual nlohmann::ordered_json Facts() const { return nlohmann::ordered_json::object(); }
    // How a file's bytes are made, when the source can say (a mounted view's recipe; "" otherwise): two entries with
    // one recipe are the same bytes, so a commit that knows a recipe's CID does not read the file again.
    virtual std::string Recipe(const SourceEntry &) { return std::string(); }
    // A container this source already holds decoded by the same plugin, the same version and the same side inputs (a
    // repack of storage the builder's own plugins made): its content and record as they are, so the builder neither
    // decodes it again nor makes it again to prove the decode. The same plugin and version make the same content and
    // record from the same bytes, so what is stored is what a fresh decode would store; the proof of the finished delta
    // still makes the container from them and holds it against its CID. False: nothing known, decode it.
    // A file of the source's package by its CID alone (a repack: a file another node of the package lists), whole.
    // Null: the source has no such file.
    virtual std::shared_ptr<Flat> BytesOfCid(const std::string &) { return nullptr; }
    virtual bool KnownDecode(const std::string &, const std::string &, uint32_t, const std::vector<std::string> &,
                             std::shared_ptr<Flat> *, std::shared_ptr<Flat> *) { return false; }
};

// A folder on disk: its files, empty folders and links (never followed), executables marked.
class FolderSource : public Source
{
public:
    explicit FolderSource(std::string Folder);
    std::string Name() const override { return "folder " + Root; }
    bool List(std::vector<SourceEntry> *Out, std::string *Error) override;
    std::unique_ptr<Flat> Bytes(const SourceEntry &E, std::string *Error) override;
private:
    std::string Root;
};

} // namespace Build

#endif // BUILD_SOURCE_H
