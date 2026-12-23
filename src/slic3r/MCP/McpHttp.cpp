// MCP Streamable HTTP transport on top of Boost.Beast.
//
// One thread accepts connections, every connection gets its own thread and its
// own io_context. All socket operations are asynchronous and run by the thread
// that waits for them, so that stop() only has to stop the io_contexts, which
// is thread safe and portable (unlike closing a socket under a blocking read).

#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include "McpServer.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <random>
#include <set>
#include <system_error>
#include <thread>
#include <utility>

namespace Slic3r {
namespace MCP {

namespace {

namespace net   = boost::asio;
namespace beast = boost::beast;
namespace http  = beast::http;
using tcp       = net::ip::tcp;

constexpr std::uint64_t MAX_BODY_SIZE   = 64 * 1024 * 1024;
constexpr size_t        MAX_CONNECTIONS = 128;
constexpr auto          IDLE_TIMEOUT    = std::chrono::minutes(5);
constexpr auto          WRITE_TIMEOUT   = std::chrono::seconds(30);
constexpr auto          DRAIN_TIMEOUT   = std::chrono::seconds(2);

struct Connection
{
    // Buffers are declared first: they must outlive pending operations, which
    // are only discarded when the io_context is destroyed.
    beast::flat_buffer                                     buffer;
    std::optional<http::request_parser<http::string_body>> parser;
    http::response<http::string_body>                      response;
    char                                                   drain[4096];
    net::io_context                                        ioc{1};
    beast::tcp_stream                                      stream{ioc};
};

// Shared by the transport object and its threads.
struct State
{
    State(Server &server, HttpOptions options) : server(server), options(std::move(options)) {}

    Server           &server;
    const HttpOptions options;
    std::atomic<bool> stopping{false};

    std::mutex                            mutex;
    std::condition_variable               finished;
    std::set<std::shared_ptr<Connection>> connections;

    net::io_context accept_ioc{1};
    tcp::acceptor   acceptor{accept_ioc};
};

// The State served by the current thread, when it is a connection thread.
thread_local const State *t_connection_state = nullptr;

// Runs one asynchronous operation of the connection to completion. Returns
// false when it failed or the transport is stopping.
template<class Start> bool run_operation(State &state, Connection &conn, Start start, beast::error_code *error = nullptr)
{
    beast::error_code ec = net::error::operation_aborted;
    conn.ioc.restart();
    // Checked after restart(), which would otherwise undo a concurrent stop().
    if (!state.stopping) {
        start([&ec](beast::error_code result, auto &&...) { ec = result; });
        conn.ioc.run();
    }
    if (error)
        *error = ec;
    return !ec;
}

std::string to_lower(std::string text)
{
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

template<class View> std::string to_string(const View &view) { return std::string(view.data(), view.size()); }

std::string header_value(const http::request<http::string_body> &request, const char *name)
{
    auto it = request.find(name);
    return it == request.end() ? std::string() : to_string(it->value());
}

// Only pages served from this machine may talk to us from a browser. This
// stops other web sites, including DNS rebinding attacks.
bool is_local_origin(const std::string &origin)
{
    const std::string value = to_lower(origin);
    size_t            pos;
    if (value.rfind("http://", 0) == 0)
        pos = 7;
    else if (value.rfind("https://", 0) == 0)
        pos = 8;
    else
        return false;

    const std::string authority = value.substr(pos);
    for (const char *host : {"localhost", "127.0.0.1", "[::1]"}) {
        const std::string name(host);
        if (authority.rfind(name, 0) != 0)
            continue;
        const std::string rest = authority.substr(name.size());
        if (rest.empty())
            return true;
        return rest.size() > 1 && rest[0] == ':' &&
               std::all_of(rest.begin() + 1, rest.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    }
    return false;
}

// The running time depends on the length of the expected value only.
bool constant_time_equals(const std::string &expected, const std::string &given)
{
    volatile unsigned char diff = expected.size() == given.size() ? 0 : 1;
    for (size_t i = 0; i < expected.size(); ++i)
        diff = static_cast<unsigned char>(diff | (expected[i] ^ (i < given.size() ? given[i] : 0)));
    return diff == 0;
}

bool is_authorized(const std::string &header, const std::string &token)
{
    if (header.size() < 7 || to_lower(header.substr(0, 7)) != "bearer ")
        return false;
    const size_t begin = header.find_first_not_of(' ', 7);
    return begin != std::string::npos && constant_time_equals(token, header.substr(begin));
}

std::string random_session_id()
{
    static const char  digits[] = "0123456789abcdef";
    std::random_device device;
    std::string        out;
    for (int i = 0; i < 32; ++i)
        out.push_back(digits[device() & 0xF]);
    return out;
}

// True for messages that warrant an event stream: a tool call asking for progress.
bool wants_progress(const json &message)
{
    auto has_token = [](const json &item) {
        if (!item.is_object() || !item.contains("id") || !item.contains("method") || item["method"] != "tools/call")
            return false;
        auto params = item.find("params");
        if (params == item.end() || !params->is_object())
            return false;
        auto meta = params->find("_meta");
        return meta != params->end() && meta->is_object() && meta->contains("progressToken");
    };
    return message.is_array() ? std::any_of(message.begin(), message.end(), has_token) : has_token(message);
}

bool is_initialize(const json &message) { return message.is_object() && message.contains("method") && message["method"] == "initialize"; }

std::string dump_json(const json &value) { return value.dump(-1, ' ', false, json::error_handler_t::replace); }

json error_message(int code, const std::string &text)
{
    return {{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", code}, {"message", text}}}};
}

// Sends a complete response. Returns whether the connection can be reused.
bool send_response(State &state, Connection &conn, http::response<http::string_body> response)
{
    conn.response = std::move(response);
    conn.response.set(http::field::server, state.server.name());
    if (conn.response.result() != http::status::no_content)
        conn.response.prepare_payload();
    conn.stream.expires_after(WRITE_TIMEOUT);
    const bool keep_alive = conn.response.keep_alive();
    return run_operation(state, conn, [&conn](auto done) { http::async_write(conn.stream, conn.response, done); }) && keep_alive;
}

// Closes a connection whose request was not read completely. Draining first
// avoids a TCP reset that could make the client lose the error response.
void drain_and_close(State &state, Connection &conn)
{
    beast::error_code ec;
    conn.stream.socket().shutdown(tcp::socket::shutdown_send, ec);
    conn.stream.expires_after(DRAIN_TIMEOUT);
    size_t total = 0;
    while (total < 1024 * 1024) {
        size_t bytes = 0;
        if (!run_operation(state, conn, [&conn, &bytes](auto done) {
                conn.stream.async_read_some(net::buffer(conn.drain), [&bytes, done](beast::error_code error, size_t n) mutable {
                    bytes = n;
                    done(error);
                });
            }))
            break;
        total += bytes;
    }
}

// Response of one POST sent as a text/event-stream with chunked encoding.
class EventStream
{
public:
    EventStream(State &state, Connection &conn) : m_state(state), m_conn(conn) {}

    bool open(unsigned version, bool keep_alive)
    {
        http::response<http::empty_body> header{http::status::ok, version};
        header.set(http::field::server, m_state.server.name());
        header.set(http::field::content_type, "text/event-stream");
        header.set(http::field::cache_control, "no-cache");
        header.keep_alive(keep_alive);
        header.chunked(true);
        http::response_serializer<http::empty_body> serializer{header};
        m_conn.stream.expires_after(WRITE_TIMEOUT);
        m_good = run_operation(m_state, m_conn,
                               [this, &serializer](auto done) { http::async_write_header(m_conn.stream, serializer, done); });
        return m_good;
    }

    // Progress may be reported from any thread, hence the lock. The connection
    // thread is inside the tool call meanwhile and does not use the socket.
    void send(const json &message)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_good)
            return;
        const std::string event = "event: message\ndata: " + dump_json(message) + "\n\n";
        m_conn.stream.expires_after(WRITE_TIMEOUT);
        m_good = run_operation(m_state, m_conn, [this, &event](auto done) {
            net::async_write(m_conn.stream, http::make_chunk(net::buffer(event)), done);
        });
    }

    bool close()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_good)
            return false;
        m_conn.stream.expires_after(WRITE_TIMEOUT);
        return run_operation(m_state, m_conn,
                             [this](auto done) { net::async_write(m_conn.stream, http::make_chunk_last(), done); });
    }

private:
    State      &m_state;
    Connection &m_conn;
    std::mutex  m_mutex;
    bool        m_good = false;
};

// Reads and answers one request. Returns whether to wait for another one.
bool serve_request(State &state, Connection &conn)
{
    conn.parser.emplace();
    conn.parser->body_limit(MAX_BODY_SIZE);
    conn.stream.expires_after(IDLE_TIMEOUT);

    beast::error_code ec;
    auto make = [&conn](http::status status) {
        const auto                       &request = conn.parser->get();
        http::response<http::string_body> response{status, request.version() == 10 ? 10u : 11u};
        response.keep_alive(request.keep_alive());
        return response;
    };
    // Refuses a request and closes the connection.
    auto reject = [&](http::response<http::string_body> response, const char *text) {
        response.keep_alive(false);
        response.set(http::field::content_type, "text/plain");
        response.body() = text;
        send_response(state, conn, std::move(response));
        drain_and_close(state, conn);
        return false;
    };
    auto read_failed = [&]() {
        if (ec == http::error::body_limit)
            return reject(make(http::status::payload_too_large), "Request body too large\n");
        if (ec.category() == http::make_error_code(http::error::bad_method).category() && ec != http::error::end_of_stream &&
            ec != http::error::partial_message)
            return reject(make(http::status::bad_request), "Bad request\n");
        return false;
    };

    if (!run_operation(
            state, conn, [&conn](auto done) { http::async_read_header(conn.stream, conn.buffer, *conn.parser, done); }, &ec))
        return read_failed();

    // Security checks come before the body is read.
    {
        const auto &request = conn.parser->get();
        for (const auto &field : request)
            if (field.name() == http::field::origin && !is_local_origin(to_string(field.value())))
                return reject(make(http::status::forbidden), "Forbidden origin\n");
        // CORS preflight requests never carry credentials.
        if (request.method() != http::verb::options && !state.options.token.empty() &&
            !is_authorized(header_value(request, "Authorization"), state.options.token)) {
            auto response = make(http::status::unauthorized);
            response.set(http::field::www_authenticate, "Bearer");
            return reject(std::move(response), "Unauthorized\n");
        }
        if (to_lower(header_value(request, "Expect")) == "100-continue" && !conn.parser->is_done()) {
            conn.response = make(http::status::continue_);
            if (!run_operation(state, conn, [&conn](auto done) { http::async_write(conn.stream, conn.response, done); }))
                return false;
        }
    }

    if (!conn.parser->is_done() &&
        !run_operation(
            state, conn, [&conn](auto done) { http::async_read(conn.stream, conn.buffer, *conn.parser, done); }, &ec))
        return read_failed();

    const auto &request = conn.parser->get();

    std::string path = to_string(request.target());
    path             = path.substr(0, path.find('?'));
    if (path != state.options.endpoint && path != state.options.endpoint + "/")
        return send_response(state, conn, make(http::status::not_found));

    if (request.method() == http::verb::options) {
        auto response = make(http::status::no_content);
        response.set(http::field::allow, "POST, DELETE, OPTIONS");
        return send_response(state, conn, std::move(response));
    }
    // There are no server side sessions to terminate.
    if (request.method() == http::verb::delete_)
        return send_response(state, conn, make(http::status::ok));
    if (request.method() != http::verb::post) {
        auto response = make(http::status::method_not_allowed);
        response.set(http::field::allow, "POST");
        return send_response(state, conn, std::move(response));
    }

    auto send_json = [&](http::status status, const json &body, const std::string &session_id) {
        auto response = make(status);
        response.set(http::field::content_type, "application/json");
        if (!session_id.empty())
            response.set("Mcp-Session-Id", session_id);
        response.body() = dump_json(body);
        return send_response(state, conn, std::move(response));
    };

    json message;
    if (!parse_message(request.body(), message))
        return send_json(http::status::bad_request, error_message(-32700, "Parse error"), {});

    const std::string protocol = header_value(request, "MCP-Protocol-Version");
    const auto       &versions = Server::supported_protocol_versions();
    if (!protocol.empty() && !is_initialize(message) && std::find(versions.begin(), versions.end(), protocol) == versions.end())
        return send_json(http::status::bad_request, error_message(-32600, "Unsupported MCP-Protocol-Version: " + protocol), {});

    // Stateless: the session id only tells the request ids of clients apart.
    RequestScope scope(header_value(request, "Mcp-Session-Id"), &state.stopping);

    if (request.version() >= 11 && to_lower(header_value(request, "Accept")).find("text/event-stream") != std::string::npos &&
        wants_progress(message)) {
        const bool  keep_alive = request.keep_alive();
        EventStream events(state, conn);
        if (!events.open(11, keep_alive))
            return false;
        std::optional<json> response = state.server.handle_message(message, [&events](const json &n) { events.send(n); });
        if (response)
            events.send(*response);
        return events.close() && keep_alive;
    }

    std::optional<json> response = state.server.handle_message(message);
    if (!response)
        return send_response(state, conn, make(http::status::accepted));
    const bool initialized = is_initialize(message) && response->contains("result");
    return send_json(http::status::ok, *response, initialized ? random_session_id() : std::string());
}

void serve_connection(const std::shared_ptr<State> &state, std::shared_ptr<Connection> conn)
{
    t_connection_state = state.get();
    try {
        while (!state->stopping && serve_request(*state, *conn)) {}
    } catch (...) {
        // Drop the connection, the server stays up.
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    state->connections.erase(conn);
    conn.reset();
    state->finished.notify_all();
}

void accept_next(const std::shared_ptr<State> &state)
{
    auto conn = std::make_shared<Connection>();
    state->acceptor.async_accept(conn->stream.socket(), [state, conn](beast::error_code ec) {
        if (state->stopping)
            return;
        if (!ec) {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->connections.size() < MAX_CONNECTIONS) {
                state->connections.insert(conn);
                try {
                    std::thread(serve_connection, state, conn).detach();
                } catch (const std::system_error &) {
                    state->connections.erase(conn);
                }
            }
        } else {
            // E.g. out of file descriptors: do not spin.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        accept_next(state);
    });
}

} // namespace

struct HttpTransport::Impl
{
    Impl(Server &server, HttpOptions options) : server(server), options(std::move(options)) {}

    Server                &server;
    const HttpOptions      options;
    std::shared_ptr<State> state;
    std::thread            acceptor_thread;
    unsigned               port = 0;
};

HttpTransport::HttpTransport(Server &server, HttpOptions options) : m_impl(new Impl(server, std::move(options))) {}

HttpTransport::~HttpTransport() { stop(); }

bool HttpTransport::start(std::string *error)
{
    if (m_impl->state)
        return true;

    auto fail = [error](const std::string &message) {
        if (error)
            *error = message;
        return false;
    };

    try {
        auto              state = std::make_shared<State>(m_impl->server, m_impl->options);
        beast::error_code ec;
        const std::string host    = m_impl->options.bind_address == "localhost" ? "127.0.0.1" : m_impl->options.bind_address;
        const auto        address = net::ip::make_address(host, ec);
        if (ec)
            return fail("Invalid bind address '" + host + "': " + ec.message());
        if (m_impl->options.port > 65535)
            return fail("Invalid port " + std::to_string(m_impl->options.port));
        const tcp::endpoint endpoint(address, static_cast<unsigned short>(m_impl->options.port));

        state->acceptor.open(endpoint.protocol(), ec);
#ifndef _WIN32
        // Allows a quick restart. On Windows the option would let us take over
        // a port another process is listening on.
        if (!ec)
            state->acceptor.set_option(net::socket_base::reuse_address(true), ec);
#endif
        if (!ec)
            state->acceptor.bind(endpoint, ec);
        if (!ec)
            state->acceptor.listen(net::socket_base::max_listen_connections, ec);
        if (ec)
            return fail("Cannot listen on " + host + ":" + std::to_string(m_impl->options.port) + ": " + ec.message());

        const unsigned port = state->acceptor.local_endpoint().port();
        m_impl->acceptor_thread = std::thread([state]() {
            for (;;) {
                try {
                    accept_next(state);
                    state->accept_ioc.run();
                    return;
                } catch (...) {
                    if (state->stopping)
                        return;
                }
            }
        });
        m_impl->port  = port;
        m_impl->state = std::move(state);
        return true;
    } catch (const std::exception &e) {
        return fail(e.what());
    }
}

void HttpTransport::stop()
{
    std::shared_ptr<State> state = std::move(m_impl->state);
    if (!state)
        return;
    m_impl->state.reset();
    m_impl->port = 0;

    // Also makes ToolContext::is_cancelled() true for our running tools.
    state->stopping = true;
    state->accept_ioc.stop();
    if (m_impl->acceptor_thread.joinable())
        m_impl->acceptor_thread.join();
    beast::error_code ec;
    state->acceptor.close(ec);
    // Runs the aborted accept handler, which holds a reference to the state.
    try {
        state->accept_ioc.restart();
        state->accept_ioc.run();
    } catch (...) {
    }

    std::unique_lock<std::mutex> lock(state->mutex);
    for (const auto &conn : state->connections)
        conn->ioc.stop();
    // A tool stopping its own transport cannot wait for itself.
    const size_t own = t_connection_state == state.get() ? 1 : 0;
    state->finished.wait(lock, [&state, own]() { return state->connections.size() <= own; });
}

bool HttpTransport::is_running() const { return m_impl->state != nullptr; }

unsigned HttpTransport::port() const { return m_impl->port; }

} // namespace MCP
} // namespace Slic3r
