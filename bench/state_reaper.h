#ifndef BENCH_STATE_REAPER_H
#define BENCH_STATE_REAPER_H

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace bench {

// The project-state slug a scenario workspace leaves behind:
// `<tmpdir>/amber_bench_ws_<name>_<pid>` -> workspace_state_slug(path).
// On Linux that is usually `tmp-amber-bench-ws-…`; on macOS the slug starts with
// `var-folders-…-T-amber-bench-` because tmpdir lives under /var/folders. Both
// forms must match or reap-state never runs on the host that needs it most.
inline constexpr const char* kScenarioStatePrefix = "tmp-amber-bench-ws-";
// macOS: `…/T/amber_bench_ws_…` slug becomes `var-folders-…-T-amber-bench-…`.
inline constexpr const char* kScenarioStateVarFoldersMarker = "-T-amber-bench-";

struct ReapOptions {
    int older_than_days = 7; // minimum 1; the CLI validates too
    bool apply = false;      // false = dry run
};

struct ReapEntry {
    std::filesystem::path path;
    std::uintmax_t bytes = 0;
};

struct ReapReport {
    std::vector<ReapEntry> entries;
    std::uintmax_t bytes = 0;
    std::size_t skipped_young = 0;
    std::vector<std::string> errors;
};

// Select (and with options.apply, remove) direct children of projects_root
// whose names carry kScenarioStatePrefix and whose mtime is older than the
// age floor. Everything else is left alone. A missing root is empty, not an
// error; filesystem failures are collected in errors.
ReapReport reap_scenario_state(const std::filesystem::path& projects_root,
                               const ReapOptions& options);

} // namespace bench

#endif // BENCH_STATE_REAPER_H
