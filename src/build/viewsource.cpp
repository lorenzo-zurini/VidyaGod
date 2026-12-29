#include "viewsource.h"
#include "plan.h"
#include "manifestmodel.h"

#include "layerspec.h"
#include "overlay.h"
#include "vfsops.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <functional>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace Build
{

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;

namespace {
constexpr const char *ContentRoot = "%GameDir%";            // the FILES root (gen 10, 25.1): what a node's own files sit in
}

std::string AddressOfViewPath(const std::string &V)
{
    const std::string R = ContentRoot;
    if (V == R) return std::string();
    if (V.compare(0, R.size() + 1, R + "/") == 0) return V.substr(R.size() + 1);
    return V;
}

std::string ViewSource::ViewPath(const std::string &Address) const
{
    std::lock_guard<std::mutex> G(WhereMu);
    const auto It = Where.find(Address);
    return It != Where.end() ? It->second : Address;
}

ViewSource::~ViewSource() = default;

std::unique_ptr<ViewSource> ViewSource::Open(const json &Ops, json Facts, std::string Scratch, std::string Name, std::string *Error)
{
    std::unique_ptr<ViewSource> V(new ViewSource());
    V->F = std::move(Facts);
    V->Scratch = std::move(Scratch);
    V->Label = std::move(Name);
    json Layers = json::array(), Removals = json::array();
    size_t PlanStart = 0;
    for (const auto &Op : Ops)
    {
        const std::string Type = Op.value("TYPE", std::string());
        if (!ManifestModel::IsVfsLayer(Type)) { V->Skipped.push_back(Type.empty() ? "?" : Type); continue; }
        // the op's target as written (its %variables% kept: they are the node's own address roots), placed as a launch
        // places it, by the same function
        const std::string Target = ManifestModel::NormalizeTargetPath(Op.value("TARGET", std::string()));   // (none: the view's root)
        const json L = ManifestModel::MakeVfsSpecLayer(Op, ManifestModel::ResolveLayerSource(Op, fs::path()), Target);
        if (L.is_null()) continue;
        // (what the plan removes rides on its content ops, each removal once: into the spec's one list, as a launch
        // makes it, or a file a node of the chain removed would be back in the view. Their paths as written, as the
        // targets are)
        ManifestModel::SpecRemovals(Op, Layers.size(), PlanStart, Removals);
        Layers.push_back(L);
    }
    const json Spec = { { "mountpoint", "/vg-builder-view" }, { "readonly", true }, { "writelayer", nullptr }, { "layers", Layers }, { "removals", Removals } };
    ::Spec Sp;
    std::string Err;
    if (!ParseSpecText(Spec.dump(), Sp, Err)) { if (Error) *Error = V->Label + ": the view's spec: " + Err; return nullptr; }
    V->S = std::make_unique<VfsState>();
    if (!V->S->Init(Sp, Err)) { if (Error) *Error = V->Label + ": the view would not start: " + Err; return nullptr; }
    std::error_code Ec;
    fs::create_directories(V->Scratch, Ec);
    return V;
}

bool ViewSource::List(std::vector<SourceEntry> *Out, std::string *Error)
{
    bool Ok = true;
    std::function<void(const std::string &)> Walk = [&](const std::string &Dir) {
        size_t Children = 0;
        VfsReaddirTyped(*S, Dir, [&](const std::string &Name, const VfsAttr &A) {
            ++Children;
            const std::string P = Dir.empty() ? Name : Dir + "/" + Name;
            if (A.isSymlink)
            {
                SourceEntry E; E.Path = AddressOfViewPath(P); E.K = StateEntry::Link;
                { std::lock_guard<std::mutex> G(WhereMu); Where[E.Path] = P; }
                if (VfsReadlink(*S, P, E.Target) != 0) { Ok = false; if (Error) *Error = Label + ": a link that does not read: " + P; return; }
                Out->push_back(std::move(E));
            }
            else if (A.isDir) Walk(P);
            else
            {
                SourceEntry E; E.Path = AddressOfViewPath(P); E.Size = A.size; E.Exec = (A.perms & 0100) != 0;
                { std::lock_guard<std::mutex> G(WhereMu); Where[E.Path] = P; }
                Out->push_back(std::move(E));
            }
        });
        if (Children == 0 && !Dir.empty())                    // an empty folder is a state of its own
        {
            SourceEntry E; E.Path = AddressOfViewPath(Dir); E.K = StateEntry::Folder;
            if (!E.Path.empty()) Out->push_back(std::move(E));
        }
    };
    Walk(std::string());
    std::sort(Out->begin(), Out->end(), [](const SourceEntry &A, const SourceEntry &B) { return A.Path < B.Path; });
    return Ok;
}

std::string ViewSource::Recipe(const SourceEntry &E)
{
    std::string R;
    return VfsRecipe(*S, ViewPath(E.Path), R) == 0 ? R : std::string();
}

std::unique_ptr<Flat> ViewSource::Bytes(const SourceEntry &E, std::string *Error)
{
    const std::string P = ViewPath(E.Path);
    OpenFile *Of = nullptr;
    if (const int Rc = VfsOpen(*S, P, O_RDONLY, Of); Rc != 0 || !Of) { if (Error) *Error = Label + ": " + E.Path + ": " + std::strerror(Rc < 0 ? -Rc : EIO); return nullptr; }
    if (E.Size == 0) { VfsRelease(Of); return std::make_unique<Flat>(nullptr, 0, -1, false); }
    // Where the whole file is one run of one host file (a plain file, a stored member), it is mapped where it lies.
    int Fd = -1; uint64_t Pos = 0; size_t Len = 0;
    if (VfsReadFrom(Of, static_cast<size_t>(E.Size), 0, Fd, Pos, Len) && Fd >= 0 && Len == E.Size)
    {
        const uint64_t Page = static_cast<uint64_t>(::sysconf(_SC_PAGESIZE));
        const uint64_t At = Pos - Pos % Page, Lead = Pos - At;
        void *M = ::mmap(nullptr, Lead + Len, PROT_READ, MAP_PRIVATE, Fd, static_cast<off_t>(At));
        VfsRelease(Of);
        if (M != MAP_FAILED)
        {
            ::madvise(M, Lead + Len, MADV_SEQUENTIAL);
            return std::make_unique<Flat>(static_cast<const unsigned char *>(M) + Lead, Len, M, Lead + Len);
        }
        if (VfsOpen(*S, P, O_RDONLY, Of) != 0 || !Of) { if (Error) *Error = Label + ": " + E.Path + ": does not reopen"; return nullptr; }
    }
    // Otherwise (rebuilt by a delta, decoded, patched): read once, into the version's arena when the build gave one
    if (Ar)
    {
        unsigned char *To = Ar->Take(E.Size);
        bool Ok = To != nullptr;
        for (uint64_t At = 0; Ok && At < E.Size;)
        {
            const ssize_t R = VfsRead(Of, reinterpret_cast<char *>(To) + At, static_cast<size_t>(std::min<uint64_t>(8u << 20, E.Size - At)), At);
            if (R <= 0) Ok = false; else At += static_cast<uint64_t>(R);
        }
        VfsRelease(Of);
        if (!Ok) { if (Error) *Error = Label + ": " + E.Path + ": its bytes do not read"; return nullptr; }
        return std::make_unique<Flat>(To, E.Size, -1, false);
    }
    // (or into a scratch file of its own, mapped)
    static std::atomic<uint64_t> Seq{ 0 };
    const std::string T = Scratch + "/view-" + std::to_string(::getpid()) + "-" + std::to_string(Seq.fetch_add(1));
    const int W = ::open(T.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (W < 0) { VfsRelease(Of); if (Error) *Error = T + ": cannot be written"; return nullptr; }
    ::unlink(T.c_str());                                      // gone with the last reference: the mapping holds it
    std::vector<char> Buf(8 << 20);
    bool Ok = true;
    for (uint64_t At = 0; Ok && At < E.Size;)
    {
        const ssize_t R = VfsRead(Of, Buf.data(), static_cast<size_t>(std::min<uint64_t>(Buf.size(), E.Size - At)), At);
        if (R <= 0) { Ok = false; break; }
        for (ssize_t Wd = 0; Wd < R;) { const ssize_t X = ::write(W, Buf.data() + Wd, static_cast<size_t>(R - Wd)); if (X <= 0) { Ok = false; break; } Wd += X; }
        At += static_cast<uint64_t>(R);
    }
    VfsRelease(Of);
    if (!Ok) { ::close(W); if (Error) *Error = Label + ": " + E.Path + ": its bytes do not read"; return nullptr; }
    void *M = ::mmap(nullptr, E.Size, PROT_READ, MAP_PRIVATE, W, 0);
    if (M == MAP_FAILED) { ::close(W); if (Error) *Error = T + ": cannot be mapped"; return nullptr; }
    return std::make_unique<Flat>(static_cast<const unsigned char *>(M), E.Size, W, true);
}

} // namespace Build
