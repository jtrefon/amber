#include "plugins/research/research_files.h"

#include "agent/private_file.h"

#include <fcntl.h>
#include <unistd.h>

namespace agent::plugins::research {

bool fits_storage(const std::filesystem::path& dir, std::uint64_t budget, std::uint64_t extra) {
    namespace fs = std::filesystem;
    if (extra > budget)
        return false;
    auto remaining = budget - extra;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, ec);
    const fs::recursive_directory_iterator end;
    while (!ec && it != end) {
        const auto status = it->symlink_status(ec);
        if (!fs::is_directory(status) && !fs::is_regular_file(status))
            return false;
        if (fs::is_regular_file(status)) {
            const auto bytes = it->file_size(ec);
            if (ec || bytes > remaining)
                return false;
            remaining -= bytes;
        }
        it.increment(ec);
    }
    return !ec;
}

bool commit_exclusive(const std::filesystem::path& path, const std::string& bytes) {
    const std::filesystem::path temporary(path.string() + ".tmp");
    const bool wrote = agent::write_private_file(temporary.string(), bytes);
    if (!wrote)
        return false;
    const bool linked = ::link(temporary.c_str(), path.c_str()) == 0;
    if (!linked) {
        ::unlink(temporary.c_str());
        return false;
    }
    ::unlink(temporary.c_str());
    const int fd = ::open(path.parent_path().c_str(), O_RDONLY);
    const bool opened = fd >= 0;
    if (!opened)
        return false;
    const int synced = ::fsync(fd);
    ::close(fd);
    return synced == 0;
}

} // namespace agent::plugins::research
