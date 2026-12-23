// Standalone self test of the MCP protocol core and transports.
//
//   mcp_selftest                       in process checks
//   mcp_selftest --stdio               serve the test tools over stdin/stdout
//   mcp_selftest --http <port> [token] serve over HTTP until stdin closes
//
// test_mcp_protocol.py drives the last two modes.

#include "slic3r/MCP/McpServer.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <thread>

using namespace Slic3r::MCP;

static void register_tools(Server &server)
{
    server.add_tool({"echo", "Echo", "Returns its arguments.",
                     schema_object({{"text", prop_string("Text to echo")}}, {"text"}), {true, false, true, false},
                     [](const json &args, ToolContext &) { return json{{"text", arg_string(args, "text")}, {"args", args}}; }});

    server.add_tool({"slow", "Slow", "Sleeps in steps, reporting progress; honours cancellation.",
                     schema_object({{"steps", prop_integer("Number of steps")}, {"step_ms", prop_integer("Step duration")}}), {},
                     [](const json &args, ToolContext &ctx) {
                         const int steps   = arg_int(args, "steps", 5);
                         const int step_ms = arg_int(args, "step_ms", 100);
                         for (int i = 0; i < steps; ++i) {
                             if (ctx.is_cancelled())
                                 throw ToolError("Cancelled");
                             ctx.report_progress(100. * (i + 1) / steps, "step " + std::to_string(i + 1));
                             std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
                         }
                         return json{{"steps", steps}};
                     }});

    server.add_tool({"fail", "Fail", "Always fails.", schema_object(), {false, true, false, true},
                     [](const json &args, ToolContext &) -> json {
                         if (arg_bool(args, "internal", false))
                             throw std::runtime_error("boom");
                         throw ToolError("This tool always fails");
                     }});

    server.add_tool({"image", "Image", "Returns an image content block and invalid UTF-8.", schema_object(), {true},
                     [](const json &, ToolContext &) {
                         return json{{"name", "bad \xff utf8"},
                                     {"_mcp_content",
                                      json::array({{{"type", "image"}, {"data", base64_encode("png")}, {"mimeType", "image/png"}}})}};
                     }});
}

static int g_checks   = 0;
static int g_failures = 0;

static void check(bool ok, const char *what, int line)
{
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL line %d: %s\n", line, what);
    }
}

#define CHECK(cond) check((cond), #cond, __LINE__)
#define CHECK_TOOL_ERROR(expr, text)                                          \
    do {                                                                      \
        try {                                                                 \
            (void) (expr);                                                    \
            check(false, "expected ToolError: " #expr, __LINE__);             \
        } catch (const ToolError &e) {                                        \
            check(std::string(e.what()) == (text), e.what(), __LINE__);       \
        }                                                                     \
    } while (false)

static json call(Server &server, const std::string &text, const NotificationSink &sink = {})
{
    const std::string out = server.handle_raw(text, sink);
    return out.empty() ? json() : json::parse(out);
}

static json rpc(Server &server, const std::string &method, const json &params = json::object(), const NotificationSink &sink = {})
{
    return call(server, json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", method}, {"params", params}}.dump(), sink);
}

static int error_code(const json &response)
{
    return response.is_object() && response.contains("error") ? response["error"]["code"].get<int>() : 0;
}

static void run_protocol_tests(Server &server)
{
    // Lifecycle
    for (const std::string &version : Server::supported_protocol_versions())
        CHECK(rpc(server, "initialize", {{"protocolVersion", version}})["result"]["protocolVersion"] == version);
    json init = rpc(server, "initialize", {{"protocolVersion", "1999-01-01"}})["result"];
    CHECK(init["protocolVersion"] == MCP_PROTOCOL_VERSION);
    CHECK(init["capabilities"]["tools"]["listChanged"] == false);
    CHECK(init["serverInfo"]["name"] == "selftest");
    CHECK(init["instructions"] == "Test server.");
    CHECK(server.handle_raw(R"({"jsonrpc":"2.0","method":"notifications/initialized"})").empty());
    CHECK(rpc(server, "ping")["result"] == json::object());
    CHECK(rpc(server, "logging/setLevel", {{"level", "info"}})["result"] == json::object());
    CHECK(rpc(server, "resources/list")["result"]["resources"] == json::array());
    CHECK(rpc(server, "resources/templates/list")["result"]["resourceTemplates"] == json::array());
    CHECK(rpc(server, "prompts/list")["result"]["prompts"] == json::array());

    // Tools
    json tools = rpc(server, "tools/list")["result"]["tools"];
    CHECK(tools.size() == 4);
    CHECK(tools[0]["name"] == "echo" && tools[0]["title"] == "Echo" && !tools[0]["description"].get<std::string>().empty());
    CHECK(tools[0]["inputSchema"]["type"] == "object" && tools[0]["inputSchema"]["required"] == json::array({"text"}));
    CHECK(tools[0]["annotations"]["readOnlyHint"] == true && tools[0]["annotations"]["idempotentHint"] == true);
    CHECK(tools[2]["annotations"]["destructiveHint"] == true && tools[2]["annotations"]["openWorldHint"] == true);

    json echo = rpc(server, "tools/call", {{"name", "echo"}, {"arguments", {{"text", "hi"}}}})["result"];
    CHECK(echo["isError"] == false && echo["structuredContent"]["text"] == "hi");
    CHECK(json::parse(echo["content"][0]["text"].get<std::string>()) == echo["structuredContent"]);
    json missing = rpc(server, "tools/call", {{"name", "echo"}})["result"];
    CHECK(missing["isError"] == true && missing["content"][0]["text"] == "Missing required argument 'text'");
    json failed = rpc(server, "tools/call", {{"name", "fail"}})["result"];
    CHECK(failed["isError"] == true && failed["content"][0]["text"] == "This tool always fails");
    json internal = rpc(server, "tools/call", {{"name", "fail"}, {"arguments", {{"internal", true}}}})["result"];
    CHECK(internal["isError"] == true && internal["content"][0]["text"] == "Internal error: boom");
    json image = rpc(server, "tools/call", {{"name", "image"}})["result"];
    CHECK(image["content"].size() == 2 && image["content"][1]["type"] == "image" && image["content"][1]["data"] == "cG5n");
    CHECK(!image["structuredContent"].contains("_mcp_content"));

    // Progress
    std::vector<json> notes;
    auto              sink = [&notes](const json &n) { notes.push_back(n); };
    rpc(server, "tools/call", {{"name", "slow"}, {"arguments", {{"steps", 3}, {"step_ms", 1}}}, {"_meta", {{"progressToken", "p"}}}},
        sink);
    CHECK(notes.size() == 3 && notes.back()["method"] == "notifications/progress");
    CHECK(notes.size() == 3 && notes.back()["params"]["progressToken"] == "p" && notes.back()["params"]["progress"] == 100.0);
    notes.clear();
    rpc(server, "tools/call", {{"name", "slow"}, {"arguments", {{"steps", 2}, {"step_ms", 1}}}}, sink);
    CHECK(notes.empty());

    // Cancellation, including a cancel that arrives before the call starts.
    const std::string slow_call =
        R"({"jsonrpc":"2.0","id":"c","method":"tools/call","params":{"name":"slow","arguments":{"steps":200,"step_ms":10}}})";
    const std::string cancel = R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":"c"}})";
    server.track_request(json::parse(slow_call));
    CHECK(server.handle_raw(cancel).empty());
    CHECK(call(server, slow_call)["result"]["content"][0]["text"] == "Cancelled");
    {
        json        result;
        std::thread worker([&]() {
            RequestScope scope("a");
            result = call(server, slow_call);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        {
            // Another session must not be able to cancel it.
            RequestScope scope("b");
            server.handle_raw(cancel);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const auto start = std::chrono::steady_clock::now();
        {
            RequestScope scope("a");
            server.handle_raw(cancel);
        }
        worker.join();
        CHECK(result["result"]["isError"] == true);
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
    }

    // Errors
    CHECK(error_code(call(server, "{nonsense")) == -32700);
    CHECK(error_code(call(server, std::string(100000, '['))) == -32700);
    CHECK(error_code(call(server, "42")) == -32600);
    CHECK(error_code(call(server, "[]")) == -32600);
    CHECK(error_code(call(server, R"({"id":1,"method":"ping"})")) == -32600);
    CHECK(error_code(call(server, R"({"jsonrpc":"2.0","id":{},"method":"ping"})")) == -32600);
    CHECK(error_code(call(server, R"({"jsonrpc":"2.0","id":1,"method":5})")) == -32600);
    CHECK(error_code(call(server, R"({"jsonrpc":"2.0","id":1})")) == -32600);
    CHECK(error_code(rpc(server, "no/such/method")) == -32601);
    CHECK(error_code(rpc(server, "tools/call", {{"name", "nope"}})) == -32602);
    CHECK(error_code(rpc(server, "tools/call", {{"name", "echo"}, {"arguments", 3}})) == -32602);
    CHECK(error_code(rpc(server, "tools/call")) == -32602);
    CHECK(error_code(call(server, R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":[1]})")) == -32602);
    // -32603 guards against exceptions inside the server itself (e.g. out of
    // memory), there is no input that provokes it.

    // Notifications, responses and batches
    CHECK(server.handle_raw(R"({"jsonrpc":"2.0","method":"no/such/notification"})").empty());
    CHECK(server.handle_raw(R"({"jsonrpc":"2.0","id":5,"result":{}})").empty());
    CHECK(server.handle_raw(R"([{"jsonrpc":"2.0","method":"notifications/initialized"}])").empty());
    json batch = call(server, R"([{"jsonrpc":"2.0","id":1,"method":"ping"},)"
                              R"({"jsonrpc":"2.0","method":"notifications/initialized"},7,)"
                              R"({"jsonrpc":"2.0","id":2,"method":"ping"}])");
    CHECK(batch.is_array() && batch.size() == 3 && batch[0]["id"] == 1 && error_code(batch[1]) == -32600 && batch[2]["id"] == 2);
}

static void run_helper_tests()
{
    const json args{{"s", "x"}, {"i", "12"}, {"f", 3.0}, {"d", "1.5 "}, {"b", "true"}, {"n", nullptr}, {"bad", "1x"}, {"h", 1.5}};
    CHECK(arg_string(args, "s") == "x" && arg_string(args, "zz", "def") == "def");
    CHECK(arg_int(args, "i") == 12 && arg_int(args, "f") == 3 && arg_int(args, "n", 7) == 7);
    CHECK(arg_double(args, "d") == 1.5 && arg_double(args, "zz", 2.5) == 2.5);
    CHECK(arg_bool(args, "b", false) && arg_bool(args, "zz", true));
    CHECK(arg_has(args, "s") && !arg_has(args, "n") && !arg_has(args, "zz"));
    CHECK_TOOL_ERROR(arg_string(args, "path"), "Missing required argument 'path'");
    CHECK_TOOL_ERROR(arg_int(args, "bad"), "Argument 'bad' must be a number");
    CHECK_TOOL_ERROR(arg_int(args, "h"), "Argument 'h' must be an integer");
    CHECK_TOOL_ERROR(arg_bool(args, "s", false), "Argument 's' must be a boolean");
    CHECK(base64_encode("") == "" && base64_encode("f") == "Zg==" && base64_encode("fo") == "Zm8=" && base64_encode("foobar") == "Zm9vYmFy");
    CHECK(prop_enum("e", {"a", "b"})["enum"].size() == 2 && prop_array("a", prop_number("n"))["items"]["type"] == "number");
    CHECK(prop_boolean("b")["type"] == "boolean" && prop_object("o")["type"] == "object");
}

static void run_transport_tests(Server &server)
{
    HttpOptions options;
    options.port = 0;
    HttpTransport first(server, options);
    std::string   error;
    CHECK(first.start(&error));
    CHECK(first.is_running() && first.port() != 0);
    options.port = first.port();
    HttpTransport second(server, options);
    CHECK(!second.start(&error) && !error.empty() && !second.is_running());
    first.stop();
    CHECK(!first.is_running());
    CHECK(second.start(&error));
    second.stop();
    second.stop();
}

int main(int argc, char **argv)
{
    Server server("selftest", "1.0", "Test server.");
    register_tools(server);
    const std::string mode = argc > 1 ? argv[1] : "";

    if (mode == "--stdio")
        return run_stdio(server, 0, 1);

    if (mode == "--http") {
        HttpOptions options;
        options.port = argc > 2 ? static_cast<unsigned>(std::atoi(argv[2])) : 0;
        if (argc > 3)
            options.token = argv[3];
        HttpTransport http(server, options);
        std::string   error;
        if (!http.start(&error)) {
            std::cerr << error << std::endl;
            return 1;
        }
        std::cout << "listening " << http.port() << std::endl;
        while (std::cin.get() != std::char_traits<char>::eof()) {}
        http.stop();
        std::cout << "stopped" << std::endl;
        return 0;
    }

    run_helper_tests();
    run_protocol_tests(server);
    run_transport_tests(server);
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
