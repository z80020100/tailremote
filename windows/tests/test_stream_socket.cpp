#include <winsock2.h>
#include <ws2tcpip.h>
#include "HostInternal.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace tv;
using namespace tv::host_detail;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::abort();                                                        \
        }                                                                        \
    } while (0)

namespace {
using Headers = std::vector<std::pair<std::string, std::string>>;

// Each change replaces the header of the same name.
Headers with(Headers headers, const Headers& changes) {
    for (const auto& change : changes) {
        std::erase_if(headers, [&](const auto& header) { return header.first == change.first; });
        headers.push_back(change);
    }
    return headers;
}

// Leaves out a header that has an empty value.
std::string request(const std::string& method, const std::string& path, const Headers& headers) {
    std::string out = method + " " + path + " HTTP/1.1\r\n";
    for (const auto& [name, value] : headers) {
        if (!value.empty()) out += name + ": " + value + "\r\n";
    }
    return out + "\r\n";
}

std::string handshake(const std::string& path, const Headers& changes = {}, const std::string& method = "GET") {
    const Headers complete{{"Host", "127.0.0.1"},
                           {"Upgrade", "websocket"},
                           {"Connection", "keep-alive, Upgrade"},
                           {"Sec-WebSocket-Version", "13"},
                           {"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="}};
    return request(method, path, with(complete, changes));
}

struct HttpReply {
    int status = 0;
    std::string headers;
    std::string body;
};

// Speaks raw TCP.
class Viewer {
public:
    explicit Viewer(int port) {
        fd_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        CHECK(fd_ != INVALID_SOCKET);
        DWORD timeoutMs = 5000;
        setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeoutMs), sizeof(timeoutMs));
        // A fixed receive buffer does not grow to hold a backlog that the host must keep.
        int receiveBuffer = 64 * 1024;
        setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&receiveBuffer), sizeof(receiveBuffer));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        CHECK(connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    }
    ~Viewer() { close(); }
    void close() {
        if (fd_ != INVALID_SOCKET) closesocket(std::exchange(fd_, INVALID_SOCKET));
    }
    void send(std::string_view data) {
        while (!data.empty()) {
            const int n = ::send(fd_, data.data(), static_cast<int>(data.size()), 0);
            CHECK(n > 0);
            data.remove_prefix(static_cast<size_t>(n));
        }
    }
    // Returns nothing once the host ended the connection.
    std::optional<std::string> read(size_t count) {
        while (buffer_.size() < count) {
            if (!receiveMore()) return std::nullopt;
        }
        std::string out = buffer_.substr(0, count);
        buffer_.erase(0, count);
        return out;
    }
    HttpReply reply(bool head = false) {
        size_t end;
        while ((end = buffer_.find("\r\n\r\n")) == std::string::npos) CHECK(receiveMore());
        HttpReply out;
        out.headers = *read(end + 4);
        out.status = std::atoi(out.headers.c_str() + out.headers.find(' ') + 1);
        const auto length = out.headers.find("Content-Length: ");
        if (length != std::string::npos && !head) {
            out.body = *read(static_cast<size_t>(std::atoi(out.headers.c_str() + length + 16)));
        }
        return out;
    }
    HttpReply ask(const std::string& text) {
        send(text);
        return reply();
    }

private:
    bool receiveMore() {
        char chunk[65536];
        WSASetLastError(0);
        const int n = recv(fd_, chunk, sizeof(chunk), 0);
        if (n > 0) buffer_.append(chunk, static_cast<size_t>(n));
        return n > 0;
    }
    SOCKET fd_ = INVALID_SOCKET;
    std::string buffer_;
};

class RunningServer {
public:
    explicit RunningServer(http::Server& server) : server_(server), port_(server.bind_to_any_port("127.0.0.1")) {
        CHECK(port_ > 0);
        thread_ = std::thread([this] { server_.listen_after_bind(); });
    }
    ~RunningServer() { stop(); }
    void stop() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }
    int port() const { return port_; }

private:
    http::Server& server_;
    int port_;
    std::thread thread_;
};

template <class Predicate>
bool eventually(Predicate done) {
    for (const auto deadline = GetTickCount64() + 5000; GetTickCount64() < deadline; Sleep(5)) {
        if (done()) return true;
    }
    return false;
}

void testHandshakeHandsTheConnectionToTheRoute() {
    http::Server server;
    server.Get("/echo", [](const Req& r, Res& res) {
        const bool accepted = res.webSocket(r, [](const auto& stream, const auto& read) {
            read([&](const char* data, size_t len) { return stream->write(reinterpret_cast<const uint8_t*>(data), len); });
        });
        if (!accepted) replyError(res, "WebSocket required.", 426);
    });
    RunningServer running(server);

    Viewer viewer(running.port());
    for (const Headers& incomplete : {Headers{{"Upgrade", ""}}, Headers{{"Connection", "keep-alive"}},
                                      Headers{{"Sec-WebSocket-Version", "8"}}, Headers{{"Sec-WebSocket-Key", ""}}}) {
        const auto refused = viewer.ask(handshake("/echo", incomplete));
        CHECK(refused.status == 426);
        CHECK(refused.headers.find("Upgrade: websocket\r\n") != std::string::npos);
        CHECK(refused.headers.find("Sec-WebSocket-Version: 13\r\n") != std::string::npos);
    }
    viewer.send(handshake("/echo", {}, "HEAD"));
    CHECK(viewer.reply(true).status == 426);

    // The refused connection still speaks HTTP. Bytes that arrive with the request belong to the stream.
    const auto accepted = viewer.ask(handshake("/echo") + "early");
    CHECK(accepted.status == 101);
    // RFC 6455 section 1.3 gives this accept value for the sample key.
    CHECK(accepted.headers.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n") != std::string::npos);
    CHECK(accepted.headers.find("Connection: Upgrade\r\n") != std::string::npos);
    CHECK(accepted.headers.find("Content-Length") == std::string::npos);
    CHECK(viewer.read(5) == "early");
    viewer.send("later");
    CHECK(viewer.read(5) == "later");
}

void testStalledPeerClosesTheStreamAtTheQueueLimit() {
    std::atomic<size_t> queued{0};
    std::atomic<bool> refused{false};
    http::Server server;
    server.Get("/stall", [&](const Req& r, Res& res) {
        CHECK(res.webSocket(r, [&](const auto& stream, const auto&) {
            const std::vector<uint8_t> chunk(1024 * 1024, 0x55);
            while (stream->write(chunk.data(), chunk.size())) queued += chunk.size();
            refused = true;
        }));
    });
    RunningServer running(server);
    Viewer viewer(running.port());
    CHECK(viewer.ask(handshake("/stall")).status == 101);
    CHECK(eventually([&] { return refused.load(); }));
    CHECK(queued >= http::UpgradedStream::maxQueuedBytes);
    CHECK(queued < http::UpgradedStream::maxQueuedBytes * 4);

    // The stream still waits for the viewer to read. A server that stops must not wait with it.
    const auto start = GetTickCount64();
    running.stop();
    CHECK(GetTickCount64() - start < 5000);
}
} // namespace

int main() {
    testHandshakeHandsTheConnectionToTheRoute();
    testStalledPeerClosesTheStreamAtTheQueueLimit();
    std::puts("test_stream_socket: all tests passed");
    return 0;
}
