#include "tui/provider_form.h"

#include "agent/provider_health.h"
#include "tui/widgets.h"

#include <string>
#include <vector>

namespace tui {

bool edit_provider_form(agent::Config& cfg, const std::string& title,
                        const std::string& replace_key) {
    std::string model_field = cfg.model_explicit ? cfg.model : "";
    std::vector<FieldSpec> fields = {
        {"Server URL", cfg.api_base, false},
        {"API Key", cfg.api_key, true},
        {"Model (blank = auto)", model_field, false},
    };
    std::string notice;
    for (;;) {
        if (!form_edit(title, fields, notice))
            return false;
        cfg.api_base = fields[0].value;
        while (!cfg.api_base.empty() && cfg.api_base.back() == '/')
            cfg.api_base.pop_back();
        cfg.api_key = fields[1].value;
        if (fields[2].value.empty()) {
            // "blank = auto" must clear the seeded auto-detected value, not
            // leave it behind for provider_from_edit() to persist as a pin.
            cfg.model.clear();
            cfg.model_explicit = false;
        } else {
            cfg.model = fields[2].value;
            cfg.model_explicit = true;
        }
        // A value that cannot address an endpoint is refused before it reaches
        // the provider file. Pasted text once landed here after the URL, and
        // the first symptom was curl's "URL using bad/illegal format or missing
        // URL" on the next turn, naming no field at all.
        if (const std::string base_error = agent::api_base_error(cfg.api_base);
            !base_error.empty()) {
            notice = base_error + " - fix it or press Esc";
            continue;
        }
        // The 401 prompt and /provider edit are this form. Enter on the URL
        // used to confirm the seeded key, and the switch never opens the form
        // again once a key is stored, so the rejected token could not be edited.
        if (!replace_key.empty() && !agent::replaces_rejected_key(replace_key, cfg.api_key)) {
            notice = "this key was rejected - enter a different one or press Esc";
            continue;
        }
        // An empty key has nothing to verify (a keyless local endpoint is a
        // valid configuration). Anything else is checked before it is saved:
        // a rejected key keeps the form open with the reason, so it can never
        // be written to disk and discovered later as "no answer".
        if (cfg.api_key.empty())
            return true;
        const agent::ConnectionCheck check = agent::validate_connection(cfg);
        if (!check.auth_rejected)
            return true;
        notice = "Rejected: " + check.reason + " - fix the key or press Esc";
    }
}

} // namespace tui
