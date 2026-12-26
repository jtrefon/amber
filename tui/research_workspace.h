#ifndef AMBER_TUI_RESEARCH_WORKSPACE_H
#define AMBER_TUI_RESEARCH_WORKSPACE_H
#include "tui/screen_view.h"
#include <filesystem>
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
    void refresh();
    void open(const std::string& id);
    bool key(int ch);
    PaintedScreen paint(Size size);
    const StudyRows& studies() const { return studies_; }
    bool opened() const { return !id_.empty(); }

private:
    std::filesystem::path root_;
    StudyRows studies_;
    std::string id_;
    ScreenView detail_;
    int offset_ = 0;
};
} // namespace tui
#endif
