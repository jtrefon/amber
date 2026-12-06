#include "tui/markdown_normalize.h"

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <vector>

namespace tui::markdown_normalize {

namespace {

using View = std::string_view;

View trim(View s) {
    const size_t first = s.find_first_not_of(" \t\r");
    if (first == View::npos)
        return {};
    return s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
}

bool is_blank(View s) {
    return trim(s).empty();
}

bool escaped(View s, size_t i) {
    size_t start = i;
    while (start > 0 && s[start - 1] == '\\')
        --start;
    return (i - start) % 2 != 0;
}

bool pipe_at(View s, size_t i) {
    return s[i] == '|' && !escaped(s, i);
}

bool has_pipe(View s) {
    for (size_t i = s.find('|'); i != View::npos; i = s.find('|', i + 1))
        if (pipe_at(s, i))
            return true;
    return false;
}

// Optional outside pipes are framing, not cells. Escaped pipes are content.
std::vector<View> table_cells(View s) {
    s = trim(s);
    if (!s.empty() && s.front() == '|')
        s.remove_prefix(1);
    if (!s.empty() && pipe_at(s, s.size() - 1))
        s.remove_suffix(1);
    std::vector<View> cells;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (!pipe_at(s, i))
            continue;
        cells.push_back(s.substr(start, i - start));
        start = i + 1;
    }
    cells.push_back(s.substr(start));
    return cells;
}

bool delimiter_cell(View cell) {
    cell = trim(cell);
    if (!cell.empty() && cell.front() == ':')
        cell.remove_prefix(1);
    if (!cell.empty() && cell.back() == ':')
        cell.remove_suffix(1);
    return !cell.empty() && std::all_of(cell.begin(), cell.end(), [](char c) { return c == '-'; });
}

bool is_delimiter_row(View s) {
    if (!has_pipe(s))
        return false;
    const auto cells = table_cells(s);
    return std::all_of(cells.begin(), cells.end(), delimiter_cell);
}

bool indented(View s) {
    const size_t first = s.find_first_not_of(' ');
    return first != View::npos && (first >= 4 || s[first] == '\t');
}

bool heading(View s) {
    s = trim(s);
    return !s.empty() && s.front() == '#';
}

bool quote(View s) {
    s = trim(s);
    return !s.empty() && s.front() == '>';
}

// Detect a fence following an optional list marker. Fenced blocks, including
// unfinished streaming replies, are literal: neither pass may repair them.
View after_list_marker(View s) {
    if (s.size() >= 2 && View("-+*").find(s[0]) != View::npos && s[1] == ' ')
        return trim(s.substr(2));
    const size_t end = s.find_first_not_of("0123456789");
    if (end != View::npos && end > 0 && end + 1 < s.size() &&
        View(".)").find(s[end]) != View::npos && s[end + 1] == ' ')
        return trim(s.substr(end + 2));
    return s;
}

size_t marker_length(View s, char marker) {
    const size_t n = s.find_first_not_of(marker);
    return n == View::npos ? s.size() : n;
}

struct Fence {
    char marker = 0;
    size_t length = 0;
    size_t closing_indent = 3;

    bool closes(View s) const {
        const size_t n = marker_length(s, marker);
        return n >= length && trim(s.substr(n)).empty();
    }

    bool opens(View s) {
        if (s.empty() || View("`~").find(s.front()) == View::npos)
            return false;
        const size_t n = marker_length(s, s.front());
        if (n < 3 || (s.front() == '`' && s.substr(n).find('`') != View::npos))
            return false;
        marker = s.front();
        length = n;
        return true;
    }

    bool valid_close_indent(View s) const {
        const size_t leading = s.find_first_not_of(' ');
        return leading != View::npos && leading <= closing_indent && s[leading] != '\t';
    }

    bool protects(View s) {
        if (marker != 0) {
            if (valid_close_indent(s) && closes(trim(s)))
                marker = 0;
            return true;
        }
        const View t = trim(s);
        const View candidate = after_list_marker(t);
        if (indented(s) || !opens(candidate))
            return false;
        // Top-level closers allow up to three spaces; inside a list, the
        // container's continuation indentation precedes those spaces.
        closing_indent =
            candidate.data() == t.data() ? 3 : static_cast<size_t>(candidate.data() - s.data()) + 3;
        return true;
    }
};

std::vector<std::string> split_lines(const std::string& md) {
    std::vector<std::string> lines;
    size_t start = 0;
    for (size_t i = md.find('\n'); i != std::string::npos; i = md.find('\n', start)) {
        lines.push_back(md.substr(start, i - start));
        start = i + 1;
    }
    lines.push_back(md.substr(start));
    return lines;
}

bool standalone_rule(View s) {
    s = trim(s);
    if (s.size() < 3 || View("-*_=+").find(s.front()) == View::npos)
        return false;
    const char marker = s.front();
    size_t count = 0;
    for (char c : s) {
        if (c == marker)
            ++count;
        else if (c != ' ' && c != '\t')
            return false;
    }
    return count >= 3;
}

bool starts_other_block(View s) {
    const View t = trim(s);
    return quote(t) || heading(t) || after_list_marker(t) != t || standalone_rule(t) ||
           t.substr(0, 3) == "```" || t.substr(0, 3) == "~~~" || (!t.empty() && t.front() == '<');
}

bool table_row(View s) {
    return !indented(s) && !starts_other_block(s) && has_pipe(s);
}

bool explicit_pipe_row(View s) {
    const View t = trim(s);
    return table_row(s) && !t.empty() && t.front() == '|';
}

// Optional outer pipes are recognized only with a real delimiter. Without
// one, require two explicit pipe rows; ordinary prose containing pipes is
// deliberately left alone.
bool starts_table(const std::vector<std::string>& lines, size_t i) {
    if (i + 1 >= lines.size() || !table_row(lines[i]) || is_delimiter_row(lines[i]))
        return false;
    const auto& next = lines[i + 1];
    if (table_row(next) && is_delimiter_row(next))
        return true;
    return explicit_pipe_row(lines[i]) && explicit_pipe_row(next);
}

std::string make_delimiter_row(size_t cols) {
    std::string sep;
    for (size_t c = 0; c < cols; ++c)
        sep += "|---";
    return sep + '|';
}

std::string pad_table_row(View row, size_t cols) {
    const size_t current = table_cells(row).size();
    if (current >= cols || !has_pipe(row))
        return std::string(row);
    const bool delimiter = is_delimiter_row(row);
    std::string s(trim(row));
    if (s.front() != '|')
        s.insert(0, "| ");
    if (!pipe_at(s, s.size() - 1))
        s += " |";
    for (size_t k = current; k < cols; ++k)
        s += delimiter ? "---|" : " |";
    return s;
}

// A GFM body row can consist of one cell without any pipes. Leave such
// lines to md4c rather than treating their contents as decorative prose.
bool table_continuation(View s) {
    return !is_blank(s) && !indented(s) && !starts_other_block(s);
}

size_t table_end(const std::vector<std::string>& lines, size_t start) {
    size_t end = start + 1;
    while (end < lines.size() && table_continuation(lines[end]))
        ++end;
    return end;
}

size_t widest_table_row(const std::vector<std::string>& lines, size_t start, size_t end) {
    size_t cols = 0;
    for (size_t i = start; i < end; ++i)
        cols = std::max(cols, table_cells(lines[i]).size());
    return cols;
}

// Work on the whole block before emitting any row, so md4c receives the same
// column count in the header, delimiter and all body rows.
size_t append_table(const std::vector<std::string>& lines, size_t i,
                    std::vector<std::string>& out) {
    const size_t end = table_end(lines, i);
    const size_t cols = widest_table_row(lines, i, end);
    if (!out.empty() && !is_blank(out.back()) && !heading(out.back()))
        out.emplace_back();
    out.push_back(pad_table_row(lines[i], cols));
    if (!is_delimiter_row(lines[i + 1]))
        out.push_back(make_delimiter_row(cols));
    for (size_t k = i + 1; k < end; ++k)
        out.push_back(pad_table_row(lines[k], cols));
    return end;
}

// Match real horizontal-rule glyphs, never arbitrary UTF-8 bytes. Only a
// trailing run is a candidate; a dash run inside text or code is content.
size_t rule_suffix_bytes(View s) {
    if (!s.empty() && View("-=").find(s.back()) != View::npos)
        return 1;
    for (View glyph : {View("─"), View("━"), View("═")})
        if (s.size() >= glyph.size() && s.substr(s.size() - glyph.size()) == glyph)
            return glyph.size();
    return 0;
}

size_t trailing_rule_start(View s) {
    constexpr size_t kMinGlyphs = 12;
    size_t pos = s.size();
    size_t glyphs = 0;
    while (const size_t n = rule_suffix_bytes(s.substr(0, pos))) {
        pos -= n;
        ++glyphs;
    }
    return glyphs >= kMinGlyphs ? pos : s.size();
}

void append_prose(const std::string& line, std::vector<std::string>& out) {
    const size_t pos = trailing_rule_start(line);
    if (pos == 0 || pos == line.size() || has_pipe(line) || line.find('`') != std::string::npos) {
        out.push_back(line);
        return;
    }
    out.push_back(line.substr(0, pos));
    out.emplace_back();
    out.push_back(line.substr(pos));
}

std::vector<std::string> repair_lines(const std::vector<std::string>& lines) {
    std::vector<std::string> out;
    Fence fence;
    for (size_t i = 0; i < lines.size();) {
        const auto& line = lines[i];
        if (fence.protects(line) || indented(line) || quote(line)) {
            out.push_back(line);
            ++i;
        } else if (starts_table(lines, i)) {
            i = append_table(lines, i, out);
        } else {
            append_prose(line, out);
            ++i;
        }
    }
    return out;
}

} // namespace

std::string normalize(const std::string& md) {
    const auto out = repair_lines(split_lines(md));
    std::string res;
    for (size_t i = 0; i < out.size(); ++i) {
        if (i != 0)
            res += '\n';
        res += out[i];
    }
    return res;
}

} // namespace tui::markdown_normalize
