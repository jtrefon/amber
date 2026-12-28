#ifndef AMBER_TUI_RESEARCH_WORKSPACE_H
#define AMBER_TUI_RESEARCH_WORKSPACE_H
#include "tui/screen_view.h"
#include "tui/research_review.h"
#include <filesystem>
#include <future>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace tui {
using StudyRows = std::vector<std::pair<std::string, std::string>>;
StudyRows research_studies(const std::filesystem::path& root);
ScreenView research_detail(const std::filesystem::path& root, const std::string& id);
PaintedScreen paint_work(ScreenView& view, Size size, int selected);
class ResearchWorkspace {
public:
    explicit ResearchWorkspace(std::filesystem::path root);
    ResearchWorkspace(std::filesystem::path root, std::string project);
    void refresh();
    void open(const std::string& id);
    bool key(int ch);
    PaintedScreen paint(Size size);
    const StudyRows& studies() const { return studies_; }
    bool opened() const { return !id_.empty(); }

private:
    void begin_review();
    bool review_key(int ch);
    void choose(bool accept);
    void submit();
    void poll();
    void edit_reason(int ch);
    std::string controls() const;

    std::filesystem::path root_;
    std::string project_;
    std::optional<StudyReview> review_;
    enum class Mode { Review, Reason, Confirm };
    Mode mode_ = Mode::Review;
    std::string reason_;
    bool accept_ = false;
    bool at_end_ = false;
    std::future<std::string> pending_;
    StudyRows studies_;
    std::string id_;
    ScreenView detail_;
    int offset_ = 0;
};
} // namespace tui
#endif
