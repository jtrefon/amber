#ifndef AMBER_TUI_RESEARCH_REVIEW_H
#define AMBER_TUI_RESEARCH_REVIEW_H
#include "tui/screen_view.h"
#include <filesystem>
#include <string>

namespace agent::plugins::web {
class WebTransport;
}

namespace tui {
enum class StudyAction { None, Charter, Read, Proposal, Conclude, Stop };

struct StudyReview {
    ScreenView screen;
    StudyAction action = StudyAction::None;
    std::string binding;
};

StudyReview inspect_review(const std::filesystem::path& root, const std::string& id);
std::string confirm_review(const std::filesystem::path& root, const std::string& id,
                           const StudyReview& shown, bool accept, const std::string& reason,
                           agent::plugins::web::WebTransport& web);
} // namespace tui
#endif
