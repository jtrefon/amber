// R5 research CLI: the structured surface amber-cli --research <verb>. Every
// case drives the real entry point against a temp root, so exit codes and the
// JSON envelope are pinned, not inferred.

#include "plugins/research/research_cli.h"
#include "plugins/research/research_service.h"
#include "test_util.h"
#include "agent/workspace.h"
#include "plugins/web/web_client.h"
#include "plugins/research/research_sources.h"
#include "research_access.h"
#include "tui/research_review.h"
#include <cstdlib>

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace agent::plugins::research;
namespace fs = std::filesystem;

namespace {

class TempRoot {
public:
    TempRoot() : root(fs::temp_directory_path() / "amber-research-cli-test") {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~TempRoot() { fs::remove_all(root); }

    fs::path write(const std::string& name, const nlohmann::json& document) {
        const fs::path path = root / name;
        std::ofstream file(path);
        file << document.dump(2);
        return path;
    }

    fs::path root;
};

nlohmann::json charter_document() {
    return {{"id", "res-cache-prefill"},
            {"revision", 1},
            {"question", "Does prefix caching reduce prefill cost?"},
            {"objective", "Compare cached and uncached prefill."},
            {"methodology", "Run a deterministic fake endpoint against both configurations."},
            {"scope", "Read the fixture project. No shell."},
            {"evidence_inclusion", "Measured token counters."},
            {"evidence_exclusion", "Unobserved provider usage."},
            {"stopping_criteria", "Stop after one matched comparison."},
            {"evaluator", "fixture-evaluator"},
            {"baseline", "fixture-baseline"},
            {"deliverables", {"A comparison report."}}};
}

nlohmann::json plan_document() {
    nlohmann::json legs = nlohmann::json::array();
    legs.push_back({{"id", "leg-baseline"}, {"strategy", "fixture"}});
    legs.push_back(
        {{"id", "leg-candidate"}, {"strategy", "fixture"}, {"depends_on", {"leg-baseline"}}});
    return {{"revision", 1}, {"base_charter_revision", 1}, {"legs", legs}};
}

int run(const std::vector<std::string>& args, const fs::path& root, std::string& out) {
    std::ostringstream stdout_text;
    std::ostringstream stderr_text;
    const int rc = agent::run_research_cli(args, stdout_text, stderr_text, root.string());
    out = stdout_text.str();
    return rc;
}

nlohmann::json proposal_document() {
    nlohmann::json charter = charter_document();
    charter["revision"] = 2;
    charter["scope"] = "Read the fixture only.";
    return {{"revision", 1},
            {"base_charter_revision", 1},
            {"summary", "Narrow the scope"},
            {"charter", charter},
            {"impact", "Fewer runs to compare."},
            {"alternatives", {"Keep the current scope"}},
            {"objections", {"None observed"}}};
}

std::string digest_of(const fs::path& root, const std::string& id) {
    ResearchService service(root);
    return service.load(id).session->digest();
}

} // namespace

TEST(research_cli_start_status_and_json_envelope) {
    TempRoot temp;
    std::string out;
    const std::string charter = temp.write("charter.json", charter_document()).string();
    ASSERT_EQ(run({"start", "--charter", charter}, temp.root, out), 0);
    ASSERT_TRUE(out.find("awaiting approval") != std::string::npos);
    ASSERT_EQ(run({"status", "--research-id", "res-cache-prefill"}, temp.root, out), 0);
    ASSERT_TRUE(out.find("awaiting approval") != std::string::npos);
    ASSERT_EQ(
        run({"status", "--research-id", "res-cache-prefill", "--json-out", "-"}, temp.root, out),
        0);
    const nlohmann::json view = nlohmann::json::parse(out);
    ASSERT_TRUE(view.at("state") == "awaiting approval");
    ASSERT_EQ(view.at("charter_revision").get<std::uint32_t>(), 1u);
    ASSERT_TRUE(view.at("legs").empty());
}

TEST(research_cli_maps_domain_status_to_exit_codes) {
    TempRoot temp;
    std::string out;
    const std::string charter = temp.write("charter.json", charter_document()).string();
    ASSERT_EQ(run({"start", "--charter", charter}, temp.root, out), 0);
    ASSERT_EQ(run({"approve", "--research-id", "res-cache-prefill", "--revision", "1", "--digest",
                   "stale"},
                  temp.root, out),
              4);
    const std::string digest = digest_of(temp.root, "res-cache-prefill");
    ASSERT_EQ(run({"approve", "--research-id", "res-cache-prefill", "--revision", "1", "--digest",
                   digest},
                  temp.root, out),
              0);
    ASSERT_EQ(run({"status", "--research-id", "missing-session"}, temp.root, out), 5);
    ASSERT_EQ(run({"invent", "--research-id", "res-cache-prefill"}, temp.root, out), 2);
}

TEST(research_cli_plan_run_pause_resume_cancel) {
    TempRoot temp;
    std::string out;
    const std::string charter = temp.write("charter.json", charter_document()).string();
    ASSERT_EQ(run({"start", "--charter", charter}, temp.root, out), 0);
    const std::string digest = digest_of(temp.root, "res-cache-prefill");
    ASSERT_EQ(run({"approve", "--research-id", "res-cache-prefill", "--revision", "1", "--digest",
                   digest},
                  temp.root, out),
              0);
    const std::string plan = temp.write("plan.json", plan_document()).string();
    ASSERT_EQ(run({"plan", "--research-id", "res-cache-prefill", "--plan", plan}, temp.root, out),
              0);
    ASSERT_EQ(run({"run", "--research-id", "res-cache-prefill"}, temp.root, out), 0);
    ASSERT_EQ(run({"pause", "--research-id", "res-cache-prefill"}, temp.root, out), 0);
    ASSERT_EQ(run({"resume", "--research-id", "res-cache-prefill"}, temp.root, out), 0);
    ASSERT_EQ(
        run({"cancel", "--research-id", "res-cache-prefill", "--reason", "stop"}, temp.root, out),
        0);
    ASSERT_EQ(run({"legs", "--research-id", "res-cache-prefill"}, temp.root, out), 0);
    ASSERT_TRUE(out.find("leg leg-baseline") != std::string::npos);
}

TEST(research_cli_export_and_input_errors) {
    TempRoot temp;
    std::string out;
    const std::string charter = temp.write("charter.json", charter_document()).string();
    ASSERT_EQ(run({"start", "--charter", charter}, temp.root, out), 0);
    const fs::path dir = temp.root / "export";
    fs::create_directories(dir);
    ASSERT_EQ(
        run({"export", "--research-id", "res-cache-prefill", "--to", dir.string()}, temp.root, out),
        0);
    ASSERT_TRUE(fs::exists(dir / "res-cache-prefill-status.txt"));
    ASSERT_EQ(
        run({"export", "--research-id", "res-cache-prefill", "--to", dir.string()}, temp.root, out),
        3);
    ASSERT_EQ(run({"start", "--charter", (temp.root / "missing.json").string()}, temp.root, out),
              2);
}

TEST(research_cli_propose_and_decide) {
    TempRoot temp;
    std::string out;
    const std::string charter = temp.write("charter.json", charter_document()).string();
    ASSERT_EQ(run({"start", "--charter", charter}, temp.root, out), 0);
    const std::string digest = digest_of(temp.root, "res-cache-prefill");
    ASSERT_EQ(run({"approve", "--research-id", "res-cache-prefill", "--revision", "1", "--digest",
                   digest},
                  temp.root, out),
              0);
    nlohmann::json stale = proposal_document();
    stale["base_charter_revision"] = 0;
    const std::string stale_file = temp.write("stale.json", stale).string();
    ASSERT_EQ(run({"propose", "--research-id", "res-cache-prefill", "--proposal", stale_file},
                  temp.root, out),
              4);
    const std::string proposal = temp.write("proposal.json", proposal_document()).string();
    ASSERT_EQ(run({"propose", "--research-id", "res-cache-prefill", "--proposal", proposal},
                  temp.root, out),
              0);
    ASSERT_EQ(run({"decide", "--research-id", "res-cache-prefill", "--revision", "1", "--accept",
                   "--reason", "narrowed"},
                  temp.root, out),
              0);
    ASSERT_EQ(run({"decide", "--research-id", "res-cache-prefill", "--revision", "1", "--reject",
                   "--reason", "not now"},
                  temp.root, out),
              3);
}

TEST(research_cli_rejects_bad_inputs_and_preserves_existing_output) {
    TempRoot t;
    std::string out;
    ASSERT_EQ(run({"help"}, t.root, out), 0);
    ASSERT_TRUE(out.find("--allow-local") != std::string::npos);
    ASSERT_EQ(run({}, t.root, out), 2);
    ASSERT_EQ(run({"status", "--json-out", "-"}, t.root, out), 2);
    ASSERT_EQ(nlohmann::json::parse(out).at("exit_code").get<int>(), 2);
    ASSERT_EQ(run({"start", "--research-id", "a", "--study"}, t.root, out), 2);
    auto file = t.write("study.json", {{"strategy", "empirical"}, {"thresholds", {50, 105}}});
    const std::vector<std::string> create{"start", "--research-id", "a", "--study", file.string()};
    auto blocked = create;
    blocked.insert(blocked.end(), {"--json-out", file.string()});
    ASSERT_EQ(run(blocked, t.root, out), 6);
    ASSERT_FALSE(fs::exists(t.root / "a"));
    auto path = t.root / "answer.json";
    auto ok = create;
    ok.insert(ok.end(), {"--json-out", path.string()});
    ASSERT_EQ(run(ok, t.root, out), 0);
    ASSERT_TRUE(out.empty());
    ASSERT_TRUE(nlohmann::json::parse(std::ifstream(path)).at("ok").get<bool>());
    ASSERT_EQ(run({"inspect", "--research-id", "a"}, t.root, out), 0);
    ASSERT_FALSE(nlohmann::json::parse(out).at("approved").get<bool>());
    ASSERT_EQ(run({"review", "--research-id", "a"}, t.root, out), 3);
    ASSERT_EQ(run({"approve", "--research-id", "a", "--revision", "4294967297", "--digest", "x"},
                  t.root, out),
              2);
    ASSERT_EQ(run({"approve", "--research-id", "a", "--revision", "1"}, t.root, out), 2);
    ASSERT_EQ(run({"decide", "--research-id", "a", "--accept", "--reject"}, t.root, out), 2);
}

TEST(research_cli_rejects_malformed_or_ambiguous_studies) {
    TempRoot t;
    std::string out;
    const auto path = t.root / "input";
    const std::vector<std::string> start{"start", "--research-id", "trial", "--study",
                                         path.string()};
    for (
        const auto* raw :
        {"{", R"({"strategy":"empirical","thresholds":[1]})",
         R"({"strategy":"empirical","thresholds":[1.1,2]})", R"({"strategy":"unknown"})",
         R"({"strategy":"observational","question":"q","support":"a","contradict":"b","sources":[{"path":"../file","publisher":"p"}]})"}) {
        std::ofstream(path) << raw;
        ASSERT_EQ(run(start, t.root, out), 2);
    }
    std::ofstream(path) << std::string(kMaxCharterBytes + 1, 'x');
    ASSERT_EQ(run(start, t.root, out), 2);
    ASSERT_FALSE(fs::exists(t.root / "trial"));
}

namespace {
struct ResearchHome {
    const char* key;
    std::optional<std::string> prior;
    ResearchHome(const char* name, const fs::path& root) : key(name) {
        if (auto* value = std::getenv(key))
            prior = value;
        setenv(key, root.c_str(), 1);
    }
    ~ResearchHome() {
        if (prior)
            setenv(key, prior->c_str(), 1);
        else
            unsetenv(key);
    }
};

namespace web = agent::plugins::web;
struct SiteTransport final : web::WebTransport {
    fs::path root;
    int reads = 0;
    bool reserved = false;
    std::string url;
    int seconds = 0;
    int bytes = 0;
    std::optional<web::HttpResponse> get(const std::string&, int, int) override {
        throw std::logic_error("unexpected redirect-capable read");
    }
    std::optional<web::HttpResponse> get_exact(const std::string& target, int timeout,
                                               int limit) override {
        ++reads;
        reserved = AttemptLedger(root).open("site").size() == 1;
        url = target;
        seconds = timeout;
        bytes = limit;
        return web::HttpResponse{200, "Open"};
    }
};
} // namespace

TEST(research_cli_authorized_web_read_reserves_before_exact_fetch) {
    TempRoot t;
    ResearchHome config("XDG_CONFIG_HOME", t.root);
    ResearchHome state("XDG_STATE_HOME", t.root);
    agent::ScopedProjectRoot workspace(t.root.string());
    std::string url = "https://example.org/report";
    auto file =
        t.write("study.json",
                {{"strategy", "observational"},
                 {"question", "Is it open?"},
                 {"support", "Open"},
                 {"contradict", "Closed"},
                 {"sources", nlohmann::json::array({{{"url", url}, {"publisher", "city"}}})}});
    std::string out;
    ASSERT_EQ(run({"start", "--research-id", "site", "--study", file.string()}, t.root, out), 0);
    ASSERT_EQ(run({"approve", "--research-id", "site", "--revision", "1", "--digest",
                   digest_of(t.root, "site")},
                  t.root, out),
              0);
    ASSERT_EQ(run({"plan", "--research-id", "site", "--study", file.string()}, t.root, out), 0);
    ASSERT_EQ(run({"run", "--research-id", "site"}, t.root, out), 0);
    ResearchService service(t.root);
    auto token = service.review("site").value().token;
    SiteTransport transport;
    transport.root = t.root;
    auto read = [&] {
        return agent::research_host::step(service, "site", token, {"", url, "", ""}, transport);
    };
    auto path = t.root / "amber/plugins/web/web.conf";
    fs::create_directories(path.parent_path());
    std::ofstream(path) << "provider=off\n";
    ASSERT_FALSE(read().ok());
    ASSERT_EQ(transport.reads, 0);
    std::ofstream(path) << "provider=builtin\ntimeout_s=3\nmax_bytes=1024\n";
    ASSERT_TRUE(read().ok());
    ASSERT_FALSE(read().ok());
    ASSERT_EQ(transport.reads, 1);
    ASSERT_TRUE(transport.reserved);
    ASSERT_EQ(transport.url, url);
    ASSERT_EQ(transport.seconds, 3);
    ASSERT_EQ(transport.bytes, 1025);
    EvidenceRecord record;
    ASSERT_TRUE(EvidenceLedger(t.root).get("site", "source-1", record).ok());
    ASSERT_TRUE(record.access == EvidenceAccess::Available);
    ASSERT_EQ(record.locator, "web:" + url + " L1");
}

TEST(research_workspace_reviews_web_then_trusted_mcp_and_rechecks_policy) {
    TempRoot t;
    ResearchHome config("XDG_CONFIG_HOME", t.root);
    ResearchHome state("XDG_STATE_HOME", t.root);
    ResearchHome servers("AMBER_MCP_SERVERS", "echo");
    agent::ScopedProjectRoot workspace(t.root.string());
    std::string url = "https://example.org/report";
    ObservationStudy study{
        "Open?",
        "Open",
        "hello doc://greet",
        {{SourceKind::Web, url, "county"}, {SourceKind::Mcp, "doc://greet", "archive", "echo"}}};
    auto charter = study.charter("site").value();
    ResearchService service(t.root);
    ASSERT_TRUE(service.start(charter).ok());
    SiteTransport transport;
    transport.root = t.root;
    auto review = [&] { return tui::inspect_review(t.root, "site"); };
    auto confirm = [&](const auto& shown) {
        return tui::confirm_review(t.root, "site", shown, true, "", transport);
    };
    ASSERT_EQ(confirm(review()), "Charter approved");
    ASSERT_TRUE(service.adopt_plan("site", study.plan(), 0).ok());
    ASSERT_TRUE(service.start_execution("site").ok());
    auto web = review();
    ASSERT_TRUE(web.action == tui::StudyAction::Read);
    auto policy = fs::path(agent::Workspace::policy_path());
    fs::create_directories(policy.parent_path());
    std::ofstream(policy) << R"([{"tool":"web_fetch","level":"deny"}])";
    ASSERT_TRUE(confirm(web).find("Refused") != std::string::npos);
    ASSERT_EQ(transport.reads, 0);
    fs::remove(policy);
    ASSERT_TRUE(confirm(web).find("Read attempted") != std::string::npos);
    ASSERT_TRUE(confirm(web).find("changed") != std::string::npos);
    ASSERT_EQ(transport.reads, 1);
    ASSERT_EQ(transport.url, url);
    auto mcp = review();
    ASSERT_TRUE(confirm(mcp).find("Refused") != std::string::npos);
    auto server = t.root / "amber/mcp/echo.conf";
    fs::create_directories(server.parent_path());
    std::ofstream(server) << "type=stdio\ncommand="
                          << fs::absolute("tests/fixtures/mcp_echo").string()
                          << "\nenabled=1\ntrusted=1\n";
    ASSERT_TRUE(confirm(review()).find("Read attempted") != std::string::npos);
    EvidenceRecord record;
    ASSERT_TRUE(EvidenceLedger(t.root).get("site", "source-2", record).ok());
    ASSERT_TRUE(record.excerpt.find("hello doc://greet") != std::string::npos);
}

TEST(research_workspace_declines_disabled_and_superseded_charters) {
    TempRoot t;
    ResearchHome config("XDG_CONFIG_HOME", t.root);
    ResearchService service(t.root);
    auto charter = t.write("charter.json", charter_document());
    std::string out;
    const std::string id = "res-cache-prefill";
    ASSERT_EQ(run({"start", "--charter", charter.string(), "--research-id", id}, t.root, out), 0);
    const auto shown = tui::inspect_review(t.root, id);
    ASSERT_TRUE(shown.action == tui::StudyAction::Charter);
    auto path = t.root / "amber/plugins/research/plugin.conf";
    fs::create_directories(path.parent_path());
    std::ofstream(path) << "enabled=0\n";
    SiteTransport transport;
    auto confirm = [&] { return tui::confirm_review(t.root, id, shown, true, "", transport); };
    ASSERT_TRUE(tui::inspect_review(t.root, id).action == tui::StudyAction::None);
    ASSERT_TRUE(confirm().find("unavailable") != std::string::npos);
    ASSERT_FALSE(service.load(id).session->approval().has_value());
    fs::remove(path);
    ASSERT_TRUE(service.cancel(id, "withdrawn").ok());
    ASSERT_TRUE(confirm().find("changed") != std::string::npos);
    ASSERT_FALSE(service.load(id).session->approval().has_value());
}
