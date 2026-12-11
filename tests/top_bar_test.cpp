// The top rail's pure view model: tab layout, clock and health pulse. No
// ncurses, no terminal, so the arithmetic is asserted directly.

#include "tui/top_bar.h"
#include "tui/textutil.h"
#include "test_util.h"

#include <ctime>
#include <string>
#include <vector>

using tui::top_bar::Layout;
using tui::top_bar::Role;
using tui::top_bar::Tab;

namespace {

std::vector<Tab> two_tabs() {
    return {
        {1, "amber-agent", true, false, tui::top_bar::Attention::None},
        {2, "docs", false, false, tui::top_bar::Attention::None},
    };
}

const tui::top_bar::Span* find_role(const Layout& layout, Role role) {
    for (const auto& span : layout.spans)
        if (span.role == role)
            return &span;
    return nullptr;
}

int layout_width(const Layout& layout) {
    int width = 0;
    for (const auto& span : layout.spans)
        width += tui::text::display_cols(span.text);
    return width;
}

std::tm local_tm(int hour, int minute, int second) {
    std::tm tm{};
    tm.tm_year = 126; // 2026
    tm.tm_mon = 8;    // September
    tm.tm_mday = 12;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    tm.tm_isdst = -1;
    return tm;
}

} // namespace

TEST(top_bar_marks_the_app_and_the_active_tab) {
    const Layout layout = tui::top_bar::layout(two_tabs(), 80);
    ASSERT(layout.spans.size() >= 2u);
    // The mark is inset from the edge by one column: flush against it the glyph
    // reads as a rendering glitch rather than as a logo.
    ASSERT_EQ(layout.spans.front().text, std::string(" "));
    ASSERT_EQ(layout.spans[1].text, std::string("\u25c6"));
    ASSERT(layout.spans[1].role == Role::AppMark);

    const auto* active = find_role(layout, Role::ActiveTab);
    ASSERT(active != nullptr);
    ASSERT(active->text.find("amber-agent") != std::string::npos);
    ASSERT(layout.active_start > 0);
    // The tab owns a body span and a separate padded close-control span.
    ASSERT(layout.active_width == tui::text::display_cols(active->text) + 3);
}

TEST(top_bar_records_the_amber_marks_clickable_cell) {
    const Layout layout = tui::top_bar::layout(two_tabs(), 80);
    // The mark toggles the menu. It must be hit-testable where it is painted,
    // which is one column in from the edge -- not the margin beside it.
    ASSERT_EQ(layout.mark_col, 1);
    ASSERT_EQ(layout.mark_width, 1);
    ASSERT_EQ(tui::text::display_cols(layout.spans.front().text),
              static_cast<int>(layout.mark_col));
    // The first tab starts after the mark and the gap, so a click cannot land on
    // both.
    ASSERT(layout.hits.front().start > layout.mark_col + layout.mark_width);
}

TEST(top_bar_drops_the_mark_cell_when_the_rail_is_too_narrow) {
    // A rail one column wide paints only the margin: reporting a mark cell there
    // would let a click open the menu from a cell the glyph never reached.
    const Layout one = tui::top_bar::layout(two_tabs(), 1);
    ASSERT_EQ(one.mark_width, 0);
    const Layout two = tui::top_bar::layout(two_tabs(), 2);
    ASSERT_EQ(two.mark_col, 1);
    ASSERT_EQ(two.mark_width, 1);
}

TEST(top_bar_records_clickable_tab_hits) {
    const Layout layout = tui::top_bar::layout(two_tabs(), 80);
    ASSERT_EQ(layout.hits.size(), 2u);
    ASSERT_EQ(layout.hits[0].id, 1u);
    ASSERT_EQ(layout.hits[1].id, 2u);
    ASSERT_EQ(layout.hits[0].start, layout.active_start);
    ASSERT_EQ(layout.hits[0].width, layout.active_width);
    // The close target is the glyph plus the padding on either side, so it
    // starts two columns before the label ends and the `×` is not flush at the
    // tab edge.
    ASSERT_EQ(layout.hits[0].close_start, layout.hits[0].start + layout.hits[0].width - 3);
    ASSERT_EQ(layout.hits[0].close_width, 3);
    ASSERT_EQ(layout.hits[0].close_start + layout.hits[0].close_width,
              layout.hits[0].start + layout.hits[0].width);
    const auto* active = find_role(layout, Role::ActiveTab);
    ASSERT(active != nullptr);
    ASSERT_EQ(active->text.back(), ' ');
    for (const auto& hit : layout.hits) {
        ASSERT(hit.start > 0);
        ASSERT(hit.width > 0);
    }
}

// The padding around × was added to the hit geometry only: the glyph stayed
// inside the reverse-video tab span, so it still read as hanging off the tab
// edge, with no visible button around it. The painted close control must be its
// own span, with the same padded text and extent the mouse hit tests.
TEST(top_bar_close_control_shares_the_tab_style) {
    const Layout layout = tui::top_bar::layout(two_tabs(), 80);

    int x = 0;
    std::size_t hit = 0;
    std::size_t closes = 0;
    Role previous = Role::Separator;
    for (const auto& span : layout.spans) {
        if (span.text == " \u00d7 ") {
            ++closes;
            ASSERT(hit < layout.hits.size());
            // The hit region is the painted button, not a guess at the tab edge.
            ASSERT_EQ(layout.hits[hit].close_start, x);
            ASSERT_EQ(layout.hits[hit].close_width, 3);
            ASSERT(span.role == previous);
            ++hit;
        }
        x += tui::text::display_cols(span.text);
        previous = span.role;
    }
    ASSERT_EQ(closes, 2u);

    // No tab span still carries the glyph inside its reverse-video body.
    for (const auto& span : layout.spans)
        ASSERT(span.text.find("\u00d7") == std::string::npos || span.text == " \u00d7 ");
}

TEST(top_bar_marks_a_temporary_viewer) {
    std::vector<Tab> tabs = {
        {1, "amber", true, false, tui::top_bar::Attention::None, false},
        {2, "price it", false, false, tui::top_bar::Attention::None, true},
    };
    const Layout layout = tui::top_bar::layout(tabs, 80);
    const auto* temp = find_role(layout, Role::TemporaryTab);
    ASSERT(temp != nullptr);
    ASSERT(temp->text.find("\u21b3") != std::string::npos);
    ASSERT(temp->text.find("price it") != std::string::npos);
    const Layout ascii = tui::top_bar::layout(tabs, 80, false);
    const auto* ascii_temp = find_role(ascii, Role::TemporaryTab);
    ASSERT(ascii_temp != nullptr);
    ASSERT(ascii_temp->text.find('>') != std::string::npos);

    tabs[0].active = false;
    tabs[1].active = true;
    const Layout focused = tui::top_bar::layout(tabs, 80);
    ASSERT(find_role(focused, Role::TemporaryActive) != nullptr);
    ASSERT(find_role(focused, Role::TemporaryTab) == nullptr);
}

TEST(top_bar_tabs_have_terminal_cell_boundaries) {
    const Layout layout = tui::top_bar::layout(two_tabs(), 80);
    const auto* inactive = find_role(layout, Role::InactiveTab);
    ASSERT(inactive != nullptr);
    // Thin separators replace the old half-block side caps.
    ASSERT(inactive->text.find("\u2590") == std::string::npos);
    ASSERT(inactive->text.find("\u258c") == std::string::npos);
    ASSERT(inactive->text.find("\u2502") == 0);
    const auto ascii = tui::top_bar::layout(two_tabs(), 80, false);
    ASSERT_EQ(find_role(ascii, Role::InactiveTab)->text.front(), '|');
}

TEST(top_bar_ascii_fallback_is_one_column) {
    ASSERT_EQ(tui::top_bar::app_mark(false), std::string("*"));
    ASSERT_EQ(tui::text::display_cols(tui::top_bar::app_mark(false)), 1);
}

TEST(top_bar_keeps_the_active_tab_visible_when_narrow) {
    std::vector<Tab> tabs;
    for (int i = 1; i <= 8; ++i)
        tabs.push_back({static_cast<std::size_t>(i), "s" + std::to_string(i), i == 5, false,
                        tui::top_bar::Attention::None});
    const Layout layout = tui::top_bar::layout(tabs, 40);
    ASSERT(layout_width(layout) <= 40);
    ASSERT(layout.overflow > 0);
    ASSERT(layout.overflow_start >= 0);
    ASSERT_EQ(layout.overflow_start + layout.overflow_width, layout_width(layout));
    const auto* active = find_role(layout, Role::ActiveTab);
    ASSERT(active != nullptr);
    ASSERT(active->text.find("s5") != std::string::npos);
    bool saw_active_hit = false;
    for (const auto& hit : layout.hits)
        if (hit.id == 5)
            saw_active_hit = true;
    ASSERT(saw_active_hit);
}

TEST(top_bar_shrinks_titles_before_overflowing) {
    const Layout layout = tui::top_bar::layout(two_tabs(), 30);
    ASSERT_EQ(layout.overflow, 0);
    ASSERT(layout_width(layout) <= 30);
    const auto* active = find_role(layout, Role::ActiveTab);
    ASSERT(active != nullptr);
    ASSERT(active->text.find("\u2026") != std::string::npos);
}

TEST(top_bar_truncates_long_titles) {
    std::vector<Tab> tabs{{1, "a-very-long-session-title-that-must-not-push-the-clock", true, false,
                           tui::top_bar::Attention::None}};
    const Layout layout = tui::top_bar::layout(tabs, 80);
    ASSERT(layout_width(layout) <= 80);
    const auto* active = find_role(layout, Role::ActiveTab);
    ASSERT(active != nullptr);
    ASSERT(active->text.find("\u2026") != std::string::npos);
    ASSERT(tui::text::display_cols(active->text) <=
           tui::top_bar::tab_width(tui::top_bar::kTabMaxTitle, 1));
}

TEST(top_bar_shows_running_and_attention_markers) {
    std::vector<Tab> tabs{
        {1, "running", false, true, tui::top_bar::Attention::None},
        {2, "needs-you", false, false, tui::top_bar::Attention::NeedsInput},
        {3, "idle", false, false, tui::top_bar::Attention::None},
    };
    const Layout layout = tui::top_bar::layout(tabs, 100);
    const auto* running = find_role(layout, Role::RunningTab);
    const auto* attention = find_role(layout, Role::AttentionTab);
    ASSERT(running != nullptr);
    ASSERT(attention != nullptr);
    ASSERT(running->text.find("\u25d0") != std::string::npos);
    ASSERT(attention->text.find("!") != std::string::npos);
}

TEST(top_bar_marks_done_and_error_tabs) {
    std::vector<Tab> tabs{
        {1, "done", false, false, tui::top_bar::Attention::Done},
        {2, "error", false, false, tui::top_bar::Attention::Error},
    };
    const Layout layout = tui::top_bar::layout(tabs, 100);
    const auto* done = find_role(layout, Role::DoneTab);
    const auto* error = find_role(layout, Role::ErrorTab);
    ASSERT(done != nullptr);
    ASSERT(error != nullptr);
    ASSERT(done->text.find("\u25cf") != std::string::npos);
    ASSERT(error->text.find("\u2717") != std::string::npos);
    ASSERT_EQ(tui::top_bar::attention_glyph(false, tui::top_bar::Attention::Done),
              std::string("\u25cf"));
    ASSERT_EQ(tui::top_bar::attention_glyph(false, tui::top_bar::Attention::Error),
              std::string("\u2717"));
    ASSERT_EQ(tui::top_bar::attention_glyph(false, tui::top_bar::Attention::Error, false),
              std::string("x"));
}

TEST(top_bar_with_no_tabs_is_just_the_app_mark) {
    const Layout layout = tui::top_bar::layout({}, 80);
    ASSERT_EQ(layout.spans.size(), 2u);
    ASSERT(layout.spans.back().role == Role::AppMark);
    ASSERT_EQ(layout.active_start, -1);
    ASSERT_EQ(layout.active_width, 0);
}

TEST(top_bar_never_paints_wider_than_its_budget) {
    for (int width = 0; width <= 120; ++width) {
        const Layout layout = tui::top_bar::layout(two_tabs(), width);
        ASSERT(layout_width(layout) <= width);
    }
}

TEST(top_bar_clock_is_minutes_only) {
    std::tm tm = local_tm(9, 5, 7);
    ASSERT_EQ(tui::top_bar::clock_text(std::mktime(&tm)), std::string("09:05"));

    std::tm midnight = local_tm(0, 0, 0);
    ASSERT_EQ(tui::top_bar::clock_text(std::mktime(&midnight)), std::string("00:00"));

    std::tm last = local_tm(23, 59, 59);
    ASSERT_EQ(tui::top_bar::clock_text(std::mktime(&last)), std::string("23:59"));
}

TEST(top_bar_pulse_alternates_once_a_second) {
    ASSERT_TRUE(tui::top_bar::pulse_on(0));
    ASSERT_FALSE(tui::top_bar::pulse_on(1));
    ASSERT_TRUE(tui::top_bar::pulse_on(2));
}

// The beat has no glyph of its own: it is the clock's colon blinking, so it costs
// no columns and only moves while there is work to report.
TEST(top_bar_pulse_blinks_the_clock_colon) {
    ASSERT_EQ(tui::top_bar::pulse_clock("09:05", true), std::string("09:05"));
    ASSERT_EQ(tui::top_bar::pulse_clock("09:05", false), std::string("09 05"));
    ASSERT_EQ(tui::top_bar::pulse_clock("--:--", false), std::string("-- --"));
    ASSERT_EQ(tui::top_bar::pulse_clock("no colon", false), std::string("no colon"));
}

TEST(top_bar_tab_width_matches_the_painted_label) {
    const std::vector<Tab> tabs{{1, "abc", true, false, tui::top_bar::Attention::None}};
    const Layout layout = tui::top_bar::layout(tabs, 80, true);
    const auto* active = find_role(layout, Role::ActiveTab);
    ASSERT(active != nullptr);
    ASSERT_EQ(tui::text::display_cols(active->text) + 3, tui::top_bar::tab_width(3, 1));
}
