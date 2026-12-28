#include "plugins/research/research_sources.h"
#include "agent/mcp_tools.h"
#include "agent/workspace.h"
#include "plugins/web/web_client.h"

#include <algorithm>
#include <array>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace agent::plugins::research {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
// Reuse workspace policy, then walk each component by descriptor to keep
// symlink replacement from changing the approved file during the read.
std::optional<std::string> read_local(const std::string& name) {
    std::string resolved, error;
    if (!Workspace::confine(name, resolved, error))
        return std::nullopt;
    int fd = ::open(Workspace::workspace_root().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return std::nullopt;
    for (const auto& part : fs::path(name)) {
        const int next = ::openat(fd, part.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        ::close(fd);
        if (next < 0)
            return std::nullopt;
        fd = next;
    }
    struct stat info {};
    std::array<char, kMaxSource + 1> bytes{};
    const bool regular =
        ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size <= kMaxSource;
    const auto n = regular ? ::read(fd, bytes.data(), bytes.size()) : -1;
    ::close(fd);
    if (n <= 0 || n != info.st_size)
        return std::nullopt;
    return std::string(bytes.data(), static_cast<std::size_t>(n));
}

} // namespace

bool permits_observation(const Tool& tool, const json& args) {
    return tool.is_read_only() && !tool.requires_approval(args);
}

std::optional<std::string> read_source(const ObservationSource& s, const ObservationAccess& access,
                                       std::string& reason) {
    reason = "Source lacks a current host grant.";
    const auto permitted = [&](const ObservationSource& grant) {
        return std::tie(grant.kind, grant.locator, grant.publisher, grant.server) ==
               std::tie(s.kind, s.locator, s.publisher, s.server);
    };
    if (!std::any_of(access.approved.begin(), access.approved.end(), permitted))
        return std::nullopt;
    reason = "Approved source is unavailable.";
    if (s.kind == SourceKind::Local)
        return read_local(s.locator);
    if (s.kind == SourceKind::Web && access.web) {
        auto response = access.web->get_exact(s.locator, 10, kMaxSource + 1);
        if (response && response->status == 200)
            return response->body;
    }
    if (s.kind == SourceKind::Mcp) {
        auto* manager = access.connect_mcp ? access.connect_mcp() : access.mcp;
        if (!manager)
            return std::nullopt;
        auto tool = agent::make_read_resource_tool(*manager);
        const Json args = {{"server", s.server}, {"uri", s.locator}};
        if (!permits_observation(*tool, args))
            return std::nullopt;
        const auto response = tool->execute(args);
        if (response.ok)
            return response.output;
    }
    return std::nullopt;
}
} // namespace agent::plugins::research
