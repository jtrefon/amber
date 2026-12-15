
#ifndef AGENT_ARCHIVE_UTIL_H
#define AGENT_ARCHIVE_UTIL_H

#include <cstddef>
#include <string>

namespace agent {

constexpr std::size_t kMaxArchiveBytes = 16 * 1024 * 1024;

// Fetch bytes from an http(s) URL (via libcurl) or read a local file, bounded
// by kMaxArchiveBytes. Returns "" with `err` set on failure.
std::string fetch_bytes(const std::string& source, std::string& err);

// Same as fetch_bytes with an explicit byte ceiling. Exposed so callers and
// tests can exercise small bounds without constructing large payloads.
std::string fetch_bytes_limited(const std::string& source, std::string& err,
                                std::size_t max_bytes);

// List the entries of a tar.gz archive (one per line), "" on failure.
// Used to validate archive contents before extraction.
std::string list_tar_gz(const std::string& archive_path);

// Reject an archive whose entries escape the destination or are not regular
// files/directories (symlinks, hardlinks, devices, absolute/parent paths).
// Returns "" when safe, otherwise a human-readable error.
std::string validate_tar_gz(const std::string& archive_path);

// Extract a tar.gz archive into `dest`. Returns "" on success or a
// human-readable error.
std::string unpack_tar_gz(const std::string& archive_path, const std::string& dest);

// Owner-only temporary directory created with mkdtemp and removed in the
// destructor. `ok()` is false when creation failed.
class ScopedTempDir {
public:
    explicit ScopedTempDir(const char* prefix);
    ~ScopedTempDir();
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
    ScopedTempDir(ScopedTempDir&&) = delete;
    ScopedTempDir& operator=(ScopedTempDir&&) = delete;

    bool ok() const noexcept { return !path_.empty(); }
    const std::string& path() const noexcept { return path_; }

private:
    std::string path_;
};

} // namespace agent

#endif // AGENT_ARCHIVE_UTIL_H
