#pragma once
// The application's CID cache (MetaPackageFormat 27): what every storage file of a package folder produces, by CID.
//
// A gen 10 node lists its files by the CID of their plain bytes; the package folder holds the storage they are made
// from (26): plain files (each produces its own CID), STORE zips (each stored member too), and trees (.vgtz, "VGTREE 2":
// each line makes one CID from others). The cache keeps, per package folder, what each storage file produces and how (a
// recipe, cidstore.h), worked out once and again only when a file's size or time changes: an index (per file its stamp,
// error, opens; a small record's recipes inline) and a table of the other recipes on disk, sorted by CID, mapped and
// searched. A launch looks up the CIDs it needs and walks outward through what they are made of: memory follows what
// the launch needs, not what its packages store (Oblivion's record-level trees: millions of recipes).
//
// A CID is producible when a recipe makes it from producible CIDs (a least fixpoint: storage that goes round in circles
// is fine). Choosing: a plain file, then a stored member, then a tree's line. No recipe is handed a mount before its bytes
// were made and hashed to its CID, once (any package of a launch can name any CID: only the right bytes count).

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

#include <functional>
#include <nlohmann/json.hpp>

class Progress;   // progress.h

namespace CidCache
{
//How often Recipes keeps what it has checked while it checks (seconds; 0: after every check, as tests use)
extern int RecipeSaveSeconds;
//(tests) called after each time Recipes keeps what it has checked
extern std::function<void()> OnRecipesSaved;
//How many recipes a folder's index keeps inline before they go into its table (a file with more, or one that would take
//the folder's past it, goes there at once; 0, as tests use: every recipe in the table)
extern size_t InlineRecipes;
//(tests) called as a folder is indexed, after each file, with the recipes its index holds inline (in memory)
extern std::function<void(size_t)> OnInlineHeld;
//How big checked.json (what was checked lately) grows before it goes into checked.tab
extern uint64_t CheckedSideBytes;
//How many bytes of lines a table being written holds in memory before they go to disk as a sorted run (tests: few)
extern size_t SortRunBytes;


//A CID a storage file produces, the recipe (its paths as the cache file keeps them: by name), and whether its bytes were
//checked against the CID: 1 checked (a plain file, a stored member, an open line's member: hashed; a tree's line: made
//and hashed), 0 not yet (a line over another folder's storage: checked when a launch first chooses it).
struct Produced { std::string Cid; nlohmann::json Recipe; int State = 0; };

//What one package folder's storage produces, worked out where its cache (in Dir: the app's <data root>/CACHE/cids) is
//missing or stale, and written back. Every regular file except the folder's node files (*.json) is storage.
//CheckLines: also make and hash every line not checked yet whose inputs the folder holds (`cids warm`, once; a launch
//checks only the lines it chooses, Recipes).
std::vector<Produced> Folder(const std::filesystem::path &Package, const std::filesystem::path &Dir, std::string *Err = nullptr,
                             bool CheckLines = true);

//The files of a package folder that are its storage, as Folder reads them: every regular file, its folders' too (linked
//folders followed, each once, at most 32 deep), except hidden names and the folder's node files (gen 9 or gen 10). In
//path order. Ec: the folder did not list.
std::vector<std::filesystem::path> StorageFiles(const std::filesystem::path &Package, std::error_code &Ec);

//The recipes that make every CID of Need from the storage of these folders: each chosen, then those of what it is made
//of, so the result makes them all ({cid: recipe}, paths absolute, as the mount reads it). Missing: what nothing makes.
//Only Need and what it could be made of are read and chosen among. WantRecipes false: Missing only (the result empty).
//Pr (--progress): told the phases index (the folders' files: each read again, or known by its stamp, with its size),
//gather (the CIDs walked) and check (the recipes checked by making their bytes, and those bytes), and write (WantRecipes).
//Check false: a recipe not checked yet is chosen as it is, its bytes not made (and nothing is recorded as checked). For
//a reader that hashes every byte it takes and proves what it writes (the builder: checking first read every file of a
//package twice, once here on one thread; Oblivion's first version spent 2 h 45 min of 3 h 45 min in it). Never for a
//launch: a recipe that does not make its CID is never handed a mount.
nlohmann::json Recipes(const std::vector<std::filesystem::path> &Packages, const std::set<std::string> &Need,
                       const std::filesystem::path &Dir, std::set<std::string> &Missing, bool WantRecipes = true,
                       Progress *Pr = nullptr, bool Check = true);

//Every listing of files by CID in a mount spec ("cids", each naming its node's file): its source becomes the launch's
//recipes file (in Dir, named by its content; written as it is made, never whole in memory), made from the caches of the
//folders of those node files. Returns how many files of the listings nothing produces (each logged; they read as I/O
//errors). Pr: as Recipes tells it, with write: the recipes written to the file, and its bytes.
size_t UseRecipes(nlohmann::ordered_json &Spec, const std::filesystem::path &Dir, Progress *Pr = nullptr);

//A folder set's storage asked a CID at a time: the folders' records brought up to date once, a CID's recipes read from
//them when it is asked for. For a reader that takes a few files of a version at a time (the builder, repacking old
//storage): the recipes of everything a node names, with everything those are made of, are then never gathered whole
//(a record-level plugin's package: 1.3 million of them, for every version). Nothing is checked: see Recipes' Check.
class Lookup
{
public:
    static std::unique_ptr<Lookup> Open(const std::vector<std::filesystem::path> &Packages, const std::filesystem::path &Dir);
    ~Lookup();
    //The recipes that could make C, the one a walk would try first first (paths absolute, as a mount reads them).
    //Empty: nothing in these folders makes it.
    std::vector<nlohmann::json> Of(const std::string &C);
private:
    Lookup();
    struct Impl;
    std::unique_ptr<Impl> I;
};
//The CIDs a recipe reads: what must be made before it makes anything.
std::vector<std::string> RecipeInputs(const nlohmann::json &Recipe);

} // namespace CidCache

