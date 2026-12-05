#include "plugins/research/research_files.h"

#include "agent/private_file.h"

#include <fcntl.h>
#include <unistd.h>

namespace agent::plugins::research {

bool commit_exclusive(const std::filesystem::path& path, const std::string& bytes) {
    const std::filesystem::path temporary(path.string() + ".tmp");
    if (!agent::write_private_file(temporary.string(), bytes))
        return false;
    if (::link(temporary.c_str(), path.c_str()) != 0) {
        ::unlink(temporary.c_str());
        return false;
    }
    ::unlink(temporary.c_str());
    const int fd = ::open(path.parent_path().c_str(), O_RDONLY);
    if (fd < 0)
        return false;
    const int synced = ::fsync(fd);
    ::close(fd);
    return synced == 0;
}

} // namespace agent::plugins::research
