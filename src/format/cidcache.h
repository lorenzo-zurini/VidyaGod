#pragma once
// The application's CID cache (MetaPackageFormat 27): what every storage file of a package folder produces, by CID.
//
// A gen 10 node lists its files by the CID of their plain bytes; the package folder holds the storage they are made
// from (26): plain files (each produces its own CID), STORE zips (each stored member too), and trees (.vgtz, "VGTREE 2":
// each line makes one CID from others). The cache keeps, per package folder, one small file of what each storage file
// produces and how (a recipe, cidstore.h), worked out once and again only when a file's size or time changes. A launch
// loads the caches of the folders it mounts from, never the library's whole: memory follows the launch, not the library.
//
// A CID is producible when a recipe makes it from producible CIDs (a least fixpoint: storage that goes round in circles
// is fine). Choosing: a plain file, then a stored member, then a tree's line. No recipe is handed a mount before its bytes
// were made and hashed to its CID, once (any package of a launch can name any CID: only the right bytes count).

#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <functional>
#include <nlohmann/json.hpp>

namespace CidCache
{
//How often Recipes keeps what it has checked while it checks (seconds; 0: after every check, as tests use)
extern int RecipeSaveSeconds;
//(tests) called after each time Recipes keeps what it has checked
extern std::function<void()> OnRecipesSaved;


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

//The recipes that make every CID of Need from the storage of these folders: each chosen, then those of what it is made
//of, so the result makes them all ({cid: recipe}, paths absolute, as the mount reads it). Missing: what nothing makes.
//WantRecipes false: Missing only (the result names what was walked, true for each, no recipe copied into it).
nlohmann::json Recipes(const std::vector<std::filesystem::path> &Packages, const std::set<std::string> &Need,
                       const std::filesystem::path &Dir, std::set<std::string> &Missing, bool WantRecipes = true);

//Every listing of files by CID in a mount spec ("cids", each naming its node's file): its source becomes the launch's
//recipes file (in Dir, named by its content), made from the caches of the folders of those node files. Returns how many
//files of the listings nothing produces (each logged; they read as I/O errors).
size_t UseRecipes(nlohmann::ordered_json &Spec, const std::filesystem::path &Dir);

} // namespace CidCache
