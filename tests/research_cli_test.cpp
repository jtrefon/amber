// R5 research CLI: the structured surface amber-cli --research <verb>. Every
// case drives the real entry point against a temp root, so exit codes and the
// JSON envelope are pinned, not inferred.

#include "plugins/research/research_cli.h"
#include "plugins/research/research_service.h"
#include "test_util.h"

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
