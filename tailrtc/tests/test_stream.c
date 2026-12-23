#include "tailrtc_internal.h"
#include "test_common.h"

#include <string.h>

typedef struct {
    uint8_t last[4096];
    size_t last_len;
    size_t last_header_len;
    int writes;
    int fail_writes;
    int connected;
    int disconnected;
    int keyframe_requests;
    int dc_opens;
    uint32_t bitrate;
    int bitrate_calls;
    uint8_t message[256];
    size_t message_len;
    int messages;
} stream_state_t;

/* Checks the WebSocket header of every write and keeps the first bytes of the frame. */
static int write_cb(void *user_data, const uint8_t *data, size_t len)
{
    stream_state_t *state = (stream_state_t *)user_data;
    if (state->fail_writes) {
        return -1;
    }
    CHECK(len >= 2u && (data[1] & 0x80u) == 0u);
    uint64_t payload_len = data[1] & 0x7Fu;
    size_t header_len = 2u;
    if (payload_len == 126u) {
        payload_len = tailrtc_rd_be16(data + 2);
        header_len = 4u;
        CHECK(payload_len >= 126u);
    } else if (payload_len == 127u) {
        payload_len = ((uint64_t)tailrtc_rd_be32(data + 2) << 32) | tailrtc_rd_be32(data + 6);
        header_len = 10u;
        CHECK(payload_len > 0xFFFFu);
    }
    CHECK(len == header_len + payload_len);
    memcpy(state->last, data, len < sizeof(state->last) ? len : sizeof(state->last));
    state->last_len = len;
    state->last_header_len = header_len;
    state->writes++;
    return 0;
}

static void on_connected_cb(void *user_data) { ((stream_state_t *)user_data)->connected++; }
static void on_disconnected_cb(void *user_data) { ((stream_state_t *)user_data)->disconnected++; }
static void on_keyframe_cb(void *user_data) { ((stream_state_t *)user_data)->keyframe_requests++; }

static void on_bitrate_cb(void *user_data, uint32_t bps)
{
    stream_state_t *state = (stream_state_t *)user_data;
    state->bitrate = bps;
    state->bitrate_calls++;
}

static void on_dc_open_cb(void *user_data, const char *label)
{
    CHECK(strcmp(label, "input") == 0);
    ((stream_state_t *)user_data)->dc_opens++;
}

static void on_dc_message_cb(void *user_data, const uint8_t *data, size_t len)
{
    stream_state_t *state = (stream_state_t *)user_data;
    CHECK(len <= sizeof(state->message));
    memcpy(state->message, data, len);
    state->message_len = len;
    state->messages++;
}

static tailrtc_t *start_session(stream_state_t *state)
{
    memset(state, 0, sizeof(*state));
    tailrtc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.user_data = state;
    cfg.on_connected = on_connected_cb;
    cfg.on_disconnected = on_disconnected_cb;
    cfg.on_request_keyframe = on_keyframe_cb;
    cfg.on_target_bitrate = on_bitrate_cb;
    cfg.on_datachannel_open = on_dc_open_cb;
    cfg.on_datachannel_message = on_dc_message_cb;
    cfg.mtu = 1200u;
    tailrtc_t *rtc = tailrtc_create(&cfg);
    CHECK(rtc != NULL);
    tailrtc_set_bitrate_limits(rtc, 300000u, 4000000u);
    tailrtc_stream_io_t io = {state, write_cb};
    CHECK(tailrtc_start_stream(rtc, &io) == 0);
    return rtc;
}

/* Builds one masked client frame with a 7-bit, 16-bit, or 64-bit length field and returns its length. */
static size_t client_frame(uint8_t *out, uint8_t first_byte, const uint8_t *payload, size_t len, size_t length_bytes)
{
    static const uint8_t mask[4] = {0x12u, 0x34u, 0x56u, 0x78u};
    size_t pos = 2u;
    out[0] = first_byte;
    if (length_bytes == 0u) {
        CHECK(len < 126u);
        out[1] = (uint8_t)(0x80u | len);
    } else if (length_bytes == 2u) {
        out[1] = 0x80u | 126u;
        tailrtc_wr_be16(out + 2, (uint16_t)len);
        pos = 4u;
    } else {
        out[1] = 0x80u | 127u;
        tailrtc_wr_be32(out + 2, (uint32_t)((uint64_t)len >> 32));
        tailrtc_wr_be32(out + 6, (uint32_t)len);
        pos = 10u;
    }
    memcpy(out + pos, mask, 4);
    pos += 4u;
    for (size_t i = 0; i < len; i++) {
        out[pos + i] = (uint8_t)(payload[i] ^ mask[i & 3u]);
    }
    return pos + len;
}

static int feed(tailrtc_t *rtc, uint8_t first_byte, const uint8_t *payload, size_t len, uint64_t now_ms)
{
    uint8_t frame[160];
    size_t frame_len = client_frame(frame, first_byte, payload, len, 0u);
    return tailrtc_stream_receive_at(rtc, frame, frame_len, now_ms);
}

static int feed_ack(tailrtc_t *rtc, uint32_t stamp, uint64_t now_ms)
{
    uint8_t ack[5] = {0x06u};
    tailrtc_wr_be32(ack + 1, stamp);
    return feed(rtc, 0x82u, ack, sizeof(ack), now_ms);
}

static uint32_t last_video_stamp(const stream_state_t *state)
{
    const uint8_t *payload = state->last + state->last_header_len;
    CHECK(state->last[0] == 0x82u && payload[0] == 0x01u);
    return tailrtc_rd_be32(payload + 2);
}

static const uint8_t k_avcc[] = {0, 0, 0, 2, 0x65, 0xAA, 0, 0, 0, 1, 0x06};

static tailrtc_video_frame_t avcc_frame(int is_keyframe)
{
    tailrtc_video_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.codec = TAILRTC_CODEC_H264;
    frame.data = k_avcc;
    frame.len = sizeof(k_avcc);
    frame.is_avcc = 1;
    frame.is_keyframe = is_keyframe;
    return frame;
}

static void test_session_flow(void)
{
    stream_state_t state;
    tailrtc_t *rtc = start_session(&state);
    tailrtc_stream_io_t io = {&state, write_cb};
    CHECK(tailrtc_start_stream(rtc, &io) < 0);
    const char *host_ip = "100.64.0.1";
    char answer[4096];
    CHECK(tailrtc_handle_offer(rtc, "v=0\r\n", &host_ip, 1u, answer, sizeof(answer)) == -2);
    uint64_t t0 = tailrtc_now_ms() + 10u;
    CHECK(state.connected == 1 && state.dc_opens == 1);
    CHECK(state.bitrate_calls == 1 && state.bitrate == 1000000u);
    tailrtc_stats_t stats;
    tailrtc_get_stats(rtc, &stats);
    CHECK(stats.connected == 1 && stats.ice_connected == 1);
    CHECK(stats.negotiated_codec == TAILRTC_CODEC_H264);

    /* AVCC frame with two NAL units; the stream must start on a keyframe. */
    static const uint8_t sps[] = {0x67, 0x64};
    static const uint8_t pps[] = {0x68};
    tailrtc_video_frame_t frame = avcc_frame(0);
    frame.sps = sps;
    frame.sps_len = sizeof(sps);
    frame.pps = pps;
    frame.pps_len = sizeof(pps);
    CHECK(tailrtc_stream_send_video(rtc, &frame, t0) == 0);
    CHECK(state.writes == 0);

    frame.is_keyframe = 1;
    CHECK(tailrtc_stream_send_video(rtc, &frame, t0) == 1);
    static const uint8_t expected_key[] = {
        0, 0, 0, 1, 0x67, 0x64, 0, 0, 0, 1, 0x68,
        0, 0, 0, 1, 0x65, 0xAA, 0, 0, 0, 1, 0x06};
    CHECK(state.last_len == 2u + 6u + sizeof(expected_key));
    CHECK(state.last[0] == 0x82u && state.last[1] == 6u + sizeof(expected_key));
    CHECK(state.last[2] == 0x01u && state.last[3] == 0x01u);
    CHECK(memcmp(state.last + 8, expected_key, sizeof(expected_key)) == 0);
    uint32_t first_stamp = last_video_stamp(&state);

    frame.is_keyframe = 0;
    CHECK(tailrtc_stream_send_video(rtc, &frame, t0 + 33u) == 1);
    CHECK(state.last[3] == 0x00u && state.last_len == 2u + 6u + sizeof(k_avcc));
    CHECK(memcmp(state.last + 8, expected_key + 11, sizeof(k_avcc)) == 0);

    static const uint8_t bad_avcc[] = {0, 0, 0, 9, 0x41};
    frame.data = bad_avcc;
    frame.len = sizeof(bad_avcc);
    CHECK(tailrtc_stream_send_video(rtc, &frame, t0 + 40u) < 0);
    frame.data = k_avcc;
    frame.len = sizeof(k_avcc);

    CHECK(tailrtc_send_datachannel(rtc, "hi", 2) == 0);
    CHECK(state.last_len == 5u && state.last[0] == 0x82u && state.last[2] == 0x02u && memcmp(state.last + 3, "hi", 2) == 0);
    static const uint8_t blob[] = {9, 8, 7};
    CHECK(tailrtc_send_datachannel_binary(rtc, blob, sizeof(blob)) == 0);
    CHECK(state.last[2] == 0x03u && memcmp(state.last + 3, blob, sizeof(blob)) == 0);

    /* One viewer message split across two reads and then one sent as two fragments. */
    static const uint8_t inbound[] = {0x03u, 'o', 'k'};
    uint8_t wire[32];
    size_t wire_len = client_frame(wire, 0x82u, inbound, sizeof(inbound), 0u);
    CHECK(tailrtc_stream_receive_at(rtc, wire, 4u, t0 + 50u) == 0);
    CHECK(state.messages == 0);
    CHECK(tailrtc_stream_receive_at(rtc, wire + 4, wire_len - 4u, t0 + 50u) == 0);
    CHECK(state.messages == 1 && state.message_len == 2u && memcmp(state.message, "ok", 2) == 0);
    CHECK(feed(rtc, 0x02u, inbound, 2u, t0 + 51u) == 0);
    CHECK(state.messages == 1);
    CHECK(feed(rtc, 0x80u, inbound + 2, 1u, t0 + 51u) == 0);
    CHECK(state.messages == 2 && state.message_len == 2u);

    static const uint8_t keyframe_request[] = {0x05u};
    CHECK(feed(rtc, 0x82u, keyframe_request, 1u, t0 + 52u) == 0);
    CHECK(state.keyframe_requests == 1);

    static const uint8_t ping[] = {'p'};
    CHECK(feed(rtc, 0x89u, ping, 1u, t0 + 53u) == 0);
    CHECK(state.last_len == 3u && state.last[0] == 0x8Au && state.last[2] == 'p');

    /* The pong for a host ping counts as a receiver report for the host's inactivity check. */
    CHECK(tailrtc_stream_ping(rtc) == 0);
    CHECK(state.last_len == 2u && state.last[0] == 0x89u);
    CHECK(feed(rtc, 0x8Au, NULL, 0u, t0 + 54u) == 0);
    tailrtc_get_stats(rtc, &stats);
    CHECK(stats.rtcp_rr_received == 1u);

    /* Steady acks at the baseline latency raise the target; a growing queue lowers it. */
    CHECK(feed_ack(rtc, first_stamp, t0 + 100u) == 0);
    uint64_t now = t0 + 100u;
    for (int i = 0; i < 40; i++) {
        now += 33u;
        CHECK(tailrtc_stream_send_video(rtc, &frame, now) == 1);
        CHECK(feed_ack(rtc, last_video_stamp(&state), now + 100u) == 0);
    }
    CHECK(state.bitrate > 1000000u);
    uint32_t raised = state.bitrate;
    for (int i = 0; i < 10; i++) {
        now += 33u;
        CHECK(tailrtc_stream_send_video(rtc, &frame, now) == 1);
        CHECK(feed_ack(rtc, last_video_stamp(&state), now + 400u) == 0);
    }
    CHECK(state.bitrate < raised);
    tailrtc_get_stats(rtc, &stats);
    CHECK(stats.rtt_ms == 400.0 && stats.target_bitrate_bps == state.bitrate);

    /* A lower limit applies at the next ack. */
    tailrtc_set_bitrate_limits(rtc, 300000u, 500000u);
    now += 33u;
    CHECK(tailrtc_stream_send_video(rtc, &frame, now) == 1);
    CHECK(feed_ack(rtc, last_video_stamp(&state), now + 250u) == 0);
    CHECK(state.bitrate == 500000u);
    tailrtc_set_bitrate_limits(rtc, 300000u, 4000000u);

    /* Frames are dropped from the time the oldest unacked frame is too late until every sent frame is acked. */
    now += 2000u;
    uint32_t before_stall = state.bitrate;
    CHECK(tailrtc_stream_send_video(rtc, &frame, now) == 1);
    uint32_t stalled_stamp = last_video_stamp(&state);
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 500u) == 1);
    uint32_t newest_stamp = last_video_stamp(&state);
    int writes_before_drop = state.writes;
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 1100u) < 0);
    frame.is_keyframe = 1;
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 1200u) < 0);
    CHECK(state.writes == writes_before_drop);
    CHECK(feed_ack(rtc, stalled_stamp, now + 1300u) == 0);
    CHECK(state.bitrate < before_stall);
    CHECK(feed_ack(rtc, newest_stamp, now + 1400u) == 0);
    frame.is_keyframe = 0;
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 1500u) == 0);
    frame.is_keyframe = 1;
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 1533u) == 1);
    tailrtc_get_stats(rtc, &stats);
    CHECK(stats.slab_drops == 4u && stats.keyframes_sent == 2u);

    /* A viewer that stops acking cannot grow the unacked queue past its capacity. */
    frame.is_keyframe = 0;
    for (int i = 0; i < 255; i++) {
        CHECK(tailrtc_stream_send_video(rtc, &frame, now + 1534u) == 1);
    }
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 1534u) < 0);

    /* An unmasked viewer frame breaks the framing and ends the stream once. */
    static const uint8_t unmasked[] = {0x82u, 0x01u, 0x05u};
    CHECK(tailrtc_stream_receive_at(rtc, unmasked, sizeof(unmasked), now + 1600u) < 0);
    CHECK(tailrtc_stream_receive_at(rtc, unmasked, sizeof(unmasked), now + 1600u) < 0);
    CHECK(state.disconnected == 1);
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 1700u) < 0);
    CHECK(tailrtc_send_datachannel(rtc, "x", 1) < 0);
    CHECK(tailrtc_stream_ping(rtc) < 0);
    tailrtc_get_stats(rtc, &stats);
    CHECK(stats.connected == 0);

    tailrtc_destroy(rtc);
}

/* Real video frames and clipboard messages need the 16-bit and 64-bit length fields. */
static void test_long_frames(void)
{
    stream_state_t state;
    tailrtc_t *rtc = start_session(&state);
    uint64_t t0 = tailrtc_now_ms() + 10u;

    static uint8_t annexb[70000];
    tailrtc_video_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.codec = TAILRTC_CODEC_H264;
    frame.data = annexb;
    frame.is_keyframe = 1;
    frame.len = 300u;
    CHECK(tailrtc_stream_send_video(rtc, &frame, t0) == 1);
    CHECK(state.last[1] == 126u && state.last_len == 4u + 6u + 300u);
    frame.len = sizeof(annexb);
    CHECK(tailrtc_stream_send_video(rtc, &frame, t0 + 33u) == 1);
    CHECK(state.last[1] == 127u && state.last_len == 10u + 6u + sizeof(annexb));
    CHECK(last_video_stamp(&state) != 0u);

    uint8_t text[201];
    uint8_t wire[256];
    memset(text, 'a', sizeof(text));
    text[0] = 0x02u;
    size_t wire_len = client_frame(wire, 0x82u, text, sizeof(text), 2u);
    CHECK(tailrtc_stream_receive_at(rtc, wire, wire_len, t0 + 40u) == 0);
    CHECK(state.messages == 1 && state.message_len == 200u && state.message[199] == 'a');
    wire_len = client_frame(wire, 0x82u, text, sizeof(text), 8u);
    CHECK(tailrtc_stream_receive_at(rtc, wire, wire_len, t0 + 41u) == 0);
    CHECK(state.messages == 2 && state.message_len == 200u);

    /* A frame that claims more than the message limit ends the stream before any buffering. */
    static const uint8_t huge[] = {0x82u, 0xFFu, 0, 0, 0, 0, 0x40u, 0, 0, 0};
    CHECK(tailrtc_stream_receive_at(rtc, huge, sizeof(huge), t0 + 42u) < 0);
    CHECK(state.disconnected == 1);
    tailrtc_destroy(rtc);
}

static void test_write_failure(void)
{
    stream_state_t state;
    tailrtc_t *rtc = start_session(&state);
    uint64_t t0 = tailrtc_now_ms() + 10u;

    tailrtc_video_frame_t frame = avcc_frame(1);
    CHECK(tailrtc_stream_send_video(rtc, &frame, t0) == 1);
    state.fail_writes = 1;
    CHECK(tailrtc_stream_send_video(rtc, &frame, t0 + 33u) < 0);
    state.fail_writes = 0;
    CHECK(tailrtc_stream_send_video(rtc, &frame, t0 + 66u) < 0);
    CHECK(tailrtc_send_datachannel(rtc, "x", 1) < 0);
    CHECK(state.writes == 1 && state.disconnected == 0);
    CHECK(feed_ack(rtc, last_video_stamp(&state), t0 + 100u) < 0);
    CHECK(state.disconnected == 1);
    tailrtc_destroy(rtc);
}

static void test_stray_continuation(void)
{
    stream_state_t state;
    tailrtc_t *rtc = start_session(&state);
    uint64_t t0 = tailrtc_now_ms() + 10u;

    static const uint8_t inbound[] = {0x03u, 'o', 'k'};
    CHECK(feed(rtc, 0x82u, inbound, sizeof(inbound), t0) == 0);
    CHECK(state.messages == 1);
    CHECK(feed(rtc, 0x80u, inbound + 1, 2u, t0 + 1u) < 0);
    CHECK(state.messages == 1 && state.disconnected == 1);
    tailrtc_destroy(rtc);
}

/* Latency that stays high at the lowest bitrate is a slower path: one drain measures the baseline again. */
static void test_slower_path(void)
{
    /* Nine frames in flight put about 300 ms between a frame and its ack. */
    enum { FRAMES = 600, IN_FLIGHT = 9 };
    static uint32_t stamps[FRAMES];
    static uint8_t sent[FRAMES];
    stream_state_t state;
    tailrtc_t *rtc = start_session(&state);
    uint64_t now = tailrtc_now_ms() + 10u;

    tailrtc_video_frame_t frame = avcc_frame(1);
    CHECK(tailrtc_stream_send_video(rtc, &frame, now) == 1);
    now += 50u;
    CHECK(feed_ack(rtc, last_video_stamp(&state), now) == 0);

    uint32_t lowest = state.bitrate;
    int keyframe_demands = 0;
    frame.is_keyframe = 0;
    for (int i = 0; i < FRAMES; i++) {
        now += 33u;
        if (i >= IN_FLIGHT && sent[i - IN_FLIGHT]) {
            CHECK(feed_ack(rtc, stamps[i - IN_FLIGHT], now) == 0);
            if (state.bitrate < lowest) {
                lowest = state.bitrate;
            }
        }
        int rc = tailrtc_stream_send_video(rtc, &frame, now);
        sent[i] = rc == 1;
        if (sent[i]) {
            stamps[i] = last_video_stamp(&state);
        }
        keyframe_demands += rc == 0;
        frame.is_keyframe = rc == 0;
    }
    CHECK(lowest == 300000u);
    CHECK(keyframe_demands == 1 && state.keyframe_requests == 1);
    CHECK(state.bitrate > 600000u);
    tailrtc_destroy(rtc);
}

/* One late ack after a still screen is not a run of congestion. */
static void test_late_ack_after_idle(void)
{
    stream_state_t state;
    tailrtc_t *rtc = start_session(&state);
    uint64_t now = tailrtc_now_ms() + 10u;

    tailrtc_video_frame_t frame = avcc_frame(1);
    CHECK(tailrtc_stream_send_video(rtc, &frame, now) == 1);
    CHECK(feed_ack(rtc, last_video_stamp(&state), now + 50u) == 0);

    now += 6000u;
    frame.is_keyframe = 0;
    CHECK(tailrtc_stream_send_video(rtc, &frame, now) == 1);
    CHECK(feed_ack(rtc, last_video_stamp(&state), now + 450u) == 0);
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 460u) == 1);
    tailrtc_destroy(rtc);
}

/* A still screen sends no frame that could end a drain. The engine asks for a keyframe once the viewer caught up. */
static void test_drain_end_requests_keyframe(void)
{
    stream_state_t state;
    tailrtc_t *rtc = start_session(&state);
    uint64_t now = tailrtc_now_ms() + 10u;

    tailrtc_video_frame_t frame = avcc_frame(1);
    CHECK(tailrtc_stream_send_video(rtc, &frame, now) == 1);
    uint32_t late_stamp = last_video_stamp(&state);
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 900u) < 0);
    CHECK(state.keyframe_requests == 0);
    CHECK(feed_ack(rtc, late_stamp, now + 1000u) == 0);
    CHECK(state.keyframe_requests == 1);
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 1010u) == 1);
    tailrtc_destroy(rtc);
}

static void test_audio(void)
{
    static const uint8_t opus[] = {0xFCu, 1u, 2u};
    static const uint8_t wire[] = {0x82u, 4u, 0x04u, 0xFCu, 1u, 2u};
    static const uint8_t large[TAILRTC_AUDIO_MAX_PAYLOAD + 1u] = {0};
    stream_state_t state;
    tailrtc_t *rtc = start_session(&state);
    uint64_t now = tailrtc_now_ms() + 10u;

    CHECK(tailrtc_send_audio_packet(rtc, opus, sizeof(opus), 960u) == 0);
    CHECK(state.last_len == sizeof(wire) && memcmp(state.last, wire, sizeof(wire)) == 0);
    CHECK(tailrtc_send_audio_packet(rtc, large, TAILRTC_AUDIO_MAX_PAYLOAD, 1920u) == 0);
    CHECK(state.last_len == 4u + 1u + TAILRTC_AUDIO_MAX_PAYLOAD);
    CHECK(tailrtc_send_audio_packet(rtc, large, sizeof(large), 2880u) < 0);
    CHECK(state.writes == 2);

    /* The sound stops with the dropped frames and returns with the last ack even when no frame follows. */
    tailrtc_video_frame_t frame = avcc_frame(1);
    CHECK(tailrtc_stream_send_video(rtc, &frame, now) == 1);
    uint32_t late_stamp = last_video_stamp(&state);
    CHECK(tailrtc_send_audio_packet(rtc, opus, sizeof(opus), 2880u) == 0);
    CHECK(tailrtc_stream_send_video(rtc, &frame, now + 900u) < 0);
    CHECK(tailrtc_send_audio_packet(rtc, opus, sizeof(opus), 3840u) < 0);
    CHECK(state.writes == 4);
    CHECK(feed_ack(rtc, late_stamp, now + 1000u) == 0);
    CHECK(tailrtc_send_audio_packet(rtc, opus, sizeof(opus), 4800u) == 0);

    state.fail_writes = 1;
    CHECK(tailrtc_send_audio_packet(rtc, opus, sizeof(opus), 5760u) < 0);
    state.fail_writes = 0;
    CHECK(tailrtc_send_audio_packet(rtc, opus, sizeof(opus), 6720u) < 0);
    CHECK(state.writes == 5);

    tailrtc_stats_t stats;
    tailrtc_get_stats(rtc, &stats);
    CHECK(stats.audio_packets_sent == 4u);
    CHECK(stats.audio_bytes_sent == 3u * sizeof(opus) + TAILRTC_AUDIO_MAX_PAYLOAD);
    CHECK(stats.frames_sent == 1u);
    tailrtc_destroy(rtc);
}

static void test_empty_message(void)
{
    stream_state_t state;
    tailrtc_t *rtc = start_session(&state);
    CHECK(feed(rtc, 0x82u, NULL, 0u, tailrtc_now_ms()) == 0);
    CHECK(state.messages == 0 && state.disconnected == 0);
    tailrtc_destroy(rtc);
}

int main(void)
{
    char accept[29];
    CHECK(tailrtc_stream_accept_key("dGhlIHNhbXBsZSBub25jZQ==", accept) == 0);
    CHECK(strcmp(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == 0);

    test_session_flow();
    test_long_frames();
    test_write_failure();
    test_stray_continuation();
    test_slower_path();
    test_late_ack_after_idle();
    test_drain_end_requests_keyframe();
    test_audio();
    test_empty_message();
    printf("test_stream passed\n");
    return 0;
}
