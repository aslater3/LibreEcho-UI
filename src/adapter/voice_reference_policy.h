#ifndef LIBREECHO_VOICE_REFERENCE_POLICY_H
#define LIBREECHO_VOICE_REFERENCE_POLICY_H

#include <stddef.h>
#include <stdint.h>

/*
 * Private policy state and numeric-only diagnostics for the opt-in fresh-edge
 * reference preservation path.  Disabled (preserve_fresh_edge == 0) by default
 * so existing behaviour remains unchanged unless explicitly opted in.
 *
 * All buffers are fixed-size and embedded inside struct le_voice_reference;
 * no heap allocation occurs in either real-time path.
 */
#define LE_VOICE_REFERENCE_MAX_SEGMENTS 32U
#define LE_VOICE_REFERENCE_DEFAULT_TIMEOUT_NS 250000000ULL

struct le_voice_reference_segment {
    uint64_t monotonic_ns;
    uint64_t duration_ns;
    uint32_t sequence;
    uint16_t remaining;
    uint8_t nonzero;
    uint8_t valid;
};

struct le_voice_reference_diag {
    uint64_t dry_frames;
    uint64_t read_nonzero_frames;
    uint64_t read_silent_programme_frames;
    uint64_t shortage_start_frames;
    uint64_t shortage_mid_frames;
    uint64_t shortage_after_last_frames;
    uint64_t edge_preserves;
    uint64_t edge_stale_prunes;
    uint64_t stale_samples_dropped;
    uint64_t inactive_packets_dropped;
    uint64_t reordered_late_packets;
    uint64_t session_resampler_resets;
    uint64_t expiry_stops;
    uint64_t aligned_starts;
    uint64_t leading_pad_samples;
    uint64_t late_samples_skipped;
};

struct le_voice_reference_edge_state {
    int preserve_fresh_edge;
    int session_open;
    int align_pending;
    size_t timed_missing;
    uint64_t freshness_timeout_ns;
    uint64_t last_active_ns;
    uint64_t last_active_duration_ns;
    uint64_t last_guard_now_ns;
    uint64_t capture_end_ns;
    unsigned int burst_active_packets;
    size_t seg_head;
    size_t seg_count;
    struct le_voice_reference_segment segments[LE_VOICE_REFERENCE_MAX_SEGMENTS];
    struct le_voice_reference_diag diag;
};

#endif
