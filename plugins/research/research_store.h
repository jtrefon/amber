#ifndef AGENT_PLUGINS_RESEARCH_STORE_H
#define AGENT_PLUGINS_RESEARCH_STORE_H

// Durable snapshot of one research session. The directory is the caller's
// private workspace root; the research id is the only path component. The
// snapshot is checksummed, replaced atomically, and refused when another
// writer already holds the lock. A missing snapshot is not a new session.

#include "plugins/research/research_domain.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace agent::plugins::research {

inline constexpr std::size_t kMaxSnapshotBytes = 4u * 1024u * 1024u;
inline constexpr const char* kSnapshotName = "snapshot.json";
inline constexpr const char* kWriterLockName = "writer.lock";

struct StoredResearch {
    DomainResult result;
    std::optional<ResearchSession> session;
};

class ResearchStore {
public:
    explicit ResearchStore(std::filesystem::path root);

    DomainResult save(const ResearchSession& session) const;
    StoredResearch load(std::string_view id) const;

private:
    static const char* resume_name(ResearchSession::ResumeKind kind) noexcept;
    static bool named_resume(const std::string& name, ResearchSession::ResumeKind& kind);
    static std::string encode(const ResearchSession& session);
    static bool fill_records(const nlohmann::json& payload, ResearchSession& session,
                             DomainResult& error);
    static bool fill_enums(const nlohmann::json& payload, ResearchSession& session);
    static StoredResearch decode(const std::string& bytes);

    std::filesystem::path root_;
};

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_STORE_H
