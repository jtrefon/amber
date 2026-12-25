#ifndef AMBER_RESEARCH_EMPIRICAL_H
#define AMBER_RESEARCH_EMPIRICAL_H

#include "plugins/research/research_domain.h"
#include "plugins/research/research_review.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace agent::plugins::research {

// Candidate data can only replace a threshold in a disposable classifier.
// The trusted caller owns the research root and measures cumulative elapsed time.
class ThresholdExperiment {
public:
    ThresholdExperiment(int first, int second) : thresholds_{first, second} {}
    ResearchCharter charter(const std::string& id) const;
    static ResearchPlan plan();
    static std::optional<ResearchReview> assess(const std::filesystem::path& root,
                                                const ResearchSession& session);
    DomainResult step(const std::filesystem::path& root, const std::string& id,
                      std::optional<std::uint64_t> elapsed_seconds) const;

private:
    std::array<int, 2> thresholds_;
};

} // namespace agent::plugins::research

#endif
