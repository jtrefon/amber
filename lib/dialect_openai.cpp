
#include "agent/dialect_openai.h"

#include "agent/agent_helpers.h"
#include "agent/json_read.h"
#include "agent/catalogue_fields.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

namespace agent {

namespace {

void sanitize_node(json& node) {
    if (!node.is_object()) {
        node = json{{"type", "object"}};
        return;
    }
    auto t = node.find("type");
    if (t == node.end() || !t->is_string())
        node["type"] = "object";
    // The nlohmann {"required", {}} gotcha produces "required": null, which
    // makes llama.cpp's grammar generator throw "type must be array, but is
    // null". Repair any non-array required to an empty array.
    auto req = node.find("required");
    if (req != node.end() && !req->is_array())
        node["required"] = json::array();
    if (node["type"] == "array") {
        auto items = node.find("items");
        if (items == node.end() || !items->is_object())
            node["items"] = json::object();
        else
            sanitize_node(node["items"]);
    }
    auto props = node.find("properties");
    if (props != node.end() && props->is_object())
        for (auto& [_, v] : props->items())
            sanitize_node(v);
}

// Accumulate a tool-call `arguments` fragment onto the running value. Servers
// differ in how they stream arguments: most send a JSON *string* in pieces
// (concatenate), while some send a complete JSON *object* in one delta (assign
// and re-serialize). We always keep `arguments` as a JSON *string* so the
// resulting tool_calls match the OpenAI wire contract; an object fragment is
// merged into an in-memory object view and re-serialized rather than stored as
// a raw JSON object (object-typed arguments sent back to the API on the next
// turn corrupt the conversation and arrive at the tool as `{}`).
// The arguments object `fn` already holds, or an empty object.
json arguments_view(const json& fn) {
    if (fn.contains("arguments") && fn["arguments"].is_string()) {
        json v = json::parse(fn["arguments"].get<std::string>(), nullptr, false);
        if (!v.is_discarded() && v.is_object())
            return v;
    }
    return json::object();
}

// Merge a JSON-string fragment into fn["arguments"]: object pieces merge
// key-wise, plain text concatenates.
void accumulate_string_arguments(json& fn, const std::string& piece) {
    if (!fn.contains("arguments") || !fn["arguments"].is_string()) {
        fn["arguments"] = piece;
        return;
    }
    const std::string cur = fn["arguments"].get<std::string>();
    json cur_obj = json::parse(cur, nullptr, false);
    json piece_obj = json::parse(piece, nullptr, false);
    if (!cur_obj.is_discarded() && cur_obj.is_object() && !piece_obj.is_discarded() &&
        piece_obj.is_object()) {
        for (auto it = piece_obj.begin(); it != piece_obj.end(); ++it)
            cur_obj[it.key()] = it.value();
        fn["arguments"] = cur_obj.dump();
        return;
    }
    if (!cur_obj.is_discarded() && cur_obj.is_object())
        return; // keep the object we already have
    fn["arguments"] = cur + piece;
}

// Copy a string field across when the source has one. The streaming merge did this
// three times inline, which cost six branches to express one intent -- and the
// contains()/is_string() pair is easy to get subtly wrong per field.
void copy_string_field(json& dst, const json& src, const char* key) {
    if (src.contains(key) && src[key].is_string())
        dst[key] = src[key];
}

// Fetch (creating if absent) a nested object, so the caller can write into it.
json& ensure_object(json& parent, const char* key) {
    json& child = parent[key];
    if (child.is_null())
        child = json::object();
    return child;
}

void accumulate_arguments(json& fn, const json& frag) {
    if (frag.is_string()) {
        accumulate_string_arguments(fn, frag.get<std::string>());
        return;
    }
    if (frag.is_object()) {
        json base = arguments_view(fn);
        for (auto it = frag.begin(); it != frag.end(); ++it)
            base[it.key()] = it.value();
        fn["arguments"] = base.dump();
        return;
    }
    fn["arguments"] = frag.dump();
}

// A tool-call slot is "real" once it carries a function name. Slots that never
// became real are sparse-index placeholders: some gateways (e.g. kilocode
// routing to MiniMax) stream tool calls with 1-based `index` values, so slot 0
// stays an empty {} unless we drop it. Emitting `{}` as a tool call makes
// dispatch log "unknown tool: " and poisons history replay. An id-only slot
// (name never arrived — truncated stream) is equally unusable: dispatching it
// would deny an "unknown tool" and leave an orphan tool-result referencing a
// call that no longer exists.
void drop_empty_tool_slots(json& calls) {
    if (calls.is_null() || !calls.is_array())
        return;
    json dense = json::array();
    for (auto& tc : calls) {
        if (!tc.is_object())
            continue;
        const json& fn = tc.value("function", json::object());
        bool has_name = fn.is_object() && fn.contains("name") && fn["name"].is_string() &&
                        !fn["name"].get<std::string>().empty();
        if (has_name)
            dense.push_back(std::move(tc));
    }
    calls = std::move(dense);
}

// Normalize an assistant message's tool_calls for the wire: drop entries that
// never received a function name (e.g. "{}" placeholder slots persisted by
// older parsers on sparse-index streams — a strict gateway rejects them with
// a type-discriminator 400) and default a missing/empty `type` to "function".
// The caller's history is untouched.
json sanitize_tool_calls(const json& calls) {
    if (calls.is_null() || !calls.is_array())
        return json::array();
    json out = json::array();
    for (const auto& tc : calls) {
        if (!tc.is_object())
            continue;
        const json& fn = tc.value("function", json::object());
        if (!fn.is_object())
            continue;
        auto it = fn.find("name");
        if (it == fn.end() || !it->is_string() || it->get<std::string>().empty())
            continue;
        json kept = tc;
        // Some paths (text-extracted calls, restored sessions) omit `type`;
        // the OpenAI contract requires the discriminator.
        if (!kept.contains("type") || !kept["type"].is_string() ||
            kept["type"].get<std::string>().empty())
            kept["type"] = "function";
        out.push_back(std::move(kept));
    }
    return out;
}

// Extract a string field defensively: returns d if missing, null, or not a
// string (so a malformed model response never throws and aborts the turn).
std::string str_or_raw(const json& j, const char* key, const std::string& d) {
    auto it = j.find(key);
    if (it == j.end() || it->is_null())
        return d;
    if (it->is_string())
        return it->get<std::string>();
    // Non-string content: keep it as JSON text rather than throwing, so the
    // pipeline can feed it back to the model instead of crashing.
    return it->dump();
}

// An output-parameter rejection is not an overflow statement: the prompt fit,
// the completion budget did not, and no window can be inferred from a request
// that was refused for asking too much. A body of the hybrid shape quotes a
// window ("... maximum context length is 8192 tokens") while rejecting
// max_tokens; believing that number would teach the gate and the gauge a window
// the provider never said the prompt outgrew.
bool is_completion_budget_rejection(const std::string& body) {
    const json parsed = json::parse(body, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object()) {
        const json err =
            parsed.contains("error") && parsed["error"].is_object() ? parsed["error"] : parsed;
        if (read_string(err, "param", "") == "max_tokens")
            return true;
    }
    return body.find("max_tokens is too large") != std::string::npos;
}

// Try to extract context_size from an HTTP 400 error body.
// Returns > 0 if a pattern like "maximum context length is NNNN" is found,
// or 0 if no known pattern matches.
int parse_context_size_from_error(const std::string& body) {
    // Common error patterns across providers:
    // "maximum context length is 8192 tokens"
    // "max context length: 4096"
    // "n_ctx is 2048"
    // "context length exceeds 16384"
    // "model's maximum context length is 128K"
    // "Request exceeds maximum context length (4096 tokens)"
    const char* patterns[] = {
        "maximum context length is ",
        "max context length: ",
        "max context length is ",
        "n_ctx is ",
        "n_ctx = ",
        "context length exceeds ",
        "maximum context length (",
        "context length of ",
    };
    for (const char* pat : patterns) {
        auto pos = body.find(pat);
        if (pos == std::string::npos)
            continue;
        pos += strlen(pat);
        // Skip past any non-digit prefix (e.g. open paren)
        while (pos < body.size() && !std::isdigit(static_cast<unsigned char>(body[pos])))
            ++pos;
        if (pos >= body.size())
            continue;
        long val = std::atol(body.c_str() + pos);
        if (val > 0 && val < 10000000) // sanity: 1M tokens is generous max
            return static_cast<int>(val);
    }
    return 0;
}

// True when a non-2xx response is a transient upstream failure rather than a
// request rejection. Gateways (kilocode's OpenAI-compatible router among
// them) surface an overloaded/crashed upstream as HTTP 400 whose body is an
// empty SSE stream (at most comments / a bare [DONE]) — retrying that shape
// rides through the blip, while a genuine schema-rejection 400 (JSON error
// body) stays non-retryable.
bool is_retryable_http_error(long http_code, const std::string& body) {
    if (http_code == 429 || http_code >= 500)
        return true;
    if (http_code != 400)
        return false;
    // 400 with a JSON error body is a real rejection (bad schema, bad model,
    // bad auth) — never retry. An empty SSE stream means the upstream died
    // before producing anything; that is transient.
    json parsed = json::parse(body, nullptr, false);
    if (!parsed.is_discarded())
        return false;
    // Allow SSE comments (`: KILO PROCESSING`) and a bare [DONE]; anything
    // else (a JSON error, a data payload) is a real response.
    std::stringstream ss(body);
    std::string line;
    while (std::getline(ss, line)) {
        if (line.empty() || line[0] == ':')
            continue;
        if (line == "data: [DONE]" || line == "[DONE]")
            continue;
        if (line.rfind("data:", 0) == 0) {
            // An empty `data:` line is ignorable; any payload is a real
            // response (the upstream said something before dying).
            std::string payload = line.substr(5);
            size_t p = payload.find_first_not_of(" \t\r");
            if (p == std::string::npos)
                continue;
            return false;
        }
        return false; // unrecognized content: genuine response body
    }
    return true;
}

long read_usage_token(const json& usage, const char* key) {
    auto it = usage.find(key);
    return (it != usage.end() && it->is_number()) ? it->get<long>() : -1;
}

// OpenAI-compatible endpoints report the cache hit under
// usage.prompt_tokens_details.cached_tokens (the prompt_tokens count already
// includes those tokens). Absent means the provider does not report it.
struct CacheDetails {
    long read = -1;
    long write = -1;
};

// Chat completions use prompt_tokens_details. The Responses API uses
// input_tokens_details. Both counts are subsets of the upstream total.
// cache_write_tokens is a creation, not the discount.
CacheDetails read_cache_details(const json& usage) {
    CacheDetails out;
    for (const char* key : {"prompt_tokens_details", "input_tokens_details"}) {
        auto it = usage.find(key);
        if (it == usage.end() || !it->is_object())
            continue;
        if (out.read < 0)
            out.read = read_usage_token(*it, "cached_tokens");
        if (out.write < 0)
            out.write = read_usage_token(*it, "cache_write_tokens");
    }
    return out;
}

long read_cached_tokens(const json& usage) {
    return read_cache_details(usage).read;
}

// Reasoning tokens are billed as output and are INCLUDED in completion_tokens.
// They are a breakdown, never an addition: -1 means the provider did not
// publish the split.
long read_reasoning_tokens(const json& usage) {
    auto it = usage.find("completion_tokens_details");
    if (it == usage.end() || !it->is_object())
        return -1;
    return read_usage_token(*it, "reasoning_tokens");
}

void append_strings(const json& j, const char* key, std::vector<std::string>& out) {
    if (!j.contains(key) || !j[key].is_array())
        return;
    for (const auto& v : j[key])
        if (v.is_string())
            out.push_back(v.get<std::string>());
}

bool has_parameter(const std::vector<std::string>& params, const char* name) {
    return std::find(params.begin(), params.end(), name) != params.end();
}

bool bool_field(const json& j, const char* key, bool fallback = false) {
    if (!j.contains(key) || !j[key].is_boolean())
        return fallback;
    return j[key].get<bool>();
}

std::string string_field(const json& j, const char* key) {
    if (!j.contains(key) || !j[key].is_string())
        return {};
    return j[key].get<std::string>();
}

// The dedicated reasoning fields a provider may stream (OpenAI/vLLM/llama.cpp
// reasoning models). `field` is the first key that carried text, so the turn
// remembers which name the provider actually used.
struct ReasoningFields {
    std::string text;
    std::string field;
};

ReasoningFields read_reasoning_fields(const json& src) {
    ReasoningFields out;
    for (const char* key : {"reasoning_content", "reasoning"}) {
        if (!src.contains(key) || !src[key].is_string())
            continue;
        out.text += src[key].get<std::string>();
        if (out.field.empty())
            out.field = key;
    }
    return out;
}

// OpenRouter's top-level `reasoning` object: the levels the router accepts and
// whether the model can be turned off. `supported_efforts: null` means every
// gateway value is accepted, which is represented by an empty list (no clamp).
void parse_openrouter_reasoning(const json& r, ReasoningContract& out) {
    if (!r.is_object())
        return;
    out.supported = true;
    out.wire = ReasoningWire::ReasoningObject;
    if (r.contains("supported_efforts"))
        append_strings(r, "supported_efforts", out.efforts);
    // `supported_efforts: null` means every gateway value is accepted; an
    // absent or empty list means the model exposes no effort selection.
    const bool all_efforts = r.contains("supported_efforts") && r["supported_efforts"].is_null();
    out.effort_levels = all_efforts || !out.efforts.empty() || r.contains("default_effort");
    out.default_effort = string_field(r, "default_effort");
    out.default_enabled = bool_field(r, "default_enabled");
    out.mandatory = bool_field(r, "mandatory");
    out.off = out.mandatory ? ReasoningOff::Unsupported : ReasoningOff::ReasoningDisabled;
}

// DeepSeek's top-level `effort` object. Thinking is on unless the request sends
// `thinking: {"type":"disabled"}`, which is the documented off shape.
void parse_deepseek_effort(const json& effort, ReasoningContract& out) {
    if (!effort.is_object())
        return;
    out.supported = true;
    out.effort_levels = true;
    out.wire = ReasoningWire::Effort;
    out.default_enabled = true;
    out.off = ReasoningOff::ThinkingDisabled;
    append_strings(effort, "supported_levels", out.efforts);
    out.default_effort = string_field(effort, "default_level");
}

// OpenCode (models.dev v2) `capabilities.reasoning`: supported, toggle, effort
// levels and an optional default. `toggle` is the ability to add a `none`
// variant; a model without it and without `none` in the list cannot be turned
// off.
void parse_opencode_reasoning(const json& r, ReasoningContract& out) {
    if (!r.is_object() || !bool_field(r, "supported"))
        return;
    out.supported = true;
    out.wire = ReasoningWire::Effort;
    out.default_enabled = true;
    append_strings(r, "effort", out.efforts);
    out.effort_levels = !out.efforts.empty() || r.contains("default");
    const bool toggle = bool_field(r, "toggle");
    const bool has_none = has_parameter(out.efforts, "none");
    out.mandatory = !(toggle || has_none);
    out.off = out.mandatory ? ReasoningOff::Unsupported : ReasoningOff::EffortNone;
    if (r.contains("default") && r["default"].is_object()) {
        const json& def = r["default"];
        if (string_field(def, "type") == "effort")
            out.default_effort = string_field(def, "value");
    }
}

// Where a provider expects its chain of thought back on a tool turn. OpenRouter
// takes the structured reasoning_details (string fallback); DeepSeek requires
// reasoning_content; OpenCode names the field in its compatibility block. Any
// other provider that advertised reasoning gets the string field only when it
// is present, never an empty one.
bool parse_api_echo(const json& e, ReasoningContract& out) {
    if (!e.contains("api") || !e["api"].is_object())
        return false;
    for (auto it = e["api"].begin(); it != e["api"].end(); ++it) {
        if (!it.value().is_object())
            continue;
        const json compat = it.value().value("compatibility", json::object());
        if (!compat.is_object())
            continue;
        const std::string field = string_field(compat, "reasoning_field");
        if (field.empty())
            continue;
        out.echo_field = field;
        out.require_echo = bool_field(compat, "require_reasoning", true);
        return true;
    }
    return false;
}

void parse_reasoning_echo(const json& e, ReasoningContract& out) {
    if (!out.supported)
        return;
    if (e.contains("reasoning") && e["reasoning"].is_object()) {
        out.echo_field = "reasoning";
        out.echo_details = true;
        return;
    }
    if (e.contains("effort") && e["effort"].is_object()) {
        out.echo_field = "reasoning_content";
        out.require_echo = true;
        return;
    }
    if (parse_api_echo(e, out))
        return;
    // No provider-specific echo field: leave it empty and let the assistant
    // message replay the field its reasoning actually arrived in.
}

void parse_reasoning(const json& e, ModelInfo& m) {
    if (has_parameter(m.supported_parameters, "reasoning_effort")) {
        m.reasoning.supported = true;
        m.reasoning.effort_levels = true;
        m.reasoning.wire = ReasoningWire::Effort;
        m.reasoning.off = ReasoningOff::EffortNone;
    } else if (has_parameter(m.supported_parameters, "reasoning") ||
               has_parameter(m.supported_parameters, "include_reasoning")) {
        m.reasoning.supported = true;
        m.reasoning.effort_levels = true;
        m.reasoning.wire = ReasoningWire::ReasoningObject;
        m.reasoning.off = ReasoningOff::ReasoningDisabled;
    }
    if (e.contains("reasoning"))
        parse_openrouter_reasoning(e["reasoning"], m.reasoning);
    if (e.contains("effort"))
        parse_deepseek_effort(e["effort"], m.reasoning);
    if (e.contains("capabilities") && e["capabilities"].is_object() &&
        e["capabilities"].contains("reasoning"))
        parse_opencode_reasoning(e["capabilities"]["reasoning"], m.reasoning);
    parse_reasoning_echo(e, m.reasoning);
}

void parse_limits(const json& e, ModelInfo& m) {
    // One table per concept. Adding a provider spelling is a row in
    // catalogue_fields.cpp, not another branch in this parser.
    if (m.context == 0)
        m.context =
            catalogue::first_int(e, catalogue::kContextWindow, catalogue::kContextWindowCount);
    if (m.context_train == 0)
        m.context_train =
            catalogue::first_int(e, catalogue::kContextTrain, catalogue::kContextTrainCount);
    if (m.max_output == 0)
        m.max_output = catalogue::first_int(e, catalogue::kMaxOutput, catalogue::kMaxOutputCount);
}

void append_modalities(const std::vector<std::string>& found, std::vector<std::string>& into) {
    for (const auto& value : found)
        if (std::find(into.begin(), into.end(), value) == into.end())
            into.push_back(value);
}

void parse_modalities(const json& e, ModelInfo& m) {
    for (std::size_t i = 0; i < catalogue::kInputModalitiesCount; ++i)
        append_modalities(catalogue::strings_at(e, catalogue::kInputModalities[i]),
                          m.input_modalities);
    for (std::size_t i = 0; i < catalogue::kOutputModalitiesCount; ++i)
        append_modalities(catalogue::strings_at(e, catalogue::kOutputModalities[i]),
                          m.output_modalities);
}

// A model whose listing names the Responses API and not chat completions
// cannot be sent a chat body: the gateway's translation builds an `input`
// item the upstream rejects (input/N/output is not a string). The native
// request is a different URL and a different body.
void parse_wire_api(const json& e, ModelInfo& m) {
    if (!e.contains("api") || !e["api"].is_object())
        return;
    const json& api = e["api"];
    if (api.contains("chat-completions") || !api.contains("responses"))
        return;
    m.api = "responses";
    const json& node = api["responses"];
    if (node.is_object() && node.contains("base_url") && node["base_url"].is_string())
        m.api_base = node["base_url"].get<std::string>();
}

void parse_capabilities(const json& e, ModelInfo& m) {
    parse_limits(e, m);
    append_strings(e, "supported_parameters", m.supported_parameters);
    parse_reasoning(e, m);
    parse_modalities(e, m);
    parse_wire_api(e, m);
    m.verbosity_levels =
        catalogue::first_strings(e, catalogue::kVerbosityLevels, catalogue::kVerbosityLevelsCount);
    m.verbosity =
        catalogue::first_string(e, catalogue::kVerbosityDefault, catalogue::kVerbosityDefaultCount);
}

// Parse a single model entry into a ModelInfo. The id may come from any of
// the shapes servers use ("id", "model", "name").
ModelInfo parse_entry(const json& e) {
    ModelInfo m;
    if (e.contains("id") && e["id"].is_string())
        m.id = e["id"].get<std::string>();
    else if (e.contains("model") && e["model"].is_string())
        m.id = e["model"].get<std::string>();
    else if (e.contains("name") && e["name"].is_string())
        m.id = e["name"].get<std::string>();
    parse_capabilities(e, m);
    // A gateway that lists `anthropic/claude-*` often reports only the id. The
    // documented family fills the limits and the reasoning contract; anything
    // the listing did report already won above.
    apply_claude_family(m);
    apply_openai_family(m);
    return m;
}

// The model array from a /v1/models body ("data" or "models" key).
const json* model_array(const json& j) {
    if (j.contains("data") && j["data"].is_array())
        return &j["data"];
    if (j.contains("models") && j["models"].is_array())
        return &j["models"];
    return nullptr;
}

// OpenAI-compatible event state machine: `data:` chunks carry
// choices[0].delta with content / reasoning_content / tool_calls.
// Scan `s` from `i` for `tag`: append the text before it to `out` and advance
// `i` past the tag, returning true. When the tag is absent, append the safe
// prefix and park a tail of tag_len-1 bytes in `pending` (a tag can straddle
// the chunk boundary), returning false.
bool take_tagged(std::string& s, std::size_t& i, const char* tag, std::size_t tag_len,
                 std::string& out, std::string& pending) {
    const std::size_t found = s.find(tag, i, tag_len);
    if (found == std::string::npos) {
        const std::size_t hold = tag_len - 1;
        std::size_t safe = s.size() > hold ? s.size() - hold : i;
        if (safe < i)
            safe = i;
        out += s.substr(i, safe - i);
        pending = s.substr(safe);
        return false;
    }
    out += s.substr(i, found - i);
    i = found + tag_len;
    return true;
}

// The human-readable part of an in-stream `{"error": ...}` event. A gateway
// can answer 200 and only then report the upstream failure as an SSE event;
// the transport must surface it instead of treating the empty message as the
// model's reply. First shape that carries a message wins: string, object
// message/detail, then the raw value.
std::string stream_error_message(const json& evt) {
    const json& err = evt["error"];
    std::string message;
    if (err.is_string()) {
        message = err.get<std::string>();
    } else if (err.is_object()) {
        for (const char* key : {"message", "detail"}) {
            if (err.contains(key) && err[key].is_string()) {
                message = err[key].get<std::string>();
                break;
            }
        }
        if (message.empty())
            message = err.dump();
    } else {
        message = err.dump();
    }
    if (message.empty() && evt.contains("message") && evt["message"].is_string())
        message = evt["message"].get<std::string>();
    if (evt.contains("error_type") && evt["error_type"].is_string())
        message += " (" + evt["error_type"].get<std::string>() + ")";
    return message.substr(0, 300);
}

class OpenAIStreamDecoder : public StreamDecoder {
public:
    using StreamDecoder::StreamDecoder;

protected:
    // The include_usage final chunk carries usage and often an empty choices[].
    void decode_usage(const json& evt) {
        if (!evt.contains("usage") || !evt["usage"].is_object())
            return;
        const json& u = evt["usage"];
        if (u.contains("prompt_tokens") && u["prompt_tokens"].is_number())
            prompt_tokens_ = u["prompt_tokens"].get<long>();
        if (u.contains("completion_tokens") && u["completion_tokens"].is_number())
            completion_tokens_ = u["completion_tokens"].get<long>();
        cache_read_tokens_ = read_cached_tokens(u);
        reasoning_tokens_ = read_reasoning_tokens(u);
    }

    // Responses-API SSE (`response.output_text.delta` and the function-call
    // events). Chat chunks have no `type` with that prefix, so this returns
    // false and the chat path below is unchanged.
    bool take_responses(const json& evt) {
        if (!evt.contains("type") || !evt["type"].is_string())
            return false;
        const std::string type = evt["type"].get<std::string>();
        if (type.rfind("response.", 0) != 0)
            return false;
        if (type == "response.output_text.delta")
            note_responses_text(evt);
        else if (type == "response.output_item.added" ||
                 type == "response.function_call_arguments.delta")
            note_responses_tool(evt);
        else if (type == "response.completed" || type == "response.incomplete")
            note_responses_done(evt);
        return true;
    }

    void note_responses_text(const json& evt) {
        if (!evt.contains("delta") || !evt["delta"].is_string())
            return;
        StreamChunk chunk;
        chunk.delta = evt["delta"].get<std::string>();
        out_.content += chunk.delta;
        emit(chunk);
    }

    void note_responses_tool(const json& evt) {
        json frag = {{"index", evt.value("output_index", 0)}};
        const std::string type = evt.value("type", "");
        if (type == "response.output_item.added") {
            const json item = evt.value("item", json::object());
            if (item.value("type", "") != "function_call")
                return;
            frag["id"] = item.value("call_id", "");
            frag["type"] = "function";
            frag["function"] = {{"name", item.value("name", "")},
                                {"arguments", item.value("arguments", "")}};
        } else {
            frag["function"] = {{"arguments", evt.value("delta", "")}};
        }
        StreamChunk chunk;
        chunk.tool_calls = json::array({std::move(frag)});
        merge_tool_fragments(chunk.tool_calls);
        emit(chunk);
    }

    void note_responses_done(const json& evt) {
        const json response = evt.value("response", json::object());
        const json usage = response.value("usage", json::object());
        if (usage.contains("input_tokens") && usage["input_tokens"].is_number())
            prompt_tokens_ = usage["input_tokens"].get<long>();
        if (usage.contains("output_tokens") && usage["output_tokens"].is_number())
            completion_tokens_ = usage["output_tokens"].get<long>();
        const CacheDetails cache = read_cache_details(usage);
        if (cache.read >= 0)
            cache_read_tokens_ = cache.read;
        if (cache.write >= 0)
            cache_write_tokens_ = cache.write;
        if (!out_.finish_reason.empty())
            return;
        const bool calls = out_.tool_calls.is_array() && !out_.tool_calls.empty();
        out_.finish_reason = calls ? "tool_calls" : "stop";
    }

    void decode_reasoning(const json& delta, StreamChunk& chunk) {
        const ReasoningFields r = read_reasoning_fields(delta);
        chunk.reasoning += r.text;
        if (out_.reasoning_field.empty())
            out_.reasoning_field = r.field;
    }

    // Apply one streamed choice delta: reasoning, think-split content, merged
    // fragments, finish_reason, then the accumulated turn state and emit. The
    // order is the protocol's and is preserved exactly from the old inline body.
    void apply_choice_delta(const json& choice) {
        const json& delta = choice.value("delta", json::object());
        StreamChunk chunk;
        decode_reasoning(delta, chunk);
        // Normal content, split for inline  thinking tags.
        if (delta.contains("content") && delta["content"].is_string())
            segment_think(delta["content"].get<std::string>(), chunk);

        // OpenRouter streams its structured reasoning blocks one fragment at a
        // time. Merge them into the turn so a tool result can replay them.
        if (delta.contains("reasoning_details") && delta["reasoning_details"].is_array())
            merge_reasoning_details(delta["reasoning_details"]);

        if (delta.contains("tool_calls") && !delta["tool_calls"].is_null())
            chunk.tool_calls = delta["tool_calls"];

        // The terminal chunk carries finish_reason (often alongside an empty
        // delta). Capture it so the caller can tell a finished turn from one
        // truncated at the token ceiling. Only a non-empty value is kept: the
        // field is absent on every chunk but the terminal one.
        if (const std::string reason = string_field(choice, "finish_reason"); !reason.empty())
            out_.finish_reason = reason;

        out_.content += chunk.delta;
        out_.reasoning += chunk.reasoning;

        if (!chunk.tool_calls.is_null())
            merge_tool_fragments(chunk.tool_calls);
        emit(chunk);
    }

    void decode_payload(const std::string& data) override {
        json evt = json::parse(data, nullptr, false);
        if (evt.is_discarded())
            return;
        if (evt.contains("error") && !evt["error"].is_null()) {
            note_stream_error(stream_error_message(evt));
            return;
        }
        if (take_responses(evt))
            return;
        decode_usage(evt);

        if (!evt.contains("choices") || evt["choices"].empty())
            return;
        apply_choice_delta(evt["choices"][0]);
    }

    void decode_end() override {
        // Compact before emitting the terminal chunk so downstream dispatch
        // only ever sees dense, name-bearing tool calls.
        drop_empty_tool_slots(out_.tool_calls);
        if (pending_.empty())
            return;
        StreamChunk chunk;
        if (in_think_)
            chunk.reasoning = pending_;
        else
            chunk.delta = pending_;
        pending_.clear();
        out_.content += chunk.delta;
        out_.reasoning += chunk.reasoning;
        emit(chunk);
    }

private:
    // Inline-<think> segmentation: some models put reasoning in the normal
    // content stream wrapped in <think>...</think> rather than a separate
    // reasoning_content field. We split it out on the fly.
    void segment_think(const std::string& text, StreamChunk& chunk) {
        std::string s = pending_ + text;
        pending_.clear();
        std::size_t i = 0;
        while (i < s.size()) {
            if (!in_think_) {
                if (!take_tagged(s, i, "<think>", 7, chunk.delta, pending_))
                    return;
                in_think_ = true;
            } else {
                if (!take_tagged(s, i, "</think>", 8, chunk.reasoning, pending_))
                    return;
                in_think_ = false;
            }
        }
    }

    void merge_reasoning_details(const json& frags) {
        if (out_.reasoning_details.is_null())
            out_.reasoning_details = json::array();
        for (const auto& frag : frags) {
            if (!frag.is_object())
                continue;
            int idx = frag.value("index", static_cast<int>(out_.reasoning_details.size()));
            if (idx < 0 || idx >= kMaxToolCallsPerMessage)
                continue;
            while (static_cast<int>(out_.reasoning_details.size()) <= idx)
                out_.reasoning_details.push_back(json::object());
            json& slot = out_.reasoning_details[idx];
            copy_string_field(slot, frag, "id");
            copy_string_field(slot, frag, "type");
            copy_string_field(slot, frag, "format");
            if (frag.contains("text") && frag["text"].is_string())
                slot["text"] = slot.value("text", "") + frag["text"].get<std::string>();
            else if (frag.contains("summary") && frag["summary"].is_string())
                slot["summary"] = slot.value("summary", "") + frag["summary"].get<std::string>();
            else if (frag.contains("data") && frag["data"].is_string())
                slot["data"] = frag["data"];
        }
    }

    void merge_tool_fragments(const json& frags) {
        if (frags.is_null())
            return;
        if (out_.tool_calls.is_null())
            out_.tool_calls = json::array();
        for (const auto& frag : frags) {
            int idx = frag.value("index", 0);
            // Sparse-index guard: a huge index must not allocate a billion
            // empty slots; out-of-range fragments are dropped.
            if (idx < 0 || idx >= kMaxToolCallsPerMessage)
                continue;
            while (static_cast<int>(out_.tool_calls.size()) <= idx)
                out_.tool_calls.push_back(json::object());
            json& slot = out_.tool_calls[idx];
            copy_string_field(slot, frag, "id");
            copy_string_field(slot, frag, "type");
            json& fn = ensure_object(slot, "function");
            const json& ffn = frag.value("function", json::object());
            copy_string_field(fn, ffn, "name");
            if (ffn.contains("arguments"))
                accumulate_arguments(fn, ffn["arguments"]);
        }
    }

    bool in_think_ = false; // inside an inline <think> ... </think> span
    std::string pending_;   // tail kept back for tag-boundary lookahead
};

class OpenAIDialect : public Dialect {
public:
    std::string flavor() const override { return "openai"; }

    std::string chat_url(const Config& cfg) const override {
        if (cfg.model_api != "responses")
            return cfg.api_base + "/chat/completions";
        std::string base = cfg.model_api_base.empty() ? cfg.api_base : cfg.model_api_base;
        while (!base.empty() && base.back() == '/')
            base.pop_back();
        return base + "/responses";
    }

    std::string models_url(const Config& cfg) const override { return cfg.api_base + "/models"; }

    std::vector<std::string> auth_headers(const Config& cfg) const override {
        std::vector<std::string> headers;
        if (!cfg.api_key.empty())
            headers.push_back("Authorization: Bearer " + cfg.api_key);
        // A gateway that routes/caches by conversation names the header; the
        // host supplies a stable id per window/session. Providers that ask for
        // neither send exactly the header they sent before.
        if (!cfg.session_header.empty() && !cfg.session_id.empty())
            headers.push_back(cfg.session_header + ": " + cfg.session_id);
        return headers;
    }

    json build_chat_body(const Config& cfg, const std::vector<Message>& messages,
                         const std::vector<std::shared_ptr<Tool>>& tools,
                         bool stream) const override;

    Message parse_completion(const std::string& response) const override;

    std::unique_ptr<StreamDecoder> make_decoder(Message& out, StreamDecoder::ChunkSink on_chunk,
                                                std::string debug_path) const override {
        return std::make_unique<OpenAIStreamDecoder>(out, std::move(on_chunk),
                                                     std::move(debug_path));
    }

    // The active model's entry wins (a router may list models without context
    // metadata ahead of the one in use); otherwise the first entry that reports
    // a positive window; otherwise the first entry.
    const json* choose_model_entry(const json* arr, const std::string& preferred) const {
        if (!preferred.empty()) {
            for (const auto& e : *arr) {
                if (!e.is_object())
                    continue;
                for (const char* k : {"id", "model", "name"}) {
                    if (e.contains(k) && e[k].is_string() && e[k].get<std::string>() == preferred)
                        return &e;
                }
            }
        }
        for (const auto& e : *arr)
            if (e.is_object() && parse_entry(e).context > 0)
                return &e;
        return &(*arr)[0];
    }

    ServerInfo parse_models_response(const std::string& body,
                                     const std::string& preferred_model) const override;

    std::vector<ModelInfo> parse_model_list_response(const std::string& body) const override {
        std::vector<ModelInfo> out;
        json j = json::parse(body, nullptr, false);
        if (j.is_discarded())
            return out;

        const json* arr = model_array(j);
        if (!arr)
            return out;

        // Servers sometimes list the same model multiple times (aliases, quant
        // variants with the same id); the UI and model-set validation expect a
        // unique list.
        std::set<std::string> seen;
        for (const auto& e : *arr) {
            ModelInfo m = parse_entry(e);
            if (!m.id.empty() && seen.insert(m.id).second)
                out.push_back(std::move(m));
        }
        return out;
    }

    TokenUsage parse_usage(const std::string& raw) const override {
        TokenUsage usage;
        json resp = json::parse(raw, nullptr, false);
        if (resp.contains("usage") && resp["usage"].is_object()) {
            const json& u = resp["usage"];
            usage.prompt = read_usage_token(u, "prompt_tokens");
            if (usage.prompt < 0)
                usage.prompt = read_usage_token(u, "input_tokens");
            usage.completion = read_usage_token(u, "completion_tokens");
            if (usage.completion < 0)
                usage.completion = read_usage_token(u, "output_tokens");
            const CacheDetails cache = read_cache_details(u);
            usage.cache_read = cache.read;
            usage.cache_write = cache.write;
            usage.reasoning_tokens = read_reasoning_tokens(u);
        }
        return usage;
    }

    bool is_retryable(long http_code, const std::string& body) const override {
        return is_retryable_http_error(http_code, body);
    }

    int context_overflow_hint(const std::string& error_body) const override {
        if (is_completion_budget_rejection(error_body))
            return 0;
        return parse_context_size_from_error(error_body);
    }

private:
    // Merge the system messages into ONE block, wherever they appear in the
    // list. The compressed-context archive is a role=system message that
    // legitimately sits AFTER the conversation turns (apply_classification
    // appends it, then prepends the real system prompt); strict GGUF chat
    // templates (e.g. Qwen 3.6 dense) reject any system message that is not at
    // the start with HTTP 500 ("System message must be at the beginning").
    //
    // This merge is a cache decision, not just a compatibility one: everything
    // it folds becomes the leading block, so a change to any of it invalidates
    // the whole conversation behind it. That is why injected blocks that change
    // between turns (the session brief, activated skill bodies, plugin tail
    // blocks) ride the user channel instead of being role=system — see
    // Agent::insert_prompt_blocks and docs/spec/llm-client/prompt-caching.md.
    static std::string merge_system_content(const std::vector<Message>& messages) {
        std::string merged;
        for (const auto& m : messages) {
            if (m.role != "system")
                continue;
            if (!merged.empty())
                merged += "\n\n";
            merged += m.content;
        }
        return merged;
    }

    // One message as the wire object. Sanitized on the way out: history restored
    // from an old session file (or assembled by an older parser) can carry
    // name-less placeholder tool_calls, which strict gateways reject with a
    // type-discriminator 400. The in-memory context is untouched.
    static void append_reasoning_echo(json& jm, const Message& m, const ReasoningContract& rc) {
        if (m.role != "assistant")
            return;
        if (m.reasoning_details.is_array() && !m.reasoning_details.empty() &&
            (rc.echo_details || rc.echo_field.empty())) {
            jm["reasoning_details"] = m.reasoning_details;
            return;
        }
        const std::string field = rc.echo_field.empty() ? m.reasoning_field : rc.echo_field;
        if (field.empty())
            return;
        if (!m.reasoning.empty() || (rc.supported && rc.require_echo))
            jm[field] = m.reasoning;
    }

    static json message_json(const Message& m, const ReasoningContract& rc) {
        json jm = {{"role", m.role}};
        if (m.role == "assistant" && !m.tool_calls.is_null()) {
            json calls = sanitize_tool_calls(m.tool_calls);
            if (!calls.empty())
                jm["tool_calls"] = std::move(calls);
            // Some servers reject an assistant message that has tool_calls but no
            // content field at all; and a message whose every call was a
            // placeholder degrades to plain text rather than an empty array.
            jm["content"] = m.content;
            append_reasoning_echo(jm, m, rc);
            return jm;
        }
        // Every other role MUST carry a content field; an omitted content yields
        // HTTP 400 ("Assistant message must contain either 'content' or
        // 'tool_calls'"). Always emit it, even when empty, so a stripped/empty
        // assistant reply never breaks the next request.
        jm["content"] = m.content;
        if (m.role == "tool") {
            jm["tool_call_id"] = m.tool_call_id;
            jm["name"] = m.name;
        }
        append_reasoning_echo(jm, m, rc);
        return jm;
    }

    void append_messages(json& out, const std::vector<Message>& messages,
                         const ReasoningContract& rc) const {
        const std::string merged_system = merge_system_content(messages);
        bool system_emitted = false;
        for (const auto& m : messages) {
            if (m.role == "system")
                continue;
            // First non-system message: emit the accumulated system block first
            // so it is always at the beginning of the conversation.
            if (!system_emitted) {
                if (!merged_system.empty())
                    out.push_back({{"role", "system"}, {"content", merged_system}});
                system_emitted = true;
            }
            out.push_back(message_json(m, rc));
        }
        // All-system message list (no turns): emit the system block.
        if (!system_emitted && !merged_system.empty())
            out.push_back({{"role", "system"}, {"content", merged_system}});
    }

    void append_tools(json& body, const std::vector<std::shared_ptr<Tool>>& tools) const {
        if (tools.empty())
            return;
        json tarr = json::array();
        for (const auto& t : tools) {
            json params = t->parameters_schema();
            sanitize_tool_schema(params);
            tarr.push_back({{"type", "function"},
                            {"function",
                             {{"name", t->name()},
                              {"description", t->description()},
                              {"parameters", params}}}});
        }
        body["tools"] = tarr;
        body["tool_choice"] = "auto";
    }
};

namespace {

void append_off_reasoning(json& body, ReasoningOff off) {
    switch (off) {
    case ReasoningOff::ThinkingDisabled:
        body["thinking"] = {{"type", "disabled"}};
        break;
    case ReasoningOff::ReasoningDisabled:
        body["reasoning"] = {{"enabled", false}};
        break;
    case ReasoningOff::EffortNone:
        body["reasoning_effort"] = "none";
        break;
    case ReasoningOff::Unsupported:
    case ReasoningOff::Omit:
        break;
    }
}

void append_reasoning(json& body, const Config& cfg) {
    const ReasoningContract& contract = cfg.model_reasoning;
    if (!reasoning_control_available(cfg))
        return;
    if (cfg.reasoning_effort.empty() || cfg.reasoning_effort == "off") {
        append_off_reasoning(body, contract.off);
        return;
    }
    const std::string effort = effective_reasoning_effort(contract, cfg.reasoning_effort);
    if (effort.empty())
        return;
    if (contract.wire == ReasoningWire::ReasoningObject)
        body["reasoning"] = {{"effort", effort}};
    else if (contract.wire == ReasoningWire::Effort)
        body["reasoning_effort"] = effort;
}

} // namespace

namespace {

void append_responses_calls(json& input, const Message& m) {
    if (!m.tool_calls.is_array())
        return;
    for (const auto& call : m.tool_calls) {
        const json fn = call.value("function", json::object());
        input.push_back({{"type", "function_call"},
                         {"call_id", call.value("id", "")},
                         {"name", fn.value("name", "")},
                         {"arguments", fn.value("arguments", std::string())}});
    }
}

// A tool result is a function_call_output whose `output` is a string. An
// object there is the 400 the Responses schema reports as input/N/output.
void append_responses_turn(json& input, const Message& m) {
    if (m.role == "tool") {
        input.push_back(
            {{"type", "function_call_output"}, {"call_id", m.tool_call_id}, {"output", m.content}});
        return;
    }
    const bool calls = m.role == "assistant" && m.tool_calls.is_array() && !m.tool_calls.empty();
    if (!calls || !m.content.empty())
        input.push_back({{"role", m.role}, {"content", m.content}});
    if (calls)
        append_responses_calls(input, m);
}

void append_responses_tools(json& body, const std::vector<std::shared_ptr<Tool>>& tools) {
    if (tools.empty())
        return;
    json tarr = json::array();
    for (const auto& t : tools) {
        json params = t->parameters_schema();
        sanitize_tool_schema(params);
        tarr.push_back({{"type", "function"},
                        {"name", t->name()},
                        {"description", t->description()},
                        {"parameters", std::move(params)}});
    }
    body["tools"] = std::move(tarr);
    body["tool_choice"] = "auto";
}

json responses_body(const Config& cfg, const std::vector<Message>& messages,
                    const std::vector<std::shared_ptr<Tool>>& tools, bool stream) {
    json input = json::array();
    std::string system;
    for (const auto& m : messages) {
        if (m.role != "system")
            continue;
        if (!system.empty())
            system += "\n\n";
        system += m.content;
    }
    if (!system.empty())
        input.push_back({{"role", "system"}, {"content", system}});
    for (const auto& m : messages)
        if (m.role != "system")
            append_responses_turn(input, m);
    json body = {{"model", cfg.model},
                 {"max_output_tokens", request_max_tokens(cfg)},
                 {"stream", stream},
                 {"input", std::move(input)}};
    if (tools_advertised(cfg))
        append_responses_tools(body, tools);
    return body;
}

void append_output_text(const json& item, std::string& into) {
    const json content = item.value("content", json());
    if (content.is_string()) {
        into += content.get<std::string>();
        return;
    }
    if (!content.is_array())
        return;
    for (const auto& part : content)
        if (part.is_object() && part.contains("text") && part["text"].is_string())
            into += part["text"].get<std::string>();
}

json chat_call_from_responses(const json& item) {
    return json{{"id", item.value("call_id", "")},
                {"type", "function"},
                {"function",
                 {{"name", item.value("name", "")}, {"arguments", item.value("arguments", "")}}}};
}

Message parse_responses_message(const json& resp) {
    Message out;
    out.role = "assistant";
    json calls = json::array();
    for (const auto& item : resp["output"]) {
        if (!item.is_object())
            continue;
        const std::string type = item.value("type", "");
        if (type == "message")
            append_output_text(item, out.content);
        else if (type == "function_call")
            calls.push_back(chat_call_from_responses(item));
    }
    if (!calls.empty()) {
        out.tool_calls = std::move(calls);
        out.finish_reason = "tool_calls";
    } else {
        out.finish_reason = "stop";
    }
    return out;
}

} // namespace

json OpenAIDialect::build_chat_body(const Config& cfg, const std::vector<Message>& messages,
                                    const std::vector<std::shared_ptr<Tool>>& tools,
                                    bool stream) const {
    if (cfg.model_api == "responses")
        return responses_body(cfg, messages, tools, stream);
    json body = {{"model", cfg.model},
                 {"max_tokens", request_max_tokens(cfg)},
                 {"stream", stream},
                 {"messages", json::array()}};
    // The adaptive Claude families reject a non-default sampling temperature
    // (amber's 0.2 is non-default) with a 400 on every request. They are
    // reached through this dialect when a gateway serves them, so the same
    // rule applies here as in the Messages dialect: omit it.
    const ClaudeFamily* claude = claude_family_for(cfg.model);
    if (!claude || !claude->adaptive)
        body["temperature"] = cfg.temperature;

    // Ask the server to emit a final usage chunk during streaming so we can
    // show context usage and token counts (Qwen/llama.cpp/vLLM honour
    // this).
    if (stream)
        body["stream_options"] = {{"include_usage", true}};

    // Qwen-style thinking control for servers using the model's native
    // jinja chat template (llama.cpp --jinja). The template reads
    // enable_thinking (and an optional thinking_budget) from
    // chat_template_kwargs.  "auto" -> send nothing, defer to the
    // template default.
    if (cfg.thinking == "on" || cfg.thinking == "off") {
        bool enable = (cfg.thinking == "on");
        body["chat_template_kwargs"]["enable_thinking"] = enable;
        if (enable && cfg.thinking_budget > 0)
            body["chat_template_kwargs"]["thinking_budget"] = cfg.thinking_budget;
    }

    // Reasoning follows the listing, not a hardcoded tag.
    append_reasoning(body, cfg);

    append_messages(body["messages"], messages, cfg.model_reasoning);
    if (tools_advertised(cfg))
        append_tools(body, tools);
    return body;
}

namespace {

json parsed_tool_calls(const json& calls) {
    for (const auto& tc : calls) {
        // A gateway can put anything in this array; a non-object entry has no
        // `function` and must be skipped, never passed to value() (which throws).
        if (!tc.is_object())
            continue;
        const json fn = tc.value("function", json::object());
        if (!fn.is_object())
            continue;
        const std::string raw = fn.value("arguments", "");
        if (!raw.empty() && json::parse(raw, nullptr, false).is_discarded())
            return json::value_t::null;
    }
    json clean = sanitize_tool_calls(calls);
    if (clean.empty())
        return json::value_t::null;
    return clean;
}

Message malformed_completion(const std::string& body) {
    Message out;
    out.role = "assistant";
    out.content = "[error: malformed LLM response, raw body follows]\n" + body;
    return out;
}

} // namespace

Message OpenAIDialect::parse_completion(const std::string& response) const {
    json resp = json::parse(response, nullptr, false);
    if (!resp.is_discarded() && resp.contains("output") && resp["output"].is_array() &&
        !resp.contains("choices"))
        return parse_responses_message(resp);
    if (resp.is_discarded() || !resp.contains("choices") || !resp["choices"].is_array() ||
        resp["choices"].empty())
        return malformed_completion(response);
    Message out;
    out.role = "assistant";
    const json& msg = resp["choices"][0].value("message", json::object());
    out.content = strip_think(str_or_raw(msg, "content", ""));
    const ReasoningFields reasoning = read_reasoning_fields(msg);
    out.reasoning = reasoning.text;
    out.reasoning_field = reasoning.field;
    if (msg.contains("reasoning_details") && msg["reasoning_details"].is_array())
        out.reasoning_details = msg["reasoning_details"];
    if (msg.contains("tool_calls") && !msg["tool_calls"].is_null())
        out.tool_calls = parsed_tool_calls(msg["tool_calls"]);
    // Why the model stopped. "length" means the completion hit the token
    // ceiling mid-thought; the caller surfaces it rather than sealing the turn.
    out.finish_reason = string_field(resp["choices"][0], "finish_reason");
    return out;
}

ServerInfo OpenAIDialect::parse_models_response(const std::string& body,
                                                const std::string& preferred_model) const {
    ServerInfo info;
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded())
        return info;

    const json* arr = model_array(j);
    if (!arr || arr->empty())
        return info;

    const json* chosen = choose_model_entry(arr, preferred_model);

    ModelInfo m = parse_entry(*chosen);
    info.model = m.id;
    info.context_size = m.context;
    info.context_train = m.context_train;
    info.max_output = m.max_output;
    info.reasoning = m.reasoning;
    info.line = m.line;
    info.supported_parameters = m.supported_parameters;
    info.api = m.api;
    info.api_base = m.api_base;
    info.ok = !info.model.empty() || info.context_size > 0;
    return info;
}

} // namespace

void sanitize_tool_schema(json& schema) {
    sanitize_node(schema);
}

std::unique_ptr<Dialect> make_openai_dialect() {
    return std::make_unique<OpenAIDialect>();
}

} // namespace agent
