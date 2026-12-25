#ifndef AMBER_RESEARCH_SOURCES_H
#define AMBER_RESEARCH_SOURCES_H

#include "plugins/research/research_observation.h"
#include "agent/tool.h"

namespace agent::plugins::research {
inline constexpr int kMaxSource = 65536;
std::optional<std::string> read_source(const ObservationSource& source,
                                       const ObservationAccess& access, std::string& reason);
bool permits_observation(const Tool& tool, const json& args);
} // namespace agent::plugins::research
#endif
