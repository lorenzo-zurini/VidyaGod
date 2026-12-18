#ifndef BUILD_BASES_H
#define BUILD_BASES_H

#include <map>
#include <set>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// The bytes of CIDs a package's storage makes, flat in scratch files on the SSD (spec 29, 6.2): what a delta is made
// against. The application's own CID cache chooses the recipes and VidyaGodFS makes the bytes, whatever made them (a
// new line, a zpatch over a zpatch, a coded container), so the builder never needs a source folder to be kept around.
// Each base is streamed into an unlinked-on-exit scratch file and mapped by whoever reads it: never held in RAM.
// ---------------------------------------------------------------------------

namespace Build
{

class Bases
{
public:
    // Scratch: a folder on the SSD for the flat copies (removed with the object). CacheDir: the app's CID cache.
    // FlatCache (optional): a folder of flat files named by CID, which a base is taken from first, as it is.
    Bases(std::string Scratch, std::string CacheDir, std::string FlatCache = std::string());
    ~Bases();
    Bases(const Bases &) = delete;
    Bases &operator=(const Bases &) = delete;

    // Finds, in one pass over the folders' storage, how to make every CID of Need. Returns those nothing makes.
    std::set<std::string> Prepare(const std::vector<std::string> &Packages, const std::set<std::string> &Need, std::string *Error = nullptr);
    // A flat file holding Cid's bytes (made on first ask, kept until the object goes); "" (with *Error) if it cannot be.
    std::string Flat(const std::string &Cid, std::string *Error = nullptr);

private:
    struct Impl;
    Impl *P;
};

} // namespace Build

#endif // BUILD_BASES_H
