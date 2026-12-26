#include "research_access.h"

#include "agent/config.h"
#include "agent/mcp_config.h"
#include "agent/plugin_runtime.h"
#include "agent/policy.h"
#include "agent/workspace.h"
#include "plugins/web/web_plugin.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <tuple>

namespace agent::research_host {
using namespace plugins::research;
using Json = nlohmann::json;
namespace fs = std::filesystem;
std::optional<ObservationSource> next_source(const ResearchSession& s, const ResearchReview& r) {
    if (s.charter().evaluator != "observation-v1" || r.action != ReviewAction::Continue)
        return std::nullopt;
    const auto scope = Json::parse(s.charter().scope);
    const auto& sources = scope.at("sources");
    if (r.evidence.size() >= sources.size())
        return std::nullopt;
    const auto& row = sources.at(r.evidence.size());
    return ObservationSource{row.at(0).get<SourceKind>(), row.at(1).get<std::string>(),
                             row.at(2).get<std::string>(), row.at(3).get<std::string>()};
}

namespace {
bool rules_allow(const Json& rules, const std::string& tool) {
    return std::all_of(rules.begin(), rules.end(), [&](const Json& rule) {
        if (!rule.is_object() || !rule.contains("tool") || !rule.contains("level") ||
            !rule.at("tool").is_string() || !rule.at("level").is_string())
            return false;
        return rule.at("tool") != tool ||
               policy_level_from_name(rule.at("level").get<std::string>()) !=
                   PolicyLevel::AlwaysDeny;
    });
}

bool allowed(const std::string& plugin, const std::string& tool) {
    if (!fs::path(global_config_dir()).is_absolute() || !bundled_plugin_enabled(plugin))
        return false;
    const auto path = Workspace::policy_path();
    if (!fs::exists(path))
        return true;
    if (!fs::is_regular_file(fs::symlink_status(path)))
        return false;
    std::ifstream in(path);
    if (!in)
        return false;
    const auto rules = Json::parse(in, nullptr, false);
    if (!rules.is_array())
        return false;
    return rules_allow(rules, tool);
}

bool enabled_for_run(const std::string& name) {
    const char* filter = std::getenv("AMBER_MCP_SERVERS");
    if (!filter || !*filter)
        return true;
    std::istringstream names(filter);
    std::string item;
    while (std::getline(names, item, ',')) {
        if (item == name)
            return true;
    }
    return false;
}

bool https(const std::string& url) {
    std::string error;
    const auto leaf = url.substr(url.find_last_of('/') + 1);
    return leaf != "." && leaf != ".." && url.rfind("https://", 0) == 0 &&
           plugins::web::safe_web_url(url, error) &&
           url.find_first_of("@?#\\") == std::string::npos &&
           url.find("/../") == std::string::npos && url.find("/./") == std::string::npos;
}

std::optional<McpServerConfig> trusted_server(const std::string& name) {
    if (!allowed("mcp", "read_resource") || !enabled_for_run(name))
        return std::nullopt;
    // A project overlay must never inherit trust from a global transport.
    if (fs::exists(fs::path(Workspace::local_dir()) / "mcp" / (name + ".conf")))
        return std::nullopt;
    auto servers = global_mcp_servers();
    auto found = servers.find(name);
    if (found == servers.end())
        return std::nullopt;
    auto& config = found->second;
    if (!config.enabled || !config.trusted || !config.error.empty())
        return std::nullopt;
    if (config.type == "stdio" && !fs::path(config.command).is_absolute())
        return std::nullopt;
    if (config.type == "http" && !https(config.url))
        return std::nullopt;
    config.timeout_s = std::min(config.timeout_s, 10);
    return config;
}

// Preserve the web plugin's tighter limits. Read one surplus byte to
// distinguish an oversized body from an exact fit.
class WebRead final : public plugins::web::WebTransport {
public:
    WebRead(plugins::web::WebTransport& transport, const plugins::web::WebSettings& settings)
        : transport_(transport), timeout_(settings.timeout_s), max_bytes_(settings.max_bytes) {}
    std::optional<plugins::web::HttpResponse> get(const std::string&, int, int) override {
        return std::nullopt;
    }
    std::optional<plugins::web::HttpResponse> get_exact(const std::string& url, int timeout,
                                                        int limit) override {
        auto reply =
            transport_.get_exact(url, std::min(timeout, timeout_), std::min(limit, max_bytes_ + 1));
        if (reply && reply->body.size() > static_cast<std::size_t>(max_bytes_))
            return std::nullopt;
        return reply;
    }

private:
    plugins::web::WebTransport& transport_;
    int timeout_;
    int max_bytes_;
};

bool matches(const ObservationSource& source, const Grant& grant) {
    Grant expected;
    switch (source.kind) {
    case SourceKind::Local:
        expected.local = source.locator;
        break;
    case SourceKind::Web:
        expected.web = source.locator;
        break;
    case SourceKind::Mcp:
        expected.server = source.server;
        expected.resource = source.locator;
        break;
    }
    return std::tie(expected.local, expected.web, expected.server, expected.resource) ==
           std::tie(grant.local, grant.web, grant.server, grant.resource);
}

DomainResult remote(ResearchService& service, const std::string& id, const std::string& token,
                    const ObservationSource& source, plugins::web::WebTransport& web) {
    if (source.kind == SourceKind::Web) {
        if (!allowed("web", "web_fetch") || !https(source.locator))
            return DomainResult::refused("web source denied by host policy");
        const auto settings = plugins::WebPlugin::configured_settings();
        if (settings.provider != "builtin")
            return DomainResult::refused("built-in web access is disabled");
        WebRead read(web, settings);
        return service.act(id, token, {{source}, &read});
    }
    auto config = trusted_server(source.server);
    if (!config)
        return DomainResult::refused(
            "MCP requires an enabled, trusted global server without a project override");
    ServerManager manager({{source.server, *config}});
    ObservationAccess access{{source}};
    access.connect_mcp = [&]() -> ServerManager* {
        if (!manager.connect(source.server).empty())
            return nullptr;
        return &manager;
    };
    return service.act(id, token, access);
}
} // namespace

DomainResult step(ResearchService& service, const std::string& id, const std::string& token,
                  const Grant& grant, plugins::web::WebTransport& web) {
    auto stored = service.load(id);
    auto review = service.review(id);
    if (!stored.session || !review || review->token != token)
        return DomainResult::stale("review no longer matches study");
    if (review->action != ReviewAction::Continue)
        return DomainResult::refused("review does not authorize a step");
    auto source = next_source(*stored.session, *review);
    if (!source) {
        if (!grant.local.empty() || !grant.web.empty() || !grant.server.empty() ||
            !grant.resource.empty())
            return DomainResult::invalid("no source requested");
        return service.act(id, token, {});
    }
    if (!matches(*source, grant))
        return DomainResult::refused("grant exactly the source named by review");
    if (source->kind == SourceKind::Local)
        return service.act(id, token, {{*source}});
    return remote(service, id, token, *source, web);
}
} // namespace agent::research_host
