#ifndef AGENT_RESEARCH_CLI_H
#define AGENT_RESEARCH_CLI_H

#include <iosfwd>
#include <string>
#include <vector>

namespace agent {

// `amber-cli --research <verb> ...`. The root is injectable for tests; an empty
// root means <Workspace::state_dir()>/research. Returns the process exit code:
// 0 ok, 2 invalid input, 3 refused by state, 4 stale compare-and-swap,
// 5 not found, 6 unavailable.
int run_research_cli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err,
                     const std::string& root = {});

} // namespace agent

#endif // AGENT_RESEARCH_CLI_H
