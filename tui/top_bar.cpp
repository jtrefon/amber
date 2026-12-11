#include "tui/top_bar.h"

#include "tui/textutil.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace tui::top_bar {

namespace {

// The close control: the space left of the glyph, the glyph, and the trailing
// pad. A one-cell target at the tab edge was nearly impossible to hit.
constexpr int kCloseTargetWidth = 3;

std::string close_glyph(bool utf8) {
    return utf8 ? "\u00d7" : "x";
}

std::string truncate_cols(const std::string& s, int max_cols, bool utf8) {
    if (max_cols <= 0)
        return {};
    if (text::display_cols(s) <= max_cols)
        return s;
    const std::string tail = utf8 ? "\u2026" : "...";
    const int tail_w = text::display_cols(tail);
    if (max_cols < tail_w)
        return {};
    const int budget = max_cols - tail_w;
    int cols = 0;
    std::size_t end = 0;
    while (end < s.size()) {
        const std::size_t adv = text::utf8_len(s, end);
        const std::string cp = s.substr(end, adv);
        const int w = text::display_cols(cp);
        if (cols + w > budget)
            break;
        cols += w;
        end += adv;
    }
    return s.substr(0, end) + tail;
}

std::string temporary_mark(bool temporary, bool utf8) {
    if (!temporary)
        return {};
    // A child arrow: this window is a viewer, not a session. ASCII keeps one
    // column so the rail's width arithmetic does not depend on the locale.
    return utf8 ? "\u21b3 " : "> ";
}

std::string tab_body(const Tab& tab, int index, int title_cols, bool utf8) {
    const std::string title =
        truncate_cols(tab.title.empty() ? "chat" : tab.title, title_cols, utf8);
    const std::string marker = attention_glyph(tab.running, tab.attention, utf8);
    // A single terminal-cell divider distinguishes adjacent labels without
    // consuming another row. The close control shares the tab's style.
    return (utf8 ? "\u2502" : "|") + std::to_string(index) + " " +
           temporary_mark(tab.temporary, utf8) + title + " " + marker;
}

std::string close_label(bool utf8) {
    return " " + close_glyph(utf8) + " ";
}

Role temporary_role(const Tab& tab) {
    if (tab.attention == Attention::NeedsInput)
        return Role::AttentionTab;
    if (tab.attention == Attention::Error)
        return Role::ErrorTab;
    return tab.active ? Role::TemporaryActive : Role::TemporaryTab;
}

Role tab_role(const Tab& tab) {
    if (tab.temporary)
        return temporary_role(tab);
    if (tab.active)
        return Role::ActiveTab;
    switch (tab.attention) {
    case Attention::NeedsInput:
        return Role::AttentionTab;
    case Attention::Error:
        return Role::ErrorTab;
    case Attention::Done:
        return Role::DoneTab;
    case Attention::None:
        break;
    }
    return tab.running ? Role::RunningTab : Role::InactiveTab;
}

int index_digits(int index) {
    return static_cast<int>(std::to_string(index).size());
}

struct Labels {
    std::vector<std::string> text;
    std::vector<int> width;
};

Labels build_labels(const std::vector<Tab>& tabs, int title_cols, bool utf8) {
    Labels labels;
    labels.text.reserve(tabs.size());
    labels.width.reserve(tabs.size());
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        labels.text.push_back(tab_body(tabs[i], static_cast<int>(i) + 1, title_cols, utf8));
        labels.width.push_back(text::display_cols(labels.text.back()) + kCloseTargetWidth);
    }
    return labels;
}

int total_width(const std::vector<int>& widths) {
    int total = 0;
    for (int w : widths)
        total += w;
    return total;
}

Labels fit_all_titles(const std::vector<Tab>& tabs, int width, int used, bool utf8) {
    int title_cols = kTabMaxTitle;
    Labels labels = build_labels(tabs, title_cols, utf8);
    while (used + total_width(labels.width) > width && title_cols > kTabMinTitle) {
        --title_cols;
        labels = build_labels(tabs, title_cols, utf8);
    }
    return labels;
}

std::size_t active_index(const std::vector<Tab>& tabs) {
    for (std::size_t i = 0; i < tabs.size(); ++i)
        if (tabs[i].active)
            return i;
    return 0;
}

void append_all(Layout& out, const std::vector<Tab>& tabs, const Labels& labels, int used,
                bool utf8) {
    int x = used;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        out.spans.push_back({labels.text[i], tab_role(tabs[i])});
        out.spans.push_back({close_label(utf8), tab_role(tabs[i])});
        out.hits.push_back({tabs[i].id, x, labels.width[i], x + labels.width[i] - kCloseTargetWidth,
                            kCloseTargetWidth});
        if (tabs[i].active) {
            out.active_start = x;
            out.active_width = labels.width[i];
        }
        x += labels.width[i];
    }
}

void expand_active(Labels& labels, const std::vector<Tab>& tabs, std::size_t active, int available,
                   bool utf8) {
    const int digits = index_digits(static_cast<int>(active) + 1);
    if (available < 6 + digits)
        return;
    const int title_cols = std::clamp(available - 6 - digits, kTabMinTitle, kTabMaxTitle);
    labels.text[active] = tab_body(tabs[active], static_cast<int>(active) + 1, title_cols, utf8);
    labels.width[active] = text::display_cols(labels.text[active]) + kCloseTargetWidth;
}

std::vector<std::size_t> choose_shown(const std::vector<Tab>& tabs, const Labels& labels,
                                      std::size_t active, int width, int used, int reserve) {
    std::vector<std::size_t> shown{active};
    int shown_w = labels.width[active];
    std::size_t lo = active;
    std::size_t hi = active;
    while (true) {
        bool grew = false;
        if (hi + 1 < tabs.size() && used + shown_w + labels.width[hi + 1] + reserve <= width) {
            ++hi;
            shown.push_back(hi);
            shown_w += labels.width[hi];
            grew = true;
        }
        if (lo > 0 && used + shown_w + labels.width[lo - 1] + reserve <= width) {
            --lo;
            shown.push_back(lo);
            shown_w += labels.width[lo];
            grew = true;
        }
        if (!grew)
            break;
    }
    std::sort(shown.begin(), shown.end());
    return shown;
}

void shrink_active(Labels& labels, const std::vector<Tab>& tabs, std::size_t active, int available,
                   bool utf8) {
    if (labels.width[active] <= available)
        return;
    const int title_cols = std::max(0, available - 9 - index_digits(static_cast<int>(active) + 1));
    labels.text[active] = tab_body(tabs[active], static_cast<int>(active) + 1, title_cols, utf8);
    labels.width[active] = text::display_cols(labels.text[active]) + kCloseTargetWidth;
}

bool active_fits(const Labels& labels, std::size_t active, int available) {
    return labels.width[active] <= available;
}

void append_overflow(Layout& out, int x, int hidden, int width, bool utf8) {
    const std::string label = tab_overflow(hidden, utf8);
    const int cols = text::display_cols(label);
    if (x + cols > width)
        return;
    out.spans.push_back({label, Role::Overflow});
    out.overflow_start = x;
    out.overflow_width = cols;
}

Layout fallback(const std::vector<Tab>& tabs, int width, Layout out, bool utf8) {
    const int mark_end = kAppLeftMargin + kAppMarkWidth;
    out.spans.resize(width >= mark_end ? 2 : 1);
    out.active_start = -1;
    out.active_width = 0;
    out.overflow = static_cast<int>(tabs.size());
    append_overflow(out, mark_end, out.overflow, width, utf8);
    return out;
}

Layout layout_overflow(const std::vector<Tab>& tabs, Labels labels, int width, int used, bool utf8,
                       Layout out) {
    const std::size_t active = active_index(tabs);
    const int reserve =
        tabs.size() > 1 ? text::display_cols(tab_overflow(static_cast<int>(tabs.size()), utf8)) : 0;
    expand_active(labels, tabs, active, width - used - reserve, utf8);
    const std::vector<std::size_t> shown = choose_shown(tabs, labels, active, width, used, reserve);
    const int hidden = static_cast<int>(tabs.size() - shown.size());
    const int shown_reserve = hidden > 0 ? reserve : 0;
    const int available = width - used - shown_reserve;
    shrink_active(labels, tabs, active, available, utf8);
    if (!active_fits(labels, active, available))
        return fallback(tabs, width, std::move(out), utf8);

    int x = used;
    for (std::size_t idx : shown) {
        out.spans.push_back({labels.text[idx], tab_role(tabs[idx])});
        out.spans.push_back({close_label(utf8), tab_role(tabs[idx])});
        out.hits.push_back({tabs[idx].id, x, labels.width[idx],
                            x + labels.width[idx] - kCloseTargetWidth, kCloseTargetWidth});
        if (idx == active) {
            out.active_start = x;
            out.active_width = labels.width[idx];
        }
        x += labels.width[idx];
    }
    if (hidden > 0)
        append_overflow(out, x, hidden, width, utf8);
    out.overflow = hidden;
    return out;
}

} // namespace

int tab_width(int title_cols, int index) {
    return 7 + index_digits(index) + std::max(0, title_cols);
}

std::string app_mark(bool utf8) {
    return utf8 ? "\u25c6" : "*";
}

std::string tab_overflow(int hidden, bool utf8) {
    const std::string n = "+" + std::to_string(hidden);
    return utf8 ? "\u2039" + n + "\u203a" : "[" + n + "]";
}

std::string attention_glyph(bool running, Attention attention, bool utf8) {
    switch (attention) {
    case Attention::NeedsInput:
        return "!";
    case Attention::Error:
        return utf8 ? "\u2717" : "x";
    case Attention::Done:
        return utf8 ? "\u25cf" : "*";
    case Attention::None:
        break;
    }
    return running ? (utf8 ? "\u25d0" : "*") : " ";
}

std::string clock_text(std::time_t now) {
    std::tm tm{};
    if (!localtime_r(&now, &tm))
        return "--:--";
    char buf[8];
    if (std::strftime(buf, sizeof(buf), "%H:%M", &tm) == 0)
        return "--:--";
    return buf;
}

bool pulse_on(std::time_t now) noexcept {
    return now % 2 == 0;
}

std::string pulse_clock(std::string text, bool colon) {
    if (colon)
        return text;
    std::replace(text.begin(), text.end(), ':', ' ');
    return text;
}

Layout layout(const std::vector<Tab>& tabs, int width, bool utf8) {
    Layout out;
    if (width <= 0)
        return out;
    out.spans.push_back({" ", Role::Separator});
    out.spans.push_back({app_mark(utf8), Role::AppMark});
    int used = kAppLeftMargin + kAppMarkWidth;
    // Painting is clipped to `width`, so the mark owns a cell only when the rail
    // is wide enough to reach it. Recording the columns keeps the mouse handler
    // and the painter on the same arithmetic.
    if (width > kAppLeftMargin) {
        out.mark_col = kAppLeftMargin;
        out.mark_width = std::min(kAppMarkWidth, width - kAppLeftMargin);
    }
    if (tabs.empty())
        return out;
    if (width > used + kAppGap) {
        out.spans.push_back({"  ", Role::Separator});
        used += kAppGap;
    }

    Labels labels = fit_all_titles(tabs, width, used, utf8);
    if (used + total_width(labels.width) <= width) {
        append_all(out, tabs, labels, used, utf8);
        return out;
    }
    return layout_overflow(tabs, std::move(labels), width, used, utf8, std::move(out));
}

} // namespace tui::top_bar
