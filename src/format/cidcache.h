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
#include <sys/types.h>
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
//(tests) asked before each read of a storage file's bytes as a folder is indexed (the file's name in the folder, or the
//CID of a file made from its storage; where; how many bytes): false, and the read fails as a disk's would
extern std::function<bool(const std::string &, uint64_t, size_t)> OnRead;
// The build whose verdicts a cache keeps (a line found wrong, an open refused): its version and its link's identity.
const std::string &Judge();
//Whether a read that gave Got (bytes, or an error below zero) for Asked bytes at At of a file of Size bytes failed: an
//error, or no bytes where the file has them (a file cut short since it was opened). Bytes asked past a file's end are
//no failure: a zip or a view that names them names them wrongly every time.
bool ReadFailed(ssize_t Got, size_t Asked, uint64_t At, uint64_t Size);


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

//A store given one recipe per CID, for Root and everything it is made of, from lines that may name each other in rings:
//for each CID the first of its lines, in the order LinesOf gives them, that reads and whose inputs are all given theirs
//in turn. A line that leads back to a CID being gone through is passed over. The one walk of the cache's opens (what
//an open reads that no plain file holds) and of the builder (StoredSource: a file's recipe when it is first read).
//  LinesOf(cid): its lines (recipes, paths absolute), the one to try first first
//  Parse(line, recipe): false: this build does not read the line
//  StateOf(cid): 1: it has its recipe (the caller's store holds it); -1: known to be made by nothing; 0: not known
//  Put(cid, recipe, which): its recipe, parsed from the which-th of its lines; every input has its own by then
//  None(cid): nothing makes it, whatever else is being gone through (for the caller to remember)
//A CID that failed only because a CID being gone through stood in its way (a ring) is made by nothing for as long as
//that one is being gone through, and is asked again after: remembered so, a ring reached through many lines is gone
//through once, not once for each way down to it.
//True: Root has its recipe. Walked without recursion: a chain of patches may be thousands deep.
template <class Recipe, class LinesFn, class ParseFn, class StateFn, class PutFn, class NoneFn>
bool StockRecipes(const std::string &Root, LinesFn &&LinesOf, ParseFn &&Parse, StateFn &&StateOf, PutFn &&Put, NoneFn &&None)
{
    if (const int K = StateOf(Root)) return K > 0;
    struct Frame { std::string C; std::vector<nlohmann::json> Rs; size_t Ri = 0; std::vector<std::string> Ds; size_t Di = 0; Recipe Y; bool Have = false; std::set<size_t> While; };
    std::vector<Frame> St;
    std::map<std::string, size_t> Busy;                          // being gone through: its place on the stack
    std::map<std::string, std::set<size_t>> NotWhile;            // made by nothing while the frames at these places are gone through
    std::vector<std::vector<std::string>> Held;                  // by place: what NotWhile holds until that frame ends
    const auto Push = [&](const std::string &C) { Frame F; F.C = C; F.Rs = LinesOf(C); Busy[C] = St.size(); St.push_back(std::move(F)); Held.emplace_back(); };
    const auto Pop = [&]() { for (const std::string &X : Held.back()) NotWhile.erase(X); Held.pop_back(); Busy.erase(St.back().C); St.pop_back(); };
    //what a frame's failure hangs on: frames above it (that it is itself being gone through is no condition of its own)
    const auto Hang = [&](Frame &F, const std::set<size_t> &On) { for (const size_t D : On) if (D < St.size() - 1) F.While.insert(D); };
    Push(Root);
    bool Back = false, BackOk = false;                           // (a frame has just ended: with what)
    std::set<size_t> BackWhile;
    while (!St.empty())
    {
        Frame *F = &St.back();
        if (Back)
        {
            Back = false;
            if (BackOk) ++F->Di;
            else { F->Have = false; ++F->Ri; Hang(*F, BackWhile); }
        }
        if (!F->Have)
        {   // its next line that reads
            for (; F->Ri < F->Rs.size(); ++F->Ri)
            {
                F->Y = Recipe{};
                if (!Parse(F->Rs[F->Ri], F->Y)) continue;
                F->Ds = RecipeInputs(F->Rs[F->Ri]);
                F->Di = 0; F->Have = true;
                break;
            }
            if (!F->Have)
            {   // nothing makes it: for good, or for as long as the deepest frame its failure hangs on is gone through
                BackWhile = F->While;
                if (BackWhile.empty()) None(F->C);
                else { NotWhile[F->C] = BackWhile; Held[*BackWhile.rbegin()].push_back(F->C); }
                Pop();
                BackOk = false; Back = true;
                continue;
            }
        }
        bool Down = false;
        while (F->Di < F->Ds.size())
        {
            const std::string D = F->Ds[F->Di];
            const int K = StateOf(D);
            if (K > 0) { ++F->Di; continue; }
            const auto B = Busy.find(D);
            const auto N = NotWhile.find(D);
            if (K < 0 || B != Busy.end() || N != NotWhile.end())
            {   // an input nothing makes, or not now (a ring): not by this line
                if (B != Busy.end()) Hang(*F, { B->second });
                if (N != NotWhile.end()) Hang(*F, N->second);
                F->Have = false; ++F->Ri;
                break;
            }
            Push(D);                                             // (F is no longer where it was)
            Down = true;
            break;
        }
        if (Down) continue;
        F = &St.back();
        if (!F->Have) continue;
        Put(F->C, std::move(F->Y), F->Ri);
        Pop();
        BackOk = true; Back = true;
    }
    return StateOf(Root) > 0;
}

} // namespace CidCache

