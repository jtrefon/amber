#ifndef AGENT_PLUGINS_RESEARCH_FILES_H
#define AGENT_PLUGINS_RESEARCH_FILES_H

#include <filesystem>
#include <cstdint>
#include <string>
#include <optional>

namespace agent::plugins::research {

// Reads only study/.wall and study/attempts/<file>. Empty means unavailable.
std::string read_ledger_file(const std::filesystem::path& path);

std::optional<std::uint64_t> storage_used(const std::filesystem::path& dir, std::uint64_t budget);
bool fits_storage(const std::filesystem::path& dir, std::uint64_t budget, std::uint64_t extra);

// Publishes bytes at path exactly once. A path that already exists is left
// unchanged and the call returns false.
bool commit_exclusive(const std::filesystem::path& path, const std::string& bytes);

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_FILES_H
