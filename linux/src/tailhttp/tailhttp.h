#ifndef TAILHTTP_H
#define TAILHTTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TAILHTTP_MAX_HEADERS 64

typedef struct {
    char *name;
    char *value;
} tailhttp_header_t;

typedef struct {
    char method[16];
    char raw_target[2048];
    char path[1024];
    char query[1024];
    char peer_ip[64];
    uint16_t peer_port;
    tailhttp_header_t headers[TAILHTTP_MAX_HEADERS];
    size_t header_count;
    int64_t content_length;
    bool chunked;
    char *body;
    size_t body_len;
} tailhttp_req_t;

typedef struct tailhttp_conn tailhttp_conn_t;
typedef struct tailhttp_server tailhttp_server_t;
typedef struct tailhttp_upgraded_stream tailhttp_upgraded_stream_t;

typedef bool (*tailhttp_body_chunk_cb)(const uint8_t *data, size_t len, void *userdata);
typedef void (*tailhttp_handler_cb)(tailhttp_conn_t *conn, const tailhttp_req_t *req, void *userdata);
typedef bool (*tailhttp_is_streaming_cb)(const tailhttp_req_t *req, void *userdata);

typedef struct {
    const char *bind_addr;
    uint16_t port;
    tailhttp_handler_cb on_request;
    tailhttp_is_streaming_cb is_streaming;
    void *userdata;
} tailhttp_config_t;

tailhttp_server_t *tailhttp_create(const tailhttp_config_t *cfg);
int tailhttp_start(tailhttp_server_t *srv);
void tailhttp_stop(tailhttp_server_t *srv);
void tailhttp_destroy(tailhttp_server_t *srv);
uint16_t tailhttp_port(const tailhttp_server_t *srv);

const char *tailhttp_header(const tailhttp_req_t *req, const char *name);
bool tailhttp_query_param(const tailhttp_req_t *req, const char *key, char *out, size_t out_cap);
bool tailhttp_cookie(const tailhttp_req_t *req, const char *name, char *out, size_t out_cap);
bool tailhttp_percent_decode(const char *src, char *dst, size_t dst_cap);

int tailhttp_stream_body(tailhttp_conn_t *conn, tailhttp_body_chunk_cb cb, void *userdata);

int tailhttp_send_bytes(tailhttp_conn_t *conn, int status, const char *content_type,
                        const void *data, size_t len, const char *extra_headers);
int tailhttp_send_json(tailhttp_conn_t *conn, int status, const char *json, size_t len,
                       const char *extra_headers);
int tailhttp_send_error(tailhttp_conn_t *conn, int status, const char *message,
                        const char *code, bool auth_required);
int tailhttp_send_file(tailhttp_conn_t *conn, const char *filepath, const char *content_type,
                       const char *extra_headers);
int tailhttp_serve_static(tailhttp_conn_t *conn, const char *web_dir, const char *req_path);

bool tailhttp_wants_websocket(const tailhttp_req_t *req);
/*
 * Completes a WebSocket handshake and returns the byte stream that the connection then carries.
 * Answers 426 and returns NULL when the request is not a complete handshake.
 * The request handler must destroy the stream before it returns.
 */
tailhttp_upgraded_stream_t *tailhttp_upgrade_websocket(tailhttp_conn_t *conn, const tailhttp_req_t *req);
/* Returns the byte count, 0 when nothing arrived in time, or -1 once the stream ended. */
ssize_t tailhttp_upgraded_stream_read(tailhttp_upgraded_stream_t *stream, void *buf, size_t cap, int timeout_ms);
/* Queues bytes in call order and does not block. Closes the stream and returns false when the queue is full. */
bool tailhttp_upgraded_stream_write(tailhttp_upgraded_stream_t *stream, const uint8_t *data, size_t len);
/* Ends the stream after the queued bytes. */
void tailhttp_upgraded_stream_destroy(tailhttp_upgraded_stream_t *stream);

bool tailhttp_const_time_eq(const char *a, const char *b);
bool tailhttp_origin_matches(const char *origin_hdr, const char *expected_origin);
const char *tailhttp_mime_for_path(const char *path);

void tailhttp_pacer_session_started(void);
void tailhttp_pacer_session_ended(void);
void tailhttp_pacer_note_congestion(void);
void tailhttp_pacer_pace(tailhttp_conn_t *conn, size_t bytes, bool check_rdhup);
uint64_t tailhttp_pacer_current_cap_bps(void);

#ifdef __cplusplus
}
#endif

#endif
