#pragma once
#include "SmallContainers.h"
#include "../../shared/transfer_pacer.h"
#include <winsock2.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace tv::http {
class TransferPacer {
public:
    void sessionStarted();
    void sessionEnded();
    void noteCongestion();
    uint64_t reserveDeadlineNs(size_t bytes);
    void pace(size_t bytes, const std::atomic<bool>* abort = nullptr);

private:
    static uint64_t monotonicNowNs();

    std::atomic<uint64_t> capBytesPerSec_{0};
    std::mutex mutex_;
    int activeSessions_ = 0;
    tr_pacer_clock_t clock_{};
};

TransferPacer& globalTransferPacer();

using Fields = tv::FlatMap<std::string, std::string>;
struct Request {
    std::string method, path, segment, body, remote_addr;
    int remote_port{};
    uint64_t contentLength{};
    Fields headers, params;
    bool has_header(std::string_view key) const;
    std::string get_header_value(std::string_view key) const;
    bool has_param(const std::string& key) const { return params.contains(key); }
    std::string get_param_value(const std::string& key) const;
    bool wantsWebSocket() const;
};
using Sink = std::function<bool(const char*, size_t)>;
using ContentReader = std::function<bool(const Sink&)>;

// The send side of a connection after a 101 response.
class UpgradedStream {
public:
    // Only a stuck peer reaches this limit because a session stops sending video long before it.
    static constexpr size_t maxQueuedBytes = 16 * 1024 * 1024;
    // Queues bytes in call order and does not block. Closes the stream and returns false when the queue is full.
    bool write(const uint8_t* data, size_t len);
    // Ends the stream after the queued bytes.
    void close();
private:
    friend class Server;
    void drain(SOCKET socket);
    std::mutex mutex_;
    std::condition_variable changed_;
    std::string queued_;
    bool closed_ = false;
};
using UpgradeHandler = std::function<void(const std::shared_ptr<UpgradedStream>&, const ContentReader&)>;

struct Response {
    int status = 200;
    Fields headers;
    std::string body;
    uint64_t fileSize{};
    std::function<bool(const Sink&)> provider;
    UpgradeHandler upgrade;
    const std::atomic<bool>* stopFlag = nullptr;
    void set_header(std::string key, std::string value) { headers[std::move(key)] = std::move(value); }
    void set_content(std::string data, std::string type);
    bool file(const std::wstring& path, std::string type);
    bool file(HANDLE handle, std::string type);
    // Hands the connection to `handler` after the response. Returns false when the request is not a WebSocket handshake.
    bool webSocket(const Request& req, UpgradeHandler handler);
};

class Server {
public:
    enum class HandlerResponse { Handled, Unhandled };
    using Handler = std::function<void(const Request&, Response&)>;
    using StreamHandler = std::function<void(const Request&, Response&, const ContentReader&)>;
    using PreRoute = std::function<HandlerResponse(const Request&, Response&)>;
    Server();
    ~Server();
    bool wsaOk() const { return wsaOk_; }
    void Get(std::string path, Handler h) { routes.push_back({"GET", std::move(path), std::move(h), {}}); }
    void Delete(std::string path, Handler h) { routes.push_back({"DELETE", std::move(path), std::move(h), {}}); }
    void Post(std::string path, Handler h) { routes.push_back({"POST", std::move(path), std::move(h), {}}); }
    void Post(std::string path, StreamHandler h) { routes.push_back({"POST", std::move(path), {}, std::move(h)}); }
    void set_pre_routing_handler(PreRoute h) { pre = std::move(h); }
    void mount(const std::wstring& path);
    int bind_to_any_port(const char* address) { return bind(address, 0); }
    bool bind_to_port(const char* address, int port) { return bind(address, port) > 0; }
    void listen_after_bind();
    void stop();
private:
    struct Route { std::string method, path; Handler handler; StreamHandler stream; };
    int bind(const char*, int);
    void serve(SOCKET, std::string, int);
    bool staticFile(const std::string&, Response&) const;
    std::wstring root;
    std::vector<Route> routes;
    PreRoute pre;
    bool wsaOk_ = false;
    SOCKET listener = INVALID_SOCKET;
    std::atomic<bool> stopping_{false};
    std::mutex mutex;
    std::condition_variable done;
    std::vector<SOCKET> workers;
};
} // namespace tv::http
