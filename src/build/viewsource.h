#ifndef BUILD_VIEWSOURCE_H
#define BUILD_VIEWSOURCE_H

#include "source.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>

// ---------------------------------------------------------------------------
// A mounted view as a source (spec 29, section 16): what a node shows, read in-process through VidyaGodFS, whatever
// generation the node is. The builder never reads a package's layers, deltas or descriptions itself: it takes the
// engine ops a node lowers into (Fold::Resolve, NodeLower::LowerPlan — the same ops a launch mounts), turns each
// content op into a spec layer as the launch does (ManifestModel::MakeVfsSpecLayer), but at its target AS WRITTEN, so
// the view's paths are the node's own addresses: "%GameDir%/x" is the FILES root's "x", "%AppData%/y" stays as it is.
//
// A file's bytes come through VidyaGodFS as a game reads them: mapped straight from the host file where they lie in
// one (a plain file, a stored zip member), else read once into a scratch file and mapped. VfsRecipe names how each
// file is made, so a file a later build leaves alone is known by its recipe and never hashed twice.
// ---------------------------------------------------------------------------

struct VfsState;

namespace Build
{

class ViewSource : public Source
{
public:
    // Ops: the node's lowered engine ops (an array). Facts: gen 10 fields the node carries (raised from its plan by the
    // caller). Scratch: a folder on the SSD for bytes that are not one host file. nullptr (with *Error) when the view
    // would not start.
    static std::unique_ptr<ViewSource> Open(const nlohmann::ordered_json &Ops, nlohmann::ordered_json Facts, std::string Scratch,
                                            std::string Name, std::string *Error = nullptr);
    ~ViewSource() override;
    std::string Name() const override { return Label; }
    bool List(std::vector<SourceEntry> *Out, std::string *Error) override;
    std::unique_ptr<Flat> Bytes(const SourceEntry &E, std::string *Error) override;
    void WriteInto(Arena *A) override { Ar = A; }
    nlohmann::ordered_json Facts() const override { return F; }
    // How the entry's bytes are made (VidyaGodFS's recipe, 32 hex digits), "" when it cannot say.
    std::string Recipe(const SourceEntry &E) override;
    // The ops it refused to read as content or facts (a FileEdit, a BinaryPatch: what the builder does not raise yet).
    const std::vector<std::string> &Unread() const { return Skipped; }

private:
    ViewSource() = default;
    std::string ViewPath(const std::string &Address) const;
    std::unique_ptr<VfsState> S;
    nlohmann::ordered_json F;
    std::string Scratch, Label;
    Arena *Ar = nullptr;                                     // the version's arena, when its build gave one
    std::vector<std::string> Skipped;
    std::map<std::string, std::string> Where;                // address -> its view path (as List found it)
    mutable std::mutex WhereMu;
};

// A view path as the node's address: the content root's prefix (%GameDir%/) dropped, any other root kept.
std::string AddressOfViewPath(const std::string &ViewPath);

} // namespace Build

#endif // BUILD_VIEWSOURCE_H
