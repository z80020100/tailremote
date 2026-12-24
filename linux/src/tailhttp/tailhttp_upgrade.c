#include "tailhttp_request_internal.h"
#include "tailrtc.h"

/* Only a stuck peer reaches this limit because a session stops sending video long before it. */
#define TAILHTTP_MAX_QUEUED_BYTES  (16 * 1024 * 1024)
#define TAILHTTP_SEND_STALL_MS     30000
#define TAILHTTP_LINGER_MS         2000

struct tailhttp_upgraded_stream {
    tailhttp_conn_t *conn;
    pthread_t sender;
    pthread_mutex_t mu;
    pthread_cond_t changed;
    uint8_t *queued;
    size_t queued_len;
    size_t queued_cap;
    bool closed;
};

/* Gives up when the server stops or the peer takes nothing for TAILHTTP_SEND_STALL_MS. */
static bool send_interruptible(tailhttp_conn_t *conn, const uint8_t *data, size_t len) {
    int stalled_ms = 0;
    while (len > 0) {
        ssize_t n = send(conn->fd, data, len, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            data += n;
            len -= (size_t)n;
            stalled_ms = 0;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) return false;
        if (stalled_ms >= TAILHTTP_SEND_STALL_MS) return false;
        if (conn->srv && !atomic_load_explicit(&conn->srv->running, memory_order_relaxed)) return false;
        struct pollfd pfd = { .fd = conn->fd, .events = POLLOUT };
        if (poll(&pfd, 1, TAILHTTP_POLL_SLICE_MS) == 0) stalled_ms += TAILHTTP_POLL_SLICE_MS;
    }
    return true;
}

static void *sender_main(void *arg) {
    tailhttp_upgraded_stream_t *stream = (tailhttp_upgraded_stream_t *)arg;
    bool sent = true;
    pthread_mutex_lock(&stream->mu);
    while (sent) {
        while (!stream->closed && stream->queued_len == 0) {
            pthread_cond_wait(&stream->changed, &stream->mu);
        }
        if (stream->queued_len == 0) break;
        uint8_t *data = stream->queued;
        size_t len = stream->queued_len;
        stream->queued = NULL;
        stream->queued_len = 0;
        stream->queued_cap = 0;
        pthread_mutex_unlock(&stream->mu);
        sent = send_interruptible(stream->conn, data, len);
        free(data);
        pthread_mutex_lock(&stream->mu);
    }
    stream->closed = true;
    pthread_mutex_unlock(&stream->mu);
    shutdown(stream->conn->fd, SHUT_WR);
    return NULL;
}

static void free_stream(tailhttp_upgraded_stream_t *stream) {
    pthread_cond_destroy(&stream->changed);
    pthread_mutex_destroy(&stream->mu);
    free(stream->queued);
    free(stream);
}

tailhttp_upgraded_stream_t *tailhttp_upgrade_websocket(tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    const char *version = tailhttp_header(req, "Sec-WebSocket-Version");
    char accept_key[29];
    if (!tailhttp_wants_websocket(req) || !tailhttp_connection_has_token(req, "upgrade") ||
        !version || strcmp(version, "13") != 0 ||
        tailrtc_stream_accept_key(tailhttp_header(req, "Sec-WebSocket-Key"), accept_key) != 0) {
        static const char body[] = "{\"error\":\"WebSocket required.\"}";
        tailhttp_send_json(conn, 426, body, sizeof(body) - 1,
                           "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n");
        return NULL;
    }

    tailhttp_upgraded_stream_t *stream = (tailhttp_upgraded_stream_t *)calloc(1, sizeof(*stream));
    if (!stream) {
        tailhttp_send_error(conn, 500, "Out of memory", NULL, false);
        return NULL;
    }
    stream->conn = conn;
    pthread_mutex_init(&stream->mu, NULL);
    pthread_cond_init(&stream->changed, NULL);

    char headers[128];
    snprintf(headers, sizeof(headers),
             "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n", accept_key);
    tailhttp_send_bytes(conn, 101, NULL, NULL, 0, headers);
    conn->response_sent = true;
    conn->keep_alive = false;
    if (conn->send_failed || pthread_create(&stream->sender, NULL, sender_main, stream) != 0) {
        free_stream(stream);
        return NULL;
    }
    return stream;
}

ssize_t tailhttp_upgraded_stream_read(tailhttp_upgraded_stream_t *stream, void *buf, size_t cap, int timeout_ms) {
    ssize_t n = tailhttp_recv_more(stream->conn, buf, cap, timeout_ms);
    if (n == TAILHTTP_RECV_TIMED_OUT) return 0;
    return n > 0 ? n : -1;
}

static bool reserve_queue_locked(tailhttp_upgraded_stream_t *stream, size_t len) {
    size_t need = stream->queued_len + len;
    if (need > TAILHTTP_MAX_QUEUED_BYTES) return false;
    if (need <= stream->queued_cap) return true;
    size_t cap = stream->queued_cap ? stream->queued_cap : 65536;
    while (cap < need) cap *= 2;
    uint8_t *grown = (uint8_t *)realloc(stream->queued, cap);
    if (!grown) return false;
    stream->queued = grown;
    stream->queued_cap = cap;
    return true;
}

bool tailhttp_upgraded_stream_write(tailhttp_upgraded_stream_t *stream, const uint8_t *data, size_t len) {
    pthread_mutex_lock(&stream->mu);
    if (!stream->closed && !reserve_queue_locked(stream, len)) {
        stream->closed = true;
        stream->queued_len = 0;
    }
    bool open = !stream->closed;
    if (open) {
        memcpy(stream->queued + stream->queued_len, data, len);
        stream->queued_len += len;
    }
    pthread_cond_signal(&stream->changed);
    pthread_mutex_unlock(&stream->mu);
    return open;
}

void tailhttp_upgraded_stream_destroy(tailhttp_upgraded_stream_t *stream) {
    pthread_mutex_lock(&stream->mu);
    stream->closed = true;
    pthread_cond_signal(&stream->changed);
    pthread_mutex_unlock(&stream->mu);
    pthread_join(stream->sender, NULL);
    /* A close with unread peer bytes resets the connection and can drop the last sent bytes. */
    uint8_t unread[4096];
    int64_t deadline_ms = tailhttp_monotonic_ms() + TAILHTTP_LINGER_MS;
    int64_t left_ms = TAILHTTP_LINGER_MS;
    while (left_ms > 0 && tailhttp_recv_interruptible(stream->conn, unread, sizeof(unread), (int)left_ms) > 0) {
        left_ms = deadline_ms - tailhttp_monotonic_ms();
    }
    free_stream(stream);
}
