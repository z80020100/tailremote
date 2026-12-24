#include "tailhttp/tailhttp.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static _Noreturn void fail(int line, const char *cond) {
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, cond);
    exit(1);
}

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) fail(__LINE__, #cond);                                      \
    } while (0)

#define EVENTUALLY(cond, timeout_ms)                                             \
    do {                                                                         \
        const uint64_t deadline = now_ms() + (timeout_ms);                       \
        while (!(cond) && now_ms() < deadline) usleep(5000);                     \
        if (!(cond)) fail(__LINE__, #cond);                                      \
    } while (0)

#define UPGRADE     "Upgrade: websocket\r\n"
#define CONNECTION  "Connection: keep-alive, Upgrade\r\n"
#define VERSION     "Sec-WebSocket-Version: 13\r\n"
#define KEY         "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
#define HANDSHAKE   UPGRADE CONNECTION VERSION KEY

static int connect_to(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    const struct timeval timeout = { .tv_sec = 5 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    /* A fixed receive buffer does not grow to hold a backlog that the host must keep. */
    const int receive_buffer = 64 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(port) };
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    return fd;
}

static void send_all(int fd, const void *data, size_t len) {
    CHECK(send(fd, data, len, MSG_NOSIGNAL) == (ssize_t)len);
}

/* Returns false once the host ended the connection. */
static bool read_exactly(int fd, void *out, size_t len) {
    return recv(fd, out, len, MSG_WAITALL) == (ssize_t)len;
}

/* Returns true when the host ends the connection in order and false when it stays silent or resets it. */
static bool ended(int fd) {
    char rest[65536];
    ssize_t n;
    while ((n = recv(fd, rest, sizeof(rest), 0)) > 0) {}
    close(fd);
    return n == 0;
}

typedef struct {
    int status;
    char headers[2048];
    char body[1024];
} http_reply_t;

static http_reply_t read_reply(int fd, bool has_body) {
    http_reply_t reply = {0};
    for (size_t len = 0; !strstr(reply.headers, "\r\n\r\n"); ++len) {
        CHECK(len + 1 < sizeof(reply.headers) && read_exactly(fd, reply.headers + len, 1));
    }
    reply.status = atoi(reply.headers + strlen("HTTP/1.1 "));
    const char *length = strstr(reply.headers, "Content-Length: ");
    if (length && has_body) {
        const size_t len = strtoul(length + strlen("Content-Length: "), NULL, 10);
        CHECK(len < sizeof(reply.body) && read_exactly(fd, reply.body, len));
    }
    return reply;
}

static http_reply_t ask(int fd, const char *method, const char *path, const char *headers, const char *body) {
    char request[4096];
    int len = snprintf(request, sizeof(request), "%s %s HTTP/1.1\r\n%sContent-Length: %zu\r\n\r\n%s",
                       method, path, headers, strlen(body), body);
    CHECK(len > 0 && (size_t)len < sizeof(request));
    send_all(fd, request, (size_t)len);
    return read_reply(fd, strcmp(method, "HEAD") != 0);
}

static http_reply_t ask_once(uint16_t port, const char *method, const char *path,
                             const char *headers, const char *body) {
    int fd = connect_to(port);
    http_reply_t reply = ask(fd, method, path, headers, body);
    close(fd);
    return reply;
}

static atomic_size_t g_queued_bytes;
static atomic_bool g_queue_refused;

static void serve_test_stream(tailhttp_conn_t *conn, const tailhttp_req_t *req, void *userdata) {
    (void)userdata;
    tailhttp_upgraded_stream_t *stream = tailhttp_upgrade_websocket(conn, req);
    if (!stream) return;
    if (strcmp(req->path, "/echo") == 0) {
        uint8_t buf[256];
        ssize_t n;
        while ((n = tailhttp_upgraded_stream_read(stream, buf, sizeof(buf), 5000)) > 0) {
            CHECK(tailhttp_upgraded_stream_write(stream, buf, (size_t)n));
        }
    } else {
        static const uint8_t chunk[1024 * 1024];
        while (tailhttp_upgraded_stream_write(stream, chunk, sizeof(chunk))) {
            atomic_fetch_add(&g_queued_bytes, sizeof(chunk));
            /* Lets the sender fill the socket buffers and then wait for the viewer. */
            usleep(5000);
        }
        atomic_store(&g_queue_refused, true);
    }
    tailhttp_upgraded_stream_destroy(stream);
}

static tailhttp_server_t *start_test_server(void) {
    const tailhttp_config_t cfg = { .on_request = serve_test_stream };
    tailhttp_server_t *server = tailhttp_create(&cfg);
    CHECK(server && tailhttp_start(server) == 0);
    return server;
}

static void test_handshake_hands_the_connection_to_the_handler(void) {
    tailhttp_server_t *server = start_test_server();
    const uint16_t port = tailhttp_port(server);
    static const char *const incomplete[] = {
        CONNECTION VERSION KEY,
        UPGRADE "Connection: keep-alive\r\n" VERSION KEY,
        UPGRADE CONNECTION "Sec-WebSocket-Version: 8\r\n" KEY,
        UPGRADE CONNECTION VERSION,
    };
    for (size_t i = 0; i < sizeof(incomplete) / sizeof(incomplete[0]); ++i) {
        http_reply_t refused = ask_once(port, "GET", "/echo", incomplete[i], "");
        CHECK(refused.status == 426);
        CHECK(strstr(refused.headers, "Upgrade: websocket\r\n"));
        CHECK(strstr(refused.headers, "Sec-WebSocket-Version: 13\r\n"));
    }
    CHECK(ask_once(port, "HEAD", "/echo", HANDSHAKE, "").status == 426);

    /* Bytes that arrive with the request belong to the stream. */
    static const char request[] = "GET /echo HTTP/1.1\r\n" HANDSHAKE "\r\nearly";
    int fd = connect_to(port);
    send_all(fd, request, sizeof(request) - 1);
    http_reply_t accepted = read_reply(fd, false);
    CHECK(accepted.status == 101);
    /* RFC 6455 section 1.3 gives this accept value for the sample key. */
    CHECK(strstr(accepted.headers, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"));
    CHECK(strstr(accepted.headers, "Connection: Upgrade\r\n"));
    CHECK(!strstr(accepted.headers, "Content-Length"));
    char echoed[5];
    CHECK(read_exactly(fd, echoed, sizeof(echoed)) && memcmp(echoed, "early", 5) == 0);
    send_all(fd, "later", 5);
    CHECK(read_exactly(fd, echoed, sizeof(echoed)) && memcmp(echoed, "later", 5) == 0);

    shutdown(fd, SHUT_WR);
    CHECK(ended(fd));
    tailhttp_destroy(server);
}

static void test_stalled_peer_closes_the_stream_at_the_queue_limit(void) {
    const size_t limit = 16 * 1024 * 1024;
    tailhttp_server_t *server = start_test_server();
    int fd = connect_to(tailhttp_port(server));
    CHECK(ask(fd, "GET", "/stall", HANDSHAKE, "").status == 101);
    EVENTUALLY(atomic_load(&g_queue_refused), 5000);
    CHECK(atomic_load(&g_queued_bytes) >= limit && atomic_load(&g_queued_bytes) < 4 * limit);

    /* The stream still waits for the viewer to read. A server that stops must not wait with it. */
    const uint64_t start = now_ms();
    tailhttp_destroy(server);
    CHECK(now_ms() - start < 5000);
    close(fd);
}

int main(void) {
    test_handshake_hands_the_connection_to_the_handler();
    test_stalled_peer_closes_the_stream_at_the_queue_limit();
    puts("test_stream_socket: all tests passed");
    return 0;
}
