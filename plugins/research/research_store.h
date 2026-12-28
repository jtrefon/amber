#ifndef AGENT_PLUGINS_RESEARCH_STORE_H
#define AGENT_PLUGINS_RESEARCH_STORE_H

// Durable snapshot of one research session. The directory is the caller's
// private workspace root; the research id is the only path component. The
// snapshot is checksummed, replaced atomically, and refused when another
// writer already holds the lock. A missing snapshot is not a new session.
// Evidence blobs stay out of this file; they are a separate store.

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

// Deterministic crash points around the atomic rename. None is the only
// production path. BeforeRename reports failure with the previous snapshot
// untouched. AfterRename reports failure after the new snapshot is in place,
// because the rename is the commit and the directory sync is the acknowledgement.
enum class SnapshotFault { None, BeforeRename, AfterRename };

class ResearchStore {
public:
    explicit ResearchStore(std::filesystem::path root, SnapshotFault fault = SnapshotFault::None);

    DomainResult save(const ResearchSession& session) const;
    StoredResearch load(std::string_view id) const;

    // Observe an existing store without creating even the writer lock.
    StoredResearch inspect(std::string_view id) const;

private:
    StoredResearch load_snapshot(std::string_view id, bool observing) const;
    static const char* resume_name(ResearchSession::ResumeKind kind) noexcept;
    static bool named_resume(const std::string& name, ResearchSession::ResumeKind& kind);
    static std::string encode(const ResearchSession& session);
    static bool fill_records(const nlohmann::json& payload, ResearchSession& session,
                             DomainResult& error);
    static bool fill_enums(const nlohmann::json& payload, ResearchSession& session);
    static bool planless_execution(const ResearchSession& session) noexcept;
    static StoredResearch decode(const std::string& bytes);

    std::filesystem::path root_;
    SnapshotFault fault_ = SnapshotFault::None;
};

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_STORE_H
