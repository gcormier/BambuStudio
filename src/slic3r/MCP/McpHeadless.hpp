#ifndef slic3r_MCP_McpHeadless_hpp_
#define slic3r_MCP_McpHeadless_hpp_

// Headless MCP server: bambu-studio --mcp [--mcp-port N] [--mcp-token T] [--datadir DIR]

#include <string>

namespace Slic3r {
namespace MCP {

struct HeadlessOptions
{
    // 0: JSON-RPC over stdin / stdout. Otherwise streamable HTTP on 127.0.0.1:http_port.
    int         http_port = 0;
    // Bearer token required by the HTTP transport, may be empty.
    std::string token;
    // Data directory override. Empty: data_dir() if already set, else the one of the GUI.
    std::string datadir;
};

// When --mcp is on the command line, moves the real stdout to a private file
// descriptor used for JSON-RPC and redirects stdout to stderr, so that logs and
// stray prints can never corrupt the protocol stream. To be called as early as
// possible. Does nothing without --mcp. Safe to call more than once.
void claim_stdout_for_mcp(int argc, const char *const *argv);

// Runs the server until stdin is closed (stdio) or until SIGINT / SIGTERM (HTTP).
// resources_dir() has to be set. Returns the process exit code.
int run_headless(const HeadlessOptions &options);

} // namespace MCP
} // namespace Slic3r

#endif // slic3r_MCP_McpHeadless_hpp_
