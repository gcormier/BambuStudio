#ifndef slic3r_MCP_McpServer_hpp_
#define slic3r_MCP_McpServer_hpp_

// Built-in Model Context Protocol (MCP) server core.
//
// This file is transport and application agnostic: it only depends on the
// C++ standard library and nlohmann::json. Tool sets (GUI, headless) register
// themselves through Server::add_tool(), transports (stdio, streamable HTTP)
// feed JSON-RPC messages to Server::handle_message().

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace MCP {

using json = nlohmann::json;

// Latest protocol revision implemented. Older revisions requested by a client
// that are listed in Server::supported_protocol_versions() are echoed back.
extern const char *const MCP_PROTOCOL_VERSION;

// Thrown by tool handlers for errors that should be reported to the model as
// a tool result with isError=true (wrong arguments, file not found, slicing
// failed...). Any other std::exception is reported the same way, prefixed
// with "Internal error".
struct ToolError : public std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct ToolAnnotations
{
    bool read_only   = false; // readOnlyHint
    bool destructive = false; // destructiveHint (only meaningful if !read_only)
    bool idempotent  = false; // idempotentHint
    bool open_world  = false; // openWorldHint (talks to printers / cloud)
};

// Passed to every tool handler invocation.
struct ToolContext
{
    // Sends a notifications/progress message if the client supplied a
    // progressToken and the transport supports server to client messages.
    // Always safe to call. progress is 0..100.
    std::function<void(double progress, const std::string &message)> report_progress;
    // True when the client sent notifications/cancelled for this request or
    // the server is shutting down. Long running handlers should poll it.
    std::function<bool()> is_cancelled;
};

// Tool handlers are called on a transport worker thread, never on the UI
// thread. Handlers that need the UI thread must marshal by themselves.
// The returned JSON should be an object. It is sent both as
// structuredContent and as a text content block (pretty JSON).
// Special key: "_mcp_content": array of raw MCP content blocks, e.g.
//   {"type":"image","data":"<base64>","mimeType":"image/png"}
// which are appended to the content array and removed from structuredContent.
using ToolHandler = std::function<json(const json &args, ToolContext &ctx)>;

struct Tool
{
    std::string     name;         // snake_case, unique
    std::string     title;        // human readable
    std::string     description;  // for the model
    json            input_schema; // JSON Schema, type "object"
    ToolAnnotations annotations;
    ToolHandler     handler;
};

// Callback used by Server to push a server initiated notification
// (e.g. notifications/progress) for the request currently being handled.
using NotificationSink = std::function<void(const json &notification)>;

class Server
{
public:
    Server(std::string name, std::string version, std::string instructions = {});

    // Not thread safe: register all tools before starting transports.
    void add_tool(Tool tool);
    const std::vector<Tool> &tools() const { return m_tools; }

    // Handles one decoded JSON-RPC message: a request, a notification or a
    // batch (array). Returns the response (object, or array for batches), or
    // nullopt when nothing must be sent back (notifications, responses).
    // Thread safe; several requests may be handled concurrently.
    std::optional<json> handle_message(const json &message, const NotificationSink &sink = {});

    // Same as above but takes raw text. On parse error returns a JSON-RPC
    // parse error response. Returns an empty string when there is no response.
    std::string handle_raw(const std::string &text, const NotificationSink &sink = {});

    // Registers the tools/call requests found in message as in flight before
    // handle_message() runs for them. A transport that dispatches requests to
    // worker threads calls this first, so that a notifications/cancelled read
    // right after the request cannot overtake it. Every tracked message must
    // then be passed to handle_message() under the same RequestScope.
    void track_request(const json &message);

    // Makes ToolContext::is_cancelled() return true for all running handlers.
    void shutdown() { m_shutdown = true; }

    const std::string &name() const { return m_name; }
    const std::string &version() const { return m_version; }

    static const std::vector<std::string> &supported_protocol_versions();

private:
    json handle_request(const json &req, const NotificationSink &sink, bool &has_response);
    json on_initialize(const json &params);
    json on_tools_list(const json &params);
    json on_tools_call(const json &id, const json &params, const NotificationSink &sink);

    std::string                 m_name;
    std::string                 m_version;
    std::string                 m_instructions;
    std::vector<Tool>           m_tools;
    std::map<std::string, size_t> m_tool_index;
    std::atomic<bool>           m_shutdown{false};
    std::mutex                  m_cancel_mutex;
    // request id (dumped) -> cancel flag, for in flight tools/call requests
    std::map<std::string, std::shared_ptr<std::atomic<bool>>> m_inflight;
};

// Optional context a transport installs on the calling thread around
// track_request() / handle_message(). session separates the request ids of
// different clients, so that one client cannot cancel another one's request.
// cancel, when not null, additionally makes ToolContext::is_cancelled() true
// (e.g. the transport is stopping) and must outlive the handled request.
class RequestScope
{
public:
    explicit RequestScope(std::string session, const std::atomic<bool> *cancel = nullptr);
    ~RequestScope();
    RequestScope(const RequestScope &) = delete;
    RequestScope &operator=(const RequestScope &) = delete;

private:
    std::string              m_previous_session;
    const std::atomic<bool> *m_previous_cancel;
};

// Parses one JSON-RPC message. Returns false on malformed or absurdly deeply
// nested JSON.
bool parse_message(const std::string &text, json &out);

// ---- JSON Schema helpers for tool definitions -----------------------------

// schema_object({{"path", prop_string("File path")}, ...}, {"path"})
json schema_object(std::initializer_list<std::pair<std::string, json>> properties = {},
                   std::initializer_list<std::string> required = {});
json prop_string(const std::string &description);
json prop_enum(const std::string &description, std::initializer_list<std::string> values);
json prop_integer(const std::string &description);
json prop_number(const std::string &description);
json prop_boolean(const std::string &description);
json prop_array(const std::string &description, json items);
// Free form object (e.g. a map of setting key -> value).
json prop_object(const std::string &description);

// ---- Argument helpers (throw ToolError with a helpful message) -------------

std::string arg_string(const json &args, const char *key);                       // required
std::string arg_string(const json &args, const char *key, const std::string &def);
int         arg_int(const json &args, const char *key);                          // required
int         arg_int(const json &args, const char *key, int def);
double      arg_double(const json &args, const char *key);                       // required
double      arg_double(const json &args, const char *key, double def);
bool        arg_bool(const json &args, const char *key, bool def);
bool        arg_has(const json &args, const char *key);

std::string base64_encode(const std::string &bytes);

// ---- Transports ------------------------------------------------------------

// Newline delimited JSON-RPC over file descriptors (MCP stdio transport).
// Blocks until EOF on in_fd. Requests are handled on worker threads so that
// long running tools do not block cancellation or other requests. Returns 0.
int run_stdio(Server &server, int in_fd, int out_fd);

struct HttpOptions
{
    std::string  bind_address = "127.0.0.1";
    unsigned     port         = 13619;
    // When not empty, requests must carry "Authorization: Bearer <token>".
    std::string  token;
    std::string  endpoint     = "/mcp";
};

// MCP Streamable HTTP transport (POST <endpoint> with a JSON-RPC body;
// responds with application/json, or text/event-stream when the request
// carries a progressToken and accepts SSE). Validates Origin (only
// localhost origins or no Origin are accepted) and the bearer token.
class HttpTransport
{
public:
    HttpTransport(Server &server, HttpOptions options);
    ~HttpTransport();

    // Returns false and fills error when the port cannot be bound.
    bool start(std::string *error = nullptr);
    void stop();
    bool is_running() const;
    unsigned port() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace MCP
} // namespace Slic3r

#endif // slic3r_MCP_McpServer_hpp_
