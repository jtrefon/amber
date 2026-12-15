// Redacted diagnostic support bundle: allowlisted identity/counters/guidance,
// no credentials or raw transcripts, bounded reads, safe target handling.

#include "agent/support_bundle.h"
#include "agent/config.h"
#include "agent/config_paths.h"
#include "agent/profiles.h"
#include "agent/task.h"
#include "agent/task_store.h"
#include "agent/version.h"
#include "agent/workspace.h"
#include "tests/test_util.h"

#include <nlohmann/json.hpp>

#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

mode_t mode_of(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0)
        return 0;
    return st.st_mode & 0777;
}

struct ScopedEnv {
    explicit ScopedEnv(const char* name) : name_(name) {
        const char* value = std::getenv(name);
        had_ = value != nullptr;
        if (value)
            saved_ = value;
    }
    ~ScopedEnv() {
        if (had_)
            setenv(name_.c_str(), saved_.c_str(), 1);
        else
            unsetenv(name_.c_str());
    }
    void set(const std::string& value) { setenv(name_.c_str(), value.c_str(), 1); }
    void unset() { unsetenv(name_.c_str()); }
    std::string name_;
    std::string saved_;
    bool had_ = false;
};

void write_text(const fs::path& path, const std::string& text) {
    std::error_code ignored;
    fs::create_directories(path.parent_path(), ignored);
    std::ofstream file(path.string(), std::ios::binary);
    file << text;
}

std::string read_text(const fs::path& path) {
    std::ifstream file(path.string(), std::ios::binary);
    std::ostringstream out;
    out << file.rdbuf();
    return out.str();
}

bool has_text(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

struct SupportFixture {
    agent::test::XdgGuard xdg;
    std::string saved_cwd;
    std::string saved_root;
    fs::path root;
    ScopedEnv model_env{"AMBER_MODEL"};
    ScopedEnv api_key_env{"AMBER_API_KEY"};
    ScopedEnv term_env{"TERM"};

    explicit SupportFixture(const std::string& name)
        : xdg("support_bundle_" + name), saved_cwd(fs::current_path().string()),
          saved_root(agent::Workspace::process_project_root()),
          root(fs::temp_directory_path() / ("amber-support-bundle-" + name)) {
        fs::remove_all(root);
        fs::create_directories(root);
        agent::Workspace::set_root(root.string());
        fs::current_path(root);
        model_env.unset();
        api_key_env.unset();
        term_env.set("xterm-256color");
    }
    ~SupportFixture() {
        std::error_code ignored;
        fs::current_path(fs::path(saved_cwd), ignored);
        agent::Workspace::set_root(saved_root);
        fs::remove_all(root, ignored);
    }
};

struct CliRun {
    int code = -1;
    std::string out;
    std::string err;
};

CliRun run_cli(const std::vector<std::string>& args,
               const agent::SupportBundleOptions& options = {}) {
    std::ostringstream out;
    std::ostringstream err;
    CliRun result;
    result.code = agent::run_support_bundle_cli(args, out, err, options);
    result.out = out.str();
    result.err = err.str();
    return result;
}

struct ScopedFileSizeLimit {
    using SignalHandler = void (*)(int);

    explicit ScopedFileSizeLimit(rlim_t soft_bytes) {
        ok_ = ::getrlimit(RLIMIT_FSIZE, &saved_) == 0;
        if (!ok_)
            return;
        struct rlimit limit = saved_;
        limit.rlim_cur = soft_bytes;
        ok_ = ::setrlimit(RLIMIT_FSIZE, &limit) == 0;
        if (!ok_)
            return;
        previous_signal_ = std::signal(SIGXFSZ, SIG_IGN);
    }
    ~ScopedFileSizeLimit() {
        if (!ok_)
            return;
        (void)::setrlimit(RLIMIT_FSIZE, &saved_);
        std::signal(SIGXFSZ, previous_signal_);
    }
    ScopedFileSizeLimit(const ScopedFileSizeLimit&) = delete;
    ScopedFileSizeLimit& operator=(const ScopedFileSizeLimit&) = delete;

    bool ok() const { return ok_; }

    struct rlimit saved_ {};
    SignalHandler previous_signal_ = SIG_DFL;
    bool ok_ = false;
};

std::size_t entry_count(const fs::path& dir) {
    std::size_t count = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        (void)entry;
        ++count;
    }
    return count;
}

void configure_identity(const agent::Profile& profile, const std::string& pin = {}) {
    ASSERT_TRUE(agent::save_profile(profile));
    const std::string global = "profile=" + profile.name + "\n" + pin;
    write_text(agent::global_config_path(), global);
}

agent::Profile secret_profile() {
    agent::Profile profile;
    profile.name = "work";
    profile.provider_name = "acme";
    profile.flavor = "openai";
    profile.api_base = "https://user:SENTINEL_ENDPOINT_PASSWORD@example.invalid/v1?token=abc";
    profile.api_key = "sk-profile-SENTINEL_PROFILE_KEY_123456";
    profile.model = "model-safe";
    return profile;
}

agent::TaskRecord make_task(const std::string& id, agent::TaskKind kind, agent::TaskState state,
                            agent::TaskNotify notify, std::int64_t delivered_ms) {
    agent::TaskRecord record;
    record.id = id;
    record.kind = kind;
    record.state = state;
    record.notify = notify;
    record.owner.owner_id = "owner1";
    record.owner.project_root = "/SENTINEL_PROJECT_ROOT";
    record.owner.worktree = "/SENTINEL_WORKTREE";
    record.label = "SENTINEL_LABEL_" + id;
    record.command = "SENTINEL_COMMAND secret";
    record.goal = "SENTINEL_GOAL secret";
    record.cwd = "/SENTINEL_CWD";
    record.progress = "SENTINEL_PROGRESS";
    record.result.summary = "SENTINEL_SUMMARY";
    record.result.output_tail = "SENTINEL_OUTPUT_TAIL";
    record.result.artifact_path = "/SENTINEL_ARTIFACT";
    record.error = "SENTINEL_ERROR";
    record.cancel_reason = "SENTINEL_CANCEL_REASON";
    record.created_ms = 1000 + static_cast<std::int64_t>(id.size());
    record.started_ms = record.created_ms + 1;
    record.last_activity_ms = record.created_ms + 2;
    record.ended_ms = record.created_ms + 3;
    record.delivered_at_ms = delivered_ms;
    return record;
}

void save_task(agent::TaskStore& store, const agent::TaskRecord& record) {
    ASSERT_TRUE(store.save(record));
}

nlohmann::json read_bundle_json(const fs::path& target) {
    return nlohmann::json::parse(read_text(target / "support.json"));
}

std::vector<std::string> sentinel_values() {
    return {"SENTINEL_ENDPOINT_PASSWORD",
            "SENTINEL_PROFILE_KEY",
            "SENTINEL_TRANSCRIPT_PROMPT",
            "SENTINEL_TRANSCRIPT_REPLY",
            "SENTINEL_LOG_LINE",
            "SENTINEL_ERROR_LOG",
            "SENTINEL_ARTIFACT",
            "SENTINEL_PLUGIN_COMMENT",
            "SENTINEL_PLUGIN_SETTING",
            "SENTINEL_API_KEY_ENV",
            "SENTINEL_LABEL_",
            "SENTINEL_COMMAND",
            "SENTINEL_GOAL",
            "SENTINEL_PROGRESS",
            "SENTINEL_SUMMARY",
            "SENTINEL_OUTPUT_TAIL",
            "SENTINEL_ERROR",
            "SENTINEL_CANCEL_REASON",
            "SENTINEL_CWD",
            "SENTINEL_PROJECT_ROOT",
            "SENTINEL_WORKTREE",
            "SENTINEL_ARTIFACT"};
}

void assert_no_sentinels(const std::string& json_text, const std::string& summary_text) {
    for (const std::string& sentinel : sentinel_values()) {
        ASSERT_FALSE(has_text(json_text, sentinel));
        ASSERT_FALSE(has_text(summary_text, sentinel));
    }
}

} // namespace

TEST(support_bundle_contains_identity_counters_and_guidance) {
    SupportFixture f("full");
    configure_identity(secret_profile());
    f.api_key_env.set("sk-env-SENTINEL_API_KEY_ENV_123456");

    const std::string state = agent::Workspace::state_dir();
    const fs::path sessions = fs::path(state) / "sessions";
    write_text(
        sessions / "sess-one.json",
        R"({"id":"sess-one","title":"SENTINEL_TRANSCRIPT_PROMPT","messages":[{"role":"user","content":"SENTINEL_TRANSCRIPT_PROMPT"},{"role":"assistant","content":"SENTINEL_TRANSCRIPT_REPLY"}]})");
    write_text(sessions / "index.json", "{}");
    write_text(sessions / "workspace.json", "{}");
    write_text(sessions / "notes.txt", "SENTINEL_LOG_LINE");
    write_text(sessions / "a", "short");
    std::error_code ec;
    fs::create_directories(sessions / "folder.json");
    fs::create_symlink("sess-one.json", sessions / "link.json", ec);
    ASSERT_FALSE(ec);

    write_text(fs::path(state) / "logs" / "transcript.jsonl", "SENTINEL_LOG_LINE\n");
    write_text(fs::path(state) / "logs" / "errors.jsonl", "SENTINEL_ERROR_LOG\n");
    write_text(fs::path(state) / "artifacts" / "a1", "SENTINEL_ARTIFACT");

    agent::TaskStore store(state, agent::cache_dir());
    save_task(store, make_task("task_queued", agent::TaskKind::Command, agent::TaskState::Queued,
                               agent::TaskNotify::Auto, 0));
    save_task(store, make_task("task_running", agent::TaskKind::Watch, agent::TaskState::Running,
                               agent::TaskNotify::Auto, 0));
    save_task(store, make_task("task_succeeded", agent::TaskKind::Worker,
                               agent::TaskState::Succeeded, agent::TaskNotify::Auto, 500));
    save_task(store, make_task("task_failed", agent::TaskKind::Command, agent::TaskState::Failed,
                               agent::TaskNotify::Silent, 0));
    save_task(store, make_task("task_cancelled", agent::TaskKind::Worker,
                               agent::TaskState::Cancelled, agent::TaskNotify::Digest, 0));
    save_task(store, make_task("task_timedout", agent::TaskKind::Command,
                               agent::TaskState::TimedOut, agent::TaskNotify::Auto, 0));
    save_task(store, make_task("task_interrupted", agent::TaskKind::Watch,
                               agent::TaskState::Interrupted, agent::TaskNotify::Auto, 0));
    save_task(store, make_task("task_unknown", agent::TaskKind::Worker, agent::TaskState::Unknown,
                               agent::TaskNotify::Auto, 0));
    write_text(fs::path(agent::task_records_dir(state)) / "broken.json", "{not json");

    const fs::path plugins = fs::path(agent::global_config_dir()) / "plugins";
    write_text(plugins / "alpha" / "plugin.conf", "# SENTINEL_PLUGIN_COMMENT\nenabled=1\n");
    write_text(plugins / "beta" / "plugin.conf", "enabled=off\n");
    write_text(
        plugins / "state.json",
        R"({"alpha":{"enabled":true,"settings":{"token":"SENTINEL_PLUGIN_SETTING"}},"beta":{"enabled":false}})");
    fs::create_directories(plugins / "gamma");
    write_text(plugins / "stray", "not a plugin dir");

    const fs::path target = f.root / "bundle";
    const CliRun result = run_cli({target.string()});
    ASSERT_EQ(result.code, 0);
    ASSERT_TRUE(has_text(result.out, "support bundle written"));
    ASSERT_EQ(mode_of(target.string()), static_cast<mode_t>(0700));
    ASSERT_EQ(mode_of((target / "support.json").string()), static_cast<mode_t>(0600));
    ASSERT_EQ(mode_of((target / "SUMMARY.md").string()), static_cast<mode_t>(0600));
    std::size_t files = 0;
    for (const auto& entry : fs::directory_iterator(target)) {
        (void)entry;
        ++files;
    }
    ASSERT_EQ(files, static_cast<std::size_t>(2));

    const std::string json_text = read_text(target / "support.json");
    const std::string summary_text = read_text(target / "SUMMARY.md");
    assert_no_sentinels(json_text, summary_text);
    ASSERT_TRUE(has_text(summary_text, "Amber support bundle"));
    ASSERT_TRUE(has_text(summary_text, "Recovery guidance"));
    ASSERT_TRUE(has_text(summary_text, "never uploaded") ||
                has_text(summary_text, "nothing is uploaded"));

    const nlohmann::json doc = nlohmann::json::parse(json_text);
    ASSERT_EQ(doc.at("schema").get<std::string>(), "amber-support-bundle");
    ASSERT_EQ(doc.at("schema_version").get<int>(), 1);
    ASSERT_EQ(doc.at("engine").at("version").get<std::string>(), agent::kVersion);
    ASSERT_EQ(doc.at("engine").at("build_date").get<std::string>(), agent::kBuildDate);
    ASSERT_EQ(doc.at("engine").at("source_revision").get<std::string>(), agent::kSourceRevision);
    ASSERT_FALSE(doc.at("platform").at("os").get<std::string>().empty());
    ASSERT_FALSE(doc.at("platform").at("arch").get<std::string>().empty());
    ASSERT_EQ(doc.at("platform").at("terminal").get<std::string>(), "xterm-256color");
    ASSERT_EQ(doc.at("provider").at("name").get<std::string>(), "acme");
    ASSERT_EQ(doc.at("provider").at("model").get<std::string>(), "model-safe");
    ASSERT_EQ(doc.at("provider").at("profile").get<std::string>(), "work");
    ASSERT_EQ(doc.at("provider").at("flavor").get<std::string>(), "openai");

    const auto& sessions_json = doc.at("counters").at("sessions");
    ASSERT_EQ(sessions_json.at("count").get<std::size_t>(), 1u);
    ASSERT_FALSE(sessions_json.at("capped").get<bool>());
    const auto& tasks = doc.at("counters").at("tasks");
    ASSERT_EQ(tasks.at("records").get<std::size_t>(), 8u);
    ASSERT_EQ(tasks.at("window").get<std::size_t>(), 200u);
    ASSERT_FALSE(tasks.at("truncated").get<bool>());
    ASSERT_EQ(tasks.at("skipped").get<std::size_t>(), 1u);
    ASSERT_EQ(tasks.at("terminal").get<std::size_t>(), 6u);
    ASSERT_EQ(tasks.at("active").get<std::size_t>(), 2u);
    ASSERT_EQ(tasks.at("undelivered").get<std::size_t>(), 4u);
    ASSERT_EQ(tasks.at("by_kind").at("command").get<std::size_t>(), 3u);
    ASSERT_EQ(tasks.at("by_kind").at("watch").get<std::size_t>(), 2u);
    ASSERT_EQ(tasks.at("by_kind").at("worker").get<std::size_t>(), 3u);
    for (const char* state_name : {"queued", "running", "succeeded", "failed", "cancelled",
                                   "timed_out", "interrupted", "unknown"})
        ASSERT_EQ(tasks.at("by_state").at(state_name).get<std::size_t>(), 1u);
    const auto& plugins_json = doc.at("counters").at("plugins");
    ASSERT_EQ(plugins_json.at("configured").get<std::size_t>(), 2u);
    ASSERT_EQ(plugins_json.at("enabled").get<std::size_t>(), 1u);
    ASSERT_EQ(plugins_json.at("disabled").get<std::size_t>(), 1u);
    ASSERT_EQ(plugins_json.at("external_state_entries").get<std::size_t>(), 2u);
    ASSERT_EQ(plugins_json.at("skipped").get<std::size_t>(), 0u);
    ASSERT_FALSE(plugins_json.at("capped").get<bool>());
    ASSERT_TRUE(doc.at("redaction").at("refused_fields").empty());
    ASSERT_TRUE(doc.at("recovery").at("task_state_transitions").is_object());
    ASSERT_FALSE(doc.at("recovery").at("steps").empty());
    ASSERT_TRUE(has_text(summary_text, "refused_fields: (none)"));

    const fs::path second = f.root / "bundle2";
    ASSERT_EQ(run_cli({second.string()}).code, 0);
    ASSERT_EQ(read_text(target / "support.json"), read_text(second / "support.json"));
    ASSERT_EQ(read_text(target / "SUMMARY.md"), read_text(second / "SUMMARY.md"));
    ASSERT_EQ(read_text(sessions / "index.json"), "{}");
}

TEST(support_bundle_refuses_credential_shaped_fields_and_never_emits_secrets) {
    SupportFixture f("refuse");
    f.model_env.set("sk-live-SENTINEL_CREDENTIAL_MODEL_123456");
    f.term_env.set("bad SENTINEL_ENDPOINT_PASSWORD");
    f.api_key_env.set("sk-env-SENTINEL_API_KEY_ENV_123456");
    write_text(fs::path(agent::Workspace::state_dir()) / "logs" / "transcript.jsonl",
               "SENTINEL_LOG_LINE SENTINEL_TRANSCRIPT_PROMPT\n");

    const fs::path target = f.root / "bundle";
    const CliRun result = run_cli({target.string()});
    ASSERT_EQ(result.code, 0);
    const std::string json_text = read_text(target / "support.json");
    const std::string summary_text = read_text(target / "SUMMARY.md");
    ASSERT_FALSE(has_text(json_text, "SENTINEL_CREDENTIAL_MODEL"));
    ASSERT_FALSE(has_text(json_text, "SENTINEL_ENDPOINT_PASSWORD"));
    ASSERT_FALSE(has_text(json_text, "SENTINEL_API_KEY_ENV"));
    ASSERT_FALSE(has_text(summary_text, "SENTINEL_LOG_LINE"));
    const nlohmann::json doc = nlohmann::json::parse(json_text);
    ASSERT_EQ(doc.at("provider").at("model").get<std::string>(), "<refused>");
    ASSERT_EQ(doc.at("platform").at("terminal").get<std::string>(), "<refused>");
    const auto refused = doc.at("redaction").at("refused_fields").get<std::vector<std::string>>();
    ASSERT_EQ(refused.size(), static_cast<std::size_t>(2));
    ASSERT_EQ(refused[0], "platform.terminal");
    ASSERT_EQ(refused[1], "provider.model");
    ASSERT_TRUE(has_text(summary_text, "platform.terminal, provider.model"));
    ASSERT_TRUE(has_text(summary_text, "<refused>"));
}

TEST(support_bundle_accepts_safe_identity_tokens_and_refuses_ambiguous_ones) {
    SupportFixture f("tokens");
    const std::vector<std::pair<std::string, bool>> cases = {
        {"Model.v1_a:b/c+d-e", false},
        {std::string(200, 'a'), true},
        {"model with space", true},
        {"/absolute/model", true},
        {"org..model", true},
        {"sk-test-SENTINEL_CREDENTIAL_MODEL_123456", true},
        {"AbCdEf0123456789AbCdEf0123456789AbCdEf0123", true},
    };
    int index = 0;
    for (const auto& entry : cases) {
        f.model_env.set(entry.first);
        const fs::path target = f.root / ("case" + std::to_string(index++));
        const CliRun result = run_cli({target.string()});
        ASSERT_EQ(result.code, 0);
        const std::string json_text = read_text(target / "support.json");
        const nlohmann::json doc = nlohmann::json::parse(json_text);
        const auto refused =
            doc.at("redaction").at("refused_fields").get<std::vector<std::string>>();
        const bool refused_model = has_text(read_text(target / "support.json"), "provider.model");
        if (entry.second) {
            ASSERT_EQ(doc.at("provider").at("model").get<std::string>(), "<refused>");
            ASSERT_EQ(refused.size(), static_cast<std::size_t>(1));
            ASSERT_EQ(refused[0], "provider.model");
            ASSERT_FALSE(has_text(json_text, "SENTINEL_CREDENTIAL_MODEL"));
        } else {
            ASSERT_EQ(doc.at("provider").at("model").get<std::string>(), entry.first);
            ASSERT_TRUE(refused.empty());
            ASSERT_FALSE(refused_model && !has_text(json_text, "<refused>"));
        }
    }
    f.model_env.set("");
    f.term_env.unset();
    const fs::path empty_target = f.root / "unset";
    ASSERT_EQ(run_cli({empty_target.string()}).code, 0);
    const nlohmann::json doc = read_bundle_json(empty_target);
    ASSERT_TRUE(doc.at("provider").at("model").is_null());
    ASSERT_TRUE(doc.at("platform").at("terminal").is_null());
    ASSERT_TRUE(doc.at("redaction").at("refused_fields").empty());
    const std::string summary = read_text(empty_target / "SUMMARY.md");
    ASSERT_TRUE(has_text(summary, "model: (unset)"));
    ASSERT_TRUE(has_text(summary, "terminal: (unset)"));
}

TEST(support_bundle_bounds_scans_and_task_windows) {
    SupportFixture f("bounds");
    const fs::path sessions = fs::path(agent::Workspace::state_dir()) / "sessions";
    for (int i = 0; i < 4; ++i)
        write_text(sessions / ("s" + std::to_string(i) + ".json"), "{}");

    agent::TaskStore store(agent::Workspace::state_dir(), agent::cache_dir());
    for (int i = 0; i < 3; ++i)
        save_task(store, make_task("window_" + std::to_string(i), agent::TaskKind::Command,
                                   agent::TaskState::Queued, agent::TaskNotify::Auto, 0));

    agent::SupportBundleOptions capped;
    capped.directory_scan_limit = 2;
    capped.task_window = 2;
    const fs::path capped_target = f.root / "capped";
    ASSERT_EQ(run_cli({capped_target.string()}, capped).code, 0);
    const nlohmann::json capped_doc = read_bundle_json(capped_target);
    ASSERT_TRUE(capped_doc.at("counters").at("sessions").at("capped").get<bool>());
    ASSERT_TRUE(capped_doc.at("counters").at("sessions").at("count").get<std::size_t>() <= 2u);
    ASSERT_EQ(capped_doc.at("limits").at("directory_entries").get<std::size_t>(), 2u);
    const auto& capped_tasks = capped_doc.at("counters").at("tasks");
    ASSERT_EQ(capped_tasks.at("records").get<std::size_t>(), 2u);
    ASSERT_EQ(capped_tasks.at("window").get<std::size_t>(), 2u);
    ASSERT_TRUE(capped_tasks.at("truncated").get<bool>());

    const fs::path full_target = f.root / "full";
    ASSERT_EQ(run_cli({full_target.string()}).code, 0);
    const nlohmann::json full_doc = read_bundle_json(full_target);
    ASSERT_FALSE(full_doc.at("counters").at("sessions").at("capped").get<bool>());
    ASSERT_EQ(full_doc.at("counters").at("sessions").at("count").get<std::size_t>(), 4u);
    const auto& full_tasks = full_doc.at("counters").at("tasks");
    ASSERT_EQ(full_tasks.at("records").get<std::size_t>(), 3u);
    ASSERT_EQ(full_tasks.at("window").get<std::size_t>(), 200u);
    ASSERT_FALSE(full_tasks.at("truncated").get<bool>());
}

TEST(support_bundle_plugin_state_parses_enabled_values_and_skips_bad_entries) {
    SupportFixture f("plugins");
    const fs::path plugins = fs::path(agent::global_config_dir()) / "plugins";
    const std::vector<std::pair<std::string, std::string>> configs = {
        {"enabled_1", "enabled=1\n"},           {"enabled_true", "# comment\nenabled=true\n"},
        {"enabled_on", "enabled=on\n"},         {"disabled_0", "enabled=0\n"},
        {"disabled_false", "enabled=false\n"},  {"disabled_off", "enabled=off\n"},
        {"invalid", "enabled=maybe\n"},         {"empty", ""},
        {"comment_only", "# only a comment\n"},
    };
    for (const auto& [id, body] : configs)
        write_text(plugins / id / "plugin.conf", body);
    std::error_code ec;
    fs::create_directories(plugins / "no_conf");
    fs::create_directories(plugins / "symlink_conf");
    fs::create_symlink(plugins / "enabled_1" / "plugin.conf",
                       plugins / "symlink_conf" / "plugin.conf", ec);
    ASSERT_FALSE(ec);
    write_text(plugins / "stray", "not a directory");
    fs::create_symlink(plugins / "enabled_1", plugins / "link_dir", ec);
    ASSERT_FALSE(ec);
    write_text(
        plugins / "state.json",
        R"({"one":{"enabled":true,"settings":{"token":"SENTINEL_PLUGIN_SETTING"}},"two":{"enabled":false}})");

    const fs::path target = f.root / "bundle";
    ASSERT_EQ(run_cli({target.string()}).code, 0);
    const std::string json_text = read_text(target / "support.json");
    ASSERT_FALSE(has_text(json_text, "SENTINEL_PLUGIN_SETTING"));
    const nlohmann::json doc = nlohmann::json::parse(json_text);
    const auto& counts = doc.at("counters").at("plugins");
    ASSERT_EQ(counts.at("configured").get<std::size_t>(), 6u);
    ASSERT_EQ(counts.at("enabled").get<std::size_t>(), 3u);
    ASSERT_EQ(counts.at("disabled").get<std::size_t>(), 3u);
    ASSERT_EQ(counts.at("external_state_entries").get<std::size_t>(), 2u);
    ASSERT_EQ(counts.at("skipped").get<std::size_t>(), 3u);
    ASSERT_FALSE(counts.at("capped").get<bool>());
}

TEST(support_bundle_plugin_state_enforces_file_caps_and_parse_failures) {
    SupportFixture f("plugin_caps");
    const fs::path plugins = fs::path(agent::global_config_dir()) / "plugins";
    write_text(plugins / "big" / "plugin.conf", "enabled=1\npadding");
    write_text(plugins / "state.json", R"({"a":{"enabled":true}})");

    agent::SupportBundleOptions tiny;
    tiny.config_file_bytes = 8;
    const fs::path capped_target = f.root / "capped";
    ASSERT_EQ(run_cli({capped_target.string()}, tiny).code, 0);
    const nlohmann::json capped_doc = read_bundle_json(capped_target);
    ASSERT_EQ(capped_doc.at("counters").at("plugins").at("skipped").get<std::size_t>(), 2u);
    ASSERT_EQ(capped_doc.at("counters").at("plugins").at("configured").get<std::size_t>(), 0u);
    ASSERT_EQ(
        capped_doc.at("counters").at("plugins").at("external_state_entries").get<std::size_t>(),
        0u);

    write_text(plugins / "state.json", "{bad json");
    const fs::path bad_target = f.root / "bad";
    ASSERT_EQ(run_cli({bad_target.string()}).code, 0);
    const nlohmann::json bad_doc = read_bundle_json(bad_target);
    ASSERT_EQ(bad_doc.at("counters").at("plugins").at("skipped").get<std::size_t>(), 1u);
    ASSERT_EQ(bad_doc.at("counters").at("plugins").at("enabled").get<std::size_t>(), 1u);

    write_text(plugins / "state.json", "[]");
    const fs::path array_target = f.root / "array";
    ASSERT_EQ(run_cli({array_target.string()}).code, 0);
    const nlohmann::json array_doc = read_bundle_json(array_target);
    ASSERT_EQ(array_doc.at("counters").at("plugins").at("skipped").get<std::size_t>(), 1u);
    ASSERT_EQ(
        array_doc.at("counters").at("plugins").at("external_state_entries").get<std::size_t>(), 0u);
}

TEST(support_bundle_empty_state_is_zeroed) {
    SupportFixture f("empty");
    const fs::path state = fs::path(agent::Workspace::state_dir());
    fs::create_directories(state / "sessions");
    fs::create_directories(fs::path(agent::global_config_dir()) / "plugins");
    const fs::path target = f.root / "bundle";
    ASSERT_EQ(run_cli({target.string()}).code, 0);
    const nlohmann::json doc = read_bundle_json(target);
    ASSERT_EQ(doc.at("counters").at("sessions").at("count").get<std::size_t>(), 0u);
    ASSERT_EQ(doc.at("counters").at("tasks").at("records").get<std::size_t>(), 0u);
    ASSERT_FALSE(doc.at("counters").at("tasks").at("truncated").get<bool>());
    ASSERT_EQ(doc.at("counters").at("plugins").at("configured").get<std::size_t>(), 0u);
    ASSERT_FALSE(doc.at("counters").at("plugins").at("capped").get<bool>());
}

TEST(support_bundle_resolves_identity_layers_without_writing_state) {
    SupportFixture f("identity");
    configure_identity(secret_profile());
    write_text(f.root / "amber.conf", "model=project-model\n");
    const fs::path target = f.root / "bundle";
    ASSERT_EQ(run_cli({target.string()}).code, 0);
    const nlohmann::json doc = read_bundle_json(target);
    ASSERT_EQ(doc.at("provider").at("name").get<std::string>(), "acme");
    ASSERT_EQ(doc.at("provider").at("model").get<std::string>(), "project-model");
    ASSERT_EQ(doc.at("provider").at("profile").get<std::string>(), "work");
    ASSERT_EQ(doc.at("provider").at("flavor").get<std::string>(), "openai");

    f.model_env.set("env-model");
    const fs::path env_target = f.root / "env";
    ASSERT_EQ(run_cli({env_target.string()}).code, 0);
    ASSERT_EQ(read_bundle_json(env_target).at("provider").at("model").get<std::string>(),
              "env-model");

    SupportFixture fresh("identity_no_write");
    const fs::path fresh_target = fresh.root / "bundle";
    ASSERT_EQ(run_cli({fresh_target.string()}).code, 0);
    ASSERT_FALSE(fs::exists(agent::profiles_dir()));
    ASSERT_FALSE(fs::exists(agent::global_config_path()));
    ASSERT_FALSE(fs::exists(agent::Workspace::state_dir()));
    const nlohmann::json fresh_doc = read_bundle_json(fresh_target);
    ASSERT_EQ(fresh_doc.at("provider").at("name").get<std::string>(), "custom");
}

TEST(support_bundle_reports_write_failure_for_first_file) {
    SupportFixture f("write_fail_first");
    const fs::path target = f.root / "bundle";
    int code = -1;
    std::string error;
    {
        ScopedFileSizeLimit limit(0);
        ASSERT_TRUE(limit.ok());
        const CliRun result = run_cli({target.string()});
        code = result.code;
        error = result.err;
    }
    ASSERT_EQ(code, 1);
    ASSERT_TRUE(has_text(error, "cannot write support bundle"));
    ASSERT_TRUE(fs::is_directory(target));
    ASSERT_EQ(entry_count(target), static_cast<std::size_t>(0));
}

TEST(support_bundle_reports_write_failure_for_second_file_and_cleans_up) {
    SupportFixture f("write_fail_second");
    const fs::path probe = f.root / "probe";
    ASSERT_EQ(run_cli({probe.string()}).code, 0);
    const std::size_t summary_size = read_text(probe / "SUMMARY.md").size();
    const std::size_t json_size = read_text(probe / "support.json").size();
    ASSERT_TRUE(summary_size < json_size);

    const fs::path target = f.root / "bundle";
    int code = -1;
    std::string error;
    {
        ScopedFileSizeLimit limit(static_cast<rlim_t>(summary_size));
        ASSERT_TRUE(limit.ok());
        const CliRun result = run_cli({target.string()});
        code = result.code;
        error = result.err;
    }
    ASSERT_EQ(code, 1);
    ASSERT_TRUE(has_text(error, "cannot write support bundle"));
    ASSERT_TRUE(fs::is_directory(target));
    ASSERT_EQ(entry_count(target), static_cast<std::size_t>(0));
}

TEST(support_bundle_target_refusals_usage_and_size_caps) {
    SupportFixture f("targets");
    for (const auto& args : std::vector<std::vector<std::string>>{{}, {"a", "b"}, {"-x"}, {""}}) {
        const CliRun usage = run_cli(args);
        ASSERT_EQ(usage.code, 2);
        ASSERT_TRUE(has_text(usage.err, "usage: amber-cli --support-bundle <dir>"));
    }

    agent::SupportBundleOptions tiny;
    tiny.bundle_bytes = 16;
    const fs::path too_big = f.root / "too_big";
    const CliRun refused = run_cli({too_big.string()}, tiny);
    ASSERT_EQ(refused.code, 4);
    ASSERT_TRUE(has_text(refused.err, "exceeds"));
    ASSERT_FALSE(fs::exists(too_big));

    const fs::path empty = f.root / "empty";
    fs::create_directories(empty);
    const CliRun ok = run_cli({empty.string()});
    ASSERT_EQ(ok.code, 0);
    ASSERT_EQ(mode_of(empty.string()), static_cast<mode_t>(0700));
    ASSERT_TRUE(fs::exists(empty / "support.json"));
    ASSERT_TRUE(fs::exists(empty / "SUMMARY.md"));
    const std::string json_before = read_text(empty / "support.json");
    const std::string summary_before = read_text(empty / "SUMMARY.md");
    const CliRun repeat = run_cli({empty.string()});
    ASSERT_EQ(repeat.code, 3);
    ASSERT_TRUE(has_text(repeat.err, "not empty"));
    ASSERT_EQ(read_text(empty / "support.json"), json_before);
    ASSERT_EQ(read_text(empty / "SUMMARY.md"), summary_before);

    const fs::path nonempty = f.root / "nonempty";
    write_text(nonempty / "keep.txt", "SENTINEL_LOG_LINE");
    const CliRun full = run_cli({nonempty.string()});
    ASSERT_EQ(full.code, 3);
    ASSERT_TRUE(has_text(full.err, "not empty"));
    ASSERT_TRUE(has_text(read_text(nonempty / "keep.txt"), "SENTINEL_LOG_LINE"));
    ASSERT_FALSE(fs::exists(nonempty / "support.json"));

    const fs::path afile = f.root / "afile";
    write_text(afile, "SENTINEL_LOG_LINE");
    const CliRun not_dir = run_cli({afile.string()});
    ASSERT_EQ(not_dir.code, 3);
    ASSERT_TRUE(has_text(not_dir.err, "not a plain directory"));
    ASSERT_EQ(read_text(afile), "SENTINEL_LOG_LINE");

    const fs::path real_dir = f.root / "real_dir";
    fs::create_directories(real_dir);
    const fs::path link_dir = f.root / "link_dir_target";
    std::error_code ec;
    fs::create_symlink(real_dir, link_dir, ec);
    ASSERT_FALSE(ec);
    const CliRun link = run_cli({link_dir.string()});
    ASSERT_EQ(link.code, 3);
    ASSERT_TRUE(fs::exists(real_dir));
    ASSERT_TRUE(fs::is_empty(real_dir));

    const fs::path locked = f.root / "locked";
    write_text(locked / "keep.txt", "secret");
    ASSERT_EQ(::chmod(locked.c_str(), 0000), 0);
    const CliRun unreadable = run_cli({locked.string()});
    ASSERT_EQ(::chmod(locked.c_str(), 0700), 0);
    ASSERT_EQ(unreadable.code, 3);

    const fs::path blocked = f.root / "blocked";
    write_text(blocked, "not a directory");
    const CliRun io_fail = run_cli({(blocked / "bundle").string()});
    ASSERT_EQ(io_fail.code, 1);
    ASSERT_TRUE(has_text(io_fail.err, "cannot create"));
}
