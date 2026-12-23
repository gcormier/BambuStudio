#ifndef slic3r_MCP_McpGui_hpp_
#define slic3r_MCP_McpGui_hpp_

// MCP server running inside the Bambu Studio GUI process.
//
// The HTTP transport runs on its own threads. Tool handlers are invoked on
// those threads and marshal every access to GUI / model state onto the wx
// main thread through run_on_ui().

#include <functional>
#include <string>

#include "McpServer.hpp"

namespace Slic3r {
namespace MCP {

// Runs fn on the wx main thread and waits for the result. Callable only from
// non-UI threads (tool handlers). Installs the modal-dialog hook for the
// duration of fn; dialogs suppressed are collected and, if fn returns a json
// object, appended under "suppressed_dialogs". Throws ToolError on timeout,
// app closing, or when fn throws.
json run_on_ui(const std::function<json()> &fn, int timeout_seconds = 60);

// Polls predicate on the UI thread every ~200 ms until it returns true,
// timeout elapses or ctx.is_cancelled(). Returns predicate result.
bool wait_on_ui(const std::function<bool()> &predicate, int timeout_ms, ToolContext &ctx);

void register_gui_tools(Server &server);     // McpGui.cpp
void register_printer_tools(Server &server); // McpGuiPrinter.cpp

class GuiService
{
public:
    static GuiService &instance();

    // Starts the HTTP transport with the last applied configuration.
    bool start(std::string *error = nullptr);
    void stop();
    bool is_running() const;
    unsigned port() const;
    std::string url() const;
    // Reads app_config mcp_server_enable / mcp_server_port / mcp_server_token
    // (and the BAMBU_STUDIO_MCP* environment overrides) on the UI thread and
    // (re)starts or stops the server accordingly.
    void apply_config();
    // Last start error (empty when none). UI thread only.
    const std::string &last_error() const;
    // Must be called on the UI thread after the Plater was (re)created so
    // that slicing events are observed. Safe to call repeatedly.
    void bind_plater_events();

private:
    GuiService();
    ~GuiService();
    GuiService(const GuiService &) = delete;
    GuiService &operator=(const GuiService &) = delete;

    struct Impl;
    Impl *m_impl;
};

} // namespace MCP
} // namespace Slic3r

#endif // slic3r_MCP_McpGui_hpp_
