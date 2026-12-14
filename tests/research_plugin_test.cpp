// R5 research plugin: the command namespace, panel and status segment. The
// plugin takes an injected root so the handlers can be driven without touching
// the user's state, and every branch of the surface is exercised here.

#include "plugins/research/research_plugin.h"
#include "plugins/research/research_service.h"
#include "test_util.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace agent;
using namespace agent::plugins;
using agent::plugins::research::ResearchService;
namespace fs = std::filesystem;

namespace {

class TempRoot {
public:
    TempRoot() : root(fs::temp_directory_path() / "amber-research-plugin-test") {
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
    legs.push_back({});
    nlohmann::json second = {{"id", "leg-candidate"}, {"strategy", "fixture"}};
    second["depends_on"] = {"leg-baseline"};
    legs[1] = second;
    return {{"revision", 1}, {"base_charter_revision", 1}, {"legs", legs}};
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

} // namespace

TEST(research_plugin_capabilities_are_commands_panel_and_segment) {
    TempRoot temp;
    ResearchPlugin plugin(temp.root);
    std::vector<std::unique_ptr<Capability>> caps = plugin.capabilities();
    ASSERT_EQ(caps.size(), 3u);
    ASSERT_EQ(caps[0]->name(), "research");
    ASSERT_EQ(caps[1]->name(), "research");
    ASSERT_EQ(caps[2]->name(), "research");
}

TEST(research_plugin_command_spec_binds_every_leaf) {
    TempRoot temp;
    ResearchPlugin plugin(temp.root);
    CommandSpec spec = plugin.command_spec();
    ASSERT_EQ(spec.name, "research");
    ASSERT_EQ(spec.handlers.size(), 13u);
    ASSERT_TRUE(spec.subtree.contains("status"));
    ASSERT_TRUE(spec.subtree.contains("propose"));
    ASSERT_TRUE(spec.subtree.contains("decide"));
    ASSERT_TRUE(spec.handlers.count("export") == 1);
}

TEST(research_plugin_drives_a_session_and_renders_it) {
    TempRoot temp;
    ResearchPlugin plugin(temp.root);
    CommandSpec spec = plugin.command_spec();
    ASSERT_TRUE(plugin.status_text().empty());
    ASSERT_TRUE(plugin.panel_spec().lines(80).front().find("no research session yet") !=
                std::string::npos);

    const std::string charter = temp.write("charter.json", charter_document()).string();
    ASSERT_TRUE(spec.handlers.at("start")(charter).find("awaiting approval") != std::string::npos);
    ASSERT_TRUE(plugin.status_text().find("res-cache-prefill") != std::string::npos);
    ASSERT_TRUE(plugin.panel_spec().lines(80).front().find("research res-cache-prefill") !=
                std::string::npos);
    ASSERT_TRUE(spec.handlers.at("status")("").find("awaiting approval") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("inspect")("").find("question:") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("legs")("").find("no plan adopted") != std::string::npos);

    ResearchService service(temp.root);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(spec.handlers.at("approve")("1 " + digest).find("approved") != std::string::npos);
    const std::string plan = temp.write("plan.json", plan_document()).string();
    ASSERT_TRUE(spec.handlers.at("plan")(plan).find("adopted") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("run")("").find("executing") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("pause")("").find("paused") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("resume")("").find("resumed") != std::string::npos);
    const std::string proposal = temp.write("proposal.json", proposal_document()).string();
    ASSERT_TRUE(spec.handlers.at("propose")(proposal).find("proposed") != std::string::npos);
    ASSERT_TRUE(spec.handlers.at("decide")("1 accept narrowed").find("accepted") !=
                std::string::npos);
    const fs::path dir = temp.root / "export";
    fs::create_directories(dir);
    ASSERT_TRUE(spec.handlers.at("export")(dir.string()).find("exported") != std::string::npos);
    plugin.tick();
    ASSERT_TRUE(spec.handlers.at("cancel")("stop").find("cancelled") != std::string::npos);

    plugin.shutdown();
    ASSERT_TRUE(plugin.status_text().empty());
    ASSERT_TRUE(plugin.panel_spec().lines(80).front().find("no research session yet") !=
                std::string::npos);
}

TEST(research_plugin_renders_a_proposal_and_recreates_after_shutdown) {
    TempRoot temp;
    ResearchPlugin plugin(temp.root);
    CommandSpec spec = plugin.command_spec();
    ASSERT_TRUE(spec.handlers.at("start")(temp.write("charter.json", charter_document()).string())
                    .find("awaiting approval") != std::string::npos);
    ResearchService service(temp.root);
    const std::string digest = service.load("res-cache-prefill").session->digest();
    ASSERT_TRUE(spec.handlers.at("approve")("1 " + digest).find("approved") != std::string::npos);
    ASSERT_TRUE(
        spec.handlers.at("propose")(temp.write("proposal.json", proposal_document()).string())
            .find("proposed") != std::string::npos);

    const std::vector<std::string> lines = plugin.panel_spec().lines(80);
    bool has_proposal = false;
    for (const std::string& line : lines)
        has_proposal = has_proposal || line.rfind("proposal rev", 0) == 0;
    ASSERT_TRUE(has_proposal);
    ASSERT_TRUE(plugin.status_text().find("res-cache-prefill") != std::string::npos);

    plugin.shutdown();
    ASSERT_TRUE(spec.handlers.at("status")("").rfind("error:", 0) == 0);
}
