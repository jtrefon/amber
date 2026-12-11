#include "agent/next_suggestion.h"

namespace agent {

namespace {

constexpr const char* kMarker = "[next] ";
constexpr std::size_t kMarkerLen = 7;
constexpr std::size_t kMaxUtterance = 160;

std::string without_trailing_newline(std::string text) {
    if (!text.empty() && text.back() == '\n')
        text.pop_back();
    return text;
}

std::size_t last_line_start(const std::string& body) {
    const auto nl = body.rfind('\n');
    return nl == std::string::npos ? 0 : nl + 1;
}

std::string trim_copy(const std::string& text) {
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t'))
        ++begin;
    std::size_t end = text.size();
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t'))
        --end;
    return text.substr(begin, end - begin);
}

bool suggestion_ok(const std::string& text) {
    if (text.empty() || text.size() > kMaxUtterance)
        return false;
    if (text.back() == '?')
        return false;
    return text.front() != 'I';
}

} // namespace

NextSuggestion split_next_suggestion(const std::string& text) {
    NextSuggestion kept{text, {}};
    const std::string body = without_trailing_newline(text);
    const std::size_t start = last_line_start(body);
    if (body.compare(start, kMarkerLen, kMarker) != 0)
        return kept;
    if (body.find(kMarker) != start)
        return kept;
    const std::string utterance = trim_copy(body.substr(start + kMarkerLen));
    if (!suggestion_ok(utterance))
        return kept;
    const std::string visible = start == 0 ? std::string{} : body.substr(0, start - 1);
    if (visible.find_first_not_of(" \t\n") == std::string::npos)
        return kept;
    return {visible, utterance};
}

std::string preview_without_trailer(const std::string& text) {
    const std::string body = without_trailing_newline(text);
    const std::size_t start = last_line_start(body);
    if (body.compare(start, 6, "[next]") != 0)
        return text;
    if (start == 0)
        return {};
    return text.substr(0, start - 1);
}

} // namespace agent
