#ifndef AGENT_SUPPORT_BUNDLE_H
#define AGENT_SUPPORT_BUNDLE_H

#include <cstddef>
#include <iosfwd>
#include <string>
#include <vector>

namespace agent {

// Caps applied by the diagnostic support bundle. Every emitted dynamic field
// and every persisted-state read is bounded by one of these values; the
// defaults are the contract in docs/spec/security/support-bundle.md. Tests may
// lower them to exercise truncation and refusal.
struct SupportBundleOptions {
    std::size_t directory_scan_limit = 4096;
    std::size_t task_window = 200;
    std::size_t config_file_bytes = std::size_t{64} * 1024;
    std::size_t bundle_bytes = std::size_t{64} * 1024;
    std::size_t field_chars = 128;
};

// `amber-cli --support-bundle <dir>`. `args` are the words after
// `--support-bundle`; exactly one target directory is required. Writes only
// the allowlisted redacted bundle to a new or empty directory, never uploads
// and never loads a model endpoint.
//
// Exit codes: 0 written, 1 I/O failure, 2 usage error, 3 target refused
// (non-empty, symlink or not a directory), 4 refused by a safety bound.
int run_support_bundle_cli(const std::vector<std::string>& args, std::ostream& out,
                           std::ostream& err, const SupportBundleOptions& options);

} // namespace agent

#endif // AGENT_SUPPORT_BUNDLE_H
