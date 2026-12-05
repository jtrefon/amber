#ifndef AGENT_PLUGINS_RESEARCH_FILES_H
#define AGENT_PLUGINS_RESEARCH_FILES_H

#include <filesystem>
#include <string>

namespace agent::plugins::research {

// Publishes bytes at path exactly once. A path that already exists is left
// unchanged and the call returns false.
bool commit_exclusive(const std::filesystem::path& path, const std::string& bytes);

} // namespace agent::plugins::research

#endif // AGENT_PLUGINS_RESEARCH_FILES_H
