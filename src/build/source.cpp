#include "source.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Build
{

namespace fs = std::filesystem;

Flat::Flat(const unsigned char *Data, uint64_t Size, int F, bool Owned) : P(Data), N(Size), Fd(F), Mapped(Owned) {}

Flat::Flat(const unsigned char *Data, uint64_t Size, void *MapBase, uint64_t MapLen) : P(Data), N(Size), Base(MapBase), BaseLen(MapLen) {}

Flat::~Flat()
{
    if (Base) ::munmap(Base, BaseLen);
    if (Mapped && P && N) ::munmap(const_cast<unsigned char *>(P), N);
    if (Fd >= 0) { if (Drop) ::posix_fadvise(Fd, 0, 0, POSIX_FADV_DONTNEED); ::close(Fd); }   // its pages are not kept around
}

std::unique_ptr<Flat> MapFile(const std::string &Path, std::string *Error, bool Once)
{
    const int Fd = ::open(Path.c_str(), O_RDONLY | O_CLOEXEC);
    if (Fd < 0) { if (Error) *Error = Path + ": " + std::strerror(errno); return nullptr; }
    struct stat St {};
    if (::fstat(Fd, &St) != 0 || !S_ISREG(St.st_mode)) { ::close(Fd); if (Error) *Error = Path + ": not a regular file"; return nullptr; }
    const uint64_t N = static_cast<uint64_t>(St.st_size);
    if (N == 0) { auto F = std::make_unique<Flat>(nullptr, 0, Fd, false); F->Drop = Once; return F; }
    void *M = ::mmap(nullptr, N, PROT_READ, MAP_PRIVATE, Fd, 0);
    if (M == MAP_FAILED) { ::close(Fd); if (Error) *Error = Path + ": " + std::strerror(errno); return nullptr; }
    if (Once) ::madvise(M, N, MADV_SEQUENTIAL);
    auto F = std::make_unique<Flat>(static_cast<const unsigned char *>(M), N, Fd, true);
    F->Drop = Once;
    return F;
}

FolderSource::FolderSource(std::string Folder) : Root(std::move(Folder)) {}

bool FolderSource::List(std::vector<SourceEntry> *Out, std::string *Error)
{
    std::error_code Ec;
    if (!fs::is_directory(Root, Ec)) { if (Error) *Error = Root + ": not a folder"; return false; }
    const fs::path Base = fs::absolute(Root, Ec).lexically_normal();
    for (auto It = fs::recursive_directory_iterator(Base, fs::directory_options::none, Ec); !Ec && It != fs::recursive_directory_iterator(); It.increment(Ec))
    {
        SourceEntry X;
        X.Path = It->path().lexically_relative(Base).generic_string();      // (never fs::relative: it follows links)
        const auto St = It->symlink_status(Ec);
        if (fs::is_symlink(St)) { X.K = StateEntry::Link; X.Target = fs::read_symlink(It->path(), Ec).generic_string(); }
        else if (fs::is_directory(St)) { if (!fs::is_empty(It->path(), Ec)) continue; X.K = StateEntry::Folder; }
        else if (fs::is_regular_file(St))
        {
            X.Exec = (St.permissions() & fs::perms::owner_exec) != fs::perms::none;
            X.Size = It->file_size(Ec);
        }
        else continue;
        Out->push_back(std::move(X));
    }
    if (Ec) { if (Error) *Error = Root + ": " + Ec.message(); return false; }
    std::sort(Out->begin(), Out->end(), [](const SourceEntry &A, const SourceEntry &B) { return A.Path < B.Path; });
    return true;
}

std::unique_ptr<Flat> FolderSource::Bytes(const SourceEntry &E, std::string *Error)
{
    return MapFile(Root + "/" + E.Path, Error);
}

} // namespace Build
