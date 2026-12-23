#include <winsock2.h>
#include <ws2tcpip.h>
#include "HostInternal.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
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

namespace tv {
struct SessionStreamTestAccess {
    // Skips the offer because its capture fails on the synthetic display and then ends the session.
    static void awaitStream(Session& s) {
        std::lock_guard lock(s.negotiation_);
        s.streamMode_ = true;
    }
    // A session drops each message that it sends before this point.
    static bool isOpen(const Session& s) { return s.dcOpen_; }
    static bool capturesSound(const Session& s) { return s.loopback_.running(); }
};
} // namespace tv

namespace {
constexpr const char* kSessionID = "00000000-0000-0000-0000-000000000001";
constexpr const char* kTailnetHost = "win.ts.net:7443";
constexpr const char* kTailnetOrigin = "https://win.ts.net:7443";
constexpr const char* kTailnetViewer = "100.64.0.99";
constexpr const char* kOtherTailnetViewer = "100.64.0.98";
constexpr const char* kDirectToken = "A3K9M7";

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
std::string request(const std::string& method, const std::string& path, const Headers& headers,
                    const std::string& body = {}) {
    std::string out = method + " " + path + " HTTP/1.1\r\n";
    for (const auto& [name, value] : headers) {
        if (!value.empty()) out += name + ": " + value + "\r\n";
    }
    if (!body.empty()) out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    return out + "\r\n" + body;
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

// Speaks raw TCP and masks its WebSocket frames as a browser does.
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
    void sendFrame(uint8_t opcode, std::string_view payload = {}) {
        static constexpr char mask[] = {0x12, 0x34, 0x56, 0x78};
        std::string frame{static_cast<char>(0x80u | opcode), static_cast<char>(0x80u | payload.size())};
        frame.append(mask, sizeof(mask));
        for (size_t i = 0; i < payload.size(); ++i) frame += static_cast<char>(payload[i] ^ mask[i & 3]);
        send(frame);
    }
    std::optional<std::pair<uint8_t, std::string>> frame() {
        const auto head = read(2);
        if (!head) return std::nullopt;
        uint64_t length = static_cast<uint8_t>((*head)[1]);
        const size_t extended = length == 127 ? 8 : length == 126 ? 2 : 0;
        if (extended) {
            const auto bytes = read(extended);
            if (!bytes) return std::nullopt;
            length = 0;
            for (unsigned char b : *bytes) length = length << 8 | b;
        }
        auto payload = read(static_cast<size_t>(length));
        if (!payload) return std::nullopt;
        return std::pair{static_cast<uint8_t>((*head)[0] & 0x0F), std::move(*payload)};
    }
    // Returns true when the host ends the connection and false when it stays silent.
    bool ended() {
        while (receiveMore()) {}
        return WSAGetLastError() != WSAETIMEDOUT;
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

struct InputLog {
    std::atomic<int> presses{0};
    std::atomic<int> releases{0};
    static void record(void* ctx, UINT count, const INPUT* events) {
        auto* self = static_cast<InputLog*>(ctx);
        for (UINT i = 0; i < count; ++i) {
            if (events[i].type != INPUT_KEYBOARD) continue;
            ++((events[i].ki.dwFlags & KEYEVENTF_KEYUP) ? self->releases : self->presses);
        }
    }
};

template <class Predicate>
bool eventually(Predicate done) {
    for (const auto deadline = GetTickCount64() + 5000; GetTickCount64() < deadline; Sleep(5)) {
        if (done()) return true;
    }
    return false;
}

Display syntheticDisplay() {
    Display d{};
    d.id = "test-display";
    d.name = L"Test Display";
    d.bounds = RECT{0, 0, 1920, 1080};
    return d;
}

// Serves the production session routes for a tailnet viewer and for a Direct Network viewer.
struct Host {
    HostState state;
    http::Server tailnet, direct;
    std::optional<RunningServer> tailnetServer, directServer;

    Host() {
        state.net.authority = kTailnetHost;
        state.net.ip = "100.64.0.10";
        TailnetPeer viewer;
        viewer.id = "viewer-phone";
        viewer.ips = {kTailnetViewer};
        TailnetPeer other;
        other.id = "viewer-tablet";
        other.ips = {kOtherTailnetViewer};
        state.net.peers = {viewer, other};
        state.directCfg.enabled = true;
        state.directCfg.token = kDirectToken;
        state.tailscaleProxyVerifier = [](int, int) { return true; };
        state.local = [](const Req&) { return false; };
        state.available = [] { return std::vector<Display>{syntheticDisplay()}; };
        registerTailnetAuth(tailnet, state);
        registerSessionRoutes(tailnet, false, state);
        registerDirectAuth(direct, state);
        registerSessionRoutes(direct, true, state);
        tailnetServer.emplace(tailnet);
        directServer.emplace(direct);
    }
    // Adds a session that owns no capture. The weak pointer shows when the host released it.
    std::weak_ptr<Session> add(const std::string& id = kSessionID, InputLog* log = nullptr, bool awaitStream = true) {
        auto session = std::make_shared<Session>(state.rtc, syntheticDisplay(), 60, 25000000, false,
                                                 log ? &InputLog::record : nullptr, log);
        CHECK(session->valid());
        if (awaitStream) SessionStreamTestAccess::awaitStream(*session);
        std::lock_guard lock(state.mutex);
        state.sessions.emplace(id, Active{kTailnetViewer, "127.0.0.1", {}, false, session});
        return session;
    }
    void remove() {
        std::shared_ptr<Session> removed;
        std::lock_guard lock(state.mutex);
        auto it = state.sessions.find(kSessionID);
        CHECK(it != state.sessions.end());
        removed = std::move(it->second.session);
        state.sessions.erase(it);
    }
    std::string directHost() const { return "127.0.0.1:" + std::to_string(directServer->port()); }
    Headers directHeaders() const {
        return {{"Host", directHost()}, {"Origin", "http://" + directHost()},
                {"Cookie", std::string("tr_direct=") + kDirectToken}};
    }
    static Headers tailnetHeaders(const std::string& viewer = kTailnetViewer) {
        return {{"Host", kTailnetHost}, {"Origin", kTailnetOrigin}, {"X-Forwarded-For", viewer}};
    }
};

std::string socketPath(const std::string& id = kSessionID) { return "/api/sessions/" + id + "/socket"; }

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

void testSocketNeedsTheSameOriginAndTheOwner() {
    Host host;
    host.add();
    const int tailnet = host.tailnetServer->port();
    const int direct = host.directServer->port();
    const Headers viewer = Host::tailnetHeaders();
    const auto ask = [](int port, const Headers& headers, const std::string& id = kSessionID) {
        return Viewer(port).ask(handshake(socketPath(id), headers)).status;
    };
    for (const std::string origin : {"", "https://attacker.test", "http://win.ts.net:7443"}) {
        CHECK(ask(tailnet, with(viewer, {{"Origin", origin}})) == 403);
        CHECK(ask(direct, with(host.directHeaders(), {{"Origin", origin}})) == 403);
    }
    // An Upgrade header in a different case must not skip the origin check.
    CHECK(ask(tailnet, with(viewer, {{"Origin", "https://attacker.test"}, {"Upgrade", "WebSocket"}})) == 403);
    CHECK(ask(direct, with(host.directHeaders(), {{"Cookie", ""}})) == 401);

    CHECK(ask(tailnet, Host::tailnetHeaders(kOtherTailnetViewer)) == 404);
    CHECK(ask(tailnet, viewer, "00000000-0000-0000-0000-000000000002") == 404);
    host.add("00000000-0000-0000-0000-000000000003", nullptr, false);
    CHECK(ask(tailnet, viewer, "00000000-0000-0000-0000-000000000003") == 404);
    CHECK(ask(tailnet, with(viewer, {{"Sec-WebSocket-Key", ""}})) == 426);

    Viewer accepted(tailnet);
    CHECK(accepted.ask(handshake(socketPath(), with(viewer, {{"Upgrade", "WebSocket"}}))).status == 101);
    CHECK(eventually([&] { return ask(tailnet, viewer) == 404; }));
}

void testStreamOfferOpensOneSocketForItsOwner() {
    Host host;
    const int port = host.tailnetServer->port();
    auto offer = [&](const std::string& transport) {
        return Viewer(port).ask(request("POST", "/api/offer", Host::tailnetHeaders(),
                                        "{\"displayID\":\"test-display\",\"fps\":30,\"audio\":true" + transport + "}"));
    };
    CHECK(offer("").status == 400);
    CHECK(offer(",\"transport\":\"carrier-pigeon\"").status == 400);

    const auto accepted = offer(",\"transport\":\"stream\"");
    CHECK(accepted.status == 200);
    const auto answer = JsonDoc::parse(accepted.body);
    const std::string id = answer.root().str("sessionID");
    CHECK(!id.empty());
    CHECK(answer["sdp"].isNull());

    CHECK(Viewer(port).ask(handshake(socketPath(id), Host::tailnetHeaders(kOtherTailnetViewer))).status == 404);
    Viewer owner(port);
    CHECK(owner.ask(handshake(socketPath(id), Host::tailnetHeaders())).status == 101);
    // WebRTC audio cannot join a session that has no SDP.
    CHECK(Viewer(port).ask(request("POST", "/api/sessions/" + id + "/audio", Host::tailnetHeaders(),
                                   "{\"sdp\":\"v=0\"}")).status == 400);
    CHECK(Viewer(port).ask(request("DELETE", "/api/sessions/" + id, Host::tailnetHeaders())).status == 200);
    CHECK(owner.ended());
}

void testStreamOfferCapturesSoundOnlyOnRequest() {
    Host host;
    for (const std::string audio : {"false", "true"}) {
        const auto accepted = Viewer(host.tailnetServer->port()).ask(request("POST", "/api/offer", Host::tailnetHeaders(),
            "{\"displayID\":\"test-display\",\"fps\":30,\"transport\":\"stream\",\"audio\":" + audio + "}"));
        CHECK(accepted.status == 200);
        std::lock_guard lock(host.state.mutex);
        const auto session = host.state.sessions[JsonDoc::parse(accepted.body).root().str("sessionID")].session;
        CHECK(session);
        CHECK(SessionStreamTestAccess::capturesSound(*session) == (audio == "true"));
    }
}

void testSocketCarriesMessagesAndInput() {
    InputLog log;
    Host host;
    const auto weak = host.add(kSessionID, &log);
    Viewer viewer(host.tailnetServer->port());
    CHECK(viewer.ask(handshake(socketPath(), Host::tailnetHeaders())).status == 101);
    auto session = weak.lock();
    CHECK(eventually([&] { return SessionStreamTestAccess::isOpen(*session); }));
    CHECK(session->diagnostics().connectionState == "connected");

    session->sendMessage("hello");
    CHECK(viewer.frame() == std::pair(uint8_t{0x2}, std::string("\x02hello")));
    const uint8_t binary[] = {1, 2, 3};
    session->sendBinary(binary, sizeof(binary));
    CHECK(viewer.frame() == std::pair(uint8_t{0x2}, std::string("\x03\x01\x02\x03")));
    session->pingViewer();
    CHECK(viewer.frame() == std::pair(uint8_t{0x9}, std::string{}));

    viewer.sendFrame(0x2, std::string_view("\x03\x05\0\0\x04KeyA", 9));
    CHECK(eventually([&] { return log.presses == 1; }));
    CHECK(log.releases == 0);
    CHECK(!session->expired());

    // A viewer that vanishes must not leave its key pressed.
    viewer.close();
    CHECK(eventually([&] { return log.releases == 1; }));
    CHECK(session->expired());
}

void testRemovedSessionDeliversItsLastMessage() {
    Host host;
    const auto weak = host.add();
    Viewer viewer(host.tailnetServer->port());
    CHECK(viewer.ask(handshake(socketPath(), Host::tailnetHeaders())).status == 101);
    CHECK(eventually([&] { return SessionStreamTestAccess::isOpen(*weak.lock()); }));

    // The backlog exceeds the socket buffers and cannot leave before the viewer reads.
    const std::vector<uint8_t> backlog(200 * 1024, 0xAB);
    for (int i = 0; i < 40; ++i) weak.lock()->sendBinary(backlog);
    // Lets the sender take the backlog first so that the last message still waits in the queue.
    Sleep(50);
    weak.lock()->sendMessage("session-replaced");
    host.remove();
    CHECK(eventually([&] { return weak.expired(); }));

    for (int i = 0; i < 40; ++i) {
        // A viewer acks each frame that it reads while the host closes.
        viewer.sendFrame(0x2, std::string_view("\x06\0\0\0\0", 5));
        const auto frame = viewer.frame();
        CHECK(frame && frame->second.size() == backlog.size() + 1);
    }
    CHECK(viewer.frame() == std::pair(uint8_t{0x2}, std::string("\x02session-replaced")));
    CHECK(viewer.ended());
}

void testOnlyASilentViewerExpires() {
    const std::string silentID = "00000000-0000-0000-0000-000000000002";
    Host host;
    const auto answering = host.add().lock();
    const auto silent = host.add(silentID).lock();
    Viewer answeringViewer(host.tailnetServer->port()), silentViewer(host.tailnetServer->port());
    CHECK(answeringViewer.ask(handshake(socketPath(), Host::tailnetHeaders())).status == 101);
    CHECK(silentViewer.ask(handshake(socketPath(silentID), Host::tailnetHeaders())).status == 101);
    std::thread answers([&] {
        while (answeringViewer.frame()) answeringViewer.sendFrame(0xA);
    });
    silentViewer.sendFrame(0xA);

    const auto start = GetTickCount64();
    bool silentExpired = false;
    while (!silentExpired && GetTickCount64() - start < 12000) {
        answering->pingViewer();
        silent->pingViewer();
        Sleep(250);
        silentExpired = silent->expired();
        CHECK(!answering->expired());
    }
    CHECK(silentExpired);
    CHECK(GetTickCount64() - start >= kActiveStreamLivenessTimeoutMs);
    host.tailnetServer->stop();
    answers.join();
}
} // namespace

int main() {
    testHandshakeHandsTheConnectionToTheRoute();
    testStalledPeerClosesTheStreamAtTheQueueLimit();
    testSocketNeedsTheSameOriginAndTheOwner();
    testStreamOfferOpensOneSocketForItsOwner();
    testStreamOfferCapturesSoundOnlyOnRequest();
    testSocketCarriesMessagesAndInput();
    testRemovedSessionDeliversItsLastMessage();
    testOnlyASilentViewerExpires();
    std::puts("test_stream_socket: all tests passed");
    return 0;
}
