#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <utility>

#include "agent/archive_util.h"
#include "tests/test_util.h"

namespace {

namespace fs = std::filesystem;

std::string unique_dir(const char* tag) {
    static int sequence = 0;
    const fs::path path =
        fs::temp_directory_path() / ("amber-archive-" + std::string(tag) + "-" +
                                     std::to_string(getpid()) + "-" + std::to_string(sequence++));
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
    return path.string();
}

void write_text(const std::string& path, const std::string& text) {
    std::ofstream out(path);
    out << text;
}

// One HTTP response on loopback, then the listener closes. The poll bounds the
// wait so a client that never connects cannot hang the test teardown.
class OneShotReply {
public:
    OneShotReply(int status, std::string body) : status_(status), body_(std::move(body)) {}
    ~OneShotReply() {
        if (worker_.joinable())
            worker_.join();
        if (fd_ >= 0)
            ::close(fd_);
    }

    bool start() {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0)
            return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0)
            return false;
        socklen_t len = sizeof addr;
        if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
            return false;
        port_ = ntohs(addr.sin_port);
        if (::listen(fd_, 1) != 0)
            return false;
        worker_ = std::thread([this] { serve(); });
        return true;
    }

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/x"; }

private:
    void serve() {
        pollfd pending{fd_, POLLIN, 0};
        if (::poll(&pending, 1, 5000) <= 0)
            return;
        const int client = ::accept(fd_, nullptr, nullptr);
        if (client < 0)
            return;
        char request[1024];
        const ssize_t received = ::read(client, request, sizeof request);
        (void)received;
        const std::string response = "HTTP/1.1 " + std::to_string(status_) +
                                     " X\r\nContent-Length: " + std::to_string(body_.size()) +
                                     "\r\nConnection: close\r\n\r\n" + body_;
        const ssize_t sent = ::write(client, response.data(), response.size());
        (void)sent;
        ::close(client);
    }

    int fd_ = -1;
    int port_ = 0;
    int status_;
    std::string body_;
    std::thread worker_;
};

} // namespace

TEST(archive_util_reads_a_local_file) {
    const std::string root = unique_dir("file");
    const std::string path = root + "/body.txt";
    write_text(path, "payload\n");
    std::string err;
    ASSERT_EQ(agent::fetch_bytes(path, err), std::string("payload\n"));
    ASSERT_TRUE(err.empty());
    fs::remove_all(root);
}

TEST(archive_util_rejects_an_oversized_local_file) {
    const std::string root = unique_dir("oversized");
    const std::string path = root + "/huge.tgz";
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ASSERT_TRUE(fd >= 0);
    ASSERT_EQ(::ftruncate(fd, static_cast<off_t>(16LL * 1024 * 1024 + 1)), 0);
    ::close(fd);

    std::string err;
    const std::string body = agent::fetch_bytes(path, err);
    ASSERT_TRUE(body.empty());
    ASSERT_TRUE(err.find("too large") != std::string::npos);
    fs::remove_all(root);
}

TEST(archive_util_reports_a_missing_file) {
    const std::string root = unique_dir("missing");
    std::string err;
    ASSERT_EQ(agent::fetch_bytes(root + "/absent.txt", err), std::string());
    ASSERT(err.find("cannot read file") != std::string::npos);
    fs::remove_all(root);
}

TEST(archive_util_reports_an_unreadable_local_file) {
    const std::string root = unique_dir("unreadable");
    const std::string path = root + "/locked.txt";
    write_text(path, "payload\n");
    ASSERT_EQ(::chmod(path.c_str(), 0000), 0);

    std::string err;
    const std::string body = agent::fetch_bytes(path, err);
    ASSERT_TRUE(body.empty());
    ASSERT_TRUE(err.find("cannot read file") != std::string::npos);

    ASSERT_EQ(::chmod(path.c_str(), 0600), 0);
    fs::remove_all(root);
}

TEST(archive_util_reports_an_https_transport_failure) {
    std::string err;
    const std::string body = agent::fetch_bytes_limited("https://", err, 16);
    ASSERT_TRUE(body.empty());
    ASSERT_TRUE(err.find("download failed") != std::string::npos);
}

TEST(archive_util_fetches_http_and_reports_http_errors) {
    OneShotReply ok(200, "hello");
    ASSERT_TRUE(ok.start());
    std::string err;
    ASSERT_EQ(agent::fetch_bytes(ok.url(), err), std::string("hello"));
    ASSERT_TRUE(err.empty());

    OneShotReply missing(404, "not here");
    ASSERT_TRUE(missing.start());
    ASSERT_EQ(agent::fetch_bytes(missing.url(), err), std::string());
    ASSERT(err.find("HTTP 404") != std::string::npos);
}

TEST(archive_util_lists_and_unpacks_paths_with_spaces_and_quotes) {
    const std::string root = unique_dir("tar");
    write_text(root + "/a.txt", "payload\n");
    const std::string archive = root + "/pack ' edge.tar.gz";
    const std::string dest = root + "/out ' dir";
    fs::create_directories(dest);

    const std::string create = "tar -czf \"" + archive + "\" -C \"" + root + "\" a.txt";
    ASSERT_EQ(std::system(create.c_str()), 0);
    ASSERT_EQ(agent::validate_tar_gz(archive), std::string(""));

    const std::string listing = agent::list_tar_gz(archive);
    ASSERT(listing.find("a.txt") != std::string::npos);

    (void)agent::unpack_tar_gz(archive, dest);
    ASSERT(fs::exists(dest + "/a.txt"));
    std::ifstream in(dest + "/a.txt");
    std::string body;
    std::getline(in, body);
    ASSERT_EQ(body, std::string("payload"));
    fs::remove_all(root);
}

TEST(archive_util_rejects_an_oversized_http_body) {
    OneShotReply ok(200, std::string(64, 'x'));
    ASSERT_TRUE(ok.start());
    std::string err;
    const std::string body = agent::fetch_bytes_limited(ok.url(), err, 16);
    ASSERT_TRUE(body.empty());
    ASSERT_TRUE(err.find("too large") != std::string::npos);
}

TEST(archive_util_validates_tar_entries_before_unpack) {
    const std::string root = unique_dir("unsafe");
    const std::string src = root + "/src";
    fs::create_directories(src);
    write_text(src + "/a.txt", "payload\n");

    const std::string symlink_archive = root + "/sym.tar.gz";
    ASSERT_EQ(::symlink("/etc/hosts", (src + "/link").c_str()), 0);
    ASSERT_EQ(std::system(("tar -czf \"" + symlink_archive + "\" -C \"" + src + "\" .").c_str()),
              0);
    const std::string sym_err = agent::validate_tar_gz(symlink_archive);
    ASSERT_TRUE(sym_err.find("unsafe") != std::string::npos);

    const std::string abs_archive = root + "/abs.tar.gz";
    ASSERT_EQ(
        std::system(
            ("tar -czPf \"" + abs_archive + "\" -C \"" + src + "\" a.txt /etc/hosts").c_str()),
        0);
    const std::string abs_err = agent::validate_tar_gz(abs_archive);
    ASSERT_TRUE(abs_err.find("unsafe") != std::string::npos);

    const std::string trav_archive = root + "/trav.tar.gz";
#ifdef __APPLE__
    const char* transform = "-s ',^,../,'";
#else
    const char* transform = "--transform='s,^,../,'";
#endif
    ASSERT_EQ(
        std::system(("tar -czf \"" + trav_archive + "\" -C \"" + src + "\" " + transform + " a.txt")
                        .c_str()),
        0);
    const std::string trav_err = agent::validate_tar_gz(trav_archive);
    ASSERT_TRUE(trav_err.find("unsafe") != std::string::npos);

    const std::string bad_archive = root + "/bad.tar.gz";
    write_text(bad_archive, "not a tar.gz\n");
    ASSERT_TRUE(!agent::validate_tar_gz(bad_archive).empty());
    fs::remove_all(root);
}

TEST(archive_util_rejects_an_empty_archive) {
    const std::string root = unique_dir("empty");
    const std::string archive = root + "/empty.tar.gz";
    ASSERT_EQ(std::system(("tar -czf \"" + archive + "\" -T /dev/null").c_str()), 0);
    const std::string err = agent::validate_tar_gz(archive);
    ASSERT_TRUE(err.find("empty or unreadable") != std::string::npos);
    fs::remove_all(root);
}

TEST(archive_util_accepts_nested_paths_and_rejects_backslash_names) {
    const std::string root = unique_dir("nested");
    const std::string src = root + "/src";
    fs::create_directories(src + "/nested");
    write_text(src + "/nested/ok.txt", "payload\n");
    const std::string nested = root + "/nested.tar.gz";
    ASSERT_EQ(std::system(("tar -czf \"" + nested + "\" -C \"" + src + "\" .").c_str()), 0);
    ASSERT_EQ(agent::validate_tar_gz(nested), std::string(""));

    write_text(src + "/back\\slash.txt", "payload\n");
    const std::string backslash = root + "/backslash.tar.gz";
    ASSERT_EQ(std::system(("tar -czf \"" + backslash + "\" -C \"" + src + "\" .").c_str()), 0);
    const std::string err = agent::validate_tar_gz(backslash);
    ASSERT_TRUE(err.find("unsafe") != std::string::npos);
    fs::remove_all(root);
}

TEST(archive_util_scoped_temp_dir_is_private_and_removed) {
    std::string path;
    {
        agent::ScopedTempDir dir("amber-archive-cov-");
        ASSERT_TRUE(dir.ok());
        path = dir.path();
        ASSERT_TRUE(path.find("/tmp/amber-archive-cov-") == 0);
        struct stat st {};
        ASSERT_EQ(::stat(path.c_str(), &st), 0);
        ASSERT_EQ(static_cast<int>(st.st_mode) & 0777, 0700);
        write_text(path + "/marker", "x");
    }
    ASSERT_FALSE(fs::exists(path));

    {
        agent::ScopedTempDir fallback(nullptr);
        ASSERT_TRUE(fallback.ok());
        path = fallback.path();
        ASSERT_TRUE(path.find("/tmp/amber-tmp-") == 0);
    }
    ASSERT_FALSE(fs::exists(path));

    const std::string too_long(300, 'x');
    agent::ScopedTempDir failed(too_long.c_str());
    ASSERT_FALSE(failed.ok());
    ASSERT_TRUE(failed.path().empty());
}
