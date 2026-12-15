#include "tests/stress_support.h"

#include "agent/agent.h"
#include "agent/checkpoint_service.h"
#include "agent/config.h"
#include "agent/dialect.h"
#include "agent/event_bus.h"
#include "agent/git_exec.h"
#include "agent/private_file.h"
#include "agent/profiles.h"
#include "agent/stream_decoder.h"
#include "agent/subagent.h"
#include "agent/task.h"
#include "agent/task_inbox.h"
#include "agent/task_store.h"
#include "agent/workspace.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using agent::json;
using namespace std::chrono_literals;

constexpr int kExitOk = 0;
constexpr int kExitFailed = 1;
constexpr int kExitUsage = 2;
constexpr int kExitWatchdog = 3;

void on_watchdog(int) {
    const char message[] = "resilience_stress: watchdog timeout (exit 3)\n";
    const ssize_t ignored = ::write(STDERR_FILENO, message, sizeof(message) - 1);
    (void)ignored;
    ::_exit(kExitWatchdog);
}

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

void write_text(const std::string& path, const std::string& body) {
    std::error_code ec;
    const fs::path parent = fs::path(path).parent_path();
    if (!parent.empty())
        fs::create_directories(parent, ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    require(static_cast<bool>(out), "cannot write " + path);
    out << body;
    require(static_cast<bool>(out), "short write to " + path);
}

std::string read_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string trimmed(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
        text.pop_back();
    return text;
}

mode_t mode_of(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0)
        return 0;
    return st.st_mode & 0777;
}

double elapsed_seconds(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration_cast<std::chrono::duration<double>>(
               std::chrono::steady_clock::now() - since)
        .count();
}

void update_peak(agent::stress::ResourceSample& peak,
                 const agent::stress::ResourceSample& sample) {
    if (sample.rss_kb > peak.rss_kb)
        peak.rss_kb = sample.rss_kb;
    if (sample.peak_rss_kb > peak.peak_rss_kb)
        peak.peak_rss_kb = sample.peak_rss_kb;
    if (sample.fd_count > peak.fd_count)
        peak.fd_count = sample.fd_count;
    if (sample.thread_count > peak.thread_count)
        peak.thread_count = sample.thread_count;
    if (sample.scratch_bytes > peak.scratch_bytes)
        peak.scratch_bytes = sample.scratch_bytes;
}

class PeakRecorder {
public:
    PeakRecorder(std::string scratch, const agent::stress::ResourceSample& baseline)
        : scratch_(std::move(scratch)), peak_(baseline) {}

    void observe() {
        const auto sample = agent::stress::sample_resources(scratch_);
        std::scoped_lock lock(mtx_);
        update_peak(peak_, sample);
    }

    agent::stress::ResourceSample peak() {
        std::scoped_lock lock(mtx_);
        return peak_;
    }

private:
    std::string scratch_;
    std::mutex mtx_;
    agent::stress::ResourceSample peak_;
};

struct SavedVar {
    std::string name;
    bool had = false;
    std::string value;
};

class ScopedEnv {
public:
    ScopedEnv(const std::string& scratch, const std::string& name) {
        root_ = scratch + "/" + name;
        std::error_code ec;
        fs::create_directories(root_ + "/project", ec);
        fs::create_directories(root_ + "/xdg-config", ec);
        fs::create_directories(root_ + "/xdg-state", ec);
        fs::create_directories(root_ + "/xdg-cache", ec);
        old_root_ = agent::Workspace::project_root();
        set_var("XDG_CONFIG_HOME", root_ + "/xdg-config");
        set_var("XDG_STATE_HOME", root_ + "/xdg-state");
        set_var("XDG_CACHE_HOME", root_ + "/xdg-cache");
        set_var("AMBER_WORKSPACE", root_ + "/project");
        agent::Workspace::set_root(root_ + "/project");
    }

    ~ScopedEnv() {
        for (auto it = saved_.rbegin(); it != saved_.rend(); ++it) {
            if (it->had)
                ::setenv(it->name.c_str(), it->value.c_str(), 1);
            else
                ::unsetenv(it->name.c_str());
        }
        agent::Workspace::set_root(old_root_);
    }

    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

    const std::string& root() const noexcept { return root_; }
    std::string project() const { return root_ + "/project"; }

private:
    void set_var(const std::string& name, const std::string& value) {
        const char* old = std::getenv(name.c_str());
        saved_.push_back({name, old != nullptr, old ? old : ""});
        ::setenv(name.c_str(), value.c_str(), 1);
    }

    std::string root_;
    std::string old_root_;
    std::vector<SavedVar> saved_;
};

class ScratchDir {
public:
    ScratchDir() {
        std::error_code ec;
        const fs::path base = fs::temp_directory_path(ec);
        require(!ec, "cannot resolve temp directory: " + ec.message());
        std::string tmpl = (base / "amber-stress-XXXXXX").string();
        std::vector<char> buffer(tmpl.begin(), tmpl.end());
        buffer.push_back('\0');
        char* made = ::mkdtemp(buffer.data());
        require(made != nullptr, std::string("mkdtemp failed: ") + std::strerror(errno));
        path_ = made;
    }

    ~ScratchDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;

    const std::string& path() const noexcept { return path_; }

private:
    std::string path_;
};

agent::Config stress_config() {
    agent::Config cfg;
    cfg.mode = agent::AgentMode::Yolo;
    cfg.stream = false;
    cfg.max_tool_iterations = 8;
    cfg.system_prompt_path = "prompts/system.md";
    cfg.tools_prompt_path = "prompts/tools.md";
    return cfg;
}

agent::TaskRecord task_record(const std::string& owner, const std::string& label) {
    agent::TaskRecord record;
    record.kind = agent::TaskKind::Command;
    record.owner.owner_id = owner;
    record.label = label;
    return record;
}

agent::SpawnRequest worker_request(const std::string& label, const std::string& owner,
                                   const std::string& project) {
    agent::SpawnRequest request;
    request.goal = "stress worker " + label;
    request.context = "bounded deterministic stress task";
    request.expect = "short report";
    request.label = label;
    request.owner.owner_id = owner;
    request.owner.project_root = project;
    return request;
}

class Barrier {
public:
    explicit Barrier(int target) : target_(target) {}

    bool arrive() {
        std::unique_lock<std::mutex> lock(mtx_);
        ++arrived_;
        if (arrived_ >= target_) {
            cv_.notify_all();
            return true;
        }
        return cv_.wait_for(lock, std::chrono::seconds(10),
                            [&] { return arrived_ >= target_; });
    }

private:
    std::mutex mtx_;
    std::condition_variable cv_;
    int target_;
    int arrived_ = 0;
};

class BarrierClient : public agent::LLMClient {
public:
    BarrierClient(std::shared_ptr<Barrier> barrier, std::string reply)
        : barrier_(std::move(barrier)), reply_(std::move(reply)) {}

    agent::ServerInfo probe_server() const override {
        agent::ServerInfo info;
        info.ok = true;
        info.model = "stress-fake";
        return info;
    }

    agent::Message chat(const std::vector<agent::Message>&,
                        const std::vector<std::shared_ptr<agent::Tool>>&,
                        agent::Stats* stats) override {
        require(barrier_->arrive(), "concurrent worker barrier timed out");
        if (stats) {
            stats->prompt_tokens = 4;
            stats->completion_tokens = 2;
            stats->valid = true;
            stats->finish_reason = "stop";
        }
        agent::Message message;
        message.role = "assistant";
        message.content = reply_;
        return message;
    }

    agent::Message chat_stream(const std::vector<agent::Message>& messages,
                               const std::vector<std::shared_ptr<agent::Tool>>& tools,
                               const std::function<void(const agent::StreamChunk&)>&,
                               agent::Stats* stats) override {
        return chat(messages, tools, stats);
    }

private:
    std::shared_ptr<Barrier> barrier_;
    std::string reply_;
};

struct TaggedLog {
    std::mutex mtx;
    std::vector<std::string> entries;

    std::vector<std::string> snapshot() {
        std::scoped_lock lock(mtx);
        return entries;
    }
};

class TaggedClient : public agent::LLMClient {
public:
    TaggedClient(const agent::Config& cfg, std::shared_ptr<TaggedLog> log)
        : provider_(cfg.provider_name), model_(cfg.model), api_base_(cfg.api_base),
          log_(std::move(log)) {}

    agent::ServerInfo probe_server() const override {
        agent::ServerInfo info;
        info.ok = true;
        info.model = model_;
        return info;
    }

    agent::Message chat(const std::vector<agent::Message>&,
                        const std::vector<std::shared_ptr<agent::Tool>>&,
                        agent::Stats* stats) override {
        const std::string tag = provider_ + "|" + model_ + "|" + api_base_;
        {
            std::scoped_lock lock(log_->mtx);
            log_->entries.push_back(tag + "|" + session_id_);
        }
        if (stats) {
            stats->prompt_tokens = 8;
            stats->completion_tokens = 4;
            stats->valid = true;
            stats->finish_reason = "stop";
        }
        agent::Message message;
        message.role = "assistant";
        message.content = tag;
        return message;
    }

    agent::Message chat_stream(const std::vector<agent::Message>& messages,
                               const std::vector<std::shared_ptr<agent::Tool>>& tools,
                               const std::function<void(const agent::StreamChunk&)>&,
                               agent::Stats* stats) override {
        return chat(messages, tools, stats);
    }

    void set_session_id(const std::string& id) override { session_id_ = id; }

private:
    std::string provider_;
    std::string model_;
    std::string api_base_;
    std::shared_ptr<TaggedLog> log_;
    std::string session_id_;
};

struct StartGate {
    std::mutex mtx;
    std::condition_variable cv;
    bool started = false;
    int started_count = 0;

    void signal_one() {
        std::scoped_lock lock(mtx);
        ++started_count;
        started = true;
        cv.notify_all();
    }

    bool wait_started(std::chrono::milliseconds budget) {
        std::unique_lock<std::mutex> lock(mtx);
        return cv.wait_for(lock, budget, [&] { return started; });
    }

    bool wait_count(int target, std::chrono::milliseconds budget) {
        std::unique_lock<std::mutex> lock(mtx);
        return cv.wait_for(lock, budget, [&] { return started_count >= target; });
    }
};

class StreamClient : public agent::LLMClient {
public:
    StreamClient(agent::CancellationToken token, std::string reply, bool wait_for_cancel,
                 std::shared_ptr<StartGate> gate)
        : token_(std::move(token)), reply_(std::move(reply)), wait_for_cancel_(wait_for_cancel),
          gate_(std::move(gate)) {}

    agent::ServerInfo probe_server() const override { return {}; }

    agent::Message chat(const std::vector<agent::Message>&,
                        const std::vector<std::shared_ptr<agent::Tool>>&,
                        agent::Stats* stats) override {
        if (stats) {
            stats->prompt_tokens = 5;
            stats->completion_tokens = 3;
            stats->valid = true;
            stats->finish_reason = "stop";
        }
        agent::Message message;
        message.role = "assistant";
        message.content = reply_;
        return message;
    }

    agent::Message chat_stream(const std::vector<agent::Message>&,
                               const std::vector<std::shared_ptr<agent::Tool>>&,
                               const std::function<void(const agent::StreamChunk&)>& on_chunk,
                               agent::Stats* stats) override {
        if (gate_)
            gate_->signal_one();
        if (wait_for_cancel_) {
            while (!token_.is_requested())
                std::this_thread::sleep_for(1ms);
            throw agent::CancelledError("cancelled");
        }
        for (char c : reply_) {
            agent::StreamChunk chunk;
            chunk.delta = std::string(1, c);
            on_chunk(chunk);
        }
        if (stats) {
            stats->prompt_tokens = 5;
            stats->completion_tokens = static_cast<long>(reply_.size());
            stats->valid = true;
            stats->finish_reason = "stop";
        }
        agent::Message message;
        message.role = "assistant";
        message.content = reply_;
        return message;
    }

private:
    agent::CancellationToken token_;
    std::string reply_;
    bool wait_for_cancel_;
    std::shared_ptr<StartGate> gate_;
};

class BlockingClient : public agent::LLMClient {
public:
    BlockingClient(agent::CancellationToken token, std::shared_ptr<StartGate> gate)
        : token_(std::move(token)), gate_(std::move(gate)) {}

    agent::ServerInfo probe_server() const override { return {}; }

    agent::Message chat(const std::vector<agent::Message>&,
                        const std::vector<std::shared_ptr<agent::Tool>>&,
                        agent::Stats*) override {
        gate_->signal_one();
        while (!token_.is_requested())
            std::this_thread::sleep_for(1ms);
        throw agent::CancelledError("cancelled");
    }

    agent::Message chat_stream(const std::vector<agent::Message>& messages,
                               const std::vector<std::shared_ptr<agent::Tool>>& tools,
                               const std::function<void(const agent::StreamChunk&)>&,
                               agent::Stats* stats) override {
        return chat(messages, tools, stats);
    }

private:
    agent::CancellationToken token_;
    std::shared_ptr<StartGate> gate_;
};

class Scenario {
public:
    virtual ~Scenario() = default;
    virtual const char* name() const noexcept = 0;
    virtual std::string step(int iteration) = 0;
};

class ConcurrentWorkersScenario : public Scenario {
public:
    ConcurrentWorkersScenario(const std::string& scratch, int workers, PeakRecorder* recorder)
        : scratch_(scratch), workers_(workers), recorder_(recorder) {}

    const char* name() const noexcept override { return "concurrent_sessions_workers"; }

    std::string step(int iteration) override {
        const std::string root = scratch_ + "/workers";
        const std::string project = root + "/project";
        std::error_code ec;
        fs::create_directories(project, ec);
        agent::TaskStore store(root + "/state", root + "/cache");
        agent::EventBus bus;
        agent::TaskService tasks(bus);
        tasks.attach_store(&store);
        agent::SubAgentExecutor executor;
        executor.set_tasks(&tasks);
        executor.set_parallel(true);
        executor.set_max(workers_);
        executor.set_config(stress_config());
        executor.set_artifact_root(root + "/artifacts");
        auto barrier = std::make_shared<Barrier>(workers_);
        executor.set_factory([barrier, iteration](const agent::Config&) {
            return std::make_unique<BarrierClient>(barrier,
                                                   "worker-ok-" + std::to_string(iteration));
        });
        agent::ToolRegistry registry;
        std::vector<std::string> ids;
        std::vector<std::string> owners;
        for (int i = 0; i < workers_; ++i) {
            const std::string owner = (i % 2 == 0) ? "workers-a" : "workers-b";
            std::string error;
            const std::string id = executor.spawn(
                worker_request("task-" + std::to_string(iteration) + "-" + std::to_string(i), owner,
                               project),
                registry, error);
            require(!id.empty(), "worker spawn failed: " + error);
            ids.push_back(id);
            owners.push_back(owner);
        }
        for (const auto& id : ids)
            require(std::count(ids.begin(), ids.end(), id) == 1, "duplicate worker id");
        agent::CancellationToken token;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const auto terminal = tasks.wait_for_terminal(ids[i], 10000, token);
            require(terminal.has_value(), "worker did not reach a terminal state");
            require(terminal->state == agent::TaskState::Succeeded,
                    "worker state " + std::string(agent::task_state_name(terminal->state)));
            require(terminal->owner.owner_id == owners[i], "worker owner mismatch");
            const auto disk = store.load(ids[i]);
            require(disk.has_value() && disk->state == agent::TaskState::Succeeded,
                    "worker record was not persisted");
            const std::string transcript = root + "/artifacts/" + ids[i] + "/transcript.jsonl";
            require(fs::exists(transcript) && !read_text(transcript).empty(),
                    "worker transcript missing");
        }
        require(tasks.list("workers-a").size() + tasks.list("workers-b").size() ==
                    tasks.all().size(),
                "owner scoping disagrees with the inventory");
        require(executor.active() == 0, "workers still active before shutdown");
        if (recorder_)
            recorder_->observe();
        executor.shutdown();
        require(executor.active() == 0, "executor still active after shutdown");
        return {};
    }

private:
    std::string scratch_;
    int workers_;
    PeakRecorder* recorder_;
};

class StreamingScenario : public Scenario {
public:
    explicit StreamingScenario(const std::string& scratch) : scratch_(scratch) {}

    const char* name() const noexcept override { return "streaming_cancel"; }

    std::string step(int) override {
        ScopedEnv env(scratch_, "streaming");
        const std::string project = env.project();
        check_decoder();
        check_streaming_turn(project);
        check_cancel_mid_stream(project);
        return {};
    }

private:
    void check_decoder() const {
        agent::Message out;
        int chunks = 0;
        bool saw_done = false;
        auto decoder = agent::make_dialect("openai")->make_decoder(
            out, [&](const agent::StreamChunk& chunk) {
                if (chunk.done)
                    saw_done = true;
                else if (!chunk.delta.empty())
                    ++chunks;
            },
            "");
        require(decoder != nullptr, "openai dialect has no stream decoder");
        const std::string sse =
            "data: {\"choices\":[{\"delta\":{\"content\":\"hello \"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"world\"}}]}\n\n"
            "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":7,\"completion_tokens\":3,"
            "\"total_tokens\":10}}\n\n"
            "data: [DONE]\n\n";
        for (std::size_t i = 0; i < sse.size(); ++i)
            decoder->on_write(sse.data() + i, 1, 1);
        decoder->finalize();
        decoder->finalize();
        require(out.content == "hello world", "stream decoder assembled wrong content");
        require(chunks == 2, "stream decoder emitted the wrong delta count");
        require(saw_done, "stream decoder missed the terminal chunk");
        require(decoder->prompt_tokens() == 7 && decoder->completion_tokens() == 3,
                "stream decoder lost usage counters");
    }

    void check_streaming_turn(const std::string&) const {
        agent::Config cfg = stress_config();
        cfg.stream = true;
        agent::ToolRegistry registry;
        int token_hooks = 0;
        agent::AgentHooks hooks;
        hooks.on_token = [&](const std::string&) { ++token_hooks; };
        agent::AgentDeps deps;
        const std::string reply_text = "streaming-reply";
        deps.client_factory = [reply_text](const agent::Config& c) {
            return std::make_unique<StreamClient>(c.cancel_token, reply_text, false, nullptr);
        };
        agent::Agent agent(cfg, registry, hooks, std::move(deps));
        const std::string reply = agent.run("stream this");
        require(reply == reply_text, "streamed turn returned wrong reply");
        require(token_hooks == static_cast<int>(reply_text.size()),
                "streamed turn lost token hooks");
        require(!agent.context().get_all().empty(), "streamed turn left no context");
    }

    void check_cancel_mid_stream(const std::string&) const {
        agent::Config cfg = stress_config();
        cfg.stream = true;
        cfg.cancel_token = agent::CancellationToken{};
        agent::ToolRegistry registry;
        auto gate = std::make_shared<StartGate>();
        std::atomic<bool> saw_cancel_status{false};
        agent::AgentHooks hooks;
        hooks.on_status = [&](const std::string& line) {
            if (line.find("cancelled") != std::string::npos)
                saw_cancel_status.store(true);
        };
        agent::AgentDeps deps;
        deps.client_factory = [gate](const agent::Config& c) {
            return std::make_unique<StreamClient>(c.cancel_token, "never-finished", true, gate);
        };
        agent::Agent agent(cfg, registry, hooks, std::move(deps));
        std::thread canceller([&] {
            gate->wait_started(std::chrono::seconds(10));
            agent.request_cancel();
        });
        std::string reply;
        try {
            reply = agent.run("cancel this stream");
        } catch (...) {
            canceller.join();
            throw;
        }
        canceller.join();
        require(reply.empty(), "cancelled stream fabricated a reply");
        require(saw_cancel_status.load(), "cancelled stream did not report cancellation");
        for (const auto& message : agent.context().get_all())
            require(message.content.find("error during generation") == std::string::npos,
                    "cancelled stream injected an error message");
    }

    std::string scratch_;
};

class ProviderSwitchScenario : public Scenario {
public:
    explicit ProviderSwitchScenario(const std::string& scratch) : scratch_(scratch) {}

    const char* name() const noexcept override { return "provider_switch"; }

    std::string step(int iteration) override {
        ScopedEnv env(scratch_, "provider");
        const agent::Profile alpha = make_profile("alpha", "alpha-provider",
                                                  "http://127.0.0.1:9/alpha/v1", "alpha-model");
        const agent::Profile beta = make_profile("beta", "beta-provider",
                                                 "http://127.0.0.1:9/beta/v1", "beta-model");
        require(agent::save_profile(alpha), "cannot save alpha profile");
        require(agent::save_profile(beta), "cannot save beta profile");

        auto log = std::make_shared<TaggedLog>();
        agent::Config cfg = stress_config();
        cfg.provider_name = alpha.provider_name;
        cfg.api_base = alpha.api_base;
        cfg.model = alpha.model;
        agent::ToolRegistry registry;
        agent::AgentDeps deps;
        deps.client_factory = [log](const agent::Config& c) {
            return std::make_unique<TaggedClient>(c, log);
        };
        agent::Agent agent(cfg, registry, {}, std::move(deps));
        agent.set_owner_id("stress-provider");

        const std::string base_tag = alpha.provider_name + "|" + alpha.model + "|" + alpha.api_base;
        std::string reply = agent.run("turn 0-" + std::to_string(iteration));
        require(reply == base_tag, "initial provider reply mismatch");
        require(agent.context().get_all().size() == 3u, "initial turn context size mismatch");

        for (int turn = 1; turn <= 3; ++turn) {
            const agent::Profile& next = (turn % 2 == 1) ? beta : alpha;
            const auto loaded = agent::load_profile(next.name);
            require(loaded.has_value(), "saved profile could not be loaded");
            agent::Config resolved = cfg;
            agent::apply_profile(resolved, *loaded);
            agent.set_provider(resolved, resolved.model);
            const std::string expected = loaded->provider_name + "|" + loaded->model + "|" +
                                         loaded->api_base;
            const std::size_t before = agent.context().get_all().size();
            reply = agent.run("turn " + std::to_string(turn) + "-" + std::to_string(iteration));
            require(reply == expected, "provider switch reply mismatch");
            require(agent.context().get_all().size() == before + 2u,
                    "provider switch lost conversation history");
            const auto snapshot = agent.config_snapshot();
            require(snapshot->provider_name == loaded->provider_name &&
                        snapshot->model == loaded->model &&
                        snapshot->api_base == loaded->api_base,
                    "provider snapshot does not match the switch");
            const auto entries = log->snapshot();
            require(!entries.empty(), "fake client recorded no request");
            require(entries.back() == expected + "|stress-provider",
                    "provider switch lost the conversation identity: " + entries.back());
        }
        return {};
    }

private:
    static agent::Profile make_profile(const std::string& name, const std::string& provider,
                                       const std::string& base, const std::string& model) {
        agent::Profile profile;
        profile.name = name;
        profile.provider_name = provider;
        profile.flavor = "openai";
        profile.api_base = base;
        profile.model = model;
        return profile;
    }

    std::string scratch_;
};

class CancellationScenario : public Scenario {
public:
    CancellationScenario(const std::string& scratch, int workers, PeakRecorder* recorder)
        : scratch_(scratch), workers_(workers), recorder_(recorder) {}

    const char* name() const noexcept override { return "cancellation_shutdown"; }

    std::string step(int) override {
        cancel_phase();
        shutdown_phase();
        return {};
    }

private:
    std::vector<std::string> spawn_blocked(agent::SubAgentExecutor& executor, agent::TaskService& tasks,
                                           agent::ToolRegistry& registry,
                                           std::shared_ptr<StartGate> gate) {
        executor.set_tasks(&tasks);
        executor.set_parallel(true);
        executor.set_max(workers_);
        executor.set_config(stress_config());
        executor.set_artifact_root(scratch_ + "/cancel/artifacts");
        executor.set_factory([gate](const agent::Config& c) {
            return std::make_unique<BlockingClient>(c.cancel_token, gate);
        });
        std::vector<std::string> ids;
        for (int i = 0; i < workers_; ++i) {
            const std::string owner = (i % 2 == 0) ? "cancel-a" : "cancel-b";
            std::string error;
            const std::string id = executor.spawn(
                worker_request("block-" + std::to_string(i), owner, scratch_ + "/cancel/project"),
                registry, error);
            require(!id.empty(), "blocked worker spawn failed: " + error);
            ids.push_back(id);
        }
        require(gate->wait_count(workers_, std::chrono::seconds(10)),
                "blocked workers did not start");
        if (recorder_)
            recorder_->observe();
        return ids;
    }

    void cancel_phase() {
        agent::EventBus bus;
        agent::TaskService tasks(bus);
        agent::SubAgentExecutor executor;
        agent::ToolRegistry registry;
        auto gate = std::make_shared<StartGate>();
        const auto ids = spawn_blocked(executor, tasks, registry, gate);
        agent::CancellationToken token;
        for (const auto& id : ids)
            require(tasks.cancel(id, "stress cancel", token), "worker cancel returned false");
        for (const auto& id : ids) {
            const auto record = tasks.get(id);
            require(record.has_value() && record->state == agent::TaskState::Cancelled,
                    "cancelled worker did not end Cancelled");
        }
        executor.shutdown();
        require(executor.active() == 0, "executor reported active workers after cancel");
    }

    void shutdown_phase() {
        agent::EventBus bus;
        agent::TaskService tasks(bus);
        agent::SubAgentExecutor executor;
        agent::ToolRegistry registry;
        auto gate = std::make_shared<StartGate>();
        const auto ids = spawn_blocked(executor, tasks, registry, gate);
        executor.shutdown();
        require(executor.active() == 0, "executor reported active workers after shutdown");
        for (const auto& id : ids) {
            const auto record = tasks.get(id);
            require(record.has_value() && record->state == agent::TaskState::Cancelled,
                    "shutdown worker did not end Cancelled");
        }
    }

    std::string scratch_;
    int workers_;
    PeakRecorder* recorder_;
};

class RestartScenario : public Scenario {
public:
    explicit RestartScenario(const std::string& scratch) : root_(scratch + "/restart") {}

    const char* name() const noexcept override { return "restart_recovery"; }

    std::string step(int iteration) override {
        const std::string state = root_ + "/state";
        const std::string cache = root_ + "/cache";
        agent::TaskStore store(state, cache);
        std::string running_id;
        std::string queued_id;
        std::string done_id;
        std::string clean_run_id;
        std::string clean_queued_id;
        {
            agent::EventBus bus;
            agent::TaskService tasks(bus);
            tasks.attach_store(&store);
            running_id = tasks.create(task_record("restart", "running-" + std::to_string(iteration)));
            require(!running_id.empty(), "could not create running task");
            require(tasks.started(running_id, 100), "could not start running task");
            require(tasks.progress(running_id, "working"), "could not progress running task");
            queued_id = tasks.create(task_record("restart", "queued-" + std::to_string(iteration)));
            require(!queued_id.empty(), "could not create queued task");
            done_id = tasks.create(task_record("restart", "done-" + std::to_string(iteration)));
            require(!done_id.empty(), "could not create done task");
            require(tasks.started(done_id, 50), "could not start done task");
            agent::TaskResult result;
            result.exit_code = 0;
            result.summary = "ok-" + std::to_string(iteration);
            require(tasks.finish(done_id, agent::TaskState::Succeeded, result),
                    "could not finish done task");
        }
        {
            agent::EventBus bus;
            agent::TaskService tasks(bus);
            tasks.attach_store(&store);
            require(tasks.restore_from_store() >= 3u, "restart did not restore persisted records");
            const auto running = tasks.get(running_id);
            require(running.has_value() && running->state == agent::TaskState::Unknown,
                    "running task did not become Unknown on restart");
            require(running->progress == "working", "running task lost progress on restart");
            require(running->error.find("host exited") != std::string::npos,
                    "running task restart error missing");
            const auto queued = tasks.get(queued_id);
            require(queued.has_value() && queued->state == agent::TaskState::Cancelled &&
                        queued->cancel_reason == "host restarted before start",
                    "queued task did not become Cancelled on restart");
            const auto done = tasks.get(done_id);
            require(done.has_value() && done->state == agent::TaskState::Succeeded &&
                        done->result.summary == "ok-" + std::to_string(iteration),
                    "terminal task changed across restart");
            const auto disk_running = store.load(running_id);
            require(disk_running.has_value() && disk_running->state == agent::TaskState::Unknown,
                    "restart rule was not persisted");

            clean_run_id = tasks.create(task_record("restart", "clean-run"));
            require(!clean_run_id.empty(), "could not create clean shutdown running task");
            require(tasks.started(clean_run_id, 200), "could not start clean shutdown task");
            clean_queued_id = tasks.create(task_record("restart", "clean-queued"));
            require(!clean_queued_id.empty(), "could not create clean shutdown queued task");
            tasks.shutdown();
            const auto clean_run = tasks.get(clean_run_id);
            require(clean_run.has_value() && clean_run->state == agent::TaskState::Interrupted,
                    "clean shutdown did not interrupt the running task");
            const auto clean_queued = tasks.get(clean_queued_id);
            require(clean_queued.has_value() &&
                        clean_queued->state == agent::TaskState::Cancelled &&
                        clean_queued->cancel_reason == "host shut down before start",
                    "clean shutdown did not cancel the queued task");
        }
        {
            agent::EventBus bus;
            agent::TaskService tasks(bus);
            tasks.attach_store(&store);
            tasks.restore_from_store();
            const auto clean_run = tasks.get(clean_run_id);
            require(clean_run.has_value() && clean_run->state == agent::TaskState::Interrupted,
                    "Interrupted state did not survive restart");
            const auto clean_queued = tasks.get(clean_queued_id);
            require(clean_queued.has_value() &&
                        clean_queued->state == agent::TaskState::Cancelled &&
                        clean_queued->cancel_reason == "host shut down before start",
                    "clean-shutdown Cancelled state did not survive restart");
            const auto disk_clean = store.load(clean_run_id);
            require(disk_clean.has_value() && disk_clean->state == agent::TaskState::Interrupted,
                    "clean shutdown transition was not persisted");
        }
        return {};
    }

private:
    std::string root_;
};

class InterruptedWritesScenario : public Scenario {
public:
    explicit InterruptedWritesScenario(const std::string& scratch) : scratch_(scratch) {}

    const char* name() const noexcept override { return "interrupted_writes"; }

    std::string step(int iteration) override {
        const std::string root = scratch_ + "/interrupted";
        agent::TaskStore store(root + "/state", root + "/cache");
        agent::TaskRecord good = task_record("interrupted", "good");
        good.id = "task_ir_" + std::to_string(iteration);
        good.state = agent::TaskState::Succeeded;
        good.created_ms = 100 + iteration;
        good.last_activity_ms = 100 + iteration;
        good.ended_ms = 101 + iteration;
        good.result.summary = "good-" + std::to_string(iteration);
        good.delivered_at_ms = 110 + iteration;
        require(store.save(good), "good task record could not be saved");
        write_text(store.records_dir() + "/" + good.id + ".json.tmp-crash",
                   "{\"schema\":1,\"id\":");
        const std::string broken_id = "broken_" + std::to_string(iteration);
        const std::string future_id = "future_" + std::to_string(iteration);
        write_text(store.records_dir() + "/" + broken_id + ".json", "{ this is not json");
        write_text(store.records_dir() + "/" + future_id + ".json",
                   R"({"schema":99,"id":"future"})");
        const auto listed = store.list("interrupted");
        bool found = false;
        for (const auto& record : listed)
            if (record.id == good.id)
                found = true;
        require(found, "good record missing after interrupted writes");
        require(store.skipped() >= 2u, "malformed/future records were not counted as skipped");
        const auto loaded = store.load(good.id);
        require(loaded.has_value() && loaded->result.summary == good.result.summary,
                "good record changed after interrupted writes");
        require(!store.load(broken_id).has_value(), "malformed record loaded as a task");
        require(!store.load(future_id).has_value(), "future record loaded as a task");

        ScopedEnv env(scratch_, "interrupted");
        agent::Profile profile;
        profile.name = "atomic";
        profile.provider_name = "custom";
        profile.api_base = "http://127.0.0.1:9/v1";
        profile.model = "v1";
        require(agent::save_profile(profile), "first profile save failed");
        write_text(agent::profile_path("atomic") + ".tmp.stale", "{ partial");
        profile.model = "v2-" + std::to_string(iteration);
        require(agent::save_profile(profile), "second profile save failed");
        const auto loaded_profile = agent::load_profile("atomic");
        require(loaded_profile.has_value() && loaded_profile->model == profile.model,
                "profile atomic overwrite did not keep the newest content");
        const auto profiles = agent::load_profiles();
        require(profiles.size() == 1u && profiles[0].model == profile.model,
                "profile listing was confused by the temp sibling");

        const std::string direct = env.root() + "/direct.txt";
        require(agent::write_private_file(direct, "first"), "first private write failed");
        write_text(direct + ".tmp.stale", "{ partial");
        const std::string second = "second-" + std::to_string(iteration);
        require(agent::write_private_file(direct, second), "second private write failed");
        require(read_text(direct) == second, "private atomic overwrite lost content");
        return {};
    }

private:
    std::string scratch_;
};

class StaleMessagesScenario : public Scenario {
public:
    explicit StaleMessagesScenario(const std::string& scratch) : scratch_(scratch) {}

    const char* name() const noexcept override { return "stale_messages"; }

    std::string step(int iteration) override {
        const std::string root = scratch_ + "/stale/step_" + std::to_string(iteration);
        agent::TaskStore store(root + "/state", root + "/cache");
        std::string delivered_id;
        {
            agent::EventBus bus;
            agent::TaskService tasks(bus);
            tasks.attach_store(&store);
            agent::TaskInbox inbox(bus, tasks);
            delivered_id = tasks.create(task_record("stale", "delivered"));
            require(!delivered_id.empty(), "could not create delivered task");
            require(tasks.started(delivered_id, 1), "could not start delivered task");
            require(tasks.finish(delivered_id, agent::TaskState::Succeeded, {}),
                    "could not finish delivered task");
            auto pending = inbox.take("stale");
            require(pending.size() == 1u && pending[0].task_id == delivered_id,
                    "completed task was not delivered once");
            require(inbox.take("stale").empty(), "taken completion was delivered twice");
            agent::TaskCompletion duplicate;
            duplicate.task_id = delivered_id;
            duplicate.owner_id = "stale";
            duplicate.kind = agent::TaskKind::Command;
            duplicate.state = agent::TaskState::Succeeded;
            duplicate.prompt_text = "duplicate";
            inbox.post(duplicate);
            require(inbox.pending("stale") == 1u, "duplicate completion created a second entry");
            inbox.ack("stale", {delivered_id});
            require(inbox.pending("stale") == 0u, "ack did not clear the completion");
            inbox.post(duplicate);
            require(inbox.pending("stale") == 0u, "acked duplicate completion was re-queued");
            require(!tasks.started(delivered_id, 2), "late start changed a terminal task");
            require(!tasks.progress(delivered_id, "late"), "late progress changed a terminal task");
            require(!tasks.finish(delivered_id, agent::TaskState::Failed, {}),
                    "late finish changed a terminal task");
            agent::CancellationToken token;
            require(!tasks.cancel(delivered_id, "late", token),
                    "late cancel changed a terminal task");
            const auto record = tasks.get(delivered_id);
            require(record.has_value() && record->state == agent::TaskState::Succeeded,
                    "terminal record state changed");
            const auto disk = store.load(delivered_id);
            require(disk.has_value() && disk->delivered_at_ms != 0,
                    "ack was not persisted to the task record");
        }

        std::string undelivered_id;
        {
            agent::EventBus bus;
            agent::TaskService tasks(bus);
            tasks.attach_store(&store);
            agent::TaskInbox inbox(bus, tasks);
            undelivered_id = tasks.create(task_record("stale", "undelivered"));
            require(!undelivered_id.empty(), "could not create undelivered task");
            require(tasks.started(undelivered_id, 10), "could not start undelivered task");
            require(tasks.finish(undelivered_id, agent::TaskState::Succeeded, {}),
                    "could not finish undelivered task");
            require(inbox.pending("stale") == 1u, "undelivered completion was not queued");
        }
        {
            const auto disk = store.undelivered("stale");
            require(disk.size() == 1u && disk[0].id == undelivered_id,
                    "restart would redeliver an acked task or lose the pending one");
        }
        {
            agent::EventBus bus;
            agent::TaskService tasks(bus);
            tasks.attach_store(&store);
            require(tasks.restore_from_store() >= 2u, "restored inventory missed tasks");
            agent::TaskInbox inbox(bus, tasks);
            require(inbox.seed_undelivered() == 1u, "restart seeded the wrong undelivered count");
            auto pending = inbox.take("stale");
            require(pending.size() == 1u && pending[0].task_id == undelivered_id,
                    "restart delivered the wrong completion");
            inbox.ack("stale", {undelivered_id});
            const auto disk = store.load(undelivered_id);
            require(disk.has_value() && disk->delivered_at_ms != 0,
                    "restart ack was not persisted");
        }
        {
            agent::EventBus bus;
            agent::TaskService tasks(bus);
            tasks.attach_store(&store);
            tasks.restore_from_store();
            agent::TaskInbox inbox(bus, tasks);
            require(inbox.seed_undelivered() == 0u, "delivered task was seeded again");
        }
        return {};
    }

private:
    std::string scratch_;
};

class CheckpointScenario : public Scenario {
public:
    explicit CheckpointScenario(const std::string& scratch) : scratch_(scratch) {
        root_ = scratch + "/checkpoint";
        std::error_code ec;
        fs::remove_all(root_, ec);
        ScopedEnv env(scratch, "checkpoint");
        project_ = fs::weakly_canonical(env.project()).string();
        require(run_git({"init", "-q"}) == 0, "git init failed");
        require(run_git({"config", "user.email", "stress@example.com"}) == 0,
                "git config email failed");
        require(run_git({"config", "user.name", "Stress Harness"}) == 0,
                "git config name failed");
        write_text(project_ + "/a.txt", "base\n");
        write_text(project_ + "/staged.txt", "base\n");
        require(run_git({"add", "-A"}) == 0, "git add failed");
        require(run_git({"commit", "-q", "-m", "init"}) == 0, "git commit failed");
        service_ = std::make_unique<agent::CheckpointService>(project_, session_);
        const auto initial = service_->before_turn();
        require(initial.kind == agent::CheckpointChangeKind::Created,
                "initial checkpoint failed: " + initial.error);
        write_text(project_ + "/staged.txt", "staged\n");
        require(run_git({"add", "staged.txt"}) == 0, "git add staged failed");
        head_ = git_output({"rev-parse", "HEAD"});
        cached_ = git_output({"diff", "--cached", "--name-only"});
        require(!head_.empty(), "could not read initial HEAD");
    }

    const char* name() const noexcept override { return "checkpoint_rollback"; }

    std::string step(int iteration) override {
        ScopedEnv env(scratch_, "checkpoint");
        write_text(project_ + "/a.txt", "step " + std::to_string(iteration) + "\n");
        const std::string extra = project_ + "/extra-" + std::to_string(iteration) + ".txt";
        write_text(extra, "extra\n");
        const auto after = service_->after_turn("stress turn " + std::to_string(iteration));
        require(after.ok() && after.kind == agent::CheckpointChangeKind::Created,
                "after_turn failed: " + after.error);
        const fs::path lock =
            fs::path(agent::Workspace::state_dir_for(project_)) / "checkpoints" /
            (session_ + ".index.lock");
        if (iteration % 3 == 0)
            write_text(lock.string(), "stale");
        const auto rolled = service_->rollback("0");
        require(rolled.ok() && rolled.kind == agent::CheckpointChangeKind::Restored,
                "rollback failed: " + rolled.error);
        require(rolled.error.empty(), "rollback recorded an error: " + rolled.error);
        require(!fs::exists(lock), "stale checkpoint index lock survived rollback");
        require(read_text(project_ + "/a.txt") == "base\n", "rollback restored wrong content");
        require(!fs::exists(extra), "rollback left an untracked file from the turn");
        require(git_output({"rev-parse", "HEAD"}) == head_, "rollback moved user HEAD");
        require(git_output({"diff", "--cached", "--name-only"}) == cached_,
                "rollback moved the user index");
        return {};
    }

private:
    int run_git(const std::vector<std::string>& args) const {
        return agent::run_git(project_, args).status;
    }

    std::string git_output(const std::vector<std::string>& args) const {
        const agent::GitResult result = agent::run_git(project_, args);
        return trimmed(result.output);
    }

    std::string scratch_;
    std::string root_;
    std::string project_;
    std::string session_ = "stress-session";
    std::string head_;
    std::string cached_;
    std::unique_ptr<agent::CheckpointService> service_;
};

class MigrationScenario : public Scenario {
public:
    explicit MigrationScenario(const std::string& scratch) : scratch_(scratch) {
        const std::string project = scratch + "/migration/project";
        write_text(project + "/.amber/sessions/legacy.json", legacy_sessions_);
        write_text(project + "/.amber/settings", "model=legacy-model\n");
    }

    const char* name() const noexcept override { return "migration"; }

    std::string step(int iteration) override {
        ScopedEnv env(scratch_, "migration");
        const std::string project = env.project();
        agent::Config cfg;
        cfg.provider_name = "custom";
        cfg.api_base = "http://127.0.0.1:9/v1";
        cfg.model = "legacy-model";
        if (iteration == 0) {
            require(agent::ensure_default_profile(cfg), "profile migration did not run");
            const auto def = agent::load_profile("default");
            require(def.has_value() && def->model == "legacy-model" &&
                        def->provider_name == "custom",
                    "migrated default profile has wrong connection");
            agent::Profile edited = *def;
            edited.model = "edited-model";
            require(agent::save_profile(edited), "could not edit migrated profile");
        } else {
            require(!agent::ensure_default_profile(cfg), "profile migration ran twice");
            const auto def = agent::load_profile("default");
            require(def.has_value() && def->model == "edited-model",
                    "profile migration clobbered the edited default");
        }

        agent::Workspace::adopt_legacy_state("sessions");
        require(fs::exists(project + "/.amber/sessions/legacy.json"),
                "legacy sessions original was removed");
        const std::string state_sessions = agent::Workspace::state_dir() + "/sessions";
        if (iteration == 0) {
            require(read_text(state_sessions + "/legacy.json") == legacy_sessions_,
                    "legacy sessions were not copied into state");
            write_text(state_sessions + "/legacy.json", "keep-me");
        } else {
            require(read_text(state_sessions + "/legacy.json") == "keep-me",
                    "legacy adoption overwrote the state copy");
        }
        agent::Workspace::adopt_legacy_state("sessions");
        require(read_text(state_sessions + "/legacy.json") == "keep-me",
                "second legacy adoption overwrote the state copy");

        const std::string settings = agent::Workspace::settings_path();
        if (iteration == 0) {
            require(read_text(settings).find("legacy-model") != std::string::npos,
                    "legacy settings were not adopted");
            write_text(settings, "state-setting\n");
        } else {
            require(read_text(settings) == "state-setting\n",
                    "settings adoption overwrote the state copy");
        }

        const std::string config = agent::global_config_path();
        write_text(config, "api_key=secret\n");
        require(::chmod(config.c_str(), 0644) == 0, "chmod config failed");
        const std::string providers = agent::global_config_dir() + "/providers";
        write_text(providers + "/old.conf", "api_key=secret\n");
        require(::chmod((providers + "/old.conf").c_str(), 0644) == 0, "chmod provider failed");
        agent::secure_private_state();
        agent::secure_private_state();
        require(mode_of(config) == 0600, "private migration did not narrow config");
        require(mode_of(providers) == 0700, "private migration did not narrow providers dir");
        require(mode_of(providers + "/old.conf") == 0600,
                "private migration did not narrow provider file");
        return {};
    }

private:
    std::string scratch_;
    const std::string legacy_sessions_ = "{\"id\":\"legacy\"}\n";
};

struct Options {
    agent::stress::Ceilings ceilings;
    std::string json_path;
    bool help = false;
};

void assign_long_option(const std::string& key, long value, agent::stress::Ceilings& ceilings);
void assign_double_option(const std::string& key, double value, agent::stress::Ceilings& ceilings);

bool parse_long_value(const std::string& text, long& value) {
    try {
        std::size_t used = 0;
        const long parsed = std::stol(text, &used);
        if (used != text.size())
            return false;
        value = parsed;
        return true;
    } catch (...) {
        return false;
    }
}

bool parse_double_value(const std::string& text, double& value) {
    try {
        std::size_t used = 0;
        const double parsed = std::stod(text, &used);
        if (used != text.size())
            return false;
        value = parsed;
        return true;
    } catch (...) {
        return false;
    }
}

bool parse_options(int argc, char** argv, Options& options, std::string& error) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i] ? argv[i] : "";
        if (arg == "--help" || arg == "-h") {
            options.help = true;
            continue;
        }
        std::string key = arg;
        std::string value;
        bool has_inline = false;
        const std::size_t equals = arg.find('=');
        if (equals != std::string::npos) {
            key = arg.substr(0, equals);
            value = arg.substr(equals + 1);
            has_inline = true;
        }
        auto need_value = [&]() -> bool {
            if (has_inline)
                return true;
            if (i + 1 >= argc)
                return false;
            value = argv[++i] ? argv[i] : "";
            return true;
        };
        if (!need_value()) {
            error = "missing value for " + key;
            return false;
        }
        long long_value = 0;
        double double_value = 0.0;
        if (key == "--json") {
            options.json_path = value;
        } else if (key == "--steps" || key == "--workers" || key == "--max-rss-mib" ||
                   key == "--max-rss-growth-mib" || key == "--max-fds" ||
                   key == "--max-fd-growth" || key == "--max-threads" ||
                   key == "--max-thread-growth" || key == "--max-scratch-mib") {
            if (!parse_long_value(value, long_value)) {
                error = "invalid integer for " + key + ": " + value;
                return false;
            }
            if ((key == "--steps" || key == "--workers") &&
                (long_value < -1000000 || long_value > 1000000)) {
                error = "out of range integer for " + key + ": " + value;
                return false;
            }
            assign_long_option(key, long_value, options.ceilings);
        } else if (key == "--max-seconds" || key == "--max-latency-p99-ms" ||
                   key == "--max-latency-ms") {
            if (!parse_double_value(value, double_value)) {
                error = "invalid number for " + key + ": " + value;
                return false;
            }
            assign_double_option(key, double_value, options.ceilings);
        } else {
            error = "unknown option: " + key;
            return false;
        }
    }
    return true;
}

void assign_long_option(const std::string& key, long value, agent::stress::Ceilings& ceilings) {
    if (key == "--steps")
        ceilings.steps = static_cast<int>(value);
    else if (key == "--workers")
        ceilings.workers = static_cast<int>(value);
    else if (key == "--max-rss-mib")
        ceilings.max_rss_mib = value;
    else if (key == "--max-rss-growth-mib")
        ceilings.max_rss_growth_mib = value;
    else if (key == "--max-fds")
        ceilings.max_fds = value;
    else if (key == "--max-fd-growth")
        ceilings.max_fd_growth = value;
    else if (key == "--max-threads")
        ceilings.max_threads = value;
    else if (key == "--max-thread-growth")
        ceilings.max_thread_growth = value;
    else if (key == "--max-scratch-mib")
        ceilings.max_scratch_mib = value;
}

void assign_double_option(const std::string& key, double value, agent::stress::Ceilings& ceilings) {
    if (key == "--max-seconds")
        ceilings.max_seconds = value;
    else if (key == "--max-latency-p99-ms")
        ceilings.max_latency_p99_ms = value;
    else if (key == "--max-latency-ms")
        ceilings.max_latency_ms = value;
}

void print_usage(std::ostream& out) {
    out << "usage: resilience_stress [options]\n"
        << "\n"
        << "Hermetic bounded baseline stress harness (#759). No network, no model, no Docker.\n"
        << "Exit codes: 0 pass; 1 invariant/ceiling failure; 2 usage or host guard refusal;\n"
        << "            3 hard watchdog timeout.\n"
        << "\n"
        << "Options (defaults in parentheses):\n"
        << "  --steps N                  scenario steps, 1..200 (12)\n"
        << "  --workers N                concurrent workers, 1..16 (4)\n"
        << "  --max-seconds S            total wall ceiling, (0, 300] (45)\n"
        << "  --max-rss-mib N            peak RSS ceiling (256)\n"
        << "  --max-rss-growth-mib N     final-baseline RSS growth ceiling (32)\n"
        << "  --max-fds N                final/peak open fd ceiling (128)\n"
        << "  --max-fd-growth N          final-baseline fd growth ceiling (16)\n"
        << "  --max-threads N            final/peak thread ceiling (32)\n"
        << "  --max-thread-growth N      final-baseline thread growth ceiling (4)\n"
        << "  --max-latency-p99-ms N     step p99 latency ceiling (2000)\n"
        << "  --max-latency-ms N         step max latency ceiling (5000)\n"
        << "  --max-scratch-mib N        scratch tree byte ceiling (64)\n"
        << "  --json PATH                write the report as JSON\n"
        << "  --help                     show this help\n"
        << "\n"
        << "Host guards (no bypass): memory headroom >= 30%, scratch disk free >= 512 MiB,\n"
        << "git available. See docs/spec/resilience-stress.md.\n";
}

json resource_json(const agent::stress::ResourceSample& sample) {
    return json{{"rss_kb", sample.rss_kb},
                {"peak_rss_kb", sample.peak_rss_kb},
                {"fd_count", sample.fd_count},
                {"thread_count", sample.thread_count},
                {"scratch_bytes", sample.scratch_bytes}};
}

json checks_json(const std::vector<agent::stress::Check>& checks) {
    json out = json::array();
    for (const auto& check : checks)
        out.push_back(json{{"name", check.name},
                           {"ok", check.ok},
                           {"actual", check.actual},
                           {"limit", check.limit}});
    return out;
}

bool write_json_report(const std::string& path, bool passed, const Options& options,
                       int steps_completed, double elapsed,
                       const agent::stress::ResourceSample& baseline,
                       const agent::stress::ResourceSample& final_sample,
                       const agent::stress::ResourceSample& peak,
                       const agent::stress::LatencyStats& latency,
                       const std::vector<agent::stress::Check>& checks,
                       const std::vector<std::string>& failures,
                       std::string& error) {
    json doc;
    doc["tool"] = "resilience_stress";
    doc["verdict"] = passed ? "pass" : "fail";
    doc["steps_requested"] = options.ceilings.steps;
    doc["steps_completed"] = steps_completed;
    doc["workers"] = options.ceilings.workers;
    doc["elapsed_seconds"] = elapsed;
    doc["ceilings"] = json{{"max_rss_mib", options.ceilings.max_rss_mib},
                           {"max_rss_growth_mib", options.ceilings.max_rss_growth_mib},
                           {"max_fds", options.ceilings.max_fds},
                           {"max_fd_growth", options.ceilings.max_fd_growth},
                           {"max_threads", options.ceilings.max_threads},
                           {"max_thread_growth", options.ceilings.max_thread_growth},
                           {"max_latency_p99_ms", options.ceilings.max_latency_p99_ms},
                           {"max_latency_ms", options.ceilings.max_latency_ms},
                           {"max_seconds", options.ceilings.max_seconds},
                           {"max_scratch_mib", options.ceilings.max_scratch_mib}};
    doc["baseline"] = resource_json(baseline);
    doc["final"] = resource_json(final_sample);
    doc["peak"] = resource_json(peak);
    doc["latency"] = json{{"count", latency.count},
                          {"p50_ms", latency.p50_ms},
                          {"p99_ms", latency.p99_ms},
                          {"max_ms", latency.max_ms}};
    doc["checks"] = checks_json(checks);
    doc["failures"] = failures;
    std::error_code ec;
    const fs::path parent = fs::path(path).parent_path();
    if (!parent.empty())
        fs::create_directories(parent, ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "cannot write JSON report to " + path;
        return false;
    }
    out << doc.dump(2) << "\n";
    if (!out) {
        error = "short write to JSON report " + path;
        return false;
    }
    return true;
}

void print_report(const Options& options, int steps_completed, double elapsed,
                  const agent::stress::ResourceSample& baseline,
                  const agent::stress::ResourceSample& final_sample,
                  const agent::stress::ResourceSample& peak,
                  const agent::stress::LatencyStats& latency,
                  const std::vector<agent::stress::Check>& checks, bool passed,
                  const std::vector<std::string>& failures,
                  const std::map<std::string, int>& failure_counts) {
    std::cout << "resilience_stress: " << (passed ? "PASS" : "FAIL") << "\n"
              << "  steps: requested=" << options.ceilings.steps
              << " completed=" << steps_completed << " workers=" << options.ceilings.workers
              << " elapsed=" << elapsed << "s\n";
    std::cout << "  scenarios:\n";
    const std::vector<std::string> names = {"concurrent_sessions_workers", "streaming_cancel",
                                            "provider_switch",              "cancellation_shutdown",
                                            "restart_recovery",             "interrupted_writes",
                                            "stale_messages",               "checkpoint_rollback",
                                            "migration"};
    for (const auto& name : names) {
        const auto it = failure_counts.find(name);
        const int failed = it == failure_counts.end() ? 0 : it->second;
        std::cout << "    " << name << ": " << (failed == 0 ? "pass" : "fail")
                  << " (failed=" << failed << "/" << steps_completed << ")\n";
    }
    std::cout << "  resources:\n"
              << "    rss_kb: baseline=" << baseline.rss_kb << " final=" << final_sample.rss_kb
              << " peak=" << std::max(final_sample.peak_rss_kb, peak.rss_kb) << "\n"
              << "    open_fds: baseline=" << baseline.fd_count
              << " final=" << final_sample.fd_count << " peak=" << peak.fd_count << "\n"
              << "    threads: baseline=" << baseline.thread_count
              << " final=" << final_sample.thread_count << " peak=" << peak.thread_count << "\n"
              << "    scratch_bytes: final=" << final_sample.scratch_bytes
              << " peak=" << peak.scratch_bytes << "\n"
              << "    latency_ms: samples=" << latency.count << " p50=" << latency.p50_ms
              << " p99=" << latency.p99_ms << " max=" << latency.max_ms << "\n";
    std::cout << "  checks:\n";
    for (const auto& check : checks)
        std::cout << "    [" << (check.ok ? "PASS" : "FAIL") << "] " << check.name
                  << " actual=" << check.actual << " limit=" << check.limit << "\n";
    if (!failures.empty()) {
        std::cout << "  failures:\n";
        for (const auto& failure : failures)
            std::cout << "    - " << failure << "\n";
    }
}

} // namespace

int main(int argc, char** argv) {
    Options options;
    std::string error;
    if (!parse_options(argc, argv, options, error)) {
        std::cerr << "resilience_stress: " << error << "\n";
        return kExitUsage;
    }
    if (options.help) {
        print_usage(std::cout);
        return kExitOk;
    }
    agent::stress::HostPolicy policy;
    if (!agent::stress::validate_ceilings(options.ceilings, policy, &error)) {
        std::cerr << "resilience_stress: invalid ceilings: " << error << "\n";
        return kExitUsage;
    }
    std::unique_ptr<ScratchDir> scratch;
    try {
        scratch = std::make_unique<ScratchDir>();
    } catch (const std::exception& e) {
        std::cerr << "resilience_stress: " << e.what() << "\n";
        return kExitUsage;
    }
    const agent::stress::HostFacts facts = agent::stress::sample_host_facts(scratch->path());
    if (!agent::stress::evaluate_host_guard(facts, policy, &error)) {
        std::cerr << "resilience_stress: refused: " << error << "\n";
        return kExitUsage;
    }
    const agent::GitResult git = agent::run_git(scratch->path(), {"--version"});
    if (git.status != 0) {
        std::cerr << "resilience_stress: refused: git is required for checkpoint scenarios\n";
        return kExitUsage;
    }
    ScopedEnv base_env(scratch->path(), "base");
    std::signal(SIGALRM, on_watchdog);
    const unsigned watchdog_seconds =
        static_cast<unsigned>(std::ceil(options.ceilings.max_seconds)) + 5u;
    ::alarm(watchdog_seconds);
    const auto run_start = std::chrono::steady_clock::now();
    const auto baseline = agent::stress::sample_resources(scratch->path());
    PeakRecorder peak_recorder(scratch->path(), baseline);
    std::vector<std::unique_ptr<Scenario>> scenarios;
    try {
        scenarios.push_back(std::make_unique<ConcurrentWorkersScenario>(
            scratch->path(), options.ceilings.workers, &peak_recorder));
        scenarios.push_back(std::make_unique<StreamingScenario>(scratch->path()));
        scenarios.push_back(std::make_unique<ProviderSwitchScenario>(scratch->path()));
        scenarios.push_back(std::make_unique<CancellationScenario>(
            scratch->path(), options.ceilings.workers, &peak_recorder));
        scenarios.push_back(std::make_unique<RestartScenario>(scratch->path()));
        scenarios.push_back(std::make_unique<InterruptedWritesScenario>(scratch->path()));
        scenarios.push_back(std::make_unique<StaleMessagesScenario>(scratch->path()));
        scenarios.push_back(std::make_unique<CheckpointScenario>(scratch->path()));
        scenarios.push_back(std::make_unique<MigrationScenario>(scratch->path()));
    } catch (const std::exception& e) {
        ::alarm(0);
        std::cerr << "resilience_stress: setup failed: " << e.what() << "\n";
        return kExitUsage;
    }
    std::vector<double> latencies;
    std::vector<std::string> failures;
    std::map<std::string, int> failure_counts;
    int steps_completed = 0;
    bool stopped_early = false;
    for (int step = 0; step < options.ceilings.steps && !stopped_early; ++step) {
        for (auto& scenario : scenarios) {
            const auto started = std::chrono::steady_clock::now();
            std::string failure;
            try {
                failure = scenario->step(step);
            } catch (const std::exception& e) {
                failure = e.what();
            } catch (...) {
                failure = "unknown exception";
            }
            const double ms = std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(
                                  std::chrono::steady_clock::now() - started)
                                  .count();
            latencies.push_back(ms);
            if (!failure.empty()) {
                ++failure_counts[scenario->name()];
                if (failures.size() < 100)
                    failures.push_back(std::string(scenario->name()) + " step " +
                                       std::to_string(step) + ": " + failure);
            }
            peak_recorder.observe();
            if (elapsed_seconds(run_start) > options.ceilings.max_seconds) {
                stopped_early = true;
                if (failures.size() < 100)
                    failures.push_back("duration ceiling reached; remaining scenario steps skipped");
                break;
            }
        }
        ++steps_completed;
    }
    const double elapsed = elapsed_seconds(run_start);
    const auto final_sample = agent::stress::sample_resources(scratch->path());
    auto peak = peak_recorder.peak();
    if (final_sample.peak_rss_kb > peak.peak_rss_kb)
        peak.peak_rss_kb = final_sample.peak_rss_kb;
    const auto latency = agent::stress::summarize_latencies(latencies);
    auto checks = agent::stress::evaluate_ceilings(baseline, final_sample, peak,
                                                   options.ceilings, latency, elapsed);
    bool passed = failures.empty() && agent::stress::verdict_passed(checks);
    ::alarm(0);
    print_report(options, steps_completed, elapsed, baseline, final_sample, peak, latency, checks,
                 passed, failures, failure_counts);
    if (!options.json_path.empty()) {
        std::string json_error;
        if (!write_json_report(options.json_path, passed, options, steps_completed, elapsed,
                               baseline, final_sample, peak, latency, checks, failures,
                               json_error)) {
            std::cerr << "resilience_stress: " << json_error << "\n";
            passed = false;
        }
    }
    std::cout << "VERDICT: " << (passed ? "PASS" : "FAIL") << "\n";
    return passed ? kExitOk : kExitFailed;
}
