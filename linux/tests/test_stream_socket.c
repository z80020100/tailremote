#include "capture/tr_portal_session.h"
#include "host/tr_host_internal.h"
#include "host/tr_tailscale_proxy_peer.h"
#include "wol/tr_wol.h"

#include <arpa/inet.h>
#include <netinet/in.h>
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

#define TAILNET_HOST   "Host: linux.ts.net:7443\r\n"
#define TAILNET_ORIGIN "Origin: https://linux.ts.net:7443\r\n"
#define VIEWER_IP      "X-Forwarded-For: 100.64.0.99\r\n"
#define OTHER_IP       "X-Forwarded-For: 100.64.0.98\r\n"
#define TAILNET_VIEWER TAILNET_HOST TAILNET_ORIGIN VIEWER_IP

/* What the session asked of the backends that this test replaces. */
static struct {
    tr_frame_cb on_frame;
    void *frame_userdata;
    atomic_int redraws;
    tr_packet_cb on_packet;
    void *packet_userdata;
    bool encoder_ignores_keyframe_request;
    bool keyframe_requested;
    tr_audio_pkt_cb on_sound;
    void *sound_userdata;
    atomic_int key_presses;
    atomic_int inputs_destroyed;
} g_backend;

bool tr_tailscale_is_trusted_loopback_proxy(const char *peer_ip, uint16_t peer_port, uint16_t server_port) {
    (void)peer_ip; (void)peer_port; (void)server_port;
    return true;
}

int tr_capture_list_displays(tr_display_t *out, int max_out) {
    (void)max_out;
    memset(out, 0, sizeof(*out));
    snprintf(out->id, sizeof(out->id), "test-display");
    return 1;
}
tr_capture_t *tr_capture_create(const char *display_id, int target_fps, tr_frame_cb cb, void *userdata) {
    (void)display_id; (void)target_fps;
    g_backend.on_frame = cb;
    g_backend.frame_userdata = userdata;
    return (tr_capture_t *)&g_backend;
}
void tr_capture_request_settle(tr_capture_t *cap) { (void)cap; atomic_fetch_add(&g_backend.redraws, 1); }
int tr_capture_start(tr_capture_t *cap) { (void)cap; return 0; }
void tr_capture_stop(tr_capture_t *cap) { (void)cap; }
void tr_capture_destroy(tr_capture_t *cap) { (void)cap; }
void tr_capture_set_show_cursor(tr_capture_t *cap, bool show) { (void)cap; (void)show; }
void tr_capture_set_fps(tr_capture_t *cap, int fps) { (void)cap; (void)fps; }
void tr_capture_disable_dmabuf(tr_capture_t *cap) { (void)cap; }
int tr_capture_get_drm_render_idx(const tr_capture_t *cap) { (void)cap; return 0; }
struct tr_portal_session *tr_capture_get_portal_session(tr_capture_t *cap) { (void)cap; return NULL; }
tr_capture_backend_t tr_capture_detect_backend(void) { return TR_CAPTURE_BACKEND_WLR; }
int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap, bool *out_created) {
    (void)width; (void)height; (void)fps; (void)scale; (void)out_name; (void)out_cap; (void)out_created;
    return -1;
}
int tr_capture_remove_headless(const char *name) { (void)name; return -1; }
tr_portal_vdisp_caps_t tr_portal_detect_vdisp_caps(void) { return (tr_portal_vdisp_caps_t){0}; }

tr_encoder_t *tr_encoder_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata) {
    (void)cfg;
    g_backend.on_packet = on_pkt;
    g_backend.packet_userdata = userdata;
    return (tr_encoder_t *)&g_backend;
}
int tr_encoder_encode(tr_encoder_t *enc, const tr_frame_t *frame, bool force_idr) {
    (void)enc;
    g_backend.keyframe_requested = force_idr;
    static const uint8_t nal[] = {0, 0, 0, 1, 0x65};
    const tr_encoded_pkt_t pkt = {
        .data = nal, .size = sizeof(nal), .pts_us = frame->pts_us,
        .is_keyframe = force_idr && !g_backend.encoder_ignores_keyframe_request
    };
    g_backend.on_packet(&pkt, g_backend.packet_userdata);
    return 0;
}
int tr_encoder_set_bitrate(tr_encoder_t *enc, uint32_t bitrate_bps) { (void)enc; (void)bitrate_bps; return 0; }
const char *tr_encoder_backend_name(const tr_encoder_t *enc) { (void)enc; return "test"; }
tr_codec_t tr_encoder_codec(const tr_encoder_t *enc) { (void)enc; return TR_CODEC_H264; }
bool tr_encoder_supports_hevc(void) { return false; }
void tr_encoder_destroy(tr_encoder_t *enc) { (void)enc; }

tr_audio_t *tr_audio_create(tr_audio_pkt_cb on_opus_pkt, void *userdata) {
    g_backend.sound_userdata = userdata;
    g_backend.on_sound = on_opus_pkt;
    return (tr_audio_t *)&g_backend;
}
int tr_audio_start(tr_audio_t *audio) { (void)audio; return 0; }
void tr_audio_stop(tr_audio_t *audio) { (void)audio; g_backend.on_sound = NULL; }
void tr_audio_destroy(tr_audio_t *audio) { (void)audio; }

tr_input_t *tr_input_create(void) { return NULL; }
tr_input_t *tr_input_create_for_display(const char *display_id) { (void)display_id; return (tr_input_t *)&g_backend; }
void tr_input_destroy(tr_input_t *in) { (void)in; atomic_fetch_add(&g_backend.inputs_destroyed, 1); }
void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    (void)in; (void)mods;
    if (down && strcmp(dom_code, "KeyA") == 0) atomic_fetch_add(&g_backend.key_presses, 1);
}
void tr_input_set_output(tr_input_t *in, const char *display_id) { (void)in; (void)display_id; }
void tr_input_set_portal_session(tr_input_t *in, struct tr_portal_session *portal) { (void)in; (void)portal; }
void tr_input_set_idle_inhibit(tr_input_t *in, bool active) { (void)in; (void)active; }
void tr_input_release_all(tr_input_t *in) { (void)in; }
void tr_input_text(tr_input_t *in, const char *utf8_text) { (void)in; (void)utf8_text; }
void tr_input_mouse_move(tr_input_t *in, double norm_x, double norm_y) { (void)in; (void)norm_x; (void)norm_y; }
void tr_input_mouse_button(tr_input_t *in, uint32_t button_index, bool down) { (void)in; (void)button_index; (void)down; }
void tr_input_mouse_wheel(tr_input_t *in, double dx, double dy) { (void)in; (void)dx; (void)dy; }
void tr_input_magnify(tr_input_t *in, tr_magnify_phase_t phase, bool has_pos,
                      double norm_x, double norm_y, double amount) {
    (void)in; (void)phase; (void)has_pos; (void)norm_x; (void)norm_y; (void)amount;
}

bool tr_omarchy_read_theme(tr_omarchy_theme_t *out) { (void)out; return false; }
int tr_omarchy_notify(const char *title, const char *body) { (void)title; (void)body; return -1; }
void tr_sleep_inhibit_init(tr_sleep_inhibit_t *inh) { (void)inh; }
void tr_sleep_inhibit_set(tr_sleep_inhibit_t *inh, bool active) { (void)inh; (void)active; }
tr_transfer_t *tr_transfer_create(void) { return NULL; }
void tr_transfer_destroy(tr_transfer_t *t) { (void)t; }
size_t tr_wol_active_lan_interfaces(tr_lan_iface_t *out, size_t cap) { (void)out; (void)cap; return 0; }
bool tr_update_fetch(const char *current_version, const atomic_bool *stop_flag, tr_update_info_t *out) {
    (void)current_version; (void)stop_flag; (void)out;
    return false;
}

void tr_host_write_display_json(tr_jb_t *jb, const tr_display_t *d) { (void)jb; (void)d; }
void tr_host_handle_status(tr_host_t *h, tailhttp_conn_t *c, const tailhttp_req_t *r, bool d) {
    (void)h; (void)c; (void)r; (void)d;
}
void tr_host_handle_update_install(tr_host_t *h, tailhttp_conn_t *c) { (void)h; (void)c; }
void tr_host_handle_index_html(tr_host_t *h, tailhttp_conn_t *c, const tailhttp_req_t *r,
                               bool d, bool i, const char *e) {
    (void)h; (void)c; (void)r; (void)d; (void)i; (void)e;
}
void tr_host_handle_device(tr_host_t *h, tailhttp_conn_t *c, const tailhttp_req_t *r, bool d) {
    (void)h; (void)c; (void)r; (void)d;
}
void tr_host_handle_wake(tr_host_t *h, tailhttp_conn_t *c, const tailhttp_req_t *r, bool d, bool l) {
    (void)h; (void)c; (void)r; (void)d; (void)l;
}
void tr_host_handle_peers(tr_host_t *h, tailhttp_conn_t *c, const tailhttp_req_t *r) { (void)h; (void)c; (void)r; }
void tr_host_handle_drop_target(tr_host_t *h, tailhttp_conn_t *c, const tailhttp_req_t *r) { (void)h; (void)c; (void)r; }
void tr_host_handle_clipboard(tr_host_t *h, tailhttp_conn_t *c, const tailhttp_req_t *r) { (void)h; (void)c; (void)r; }
void tr_host_handle_upload(tr_host_t *h, tailhttp_conn_t *c, const tailhttp_req_t *r) { (void)h; (void)c; (void)r; }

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

/* Masks the frame as a browser does. */
static void send_frame(int fd, uint8_t opcode, const void *payload, size_t len) {
    static const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    uint8_t frame[6 + 125];
    CHECK(len <= 125);
    frame[0] = (uint8_t)(0x80u | opcode);
    frame[1] = (uint8_t)(0x80u | len);
    memcpy(frame + 2, mask, sizeof(mask));
    for (size_t i = 0; i < len; ++i) frame[6 + i] = ((const uint8_t *)payload)[i] ^ mask[i & 3];
    send_all(fd, frame, 6 + len);
}

typedef struct {
    uint8_t opcode;
    size_t len;
    uint8_t payload[256 * 1024];
} frame_t;

static bool read_frame(int fd, frame_t *out) {
    uint8_t head[2];
    if (!read_exactly(fd, head, sizeof(head))) return false;
    out->opcode = head[0] & 0x0Fu;
    out->len = head[1];
    const size_t extended = out->len == 127 ? 8 : out->len == 126 ? 2 : 0;
    uint8_t length[8];
    if (extended) {
        if (!read_exactly(fd, length, extended)) return false;
        out->len = 0;
        for (size_t i = 0; i < extended; ++i) out->len = out->len << 8 | length[i];
    }
    CHECK(out->len <= sizeof(out->payload));
    return out->len == 0 || read_exactly(fd, out->payload, out->len);
}

static void expect_frame(int fd, uint8_t opcode, const void *payload, size_t len) {
    static frame_t frame;
    CHECK(read_frame(fd, &frame));
    CHECK(frame.opcode == opcode && frame.len == len);
    CHECK(len == 0 || memcmp(frame.payload, payload, len) == 0);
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

static tr_host_t *start_host(void) {
    const tr_host_config_t cfg = { .direct_token = "A3K9M7" };
    tr_host_t *host = tr_host_create(&cfg);
    CHECK(host);
    host->cfg.port = 0;
    host->ts.running = true;
    snprintf(host->ts.url, sizeof(host->ts.url), "https://linux.ts.net:7443");
    CHECK(tr_host_start_http(host) == 0);
    return host;
}

static void stop_host(tr_host_t *host) {
    const uint64_t start = now_ms();
    tr_host_destroy(host);
    CHECK(now_ms() - start < 5000);
}

static int session_count(tr_host_t *host) {
    int count = 0;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) count += host->sessions[i] != NULL;
    pthread_mutex_unlock(&host->mu);
    return count;
}

static http_reply_t offer(tr_host_t *host, const char *fields) {
    char body[256];
    snprintf(body, sizeof(body), "{\"displayID\":\"test-display\"%s}", fields);
    return ask_once(tailhttp_port(host->http), "POST", "/api/offer", TAILNET_VIEWER, body);
}

typedef struct {
    char id[40];
    char socket_path[96];
} session_t;

static session_t offer_stream(tr_host_t *host, const char *fields) {
    char with_transport[192];
    snprintf(with_transport, sizeof(with_transport), ",\"transport\":\"stream\"%s", fields);
    http_reply_t accepted = offer(host, with_transport);
    CHECK(accepted.status == 200);
    session_t session;
    tr_jv_t *answer = tr_json_parse(accepted.body, strlen(accepted.body));
    snprintf(session.id, sizeof(session.id), "%s", tr_jv_str(tr_jv_get(answer, "sessionID"), ""));
    CHECK(session.id[0] && !tr_jv_get(answer, "sdp"));
    tr_json_free(answer);
    snprintf(session.socket_path, sizeof(session.socket_path), "/api/sessions/%s/socket", session.id);
    return session;
}

/* Returns the connection of a viewer that opened the "input" DataChannel. */
static int open_socket(tr_host_t *host, const session_t *session) {
    int fd = connect_to(tailhttp_port(host->http));
    CHECK(ask(fd, "GET", session->socket_path, TAILNET_VIEWER HANDSHAKE, "").status == 101);
    expect_frame(fd, 0x2, "\x03\x10\x00", 3);
    return fd;
}

static void test_socket_needs_the_same_origin_and_the_owner(void) {
    tr_host_t *host = start_host();
    host->direct_http = tr_host_start_direct_listener(host, 0);
    CHECK(host->direct_http);
    const session_t session = offer_stream(host, "");
    const uint16_t tailnet = tailhttp_port(host->http);
    const uint16_t direct = tailhttp_port(host->direct_http);
    char direct_host[64], direct_viewer[256];
    snprintf(direct_host, sizeof(direct_host), "Host: 127.0.0.1:%u\r\n", (unsigned)direct);
    snprintf(direct_viewer, sizeof(direct_viewer), "%sCookie: tr_auth=A3K9M7\r\n", direct_host);

    static const char *const wrong_origins[] = {
        "", "Origin: \r\n", "Origin: null\r\n", "Origin: https://attacker.test\r\n", "Origin: http://linux.ts.net:7443\r\n"
    };
    char headers[1024];
    for (size_t i = 0; i < sizeof(wrong_origins) / sizeof(wrong_origins[0]); ++i) {
        snprintf(headers, sizeof(headers), TAILNET_HOST VIEWER_IP "%s" HANDSHAKE, wrong_origins[i]);
        CHECK(ask_once(tailnet, "GET", session.socket_path, headers, "").status == 403);
        snprintf(headers, sizeof(headers), "%s%s" HANDSHAKE, direct_viewer, wrong_origins[i]);
        CHECK(ask_once(direct, "GET", session.socket_path, headers, "").status == 403);
    }
    /* An Upgrade header in a different case must not skip the origin check. */
    CHECK(ask_once(tailnet, "GET", session.socket_path,
                   TAILNET_HOST VIEWER_IP "Origin: https://attacker.test\r\nUpgrade: WebSocket\r\n" CONNECTION VERSION KEY,
                   "").status == 403);
    snprintf(headers, sizeof(headers), "%sOrigin: http://127.0.0.1:%u\r\n" HANDSHAKE, direct_host, (unsigned)direct);
    CHECK(ask_once(direct, "GET", session.socket_path, headers, "").status == 401);

    CHECK(ask_once(tailnet, "GET", session.socket_path, TAILNET_HOST TAILNET_ORIGIN OTHER_IP HANDSHAKE, "").status == 404);
    CHECK(ask_once(tailnet, "GET", "/api/sessions/unknown/socket", TAILNET_VIEWER HANDSHAKE, "").status == 404);
    CHECK(ask_once(tailnet, "GET", session.socket_path, TAILNET_VIEWER UPGRADE CONNECTION VERSION, "").status == 426);

    const session_t webrtc = offer_stream(host, "");
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i] && strcmp(host->sessions[i]->id, webrtc.id) == 0) host->sessions[i]->stream_mode = false;
    }
    pthread_mutex_unlock(&host->mu);
    CHECK(ask_once(tailnet, "GET", webrtc.socket_path, TAILNET_VIEWER HANDSHAKE, "").status == 404);

    int fd = connect_to(tailnet);
    CHECK(ask(fd, "GET", session.socket_path, TAILNET_VIEWER "Upgrade: WebSocket\r\n" CONNECTION VERSION KEY,
              "").status == 101);
    expect_frame(fd, 0x2, "\x03\x10\x00", 3);
    CHECK(ask_once(tailnet, "GET", session.socket_path, TAILNET_VIEWER HANDSHAKE, "").status == 404);
    stop_host(host);
    CHECK(ended(fd));
}

static void test_stream_offer_needs_no_sdp(void) {
    tr_host_t *host = start_host();
    CHECK(offer(host, "").status == 400);
    CHECK(offer(host, ",\"transport\":\"carrier-pigeon\"").status == 400);

    const session_t session = offer_stream(host, "");
    int fd = open_socket(host, &session);
    char path[96];
    /* WebRTC audio cannot join a session that has no SDP. */
    snprintf(path, sizeof(path), "/api/sessions/%s/audio", session.id);
    CHECK(ask_once(tailhttp_port(host->http), "POST", path, TAILNET_VIEWER, "{\"sdp\":\"v=0\"}").status == 400);
    snprintf(path, sizeof(path), "/api/sessions/%s", session.id);
    CHECK(ask_once(tailhttp_port(host->http), "DELETE", path, TAILNET_VIEWER, "").status == 200);
    CHECK(ended(fd));
    stop_host(host);
}

static void test_stream_offer_captures_sound_only_on_request(void) {
    tr_host_t *host = start_host();
    offer_stream(host, ",\"audio\":false");
    CHECK(!g_backend.on_sound);
    const session_t session = offer_stream(host, ",\"audio\":true");
    CHECK(g_backend.on_sound);

    int fd = open_socket(host, &session);
    g_backend.on_sound((const uint8_t *)"opus", 4, 0, g_backend.sound_userdata);
    expect_frame(fd, 0x2, "\x04opus", 5);
    close(fd);
    stop_host(host);
}

static void test_socket_carries_messages_and_input(void) {
    tr_host_t *host = start_host();
    const session_t session = offer_stream(host, "");
    int fd = open_socket(host, &session);

    pthread_mutex_lock(&host->mu);
    CHECK(atomic_load(&host->sessions[0]->connected));
    CHECK(tailrtc_send_datachannel(host->sessions[0]->rtc, "hello", 5) == 0);
    pthread_mutex_unlock(&host->mu);
    expect_frame(fd, 0x2, "\x02hello", 6);

    send_frame(fd, 0x2, "\x03\x05\x00\x00\x04KeyA", 9);
    EVENTUALLY(atomic_load(&g_backend.key_presses) == 1, 5000);

    /* The input backend releases the pressed key when the host destroys it. */
    const int destroyed = atomic_load(&g_backend.inputs_destroyed);
    close(fd);
    EVENTUALLY(session_count(host) == 0 && atomic_load(&g_backend.inputs_destroyed) == destroyed + 1, 5000);
    stop_host(host);
}

static void capture_frame(void) {
    static const uint8_t pixels[640 * 480 * 4];
    const tr_frame_t frame = {
        .width = 640, .height = 480, .stride = 640 * 4, .drm_format = TR_DRM_FORMAT_XRGB8888,
        .shm_data = pixels, .shm_size = sizeof(pixels), .pts_us = (int64_t)now_ms() * 1000
    };
    g_backend.on_frame(&frame, g_backend.frame_userdata);
}

static void expect_video(int fd, bool keyframe) {
    static frame_t frame;
    CHECK(read_frame(fd, &frame));
    CHECK(frame.opcode == 0x2 && frame.len == 6 + 5 && frame.payload[0] == 0x01);
    CHECK(frame.payload[1] == (keyframe ? 0x01 : 0x00));
    CHECK(memcmp(frame.payload + 6, "\x00\x00\x00\x01\x65", 5) == 0);
}

static void test_keyframe_request_redraws_a_still_screen(void) {
    tr_host_t *host = start_host();
    const session_t session = offer_stream(host, "");
    const int redraws = atomic_load(&g_backend.redraws);
    int fd = open_socket(host, &session);
    CHECK(atomic_load(&g_backend.redraws) == redraws + 1);

    /* The host asks again until the encoder delivers the keyframe that the stream must start with. */
    g_backend.encoder_ignores_keyframe_request = true;
    capture_frame();
    CHECK(g_backend.keyframe_requested);
    g_backend.encoder_ignores_keyframe_request = false;
    capture_frame();
    expect_video(fd, true);
    capture_frame();
    expect_video(fd, false);

    send_frame(fd, 0x2, "\x05", 1);
    EVENTUALLY(atomic_load(&g_backend.redraws) == redraws + 2, 5000);
    capture_frame();
    expect_video(fd, true);

    /* A WebRTC viewer repeats the request after each redraw. Its still screen must stay still. */
    tr_session_t *viewed = host->sessions[0];
    viewed->stream_mode = false;
    /* The engine ignores a request that follows the last one within 300 ms. */
    usleep(400000);
    send_frame(fd, 0x2, "\x05", 1);
    EVENTUALLY(atomic_load(&viewed->force_idr), 5000);
    close(fd);
    stop_host(host);
    /* A redraw comes after the keyframe flag. The count is final only after the host stops. */
    CHECK(atomic_load(&g_backend.redraws) == redraws + 2);
}

static void test_replaced_session_delivers_its_last_message(void) {
    static uint8_t backlog[200 * 1024];
    static frame_t frame;
    tr_host_t *host = start_host();
    const session_t session = offer_stream(host, ",\"clientId\":\"first\"");
    int fd = open_socket(host, &session);

    /* The backlog exceeds the socket buffers and cannot leave before the viewer reads. */
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < 40; ++i) {
        CHECK(tailrtc_send_datachannel_binary(host->sessions[0]->rtc, backlog, sizeof(backlog)) == 0);
    }
    pthread_mutex_unlock(&host->mu);
    /* Lets the sender take the backlog first so that the last message still waits in the queue. */
    usleep(50000);
    const uint64_t start = now_ms();
    offer_stream(host, ",\"clientId\":\"second\"");
    CHECK(now_ms() - start < 2000 && session_count(host) == 1);

    for (int i = 0; i < 40; ++i) {
        /* Lets the host send the rest and close while the viewer still has much to read. */
        if (i == 35) usleep(100000);
        /* A viewer acks each frame that it reads while the host closes. */
        send_frame(fd, 0x2, "\x06\x00\x00\x00\x00", 5);
        CHECK(read_frame(fd, &frame) && frame.len == sizeof(backlog) + 1);
    }
    expect_frame(fd, 0x2, "\x02session-replaced", 17);
    /* The viewer must not wait until the host stops reading its last bytes. */
    const uint64_t delivered = now_ms();
    CHECK(ended(fd) && now_ms() - delivered < 1000);
    stop_host(host);
}

static void *answer_pings(void *arg) {
    const int fd = *(int *)arg;
    static frame_t frame;
    while (read_frame(fd, &frame)) {
        if (frame.opcode == 0x9) send_frame(fd, 0xA, NULL, 0);
    }
    return NULL;
}

static void test_only_a_silent_viewer_expires(void) {
    tr_host_t *host = start_host();
    const session_t answering = offer_stream(host, "");
    const session_t silent = offer_stream(host, "");
    int answering_fd = open_socket(host, &answering);
    int silent_fd = open_socket(host, &silent);
    pthread_t answers;
    CHECK(pthread_create(&answers, NULL, answer_pings, &answering_fd) == 0);

    const uint64_t start = now_ms();
    EVENTUALLY(session_count(host) == 1, 12000);
    CHECK(now_ms() - start >= 7500);
    CHECK(ended(silent_fd));
    pthread_mutex_lock(&host->mu);
    CHECK(strcmp(host->sessions[0]->id, answering.id) == 0);
    pthread_mutex_unlock(&host->mu);

    stop_host(host);
    pthread_join(answers, NULL);
    close(answering_fd);
}

int main(void) {
    setenv("TAILREMOTE_SETTINGS_PATH", "/nonexistent/settings.json", 1);
    test_handshake_hands_the_connection_to_the_handler();
    test_stalled_peer_closes_the_stream_at_the_queue_limit();
    test_socket_needs_the_same_origin_and_the_owner();
    test_stream_offer_needs_no_sdp();
    test_stream_offer_captures_sound_only_on_request();
    test_socket_carries_messages_and_input();
    test_keyframe_request_redraws_a_still_screen();
    test_replaced_session_delivers_its_last_message();
    test_only_a_silent_viewer_expires();
    puts("test_stream_socket: all tests passed");
    return 0;
}
