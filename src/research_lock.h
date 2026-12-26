#ifndef AMBER_RESEARCH_LOCK_H
#define AMBER_RESEARCH_LOCK_H
#include <filesystem>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace agent::research_host {
// CLI and Work serialize each transaction, including revalidation and the read.
// The human review interval never holds the directory lock.
class StudyLock {
public:
    explicit StudyLock(const std::filesystem::path& root)
        : fd_(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) {}
    StudyLock(const StudyLock&) = delete;
    StudyLock& operator=(const StudyLock&) = delete;
    ~StudyLock() {
        if (fd_ >= 0)
            ::close(fd_);
    }
    bool opened() const { return fd_ >= 0; }
    bool acquire(int mode) const { return opened() && ::flock(fd_, mode | LOCK_NB) == 0; }

private:
    int fd_;
};
} // namespace agent::research_host
#endif
