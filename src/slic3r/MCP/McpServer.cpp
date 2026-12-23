#include "McpServer.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <locale>
#include <sstream>
#include <utility>

namespace Slic3r {
namespace MCP {

const char *const MCP_PROTOCOL_VERSION = "2025-06-18";

namespace {

constexpr int PARSE_ERROR      = -32700;
constexpr int INVALID_REQUEST  = -32600;
constexpr int METHOD_NOT_FOUND = -32601;
constexpr int INVALID_PARAMS   = -32602;
constexpr int INTERNAL_ERROR   = -32603;

constexpr int MAX_JSON_DEPTH = 256;

// Reported as a JSON-RPC error object (as opposed to a tool result).
struct RpcError : public std::runtime_error
{
    RpcError(int code, const std::string &message) : std::runtime_error(message), code(code) {}
    int code;
};

thread_local std::string              t_session;
thread_local const std::atomic<bool> *t_cancel = nullptr;

std::string dump_json(const json &value, int indent = -1)
{
    // Invalid UTF-8 (e.g. from file names) is replaced instead of throwing.
    return value.dump(indent, ' ', false, json::error_handler_t::replace);
}

json error_response(const json &id, int code, const std::string &message)
{
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

std::string inflight_key(const json &id) { return t_session + '\n' + dump_json(id); }

bool valid_id(const json &id) { return id.is_string() || id.is_number() || id.is_null(); }

bool is_tool_call_request(const json &msg)
{
    if (!msg.is_object())
        return false;
    auto version = msg.find("jsonrpc");
    auto method  = msg.find("method");
    auto id      = msg.find("id");
    return version != msg.end() && *version == "2.0" && method != msg.end() && *method == "tools/call" && id != msg.end() &&
           valid_id(*id);
}

// Forwards progress notifications of one request. Kept alive by the callbacks
// handed to the tool, so that a late call after the request finished is a no-op.
struct ProgressState
{
    std::mutex       mutex;
    NotificationSink sink;
    json             token;
    double           last   = 0.;
    bool             closed = false;

    void report(double progress, const std::string &message)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed || !sink)
            return;
        if (!std::isfinite(progress))
            progress = last;
        // The protocol requires progress to never go backwards.
        last = (std::min)(100., (std::max)(last, progress));
        json params{{"progressToken", token}, {"progress", last}, {"total", 100}};
        if (!message.empty())
            params["message"] = message;
        try {
            sink({{"jsonrpc", "2.0"}, {"method", "notifications/progress"}, {"params", std::move(params)}});
        } catch (...) {
            // A broken client connection must not abort the tool.
            sink = nullptr;
        }
    }

    void close()
    {
        std::lock_guard<std::mutex> lock(mutex);
        closed = true;
        sink   = nullptr;
    }
};

} // namespace

RequestScope::RequestScope(std::string session, const std::atomic<bool> *cancel)
    : m_previous_session(std::move(t_session)), m_previous_cancel(t_cancel)
{
    t_session = std::move(session);
    t_cancel  = cancel;
}

RequestScope::~RequestScope()
{
    t_session = std::move(m_previous_session);
    t_cancel  = m_previous_cancel;
}

bool parse_message(const std::string &text, json &out)
{
    // Very deep nesting would overflow the stack when the value is copied or
    // serialized, reject it before parsing.
    int  depth     = 0;
    bool in_string = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (in_string) {
            if (c == '\\')
                ++i;
            else if (c == '"')
                in_string = false;
        } else if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            if (++depth > MAX_JSON_DEPTH)
                return false;
        } else if (c == '}' || c == ']') {
            --depth;
        }
    }
    json value = json::parse(text, nullptr, false);
    if (value.is_discarded())
        return false;
    out = std::move(value);
    return true;
}

Server::Server(std::string name, std::string version, std::string instructions)
    : m_name(std::move(name)), m_version(std::move(version)), m_instructions(std::move(instructions))
{}

void Server::add_tool(Tool tool)
{
    auto it = m_tool_index.find(tool.name);
    if (it != m_tool_index.end()) {
        // Registering the same name again replaces the tool.
        m_tools[it->second] = std::move(tool);
        return;
    }
    m_tool_index.emplace(tool.name, m_tools.size());
    m_tools.emplace_back(std::move(tool));
}

const std::vector<std::string> &Server::supported_protocol_versions()
{
    static const std::vector<std::string> versions{MCP_PROTOCOL_VERSION, "2025-03-26", "2024-11-05"};
    return versions;
}

std::optional<json> Server::handle_message(const json &message, const NotificationSink &sink)
{
    bool has_response = false;
    if (message.is_array()) {
        if (message.empty())
            return error_response(nullptr, INVALID_REQUEST, "Invalid Request: empty batch");
        json responses = json::array();
        for (const json &item : message) {
            json response = handle_request(item, sink, has_response);
            if (has_response)
                responses.emplace_back(std::move(response));
        }
        if (responses.empty())
            return std::nullopt;
        return std::optional<json>(std::move(responses));
    }
    json response = handle_request(message, sink, has_response);
    if (has_response)
        return std::optional<json>(std::move(response));
    return std::nullopt;
}

std::string Server::handle_raw(const std::string &text, const NotificationSink &sink)
{
    json message;
    if (!parse_message(text, message))
        return dump_json(error_response(nullptr, PARSE_ERROR, "Parse error"));
    std::optional<json> response = handle_message(message, sink);
    return response ? dump_json(*response) : std::string();
}

void Server::track_request(const json &message)
{
    if (message.is_array()) {
        for (const json &item : message)
            if (item.is_object())
                track_request(item);
        return;
    }
    if (!is_tool_call_request(message))
        return;
    std::lock_guard<std::mutex> lock(m_cancel_mutex);
    auto &flag = m_inflight[inflight_key(message["id"])];
    if (!flag)
        flag = std::make_shared<std::atomic<bool>>(false);
}

json Server::handle_request(const json &req, const NotificationSink &sink, bool &has_response)
{
    has_response = true;
    if (!req.is_object())
        return error_response(nullptr, INVALID_REQUEST, "Invalid Request");

    const bool has_id = req.contains("id");
    const json id     = has_id && valid_id(req["id"]) ? req["id"] : json(nullptr);

    if (!req.contains("method")) {
        // A response to a server request. We never send requests, ignore it.
        if (has_id && (req.contains("result") || req.contains("error"))) {
            has_response = false;
            return {};
        }
        return error_response(id, INVALID_REQUEST, "Invalid Request: missing method");
    }
    if (!req.contains("jsonrpc") || req["jsonrpc"] != "2.0" || !req["method"].is_string() || (has_id && !valid_id(req["id"])))
        return error_response(id, INVALID_REQUEST, "Invalid Request");

    const std::string method = req["method"].get<std::string>();
    const json        params = req.contains("params") && !req["params"].is_null() ? req["params"] : json::object();

    if (!has_id) {
        has_response = false;
        if (method == "notifications/cancelled" && params.is_object() && params.contains("requestId")) {
            std::lock_guard<std::mutex> lock(m_cancel_mutex);
            auto it = m_inflight.find(inflight_key(params["requestId"]));
            if (it != m_inflight.end())
                *it->second = true;
        }
        return {};
    }

    // Forgets the cancel flag of a tools/call request however it ends.
    struct InflightGuard
    {
        Server     &server;
        std::string key;
        ~InflightGuard()
        {
            if (key.empty())
                return;
            std::lock_guard<std::mutex> lock(server.m_cancel_mutex);
            server.m_inflight.erase(key);
        }
    } guard{*this, method == "tools/call" ? inflight_key(id) : std::string()};

    try {
        if (!params.is_object())
            throw RpcError(INVALID_PARAMS, "Invalid params: expected an object");

        json result;
        if (method == "initialize")
            result = on_initialize(params);
        else if (method == "ping" || method == "logging/setLevel")
            result = json::object();
        else if (method == "tools/list")
            result = on_tools_list(params);
        else if (method == "tools/call")
            result = on_tools_call(id, params, sink);
        else if (method == "resources/list")
            result = {{"resources", json::array()}};
        else if (method == "resources/templates/list")
            result = {{"resourceTemplates", json::array()}};
        else if (method == "prompts/list")
            result = {{"prompts", json::array()}};
        else
            throw RpcError(METHOD_NOT_FOUND, "Method not found: " + method);
        return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
    } catch (const RpcError &e) {
        return error_response(id, e.code, e.what());
    } catch (const std::exception &e) {
        return error_response(id, INTERNAL_ERROR, std::string("Internal error: ") + e.what());
    } catch (...) {
        return error_response(id, INTERNAL_ERROR, "Internal error");
    }
}

json Server::on_initialize(const json &params)
{
    std::string version = MCP_PROTOCOL_VERSION;
    auto        it      = params.find("protocolVersion");
    if (it != params.end() && it->is_string()) {
        const std::string requested = it->get<std::string>();
        const auto       &supported = supported_protocol_versions();
        if (std::find(supported.begin(), supported.end(), requested) != supported.end())
            version = requested;
    }
    json result{{"protocolVersion", version},
                {"capabilities", {{"tools", {{"listChanged", false}}}}},
                {"serverInfo", {{"name", m_name}, {"version", m_version}}}};
    if (!m_instructions.empty())
        result["instructions"] = m_instructions;
    return result;
}

json Server::on_tools_list(const json & /* params */)
{
    json tools = json::array();
    for (const Tool &tool : m_tools) {
        json schema = tool.input_schema.is_object() ? tool.input_schema : schema_object();
        tools.push_back({{"name", tool.name},
                         {"title", tool.title},
                         {"description", tool.description},
                         {"inputSchema", std::move(schema)},
                         {"annotations",
                          {{"readOnlyHint", tool.annotations.read_only},
                           {"destructiveHint", tool.annotations.destructive},
                           {"idempotentHint", tool.annotations.idempotent},
                           {"openWorldHint", tool.annotations.open_world}}}});
    }
    return {{"tools", std::move(tools)}};
}

json Server::on_tools_call(const json &id, const json &params, const NotificationSink &sink)
{
    auto name_it = params.find("name");
    if (name_it == params.end() || !name_it->is_string())
        throw RpcError(INVALID_PARAMS, "Invalid params: missing tool name");
    const std::string name    = name_it->get<std::string>();
    auto              tool_it = m_tool_index.find(name);
    if (tool_it == m_tool_index.end())
        throw RpcError(INVALID_PARAMS, "Unknown tool: " + name);
    const Tool &tool = m_tools[tool_it->second];

    json args    = json::object();
    auto args_it = params.find("arguments");
    if (args_it != params.end() && !args_it->is_null()) {
        if (!args_it->is_object())
            throw RpcError(INVALID_PARAMS, "Invalid params: arguments must be an object");
        args = *args_it;
    }

    std::shared_ptr<std::atomic<bool>> cancelled;
    {
        std::lock_guard<std::mutex> lock(m_cancel_mutex);
        auto &flag = m_inflight[inflight_key(id)];
        if (!flag)
            flag = std::make_shared<std::atomic<bool>>(false);
        cancelled = flag;
    }

    auto progress = std::make_shared<ProgressState>();
    auto meta     = params.find("_meta");
    if (meta != params.end() && meta->is_object()) {
        auto token = meta->find("progressToken");
        if (token != meta->end() && (token->is_string() || token->is_number())) {
            progress->token = *token;
            progress->sink  = sink;
        }
    }

    ToolContext ctx;
    ctx.report_progress = [progress](double value, const std::string &message) { progress->report(value, message); };
    ctx.is_cancelled    = [this, cancelled, external = t_cancel]() {
        return *cancelled || m_shutdown || (external != nullptr && *external);
    };

    json        value;
    std::string error;
    bool        failed = false;
    try {
        if (!tool.handler)
            throw ToolError("Tool has no handler: " + name);
        value = tool.handler(args, ctx);
    } catch (const ToolError &e) {
        failed = true;
        error  = e.what();
    } catch (const std::exception &e) {
        failed = true;
        error  = std::string("Internal error: ") + e.what();
    } catch (...) {
        failed = true;
        error  = "Internal error: unknown exception";
    }
    // No progress may be sent once the response is on its way.
    progress->close();

    if (failed)
        return {{"content", json::array({{{"type", "text"}, {"text", error}}})}, {"isError", true}};

    json extra = json::array();
    if (value.is_null())
        value = json::object();
    else if (!value.is_object())
        value = json{{"result", std::move(value)}};
    auto blocks = value.find("_mcp_content");
    if (blocks != value.end()) {
        if (blocks->is_array())
            extra = std::move(*blocks);
        value.erase("_mcp_content");
    }

    json content = json::array({{{"type", "text"}, {"text", dump_json(value, 2)}}});
    for (json &block : extra)
        content.emplace_back(std::move(block));
    return {{"content", std::move(content)}, {"structuredContent", std::move(value)}, {"isError", false}};
}

// ---- JSON Schema helpers ----------------------------------------------------

json schema_object(std::initializer_list<std::pair<std::string, json>> properties, std::initializer_list<std::string> required)
{
    json props = json::object();
    for (const auto &property : properties)
        props[property.first] = property.second;
    json schema{{"type", "object"}, {"properties", std::move(props)}};
    if (required.size() > 0)
        schema["required"] = std::vector<std::string>(required);
    return schema;
}

static json prop_typed(const char *type, const std::string &description)
{
    return {{"type", type}, {"description", description}};
}

json prop_string(const std::string &description) { return prop_typed("string", description); }
json prop_integer(const std::string &description) { return prop_typed("integer", description); }
json prop_number(const std::string &description) { return prop_typed("number", description); }
json prop_boolean(const std::string &description) { return prop_typed("boolean", description); }
json prop_object(const std::string &description) { return prop_typed("object", description); }

json prop_enum(const std::string &description, std::initializer_list<std::string> values)
{
    json schema    = prop_typed("string", description);
    schema["enum"] = std::vector<std::string>(values);
    return schema;
}

json prop_array(const std::string &description, json items)
{
    json schema     = prop_typed("array", description);
    schema["items"] = std::move(items);
    return schema;
}

// ---- Argument helpers -------------------------------------------------------

namespace {

const json *find_arg(const json &args, const char *key)
{
    if (!args.is_object())
        return nullptr;
    auto it = args.find(key);
    return it == args.end() || it->is_null() ? nullptr : &*it;
}

const json &require_arg(const json &args, const char *key)
{
    const json *value = find_arg(args, key);
    if (value == nullptr)
        throw ToolError(std::string("Missing required argument '") + key + "'");
    return *value;
}

[[noreturn]] void bad_arg(const char *key, const char *expected)
{
    throw ToolError(std::string("Argument '") + key + "' must be " + expected);
}

// Independent of the C locale, which the GUI sets to the user's language.
bool parse_double(const std::string &text, double &out)
{
    std::istringstream stream(text);
    stream.imbue(std::locale::classic());
    stream >> out;
    if (stream.fail())
        return false;
    // std::ws sets failbit on some libraries when already at the end.
    if (!stream.eof())
        stream >> std::ws;
    return stream.eof();
}

std::string to_string_arg(const json &value, const char *key)
{
    if (value.is_string())
        return value.get<std::string>();
    if (value.is_number() || value.is_boolean())
        return dump_json(value);
    bad_arg(key, "a string");
}

double to_double_arg(const json &value, const char *key)
{
    double out = 0.;
    if (value.is_number())
        out = value.get<double>();
    else if (!value.is_string() || !parse_double(value.get<std::string>(), out))
        bad_arg(key, "a number");
    if (!std::isfinite(out))
        bad_arg(key, "a finite number");
    return out;
}

int to_int_arg(const json &value, const char *key)
{
    if (!value.is_number() && !value.is_string())
        bad_arg(key, "an integer");
    const double number = to_double_arg(value, key);
    if (number != std::floor(number) || number < INT_MIN || number > INT_MAX)
        bad_arg(key, "an integer");
    return static_cast<int>(number);
}

} // namespace

std::string arg_string(const json &args, const char *key) { return to_string_arg(require_arg(args, key), key); }

std::string arg_string(const json &args, const char *key, const std::string &def)
{
    const json *value = find_arg(args, key);
    return value ? to_string_arg(*value, key) : def;
}

int arg_int(const json &args, const char *key) { return to_int_arg(require_arg(args, key), key); }

int arg_int(const json &args, const char *key, int def)
{
    const json *value = find_arg(args, key);
    return value ? to_int_arg(*value, key) : def;
}

double arg_double(const json &args, const char *key) { return to_double_arg(require_arg(args, key), key); }

double arg_double(const json &args, const char *key, double def)
{
    const json *value = find_arg(args, key);
    return value ? to_double_arg(*value, key) : def;
}

bool arg_bool(const json &args, const char *key, bool def)
{
    const json *value = find_arg(args, key);
    if (value == nullptr)
        return def;
    if (value->is_boolean())
        return value->get<bool>();
    if (value->is_number_integer()) {
        if (*value == 0)
            return false;
        if (*value == 1)
            return true;
    }
    if (value->is_string()) {
        std::string text = value->get<std::string>();
        for (char &c : text)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (text == "true")
            return true;
        if (text == "false")
            return false;
    }
    bad_arg(key, "a boolean");
}

bool arg_has(const json &args, const char *key) { return find_arg(args, key) != nullptr; }

std::string base64_encode(const std::string &bytes)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string       out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const size_t remain = (std::min)(bytes.size() - i, size_t(3));
        unsigned     triple = 0;
        for (size_t k = 0; k < 3; ++k)
            triple = (triple << 8) | (k < remain ? static_cast<unsigned char>(bytes[i + k]) : 0u);
        out.push_back(alphabet[(triple >> 18) & 0x3F]);
        out.push_back(alphabet[(triple >> 12) & 0x3F]);
        out.push_back(remain > 1 ? alphabet[(triple >> 6) & 0x3F] : '=');
        out.push_back(remain > 2 ? alphabet[triple & 0x3F] : '=');
    }
    return out;
}

} // namespace MCP
} // namespace Slic3r
