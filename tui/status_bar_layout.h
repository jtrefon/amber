#ifndef AMBER_TUI_STATUS_BAR_LAYOUT_H
#define AMBER_TUI_STATUS_BAR_LAYOUT_H

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "agent/extensions.h"

// L1 (pure): status-bar width arbitration. The painter draws what this decides;
// nothing here touches ncurses.
namespace tui::status_bar_layout {

inline constexpr int kContextReadoutCols = 14;
inline constexpr int kContextLabelCols = 5;
inline constexpr int kContextFrameCols = kContextLabelCols + 3;
inline constexpr int kContextCompactCols = kContextReadoutCols + kContextLabelCols;
inline constexpr int kContextMinCols = kContextReadoutCols + kContextFrameCols + 6;

// One registered status segment, as the layout sees it.
struct Segment {
    std::string text;
    int pair = 0;
    int drop = 0;
    agent::StatusAlign align = agent::StatusAlign::Left;
    // The contribution's id. The painter uses it to treat one segment specially
    // (the top rail blinks the clock's colon as its pulse); layout ignores it.
    std::string id;
    // Painted in order when set. Empty means the whole `text` uses `pair`.
    struct Span {
        std::string text;
        int pair = 0;
        Span() = default;
        Span(std::string text_in, int pair_in) : text(std::move(text_in)), pair(pair_in) {}
    };
    std::vector<Span> spans;

    Segment() = default;
    Segment(std::string text_in, int pair_in, int drop_in, agent::StatusAlign align_in,
            std::string id_in)
        : text(std::move(text_in)), pair(pair_in), drop(drop_in), align(align_in),
          id(std::move(id_in)) {}
};

// The scroll badge's value: percent UP from the live edge, because scroll_top
// counts from the top of the buffer (the live edge is max_top). 0 at the live
// edge, 100 at the top of the buffer, -1 when everything fits.
int scroll_pct(int scroll_top, int max_top);

// Fixed-width global queue slot; zero is visible but subdued by the painter.
std::string queue_text(std::size_t queued);

// Space for the fill after the label, two end caps and numerical readout.
int gauge_cells(int available, int readout_cols);

struct Plan {
    std::vector<Segment> left;  // surviving left-aligned segments, in order
    std::vector<Segment> right; // surviving right-aligned segments, in order
    int right_cols = 0;         // display width of the surviving right zone
    int budget = 0;             // columns the left zone may use
};

// Split by alignment and drop the highest-drop segments until the left zone
// fits `budget` -- the whole row minus the right zone and the column that
// separates them. The context gauge always occupies its minimum width: an
// unknown window is a state to show ("ctx —"), not an empty slot, and reserving
// it keeps the bar from jumping when a window is detected mid-session.
// The fill yields to the active model/profile before that segment is dropped.
Plan plan(std::vector<Segment> segments, int width);

} // namespace tui::status_bar_layout

#endif // AMBER_TUI_STATUS_BAR_LAYOUT_H
