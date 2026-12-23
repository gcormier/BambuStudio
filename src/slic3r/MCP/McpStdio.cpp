// MCP stdio transport: newline delimited JSON-RPC over a pair of file descriptors.

#include "McpServer.hpp"

#include <algorithm>
#include <cerrno>
#include <list>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace Slic3r {
namespace MCP {

namespace {

constexpr size_t MAX_LINE_SIZE = 64 * 1024 * 1024;

long long read_fd(int fd, char *data, size_t size)
{
#ifdef _WIN32
    return ::_read(fd, data, static_cast<unsigned>(size));
#else
    return ::read(fd, data, size);
#endif
}

long long write_fd(int fd, const char *data, size_t size)
{
#ifdef _WIN32
    return ::_write(fd, data, static_cast<unsigned>((std::min)(size, size_t(1) << 20)));
#else
    return ::write(fd, data, size);
#endif
}

// Serializes messages of all threads onto the output, one per line.
class LineWriter
{
public:
    explicit LineWriter(int fd) : m_fd(fd) {}

    void write(const json &message)
    {
        std::string line = message.dump(-1, ' ', false, json::error_handler_t::replace);
        line.push_back('\n');

        std::lock_guard<std::mutex> lock(m_mutex);
        size_t                      done = 0;
        while (!m_broken && done < line.size()) {
            const long long n = write_fd(m_fd, line.data() + done, line.size() - done);
            if (n > 0)
                done += static_cast<size_t>(n);
            else if (n == 0 || errno != EINTR)
                m_broken = true;
        }
    }

private:
    int        m_fd;
    bool       m_broken = false;
    std::mutex m_mutex;
};

json error_message(int code, const char *text)
{
    return {{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", code}, {"message", text}}}};
}

bool contains_tool_call(const json &message)
{
    auto is_call = [](const json &item) {
        if (!item.is_object())
            return false;
        auto method = item.find("method");
        return method != item.end() && *method == "tools/call";
    };
    return message.is_array() ? std::any_of(message.begin(), message.end(), is_call) : is_call(message);
}

struct Worker
{
    std::thread       thread;
    std::atomic<bool> done{false};
};

} // namespace

int run_stdio(Server &server, int in_fd, int out_fd)
{
#ifdef _WIN32
    // No CRLF translation, the protocol is delimited by a plain LF.
    ::_setmode(in_fd, _O_BINARY);
    ::_setmode(out_fd, _O_BINARY);
#endif

    LineWriter             writer(out_fd);
    std::list<Worker>      workers;
    const NotificationSink sink = [&writer](const json &notification) { writer.write(notification); };

    auto process = [&server, &writer, &sink](const json &message) {
        if (std::optional<json> response = server.handle_message(message, sink))
            writer.write(*response);
    };

    auto reap = [&workers](bool all) {
        for (auto it = workers.begin(); it != workers.end();) {
            if (all || it->done) {
                it->thread.join();
                it = workers.erase(it);
            } else
                ++it;
        }
    };

    auto dispatch = [&](std::string line) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.find_first_not_of(" \t\r") == std::string::npos)
            return;

        json message;
        if (!parse_message(line, message)) {
            writer.write(error_message(-32700, "Parse error"));
            return;
        }
        if (!contains_tool_call(message)) {
            process(message);
            return;
        }
        // Tools may run for minutes, keep reading (cancel, ping) meanwhile.
        server.track_request(message);
        reap(false);
        workers.emplace_back();
        Worker &worker = workers.back();
        try {
            worker.thread = std::thread([&process, &worker, message]() {
                try {
                    process(message);
                } catch (...) {
                    // Out of memory and the like: nothing sensible to reply.
                }
                worker.done = true;
            });
        } catch (const std::system_error &) {
            workers.pop_back();
            process(message);
        }
    };

    std::string buffer;
    bool        skipping = false; // inside an over long line
    char        chunk[64 * 1024];
    for (;;) {
        const long long n = read_fd(in_fd, chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;

        const size_t scanned = buffer.size();
        buffer.append(chunk, static_cast<size_t>(n));
        size_t start = 0;
        for (size_t eol = buffer.find('\n', scanned); eol != std::string::npos; eol = buffer.find('\n', start)) {
            if (skipping)
                skipping = false;
            else
                dispatch(buffer.substr(start, eol - start));
            start = eol + 1;
        }
        buffer.erase(0, start);
        if (buffer.size() > MAX_LINE_SIZE) {
            if (!skipping)
                writer.write(error_message(-32600, "Message too large"));
            skipping = true;
        }
        if (skipping)
            buffer.clear();
    }
    // A last message without a trailing newline.
    if (!skipping)
        dispatch(std::move(buffer));

    reap(true);
    return 0;
}

} // namespace MCP
} // namespace Slic3r
