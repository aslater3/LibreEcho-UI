#define _POSIX_C_SOURCE 200809L

#include "voice_reference.h"

#include <speex/speex_resampler.h>

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

struct reference_packet {
    struct le_voice_reference_header header;
    int16_t samples[LE_VOICE_REFERENCE_MAX_PACKET_FRAMES];
};

/* One extra byte catches oversized datagrams without relying on MSG_TRUNC. */
struct reference_packet_rx {
    struct reference_packet packet;
    unsigned char overflow_sentinel;
};

typedef char le_voice_reference_header_size_must_be_40[
    sizeof(struct le_voice_reference_header) == 40 ? 1 : -1];

static void ring_clear(struct le_voice_reference *reference)
{
    reference->head = 0;
    reference->count = 0;
    reference->edge.align_pending = 0;
    reference->edge.timed_missing = 0;
    reference->edge.seg_head = 0;
    reference->edge.seg_count = 0;
}

static void segments_consume(struct le_voice_reference *reference,
                             size_t samples)
{
    while (samples > 0 && reference->edge.seg_count > 0) {
        struct le_voice_reference_segment *seg =
            &reference->edge.segments[reference->edge.seg_head];

        if (samples < seg->remaining) {
            seg->remaining = (uint16_t)(seg->remaining - samples);
            samples = 0;
        } else {
            samples -= seg->remaining;
            seg->remaining = 0;
            seg->valid = 0;
            reference->edge.seg_head =
                (reference->edge.seg_head + 1U) %
                LE_VOICE_REFERENCE_MAX_SEGMENTS;
            --reference->edge.seg_count;
        }
    }
}

static void segments_push(struct le_voice_reference *reference,
                          uint64_t monotonic_ns,
                          uint64_t duration_ns,
                          uint32_t sequence,
                          size_t sample_count,
                          int nonzero)
{
    size_t tail;
    struct le_voice_reference_segment *seg;

    if (sample_count == 0)
        return;
    if (reference->edge.seg_count == LE_VOICE_REFERENCE_MAX_SEGMENTS) {
        struct le_voice_reference_segment *oldest =
            &reference->edge.segments[reference->edge.seg_head];
        size_t drop = oldest->remaining;

        if (drop > reference->count)
            drop = reference->count;
        reference->head =
            (reference->head + drop) % LE_VOICE_REFERENCE_RING_SAMPLES;
        reference->count -= drop;
        reference->overruns += (unsigned int)drop;
        oldest->remaining = 0;
        oldest->valid = 0;
        reference->edge.seg_head =
            (reference->edge.seg_head + 1U) %
            LE_VOICE_REFERENCE_MAX_SEGMENTS;
        --reference->edge.seg_count;
    }
    tail = (reference->edge.seg_head + reference->edge.seg_count) %
           LE_VOICE_REFERENCE_MAX_SEGMENTS;
    seg = &reference->edge.segments[tail];
    seg->monotonic_ns = monotonic_ns;
    seg->duration_ns = duration_ns;
    seg->sequence = sequence;
    seg->remaining = (uint16_t)sample_count;
    seg->nonzero = nonzero ? 1U : 0U;
    seg->valid = 1U;
    ++reference->edge.seg_count;
}

static void ring_append(struct le_voice_reference *reference,
                        const int16_t *samples,
                        size_t count)
{
    size_t i;

    for (i = 0; i < count; ++i) {
        size_t tail;

        if (reference->count == LE_VOICE_REFERENCE_RING_SAMPLES) {
            reference->head =
                (reference->head + 1) % LE_VOICE_REFERENCE_RING_SAMPLES;
            --reference->count;
            ++reference->overruns;
            if (reference->edge.preserve_fresh_edge)
                segments_consume(reference, 1U);
        }
        tail = (reference->head + reference->count) %
               LE_VOICE_REFERENCE_RING_SAMPLES;
        reference->ring[tail] = samples[i];
        ++reference->count;
    }
}

static int process_packet(struct le_voice_reference *reference,
                          const struct reference_packet *packet,
                          size_t packet_bytes)
{
    int16_t downsampled[768];
    spx_uint32_t input_frames;
    spx_uint32_t output_frames =
        (spx_uint32_t)(sizeof(downsampled) / sizeof(downsampled[0]));
    size_t expected_bytes;
    int rc;

    if (packet_bytes < sizeof(packet->header) ||
        packet->header.magic != LE_VOICE_REFERENCE_MAGIC ||
        packet->header.version != LE_VOICE_REFERENCE_VERSION ||
        packet->header.header_bytes != sizeof(packet->header) ||
        packet->header.sample_rate != LE_VOICE_REFERENCE_INPUT_RATE ||
        packet->header.channels != 1 ||
        packet->header.frames == 0 ||
        packet->header.frames > LE_VOICE_REFERENCE_MAX_PACKET_FRAMES) {
        ++reference->malformed_packets;
        return -1;
    }
    expected_bytes = sizeof(packet->header) +
                     packet->header.frames * sizeof(packet->samples[0]);
    if (packet_bytes != expected_bytes) {
        ++reference->malformed_packets;
        return -1;
    }

    if (reference->edge.preserve_fresh_edge) {
        uint64_t pkt_ns = packet->header.monotonic_ns;
        uint64_t pkt_duration_ns =
            (uint64_t)packet->header.frames * 1000000000ULL /
            LE_VOICE_REFERENCE_INPUT_RATE;
        uint64_t timeout_ns = reference->edge.freshness_timeout_ns
            ? reference->edge.freshness_timeout_ns
            : LE_VOICE_REFERENCE_DEFAULT_TIMEOUT_NS;
        uint64_t gap_margin = timeout_ns / 2U;
        int new_session;
        int nonzero = 0;
        size_t i;

        if (reference->have_sequence) {
            uint32_t seq_diff =
                packet->header.sequence - reference->expected_sequence;
            int seq_is_late = (seq_diff & 0x80000000U) != 0U;

            if (seq_is_late) {
                if (reference->last_packet_ns == 0 ||
                    pkt_ns <= reference->last_packet_ns) {
                    /* Late, duplicate or reordered past packet: ignore. */
                    ++reference->edge.diag.reordered_late_packets;
                    return -1;
                }
                /* Strictly newer timestamp with rewound sequence: restart. */
                ++reference->discontinuities;
                ring_clear(reference);
                speex_resampler_reset_mem(
                    (SpeexResamplerState *)reference->resampler);
                reference->edge.session_open = 0;
                reference->edge.burst_active_packets = 0;
            } else {
                if (reference->last_packet_ns != 0 &&
                    pkt_ns < reference->last_packet_ns) {
                    ++reference->edge.diag.reordered_late_packets;
                    return -1;
                }
                if (seq_diff != 0U) {
                    ++reference->discontinuities;
                    ring_clear(reference);
                    speex_resampler_reset_mem(
                        (SpeexResamplerState *)reference->resampler);
                    reference->edge.session_open = 0;
                    reference->edge.burst_active_packets = 0;
                }
            }
        }
        reference->have_sequence = 1;
        reference->expected_sequence = packet->header.sequence + 1U;
        reference->activity_mask = packet->header.activity_mask;
        reference->last_packet_ns = pkt_ns;

        if (packet->header.activity_mask == 0) {
            if (reference->count > 0)
                reference->edge.diag.stale_samples_dropped += reference->count;
            ring_clear(reference);
            speex_resampler_reset_mem(
                (SpeexResamplerState *)reference->resampler);
            reference->edge.session_open = 0;
            reference->edge.burst_active_packets = 0;
            ++reference->edge.diag.inactive_packets_dropped;
            ++reference->packets;
            return 0;
        }

        new_session = !reference->edge.session_open;
        if (!new_session && reference->edge.last_active_ns != 0 &&
            pkt_ns > reference->edge.last_active_ns) {
            uint64_t elapsed = pkt_ns - reference->edge.last_active_ns;

            if (elapsed >
                reference->edge.last_active_duration_ns + gap_margin)
                new_session = 1;
        }
        if (new_session) {
            if (reference->count > 0)
                reference->edge.diag.stale_samples_dropped += reference->count;
            ring_clear(reference);
            speex_resampler_reset_mem(
                (SpeexResamplerState *)reference->resampler);
            ++reference->edge.diag.session_resampler_resets;
            reference->edge.session_open = 1;
            reference->edge.align_pending = 1;
            reference->edge.burst_active_packets = 0;
        }

        input_frames = packet->header.frames;
        rc = speex_resampler_process_int(
            (SpeexResamplerState *)reference->resampler, 0,
            packet->samples, &input_frames, downsampled, &output_frames);
        if (rc != RESAMPLER_ERR_SUCCESS ||
            input_frames != packet->header.frames) {
            ++reference->malformed_packets;
            return -1;
        }
        for (i = 0; i < (size_t)output_frames; ++i) {
            if (downsampled[i] != 0) {
                nonzero = 1;
                break;
            }
        }
        ring_append(reference, downsampled, output_frames);
        segments_push(reference, pkt_ns, pkt_duration_ns,
                      packet->header.sequence, output_frames, nonzero);
        reference->edge.last_active_ns = pkt_ns;
        reference->edge.last_active_duration_ns = pkt_duration_ns;
        ++reference->edge.burst_active_packets;
        ++reference->packets;
        return 0;
    }

    if (reference->have_sequence &&
        packet->header.sequence != reference->expected_sequence) {
        ++reference->discontinuities;
        ring_clear(reference);
        speex_resampler_reset_mem(
            (SpeexResamplerState *)reference->resampler);
    }
    reference->have_sequence = 1;
    reference->expected_sequence = packet->header.sequence + 1U;
    reference->activity_mask = packet->header.activity_mask;
    reference->last_packet_ns = packet->header.monotonic_ns;

    input_frames = packet->header.frames;
    rc = speex_resampler_process_int(
        (SpeexResamplerState *)reference->resampler, 0,
        packet->samples, &input_frames, downsampled, &output_frames);
    if (rc != RESAMPLER_ERR_SUCCESS ||
        input_frames != packet->header.frames) {
        ++reference->malformed_packets;
        return -1;
    }
    ring_append(reference, downsampled, output_frames);
    ++reference->packets;
    return 0;
}

int le_voice_reference_open(struct le_voice_reference *reference,
                            const char *socket_path)
{
    struct sockaddr_un address;
    SpeexResamplerState *resampler;
    int resampler_error = RESAMPLER_ERR_SUCCESS;
    int receive_buffer = 131072;
    int flags;
    size_t path_length;

    if (!reference || !socket_path)
        return -1;
    path_length = strlen(socket_path);
    if (path_length == 0 ||
        path_length >= sizeof(reference->socket_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memset(reference, 0, sizeof(*reference));
    reference->fd = -1;
    strcpy(reference->socket_path, socket_path);
    resampler = speex_resampler_init(
        1, LE_VOICE_REFERENCE_INPUT_RATE,
        LE_VOICE_REFERENCE_OUTPUT_RATE, 3, &resampler_error);
    if (!resampler || resampler_error != RESAMPLER_ERR_SUCCESS)
        return -1;
    reference->resampler = resampler;
    reference->fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (reference->fd < 0)
        goto fail;
    (void)setsockopt(reference->fd, SOL_SOCKET, SO_RCVBUF,
                     &receive_buffer, sizeof(receive_buffer));
    flags = fcntl(reference->fd, F_GETFL, 0);
    if (flags < 0 ||
        fcntl(reference->fd, F_SETFL, flags | O_NONBLOCK) < 0)
        goto fail;
    flags = fcntl(reference->fd, F_GETFD, 0);
    if (flags >= 0)
        (void)fcntl(reference->fd, F_SETFD, flags | FD_CLOEXEC);

    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, socket_path);
    unlink(socket_path);
    if (bind(reference->fd, (struct sockaddr *)&address,
             (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                         path_length + 1U)) < 0)
        goto fail;
    return 0;

fail:
    le_voice_reference_close(reference);
    return -1;
}

int le_voice_reference_fd(const struct le_voice_reference *reference)
{
    return reference ? reference->fd : -1;
}

int le_voice_reference_drain(struct le_voice_reference *reference)
{
    int processed = 0;
    unsigned int budget = 256U;

    if (!reference || reference->fd < 0)
        return -1;
    while (budget-- > 0U) {
        struct reference_packet_rx rx;
        ssize_t received = recv(reference->fd, &rx, sizeof(rx),
                                MSG_DONTWAIT);

        if (received < 0 && errno == EINTR) {
            ++budget;
            continue;
        }
        if (received < 0 &&
            (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        if (received < 0)
            return -1;
        if ((size_t)received > sizeof(rx.packet)) {
            ++reference->malformed_packets;
            continue;
        }
        if (process_packet(reference, &rx.packet, (size_t)received) == 0)
            ++processed;
    }
    return processed;
}

void le_voice_reference_read(struct le_voice_reference *reference,
                             int16_t *output,
                             size_t samples)
{
    size_t copied = 0;

    if (!reference || !output)
        return;
    while (copied < samples && reference->count > 0) {
        output[copied++] = reference->ring[reference->head];
        reference->head =
            (reference->head + 1) % LE_VOICE_REFERENCE_RING_SAMPLES;
        --reference->count;
    }
    if (reference->edge.preserve_fresh_edge && copied > 0)
        segments_consume(reference, copied);
    if (copied < samples) {
        memset(output + copied, 0,
               (samples - copied) * sizeof(output[0]));
        ++reference->underflows;
        if (reference->edge.preserve_fresh_edge) {
            uint64_t now_ns = reference->edge.last_guard_now_ns;
            uint64_t end_ns = reference->edge.last_active_ns +
                              reference->edge.last_active_duration_ns;

            if (reference->edge.last_active_ns == 0)
                ++reference->edge.diag.shortage_start_frames;
            else if (now_ns >= end_ns)
                ++reference->edge.diag.shortage_after_last_frames;
            else if (reference->edge.burst_active_packets <= 1U)
                ++reference->edge.diag.shortage_start_frames;
            else
                ++reference->edge.diag.shortage_mid_frames;
        }
    } else if (reference->edge.preserve_fresh_edge) {
        size_t i;
        int nonzero = 0;

        for (i = 0; i < samples; ++i) {
            if (output[i] != 0) {
                nonzero = 1;
                break;
            }
        }
        if (nonzero)
            ++reference->edge.diag.read_nonzero_frames;
        else
            ++reference->edge.diag.read_silent_programme_frames;
    }
}

void le_voice_reference_read_frame(struct le_voice_reference *reference,
                                   int16_t *output, size_t samples)
{
    size_t pad = 0;

    if (!reference || !output || !samples)
        return;
    if (reference->edge.preserve_fresh_edge) {
        struct le_voice_reference_edge_state *edge = &reference->edge;
        uint64_t now = edge->capture_end_ns ? edge->capture_end_ns
                                            : edge->last_guard_now_ns;

        (void)le_voice_reference_prune_stale(reference, edge->last_guard_now_ns, 0);
        if ((edge->align_pending || edge->timed_missing) && edge->seg_count) {
            const struct le_voice_reference_segment *first =
                &edge->segments[edge->seg_head];
            uint64_t age = now >= first->monotonic_ns ? now - first->monotonic_ns : 0;

            /* The mic block ENDS at now. A packet published part-way
             * through that block cannot fill its beginning. Anchor to
             * the render clock once, then follow ordered resampled PCM.
             * Padding the tail of a later short read instead would move
             * the echo path after the filter has already learned it.
             * No mic buffering and no wait for the next datagram. */
            if (age < 1000000000ULL) {
                size_t elapsed = (size_t)((age * LE_VOICE_REFERENCE_OUTPUT_RATE
                                           + 500000000ULL) / 1000000000ULL);
                if (elapsed < samples) {
                    pad = samples - elapsed;
                } else if (edge->timed_missing ||
                           (edge->capture_end_ns && edge->align_pending)) {
                    /* On late start the preceding mic blocks went out dry.
                     * During playback skip at most the measured hole. */
                    size_t skip = elapsed - samples;
                    if (!edge->align_pending && skip > edge->timed_missing)
                        skip = edge->timed_missing;
                    if (skip > reference->count)
                        skip = reference->count;
                    reference->head = (reference->head + skip) %
                                      LE_VOICE_REFERENCE_RING_SAMPLES;
                    reference->count -= skip;
                    segments_consume(reference, skip);
                    edge->diag.late_samples_skipped += skip;
                }
            }
            if (edge->align_pending) {
                ++edge->diag.aligned_starts;
                edge->diag.leading_pad_samples += pad;
            }
            edge->align_pending = 0;
            edge->timed_missing = 0;
            if (pad)
                memset(output, 0, pad * sizeof(*output));
        }
    }
    if (pad < samples) {
        size_t need = samples - pad;
        if (reference->edge.preserve_fresh_edge && need > reference->count) {
            size_t room = LE_VOICE_REFERENCE_RING_SAMPLES -
                          reference->edge.timed_missing;
            size_t shortage = need - reference->count;
            reference->edge.timed_missing += shortage < room ? shortage : room;
        }
        le_voice_reference_read(reference, output + pad, need);
    }
}

void le_voice_reference_clear(struct le_voice_reference *reference)
{
    if (!reference)
        return;
    ring_clear(reference);
    reference->edge.session_open = 0;
    reference->edge.burst_active_packets = 0;
    if (reference->resampler)
        speex_resampler_reset_mem(
            (SpeexResamplerState *)reference->resampler);
}

int le_voice_reference_active(const struct le_voice_reference *reference,
                              uint64_t now_ns,
                              uint64_t timeout_ns)
{
    return reference && reference->activity_mask != 0 &&
           reference->last_packet_ns != 0 &&
           now_ns >= reference->last_packet_ns &&
           now_ns - reference->last_packet_ns <= timeout_ns;
}

void le_voice_reference_close(struct le_voice_reference *reference)
{
    if (!reference)
        return;
    if (reference->fd >= 0)
        close(reference->fd);
    if (reference->socket_path[0] != '\0')
        unlink(reference->socket_path);
    if (reference->resampler)
        speex_resampler_destroy(
            (SpeexResamplerState *)reference->resampler);
    reference->fd = -1;
    reference->resampler = NULL;
}

void le_voice_reference_set_preserve_fresh_edge(
    struct le_voice_reference *reference,
    int enabled,
    uint64_t freshness_timeout_ns)
{
    if (!reference)
        return;
    if (reference->edge.preserve_fresh_edge != (enabled != 0))
        le_voice_reference_clear(reference);
    reference->edge.preserve_fresh_edge = enabled ? 1 : 0;
    reference->edge.freshness_timeout_ns = freshness_timeout_ns
        ? freshness_timeout_ns
        : LE_VOICE_REFERENCE_DEFAULT_TIMEOUT_NS;
    if (!reference->edge.preserve_fresh_edge) {
        reference->edge.seg_head = 0;
        reference->edge.seg_count = 0;
        reference->edge.session_open = 0;
        reference->edge.burst_active_packets = 0;
    }
}

int le_voice_reference_preserve_fresh_edge_enabled(
    const struct le_voice_reference *reference)
{
    return reference && reference->edge.preserve_fresh_edge != 0;
}

size_t le_voice_reference_prune_stale(struct le_voice_reference *reference,
                                      uint64_t now_ns,
                                      uint64_t timeout_ns)
{
    size_t dropped = 0;
    uint64_t limit;

    if (!reference || !reference->edge.preserve_fresh_edge)
        return 0;
    limit = timeout_ns
        ? timeout_ns
        : (reference->edge.freshness_timeout_ns
               ? reference->edge.freshness_timeout_ns
               : LE_VOICE_REFERENCE_DEFAULT_TIMEOUT_NS);
    while (reference->edge.seg_count > 0) {
        struct le_voice_reference_segment *seg =
            &reference->edge.segments[reference->edge.seg_head];
        int fresh = seg->valid && seg->monotonic_ns != 0 &&
                    now_ns >= seg->monotonic_ns &&
                    (now_ns - seg->monotonic_ns) <= limit;

        if (fresh)
            break;
        {
            size_t rem = seg->remaining;

            if (rem > reference->count)
                rem = reference->count;
            reference->head =
                (reference->head + rem) % LE_VOICE_REFERENCE_RING_SAMPLES;
            reference->count -= rem;
            dropped += rem;
        }
        seg->remaining = 0;
        seg->valid = 0;
        reference->edge.seg_head =
            (reference->edge.seg_head + 1U) %
            LE_VOICE_REFERENCE_MAX_SEGMENTS;
        --reference->edge.seg_count;
    }
    if (dropped > 0) {
        reference->edge.diag.stale_samples_dropped += dropped;
        ++reference->edge.diag.edge_stale_prunes;
    }
    return dropped;
}

void le_voice_reference_note_inactive(struct le_voice_reference *reference,
                                      int expired)
{
    if (!reference || !reference->edge.preserve_fresh_edge)
        return;
    if (expired && reference->edge.session_open) {
        ++reference->edge.diag.expiry_stops;
        if (reference->count > 0)
            reference->edge.diag.stale_samples_dropped += reference->count;
        le_voice_reference_clear(reference);
    }
    ++reference->edge.diag.dry_frames;
}

void le_voice_reference_note_frame_time(struct le_voice_reference *reference,
                                        uint64_t now_ns)
{
    if (!reference || !reference->edge.preserve_fresh_edge)
        return;
    reference->edge.last_guard_now_ns = now_ns;
    reference->edge.capture_end_ns = 0;
}

void le_voice_reference_get_diagnostics(
    const struct le_voice_reference *reference,
    struct le_voice_reference_diag *out)
{
    if (!out)
        return;
    if (!reference) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = reference->edge.diag;
}
