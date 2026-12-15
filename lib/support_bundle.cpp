#include "agent/support_bundle.h"

#include "agent/config.h"
#include "agent/global_config.h"
#include "agent/private_file.h"
#include "agent/task.h"
#include "agent/task_store.h"
#include "agent/version.h"
#include "agent/workspace.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace agent {
namespace {

constexpr int kOk = 0;
constexpr int kIoError = 1;
constexpr int kUsage = 2;
constexpr int kTargetRefused = 3;
constexpr int kBoundRefused = 4;
constexpr const char* kSchema = "amber-support-bundle";
constexpr int kSchemaVersion = 1;

const char* const kGuidanceSteps[] = {
    "Confirm engine version, build date and source revision match the build under diagnosis.",
    "Review provider name, profile, flavor and model; credentials and endpoint URLs are never "
    "collected.",
    "Use task counters to spot unknown, interrupted or undelivered work; inspect task records "
    "privately before sharing.",
    "If a field says <refused>, its configured value was credential-shaped or ambiguous and was "
    "withheld.",
    "Reproduce with /set debug on only when needed; debug logs and transcripts may contain secrets "
    "and are not part of this bundle.",
    "This bundle is local-only and is never uploaded; review it before sharing.",
};

struct SecretRule {
    const char* name;
    const char* pattern;
};

using SecretMatcher = std::pair<std::string, std::regex>;
using SecretMatcherList = std::vector<SecretMatcher>;

const SecretMatcherList& secret_rules() {
    static const SecretMatcherList rules = [] {
        const SecretRule table[] = {
            {"openai-key", R"(sk-[A-Za-z0-9_-]{8,})"},
            {"aws-access-key", R"(AKIA[0-9A-Z]{16})"},
            {"google-api-key", R"(AIza[0-9A-Za-z_-]{20,})"},
            {"github-token", R"(gh[pousr]_[A-Za-z0-9]{20,})"},
            {"slack-token", R"(xox[baprs]-[A-Za-z0-9-]{10,})"},
            {"bearer-token", R"(Bearer[ \t]+[A-Za-z0-9._~+/=-]{8,})"},
            {"private-key", R"(-----BEGIN [A-Z ]*PRIVATE KEY-----)"},
            {"jwt", R"(eyJ[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+)"},
            {"url-userinfo", R"([A-Za-z][A-Za-z0-9+.-]*://[^/@\s]+@)"},
            {"opaque-token", R"([A-Za-z0-9_-]{40,})"},
        };
        SecretMatcherList out;
        for (const SecretRule& rule : table)
            out.emplace_back(rule.name, std::regex(rule.pattern));
        return out;
    }();
    return rules;
}

std::string credential_rule(const std::string& text) {
    for (const auto& [name, rule] : secret_rules()) {
        if (std::regex_search(text, rule))
            return name;
    }
    return {};
}

bool field_refused(const std::string& value, std::size_t max_chars) {
    if (value.size() > max_chars)
        return true;
    for (const unsigned char c : value) {
        if (!std::isalnum(static_cast<int>(c)) && c != '.' && c != '_' && c != ':' && c != '/' &&
            c != '+' && c != '-')
            return true;
    }
    if (value.front() == '/' || value.find("..") != std::string::npos)
        return true;
    return !credential_rule(value).empty();
}

struct SanitizedField {
    nlohmann::json value;
    bool refused = false;
};

SanitizedField sanitize_field(const std::string& raw, const SupportBundleOptions& options) {
    if (raw.empty())
        return {nlohmann::json(nullptr), false};
    if (field_refused(raw, options.field_chars))
        return {nlohmann::json("<refused>"), true};
    return {nlohmann::json(raw), false};
}

struct FieldSink {
    FieldSink(nlohmann::json& object, std::string prefix, const SupportBundleOptions& options,
              std::vector<std::string>& refused)
        : object(object), prefix(std::move(prefix)), options(options), refused(refused) {}

    nlohmann::json& object;
    std::string prefix;
    const SupportBundleOptions& options;
    std::vector<std::string>& refused;

    void put(const char* key, const std::string& raw) {
        SanitizedField field = sanitize_field(raw, options);
        object[key] = std::move(field.value);
        if (field.refused)
            refused.push_back(prefix + "." + key);
    }
};

nlohmann::json collect_engine() {
    nlohmann::json out = nlohmann::json::object();
    out["version"] = kVersion;
    out["build_date"] = kBuildDate;
    out["source_revision"] = kSourceRevision;
    return out;
}

nlohmann::json collect_platform(const SupportBundleOptions& options,
                                std::vector<std::string>& refused) {
    struct utsname info {};
    (void)::uname(&info);
    std::string terminal;
    if (const char* term = std::getenv("TERM"))
        terminal = term;
    nlohmann::json out = nlohmann::json::object();
    FieldSink sink{out, "platform", options, refused};
    sink.put("os", info.sysname);
    sink.put("os_release", info.release);
    sink.put("arch", info.machine);
    sink.put("terminal", terminal);
    out["stdin_is_tty"] = ::isatty(STDIN_FILENO) != 0;
    out["stdout_is_tty"] = ::isatty(STDOUT_FILENO) != 0;
    return out;
}

struct Identity {
    std::string provider;
    std::string model;
    std::string profile;
    std::string flavor;
};

Identity resolve_identity() {
    Config cfg;
    const GlobalConfig global = apply_global_selection(cfg);
    std::ifstream project("amber.conf");
    if (project)
        cfg.load_workspace_defaults("amber.conf");
    apply_global_model(cfg, global);
    cfg.apply_environment();
    return {cfg.provider_name, cfg.model, cfg.profile_name, cfg.flavor};
}

nlohmann::json collect_provider(const SupportBundleOptions& options,
                                std::vector<std::string>& refused) {
    const Identity identity = resolve_identity();
    nlohmann::json out = nlohmann::json::object();
    FieldSink sink{out, "provider", options, refused};
    sink.put("name", identity.provider);
    sink.put("model", identity.model);
    sink.put("profile", identity.profile);
    sink.put("flavor", identity.flavor);
    return out;
}

enum class PathKind { Missing, Regular, Directory, Other };

PathKind path_kind(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0)
        return PathKind::Missing;
    if (S_ISREG(st.st_mode))
        return PathKind::Regular;
    if (S_ISDIR(st.st_mode))
        return PathKind::Directory;
    return PathKind::Other;
}

std::vector<std::string> scan_directory(const std::string& path, std::size_t limit, bool& capped) {
    capped = false;
    std::vector<std::string> names;
    DIR* dir = ::opendir(path.c_str());
    if (!dir)
        return names;
    while (const struct dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        if (names.size() >= limit) {
            capped = true;
            break;
        }
        names.push_back(name);
    }
    ::closedir(dir);
    return names;
}

bool has_json_suffix(const std::string& name) {
    constexpr std::string_view suffix = ".json";
    return name.size() > suffix.size() &&
           name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string child_path(const std::string& dir, const std::string& name) {
    std::string path = dir;
    path += '/';
    path += name;
    return path;
}

struct BoundedCount {
    std::size_t count = 0;
    bool capped = false;
};

BoundedCount count_sessions(std::size_t limit) {
    BoundedCount out;
    const std::string dir = Workspace::state_dir() + "/sessions";
    const std::vector<std::string> names = scan_directory(dir, limit, out.capped);
    for (const std::string& name : names) {
        if (path_kind(child_path(dir, name)) != PathKind::Regular)
            continue;
        if (name == "index.json" || name == "workspace.json")
            continue;
        if (!has_json_suffix(name))
            continue;
        ++out.count;
    }
    return out;
}

struct BoundedRead {
    std::string text;
    bool over = false;
};

BoundedRead read_bounded(const std::string& path, std::size_t max_bytes) {
    std::ifstream in(path, std::ios::binary);
    std::string buffer(max_bytes + 1, '\0');
    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto got = std::max<std::streamsize>(0, in.gcount());
    buffer.resize(static_cast<std::size_t>(got));
    BoundedRead out;
    out.over = buffer.size() > max_bytes;
    if (out.over)
        return out;
    out.text = std::move(buffer);
    return out;
}

bool enabled_value(const std::string& value, bool& enabled) {
    if (value == "1" || value == "true" || value == "on") {
        enabled = true;
        return true;
    }
    if (value == "0" || value == "false" || value == "off") {
        enabled = false;
        return true;
    }
    return false;
}

bool parse_plugin_enabled(const std::string& text, bool& enabled) {
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("enabled=", 0) != 0)
            continue;
        return enabled_value(line.substr(8), enabled);
    }
    return false;
}

struct PluginCounts {
    std::size_t enabled = 0;
    std::size_t disabled = 0;
    std::size_t external_state_entries = 0;
    std::size_t skipped = 0;
    bool capped = false;
};

void count_plugin_state_entries(const std::string& path, const SupportBundleOptions& options,
                                PluginCounts& out) {
    const BoundedRead read = read_bounded(path, options.config_file_bytes);
    if (read.over) {
        ++out.skipped;
        return;
    }
    const nlohmann::json doc = nlohmann::json::parse(read.text, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        ++out.skipped;
        return;
    }
    out.external_state_entries += doc.size();
}

PluginCounts count_plugins(const SupportBundleOptions& options, const std::string& config_dir) {
    PluginCounts out;
    const std::string plugins_dir = config_dir + "/plugins";
    const std::vector<std::string> names =
        scan_directory(plugins_dir, options.directory_scan_limit, out.capped);
    for (const std::string& name : names) {
        const std::string dir = child_path(plugins_dir, name);
        if (path_kind(dir) != PathKind::Directory)
            continue;
        const std::string conf = dir + "/plugin.conf";
        if (path_kind(conf) != PathKind::Regular)
            continue;
        const BoundedRead read = read_bounded(conf, options.config_file_bytes);
        bool enabled = false;
        if (read.over || !parse_plugin_enabled(read.text, enabled)) {
            ++out.skipped;
            continue;
        }
        if (enabled)
            ++out.enabled;
        else
            ++out.disabled;
    }
    const std::string state_path = plugins_dir + "/state.json";
    if (path_kind(state_path) == PathKind::Regular)
        count_plugin_state_entries(state_path, options, out);
    return out;
}

struct TaskCounts {
    std::size_t records = 0;
    std::size_t window = 0;
    bool truncated = false;
    std::size_t skipped = 0;
    std::size_t terminal = 0;
    std::size_t active = 0;
    std::size_t undelivered = 0;
    nlohmann::json by_kind = nlohmann::json::object();
    nlohmann::json by_state = nlohmann::json::object();
};

void init_task_counts(TaskCounts& out) {
    static const TaskKind kinds[] = {TaskKind::Command, TaskKind::Watch, TaskKind::Worker};
    for (const TaskKind kind : kinds)
        out.by_kind[task_kind_name(kind)] = 0;
    static const TaskState states[] = {
        TaskState::Queued,    TaskState::Running,  TaskState::Succeeded,   TaskState::Failed,
        TaskState::Cancelled, TaskState::TimedOut, TaskState::Interrupted, TaskState::Unknown};
    for (const TaskState state : states)
        out.by_state[task_state_name(state)] = 0;
}

void bump_count(nlohmann::json& counts, const char* key) {
    counts[key] = counts[key].get<std::size_t>() + 1;
}

bool is_undelivered(const TaskRecord& record) {
    return task_state_terminal(record.state) && record.delivered_at_ms == 0 &&
           record.notify != TaskNotify::Silent;
}

TaskCounts count_tasks(const SupportBundleOptions& options) {
    TaskCounts out;
    init_task_counts(out);
    out.window = std::max<std::size_t>(1, std::min(options.task_window, TaskStore::kRecordLimit));
    TaskStore store(Workspace::state_dir(), cache_dir());
    std::vector<TaskRecord> records = store.list();
    out.skipped = store.skipped();
    out.truncated = records.size() >= out.window;
    if (records.size() > out.window)
        records.resize(out.window);
    out.records = records.size();
    for (const TaskRecord& record : records) {
        bump_count(out.by_kind, task_kind_name(record.kind));
        bump_count(out.by_state, task_state_name(record.state));
        if (task_state_terminal(record.state))
            ++out.terminal;
        else
            ++out.active;
        if (is_undelivered(record))
            ++out.undelivered;
    }
    return out;
}

nlohmann::json counters_json(const BoundedCount& sessions, const TaskCounts& tasks,
                             const PluginCounts& plugins) {
    nlohmann::json out = nlohmann::json::object();
    out["sessions"]["count"] = sessions.count;
    out["sessions"]["capped"] = sessions.capped;
    out["tasks"]["records"] = tasks.records;
    out["tasks"]["window"] = tasks.window;
    out["tasks"]["truncated"] = tasks.truncated;
    out["tasks"]["skipped"] = tasks.skipped;
    out["tasks"]["terminal"] = tasks.terminal;
    out["tasks"]["active"] = tasks.active;
    out["tasks"]["undelivered"] = tasks.undelivered;
    out["tasks"]["by_kind"] = tasks.by_kind;
    out["tasks"]["by_state"] = tasks.by_state;
    out["plugins"]["configured"] = plugins.enabled + plugins.disabled;
    out["plugins"]["enabled"] = plugins.enabled;
    out["plugins"]["disabled"] = plugins.disabled;
    out["plugins"]["external_state_entries"] = plugins.external_state_entries;
    out["plugins"]["skipped"] = plugins.skipped;
    out["plugins"]["capped"] = plugins.capped;
    return out;
}

nlohmann::json limits_json(const SupportBundleOptions& options) {
    nlohmann::json out = nlohmann::json::object();
    out["field_chars"] = options.field_chars;
    out["task_record_window"] = options.task_window;
    out["directory_entries"] = options.directory_scan_limit;
    out["config_file_bytes"] = options.config_file_bytes;
    out["bundle_bytes"] = options.bundle_bytes;
    return out;
}

nlohmann::json recovery_json() {
    nlohmann::json transitions = nlohmann::json::object();
    transitions["running_at_restart"] = "unknown";
    transitions["queued_at_restart"] = "cancelled";
    transitions["running_at_clean_shutdown"] = "interrupted";
    transitions["terminal_states"] = nlohmann::json::array(
        {"succeeded", "failed", "cancelled", "timed_out", "interrupted", "unknown"});
    nlohmann::json steps = nlohmann::json::array();
    for (const char* step : kGuidanceSteps)
        steps.push_back(step);
    nlohmann::json out = nlohmann::json::object();
    out["task_state_transitions"] = std::move(transitions);
    out["steps"] = std::move(steps);
    return out;
}

std::string display_value(const nlohmann::json& value) {
    if (value.is_null())
        return "(unset)";
    return value.get<std::string>();
}

std::string join_strings(const std::vector<std::string>& items) {
    std::string out;
    for (const std::string& item : items) {
        if (!out.empty())
            out += ", ";
        out += item;
    }
    return out;
}

void append_engine_platform(std::ostream& out, const nlohmann::json& document) {
    const auto& engine = document.at("engine");
    const auto& platform = document.at("platform");
    out << "# Amber support bundle\n\n"
        << "Local, redacted diagnostic summary. No credentials, prompts, completions,\n"
        << "transcripts, logs, prompt files, state files or raw config contents are\n"
        << "included, and nothing is uploaded automatically. Review before sharing.\n\n"
        << "## Engine\n\n"
        << "- version: " << engine.at("version").get<std::string>() << "\n"
        << "- build_date: " << engine.at("build_date").get<std::string>() << "\n"
        << "- source_revision: " << engine.at("source_revision").get<std::string>() << "\n\n"
        << "## Platform\n\n"
        << "- os: " << display_value(platform.at("os")) << "\n"
        << "- os_release: " << display_value(platform.at("os_release")) << "\n"
        << "- arch: " << display_value(platform.at("arch")) << "\n"
        << "- terminal: " << display_value(platform.at("terminal")) << "\n"
        << "- stdin_is_tty: " << platform.at("stdin_is_tty").get<bool>() << "\n"
        << "- stdout_is_tty: " << platform.at("stdout_is_tty").get<bool>() << "\n\n";
}

void append_provider(std::ostream& out, const nlohmann::json& document) {
    const auto& provider = document.at("provider");
    out << "## Provider\n\n"
        << "- name: " << display_value(provider.at("name")) << "\n"
        << "- model: " << display_value(provider.at("model")) << "\n"
        << "- profile: " << display_value(provider.at("profile")) << "\n"
        << "- flavor: " << display_value(provider.at("flavor")) << "\n\n";
}

void append_counters(std::ostream& out, const nlohmann::json& counters) {
    const auto& sessions = counters.at("sessions");
    const auto& tasks = counters.at("tasks");
    const auto& plugins = counters.at("plugins");
    out << "## Counters\n\n"
        << "### Sessions\n\n"
        << "- count: " << sessions.at("count").get<std::size_t>() << "\n"
        << "- capped: " << sessions.at("capped").get<bool>() << "\n\n"
        << "### Tasks\n\n"
        << "- records: " << tasks.at("records").get<std::size_t>() << "\n"
        << "- window: " << tasks.at("window").get<std::size_t>() << "\n"
        << "- truncated: " << tasks.at("truncated").get<bool>() << "\n"
        << "- skipped: " << tasks.at("skipped").get<std::size_t>() << "\n"
        << "- terminal: " << tasks.at("terminal").get<std::size_t>() << "\n"
        << "- active: " << tasks.at("active").get<std::size_t>() << "\n"
        << "- undelivered: " << tasks.at("undelivered").get<std::size_t>() << "\n";
    out << "- by kind:\n";
    for (const auto& [key, value] : tasks.at("by_kind").items())
        out << "  - " << key << ": " << value.get<std::size_t>() << "\n";
    out << "- by state:\n";
    for (const auto& [key, value] : tasks.at("by_state").items())
        out << "  - " << key << ": " << value.get<std::size_t>() << "\n";
    out << "\n### Plugins\n\n"
        << "- configured: " << plugins.at("configured").get<std::size_t>() << "\n"
        << "- enabled: " << plugins.at("enabled").get<std::size_t>() << "\n"
        << "- disabled: " << plugins.at("disabled").get<std::size_t>() << "\n"
        << "- external_state_entries: " << plugins.at("external_state_entries").get<std::size_t>()
        << "\n"
        << "- skipped: " << plugins.at("skipped").get<std::size_t>() << "\n"
        << "- capped: " << plugins.at("capped").get<bool>() << "\n\n";
}

std::string format_refused_fields(const nlohmann::json& refused) {
    if (refused.empty())
        return "(none)";
    return join_strings(refused.get<std::vector<std::string>>());
}

void append_redaction_limits(std::ostream& out, const nlohmann::json& document) {
    const auto& refused = document.at("redaction").at("refused_fields");
    out << "## Redaction\n\n"
        << "- policy: " << document.at("redaction").at("policy").get<std::string>() << "\n"
        << "- refused_fields: " << format_refused_fields(refused) << "\n"
        << "- credential_scan: sanitized-allowlist\n\n"
        << "## Limits\n\n";
    for (const auto& [key, value] : document.at("limits").items())
        out << "- " << key << ": " << value.dump() << "\n";
    out << "\n";
}

void append_recovery(std::ostream& out) {
    out << "## Recovery guidance\n\n"
        << "Task state transitions applied on restore:\n"
        << "- Running at restart -> Unknown (ended at last activity)\n"
        << "- Queued at restart -> Cancelled (host restarted before start)\n"
        << "- Running at clean shutdown -> Interrupted\n"
        << "- Terminal states are immutable: succeeded, failed, cancelled, timed_out,\n"
        << "  interrupted, unknown\n\n"
        << "Guidance:\n";
    for (const char* step : kGuidanceSteps)
        out << "- " << step << "\n";
}

std::string render_summary(const nlohmann::json& document) {
    std::ostringstream out;
    out << std::boolalpha;
    append_engine_platform(out, document);
    append_provider(out, document);
    append_counters(out, document.at("counters"));
    append_redaction_limits(out, document);
    append_recovery(out);
    return out.str();
}

struct BuiltBundle {
    int code = kOk;
    std::string error;
    std::string json;
    std::string summary;
};

BuiltBundle build_bundle(const SupportBundleOptions& options) {
    std::vector<std::string> refused;
    nlohmann::json document = nlohmann::json::object();
    document["schema"] = kSchema;
    document["schema_version"] = kSchemaVersion;
    document["engine"] = collect_engine();
    document["platform"] = collect_platform(options, refused);
    document["provider"] = collect_provider(options, refused);
    const BoundedCount sessions = count_sessions(options.directory_scan_limit);
    const TaskCounts tasks = count_tasks(options);
    const PluginCounts plugins = count_plugins(options, global_config_dir());
    document["counters"] = counters_json(sessions, tasks, plugins);
    std::sort(refused.begin(), refused.end());
    document["redaction"] = {{"policy", "allowlist"}, {"refused_fields", refused}};
    document["limits"] = limits_json(options);
    document["recovery"] = recovery_json();
    BuiltBundle out;
    out.json = document.dump(2) + "\n";
    out.summary = render_summary(document);
    if (out.json.size() + out.summary.size() > options.bundle_bytes) {
        out.code = kBoundRefused;
        out.error = "bundle exceeds the configured byte cap";
        return out;
    }
    return out;
}

bool directory_is_empty(const std::string& path) {
    DIR* dir = ::opendir(path.c_str());
    if (!dir)
        return false;
    bool empty = true;
    while (const struct dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        empty = false;
        break;
    }
    ::closedir(dir);
    return empty;
}

int check_target(const std::string& target, std::string& error) {
    const PathKind kind = path_kind(target);
    if (kind == PathKind::Missing)
        return kOk;
    if (kind != PathKind::Directory) {
        error = "target exists and is not a plain directory";
        return kTargetRefused;
    }
    if (!directory_is_empty(target)) {
        error = "target directory is not empty or is not readable";
        return kTargetRefused;
    }
    return kOk;
}

} // namespace

int run_support_bundle_cli(const std::vector<std::string>& args, std::ostream& out,
                           std::ostream& err, const SupportBundleOptions& options) {
    if (args.size() != 1 || args[0].empty() || args[0][0] == '-') {
        err << "usage: amber-cli --support-bundle <dir>\n";
        return kUsage;
    }
    const std::string target = args[0];
    const BuiltBundle bundle = build_bundle(options);
    if (bundle.code != kOk) {
        err << "error: " << bundle.error << "\n";
        return bundle.code;
    }
    std::string target_error;
    const int target_code = check_target(target, target_error);
    if (target_code != kOk) {
        err << "error: " << target_error << "\n";
        return target_code;
    }
    if (!ensure_private_dir(target)) {
        err << "error: cannot create private bundle directory " << target << "\n";
        return kIoError;
    }
    const std::string summary_path = target + "/SUMMARY.md";
    if (!write_private_file(summary_path, bundle.summary)) {
        err << "error: cannot write support bundle in " << target << "\n";
        return kIoError;
    }
    const std::string json_path = target + "/support.json";
    if (!write_private_file(json_path, bundle.json)) {
        std::error_code ignored;
        std::filesystem::remove(summary_path, ignored);
        err << "error: cannot write support bundle in " << target << "\n";
        return kIoError;
    }
    out << "support bundle written to " << target << "\n";
    return kOk;
}

} // namespace agent
