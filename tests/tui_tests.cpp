
// TUI-specific unit tests. These test the ncurses-adjacent utilities
// (text wrapping, markdown rendering, command palette, completer).
// Kept separate from tests/run_tests.cpp (core tests) so the core
// test binary has no dependency on tui/ headers.

#include "agent.h"
#include "agent/config.h"
#include "agent/context_shape.h"
#include "agent/plugin_runtime.h"
#include "agent/workspace.h"
#include "tui/window_manager.h"
#include "tui/watch_cancel.h"
#include "plugins/watch/watch_plugin.h"
#include <csignal>
#include "tui/action_registry.h"
#include "tui/cache_note.h"
#include "tui/session_usage.h"
#include "tui/usage_report.h"
#include "tui/work_auto_attach.h"
#include "tui/textutil.h"
#include "tui/git_reads.h"
#include "tui/palette.h"
#include "tui/reasoning_block.h"
#include "tui/panel_view_state.h"
#include "tui/rich.h"
#include "tui/form_focus.h"
#include "tui/ansi_sgr.h"
#include "tui/input_line_layout.h"
#include "tui/list_state.h"
#include "tui/markdown.h"
#include "tui/markdown_normalize.h"
#include "tui/session_row.h"
#include "tui/tool_display.h"
#include "tui/scroll_dispatch.h"
#include "tui/keys.h"
#include "tui/option_key_decode.h"
#include "tui/status_bar_layout.h"
#include "tui/toggle_value.h"
#include "tui/approval_model.h"
#include "tui/signal_guard.h"
#include <unistd.h>
#include "tui/event_router.h"
#include "tui/path_confine.h"
#include "tui/key_read.h"
#include "tui/input_state.h"
#include "tui/key_source_port.h"
#include "tui/window_ops_port.h"
#include "tui/key_binder.h"
#include "tui/window_ops.h"
#include "tui/worker_target.h"
#include "tui/window_manager.h"
#include "tui/run_registry.h"
#include <nlohmann/json.hpp>
#include "tests/test_util.h"

#include <atomic>
#include <chrono>
#include <future>
#include <queue>
#include <set>
#include <thread>
#include <clocale>
#include <filesystem>
#include <fstream>
#include <sstream>

// ---------------------------------------------------------------------------
// SEC-04: TUI path confinement (Red tests). All TUI slash commands and
// @-reference expansion must route user/model-supplied paths through
// confine_path, which rejects absolute escapes and ../ traversal.
// ---------------------------------------------------------------------------

// A process that dies without endwin() must still undo what curses turned on.
// The guard writes the mode-off sequences itself (write(2) is the only thing
// available to a signal handler or a terminate handler), and this is the exact
// behaviour that keeps drag-to-select working after a crash.
TEST(terminal_guard_restore_undoes_the_modes_curses_leaves_behind) {
    int pipe_fd[2] = {-1, -1};
    ASSERT_EQ(pipe(pipe_fd), 0);
    const int saved_stdout = dup(STDOUT_FILENO);
    ASSERT(saved_stdout >= 0);

    tui::TerminalGuard guard;
    guard.arm();
    dup2(pipe_fd[1], STDOUT_FILENO);
    guard.restore();
    dup2(saved_stdout, STDOUT_FILENO);
    close(saved_stdout);
    close(pipe_fd[1]);

    char buf[256] = {};
    const ssize_t n = read(pipe_fd[0], buf, sizeof(buf) - 1);
    close(pipe_fd[0]);
    ASSERT(n > 0);
    const std::string out(buf, static_cast<size_t>(n));
    ASSERT(out.find("\033[?1000l") != std::string::npos); // mouse reporting off
    ASSERT(out.find("\033[?1006l") != std::string::npos);
    ASSERT(out.find("\033[?1049l") != std::string::npos); // leave alternate screen
}

TEST(sec04_confine_path_rejects_absolute) {
    agent::Workspace::set_root("/tmp/amber_tui_confine");
    std::string resolved, err;
    ASSERT_FALSE(tui::confine_path("/etc/passwd", resolved, err));
    ASSERT(!err.empty());
}

TEST(sec04_confine_path_rejects_parent_escape) {
    agent::Workspace::set_root("/tmp/amber_tui_confine");
    std::string resolved, err;
    ASSERT_FALSE(tui::confine_path("../../etc/passwd", resolved, err));
    ASSERT(!err.empty());
}

TEST(sec04_confine_path_accepts_relative) {
    agent::Workspace::set_root("/tmp/amber_tui_confine");
    std::string resolved, err;
    ASSERT_TRUE(tui::confine_path("src/main.cpp", resolved, err));
    ASSERT(resolved.find("/tmp/amber_tui_confine/src/main.cpp") != std::string::npos);
}

TEST(sec04_confine_path_accepts_workspace_root) {
    agent::Workspace::set_root("/tmp/amber_tui_confine");
    std::string resolved, err;
    ASSERT_TRUE(tui::confine_path(".", resolved, err));
    // Workspace::confine may normalize with a trailing slash.
    ASSERT(resolved.find("/tmp/amber_tui_confine") != std::string::npos);
}

// ---------------------------------------------------------------------------
// TUI text utilities (UTF-8 wrapping / width / decoding)
// ---------------------------------------------------------------------------

TEST(textutil_utf8_len_and_display_cols) {
    std::string ascii = "hello";
    ASSERT_EQ(tui::text::utf8_len(ascii, 0), (size_t)1);
    ASSERT_EQ(tui::text::display_cols(ascii), 5);

    std::string emoji = "a\xF0\x9F\x98\x80z"; // a + U+1F600 + z
    ASSERT_EQ(tui::text::utf8_len(emoji, 1), (size_t)4);
    ASSERT_EQ(tui::text::display_cols(emoji), 3);

    // truncated multibyte sequence counts as a single byte
    std::string bad = "\xF0\x9F";
    ASSERT_EQ(tui::text::utf8_len(bad, 0), (size_t)1);
}

TEST(textutil_wrap_respects_width_and_newlines) {
    auto lines = tui::text::wrap("the quick brown fox", 9);
    ASSERT_FALSE(lines.empty());
    for (const auto& l : lines)
        ASSERT(tui::text::display_cols(l) <= 9);

    auto para = tui::text::wrap("one\ntwo", 40);
    ASSERT_EQ(para.size(), (size_t)2);
    ASSERT_EQ(para[0], "one");
    ASSERT_EQ(para[1], "two");
}

TEST(textutil_wrap_strips_ansi_and_expands_tabs) {
    // ANSI color escape should be removed; tab becomes four spaces.
    auto lines = tui::text::wrap("\x1b[31mred\x1b[0m\tx", 80);
    ASSERT_EQ(lines.size(), (size_t)1);
    ASSERT_EQ(lines[0], "red    x");
}

TEST(textutil_wrap_drops_control_bytes_and_bad_utf8) {
    // C0 controls and DEL vanish; an invalid lead byte becomes '?'.
    auto lines = tui::text::wrap("a\x01\x7f"
                                 "b\xFF"
                                 "c",
                                 80);
    ASSERT_EQ(lines.size(), (size_t)1);
    ASSERT_EQ(lines[0], "ab?c");
}

TEST(textutil_wrap_handles_escape_forms) {
    // Simple two-byte escape, an unterminated CSI, and a bare CR.
    ASSERT_EQ(tui::text::wrap("a\x1b"
                              "Mb",
                              80)[0],
              "ab");
    ASSERT_EQ(tui::text::wrap("a\x1b[3", 80)[0], "a");
    ASSERT_EQ(tui::text::wrap("a\rb", 80)[0], "ab");
}

TEST(textutil_wrap_hard_splits_an_unbreakable_run) {
    auto lines = tui::text::wrap("abcdefghij", 4);
    ASSERT_EQ(lines.size(), (size_t)3);
    ASSERT_EQ(lines[0], "abcd");
    ASSERT_EQ(lines[1], "efgh");
    ASSERT_EQ(lines[2], "ij");
}

TEST(textutil_wrap_keeps_empty_lines) {
    auto lines = tui::text::wrap("a\n\nb", 80);
    ASSERT_EQ(lines.size(), (size_t)3);
    ASSERT_EQ(lines[0], "a");
    ASSERT_EQ(lines[1], "");
    ASSERT_EQ(lines[2], "b");
}

TEST(textutil_to_wide_decodes_codepoints) {
    std::wstring w = tui::text::to_wide("a\xF0\x9F\x98\x80");
    ASSERT_EQ(w.size(), (size_t)2);
    ASSERT_EQ((long)w[0], (long)'a');
    ASSERT_EQ((long)w[1], (long)0x1F600);
}

// ---------------------------------------------------------------------------
// Rich line model + width-aware wrapping
// ---------------------------------------------------------------------------

TEST(rich_wrap_splits_long_line_and_keeps_runs) {
    tui::rich::Line l;
    tui::rich::Run r;
    r.pair = 3;
    r.bold = true;
    r.text = "the quick brown fox";
    l.runs.push_back(r);
    auto w = tui::rich::wrap(l, 9);
    // Greedy wrap: "the quick" (9) and "brown fox" (9) each fill the width.
    ASSERT_EQ(w.size(), (size_t)2);
    for (auto& x : w)
        ASSERT_EQ(x.runs.size(), (size_t)1);
    ASSERT_EQ(w[0].runs[0].pair, 3);
    ASSERT_TRUE(w[0].runs[0].bold);
    ASSERT_EQ(w[0].runs[0].text, "the quick");
}

TEST(rich_wrap_preserves_multibyte_width) {
    // Two emoji, each display-width 2, fit exactly in a width-4 line.
    tui::rich::Line l;
    tui::rich::Run r;
    r.text = "\xF0\x9F\x98\x80\xF0\x9F\x98\x80";
    l.runs.push_back(r);
    auto w = tui::rich::wrap(l, 4);
    ASSERT_EQ(w.size(), (size_t)1);
    ASSERT_EQ(w[0].runs[0].text, "\xF0\x9F\x98\x80\xF0\x9F\x98\x80");
}

TEST(rich_wrap_forces_break_on_overlong_word) {
    // A single word wider than the column must be broken across lines.
    tui::rich::Line l;
    tui::rich::Run r;
    r.text = "abcdefghij"; // 10 cols
    l.runs.push_back(r);
    auto w = tui::rich::wrap(l, 4);
    ASSERT_EQ(w.size(), (size_t)3);
    ASSERT_EQ(w[0].runs[0].text, "abcd");
    ASSERT_EQ(w[1].runs[0].text, "efgh");
}

// ---------------------------------------------------------------------------
// Markdown -> RichLines
// ---------------------------------------------------------------------------

TEST(markdown_renders_heading_bold_and_inline_code) {
    auto ls = tui::md::render("# Title\nSome **bold** and `code`.", tui::md::Style{});
    ASSERT_FALSE(ls.empty());
    // First line is the heading, bold.
    ASSERT_TRUE(ls[0].runs[0].bold);
    // A later line carries the bold run and the code run on distinct pairs.
    bool saw_bold = false, saw_code = false;
    for (auto& l : ls)
        for (auto& r : l.runs) {
            if (r.bold)
                saw_bold = true;
            if (r.pair == tui::md::Style{}.code_pair)
                saw_code = true;
        }
    ASSERT_TRUE(saw_bold);
    ASSERT_TRUE(saw_code);
}

TEST(markdown_maps_inline_ansi_sgr_to_runs) {
    // ESC[32m = green, mapped to the code pair by the renderer.
    std::string s = "\x1b[32mgreen\x1b[0m normal";
    auto ls = tui::md::render(s, tui::md::Style{});
    bool saw_green = false;
    for (auto& l : ls)
        for (auto& r : l.runs)
            if (r.text == "green" && r.pair == tui::md::Style{}.code_pair)
                saw_green = true;
    ASSERT_TRUE(saw_green);
}

TEST(markdown_highlight_colors_fenced_code) {
    std::string code = "int x = 1; // c\n";
    auto ls = tui::md::highlight(code, "cpp", tui::md::Style{}.code_pair);
    ASSERT_EQ(ls.size(), (size_t)1);
    // keyword "int", number "1", comment "// c" on distinct pairs.
    int saw_num = 0, saw_cmt = 0;
    for (auto& r : ls[0].runs) {
        if (r.text == "1")
            ++saw_num;
        if (r.text.find("//") != std::string::npos)
            ++saw_cmt;
    }
    ASSERT_EQ(saw_num, 1);
    ASSERT_EQ(saw_cmt, 1);
}

TEST(markdown_renders_aligned_table_and_skips_divider) {
    std::string md = "| Name | Age |\n|------|-----|\n| Alice | 30 |\n| Bob | 7 |";
    auto ls = tui::md::render(md, tui::md::Style{});
    // top, header, separator, alice, bob, bottom, trailing blank = 7 lines.
    ASSERT_EQ(ls.size(), (size_t)7);
    // The markdown divider row ("|------|-----|") must NOT appear as a data
    // row (it is skipped; only the drawn box separator ├─┼─┤ remains).
    for (auto& l : ls)
        for (auto& r : l.runs)
            ASSERT_TRUE(r.text.find("|------") == std::string::npos);
    // Header row cell text is "Name", body cells "Alice"/"Bob".
    std::string head;
    for (auto& r : ls[1].runs)
        head += r.text;
    ASSERT_TRUE(head.find("Name") != std::string::npos);
    std::string row2;
    for (auto& r : ls[3].runs)
        row2 += r.text;
    ASSERT_TRUE(row2.find("Alice") != std::string::npos);
    // Outer frame must be present.
    std::string top;
    for (auto& r : ls[0].runs)
        top += r.text;
    ASSERT_TRUE(top.find("┌") != std::string::npos);
    std::string bot;
    for (auto& r : ls[5].runs)
        bot += r.text;
    ASSERT_TRUE(bot.find("└") != std::string::npos);
    // All table rows have the same display width (global column widths).
    int w0 = -1;
    for (auto& l : ls)
        if (l.is_table) {
            std::string t;
            for (auto& r : l.runs)
                t += r.text;
            int w = tui::text::display_cols(t);
            if (w0 < 0)
                w0 = w;
            else
                ASSERT_EQ(w, w0);
        }
}

TEST(markdown_renders_table_without_leading_blank_line) {
    // Regression: LLMs routinely emit a GFM table with no blank line between the
    // preceding prose and the header row. md4c needs that blank line to detect
    // a table; the renderer must insert it so the table does not collapse into a
    // single literal paragraph of pipe characters.
    std::string md = "Summary of Priority\n"
                     "| Priority | # | Issue |\n"
                     "|----------|---|-------|\n"
                     "| High | 1 | foo |\n";
    auto ls = tui::md::render(md, tui::md::Style{});
    std::string all;
    for (auto& l : ls)
        for (auto& r : l.runs)
            all += r.text;
    // The collapsed artifact would contain the raw pipe sequence verbatim.
    ASSERT_TRUE(all.find("| Priority | # | Issue | |---") == std::string::npos);
    // A proper table exposes the header cell text and the box-drawn divider.
    ASSERT_TRUE(all.find("Priority") != std::string::npos);
    ASSERT_TRUE(all.find("├") != std::string::npos);
}

TEST(markdown_repairs_table_missing_delimiter_row) {
    // Regression: LLMs often emit a GFM table with no "|----|" delimiter row.
    // Without it md4c sees no table and the rows collapse into one garbage
    // line of pipe characters. The renderer must synthesize the delimiter so
    // the table renders with a header separator and all body rows.
    std::string md = "| A | B |\n"
                     "| 1 | 2 |\n"
                     "| 3 | 4 |\n";
    auto ls = tui::md::render(md, tui::md::Style{});
    std::string all;
    for (auto& l : ls)
        for (auto& r : l.runs)
            all += r.text;
    // The collapsed artifact would keep the raw rows glued together.
    ASSERT_TRUE(all.find("| A | B | | 1 | 2 |") == std::string::npos);
    // Header + box separator + both body rows must be present.
    ASSERT_TRUE(all.find('A') != std::string::npos);
    ASSERT_TRUE(all.find("├") != std::string::npos);
    ASSERT_TRUE(all.find('1') != std::string::npos);
    ASSERT_TRUE(all.find('3') != std::string::npos);
}

// The table must contain every cell, not merely a correctly framed header.
TEST(markdown_table_long_delimiter_keeps_body_rows) {
    const std::string md = "Summary of the three-layer fix:\n"
                           "| Layer | Commit | What it does |\n"
                           "|-------|--------|---------------------------|\n"
                           "| Reserve completion | 70896835 | Budget corrections |\n"
                           "| Capture finish reason | 06ba7a2e | Provider telemetry |\n"
                           "| Recover truncation | 39a7eec2 | Bounded continuation |";
    const auto lines = tui::md::render(md);
    std::string table;
    int rows = 0;
    for (const auto& line : lines) {
        ASSERT_FALSE(line.is_hr);
        if (!line.is_table)
            continue;
        ++rows;
        for (const auto& run : line.runs)
            table += run.text;
    }
    ASSERT_EQ(rows, 7);
    ASSERT(table.find("70896835") != std::string::npos);
    ASSERT(table.find("06ba7a2e") != std::string::npos);
    ASSERT(table.find("39a7eec2") != std::string::npos);
}

TEST(markdown_table_optional_outer_pipes_preserve_alignment) {
    const std::string md = "Name | Commit | Detail\n"
                           ":------------ | :------------: | ------------:\n"
                           "Alpha | 70896835 | 日本語文字列\n";
    const auto lines = tui::md::render(md);
    ASSERT_EQ(lines.size(), 6u);
    ASSERT(lines[3].is_table);
    std::string body;
    for (const auto& run : lines[3].runs)
        body += run.text;
    ASSERT(body.find("日本語文字列") != std::string::npos);
    ASSERT(body.find("70896835") != std::string::npos);
}

TEST(markdown_table_short_body_without_pipes_keeps_literal_dashes) {
    const std::string md = "| A | B |\n|---|---|\n"
                           "body------------\n| next | cell |";
    const auto lines = tui::md::render(md);
    ASSERT_EQ(lines.size(), 7u);
    ASSERT(lines[3].is_table);
    ASSERT(lines[4].is_table);
    std::string cell;
    for (const auto& run : lines[3].runs)
        cell += run.text;
    ASSERT(cell.find("body------------") != std::string::npos);
}

TEST(table_lines_survive_rewrap_without_reflow) {
    // Regression: table rows are pre-formatted with box-drawing characters and
    // column padding. They must pass through rich::rewrap_all verbatim —
    // never word-wrapped as prose (which would collapse padding and split
    // rows across physical lines).
    std::string md = "| Name | Age |\n"
                     "|------|-----|\n"
                     "| Alice | 30 |\n"
                     "| Bob | 7 |\n";
    auto lines = tui::md::render(md, tui::md::Style{});
    auto wrapped = tui::rich::rewrap_all(lines, /*width=*/80);
    // The number of logical lines must be unchanged (no row split).
    ASSERT_EQ(wrapped.size(), lines.size());
    // Every table line must retain its box-drawing glyphs and padding.
    for (size_t i = 0; i < lines.size(); ++i) {
        std::string text;
        for (auto& r : wrapped[i].runs)
            text += r.text;
        if (wrapped[i].is_table) {
            bool has_box =
                text.find("│") != std::string::npos || text.find("├") != std::string::npos ||
                text.find("┤") != std::string::npos || text.find("┼") != std::string::npos ||
                text.find("─") != std::string::npos || text.find("┌") != std::string::npos ||
                text.find("└") != std::string::npos || text.find('|') != std::string::npos ||
                text.find('+') != std::string::npos || text.find('-') != std::string::npos;
            ASSERT_TRUE(has_box);
        }
    }
    // Column alignment: "Alice" row (index 3: top, header, sep, alice) must
    // have padding spaces after "Alice" (global width).
    std::string alice_row;
    for (auto& r : wrapped[3].runs)
        alice_row += r.text;
    ASSERT_TRUE(alice_row.find("Alice ") != std::string::npos);
}

TEST(markdown_table_global_widths_and_frame) {
    // Regression TR-06: header narrower than body. Global widths must make
    // every table line the same display width and include top/bottom frame.
    std::string md = "| X |\n|---|\n| LongText |\n";
    auto ls = tui::md::render(md, tui::md::Style{});
    // top, header, sep, body, bottom, blank = 6
    ASSERT_EQ(ls.size(), (size_t)6);
    std::string top, bot, hdr, body;
    for (auto& r : ls[0].runs)
        top += r.text;
    for (auto& r : ls[1].runs)
        hdr += r.text;
    for (auto& r : ls[3].runs)
        body += r.text;
    for (auto& r : ls[4].runs)
        bot += r.text;
    ASSERT_TRUE(top.find("┌") != std::string::npos);
    ASSERT_TRUE(top.find("┐") != std::string::npos);
    ASSERT_TRUE(bot.find("└") != std::string::npos);
    ASSERT_TRUE(bot.find("┘") != std::string::npos);
    int wtop = tui::text::display_cols(top);
    int whdr = tui::text::display_cols(hdr);
    int wbody = tui::text::display_cols(body);
    int wbot = tui::text::display_cols(bot);
    ASSERT_EQ(wtop, whdr);
    ASSERT_EQ(whdr, wbody);
    ASSERT_EQ(wbody, wbot);
    ASSERT_TRUE(hdr.find('X') != std::string::npos);
    ASSERT_TRUE(body.find("LongText") != std::string::npos);
}

TEST(markdown_table_alignment) {
    // TR-05: left/center/right delimiter markers affect padding.
    std::string md = "| Left | Center | Right |\n"
                     "|:-----|:------:|------:|\n"
                     "| a | b | c |\n";
    auto ls = tui::md::render(md, tui::md::Style{});
    // top, header, sep, body, bottom, blank
    ASSERT_EQ(ls.size(), (size_t)6);
    std::string body;
    for (auto& r : ls[3].runs)
        body += r.text;
    // Left-aligned "a" should have trailing spaces before the next bar.
    ASSERT_TRUE(body.find("a ") != std::string::npos);
    // Right-aligned "c" should have leading spaces (pad before c).
    // Body is "│ a    │   b    │     c │" — c preceded by spaces.
    size_t pos = body.find('c');
    ASSERT_TRUE(pos != std::string::npos);
    ASSERT_TRUE(pos > 0 && body[pos - 1] == ' '); // NOLINT(readability-simplify-boolean-expr)
    ASSERT_TRUE(body[pos - 2] == ' ');
    // Center "b" has spaces on both sides.
    size_t pb = body.find('b');
    ASSERT_TRUE(pb != std::string::npos);
    ASSERT_TRUE(body[pb - 1] == ' ');
    ASSERT_TRUE(body[pb + 1] == ' ');
}

TEST(markdown_dominant_glyph_counts_codepoints_at_the_eighty_percent_boundary) {
    auto rule = [](const std::string& text) {
        const auto lines = tui::md::render(text);
        return lines.size() == 1 && lines.front().is_hr;
    };
    ASSERT_TRUE(rule("x7777"));
    ASSERT_TRUE(rule("ééxéé"));
    ASSERT_FALSE(rule("ééxé"));
    ASSERT_FALSE(rule("7777xy"));
    ASSERT_FALSE(rule("abcdabcd"));
    ASSERT_FALSE(rule("777"));
}

TEST(markdown_splits_embedded_separator_rule) {
    // Regression: a model sometimes glues a fake rule (long run of box-drawing
    // dashes) onto the end of a code line. It must be split onto its own line
    // and rendered as a clean horizontal rule, not literal garbage.
    std::string md = "Fix: use mvwaddnstr(w, 1, s.c_str(), aw);"
                     "──────────────────────────────────────────────────────────────"
                     "\n\nNext section.";
    auto ls = tui::md::render(md, tui::md::Style{});
    bool saw_hr = false;
    std::string body;
    for (auto& l : ls) {
        if (l.is_hr)
            saw_hr = true;
        for (auto& r : l.runs)
            body += r.text;
    }
    ASSERT_TRUE(saw_hr);
    // The code text must appear exactly once (no duplication from the split).
    int count = 0;
    size_t pos = 0;
    while ((pos = body.find("mvwaddnstr", pos)) != std::string::npos) {
        ++count;
        pos += 10;
    }
    ASSERT_EQ(count, 1);
}

TEST(markdown_trims_heading_whitespace) {
    auto ls = tui::md::render("##   Spaced heading   \nbody", tui::md::Style{});
    ASSERT_FALSE(ls.empty());
    std::string h;
    for (auto& r : ls[0].runs)
        h += r.text;
    ASSERT_EQ(h, "Spaced heading");
}

TEST(markdown_bare_hash_markers_do_not_crash) {
    // Regression: a line that is only '#' / '###' (no trailing space) used to
    // throw std::out_of_range from substr(); md4c now treats it as an empty
    // heading (renders to nothing) instead of crashing the whole UI.
    auto a = tui::md::render("#", tui::md::Style{});
    auto b = tui::md::render("###", tui::md::Style{});
    auto c = tui::md::render(">", tui::md::Style{});
    auto d = tui::md::render("-", tui::md::Style{});
    (void)a;
    (void)b;
    (void)c;
    (void)d; // must not throw
    auto ls = tui::md::render("# Title\n## Sub\n### Deep\nbody", tui::md::Style{});
    ASSERT_EQ(ls.size(), (size_t)4);
    std::string h0, h1, h2;
    for (auto& r : ls[0].runs)
        h0 += r.text;
    for (auto& r : ls[1].runs)
        h1 += r.text;
    for (auto& r : ls[2].runs)
        h2 += r.text;
    ASSERT_EQ(h0, "Title");
    ASSERT_EQ(h1, "Sub");
    ASSERT_EQ(h2, "Deep");
}

TEST(markdown_ordered_list_numbers_sequentially) {
    auto ls = tui::md::render("1. first\n2. second\n3. third", tui::md::Style{});
    // md4c normalizes; we prefix each item with its ordinal.
    std::vector<std::string> lines;
    for (auto& l : ls) {
        std::string t;
        for (auto& r : l.runs)
            t += r.text;
        lines.push_back(t);
    }
    ASSERT_TRUE(lines.size() >= 3);
    ASSERT_TRUE(lines[0].find("1.") != std::string::npos);
    ASSERT_TRUE(lines[1].find("2.") != std::string::npos);
    ASSERT_TRUE(lines[2].find("3.") != std::string::npos);
}

TEST(markdown_nested_list_items_separate) {
    auto ls = tui::md::render("- bullet one\n  - bullet two\n  - nested", tui::md::Style{});
    std::vector<std::string> lines;
    for (auto& l : ls) {
        std::string t;
        for (auto& r : l.runs)
            t += r.text;
        lines.push_back(t);
    }
    // Three distinct bullet lines (nested ones indented further).
    ASSERT_EQ(lines.size(), (size_t)3);
    ASSERT_TRUE(lines[0].find("bullet one") != std::string::npos);
    ASSERT_TRUE(lines[1].find("bullet two") != std::string::npos);
    ASSERT_TRUE(lines[2].find("nested") != std::string::npos);
    // Nested items are indented relative to the parent.
    ASSERT_TRUE(lines[1].find("  •") != std::string::npos);
}

TEST(markdown_blockquote_each_line_quoted) {
    auto ls = tui::md::render("> a block quote\n> second line", tui::md::Style{});
    ASSERT_EQ(ls.size(), (size_t)2);
    for (auto& l : ls) {
        std::string t;
        for (auto& r : l.runs)
            t += r.text;
        ASSERT_TRUE(t.find('>') == 0);
    }
}

TEST(markdown_task_list_items_render) {
    auto ls = tui::md::render("- [x] done\n- [ ] todo", tui::md::Style{});
    std::string all;
    for (auto& l : ls)
        for (auto& r : l.runs)
            all += r.text;
    ASSERT_TRUE(all.find("done") != std::string::npos);
    ASSERT_TRUE(all.find("todo") != std::string::npos);
}

// ---------------------------------------------------------------------------
// TUI command palette (slash-command filtering / completion — no ncurses)
// ---------------------------------------------------------------------------

static std::vector<tui::palette::Command> palette_fixture() {
    return {
        {"help", "core.help", {"?", "h"}, "[command]", "list commands", ""},
        {"window", "core.window", {"win", "w"}, "new|close", "manage windows", ""},
        {"save", "core.session.save", {}, "", "persist conversation", ""},
        {"quit", "core.quit", {"exit", "q"}, "", "exit", ""},
    };
}

// The on|off|toggle shape every boolean setting takes. These were an inline ternary at
// five call sites, so the semantics had no single place to be pinned.
TEST(toggle_value_recognises_the_three_spellings) {
    ASSERT(tui::valid_toggle("on"));
    ASSERT(tui::valid_toggle("off"));
    ASSERT(tui::valid_toggle("toggle"));
    ASSERT_FALSE(tui::valid_toggle(""));
    ASSERT_FALSE(tui::valid_toggle("ON"));
    ASSERT_FALSE(tui::valid_toggle("yes"));
    ASSERT_FALSE(tui::valid_toggle("onn"));
}

TEST(toggle_value_resolves_against_the_current_value) {
    ASSERT(tui::parse_toggle("on", false));
    ASSERT(tui::parse_toggle("on", true));
    ASSERT_FALSE(tui::parse_toggle("off", true));
    ASSERT_FALSE(tui::parse_toggle("off", false));
    // toggle inverts either way
    ASSERT(tui::parse_toggle("toggle", false));
    ASSERT_FALSE(tui::parse_toggle("toggle", true));
    // anything unrecognised reads as off, which is what every copy did
    ASSERT_FALSE(tui::parse_toggle("", true));
    ASSERT_FALSE(tui::parse_toggle("nonsense", true));
}

TEST(palette_token_and_arg_detection) {
    ASSERT_EQ(tui::palette::token("/wi"), "wi");
    ASSERT_EQ(tui::palette::token("/window new"), "window");
    ASSERT_EQ(tui::palette::token(""), "");
    ASSERT_EQ(tui::palette::token("plain"), "");
    ASSERT_TRUE(tui::palette::wants_open("/x"));
    ASSERT_FALSE(tui::palette::wants_open("x"));
    ASSERT_TRUE(tui::palette::has_arg("/window new"));
    ASSERT_FALSE(tui::palette::has_arg("/window"));
}

TEST(palette_filter_matches_name_and_alias) {
    auto cmds = palette_fixture();
    ASSERT_EQ(tui::palette::filter(cmds, "").size(), (size_t)4);  // all
    ASSERT_EQ(tui::palette::filter(cmds, "w").size(), (size_t)1); // window
    ASSERT_EQ(tui::palette::filter(cmds, "win").front()->name, "window");
    ASSERT_EQ(tui::palette::filter(cmds, "q").front()->name, "quit"); // alias
    ASSERT_TRUE(tui::palette::filter(cmds, "zzz").empty());
}

TEST(palette_find_by_name_or_alias) {
    auto cmds = palette_fixture();
    ASSERT_TRUE(tui::palette::find(cmds, "help") != nullptr);
    ASSERT_EQ(tui::palette::find(cmds, "exit")->name, "quit");
    ASSERT_TRUE(tui::palette::find(cmds, "nope") == nullptr);
}

TEST(palette_usage_and_common_prefix) {
    tui::palette::Command c{"window", "core.window", {}, "new|close", "manage", ""};
    ASSERT_EQ(tui::palette::usage(c), "/window new|close");
    tui::palette::Command bare{"save", "core.session.save", {}, "", "persist", ""};
    ASSERT_EQ(tui::palette::usage(bare), "/save");
    ASSERT_EQ(tui::palette::common_prefix({"send", "set", "sever"}), "se");
    ASSERT_EQ(tui::palette::common_prefix({}), "");
}

namespace {

// A throwaway repository for the prompt's git reads. Only real git behaviour
// can pin what `--shortstat` reports for a worktree whose line endings differ
// from the index, so the fixture is a repository rather than a canned string.
struct PromptRepo {
    std::filesystem::path dir;

    explicit PromptRepo(const std::string& name) {
        static int counter = 0;
        dir = std::filesystem::temp_directory_path() /
              ("amber_git_prompt_" + name + "_" + std::to_string(::getpid()) + "_" +
               std::to_string(counter++));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir);
        run("git init -q -b main . && printf 'one\\ntwo\\n' > a.txt && git add a.txt && "
            "git -c user.email=t@t -c user.name=t commit -qm init");
    }

    ~PromptRepo() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    void run(const std::string& cmd) const {
        if (std::system(("cd '" + dir.string() + "' && " + cmd).c_str()) != 0)
            agent::test::fail("prompt git fixture failed: " + cmd);
    }

    void write(const std::string& name, const std::string& content) const {
        std::ofstream out(dir / name, std::ios::binary | std::ios::trunc);
        out << content;
    }
};

} // namespace

TEST(git_prompt_branch_label_handles_a_detached_head) {
    // Every window worktree starts detached: show the commit it sits at rather
    // than dropping the branch readout (and with it the diff counts).
    ASSERT_EQ(tui::text::git_branch_label("refs/heads/main\n", ""), "main");
    ASSERT_EQ(tui::text::git_branch_label("", "abc1234\n"), "@abc1234");
    ASSERT_EQ(tui::text::git_branch_label("", ""), "");
}

TEST(git_status_v2_parses_branch_changes_and_detached_head) {
    const auto main = tui::text::parse_git_status_v2("# branch.oid abcdef1234567890\n"
                                                     "# branch.head main\n"
                                                     "1 .M N... 100644 100644 100644 a b f\n"
                                                     "? untracked\n");
    ASSERT_EQ(main.branch, "main");
    ASSERT(main.tracked);
    ASSERT(main.dirty);

    const auto detached =
        tui::text::parse_git_status_v2("# branch.oid abcdef1234567890\n# branch.head (detached)\n");
    ASSERT_EQ(detached.branch, "@abcdef1");
    ASSERT_FALSE(detached.tracked);
    ASSERT_FALSE(detached.dirty);

    // An untracked-only tree is dirty but needs no diff read.
    const auto untracked = tui::text::parse_git_status_v2(
        "# branch.oid abcdef1234567890\n# branch.head main\n? new\n");
    ASSERT_EQ(untracked.branch, "main");
    ASSERT_FALSE(untracked.tracked);
    ASSERT(untracked.dirty);
}

TEST(git_refresh_is_coalesced) {
    const auto t0 = std::chrono::steady_clock::time_point{};
    ASSERT_FALSE(tui::text::git_refresh_due(t0, t0 + std::chrono::milliseconds(100)));
    ASSERT_TRUE(tui::text::git_refresh_due(t0, t0 + std::chrono::milliseconds(250)));
}

TEST(git_shortstat_parses_counts) {
    const auto both =
        tui::text::parse_git_shortstat(" 3 files changed, 10 insertions(+), 2 deletions(-)\n");
    ASSERT_EQ(both.ins, 10);
    ASSERT_EQ(both.del, 2);
    ASSERT_EQ(tui::text::parse_git_shortstat(" 1 file changed, 1 insertion(+)\n").ins, 1);
    ASSERT_EQ(tui::text::parse_git_shortstat(" 1 file changed, 5 deletions(-)\n").del, 5);
    const auto empty = tui::text::parse_git_shortstat("");
    ASSERT_EQ(empty.ins, 0);
    ASSERT_EQ(empty.del, 0);
}

TEST(git_diff_stat_ignores_crlf_only_line_churn) {
    // A Windows checkout read from WSL: the worktree is CRLF, the index is LF.
    // Every line differs byte-for-byte, but nothing changed, so the prompt must
    // not report the whole tree as one insertion and one deletion per line.
    PromptRepo repo("crlf");
    repo.write("a.txt", "one\r\ntwo\r\n");
    const auto stat = tui::git_reads::read_diff_stat(repo.dir.string());
    ASSERT_EQ(stat.ins, 0);
    ASSERT_EQ(stat.del, 0);
}

TEST(git_diff_stat_still_counts_real_changes) {
    PromptRepo repo("real");
    repo.write("a.txt", "one\r\nTWO\r\nthree\r\n");
    const auto stat = tui::git_reads::read_diff_stat(repo.dir.string());
    ASSERT_EQ(stat.ins, 2);
    ASSERT_EQ(stat.del, 1);
}

TEST(git_status_read_reports_branch_and_tracked_work) {
    PromptRepo repo("status");
    repo.write("a.txt", "one\r\nTWO\r\n");
    const auto st = tui::git_reads::read_status(repo.dir.string());
    ASSERT_EQ(st.branch, "main");
    ASSERT(st.tracked);
    ASSERT(st.dirty);
}

TEST(git_prompt_no_diff) {
    std::string r = tui::text::git_prompt("myproject", "main", 0, 0);
    ASSERT(r.find("myproject") != std::string::npos);
    ASSERT(r.find("main") != std::string::npos);
    ASSERT(!r.empty());
    // First char should be the box-drawing ┌ (U+250C, 3 UTF-8 bytes: E2 94 8C)
    ASSERT_EQ(static_cast<unsigned char>(r[0]), 0xE2);
    ASSERT_EQ(static_cast<unsigned char>(r[1]), 0x94);
    ASSERT_EQ(static_cast<unsigned char>(r[2]), 0x8C);
    // Should contain the ❯ delimiter
    ASSERT(r.find("\u276f") != std::string::npos);
    // No +/- indicators
    ASSERT(r.find('+') == std::string::npos);
    ASSERT(r.find('-') == std::string::npos);
}

TEST(git_prompt_with_diff) {
    std::string r = tui::text::git_prompt("proj", "feature/x", 3, 1);
    ASSERT(r.find("proj") != std::string::npos);
    ASSERT(r.find("feature/x") != std::string::npos);
    ASSERT(r.find("+3") != std::string::npos);
    ASSERT(r.find("-1") != std::string::npos);
}

TEST(git_prompt_insertions_only) {
    std::string r = tui::text::git_prompt("x", "fix", 5, 0);
    ASSERT(r.find("+5") != std::string::npos);
}

TEST(git_prompt_deletions_only) {
    std::string r = tui::text::git_prompt("x", "fix", 0, 2);
    ASSERT(r.find("-2") != std::string::npos);
}

TEST(git_prompt_empty_project) {
    std::string r = tui::text::git_prompt("", "main", 0, 0);
    ASSERT(r.find("main") != std::string::npos);
}

TEST(col_to_byte_ascii) {
    // "hello" = 5 bytes, 5 columns
    ASSERT_EQ(tui::text::col_to_byte("hello", 0), (size_t)0);
    ASSERT_EQ(tui::text::col_to_byte("hello", 3), (size_t)3);
    ASSERT_EQ(tui::text::col_to_byte("hello", 5), (size_t)5);
    ASSERT_EQ(tui::text::col_to_byte("hello", 99), (size_t)5);
}

TEST(col_to_byte_utf8) {
    // "┌ a" = ┌(3 bytes,1 col) + space(1 byte,1 col) + a(1 byte,1 col)
    std::string s = "\u250c a";
    ASSERT_EQ(tui::text::col_to_byte(s, 0), (size_t)0); // col 0 → byte 0
    ASSERT_EQ(tui::text::col_to_byte(s, 1), (size_t)3); // col 1 → byte 3 (past ┌)
    ASSERT_EQ(tui::text::col_to_byte(s, 2), (size_t)4); // col 2 → byte 4 (past space)
    ASSERT_EQ(tui::text::col_to_byte(s, 3), (size_t)5); // col 3 → byte 5 (past 'a')
}

TEST(col_to_byte_git_prompt) {
    std::string p = tui::text::git_prompt("proj", "fix", 3, 1);
    // p = "┌ proj fix +3/-1 ❯ " (roughly: ┌=1col, sp=1, proj=4, sp=1, fix=3, ...)
    // Verify column 0 always maps to byte 0.
    ASSERT_EQ(tui::text::col_to_byte(p, 0), (size_t)0);
    // Verify the whole string is reachable.
    int total = tui::text::display_cols(p);
    ASSERT(tui::text::col_to_byte(p, total) <= p.size());
}

TEST(textutil_spinner_frames) {
    // The round spinner cycle; the ASCII fallback must also yield a full
    // frame cycle so animation never stalls.
    for (int i = 0; i < 4; ++i)
        ASSERT(!std::string(tui::text::glyph::spinner_round(i)).empty());
    ASSERT(std::string(tui::text::glyph::spinner_round(0)) !=
           std::string(tui::text::glyph::spinner_round(1)));
}

// ── Test: action registry is idempotent (feeds re-merge on refresh) ──

TEST(action_registry_idempotent_register) {
    tui::ActionRegistry reg;
    std::vector<std::string> calls;
    reg.register_action("core.test.a", [&](const std::string&) { calls.emplace_back("first"); });
    // Re-registering the same key (a feed refresh while the handler runs)
    // must NOT replace the live lambda.
    reg.register_action("core.test.a", [&](const std::string&) { calls.emplace_back("second"); });
    ASSERT(reg.has("core.test.a"));
    ASSERT(reg.dispatch("core.test.a", "x"));
    ASSERT_EQ(calls.size(), 1u);
    ASSERT_EQ(calls[0], "first");
    ASSERT_FALSE(reg.dispatch("core.test.missing", ""));
}

// ---------------------------------------------------------------------------
// Tool display: human-readable call description + single-line close
// (feat/tool-display-revamp)
// ---------------------------------------------------------------------------

namespace {

tui::rich::Line ts_line(const std::string& body) {
    tui::rich::Line ln;
    ln.runs.push_back({"[10:00:00] ", tui::P_REASONING, false, true});
    tui::rich::Run r;
    r.pair = tui::P_STATUS;
    r.text = body;
    ln.runs.push_back(std::move(r));
    return ln;
}

// The display reads a tool's verb and its self-description from the registry.
// These fakes stand in for the real tools so the display logic can be tested
// without building the whole core set; that the *real* tools declare their
// words is asserted against register_default_tools in run_tests.cpp.
class NamedTool : public agent::Tool {
public:
    NamedTool(std::string name, std::string summary)
        : name_(std::move(name)), summary_(std::move(summary)) {}
    std::string name() const noexcept override { return name_; }
    std::string description() const noexcept override { return name_; }
    agent::json parameters_schema() const override { return agent::json::object(); }
    std::string summarize(const agent::json& args) const override {
        return summary_.empty() ? name_ : summary_ + " " + args.dump();
    }
    agent::ToolResult execute(const agent::json&) const override { return {}; }

private:
    std::string name_;
    std::string summary_;
};

// The registry is not movable (it guards its entries with a mutex), so it is
// built in place rather than returned from a lambda.
struct DisplayRegistry {
    agent::ToolRegistry reg;
    DisplayRegistry() {
        const auto add = [this](const char* name, const char* verb) {
            reg.register_tool(std::make_unique<NamedTool>(name, ""), "core_tools",
                              agent::ToolMeta{verb});
        };
        add("read", "reading");
        add("write", "writing");
        add("search", "searching");
        add("bash", "hacking");
        add("process_start", "spawning");
        add("tasks", "tasks");
        add("todowrite", "planning");
        add("delegate", "delegating");
    }
};

agent::ToolRegistry& display_registry() {
    static DisplayRegistry holder;
    return holder.reg;
}

// Thin wrappers so the tests below read as before: they exercise the display
// logic, not the registry plumbing.
std::string describe(const std::string& name, const agent::json& args) {
    return tui::tool_display::describe_tool_call(name, args, display_registry());
}

std::string verb(bool compressing, agent::RunState state, const std::string& tool) {
    return tui::tool_display::activity_verb(compressing, state, tool, display_registry());
}

} // namespace

TEST(tool_display_bash_shows_command_not_name) {
    std::string d =
        describe("bash", agent::json{{"command", "grep -rn CancellationToken src/ include/"}});
    ASSERT(d.find("bash") == std::string::npos);
    ASSERT(d.find("grep -rn CancellationToken src/ include/") != std::string::npos);
}

TEST(tool_display_bash_long_command_truncated) {
    std::string long_cmd(300, 'x');
    std::string d = describe("bash", agent::json{{"command", long_cmd}});
    ASSERT(d.size() < long_cmd.size());
    ASSERT(d.find("…") != std::string::npos);
}

TEST(tool_display_read_shows_path) {
    std::string d = describe("read", agent::json{{"path", "include/agent/config.h"}});
    ASSERT_EQ(d, "read include/agent/config.h");
}

TEST(tool_display_write_shows_path) {
    std::string d = describe(
        "write", agent::json{{"path", "lib/compressor.cpp"}, {"edits", agent::json::array()}});
    ASSERT_EQ(d, "write lib/compressor.cpp");
}

TEST(tool_display_search_shows_pattern_and_path) {
    std::string d =
        describe("search", agent::json{{"pattern", "CancellationToken"}, {"path", "src/"}});
    ASSERT_EQ(d, "search CancellationToken in src/");
    std::string d2 = describe("search", agent::json{{"pattern", "foo"}});
    ASSERT_EQ(d2, "search foo");
}

TEST(tool_display_read_relativizes_workspace_path) {
    agent::Workspace::set_root("/tmp/amber_td_ws88");
    std::string d =
        describe("read", agent::json{{"path", "/tmp/amber_td_ws88/include/agent/config.h"}});
    ASSERT_EQ(d, "read include/agent/config.h");
    agent::Workspace::set_root(".");
}

TEST(tool_display_write_relativizes_workspace_path) {
    agent::Workspace::set_root("/tmp/amber_td_ws88");
    std::string d =
        describe("write", agent::json{{"path", "/tmp/amber_td_ws88/lib/compressor.cpp"}});
    ASSERT_EQ(d, "write lib/compressor.cpp");
    agent::Workspace::set_root(".");
}

TEST(tool_display_search_relativizes_path_in_clause) {
    agent::Workspace::set_root("/tmp/amber_td_ws88");
    std::string d = describe("search", agent::json{{"pattern", "CancellationToken"},
                                                   {"path", "/tmp/amber_td_ws88/src/"}});
    ASSERT_EQ(d, "search CancellationToken in src/");
    agent::Workspace::set_root(".");
}

TEST(tool_display_keeps_outside_absolute_path) {
    agent::Workspace::set_root("/tmp/amber_td_ws88");
    std::string d = describe("read", agent::json{{"path", "/etc/hosts"}});
    ASSERT_EQ(d, "read /etc/hosts");
    agent::Workspace::set_root(".");
}

TEST(tool_display_relative_input_unchanged) {
    agent::Workspace::set_root("/tmp/amber_td_ws88");
    std::string d = describe("read", agent::json{{"path", "include/agent/config.h"}});
    ASSERT_EQ(d, "read include/agent/config.h");
    agent::Workspace::set_root(".");
}

TEST(tool_display_result_line_relativizes) {
    agent::Workspace::set_root("/tmp/amber_td_ws88");
    auto ln = tui::tool_display::result_line(
        "read", agent::json{{"path", "/tmp/amber_td_ws88/include/agent/config.h"}}, true,
        "line one\nline two\n", "", display_registry());
    std::string text;
    for (const auto& r : ln.runs)
        text += r.text;
    ASSERT(text.find("read include/agent/config.h") != std::string::npos);
    ASSERT(text.find("/tmp/amber_td_ws88") == std::string::npos);
    agent::Workspace::set_root(".");
}

TEST(tool_display_unknown_tool_falls_back) {
    std::string d = describe("todowrite", agent::json{{"task", "x"}});
    ASSERT(d.find("todowrite") == 0);
    ASSERT(!d.empty());
}

TEST(tool_display_empty_args_safe) {
    ASSERT(!describe("bash", agent::json::object()).empty());
    ASSERT(!describe("bash", agent::json::array()).empty());
}

TEST(tool_display_close_keeps_timestamp) {
    tui::rich::Line open = ts_line("◐ ls -la");
    tui::rich::Line summary;
    tui::rich::Run icon;
    icon.pair = tui::P_GIT_PLUS;
    icon.text = "✓";
    tui::rich::Run rest;
    rest.pair = tui::P_STATUS;
    rest.text = " ls -la → exit 0 (3 lines)";
    summary.runs.push_back(std::move(icon));
    summary.runs.push_back(std::move(rest));
    tui::rich::Line closed = tui::tool_display::close_tool_line(open, summary);
    ASSERT(!closed.runs.empty());
    ASSERT_EQ(closed.runs[0].text, "[10:00:00] ");
    ASSERT(closed.runs[0].dim);
    ASSERT(closed.runs.size() >= 3u);
}

TEST(tool_display_elapsed_label_formatting) {
    // One formatter for every number the UI shows (agent::compact): the label
    // never grows into "1m 05s" / "1h 02m".
    ASSERT_EQ(tui::tool_display::elapsed_label(0), "0s");
    ASSERT_EQ(tui::tool_display::elapsed_label(12), "12s");
    ASSERT_EQ(tui::tool_display::elapsed_label(65), "1.1m");
    ASSERT_EQ(tui::tool_display::elapsed_label(3725), "1h");
}

TEST(tool_display_working_label) {
    std::string w = tui::tool_display::working_label("◐", "working", 12);
    ASSERT(w.find("◐") == 0);
    ASSERT(w.find("working") != std::string::npos);
    ASSERT(w.find("12s") != std::string::npos);
}

// The painter sweeps a highlight over the verb alone, so the label has to come
// apart at the verb's boundaries without losing a byte.
TEST(tool_display_working_parts_split_out_the_verb) {
    const auto p = tui::tool_display::working_parts("◐", "searching", 12, "grep x");
    ASSERT_EQ(p.glyph, "◐");
    ASSERT_EQ(p.verb, "searching");
    ASSERT_EQ(p.tail, " 12s · grep x");
    ASSERT_EQ(p.glyph + " " + p.verb + p.tail,
              tui::tool_display::working_label("◐", "searching", 12, "grep x"));
}

TEST(tool_display_working_label_with_task) {
    std::string w =
        tui::tool_display::working_label("◐", "searching", 12, "grep -rn CancellationToken src/");
    ASSERT(w.find("◐") == 0);
    ASSERT(w.find("searching") != std::string::npos);
    ASSERT(w.find("12s") != std::string::npos);
    ASSERT(w.find("· grep -rn CancellationToken src/") != std::string::npos);
}

TEST(tool_display_working_label_task_truncated) {
    std::string long_task(80, 'x');
    std::string w = tui::tool_display::working_label("◐", "working", 5, long_task);
    size_t pos = w.find("· ");
    ASSERT(pos != std::string::npos);
    std::string shown = w.substr(pos + std::string("· ").size());
    ASSERT(tui::text::display_cols(shown) <= 40);
    ASSERT(shown.find("…") != std::string::npos);
}

TEST(tool_display_working_label_task_omitted_when_empty) {
    std::string w = tui::tool_display::working_label("◐", "working", 5, "");
    ASSERT(w.find("·") == std::string::npos);
}

// The live intent is the assistant's own last sentence, made row-sized.
TEST(tool_display_intent_takes_the_last_sentence_and_drops_the_lead) {
    const std::string text = "Let me check the parser.\nI'll run the tests now.\n";
    ASSERT_EQ(tui::tool_display::intent_from_narration(text), "run the tests now.");
}

TEST(tool_display_intent_strips_markdown_and_caps) {
    const std::string text = "- **checking** `src/parser.cpp` " + std::string(80, 'x');
    const std::string intent = tui::tool_display::intent_from_narration(text);
    ASSERT(!intent.empty());
    ASSERT(intent.find("**") == std::string::npos);
    ASSERT(intent.find('`') == std::string::npos);
    ASSERT(tui::text::display_cols(intent) <= 60);
}

TEST(tool_display_intent_ignores_code_fences) {
    ASSERT(tui::tool_display::intent_from_narration("```\nint x = 1;\n```\n").empty());
    ASSERT(tui::tool_display::intent_from_narration("   \n\n").empty());
}

TEST(tool_display_stuck_hint_starts_at_sixty_seconds) {
    ASSERT(tui::tool_display::stuck_hint(59).empty());
    const std::string hint = tui::tool_display::stuck_hint(60);
    ASSERT(hint.find("no progress for 60s") != std::string::npos);
    ASSERT(hint.find("Ctrl+C") != std::string::npos);
}

TEST(tool_display_working_label_with_intent) {
    const std::string w =
        tui::tool_display::working_label("◐", "hacking", 12, "make test", "checking the parser");
    ASSERT(w.find("hacking") != std::string::npos);
    ASSERT(w.find("12s · checking the parser · make test") != std::string::npos);
}

TEST(tool_display_activity_verb_waiting_state_with_tool_uses_tool_verb) {
    // Reported bug: a tool executing under RunState::Waiting read "waiting".
    std::string v = verb(false, agent::RunState::Waiting, "read");
    ASSERT_EQ(v, "reading");
}

TEST(tool_display_activity_verb_idle_with_tool_uses_tool_verb) {
    std::string v = verb(false, agent::RunState::Idle, "search");
    ASSERT_EQ(v, "searching");
}

TEST(tool_display_activity_verb_bash_is_hacking) {
    std::string v = verb(false, agent::RunState::Idle, "bash");
    ASSERT_EQ(v, "hacking");
}

TEST(tool_display_activity_verb_write_is_writing) {
    std::string v = verb(false, agent::RunState::Idle, "write");
    ASSERT_EQ(v, "writing");
}

TEST(tool_display_activity_verb_waiting_reserved_when_no_tool) {
    std::string v = verb(false, agent::RunState::Waiting, "");
    ASSERT_EQ(v, "waiting");
}

TEST(tool_display_activity_verb_state_words_without_tool) {
    ASSERT_EQ(verb(false, agent::RunState::Thinking, ""), "thinking");
    ASSERT_EQ(verb(false, agent::RunState::Streaming, ""), "talking");
    ASSERT_EQ(verb(false, agent::RunState::Error, ""), "retrying");
}

TEST(tool_display_activity_verb_compressing_wins) {
    std::string v = verb(true, agent::RunState::Streaming, "read");
    ASSERT_EQ(v, "compressing");
}

TEST(tool_display_activity_verb_unknown_tool_is_working) {
    ASSERT_EQ(verb(false, agent::RunState::Idle, ""), "working");
    ASSERT_EQ(verb(false, agent::RunState::Idle, "frobnicate"), "working");
}

TEST(tool_display_activity_verb_mcp_prefix_calls) {
    std::string v = verb(false, agent::RunState::Idle, "mcp_files_read");
    ASSERT_EQ(v, "calling");
}

TEST(scroll_dispatch_wheel_up_delta) {
    // keys::kButton4 = wheel up: scroll back (negative delta).
    ASSERT_EQ(tui::scroll_dispatch::wheel_delta(tui::keys::kButton4), -3);
}

TEST(scroll_dispatch_wheel_down_delta) {
    // keys::kButton5 = wheel down: scroll forward (positive delta).
    ASSERT_EQ(tui::scroll_dispatch::wheel_delta(tui::keys::kButton5), 3);
}

TEST(scroll_dispatch_non_wheel_is_zero) {
    // The disconnect pin: non-wheel input (arrow keys, clicks, drags) never
    // produces a scroll delta, so prompt-history Up/Down is unaffected.
    ASSERT_EQ(tui::scroll_dispatch::wheel_delta(0), 0);
    ASSERT_EQ(tui::scroll_dispatch::wheel_delta(tui::keys::kButton1), 0);
    ASSERT_EQ(tui::scroll_dispatch::wheel_delta(tui::keys::kButton4 | tui::keys::kButton5), 0);
}

TEST(scroll_dispatch_clamp_bounds) {
    ASSERT_EQ(tui::scroll_dispatch::clamped_scroll_top(5, 0, 10), 5);
    ASSERT_EQ(tui::scroll_dispatch::clamped_scroll_top(8, 3, 10), 10);
    ASSERT_EQ(tui::scroll_dispatch::clamped_scroll_top(2, -3, 10), 0);
    ASSERT_EQ(tui::scroll_dispatch::clamped_scroll_top(0, -5, 10), 0);
    ASSERT_EQ(tui::scroll_dispatch::clamped_scroll_top(10, 5, 10), 10);
}

TEST(scroll_dispatch_follows_the_live_edge_from_the_previous_bottom) {
    // At the old bottom, and within the two-line slack, an append follows.
    ASSERT_TRUE(tui::scroll_dispatch::follows_live_edge(10, 10));
    ASSERT_TRUE(tui::scroll_dispatch::follows_live_edge(8, 10));
    ASSERT_TRUE(tui::scroll_dispatch::follows_live_edge(0, 0));
    // A reader who scrolled further up is left where they are.
    ASSERT_FALSE(tui::scroll_dispatch::follows_live_edge(7, 10));
    ASSERT_FALSE(tui::scroll_dispatch::follows_live_edge(0, 10));
}

TEST(tool_display_reasoning_badge_mapping) {
    // The badge composes INSIDE the model bracket: [model(high)].
    ASSERT_EQ(tui::tool_display::reasoning_badge("off"), "(off)");
    ASSERT_EQ(tui::tool_display::reasoning_badge("low"), "(low)");
    ASSERT_EQ(tui::tool_display::reasoning_badge("medium"), "(medium)");
    ASSERT_EQ(tui::tool_display::reasoning_badge("high"), "(high)");
    ASSERT_EQ(tui::tool_display::reasoning_badge("turbo"), "(turbo)");
}

namespace {

std::string join_runs(const tui::rich::Line& ln) {
    std::string out;
    for (const auto& r : ln.runs)
        out += r.text;
    return out;
}

} // namespace

TEST(tool_display_result_line_shows_command) {
    auto ln = tui::tool_display::result_line("bash", agent::json{{"command", "grep -rn Foo src/"}},
                                             true, "line1\nline2\n", "", display_registry());
    std::string t = join_runs(ln);
    ASSERT(t.find("grep -rn Foo src/") != std::string::npos);
    ASSERT(t.find("bash") == std::string::npos);
    // The icon conveys success — the redundant "exit 0" text is gone.
    ASSERT(t.find("exit 0") == std::string::npos);
    ASSERT(t.find("3 lines") != std::string::npos);
    ASSERT(!ln.runs.empty());
    ASSERT_EQ(ln.runs[0].pair, tui::P_GIT_PLUS);
}

TEST(tool_display_result_line_error_path) {
    auto ln =
        tui::tool_display::result_line("read", agent::json{{"path", "include/agent/config.h"}},
                                       false, "", "permission denied", display_registry());
    std::string t = join_runs(ln);
    ASSERT(t.find("read include/agent/config.h") != std::string::npos);
    ASSERT(t.find("error: permission denied") != std::string::npos);
    ASSERT_EQ(ln.runs[0].pair, tui::P_GIT_MINUS);
}

TEST(tool_display_result_line_preview_truncated) {
    std::string big(200, 'x');
    auto ln = tui::tool_display::result_line("bash", agent::json{{"command", "ls"}}, true, big, "",
                                             display_registry());
    ASSERT(join_runs(ln).find("...") != std::string::npos);
}

// A tool the harness has never heard of is no longer second-class: it declares
// its own word, and it describes its own invocation instead of the scrollback
// dumping raw JSON at the reader.
TEST(tool_display_uses_a_plugin_tools_own_meta) {
    agent::ToolRegistry reg;
    reg.register_tool(std::make_unique<NamedTool>("plugin_cdp_navigate", "navigate"), "cdp",
                      agent::ToolMeta{"browsing"});

    ASSERT_EQ(
        tui::tool_display::activity_verb(false, agent::RunState::Idle, "plugin_cdp_navigate", reg),
        "browsing");

    const std::string d = tui::tool_display::describe_tool_call(
        "plugin_cdp_navigate", agent::json{{"url", "https://example.com"}}, reg);
    ASSERT(d.find("navigate") != std::string::npos);
    ASSERT(d.find("https://example.com") != std::string::npos);
}

// A tool that declares no word is not an error and must not render blank.
TEST(tool_display_falls_back_when_a_tool_declares_no_verb) {
    agent::ToolRegistry reg;
    reg.register_tool(std::make_unique<NamedTool>("plugin_x_y", ""), "x");
    ASSERT_EQ(tui::tool_display::activity_verb(false, agent::RunState::Idle, "plugin_x_y", reg),
              "working");
}

TEST(tool_display_result_line_shows_lines_tail) {
    auto ln = tui::tool_display::result_line("bash", agent::json{{"command", "ls -la"}}, true,
                                             "a\nb\nc\n", "", display_registry());
    std::string t = join_runs(ln);
    ASSERT(t.find("ls -la") != std::string::npos);
    ASSERT(t.find("4 lines") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Approval dialog model (timeout fail-safe + countdown)
// ---------------------------------------------------------------------------

namespace {
double fake_now = 0.0;
tui::ApprovalModel make_model(int timeout_sec, int default_idx) {
    fake_now = 0.0;
    return {timeout_sec, default_idx, []() { return fake_now; }};
}
} // namespace

TEST(approval_timeout_auto_denies) {
    auto m = make_model(2, 0); // 2s timeout, default selection AllowOnce
    fake_now = 2.0;
    m.poll();
    ASSERT(m.timed_out());
    // Fail-safe: a timed-out dialog must DENY, never auto-confirm the default.
    ASSERT(m.resolve(m.selection()) == agent::Approval::Deny);
}

TEST(approval_timeout_zero_waits_forever) {
    auto m = make_model(0, 0);
    fake_now = 1000.0;
    m.poll();
    ASSERT(!m.timed_out());
}

TEST(approval_verdict_mapping) {
    auto m = make_model(0, 0);
    ASSERT(m.resolve(0) == agent::Approval::AllowOnce);
    ASSERT(m.resolve(1) == agent::Approval::AllowSession);
    ASSERT(m.resolve(2) == agent::Approval::AlwaysAllow);
    ASSERT(m.resolve(3) == agent::Approval::AlwaysDeny);
    ASSERT(m.resolve(-1) == agent::Approval::Deny); // Esc / cancel
}

TEST(approval_selection_clamps) {
    auto m = make_model(0, 0);
    m.select(99);
    ASSERT_EQ(m.selection(), 3);
    m.select(-5);
    ASSERT_EQ(m.selection(), 0);
    m.select(2);
    ASSERT_EQ(m.selection(), 2);
}

TEST(approval_countdown_decrements) {
    auto m = make_model(5, 0);
    fake_now = 2.0;
    m.poll();
    ASSERT_EQ(m.remaining_sec(), 3);
    fake_now = 6.0;
    m.poll();
    ASSERT(m.timed_out());
    ASSERT_EQ(m.remaining_sec(), 0);
}

// ---------------------------------------------------------------------------
// Setting value parsing (numeric setters must never throw)
// ---------------------------------------------------------------------------

TEST(parse_setting_int_accepts_valid) {
    auto v = tui::text::parse_setting_int("42", 0, 999);
    ASSERT(v.has_value());
    ASSERT_EQ(*v, 42);
    auto lo = tui::text::parse_setting_int("0", 0, 999);
    ASSERT(lo.has_value());
    ASSERT_EQ(*lo, 0);
    auto hi = tui::text::parse_setting_int("999", 0, 999);
    ASSERT(hi.has_value());
    ASSERT_EQ(*hi, 999);
}

TEST(parse_setting_int_rejects_garbage) {
    ASSERT(!tui::text::parse_setting_int("abc", 0, 999).has_value());
    ASSERT(!tui::text::parse_setting_int("", 0, 999).has_value());
    ASSERT(!tui::text::parse_setting_int("12x", 0, 999).has_value());
}

TEST(parse_setting_int_rejects_out_of_range) {
    ASSERT(!tui::text::parse_setting_int("-1", 0, 999).has_value());
    ASSERT(!tui::text::parse_setting_int("1000", 0, 999).has_value());
    ASSERT(!tui::text::parse_setting_int("5", 1, 4).has_value());
}

TEST(parse_setting_double_accepts_valid) {
    auto v = tui::text::parse_setting_double("0.5", 0.1, 1.0);
    ASSERT(v.has_value());
    ASSERT_EQ(v.value(), 0.5);
}

TEST(parse_setting_double_rejects_garbage) {
    ASSERT(!tui::text::parse_setting_double("x", 0.1, 1.0).has_value());
    ASSERT(!tui::text::parse_setting_double("", 0.1, 1.0).has_value());
    ASSERT(!tui::text::parse_setting_double("2.0", 0.1, 1.0).has_value());
    ASSERT(!tui::text::parse_setting_double("nan", 0.1, 1.0).has_value());
    ASSERT(!tui::text::parse_setting_double("inf", 0.1, 1.0).has_value());
    ASSERT(!tui::text::parse_setting_double("-inf", 0.1, 1.0).has_value());
}

// ---------------------------------------------------------------------------
// Signal state (async-signal-safe shutdown flag)
// ---------------------------------------------------------------------------

TEST(signal_state_consume_once) {
    tui::SignalState s;
    s.raise(SIGTERM);
    s.raise(SIGTERM);
    ASSERT(s.consume());
    ASSERT_EQ(s.signal(), SIGTERM);
    ASSERT(!s.consume());
}

// ---------------------------------------------------------------------------
// Event routing (window-stamped events) + approval deny-on-shutdown
// ---------------------------------------------------------------------------

TEST(route_event_targets_stamped_window) {
    std::vector<std::unique_ptr<tui::Window>> windows;
    windows.push_back(std::make_unique<tui::Window>());
    windows.push_back(std::make_unique<tui::Window>());
    windows[0]->id = 10;
    windows[1]->id = 11;
    tui::AgentEvent ev;
    ev.window_id = 11;
    ASSERT(route_event(windows, ev, 0) == windows[1].get());
}

TEST(route_event_drops_unknown_window) {
    std::vector<std::unique_ptr<tui::Window>> windows;
    windows.push_back(std::make_unique<tui::Window>());
    tui::AgentEvent ev;
    ev.window_id = 7;
    ASSERT(route_event(windows, ev, 0) == nullptr);
}

TEST(route_event_npos_routes_to_active) {
    std::vector<std::unique_ptr<tui::Window>> windows;
    windows.push_back(std::make_unique<tui::Window>());
    windows.push_back(std::make_unique<tui::Window>());
    tui::AgentEvent ev;
    ev.window_id = std::string::npos;
    ASSERT(route_event(windows, ev, 1) == windows[1].get());
}

TEST(route_event_survives_window_erase) {
    // Stamped events must follow their window, not a vector index that
    // shifts when another window is closed.
    std::vector<std::unique_ptr<tui::Window>> windows;
    windows.push_back(std::make_unique<tui::Window>());
    windows.push_back(std::make_unique<tui::Window>());
    windows.push_back(std::make_unique<tui::Window>());
    windows[0]->id = 10;
    windows[1]->id = 11;
    windows[2]->id = 12;
    tui::Window* stamped = windows[2].get();
    tui::AgentEvent ev;
    ev.window_id = 12;
    windows.erase(windows.begin()); // close window 0
    ASSERT(route_event(windows, ev, 0) == stamped);
}

TEST(deny_all_pending_approvals_resolves_all) {
    std::queue<tui::AgentEvent> q;
    for (int i = 0; i < 3; ++i) {
        tui::AgentEvent ev;
        ev.type = tui::AgentEvent::Approval;
        ev.approval_promise = std::make_shared<std::promise<agent::Approval>>();
        q.push(std::move(ev));
    }
    std::vector<std::future<agent::Approval>> futures;
    std::queue<tui::AgentEvent> copy = q;
    while (!copy.empty()) {
        futures.push_back(copy.front().approval_promise->get_future());
        copy.pop();
    }
    deny_all_pending_approvals(q);
    ASSERT(q.empty());
    for (auto& f : futures) {
        ASSERT(f.get() == agent::Approval::Deny);
    }
}

// ---------------------------------------------------------------------------
// TUI-01: UTF-8 wrap must count display columns, not character count.
// A wide CJK character takes 2 columns; wrapping at width N must not
// produce lines wider than N display columns.
// ---------------------------------------------------------------------------
TEST(tui01_wrap_counts_display_cols_for_wide_chars) {
    // Set UTF-8 locale so wcwidth returns 2 for CJK characters.
    setlocale(LC_ALL, "en_US.UTF-8");
    // Each CJK char is 2 display columns. Wrap at 4 columns should
    // fit 2 CJK chars per line (4 cols), not 4 (which would be 8 cols).
    std::string cjk = "\u4e2d\u6587\u6d4b\u8bd5"; // 中文测试
    auto lines = tui::text::wrap(cjk, 4);
    ASSERT_FALSE(lines.empty());
    for (const auto& l : lines)
        ASSERT(tui::text::display_cols(l) <= 4);
    setlocale(LC_ALL, "C");
}

// ---------------------------------------------------------------------------
// TUI-02: col_to_byte must round-trip with display_cols for wide chars.
// ---------------------------------------------------------------------------
TEST(tui01_col_to_byte_wide_char_boundary) {
    setlocale(LC_ALL, "en_US.UTF-8");
    std::string s = "ab\u4e2d\u6587"; // ab中文
    // display_cols: a=1, b=1, 中=2, 文=2 → total 6
    ASSERT_EQ(tui::text::display_cols(s), 6);
    // col 2 is the start of 中 (byte offset 2)
    ASSERT_EQ(tui::text::col_to_byte(s, 2), (size_t)2);
    // col 4 is the start of 文 (byte offset 5: 2 ASCII + 3 for 中)
    ASSERT_EQ(tui::text::col_to_byte(s, 4), (size_t)5);
    setlocale(LC_ALL, "C");
}

// ---------------------------------------------------------------------------
// ISSUE #106: Alt+number window switching + /window set [N]
// Hexagonal refactor: KeyBinder (pure), WindowOps (use-case), ports.
// These tests specify the target behavior. RED phase — stubs return
// None/{false,"not implemented"}, so all assertions fail.
// ---------------------------------------------------------------------------

namespace {

// Mock WindowOpsPort for testing WindowOps in isolation.
struct MockWindowOpsPort : public tui::WindowOpsPort {
    std::set<size_t> busy; // per-window-index busy set
    int on_switch_calls = 0;
    int on_close_calls = 0;
    int redraw_calls = 0;
    std::string last_status;

    bool is_busy(size_t idx) const override { return busy.count(idx) != 0; }
    void on_switch() override { ++on_switch_calls; }
    void on_close() override { ++on_close_calls; }
    void redraw() override { ++redraw_calls; }
    void status(const std::string& msg) override { last_status = msg; }
};

// Load keybindings.json from the repo root for KeyBinder tests.
nlohmann::json load_test_keybindings() {
    std::ifstream f("keybindings.json");
    if (!f.is_open())
        f.open("tui/../keybindings.json");
    nlohmann::json j;
    f >> j;
    return j;
}

} // namespace

// --- KeyBinder tests (v2 action IDs) ---

TEST(agent_mode_cycles_read_write_yolo_and_wraps) {
    using agent::AgentMode;
    ASSERT(agent::next_mode(AgentMode::Read) == AgentMode::Write);
    ASSERT(agent::next_mode(AgentMode::Write) == AgentMode::Yolo);
    ASSERT(agent::next_mode(AgentMode::Yolo) == AgentMode::Read);
}

// #612: terminals send Shift+Tab as KEY_BTAB. It is a distinct key in the L1
// vocabulary, and the shipped binding table must route it to the mode cycle so
// the main prompt does not swallow it.
TEST(keybinder_shift_tab_selects_the_mode_cycle_action) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;
    const auto binding = kb.dispatch({tui::keys::kBtab, std::nullopt}, state);
    ASSERT_EQ(binding.action, std::string("ui.mode.cycle"));
}

TEST(keybinder_meta_digit_maps_to_window_set) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;
    state.window_count = 3;
    // 0xB1 = meta-encoded Alt+1 -> the /window set action with arg "1".
    auto binding = kb.dispatch({0xB1, std::nullopt}, state);
    ASSERT_EQ(binding.action, std::string("core.window.set"));
    ASSERT_EQ(binding.arg, std::string("1"));
}

TEST(keybinder_esc_digit_maps_to_window_set) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;
    state.window_count = 5;
    auto binding = kb.dispatch({27, '3'}, state);
    ASSERT_EQ(binding.action, std::string("core.window.set"));
    ASSERT_EQ(binding.arg, std::string("3"));
}

TEST(keybinder_esc_states_use_the_same_escape_action) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState drawer;
    drawer.drawer_open = true;
    ASSERT_EQ(kb.dispatch({27, std::nullopt}, drawer).arg, std::string("drawer"));

    tui::InputState busy;
    busy.busy = true;
    ASSERT_EQ(kb.dispatch({27, std::nullopt}, busy).arg, std::string("busy"));

    tui::InputState idle;
    ASSERT_EQ(kb.dispatch({27, std::nullopt}, idle).arg, std::string("idle"));
    ASSERT_EQ(kb.dispatch({27, std::nullopt}, idle).action, std::string("ui.escape"));
}

// ESC is a prefix over a closed vocabulary: digits and letters. The input loop
// reads one byte to resolve it, so the vocabulary is what decides whether that
// byte is part of an escape sequence or a key of its own: a byte outside it is
// put back, which is why Ctrl+C queued behind ESC still quits.
TEST(keybinder_esc_prefix_vocabulary_is_closed) {
    ASSERT(tui::esc_prefix_key('1'));
    ASSERT(tui::esc_prefix_key('9'));
    ASSERT(tui::esc_prefix_key('b'));
    ASSERT(tui::esc_prefix_key('B'));
    ASSERT(tui::esc_prefix_key('m'));
    ASSERT(tui::esc_prefix_key('M'));
    ASSERT(tui::esc_prefix_key('a')); // Alt+letter chords, e.g. queue recall
    ASSERT(tui::esc_prefix_key('q'));

    ASSERT(!tui::esc_prefix_key('0'));  // no window 0
    ASSERT(!tui::esc_prefix_key('\t')); // completion
    ASSERT(!tui::esc_prefix_key(27));   // ESC itself
    ASSERT(!tui::esc_prefix_key(3));    // Ctrl+C quits
}

TEST(keybinder_queue_keys_map_to_queue_actions) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;
    ASSERT_EQ(kb.dispatch({27, 'q'}, state).action, std::string("ui.queue.recall"));
    ASSERT_EQ(kb.dispatch({27, 'x'}, state).action, std::string("ui.queue.clear"));
}

TEST(keybinder_ctrl_n_maps_to_new_window) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;
    auto binding = kb.dispatch({14, std::nullopt}, state); // Ctrl+N
    ASSERT_EQ(binding.action, std::string("core.window.new"));
}

TEST(keybinder_busy_does_not_block_window_switch) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;
    state.busy = true;
    state.window_count = 3;
    auto binding = kb.dispatch({0xB1, std::nullopt}, state);
    ASSERT_EQ(binding.action, std::string("core.window.set"));
    ASSERT_EQ(binding.arg, std::string("1"));
}

TEST(keybinder_busy_does_not_block_new_window) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;
    state.busy = true;
    ASSERT_EQ(kb.dispatch({14, std::nullopt}, state).action, std::string("core.window.new"));
}

TEST(keybinder_esc_digit_switches_while_busy) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;
    state.busy = true;
    state.window_count = 5;
    ASSERT_EQ(kb.dispatch({27, '3'}, state).action, std::string("core.window.set"));
}

TEST(keybinder_alt_and_ctrl_bindings_are_action_ids) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;

    ASSERT_EQ(kb.dispatch({0xB0, std::nullopt}, state).action, std::string("core.panel"));
    ASSERT_EQ(kb.dispatch({23, std::nullopt}, state).action,
              std::string("ui.input.delete_word")); // Ctrl+W
    ASSERT_EQ(kb.dispatch({27, 'b'}, state).action, std::string("ui.input.delete_word"));
    ASSERT_EQ(kb.dispatch({27, 'm'}, state).action, std::string("ui.mouse.toggle"));
}

TEST(keybinder_scope_filters_the_binding) {
    const auto json = nlohmann::json::parse(R"({
        "version": 2,
        "bindings": [
            {"key": "ctrl+n", "action": "ui.test", "scope": "menu"}
        ]
    })");
    auto kb = tui::KeyBinder(json);
    tui::InputState input;
    input.scope = "input";
    ASSERT_TRUE(kb.dispatch({14, std::nullopt}, input).action.empty());
    tui::InputState menu;
    menu.scope = "menu";
    ASSERT_EQ(kb.dispatch({14, std::nullopt}, menu).action, std::string("ui.test"));
}

// A table that cannot be used installs nothing rather than guessing: a v2
// entry missing its key or action is skipped, and a non-object file leaves the
// binder empty.
TEST(keybinder_ignores_an_unusable_table) {
    auto empty = tui::KeyBinder(nlohmann::json::array());
    ASSERT(empty.bindings().empty());

    const auto json = nlohmann::json::parse(R"({
        "version": 2,
        "bindings": [
            {"key": "", "action": "ui.test"},
            {"key": "ctrl+x", "action": ""},
            {"key": "ctrl+x", "action": "ui.test", "when": "sometimes"},
            {"key": "ctrl+x", "action": "ui.test"}
        ]
    })");
    auto kb = tui::KeyBinder(json);
    ASSERT_EQ(kb.bindings().size(), 1u);
    tui::InputState state;
    ASSERT_EQ(kb.dispatch({24, std::nullopt}, state).action, std::string("ui.test"));
}

TEST(keybinder_plugin_collision_loses_to_core) {
    auto kb = tui::KeyBinder(
        load_test_keybindings(),
        {agent::KeyBinding{"ctrl+n", "plugin.demo.other", "", "global", "always", "demo"}});
    tui::InputState state;
    ASSERT_EQ(kb.dispatch({14, std::nullopt}, state).action, std::string("core.window.new"));
    ASSERT_EQ(kb.collisions(), 1u);
}

// A v1 file is a map of internal intents, not action IDs. It keeps working:
// the intents translate, and the coded ESC behaviour stays because v1 never
// expressed it in the table.
// ESC is the drawer's close key while the drawer owns the screen, even when
// the terminal already delivered the ESC followup byte. Switching windows out
// from under an open completion list is the regression this pins.
TEST(keybinder_drawer_esc_beats_a_followup) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;
    state.drawer_open = true;
    state.window_count = 5;
    auto binding = kb.dispatch({27, '3'}, state);
    ASSERT_EQ(binding.action, std::string("ui.escape"));
    ASSERT_EQ(binding.arg, std::string("drawer"));
}

TEST(keybinder_v1_map_translates_intents) {
    const auto json = nlohmann::json::parse(R"({
        "alt+0": {"action": "open_panels"},
        "alt+1": {"action": "switch_window", "arg": 0},
        "ctrl+n": {"action": "new_window"},
        "ctrl+c": {"action": "cancel_or_quit"},
        "ctrl+w": {"action": "delete_word"},
        "alt+m": {"action": "toggle_mouse"},
        "esc+digit": {"action": "switch_window_by_digit"},
        "esc+b": {"action": "delete_word"}
    })");
    auto kb = tui::KeyBinder(json);
    ASSERT_EQ(kb.collisions(), 0u);
    tui::InputState state;
    ASSERT_EQ(kb.dispatch({0xB0, std::nullopt}, state).action, std::string("core.panel"));
    auto one = kb.dispatch({0xB1, std::nullopt}, state);
    ASSERT_EQ(one.action, std::string("core.window.set"));
    ASSERT_EQ(one.arg, std::string("1"));
    ASSERT_EQ(kb.dispatch({14, std::nullopt}, state).action, std::string("core.window.new"));
    ASSERT_EQ(kb.dispatch({3, std::nullopt}, state).action, std::string("ui.cancel_or_quit"));
    ASSERT_EQ(kb.dispatch({23, std::nullopt}, state).action, std::string("ui.input.delete_word"));
    ASSERT_EQ(kb.dispatch({27, 'm'}, state).action, std::string("ui.mouse.toggle"));
    ASSERT_EQ(kb.dispatch({27, 'b'}, state).action, std::string("ui.input.delete_word"));
    ASSERT_EQ(kb.dispatch({27, '4'}, state).action, std::string("core.window.set"));
    ASSERT_EQ(kb.dispatch({27, std::nullopt}, state).arg, std::string("idle"));
}

TEST(keybinder_shipped_table_is_complete_and_collision_free) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    ASSERT_EQ(kb.collisions(), 0u);
    for (const auto& binding : kb.bindings()) {
        ASSERT_FALSE(binding.key.empty());
        ASSERT_FALSE(binding.action.empty());
        ASSERT(binding.scope == "global" || binding.scope == "input" || binding.scope == "menu" ||
               binding.scope == "dialog" || binding.scope == "list");
        ASSERT(binding.when == "always" || binding.when == "drawer" || binding.when == "busy" ||
               binding.when == "idle");
    }
}

TEST(keybinder_loads_bindings_from_json) {
    auto kb = tui::KeyBinder(load_test_keybindings());
    tui::InputState state;
    state.window_count = 9;
    // Alt+9 = 0xB9 -> /window set 9
    auto binding = kb.dispatch({0xB9, std::nullopt}, state);
    ASSERT_EQ(binding.action, std::string("core.window.set"));
    ASSERT_EQ(binding.arg, std::string("9"));
}

TEST(macos_option_digit_maps_digit_row) {
    // The literal characters macOS terminals send for Option+1..9,0 with
    // default Option settings (US layout).
    ASSERT_EQ(tui::macos_option_digit(0x00A1), 1); // ¡
    ASSERT_EQ(tui::macos_option_digit(0x2122), 2); // ™
    ASSERT_EQ(tui::macos_option_digit(0x00A3), 3); // £
    ASSERT_EQ(tui::macos_option_digit(0x00A2), 4); // ¢
    ASSERT_EQ(tui::macos_option_digit(0x221E), 5); // ∞
    ASSERT_EQ(tui::macos_option_digit(0x00A6), 6); // §
    ASSERT_EQ(tui::macos_option_digit(0x00B6), 7); // ¶
    ASSERT_EQ(tui::macos_option_digit(0x2022), 8); // •
    ASSERT_EQ(tui::macos_option_digit(0x00AA), 9); // ª
    ASSERT_EQ(tui::macos_option_digit(0x00BA), 0); // º
}

TEST(macos_option_digit_rejects_other_codepoints) {
    ASSERT_EQ(tui::macos_option_digit('1'), -1);
    ASSERT_EQ(tui::macos_option_digit(0x00DF), -1); // ß = Option+S
    ASSERT_EQ(tui::macos_option_digit(0x20AC), -1); // €
    ASSERT_EQ(tui::macos_option_digit(0x222B), -1); // ∫ = Option+B, not a digit
}

TEST(usage_ledger_tree_sums_sources_and_resets) {
    tui::UsageLedger ledger;
    ledger.main.add(100, 10);
    ledger.subagents.add(200, 20);
    ledger.compression.add(300, 30);
    ledger.watch.add(400, 40);
    ledger.inherited.add(500, 50);
    const agent::UsageTotals tree = ledger.tree();
    ASSERT_EQ(tree.prompt_tokens, 1500L);
    ASSERT_EQ(tree.completion_tokens, 150L);
    ASSERT(tree.measured);
    ledger.reset();
    ASSERT_EQ(ledger.tree().prompt_tokens, 0L);
    ASSERT_EQ(ledger.tree().completion_tokens, 0L);
    ASSERT(!ledger.tree().measured);
}

TEST(usage_ledger_round_trips_session_meta) {
    tui::UsageLedger before;
    before.main.add(1000, 100);
    before.subagents.add(2000, 200);
    before.compression.add(3000, 300);
    before.watch.add(4000, 400);
    before.inherited.add(5000, 500);
    before.main.add(0, 0, -1, -1, 9);
    agent::json meta = agent::json::object();
    tui::save_usage(meta, before);
    tui::UsageLedger after;
    tui::load_usage(meta, after);
    ASSERT_EQ(after.tree().prompt_tokens, 15000L);
    ASSERT_EQ(after.tree().completion_tokens, 1500L);
    ASSERT_EQ(after.tree().reasoning_tokens, 9L);
    ASSERT_TRUE(after.tree().measured_reasoning);
    ASSERT_EQ(after.subagents.prompt_tokens, 2000L);
    ASSERT_EQ(after.watch.completion_tokens, 400L);
    ASSERT_EQ(after.inherited.prompt_tokens, 5000L);
}

TEST(usage_ledger_apply_tags_each_source) {
    tui::UsageLedger ledger;
    tui::apply_usage(ledger, {agent::UsageSource::Main, 10, 1, 8, 0, {}, {}, 4});
    tui::apply_usage(ledger, {agent::UsageSource::Subagent, 20, 2, -1, -1, "task-1", "owner", -1});
    tui::apply_usage(ledger, {agent::UsageSource::Compression, 30, 3, 25, 5, {}, {}, 2});
    tui::apply_usage(ledger, {agent::UsageSource::Watch, 40, 4, -1, -1, {}, {}, -1});
    ASSERT_EQ(ledger.main.prompt_tokens, 10L);
    ASSERT_EQ(ledger.subagents.prompt_tokens, 20L);
    ASSERT_EQ(ledger.compression.prompt_tokens, 30L);
    ASSERT_EQ(ledger.watch.prompt_tokens, 40L);
    ASSERT_EQ(ledger.tree().prompt_tokens, 100L);
    ASSERT_EQ(ledger.tree().completion_tokens, 10L);
    // The cache counters accumulate with the same attribution as the tokens
    // they explain; a source the protocol did not report stays out of it.
    ASSERT_EQ(ledger.tree().cache_read_tokens, 33L);
    ASSERT_EQ(ledger.tree().cache_write_tokens, 5L);
    ASSERT_EQ(ledger.tree().reasoning_tokens, 6L);
    ASSERT(ledger.tree().measured_cache);
    ASSERT(ledger.tree().measured_reasoning);
}

TEST(usage_report_shows_thinking_only_when_reported) {
    tui::UsageLedger ledger;
    ledger.main.add(100, 20, -1, -1, 7);
    const auto with = tui::usage_report_lines(ledger, {}, {});
    ASSERT(!with.empty());
    ASSERT(with[0].find("thinking 7") != std::string::npos);
    ASSERT(with[1].find("thinking 7") != std::string::npos);

    tui::UsageLedger quiet;
    quiet.main.add(100, 20);
    const auto without = tui::usage_report_lines(quiet, {}, {});
    ASSERT(!without.empty());
    ASSERT(without[0].find("thinking") == std::string::npos);
}

TEST(usage_report_lists_measured_sources_tasks_and_windows) {
    tui::UsageLedger ledger;
    ledger.main.add(1000, 100);
    ledger.subagents.add(2000, 200);
    ledger.compression.add(3000, 300);
    ledger.watch.add(4000, 400);
    ledger.inherited.add(5000, 500);
    agent::TaskRecord task;
    task.kind = agent::TaskKind::Worker;
    task.id = "task-7";
    task.prompt_tokens = 111;
    task.completion_tokens = 22;
    task.usage_measured = true;
    agent::TaskRecord quiet;
    quiet.kind = agent::TaskKind::Worker;
    quiet.id = "task-8";
    std::vector<std::pair<std::string, agent::UsageTotals>> windows;
    agent::UsageTotals first;
    first.add(1, 1);
    agent::UsageTotals second;
    second.add(2, 2);
    windows.emplace_back("alpha", first);
    windows.emplace_back("beta", second);
    const auto lines = tui::usage_report_lines(ledger, {task, quiet}, windows);
    const std::string joined = [&lines] {
        std::string out;
        for (const auto& line : lines)
            out += line + "\n";
        return out;
    }();
    ASSERT(joined.find("tree: up 15k down 1.5k") != std::string::npos);
    ASSERT(joined.find("sub-agents: up 2k") != std::string::npos);
    ASSERT(joined.find("compression: up 3k") != std::string::npos);
    ASSERT(joined.find("watches: up 4k") != std::string::npos);
    ASSERT(joined.find("inherited: up 5k") != std::string::npos);
    ASSERT(joined.find("task task-7: up 111 down 22") != std::string::npos);
    ASSERT(joined.find("task-8") == std::string::npos);
    ASSERT(joined.find("window 'alpha'") != std::string::npos);
    ASSERT(joined.find("window 'beta'") != std::string::npos);
}

TEST(usage_report_marks_an_empty_ledger_unmeasured) {
    const auto lines = tui::usage_report_lines(tui::UsageLedger{}, {}, {});
    ASSERT_EQ(lines.size(), 2u);
    ASSERT(lines[0].find("(not measured)") != std::string::npos);
}

// The tool plugin reads the queue from the host services; the agent has to be
// handed the same queue, or a plan would be queued where nobody drains it. The
// window manager is the one place every TUI agent is born, so the wiring is
// asserted there rather than trusted.
TEST(window_agents_receive_the_hosts_shape_queue) {
    agent::test::XdgGuard xdg("wm_shape_queue");
    agent::Config cfg;
    agent::ToolRegistry reg;
    agent::Workspace ws;
    agent::PluginRuntime runtime(reg, cfg, ws);
    agent::ShapeQueue shapes;
    agent::HostServices host;
    host.shape = &shapes;
    runtime.attach_host_services(host);

    tui::WindowManager wm(cfg, reg, &runtime);
    tui::Window& chat = wm.new_window("chat");
    ASSERT(chat.agent);
    ASSERT(chat.agent->shape_queue() == &shapes);

    // A window manager with no runtime (bare host, tests) leaves it unwired,
    // which is what keeps the tool out of that prompt.
    tui::WindowManager bare(cfg, reg);
    tui::Window& plain = bare.new_window("chat");
    ASSERT(plain.agent);
    ASSERT(plain.agent->shape_queue() == nullptr);
}

TEST(window_manager_finds_the_owner_chat) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    tui::Window& chat = wm.new_window("chat");
    chat.owner_id = "owner-9";
    wm.new_resource_window("job", "7", "job 7");
    ASSERT(wm.by_owner_id("owner-9") == &chat);
    ASSERT(wm.by_owner_id("owner-nope") == nullptr);
    ASSERT(wm.by_owner_id("") == nullptr);
}

// A worker's question routes by its stable owner, not by whichever tab is
// active. An inactive owner keeps focus where the user left it; a closed owner
// has no target, so the caller must fail closed.
TEST(worker_approval_target_resolves_the_owner_not_the_active_window) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    tui::Window& alpha = wm.new_window("alpha");
    alpha.owner_id = "owner-a";
    tui::Window& beta = wm.new_window("beta");
    beta.owner_id = "owner-b";
    wm.set_active(0);

    const tui::WorkerTarget active = tui::resolve_worker_target(wm, "owner-a");
    ASSERT(active.ok);
    ASSERT_EQ(active.window_id, alpha.id);
    ASSERT_EQ(active.owner_title, std::string("alpha"));

    const tui::WorkerTarget inactive = tui::resolve_worker_target(wm, "owner-b");
    ASSERT(inactive.ok);
    ASSERT_EQ(inactive.window_id, std::string::npos); // the active window at drain
    ASSERT_EQ(inactive.owner_title, std::string("beta"));

    ASSERT_FALSE(tui::resolve_worker_target(wm, "owner-closed").ok);
}

// A worker waiting on an approval is live work, not a finished task: the
// auto-attach planner must not close its viewer while the user decides.
TEST(auto_attach_treats_a_blocked_worker_as_live) {
    agent::TaskRecord blocked;
    blocked.kind = agent::TaskKind::Worker;
    blocked.id = "task-1";
    blocked.label = "awaiting permission";
    blocked.state = agent::TaskState::Running;
    blocked.progress = "awaiting approval: bash";
    const std::unordered_set<std::string> attached;
    const auto none = [](const std::string&, const std::string&) { return false; };
    const auto steps = tui::plan_auto_attach("agents", {}, {blocked}, attached, none);
    ASSERT_EQ(steps.size(), 1u);
    ASSERT(steps[0].action == tui::AutoAttachStep::Action::Open);
}

TEST(window_manager_clears_attention_when_a_window_is_activated) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    tui::Window& first = wm.new_window("first");
    tui::Window& second = wm.new_window("second");
    first.attention = tui::Window::Attention::Done;
    second.attention = tui::Window::Attention::NeedsInput;

    wm.set_active(1);
    ASSERT(second.attention == tui::Window::Attention::None);

    wm.set_active(0);
    ASSERT(first.attention == tui::Window::Attention::None);
}

TEST(window_attention_after_done_keeps_pending_questions_and_errors) {
    using A = tui::Window::Attention;
    using agent::RunState;
    ASSERT(tui::Window::after_done(false, RunState::Idle, A::None) == A::Done);
    ASSERT(tui::Window::after_done(false, RunState::Idle, A::NeedsInput) == A::NeedsInput);
    ASSERT(tui::Window::after_done(false, RunState::Error, A::Done) == A::Error);
    ASSERT(tui::Window::after_done(true, RunState::Idle, A::Done) == A::None);
    ASSERT(tui::Window::after_done(true, RunState::Error, A::Error) == A::None);
}

TEST(usage_ledger_reads_legacy_session_keys_as_main) {
    agent::json meta = {{"session_prompt_tokens", 700},
                        {"session_completion_tokens", 70},
                        {"session_usage_measured", true}};
    tui::UsageLedger ledger;
    tui::load_usage(meta, ledger);
    ASSERT_EQ(ledger.main.prompt_tokens, 700L);
    ASSERT_EQ(ledger.main.completion_tokens, 70L);
    ASSERT(ledger.main.measured);
}

TEST(auto_attach_plan_opens_new_running_work_and_is_mode_scoped) {
    agent::JobInfo running;
    running.id = "1";
    running.label = "make";
    running.state = agent::JobState::Running;
    agent::JobInfo done;
    done.id = "2";
    done.state = agent::JobState::Done;
    agent::TaskRecord task;
    task.kind = agent::TaskKind::Worker;
    task.id = "task-1";
    task.label = "price it";
    task.state = agent::TaskState::Running;
    std::unordered_set<std::string> attached;
    const auto none = [](const std::string&, const std::string&) { return false; };

    ASSERT(tui::plan_auto_attach("off", {running}, {task}, attached, none).empty());
    const auto jobs = tui::plan_auto_attach("jobs", {running, done}, {task}, attached, none);
    ASSERT_EQ(jobs.size(), 1u);
    ASSERT(jobs[0].action == tui::AutoAttachStep::Action::Open);
    ASSERT_EQ(jobs[0].kind, std::string("job"));
    ASSERT(jobs[0].title.find("job 1") != std::string::npos);
    const auto agents = tui::plan_auto_attach("agents", {running}, {task}, attached, none);
    ASSERT_EQ(agents.size(), 1u);
    ASSERT_EQ(agents[0].kind, std::string("agent"));
    const auto both = tui::plan_auto_attach("all", {running}, {task}, attached, none);
    ASSERT_EQ(both.size(), 2u);
}

TEST(work_auto_attach_defaults_to_opening_every_viewer) {
    ASSERT_EQ(agent::Config{}.work_auto_attach, std::string("all"));
}

TEST(auto_attach_plan_opens_a_watch_from_its_backend_id) {
    agent::TaskRecord watch;
    watch.kind = agent::TaskKind::Watch;
    watch.id = "task-w";
    watch.label = "ci";
    watch.state = agent::TaskState::Running;
    std::unordered_set<std::string> attached;
    const auto none = [](const std::string&, const std::string&) { return false; };
    const auto id = [](const std::string& task) {
        return task == "task-w" ? std::string("gh-1") : std::string{};
    };
    const auto steps = tui::plan_auto_attach("all", {}, {watch}, attached, none, id);
    ASSERT_EQ(steps.size(), 1u);
    ASSERT(steps[0].action == tui::AutoAttachStep::Action::Open);
    ASSERT_EQ(steps[0].kind, std::string("watch"));
    ASSERT_EQ(steps[0].id, std::string("gh-1"));
    ASSERT(steps[0].title.find("watch gh-1") != std::string::npos);
    ASSERT(tui::plan_auto_attach("agents", {}, {watch}, attached, none, id).empty());
    ASSERT(tui::plan_auto_attach("all", {}, {watch}, attached, none).empty());
}

TEST(auto_attach_plan_does_not_reopen_attached_work) {
    agent::JobInfo running;
    running.id = "1";
    running.state = agent::JobState::Starting;
    const std::unordered_set<std::string> attached = {"job:1"};
    const auto none = [](const std::string&, const std::string&) { return false; };
    ASSERT(tui::plan_auto_attach("jobs", {running}, {}, attached, none).empty());
}

TEST(auto_attach_plan_reviews_finished_jobs_regardless_of_prior_focus) {
    agent::JobInfo done;
    done.id = "1";
    done.state = agent::JobState::Done;
    const std::unordered_set<std::string> attached = {"job:1"};
    const auto focused = [](const std::string&, const std::string&) { return true; };
    const auto unfocused = [](const std::string&, const std::string&) { return false; };
    const auto kept = tui::plan_auto_attach("jobs", {done}, {}, attached, focused);
    ASSERT_EQ(kept.size(), 1u);
    ASSERT(kept[0].action == tui::AutoAttachStep::Action::Review);
    const auto closed = tui::plan_auto_attach("jobs", {done}, {}, attached, unfocused);
    ASSERT_EQ(closed.size(), 1u);
    ASSERT(closed[0].action == tui::AutoAttachStep::Action::Review);
}

TEST(auto_attach_plan_ignores_terminal_work_it_never_opened) {
    agent::JobInfo done;
    done.id = "1";
    done.state = agent::JobState::Failed;
    const auto none = [](const std::string&, const std::string&) { return false; };
    ASSERT(tui::plan_auto_attach("jobs", {done}, {}, {}, none).empty());
}

// --- WindowOps tests (11) ---

TEST(window_manager_binds_a_window_to_its_project) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    tui::Window& project = wm.new_window("project", "/tmp/amber_project_window");
    ASSERT_EQ(project.project_root, std::string("/tmp/amber_project_window"));
    ASSERT(project.agent);
    ASSERT_EQ(wm.win().project_root, std::string("/tmp/amber_project_window"));
}

TEST(window_manager_creates_and_focuses_resource_viewers) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    tui::Window& viewer = wm.new_resource_window("job", "3", "job 3");
    ASSERT(viewer.kind == tui::Window::Kind::Resource);
    ASSERT(viewer.read_only);
    ASSERT(!viewer.agent);
    ASSERT_EQ(viewer.resource_kind, std::string("job"));
    ASSERT_EQ(viewer.resource_id, std::string("3"));
    ASSERT_EQ(wm.count(), 1u);
    ASSERT(wm.focus_resource("job", "3"));
    ASSERT(!wm.focus_resource("job", "4"));
}

TEST(window_manager_expires_only_unfocused_automatic_viewers) {
    using namespace std::chrono;
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.new_window("first");
    wm.new_background_resource_window("job", "7", "job");
    auto& agent_tab = wm.new_background_resource_window("agent", "a", "worker");
    auto& manual = wm.new_resource_window("agent", "a", "manual");
    auto& chat = wm.new_window("last");
    const auto now = steady_clock::time_point{};
    wm.finish_viewer("job", "7");
    wm.finish_viewer("agent", "a");
    wm.tick_viewers(now);
    wm.tick_viewers(now + seconds(9));
    ASSERT_EQ(agent_tab.review_seconds, 1);
    ASSERT(wm.focus_resource("agent", "a"));
    wm.tick_viewers(now + seconds(30));
    ASSERT_EQ(wm.count(), 4u);
    ASSERT(&wm.win() == &agent_tab);
    ASSERT_EQ(agent_tab.review_seconds, 0);
    wm.set_active(3);
    wm.tick_viewers(now + seconds(31));
    ASSERT_EQ(agent_tab.review_seconds, 10);
    wm.tick_viewers(now + seconds(41));
    ASSERT_EQ(wm.count(), 3u);
    ASSERT(&wm.win() == &chat);
    ASSERT(wm.focus_resource("agent", "a"));
    ASSERT(&wm.win() == &manual);
    ASSERT(wm.close_resource_window("agent", "a"));
    ASSERT(&wm.win() == &chat);
}

TEST(window_manager_background_resource_does_not_steal_focus) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.new_window("chat");
    const size_t before = wm.active();
    tui::Window& viewer = wm.new_background_resource_window("job", "7", "job 7 - make");
    ASSERT(viewer.kind == tui::Window::Kind::Resource);
    ASSERT(viewer.read_only);
    ASSERT(!viewer.agent);
    ASSERT_EQ(wm.active(), before); // focus never moves implicitly
    ASSERT_EQ(wm.count(), 2u);      // the viewer is a window, not a hidden count
}

TEST(window_manager_close_resource_hands_focus_back) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.new_window("chat");
    const size_t owner = wm.active();
    wm.new_background_resource_window("job", "7", "job 7");
    ASSERT(wm.focus_resource("job", "7"));
    ASSERT(wm.win().ever_focused);
    ASSERT(wm.close_resource_window("job", "7"));
    ASSERT_EQ(wm.count(), 1u);
    ASSERT_EQ(wm.active(), owner);
    ASSERT(!wm.close_resource_window("job", "7"));
}

TEST(window_manager_close_background_resource_keeps_focus) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.new_window("chat");
    const size_t chat = wm.active();
    tui::Window& viewer = wm.new_background_resource_window("job", "7", "job 7");
    ASSERT(!viewer.ever_focused);
    ASSERT(wm.close_resource_window("job", "7"));
    ASSERT_EQ(wm.active(), chat);
    ASSERT_EQ(wm.count(), 1u);
}

TEST(window_manager_counts_a_viewer_in_the_window_index) {
    // [n/m] is active+1 / count(). A viewer after two chats is 3/3, and
    // Alt+3 reaches it.
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.new_window("chat");
    wm.new_window("chat");
    ASSERT_EQ(wm.active() + 1, 2u);
    ASSERT_EQ(wm.count(), 2u);
    wm.new_background_resource_window("job", "7", "job 7");
    ASSERT(wm.focus_resource("job", "7"));
    ASSERT_EQ(wm.count(), 3u);
    ASSERT_EQ(wm.active() + 1, 3u);
    wm.set_active(0);
    ASSERT_EQ(wm.active() + 1, 1u);
    ASSERT_EQ(wm.count(), 3u);
}

TEST(windowops_switch_to_valid_index) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window();
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto r = ops.switch_to(1);
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(wm.active(), (size_t)1);
    ASSERT_EQ(port.on_switch_calls, 1);
    ASSERT_EQ(port.redraw_calls, 1);
}

TEST(windowops_switch_to_same_index_noop) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    // active is 1 after two open_welcome_window() calls; switch to same = noop
    auto r = ops.switch_to(wm.active());
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(port.on_switch_calls, 0);
    ASSERT_EQ(port.redraw_calls, 0);
}

TEST(windowops_switch_to_out_of_range_noop) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto r = ops.switch_to(99);
    ASSERT_FALSE(r.ok);
    ASSERT_EQ(wm.active(), (size_t)0);
}

TEST(windowops_close_last_window_rejected) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto r = ops.close_window();
    ASSERT_FALSE(r.ok);
    ASSERT_EQ(wm.count(), (size_t)1);
}

TEST(windowops_close_window_succeeds) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto r = ops.close_window();
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(wm.count(), (size_t)1);
    ASSERT_EQ(port.on_close_calls, 1);
    ASSERT_EQ(port.redraw_calls, 1);
}

TEST(windowops_new_window) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto r = ops.new_window("chat");
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(wm.count(), (size_t)1);
    ASSERT_EQ(wm.active(), (size_t)0);
    ASSERT_EQ(port.redraw_calls, 1);
}

TEST(windowops_set_window_valid) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window();
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    // One-based: set_window(2) → zero-based index 1
    auto r = ops.set_window(2);
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(wm.active(), (size_t)1);
}

TEST(windowops_set_window_out_of_range) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto r = ops.set_window(99);
    ASSERT_FALSE(r.ok);
    ASSERT_FALSE(r.msg.empty());
}

TEST(windowops_set_window_zero_rejected) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto r = ops.set_window(0);
    ASSERT_FALSE(r.ok);
    ASSERT_FALSE(r.msg.empty());
}

TEST(windowops_list_windows) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window();
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto list = ops.list_windows();
    // Should contain "1:", "2:", "3:" entries
    ASSERT(list.find("1:") != std::string::npos);
    ASSERT(list.find("2:") != std::string::npos);
    ASSERT(list.find("3:") != std::string::npos);
}

TEST(windowops_rename_window) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto r = ops.rename_window("newname");
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(wm.win().title, "newname");
    ASSERT_EQ(port.redraw_calls, 1);
}

TEST(windowops_switch_allowed_while_busy) {
    // The whole point of the multi-session fix: a running agent never
    // blocks switching to another window.
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window();
    wm.open_welcome_window();
    MockWindowOpsPort port;
    port.busy = {0, 1, 2}; // every window's agent is running
    tui::WindowOps ops(wm, port);
    auto r = ops.switch_to(0);
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(wm.active(), (size_t)0);
    ASSERT_EQ(port.on_switch_calls, 1);
}

TEST(windowops_can_close_rejects_the_last_window) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    const auto r = ops.can_close();
    ASSERT_FALSE(r.ok);
    ASSERT_EQ(r.msg, std::string("cannot close the last window"));
}

TEST(windowops_can_close_rejects_a_busy_active_window) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window(); // active = 1
    MockWindowOpsPort port;
    port.busy = {1};
    tui::WindowOps ops(wm, port);
    const auto r = ops.can_close();
    ASSERT_FALSE(r.ok);
    ASSERT_EQ(r.msg, std::string("cannot close window while its agent is running"));
}

TEST(windowops_can_close_accepts_an_idle_second_window) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    const auto r = ops.can_close();
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(wm.count(), (size_t)2);
    ASSERT_EQ(port.on_close_calls, 0);
}

TEST(windowops_close_busy_window_rejected) {
    // Closing the window whose agent is mid-run is rejected; sibling
    // windows running must not matter — only the target's busy flag.
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window(); // active = 1
    MockWindowOpsPort port;
    port.busy = {1}; // the active window is running
    tui::WindowOps ops(wm, port);
    auto r = ops.close_window();
    ASSERT_FALSE(r.ok);
    ASSERT_EQ(wm.count(), (size_t)2);
}

TEST(windowops_close_idle_window_while_sibling_busy) {
    // Window 0's agent runs; active window 1 is idle → close succeeds.
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window(); // active = 1
    MockWindowOpsPort port;
    port.busy = {0};
    tui::WindowOps ops(wm, port);
    auto r = ops.close_window();
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(wm.count(), (size_t)1);
}

// --- RunRegistry tests: per-window run slots (8) ---

TEST(run_registry_slot_create_on_demand) {
    tui::RunRegistry reg;
    ASSERT_FALSE(reg.busy(7));
    auto& s = reg.slot(7);
    ASSERT_FALSE(s.busy.load());
    // Same id returns the same slot — stable address for hook capture.
    ASSERT_EQ(&reg.slot(7), &s);
}

TEST(run_registry_busy_is_per_window) {
    tui::RunRegistry reg;
    reg.slot(1).busy = true;
    ASSERT_TRUE(reg.busy(1));
    ASSERT_FALSE(reg.busy(2));
}

TEST(run_registry_any_busy_aggregates) {
    tui::RunRegistry reg;
    ASSERT_FALSE(reg.any_busy());
    reg.slot(3).busy = true;
    ASSERT_TRUE(reg.any_busy());
    ASSERT_EQ(reg.busy_count(), (size_t)1);
    reg.slot(5).busy = true;
    ASSERT_EQ(reg.busy_count(), (size_t)2);
}

TEST(run_registry_cancel_is_per_window) {
    tui::RunRegistry reg;
    reg.request_cancel(1);
    ASSERT_TRUE(reg.slot(1).cancel.load());
    ASSERT_FALSE(reg.slot(2).cancel.load());
}

TEST(run_registry_pending_enqueue_and_pop_fifo) {
    tui::RunRegistry reg;
    reg.enqueue(1, "first");
    reg.enqueue(1, "second");
    auto p1 = reg.pop_pending(1);
    auto p2 = reg.pop_pending(1);
    ASSERT_TRUE(p1.has_value());
    ASSERT_EQ(*p1, "first");
    ASSERT_TRUE(p2.has_value());
    ASSERT_EQ(*p2, "second");
    ASSERT_FALSE(reg.pop_pending(1).has_value());
}

TEST(run_registry_pending_isolated_per_window) {
    tui::RunRegistry reg;
    reg.enqueue(1, "for-one");
    ASSERT_TRUE(reg.has_pending(1));
    ASSERT_FALSE(reg.has_pending(2));
    ASSERT_FALSE(reg.pop_pending(2).has_value());
}

// The queue is inspectable (snapshot/depth), recallable newest-first, and
// clearable per window; a recall is not a drain, so FIFO is unchanged.
TEST(run_registry_pending_depth_snapshot_recall_and_clear) {
    tui::RunRegistry reg;
    reg.enqueue(1, "first");
    reg.enqueue(1, "second");
    reg.enqueue(2, "other");

    ASSERT_EQ(reg.pending_count(1), 2u);
    ASSERT_EQ(reg.pending_count(2), 1u);
    ASSERT_EQ(reg.pending_total(), 3u);
    const auto snapshot = reg.pending_snapshot(1);
    ASSERT_EQ(snapshot.size(), 2u);
    ASSERT_EQ(snapshot[0], std::string("first"));
    ASSERT_EQ(snapshot[1], std::string("second"));

    const auto recalled = reg.pop_back_pending(1);
    ASSERT_TRUE(recalled.has_value());
    ASSERT_EQ(*recalled, std::string("second"));
    ASSERT_EQ(reg.pending_count(1), 1u);
    ASSERT_EQ(*reg.pop_pending(1), std::string("first"));
    ASSERT_FALSE(reg.pop_back_pending(1).has_value());

    reg.clear_pending(2);
    ASSERT_EQ(reg.pending_count(2), 0u);
    ASSERT_EQ(reg.pending_total(), 0u);
}

TEST(run_registry_erase_idle_slot) {
    tui::RunRegistry reg;
    reg.slot(4).busy = true;
    reg.erase(4);
    ASSERT_FALSE(reg.busy(4));
    ASSERT_FALSE(reg.any_busy());
}

TEST(run_registry_join_all_joins_workers) {
    tui::RunRegistry reg;
    std::atomic<bool> ran{false};
    reg.slot(1).thread = std::thread([&] { ran = true; });
    reg.join_all();
    ASSERT_TRUE(ran.load());
}

TEST(run_registry_join_all_does_not_block_worker_cancel_check) {
    // Quit-while-busy: join_all joins a worker that is still checking its
    // cancel flag. If join_all holds the map lock across join(), the
    // worker's cancelled() lookup blocks on it and the join never returns.
    tui::RunRegistry reg;
    std::atomic<bool> stop{false};
    reg.slot(1).thread = std::thread([&] {
        while (!stop.load())
            (void)reg.cancelled(1);
    });
    std::atomic<bool> joined{false};
    std::thread joiner([&] {
        reg.join_all();
        joined = true;
    });
    // Let join_all get inside its join before releasing the worker.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop = true;
    joiner.join();
    ASSERT_TRUE(joined.load());
}

// --- Slash command integration tests (4) ---

TEST(window_set_slash_command_dispatches) {
    // /window set 2 should call WindowOps::set_window(2)
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    wm.open_welcome_window();
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto r = ops.set_window(2);
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(wm.active(), (size_t)1);
}

TEST(window_set_rejects_out_of_range) {
    agent::Config cfg;
    agent::ToolRegistry reg;
    tui::WindowManager wm(cfg, reg);
    wm.open_welcome_window();
    MockWindowOpsPort port;
    tui::WindowOps ops(wm, port);
    auto r = ops.set_window(99);
    ASSERT_FALSE(r.ok);
    ASSERT_FALSE(r.msg.empty());
}

// --- OptionKeyDecode (L1): macOS Option-as-text UTF-8 assembly ---

TEST(option_key_decode_lead_and_continuation_counts) {
    ASSERT_TRUE(tui::option_key_decode::is_lead(0xC2));
    ASSERT_TRUE(tui::option_key_decode::is_lead(0xE2));
    ASSERT_TRUE(tui::option_key_decode::is_lead(0xF0));
    ASSERT_FALSE(tui::option_key_decode::is_lead(0x41)); // ASCII
    ASSERT_FALSE(tui::option_key_decode::is_lead(0xBF)); // continuation byte
    ASSERT_FALSE(tui::option_key_decode::is_lead(0xF5)); // beyond the range

    ASSERT_EQ(tui::option_key_decode::continuation_bytes(0xC2), 1);
    ASSERT_EQ(tui::option_key_decode::continuation_bytes(0xE2), 2);
    ASSERT_EQ(tui::option_key_decode::continuation_bytes(0xF0), 3);
    ASSERT_EQ(tui::option_key_decode::continuation_bytes(0x41), 0);
}

TEST(option_key_decode_assembles_codepoints) {
    const unsigned char inverted[2] = {0xC2, 0xA1};          // U+00A1 '¡'
    const unsigned char e_acute[2] = {0xC3, 0xA9};           // U+00E9 'é'
    const unsigned char euro[3] = {0xE2, 0x82, 0xAC};        // U+20AC '€'
    const unsigned char emoji[4] = {0xF0, 0x9F, 0x98, 0x80}; // U+1F600
    ASSERT_EQ(tui::option_key_decode::codepoint(inverted, 1), 0xA1u);
    ASSERT_EQ(tui::option_key_decode::codepoint(e_acute, 1), 0xE9u);
    ASSERT_EQ(tui::option_key_decode::codepoint(euro, 2), 0x20ACu);
    ASSERT_EQ(tui::option_key_decode::codepoint(emoji, 3), 0x1F600u);
}

// --- StatusBarLayout (L1): status-bar width arbitration ---

using BarSeg = tui::status_bar_layout::Segment;

TEST(status_bar_layout_queue_width_is_stable) {
    using tui::status_bar_layout::queue_text;
    for (long queued : {0L, 1L, 9L, 10L, 999L, 1000L, 999999L}) {
        ASSERT_EQ(tui::text::display_cols(queue_text(queued)), 7);
    }
    ASSERT(queue_text(0) != queue_text(1));
}

TEST(status_bar_layout_gauge_uses_surplus_columns) {
    using tui::status_bar_layout::gauge_cells;
    ASSERT_EQ(gauge_cells(80, 14), 58);
    ASSERT_EQ(gauge_cells(160, 14), 138);
    ASSERT_EQ(gauge_cells(20, 14), 0);
}

TEST(status_bar_layout_preserves_profile_before_gauge_fill) {
    const std::vector<BarSeg> segs = {
        {"[q   0]", 0, 0, agent::StatusAlign::Left, "queue"},
        {"[s1/1]", 0, 3, agent::StatusAlign::Left, "window"},
        {" [work-gateway|work-model @work]", 0, 4, agent::StatusAlign::Left, "model"},
        {" write ", 0, 0, agent::StatusAlign::Left, "mode"},
        {"  lag 100ms", 0, 8, agent::StatusAlign::Left, "lag"},
    };
    const auto p = tui::status_bar_layout::plan(segs, 80);
    ASSERT_EQ(p.left.size(), 4u);
    ASSERT_EQ(p.left[2].text, segs[2].text);
    ASSERT_EQ(p.left[3].id, "mode");
    const auto wide = tui::status_bar_layout::plan(segs, 120);
    ASSERT_EQ(wide.left.size(), 5u);
    const auto narrow = tui::status_bar_layout::plan(segs, 40);
    ASSERT_EQ(narrow.left.size(), 2u);
    ASSERT_EQ(narrow.left[0].id, "queue");
    ASSERT_EQ(narrow.left[1].id, "mode");
}

TEST(status_bar_layout_splits_by_alignment) {
    std::vector<BarSeg> segs = {
        {"left1", 0, 0, agent::StatusAlign::Left, {}},
        {"right1", 0, 0, agent::StatusAlign::Right, {}},
        {"left2", 0, 0, agent::StatusAlign::Left, {}},
    };
    auto p = tui::status_bar_layout::plan(segs, 80);
    ASSERT_EQ(p.left.size(), 2u);
    ASSERT_EQ(p.right.size(), 1u);
    ASSERT_EQ(p.left[0].text, "left1");
    ASSERT_EQ(p.left[1].text, "left2");
    ASSERT_EQ(p.right[0].text, "right1");
}

TEST(status_bar_layout_budget_reserves_the_right_zone) {
    std::vector<BarSeg> segs = {{"abc", 0, 0, agent::StatusAlign::Right, {}}};
    auto p = tui::status_bar_layout::plan(segs, 80);
    ASSERT_EQ(p.right_cols, 3);
    ASSERT_EQ(p.budget, 80 - (3 + 1)); // right zone + the separating column
}

TEST(status_bar_layout_budget_is_the_whole_bar_without_a_right_zone) {
    std::vector<BarSeg> segs = {{"abc", 0, 0, agent::StatusAlign::Left, {}}};
    auto p = tui::status_bar_layout::plan(segs, 40);
    ASSERT_EQ(p.right_cols, 0);
    ASSERT_EQ(p.budget, 40);
}

TEST(status_bar_layout_budget_never_goes_negative) {
    // A right zone wider than the terminal leaves the left zone nothing to
    // paint, rather than a negative budget the painters would have to defend
    // against.
    std::vector<BarSeg> segs = {{"0123456789", 0, 0, agent::StatusAlign::Right, {}}};
    auto p = tui::status_bar_layout::plan(segs, 5);
    ASSERT_EQ(p.budget, 0);
}

// scroll_top counts from the TOP of the buffer, so the live edge is max_top.
// The badge is distance UP from that edge: 0 at the live edge (nothing shown),
// 100 at the top of the buffer.
TEST(status_bar_layout_scroll_pct_is_distance_from_the_live_edge) {
    using tui::status_bar_layout::scroll_pct;
    ASSERT_EQ(scroll_pct(0, 0), -1);    // everything fits: no badge
    ASSERT_EQ(scroll_pct(0, 100), 100); // top of the buffer
    ASSERT_EQ(scroll_pct(100, 100), 0); // live edge
    ASSERT_EQ(scroll_pct(50, 100), 50);
    ASSERT_EQ(scroll_pct(120, 100), 0); // clamped to the edge
    ASSERT_EQ(scroll_pct(-5, 100), 100);
}

TEST(status_bar_layout_drops_highest_priority_first) {
    // Two 10-column left segments (21 columns with the separator) in a budget
    // of 7: the drop-5 segment goes first, then the loop stops on drop 0.
    std::vector<BarSeg> segs = {
        {"aaaaaaaaaa", 0, 5, agent::StatusAlign::Left, {}},
        {"bbbbbbbbbb", 0, 0, agent::StatusAlign::Left, {}},
    };
    auto p = tui::status_bar_layout::plan(segs, 20);
    ASSERT_EQ(p.left.size(), 1u);
    ASSERT_EQ(p.left[0].text, "bbbbbbbbbb");
}

TEST(status_bar_layout_keeps_undroppable_segment) {
    // A segment with drop 0 is never removed, even when it overflows the budget.
    std::vector<BarSeg> segs = {{"aaaaaaaaaa", 0, 0, agent::StatusAlign::Left, {}}};
    auto p = tui::status_bar_layout::plan(segs, 20);
    ASSERT_EQ(p.left.size(), 1u);
    ASSERT_EQ(p.left[0].text, "aaaaaaaaaa");
}

// --- MarkdownNormalize (L1): near-markdown repair ---

TEST(markdown_normalize_blanks_before_table_after_prose) {
    // A table row glued onto prose gets a blank line (md4c needs the break).
    ASSERT_EQ(tui::markdown_normalize::normalize("prose\n| a | b |\n| c | d |"),
              "prose\n\n| a | b |\n|---|---|\n| c | d |");
}

TEST(markdown_normalize_keeps_existing_blank_before_table) {
    ASSERT_EQ(tui::markdown_normalize::normalize("prose\n\n| a | b |\n| c | d |"),
              "prose\n\n| a | b |\n|---|---|\n| c | d |");
}

TEST(markdown_normalize_synthesizes_missing_delimiter) {
    // No |---| row: md4c would collapse the rows, so one is synthesized.
    ASSERT_EQ(tui::markdown_normalize::normalize("| h1 | h2 |\n| a | b |"),
              "| h1 | h2 |\n|---|---|\n| a | b |");
}

TEST(markdown_normalize_pads_ragged_table) {
    // Header 2 cols, body 3: every row is expanded to the block's max.
    ASSERT_EQ(tui::markdown_normalize::normalize("| h1 | h2 |\n|---|---|\n| a | b | c |"),
              "| h1 | h2 | |\n|---|---|---|\n| a | b | c |");
}

TEST(markdown_normalize_splits_glued_separator_run) {
    ASSERT_EQ(tui::markdown_normalize::normalize("text------------"), "text\n\n------------");
}

TEST(markdown_normalize_preserves_long_table_delimiters) {
    for (int length : {11, 12, 13, 40}) {
        const std::string md = "| A | B |\n|---|:" + std::string(length, '-') + ":|\n| x | y |";
        ASSERT_EQ(tui::markdown_normalize::normalize(md), md);
    }
}

TEST(markdown_normalize_preserves_unicode_and_inline_code_cells) {
    const std::string md = "| Label | Value |\n|---|---|\n"
                           "| Japanese | 日本語文字列 |\n"
                           "| Separator | `------------` |";
    ASSERT_EQ(tui::markdown_normalize::normalize(md), md);
}

TEST(markdown_normalize_preserves_fenced_code_and_resumes_after_close) {
    const std::string code = "````markdown\n| A | B |\n| x | y | z |\n"
                             "command------------\n```\n日本語文字列\n````";
    const std::string table = "intro\n| A | B |\n| x | y |";
    ASSERT_EQ(tui::markdown_normalize::normalize(code + "\n" + table),
              code + "\nintro\n\n| A | B |\n|---|---|\n| x | y |");
}

TEST(markdown_normalize_preserves_unclosed_tilde_fence) {
    const std::string md = "~~~text\ntext------------\n| A | B |\n| x | y | z |";
    ASSERT_EQ(tui::markdown_normalize::normalize(md), md);
}

TEST(markdown_normalize_ignores_indented_fence_lookalike) {
    const std::string md = "```text\n    ```\n| A | B |\n| x | y | z |\n```";
    ASSERT_EQ(tui::markdown_normalize::normalize(md), md);
}

TEST(markdown_normalize_keeps_fence_inside_list_literal) {
    const std::string md = "10. ```text\n    | A | B |\n    | x | y | z |\n    ```";
    ASSERT_EQ(tui::markdown_normalize::normalize(md), md);
}

TEST(markdown_normalize_does_not_consume_code_or_list_after_table) {
    const std::string md = "| A | B |\n|---|---|\n| x | y |\n"
                           "- item | with | pipes |\n\n"
                           "```shell | example\n| x | y | z |\n```";
    ASSERT_EQ(tui::markdown_normalize::normalize(md), md);
}

TEST(markdown_normalize_preserves_non_ascii_prose) {
    const std::string md = "Translate 日本語文字列 to Polish.\n"
                           "Text `------------` is code, not a separator.";
    ASSERT_EQ(tui::markdown_normalize::normalize(md), md);
}

TEST(markdown_normalize_repairs_ragged_table_without_outer_pipes) {
    const std::string md = "A | B\n--- | ---\nx | y | z";
    const auto lines = tui::md::render(md);
    ASSERT_EQ(lines.size(), 6u);
    ASSERT(lines[3].is_table);
    std::string body;
    for (const auto& run : lines[3].runs)
        body += run.text;
    ASSERT(body.find('z') != std::string::npos);
}

TEST(markdown_normalize_keeps_pipe_prose_and_code_literal) {
    const std::string md = "a | b is ordinary text\nc | d is also text\n\n"
                           "    | A | B |\n    | x | y | z |\n    text------------";
    ASSERT_EQ(tui::markdown_normalize::normalize(md), md);
}

TEST(markdown_normalize_table_ends_at_thematic_break) {
    const std::string md = "| A | B |\n|---|---|\n| x | y |\n_ _ _\n"
                           "| C | D | E |\n|---|---|---|\n| 1 | 2 | 3 |";
    ASSERT_EQ(tui::markdown_normalize::normalize(md),
              "| A | B |\n|---|---|\n| x | y |\n_ _ _\n\n"
              "| C | D | E |\n|---|---|---|\n| 1 | 2 | 3 |");
}

TEST(markdown_normalize_keeps_crlf_and_escaped_pipe) {
    const std::string md = "| A | B |\r\n|---|------------|\r\n| a \\| b | c |\r\n";
    ASSERT_EQ(tui::markdown_normalize::normalize(md), md);
}

// --- InfoDialogLayout (L1): info popup geometry and scroll hints ---

// --- ListState (L1): selection / filter / scroll behind ListPanel ---

static tui::ListState make_list() {
    return tui::ListState({"alpha", "beta", "gamma", "delta"});
}

TEST(list_state_filtered_returns_all_without_a_filter) {
    tui::ListState s = make_list();
    ASSERT_EQ(s.filtered().size(), 4u);
}

TEST(list_state_slash_enters_filter_mode_and_resets) {
    tui::ListState s = make_list();
    ASSERT(s.key(tui::keys::kDown, 10) == tui::ListState::Action::Redraw);
    ASSERT_EQ(s.selection(), 1);
    ASSERT(s.key('/', 10) == tui::ListState::Action::Redraw);
    ASSERT_TRUE(s.filter_mode());
    ASSERT_EQ(s.selection(), 0);
    ASSERT_EQ(s.scroll_offset(), 0);
}

TEST(list_state_typing_filters_and_backspace_removes) {
    tui::ListState s = make_list();
    s.key('/', 10);
    s.key('a', 10);
    ASSERT_EQ(s.filter(), "a");
    ASSERT_EQ(s.filtered().size(), 4u); // every item contains 'a'
    s.key('l', 10);
    ASSERT_EQ(s.filter(), "al");
    ASSERT_EQ(s.filtered().size(), 1u); // only "alpha"
    ASSERT(s.key(tui::keys::kBackspace, 10) == tui::ListState::Action::Redraw);
    ASSERT_EQ(s.filter(), "a");
}

TEST(list_state_esc_in_filter_mode_clears_it) {
    tui::ListState s = make_list();
    s.key('/', 10);
    s.key('x', 10);
    ASSERT(s.key(27, 10) == tui::ListState::Action::Redraw);
    ASSERT_FALSE(s.filter_mode());
    ASSERT_EQ(s.filter(), "");
}

TEST(list_state_enter_selects_and_esc_cancels) {
    tui::ListState a = make_list();
    ASSERT(a.key('\n', 10) == tui::ListState::Action::Select);
    tui::ListState b = make_list();
    ASSERT(b.key(27, 10) == tui::ListState::Action::Cancel);
    ASSERT_EQ(b.selection(), -1);
}

// Pressing "/" switches ListState into filter mode, and filter mode handles
// only Esc, backspace, printable keys and Enter. KEY_UP/KEY_DOWN are ncurses
// codes above the printable range, so they fell through to Action::None and
// the selection froze for as long as the filter stayed open -- the provider
// picker's arrows die the moment you type to narrow the list.
TEST(list_state_arrows_still_move_the_selection_in_filter_mode) {
    tui::ListState s = make_list();
    s.key('/', 10);
    ASSERT(s.filter_mode());
    ASSERT(s.key(tui::keys::kDown, 10) == tui::ListState::Action::Redraw);
    ASSERT_EQ(s.selection(), 1);
    ASSERT(s.key(tui::keys::kDown, 10) == tui::ListState::Action::Redraw);
    ASSERT_EQ(s.selection(), 2);
    ASSERT(s.key(tui::keys::kUp, 10) == tui::ListState::Action::Redraw);
    ASSERT_EQ(s.selection(), 1);
    ASSERT_TRUE(s.filter_mode());
    ASSERT_EQ(s.filter(), "");
}

// Typing must not be reset by navigating: the filter is the user's text, and
// moving the cursor must not discard it.
TEST(list_state_arrows_in_filter_mode_keep_the_filter_text) {
    tui::ListState s = make_list();
    s.key('/', 10);
    s.key('a', 10);
    ASSERT_EQ(s.filter(), "a");
    s.key(tui::keys::kDown, 10);
    ASSERT_EQ(s.filter(), "a");
    ASSERT_EQ(s.filtered().size(), 4u);
}

// Page keys are the same class of input as the arrows and belong here too.
TEST(list_state_page_keys_work_in_filter_mode) {
    tui::ListState s = make_list();
    s.key('/', 10);
    ASSERT(s.key(tui::keys::kNPage, 10) == tui::ListState::Action::Redraw);
    ASSERT(s.key(tui::keys::kPPage, 10) == tui::ListState::Action::Redraw);
}

TEST(list_state_up_at_top_is_a_noop) {
    tui::ListState s = make_list();
    ASSERT(s.key(tui::keys::kUp, 10) == tui::ListState::Action::None);
    ASSERT_EQ(s.selection(), 0);
}

TEST(list_state_down_scrolls_when_past_the_viewport) {
    tui::ListState s = make_list();
    s.key(tui::keys::kDown, 2); // sel 1, still on screen
    ASSERT_EQ(s.scroll_offset(), 0);
    s.key(tui::keys::kDown, 2); // sel 2 -> off screen, scroll follows
    ASSERT_EQ(s.selection(), 2);
    ASSERT_EQ(s.scroll_offset(), 1);
}

TEST(list_state_window_bounds) {
    tui::ListState fresh = make_list();
    int start = -1, end = -1;
    fresh.window(2, start, end);
    ASSERT_EQ(start, 0);
    ASSERT_EQ(end, 2);

    tui::ListState scrolled = make_list();
    scrolled.key(tui::keys::kDown, 2);
    scrolled.key(tui::keys::kDown, 2);
    scrolled.window(2, start, end);
    ASSERT_EQ(start, 1);
    ASSERT_EQ(end, 3);
}

TEST(list_state_remap_maps_filtered_index_to_original) {
    tui::ListState s = make_list();
    s.key('/', 10);
    s.key('g', 10); // only "gamma"
    ASSERT_EQ(s.filtered().size(), 1u);
    ASSERT_EQ(s.selection(), 0);
    s.remap_selection();
    ASSERT_EQ(s.selection(), 2); // gamma is items_[2]
}

// --- PanelViewState (L1): contributed-panel scroll and geometry ---

namespace PVS = tui::panel_view_state;

TEST(panel_view_state_geometry_and_floor) {
    auto g = PVS::geometry(40, 80);
    ASSERT_EQ(g.dh, 36);
    ASSERT_EQ(g.dw, 74);
    ASSERT_EQ(g.body_h, 32);
    ASSERT_EQ(g.body_w, 70);
    auto small = PVS::geometry(5, 10); // both floors apply
    ASSERT_EQ(small.dh, 6);
    ASSERT_EQ(small.dw, 20);
}

TEST(panel_view_state_footer_hides_tab_for_a_single_panel) {
    ASSERT_EQ(PVS::footer(3).size(), 3u);
    ASSERT_EQ(PVS::footer(3)[0].first, "Tab");
    ASSERT_EQ(PVS::footer(1).size(), 2u);
    ASSERT_EQ(PVS::footer(1)[0].first, "Up/Down");
}

TEST(panel_view_state_scroll_clamps) {
    PVS::Scroll s;
    s.total = 10;
    s.visible = 3;
    s.top = 5;
    s.clamp();
    ASSERT_EQ(s.top, 5);
    s.top = 100;
    s.clamp();
    ASSERT_EQ(s.top, 7); // total - visible
    s.top = -4;
    s.clamp();
    ASSERT_EQ(s.top, 0);
}

TEST(panel_view_state_arrows) {
    PVS::Scroll s;
    s.total = 10;
    s.visible = 3;
    s.top = 2;
    auto a = PVS::arrows(s);
    ASSERT_TRUE(a.up);
    ASSERT_TRUE(a.down);
    s.top = 0;
    ASSERT_FALSE(PVS::arrows(s).up);
}

TEST(panel_view_state_visible_rows_truncate_to_width) {
    std::vector<std::string> lines = {"abcdefghij", "short", "x"};
    PVS::Scroll s;
    s.total = 3;
    s.visible = 3;
    s.top = 0;
    auto rows = PVS::visible_rows(lines, 4, s);
    ASSERT_EQ(rows.size(), 3u);
    ASSERT_EQ(rows[0], "abcd");
    ASSERT_EQ(rows[1], "shor");
    ASSERT_EQ(rows[2], "x");
}

TEST(panel_view_state_apply_key_moves_and_reports) {
    PVS::Scroll s;
    s.total = 3;
    s.visible = 3;
    ASSERT_TRUE(PVS::apply_key(tui::keys::kEnd, s));
    ASSERT_EQ(s.top, 3);
    ASSERT_TRUE(PVS::apply_key(tui::keys::kNPage, s));
    ASSERT_EQ(s.top, 6);
    ASSERT_FALSE(PVS::apply_key('x', s));
}

TEST(panel_view_state_start_index) {
    ASSERT_EQ(PVS::start_index({"a", "b", "c"}, "b"), 1);
    ASSERT_EQ(PVS::start_index({"a", "b"}, "z"), 0); // unknown id -> first
}

// --- FormFocus (L1): the form dialog's key -> intent decision ---

namespace FF = tui::form_focus;

TEST(form_focus_tab_moves_between_fields_until_the_last) {
    auto a = FF::key('\t', FF::Zone::Fields, false);
    ASSERT(a.intent == FF::Intent::NextField);
    ASSERT(a.zone == FF::Zone::Fields);
    auto b = FF::key('\t', FF::Zone::Fields, true); // off the last field -> buttons
    ASSERT(b.intent == FF::Intent::None);
    ASSERT(b.zone == FF::Zone::Ok);
    ASSERT(FF::key(tui::keys::kBtab, FF::Zone::Fields, false).intent == FF::Intent::PrevField);
}

TEST(form_focus_field_editing_keys) {
    ASSERT(FF::key(tui::keys::kLeft, FF::Zone::Fields, false).intent == FF::Intent::PrevChar);
    ASSERT(FF::key(tui::keys::kDelete, FF::Zone::Fields, false).intent == FF::Intent::DelChar);
    ASSERT(FF::key(tui::keys::kBackspace, FF::Zone::Fields, false).intent == FF::Intent::DelPrev);
    ASSERT(FF::key(8, FF::Zone::Fields, false).intent == FF::Intent::DelPrev);
}

TEST(form_focus_printable_inserts_and_others_do_nothing) {
    auto a = FF::key('a', FF::Zone::Fields, false);
    ASSERT(a.intent == FF::Intent::InsertChar);
    ASSERT_EQ(a.insert, 'a');
    ASSERT(FF::key(300, FF::Zone::Fields, false).intent == FF::Intent::None);
}

// Enter confirms from a field. The footer has always said "Enter confirm", but
// the first Enter only moved focus to the OK button, so a key typed (or pasted)
// and confirmed with one Enter looked like it had been dropped; the second Enter
// saved, and Esc in between cancelled without a word.
TEST(form_focus_enter_from_fields_submits) {
    auto d = FF::key('\n', FF::Zone::Fields, false);
    ASSERT(d.intent == FF::Intent::Accept);
    ASSERT(d.zone == FF::Zone::Ok);
    ASSERT_TRUE(d.done);
    ASSERT_TRUE(d.result);
    // Same from the last field: there is no newline to insert in a one-line
    // field, so Enter means the same thing wherever the focus is.
    ASSERT_TRUE(FF::key('\r', FF::Zone::Fields, true).result);
}

TEST(form_focus_buttons_toggle_and_return_to_the_last_field) {
    ASSERT(FF::key('\t', FF::Zone::Ok, false).zone == FF::Zone::Cancel);
    ASSERT(FF::key('\t', FF::Zone::Cancel, false).zone == FF::Zone::Ok);
    auto up = FF::key(tui::keys::kUp, FF::Zone::Ok, false);
    ASSERT(up.intent == FF::Intent::ToLastField);
    ASSERT(up.zone == FF::Zone::Fields);
}

TEST(form_focus_accept_carries_the_button_choice) {
    auto ok = FF::key('\n', FF::Zone::Ok, false);
    ASSERT(ok.intent == FF::Intent::Accept);
    ASSERT_TRUE(ok.done);
    ASSERT_TRUE(ok.result); // OK button
    auto cancel = FF::key('\n', FF::Zone::Cancel, false);
    ASSERT(cancel.intent == FF::Intent::Accept);
    ASSERT_TRUE(cancel.done);
    ASSERT_FALSE(cancel.result); // Cancel button
}

TEST(form_focus_esc_cancels_from_both_zones) {
    auto f = FF::key(27, FF::Zone::Fields, false);
    ASSERT_TRUE(f.done);
    ASSERT_FALSE(f.result);
    auto b = FF::key(27, FF::Zone::Ok, false);
    ASSERT_TRUE(b.done);
    ASSERT_FALSE(b.result);
}

TEST(form_focus_movement_table_covers_every_mapped_key) {
    ASSERT(FF::key(tui::keys::kRight, FF::Zone::Fields, false).intent == FF::Intent::NextChar);
    ASSERT(FF::key(tui::keys::kHome, FF::Zone::Fields, false).intent == FF::Intent::BegLine);
    ASSERT(FF::key(tui::keys::kEnd, FF::Zone::Fields, false).intent == FF::Intent::EndLine);
    ASSERT(FF::key(tui::keys::kUp, FF::Zone::Fields, false).intent == FF::Intent::PrevField);
    ASSERT(FF::key(tui::keys::kDown, FF::Zone::Fields, false).intent == FF::Intent::NextField);
}

TEST(form_focus_insert_range_boundaries_and_backspace_spellings) {
    ASSERT(FF::key(32, FF::Zone::Fields, false).intent == FF::Intent::InsertChar);
    ASSERT(FF::key(126, FF::Zone::Fields, false).intent == FF::Intent::InsertChar);
    ASSERT(FF::key(31, FF::Zone::Fields, false).intent == FF::Intent::None);
    ASSERT(FF::key(127, FF::Zone::Fields, false).intent == FF::Intent::DelPrev);
}

TEST(form_focus_button_row_accepts_every_spelling) {
    ASSERT(FF::key(tui::keys::kRight, FF::Zone::Ok, false).zone == FF::Zone::Cancel);
    ASSERT(FF::key(tui::keys::kBtab, FF::Zone::Ok, false).zone == FF::Zone::Cancel);
    ASSERT(FF::key(tui::keys::kLeft, FF::Zone::Cancel, false).zone == FF::Zone::Ok);
    auto cr = FF::key('\r', FF::Zone::Ok, false);
    ASSERT(cr.intent == FF::Intent::Accept);
    ASSERT_TRUE(cr.result);
    auto enter = FF::key(tui::keys::kEnter, FF::Zone::Cancel, false);
    ASSERT(enter.intent == FF::Intent::Accept);
    ASSERT_FALSE(enter.result);
}

// --- SessionRow (L1): session browser row text and geometry ---

namespace SR = tui::session_row;

TEST(session_row_dialog_size_clamps) {
    auto a = SR::dialog_size(40, 200);
    ASSERT_EQ(a.dw, 120); // capped
    ASSERT_EQ(a.dh, 34);
    auto b = SR::dialog_size(10, 50);
    ASSERT_EQ(b.dw, 46);
    ASSERT_EQ(b.dh, 4);
}

TEST(session_row_title_ellipsises_when_too_wide) {
    ASSERT_EQ(SR::title("short", 20), "short");
    ASSERT_EQ(SR::title("a very long session title here", 10), "a very lo\u2026");
}

TEST(session_row_model_truncates_at_ten) {
    ASSERT_EQ(SR::model("gpt-4"), "gpt-4");
    ASSERT_EQ(SR::model("claude-3-5-sonnet"), "claude-3-\u2026");
}

TEST(session_row_message_count) {
    ASSERT_EQ(SR::message_count(12), "12 msgs");
}

TEST(session_row_file_size_units) {
    ASSERT_EQ(SR::file_size(0), ""); // the caller draws nothing
    ASSERT_EQ(SR::file_size(512), "512B");
    ASSERT_EQ(SR::file_size(2048), "2KB");
    ASSERT_EQ(SR::file_size(3 * 1024 * 1024), "3MB");
}

// --- InputLineLayout (L1): prompt decor, scroll, UTF-8 slicing ---

namespace ILL = tui::input_line_layout;

TEST(input_line_layout_prompt_pieces_omit_empty_parts) {
    ASSERT_EQ(ILL::prompt_pieces("proj", "", 0, 0).size(), 3u);
    ASSERT_EQ(ILL::prompt_pieces("proj", "main", 0, 0).size(), 5u);
    ASSERT_EQ(ILL::prompt_pieces("proj", "main", 3, 2).size(), 9u);
    ASSERT_EQ(ILL::prompt_pieces("proj", "main", 3, 0).size(), 8u); // no "-del"
}

TEST(input_line_layout_prompt_pieces_roles) {
    auto p = ILL::prompt_pieces("proj", "main", 3, 2);
    ASSERT(p[0].role == ILL::Role::Decor);
    ASSERT_EQ(p[0].text, "\u2514\u2500[");
    ASSERT(p[1].role == ILL::Role::Project);
    ASSERT_EQ(p[1].text, "proj");
    ASSERT(p[3].role == ILL::Role::Branch);
    ASSERT_EQ(p[3].text, "main");
    ASSERT(p[5].role == ILL::Role::Plus);
    ASSERT_EQ(p[5].text, "+3");
    ASSERT(p[7].role == ILL::Role::Minus);
    ASSERT_EQ(p[7].text, "-2");
}

TEST(input_line_layout_scroll_keeps_cursor_visible) {
    auto fit = ILL::scroll_for(10, "hello", 5, "", 80);
    ASSERT_EQ(fit.offset, 0);
    ASSERT_EQ(fit.cursor_col, 15);
    ASSERT_EQ(fit.total_w, 15);

    auto scrolled = ILL::scroll_for(10, std::string(31, '0'), 31, "", 20);
    ASSERT_EQ(scrolled.cursor_col, 41);
    ASSERT_EQ(scrolled.offset, 22); // cursor_col - width + 1
}

TEST(input_line_layout_scroll_starts_at_the_input_edge) {
    const std::string input(12, 'x');
    auto before = ILL::scroll_for(10, input, 9, "", 20);
    ASSERT_EQ(before.cursor_col, 19);
    ASSERT_EQ(before.offset, 0);

    auto edge = ILL::scroll_for(10, input, 10, "", 20);
    ASSERT_EQ(edge.cursor_col, 20);
    ASSERT_EQ(edge.offset, 1);

    auto past = ILL::scroll_for(10, input, 11, "", 20);
    ASSERT_EQ(past.cursor_col, 21);
    ASSERT_EQ(past.offset, 2);
}

TEST(input_line_layout_visible_bytes_stops_at_the_column_budget) {
    ASSERT_EQ(ILL::visible_bytes("abcdef", 0, 4), 4);
    ASSERT_EQ(ILL::visible_bytes("abcdef", 2, 10), 4); // to the end of the string
}

TEST(input_block_layout_splits_lines_and_tracks_the_cursor) {
    const auto b = ILL::block_for("abc\ndef", 5, 8);
    ASSERT_EQ(b.lines.size(), 2u);
    ASSERT_EQ(b.lines[0], std::string("abc"));
    ASSERT_EQ(b.lines[1], std::string("def"));
    ASSERT_EQ(b.cursor_row, 1);
    ASSERT_EQ(b.cursor_col, 1);
    ASSERT_EQ(b.first, 0);
    ASSERT_EQ(b.rows, 2);
}

TEST(input_block_layout_empty_input_is_one_line) {
    const auto b = ILL::block_for("", 0, 8);
    ASSERT_EQ(b.lines.size(), 1u);
    ASSERT_EQ(b.rows, 1);
    ASSERT_EQ(b.cursor_row, 0);
    ASSERT_EQ(b.cursor_col, 0);
}

// The renderer grows the input block with the line count and returns to one
// row when the multi-line text is removed. This is the layout half of the
// composer's UI mutation; the pty suite checks the painted screen.
TEST(input_block_layout_grows_and_falls_back_when_cleared) {
    ASSERT_EQ(ILL::block_for("a\nb\nc", 5, 8).rows, 3);
    ASSERT_EQ(ILL::block_for("a\nb", 3, 8).rows, 2);
    ASSERT_EQ(ILL::block_for("", 0, 8).rows, 1);
}

TEST(input_block_layout_scrolls_to_keep_the_cursor_visible) {
    const auto b = ILL::block_for("a\nb\nc\nd\ne", 8, 3); // cursor on the last line
    ASSERT_EQ(b.rows, 3);
    ASSERT_EQ(b.cursor_row, 4);
    ASSERT_EQ(b.first, 2);
}

TEST(input_block_layout_counts_a_cursor_on_a_newline_as_the_line_end) {
    const auto b = ILL::block_for("abc\ndef", 3, 8); // cursor sits on the '\n'
    ASSERT_EQ(b.cursor_row, 0);
    ASSERT_EQ(b.cursor_col, 3);
}

// --- AnsiSgr (L1): SGR sequence parsing ---

namespace SGR = tui::ansi_sgr;

TEST(ansi_sgr_parses_single_and_multi_codes) {
    std::size_t next = 0;
    auto a = SGR::parse("\x1b[0m", 0, next);
    ASSERT_EQ(a.size(), 1u);
    ASSERT_EQ(a[0], 0);
    ASSERT_EQ(next, 4u);

    auto b = SGR::parse("\x1b[1;31m", 0, next);
    ASSERT_EQ(b.size(), 2u);
    ASSERT_EQ(b[0], 1);
    ASSERT_EQ(b[1], 31);
    ASSERT_EQ(next, 7u);
}

TEST(ansi_sgr_treats_empty_parameters_as_zero) {
    std::size_t next = 0;
    auto v = SGR::parse("\x1b[;1m", 0, next);
    ASSERT_EQ(v.size(), 2u);
    ASSERT_EQ(v[0], 0);
    ASSERT_EQ(v[1], 1);
}

TEST(ansi_sgr_handles_bare_reset_unterminated_and_non_sgr) {
    std::size_t next = 0;
    auto a = SGR::parse("\x1b[m", 0, next); // bare reset
    ASSERT_EQ(a.size(), 1u);
    ASSERT_EQ(a[0], 0);
    ASSERT_EQ(next, 3u);

    auto b = SGR::parse("\x1b[31", 0, next); // unterminated
    ASSERT_EQ(b.size(), 1u);
    ASSERT_EQ(b[0], 0);
    ASSERT_EQ(next, 4u);

    auto c = SGR::parse("\x1b[2J", 0, next); // a CSI that is not SGR
    ASSERT_EQ(c.size(), 1u);
    ASSERT_EQ(c[0], 0);
}

TEST(ansi_sgr_apply_toggles_and_resets) {
    tui::md::Style st;
    tui::md::RunStyle base;
    base.pair = st.text_pair;

    auto cur = base;
    SGR::apply(1, cur, base, st);
    ASSERT_TRUE(cur.bold);
    SGR::apply(0, cur, base, st);
    ASSERT_FALSE(cur.bold); // 0 resets to base
    ASSERT_EQ(cur.pair, st.text_pair);

    cur.bold = cur.dim = true;
    SGR::apply(22, cur, base, st);
    ASSERT_FALSE(cur.bold);
    ASSERT_FALSE(cur.dim);
}

TEST(ansi_sgr_apply_maps_colours_through_the_style) {
    tui::md::Style st;
    tui::md::RunStyle base;
    base.pair = st.text_pair;

    auto cur = base;
    SGR::apply(32, cur, base, st);
    ASSERT_EQ(cur.pair, st.code_pair);
    SGR::apply(36, cur, base, st);
    ASSERT_EQ(cur.pair, st.quote_pair);
    SGR::apply(999, cur, base, st); // an unknown code is a no-op
    ASSERT_EQ(cur.pair, st.quote_pair);
}

TEST(ansi_sgr_apply_covers_every_attribute_code) {
    tui::md::Style st;
    tui::md::RunStyle base;
    base.pair = st.text_pair;

    auto cur = base;
    SGR::apply(2, cur, base, st);
    ASSERT_TRUE(cur.dim);
    SGR::apply(3, cur, base, st);
    ASSERT_TRUE(cur.italic);
    SGR::apply(4, cur, base, st);
    ASSERT_TRUE(cur.under);
    SGR::apply(23, cur, base, st);
    ASSERT_FALSE(cur.italic);
    SGR::apply(24, cur, base, st);
    ASSERT_FALSE(cur.under);
}

TEST(ansi_sgr_bright_colours_match_their_normal_twins) {
    tui::md::Style st;
    tui::md::RunStyle base;
    base.pair = st.text_pair;
    for (int c = 30; c <= 37; ++c) {
        auto normal = base;
        auto bright = base;
        SGR::apply(c, normal, base, st);
        SGR::apply(c + 60, bright, base, st);
        ASSERT_EQ(normal.pair, bright.pair);
    }
    // Distinct codes must not collapse onto one pair, or the loop above
    // would pass vacuously.
    auto a = base, b = base, c = base;
    SGR::apply(31, a, base, st);
    SGR::apply(33, b, base, st);
    SGR::apply(35, c, base, st);
    ASSERT(a.pair != b.pair);
    ASSERT(b.pair != c.pair);
    ASSERT(a.pair != c.pair);
}

// ---------------------------------------------------------------------------
// Reasoning view: the live thinking block. A tool-calling turn reasons once per
// LLM round-trip, so every episode must stream in dim text and then fold to its
// own summary line — the log stays readable without losing the trace.
// ---------------------------------------------------------------------------

TEST(reasoning_block_folds_each_episode) {
    tui::ReasoningBlock block;
    block.append("plan ");
    block.append("the answer");
    ASSERT_TRUE(block.active());
    ASSERT_EQ(block.fold(), "[thought for 3 words]");
    ASSERT_FALSE(block.active());

    // The next round-trip (after tool calls) must open a fresh episode.
    block.append("check the tool result");
    ASSERT_TRUE(block.active());
    ASSERT_EQ(block.fold(), "[thought for 4 words]");
}

TEST(reasoning_block_fold_is_idempotent) {
    tui::ReasoningBlock block;
    block.append("one two");
    ASSERT_EQ(block.fold(), "[thought for 2 words]");
    // Already folded: a repeated fold must not print a second summary line.
    ASSERT_EQ(block.fold(), "");
    ASSERT_TRUE(block.buffer.empty());
}

TEST(reasoning_block_starts_a_new_episode_after_each_fold) {
    tui::ReasoningBlock block;
    block.append("first thought");
    ASSERT_EQ(block.fold(), "[thought for 2 words]");
    block.append("second thought");
    ASSERT_TRUE(block.active());
    ASSERT_EQ(block.fold(), "[thought for 2 words]");
    ASSERT_TRUE(block.buffer.empty());
}

// The cache readout has to name the one silent failure: a prefix under the
// model's minimum is cached not at all, with no error and both counters 0.
// "Not working" is otherwise indistinguishable from a client that never sent a
// breakpoint, and the only evidence lives in the provider's dashboard.
TEST(prompt_cache_note_names_the_minimum_when_nothing_is_cached) {
    const std::string note = tui::prompt_cache_note("claude-opus-4-6", "1h", 3400, 0, 0);
    ASSERT(note.find("3400 tokens") != std::string::npos);
    ASSERT(note.find("4096") != std::string::npos);
    ASSERT(note.find("nothing is cached") != std::string::npos);
}

TEST(prompt_cache_note_reads_as_working_once_a_read_lands) {
    const std::string note = tui::prompt_cache_note("claude-sonnet-4-5", "5m", 12000, 9000, 0);
    ASSERT(note.find("reading from cache") != std::string::npos);
    ASSERT(note.find("minimum") == std::string::npos);
}

TEST(prompt_cache_note_distinguishes_written_from_read) {
    const std::string note = tui::prompt_cache_note("claude-sonnet-4-5", "5m", 12000, 0, 9000);
    ASSERT(note.find("written, not read back yet") != std::string::npos);
}

TEST(prompt_cache_note_says_when_the_provider_reports_nothing) {
    // A non-Claude model has no documented minimum, so the note must not invent
    // one: it says what was observed instead.
    const std::string note = tui::prompt_cache_note("gpt-4o-mini", "5m", 12000, 0, 0);
    ASSERT(note.find("no cache at all") != std::string::npos);
}

TEST(prompt_cache_note_admits_it_has_not_measured_yet) {
    const std::string note = tui::prompt_cache_note("claude-opus-4-6", "5m", -1, 0, 0);
    ASSERT(note.find("not measured yet") != std::string::npos);
}

TEST(claude_min_cacheable_follows_the_family) {
    ASSERT_EQ(agent::min_cacheable_tokens("claude-opus-4-6"), 4096);
    ASSERT_EQ(agent::min_cacheable_tokens("claude-haiku-4-5"), 4096);
    ASSERT_EQ(agent::min_cacheable_tokens("claude-sonnet-4-5"), 1024);
    ASSERT_EQ(agent::min_cacheable_tokens("anthropic/claude-opus-5-5"), 512);
    ASSERT_EQ(agent::min_cacheable_tokens("gpt-4o-mini"), 0);
}

// A resumed session must not inherit the previous process's cache counters:
// they describe requests this process never made, and carrying them made
// `/get provider` report "reading from cache" for a run with no hits.
TEST(usage_ledger_does_not_restore_cache_counters_across_sessions) {
    agent::json meta = {{"session_prompt_tokens", 700},
                        {"session_completion_tokens", 70},
                        {"session_cache_read_tokens", 5000},
                        {"session_cache_write_tokens", 900},
                        {"session_usage_measured", true}};
    tui::UsageLedger ledger;
    tui::load_usage(meta, ledger);
    ASSERT_EQ(ledger.main.prompt_tokens, 700L);
    ASSERT_EQ(ledger.main.cache_read_tokens, 0L);
    ASSERT_EQ(ledger.main.cache_write_tokens, 0L);
}

// A provider that reports no cache counters must say so, not read as a cache
// that is written and never read.
TEST(prompt_cache_note_reports_a_provider_without_counters) {
    const std::string note = tui::prompt_cache_note("some-model", "5m", 12000, -1, -1);
    ASSERT(note.find("reports no cache counters") != std::string::npos);
}

namespace {

// A watch runner that returns as soon as the token is requested, so the
// helper's cancel path is deterministic and does not depend on killing a real
// child process.
class CancelRunner final : public agent::plugins::CommandRunner {
public:
    Result run(const std::string&, const std::string&, int,
               const agent::CancellationToken& cancel) override {
        for (int i = 0; i < 200 && !cancel.is_requested(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return Result{"", 0, false, cancel.is_requested()};
    }
};

} // namespace

// Ctrl+C has to reach a watch, not only the agent token. The helper acks and
// abandons every non-terminal watch the window owns; this test pins that the
// record reaches Cancelled, stays abandoned, and leaves no report to wake on.
TEST(cancel_owned_watches_stops_and_abandons_a_running_watch) {
    agent::test::XdgGuard xdg("watch_cancel_helper_" + std::to_string(getpid()));
    agent::Config cfg;
    agent::ToolRegistry reg;
    agent::Workspace ws;
    auto runner = std::make_shared<CancelRunner>();
    auto watch = std::make_shared<agent::plugins::WatchPlugin>(runner, nullptr, "");
    agent::PluginRuntime runtime(reg, cfg, ws);
    runtime.add(watch);
    runtime.start(/*use_persisted_state=*/false);

    auto tool = reg.find("watch");
    ASSERT_TRUE(tool != nullptr);
    const auto started = tool->execute({{"action", "start"},
                                        {"profile", "process"},
                                        {"command", "sleep 30"},
                                        {"label", "unit-cancel"},
                                        {"deadline_s", 30}});
    ASSERT_TRUE(started.ok);
    const std::string id = started.meta.value("id", std::string());
    ASSERT_FALSE(id.empty());

    ASSERT_EQ(tui::cancel_owned_watches(runtime, "default"), 1);

    bool terminal = false;
    for (int i = 0; i < 500 && !terminal; ++i) {
        for (const auto& record : watch->list_records()) {
            if (record.id != id || !agent::plugins::watch_state_terminal(record.state))
                continue;
            terminal = true;
            ASSERT_TRUE(record.state == agent::plugins::WatchState::Cancelled);
        }
        if (!terminal)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(terminal);
    // Cancelled is not a completion: the host has nothing to wake on for this
    // watch. The state dir can carry another test's old report; only this
    // record's delivery is under test.
    for (const auto& report : watch->pending_reports())
        ASSERT_TRUE(report.watch_id != id);
}
