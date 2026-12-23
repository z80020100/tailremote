#include "tailrtc_internal.h"

#include <stdlib.h>
#include <string.h>

#define STREAM_MSG_VIDEO 0x01u
#define STREAM_MSG_TEXT 0x02u
#define STREAM_MSG_BINARY 0x03u
#define STREAM_MSG_AUDIO 0x04u
#define STREAM_MSG_KEYFRAME_REQUEST 0x05u
#define STREAM_MSG_ACK 0x06u

#define STREAM_FLAG_KEYFRAME 0x01u
#define STREAM_FLAG_H265 0x02u

#define WS_OP_CONTINUATION 0x0u
#define WS_OP_TEXT 0x1u
#define WS_OP_BINARY 0x2u
#define WS_OP_CLOSE 0x8u
#define WS_OP_PING 0x9u
#define WS_OP_PONG 0xAu
#define WS_MAX_HEADER 14u

#define STREAM_VIDEO_HEADER 6u
#define STREAM_MAX_RX_MESSAGE (TAILRTC_SCTP_MAX_MSG_SIZE + 1u)
#define STREAM_UNACKED_SLOTS 256u
#define STREAM_DROP_QUEUE_MS 800u
#define STREAM_QUEUE_HIGH_MS 150u
#define STREAM_QUEUE_LOW_MS 50u
#define STREAM_START_BPS 1000000u
#define STREAM_BASELINE_WINDOW_MS 10000u
#define STREAM_STALL_MS 5000u

struct tailrtc_stream_s {
    tailrtc_stream_io_t io;
    tailrtc_mutex_t lock;
    uint64_t epoch_ms;
    int closed;

    uint8_t *tx;
    size_t tx_cap;
    uint8_t *rx;
    size_t rx_len;
    size_t rx_cap;
    uint8_t *msg;
    size_t msg_len;
    size_t msg_cap;
    int msg_is_binary;
    int msg_open;

    /* Send stamps of the video frames that the viewer has not acked yet. */
    uint32_t unacked[STREAM_UNACKED_SLOTS];
    uint32_t unacked_head;
    uint32_t unacked_count;
    int dropping;
    int need_keyframe;
    /* A cut waits for the next ack because the send path must not call back into the host. */
    int cut_pending;

    uint32_t target_bps;
    uint32_t base_latency_ms;
    uint64_t base_set_ms;
    uint64_t last_uncongested_ms;
    uint64_t last_decrease_ms;
    uint64_t last_increase_ms;
};

static const uint8_t k_start_code[4] = {0u, 0u, 0u, 1u};

static int reserve(uint8_t **buf, size_t *cap, size_t need)
{
    if (need <= *cap) {
        return 0;
    }
    size_t grown = *cap ? *cap : 4096u;
    while (grown < need) {
        grown *= 2u;
    }
    uint8_t *next = (uint8_t *)realloc(*buf, grown);
    if (!next) {
        return -1;
    }
    *buf = next;
    *cap = grown;
    return 0;
}

static size_t ws_header(uint8_t *out, uint8_t opcode, size_t len)
{
    out[0] = (uint8_t)(0x80u | opcode);
    if (len < 126u) {
        out[1] = (uint8_t)len;
        return 2u;
    }
    if (len <= 0xFFFFu) {
        out[1] = 126u;
        tailrtc_wr_be16(out + 2, (uint16_t)len);
        return 4u;
    }
    out[1] = 127u;
    tailrtc_wr_be32(out + 2, (uint32_t)((uint64_t)len >> 32));
    tailrtc_wr_be32(out + 6, (uint32_t)len);
    return 10u;
}

static int write_locked(tailrtc_stream_t *stream, size_t len)
{
    if (stream->io.write(stream->io.user_data, stream->tx, len) < 0) {
        stream->closed = 1;
        return -1;
    }
    return 0;
}

static int send_frame_locked(tailrtc_stream_t *stream, uint8_t opcode,
                             const uint8_t *prefix, size_t prefix_len,
                             const uint8_t *data, size_t len)
{
    if (reserve(&stream->tx, &stream->tx_cap, WS_MAX_HEADER + prefix_len + len) != 0) {
        return -1;
    }
    size_t pos = ws_header(stream->tx, opcode, prefix_len + len);
    if (prefix_len > 0u) {
        memcpy(stream->tx + pos, prefix, prefix_len);
        pos += prefix_len;
    }
    if (len > 0u) {
        memcpy(stream->tx + pos, data, len);
        pos += len;
    }
    return write_locked(stream, pos);
}

static void notify_disconnected(tailrtc_t *rtc)
{
    atomic_store_explicit(&rtc->connected, 0, memory_order_release);
    if (atomic_exchange_explicit(&rtc->disconnected_notified, 1, memory_order_acq_rel) == 0 &&
        rtc->config.on_disconnected) {
        rtc->config.on_disconnected(rtc->config.user_data);
    }
}

static uint32_t clamp_bitrate(const tailrtc_t *rtc, uint64_t bps)
{
    uint32_t min_bps = atomic_load_explicit(&rtc->desired_min_bps, memory_order_acquire);
    uint32_t max_bps = atomic_load_explicit(&rtc->desired_max_bps, memory_order_acquire);
    if (max_bps > 0u && bps > max_bps) {
        bps = max_bps;
    }
    if (bps < min_bps) {
        bps = min_bps;
    }
    return (uint32_t)bps;
}

void tailrtc_stream_free(tailrtc_stream_t *stream)
{
    if (!stream) {
        return;
    }
    tailrtc_mutex_destroy(&stream->lock);
    free(stream->tx);
    free(stream->rx);
    free(stream->msg);
    free(stream);
}

int tailrtc_stream_accept_key(const char *key, char out[29])
{
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!key || !out) {
        return -1;
    }
    size_t key_len = strlen(key);
    uint8_t input[128];
    if (key_len == 0u || key_len + sizeof(guid) - 1u > sizeof(input)) {
        return -1;
    }
    memcpy(input, key, key_len);
    memcpy(input + key_len, guid, sizeof(guid) - 1u);
    uint8_t digest[21];
    if (tailrtc_sha1(input, key_len + sizeof(guid) - 1u, digest) != 0) {
        return -1;
    }
    digest[20] = 0u;
    for (size_t i = 0; i < 7u; i++) {
        uint32_t group = ((uint32_t)digest[3u * i] << 16) | ((uint32_t)digest[3u * i + 1u] << 8) | digest[3u * i + 2u];
        out[4u * i] = alphabet[(group >> 18) & 0x3Fu];
        out[4u * i + 1u] = alphabet[(group >> 12) & 0x3Fu];
        out[4u * i + 2u] = alphabet[(group >> 6) & 0x3Fu];
        out[4u * i + 3u] = alphabet[group & 0x3Fu];
    }
    out[27] = '=';
    out[28] = '\0';
    return 0;
}

int tailrtc_start_stream(tailrtc_t *rtc, const tailrtc_stream_io_t *io)
{
    if (!rtc || !io || !io->write || rtc->has_offer ||
        atomic_load_explicit(&rtc->stream, memory_order_acquire)) {
        return -1;
    }
    tailrtc_stream_t *stream = (tailrtc_stream_t *)calloc(1, sizeof(*stream));
    if (!stream) {
        return -1;
    }
    stream->io = *io;
    stream->epoch_ms = tailrtc_now_ms();
    stream->need_keyframe = 1;
    stream->target_bps = clamp_bitrate(rtc, STREAM_START_BPS);
    tailrtc_mutex_init(&stream->lock);

    tailrtc_mutex_lock(&rtc->stats_lock);
    rtc->negotiated_codec = TAILRTC_CODEC_H264;
    rtc->target_bitrate_bps = stream->target_bps;
    rtc->available_outgoing_bitrate_bps = stream->target_bps;
    tailrtc_mutex_unlock(&rtc->stats_lock);

    atomic_store_explicit(&rtc->stream, stream, memory_order_release);
    atomic_store_explicit(&rtc->ice_connected, 1, memory_order_release);
    atomic_store_explicit(&rtc->connected, 1, memory_order_release);

    if (rtc->config.on_connected) {
        rtc->config.on_connected(rtc->config.user_data);
    }
    if (rtc->config.on_datachannel_open) {
        rtc->config.on_datachannel_open(rtc->config.user_data, "input");
    }
    tailrtc_fire_target_bitrate(rtc, stream->target_bps);
    return 0;
}

static size_t parameter_sets_len(const tailrtc_video_frame_t *frame)
{
    if (!frame->is_keyframe) {
        return 0u;
    }
    size_t len = 0u;
    if (frame->vps && frame->vps_len > 0u) {
        len += sizeof(k_start_code) + frame->vps_len;
    }
    if (frame->sps && frame->sps_len > 0u) {
        len += sizeof(k_start_code) + frame->sps_len;
    }
    if (frame->pps && frame->pps_len > 0u) {
        len += sizeof(k_start_code) + frame->pps_len;
    }
    return len;
}

static size_t put_nal(uint8_t *out, const uint8_t *nal, size_t len)
{
    if (!nal || len == 0u) {
        return 0u;
    }
    memcpy(out, k_start_code, sizeof(k_start_code));
    memcpy(out + sizeof(k_start_code), nal, len);
    return sizeof(k_start_code) + len;
}

/* Rewrites each 4-byte length prefix as a start code; the size does not change. */
static int copy_avcc_as_annexb(uint8_t *out, const uint8_t *data, size_t len)
{
    tailrtc_nal_cursor_t cursor = { data, len, 0, 1 };
    const uint8_t *nal = NULL;
    size_t nal_len = 0u;
    size_t pos = 0u;
    while (tailrtc_nal_next(&cursor, &nal, &nal_len)) {
        pos += put_nal(out + pos, nal, nal_len);
    }
    return pos == len ? 0 : -1;
}

int tailrtc_stream_send_video(tailrtc_t *rtc, const tailrtc_video_frame_t *frame, uint64_t now_ms)
{
    tailrtc_stream_t *stream = atomic_load_explicit(&rtc->stream, memory_order_acquire);
    tailrtc_mutex_lock(&stream->lock);
    if (stream->closed) {
        tailrtc_mutex_unlock(&stream->lock);
        return -1;
    }

    uint32_t stamp = (uint32_t)(now_ms - stream->epoch_ms);
    uint32_t age_ms = stream->unacked_count > 0u ? stamp - stream->unacked[stream->unacked_head] : 0u;
    if (stream->dropping && stream->unacked_count == 0u) {
        /* The pipe is empty now and the next ack gives a clean baseline. */
        stream->dropping = 0;
        stream->base_set_ms = 0u;
    } else if (!stream->dropping &&
               (age_ms > stream->base_latency_ms + STREAM_DROP_QUEUE_MS ||
                stream->unacked_count == STREAM_UNACKED_SLOTS)) {
        stream->dropping = 1;
        stream->need_keyframe = 1;
        stream->cut_pending = 1;
    }
    if (stream->dropping || (stream->need_keyframe && !frame->is_keyframe)) {
        int rc = stream->dropping ? -1 : 0;
        tailrtc_mutex_unlock(&stream->lock);
        atomic_fetch_add_explicit(&rtc->tx_slab.drops, 1u, memory_order_relaxed);
        return rc;
    }

    size_t params_len = parameter_sets_len(frame);
    size_t payload_len = STREAM_VIDEO_HEADER + params_len + frame->len;
    if (reserve(&stream->tx, &stream->tx_cap, WS_MAX_HEADER + payload_len) != 0) {
        tailrtc_mutex_unlock(&stream->lock);
        return -1;
    }
    size_t pos = ws_header(stream->tx, WS_OP_BINARY, payload_len);
    stream->tx[pos++] = STREAM_MSG_VIDEO;
    stream->tx[pos++] = (uint8_t)((frame->is_keyframe ? STREAM_FLAG_KEYFRAME : 0u) |
                                  (frame->codec == TAILRTC_CODEC_H265 ? STREAM_FLAG_H265 : 0u));
    tailrtc_wr_be32(stream->tx + pos, stamp);
    pos += 4u;
    if (params_len > 0u) {
        pos += put_nal(stream->tx + pos, frame->vps, frame->vps_len);
        pos += put_nal(stream->tx + pos, frame->sps, frame->sps_len);
        pos += put_nal(stream->tx + pos, frame->pps, frame->pps_len);
    }
    if (!frame->is_avcc) {
        memcpy(stream->tx + pos, frame->data, frame->len);
    } else if (copy_avcc_as_annexb(stream->tx + pos, frame->data, frame->len) != 0) {
        tailrtc_mutex_unlock(&stream->lock);
        return -1;
    }
    pos += frame->len;

    if (write_locked(stream, pos) != 0) {
        tailrtc_mutex_unlock(&stream->lock);
        return -1;
    }
    if (stream->unacked_count == 0u) {
        /* A frame that enters an empty pipe ends any run of congestion. */
        stream->last_uncongested_ms = now_ms;
    }
    stream->unacked[(stream->unacked_head + stream->unacked_count) % STREAM_UNACKED_SLOTS] = stamp;
    stream->unacked_count++;
    stream->need_keyframe = 0;
    tailrtc_mutex_unlock(&stream->lock);

    tailrtc_mutex_lock(&rtc->stats_lock);
    rtc->packets_sent++;
    rtc->bytes_sent += pos;
    rtc->frames_sent++;
    if (frame->is_keyframe) {
        rtc->keyframes_sent++;
    }
    tailrtc_mutex_unlock(&rtc->stats_lock);
    return 1;
}

int tailrtc_stream_send_message(tailrtc_t *rtc, const uint8_t *data, size_t len, bool is_binary)
{
    if ((!data && len > 0u) || len > TAILRTC_SCTP_MAX_MSG_SIZE) {
        return -1;
    }
    tailrtc_stream_t *stream = atomic_load_explicit(&rtc->stream, memory_order_acquire);
    uint8_t type = is_binary ? STREAM_MSG_BINARY : STREAM_MSG_TEXT;
    tailrtc_mutex_lock(&stream->lock);
    int rc = stream->closed ? -2 : send_frame_locked(stream, WS_OP_BINARY, &type, 1u, data, len);
    tailrtc_mutex_unlock(&stream->lock);
    return rc;
}

int tailrtc_stream_send_audio(tailrtc_t *rtc, const uint8_t *opus_data, size_t len)
{
    static const uint8_t type = STREAM_MSG_AUDIO;
    tailrtc_stream_t *stream = atomic_load_explicit(&rtc->stream, memory_order_acquire);
    tailrtc_mutex_lock(&stream->lock);
    /* Sound that waits behind the queued video would play too late. */
    int behind = stream->dropping && stream->unacked_count > 0u;
    int rc = stream->closed || behind ? -1 : send_frame_locked(stream, WS_OP_BINARY, &type, 1u, opus_data, len);
    tailrtc_mutex_unlock(&stream->lock);
    if (rc != 0) {
        return rc;
    }

    tailrtc_mutex_lock(&rtc->stats_lock);
    rtc->audio_packets_sent++;
    rtc->audio_bytes_sent += len;
    tailrtc_mutex_unlock(&rtc->stats_lock);
    return 0;
}

int tailrtc_stream_ping(tailrtc_t *rtc)
{
    tailrtc_stream_t *stream = rtc ? atomic_load_explicit(&rtc->stream, memory_order_acquire) : NULL;
    if (!stream) {
        return -1;
    }
    tailrtc_mutex_lock(&stream->lock);
    int rc = stream->closed ? -2 : send_frame_locked(stream, WS_OP_PING, NULL, 0u, NULL, 0u);
    tailrtc_mutex_unlock(&stream->lock);
    return rc;
}

/* Returns the bitrate to announce or 0 when the target did not change. */
static uint32_t handle_ack_locked(tailrtc_t *rtc, tailrtc_stream_t *stream, uint32_t acked, uint64_t now_ms)
{
    uint32_t stamp = (uint32_t)(now_ms - stream->epoch_ms);
    if ((int32_t)(stamp - acked) < 0) {
        return 0u;
    }
    while (stream->unacked_count > 0u &&
           (int32_t)(stream->unacked[stream->unacked_head] - acked) <= 0) {
        stream->unacked_head = (stream->unacked_head + 1u) % STREAM_UNACKED_SLOTS;
        stream->unacked_count--;
    }

    uint32_t latency_ms = stamp - acked;
    int congested = latency_ms > stream->base_latency_ms + STREAM_QUEUE_HIGH_MS;
    if (stream->base_set_ms == 0u || latency_ms < stream->base_latency_ms ||
        (!congested && now_ms - stream->base_set_ms >= STREAM_BASELINE_WINDOW_MS)) {
        stream->base_latency_ms = latency_ms;
        stream->base_set_ms = now_ms ? now_ms : 1u;
        congested = 0;
    }
    uint32_t queue_ms = latency_ms - stream->base_latency_ms;
    if (!congested) {
        stream->last_uncongested_ms = now_ms;
    } else if (!stream->dropping && now_ms >= stream->last_uncongested_ms + STREAM_STALL_MS) {
        /* Only an empty pipe tells a queue from a slower path. Drain it and measure the baseline again. */
        stream->dropping = 1;
        stream->need_keyframe = 1;
    }

    uint32_t target = clamp_bitrate(rtc, stream->target_bps);
    uint64_t decrease_gap_ms = latency_ms > 300u ? latency_ms : 300u;
    if (stream->cut_pending) {
        target = clamp_bitrate(rtc, (uint64_t)target * 7u / 10u);
        stream->cut_pending = 0;
        stream->last_decrease_ms = now_ms;
    } else if (congested && now_ms - stream->last_decrease_ms >= decrease_gap_ms) {
        target = clamp_bitrate(rtc, (uint64_t)target * 85u / 100u);
        stream->last_decrease_ms = now_ms;
    } else if (queue_ms < STREAM_QUEUE_LOW_MS && !stream->dropping &&
               now_ms - stream->last_increase_ms >= 1000u && now_ms - stream->last_decrease_ms >= 1000u) {
        target = clamp_bitrate(rtc, (uint64_t)target + target / 12u);
        stream->last_increase_ms = now_ms;
    }

    tailrtc_mutex_lock(&rtc->stats_lock);
    rtc->rtt_ms = (double)latency_ms;
    rtc->target_bitrate_bps = target;
    rtc->available_outgoing_bitrate_bps = target;
    tailrtc_mutex_unlock(&rtc->stats_lock);

    if (target == stream->target_bps) {
        return 0u;
    }
    stream->target_bps = target;
    return target;
}

typedef enum {
    STREAM_EVENT_INCOMPLETE = 0,
    STREAM_EVENT_HANDLED,
    STREAM_EVENT_MESSAGE,
    STREAM_EVENT_KEYFRAME,
    STREAM_EVENT_BITRATE,
    STREAM_EVENT_CLOSED
} stream_event_t;

/* Classifies the complete viewer message in stream->msg. */
static stream_event_t message_event_locked(tailrtc_t *rtc, tailrtc_stream_t *stream,
                                           uint64_t now_ms, uint32_t *bitrate_out)
{
    if (!stream->msg_is_binary || stream->msg_len == 0u) {
        return STREAM_EVENT_HANDLED;
    }
    uint8_t type = stream->msg[0];
    if (type == STREAM_MSG_TEXT || type == STREAM_MSG_BINARY) {
        return STREAM_EVENT_MESSAGE;
    }
    if (type == STREAM_MSG_KEYFRAME_REQUEST) {
        tailrtc_mutex_lock(&rtc->stats_lock);
        rtc->pli_count++;
        tailrtc_mutex_unlock(&rtc->stats_lock);
        return STREAM_EVENT_KEYFRAME;
    }
    if (type == STREAM_MSG_ACK && stream->msg_len == 5u) {
        *bitrate_out = handle_ack_locked(rtc, stream, tailrtc_rd_be32(stream->msg + 1), now_ms);
        if (stream->dropping && stream->unacked_count == 0u) {
            /* A still screen sends no frame that could end the drain. The host must send one. */
            return STREAM_EVENT_KEYFRAME;
        }
        return *bitrate_out > 0u ? STREAM_EVENT_BITRATE : STREAM_EVENT_HANDLED;
    }
    return STREAM_EVENT_HANDLED;
}

/* Consumes one WebSocket frame at *rx_pos. Message payloads stay in stream->msg until the next call. */
static stream_event_t next_event_locked(tailrtc_t *rtc, tailrtc_stream_t *stream, size_t *rx_pos,
                                        uint64_t now_ms, uint32_t *bitrate_out)
{
    uint8_t *rx = stream->rx + *rx_pos;
    size_t avail = stream->rx_len - *rx_pos;
    if (avail < 2u) {
        return STREAM_EVENT_INCOMPLETE;
    }
    uint8_t opcode = rx[0] & 0x0Fu;
    int fin = (rx[0] & 0x80u) != 0;
    if ((rx[1] & 0x80u) == 0u) {
        return STREAM_EVENT_CLOSED;
    }
    uint64_t payload_len = rx[1] & 0x7Fu;
    size_t header_len = 2u;
    if (payload_len == 126u) {
        if (avail < 4u) {
            return STREAM_EVENT_INCOMPLETE;
        }
        payload_len = tailrtc_rd_be16(rx + 2);
        header_len = 4u;
    } else if (payload_len == 127u) {
        if (avail < 10u) {
            return STREAM_EVENT_INCOMPLETE;
        }
        payload_len = ((uint64_t)tailrtc_rd_be32(rx + 2) << 32) | tailrtc_rd_be32(rx + 6);
        header_len = 10u;
    }
    if (payload_len > STREAM_MAX_RX_MESSAGE) {
        return STREAM_EVENT_CLOSED;
    }
    size_t len = (size_t)payload_len;
    size_t frame_len = header_len + 4u + len;
    if (avail < frame_len) {
        return STREAM_EVENT_INCOMPLETE;
    }
    const uint8_t *mask = rx + header_len;
    uint8_t *payload = rx + header_len + 4u;
    for (size_t i = 0; i < len; i++) {
        payload[i] ^= mask[i & 3u];
    }
    *rx_pos += frame_len;

    if (opcode == WS_OP_CLOSE) {
        return STREAM_EVENT_CLOSED;
    }
    if (opcode == WS_OP_PING) {
        if (len > 125u || send_frame_locked(stream, WS_OP_PONG, NULL, 0u, payload, len) != 0) {
            return STREAM_EVENT_CLOSED;
        }
        return STREAM_EVENT_HANDLED;
    }
    if (opcode == WS_OP_PONG) {
        /* A pong is the viewer's sign of life for the host's inactivity check. */
        tailrtc_mutex_lock(&rtc->stats_lock);
        rtc->rtcp_rr_received++;
        tailrtc_mutex_unlock(&rtc->stats_lock);
        return STREAM_EVENT_HANDLED;
    }
    if (opcode != WS_OP_CONTINUATION && opcode != WS_OP_TEXT && opcode != WS_OP_BINARY) {
        return STREAM_EVENT_HANDLED;
    }
    if ((opcode == WS_OP_CONTINUATION) != (stream->msg_open != 0)) {
        return STREAM_EVENT_CLOSED;
    }
    if (opcode != WS_OP_CONTINUATION) {
        stream->msg_len = 0u;
        stream->msg_is_binary = opcode == WS_OP_BINARY;
    }
    /* The extra byte keeps stream->msg allocated for an empty message. */
    if (stream->msg_len + len > STREAM_MAX_RX_MESSAGE ||
        reserve(&stream->msg, &stream->msg_cap, stream->msg_len + len + 1u) != 0) {
        return STREAM_EVENT_CLOSED;
    }
    memcpy(stream->msg + stream->msg_len, payload, len);
    stream->msg_len += len;
    stream->msg_open = !fin;
    return fin ? message_event_locked(rtc, stream, now_ms, bitrate_out) : STREAM_EVENT_HANDLED;
}

int tailrtc_stream_receive_at(tailrtc_t *rtc, const uint8_t *data, size_t len, uint64_t now_ms)
{
    tailrtc_stream_t *stream = rtc ? atomic_load_explicit(&rtc->stream, memory_order_acquire) : NULL;
    if (!stream || (!data && len > 0u)) {
        return -1;
    }
    tailrtc_mutex_lock(&stream->lock);
    if (stream->closed ||
        reserve(&stream->rx, &stream->rx_cap, stream->rx_len + len) != 0) {
        stream->closed = 1;
        tailrtc_mutex_unlock(&stream->lock);
        notify_disconnected(rtc);
        return -1;
    }
    if (len > 0u) {
        memcpy(stream->rx + stream->rx_len, data, len);
        stream->rx_len += len;
    }

    size_t rx_pos = 0u;
    for (;;) {
        uint32_t bitrate = 0u;
        stream_event_t event = next_event_locked(rtc, stream, &rx_pos, now_ms, &bitrate);
        if (event == STREAM_EVENT_INCOMPLETE) {
            break;
        }
        if (event == STREAM_EVENT_HANDLED) {
            continue;
        }
        if (event == STREAM_EVENT_CLOSED) {
            stream->closed = 1;
            tailrtc_mutex_unlock(&stream->lock);
            notify_disconnected(rtc);
            return -1;
        }
        /* Callbacks run unlocked. The payload stays valid because only this caller writes stream->msg. */
        tailrtc_mutex_unlock(&stream->lock);
        if (event == STREAM_EVENT_MESSAGE) {
            if (rtc->config.on_datachannel_message) {
                rtc->config.on_datachannel_message(rtc->config.user_data, stream->msg + 1u, stream->msg_len - 1u);
            }
        } else {
            if (bitrate > 0u) {
                tailrtc_fire_target_bitrate(rtc, bitrate);
            }
            if (event == STREAM_EVENT_KEYFRAME) {
                (void)tailrtc_fire_request_keyframe(rtc);
            }
        }
        tailrtc_mutex_lock(&stream->lock);
    }
    if (rx_pos > 0u) {
        stream->rx_len -= rx_pos;
        memmove(stream->rx, stream->rx + rx_pos, stream->rx_len);
    }
    tailrtc_mutex_unlock(&stream->lock);
    return 0;
}

int tailrtc_stream_receive(tailrtc_t *rtc, const uint8_t *data, size_t len)
{
    return tailrtc_stream_receive_at(rtc, data, len, tailrtc_now_ms());
}
