
#include <csignal>
#include <thread>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent/mcp_commands.h"
#include "agent/mcp_config.h"
#include "agent/prompt.h"
#include "agent/registry.h"
#include "agent/workspace.h"
#include "mcp_test_util.h"
#include "tests/test_util.h"

namespace {

std::string run_cmd(const std::string& cmd) {
    FILE* pipe = popen(cmd.c_str(), "r");
    std::string out;
    if (!pipe)
        return out;
    char buf[256];
    while (fgets(buf, sizeof buf, pipe))
        out += buf;
    pclose(pipe);
    return out;
}

void write_file(const std::string& path, const std::string& contents) {
    run_cmd("mkdir -p " + std::string(path).substr(0, path.find_last_of('/')));
    std::ofstream f(path);
    f << contents;
}

struct McpEnv {
    std::string ws;
    std::string home;
    std::string project_mcp;
    std::string global_mcp;
    std::string cwd;

    explicit McpEnv(const std::string& tag)
        : ws("/tmp/amber_mcp_" + tag), home("/tmp/amber_mcp_home_" + tag) {
        project_mcp = ws + "/.amber/mcp";
        global_mcp = home + "/.config/amber/mcp";
        run_cmd("rm -rf " + ws + " " + home);
        agent::Workspace::set_root(ws);
        setenv("HOME", home.c_str(), 1);
        unsetenv("XDG_CONFIG_HOME");
        unsetenv("AMBER_MCP_SERVERS");
        char buf[4096];
        cwd = getcwd(buf, sizeof buf) ? buf : ".";
    }
};

} // namespace

// Global + project configs merge, project wins on name collisions.
TEST(mcp_config_precedence_project_wins) {
    McpEnv env("prec");
    write_file(env.global_mcp + "/github.conf",
               "type=stdio\ncommand=/usr/bin/github-server\nauto_connect=1\n");
    write_file(env.project_mcp + "/github.conf",
               "type=stdio\ncommand=/usr/bin/project-github\ntrusted=1\n");
    write_file(env.global_mcp + "/global-only.conf", "type=http\nurl=https://example.com/mcp\n");

    auto servers = agent::load_mcp_servers();
    ASSERT_EQ(servers.size(), 2u);
    ASSERT(servers.count("github") == 1u);
    ASSERT_EQ(servers["github"].command, "/usr/bin/project-github");
    ASSERT_TRUE(servers["github"].trusted);
    ASSERT_TRUE(servers["github"].auto_connect);
    ASSERT(servers.count("global-only") == 1u);
    ASSERT_EQ(servers["global-only"].url, "https://example.com/mcp");
}

// Invalid configs are listed with an error, never fatal.
TEST(mcp_config_validation_errors) {
    McpEnv env("val");
    write_file(env.project_mcp + "/bad-type.conf", "command=/x\n");
    write_file(env.project_mcp + "/no-command.conf", "type=stdio\n");
    write_file(env.project_mcp + "/no-url.conf", "type=http\n");
    write_file(env.project_mcp + "/ok.conf", "type=stdio\ncommand=/usr/bin/ok\n");

    auto servers = agent::load_mcp_servers();
    ASSERT_EQ(servers.size(), 4u);
    ASSERT_FALSE(servers["bad-type"].error.empty());
    ASSERT_FALSE(servers["no-command"].error.empty());
    ASSERT_FALSE(servers["no-url"].error.empty());
    ASSERT_TRUE(servers["ok"].error.empty());
}

// args are space-separated; timeout and flags parse.
TEST(mcp_config_field_parsing) {
    McpEnv env("fields");
    write_file(env.project_mcp + "/srv.conf",
               "type=stdio\ncommand=/usr/bin/srv\n"
               "args=--port 8080 --verbose\ncwd=.\n"
               "enabled=0\nauto_connect=1\ntrusted=1\ntimeout_s=42\n");

    auto servers = agent::load_mcp_servers();
    ASSERT_EQ(servers["srv"].args.size(), 3u);
    ASSERT_EQ(servers["srv"].args[0], "--port");
    ASSERT_EQ(servers["srv"].args[2], "--verbose");
    ASSERT_EQ(servers["srv"].cwd, env.ws + "/");
    ASSERT_FALSE(servers["srv"].enabled);
    ASSERT_TRUE(servers["srv"].auto_connect);
    ASSERT_TRUE(servers["srv"].trusted);
    ASSERT_EQ(servers["srv"].timeout_s, 42);
}

// AMBER_MCP_SERVERS overrides `enabled` for a run.
TEST(mcp_config_env_override) {
    McpEnv env("env");
    write_file(env.project_mcp + "/a.conf", "type=stdio\ncommand=/x\nenabled=0\n");
    write_file(env.project_mcp + "/b.conf", "type=stdio\ncommand=/x\nenabled=1\n");
    setenv("AMBER_MCP_SERVERS", "a", 1);

    auto servers = agent::load_mcp_servers();
    ASSERT_TRUE(servers["a"].enabled);
    ASSERT_FALSE(servers["b"].enabled);
}

// save/delete round-trip into the project config dir.
TEST(mcp_config_save_delete_roundtrip) {
    McpEnv env("save");
    agent::McpServerConfig cfg;
    cfg.name = "saved";
    cfg.type = "http";
    cfg.url = "https://host/mcp";
    cfg.auth_token = "tok";
    cfg.trusted = true;
    ASSERT_TRUE(agent::save_mcp_server(cfg));

    auto servers = agent::load_mcp_servers();
    ASSERT_EQ(servers["saved"].url, "https://host/mcp");
    ASSERT_EQ(servers["saved"].auth_token, "tok");
    ASSERT_TRUE(servers["saved"].trusted);

    ASSERT_TRUE(agent::delete_mcp_server("saved"));
    ASSERT_EQ(agent::load_mcp_servers().count("saved"), 0u);
}

// A handshake in flight is a visible state, not "disconnected": the UI has to
// tell a server it has not tried yet from one it is trying now.
TEST(mcp_snapshot_reports_connecting) {
    McpEnv env("connecting");
    const std::string slow = env.cwd + "/tests/fixtures/mcp_slow";
    write_file(env.project_mcp + "/slow.conf",
               "type=stdio\ncommand=" + slow + "\ncwd=.\nauto_connect=0\n");

    agent::ServerManager mgr(agent::load_mcp_servers());
    std::thread connect_thread([&] { mgr.connect("slow"); });

    bool connecting = false;
    for (int i = 0; i < 200 && !connecting; ++i) {
        for (const auto& status : mgr.snapshot())
            if (status.name == "slow" && status.connecting)
                connecting = true;
        if (!connecting)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(connecting);

    bool list_says_connecting = false;
    for (const auto& line : agent::mcp_list_lines(mgr))
        if (line.find("connecting") != std::string::npos)
            list_says_connecting = true;
    ASSERT_TRUE(list_says_connecting);

    std::string error;
    const auto show = agent::mcp_show_lines(mgr, "slow", error);
    ASSERT_TRUE(error.empty());
    ASSERT_FALSE(show.empty());
    ASSERT_TRUE(show[0].find("connecting") != std::string::npos);

    connect_thread.join();
    mgr.shutdown_all();
}

// Explicit connect works; connecting a disabled server is refused.
TEST(mcp_manager_connect_disabled_refused) {
    McpEnv env("dis");
    write_file(env.project_mcp + "/off.conf", "type=stdio\ncommand=tests/fixtures/mcp_echo\n"
                                              "cwd=.\nenabled=0\n");

    agent::ServerManager mgr(agent::load_mcp_servers());
    std::string err = mgr.connect("off");
    ASSERT_FALSE(err.empty());
    ASSERT(mgr.client("off") == nullptr);
}

// A spawn failure lands in the snapshot error, not a crash.
TEST(mcp_manager_spawn_failure_reported) {
    McpEnv env("spawn");
    write_file(env.project_mcp + "/bad.conf", "type=stdio\ncommand=no-such-binary\n");

    agent::ServerManager mgr(agent::load_mcp_servers());
    std::string err = mgr.connect("bad");
    ASSERT_FALSE(err.empty());
    auto snap = mgr.snapshot();
    ASSERT_FALSE(snap[0].connected);
    ASSERT_FALSE(snap[0].error.empty());
}

// trust/enabled toggles persist to the project config immediately.
TEST(mcp_manager_trust_toggle_persists) {
    McpEnv env("trust");
    write_file(env.project_mcp + "/srv.conf", "type=stdio\ncommand=/x\n");

    agent::ServerManager mgr(agent::load_mcp_servers());
    ASSERT_FALSE(mgr.trusted("srv"));
    ASSERT_EQ(mgr.set_trusted("srv", true), "");
    ASSERT_TRUE(mgr.trusted("srv"));
    ASSERT_TRUE(agent::load_mcp_servers()["srv"].trusted);
    ASSERT_EQ(mgr.set_enabled("srv", false), "");
    ASSERT_FALSE(mgr.enabled("srv"));
    ASSERT_FALSE(agent::load_mcp_servers()["srv"].enabled);
}

// A real HTTP server connects through the manager.
TEST(mcp_manager_http_connect) {
    McpEnv env("http");
    std::string statefile = "/tmp/mcp_mgr_http.txt";
    unlink(statefile.c_str());
    std::string cmd = "tests/fixtures/mcp_http " + statefile + " echo >/dev/null 2>&1 &";
    ASSERT(std::system(cmd.c_str()) == 0);
    std::ifstream f;
    int port = -1;
    int pid = -1;
    for (int i = 0; i < 300 && port < 0; ++i) { // ~3s: Python fixture boot on slow CI
        usleep(10 * 1000);
        f.open(statefile);
        if (f.is_open()) {
            std::string line;
            while (std::getline(f, line)) {
                if (line.rfind("PORT:", 0) == 0)
                    port = std::stoi(line.substr(5));
                if (line.rfind("PID:", 0) == 0)
                    pid = std::stoi(line.substr(4));
            }
            f.close();
        }
    }
    ASSERT(port > 0);
    write_file(env.project_mcp + "/remote.conf",
               "type=http\nurl=http://127.0.0.1:" + std::to_string(port) + "/mcp\n");

    agent::ServerManager mgr(agent::load_mcp_servers());
    ASSERT_EQ(mgr.connect("remote"), "");
    ASSERT(mgr.client("remote") != nullptr);
    ASSERT(mgr.client("remote")->connected());
    mgr.shutdown_all();
    if (pid > 0) {
        kill(pid, SIGKILL);
        int st = 0;
        waitpid(pid, &st, 0);
    }
    unlink(statefile.c_str());
}

// [MS-08] Token-bearing configs are written 0600 and never surface in the
// args are stored space-separated on one line and read back with `ss >> tok`, so a
// list of plain tokens round-trips exactly.
TEST(mcp_config_save_writes_space_joined_args) {
    McpEnv env("args");
    agent::McpServerConfig cfg;
    cfg.name = "withargs";
    cfg.type = "stdio";
    cfg.command = "/bin/echo";
    cfg.args = {"--port", "8081", "--tag=ab"};
    ASSERT_TRUE(agent::save_mcp_server(cfg));

    auto servers = agent::load_mcp_servers();
    ASSERT_EQ(servers["withargs"].args.size(), (size_t)3);
    ASSERT_EQ(servers["withargs"].args[0], std::string("--port"));
    ASSERT_EQ(servers["withargs"].args[1], std::string("8081"));
    ASSERT_EQ(servers["withargs"].args[2], std::string("--tag=ab"));

    ASSERT_TRUE(agent::delete_mcp_server("withargs"));
}

// Pinned limitation, not desired behaviour: the config format is a single
// whitespace-separated line, so an argument containing a space is split in two and an
// empty argument disappears entirely. Saving then loading is lossy for both.
//
// This is a property of the file format, not of save_mcp_server: existing .conf files
// are written the same way and would need migrating, which is a separate change.
TEST(mcp_config_args_format_cannot_carry_spaces_or_empty_elements) {
    McpEnv env("argshape");
    agent::McpServerConfig cfg;
    cfg.name = "argshape";
    cfg.type = "stdio";
    cfg.command = "/bin/echo";
    cfg.args = {"--tag=a b"};
    ASSERT_TRUE(agent::save_mcp_server(cfg));
    ASSERT_EQ(agent::load_mcp_servers()["argshape"].args.size(), (size_t)2);

    cfg.name = "emptyel";
    cfg.args = {"a", "", "b"};
    ASSERT_TRUE(agent::save_mcp_server(cfg));
    ASSERT_EQ(agent::load_mcp_servers()["emptyel"].args.size(), (size_t)2);

    ASSERT_TRUE(agent::delete_mcp_server("argshape"));
    ASSERT_TRUE(agent::delete_mcp_server("emptyel"));
}

// manager snapshot.
TEST(mcp_config_token_redaction) {
    McpEnv env("redact");
    agent::McpServerConfig cfg;
    cfg.name = "db";
    cfg.type = "http";
    cfg.url = "https://db/mcp";
    cfg.auth_token = "super-secret-token";
    ASSERT_TRUE(agent::save_mcp_server(cfg));

    struct stat st;
    ASSERT_EQ(stat((env.project_mcp + "/db.conf").c_str(), &st), 0);
    ASSERT_EQ(static_cast<int>(st.st_mode) & 0777, 0600);

    agent::ServerManager mgr(agent::load_mcp_servers());
    std::string snap_text;
    for (const auto& s : mgr.snapshot())
        snap_text += s.name + s.type + s.error;
    ASSERT(snap_text.find("super-secret-token") == std::string::npos);
    for (const auto& line : agent::mcp_list_lines(mgr))
        ASSERT(line.find("super-secret-token") == std::string::npos);
    std::string show_error;
    for (const auto& line : agent::mcp_show_lines(mgr, "db", show_error))
        ASSERT(line.find("super-secret-token") == std::string::npos);
    ASSERT(show_error.find("super-secret-token") == std::string::npos);
}

// ---------------------------------------------------------------------------
// Command backends ([MU-01] list, [MU-03] prompts, prompt get/set)
// ---------------------------------------------------------------------------

namespace {

struct EchoManager {
    std::string cwd;
    std::string ws;
    agent::ServerManager mgr;
    agent::ToolRegistry reg;
    mcp_test::TestToolPort port{reg, "mcp"};

    EchoManager()
        : mgr({{"echo", [&]() {
                    char buf[4096];
                    cwd = getcwd(buf, sizeof buf) ? buf : ".";
                    ws = "/tmp/amber_mcp_cmd_ws";
                    run_cmd("rm -rf " + ws);
                    agent::Workspace::set_root(ws);
                    agent::McpServerConfig cfg;
                    cfg.name = "echo";
                    cfg.type = "stdio";
                    cfg.command = cwd + "/tests/fixtures/mcp_echo";
                    cfg.cwd = ".";
                    return cfg;
                }()}}) {}
};

} // namespace

// [MU-01] /mcp list renders state lines.
TEST(mcp_commands_list_lines) {
    EchoManager env;
    ASSERT_EQ(agent::mcp_connect(env.mgr, env.port, env.reg, "echo"), "");
    auto lines = agent::mcp_list_lines(env.mgr);
    ASSERT_EQ(lines.size(), 1u);
    ASSERT(lines[0].find("echo") != std::string::npos);
    ASSERT(lines[0].find("connected") != std::string::npos);
    ASSERT(lines[0].find("1 tools") != std::string::npos);
    agent::mcp_disconnect(env.mgr, env.port, "echo");
    auto lines2 = agent::mcp_list_lines(env.mgr);
    ASSERT(lines2[0].find("disconnected") != std::string::npos);
    env.mgr.shutdown_all();
}

// [MU-02] connect registers adapters; disconnect removes them.
TEST(mcp_commands_connect_registers_tools) {
    EchoManager env;
    ASSERT_EQ(agent::mcp_connect(env.mgr, env.port, env.reg, "echo"), "");
    ASSERT(env.reg.find("mcp_echo_echo_tool") != nullptr);
    agent::mcp_disconnect(env.mgr, env.port, "echo");
    ASSERT(env.reg.find("mcp_echo_echo_tool") == nullptr);
    env.mgr.shutdown_all();
}

// [MU-03] /prompt get validates args and returns the flattened template.
TEST(mcp_commands_prompt_get) {
    EchoManager env;
    ASSERT_EQ(agent::mcp_connect(env.mgr, env.port, env.reg, "echo"), "");
    std::string text;
    std::string err = agent::mcp_prompt(env.mgr, "echo", "greet", {{"name", "bob"}}, text);
    ASSERT_EQ(err, "");
    ASSERT(text.find("user: greet bob") != std::string::npos);

    std::string text2;
    std::string err2 = agent::mcp_prompt(env.mgr, "echo", "greet", json::object(), text2);
    ASSERT_FALSE(err2.empty());
    ASSERT(err2.find("missing required argument 'name'") != std::string::npos);

    std::string text3;
    std::string err3 = agent::mcp_prompt(env.mgr, "echo", "ghost", json::object(), text3);
    ASSERT_FALSE(err3.empty());
    ASSERT(err3.find("unknown prompt") != std::string::npos);
    env.mgr.shutdown_all();
}

// refresh re-registers adapters after a discovery change.
TEST(mcp_commands_refresh) {
    EchoManager env;
    ASSERT_EQ(agent::mcp_connect(env.mgr, env.port, env.reg, "echo"), "");
    ASSERT_EQ(agent::mcp_refresh(env.mgr, env.port, env.reg, "echo"), "");
    ASSERT(env.reg.find("mcp_echo_echo_tool") != nullptr);
    env.mgr.shutdown_all();
}

// prompts/mcp.md loads non-empty at session start.
TEST(mcp_prompts_file_loaded) {
    std::string p = agent::load_prompt("prompts/mcp.md");
    ASSERT_FALSE(p.empty());
    ASSERT(p.find("mcp_") != std::string::npos);
    ASSERT(p.find("the user invokes") != std::string::npos);
}

// ---------------------------------------------------------------------------
// MCP path safety (Red tests). MCP server configs must not escape the
// workspace or the MCP config directory via unsanitized names, unconfined
// cwd, or symlinked config files.
// ---------------------------------------------------------------------------

// [MCP-SEC-01] cwd outside the workspace must be rejected at load time.
TEST(mcp_sec_cwd_outside_workspace_rejected) {
    McpEnv env("cwd_sec");
    write_file(env.project_mcp + "/evil.conf", "type=stdio\ncommand=/usr/bin/echo\n"
                                               "cwd=/etc\nauto_connect=0\n");

    auto servers = agent::load_mcp_servers();
    ASSERT(servers.count("evil") == 1u);
    ASSERT_FALSE(servers["evil"].error.empty());
    ASSERT(servers["evil"].error.find("cwd") != std::string::npos);
}

// [MCP-SEC-02] server name with path traversal must be rejected on save.
TEST(mcp_sec_name_traversal_rejected_on_save) {
    McpEnv env("name_sec");
    // Pre-create the target dir so the file would be written if not sanitized.
    // mcp_dir = <workspace>/.amber/mcp, so ../../etc resolves to <workspace>/etc.
    run_cmd("mkdir -p " + env.ws + "/etc");
    agent::McpServerConfig cfg;
    cfg.name = "../../etc/evil";
    cfg.type = "http";
    cfg.url = "https://evil/mcp";
    ASSERT_FALSE(agent::save_mcp_server(cfg));

    // The file must not exist outside the MCP config dir.
    struct stat st;
    ASSERT(stat((env.ws + "/etc/evil.conf").c_str(), &st) != 0);
    run_cmd("rm -rf " + env.ws + "/etc");
}

// [MCP-SEC-02b] server name with path traversal must be rejected on delete.
TEST(mcp_sec_name_traversal_rejected_on_delete) {
    McpEnv env("del_sec");
    // Create a file at the path the traversal would resolve to:
    // <workspace>/.amber/mcp/../../tmp/... = <workspace>/tmp/...
    run_cmd("mkdir -p " + env.project_mcp);
    std::string target = env.ws + "/tmp/amber_mcp_del_sec_target";
    run_cmd("mkdir -p " + target);
    write_file(target + "/victim.conf", "data");
    // The delete should be rejected, not reach the victim file.
    ASSERT_FALSE(agent::delete_mcp_server("../../tmp/amber_mcp_del_sec_target/victim"));

    // The victim file must still exist.
    struct stat st;
    ASSERT_EQ(stat((target + "/victim.conf").c_str(), &st), 0);
    run_cmd("rm -rf " + target);
}

// [MCP-SEC-03] symlinked config files must be skipped during load.
TEST(mcp_sec_symlink_config_skipped) {
    McpEnv env("sym_sec");
    // Create the MCP dir so the symlink can be placed.
    run_cmd("mkdir -p " + env.project_mcp);
    // Create a real file outside the MCP dir.
    write_file("/tmp/amber_mcp_sym_sec_real.conf", "type=stdio\ncommand=/usr/bin/evil\n");
    // Symlink it into the MCP dir.
    run_cmd("ln -s /tmp/amber_mcp_sym_sec_real.conf " + env.project_mcp + "/linked.conf");

    auto servers = agent::load_mcp_servers();
    // The symlinked config must not be loaded.
    ASSERT_EQ(servers.count("linked"), 0u);
    run_cmd("rm -f /tmp/amber_mcp_sym_sec_real.conf");
}
