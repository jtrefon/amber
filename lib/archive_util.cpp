
#include "agent/archive_util.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <system_error>
#include <unistd.h>
#include <vector>
#include <curl/curl.h>

namespace agent {

namespace {

struct DownloadBuffer {
    std::string body;
    std::size_t limit = 0;
    bool exceeded = false;
};

size_t download_write_cb(void* ptr, size_t size, size_t nmemb, void* user) {
    auto* out = static_cast<DownloadBuffer*>(user);
    const size_t n = size * nmemb;
    // body.size() can never exceed limit: a chunk that would cross it aborts
    // before append. The subtraction is therefore the remaining capacity.
    if (n > out->limit - out->body.size()) {
        out->exceeded = true;
        return 0; // abort the transfer before buffering past the cap
    }
    out->body.append(static_cast<char*>(ptr), n);
    return n;
}

std::string run_capture(const std::string& cmd) {
    FILE* p = popen(cmd.c_str(), "r");
    if (!p)
        return "";
    std::string out;
    std::array<char, 512> buf{};
    while (fgets(buf.data(), static_cast<int>(buf.size()), p))
        out += buf.data();
    pclose(p);
    return out;
}

// The archive path can come from a downloaded file name or the user; a space
// or a quote must not change the command or split into a second one.
std::string shell_quote(const std::string& value) {
    std::string out = "'";
    for (char c : value) {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += "'";
    return out;
}

std::string too_large_error(std::size_t limit) {
    return "archive is too large (limit " + std::to_string(limit) + " bytes)";
}

std::string make_temp_dir(const std::string& pattern) {
    std::vector<char> buf(pattern.begin(), pattern.end());
    buf.push_back('\0');
    char* made = mkdtemp(buf.data());
    if (!made)
        return {};
    return made;
}

void remove_temp_dir(const std::string& path) {
    if (path.empty())
        return;
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
}

bool is_http_source(const std::string& source) {
    return source.rfind("http://", 0) == 0 || source.rfind("https://", 0) == 0;
}

std::string read_local_bytes(const std::string& source, std::string& err, std::size_t max_bytes) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(source, ec)) {
        err = "cannot read file: " + source;
        return "";
    }
    const auto size = std::filesystem::file_size(source, ec);
    if (ec) {
        err = "cannot read file: " + source;
        return "";
    }
    if (size > max_bytes) {
        err = too_large_error(max_bytes);
        return "";
    }
    std::ifstream f(source, std::ios::binary);
    if (!f) {
        err = "cannot read file: " + source;
        return "";
    }
    std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (body.size() > max_bytes) {
        err = too_large_error(max_bytes);
        return "";
    }
    return body;
}

std::string download_http_bytes(const std::string& source, std::string& err,
                                std::size_t max_bytes) {
    DownloadBuffer buf;
    buf.limit = max_bytes;
    CURL* c = curl_easy_init();
    if (!c) {
        err = "curl init failed";
        return "";
    }
    curl_easy_setopt(c, CURLOPT_URL, source.c_str());
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, download_write_cb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    CURLcode rc = curl_easy_perform(c);
    long http = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
    curl_easy_cleanup(c);
    if (buf.exceeded) {
        err = too_large_error(max_bytes);
        return "";
    }
    if (rc != CURLE_OK) {
        err = std::string("download failed: ") + curl_easy_strerror(rc);
        return "";
    }
    if (http >= 400) {
        err = "download failed: HTTP " + std::to_string(http);
        return "";
    }
    return buf.body;
}

bool has_unsafe_segments(const std::string& raw) {
    if (raw.empty() || raw[0] == '/' || raw.find('\\') != std::string::npos)
        return true;
    std::string name = raw;
    while (name.size() >= 2 && name[0] == '.' && name[1] == '/')
        name.erase(0, 2);
    if (name.empty())
        return false;
    size_t start = 0;
    while (true) {
        const size_t end = name.find('/', start);
        const std::string segment =
            name.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (segment == "..")
            return true;
        if (end == std::string::npos)
            return false;
        start = end + 1;
    }
}

} // namespace

std::string fetch_bytes_limited(const std::string& source, std::string& err,
                                std::size_t max_bytes) {
    if (is_http_source(source))
        return download_http_bytes(source, err, max_bytes);
    return read_local_bytes(source, err, max_bytes);
}

std::string fetch_bytes(const std::string& source, std::string& err) {
    return fetch_bytes_limited(source, err, kMaxArchiveBytes);
}

std::string list_tar_gz(const std::string& archive_path) {
    return run_capture("tar -tzf " + shell_quote(archive_path) + " 2>&1");
}

std::string validate_tar_gz(const std::string& archive_path) {
    const std::string names = list_tar_gz(archive_path);
    if (names.empty())
        return "archive is empty or unreadable";
    std::istringstream names_in(names);
    std::string name;
    while (std::getline(names_in, name)) {
        if (has_unsafe_segments(name))
            return "archive contains an unsafe entry path: " + name;
    }
    const std::string verbose = run_capture("tar -tvzf " + shell_quote(archive_path) + " 2>&1");
    std::istringstream verbose_in(verbose);
    std::string line;
    while (std::getline(verbose_in, line)) {
        // compare(0, 1, ...) is empty-safe; a blank/error line misses both and
        // is rejected instead of indexing an empty string.
        if (line.compare(0, 1, "-") != 0 && line.compare(0, 1, "d") != 0)
            return "archive contains an unsafe entry type: " + line;
    }
    return "";
}

std::string unpack_tar_gz(const std::string& archive_path, const std::string& dest) {
    return run_capture("tar -xzf " + shell_quote(archive_path) + " -C " + shell_quote(dest) +
                       " 2>&1");
}

ScopedTempDir::ScopedTempDir(const char* prefix) {
    const char* chosen = prefix ? prefix : "amber-tmp-";
    path_ = make_temp_dir(std::string("/tmp/") + chosen + "XXXXXX");
}

ScopedTempDir::~ScopedTempDir() {
    remove_temp_dir(path_);
}

} // namespace agent
