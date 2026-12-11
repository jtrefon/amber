#ifndef AGENT_NEXT_SUGGESTION_H
#define AGENT_NEXT_SUGGESTION_H

#include <string>

namespace agent {

// The closing reply, split into the text that is stored and the optional
// utterance the user may Tab into the prompt. `suggestion` is empty when the
// reply has no acceptable trailer; `visible` is then the original text.
struct NextSuggestion {
    std::string visible;
    std::string suggestion;
};

NextSuggestion split_next_suggestion(const std::string& text);

// The live stream with a trailing `[next]` line removed. An unfinished trailer
// stays out of the transcript until the turn closes and the parser decides.
std::string preview_without_trailer(const std::string& text);

} // namespace agent

#endif // AGENT_NEXT_SUGGESTION_H
