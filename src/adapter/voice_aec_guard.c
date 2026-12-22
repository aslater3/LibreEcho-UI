#define _POSIX_C_SOURCE 200809L

#include "voice_aec_guard.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

void le_voice_aec_guard_init(struct le_voice_aec_guard *guard,
                             const char *status_path)
{
    if (!guard)
        return;
    memset(guard, 0, sizeof(*guard));
    snprintf(guard->status_path, sizeof(guard->status_path), "%s",
             status_path ? status_path : "");
}

static void guard_log(struct le_voice_aec_guard *guard, uint64_t now_ns,
                      const char *why, unsigned int discontinuities)
{
    if (guard->last_log_ns != 0 &&
        now_ns - guard->last_log_ns < LE_VOICE_AEC_GUARD_LOG_INTERVAL_NS) {
        ++guard->suppressed_logs;
        return;
    }
    fprintf(stderr,
            "waked: %s t=%llus aec_resets=%u ref_discontinuities=%u "
            "(+%u more events since last line)\n",
            why, (unsigned long long)(now_ns / 1000000000ULL),
            guard->aec_resets, discontinuities, guard->suppressed_logs);
    guard->suppressed_logs = 0;
    guard->last_log_ns = now_ns;
}

int le_voice_aec_guard_update(struct le_voice_aec_guard *guard,
                              struct le_voice_aec *aec,
                              struct le_voice_reference *reference,
                              int reference_active,
                              uint64_t now_ns)
{
    const char *why = NULL;
    int cleared = 0;
    int preserved = 0;
    int opt_in;

    if (!guard || !aec || !reference)
        return 0;
    opt_in = le_voice_reference_preserve_fresh_edge_enabled(reference);
    if (aec->residual_enabled && (reference_active != guard->previous_active ||
                                  reference->edge.align_pending))
        le_voice_aec_clear_residual(aec);
    if (opt_in)
        le_voice_reference_note_frame_time(reference, now_ns);
    if (opt_in && !reference_active) {
        le_voice_reference_note_inactive(reference, guard->previous_active);
        if (reference->count > 0) {
            (void)le_voice_reference_prune_stale(reference, now_ns, 0);
            if (reference->count == 0)
                le_voice_reference_clear(reference);
        }
    } else if (reference_active && !guard->previous_active) {
        if (opt_in) {
            (void)le_voice_reference_prune_stale(reference, now_ns, 0);
            if (reference->count > 0) {
                ++reference->edge.diag.edge_preserves;
                preserved = 1;
            } else {
                le_voice_reference_clear(reference);
                ++guard->edge_clears;
                cleared = 1;
            }
        } else {
            /* Playback start after idle: the ring only holds stale samples
             * (nothing consumed them while idle), which would misalign the
             * reference against the echo.  The filter itself is kept: the
             * speaker-to-mic path is the same as in the previous session, so
             * its weights are a better start than a cold, unconverged one. */
            le_voice_reference_clear(reference);
            ++guard->edge_clears;
            cleared = 1;
        }
    }
    if (reference->discontinuities != guard->seen_discontinuities) {
        /* The reference already cleared its ring when it saw the gap;
         * the filter still has the old alignment. */
        guard->seen_discontinuities = reference->discontinuities;
        ++guard->discontinuity_resets;
        why = "AEC reset: reference sequence gap";
    }
    guard->previous_active = reference_active;
    if (!why) {
        if (cleared)
            guard_log(guard, now_ns,
                      "reference ring cleared at playback start (AEC kept)",
                      reference->discontinuities);
        else if (preserved)
            guard_log(guard, now_ns,
                      "fresh reference preserved at playback start (AEC kept)",
                      reference->discontinuities);
        return 0;
    }
    le_voice_aec_reset(aec);
    ++guard->aec_resets;
    guard_log(guard, now_ns, why, reference->discontinuities);
    return 1;
}

/* A read is an upper bound on capture time, not a timestamp for every
 * block in it. Advance by the PCM duration. Earlier observed tails correct
 * an overly late first anchor; occasional late reads do not move the clock.
 * Track the minimum slack over a second to follow slow oscillator drift
 * without following a single scheduling stall. No waiting or PCM history. */
static uint64_t capture_end(struct le_voice_aec_guard *g, uint64_t received,
                            size_t queued, uint64_t timeout)
{
    const uint64_t tick = 1000000000ULL / LE_VOICE_AEC_RATE;
    const uint64_t frame = tick * LE_VOICE_AEC_FRAME_SAMPLES;
    uint64_t observed, next, slack;

    if (queued > timeout / tick)
        queued = (size_t)(timeout / tick);
    observed = received > queued * tick ? received - queued * tick : 0;
    next = g->capture_ns + frame;
    if (!g->capture_ns || received < g->capture_ns || next < g->capture_ns ||
        (observed > next && observed - next > timeout)) {
        if (g->capture_ns)
            ++g->capture_reanchors;
        next = observed;
        g->slack_frames = 0;
    } else if (observed < next) {
        /* A concurrent producer can increase FIONREAD between the read
         * and queue snapshot. Do not rewind across an emitted block. */
        next = observed > g->capture_ns ? observed : g->capture_ns;
        g->slack_frames = 0;
    } else {
        slack = observed - next;
        if (!g->slack_frames || slack < g->min_slack_ns)
            g->min_slack_ns = slack;
        if (++g->slack_frames == LE_VOICE_AEC_RATE / LE_VOICE_AEC_FRAME_SAMPLES) {
            next += g->min_slack_ns < 2 * tick ? g->min_slack_ns : 2 * tick;
            g->slack_frames = 0;
        }
    }
    g->capture_ns = next;
    if (received - next > g->max_backlog_ns)
        g->max_backlog_ns = received - next;
    return next;
}

int le_voice_aec_guard_capture(struct le_voice_aec_guard *guard,
                               struct le_voice_aec *aec,
                               struct le_voice_reference *reference,
                               uint64_t received_ns, size_t queued,
                               uint64_t timeout_ns)
{
    struct le_voice_reference_edge_state *edge;
    int active;

    if (!guard || !aec || !reference)
        return 0;
    edge = &reference->edge;
    active = le_voice_reference_active(reference, received_ns, timeout_ns);

    /* Expiry, stale-packet pruning and diagnostics stay on wall time. A
     * later packet may already be queued while we process an older frame. */
    (void)le_voice_aec_guard_update(guard, aec, reference, active, received_ns);
    if (edge->preserve_fresh_edge) {
        edge->capture_end_ns = capture_end(guard, received_ns, queued, timeout_ns);
        if (active && edge->align_pending && edge->seg_count &&
            edge->capture_end_ns <= edge->segments[edge->seg_head].monotonic_ns)
            return 0;
    }
    return active;
}

void le_voice_aec_guard_status(struct le_voice_aec_guard *guard,
                               const struct le_voice_reference *reference,
                               int reference_active,
                               uint64_t aec_frames,
                               uint64_t now_ns,
                               int force)
{
    char text[LE_VOICE_AEC_GUARD_STATUS_BYTES * 2U];
    char tmp[sizeof(guard->status_path) + 8];
    FILE *file;
    int length;

    if (!guard || !reference || guard->status_path[0] == '\0')
        return;
    if (!force && guard->last_status_ns != 0 &&
        now_ns >= guard->last_status_ns &&
        now_ns - guard->last_status_ns <
            LE_VOICE_AEC_GUARD_STATUS_INTERVAL_NS)
        return;
    guard->last_status_ns = now_ns ? now_ns : 1;
    length = snprintf(text, sizeof(text),
                      "ref_packets=%u\nref_malformed=%u\n"
                      "ref_underflows=%u\nref_discontinuities=%u\n"
                      "ref_overruns=%u\nref_active=%d\naec_frames=%llu\n"
                      "aec_resets=%u\nref_edge_clears=%u\n"
                      "aec_discontinuity_resets=%u\n",
                      reference->packets, reference->malformed_packets,
                      reference->underflows, reference->discontinuities,
                      reference->overruns, reference_active ? 1 : 0,
                      (unsigned long long)aec_frames, guard->aec_resets,
                      guard->edge_clears, guard->discontinuity_resets);
    if (length <= 0 || (size_t)length >= sizeof(text))
        return;
    if (le_voice_reference_preserve_fresh_edge_enabled(reference)) {
        struct le_voice_reference_diag diag;
        int extra;

        le_voice_reference_get_diagnostics(reference, &diag);
        extra = snprintf(
            text + length, sizeof(text) - (size_t)length,
            "ref_edge_mode=1\nref_edge_preserves=%llu\n"
            "ref_stale_dropped=%llu\nref_short_start=%llu\n"
            "ref_short_mid=%llu\nref_short_tail=%llu\n"
            "ref_dry_frames=%llu\nref_silent_frames=%llu\n"
            "ref_late_dropped=%llu\nref_aligned_starts=%llu\n"
            "ref_leading_pad_samples=%llu\nref_late_samples_skipped=%llu\n"
            "capture_max_backlog_us=%llu\ncapture_reanchors=%u\n",
            (unsigned long long)diag.edge_preserves,
            (unsigned long long)diag.stale_samples_dropped,
            (unsigned long long)diag.shortage_start_frames,
            (unsigned long long)diag.shortage_mid_frames,
            (unsigned long long)diag.shortage_after_last_frames,
            (unsigned long long)diag.dry_frames,
            (unsigned long long)diag.read_silent_programme_frames,
            (unsigned long long)diag.reordered_late_packets,
            (unsigned long long)diag.aligned_starts,
            (unsigned long long)diag.leading_pad_samples,
            (unsigned long long)diag.late_samples_skipped,
            (unsigned long long)(guard->max_backlog_ns / 1000ULL),
            guard->capture_reanchors);
        if (extra <= 0 || (size_t)extra >= sizeof(text) - (size_t)length)
            return;
        length += extra;
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp", guard->status_path);
    file = fopen(tmp, "w");
    if (!file)
        return;
    {
        size_t written = fwrite(text, 1, (size_t)length, file);
        if (fclose(file) != 0 || written != (size_t)length) {
            unlink(tmp);
            return;
        }
    }
    if (rename(tmp, guard->status_path) < 0)
        unlink(tmp);
}
