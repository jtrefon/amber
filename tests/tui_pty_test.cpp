// Regression guard for the modal key path.
//
// A modal reads its own ncurses window, so that window must have keypad()
// enabled: without it ncurses does no escape-sequence translation and an arrow
// key arrives as the raw bytes ESC [ B, whose leading ESC every modal reads as
// "cancel". That is how the session browser used to close on the first Down
// press, leaving the rest of the sequence ("[B") typed into the prompt.
//
// The test acts as a terminal: it drives the real binary in a pty and sends the
// bytes a real terminal would send, which depend on the cursor-key mode ncurses
// put the terminal in (smkx -> SS3 "ESC O B", rmkx -> CSI "ESC [ B"). Asserting
// on the resulting behaviour — not on the keypad flag, which ncurses does not
// expose — is what makes this a guard rather than a restatement of the fix.

#include <fcntl.h>
#include <csignal>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "agent/config.h"
#include "agent/exit_ready.h"
#include "agent/model_probe.h"
#include "agent/profiles.h"
#include "agent/session.h"
#include "agent/workspace.h"
#include "agent/worktree.h"
#include "bench/scripted_endpoint.h"
#include "tests/minitest.h"
#include "tests/pty_harness.h"

namespace {

namespace fs = std::filesystem;

using agent::test::pty::assert_no_escape_tail;
using agent::test::pty::count_of;
using agent::test::pty::kPumpMs;
using agent::test::pty::require;
using agent::test::pty::strip_ansi;
using agent::test::pty::text_since;
using agent::test::pty::Tui;
using agent::test::pty::write_file;
using agent::test::pty::write_slow_command;
using agent::test::pty::write_slow_git;

// Hermetic fixture: a private workspace (sessions + settings) and a private XDG
// The project experience store, in the same resolved state dir the child uses.
// One memory is enough to exercise /learn show, inspect, forget and the panel.
bool write_learn_store() {
    const std::string path = agent::Workspace::state_dir() + "/experience.json";
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    return write_file(path, R"({"version":1,"memories":[{"id":"m1","name":"proj-name",)"
                            R"("content":"project uses make","tags":["build"],)"
                            R"("evidence":3,"last_confirm_turn":1,"score":0,)"
                            R"("promoted":true}],"skills":[]})");
}

// Seed two providers' catalogues so /set model has a row per provider and the
// drawer can offer a tab each. Real provider service + real cache format, not a
// stubbed tree: the keys the tabs derive themselves from are exactly these.
bool seed_two_provider_catalogues(const std::string& xdg_home) {
    // xdg_home IS XDG_CONFIG_HOME, and global_config_dir() appends "/amber".
    const std::string dir = xdg_home + "/amber/providers";
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec)
        return false;
    const char* bodies[] = {
        R"({"data":[{"id":"beta-large","context_length":100000,)"
        R"("top_provider":{"max_completion_tokens":16384},)"
        R"("supported_parameters":["tools","reasoning"],)"
        R"("architecture":{"input_modalities":["text","image"],"output_modalities":["text"]}},)"
        R"({"id":"beta-small","context_length":8000}]})",
        R"({"data":[{"id":"alpha-shared","context_length":200000}]})"};
    const char* names[] = {"beta", "alpha"};
    for (int i = 0; i < 2; ++i) {
        agent::Config cfg;
        cfg.provider_name = names[i];
        cfg.api_base = "http://127.0.0.1:9/" + std::string(names[i]) + "/v1";
        cfg.flavor = "openai";
        cfg.api_key = "sk-test";
        cfg.model = (i == 0) ? "beta-large" : "alpha-shared";
        const std::string p = dir + "/" + names[i] + ".conf";
        if (!write_file(p, "provider=" + std::string(names[i]) + "\n" + "api_base=" + cfg.api_base +
                               "\n" + "flavor=openai\napi_key=sk-test\n" + "model=" + cfg.model +
                               "\n"))
            return false;
        agent::model_catalog_write(cfg, bodies[i]);
    }
    return true;
}

// The strip renders each tab as "name(count)", so "All(" is a marker nothing else
// on screen produces. Matching a bare provider name would false-positive on the
// seeded session titles ("hello from pty-beta").
bool open_set_model(Tui& tui) {
    tui.send("/set model ");
    return tui.wait_for("All(", 10000);
}

// Type a fragment into the open model drawer and run the row it leaves. The
// dispatch line proves the row existed, was selected, and named its provider --
// and, since neither fragment is a prefix of the id or of the composite key,
// that the search matches beyond the start of a name.
bool pick_by_fragment(Tui& tui, const std::string& fragment, const std::string& expect) {
    tui.send(fragment);
    tui.pump(500);
    tui.send("\r");
    tui.pump(400);
    tui.send("\r"); // the first Enter may only descend; the second is a no-op then
    return tui.wait_for(expect, 10000);
}

// config root, so the test never reads or writes the developer's real state.
struct Fixture {
    std::string workspace;
    std::string workspace_name; // shown in the input prompt: the UI-is-up marker
    std::string binary;
    std::string newer_id = "pty-newer";
    std::string older_id = "pty-older";
};

// Two sessions on one day, with fixed timestamps so list order (newest first) is
// deterministic: row 1 is `newer`, row 2 is `older`.
bool build_fixture(Fixture& fx) {
    std::error_code ec;
    fs::path base = fs::temp_directory_path(ec) / "amber-pty-XXXXXX";
    if (ec)
        return false;
    std::string tmpl = base.string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (!mkdtemp(buf.data()))
        return false;
    fx.workspace = buf.data();
    fx.workspace_name = fs::path(fx.workspace).filename().string();

    fs::create_directories(fx.workspace + "/xdg");
    setenv("AMBER_WORKSPACE", fx.workspace.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (fx.workspace + "/xdg").c_str(), 1);
    // Per-project state and the model cache live under their own XDG roots
    // now; without these the child would read and write the developer's real
    // ~/.local/state and ~/.cache.
    setenv("XDG_STATE_HOME", (fx.workspace + "/state").c_str(), 1);
    setenv("XDG_CACHE_HOME", (fx.workspace + "/cache").c_str(), 1);
    // The journeys exercise write-mode approvals; the product default is yolo.
    setenv("AMBER_MODE", "write", 1);
    // The path resolvers are pure (nothing is created by asking), so the
    // fixture creates the state dir it writes the settings file into.
    fs::create_directories(fs::path(agent::Workspace::settings_path()).parent_path(), ec);
    // The journeys exercise approval flows, so the fixture states the mode it
    // tests. The product default is yolo; a project that wants dialogs sets
    // mode=write, as any user or host can.
    if (!write_file(agent::Workspace::settings_path(),
                    "api_base=http://127.0.0.1:9/v1\nmodel=pty-test\nmode=write\n"))
        return false;

    agent::SessionStore store;
    struct Seed {
        const std::string* id;
        const char* title;
        long long updated_ms;
    };
    const long long day = 1797000000000LL; // same UTC day for both
    const Seed seeds[] = {{&fx.older_id, "pty-alpha", day},
                          {&fx.newer_id, "pty-beta", day + 600000}};
    for (const auto& seed : seeds) {
        agent::Session s;
        s.id = *seed.id;
        s.title = seed.title;
        s.model = "pty-test";
        agent::Message message;
        message.role = "user";
        message.content = "hello from " + s.title;
        s.messages.push_back(message);
        if (!store.save(s))
            return false;
        // save() stamps updated_ms with now(); pin it so the listing order is fixed.
        agent::json j = s.to_json();
        j["updated_ms"] = seed.updated_ms;
        if (!write_file(store.dir() + "/" + s.id + ".json", j.dump(2)))
            return false;
    }
    store.rebuild_index();
    // Restore a chat window at startup: the first-launch window is a welcome
    // window, which renders art instead of scrollback lines, so command output
    // (append_line) would be invisible there.
    agent::WorkspaceState ws;
    agent::WorkspaceState::WindowEntry we;
    we.session_id = fx.newer_id;
    we.title = "pty-beta";
    ws.windows.push_back(we);
    ws.active = 0;
    if (!store.save_workspace(ws))
        return false;
    // Two providers with catalogues, so the model drawer has a row per provider
    // and can offer a tab each.
    return seed_two_provider_catalogues(fx.workspace + "/xdg");
}

// A stand-in command that blocks for `seconds`. Used to make "did the UI thread
// wait on this?" measurable: prepend the directory to PATH.
Fixture& fixture() {
    static Fixture fx;
    static bool ready = build_fixture(fx);
    if (!ready) {
        std::cerr << "FAIL: could not build the pty test fixture\n";
        std::exit(1);
    }
    return fx;
}

// Open the browser and confirm it is on screen before returning.
// The input prompt carries the workspace directory name, so it doubles as a
// "the UI is up" marker — the TUI ticks its clock, so waiting for quiet never
// settles.
bool wait_ready(Tui& tui) {
    return agent::test::pty::wait_ready(tui, fixture().workspace_name);
}

bool open_browser(Tui& tui) {
    if (!wait_ready(tui))
        return false;
    tui.send("/session list\r");
    return tui.wait_for("Sessions", 10000);
}

// Report a failed step once, with the screen state, and stop the test. The
// message is a string so a caller can name the command that failed.
// A fake provider endpoint used by the pty agent tests. The HTTP plumbing,
// request parsing and SSE framing live in bench::ScriptedEndpoint; this class
// only owns the deterministic script keyed on the prompt markers the pty tests
// send.
class FakeModelsEndpoint {
public:
    ~FakeModelsEndpoint() { stop(); }

    bool start() {
        server_ = std::make_unique<bench::ScriptedEndpoint>(
            [this](const bench::EndpointRequest& request) { return respond(request); });
        return server_->start();
    }

    void stop() {
        if (server_)
            server_->stop();
    }

    std::string base() const { return server_->root_url(); }

    std::string last_path() const {
        const std::vector<std::string> paths = server_->paths();
        return paths.empty() ? std::string() : paths.back();
    }

    bool saw(const std::string& path) const {
        const std::vector<std::string> paths = server_->paths();
        return std::find(paths.begin(), paths.end(), path) != paths.end();
    }

    void reset_chat() { server_->reset_chat(); }
    void advertise_inkling_window() { inkling_ = true; }
    void reject_gemini_key() { reject_gemini_ = true; }
    void advertise_deepseek_window() { deepseek_window_ = true; }
    void report_reasoning_tokens() { reasoning_tokens_ = true; }

private:
    bench::EndpointReply respond(const bench::EndpointRequest& request) {
        bench::EndpointReply reply;
        if (request.path == "/v1/models") {
            if (inkling_) {
                reply.body = R"({"data":[{"id":"inkling-2-mini","context_length":194560}]})";
            } else if (deepseek_window_) {
                reply.body =
                    R"({"data":[{"id":"deepseek-flash","context_window":1048576,"max_output_tokens":393216}]})";
            } else {
                reply.body =
                    R"({"data":[{"id":"claude-pty-1","type":"model","max_input_tokens":200000}],"has_more":false})";
            }
            return reply;
        }
        if (request.path == "/v1beta/models") {
            if (reject_gemini_) {
                reply.status = 400;
                reply.body =
                    R"({"error":{"code":400,"message":"API key not valid. Please pass a valid API key.",)"
                    R"("status":"INVALID_ARGUMENT","details":[{"@type":"type.googleapis.com/google.rpc.ErrorInfo",)"
                    R"("reason":"API_KEY_INVALID","domain":"googleapis.com"}]}})";
            } else {
                reply.status = 404;
                reply.body = R"({"error":{"message":"not found"}})";
            }
            return reply;
        }
        if (request.path != "/v1/chat/completions") {
            reply.handled = false;
            return reply;
        }

        const int call = request.sequence + 1;
        std::string last_user;
        for (const agent::Message& message : request.messages) {
            if (message.role == "user")
                last_user = message.content;
        }
        const bool intent_probe = last_user.find("intent probe") != std::string::npos;
        if (intent_probe && request.stream) {
            reply.content_type = "text/event-stream";
            if (call == 1) {
                agent::json narrate;
                narrate["choices"] = agent::json::array();
                agent::json nchoice;
                nchoice["delta"]["content"] =
                    "Let me check the parser.\nI'll run a slow check now.";
                nchoice["finish_reason"] = nullptr;
                narrate["choices"].push_back(nchoice);

                agent::json tool;
                tool["index"] = 0;
                tool["id"] = "call_intent";
                tool["type"] = "function";
                tool["function"]["name"] = "bash";
                tool["function"]["arguments"] = R"({"command":"sleep 2; printf INTENT-DONE"})";
                agent::json invoke;
                invoke["choices"] = agent::json::array();
                agent::json ichoice;
                ichoice["delta"]["tool_calls"] = agent::json::array({tool});
                ichoice["finish_reason"] = "tool_calls";
                invoke["choices"].push_back(ichoice);
                reply.sse_chunks = {"data: " + narrate.dump() + "\n\n",
                                    "data: " + invoke.dump() + "\n\n", "data: [DONE]\n\n"};
            } else {
                agent::json done;
                done["choices"] = agent::json::array();
                agent::json dchoice;
                dchoice["delta"]["content"] = "INTENT-DONE-ACK";
                dchoice["finish_reason"] = "stop";
                done["choices"].push_back(dchoice);
                reply.sse_chunks = {"data: " + done.dump() + "\n\n", "data: [DONE]\n\n"};
            }
            return reply;
        }

        const bool approval_probe = last_user.find("approval probe") != std::string::npos;
        const bool delegate_probe = last_user.find("delegate probe") != std::string::npos;
        const bool worker_probe = last_user.find("worker approval probe") != std::string::npos;
        const bool worker_report = request.body.find("WORKER-REPORT") != std::string::npos;
        const bool queue_probe = last_user.find("queue probe") != std::string::npos;
        const bool profile_probe = last_user.find("profile probe") != std::string::npos;
        const bool reasoning_probe = last_user.find("reasoning probe") != std::string::npos;
        const bool clear_probe = last_user.find("clear probe") != std::string::npos;
        const bool checkpoint_probe = last_user.find("checkpoint probe") != std::string::npos;
        const bool command_probe = last_user.find("command probe") != std::string::npos;
        const bool second_prompt = last_user.find("second prompt") != std::string::npos;
        const bool doomed_prompt = last_user.find("doomed prompt") != std::string::npos;
        const bool report = last_user.find("background task report") != std::string::npos ||
                            last_user.find("background watch") != std::string::npos;
        const bool first = call == 1 && !report && !approval_probe;
        std::string message;
        std::string finish = "stop";
        if (command_probe && call == 1) {
            finish = "tool_calls";
            message =
                R"({"role":"assistant","content":"","tool_calls":[{"id":"call_command","type":"function","function":{"name":"process_start","arguments":"{\"command\":\"sh -c 'sleep 8; echo COMMAND-DONE'\",\"label\":\"pty-command\"}"}}]})";
        } else if (command_probe) {
            message = R"({"role":"assistant","content":"COMMAND-STARTED"})";
        } else if (profile_probe) {
            reply.delay_ms = 2500;
            message = R"({"role":"assistant","content":"PROFILE-TURN-DONE"})";
        } else if (reasoning_probe) {
            message = R"({"role":"assistant","content":"REASONING-DONE"})";
        } else if (queue_probe && call == 1) {
            reply.delay_ms = 2500;
            message = R"({"role":"assistant","content":"QUEUE-DONE"})";
        } else if (queue_probe) {
            message = R"({"role":"assistant","content":"NEXT-DONE"})";
        } else if (clear_probe && call == 1) {
            reply.delay_ms = 2500;
            message = R"({"role":"assistant","content":"CLEAR-QUEUE-DONE"})";
        } else if (clear_probe) {
            message = R"({"role":"assistant","content":"CLEAR-NEXT-DONE"})";
        } else if (second_prompt) {
            message = R"({"role":"assistant","content":"NEXT-DONE"})";
        } else if (doomed_prompt) {
            message = R"({"role":"assistant","content":"CLEAR-NEXT-DONE"})";
        } else if (checkpoint_probe && call == 1) {
            finish = "tool_calls";
            message =
                R"({"role":"assistant","content":"","tool_calls":[{"id":"call_checkpoint","type":"function","function":{"name":"write","arguments":"{\"path\":\"checkpoint-e2e.txt\",\"edits\":[{\"old\":\"one\",\"new\":\"two\"}]}"}}]})";
        } else if (checkpoint_probe) {
            message = R"({"role":"assistant","content":"CHECKPOINT-DONE"})";
        } else if (worker_report) {
            message = R"({"role":"assistant","content":"PARENT-DONE"})";
        } else if (worker_probe) {
            if (request.body.find("call_worker_approval") == std::string::npos) {
                finish = "tool_calls";
                message =
                    R"({"role":"assistant","content":"","tool_calls":[{"id":"call_worker_approval","type":"function","function":{"name":"bash","arguments":"{\"command\":\"echo worker > /tmp/amber-pty-worker-approval\"}"}}]})";
            } else {
                message = R"({"role":"assistant","content":"WORKER-REPORT"})";
            }
        } else if (delegate_probe) {
            if (request.body.find("call_delegate") == std::string::npos) {
                finish = "tool_calls";
                message =
                    R"({"role":"assistant","content":"","tool_calls":[{"id":"call_delegate","type":"function","function":{"name":"delegate","arguments":"{\"goal\":\"worker approval probe: run the marker command\",\"context\":\"the workspace\",\"expect\":\"a report\"}"}}]})";
            } else {
                message = R"({"role":"assistant","content":"DELEGATE-STARTED"})";
            }
        } else if (approval_probe) {
            reply.delay_ms = 800;
            if (call == 1) {
                finish = "tool_calls";
                message =
                    R"({"role":"assistant","content":"","tool_calls":[{"id":"call_approval","type":"function","function":{"name":"bash","arguments":"{\"command\":\"echo approved > /tmp/amber-pty-approval\"}"}}]})";
            } else {
                message = R"({"role":"assistant","content":"APPROVAL-DONE"})";
            }
        } else if (report) {
            message = R"({"role":"assistant","content":"REPORT-ACK"})";
        } else if (first) {
            const std::string args =
                R"({"action":"start","profile":"process","command":"sh -c 'sleep 8; printf WATCH-DONE'","label":"pty-watch","deadline_s":30})";
            std::string escaped;
            for (char ch : args) {
                if (ch == '"' || ch == '\\')
                    escaped += '\\';
                escaped += ch;
            }
            finish = "tool_calls";
            message =
                R"({"role":"assistant","content":"","tool_calls":[{"id":"call_watch","type":"function","function":{"name":"watch","arguments":")" +
                escaped + R"("}}]})";
        } else {
            message = R"({"role":"assistant","content":"WATCH-STARTED"})";
        }
        reply.prompt_tokens = 1;
        reply.completion_tokens = 1;
        const std::string reasoning = reasoning_tokens_ && reasoning_probe
                                          ? R"(,"completion_tokens_details":{"reasoning_tokens":8})"
                                          : std::string();
        reply.body =
            R"({"id":"chatcmpl-pty","object":"chat.completion","created":1,"model":"pty-test","choices":[{"index":0,"message":)" +
            message + R"(,"finish_reason":")" + finish +
            R"("}],"usage":{"prompt_tokens":1,"completion_tokens":1,"total_tokens":2)" + reasoning +
            R"(}})";
        return reply;
    }

    std::unique_ptr<bench::ScriptedEndpoint> server_;
    std::atomic<bool> reject_gemini_{false};
    std::atomic<bool> deepseek_window_{false};
    std::atomic<bool> inkling_{false};
    std::atomic<bool> reasoning_tokens_{false};
};

// A loopback stand-in for skills.sh + GitHub. The explorer talks to three
// hosts; pointing all three at this server keeps the install/update/remove
// scenario hermetic. `publish(true)` serves a second revision of the skill so
// an update check has something to find.
class SkillsMirrorEndpoint {
public:
    ~SkillsMirrorEndpoint() { stop(); }

    bool start() {
        listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0)
            return false;
        int opt = 1;
        setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0)
            return false;
        socklen_t len = sizeof(addr);
        if (getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) < 0)
            return false;
        port_ = ntohs(addr.sin_port);
        if (listen(listen_fd_, 8) < 0)
            return false;
        thread_ = std::thread([this] { serve(); });
        return true;
    }

    std::string base() const { return "http://127.0.0.1:" + std::to_string(port_); }

    std::vector<std::string> paths() {
        std::scoped_lock lk(mtx_);
        return paths_;
    }

    void publish(bool updated) {
        std::scoped_lock lk(mtx_);
        updated_ = updated;
    }

    void stop() {
        stopping_ = true;
        if (thread_.joinable())
            thread_.join();
        if (listen_fd_ >= 0) {
            close(listen_fd_);
            listen_fd_ = -1;
        }
    }

private:
    void serve() {
        while (!stopping_) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listen_fd_, &rfds);
            timeval tv{0, 200000};
            if (select(listen_fd_ + 1, &rfds, nullptr, nullptr, &tv) <= 0)
                continue;
            int c = accept(listen_fd_, nullptr, nullptr);
            if (c < 0)
                continue;
            handle(c);
            close(c);
        }
    }

    static std::string request_path(const std::string& req) {
        const size_t sp1 = req.find(' ');
        const size_t sp2 = sp1 == std::string::npos ? std::string::npos : req.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos)
            return "/";
        std::string path = req.substr(sp1 + 1, sp2 - sp1 - 1);
        const size_t q = path.find('?');
        if (q != std::string::npos)
            path.resize(q);
        return path;
    }

    std::string body_for(const std::string& path, bool& ok) const {
        bool updated = false;
        {
            std::scoped_lock lk(mtx_);
            updated = updated_;
        }
        ok = true;
        if (path == "/api/search")
            return R"({"skills":[{"id":"acme/skills/tdd","name":"tdd",)"
                   R"("source":"acme/skills","installs":1234}],"count":1})";
        if (path == "/api/v1/skills/curated" || path == "/api/v1/skills/search")
            return R"({"skills":[{"id":"acme/skills/tdd","name":"tdd",)"
                   R"("source":"acme/skills","installs":1234}],"count":1})";
        if (path == "/api/v1/skills/acme/skills/tdd")
            return R"({"description":"Test-driven development, audited.",)"
                   R"("license":"MIT","category":"engineering","default_branch":"main",)"
                   R"("hash":"v1-stable-hash","audit":{"verdict":"pass","note":"no exec"}})";
        if (path == "/api/v1/skills/audit/acme/skills/tdd")
            return R"({"verdict":"pass","note":"no exec"})";
        if (path == "/repos/acme/skills")
            return R"({"default_branch":"main","license":{"spdx_id":"MIT"}})";
        if (path == "/repos/acme/skills/git/trees/main") {
            const char* sha = updated ? "sha-tdd-2" : "sha-tdd-1";
            return std::string(R"({"truncated":false,"tree":[)") +
                   R"({"path":"skills/tdd/SKILL.md","type":"blob","size":64,"sha":")" + sha +
                   R"("},)" + R"({"path":"skills/tdd/reference.md","type":"blob","size":8,)" +
                   R"("sha":"sha-ref"}]})";
        }
        if (path == "/acme/skills/main/.claude-plugin/marketplace.json")
            return R"({"plugins":[{"category":"engineering"}]})";
        if (path == "/acme/skills/main/skills/tdd/SKILL.md") {
            return updated
                       ? "---\nname: tdd\ndescription: Test-driven development v2.\n---\nbody two\n"
                       : "---\nname: tdd\ndescription: Test-driven development.\n---\nbody one\n";
        }
        if (path == "/acme/skills/main/skills/tdd/reference.md")
            return updated ? "ref two\n" : "ref one\n";
        ok = false;
        return R"({"message":"not found"})";
    }

    void handle(int c) {
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0)
                return;
            req.append(buf, static_cast<size_t>(n));
        }
        const std::string path = request_path(req);
        {
            std::scoped_lock lk(mtx_);
            paths_.push_back(path);
        }
        bool ok = false;
        const std::string body = body_for(path, ok);
        const std::string http =
            std::string("HTTP/1.1 ") + (ok ? "200 OK" : "404 Not Found") +
            "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
            "\r\nConnection: close\r\n\r\n" + body;
        size_t sent = 0;
        while (sent < http.size()) {
            const ssize_t n = send(c, http.c_str() + sent, http.size() - sent, 0);
            if (n <= 0)
                return;
            sent += static_cast<size_t>(n);
        }
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> stopping_{false};
    mutable std::mutex mtx_;
    bool updated_ = false;
    std::vector<std::string> paths_;
    std::thread thread_;
};

// Point the app at the mirror for the duration of one scenario. Restored on
// scope exit so a later test cannot accidentally talk to a dead endpoint.
// A scoped environment variable: the child inherits it, and the test process
// does not leak it into the next test if this one returns early.
struct ScopedEnv {
    ScopedEnv(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name))
            saved_ = old;
        setenv(name, value, 1);
    }
    ~ScopedEnv() {
        if (saved_)
            setenv(name_.c_str(), saved_->c_str(), 1);
        else
            unsetenv(name_.c_str());
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

    std::string name_;
    std::optional<std::string> saved_;
};

struct MirrorEnv {
    explicit MirrorEnv(const std::string& base) {
        setenv("AMBER_SKILLS_INDEX_URL", base.c_str(), 1);
        setenv("AMBER_GITHUB_API_URL", base.c_str(), 1);
        setenv("AMBER_GITHUB_RAW_URL", base.c_str(), 1);
    }
    ~MirrorEnv() {
        unsetenv("AMBER_SKILLS_INDEX_URL");
        unsetenv("AMBER_GITHUB_API_URL");
        unsetenv("AMBER_GITHUB_RAW_URL");
    }
};

std::string read_text_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// Puts a file back when the test leaves, however it leaves. The PTY tests share
// one fixture workspace, so a test that mutates the settings file and returns
// early must not leave those values for everything after it.
class RestoreFile {
public:
    explicit RestoreFile(std::string path)
        : path_(std::move(path)), contents_(read_text_file(path_)) {}
    ~RestoreFile() { write_file(path_, contents_); }

    RestoreFile(const RestoreFile&) = delete;
    RestoreFile& operator=(const RestoreFile&) = delete;

private:
    std::string path_;
    std::string contents_;
};

// A file created by one test: restore the previous bytes when it existed, or
// remove it when it did not. The shared fixture means a test that returns early
// must not leave a provider behind for the next one.
class ScopedFile {
public:
    explicit ScopedFile(std::string path)
        : path_(std::move(path)), existed_(std::filesystem::exists(path_)) {
        if (existed_)
            contents_ = read_text_file(path_);
    }
    ~ScopedFile() {
        if (existed_) {
            write_file(path_, contents_);
            return;
        }
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }

    ScopedFile(const ScopedFile&) = delete;
    ScopedFile& operator=(const ScopedFile&) = delete;

private:
    std::string path_;
    bool existed_ = false;
    std::string contents_;
};

// A file this test creates: remove it even when an assertion returns early.
class RemoveFile {
public:
    explicit RemoveFile(std::string path) : path_(std::move(path)) {}
    ~RemoveFile() {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }

    RemoveFile(const RemoveFile&) = delete;
    RemoveFile& operator=(const RemoveFile&) = delete;

private:
    std::string path_;
};

} // namespace

// ── The top rail is the first shell surface: amber mark, capped session tabs
// and the rule that opens under the active tab. The clock's HH:MM format is
// pinned by the pure top_bar test, where local time is controllable. ──

TEST(top_rail_is_one_row_with_the_amber_mark_and_tabs) {
    Tui tui;
    tui.name = "top_rail_is_one_row_with_the_amber_mark_and_tabs";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(tui.wait_for("\u25c6", 10000), "the amber mark is missing", tui))
        return;
    if (!require(tui.wait_for("pty-beta", 10000), "the session tab is missing", tui))
        return;
    const std::string screen = tui.text();
    require(screen.find("\u2590") == std::string::npos, "the tab caps are back", tui);
    require(screen.find("\u2550") == std::string::npos, "the second rail row is back", tui);
}

// Output since a mark, not the whole session: a label that was painted once
// stays in the accumulated raw stream, so "the menu closed" needs a delta.
bool wait_since(Tui& tui, size_t mark, const std::string& marker, int cap_ms) {
    for (int waited = 0; waited < cap_ms; waited += kPumpMs) {
        tui.pump(kPumpMs);
        if (text_since(tui, mark).find(marker) != std::string::npos)
            return true;
    }
    return false;
}

// ncurses enables either SGR (1006) or the legacy X10 encoding; send the one
// the app asked the terminal for, or the bytes would arrive as Alt+M + spaces.
// The enable is often combined: "\x1b[?1006;1000h", not two separate modes.
bool mouse_sgr(const Tui& tui) {
    return tui.raw.find("\x1b[?1006") != std::string::npos;
}

bool mouse_enabled(const Tui& tui) {
    // xterm enables SGR and normal tracking in one combined sequence
    // ("\x1b[?1006;1000h"); the disable ends in `l`.
    return tui.raw.find("\x1b[?1006;") != std::string::npos ||
           tui.raw.find("\x1b[?1000h") != std::string::npos ||
           tui.raw.find("\x1b[?1002h") != std::string::npos ||
           tui.raw.find("\x1b[?1003h") != std::string::npos;
}

void send_click(Tui& tui, bool sgr, int x, int y) {
    // A real click is press + release. ncurses only arms the next press after
    // the release, so a bare press opens the menu once and swallows every
    // click that follows.
    if (sgr) {
        const std::string at = ";" + std::to_string(x + 1) + ";" + std::to_string(y + 1);
        tui.send("\x1b[<0" + at + "M");
        tui.send("\x1b[<0" + at + "m");
        return;
    }
    tui.send(std::string("\x1b[M") + static_cast<char>(32) + static_cast<char>(32 + x) +
             static_cast<char>(32 + y));
    tui.send(std::string("\x1b[M") + static_cast<char>(32 + 3) + static_cast<char>(32 + x) +
             static_cast<char>(32 + y));
}

// The fixture is shared by the whole suite, so earlier scenarios leave any
// number of session tabs behind. Read the host's own window list instead of
// scraping the status bar: ncurses repaints only changed cells, so "[s4/4]"
// often reaches the pty as just "4/4".
std::string window_list_line(Tui& tui) {
    const size_t mark = tui.raw.size();
    // Ctrl-G sends the line as typed; Enter with the completion drawer open
    // would run the highlighted row instead of the command.
    tui.send("/window list");
    tui.pump(250);
    tui.send("\x07");
    // Give the command time to append its line. A redraw triggered by the
    // previous action can repeat the OLD "windows:" line inside the delta;
    // scanning too early would return that stale count.
    tui.pump(400);
    for (int waited = 0; waited < 8000; waited += kPumpMs) {
        tui.pump(kPumpMs);
        const std::string delta = text_since(tui, mark);
        const size_t at = delta.rfind("windows:");
        if (at != std::string::npos) {
            const size_t end = delta.find('\n', at);
            return delta.substr(at, end == std::string::npos ? std::string::npos : end - at);
        }
    }
    return {};
}

int window_count_in(const std::string& line) {
    std::istringstream in(line);
    std::string token;
    int count = 0;
    while (in >> token)
        if (token.size() > 1 && std::isdigit(static_cast<unsigned char>(token[0])) &&
            token.find(':') != std::string::npos)
            ++count;
    return count;
}

int active_window_in(const std::string& line) {
    std::istringstream in(line);
    std::string token;
    while (in >> token)
        if (token.find('*') != std::string::npos)
            return std::atoi(token.c_str());
    return 0;
}

// A full repaint can repeat an OLD "windows:" line before the new command's
// line lands, so one sample is not proof. Ask again, a few times.
bool wait_for_window_list(Tui& tui, int index, int count, int attempts = 6) {
    for (int i = 0; i < attempts; ++i) {
        const std::string line = window_list_line(tui);
        if ((index <= 0 || active_window_in(line) == index) &&
            (count <= 0 || window_count_in(line) == count))
            return true;
        tui.pump(200);
    }
    return false;
}

TEST(shell_menu_navigates_runs_an_action_and_releases_the_prompt) {
    Tui tui;
    tui.name = "shell_menu_navigates_runs_an_action_and_releases_the_prompt";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    size_t mark = tui.raw.size();
    tui.send("\x1b[21~"); // F10
    if (!require(wait_since(tui, mark, "File", 5000), "F10 did not paint the menu bar", tui))
        return;
    if (!require(wait_since(tui, mark, "Help", 5000), "the menu bar is incomplete", tui))
        return;

    mark = tui.raw.size();
    tui.send_arrow('B'); // Down: open the File dropdown
    if (!require(wait_since(tui, mark, "New session", 5000), "the File dropdown did not open", tui))
        return;

    mark = tui.raw.size();
    tui.send_arrow('C'); // Right: move to the Session menu
    if (!require(wait_since(tui, mark, "Next tab", 5000), "Right did not move to Session", tui))
        return;

    mark = tui.raw.size();
    tui.send_arrow('B'); // Previous tab
    tui.send_arrow('B'); // skips the separator -> List tabs
    tui.send("\r");
    if (!require(wait_since(tui, mark, "windows:", 8000), "Enter did not run the menu action", tui))
        return;

    // A real submenu: View -> Tabs -> Previous tab, with one more tab open.
    // Two agreeing samples: a repaint of an older "windows:" line must not
    // decide how many tabs Ctrl+N is expected to produce.
    int tabs = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const int sample = window_count_in(window_list_line(tui));
        if (sample > 0 && sample == tabs)
            break;
        tabs = sample;
    }
    if (!require(tabs > 0, "the window list is empty", tui))
        return;
    mark = tui.raw.size();
    const std::string new_tab = "\u2502" + std::to_string(tabs + 1) + " chat   \u00d7";
    tui.send("\x0e"); // Ctrl+N
    if (!require(wait_since(tui, mark, new_tab, 8000), "Ctrl+N did not add a tab", tui))
        return;

    mark = tui.raw.size();
    tui.send("\x1b[21~");
    tui.send_arrow('C'); // Session
    tui.send_arrow('C'); // View
    tui.send_arrow('B'); // open View: Tabs is selected
    tui.send("\r");      // open the Tabs submenu
    if (!require(wait_since(tui, mark, "Previous tab", 5000), "the Tabs submenu did not paint",
                 tui))
        return;
    tui.send_arrow('B'); // Next tab -> Previous tab
    tui.send("\r");
    if (!require(wait_for_window_list(tui, tabs, tabs + 1),
                 "the submenu action did not switch tabs", tui))
        return;

    // The View actions are the same registry entries the slash surface uses.
    mark = tui.raw.size();
    tui.send("\x1b[21~");
    tui.send_arrow('C');
    tui.send_arrow('C');
    tui.send_arrow('B'); // Tabs
    tui.send_arrow('B'); // Toggle reasoning
    tui.send("\r");
    // Reasoning defaults to on, so the first toggle reports "hidden". Either
    // message proves the View action ran; the direction is a config default.
    if (!require(wait_since(tui, mark, "reasoning: ", 5000),
                 "the View menu did not toggle reasoning", tui))
        return;

    mark = tui.raw.size();
    tui.send("\x1b[21~");
    tui.send_arrow('C');
    tui.send_arrow('C');
    tui.send_arrow('B'); // Tabs
    tui.send_arrow('B'); // Toggle reasoning
    tui.send_arrow('B'); // Toggle mouse
    tui.send("\r");
    // The default is off, so this first toggle enables reporting.
    if (!require(wait_since(tui, mark, "mouse: on", 5000), "the View menu did not toggle the mouse",
                 tui))
        return;

    mark = tui.raw.size();
    tui.send("\x1b[21~");
    tui.send_arrow('C');
    tui.send_arrow('C');
    tui.send_arrow('B'); // Tabs
    tui.send_arrow('B'); // Toggle reasoning
    tui.send_arrow('B'); // Toggle mouse
    tui.send_arrow('B'); // Scroll mode
    tui.send("\r");
    if (!require(wait_since(tui, mark, "scroll mode", 5000),
                 "the View menu did not toggle scroll mode", tui))
        return;

    // Esc unwinds the dropdown and the bar; the prompt must take keys again.
    mark = tui.raw.size();
    tui.send("\x1b[21~");
    if (!require(wait_since(tui, mark, "File", 5000), "the menu did not reopen", tui))
        return;
    tui.send_arrow('B');
    tui.pump(200);
    tui.send("\x1b");
    tui.pump(250);
    tui.send("\x1b");
    tui.pump(250);
    tui.send("menu-released");
    // The echo can interleave with a periodic redraw (the sanitizer run showed
    // `menu-re1leased`), which is a rendering artefact, not lost input. The
    // composer's draft file is the clean signal that the keys reached it.
    const std::string draft = fixture().workspace + "/.amber/draft";
    bool typed = false;
    for (int waited = 0; waited < 5000 && !typed; waited += 100) {
        tui.pump(100);
        typed = read_text_file(draft) == "menu-released";
    }
    if (!require(typed, "the prompt did not take input after Esc closed the menu", tui))
        return;
    tui.send("\x15"); // clear the line
    tui.pump(200);

    // A hint appears after the idle delay, and the menu hides it.
    mark = tui.raw.size();
    bool hinted = false;
    for (int waited = 0; waited < 9000 && !hinted; waited += 100) {
        tui.pump(100);
        hinted = text_since(tui, mark).find("Hint:") != std::string::npos;
    }
    if (!require(hinted, "no idle hint appeared after the delay", tui))
        return;

    mark = tui.raw.size();
    tui.send("hint-cleared-xyz");
    if (!require(wait_since(tui, mark, "hint-cleared-xyz", 3000), "typing did not clear the hint",
                 tui))
        return;
    tui.send("\x15");
    tui.pump(200);

    tui.send("\x1b[21~");
    tui.pump(300);
    mark = tui.raw.size();
    tui.pump(6500);
    if (!require(text_since(tui, mark).find("Hint:") == std::string::npos,
                 "a hint painted while the menu was open", tui))
        return;
    tui.send("\x1b");
    tui.pump(200);
    tui.send("\x1b");
    tui.pump(200);
    mark = tui.raw.size();
    bool rearmed = false;
    for (int waited = 0; waited < 9000 && !rearmed; waited += 100) {
        tui.pump(100);
        rearmed = text_since(tui, mark).find("Hint:") != std::string::npos;
    }
    require(rearmed, "the hint did not return after the menu closed", tui);
}

TEST(shell_amber_mark_click_opens_the_menu) {
    Tui tui;
    tui.name = "shell_amber_mark_click_opens_the_menu";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("\x1bm"); // the default is off; the click journey needs it on
    if (!require(tui.wait_for("mouse: on", 5000), "the mouse toggle did not enable reporting", tui))
        return;
    const bool sgr = mouse_sgr(tui);
    if (!require(mouse_enabled(tui), "the app never enabled mouse reporting", tui))
        return;

    // Aim at the glyph, not the margin: the rail paints " ◆" -- a one-column
    // margin, then the mark -- and the tab strip starts one gap further on. The
    // regression this pins is a handler that only accepted column 0, so a click
    // on the visible mark did nothing.
    size_t mark = tui.raw.size();
    send_click(tui, sgr, 1, 0); // left press on the amber mark glyph
    if (!require(wait_since(tui, mark, "File", 5000),
                 "clicking the amber mark did not open the menu", tui))
        return;

    // A click outside the menu closes it and gives the prompt its keys back.
    // The click is retried: on a loaded macOS runner the first one can arrive
    // before the menu's input loop is ready and is dropped, which is timing,
    // not the behaviour under test (measured on the macOS CI job). Each attempt
    // uses a fresh marker so a dropped attempt cannot satisfy the next wait.
    bool closed = false;
    for (int attempt = 0; attempt < 3 && !closed; ++attempt) {
        send_click(tui, sgr, 39, 11);
        tui.pump(300);
        mark = tui.raw.size();
        const std::string marker = "mark-menu-closed-" + std::to_string(attempt);
        tui.send(marker);
        closed = wait_since(tui, mark, marker, 2000);
    }
    if (!require(closed, "a click outside the menu did not close it", tui))
        return;

    // While the menu is open the mark moves flush to column 0. Reopening from
    // the inset cell proves the handler follows the paint rather than a fixed
    // column.
    mark = tui.raw.size();
    send_click(tui, sgr, 1, 0);
    require(wait_since(tui, mark, "File", 5000), "the menu did not reopen", tui);
}

TEST(shell_amber_mark_click_closes_the_open_menu) {
    Tui tui;
    tui.name = "shell_amber_mark_click_closes_the_open_menu";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("\x1bm"); // the default is off; the click journey needs it on
    if (!require(tui.wait_for("mouse: on", 5000), "the mouse toggle did not enable reporting", tui))
        return;
    const bool sgr = mouse_sgr(tui);
    if (!require(mouse_enabled(tui), "the app never enabled mouse reporting", tui))
        return;

    size_t mark = tui.raw.size();
    send_click(tui, sgr, 1, 0);
    if (!require(wait_since(tui, mark, "File", 5000),
                 "clicking the amber mark did not open the menu", tui))
        return;

    // The mark is painted at column 0 while the bar is open; clicking it must
    // return the rail to tabs, which is observable as the prompt taking keys.
    send_click(tui, sgr, 0, 0);
    tui.pump(300);
    mark = tui.raw.size();
    tui.send("mark-toggles");
    require(wait_since(tui, mark, "mark-toggles", 3000),
            "clicking the mark again did not close the menu", tui);
}

TEST(shell_tab_click_switches_and_the_close_cell_closes) {
    Tui tui;
    tui.name = "shell_tab_click_switches_and_the_close_cell_closes";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("\x1bm"); // the default is off; the click journey needs it on
    if (!require(tui.wait_for("mouse: on", 5000), "the mouse toggle did not enable reporting", tui))
        return;
    const bool sgr = mouse_sgr(tui);
    if (!require(mouse_enabled(tui), "the app never enabled mouse reporting", tui))
        return;

    // Earlier scenarios leave tabs behind. Peel them off from the right so the
    // first tab (the seeded "pty-beta") survives and the widths below are the
    // untruncated ones.
    int count = window_count_in(window_list_line(tui));
    if (!require(count > 0, "the window list is empty", tui))
        return;
    while (count > 1) {
        tui.send("/window set " + std::to_string(count));
        tui.pump(250);
        tui.send("\x07");
        tui.pump(300);
        const size_t close_mark = tui.raw.size();
        tui.send("/window close");
        tui.pump(250);
        tui.send("\x07");
        if (!require(wait_since(tui, close_mark, "Close ", 4000),
                     "closing a leftover tab did not ask for confirmation", tui))
            return;
        tui.send("y");
        tui.pump(500);
        const int next = count - 1;
        if (!require(wait_for_window_list(tui, 0, next), "a leftover tab did not close", tui))
            return;
        count = next;
    }

    const size_t mark = tui.raw.size();
    tui.send("\x0e"); // Ctrl+N: a second session tab
    if (!require(wait_since(tui, mark, "\u25022 chat   \u00d7", 8000), "Ctrl+N did not add a tab",
                 tui))
        return;

    send_click(tui, sgr, 4, 0); // inside the first tab
    if (!require(wait_for_window_list(tui, 1, 2), "clicking the first tab did not switch", tui))
        return;

    // The rail is one row with dividers: margin, mark, two spaces, then
    // "│1 pty-beta   × " (16 columns from x=4, with a trailing pad). Tab 2
    // ("chat") starts at 20 and is 12 wide: its close target spans the left
    // pad (29), the glyph (30) and the right pad (31).
    send_click(tui, sgr, 22, 0);
    if (!require(wait_for_window_list(tui, 2, 2), "clicking the second tab did not switch", tui))
        return;

    // The right pad is part of the close target, and the click asks first.
    size_t close_mark = tui.raw.size();
    send_click(tui, sgr, 31, 0);
    if (!require(wait_since(tui, close_mark, "Close session", 4000),
                 "clicking the close pad did not ask for confirmation", tui))
        return;
    tui.send("\x1b"); // Cancel: the session stays open.
    if (!require(wait_for_window_list(tui, 2, 2), "Esc closed the session anyway", tui))
        return;

    // The left pad is part of the same target; Yes closes it.
    close_mark = tui.raw.size();
    send_click(tui, sgr, 29, 0);
    if (!require(wait_since(tui, close_mark, "Close session", 4000),
                 "the left pad is not part of the close target", tui))
        return;
    tui.send("y");
    require(wait_for_window_list(tui, 1, 1), "Yes did not close the session", tui);
}

// ── Down moves the selection; it must not cancel the browser ──

TEST(down_arrow_selects_the_next_session) {
    Tui tui;
    tui.name = "down_arrow_selects_the_next_session";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(open_browser(tui), "session browser did not open", tui))
        return;

    size_t mark = tui.raw.size();
    const std::string tail = tui.arrow_tail('B');
    tui.send_arrow('B');
    tui.pump(400); // the app handles a key immediately; no need to wait for quiet
    assert_no_escape_tail(text_since(tui, mark), tail);

    tui.send("\r"); // accept: loads the row Down moved to
    require(tui.wait_for("loaded session " + fixture().older_id, 10000),
            "Down did not move the selection (Enter loaded the wrong session)", tui);
}

// ── Up at the top row is a no-op: the first session stays selected ──

TEST(up_arrow_keeps_the_first_session_selected) {
    Tui tui;
    tui.name = "up_arrow_keeps_the_first_session_selected";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(open_browser(tui), "session browser did not open", tui))
        return;

    size_t mark = tui.raw.size();
    const std::string tail = tui.arrow_tail('A');
    tui.send_arrow('A');
    tui.pump(400);
    assert_no_escape_tail(text_since(tui, mark), tail);

    tui.send("\r");
    require(tui.wait_for("loaded session " + fixture().newer_id, 10000),
            "Up at the top row moved the selection or cancelled the browser", tui);
}

// ── Delete must reach the browser as KEY_DC and raise its confirmation ──

TEST(delete_arrow_opens_the_confirmation_instead_of_cancelling) {
    Tui tui;
    tui.name = "delete_arrow_opens_the_confirmation_instead_of_cancelling";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(open_browser(tui), "session browser did not open", tui))
        return;

    size_t mark = tui.raw.size();
    tui.send_delete();
    if (!require(tui.wait_for("Delete Session", 8000),
                 "Delete did not reach the browser (no confirmation raised)", tui))
        return;
    assert_no_escape_tail(text_since(tui, mark), "[3~");

    tui.send("\r"); // Enter on the default "No" declines; the fixture must
                    // survive for the other tests, and the modal must close.
    tui.pump(400);
}

// ── T2: the UI thread never forks git, and never waits on a command ──

TEST(startup_paints_before_git_returns) {
    // A git that blocks for 5 s. `git_refresh()` runs two of them, so a startup
    // that waits on git cannot paint before ~10 s. The first paint must not wait.
    ASSERT(write_slow_git(fixture().workspace + "/slowbin", 5));
    Tui tui;
    tui.name = "startup_paints_before_git_returns";
    ASSERT(tui.start(fixture().binary, fixture().workspace, fixture().workspace + "/slowbin"));

    auto t0 = std::chrono::steady_clock::now();
    const bool up = tui.wait_for("[" + fixture().workspace_name + "]", 15000);
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    if (!require(up, "the UI never painted", tui))
        return;
    require(ms < 3000, "the first paint waited on git (startup forked it)",
            tui); // flake-allow: startup must paint before two 5 s git calls finish; 3 s still
                  // fails a synchronous wait
}

// ── Bracketed paste into a secret form field ──
//
// Two defects at once, and one assertion covers both:
//   - a secret field cleared ncurses' O_PUBLIC, so the field was drawn empty and
//     a pasted token could not be verified on screen;
//   - a bracketed paste begins with ESC, and form_focus treats a bare ESC as
//     cancel, so the first byte closed the dialog before the rest arrived.
//
// If the pasted text is visible AND the editor is still open, paste decoding
// worked and the field is drawn.

TEST(bracketed_paste_fills_a_secret_field_and_keeps_the_editor_open) {
    Tui tui;
    tui.name = "bracketed_paste_fills_a_secret_field_and_keeps_the_editor_open";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!wait_ready(tui))
        return;

    // "/provider openrouter" has no key configured, so the switch prompts for it
    // through the shared provider editor -- the form with the secret API Key field.
    tui.send("/provider openrouter\r");
    if (!require(tui.wait_for("Configure: openrouter", 10000), "the provider editor did not open",
                 tui))
        return;

    // Focus starts on "Server URL"; the secret field is the next one (Tab moves).
    tui.send("\t");
    tui.pump(300);
    if (!require(tui.wait_for("API Key", 5000), "no API Key field in the editor", tui))
        return;

    tui.send("\x1b[200~pasted-token-value\x1b[201~");
    tui.pump(600);

    // Still the editor? A paste misread as ESC would have cancelled out of it.
    require(tui.text().find("Configure: openrouter") != std::string::npos,
            "the paste closed the editor -- ESC was read as cancel", tui);
    // On screen? i.e. the field is drawn and the bytes were inserted into it.
    require(tui.wait_for("pasted-token-value", 5000),
            "the pasted text never appeared (paste dropped, or the field is not drawn)", tui);
}

// ── /set model must list every configured provider's cached catalogue ──
//
// The drawer's rows come from the real ProviderService, through endpoints_of()
// -> catalogs_from() -> aggregate_provider_models(). Each link had its own unit
// test, but none exercised the chain as the APP builds it -- open_set_model()
// existed unused -- so nothing noticed that endpoints_of() built its
// ProviderEndpoints without the flag catalogs_from() gates the cache read on:
// every catalogue was skipped and /set model opened an empty drawer. With no
// rows there was also no tab strip, which needs two rows even to render.
//
// The search half is proven by dispatch, not by watching a repaint: "large" is
// a suffix of the id and "lph" sits mid-id, so a prefix-only match finds
// neither, and Enter on the filtered row must land as the model set -- naming
// the provider it switched to. Tab COUNTS are deliberately not asserted from
// the byte stream: the strip is diffed into the terminal, so a changed count
// arrives as a bare digit and "All(3)" is never contiguous. The strip's layout
// and counts are unit tested in drawer_tabs_test; what this test adds is the
// wiring beneath.
TEST(set_model_lists_every_configured_providers_cached_models) {
    Tui tui;
    tui.name = "set_model_lists_every_configured_providers_cached_models";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    if (!require(open_set_model(tui), "the drawer has no rows, so it has no tab strip", tui))
        return;

    require(tui.wait_for("beta::beta-large", 5000), "beta's catalogue is missing from the drawer",
            tui);
    require(tui.wait_for("beta::beta-small", 5000), "beta's second model is missing", tui);
    require(tui.wait_for("alpha::alpha-shared", 5000), "alpha's catalogue is missing", tui);

    // One dispatch per provider, both by a fragment that matches past the start.
    require(pick_by_fragment(tui, "large", "model set to beta-large"),
            "a suffix match was not selectable (search matches prefixes only?)", tui);
    // The pick switches provider (the line says "remembered for beta"), and the
    // switch must land in the WINDOW's agent: the bar reads its provider_name and
    // the next request reads its endpoint. Leaving the agent behind showed the
    // old provider beside the new model -- and sent that model to the old
    // endpoint, which is a kilo model routed to openrouter.
    require(tui.wait_for("beta|beta-large", 10000),
            "the bar does not show the provider that owns the picked model", tui);
    tui.send("/set model ");
    tui.pump(600);
    // The OTHER direction, and scoped to the output produced from here: a pick
    // that switches beta -> alpha exercises what a same-provider pick cannot.
    // Two surfaces must both follow it -- the dispatch line names the provider
    // the HOST now points at, the bar the one the WINDOW agent does -- or a
    // model is requested from the provider it does not belong to.
    const size_t mark = tui.raw.size();
    require(pick_by_fragment(tui, "lph", "model set to alpha-shared (remembered for alpha)"),
            "the pick did not switch the host's provider", tui);
    bool bar_moved = false;
    for (int waited = 0; waited < 10000 && !bar_moved; waited += kPumpMs) {
        tui.pump(kPumpMs);
        bar_moved = text_since(tui, mark).find("alpha|alpha-shared") != std::string::npos;
    }
    require(bar_moved, "picking the other provider's model left the window agent behind", tui);
}

// The gauge is the other end of the same switch: the picked model carries its
// catalogue window into the agent, and the bar must show it without a restart.
TEST(model_switch_updates_the_context_gauge) {
    Tui tui;
    tui.name = "model_switch_updates_the_context_gauge";
    ASSERT(seed_two_provider_catalogues(fixture().workspace + "/xdg"));
    // The shared fixture's global config carries the provider a previous test
    // last picked; start this one from the fixture's own default so the model
    // switch exercises the same path as the first pick.
    ASSERT(write_file(fixture().workspace + "/xdg/amber/config",
                      "api_base=http://127.0.0.1:9/v1\nmodel=pty-test\n"));
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 60, 200));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(open_set_model(tui), "the drawer has no rows", tui))
        return;
    if (!require(pick_by_fragment(tui, "large", "model set to beta-large"),
                 "the model pick did not complete", tui))
        return;
    require(tui.wait_for("100k", 10000),
            "the gauge did not follow the picked model's context window", tui);
}

// The picker and the readout show what the listing advertises, so the limits
// and reasoning shape are visible before a request goes out.
TEST(model_picker_shows_advertised_capabilities) {
    Tui tui;
    tui.name = "model_picker_shows_advertised_capabilities";
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 60, 200));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(open_set_model(tui), "the drawer has no rows", tui))
        return;
    if (!require(tui.wait_for("out 16k", 10000), "the picker omits the output limit", tui))
        return;
    require(tui.wait_for("reasoning", 10000), "the picker omits reasoning support", tui);
}

TEST(get_model_list_shows_advertised_capabilities) {
    Tui tui;
    tui.name = "get_model_list_shows_advertised_capabilities";
    ASSERT(seed_two_provider_catalogues(fixture().workspace + "/xdg"));
    // A previous test may have left another provider in the shared global
    // config; start from the fixture default so the pick switches to beta.
    ASSERT(write_file(fixture().workspace + "/xdg/amber/config",
                      "api_base=http://127.0.0.1:9/v1\nmodel=pty-test\n"));
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 60, 200));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(open_set_model(tui), "the drawer has no rows", tui))
        return;
    if (!require(pick_by_fragment(tui, "large", "model set to beta-large"),
                 "the model pick did not complete", tui))
        return;
    tui.send("/get model list\r");
    if (!require(tui.wait_for("out 16k", 10000), "the readout omits the output limit", tui))
        return;
    require(tui.wait_for("reasoning", 10000), "the readout omits reasoning support", tui);
}

// ── the provider tabs narrow the list (and therefore what Enter runs) ──
//
// Switching a tab used to move only the strip's marker: the rows painted, the
// rows Enter ran and the tab counts were three different sets. A fresh instance,
// because the assertion below is "a string that has never been on this screen",
// which only stays sound if nothing earlier in the same app could print it.
//
// No provider is active yet, so the rows follow the sorted provider order
// (alpha's block first) and two Rights reach beta's tab. Down then selects beta
// SMALL -- a model no other step sets. On the unfiltered list Down lands on
// beta-large instead, so the line can only appear if the tab really narrowed
// the rows.
TEST(set_model_provider_tabs_narrow_the_rows) {
    Tui tui;
    tui.name = "set_model_provider_tabs_narrow_the_rows";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(open_set_model(tui), "the drawer has no rows, so it has no tab strip", tui))
        return;

    tui.send_arrow('C'); // All -> alpha
    tui.pump(300);
    tui.send_arrow('C'); // alpha -> beta
    tui.pump(300);
    tui.send_arrow('B'); // inside beta's tab: beta-large -> beta-small
    tui.pump(300);
    tui.send("\r");
    tui.pump(400);
    tui.send("\r"); // the first Enter may only descend; the second is a no-op then
    require(tui.wait_for("model set to beta-small", 10000),
            "a tab switch did not narrow the rows: Down ran a row from another provider", tui);
}

TEST(system_commands_do_not_freeze_the_ui) {
    // `/system ps` dispatches reliably (a leaf, no argument). A `ps` shim that
    // blocks for 4 s turns it into a long job, so "did the UI wait on it?" is
    // measurable: a UI that polls the job cannot acknowledge the start, and
    // cannot echo a keystroke, before the command finishes.
    ASSERT(write_slow_command(fixture().workspace + "/slowbin", "ps", 4));
    Tui tui;
    tui.name = "system_commands_do_not_freeze_the_ui";
    ASSERT(tui.start(fixture().binary, fixture().workspace, fixture().workspace + "/slowbin"));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.pump(4000); // settle to idle: the ack window below measures the app's
                    // latency, not its startup

    // Two Enters, deliberately: the drawer's first Enter can select/descend and
    // the second dispatches. On an already-dispatched (now empty) prompt the
    // extra Enter is a no-op, so this is robust to either semantics.
    tui.send("/system ps");
    tui.pump(400);
    // A loaded runner can take longer than a fixed pump to populate the drawer,
    // and an Enter into an unpopulated list is the flake this replaces: the
    // command never dispatched, so the ack could not arrive at any timeout.
    if (!require(tui.wait_for("List running processes", 5000), "the /system drawer never listed ps",
                 tui))
        return;
    // Both markers are needed, and their ORDER is the measurement: the pty's
    // output accumulates, so "which appeared first in what followed the
    // dispatch" is independent of how long the machine took. A fixed ack window
    // is what made this flake on a loaded runner (#369).
    const size_t dispatch = tui.raw.size();
    tui.send("\r");
    tui.pump(500);
    tui.send("\r");
    bool acked = false;
    bool finished = false;
    for (int waited = 0; waited < 30000 && !acked && !finished; waited += kPumpMs) {
        tui.pump(kPumpMs);
        const std::string delta = text_since(tui, dispatch);
        acked = delta.find("ps: started") != std::string::npos;
        finished = delta.find("ps: exit 0") != std::string::npos;
    }
    if (!require(acked, "/system ps did not acknowledge the start before the 4 s job finished",
                 tui))
        return;

    // /system df uses the same async job path; this line is covered here because
    // the coverage job runs the pty suite, not the TUI journey binary.
    tui.raw.clear();
    tui.send("/system df\r");
    if (!require(tui.wait_for("df: started", 5000), "/system df did not start", tui))
        return;
    if (!require(tui.wait_for("df: exit 0", 10000), "/system df did not finish", tui))
        return;

    // The UI stays live while the job runs: a keystroke still reaches the prompt
    // before the job's own result does. The job takes 4 s, so losing this race
    // means the UI was blocked, not that the machine was slow.
    const size_t mark = tui.raw.size();
    tui.send("z");
    bool echoed = false;
    finished = false;
    for (int waited = 0; waited < 30000 && !echoed && !finished; waited += kPumpMs) {
        tui.pump(kPumpMs);
        const std::string delta = text_since(tui, mark);
        echoed = delta.find('z') != std::string::npos;
        finished = delta.find("ps: exit 0") != std::string::npos;
    }
    if (!require(echoed, "the UI stopped accepting input while a command ran", tui))
        return;

    // ...and the result is reported when the job finishes, on the drain.
    require(tui.wait_for("ps: exit 0", 20000), "the job result never arrived", tui);
}

// A plugin keybinding is a data contribution, not a second input path: the
// hello plugin binds Ctrl+Y to the same action its /hello greet command runs.
TEST(plugin_keybinding_runs_the_command_action) {
    Tui tui;
    tui.name = "plugin_keybinding_runs_the_command_action";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("\x19"); // Ctrl+Y
    tui.pump(500);
    require(tui.wait_for("Hello, world!", 5000), "the plugin keybinding did not run", tui);
}

// Typing past the right edge must scroll the input at the first clipped
// column. The old layout kept the offset at zero until the cursor had moved a
// whole prompt-width past the edge, so this tail was never painted.
TEST(input_scroll_keeps_tail_visible) {
    Tui tui;
    tui.name = "input_scroll_keeps_tail_visible";
    if (!require(tui.start(fixture().binary, fixture().workspace, "", 24, 80),
                 "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the prompt never became ready", tui))
        return;
    tui.send(std::string(60, 'x') + "ZZZ");
    require(tui.wait_for("ZZZ", 4000), "the input tail stayed clipped off screen", tui);
}

// The dev screen is a real end-to-end user of the foundation: it paints the
// gallery through the terminal adapter, switches glyph mode, repaints in place
// and exits on Esc with the normal exit marker.
// The display settings are the one place the palette, glyph set and motion are
// chosen. Each takes effect immediately (not on restart) and is readable back.
TEST(display_settings_switch_palette_glyphs_and_motion) {
    Tui tui;
    tui.name = "display_settings_switch_palette_glyphs_and_motion";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/set display theme modern\r");
    if (!require(tui.wait_for("theme: Modern", 5000), "the palette did not switch", tui))
        return;
    tui.send("/set display glyphs ascii\r");
    if (!require(tui.wait_for("glyphs: ascii", 5000), "the glyph mode did not switch", tui))
        return;
    tui.send("/set display motion reduced\r");
    if (!require(tui.wait_for("motion: reduced", 5000), "the motion setting did not switch", tui))
        return;

    tui.send("/get display\r");
    if (!require(tui.wait_for("theme: modern", 5000),
                 "the display readout did not report the settings", tui))
        return;

    tui.send("/set display theme monochrome\r");
    if (!require(tui.wait_for("theme: Monochrome", 5000), "the monochrome palette did not apply",
                 tui))
        return;

    // Later scenarios share the fixture's settings file; leave it at defaults.
    tui.send("/set display theme amber\r");
    tui.send("/set display glyphs auto\r");
    tui.send("/set display motion full\r");
    tui.pump(500);
}

// The gallery has to prove every palette and glyph mode, not just draw one.
TEST(gallery_cycles_all_palettes_and_ascii) {
    Tui tui;
    tui.name = "gallery_cycles_all_palettes_and_ascii";
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 24, 80, {"--gallery"}));
    if (!require(tui.wait_for("Amber render gallery", 8000), "the gallery never painted", tui))
        return;
    // The palette labels are painted as cells, so a pty sees them split by
    // cursor moves; the pure gallery test asserts all four render. Here the
    // point is that cycling does not wedge the screen and ASCII still repaints.
    for (int i = 0; i < 4; ++i) {
        tui.send("t");
        tui.pump(200);
    }
    tui.send("a");
    require(tui.wait_for("ASCII mode has no double-width glyphs", 5000), "ASCII mode did not paint",
            tui);
    tui.send("\x1b");
    require(tui.wait_exit(10000), "the gallery did not exit", tui);
}

// NO_COLOR is a promise to the user, not a hint: the app still has to paint a
// usable frame when the terminal cannot be trusted with colour.
TEST(no_color_still_paints_a_usable_frame) {
    setenv("NO_COLOR", "1", 1);
    Tui tui;
    tui.name = "no_color_still_paints_a_usable_frame";
    const bool started = tui.start(fixture().binary, fixture().workspace);
    unsetenv("NO_COLOR");
    ASSERT(started);
    if (!require(wait_ready(tui), "NO_COLOR broke the UI", tui))
        return;
    require(tui.raw.find("\x1b[38;5;") == std::string::npos &&
                tui.raw.find("\x1b[48;5;") == std::string::npos,
            "NO_COLOR still emitted a 256-colour sequence", tui);
    tui.send("/window list\r");
    require(tui.wait_for("windows:", 8000), "NO_COLOR made the prompt unreadable", tui);
}

// A fresh install starts on the welcome mural. A slash command must replace it
// with its transcript output instead of appending to lines the mural never
// paints (the real-tmux "/window list shows nothing" bug).
TEST(welcome_window_shows_slash_command_output) {
    std::error_code ec;
    fs::path fresh = fs::temp_directory_path(ec) / "amber-welcome-XXXXXX";
    std::string tmpl = fresh.string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    ASSERT(mkdtemp(buf.data()) != nullptr);
    fresh = buf.data();

    Tui tui;
    tui.name = "welcome_window_shows_slash_command_output";
    ASSERT(tui.start(fixture().binary, fresh.string()));
    if (!require(tui.wait_for("amber", 10000), "the welcome window did not paint", tui))
        return;
    tui.send("/window list\r");
    require(tui.wait_for("windows:", 8000), "a slash command painted nothing on the welcome window",
            tui);
    fs::remove_all(fresh, ec);
}

TEST(gallery_dev_screen_renders_switches_and_quits) {
    Tui tui;
    tui.name = "gallery_dev_screen_renders_switches_and_quits";
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 24, 80, {"--gallery"}));
    if (!require(tui.wait_for("Amber render gallery", 8000), "the gallery never painted", tui))
        return;
    require(tui.text().find("Frame:") != std::string::npos, "the gallery lost its primitives", tui);
    // The first frame can arrive in pieces under a sanitizer; wait for the
    // footer cell rather than sampling one paint.
    if (!require(tui.wait_for("a: ASCII", 10000), "the footer is missing", tui))
        return;

    // The adapter blits a diff, so the repaint carries only changed cells: the
    // footer prefix "a: " is unchanged and the mode word is what moved.
    tui.raw.clear();
    tui.send("a"); // Unicode -> ASCII
    tui.pump(500);
    require(tui.wait_for("Unicode", 5000), "the glyph mode did not switch", tui);

    tui.send("\x1b");
    require(tui.wait_exit(10000), "the gallery did not exit on Esc", tui);
    require(tui.exit_ready_seen(), "the gallery exited without the exit marker", tui);
}

// The binder's ui.* actions reach the same handlers in the running app:
// Ctrl+W edits the prompt, ESC+m toggles mouse reporting, and a bare ESC on an
// idle prompt toggles scroll mode. None of them may insert their bytes.
TEST(keybinding_actions_edit_and_toggle_the_shell) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    bench::EndpointReply reply;
    reply.content = "EDIT-ACCEPTED";
    bench::ScriptedEndpoint api(std::deque<bench::EndpointReply>{reply});
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base_url() + "\nmodel=pty-test\nstream=0\n"));
    Tui tui;
    tui.name = "keybinding_actions_edit_and_toggle_the_shell";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    // Exercise idle keys before submitting the turn. Cancellation is asynchronous,
    // so an ESC after Ctrl+C can legitimately cancel a still-running turn.
    tui.send("\x1bm"); // ESC+m; the default is off, so this enables reporting
    require(tui.wait_for("mouse: on", 5000), "ESC+m did not toggle mouse reporting", tui);

    tui.send("\x1b"); // bare ESC on an idle prompt
    require(tui.wait_for("scroll mode", 5000), "ESC did not toggle scroll mode", tui);
    tui.send("\x1b");
    tui.pump(500);

    tui.send("one two");
    tui.pump(500);
    tui.send("\x17"); // Ctrl+W
    tui.pump(300);
    // ncurses can reuse cells even on the transcript row. Check what actually
    // left the composer, including the space before the final punctuation.
    tui.send("!\r");
    std::string submitted;
    for (int ms = 0; ms < 8000 && submitted.empty(); ms += 100) {
        tui.pump(100);
        for (const auto& request : api.requests())
            for (const auto& message : request.messages)
                if (message.role == "user")
                    submitted = message.content;
    }
    if (!require(!submitted.empty(), "the edit was not submitted", tui))
        return;
    require(submitted.find("two") == std::string::npos, "Ctrl+W left the deleted word", tui);
    require(submitted == "one !", "unexpected Ctrl+W submission: " + submitted, tui);
}

namespace {
agent::json study_action(const std::vector<std::string>& action,
                         const std::string& id = "board-study") {
    auto cli = fs::path(fixture().binary).parent_path() / "amber-cli";
    auto file = fixture().workspace + "/board-" + id + action.front() + ".json";
    std::vector<std::string> args = {"--research"};
    args.insert(args.end(), action.begin(), action.end());
    args.insert(args.end(), {"--research-id", id, "--json-out", file});
    Tui child;
    child.name = "board-" + action.front();
    if (!child.start(cli.string(), fixture().workspace, "", 0, 0, args) ||
        !child.wait_exit(15000) || child.exit_code != 0)
        return {};
    std::ifstream input(file);
    return agent::json::parse(input, nullptr, false);
}

bool seed_board_study() {
    const auto spec = fixture().workspace + "/board-study.json";
    if (!write_file(spec, R"({"strategy":"empirical","thresholds":[50,105]})"))
        return false;
    auto start = study_action({"start", "--study", spec});
    if (!start.contains("charter_digest"))
        return false;
    if (!study_action({"approve", "--revision", "1", "--digest",
                       start.at("charter_digest").get<std::string>()})
             .contains("ok"))
        return false;
    if (!study_action({"plan", "--study", spec}).contains("ok") ||
        !study_action({"run"}).contains("ok"))
        return false;
    auto review = study_action({"review"});
    if (!review.contains("review"))
        return false;
    return study_action({"step", "--token", review.at("review").at("token").get<std::string>()})
        .contains("ok");
}
} // namespace

TEST(work_board_reopens_research) {
    ASSERT(seed_board_study());
    Tui tui;
    tui.name = "work_board_reopens_research";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("/work");
    tui.pump(300);
    tui.send("\x07");
    if (!require(tui.wait_for("Research", 8000), "research section missing", tui))
        return;
    tui.send("\t\t\t");
    tui.pump(250);
    tui.send("/board-study\r\r");
    if (!require(tui.wait_for("Budget limits", 8000), "study did not open", tui))
        return;
    require(tui.wait_for("Evidence (1)", 5000), "saved evidence missing", tui);
    require(tui.wait_for("tuning", 5000), "tuning result missing", tui);
    tui.send("xr");
    tui.pump(250);
    tui.send("\x1b");
    tui.pump(300);
    tui.send("\x1b");
    tui.pump(300);
    const auto status = study_action({"status"});
    ASSERT_EQ(status.value("state", ""), std::string("active"));
}

namespace {
bool board_confirm(Tui& tui, const std::string& expected, const std::string& result) {
    tui.raw.clear();
    tui.send("v");
    if (!require(tui.wait_for(expected, 6000), "missing review: " + expected, tui))
        return false;
    tui.send("Ga");
    if (!require(tui.wait_for("y confirm", 5000), "missing confirmation", tui))
        return false;
    tui.send("y");
    return require(tui.wait_for(result, 10000), "missing result: " + result, tui);
}
} // namespace

TEST(work_board_approves_and_concludes) {
    const auto spec = fixture().workspace + "/consent.json";
    ASSERT(write_file(
        spec,
        R"({"strategy":"observational","question":"Open?","support":"Open","contradict":"Closed","sources":[{"path":"notice","publisher":"city"},{"path":"report","publisher":"county"}]})"));
    ASSERT(write_file(fixture().workspace + "/notice", "Open\n"));
    ASSERT(write_file(fixture().workspace + "/report", "Update\nOpen\n"));
    ASSERT(study_action({"start", "--study", spec}, "consent").contains("ok"));
    Tui tui;
    tui.name = "work_board_approves_and_concludes";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("/work");
    tui.pump(300);
    tui.send("\x07");
    if (!require(tui.wait_for("Research", 8000), "research section missing", tui))
        return;
    tui.send("/consent\r\r");
    if (!require(tui.wait_for("Budget limits", 8000), "study did not open", tui))
        return;
    if (!board_confirm(tui, "Approve charter", "Charter approved"))
        return;
    ASSERT(study_action({"plan", "--study", spec}, "consent").contains("ok"));
    ASSERT(study_action({"run"}, "consent").contains("ok"));
    tui.send("v");
    if (!require(tui.wait_for("notice", 6000), "source destination missing", tui))
        return;
    tui.send("Gan");
    tui.pump(300);
    auto status = study_action({"status"}, "consent");
    ASSERT(status.at("legs").at(0).at("attempts") == 0);
    if (!board_confirm(tui, "notice", "Read attempted"))
        return;
    if (!board_confirm(tui, "report", "Read attempted"))
        return;
    if (!board_confirm(tui, "Conclude this study", "Study concluded"))
        return;
    tui.send("\x1b");
    tui.pump(300);
    tui.send("\x1b");
    tui.pump(300);
    ASSERT(study_action({"inspect"}, "consent").at("terminal") == true);
}

// The resource viewer is a real window, not a modal: it attaches to a live
// task, detaches without cancelling it, and /tasks cancel still works.// The resource viewer is a
// real window, not a modal: it attaches to a live task, detaches without cancelling it, and /tasks
// cancel still works. The /job spelling reaches the same namespace through the visible alias.
TEST(work_board_resource_viewer_round_trip) {
    Tui tui;
    tui.name = "work_board_resource_viewer_round_trip";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    const auto run = [&tui](const std::string& line) {
        tui.send(line);
        tui.pump(300);
        tui.send("\x07");
        tui.pump(300);
    };
    // This journey opens and closes the viewer itself, so automatic attachment
    // must not add a second tab for the same task underneath it.
    run("/set work auto_attach off");
    if (!require(tui.wait_for("work.auto_attach: off", 8000), "auto attach was not turned off",
                 tui))
        return;
    const auto task_id = [&tui]() {
        // A resumed session keeps earlier journeys' scrollback on screen; the
        // task this journey started is the newest one.
        const std::string text = tui.text();
        const std::size_t at = text.rfind("started task ");
        if (at == std::string::npos)
            return std::string();
        const std::size_t begin = at + 13;
        const std::size_t end = text.find_first_of(": \n", begin);
        return text.substr(begin, end - begin);
    };

    run("/window new noworkdir");
    tui.pump(500);

    // Empty and malformed forms have explicit, non-crashing answers.
    run("/tasks list");
    require(tui.wait_for("no background tasks", 8000), "empty task list was not reported", tui);
    run("/tasks bogus");
    require(tui.wait_for("usage: /tasks", 8000), "bare /tasks has no usage", tui);
    run("/tasks show");
    require(tui.wait_for("usage: /tasks show", 8000), "show usage missing", tui);
    run("/tasks output");
    require(tui.wait_for("usage: /tasks output", 8000), "output usage missing", tui);
    run("/tasks cancel");
    require(tui.wait_for("usage: /tasks cancel", 8000), "cancel usage missing", tui);
    run("/tasks wait");
    require(tui.wait_for("usage: /tasks wait", 8000), "wait usage missing", tui);
    run("/tasks start");
    require(tui.wait_for("usage: /tasks start", 8000), "start usage missing", tui);

    run("/tasks start sleep 120");
    if (!require(tui.wait_for("started task ", 10000), "the background task did not start", tui))
        return;
    const std::string id = task_id();
    if (!require(!id.empty() && id.rfind("task_", 0) == 0, "the task id was not shown", tui))
        return;

    // The old spelling is a visible alias over the same inventory.
    run("/job list");
    require(tui.wait_for("sleep 120", 8000), "/job list did not reach /tasks", tui);
    run("/tasks show " + id);
    require(tui.wait_for("state: running", 8000), "/tasks show did not print the record", tui);
    run("/tasks wait " + id);
    require(tui.wait_for("waiting for task", 8000), "/tasks wait did not register", tui);
    for (const char* missing : {"/tasks show task_missing", "/tasks output task_missing",
                                "/tasks cancel task_missing", "/tasks wait task_missing"}) {
        run(missing);
        require(tui.wait_for("no such task: task_missing", 8000), "missing task was not named",
                tui);
    }

    run("/tasks output " + id);
    if (!require(tui.wait_for("id: " + id, 10000), "the task viewer did not open", tui))
        return;
    require(tui.text().find("sleep 120") != std::string::npos, "the viewer has no task label", tui);

    run("/window detach");
    tui.pump(500);

    // Esc leaves the task running; the second confirmation accepts.
    run("/tasks cancel " + id);
    if (!require(tui.wait_for("Cancel task", 10000), "the cancel confirmation did not open", tui))
        return;
    tui.send("\x1b");
    tui.pump(500);
    run("/tasks cancel " + id);
    if (!require(tui.wait_for("Cancel task", 10000), "the second cancel did not confirm", tui))
        return;
    tui.send("\t"); // select Yes
    tui.pump(200);
    tui.send("\r");
    tui.pump(500);
    if (!require(tui.wait_for("cancel requested", 10000), "the task was not cancelled", tui))
        return;
    require(tui.wait_for("state: cancelled", 10000), "the watched task never reported terminal",
            tui);

    run("/tasks cancel " + id);
    require(tui.wait_for("already cancelled", 8000), "a terminal cancel was not an error", tui);
    run("/tasks wait " + id);
    require(tui.wait_for("state: cancelled", 8000), "wait on a terminal task did not show it", tui);

    run("/window attach task task_missing");
    require(tui.wait_for("no longer available", 8000), "missing task viewer did not report", tui);
    run("/window detach");
    tui.pump(500);

    run("/work");
    require(tui.wait_for("Tasks", 8000), "the Work board did not open", tui);
    tui.send("\x1b"); // close the board
    tui.pump(500);
}

// /usage is a first-class command: show reports the (empty) tree, reset zeroes
// it explicitly and says so.
TEST(usage_show_and_reset_are_reachable) {
    Tui tui;
    tui.name = "usage_show_and_reset_are_reachable";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    const auto run = [&tui](const std::string& line) {
        tui.send(line);
        tui.pump(300);
        tui.send("\x07");
        tui.pump(300);
    };

    run("/usage show");
    if (!require(tui.wait_for("usage - session tree", 10000), "no usage report", tui))
        return;
    require(tui.text().find("not measured") != std::string::npos,
            "an empty ledger should read unmeasured", tui);

    run("/usage reset");
    require(tui.wait_for("session tree reset", 10000), "reset did not report", tui);
}

// The turn trigger, history, diff and undo against the real TUI and the real
// write tool. The fixture workspace is not a git checkout, so this also
// exercises the shadow repository end to end.
TEST(checkpoint_turn_history_diff_and_undo_round_trip) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"));
    const std::string file = fixture().workspace + "/checkpoint-e2e.txt";
    ASSERT(write_file(file, "one\n"));

    Tui tui;
    tui.name = "checkpoint_turn_history_diff_and_undo_round_trip";
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    const auto run = [&tui](const std::string& line) {
        tui.send(line);
        tui.pump(300);
        tui.send("\x07");
        tui.pump(300);
    };

    tui.send("checkpoint probe\r");
    if (!require(tui.wait_for("CHECKPOINT-DONE", 60000), "the checkpoint turn did not finish", tui))
        return;
    // The session may resume earlier turns, so the number is not the point: a
    // checkpoint reported for this turn is.
    if (!require(tui.wait_for("checkpoint: turn ", 10000), "the turn did not report its checkpoint",
                 tui))
        return;
    ASSERT_EQ(read_text_file(file), std::string("two\n"));

    run("/session history");
    if (!require(tui.wait_for("checkpoints (newest first", 10000), "history did not open", tui))
        return;
    require(tui.text().find("turn 1") != std::string::npos, "history omitted the turn", tui);

    run("/session diff");
    if (!require(tui.wait_for("checkpoint diff latest:", 10000), "diff did not open", tui))
        return;
    require(tui.text().find("+two") != std::string::npos, "diff omitted the turn change", tui);

    run("/session undo");
    if (!require(tui.wait_for("Undo checkpoint", 5000), "undo confirmation did not open", tui))
        return;
    tui.send("y");
    if (!require(tui.wait_for("checkpoint undo: restored", 15000), "undo did not finish", tui))
        return;
    ASSERT_EQ(read_text_file(file), std::string("one\n"));
    std::filesystem::remove(file);
}

// A project session is a real window with its own project root, not a path
// override on the current one.
TEST(project_open_creates_a_scoped_session) {
    Tui tui;
    tui.name = "project_open_creates_a_scoped_session";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    const std::filesystem::path project =
        std::filesystem::temp_directory_path() /
        ("amber_project_pty_" + std::to_string(static_cast<long>(::getpid())));
    std::filesystem::create_directories(project);
    const auto run = [&tui](const std::string& line) {
        tui.send(line);
        tui.pump(300);
        tui.send("\x07");
        tui.pump(300);
    };

    run("/project open " + project.string());
    if (!require(tui.wait_for("project opened", 10000), "project open failed", tui))
        return;
    run("/project show");
    if (!require(tui.wait_for(project.string(), 8000), "project show omitted the root", tui))
        return;
    run("/project list");
    require(tui.wait_for("Open projects", 8000), "project list did not open", tui);
    run("/project close");
    tui.pump(500);
    ASSERT(std::filesystem::exists(project));
    std::filesystem::remove_all(project);
}

// ── /get provider list probes each provider when it is asked ──
//
// The list used to read a cached verdict and print [ ] for anything unverified,
// which is indistinguishable from "not configured" -- every configured provider
// read empty once the verdict aged out. Each row is now printed at once and
// settled by a live GET /models, so a provider that cannot be reached says so.

TEST(get_provider_list_settles_each_row_from_a_live_probe) {
    Tui tui;
    tui.name = "get_provider_list_settles_each_row_from_a_live_probe";
    // Tall enough that every provider row stays on screen beside the restored
    // transcript, so the assertions below do not depend on scroll position.
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 40, 120));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    // The bare readout names the wire protocol and the cache state: the two
    // things "caching is broken" is otherwise indistinguishable between.
    const size_t mark = tui.raw.size();
    tui.send("/get provider\r");
    if (!require(wait_since(tui, mark, "flavor: openai", 10000),
                 "/get provider did not name the protocol", tui))
        return;
    if (!require(wait_since(tui, mark, "prompt cache:", 5000),
                 "/get provider did not report the cache", tui))
        return;

    const size_t list_mark = tui.raw.size();
    tui.send("/get provider list\r");
    // The fixture's two configured providers point at a closed port: each probe
    // gets no answer, and its row must settle to that rather than claim [ ].
    // Wait for BOTH rows, scoped to this command: one row's "no answer" only
    // proves one probe finished and leaves the other in flight at teardown.
    for (const char* settled : {"beta (no answer)", "alpha (no answer)"}) {
        if (!require(wait_since(tui, list_mark, settled, 10000),
                     std::string("provider row did not settle: ") + settled, tui))
            return;
    }
    if (!require(wait_since(tui, list_mark, "openrouter (no API key)", 10000),
                 "an unkeyed preset does not say what is missing", tui))
        return;
}

// ── configuring anthropic keeps its protocol ──
//
// The provider editor has no protocol field, and every save rebuilt the
// definition from the form: configuring anthropic wrote a file with no
// flavor=anthropic line, and the reloaded provider then spoke the openai
// baseline -- {api_base}/models with a Bearer header instead of
// {api_base}/v1/models with x-api-key, so its model list was always empty.

TEST(configuring_anthropic_keeps_its_protocol) {
    Tui tui;
    tui.name = "configuring_anthropic_keeps_its_protocol";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/provider anthropic\r");
    if (!require(tui.wait_for("Configure: anthropic", 10000), "the provider editor did not open",
                 tui))
        return;

    // The Server URL field is focused first and holds the preset's endpoint
    // ("https://api.anthropic.com", 25 characters). Clear it EXACTLY: one
    // backspace past the start of a field moves the focus to the next one, so an
    // over-long burst would type the URL into the key field instead. The closed
    // port keeps the switch's catalogue fetch off the real API.
    tui.send(std::string(25, '\b'));
    tui.send("http://127.0.0.1:9/v1");
    tui.pump(300);
    tui.send("\t"); // Server URL -> API Key
    tui.pump(300);
    tui.send("sk-ant-pty-test");
    tui.pump(300);
    tui.send("\r"); // Enter from a field confirms, as the footer says
    if (!require(tui.wait_for("provider switched to anthropic", 10000),
                 "the switch never completed", tui))
        return;

    std::ifstream f(fixture().workspace + "/xdg/amber/providers/anthropic.conf");
    const std::string saved((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    // A failure here means the clear above missed: the preset's endpoint length
    // changed, so adjust the burst (and this test still has to assert the
    // protocol below).
    require(saved.find("api_base=http://127.0.0.1:9/v1") != std::string::npos,
            "the endpoint the user typed did not reach the file", tui);
    require(saved.find("flavor=anthropic") != std::string::npos,
            "the saved provider lost its protocol", tui);

    // Leave the shared fixture as it was found: the tests after this one read
    // the same provider directory and global config.
    std::error_code ec;
    fs::remove(fixture().workspace + "/xdg/amber/providers/anthropic.conf", ec);
    fs::remove(fixture().workspace + "/xdg/amber/config", ec);
}

// ── a new provider's form never starts with the active provider's key ──
//
// /provider gemini opened its editor pre-filled with the ACTIVE provider's
// token, and OK wrote it into gemini.conf. The form is where a credential is
// entered, so it starts from the definition being edited.
TEST(provider_form_never_seeds_another_providers_key) {
    Tui tui;
    tui.name = "provider_form_never_seeds_another_providers_key";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    // Make a provider with a distinctive key the active one.
    tui.send("/provider beta\r");
    if (!require(tui.wait_for("provider switched to beta", 10000), "beta did not become active",
                 tui))
        return;

    const size_t mark = tui.raw.size();
    tui.send("/provider gemini\r");
    if (!require(tui.wait_for("Configure: gemini", 10000), "the gemini form did not open", tui))
        return;
    // The form paints its fields, so "the key is absent" is not a blank screen:
    // the preset's endpoint is on screen, and the active key is not.
    require(text_since(tui, mark).find("generativelanguage.googleapis.com") != std::string::npos,
            "the provider form did not paint the definition it edits", tui);
    require(text_since(tui, mark).find("sk-test") == std::string::npos,
            "the new provider's form was seeded with the active provider's key", tui);

    tui.send("\x1b");
    tui.pump(400);
    std::error_code ec;
    fs::remove(fixture().workspace + "/xdg/amber/config", ec);
}

// ── a rejected key keeps the form open and writes nothing ──
//
// A bad key used to be saved and the failure surfaced later as "no answer".
// The form checks the credential before OK returns; a REJECTED key reopens the
// form with the reason, and Esc leaves the file untouched.
TEST(provider_form_rejects_a_key_the_endpoint_refuses) {
    Tui tui;
    tui.name = "provider_form_rejects_a_key_the_endpoint_refuses";
    FakeModelsEndpoint endpoint;
    ASSERT(endpoint.start());
    endpoint.reject_gemini_key();
    const std::string conf = fixture().workspace + "/xdg/amber/providers/gemini.conf";
    if (!require(write_file(conf, "provider=gemini\napi_base=" + endpoint.base() +
                                      "\nflavor=gemini\nrequires_key=1\n"
                                      "default_model=gemini-2.5-pro\n"),
                 "could not seed the gemini provider", tui))
        return;

    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    const size_t mark = tui.raw.size();
    tui.send("/provider gemini\r");
    if (!require(tui.wait_for("Configure: gemini", 10000), "the gemini form did not open", tui))
        return;
    tui.send("\t"); // Server URL -> API Key
    tui.pump(300);
    tui.send("AQ.bad-key");
    tui.pump(300);
    tui.send("\r"); // confirms: the form checks the key before saving
    if (!require(tui.wait_for("Rejected:", 15000),
                 "a refused key closed the form instead of explaining itself", tui))
        return;

    require(text_since(tui, mark).find("provider switched to gemini") == std::string::npos,
            "a rejected key still switched the provider", tui);
    tui.send("\x1b");
    tui.pump(400);
    std::ifstream f(conf);
    const std::string saved((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    require(saved.find("AQ.bad-key") == std::string::npos,
            "the rejected key reached the provider file", tui);
    require(saved.find("api_key=") == std::string::npos,
            "the rejected key was saved under another spelling", tui);

    std::error_code ec;
    fs::remove(conf, ec);
    fs::remove(fixture().workspace + "/xdg/amber/config", ec);
}

// ── provider management is a command surface, not a modal-only secret ──
//
// /provider edit is the documented CRUD verb, but it was never in the tree.
// The only edit path was /settings provider -> picker -> "Activate & edit",
// and the picker's verbs were a hardcoded C++ list. The drawer could not
// advertise them, so the path worked only if you already knew it. These tests
// pin the advertised surface and the edit semantics.

TEST(provider_drawer_advertises_add_and_edit) {
    Tui tui;
    tui.name = "provider_drawer_advertises_add_and_edit";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/provider ");
    if (!require(tui.wait_for("Add a provider endpoint", 10000),
                 "the /provider drawer does not advertise add", tui))
        return;
    require(tui.wait_for("Edit a provider's endpoint", 10000),
            "the /provider drawer does not advertise edit", tui);
    tui.send("\x1b");
    tui.pump(300);
}

TEST(provider_add_creates_and_activates) {
    Tui tui;
    tui.name = "provider_add_creates_and_activates";
    FakeModelsEndpoint endpoint;
    ASSERT(endpoint.start());
    const std::string url = endpoint.base() + "/v1";
    const std::string conf = fixture().workspace + "/xdg/amber/providers/added.conf";
    ScopedFile restore_conf(conf);
    ScopedFile restore_global(fixture().workspace + "/xdg/amber/config");
    ScopedFile restore_settings(agent::Workspace::settings_path());

    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/provider add added\r");
    if (!require(tui.wait_for("Add: added", 10000), "the add form did not open", tui))
        return;
    tui.send(url);
    tui.send("\t"); // Server URL -> API Key
    tui.send("sk-test");
    tui.send("\t"); // API Key -> Model
    tui.send("added-model");
    tui.pump(300);
    tui.send("\r");
    if (!require(tui.wait_for("provider 'added' added and activated", 15000),
                 "the add never completed", tui))
        return;

    const std::string saved = read_text_file(conf);
    require(saved.find(url) != std::string::npos, "the new endpoint did not reach the file", tui);
    require(saved.find("added-model") != std::string::npos,
            "the new model did not reach the provider file", tui);

    tui.send("/provider add added\r");
    require(tui.wait_for("already exists", 10000),
            "adding an existing provider did not point at edit", tui);
    tui.send("/provider edit missing\r");
    require(tui.wait_for("unknown provider: missing", 10000),
            "editing an unknown provider did not report it", tui);
}

TEST(provider_edit_moves_the_active_endpoint) {
    Tui tui;
    tui.name = "provider_edit_moves_the_active_endpoint";
    FakeModelsEndpoint old_endpoint;
    FakeModelsEndpoint new_endpoint;
    ASSERT(old_endpoint.start());
    ASSERT(new_endpoint.start());
    const std::string old_url = old_endpoint.base() + "/v1";
    const std::string new_url = new_endpoint.base() + "/v1";
    const std::string conf = fixture().workspace + "/xdg/amber/providers/custom.conf";
    ScopedFile restore_global(fixture().workspace + "/xdg/amber/config");
    ScopedFile restore_conf(conf);
    if (!require(write_file(conf, "provider=custom\napi_base=" + old_url +
                                      "\napi_key=sk-test\ndefault_model=teacher-q8\n"
                                      "requires_key=1\nflavor=openai\n"),
                 "could not seed the custom provider", tui))
        return;
    if (!require(write_file(fixture().workspace + "/xdg/amber/config",
                            "provider=custom\napi_base=" + old_url +
                                "\napi_key=sk-test\nmodel=teacher-q8\n"),
                 "could not seed the global config", tui))
        return;
    ScopedFile restore_settings(agent::Workspace::settings_path());
    if (!require(write_file(agent::Workspace::settings_path(),
                            "api_base=" + old_url + "\nmodel=teacher-q8\n"),
                 "could not seed the project settings", tui))
        return;

    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/provider edit custom\r");
    if (!require(tui.wait_for("Edit: custom", 10000), "the provider edit form did not open", tui))
        return;
    tui.send(std::string(old_url.size(), '\b'));
    tui.send(new_url);
    tui.pump(300);
    tui.send("\r");
    if (!require(tui.wait_for("provider 'custom' updated", 15000), "the edit never completed", tui))
        return;

    const std::string saved = read_text_file(conf);
    require(saved.find(new_url) != std::string::npos,
            "the edited endpoint did not reach the provider file", tui);
    require(saved.find(old_url) == std::string::npos,
            "the old endpoint is still in the provider file", tui);
    const std::string global = read_text_file(fixture().workspace + "/xdg/amber/config");
    require(global.find(new_url) != std::string::npos,
            "the edited endpoint did not reach the global config", tui);
    require(global.find(old_url) == std::string::npos,
            "the old endpoint is still in the global config", tui);

    tui.send("/get provider\r");
    // Wait for the readout itself: the bare URL also matches the typed echo and
    // the "updated" line, so checking the exact sentence is the assertion.
    if (!require(tui.wait_for("provider: custom (" + new_url + ")", 10000),
                 "the /get provider readout still shows the old connection", tui))
        return;
}

TEST(provider_edit_clears_the_active_key_everywhere) {
    Tui tui;
    tui.name = "provider_edit_clears_the_active_key_everywhere";
    FakeModelsEndpoint endpoint;
    ASSERT(endpoint.start());
    const std::string url = endpoint.base() + "/v1";
    const std::string key = "sk-clear-me";
    const std::string conf = fixture().workspace + "/xdg/amber/providers/custom.conf";
    ScopedFile restore_global(fixture().workspace + "/xdg/amber/config");
    ScopedFile restore_conf(conf);
    if (!require(
            write_file(conf, "provider=custom\napi_base=" + url + "\napi_key=" + key +
                                 "\ndefault_model=teacher-q8\nrequires_key=1\nflavor=openai\n"),
            "could not seed the custom provider", tui))
        return;
    if (!require(write_file(fixture().workspace + "/xdg/amber/config",
                            "provider=custom\napi_base=" + url + "\napi_key=" + key +
                                "\nmodel=teacher-q8\n"),
                 "could not seed the global config", tui))
        return;
    ScopedFile restore_settings(agent::Workspace::settings_path());
    if (!require(write_file(agent::Workspace::settings_path(),
                            "api_base=" + url + "\nmodel=teacher-q8\n"),
                 "could not seed the project settings", tui))
        return;

    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/provider edit custom\r");
    if (!require(tui.wait_for("Edit: custom", 10000), "the provider edit form did not open", tui))
        return;
    tui.send("\t"); // Server URL -> API Key
    tui.pump(300);
    tui.send(std::string(key.size(), '\b'));
    tui.pump(300);
    tui.send("\r");
    if (!require(tui.wait_for("provider 'custom' updated", 15000), "the edit never completed", tui))
        return;

    const std::string saved = read_text_file(conf);
    require(saved.find("api_key=" + key) == std::string::npos,
            "the cleared key is still in the provider file", tui);
    const std::string global = read_text_file(fixture().workspace + "/xdg/amber/config");
    require(global.find("api_key=" + key) == std::string::npos,
            "the cleared key is still in the global config", tui);
}

// Pasting a replacement key into a form seeded with the current one used to
// append to the seed. The provider file then held two keys joined by spaces,
// the gateway rejected the concatenation, and the key prompt came straight
// back with the same unusable value. The unit test pins FormState; this drives
// the real editor, bracketed paste and persistence through the TUI.
TEST(provider_edit_pasted_key_replaces_the_seeded_key) {
    Tui tui;
    tui.name = "provider_edit_pasted_key_replaces_the_seeded_key";
    FakeModelsEndpoint endpoint;
    ASSERT(endpoint.start());
    const std::string url = endpoint.base() + "/v1";
    const std::string old_key = "sk-old-key";
    const std::string new_key = "sk-new-key";
    const std::string conf = fixture().workspace + "/xdg/amber/providers/custom.conf";
    ScopedFile restore_global(fixture().workspace + "/xdg/amber/config");
    ScopedFile restore_conf(conf);
    if (!require(write_file(conf, "provider=custom\napi_base=" + url + "\napi_key=" + old_key +
                                      "\ndefault_model=teacher-q8\nrequires_key=1\n"
                                      "flavor=openai\n"),
                 "could not seed the custom provider", tui))
        return;
    if (!require(write_file(fixture().workspace + "/xdg/amber/config",
                            "provider=custom\napi_base=" + url + "\napi_key=" + old_key +
                                "\nmodel=teacher-q8\n"),
                 "could not seed the global config", tui))
        return;
    ScopedFile restore_settings(agent::Workspace::settings_path());
    if (!require(write_file(agent::Workspace::settings_path(),
                            "api_base=" + url + "\nmodel=teacher-q8\n"),
                 "could not seed the project settings", tui))
        return;

    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/provider edit custom\r");
    if (!require(tui.wait_for("Edit: custom", 10000), "the provider edit form did not open", tui))
        return;
    tui.send("\t"); // Server URL -> API Key
    tui.pump(300);
    if (!require(tui.wait_for(old_key, 5000), "the seeded key is not in the form", tui))
        return;

    tui.send("\x1b[200~" + new_key + "\x1b[201~");
    tui.pump(600);
    // The pty paints a diff: the shared "sk-" prefix is not rewritten when the
    // seed is replaced, so the suffix is what proves the new value landed.
    require(tui.wait_for("new-key", 5000), "the pasted replacement key never appeared in the form",
            tui);

    tui.send("\r");
    if (!require(tui.wait_for("provider 'custom' updated", 15000), "the edit never completed", tui))
        return;
    const std::string saved = read_text_file(conf);
    require(saved.find("api_key=" + new_key) != std::string::npos,
            "the replacement key did not reach the provider file", tui);
    require(saved.find(old_key) == std::string::npos, "the old key is still in the provider file",
            tui);
    const std::string global = read_text_file(fixture().workspace + "/xdg/amber/config");
    require(global.find("api_key=" + new_key) != std::string::npos,
            "the replacement key did not reach the global config", tui);
    require(global.find(old_key) == std::string::npos, "the old key is still in the global config",
            tui);
}

TEST(provider_edit_does_not_switch_an_inactive_provider) {
    Tui tui;
    tui.name = "provider_edit_does_not_switch_an_inactive_provider";
    FakeModelsEndpoint active_endpoint;
    FakeModelsEndpoint edited_endpoint;
    ASSERT(active_endpoint.start());
    ASSERT(edited_endpoint.start());
    const std::string active_url = active_endpoint.base() + "/v1";
    const std::string edited_old = edited_endpoint.base() + "/v1";
    const std::string edited_new = edited_endpoint.base() + "/alt/v1";
    const std::string active_conf = fixture().workspace + "/xdg/amber/providers/custom.conf";
    const std::string edited_conf = fixture().workspace + "/xdg/amber/providers/inactive.conf";
    ScopedFile restore_global(fixture().workspace + "/xdg/amber/config");
    ScopedFile restore_active(active_conf);
    ScopedFile restore_edited(edited_conf);
    if (!require(write_file(active_conf, "provider=custom\napi_base=" + active_url +
                                             "\napi_key=sk-test\ndefault_model=teacher-q8\n"
                                             "requires_key=1\nflavor=openai\n"),
                 "could not seed the active provider", tui))
        return;
    if (!require(write_file(edited_conf, "provider=inactive\napi_base=" + edited_old +
                                             "\napi_key=sk-test\ndefault_model=teacher-q8\n"
                                             "requires_key=1\nflavor=openai\n"),
                 "could not seed the inactive provider", tui))
        return;
    if (!require(write_file(fixture().workspace + "/xdg/amber/config",
                            "provider=custom\napi_base=" + active_url +
                                "\napi_key=sk-test\nmodel=teacher-q8\n"),
                 "could not seed the global config", tui))
        return;
    ScopedFile restore_settings(agent::Workspace::settings_path());
    if (!require(write_file(agent::Workspace::settings_path(),
                            "api_base=" + active_url + "\nmodel=teacher-q8\n"),
                 "could not seed the project settings", tui))
        return;

    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/provider edit inactive\r");
    if (!require(tui.wait_for("Edit: inactive", 10000), "the provider edit form did not open", tui))
        return;
    tui.send(std::string(edited_old.size(), '\b'));
    tui.send(edited_new);
    tui.pump(300);
    tui.send("\r");
    if (!require(tui.wait_for("provider 'inactive' saved", 15000), "the edit never completed", tui))
        return;

    const std::string saved = read_text_file(edited_conf);
    require(saved.find(edited_new) != std::string::npos,
            "the inactive provider file was not updated", tui);
    const size_t mark = tui.raw.size();
    tui.send("/get provider\r");
    require(tui.wait_for("provider: custom (" + active_url + ")", 10000),
            "editing an inactive provider switched the session", tui);
    require(text_since(tui, mark).find("provider: inactive") == std::string::npos,
            "the inactive provider became active", tui);
}

TEST(provider_delete_asks_before_removing) {
    Tui tui;
    tui.name = "provider_delete_asks_before_removing";
    const std::string conf = fixture().workspace + "/xdg/amber/providers/temp.conf";
    const std::string active_conf = fixture().workspace + "/xdg/amber/providers/custom.conf";
    const std::string url = "http://127.0.0.1:9/v1";
    ScopedFile restore_conf(conf);
    ScopedFile restore_active(active_conf);
    ScopedFile restore_global(fixture().workspace + "/xdg/amber/config");
    ScopedFile restore_settings(agent::Workspace::settings_path());
    if (!require(write_file(conf, "provider=temp\napi_base=" + url +
                                      "\napi_key=sk-test\ndefault_model=teacher-q8\n"
                                      "requires_key=1\nflavor=openai\n"),
                 "could not seed the temporary provider", tui))
        return;
    if (!require(write_file(active_conf, "provider=custom\napi_base=" + url +
                                             "\napi_key=sk-test\ndefault_model=teacher-q8\n"
                                             "requires_key=1\nflavor=openai\n"),
                 "could not seed the active provider", tui))
        return;
    if (!require(write_file(fixture().workspace + "/xdg/amber/config",
                            "provider=custom\napi_base=" + url +
                                "\napi_key=sk-test\nmodel=teacher-q8\n"),
                 "could not seed the global config", tui))
        return;
    if (!require(write_file(agent::Workspace::settings_path(),
                            "api_base=" + url + "\nmodel=teacher-q8\n"),
                 "could not seed the project settings", tui))
        return;

    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/provider delete custom\r");
    if (!require(tui.wait_for("is active", 10000), "deleting the active provider was not refused",
                 tui))
        return;
    require(fs::exists(active_conf), "the active provider file was removed", tui);

    tui.send("/provider delete temp\r");
    if (!require(tui.wait_for("Delete Provider", 10000),
                 "the delete command did not ask for confirmation", tui))
        return;
    tui.send("n");
    tui.pump(300);
    require(fs::exists(conf), "a declined delete removed the provider", tui);
}

// /settings used to be a dead leaf: no children, so Tab had nothing to
// traverse, and Enter opened a provider-only modal. The namespace now lists
// the same groups as /set, and the provider picker is one child.
TEST(settings_lists_the_groups_and_opens_the_provider_picker) {
    Tui tui;
    tui.name = "settings_lists_the_groups_and_opens_the_provider_picker";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/settings ");
    if (!require(tui.wait_for("Permission and approval settings", 10000),
                 "the settings drawer has no groups", tui))
        return;
    if (!require(tui.wait_for("Open the provider picker", 10000),
                 "the settings drawer does not advertise the provider picker", tui))
        return;

    tui.send("policy");
    tui.pump(400);
    tui.send("\r");
    if (!require(tui.wait_for("policy mode:", 10000), "a settings group printed no readout", tui))
        return;

    tui.send("/settings ");
    tui.pump(300);
    tui.send("provider");
    tui.pump(400);
    tui.send("\r");
    if (!require(tui.wait_for("Providers (", 10000), "/settings provider did not open the picker",
                 tui))
        return;
    tui.send("\x1b");
    tui.pump(300);
}

TEST(settings_bare_prints_the_group_overview) {
    Tui tui;
    tui.name = "settings_bare_prints_the_group_overview";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/settings\r");
    if (!require(tui.wait_for("settings groups", 10000),
                 "the bare /settings did not print the group overview", tui))
        return;
    require(tui.wait_for("Manage API providers", 10000), "the overview omitted the provider group",
            tui);
}

// ── activating a provider from /settings switches the whole session ──
//
// The settings picker used to update the session config by hand:
// provider_name, api_base, api_key, model -- never the protocol. The session
// kept speaking the PREVIOUS provider's dialect, so /get model list requested
// {api_base}/models (openai) from an Anthropic endpoint and got a 404, while
// the file on disk and /get provider list both looked correct. The picker now
// dispatches the documented /provider activate action, and a fake endpoint
// records the path, because "which URL did it request" is the whole question.
TEST(settings_activation_switches_the_session_to_the_providers_protocol) {
    Tui tui;
    tui.name = "settings_activation_switches_the_session_to_the_providers_protocol";
    FakeModelsEndpoint endpoint;
    ASSERT(endpoint.start());
    const std::string conf = fixture().workspace + "/xdg/amber/providers/anthropic.conf";
    if (!require(write_file(conf, "provider=anthropic\napi_base=" + endpoint.base() +
                                      "\nflavor=anthropic\napi_key=sk-ant-pty\n"
                                      "default_model=claude-pty-1\nrequires_key=1\n"),
                 "could not seed the anthropic provider", tui))
        return;

    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/settings provider\r");
    if (!require(tui.wait_for("Providers (", 10000), "the settings screen did not open", tui))
        return;
    tui.send("/anthropic"); // filter the provider list down to the one row
    tui.pump(400);
    tui.send("\r"); // select the provider -> its actions menu
    tui.pump(800);
    tui.send("\r"); // the first documented verb is "Switch to this provider"
    if (!require(tui.wait_for("provider switched to anthropic", 10000),
                 "the activation never completed", tui))
        return;

    // The session must speak the activated provider's protocol: its catalogue
    // fetch goes to /v1/models. Before the fix it kept the previous flavor and
    // requested /models, which the endpoint answers with a 404 -- the exact
    // shape of "no models for anthropic".
    bool right_path = false;
    for (int waited = 0; waited < 10000 && !right_path; waited += kPumpMs) {
        tui.pump(kPumpMs);
        right_path = endpoint.saw("/v1/models");
    }
    require(right_path,
            ("the session kept the previous protocol; requested " + endpoint.last_path()).c_str(),
            tui);
    require(!endpoint.saw("/models"),
            "the openai baseline URL was requested from an anthropic endpoint", tui);

    // And the listing reaches the user: /get model list prints the fake model.
    tui.send("/get model list\r");
    require(tui.wait_for("claude-pty-1", 10000), "the provider's model list never appeared", tui);

    // Leave the shared fixture as it was found.
    std::error_code ec;
    fs::remove(conf, ec);
    fs::remove(fixture().workspace + "/xdg/amber/config", ec);
}

// ── picking a keyless provider's model opens the key form ──
//
// The drawer lists every configured provider's cached catalogue, so a row can
// belong to a provider that has an endpoint and no key. Selecting such a row
// used to print a warning and stop -- the user had to know to go and type
// /provider <name> themselves. It now lands the same way /provider does: the
// key form opens, and cancelling leaves the session untouched.
TEST(picking_a_keyless_providers_model_opens_the_key_form) {
    Tui tui;
    tui.name = "picking_a_keyless_providers_model_opens_the_key_form";
    const std::string conf = fixture().workspace + "/xdg/amber/providers/delta.conf";
    if (!require(write_file(conf, "provider=delta\napi_base=http://127.0.0.1:9/delta/v1\n"
                                  "default_model=delta-model\nrequires_key=1\n"),
                 "could not seed the keyless provider", tui))
        return;
    agent::Config cfg;
    cfg.provider_name = "delta";
    cfg.api_base = "http://127.0.0.1:9/delta/v1";
    cfg.flavor = "openai";
    agent::model_catalog_write(cfg, R"({"data":[{"id":"delta-model","context_length":8000}]})");

    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(open_set_model(tui), "the drawer has no rows", tui))
        return;

    tui.send("delta");
    tui.pump(500);
    tui.send("\r");
    tui.pump(400);
    tui.send("\r");
    require(tui.wait_for("Configure: delta", 10000),
            "selecting a keyless provider's model did not offer the key form", tui);

    // Leave the fixture as it was found (the seeded cache is inert without the
    // provider file, so only the file needs removing).
    tui.send("\x1b");
    tui.pump(400);
    std::error_code ec;
    fs::remove(conf, ec);
}

// ── /get model list says WHY it is empty ──
//
// The user-facing half of the 404: the command used to print "refresh running
// in background" and never mention that the fetch had already failed, so a
// wrong URL or the wrong protocol read as "this provider has no models". The
// reason now names the endpoint asked and what came back.
TEST(pinned_context_reports_the_listing_mismatch) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    api.advertise_deepseek_window();
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() +
                          "/v1\nmodel=deepseek-flash\ncontext_size=256000\nstream=0\n"));

    Tui tui;
    tui.name = "pinned_context_reports_the_listing_mismatch";
    // The readout carries both windows; give it enough columns to paint.
    if (!require(tui.start(fixture().binary, fixture().workspace, "", 24, 140),
                 "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(tui.wait_for("context: pinned 256000, model advertises 1048576", 60000),
                 "the pin/listing mismatch was not reported", tui))
        return;
    if (!require(tui.wait_for("/260k", 10000), "the effective context gauge is missing", tui))
        return;
    require(tui.text().find("(server 1m)") == std::string::npos,
            "the gauge repeats diagnostic metadata", tui);

    const auto run = [&tui](const std::string& line) {
        tui.send(line);
        tui.pump(300);
        tui.send("\x07");
        tui.pump(300);
    };
    run("/get model context");
    if (!require(tui.wait_for("context: pinned 256000", 10000), "the context readout did not open",
                 tui))
        return;
    require(tui.text().find("model advertises 1048576") != std::string::npos,
            "the context readout hid the advertised window", tui);
}

// The server's loaded window is a ceiling. A pin above it is capped, not
// displayed as a budget the model cannot honour: inkling-2-mini advertises
// 194560, while the provider default/pin here is 262144.
TEST(context_pin_above_the_listing_is_capped_on_the_gauge) {
    Tui tui;
    tui.name = "context_pin_above_the_listing_is_capped_on_the_gauge";
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    api.advertise_inkling_window();
    ASSERT(api.start());
    const std::string url = api.base() + "/v1";
    RemoveFile remove_custom(fixture().workspace + "/xdg/amber/providers/custom.conf");
    RestoreFile restore_global(fixture().workspace + "/xdg/amber/config");
    if (!require(write_file(fixture().workspace + "/xdg/amber/providers/custom.conf",
                            "provider=custom\napi_base=" + url +
                                "\napi_key=sk-test\ndefault_model=inkling-2-mini\n"
                                "requires_key=1\nflavor=openai\ndefault_context_size=262144\n"),
                 "could not seed the provider", tui))
        return;
    if (!require(write_file(fixture().workspace + "/xdg/amber/config",
                            "provider=custom\napi_base=" + url +
                                "\napi_key=sk-test\nmodel=inkling-2-mini\ncontext_size=262144\n"
                                "stream=0\n"),
                 "could not seed the global config", tui))
        return;
    if (!require(write_file(agent::Workspace::settings_path(),
                            "api_base=" + url +
                                "\nmodel=inkling-2-mini\ncontext_size=262144\nstream=0\n"),
                 "could not seed the project settings", tui))
        return;

    if (!require(tui.start(fixture().binary, fixture().workspace, "", 24, 140),
                 "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(tui.wait_for("capped to 194560", 60000),
                 "the oversized pin was not reported as capped", tui))
        return;
    if (!require(tui.wait_for("/190k", 10000), "the gauge kept the oversized window", tui))
        return;

    tui.send("/get model context");
    tui.pump(300);
    tui.send("\x07");
    tui.pump(300);
    if (!require(tui.wait_for("194560 tokens (pinned)", 10000),
                 "the readout did not report the capped window", tui))
        return;
    require(tui.text().find("model advertises 194560") == std::string::npos,
            "the gauge still describes the pinned value as a mismatch", tui);
}

// The catalogue is regenerated on a schedule and on demand. When a stale pin is
// cleared, that regen must be able to resize the window immediately: the user
// should not have to restart amber to see the listing's number. Before the fix,
// the readout stayed "auto (unknown)" until a fresh process probed again.
TEST(context_auto_regen_reloads_the_advertised_window) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    api.advertise_deepseek_window();
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() +
                          "/v1\nmodel=deepseek-flash\ncontext_size=256000\nstream=0\n"));

    Tui tui;
    tui.name = "context_auto_regen_reloads_the_advertised_window";
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(tui.wait_for("context: pinned 256000, model advertises 1048576", 60000),
                 "the pin/listing mismatch was not reported", tui))
        return;

    tui.send("/set model context auto\r");
    tui.pump(500);
    require(tui.wait_for("context window: auto (1048576 tokens)", 10000),
            "clearing the pin did not re-read the cached listing", tui);
}

TEST(get_model_list_reports_why_the_catalogue_is_empty) {
    Tui tui;
    tui.name = "get_model_list_reports_why_the_catalogue_is_empty";
    const std::string conf = fixture().workspace + "/xdg/amber/providers/dead.conf";
    if (!require(write_file(conf, "provider=dead\napi_base=http://127.0.0.1:9/v1\nflavor=openai\n"
                                  "requires_key=0\ndefault_model=dead-model\n"),
                 "could not seed the dead provider", tui))
        return;

    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/provider dead\r");
    if (!require(tui.wait_for("provider switched to dead", 10000), "the switch never completed",
                 tui))
        return;

    const size_t mark = tui.raw.size();
    tui.send("/get model list\r");
    if (!require(tui.wait_for("no cached model list yet", 10000), "the command printed nothing",
                 tui))
        return;
    bool reason = false;
    for (int waited = 0; waited < 10000 && !reason; waited += kPumpMs) {
        tui.pump(kPumpMs);
        reason = text_since(tui, mark).find("http://127.0.0.1:9/v1/models") != std::string::npos;
    }
    require(reason, "an empty list never said which endpoint failed", tui);
    require(text_since(tui, mark).find("no answer") != std::string::npos,
            "the failure does not say that no answer came back", tui);

    std::error_code ec;
    fs::remove(conf, ec);
    fs::remove(fixture().workspace + "/xdg/amber/config", ec);
}

// The gauge used to reserve zero columns and paint nothing when the window was
// unknown and the live count was 0 — exactly the /set model context 0 state.
// Unknown is a state to show ("ctx —" or the count), not an empty slot.
TEST(context_gauge_stays_visible_when_the_window_is_unknown) {
    Tui tui;
    tui.name = "context_gauge_stays_visible_when_the_window_is_unknown";
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 60, 200));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(tui.text().find("ctx") != std::string::npos,
                 "the context gauge is not visible with an unknown window", tui))
        return;

    tui.send("/set model context 200000\r");
    if (!require(tui.wait_for("context window pinned: 200000", 10000),
                 "the pin did not take effect", tui))
        return;
    // A /get leaves the model drawer closed, so the status bar is the last
    // readable state rather than a command line with a completion open.
    tui.send("/get model context\r");
    if (!require(tui.wait_for("context: 200000 tokens (pinned)", 10000),
                 "the readout did not show the pin", tui))
        return;
    if (!require(tui.text().find("200k") != std::string::npos,
                 "the pinned window is not in the gauge", tui))
        return;

    tui.send("/set model context 0\r");
    if (!require(tui.wait_for("context window: auto", 10000), "the pin was not cleared", tui))
        return;
    tui.send("/get model context\r");
    if (!require(tui.wait_for("context: auto", 10000), "the cleared window did not re-resolve",
                 tui))
        return;
    require(tui.text().find("ctx") != std::string::npos,
            "the gauge vanished when the window was cleared", tui);
}

// ── /set policy mode reaches the active agent and the status bar ──

// On the default 24-row terminal ncurses may repaint just the changed
// letters on row 23, without either surrounding space. Ignore command
// echoes and help text, which are drawn on other rows.
bool wait_for_mode_bar(Tui& tui, const std::string& mode) {
    for (int waited = 0; waited < 10000; waited += kPumpMs) {
        tui.pump(kPumpMs);
        if (tui.text().find(" " + mode + " ") != std::string::npos)
            return true;
        for (auto pos = tui.raw.find("\x1b[23;"); pos != std::string::npos;
             pos = tui.raw.find("\x1b[23;", pos + 1)) {
            if (strip_ansi(tui.raw.substr(pos, 64)).rfind(mode, 0) == 0)
                return true;
        }
    }
    return false;
}

// /set policy mode used to update only the TUI template, never the active
// agent, and Agent::set_mode did not publish; enforcement and the bar both
// stayed on the launch mode. The bar renders from the agent's snapshot, so
// seeing it change here proves the agent adopted the mode.
TEST(set_policy_mode_reaches_the_agent_and_the_bar) {
    Tui tui;
    tui.name = "set_policy_mode_reaches_the_agent_and_the_bar";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.raw.clear();
    tui.send("/set policy mode yolo\r");
    if (!require(wait_for_mode_bar(tui, "yolo"), "the status bar never showed yolo", tui))
        return;

    tui.raw.clear();
    tui.send("/set policy mode read\r");
    if (!require(wait_for_mode_bar(tui, "read"), "the status bar never showed read", tui))
        return;

    tui.raw.clear();
    tui.send("/set policy mode write\r");
    if (!require(wait_for_mode_bar(tui, "write"), "the status bar never returned to write", tui))
        return;
}

// #612: Shift+Tab arrives as KEY_BTAB (ESC [ Z in xterm). The main prompt used
// to drop it, so the mode segment never moved. Each press must take the next
// mode in read -> write -> yolo -> read order and the readout must agree with
// the mode the agent enforces.
TEST(shift_tab_cycles_the_agent_mode) {
    Tui tui;
    tui.name = "shift_tab_cycles_the_agent_mode";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.raw.clear();
    tui.send("\x1b[Z"); // write -> yolo
    if (!require(wait_for_mode_bar(tui, "yolo"), "Shift+Tab did not move to yolo", tui))
        return;
    tui.raw.clear();
    tui.send("\x1b[Z"); // yolo -> read (wraparound)
    if (!require(wait_for_mode_bar(tui, "read"), "Shift+Tab did not wrap to read", tui))
        return;
    tui.raw.clear();
    tui.send("\x1b[Z"); // read -> write
    if (!require(wait_for_mode_bar(tui, "write"), "Shift+Tab did not move to write", tui))
        return;

    tui.raw.clear();
    tui.send("/get policy mode\r");
    require(tui.wait_for("policy mode: write", 8000), "the cycled mode did not reach the agent",
            tui);
}

// ── diagnostics are opt-in, and toggling them shows where they land ──
//
// /set debug on is not just a config write: the journal has to exist so it can
// be tailed while reproducing a failure, /get debug has to say where it is, and
// off has to be the default that writes nothing.
TEST(set_debug_toggles_the_error_journal) {
    Tui tui;
    tui.name = "set_debug_toggles_the_error_journal";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/get debug\r");
    if (!require(tui.wait_for("diagnostics: off", 10000), "diagnostics are not off by default",
                 tui))
        return;

    tui.send("/set debug on\r");
    if (!require(tui.wait_for("diagnostics: on", 10000), "/set debug on did not take effect", tui))
        return;
    const std::string shown = tui.text();
    require(shown.find("errors.jsonl") != std::string::npos,
            "the readout does not name the journal", tui);

    // The journal is created where /get config paths says it lives, under the
    // per-project state root, so it can be watched while a failure reproduces.
    bool created = false;
    std::error_code ec;
    const fs::path projects = fs::path(fixture().workspace) / "state/amber/projects";
    for (const auto& entry : fs::directory_iterator(projects, ec)) {
        if (fs::exists(entry.path() / "logs/errors.jsonl", ec))
            created = true;
    }
    require(created, "the journal was not created under the state dir", tui);

    tui.send("/set debug off\r");
    require(tui.wait_for("diagnostics: off", 10000), "/set debug off did not take effect", tui);
}

// ── quitting ──
//
// A key queued behind ESC is its own key. The input loop reads one byte to
// resolve the ESC vocabulary (window digits, delete-word, mouse toggle); a byte
// outside it goes back to the line instead of being swallowed. Before that, an
// Esc followed by Ctrl+C — exactly what this suite sends to exit — could lose
// the Ctrl+C to the prefix read, and the session had to be force-killed, which
// takes the gcov flush with it.
TEST(esc_does_not_swallow_the_key_queued_behind_it) {
    Tui tui;
    tui.name = "esc_does_not_swallow_the_key_queued_behind_it";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    // One write: both bytes are in the terminal queue together, so the ESC
    // prefix read can never find an empty queue and has to decide what the byte
    // behind it is.
    tui.send("\x1b\x03");
    require(tui.wait_exit(10000), "Esc then Ctrl+C did not quit", tui);
}

// ── context readouts ──
//
// The context readouts read the ACTIVE agent's published snapshot, not the
// template. This exercises both the /get model context fallback and the config
// screen, which the pty suite otherwise never opens.
TEST(get_context_readouts_use_the_active_snapshot) {
    Tui tui;
    tui.name = "get_context_readouts_use_the_active_snapshot";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/get model context\r");
    if (!require(tui.wait_for("context:", 10000), "/get model context produced no readout", tui))
        return;

    tui.pump(300);
    // The fallback readout opens the config screen; /get config itself descends
    // into its documented `paths` child when the drawer is open.
    tui.send("/get zzz\r");
    if (!tui.wait_for("Configuration", 10000)) {
        std::cerr << "--- config screen text ---\n" << tui.text() << "\n--- end ---\n";
        require(false, "the config screen did not open", tui);
        return;
    }
    tui.send("\x1b");
    tui.pump(300);
}

// The escape hatch for a mis-detected window: a slash pin that reaches the
// active agent immediately, persists to the global config, and clears back to
// automatic. The global file is restored so the fixture's later tests are not
// affected by the value this test proves.
TEST(set_model_context_pins_and_clears_the_window) {
    Tui tui;
    tui.name = "set_model_context_pins_and_clears_the_window";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    const std::string cfg_path = agent::global_config_path();
    std::string before;
    {
        std::ifstream f(cfg_path);
        before.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    struct Restore {
        std::string path, body;
        ~Restore() {
            std::ofstream f(path, std::ios::trunc);
            f << body;
        }
    } restore{cfg_path, before};

    tui.send("/set model context 200000\r");
    if (!require(tui.wait_for("context window pinned: 200000", 10000),
                 "the pin did not take effect", tui))
        return;

    tui.send("/set model context\r");
    if (!require(tui.wait_for("context window: 200000 tokens (pinned)", 10000),
                 "the pinned state readout failed", tui))
        return;

    tui.send("/set model context 12\r");
    if (!require(tui.wait_for("usage: /set model context", 10000),
                 "a value below the floor was accepted", tui))
        return;

    tui.send("/get model context\r");
    if (!require(tui.wait_for("context: 200000 tokens (pinned)", 10000),
                 "the readout did not show the pin", tui))
        return;

    std::string body;
    {
        std::ifstream f(cfg_path);
        body.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    if (!require(body.find("context_size=200000") != std::string::npos,
                 "the pin was not persisted to the global config", tui))
        return;

    tui.send("/set model context 0\r");
    if (!require(tui.wait_for("context window: auto", 10000), "the pin was not cleared", tui))
        return;

    tui.send("/set model context\r");
    if (!require(tui.wait_for("context window: auto (unknown)", 10000),
                 "the cleared state readout failed", tui))
        return;

    tui.send("/get model context\r");
    if (!require(tui.wait_for("context: auto", 10000), "the cleared window did not re-resolve",
                 tui))
        return;

    {
        std::ifstream f(cfg_path);
        body.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    require(body.find("context_size=") == std::string::npos,
            "an automatic window was persisted as a pin", tui);
}

// ── amber knows where its own files are ──
//
// The agent had no way to answer "where does amber keep X?": nothing in the
// prompt mentioned amber's own layout. /get config paths prints the resolved
// table, and the bundled amber-self plugin contributes the amber-config skill
// whose body is rendered from that same table.
TEST(get_config_paths_prints_the_resolved_layout) {
    Tui tui;
    tui.name = "get_config_paths_prints_the_resolved_layout";
    // The readout is 16 rows of absolute paths; give the terminal room for all
    // of them so the assertion is about the layout, not about scrolling.
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 60, 200));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/get config paths\r");
    // The fixture's XDG roots are the ones resolved: state is the per-project
    // state dir, NOT the workspace tree (that is the whole point of the move).
    if (!require(tui.wait_for(fixture().workspace + "/state/amber/projects/", 10000),
                 "/get config paths did not print the state dir", tui))
        return;
    const std::string text = tui.text();
    require(text.find(fixture().workspace + "/xdg/amber/providers") != std::string::npos,
            "the providers dir is missing from the readout", tui);
    require(text.find(fixture().workspace + "/.amber") != std::string::npos,
            "the project config dir is missing from the readout", tui);
    require(text.find(fixture().workspace + "/.amber/sessions") == std::string::npos,
            "the readout still claims sessions live in the project tree", tui);

    // The same knowledge reaches the agent: the shipped skill is indexed.
    tui.send("/get skills show\r");
    require(tui.wait_for("amber-config", 10000), "the amber-config skill is not in the catalog",
            tui);
    require(tui.text().find("system \u00b7 authored \u00b7 amber-config") != std::string::npos,
            "the amber-config skill is not reported as a system skill", tui);
}

// Retention is visible, not silent: the readout names the policy, the directory
// it applies to, and what is actually there. A cap nobody can see is a cap that
// deletes something surprising.
TEST(get_logs_reports_the_policy_and_the_totals) {
    Tui tui;
    tui.name = "get_logs_reports_the_policy_and_the_totals";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/get logs\r");
    if (!require(tui.wait_for("retention: 14 days", 10000),
                 "/get logs did not report the age bound", tui))
        return;
    if (!require(tui.wait_for("cap: 256 MB", 10000), "/get logs did not report the size bound",
                 tui))
        return;
    require(tui.wait_for("sessions:", 10000), "/get logs did not report the session total", tui);
}

// A long /help list used to leave the view a few rows above the live edge. The
// next command still ran, but its output was appended below the visible area,
// so the user saw nothing and the app looked hung. The live edge is decided
// against the bottom BEFORE the appended line, not the bottom it creates.
TEST(help_output_keeps_the_live_edge_for_the_next_command) {
    Tui tui;
    tui.name = "help_output_keeps_the_live_edge_for_the_next_command";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.raw.clear();
    tui.send("/help\r");
    if (!require(tui.wait_for("/undo Restore the", 10000), "/help printed nothing", tui))
        return;

    tui.raw.clear();
    tui.send("/stop\r");
    require(tui.wait_for("stop requested", 10000),
            "the command after /help ran but its output never became visible", tui);
}

// The two policy values are settings, so they survive the readout and the file
// the project already keeps its settings in.
TEST(set_logs_retention_round_trips) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    Tui tui;
    tui.name = "set_logs_retention_round_trips";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/set logs retention 7\r");
    if (!require(tui.wait_for("logs retention: 7 days", 10000), "the age bound was not applied",
                 tui))
        return;
    tui.send("/set logs max 128\r");
    if (!require(tui.wait_for("logs cap: 128 MB", 10000), "the size bound was not applied", tui))
        return;

    tui.raw.clear();
    tui.send("/get logs\r");
    if (!require(tui.wait_for("retention: 7 days", 10000), "the readout ignored the new bound",
                 tui))
        return;
    require(tui.wait_for("cap: 128 MB", 10000), "the readout ignored the new cap", tui);
}

// The manual trigger, end to end: a transcript that is out of bounds goes when
// the pass runs, and the report names what happened. The startup pass is held
// off the file by a wide age bound, so this is the trigger doing the work.
TEST(set_logs_prune_removes_an_out_of_bounds_transcript) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=http://127.0.0.1:9/v1\nmodel=pty-test\nlog_retention_days=3650\n"));
    const std::string dir = agent::Workspace::state_dir() + "/logs";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const std::string stale = dir + "/stale.jsonl";
    ASSERT(write_file(stale, "{\"type\":\"user\"}\n"));
    const std::time_t old = std::time(nullptr) - 30 * 24 * 60 * 60;
    const timespec times[2] = {{old, 0}, {old, 0}};
    ASSERT(::utimensat(AT_FDCWD, stale.c_str(), times, 0) == 0);

    Tui tui;
    tui.name = "set_logs_prune_removes_an_out_of_bounds_transcript";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(fs::exists(stale), "the wide age bound did not keep the transcript", tui))
        return;

    tui.send("/set logs retention 14\r");
    if (!require(tui.wait_for("logs retention: 14 days", 10000), "the age bound was not lowered",
                 tui))
        return;
    tui.send("/set logs prune\r");
    if (!require(tui.wait_for("log retention: removed 1 log file(s)", 10000),
                 "/set logs prune did not report the removal", tui))
        return;
    require(!fs::exists(stale), "the out-of-bounds transcript survived the pass", tui);
}

// ── A window's workspace: prepared on request, skipped on request, given back ──
//
// The flow only exists inside a repository, so this test brings its own: its
// own XDG roots (the shared fixture's are put back on the way out, so a test
// running after this one still looks where it expects), its own repo with one
// commit, and the same dead endpoint — nothing here reaches a model.

struct RepoFixture {
    std::string workspace;
    std::string name;
    std::string saved[4]; // AMBER_WORKSPACE, XDG_CONFIG_HOME, XDG_STATE_HOME, XDG_CACHE_HOME

    RepoFixture() {
        const char* keys[] = {"AMBER_WORKSPACE", "XDG_CONFIG_HOME", "XDG_STATE_HOME",
                              "XDG_CACHE_HOME"};
        for (int i = 0; i < 4; ++i)
            if (const char* v = getenv(keys[i]))
                saved[i] = v;

        std::error_code ec;
        fs::path base = fs::temp_directory_path(ec) / "amber-pty-repo-XXXXXX";
        if (ec)
            return;
        std::string tmpl = base.string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        if (!mkdtemp(buf.data()))
            return;
        workspace = buf.data();
        name = fs::path(workspace).filename().string();
        const std::string init = "cd '" + workspace +
                                 "' && git init -q -b main . && echo base > f.txt && git add "
                                 "f.txt && git -c user.email=t@t -c user.name=t commit -qm init";
        if (std::system(init.c_str()) != 0)
            return;
        fs::create_directories(workspace + "/xdg", ec);
        setenv("AMBER_WORKSPACE", workspace.c_str(), 1);
        setenv("XDG_CONFIG_HOME", (workspace + "/xdg").c_str(), 1);
        setenv("XDG_STATE_HOME", (workspace + "/state").c_str(), 1);
        setenv("XDG_CACHE_HOME", (workspace + "/cache").c_str(), 1);
        fs::create_directories(fs::path(agent::Workspace::settings_path()).parent_path(), ec);
        write_file(agent::Workspace::settings_path(),
                   "api_base=http://127.0.0.1:9/v1\nmodel=pty-test\n");
    }

    ~RepoFixture() {
        const char* keys[] = {"AMBER_WORKSPACE", "XDG_CONFIG_HOME", "XDG_STATE_HOME",
                              "XDG_CACHE_HOME"};
        for (int i = 0; i < 4; ++i) {
            if (saved[i].empty())
                unsetenv(keys[i]);
            else
                setenv(keys[i], saved[i].c_str(), 1);
        }
        std::error_code ec;
        fs::remove_all(workspace, ec);
    }
};

// ── A window's workspace: prepared on request, kept across a restart ──
//
// The flow only exists inside a repository, so this test brings its own.
// Driven by Ctrl+N rather than a typed slash line on purpose: the drawer's
// first Enter can capture a child row (`noworkdir`) and dispatch a different
// line than the one typed, which makes a scripted command unreliable.

// The state dir the CHILD uses. Workspace::state_dir() here is cached from the
// shared fixture's root, so asking it would name the wrong project.
std::string child_state_dir(const std::string& workspace) {
    const char* xdg = getenv("XDG_STATE_HOME");
    return std::string(xdg ? xdg : "") + "/amber/projects/" +
           agent::workspace_state_slug(workspace);
}

TEST(worktree_setting_reports_itself_and_persists) {
    Tui tui;
    tui.name = "worktree_setting_reports_itself_and_persists";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/set worktree off");
    tui.pump(500);
    tui.send("\r");
    tui.pump(500);
    tui.send("\r");
    if (!require(tui.wait_for("worktree: off", 8000), "the setting did not report itself", tui))
        return;
    tui.send("/get worktree");
    tui.pump(500);
    tui.send("\r");
    tui.pump(500);
    tui.send("\r");
    require(tui.wait_for("worktree: off", 8000), "the setting did not read back", tui);
}

TEST(window_workspace_is_prepared) {
    RepoFixture repo;
    ASSERT(!repo.workspace.empty());
    const std::string prepared = agent::worktree_base_dir(repo.workspace) + "/w1";
    fs::remove_all(prepared); // a rerun must not adopt the last one

    Tui tui;
    tui.name = "window_workspace_is_prepared";
    ASSERT(tui.start(fixture().binary, repo.workspace));
    if (!require(tui.wait_for("[" + repo.name + "]", 15000), "the UI never painted", tui))
        return;

    // Ctrl+N (the same funnel as /window new) prepares a working copy of the
    // repository, and the registry records it for a later run to reap against.
    tui.send("\x0e");
    if (!require(tui.wait_for("workspace:", 15000), "the new window prepared no workspace", tui))
        return;
    ASSERT(fs::exists(prepared + "/f.txt"));         // the repository's content, checked out
    ASSERT(fs::is_regular_file(prepared + "/.git")); // a worktree, not a clone: .git is a file

    const auto recorded = agent::load_worktrees(child_state_dir(repo.workspace));
    ASSERT_EQ(recorded.size(), 1u);
    ASSERT_EQ(recorded[0].name, "w1");
    ASSERT_EQ(recorded[0].path, prepared);
    ASSERT(recorded[0].pid > 0);
    fs::remove_all(prepared);
}

TEST(window_workspace_survives_a_restart_and_is_reattached) {
    RepoFixture repo;
    ASSERT(!repo.workspace.empty());
    const std::string prepared = agent::worktree_base_dir(repo.workspace) + "/w1";
    fs::remove_all(prepared);
    const std::string state = child_state_dir(repo.workspace);

    {
        Tui tui;
        tui.name = "window_workspace_survives_a_restart_and_is_reattached";
        ASSERT(tui.start(fixture().binary, repo.workspace));
        if (!require(tui.wait_for("[" + repo.name + "]", 15000), "the UI never painted", tui))
            return;
        tui.send("\x0e");
        if (!require(tui.wait_for("workspace:", 15000), "the new window prepared no workspace",
                     tui))
            return;
    } // stop(): the app quits through its own path, which is what flushes coverage

    // The workspace outlives the process, and the registry still names it: the
    // commits and the uncommitted work belong to the window, not to the run.
    const auto after_quit = agent::load_worktrees(state);
    ASSERT_EQ(after_quit.size(), 1u);
    ASSERT_EQ(after_quit[0].path, prepared);
    ASSERT(fs::exists(prepared + "/f.txt"));

    {
        // A second start restores the window, re-attaches it to the same tree
        // from the recorded path (no git needed to find it), and hands it to the
        // background pass, which records where the workspace stopped.
        Tui tui;
        tui.name = "window_workspace_survives_a_restart_and_is_reattached (second start)";
        ASSERT(tui.start(fixture().binary, repo.workspace));
        // The diff stream splits the bracketed prompt across cursor moves, so
        // the evidence that the second start painted is the startup marker;
        // the restored workspace is asserted from its registry below.
        if (!require(tui.wait_for("loaded completions", 15000), "the UI never painted again", tui))
            return;
        tui.pump(1500); // the pass runs off-thread: give it a moment to post
        const auto restored = agent::load_worktrees(state);
        ASSERT_EQ(restored.size(), 1u);
        ASSERT(!restored[0].head_oid.empty()); // the pass recorded where it stopped
    }
    fs::remove_all(prepared);
}

// The reported bug: `/set worktree off` flipped a setting and left the window
// sitting in the worktree, with no supported way back. It must now leave: the
// clean, reachable workspace is removed only after the user confirms, and the
// window continues in the project root with its conversation intact.
TEST(worktree_off_leaves_and_removes_the_directory) {
    RepoFixture repo;
    ASSERT(!repo.workspace.empty());
    const std::string prepared = agent::worktree_base_dir(repo.workspace) + "/w1";
    fs::remove_all(prepared);

    Tui tui;
    tui.name = "worktree_off_leaves_and_removes_the_directory";
    ASSERT(tui.start(fixture().binary, repo.workspace));
    if (!require(tui.wait_for("[" + repo.name + "]", 15000), "the UI never painted", tui))
        return;
    tui.send("\x0e");
    if (!require(tui.wait_for("workspace:", 15000), "the new window prepared no workspace", tui))
        return;
    ASSERT(fs::exists(prepared));

    tui.send("/set worktree off");
    tui.pump(500);
    tui.send("\r");
    if (!tui.wait_for("leave", 4000)) {
        tui.send("\r"); // the drawer needed a second Enter to dispatch the leaf
        if (!require(tui.wait_for("leave", 8000), "the leave dialog did not open", tui))
            return;
    }
    // The safe default is Cancel; the second row is the explicit leave.
    tui.send_arrow('B');
    tui.pump(300);
    tui.send("\r");
    require(tui.wait_for("worktree: left", 8000), "the window did not leave the workspace", tui);
    ASSERT(!fs::exists(prepared));
    ASSERT(agent::load_worktrees(child_state_dir(repo.workspace)).empty());
    fs::remove_all(prepared);
}

// Detach parks without deleting; the registry feed then offers the name under
// /worktree attach, and attaching claims it again. This is the manager round
// trip the user asked for: close, keep, and re-attach from a window.
TEST(worktree_detach_parks_and_attach_reclaims) {
    RepoFixture repo;
    ASSERT(!repo.workspace.empty());
    const std::string prepared = agent::worktree_base_dir(repo.workspace) + "/w1";
    fs::remove_all(prepared);

    Tui tui;
    tui.name = "worktree_detach_parks_and_attach_reclaims";
    ASSERT(tui.start(fixture().binary, repo.workspace));
    if (!require(tui.wait_for("[" + repo.name + "]", 15000), "the UI never painted", tui))
        return;
    tui.send("\x0e");
    if (!require(tui.wait_for("workspace:", 15000), "the new window prepared no workspace", tui))
        return;

    tui.send("/worktree d");
    tui.pump(500);
    tui.send("\r");
    tui.pump(400);
    tui.send("\r");
    if (!require(tui.wait_for("parked", 8000), "detach did not park the workspace", tui))
        return;
    ASSERT(fs::exists(prepared));
    const auto parked = agent::load_worktrees(child_state_dir(repo.workspace));
    ASSERT_EQ(parked.size(), 1u);
    ASSERT(parked[0].parked);

    // The attach node is a registry feed: the parked name appears there with
    // its state, and running that leaf claims it.
    tui.send("/worktree attach ");
    if (!require(tui.wait_for("parked | attachable", 8000),
                 "the registry feed did not list the parked workspace", tui))
        return;
    tui.send("\r");
    tui.pump(400);
    tui.send("\r");
    require(tui.wait_for("attached w1", 8000), "the workspace was not re-attached", tui);
    const auto attached = agent::load_worktrees(child_state_dir(repo.workspace));
    ASSERT_EQ(attached.size(), 1u);
    ASSERT(!attached[0].parked);

    fs::remove_all(prepared);
    agent::registry_remove(child_state_dir(repo.workspace), "w1");
}

// The full manager on its documented verbs. Ctrl-G sends the line as typed
// (bypassing the completion drawer), which is the only reliable way to test a
// command with a free-form argument through the real prompt.
TEST(worktree_manager_round_trip) {
    RepoFixture repo;
    ASSERT(!repo.workspace.empty());
    const std::string prepared = agent::worktree_base_dir(repo.workspace) + "/feature-x";
    fs::remove_all(prepared);

    Tui tui;
    tui.name = "worktree_manager_round_trip";
    ASSERT(tui.start(fixture().binary, repo.workspace));
    if (!require(tui.wait_for("[" + repo.name + "]", 15000), "the UI never painted", tui))
        return;
    const auto run = [&tui](const std::string& line) {
        tui.send(line);
        tui.pump(300);
        tui.send("\x07");
    };

    // A chat window, not the welcome mural: status lines are painted in a
    // window's scrollback, and the mural renders art instead.
    run("/window new noworkdir");
    tui.pump(600);
    run("/worktree new feature-x");
    if (!require(tui.wait_for("created feature-x", 10000), "new did not create the workspace", tui))
        return;
    ASSERT(fs::exists(prepared));
    const auto created = agent::load_worktrees(child_state_dir(repo.workspace));
    ASSERT_EQ(created.size(), 1u);
    ASSERT_EQ(created[0].name, "feature-x");

    run("/worktree status");
    if (!require(tui.wait_for("branch: detached", 8000), "status did not describe the workspace",
                 tui))
        return;
    run("/worktree list");
    if (!require(tui.wait_for("feature-x live", 8000), "list did not show the live workspace", tui))
        return;

    run("/worktree detach");
    if (!require(tui.wait_for("parked", 8000), "detach did not park the workspace", tui))
        return;
    ASSERT(fs::exists(prepared));
    run("/worktree list");
    if (!require(tui.wait_for("feature-x parked", 8000), "list did not show it as parked", tui))
        return;

    run("/worktree prune");
    if (!require(tui.wait_for("nothing to prune", 8000), "prune should have nothing to do", tui))
        return;
    run("/worktree remove feature-x");
    // The status line can sit below the viewport when the wrapped worktree
    // path makes the transcript longer than the chat (macOS temp paths do).
    // The contract is the removal itself, not that one line being on screen.
    for (int waited = 0; waited < 30000; waited += 50) {
        if (!fs::exists(prepared) && agent::load_worktrees(child_state_dir(repo.workspace)).empty())
            break;
        tui.pump(50);
    }
    if (!require(!fs::exists(prepared), "remove did not delete the workspace", tui))
        return;
    ASSERT(agent::load_worktrees(child_state_dir(repo.workspace)).empty());
}

// The second half of the bug: a restart ignored `worktree off` and re-attached
// the recorded root. It must restore at the project root and park the
// workspace, which keeps its contents and its name for an explicit attach.
TEST(worktree_off_survives_a_restart_and_parks_instead_of_reattaching) {
    RepoFixture repo;
    ASSERT(!repo.workspace.empty());
    const std::string prepared = agent::worktree_base_dir(repo.workspace) + "/w1";
    fs::remove_all(prepared);
    const std::string state = child_state_dir(repo.workspace);

    {
        Tui tui;
        tui.name = "worktree_off_survives_a_restart_and_parks_instead_of_reattaching (first)";
        ASSERT(tui.start(fixture().binary, repo.workspace));
        if (!require(tui.wait_for("[" + repo.name + "]", 15000), "the UI never painted", tui))
            return;
        tui.send("\x0e");
        if (!require(tui.wait_for("workspace:", 15000), "the new window prepared no workspace",
                     tui))
            return;
        tui.send("/set worktree off");
        tui.pump(500);
        tui.send("\r");
        if (!tui.wait_for("leave", 4000)) {
            tui.send("\r");
            if (!require(tui.wait_for("leave", 8000), "the leave dialog did not open", tui))
                return;
        }
        // Cancel: keep this window attached for now. The setting is still off,
        // and the next start must honour it.
        tui.send("\r");
        require(tui.wait_for("worktree: kept", 8000), "cancelling did not keep the workspace", tui);
    }

    ASSERT(fs::exists(prepared));
    {
        Tui tui;
        tui.name = "worktree_off_survives_a_restart_and_parks_instead_of_reattaching (second)";
        ASSERT(tui.start(fixture().binary, repo.workspace));
        if (!require(tui.wait_for("loaded completions", 15000), "the UI never painted again", tui))
            return;
        if (!require(tui.wait_for("parked", 10000),
                     "a restart with worktree off did not park the recorded workspace", tui))
            return;
        const auto entries = agent::load_worktrees(state);
        ASSERT_EQ(entries.size(), 1u);
        ASSERT(entries[0].parked);
        ASSERT(entries[0].session_id.empty());
        ASSERT(fs::exists(prepared));
    }
    fs::remove_all(prepared);
    agent::registry_remove(state, "w1");
}

// The working row joins the tool verb to the model's own last sentence. The
// narration is already streamed; the row must show it before the tool finishes.
// Approval is a background event: the worker window's tool call raises the
// dialog while another window is active, the dialog names that window, and the
// approved turn continues. The host never changes the active window, so focus
// stays where the user left it.
TEST(approval_in_a_background_window_names_its_session) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"));
    Tui tui;
    tui.name = "approval_in_a_background_window_names_its_session";
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/window new noworkdir\r");
    tui.pump(500);
    tui.send("/window rename worker\r");
    tui.pump(500);
    tui.send("approval probe\r");
    tui.pump(200);
    // Leave the window before the endpoint answers (it waits 800 ms), so the
    // approval is raised for a tab the user is not looking at.
    tui.send("/window set 1\r");
    tui.pump(300);

    if (!require(tui.wait_for("Approve action?", 20000), "the approval dialog never opened", tui))
        return;
    if (!require(tui.wait_for("[worker]", 5000),
                 "the approval did not name the originating session", tui))
        return;

    // The sheet's visual contract, on the real 80x24 screen: the title is inset
    // in the top border, the verdicts stack vertically, the countdown is one
    // status line (not a suffix on every option), the footer names the keys and
    // the drop shadow is painted. Visibility of the last footer key proves the
    // sheet fits the screen; the unit tests pin its measured width.
    if (!require(tui.wait_for("\u2524 Approve action? \u251c", 5000),
                 "the approval title is not inset in the top border", tui))
        return;
    if (!require(tui.wait_for("Always deny", 5000), "the last verdict never painted", tui))
        return;
    // The pty stream is ncurses' diff, so a short capture can miss rows it
    // repainted earlier. The accumulated text keeps the first full paint, which
    // is the frame this test is about.
    const std::string sheet = tui.text();
    const size_t once = sheet.find("Allow once");
    const size_t session = sheet.find("Allow session");
    const size_t allow = sheet.find("Always allow");
    const size_t deny = sheet.find("Always deny");
    if (!require(once != std::string::npos && once < session && session < allow && allow < deny,
                 "the four verdicts are not four rows in order", tui))
        return;
    if (!require(sheet.find("auto-deny in") != std::string::npos,
                 "the approval has no auto-deny countdown", tui))
        return;
    if (!require(sheet.find("Allow once (") == std::string::npos,
                 "the countdown is repeated inside the verdicts", tui))
        return;
    for (const char* key : {"[1-4] Pick", "[Up/Dn] Move", "[Enter] Confirm", "[Esc] Cancel"}) {
        if (!require(sheet.find(key) != std::string::npos,
                     std::string("the approval footer is missing ") + key, tui))
            return;
    }
    if (!require(sheet.find("\u2591") != std::string::npos,
                 "the approval sheet paints no drop shadow", tui))
        return;

    const std::string marker_file = "/tmp/amber-pty-approval";
    std::error_code ec;
    fs::remove(marker_file, ec);
    tui.send("\x1bOB"); // Down in application keypad mode.
    tui.send("\r");
    if (!require(tui.wait_for("approval: allowed session", 10000),
                 "the selected verdict was not accepted", tui))
        return;
    tui.send("/window list\r");
    if (!require(tui.wait_for("1:pty-beta*", 8000), "the approval stole the active window", tui))
        return;
    require(tui.text().find("2:worker") != std::string::npos, "the worker window disappeared", tui);

    // The approved command must actually have run. The tool wrote this file, so
    // a denial would leave it absent.
    bool ran = false;
    for (int waited = 0; waited < 8000 && !ran; waited += 50) {
        ran = fs::exists(marker_file);
        if (!ran)
            tui.pump(50);
    }
    fs::remove(marker_file, ec);
    require(ran, "the approved command did not run", tui);
}

// The cursor belongs to the input line. A full frame repaint must not hide it
// and let draw_input show it again: on a real terminal that resets the blink
// timer, so the cursor blinks at the paint cadence instead of the user's rate.
// Count the pty's visibility sequences across several animation frames.
TEST(cursor_visibility_is_not_toggled_by_every_animation_frame) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"));
    Tui tui;
    tui.name = "cursor_visibility_is_not_toggled_by_every_animation_frame";
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("queue probe\r");
    tui.pump(200); // let the turn start and the working row appear
    const std::size_t mark = tui.raw.size();
    tui.pump(1500); // many full-frame draws at the 150 ms cadence
    const std::string delta = tui.raw.substr(mark);
    const int hides = count_of(delta, "\x1b[?25l");
    const int shows = count_of(delta, "\x1b[?25h");
    if (hides > 1 || shows > 1) {
        std::cerr << "FAIL: cursor visibility toggled " << hides << " hide / " << shows
                  << " show in 1.5 s\n";
        failed++;
    }
    tui.send("\x03"); // cancel the delayed turn; the harness stops the app
    tui.pump(200);
}

// A delegated worker inherits the parent's tools, so its gated bash must ask the
// window that owns the worker, not fail with "no approver attached". The outer
// task call is approved first; the child's dialog then names the worker.
TEST(subagent_gated_tool_asks_its_owner_window) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"));
    const std::string marker = "/tmp/amber-pty-worker-approval";
    std::error_code ec;
    fs::remove(marker, ec);

    Tui tui;
    tui.name = "subagent_gated_tool_asks_its_owner_window";
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("delegate probe\r");
    if (!require(tui.wait_for("Approve action?", 20000), "the task approval never opened", tui))
        return;
    tui.send("1"); // Allow the delegated task itself.
    if (!require(tui.wait_for("worker [", 20000), "the child's approval never opened", tui))
        return;
    if (!require(tui.text().find("worker [") != std::string::npos &&
                     tui.text().find("worker \"worker") != std::string::npos,
                 "the child's approval did not name the worker", tui))
        return;

    tui.send("1"); // Allow the child's gated command.
    if (!require(tui.wait_for("PARENT-DONE", 20000), "the delegated turn did not finish", tui))
        return;

    bool ran = false;
    for (int waited = 0; waited < 8000 && !ran; waited += 50) {
        ran = fs::exists(marker);
        if (!ran)
            tui.pump(50);
    }
    fs::remove(marker, ec);
    if (!require(ran, "the approved child command did not run", tui))
        return;

    tui.send("/tasks list\r");
    require(tui.wait_for("| worker |", 8000), "the worker was not listed in /tasks", tui);
}

// Input submitted while a window is busy is echoed in full with its queue
// position, counted in the status bar, and can be recalled instead of silently
// running. The recalled prompt must not run with the rest of the queue.
TEST(queued_prompts_are_echoed_counted_and_recalled) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"));
    Tui tui;
    tui.name = "queued_prompts_are_echoed_counted_and_recalled";
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("queue probe\r");
    tui.pump(200);
    tui.send("second prompt\r");
    tui.send("third prompt\r");
    if (!require(tui.wait_for("queued (1 in queue): > second prompt", 5000),
                 "the first queued prompt was not echoed", tui))
        return;
    if (!require(tui.wait_for("queued (2 in queue): > third prompt", 5000),
                 "the second queued prompt was not echoed with its depth", tui))
        return;
    tui.send("\x1bq"); // Alt+Q: recall the newest queued prompt.
    if (!require(tui.wait_for("recalled queued prompt: > third prompt", 5000),
                 "the queued prompt was not recalled", tui))
        return;

    if (!require(tui.wait_for("NEXT-DONE", 60000), "the remaining queued prompt did not run", tui))
        return;
    tui.pump(1000);
    const std::string text = tui.text();
    size_t occurrences = 0;
    for (size_t at = text.find("NEXT-DONE"); at != std::string::npos;
         at = text.find("NEXT-DONE", at + 9))
        ++occurrences;
    require(occurrences == 1, "the recalled prompt still ran", tui);
}

// Clearing is a deliberate discard: the confirmation names the count, and the
// cleared prompts never run, while the running turn is untouched.
TEST(queued_prompt_clear_discards_after_confirmation) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"));
    Tui tui;
    tui.name = "queued_prompt_clear_discards_after_confirmation";
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("clear probe\r");
    tui.pump(200);
    tui.send("doomed prompt\r");
    if (!require(tui.wait_for("queued (1 in queue): > doomed prompt", 5000),
                 "the queued prompt was not echoed", tui))
        return;
    tui.send("\x1bx"); // ESC x: clear.
    if (!require(tui.wait_for("Discard 1 queued prompt", 5000),
                 "the clear confirmation did not open", tui))
        return;
    tui.send("y");
    if (!require(tui.wait_for("discarded 1 queued prompt", 5000), "the queue was not cleared", tui))
        return;
    if (!require(tui.wait_for("CLEAR-QUEUE-DONE", 60000), "the running turn did not finish", tui))
        return;
    tui.pump(1000);
    require(tui.text().find("CLEAR-NEXT-DONE") == std::string::npos, "a cleared prompt still ran",
            tui);
}

// The contributed-panel viewer is a ScreenHost screen now: the registry console
// paints through the same frame/rows/footer, Tab cycles and Esc restores the
// prompt without leaving a modal behind.
TEST(panel_view_cycles_and_returns_to_the_prompt) {
    Tui tui;
    tui.name = "panel_view_cycles_and_returns_to_the_prompt";
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/panel\r");
    if (!require(tui.wait_for("Plugin registry", 10000), "the registry console did not open", tui))
        return;
    require(tui.text().find("provider:") != std::string::npos, "the panel body did not render",
            tui);

    tui.send("\t");
    tui.pump(400);
    tui.send("\x1b");
    tui.pump(500);
    tui.send("/window list\r");
    require(tui.wait_for("windows:", 10000), "the prompt did not return after the panel", tui);
}

TEST(working_row_shows_the_narrated_intent) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=1\n"));
    Tui tui;
    tui.name = "working_row_shows_the_narrated_intent";
    if (!require(tui.start(fixture().binary, fixture().workspace, "", 60, 200),
                 "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("/set policy mode yolo\r");
    if (!require(tui.wait_for("yolo  ", 10000), "yolo mode never took effect", tui))
        return;

    api.reset_chat();
    tui.send("intent probe\r");
    // The middle dot + stripped sentence only exists in the working row; the
    // chat prose still says "I'll run a slow check now."
    if (!require(tui.wait_for("· run a slow check now", 15000),
                 "the working row did not show the narrated intent", tui))
        return;
    require(tui.wait_for("INTENT-DONE-ACK", 15000), "the intent turn did not finish", tui);
}

// W-09/W-10/W-12: a report waited behind an unsent draft, then woke the same
// window once the draft cleared. The fake model scripts a watch tool call and
// answers the follow-up report turn, so this is the real plugin, TUI queue,
// acknowledgement and turn boundary.
void watch_report_waits_for_a_draft_then_wakes() {
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"));
    Tui tui;
    tui.name = "watch_report_waits_for_a_draft_then_wakes";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never became ready", tui))
        return;
    tui.send("/set policy mode yolo\r");
    if (!require(tui.wait_for("yolo  ", 10000), "yolo mode never took effect", tui))
        return;

    api.reset_chat();
    tui.send("start a watch\r");
    if (!require(tui.wait_for("WATCH-STARTED", 15000), "the first turn never finished", tui))
        return;

    // Leave a draft in the input. The watch finishes during this window; the
    // host must hold the report, not start a turn underneath the user.
    tui.send("draft");
    tui.pump(2500);
    if (tui.text().find("background task report") != std::string::npos) {
        std::cerr << "FAIL: the report woke the window under an unsent draft\n";
        ++failed;
        return;
    }

    tui.send("\x15"); // Ctrl-U clears the draft
    if (!require(tui.wait_for("background task report", 10000),
                 "clearing the draft did not wake the report", tui))
        return;
    require(tui.wait_for("REPORT-ACK", 30000), "the report turn did not complete", tui);
}

// W-20: one-shot CLI does not silently run a report turn; --wait-tasks opts in
// and uses the same persisted report. This drives the real amber-cli binary
// against the same fake model as the TUI wake test.
void watch_cli_does_not_wake_by_default_and_opts_in() {
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"));
    const std::string cli = (fs::path(fixture().binary).parent_path() / "amber-cli").string();
    ASSERT(fs::exists(cli));

    for (const int wait : {0, 10}) {
        api.reset_chat();
        Tui child;
        child.name = wait == 0 ? "wait_tasks_default" : "wait_tasks_wake";
        std::vector<std::string> args = {
            "--api-base", api.base() + "/v1", "--model", "pty-test",     "--no-stream",
            "--prompt",   "start a watch",    "--yolo",  "--wait-tasks", std::to_string(wait)};
        ASSERT(child.start(cli, fixture().workspace, "", 0, 0, args));
        if (!require(child.wait_for("WATCH-STARTED", 30000), "the CLI turn never finished", child))
            return;
        if (wait == 0) {
            if (!require(child.wait_for("[tasks] still running", 30000),
                         "the CLI did not name the still-running watch", child))
                return;
            if (!require(child.wait_exit(30000), "the CLI did not exit", child))
                return;
            if (!require(child.exit_code == 3,
                         "a still-running task exited " + std::to_string(child.exit_code) +
                             ", not 3",
                         child))
                return;
            if (child.text().find("REPORT-ACK") != std::string::npos) {
                std::cerr << "FAIL: --wait-tasks 0 ran a report turn\n";
                ++failed;
                return;
            }
        } else {
            if (!require(child.wait_for("REPORT-ACK", 60000),
                         "--wait-tasks did not run the follow-up turn", child))
                return;
            if (!require(child.wait_exit(30000), "the CLI did not exit after the follow-up", child))
                return;
            require(child.exit_code == 0, "a completed follow-up did not exit 0", child);
        }
    }
}

// The join covers command backends too: process_start's TaskService record is
// finished by the job sink, and --wait-tasks turns that completion into one
// follow-up request. Without the wait the record is persisted and exit is 3.
TEST(cli_wait_tasks_joins_a_command) {
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ASSERT(write_file(agent::Workspace::settings_path(),
                      "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"));
    const std::string cli = (fs::path(fixture().binary).parent_path() / "amber-cli").string();
    ASSERT(fs::exists(cli));

    for (const int wait : {0, 10}) {
        api.reset_chat();
        Tui child;
        child.name = wait == 0 ? "wait_command_default" : "wait_command_wake";
        std::vector<std::string> args = {
            "--api-base", api.base() + "/v1", "--model", "pty-test",     "--no-stream",
            "--prompt",   "command probe",    "--yolo",  "--wait-tasks", std::to_string(wait)};
        ASSERT(child.start(cli, fixture().workspace, "", 0, 0, args));
        if (!require(child.wait_for("COMMAND-STARTED", 30000), "the command turn never finished",
                     child))
            return;
        if (wait == 0) {
            if (!require(child.wait_for("[tasks] still running", 30000),
                         "the CLI did not name the still-running command", child))
                return;
            if (!require(child.wait_exit(30000), "the CLI did not exit", child))
                return;
            if (!require(child.exit_code == 3, "a still-running command did not exit 3", child))
                return;
            if (child.text().find("REPORT-ACK") != std::string::npos) {
                std::cerr << "FAIL: --wait-tasks 0 ran a command follow-up\n";
                ++failed;
                return;
            }
        } else {
            if (!require(child.wait_for("REPORT-ACK", 60000),
                         "--wait-tasks did not follow up on the command", child))
                return;
            if (!require(child.wait_exit(30000), "the CLI did not exit after the command", child))
                return;
            require(child.exit_code == 0, "a completed command did not exit 0", child);
        }
    }
}

// The machine-readable summary is the binary driver's telemetry surface: it
// names the tools the process actually ran, with their status, and carries the
// usage and final answer.
TEST(cli_json_out_reports_the_run) {
    FakeModelsEndpoint api;
    ASSERT(api.start());
    const std::string cli = (fs::path(fixture().binary).parent_path() / "amber-cli").string();
    ASSERT(fs::exists(cli));
    const std::string out = fixture().workspace + "/telemetry.json";
    fs::remove(out);

    Tui child;
    child.name = "json_out";
    std::vector<std::string> args = {"--api-base", api.base() + "/v1", "--model",
                                     "pty-test",   "--prompt",         "intent probe",
                                     "--yolo",     "--json-out",       out};
    ASSERT(child.start(cli, fixture().workspace, "", 0, 0, args));
    if (!require(child.wait_for("INTENT-DONE-ACK", 30000), "the JSON run never finished", child))
        return;
    if (!require(child.wait_exit(30000), "the JSON run did not exit", child))
        return;
    if (!require(child.exit_code == 0, "the JSON run did not exit 0", child))
        return;

    std::ifstream f(out);
    if (!require(static_cast<bool>(f), "the JSON summary was not written", child))
        return;
    agent::json j;
    f >> j;
    ASSERT_EQ(j["exit_code"].get<int>(), 0);
    ASSERT_EQ(j["tool_calls"].size(), 1u);
    ASSERT_EQ(j["tool_calls"][0]["name"].get<std::string>(), std::string("bash"));
    ASSERT_EQ(j["tool_calls"][0]["status"].get<std::string>(), std::string("ok"));
    ASSERT(j["final_text"].get<std::string>().find("INTENT-DONE-ACK") != std::string::npos);
    ASSERT(j["usage"]["prompt_tokens"].get<long>() > 0);
}

TEST(cli_script_runs_the_prompts) {
    FakeModelsEndpoint api;
    ASSERT(api.start());
    const std::string cli = (fs::path(fixture().binary).parent_path() / "amber-cli").string();
    ASSERT(fs::exists(cli));
    const std::string script = fixture().workspace + "/prompts.json";
    ASSERT(write_file(script, R"(["intent probe"])"));
    const std::string out = fixture().workspace + "/telemetry-script.json";
    fs::remove(out);

    Tui child;
    child.name = "json_script";
    std::vector<std::string> args = {"--api-base", api.base() + "/v1", "--model",
                                     "pty-test",   "--script",         script,
                                     "--yolo",     "--json-out",       out};
    ASSERT(child.start(cli, fixture().workspace, "", 0, 0, args));
    if (!require(child.wait_for("INTENT-DONE-ACK", 30000), "the script run never finished", child))
        return;
    if (!require(child.wait_exit(30000), "the script run did not exit", child))
        return;
    if (!require(child.exit_code == 0, "the script run did not exit 0", child))
        return;

    std::ifstream f(out);
    if (!require(static_cast<bool>(f), "the script summary was not written", child))
        return;
    agent::json j;
    f >> j;
    ASSERT_EQ(j["prompts"].size(), 1u);
    ASSERT_EQ(j["prompts"][0].get<std::string>(), std::string("intent probe"));
    ASSERT_EQ(j["tool_calls"].size(), 1u);
}

TEST(cli_script_rejects_missing_and_invalid_files) {
    FakeModelsEndpoint api;
    ASSERT(api.start());
    const std::string cli = (fs::path(fixture().binary).parent_path() / "amber-cli").string();
    ASSERT(fs::exists(cli));
    const std::string missing = fixture().workspace + "/missing-prompts.json";
    const std::string invalid = fixture().workspace + "/invalid-prompts.json";
    ASSERT(write_file(invalid, "not json"));

    const std::pair<std::string, std::string> cases[] = {{"missing", missing},
                                                         {"invalid", invalid}};
    for (const auto& [name, script] : cases) {
        Tui child;
        child.name = "script_" + name;
        std::vector<std::string> args = {
            "--api-base", api.base() + "/v1", "--model", "pty-test", "--script", script, "--yolo"};
        ASSERT(child.start(cli, fixture().workspace, "", 0, 0, args));
        if (!require(child.wait_exit(30000), "the invalid script did not exit", child))
            return;
        require(child.exit_code == 1, "an invalid script did not exit 1", child);
    }
}

// ── the skills explorer is a real modal, not a dead command ──
//
// It must paint its own search line inside the dialog, survive a tab switch
// (which reads the installed catalog on the UI thread), and close back to the
// transcript. No network: with an empty query the explorer issues no request.
TEST(skills_explorer_opens_switches_tabs_and_closes) {
    Tui tui;
    tui.name = "skills_explorer_opens_switches_tabs_and_closes";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/skills\r");
    if (!require(tui.wait_for("type to search", 10000), "the explorer did not paint", tui))
        return;

    tui.send("q");
    require(tui.wait_for("skills closed", 10000), "q did not close the explorer", tui);
}

// The last shelf is remembered per project: reopening lands where you left,
// and an explicit command still wins over the remembered tab.
TEST(skills_explorer_restores_the_last_shelf_and_lets_a_command_override_it) {
    Tui tui;
    tui.name = "skills_explorer_restores_the_last_shelf_and_lets_a_command_override_it";
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 24, 80, {}));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    std::error_code ec;
    fs::remove(fixture().workspace + "/state/amber/skills-ui.json", ec);

    tui.send("/skills\r");
    if (!require(tui.wait_for("type to search", 10000), "the explorer did not paint", tui))
        return;
    tui.send("6"); // Installed
    if (!require(tui.wait_for("installed skills", 10000), "the installed shelf did not open", tui))
        return;
    tui.send("q");
    if (!require(tui.wait_for("skills closed", 10000), "q did not close the explorer", tui))
        return;

    tui.send("/skills\r");
    if (!require(tui.wait_for("installed skills", 10000), "the last shelf was not restored", tui))
        return;
    tui.send("q");
    if (!require(tui.wait_for("skills closed", 10000), "q did not close the explorer", tui))
        return;

    // An explicit request overrides the remembered shelf.
    tui.send("/skills search tdd\r");
    if (!require(tui.wait_for("type to search", 10000), "the prefilled search did not open", tui))
        return;
    tui.send("q");
    require(tui.wait_for("skills closed", 10000), "q did not close the explorer", tui);
}

// The authenticated half end to end: the token turns the Official shelf into
// the curated endpoint, and the v1 detail supplies the audit and the stable
// hash while the GitHub adapter still supplies the body.
TEST(skills_v1_curated_owns_the_official_shelf_and_audits_detail) {
    SkillsMirrorEndpoint mirror;
    if (!mirror.start()) {
        std::cerr << "FAIL: the skills mirror did not start\n";
        failed++;
        return;
    }
    MirrorEnv env(mirror.base());
    ScopedEnv token("SKILLS_SH_TOKEN", "mirror-v1-token");

    Tui tui;
    tui.name = "skills_v1_curated_owns_the_official_shelf_and_audits_detail";
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 40, 140, {}));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/skills\r");
    if (!require(tui.wait_for("type to search", 10000), "the explorer did not paint", tui))
        return;
    tui.send("4"); // Official
    if (!require(tui.wait_for("curated", 15000), "the curated shelf did not load", tui)) {
        std::cerr << "mirror saw:";
        for (const auto& p : mirror.paths())
            std::cerr << " " << p;
        std::cerr << "\n";
        return;
    }

    tui.send("\r"); // leave the search field
    tui.pump(100);
    tui.send("\r"); // open the selected detail
    // The pane is diff-painted, so assert the fields that can only come from
    // v1: its stable hash (the GitHub tree serves sha-tdd-1) and the audit.
    if (!require(tui.wait_for("v1-stable-ha", 15000), "the v1 hash did not win the merge", tui)) {
        std::cerr << "mirror saw:";
        for (const auto& p : mirror.paths())
            std::cerr << " " << p;
        std::cerr << "\n";
        return;
    }
    if (!require(tui.wait_for("pass · no exec", 5000),
                 "the v1 audit verdict did not reach the detail pane", tui))
        return;
    const std::vector<std::string> paths = mirror.paths();
    const bool curated =
        std::find(paths.begin(), paths.end(), "/api/v1/skills/curated") != paths.end();
    const bool detail =
        std::find(paths.begin(), paths.end(), "/api/v1/skills/acme/skills/tdd") != paths.end();
    require(curated, "the Official shelf never asked the curated endpoint", tui);
    require(detail, "the detail never asked the v1 endpoint", tui);

    tui.send("q");
    require(tui.wait_for("skills closed", 10000), "q did not close the explorer", tui);
}

// The three breakpoints, at the sizes the issue names: 120x40 gets facets,
// list and detail; 80x24 gets list and detail with no facet column.
TEST(skills_explorer_paints_both_wide_breakpoints) {
    for (const auto& size : {std::pair<int, int>{40, 120}, std::pair<int, int>{24, 80}}) {
        Tui tui;
        tui.name = "skills_explorer_paints_both_wide_breakpoints_" + std::to_string(size.second) +
                   "x" + std::to_string(size.first);
        ASSERT(tui.start(fixture().binary, fixture().workspace, "", size.first, size.second, {}));
        if (!require(wait_ready(tui), "the UI never came up", tui))
            return;

        tui.send("/skills\r");
        if (!require(tui.wait_for("type to search", 10000), "the explorer did not paint", tui))
            return;
        const bool wants_facets = size.second >= 100;
        if (wants_facets) {
            if (!require(tui.wait_for("Filters", 5000), "the facet column did not paint", tui))
                return;
        } else if (!require(tui.wait_for("Enter to load details", 5000),
                            "the detail pane did not paint", tui)) {
            return;
        }
        if (!require(tui.wait_for("list-only", 1000) == false, "a wide layout claimed list-only",
                     tui))
            return;
        tui.send("q");
        if (!require(tui.wait_for("skills closed", 10000), "q did not close the explorer", tui))
            return;
    }
}

// A narrow terminal has no facet column, so `f` opens the same facet state as a
// modal. The sheet must paint, toggle and close back to the list.
TEST(skills_facet_sheet_opens_on_a_narrow_layout) {
    SkillsMirrorEndpoint mirror;
    if (!mirror.start()) {
        std::cerr << "FAIL: the skills mirror did not start\n";
        failed++;
        return;
    }
    MirrorEnv env(mirror.base());
    Tui tui;
    tui.name = "skills_facet_sheet_opens_on_a_narrow_layout";
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 24, 80, {}));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    std::error_code ec;
    fs::remove_all(fixture().workspace + "/cache/amber", ec);

    tui.send("/skills\r");
    if (!require(tui.wait_for("type to search", 10000), "the explorer did not paint", tui))
        return;
    tui.pump(300);
    tui.send("/");
    tui.pump(100);
    tui.send("tdd");
    if (!require(tui.wait_for("1 results", 15000), "the mirror search never landed", tui))
        return;
    tui.send("\r"); // leave the search field
    tui.pump(100);
    tui.send("\r"); // load the selected detail, which supplies the facets
    if (!require(tui.wait_for("Category engineering", 15000), "the detail never loaded", tui))
        return;
    tui.pump(500);

    tui.send("f");
    if (!require(tui.wait_for("Filters (j/k", 5000), "the facet sheet did not open", tui))
        return;
    tui.send("\r"); // toggle the focused facet
    tui.pump(300);
    tui.send("\x1b"); // close the sheet, keeping the list
    tui.pump(500);
    tui.send("q");
    require(tui.wait_for("skills closed", 10000), "q did not close the explorer", tui);
}

// Below 60 columns the detail pane would eat the list, so the explorer is
// list-only and says why instead of looking broken.
TEST(skills_explorer_narrow_terminal_is_list_only_and_says_so) {
    Tui tui;
    tui.name = "skills_explorer_narrow_terminal_is_list_only_and_says_so";
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 17, 58, {}));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/skills\r");
    if (!require(tui.wait_for("type to search", 10000), "the explorer did not paint at 58x17", tui))
        return;
    if (!require(tui.wait_for("list-only, 60x18", 5000), "the size hint did not paint", tui))
        return;

    tui.send("q");
    require(tui.wait_for("skills closed", 10000), "q did not close the explorer", tui);
}

// One hermetic pass through the whole acquisition loop: search the mirror,
// load a detail, install at project scope, find it on the installed shelf,
// notice a second revision, apply it, then remove it. The mirror serves the
// registry API, the repository tree and the raw files, so no network is used.
// Markers are painted into previously blank cells (or read from disk): a
// status line that shrinks is diff-painted, so only its changed tail reaches
// the pty and matching the whole sentence would be a false negative.
TEST(skills_explorer_installs_updates_and_removes_a_mirrored_skill) {
    SkillsMirrorEndpoint mirror;
    if (!mirror.start()) {
        std::cerr << "FAIL: the skills mirror did not start\n";
        failed++;
        return;
    }
    MirrorEnv env(mirror.base());

    Tui tui;
    tui.name = "skills_explorer_installs_updates_and_removes_a_mirrored_skill";
    // Wide enough for the detail pane, which the 80x24 default suppresses.
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 40, 140, {}));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    const std::string installed_dir = fixture().workspace + "/.amber/skills/tdd";
    std::error_code ec;
    fs::remove_all(installed_dir, ec);
    // A cold cache makes the first search a real request, so the header is
    // allowed to claim `live`; a warm one would legitimately say `cached`.
    fs::remove_all(fixture().workspace + "/cache/amber", ec);

    tui.send("/skills\r");
    if (!require(tui.wait_for("type to search", 10000), "the explorer did not paint", tui))
        return;
    tui.pump(300);
    tui.send("/");
    tui.pump(100);
    tui.send("tdd");
    if (!require(tui.wait_for("1 results", 15000), "the mirror search never landed", tui)) {
        std::cerr << "mirror saw:";
        for (const auto& p : mirror.paths())
            std::cerr << " " << p;
        std::cerr << "\n";
        return;
    }

    // The header's live/cached/idle claim is pinned in the browse-core unit
    // tests: a pty sees ncurses' diff output, so "idle" -> "live" arrives as
    // "liv" and a substring assertion would measure the diff algorithm rather
    // than the header.

    tui.send("\r"); // leave the search field
    tui.pump(100);
    tui.send("\r"); // load the selected detail
    if (!require(tui.wait_for("Test-driven development.", 15000), "the detail never loaded", tui)) {
        std::cerr << "mirror saw:";
        for (const auto& p : mirror.paths())
            std::cerr << " " << p;
        std::cerr << "\n";
        return;
    }

    if (!require(tui.wait_for("engineering (1)", 5000), "the category facet did not appear", tui))
        return;
    // The pane answers "should I install this?" with the blocks, not just the
    // body: the audit verdict, the cost of the body, and the file list.
    if (!require(tui.wait_for("Audit ", 5000), "the audit block did not paint", tui))
        return;
    if (!require(tui.wait_for("Cost ", 5000), "the cost block did not paint", tui))
        return;
    if (!require(tui.wait_for("SKILL.md", 5000), "the file row did not paint", tui))
        return;

    // A batch install refuses the same way the sheet does: an unread community
    // skill is skipped by name, and nothing is written.
    tui.send(" ");
    if (!require(tui.wait_for("1 marked", 10000), "Space did not mark the row", tui))
        return;
    tui.send("i");
    if (!require(tui.wait_for("0 installed, 1 skipped: tdd (review required", 10000),
                 "the batch install ignored the review gate", tui))
        return;
    if (!require(!fs::exists(installed_dir), "a batch install wrote an unread skill", tui))
        return;
    tui.send(" ");
    if (!require(tui.wait_for("loaded tdd", 10000), "Space did not unmark the row", tui))
        return;

    tui.send("i");
    if (!require(tui.wait_for("review required", 10000), "the install sheet did not open", tui))
        return;
    // The review gate: Enter is inert until the body has been read.
    tui.send("\r");
    tui.pump(300);
    if (!require(!fs::exists(installed_dir), "Enter installed an unread skill", tui))
        return;
    tui.send("p");
    if (!require(tui.wait_for("body one", 10000), "the body preview did not open", tui))
        return;
    for (const char* key : {"j", "k", " ", "b", "g", "G"})
        tui.send(key);
    tui.pump(200);
    tui.send("q"); // close the body preview (the pager takes q as well as ESC)
    tui.send("\r");
    bool installed_on_disk = false;
    for (int i = 0; i < 200 && !installed_on_disk; ++i) {
        tui.pump(100);
        installed_on_disk =
            read_text_file(installed_dir + "/SKILL.md").find("body one") != std::string::npos;
    }
    if (!require(installed_on_disk, "the mirror install never reached the disk", tui))
        return;

    // Walk the rest of the surface while the detail is loaded: the pager (with
    // search), file navigation (which fetches the remaining files), help, the
    // facet column, focus keys and the source/copy fallbacks.
    tui.send("p");
    if (!require(tui.wait_for("Preview:", 10000), "the pager did not open", tui))
        return;
    tui.send("/");
    tui.pump(100);
    tui.send("body");
    tui.send("\r");
    tui.pump(100);
    tui.send("n");
    tui.pump(100);
    tui.send("N");
    tui.pump(100);
    // Close the pager with `q`, not ESC: the dialogs take either, and ESC is the
    // one key whose *timing* can lose the following key. ncurses folds ESC plus
    // the next byte into a meta key when both are already queued (a slow or
    // instrumented build reads them together, whatever the pump did), so a walk
    // that depends on ESC settling is a walk that flakes under coverage.
    tui.send("q");
    tui.pump(300);
    // Shelf switching and the source/copy fallbacks.
    tui.send("]");
    tui.pump(400);
    tui.send("[");
    tui.pump(200);
    tui.send("o");
    tui.pump(100);
    tui.send("y");
    tui.pump(100);
    tui.send("?");
    if (!require(tui.wait_for("Skills keys", 5000), "the help overlay did not open", tui))
        return;
    tui.send("q"); // close the help overlay (it accepts q, ?, or ESC)
    tui.pump(300);
    tui.send("5"); // collections are editorial rows, no request needed
    // Assert on the shelf body, not its status word: ncurses emits only the
    // changed cells, so a one-word status change arrives as a fragment
    // ("llections"), while the body repaints a whole region and arrives whole.
    if (!require(tui.wait_for("no source yet", 10000), "the collections shelf did not open", tui))
        return;
    tui.send("3"); // back to Top, which re-runs the query
    if (!require(tui.wait_for("1 results", 10000), "Top did not come back", tui))
        return;

    // The facet focus keys, then `q` to close: `q` closes from the facet pane
    // and from the list alike, so the walk never has to infer which pane a key
    // left behind. A pty sees ncurses' diff output, so "did the column take
    // focus" is not observable from the captured bytes (only the changed cells
    // arrive); the facet logic itself is pinned in skills_browse_core_test.cpp.
    tui.send("f");
    tui.pump(300);
    tui.send("j");
    tui.pump(100);
    tui.send("q");
    if (!require(tui.wait_for("skills closed", 10000), "q did not close the explorer", tui))
        return;
    // o/y printed their payload into the transcript when the modal closed.
    if (!require(tui.wait_for("source: https://github.com/acme/skills", 5000),
                 "o did not print the source URL", tui))
        return;
    if (!require(tui.wait_for("copy: amber-cli skills install", 5000),
                 "y did not print the install command", tui))
        return;

    // A second revision upstream, and a cold cache so the bundle is refetched.
    mirror.publish(true);
    fs::remove_all(fixture().workspace + "/cache/amber", ec);
    tui.raw.clear();

    tui.send("/skills\r");
    if (!require(tui.wait_for("type to search", 10000), "the explorer did not reopen", tui))
        return;
    tui.send("6"); // installed shelf
    if (!require(tui.wait_for("installed skills", 10000), "the installed shelf did not open", tui))
        return;
    // The shelf also lists bundled skills; filter down to the mirrored one.
    tui.send("/tdd\r");

    tui.send("u");
    // The update is reviewed before it is applied: the body diff names the
    // added line, and only the second u writes anything.
    if (!require(tui.wait_for("+body two", 20000), "the update diff was not shown", tui))
        return;
    tui.send("\x1b");
    if (!require(tui.wait_for("u applies", 10000), "the diff did not hand back to the explorer",
                 tui))
        return;

    tui.send("u");
    bool updated_on_disk = false;
    for (int i = 0; i < 200 && !updated_on_disk; ++i) {
        tui.pump(100);
        updated_on_disk =
            read_text_file(installed_dir + "/SKILL.md").find("body two") != std::string::npos;
    }
    if (!require(updated_on_disk, "the updated body never reached the disk", tui))
        return;

    tui.send("D");
    if (!require(tui.wait_for("Remove skill", 10000), "the remove confirmation did not open", tui))
        return;
    tui.send("y");
    bool removed_on_disk = false;
    for (int i = 0; i < 200 && !removed_on_disk; ++i) {
        tui.pump(100);
        removed_on_disk = !fs::exists(installed_dir);
    }
    if (!require(removed_on_disk, "the removed skill directory is still on disk", tui))
        return;

    tui.send("q");
    if (!require(tui.wait_for("skills closed", 10000), "q did not close the explorer", tui))
        return;

    // The command tree reaches the same backends: sources, the catalog list,
    // one local readout, a prefilled search, the filtered remove shelf and a
    // pre-targeted install sheet.
    tui.raw.clear();
    tui.send("/skills sources\r");
    if (!require(tui.wait_for("github api", 10000), "/skills sources printed nothing", tui))
        return;
    tui.send("/skills list\r");
    if (!require(tui.wait_for("amber-config · enabled", 10000), "/skills list printed nothing",
                 tui))
        return;
    tui.send("/skills show amber-config\r");
    if (!require(tui.wait_for("system · authored · amber-config", 10000),
                 "/skills show missed the entry", tui))
        return;
    tui.send("/skills show nope\r");
    if (!require(tui.wait_for("no skill matching", 10000), "/skills show did not explain a miss",
                 tui))
        return;

    tui.raw.clear();
    tui.send("/skills search tdd\r");
    if (!require(tui.wait_for("1 results", 15000), "/skills search did not prefill the query", tui))
        return;
    tui.send("q");
    if (!require(tui.wait_for("skills closed", 10000), "q did not close the search", tui))
        return;

    tui.raw.clear();
    tui.send("/skills remove tdd\r");
    if (!require(tui.wait_for("No installed skills", 10000),
                 "/skills remove did not open the shelf", tui))
        return;
    tui.send("q");
    if (!require(tui.wait_for("skills closed", 10000), "q did not close the remove shelf", tui))
        return;

    tui.raw.clear();
    tui.send("/skills install acme/skills/tdd\r");
    if (!require(tui.wait_for("review required", 20000), "/skills install did not open the sheet",
                 tui))
        return;
    tui.send("q"); // cancel the install sheet (q and ESC both cancel)
    tui.send("q");
    if (!require(tui.wait_for("skills closed", 10000), "q did not close the install flow", tui))
        return;

    // Acquisition settings are real: they apply live, persist, and the
    // explorer honours them (index none disables discovery and still opens).
    // The file is shared with every later PTY test, so it is restored from a
    // copy on every exit path rather than by three more interactive commands:
    // a drawer can swallow those, which is what made this step flaky on CI.
    RestoreFile restore_settings(agent::Workspace::settings_path());
    tui.raw.clear();
    tui.send("/set skills review off\r");
    if (!require(tui.wait_for("skills review: off", 10000), "review setting was not applied", tui))
        return;
    tui.send("/set skills scope global\r");
    if (!require(tui.wait_for("skills install scope: global", 10000), "scope was not applied", tui))
        return;
    tui.send("/set skills index none\r");
    if (!require(tui.wait_for("skills index: none", 10000), "index was not applied", tui))
        return;
    tui.send("/get skills settings\r");
    tui.pump(200);
    tui.send("\r"); // the drawer may consume the first Enter as completion
    if (!require(tui.wait_for("review off", 10000), "settings readout missed review", tui))
        return;
    if (!require(tui.wait_for("scope global", 10000), "settings readout missed scope", tui))
        return;

    tui.raw.clear();
    tui.send("/skills\r");
    if (!require(tui.wait_for("type to search", 10000), "the explorer did not open with no index",
                 tui))
        return;
    tui.send("q");
    if (!require(tui.wait_for("skills closed", 10000), "q did not close the no-index explorer",
                 tui))
        return;

    // The shell paints at a wide size: the layout puts the filter column beside
    // the list. The tab strip, the shelf availability and the `?` key
    // map are pinned in tests/skills_browse_core_test.cpp, where a keystroke
    // cannot land in the input line instead of the modal.
    tui.raw.clear();
    tui.send("/skills\r");
    if (!require(tui.wait_for("Filters", 10000), "the facets column did not render", tui))
        return;
    tui.send("q");
    require(tui.wait_for("skills closed", 10000), "q did not close the shell", tui);
}

// /learn was implemented, then deleted in the JSON-tree dispatch rewrite. The
// backends survived but no command reached them. This drives the restored
// surface end-to-end: list, inspect, forget.
TEST(learn_show_inspect_and_forget_the_project_store) {
    const std::string binary = fixture().binary;
    ASSERT(write_learn_store());
    Tui tui;
    tui.name = "learn_show_inspect_and_forget_the_project_store";
    ASSERT(tui.start(binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("/learn show\r");
    if (!require(tui.wait_for("proj-name", 10000), "/learn show did not list the stored memory",
                 tui))
        return;
    tui.send("/learn show m1\r");
    if (!require(tui.wait_for("content: project uses make", 10000),
                 "/learn show <id> did not open the detail page", tui))
        return;
    tui.send("/learn forget m1\r");
    require(tui.wait_for("removed m1", 10000), "/learn forget did not report the removal", tui);
}

TEST(learn_panel_opens_and_returns_to_the_prompt) {
    const std::string binary = fixture().binary;
    ASSERT(write_learn_store());
    Tui tui;
    tui.name = "learn_panel_opens_and_returns_to_the_prompt";
    ASSERT(tui.start(binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("/learn panel\r");
    if (!require(tui.wait_for("Learned items", 10000), "/learn panel did not open", tui))
        return;
    tui.send("\x1b");
    tui.pump(500);
    tui.send("/get learn\r");
    require(tui.wait_for("memories: 1/20", 10000),
            "the main loop did not resume after closing the panel", tui);
}

// Re-run the whole suite in fresh processes, so an intermittent failure has to
// survive more than one pass. Each iteration is a new process: the scenarios
// share one fixture and deliberately change its state, so repeating them
// in-process would test a machine that no user ever has.
int repeat_suite(const std::string& self, const std::string& binary, int repeat) {
    for (int iteration = 1; iteration <= repeat; ++iteration) {
        const pid_t child = fork();
        if (child < 0) {
            std::cerr << "FAIL: could not fork for --repeat\n";
            return 1;
        }
        if (child == 0) {
            execlp(self.c_str(), self.c_str(), binary.c_str(), static_cast<char*>(nullptr));
            std::fprintf(stderr, "repeat child: exec(%s): %s\n", self.c_str(),
                         std::strerror(errno));
            _exit(127);
        }
        int status = 0;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
        const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        std::cout << "--- repeat " << iteration << "/" << repeat << ": "
                  << (ok ? "passed" : "FAILED") << "\n";
        if (!ok)
            return 1;
    }
    return 0;
}

TEST(a_restored_draft_is_cleared_on_submit) {
    namespace fs = std::filesystem;
    const std::string draft = fixture().workspace + "/.amber/draft";
    fs::create_directories(fs::path(draft).parent_path());
    ASSERT(write_file(draft, "restored across a restart\nsecond line"));

    Tui tui;
    tui.name = "a_restored_draft_is_cleared_on_submit";
    ASSERT(tui.start(fixture().binary, fixture().workspace, "", 0, 0, {}, false, true));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    if (!require(tui.wait_for("draft restored", 5000), "the draft was not restored", tui))
        return;
    if (!require(tui.wait_for("second line", 5000), "the restored text never reached the prompt",
                 tui))
        return;

    tui.send("\r");
    if (!require(tui.wait_for("> restored across a restart", 10000),
                 "the restored draft was not submitted", tui))
        return;

    bool cleared = false;
    for (int i = 0; i < 20 && !cleared; ++i) {
        tui.pump(100);
        std::error_code ec;
        cleared = !fs::exists(draft, ec);
    }
    require(cleared, "the draft survived a successful submit", tui);
}

// The composer is the only place the unsent text lives before a submit, so
// "both lines are on screen" is the proof the input block grew. Turning the
// composer off must fall back to the old single-line paste contract.
TEST(multiline_composer_grows_and_falls_back_to_single_line) {
    Tui tui;
    tui.name = "multiline_composer_grows_and_falls_back_to_single_line";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/set input multiline on\r");
    if (!require(tui.wait_for("input.multiline: on", 5000), "the composer did not turn on", tui))
        return;
    tui.send("firstcomposerline");
    tui.pump(200);
    tui.send("\n"); // Ctrl+J inserts a line in the composer
    tui.pump(200);
    tui.send("secondcomposerline");
    if (!require(tui.wait_for("secondcomposerline", 5000),
                 "the second line never reached the input block", tui))
        return;
    require(tui.text().find("firstcomposerline") != std::string::npos,
            "the first line left the input block when the second was added", tui);

    const std::string draft = fixture().workspace + "/.amber/draft";
    bool drafted = false;
    for (int i = 0; i < 25 && !drafted; ++i) {
        tui.pump(100);
        std::ifstream f(draft, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
        drafted = text.find("firstcomposerline\nsecondcomposerline") != std::string::npos;
    }
    require(drafted, "the multi-line composer text was not drafted", tui);

    tui.send("\r");
    if (!require(tui.wait_for("> firstcomposerline", 10000),
                 "the multi-line prompt was not submitted", tui))
        return;
    bool cleared = false;
    for (int i = 0; i < 25 && !cleared; ++i) {
        tui.pump(100);
        std::error_code ec;
        cleared = !std::filesystem::exists(draft, ec);
    }
    require(cleared, "the multi-line draft survived a successful submit", tui);
}

// The off switch is the old single-line path: a multiline paste becomes one
// line in the draft (the raw text proves the newline was flattened, not just
// hidden by the renderer). This sits last because it leaves the setting off.
TEST(multiline_composer_off_flattens_a_paste_to_one_line) {
    Tui tui;
    tui.name = "multiline_composer_off_flattens_a_paste_to_one_line";
    ASSERT(tui.start(fixture().binary, fixture().workspace));
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/set input multiline off\r");
    if (!require(tui.wait_for("input.multiline: off", 5000), "the composer did not turn off", tui))
        return;
    tui.send("\x1b[200~alpha\nbeta\x1b[201~");

    const std::string draft = fixture().workspace + "/.amber/draft";
    bool flattened = false;
    for (int i = 0; i < 25 && !flattened; ++i) {
        tui.pump(100);
        std::ifstream f(draft, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
        flattened = text.find("alpha beta") != std::string::npos &&
                    text.find("alpha\nbeta") == std::string::npos;
    }
    require(flattened, "a multiline paste was not flattened with the composer off", tui);
}

namespace {

agent::Profile pty_profile(const std::string& name, const std::string& provider,
                           const std::string& base, const std::string& key,
                           const std::string& model) {
    agent::Profile profile;
    profile.name = name;
    profile.provider_name = provider;
    profile.flavor = "openai";
    profile.api_base = base;
    profile.api_key = key;
    profile.model = model;
    return profile;
}

} // namespace

// /profile is the multi-account surface: the list is the inventory, the switch
// lands a different connection without a restart, and the key is always masked.
// The bar renders from the agent's published config, so seeing @work there also
// proves the running window adopted the profile, not just the TUI template.
TEST(profile_commands_switch_the_connection_and_mask_the_key) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    const std::string profiles = fixture().workspace + "/xdg/amber/profiles";
    const std::string def_path = profiles + "/default.json";
    const std::string work_path = profiles + "/work.json";
    std::error_code ec;
    fs::remove(def_path, ec);
    fs::remove(work_path, ec);

    const agent::Profile def = pty_profile("default", "custom", "http://127.0.0.1:9/v1",
                                           "sk-default-0000000000", "pty-test");
    const agent::Profile work = pty_profile("work", "work-gateway", "http://127.0.0.1:9/work/v1",
                                            "sk-work-1234567890abcd", "work-model");

    Tui tui;
    tui.name = "profile_commands_switch_the_connection_and_mask_the_key";
    if (!require(agent::save_profile(def), "could not seed the default profile", tui))
        return;
    if (!require(agent::save_profile(work), "could not seed the work profile", tui))
        return;
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("/profile list\r");
    // The transcript renderer collapses runs of spaces, so assert the fields
    // rather than the column padding.
    if (!require(tui.wait_for("work-gateway / work-model", 10000),
                 "/profile list did not show the work profile", tui))
        return;
    if (!require(tui.wait_for("sk-...abcd", 10000), "/profile list did not mask the key", tui))
        return;
    if (!require(tui.wait_for("> default", 10000), "/profile list did not mark the active profile",
                 tui))
        return;

    // Completion: the switch drawer offers the stored names, and accepting the
    // row runs the same parent action a typed name would.
    tui.send("/profile switch w");
    // ncurses can reuse the "switch to" cells from the preceding drawer row.
    // The model/provider suffix identifies the offer; accepting it must still
    // switch to the exact profile below.
    if (!require(tui.wait_for("work-model on work-gateway", 10000),
                 "the switch drawer did not offer the profile", tui))
        return;
    tui.send("\t");
    tui.pump(400);
    tui.send("\r");
    if (!require(tui.wait_for("profile: work (work-gateway, work-model)", 10000),
                 "the accepted completion did not switch profiles", tui))
        return;
    if (!require(tui.wait_for("@work", 10000), "the status bar did not name the active profile",
                 tui))
        return;

    // Ctrl-G sends the line as typed, bypassing the completion drawer: that is
    // how a namespace's own action is reached when it also has children
    // (Enter would accept the highlighted row).
    const size_t bare_mark = tui.raw.size();
    tui.send("/profile\x07");
    if (!require(wait_since(tui, bare_mark, "profile: work (active)", 10000),
                 "the bare /profile readout did not name the profile", tui))
        return;
    if (!require(wait_since(tui, bare_mark, "key: sk-...abcd", 10000),
                 "the bare /profile readout did not mask the key", tui))
        return;

    const size_t mark = tui.raw.size();
    // The name is explicit: '/profile show' alone opens the name drawer, whose
    // first Enter accepts a row (the same rule /get model has). A named target
    // is unambiguous and is what a user types to inspect another account.
    tui.send("/profile show work\r");
    if (!require(wait_since(tui, mark, "profile: work (active)", 10000),
                 "the readout did not name the profile", tui))
        return;
    if (!require(wait_since(tui, mark, "key: sk-...abcd", 10000),
                 "the readout did not mask the key", tui))
        return;
    require(text_since(tui, mark).find("sk-work-1234567890abcd") == std::string::npos,
            "the readout printed the full API key", tui);

    tui.send("/profile switch default\r");
    if (!require(tui.wait_for("profile: default", 10000), "the switch back did not land", tui))
        return;

    fs::remove(def_path, ec);
    fs::remove(work_path, ec);
    fs::remove(fixture().workspace + "/xdg/amber/config", ec);
}

// The lifecycle verbs' edge states: usage, invalid and absent names, the add
// form's cancel, save, list's active-file-missing fallback, and remove. The
// happy switch path is the test above; this one pins the answers a mistyped
// command gets and the states a hand-edited store produces.
TEST(profile_lifecycle_commands_answer_every_edge) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    const std::string profiles = fixture().workspace + "/xdg/amber/profiles";
    const std::string work_path = profiles + "/work.json";
    const std::string spare_path = profiles + "/spare.json";
    const std::string broken_path = profiles + "/broken.json";
    std::error_code ec;
    fs::remove(work_path, ec);
    fs::remove(spare_path, ec);
    fs::remove(broken_path, ec);

    Tui tui;
    tui.name = "profile_lifecycle_commands_answer_every_edge";
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    const agent::Profile work = pty_profile("work", "work-gateway", "http://127.0.0.1:9/work/v1",
                                            "sk-work-1234567890abcd", "work-model");
    const agent::Profile spare = pty_profile("spare", "work-gateway", "http://127.0.0.1:9/spare/v1",
                                             "sk-spare-1234567890abcd", "spare-model");
    if (!require(agent::save_profile(work), "could not seed the work profile", tui))
        return;
    if (!require(agent::save_profile(spare), "could not seed the spare profile", tui))
        return;
    if (!require(write_file(broken_path, "{not json"), "could not seed a broken profile", tui))
        return;

    // usage, validation, duplicate refusal, and the add form's cancel.
    size_t mark = tui.raw.size();
    tui.send("/profile add\r");
    if (!require(wait_since(tui, mark, "usage: /profile add <name>", 10000),
                 "the empty add did not explain its usage", tui))
        return;
    mark = tui.raw.size();
    tui.send("/profile add ../bad\r");
    if (!require(wait_since(tui, mark, "profile name is letters", 10000),
                 "an unsafe name was not refused", tui))
        return;
    mark = tui.raw.size();
    tui.send("/profile add work\r");
    if (!require(wait_since(tui, mark, "already exists", 10000), "an existing name was not refused",
                 tui))
        return;
    mark = tui.raw.size();
    tui.send("/profile add ghost\r");
    if (!require(wait_since(tui, mark, "New profile ghost", 10000), "the add form did not open",
                 tui))
        return;
    tui.send("\x1b"); // cancel the form: nothing is created
    tui.pump(400);

    // save writes the active connection into the active profile.
    mark = tui.raw.size();
    tui.send("/profile save\r");
    if (!require(wait_since(tui, mark, " saved (", 10000), "save did not report success", tui))
        return;

    // show resolves a stored profile, a malformed file and an absent name.
    mark = tui.raw.size();
    tui.send("/profile show spare\r");
    if (!require(wait_since(tui, mark, "profile: spare", 10000),
                 "show did not name the stored profile", tui))
        return;
    mark = tui.raw.size();
    tui.send("/profile show broken\r");
    if (!require(wait_since(tui, mark, "could not be loaded", 10000),
                 "a malformed profile did not report why", tui))
        return;
    mark = tui.raw.size();
    tui.send("/profile show nope\r");
    if (!require(wait_since(tui, mark, "there is no profile named nope", 10000),
                 "an absent profile was not reported", tui))
        return;

    // switch and remove refuse the empty, unsafe and absent cases.
    for (const char* line : {"/profile switch", "/profile switch ../bad", "/profile switch nope",
                             "/profile remove", "/profile remove ../bad", "/profile remove nope"}) {
        mark = tui.raw.size();
        tui.send(std::string(line) + "\r");
        const bool answered = wait_since(tui, mark, "usage:", 6000) ||
                              wait_since(tui, mark, "profile name is letters", 6000) ||
                              wait_since(tui, mark, "there is no profile named", 6000);
        if (!require(answered, std::string(line) + " was not answered", tui))
            return;
    }

    // The completion leaf runs the same handler as the typed verb.
    mark = tui.raw.size();
    tui.send("/profile remove w");
    tui.pump(300);
    tui.send("\t");
    tui.pump(300);
    tui.send("\r");
    if (!require(wait_since(tui, mark, "profile work removed", 10000),
                 "the remove completion did not run", tui))
        return;
    mark = tui.raw.size();
    tui.send("/profile show s");
    tui.pump(300);
    tui.send("\t");
    tui.pump(300);
    tui.send("\r");
    if (!require(wait_since(tui, mark, "profile: spare", 10000), "the show completion did not run",
                 tui))
        return;

    // The active default cannot be removed.
    mark = tui.raw.size();
    tui.send("/profile remove default\r");
    if (!require(wait_since(tui, mark, "active default profile cannot be removed", 10000),
                 "the active default was removable", tui))
        return;

    // An active profile whose file is gone is still listed, marked not saved.
    fs::remove(profiles + "/default.json", ec);
    mark = tui.raw.size();
    tui.send("/profile list\r");
    if (!require(wait_since(tui, mark, "spare", 10000), "list lost the stored profile", tui))
        return;
    if (!require(wait_since(tui, mark, "not saved - /profile save", 10000),
                 "list hid the active profile whose file is gone", tui))
        return;

    // With no files at all, list still shows the live connection and says how
    // to create one.
    fs::remove(spare_path, ec);
    mark = tui.raw.size();
    tui.send("/profile list\r");
    if (!require(wait_since(tui, mark, "no profiles - /profile add <name> creates one", 10000),
                 "an empty store did not explain how to add one", tui))
        return;

    fs::remove_all(profiles, ec);
    fs::remove(fixture().workspace + "/xdg/amber/config", ec);
}

// A switch requested mid-turn must not replace the client a worker is using.
// The turn finishes on its old connection, then the queued switch lands before
// the next turn; both lines are observable, and the order is the contract.
TEST(profile_switch_queues_while_a_turn_is_running) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    const std::string profiles = fixture().workspace + "/xdg/amber/profiles";
    const std::string work_path = profiles + "/work.json";
    std::error_code ec;
    fs::remove(work_path, ec);
    const agent::Profile work = pty_profile("work", "work-gateway", "http://127.0.0.1:9/work/v1",
                                            "sk-work-1234567890abcd", "work-model");

    Tui tui;
    tui.name = "profile_switch_queues_while_a_turn_is_running";
    FakeModelsEndpoint api;
    if (!require(api.start(), "the fake endpoint did not start", tui))
        return;
    if (!require(agent::save_profile(work), "could not seed the busy-switch profile", tui))
        return;
    if (!require(write_file(agent::Workspace::settings_path(),
                            "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"),
                 "could not point the fixture at the fake endpoint", tui))
        return;
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;

    tui.send("profile probe\r");
    // The transcript echo is written after the run slot is claimed, so its
    // arrival is the deterministic "the turn is running" signal.
    if (!require(tui.wait_for("> profile probe", 10000), "the turn was not submitted", tui))
        return;
    tui.send("/profile switch work\r");
    if (!require(tui.wait_for("profile: switch to work queued", 10000),
                 "the busy switch was not queued", tui))
        return;
    if (!require(tui.wait_for("PROFILE-TURN-DONE", 20000),
                 "the running turn did not finish on its own connection", tui))
        return;
    if (!require(tui.wait_for("profile: work (work-gateway, work-model)", 20000),
                 "the queued switch never landed", tui))
        return;

    fs::remove(work_path, ec);
    fs::remove(fixture().workspace + "/xdg/amber/config", ec);
}

// Migration captures the connection the config files resolved, not the
// environment: an AMBER_API_KEY is a per-invocation override, and writing it to
// the profile store would persist a credential the user kept out of a file.
TEST(profile_migration_does_not_persist_the_environment) {
    const std::string profiles = fixture().workspace + "/xdg/amber/profiles";
    std::error_code ec;
    fs::remove_all(profiles, ec);
    const std::string env_key = "sk-env-only-77c1e2";
    setenv("AMBER_API_KEY", env_key.c_str(), 1);

    Tui tui;
    tui.name = "profile_migration_does_not_persist_the_environment";
    const bool started = tui.start(fixture().binary, fixture().workspace) && wait_ready(tui);
    unsetenv("AMBER_API_KEY");
    if (!require(started, "the TUI did not start", tui))
        return;
    if (!require(fs::exists(profiles + "/default.json", ec),
                 "startup did not migrate a default profile", tui))
        return;
    const std::string body = read_text_file(profiles + "/default.json");
    require(body.find(env_key) == std::string::npos,
            "the environment API key was written to the profile store", tui);
    fs::remove_all(profiles, ec);
}

// A project pins its account with one line. The switch has to happen before the
// restored window's first turn: the bar and the model both come from that
// connection, not from the settings file the fixture wrote.
TEST(project_profile_file_switches_at_startup) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    RestoreFile restore_project(fixture().workspace + "/.amber/profile");
    const std::string profiles = fixture().workspace + "/xdg/amber/profiles";
    const std::string work_path = profiles + "/work.json";
    std::error_code ec;
    fs::remove(work_path, ec);
    const agent::Profile work = pty_profile("work", "work-gateway", "http://127.0.0.1:9/work/v1",
                                            "sk-work-1234567890abcd", "work-model");

    Tui tui;
    tui.name = "project_profile_file_switches_at_startup";
    if (!require(agent::save_profile(work), "could not seed the project profile", tui))
        return;
    if (!require(write_file(fixture().workspace + "/.amber/profile", "work\n"),
                 "could not pin the project profile", tui))
        return;
    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(tui.wait_for("@work", 20000), "the project profile did not reach the status bar",
                 tui))
        return;
    require(tui.text().find("work-model") != std::string::npos,
            "the restored window did not start on the project profile's model", tui);

    fs::remove(work_path, ec);
    fs::remove(fixture().workspace + "/xdg/amber/config", ec);
}

// The CLI flag is an explicit override: a workspace amber.conf must not be
// able to redirect the endpoint the user named on the command line.
TEST(tui_cli_flags_beat_the_workspace_amber_conf) {
    FakeModelsEndpoint api;
    ASSERT(api.start());
    ScopedFile restore_settings(agent::Workspace::settings_path());
    std::error_code ec;
    fs::remove(agent::Workspace::settings_path(), ec);
    const std::string conf = fixture().workspace + "/amber.conf";
    ScopedFile restore_conf(conf);
    ASSERT(write_file(conf, "api_base=http://127.0.0.1:9/v1\nmodel=decoy\n"));

    Tui tui;
    tui.name = "tui_cli_flags_beat_the_workspace_amber_conf";
    const std::vector<std::string> args = {"--api-base", api.base() + "/v1", "--model", "pty-test",
                                           "--no-stream"};
    if (!require(tui.start(fixture().binary, fixture().workspace, "", 24, 80, args),
                 "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("reasoning probe\r");
    if (!require(tui.wait_for("REASONING-DONE", 10000), "the CLI flags did not reach the TUI", tui))
        return;
    require(api.saw("/v1/chat/completions"), "the TUI never called the scripted endpoint", tui);
}

// #618: a provider that splits out reasoning tokens must show them in /usage.
// The field is a breakdown of `down`, so the readout is owned by the usage
// pipeline rather than parsed again in the client.
TEST(usage_reports_thinking_tokens_from_the_wire) {
    RestoreFile restore_settings(agent::Workspace::settings_path());
    FakeModelsEndpoint api;
    api.report_reasoning_tokens();
    Tui tui;
    tui.name = "usage-thinking";
    if (!require(api.start(), "the fake endpoint did not start", tui))
        return;
    if (!require(write_file(agent::Workspace::settings_path(),
                            "api_base=" + api.base() + "/v1\nmodel=pty-test\nstream=0\n"),
                 "could not point the fixture at the fake endpoint", tui))
        return;

    if (!require(tui.start(fixture().binary, fixture().workspace), "the TUI did not start", tui))
        return;
    if (!require(wait_ready(tui), "the UI never came up", tui))
        return;
    tui.send("reasoning probe\r");
    if (!require(tui.wait_for("REASONING-DONE", 10000), "the reply did not arrive", tui))
        return;
    tui.send("/usage");
    tui.pump(250);
    tui.send("\x07");
    require(tui.wait_for("thinking 8", 8000), "/usage did not report 8 thinking tokens", tui);
}

int main(int argc, char** argv) {
    std::string binary_arg = "./amber";
    std::string self_arg = argc > 0 ? argv[0] : "tui_pty_test";
    int repeat = 1;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--repeat" && i + 1 < argc) {
            repeat = std::max(1, std::atoi(argv[++i]));
            continue;
        }
        binary_arg = arg;
    }
    if (repeat > 1) {
        std::error_code ignored;
        const fs::path self = fs::absolute(self_arg, ignored);
        return repeat_suite(ignored ? self_arg : self.string(), binary_arg, repeat);
    }
    // Absolute: the child chdir()s into the workspace before exec.
    std::error_code ec;
    fixture().binary = fs::absolute(binary_arg, ec).string();
    if (ec || !fs::exists(fixture().binary)) {
        std::cerr << "FAIL: amber binary not found at " << fixture().binary << "\n";
        return 1;
    }

    down_arrow_selects_the_next_session();
    up_arrow_keeps_the_first_session_selected();
    delete_arrow_opens_the_confirmation_instead_of_cancelling();
    startup_paints_before_git_returns();
    top_rail_is_one_row_with_the_amber_mark_and_tabs();
    shell_menu_navigates_runs_an_action_and_releases_the_prompt();
    shell_amber_mark_click_opens_the_menu();
    shell_amber_mark_click_closes_the_open_menu();
    shell_tab_click_switches_and_the_close_cell_closes();
    plugin_keybinding_runs_the_command_action();
    keybinding_actions_edit_and_toggle_the_shell();
    bracketed_paste_fills_a_secret_field_and_keeps_the_editor_open();
    set_model_lists_every_configured_providers_cached_models();
    set_model_provider_tabs_narrow_the_rows();
    model_switch_updates_the_context_gauge();
    model_picker_shows_advertised_capabilities();
    get_model_list_shows_advertised_capabilities();
    get_provider_list_settles_each_row_from_a_live_probe();
    configuring_anthropic_keeps_its_protocol();
    provider_form_never_seeds_another_providers_key();
    provider_form_rejects_a_key_the_endpoint_refuses();
    provider_drawer_advertises_add_and_edit();
    provider_add_creates_and_activates();
    provider_edit_moves_the_active_endpoint();
    provider_edit_clears_the_active_key_everywhere();
    provider_edit_pasted_key_replaces_the_seeded_key();
    provider_edit_does_not_switch_an_inactive_provider();
    provider_delete_asks_before_removing();
    settings_lists_the_groups_and_opens_the_provider_picker();
    settings_bare_prints_the_group_overview();
    settings_activation_switches_the_session_to_the_providers_protocol();
    picking_a_keyless_providers_model_opens_the_key_form();
    get_model_list_reports_why_the_catalogue_is_empty();
    pinned_context_reports_the_listing_mismatch();
    context_pin_above_the_listing_is_capped_on_the_gauge();
    context_auto_regen_reloads_the_advertised_window();
    get_context_readouts_use_the_active_snapshot();
    set_model_context_pins_and_clears_the_window();
    a_restored_draft_is_cleared_on_submit();
    multiline_composer_grows_and_falls_back_to_single_line();
    get_config_paths_prints_the_resolved_layout();
    get_logs_reports_the_policy_and_the_totals();
    help_output_keeps_the_live_edge_for_the_next_command();
    profile_commands_switch_the_connection_and_mask_the_key();
    profile_switch_queues_while_a_turn_is_running();
    profile_lifecycle_commands_answer_every_edge();
    profile_migration_does_not_persist_the_environment();
    project_profile_file_switches_at_startup();
    tui_cli_flags_beat_the_workspace_amber_conf();
    set_logs_retention_round_trips();
    set_logs_prune_removes_an_out_of_bounds_transcript();
    context_gauge_stays_visible_when_the_window_is_unknown();
    set_policy_mode_reaches_the_agent_and_the_bar();
    shift_tab_cycles_the_agent_mode();
    set_debug_toggles_the_error_journal();
    esc_does_not_swallow_the_key_queued_behind_it();
    skills_explorer_opens_switches_tabs_and_closes();
    skills_explorer_installs_updates_and_removes_a_mirrored_skill();
    skills_v1_curated_owns_the_official_shelf_and_audits_detail();
    skills_facet_sheet_opens_on_a_narrow_layout();
    system_commands_do_not_freeze_the_ui();
    display_settings_switch_palette_glyphs_and_motion();
    gallery_cycles_all_palettes_and_ascii();
    no_color_still_paints_a_usable_frame();
    welcome_window_shows_slash_command_output();
    gallery_dev_screen_renders_switches_and_quits();
    input_scroll_keeps_tail_visible();
    panel_view_cycles_and_returns_to_the_prompt();
    working_row_shows_the_narrated_intent();
    cursor_visibility_is_not_toggled_by_every_animation_frame();
    approval_in_a_background_window_names_its_session();
    subagent_gated_tool_asks_its_owner_window();
    queued_prompts_are_echoed_counted_and_recalled();
    queued_prompt_clear_discards_after_confirmation();
    worktree_setting_reports_itself_and_persists();
    window_workspace_is_prepared();
    window_workspace_survives_a_restart_and_is_reattached();
    worktree_off_leaves_and_removes_the_directory();
    worktree_detach_parks_and_attach_reclaims();
    worktree_manager_round_trip();
    worktree_off_survives_a_restart_and_parks_instead_of_reattaching();
    work_board_resource_viewer_round_trip();
    work_board_reopens_research();
    work_board_approves_and_concludes();
    checkpoint_turn_history_diff_and_undo_round_trip();
    project_open_creates_a_scoped_session();
    learn_show_inspect_and_forget_the_project_store();
    learn_panel_opens_and_returns_to_the_prompt();
    watch_report_waits_for_a_draft_then_wakes();
    watch_cli_does_not_wake_by_default_and_opts_in();
    cli_wait_tasks_joins_a_command();
    multiline_composer_off_flattens_a_paste_to_one_line();
    usage_reports_thinking_tokens_from_the_wire();

    // The TUI must terminate through its own quit path: a force-killed session
    // never flushes its gcov counters, which is what pinned tui/ coverage at 0%.
    if (!agent::test::pty::killed_sessions().empty()) {
        for (const std::string& session : agent::test::pty::killed_sessions())
            std::cerr << "FAIL: session '" << session
                      << "' was force-killed instead of exiting through the quit path\n";
        failed += static_cast<int>(agent::test::pty::killed_sessions().size());
    }

    // An exit nobody announced is not a pass: without the sentinel the suite
    // cannot tell a clean quit from one that died inside its own teardown, and
    // a green run would say nothing about the saves that are supposed to have
    // happened first. The app writes it as the last thing it does before main
    // returns, at <state dir>/exit-ready-<pid>.
    if (!agent::test::pty::sessions_without_exit_ready().empty()) {
        for (const std::string& session : agent::test::pty::sessions_without_exit_ready())
            std::cerr << "FAIL: session '" << session
                      << "' exited without its exit-ready file — the app must announce the end "
                         "of its quit path\n";
        failed += static_cast<int>(agent::test::pty::sessions_without_exit_ready().size());
    }

    if (failed)
        std::cout << "FAILED (" << failed << " failures)\n";
    else
        std::cout << "ALL PASSED\n";
    return failed ? 1 : 0;
}
