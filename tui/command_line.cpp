
#include "command_line.h"
#include "drawer_rows.h"

#include <algorithm>
#include <cctype>

namespace tui {

namespace {

// Shared completion match: `partial` matches `name` when it is a prefix,
// or (for dotted partials) when the suffix after the last dot matches.
// An empty partial matches everything (the drawer rows are the filter).
bool completion_matches(const std::string& name, const std::string& p) {
    if (p.empty())
        return true;
    if (name.size() >= p.size() && name.substr(0, p.size()) == p)
        return true;
    size_t dot = p.rfind('.');
    if (dot == std::string::npos || dot + 1 >= p.size())
        return false;
    const std::string suffix = p.substr(dot + 1);
    return name.size() >= suffix.size() && name.substr(0, suffix.size()) == suffix;
}

// The composer's line boundaries. A cursor sitting ON a newline belongs to the
// line that newline terminates, so its line end is the newline itself.
bool is_word_sep(char c) {
    return c == ' ' || c == '\n';
}

std::size_t line_start_for(const std::string& s, std::size_t pos) {
    if (pos == 0)
        return 0;
    const std::size_t nl = s.rfind('\n', pos - 1);
    return (nl == std::string::npos) ? 0 : nl + 1;
}

std::size_t line_end_for(const std::string& s, std::size_t pos) {
    const std::size_t nl = s.find('\n', pos);
    return (nl == std::string::npos) ? s.size() : nl;
}

// The flat index directly above (-1) or below (+1) `pos`, keeping the column
// where the target line is long enough. npos means "no line that way".
std::size_t vertical_target(const std::string& s, std::size_t pos, int direction) {
    const std::size_t start = line_start_for(s, pos);
    const std::size_t col = pos - start;
    if (direction < 0) {
        if (start == 0)
            return std::string::npos;
        const std::size_t prev_end = start - 1;
        const std::size_t prev_start = line_start_for(s, prev_end);
        return prev_start + std::min(col, prev_end - prev_start);
    }
    const std::size_t end = line_end_for(s, pos);
    if (end >= s.size())
        return std::string::npos;
    const std::size_t next_start = end + 1;
    const std::size_t next_end = line_end_for(s, next_start);
    return next_start + std::min(col, next_end - next_start);
}

// Never leave the caret inside a UTF-8 continuation byte.
std::size_t snap_to_boundary(const std::string& s, std::size_t pos) {
    while (pos > 0 && pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80)
        --pos;
    return pos;
}

} // namespace

CommandLine::CommandLine() = default;

std::size_t CommandLine::line_count() const {
    return static_cast<std::size_t>(std::count(input_.begin(), input_.end(), '\n')) + 1;
}

// ── Internal helpers ────────────────────────────────────────────────

void CommandLine::save_undo() {
    undo_buffer_ = input_;
    undo_cursor_ = cursor_;
}

void CommandLine::reset_cycle() {
    cycle_matches_.clear();
    cycle_index_ = 0;
    drawer_sel_ = 0;
    consecutive_tabs_ = 0;
    last_tab_input_.clear();
}

void CommandLine::advance_cycle(int dir) {
    if (cycle_matches_.empty())
        return;
    if (dir > 0)
        cycle_index_ = (cycle_index_ + 1) % cycle_matches_.size();
    else
        cycle_index_ = (cycle_index_ + cycle_matches_.size() - 1) % cycle_matches_.size();

    // Replace the current token with the cycled match.
    // Find the start of the current word.
    size_t start = cursor_;
    while (start > 0 && input_[start - 1] != ' ')
        --start;
    std::string token = input_.substr(start, cursor_ - start);
    std::string replacement = cycle_matches_[cycle_index_];
    // For dotted tokens where completions are leaf-level, preserve the prefix.
    size_t dot = token.rfind('.');
    if (dot != std::string::npos) {
        std::string prefix = token.substr(0, dot + 1);
        replacement = prefix + replacement;
    }
    input_.replace(start, cursor_ - start, replacement);
    cursor_ = start + replacement.size();
    drawer_sel_ = static_cast<int>(cycle_index_);
}

// The token after the last dot: for "set.policy.mode" the user is completing
// "mode".
std::string completion_token(const std::string& partial) {
    const size_t dot = partial.rfind('.');
    return (dot == std::string::npos || dot + 1 >= partial.size()) ? partial
                                                                   : partial.substr(dot + 1);
}

// The shadow text for a match: the rest of the name, or a space when it is
// already complete.
std::string shadow_for(const std::string& match, const std::string& token) {
    return match.size() > token.size() ? match.substr(token.size()) : " ";
}

// The shadow from Tab cycling, or empty when the current cycle entry no longer
// extends the partial.
std::string CommandLine::cycle_shadow(const std::string& partial) const {
    if (cycle_matches_.empty() || cycle_index_ >= cycle_matches_.size())
        return "";
    const std::string& match = cycle_matches_[cycle_index_];
    const std::string token = completion_token(partial);
    if (token.empty() || match.size() < token.size() || match.substr(0, token.size()) != token)
        return "";
    return shadow_for(match, token);
}

// The shadow from the current completion context, or empty when nothing matches.
std::string CommandLine::completion_shadow(const std::string& partial) const {
    for (const auto& name : completions_)
        if (completion_matches(name, partial))
            return shadow_for(name, completion_token(partial));
    return "";
}

void CommandLine::edited() {
    reset_cycle();
    if (!input_.empty())
        suggestion_.clear();
    recompute();
}

void CommandLine::recompute() {
    shadow_.clear();

    // The suggestion occupies the empty prompt. A typed line, including a
    // slash command, keeps the completion shadow instead.
    if (input_.empty() && !suggestion_.empty() && cursor_ == input_.size()) {
        shadow_ = suggestion_;
        drawer_open_ = false;
        return;
    }

    // Update drawer state — it should close when / is deleted, and a
    // multi-line buffer is prompt text, never a slash command.
    const bool single_line = input_.find('\n') == std::string::npos;
    drawer_open_ = single_line && !input_.empty() && input_[0] == '/';

    // Only show shadow when cursor is at end of input.
    if (cursor_ != input_.size())
        return;
    if (input_.empty() || input_[0] != '/')
        return;
    if (!single_line)
        return;

    // Find the partial token (text after last space or start).
    size_t tok_start = input_.rfind(' ');
    tok_start = (tok_start == std::string::npos) ? 1 : tok_start + 1;
    const std::string partial = input_.substr(tok_start);
    if (partial.empty())
        return;

    // First, try cycle matches (set by Tab cycling), then fall back to the
    // current completion context.
    shadow_ = cycle_shadow(partial);
    if (shadow_.empty())
        shadow_ = completion_shadow(partial);
}

// ── Event handlers ──────────────────────────────────────────────────

// The rows the drawer works on: the completions the host set, narrowed to the
// selected provider tab. The host (drawer_entry_names) has ALREADY applied the
// namespace-descend and the filter, so completions_ is exactly the rows the
// drawer renders -- arrow navigation and Enter dispatch index the same rows the
// user sees. Re-filtering here against the raw input token is wrong: for an
// exact-command descend ("/window") the trailing token is a consumed namespace,
// not a partial, and re-filtering would empty the list.
std::vector<std::string> CommandLine::tab_rows() const {
    if (provider_tabs_.empty() || provider_tab_ >= provider_tabs_.size())
        return completions_;
    const std::string& want = provider_tabs_[provider_tab_];
    std::vector<std::string> out;
    for (const auto& row : completions_) {
        // The same provider rule the renderer applies, so the rows painted and
        // the rows dispatched can never disagree.
        if (drawer_row_in_provider(row, want))
            out.push_back(row);
    }
    return out;
}

// '?' on a slash command: a full help page when it follows a space (for the path
// before it), an inline remaining-options popup otherwise. The '?' is inserted
// first so the popup path can restore the input verbatim.
CommandLine::Result CommandLine::intercept_help_question(char c) {
    Result r;
    const bool has_space = (cursor_ >= 2 && input_[cursor_ - 1] == ' ');
    const std::string before_q = input_;
    const size_t before_cursor = cursor_;
    input_.insert(cursor_, 1, c);
    ++cursor_;

    if (!has_space) {
        // No space → inline remaining-options popup: the input before ? is
        // valid, and the caller populates the items from the token before ?.
        r.action = Result::ShowPopup;
        input_ = before_q;
        cursor_ = before_cursor;
        return r;
    }
    // Space before ? → full help page for the path before the space. Strip the ?
    // and everything after the space before it.
    const size_t sp = before_q.rfind(' ');
    const std::string path = before_q.substr(0, sp);
    r.action = Result::ShowHelpPage;
    r.help_node = path;
    // Restore input to before the ? was typed (without trailing space).
    input_ = path + " ";
    cursor_ = input_.size();
    drawer_open_ = false;
    return r;
}

CommandLine::Result CommandLine::on_char(char c) {
    Result r;
    save_undo();

    if (c == '?' && !input_.empty() && input_[0] == '/' && input_.find('\n') == std::string::npos)
        return intercept_help_question(c);

    if (c == '@' && input_.size() < 65536) {
        // @ reference: insert @ and show file popup.
        input_.insert(cursor_, 1, c);
        ++cursor_;
        // Only open the file picker when '@' begins a reference token (start of
        // input or after whitespace). A '@' embedded in a word (as in an email
        // address like user@host) is literal text; do not hijack it with the
        // picker (issue #886).
        const bool mid_word =
            cursor_ >= 2 && std::isalnum(static_cast<unsigned char>(input_[cursor_ - 2]));
        if (!mid_word)
            r.action = Result::ShowPopup;
        // The caller will populate popup_items with workspace files.
        return r;
    }

    // Regular printable character.
    if (c >= 32 && c <= 126 && input_.size() < 65536) {
        input_.insert(cursor_, 1, c);
        ++cursor_;
        edited();
    }
    return r;
}

CommandLine::Result CommandLine::on_newline() {
    Result r;
    if (!multiline_ || input_.size() >= 65536)
        return r;
    save_undo();
    input_.insert(cursor_, 1, '\n');
    ++cursor_;
    edited();
    return r;
}

// Insert pasted content as text, not as keystrokes: a pasted '?' or '@' is
// content, so it must not open the help page or the file picker. Carriage
// returns are normalized; with the composer off, line breaks flatten to spaces
// exactly as a single-line paste always did.
CommandLine::Result CommandLine::on_paste(const std::string& text) {
    Result r;
    std::string clean;
    clean.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        if (input_.size() + clean.size() >= 65536)
            break;
        const char c = text[i];
        if (c == '\r' || c == '\n') {
            // CRLF is one line break, not two.
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
                ++i;
            clean.push_back(multiline_ ? '\n' : ' ');
        } else if (c == '\t') {
            clean.push_back(' ');
        } else if (static_cast<unsigned char>(c) >= 32) {
            clean.push_back(c);
        }
        ++i;
    }
    if (clean.empty())
        return r;
    save_undo();
    input_.insert(cursor_, clean);
    cursor_ += clean.size();
    edited();
    return r;
}

// Begin (or restart) Tab cycling over the current completions.
void CommandLine::start_cycle() {
    if (!completions_.empty() && cycle_matches_.empty()) {
        cycle_matches_ = completions_;
        cycle_index_ = 0;
        consecutive_tabs_ = 1;
        last_tab_input_ = input_;
        return;
    }
    if (!cycle_matches_.empty()) {
        cycle_index_ = 0;
        consecutive_tabs_ = 1;
    }
}

// True when the partial token after the last space could still be completed:
// empty, ending at a dot, or a prefix of something offered.
bool CommandLine::can_complete_partial() const {
    size_t tok_start = input_.rfind(' ');
    tok_start = (tok_start == std::string::npos) ? 1 : tok_start + 1;
    const std::string partial = input_.substr(tok_start);
    if (partial.empty() || partial.back() == '.')
        return true;
    return std::any_of(completions_.begin(), completions_.end(),
                       [&](const std::string& n) { return n.rfind(partial, 0) == 0; });
}

// No shadow, but completions exist (e.g. empty suffix after dot). Only append
// when the partial token could match: an unrelated partial (e.g. "/set model"
// with model-id completions) must not concatenate.
bool CommandLine::accept_first_completion() {
    if (completions_.empty() || !can_complete_partial())
        return false;
    input_ += completions_[0];
    cursor_ = input_.size();
    cycle_matches_ = completions_;
    cycle_index_ = 0;
    consecutive_tabs_ = 1;
    last_tab_input_ = input_;
    recompute();
    return true;
}

CommandLine::Result CommandLine::on_tab() {
    Result r;

    // Accept the next-step utterance into the line. Enter is what sends it.
    if (input_.empty() && !suggestion_.empty()) {
        input_ = suggestion_;
        cursor_ = input_.size();
        suggestion_.clear();
        shadow_.clear();
        return r;
    }

    // If we have an active cycle, advance forward.
    if (!cycle_matches_.empty()) {
        advance_cycle(1);
        drawer_sel_ = static_cast<int>(cycle_index_);
        drawer_open_ = true;
        recompute();
        return r;
    }

    // Accept shadow if present, then start cycling.
    if (!shadow_.empty()) {
        input_ += shadow_;
        cursor_ = input_.size();
        shadow_.clear();
        start_cycle();
        recompute();
        return r;
    }

    accept_first_completion();
    return r;
}

CommandLine::Result CommandLine::on_shift_tab() {
    Result r;
    if (!cycle_matches_.empty()) {
        advance_cycle(-1);
        drawer_sel_ = static_cast<int>(cycle_index_);
        recompute();
    }
    return r;
}

// The typed line wins when its trailing token is one of the rows. A drawer
// left open by a pause between keys must not turn an exact "/window list" into
// whatever row happened to be highlighted.
bool CommandLine::dispatch_exact_row(const std::vector<std::string>& rows, Result& r) {
    const std::size_t token_start = input_.rfind(' ');
    const std::string token = input_.substr(token_start == std::string::npos ? 0 : token_start + 1);
    if (token.empty() || std::find(rows.begin(), rows.end(), token) == rows.end())
        return false;
    r.action = Result::Dispatch;
    r.dispatch_text = input_;
    r.drawer_open = false;
    input_.clear();
    cursor_ = 0;
    reset_cycle();
    return true;
}

// Dispatch the drawer's selected row: an exact row wins, otherwise the filtered
// row is completed with the typed prefix kept. False means "not ours" and the
// caller falls through to the plain submit path.
bool CommandLine::dispatch_drawer_selection(Result& r) {
    // Match against the filtered drawer items (not cycle_matches_, which may be
    // stale or unfiltered from Tab cycling).
    std::vector<std::string> filtered = tab_rows();
    if (dispatch_exact_row(filtered, r))
        return true;
    if (drawer_sel_ >= static_cast<int>(filtered.size()))
        return false;
    r.action = Result::Dispatch;
    // Preserve the typed prefix. When the host supplied an explicit dispatch
    // prefix ("/window " for a namespace descend) use it; otherwise keep the
    // legacy input-derived prefix (everything up to the trailing partial token).
    std::string prefix;
    if (!dispatch_prefix_.empty()) {
        prefix = dispatch_prefix_;
    } else {
        size_t tok_start = input_.rfind(' ');
        tok_start = (tok_start == std::string::npos) ? 1 : tok_start + 1;
        prefix = input_.substr(0, tok_start);
    }
    r.dispatch_text = prefix + filtered[drawer_sel_];
    r.drawer_open = false;
    input_.clear();
    cursor_ = 0;
    suggestion_.clear();
    shadow_.clear();
    reset_cycle();
    return true;
}

CommandLine::Result CommandLine::on_enter() {
    Result r;
    if (input_.empty())
        return r;

    // If the drawer is open with a selection, that command is what Enter means.
    if (drawer_open_ && drawer_sel_ >= 0 && dispatch_drawer_selection(r))
        return r;

    // Dispatch whatever is in the input.
    r.action = Result::Dispatch;
    r.dispatch_text = input_;
    // Save to history.
    if (history_.empty() || history_.back() != input_) {
        history_.push_back(input_);
        if (history_.size() > 100)
            history_.erase(history_.begin());
    }
    history_pos_ = history_.size();
    input_.clear();
    cursor_ = 0;
    suggestion_.clear();
    shadow_.clear();
    drawer_open_ = false;
    reset_cycle();
    return r;
}

CommandLine::Result CommandLine::on_backspace() {
    Result r;
    save_undo();
    if (cursor_ > 0 && !input_.empty()) {
        --cursor_;
        input_.erase(cursor_, 1);
    }
    edited();
    return r;
}

CommandLine::Result CommandLine::on_ctrl_d() {
    Result r;
    if (!input_.empty() && input_[0] == '/') {
        r.action = Result::ShowPopup;
        // Caller populates popup_items with completions.
    }
    return r;
}

CommandLine::Result CommandLine::on_ctrl_r() {
    // Stub — full implementation deferred.
    return Result{};
}

CommandLine::Result CommandLine::on_ctrl_a() {
    cursor_ = line_start_for(input_, cursor_);
    return Result{};
}

CommandLine::Result CommandLine::on_ctrl_e() {
    cursor_ = line_end_for(input_, cursor_);
    return Result{};
}

CommandLine::Result CommandLine::on_ctrl_w() {
    save_undo();
    if (cursor_ > 0) {
        size_t start = cursor_;
        // Skip separators backward.
        while (start > 0 && is_word_sep(input_[start - 1]))
            --start;
        // Skip non-separator backward, never crossing into the previous line.
        while (start > 0 && !is_word_sep(input_[start - 1]))
            --start;
        kill_buffer_ = input_.substr(start, cursor_ - start);
        input_.erase(start, cursor_ - start);
        cursor_ = start;
    }
    edited();
    return Result{};
}

CommandLine::Result CommandLine::on_ctrl_u() {
    save_undo();
    const std::size_t start = line_start_for(input_, cursor_);
    input_.erase(start, cursor_ - start);
    cursor_ = start;
    edited();
    return Result{};
}

CommandLine::Result CommandLine::on_ctrl_k() {
    save_undo();
    const std::size_t end = line_end_for(input_, cursor_);
    input_.erase(cursor_, end - cursor_);
    edited();
    return Result{};
}

CommandLine::Result CommandLine::on_ctrl_y() {
    save_undo();
    if (!kill_buffer_.empty()) {
        input_.insert(cursor_, kill_buffer_);
        cursor_ += kill_buffer_.size();
    }
    edited();
    return Result{};
}

CommandLine::Result CommandLine::on_ctrl_t() {
    save_undo();
    if (cursor_ > 0 && cursor_ < input_.size()) {
        std::swap(input_[cursor_ - 1], input_[cursor_]);
        ++cursor_;
    }
    edited();
    return Result{};
}

CommandLine::Result CommandLine::on_undo() {
    std::swap(input_, undo_buffer_);
    std::swap(cursor_, undo_cursor_);
    edited();
    return Result{};
}

CommandLine::Result CommandLine::on_up() {
    Result r;
    // Drawer open: move the highlight up through the filtered rows. The
    // arrows navigate the drawer independently of Tab (cycle_matches_ is
    // only populated once Tab is pressed); Enter dispatches the highlight.
    if (drawer_open_) {
        auto filtered = tab_rows();
        if (!filtered.empty()) {
            if (drawer_sel_ > 0) {
                --drawer_sel_;
            } else {
                drawer_sel_ = static_cast<int>(filtered.size()) - 1; // wrap
            }
            recompute();
            return r;
        }
    }
    // A multi-line buffer: Up walks the composer first and only leaves it from
    // the first line, where history is what the key has always meant.
    if (input_.find('\n') != std::string::npos) {
        const std::size_t target = vertical_target(input_, cursor_, -1);
        if (target != std::string::npos) {
            cursor_ = snap_to_boundary(input_, target);
            recompute();
            return r;
        }
    }
    // Otherwise, history.
    if (!history_.empty() && history_pos_ > 0) {
        --history_pos_;
        input_ = history_[history_pos_];
        cursor_ = input_.size();
        recompute();
    }
    return r;
}

CommandLine::Result CommandLine::on_down() {
    Result r;
    // Drawer open: move the highlight down through the filtered rows.
    if (drawer_open_) {
        auto filtered = tab_rows();
        if (!filtered.empty()) {
            if (drawer_sel_ < static_cast<int>(filtered.size()) - 1) {
                ++drawer_sel_;
            } else {
                drawer_sel_ = 0; // wrap
            }
            recompute();
            return r;
        }
    }
    // Down walks the composer first; only the last line falls through to
    // history, which is the readline contract.
    if (input_.find('\n') != std::string::npos) {
        const std::size_t target = vertical_target(input_, cursor_, +1);
        if (target != std::string::npos) {
            cursor_ = snap_to_boundary(input_, target);
            recompute();
            return r;
        }
    }
    if (!history_.empty() && history_pos_ < history_.size() - 1) {
        ++history_pos_;
        input_ = history_[history_pos_];
        cursor_ = input_.size();
        recompute();
    } else if (!history_.empty()) {
        history_pos_ = history_.size();
        input_.clear();
        cursor_ = 0;
        recompute();
    }
    return r;
}

// The provider tabs own Left/Right while the drawer is open. `direction` is -1
// for Left, +1 for Right. Returns true when the tabs handled the key, so the
// caller skips the caret movement -- TRUE EVEN AT THE ENDS: a clamped press is
// consumed and does nothing, because falling through at the first tab made Left
// slide the caret in the prompt on the All tab, where every user starts.
bool CommandLine::move_provider_tab(int direction) {
    if (provider_tabs_.size() < 2 || !drawer_open_)
        return false;
    const long long next = static_cast<long long>(provider_tab_) + direction;
    if (next >= 0 && next < static_cast<long long>(provider_tabs_.size())) {
        provider_tab_ = static_cast<std::size_t>(next);
        drawer_sel_ = 0;
        recompute();
    }
    return true;
}

CommandLine::Result CommandLine::on_left() {
    if (move_provider_tab(-1))
        return Result{};
    if (cursor_ > 0)
        --cursor_;
    return Result{};
}

CommandLine::Result CommandLine::on_right() {
    if (move_provider_tab(+1))
        return Result{};
    if (cursor_ < input_.size())
        ++cursor_;
    return Result{};
}

CommandLine::Result CommandLine::on_home() {
    cursor_ = line_start_for(input_, cursor_);
    return Result{};
}

CommandLine::Result CommandLine::on_end() {
    cursor_ = line_end_for(input_, cursor_);
    return Result{};
}

} // namespace tui
