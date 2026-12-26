#include "plugins/research/research_files.h"

#include "agent/private_file.h"

#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

namespace agent::plugins::research {

namespace {
namespace fs = std::filesystem;
constexpr int kDirectory = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

// Resolve the configured state location once. Each component below the
// research root is opened relative to its pinned parent without following links.
int open_ledger(const fs::path& path) {
    const auto parent = path.parent_path();
    const bool clock = path.filename() == ".wall";
    auto study = parent;
    if (!clock) {
        if (parent.filename() != "attempts")
            return -1;
        study = parent.parent_path();
    }
    const auto name = study.filename().string();
    if (name == ".." || name == ".")
        return -1;
    std::error_code ec;
    const auto base = fs::canonical(study.parent_path(), ec);
    if (ec)
        return -1;
    int fd = ::open(base.c_str(), kDirectory);
    if (fd < 0)
        return -1;
    const auto descend = [](int parent_fd, const fs::path& child, int flags) {
        const int next = ::openat(parent_fd, child.c_str(), flags);
        ::close(parent_fd);
        return next;
    };
    fd = descend(fd, name, kDirectory);
    if (fd < 0)
        return -1;
    if (!clock) {
        fd = descend(fd, "attempts", kDirectory);
        if (fd < 0)
            return -1;
    }
    return descend(fd, path.filename(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
}
} // namespace

std::string read_ledger_file(const fs::path& path) {
    const int fd = open_ledger(path);
    if (fd < 0)
        return {};
    struct stat info {};
    std::string bytes;
    if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
        info.st_size <= 4LL * 1024 * 1024) {
        bytes.resize(static_cast<std::size_t>(info.st_size) + 1);
        const auto count = ::read(fd, bytes.data(), bytes.size());
        if (count == info.st_size)
            bytes.pop_back();
        else
            bytes.clear();
    }
    ::close(fd);
    return bytes;
}

bool fits_storage(const std::filesystem::path& dir, std::uint64_t budget, std::uint64_t extra) {
    if (extra > budget)
        return false;
    return storage_used(dir, budget - extra).has_value();
}

std::optional<std::uint64_t> storage_used(const std::filesystem::path& dir, std::uint64_t budget) {
    auto remaining = budget;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, ec);
    const fs::recursive_directory_iterator end;
    while (!ec && it != end) {
        const auto status = it->symlink_status(ec);
        if (!fs::is_directory(status) && !fs::is_regular_file(status))
            return std::nullopt;
        if (fs::is_regular_file(status)) {
            const auto bytes = it->file_size(ec);
            if (ec || bytes > remaining)
                return std::nullopt;
            remaining -= bytes;
        }
        it.increment(ec);
    }
    if (ec)
        return std::nullopt;
    return budget - remaining;
}

bool commit_exclusive(const std::filesystem::path& path, const std::string& bytes) {
    const auto temporary = path.filename().string() + ".tmp";
    const auto dir = path.parent_path();
    const int fd = ::open(dir.c_str(), kDirectory);
    if (fd < 0)
        return false;
    bool stored = false;
    if (agent::write_private_file((dir / temporary).string(), bytes)) {
        const auto linked = ::linkat(fd, temporary.c_str(), fd, path.filename().c_str(), 0);
        ::unlinkat(fd, temporary.c_str(), 0);
        if (linked == 0)
            stored = ::fsync(fd) == 0;
    }
    ::close(fd);
    return stored;
}

} // namespace agent::plugins::research
