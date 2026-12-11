
#pragma once

#include <string>
#include <vector>

namespace tui {

// Pure-logic input-line state machine. No ncurses, no IO.
// Fully testable by feeding events and checking the result.
//
// Usage:
//   CommandLine cl;
//   cl.on_char('s'); cl.on_char('e'); cl.on_char('t');
//   assert(cl.text() == "/set");
//   Result r = cl.on_char('?');
//   assert(r.action == Result::ShowHelpPage);

class CommandLine {
public:
    CommandLine();

    // Current state.
    const std::string& text() const { return input_; }
    size_t cursor() const { return cursor_; }
    bool drawer_open() const { return drawer_open_; }
    int drawer_sel() const { return drawer_sel_; }
    const std::string& shadow() const { return shadow_; }
    std::size_t line_count() const;

    // Multi-line composer. With it off every newline-producing path is a no-op
    // and the input stays a single line, exactly as before the composer landed.
    void set_multiline(bool on) noexcept { multiline_ = on; }
    bool multiline() const noexcept { return multiline_; }
    void set_max_lines(int n) noexcept { max_lines_ = n < 1 ? 1 : (n > 20 ? 20 : n); }
    int max_lines() const noexcept { return max_lines_; }

    // Result of an event.
    struct Result {
        enum Action {
            None,        // internal state change only
            Dispatch,    // enter pressed → dispatch dispatch_text
            ShowPopup,   // show popup with popup_items
            ShowHelpPage // show full help page for help_node
        };
        Action action = None;
        std::string dispatch_text;
        std::vector<std::string> popup_items;
        std::string help_node; // tree path to show help for

        bool drawer_open = false;
        int drawer_sel = 0;
    };

    // ── Event handlers ──────────────────────────────────────────────

    Result on_char(char c); // printable character
    Result on_tab();        // Tab
    Result on_shift_tab();  // Shift-Tab (backward cycle)
    bool dispatch_drawer_selection(Result& r);
    Result on_enter();
    Result on_newline();                      // Ctrl+J / Shift+Enter: insert '\n'
    Result on_paste(const std::string& text); // bracketed-paste content
    Result on_backspace();
    Result on_ctrl_d();
    Result on_ctrl_r(); // reverse history search (stub)
    Result on_ctrl_a(); // beginning of line
    Result on_ctrl_e(); // end of line
    Result on_ctrl_w(); // delete word backward
    Result on_ctrl_u(); // delete to start of line
    Result on_ctrl_k(); // delete to end of line
    Result on_ctrl_y(); // yank (paste kill buffer)
    Result on_ctrl_t(); // transpose characters
    Result on_undo();   // Ctrl-_ (undo)
    Result on_up();     // history up or cycle up
    Result on_down();   // history down or cycle down
    // Shared by on_left/on_right: returns true when a provider tab moved.
    bool move_provider_tab(int direction);
    // Esc closes the drawer (the binder turns Esc into CloseDrawer; the command
    // line owns the flag, so the arrow hijack has to be released here).
    Result on_escape() {
        Result r;
        drawer_open_ = false;
        reset_cycle();
        return r;
    }
    Result on_left();
    Result on_right();
    Result on_home();
    Result on_end();

    // ── History ─────────────────────────────────────────────────────

    void set_history(const std::vector<std::string>& h) {
        history_ = h;
        history_pos_ = history_.size();
    }
    const std::vector<std::string>& history() const { return history_; }

    // ── Completion context (set by the host for shadow computation) ──

    // Provide the list of valid command/subcommand names at the current depth.
    // CommandLine uses these to compute the shadow (faded completion hint).
    // `dispatch_prefix` is the text Enter should prepend to the selected row
    // to build the dispatch string: for an exact-namespace descend ("/window"
    // + child "new") it is "/window " (the namespace is kept); for a partial
    // ("/c" -> "close") it is "/" (the partial is replaced). When omitted it
    // defaults to the input up to the trailing partial token (legacy).
    void set_completions(const std::vector<std::string>& names,
                         const std::string& dispatch_prefix = {}) {
        completions_ = names;
        dispatch_prefix_ = dispatch_prefix;
        recompute();
    }

    // ── Provider tabs (the /set model drawer) ────────────────────────────
    //
    // `providers` lists the tabs in display order ("" = All first), one per
    // provider. Left/Right move between them INSTEAD of moving the text cursor,
    // but only while the drawer is open: everywhere else those keys move the
    // caret, and a drawer that kept claiming them after Esc would make the caret
    // unreachable.
    //
    // The selected tab SURVIVES a re-seed by NAME: the host re-seeds on every
    // keystroke (the filter changes the counts, and a provider with no hits
    // leaves the list), and re-seeding by index alone would throw away the tab
    // the user chose, or worse, keep an index that now names a different
    // provider. A selection that left the list falls back to All.
    void set_provider_tabs(const std::vector<std::string>& providers) {
        const std::string current = provider_tab_provider();
        provider_tabs_ = providers;
        provider_tab_ = 0;
        for (std::size_t i = 0; i < providers.size(); ++i) {
            if (!current.empty() && providers[i] == current) {
                provider_tab_ = i;
                break;
            }
        }
    }

    std::size_t provider_tab_index() const { return provider_tab_; }

    // The provider the selected tab shows; empty for the All tab (and for no
    // tabs at all). This is what filters both the rows the drawer paints and the
    // rows Enter dispatches.
    std::string provider_tab_provider() const {
        if (provider_tabs_.empty() || provider_tab_ >= provider_tabs_.size())
            return {};
        return provider_tabs_[provider_tab_];
    }

    // The rows on the selected tab: the completions narrowed to that provider.
    std::vector<std::string> tab_rows() const;

    // ── Direct state control (for test setup) ───────────────────────

    void set_text(const std::string& t) {
        input_ = t;
        cursor_ = t.size();
        suggestion_.clear();
        recompute();
    }
    // Ghost text for an empty prompt. Tab inserts it; any edit dismisses it.
    void set_suggestion(std::string text) {
        suggestion_ = std::move(text);
        recompute();
    }
    void clear_suggestion() {
        if (suggestion_.empty() && shadow_.empty())
            return;
        suggestion_.clear();
        recompute();
    }
    void set_text_and_cursor(const std::string& t, size_t c) {
        input_ = t;
        cursor_ = c;
    }

private:
    void start_cycle();
    bool can_complete_partial() const;
    bool accept_first_completion();
    bool dispatch_exact_row(const std::vector<std::string>& rows, Result& r);
    Result intercept_help_question(char c);
    std::string cycle_shadow(const std::string& partial) const;
    std::string completion_shadow(const std::string& partial) const;
    std::string input_;
    size_t cursor_ = 0;
    bool multiline_ = true;
    int max_lines_ = 8;
    bool drawer_open_ = false;
    int drawer_sel_ = 0;
    std::string shadow_;      // faded completion hint after cursor
    std::string suggestion_;  // next-step utterance, shown only on an empty line
    std::string kill_buffer_; // for Ctrl-Y (yank)
    std::string undo_buffer_; // for undo
    size_t undo_cursor_ = 0;

    // Completion / cycle state
    std::vector<std::string> cycle_matches_;
    size_t cycle_index_ = 0;
    std::string last_tab_input_;
    int consecutive_tabs_ = 0;

    // Completion context (valid names at current depth)
    std::vector<std::string> completions_;
    // Provider tabs for the model drawer; empty means the arrows are untouched.
    std::vector<std::string> provider_tabs_;
    std::size_t provider_tab_ = 0;
    // Text Enter prepends to the selected row to build the dispatch string
    // (set by the host alongside completions_; empty = legacy input-derived).
    std::string dispatch_prefix_;

    // History
    std::vector<std::string> history_;
    size_t history_pos_ = 0;

    // Internal helpers
    // Every edit ends here: the drawer flag and the shadow are derived from the
    // text, so a line that lost its leading "/" (Ctrl-U, Ctrl-K, undo) cannot
    // leave a drawer open over an empty prompt.
    void edited();
    void recompute(); // update shadow, drawer after mutation
    void save_undo(); // save state for undo

    void advance_cycle(int dir);
    void reset_cycle();

    // @-reference helper
};

} // namespace tui
