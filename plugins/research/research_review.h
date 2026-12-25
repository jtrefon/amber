#ifndef AMBER_RESEARCH_REVIEW_H
#define AMBER_RESEARCH_REVIEW_H
#include <string>
#include <vector>

namespace agent::plugins::research {
enum class ReviewAction { Continue, Replan, Pivot, Conclude, Stop };

struct ResearchReview {
    bool evidence_complete = false;
    ReviewAction action = ReviewAction::Stop;
    std::string reason;
    std::string uncertainty;
    std::vector<std::string> evidence;
    std::vector<std::string> gaps;
    std::vector<std::string> counterevidence;
    std::vector<std::string> alternatives;
    std::string token;
};
} // namespace agent::plugins::research
#endif
