// Security regressions for process teardown, bounded protocol input and tool
// fanout. Every test is hermetic: temporary directories, local fixtures and
// scripted transports, no network or model calls.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

#include "agent.h"
#include "agent/dispatch.h"
#include "agent/job.h"
#include "agent/mcp_transport_stdio.h"
#include "agent/stream_decoder.h"
#include "agent/tool.h"
#include "agent/tools.h"
#include "agent/workspace.h"
#include "tests/test_util.h"

namespace {

constexpr std::size_t kExpectedMaxSseLineBytes = std::size_t(1024) * 1024;
constexpr int kExpectedMaxParallelTools = 8;

struct TempDir {
    std::string path;

    TempDir() {
        std::string tmpl =
            (std::filesystem::temp_directory_path() / "amber_sec_hardening_XXXXXX").string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        char* made = mkdtemp(buf.data());
        if (made)
            path = made;
    }
    ~TempDir() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

struct WorkspaceGuard {
    std::string saved;

    explicit WorkspaceGuard(const std::string& root) : saved(agent::Workspace::workspace_root()) {
        agent::Workspace::set_root(root);
    }
    ~WorkspaceGuard() { agent::Workspace::set_root(saved); }
    WorkspaceGuard(const WorkspaceGuard&) = delete;
    WorkspaceGuard& operator=(const WorkspaceGuard&) = delete;
};

bool process_gone(pid_t pid) {
    return kill(pid, 0) != 0 && errno == ESRCH;
}

pid_t wait_for_pid_file(const std::string& path) {
    pid_t pid = -1;
    agent::test::wait_until(
        [&] {
            std::ifstream f(path);
            std::string line;
            if (!std::getline(f, line) || line.empty())
                return false;
            pid = static_cast<pid_t>(std::atoi(line.c_str()));
            return pid > 0;
        },
        std::chrono::milliseconds(3000));
    return pid;
}

bool wait_gone_or_reap(pid_t pid, std::chrono::milliseconds budget) {
    agent::test::wait_until([&] { return process_gone(pid); }, budget);
    if (process_gone(pid))
        return true;
    kill(pid, SIGKILL);
    agent::test::wait_until([&] { return process_gone(pid); }, std::chrono::milliseconds(2000));
    return false;
}

class BurstProbeTool : public agent::Tool {
public:
    BurstProbeTool(std::atomic<int>& current, std::atomic<int>& max_seen)
        : current_(current), max_seen_(max_seen) {}

    std::string name() const noexcept override { return "burst"; }
    bool is_read_only() const noexcept override { return true; }
    std::string description() const noexcept override { return "concurrency burst probe"; }
    agent::json parameters_schema() const override { return agent::json::object(); }
    agent::ToolResult execute(const agent::json&) const override {
        const int now = current_.fetch_add(1) + 1;
        int seen = max_seen_.load();
        while (now > seen && !max_seen_.compare_exchange_weak(seen, now)) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        current_.fetch_sub(1);
        return {true, "ok", ""};
    }

private:
    std::atomic<int>& current_;
    std::atomic<int>& max_seen_;
};

class RecordingDecoder : public agent::StreamDecoder {
public:
    explicit RecordingDecoder(agent::Message& out) : StreamDecoder(out, {}, "") {}

    std::vector<std::string> payloads;

protected:
    void decode_payload(const std::string& payload) override { payloads.push_back(payload); }
    void decode_end() override {}
};

} // namespace

TEST(job_natural_exit_kills_leftover_process_group) {
    TempDir dir;
    WorkspaceGuard workspace(dir.path);
    const std::string pidfile = dir.path + "/background.pid";
    const std::string command = "trap '' TERM; sleep 300 & echo $! > '" + pidfile + "'; exit 0";
    agent::JobService jobs;
    const std::string id = jobs.start(command, dir.path, 60, 30);
    ASSERT_FALSE(id.empty());
    auto job = jobs.get(id);
    ASSERT(job != nullptr);
    const pid_t child = wait_for_pid_file(pidfile);
    ASSERT(child > 0);
    const bool done =
        agent::test::wait_until([&] { return job->is_done(); }, std::chrono::milliseconds(5000));
    const bool cleaned = wait_gone_or_reap(child, std::chrono::milliseconds(2000));
    jobs.stop(id);
    ASSERT_TRUE(done);
    ASSERT_TRUE(cleaned);
}

TEST(bash_direct_eof_honors_idle_timeout) {
    TempDir dir;
    WorkspaceGuard workspace(dir.path);
    auto tool = agent::make_bash_tool();
    auto r = tool->execute({{"command", "exec 1>&- 2>&-; sleep 2"}, {"timeout", 1}});
    ASSERT_FALSE(r.ok);
    ASSERT(r.error.find("timed out") != std::string::npos);
}

TEST(bash_direct_exit_kills_leftover_process_group) {
    TempDir dir;
    WorkspaceGuard workspace(dir.path);
    const std::string pidfile = dir.path + "/background.pid";
    const std::string command = "trap '' TERM; sleep 300 & echo $! > '" + pidfile + "'; exit 0";
    auto tool = agent::make_bash_tool();
    auto r = tool->execute({{"command", command}, {"timeout", 10}});
    ASSERT_TRUE(r.ok);
    const pid_t child = wait_for_pid_file(pidfile);
    ASSERT(child > 0);
    const bool cleaned = wait_gone_or_reap(child, std::chrono::milliseconds(2000));
    ASSERT_TRUE(cleaned);
}

TEST(mcp_stdio_ignores_unsolicited_response_for_a_future_id) {
    agent::StdioTransport t("tests/fixtures/mcp_echo", {"prime-unsolicited"}, ".", {}, 5000);
    ASSERT_EQ(t.failure_reason(), "");
    auto first = t.request(1, "prime", json::object());
    ASSERT(first.status == agent::McpTransportStatus::Ok);
    ASSERT(first.message.has_value());
    ASSERT(first.message->result.has_value());
    auto second = t.request(2, "ping", json::object());
    ASSERT(second.status == agent::McpTransportStatus::Ok);
    ASSERT(second.message.has_value());
    ASSERT(second.message->result.has_value());
    ASSERT_FALSE(second.message->result->contains("poison"));
    ASSERT_EQ(second.message->result->value("echo", json::object()).value("method", ""), "ping");
    t.shutdown();
}

TEST(mcp_stdio_blocked_write_times_out) {
    TempDir dir;
    const std::string pidfile = dir.path + "/no-read.pid";
    agent::StdioTransport t("tests/fixtures/mcp_echo", {"no-read", pidfile}, ".", {}, 300);
    ASSERT_EQ(t.failure_reason(), "");
    const pid_t child = wait_for_pid_file(pidfile);
    ASSERT(child > 0);
    std::atomic<bool> done{false};
    agent::McpTransportResult result;
    std::thread writer([&] {
        result = t.request(1, "tools/call",
                           {{"name", "x"}, {"arguments", {{"pad", std::string(256 * 1024, 'x')}}}});
        done.store(true);
    });
    const bool returned =
        agent::test::wait_until([&] { return done.load(); }, std::chrono::milliseconds(1500));
    if (!returned)
        kill(child, SIGKILL);
    writer.join();
    if (!returned) {
        t.shutdown();
        ASSERT_TRUE(returned);
    }
    ASSERT(result.status == agent::McpTransportStatus::TransportError);
    ASSERT_FALSE(result.message.has_value());
    t.shutdown();
}

TEST(mcp_stdio_teardown_kills_leftover_process_group) {
    TempDir dir;
    const std::string pidfile = dir.path + "/orphan.pid";
    agent::StdioTransport t("tests/fixtures/mcp_echo", {"orphan", pidfile}, ".", {}, 3000);
    ASSERT_EQ(t.failure_reason(), "");
    const pid_t child = wait_for_pid_file(pidfile);
    ASSERT(child > 0);
    t.shutdown();
    const bool cleaned = wait_gone_or_reap(child, std::chrono::milliseconds(2000));
    ASSERT_TRUE(cleaned);
}

TEST(mcp_stdio_request_timeout_returns_timeout) {
    TempDir dir;
    const std::string pidfile = dir.path + "/silent.pid";
    agent::StdioTransport t("tests/fixtures/mcp_echo", {"silent", pidfile}, ".", {}, 200);
    ASSERT_EQ(t.failure_reason(), "");
    ASSERT(wait_for_pid_file(pidfile) > 0);
    auto r = t.request(1, "ping", json::object());
    ASSERT(r.status == agent::McpTransportStatus::Timeout);
    ASSERT_FALSE(r.message.has_value());
    ASSERT_EQ(t.failure_reason(), "");
    t.shutdown();
}

TEST(mcp_stdio_shutdown_rejects_pending_request) {
    TempDir dir;
    const std::string pidfile = dir.path + "/silent.pid";
    agent::StdioTransport t("tests/fixtures/mcp_echo", {"silent", pidfile}, ".", {}, 5000);
    ASSERT_EQ(t.failure_reason(), "");
    ASSERT(wait_for_pid_file(pidfile) > 0);
    std::atomic<bool> done{false};
    agent::McpTransportResult result;
    std::thread pending([&] {
        result = t.request(1, "ping", json::object());
        done.store(true);
    });
    const bool seen =
        agent::test::wait_until([&] { return std::filesystem::exists(pidfile + ".seen"); },
                                std::chrono::milliseconds(3000));
    t.shutdown();
    pending.join();
    ASSERT_TRUE(seen);
    ASSERT_TRUE(done.load());
    ASSERT(result.status == agent::McpTransportStatus::TransportError);
}

TEST(mcp_stdio_request_after_shutdown_fails_closed) {
    agent::StdioTransport t("tests/fixtures/mcp_echo", {}, ".", {}, 1000);
    ASSERT_EQ(t.failure_reason(), "");
    t.shutdown();
    auto r = t.request(1, "ping", json::object());
    ASSERT(r.status == agent::McpTransportStatus::TransportError);
    ASSERT_FALSE(t.notify("notifications/initialized", json::object()));
    ASSERT_FALSE(t.respond(1, json::object()));
    ASSERT_FALSE(t.respond_error(1, agent::McpError{}));
}

TEST(mcp_stdio_unframed_output_fails_closed) {
    agent::StdioTransport t("tests/fixtures/mcp_echo", {"unframed"}, ".", {}, 1000);
    const bool failed = agent::test::wait_until(
        [&] { return t.failure_reason().find("not newline-framed") != std::string::npos; },
        std::chrono::milliseconds(5000));
    ASSERT_TRUE(failed);
    t.shutdown();
}

TEST(mcp_stdio_invalid_line_fails_closed) {
    agent::StdioTransport t("tests/fixtures/mcp_echo", {"bad-line"}, ".", {}, 1000);
    const bool failed = agent::test::wait_until(
        [&] { return t.failure_reason().find("invalid message") != std::string::npos; },
        std::chrono::milliseconds(5000));
    ASSERT_TRUE(failed);
    t.shutdown();
}

TEST(sse_decoder_ignores_blank_data_payload) {
    agent::Message message;
    RecordingDecoder decoder(message);
    std::string line = "data:   \n";
    ASSERT_EQ(decoder.on_write(line.data(), 1, line.size()), line.size());
    ASSERT_TRUE(decoder.payloads.empty());
    ASSERT_EQ(decoder.stream_error(), "");
}

TEST(sse_decoder_rejects_oversized_unterminated_line) {
    agent::Message message;
    RecordingDecoder decoder(message);
    std::string line(kExpectedMaxSseLineBytes + 1, 'x');
    ASSERT_EQ(decoder.on_write(line.data(), 1, line.size()), 0u);
    ASSERT(decoder.stream_error().find("SSE line exceeded") != std::string::npos);
    ASSERT(decoder.raw_body().size() <= agent::kMaxRawBodyBytes);
    ASSERT_TRUE(decoder.payloads.empty());
}

TEST(sse_decoder_rejects_oversized_terminated_line) {
    agent::Message message;
    RecordingDecoder decoder(message);
    std::string line(kExpectedMaxSseLineBytes + 1, 'x');
    line.push_back('\n');
    ASSERT_EQ(decoder.on_write(line.data(), 1, line.size()), 0u);
    ASSERT(decoder.stream_error().find("SSE line exceeded") != std::string::npos);
    ASSERT_TRUE(decoder.payloads.empty());
}

TEST(sse_decoder_accepts_a_line_at_the_cap) {
    agent::Message message;
    RecordingDecoder decoder(message);
    std::string line = ":" + std::string(kExpectedMaxSseLineBytes - 1, 'x');
    line.push_back('\n');
    ASSERT_EQ(decoder.on_write(line.data(), 1, line.size()), line.size());
    ASSERT_EQ(decoder.stream_error(), "");
    ASSERT_TRUE(decoder.payloads.empty());
}

TEST(dispatch_bounds_parallel_tool_burst) {
    agent::Config cfg;
    cfg.mode = agent::AgentMode::Yolo;
    std::atomic<int> current{0};
    std::atomic<int> max_seen{0};
    agent::ToolRegistry registry;
    registry.register_tool(std::make_unique<BurstProbeTool>(current, max_seen));
    agent::ConversationLog log;
    std::set<std::string> approved;
    agent::AgentHooks hooks;
    agent::Context context;
    agent::json calls = agent::json::array();
    for (int i = 0; i < 16; ++i) {
        calls.push_back({{"id", "c" + std::to_string(i)},
                         {"type", "function"},
                         {"function", {{"name", "burst"}, {"arguments", agent::json::object()}}}});
    }
    ASSERT_TRUE(agent::dispatch_tool_calls(agent::DispatchRequest{
        calls, cfg, registry, hooks, log, approved, nullptr, nullptr, context}));
    ASSERT(max_seen.load() <= kExpectedMaxParallelTools);
    ASSERT_EQ(current.load(), 0);
    ASSERT_EQ(context.get_all().size(), 16u);
}
