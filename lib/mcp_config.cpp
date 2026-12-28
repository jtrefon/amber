
#include "agent/mcp_config.h"
#include "agent/config.h"
#include "agent/mcp_transport_http.h"
#include "agent/mcp_transport_stdio.h"
#include "agent/private_file.h"
#include "agent/workspace.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <sstream>
#include <vector>
#include <string_view>

namespace fs = std::filesystem;

namespace agent {

namespace {

// Build the transport for a server config (stdio vs http).
std::unique_ptr<McpTransport> make_transport(const McpServerConfig& cfg) {
    int timeout_ms = cfg.timeout_s * 1000;
    if (cfg.type == "stdio") {
        std::string cwd = cfg.cwd.empty() ? Workspace::project_root() : cfg.cwd;
        return std::make_unique<StdioTransport>(cfg.command, cfg.args, cwd, nullptr, timeout_ms);
    }
    return std::make_unique<HttpTransport>(cfg.url, cfg.auth_token, timeout_ms, nullptr);
}

std::string mcp_dir(bool project) {
    return project ? Workspace::local_dir() + "/mcp" : global_config_dir() + "/mcp";
}

bool parse_bool(const std::string& val) {
    return val == "1" || val == "true" || val == "yes";
}

std::vector<std::string> split_args(const std::string& line) {
    std::vector<std::string> out;
    std::stringstream ss(line);
    std::string tok;
    while (ss >> tok)
        out.push_back(tok);
    return out;
}

// Reject names that could traverse the filesystem when used in a path.
// Allows kebab-case identifiers: [a-zA-Z0-9._-] but no leading dot or slash.
// Characters an MCP server name may contain. Written as a set rather than a chain
// of comparisons, which cost one branch each: 13 lines and 15 CCN to answer a
// membership question.
//
// The original also rejected '/', '\\' and NUL explicitly. That was redundant --
// none of the three is an identifier character, so excluding the set below already
// excludes them -- which is why the denied list is gone rather than merged in.
bool allowed_in_server_name(char c) {
    static constexpr std::string_view kAllowed =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.";
    return kAllowed.find(c) != std::string_view::npos;
}

bool valid_server_name(const std::string& name) {
    if (name.empty() || name[0] == '.' || name.find("..") != std::string::npos)
        return false;
    return std::all_of(name.begin(), name.end(), allowed_in_server_name);
}

// Apply one KEY=VALUE line to the config under construction.
void apply_field(McpServerConfig& cfg, const std::string& key, const std::string& val) {
    if (key == "type")
        cfg.type = val;
    else if (key == "command")
        cfg.command = val;
    else if (key == "args")
        cfg.args = split_args(val);
    else if (key == "cwd")
        cfg.cwd = val;
    else if (key == "url")
        cfg.url = val;
    else if (key == "auth_token")
        cfg.auth_token = val;
    else if (key == "enabled")
        cfg.enabled = parse_bool(val);
    else if (key == "auto_connect")
        cfg.auto_connect = parse_bool(val);
    else if (key == "trusted")
        cfg.trusted = parse_bool(val);
    else if (key == "timeout_s") {
        // One bad value must not fail every server's config load.
        try {
            cfg.timeout_s = std::stoi(val);
        } catch (const std::exception&) {
            cfg.error = "timeout_s '" + val + "' is not a number";
        }
    }
}

void validate(McpServerConfig& cfg) {
    cfg.error.clear();
    if (!valid_server_name(cfg.name)) {
        cfg.error = "invalid server name '" + cfg.name + "'";
    } else if (cfg.type != "stdio" && cfg.type != "http") {
        cfg.error = "invalid type '" + cfg.type + "' (stdio|http)";
    } else if (cfg.type == "stdio" && cfg.command.empty()) {
        cfg.error = "stdio server requires 'command'";
    } else if (cfg.type == "http" && cfg.url.empty()) {
        cfg.error = "http server requires 'url'";
    }
    // Confine cwd to the workspace for stdio servers.
    if (cfg.error.empty() && cfg.type == "stdio" && !cfg.cwd.empty()) {
        std::string resolved;
        std::string err;
        if (!Workspace::confine(cfg.cwd, resolved, err)) {
            cfg.error = "cwd '" + cfg.cwd + "' is outside the workspace: " + err;
            cfg.cwd.clear();
        } else {
            cfg.cwd = resolved;
        }
    }
    if (cfg.timeout_s <= 0)
        cfg.timeout_s = 60;
}

McpServerConfig parse_file(const std::string& path) {
    McpServerConfig cfg;
    cfg.name = fs::path(path).stem().string();
    std::ifstream f(path);
    if (!f.is_open()) {
        cfg.error = "unreadable config";
        return cfg;
    }
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        apply_field(cfg, line.substr(0, eq), line.substr(eq + 1));
    }
    validate(cfg);
    return cfg;
}

// Overlay one file's fields onto an existing config (project over global);
// absent keys keep their global values.
void overlay_file(const std::string& path, McpServerConfig& cfg) {
    std::ifstream f(path);
    if (!f.is_open())
        return;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        apply_field(cfg, line.substr(0, eq), line.substr(eq + 1));
    }
    validate(cfg);
}

// Load one directory's configs into `out`; `overlay` merges fields onto
// existing entries (project wins per key), otherwise entries are replaced.
void load_dir(const std::string& dir, bool overlay, std::map<std::string, McpServerConfig>& out) {
    std::error_code ec;
    if (!fs::exists(dir, ec))
        return;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        std::error_code e2;
        if (!entry.is_regular_file(e2))
            continue;
        // Reject symlinks: a symlinked config could read from outside the
        // config directory.
        if (entry.is_symlink(e2))
            continue;
        if (entry.path().extension() != ".conf")
            continue;
        std::string name = entry.path().stem().string();
        if (name.empty())
            continue;
        auto it = out.find(name);
        if (overlay && it != out.end()) {
            overlay_file(entry.path().string(), it->second);
        } else {
            out[name] = parse_file(entry.path().string());
        }
    }
}

} // namespace

std::map<std::string, McpServerConfig> global_mcp_servers() {
    std::map<std::string, McpServerConfig> out;
    load_dir(mcp_dir(false), false, out);
    return out;
}

std::map<std::string, McpServerConfig> load_mcp_servers() {
    auto out = global_mcp_servers();
    load_dir(mcp_dir(true), true, out);

    const char* env = std::getenv("AMBER_MCP_SERVERS");
    if (env && *env) {
        std::stringstream ss(env);
        std::string name;
        std::vector<std::string> enabled_names;
        while (std::getline(ss, name, ',')) {
            if (!name.empty())
                enabled_names.push_back(name);
        }
        for (auto& kv : out)
            kv.second.enabled = std::find(enabled_names.begin(), enabled_names.end(), kv.first) !=
                                enabled_names.end();
    }
    return out;
}

// Optional fields are all "write this key when it has a value". Spelling that out per
// field cost a branch and three lines each, four times over. args is deliberately NOT
// routed through write_optional: a one-element list holding "" is a present-but-empty
// value, which write_optional would drop and the original wrote.
void write_optional(std::ostream& f, const char* key, const std::string& value) {
    if (!value.empty())
        f << key << "=" << value << "\n";
}

// The config format stores args space-separated on one line, so an argument that is
// itself empty shows up as a double space. Preserved rather than fixed: the reader
// splits on spaces and a changed encoding would be a different format, not a refactor.
std::string join_args(const std::vector<std::string>& args) {
    std::string joined;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i)
            joined += " ";
        joined += args[i];
    }
    return joined;
}

void write_flag(std::ostream& f, const char* key, bool on) {
    f << key << "=" << (on ? 1 : 0) << "\n";
}

bool save_mcp_server(const McpServerConfig& cfg) {
    if (!valid_server_name(cfg.name))
        return false;
    std::ostringstream f;
    f << "type=" << cfg.type << "\n";
    write_optional(f, "command", cfg.command);
    if (!cfg.args.empty())
        f << "args=" << join_args(cfg.args) << "\n";
    write_optional(f, "cwd", cfg.cwd);
    write_optional(f, "url", cfg.url);
    write_optional(f, "auth_token", cfg.auth_token);
    write_flag(f, "enabled", cfg.enabled);
    write_flag(f, "auto_connect", cfg.auto_connect);
    write_flag(f, "trusted", cfg.trusted);
    f << "timeout_s=" << cfg.timeout_s << "\n";
    return write_private_file((fs::path(mcp_dir(true)) / (cfg.name + ".conf")).string(), f.str());
}

bool delete_mcp_server(const std::string& name) {
    if (!valid_server_name(name))
        return false;
    std::error_code ec;
    return fs::remove(fs::path(mcp_dir(true)) / (name + ".conf"), ec);
}

ServerManager::ServerManager(std::map<std::string, McpServerConfig> servers,
                             const CancellationToken* cancel_token)
    : configs_(std::move(servers)), cancel_token_(cancel_token) {}

std::string ServerManager::connect(const std::string& name) {
    // Copy the config under the lock; the transport spawn and handshake run
    // outside it (blocking I/O must never hold the manager mutex). The
    // generation guard ensures a stale handshake (a disable/remove/second
    // connect happened while it was in flight) never installs its client.
    McpServerConfig cfg;
    uint64_t gen = 0;
    {
        std::scoped_lock lk(mtx_);
        auto it = configs_.find(name);
        if (it == configs_.end())
            return "unknown server '" + name + "'";
        if (!it->second.enabled)
            return "server '" + name + "' is disabled";
        if (!it->second.error.empty())
            return it->second.error;
        cfg = it->second;
        gen = ++connect_gen_[name];
        connecting_.insert(name);
    }
    disconnect(name);
    auto transport = make_transport(cfg);
    auto client = std::make_shared<MCPClient>(name, std::move(transport), "", cancel_token_);
    std::string err = client->connect();
    {
        std::scoped_lock lk(mtx_);
        auto it = configs_.find(name);
        if (it == configs_.end() || !it->second.enabled || connect_gen_[name] != gen) {
            client->disconnect();
            // A newer connect owns the flag now; only the generation that
            // started this handshake may clear it.
            if (connect_gen_[name] == gen)
                connecting_.erase(name);
            return "server '" + name + "' was disabled or reconfigured while connecting";
        }
        if (connect_gen_[name] == gen)
            connecting_.erase(name);
        clients_[name] = std::move(client);
    }
    return err;
}

void ServerManager::disconnect(const std::string& name) {
    std::shared_ptr<MCPClient> client;
    {
        std::scoped_lock lk(mtx_);
        auto it = clients_.find(name);
        if (it == clients_.end())
            return;
        client = it->second;
        clients_.erase(it);
    }
    // Teardown outside the lock: the client lease keeps it alive while any
    // adapter is mid-call.
    client->disconnect();
}

std::string ServerManager::refresh(const std::string& name) const {
    auto client = this->client(name);
    if (!client)
        return "server '" + name + "' not connected";
    return client->refresh();
}

std::string ServerManager::set_trusted(const std::string& name, bool trusted) {
    std::scoped_lock lk(mtx_);
    auto it = configs_.find(name);
    if (it == configs_.end())
        return "unknown server '" + name + "'";
    // Persist the candidate first; a failed write must leave the active
    // session unchanged.
    McpServerConfig candidate = it->second;
    candidate.trusted = trusted;
    if (!save_mcp_server(candidate))
        return "could not save config for '" + name + "'";
    it->second = std::move(candidate);
    return "";
}

std::string ServerManager::set_enabled(const std::string& name, bool enabled) {
    {
        std::scoped_lock lk(mtx_);
        auto it = configs_.find(name);
        if (it == configs_.end())
            return "unknown server '" + name + "'";
        McpServerConfig candidate = it->second;
        candidate.enabled = enabled;
        if (!save_mcp_server(candidate))
            return "could not save config for '" + name + "'";
        it->second = std::move(candidate);
    }
    if (!enabled)
        disconnect(name);
    return "";
}

std::string ServerManager::add_server(McpServerConfig cfg) {
    validate(cfg);
    if (cfg.name.empty())
        return "missing server name";
    if (!cfg.error.empty())
        return cfg.error;
    if (!save_mcp_server(cfg))
        return "could not save config for '" + cfg.name + "'";
    std::scoped_lock lk(mtx_);
    configs_[cfg.name] = std::move(cfg);
    return "";
}

std::string ServerManager::remove_server(const std::string& name) {
    {
        std::scoped_lock lk(mtx_);
        if (configs_.count(name) == 0)
            return "unknown server '" + name + "'";
    }
    // Delete persistence first; on failure keep the active entry.
    if (!delete_mcp_server(name))
        return "could not delete config for '" + name + "'";
    {
        std::scoped_lock lk(mtx_);
        configs_.erase(name);
    }
    disconnect(name);
    return "";
}

std::vector<McpServerStatus> ServerManager::snapshot() const {
    std::vector<McpServerStatus> out;
    std::scoped_lock lk(mtx_);
    for (const auto& kv : configs_) {
        McpServerStatus st;
        st.name = kv.first;
        st.type = kv.second.type;
        st.enabled = kv.second.enabled;
        st.trusted = kv.second.trusted;
        st.error = kv.second.error;
        st.connecting = connecting_.count(kv.first) > 0;
        auto it = clients_.find(kv.first);
        if (it != clients_.end()) {
            if (!it->second->error().empty())
                st.error = it->second->error();
            if (it->second->connected()) {
                st.connected = true;
                st.tool_count = static_cast<int>(it->second->tools().size());
                st.resource_count = static_cast<int>(it->second->resources().size());
                st.prompt_count = static_cast<int>(it->second->prompts().size());
            }
        }
        out.push_back(std::move(st));
    }
    return out;
}

bool ServerManager::has_server(const std::string& name) const {
    std::scoped_lock lk(mtx_);
    return configs_.count(name) > 0;
}

bool ServerManager::trusted(const std::string& name) const {
    std::scoped_lock lk(mtx_);
    auto it = configs_.find(name);
    return it != configs_.end() && it->second.trusted;
}

bool ServerManager::enabled(const std::string& name) const {
    std::scoped_lock lk(mtx_);
    auto it = configs_.find(name);
    return it != configs_.end() && it->second.enabled;
}

std::shared_ptr<MCPClient> ServerManager::client(const std::string& name) const {
    std::scoped_lock lk(mtx_);
    auto it = clients_.find(name);
    return it == clients_.end() ? nullptr : it->second;
}

void ServerManager::note_registered_tools(const std::string& server,
                                          std::vector<std::string> names) {
    std::scoped_lock lk(mtx_);
    registered_[server] = std::move(names);
}

std::vector<std::string> ServerManager::registered_tools(const std::string& server) const {
    std::scoped_lock lk(mtx_);
    auto it = registered_.find(server);
    return it == registered_.end() ? std::vector<std::string>{} : it->second;
}

void ServerManager::forget_registered_tools(const std::string& server) {
    std::scoped_lock lk(mtx_);
    registered_.erase(server);
}

void ServerManager::shutdown_all() {
    std::vector<std::shared_ptr<MCPClient>> all;
    {
        std::scoped_lock lk(mtx_);
        for (auto& kv : clients_)
            all.push_back(kv.second);
        clients_.clear();
    }
    for (auto& c : all)
        c->disconnect();
}

} // namespace agent
