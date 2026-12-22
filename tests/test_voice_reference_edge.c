#define _POSIX_C_SOURCE 200809L

/*
 * Discriminating tests for the opt-in fresh-edge reference preservation path.
 * Uses the real candidate voice_reference.c, voice_aec_guard.c, voice_aec.c,
 * voice_dsp.c, Speex resampler, Speex AEC, and AF_UNIX SOCK_DGRAM sockets.
 */

#include "adapter/voice_aec.h"
#include "adapter/voice_aec_guard.h"
#include "adapter/voice_dsp.h"
#include "adapter/voice_reference.h"

#include <speex/speex_resampler.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define TIMEOUT_NS 250000000ULL
#define FRAME_SAMPLES LE_VOICE_AEC_FRAME_SAMPLES

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s (errno=%d)\n", \
                __FILE__, __LINE__, #cond, errno); \
        exit(1); \
    } \
} while (0)

struct test_parcel {
    struct le_voice_reference_header h;
    int16_t pcm[LE_VOICE_REFERENCE_MAX_PACKET_FRAMES];
};

static void make_tmp_path(char *out, size_t size, const char *name)
{
    const char *tmp = getenv("TMPDIR");
    int n;

    if (!tmp || !tmp[0])
        tmp = "/tmp";
    n = snprintf(out, size, "%s/vr_%ld_%s", tmp, (long)getpid(), name);
    CHECK(n > 0 && (size_t)n < size);
}

static void send_parcel(int fd, const char *path, const struct test_parcel *p,
                        size_t bytes)
{
    struct sockaddr_un addr;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, path);
    CHECK(sendto(fd, p, bytes, 0, (const struct sockaddr *)&addr,
                 (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                             strlen(path) + 1U)) == (ssize_t)bytes);
}

static void fill_header(struct le_voice_reference_header *h,
                        uint32_t seq, uint16_t frames, uint32_t mask,
                        uint64_t render_sample, uint64_t mono_ns)
{
    memset(h, 0, sizeof(*h));
    h->magic = LE_VOICE_REFERENCE_MAGIC;
    h->version = LE_VOICE_REFERENCE_VERSION;
    h->header_bytes = sizeof(*h);
    h->sequence = seq;
    h->sample_rate = LE_VOICE_REFERENCE_INPUT_RATE;
    h->channels = 1;
    h->frames = frames;
    h->activity_mask = mask;
    h->render_sample = render_sample;
    h->monotonic_ns = mono_ns;
}

static size_t reference_resample(const int16_t *in, size_t in_frames,
                                 int16_t *out, size_t out_cap)
{
    int err = RESAMPLER_ERR_SUCCESS;
    SpeexResamplerState *st = speex_resampler_init(
        1, LE_VOICE_REFERENCE_INPUT_RATE, LE_VOICE_REFERENCE_OUTPUT_RATE,
        3, &err);
    spx_uint32_t in_len = (spx_uint32_t)in_frames;
    spx_uint32_t out_len = (spx_uint32_t)out_cap;

    CHECK(st != NULL && err == RESAMPLER_ERR_SUCCESS);
    CHECK(speex_resampler_process_int(st, 0, in, &in_len, out, &out_len) ==
          RESAMPLER_ERR_SUCCESS);
    CHECK(in_len == (spx_uint32_t)in_frames);
    speex_resampler_destroy(st);
    return (size_t)out_len;
}

struct probe_result {
    size_t before_guard;
    size_t after_guard;
    unsigned int first_nonzero;
    unsigned int active_reads;
    unsigned int misses;
    unsigned int before_second;
    unsigned int remaining_program;
    unsigned int after_nominal_end;
    unsigned int edge_clears;
    unsigned int aec_resets;
    struct le_voice_reference_diag diag;
    int16_t first_block[800];
};

static struct probe_result run_probe(unsigned int span, unsigned int packets,
                                     unsigned int phase_ms, unsigned int stale,
                                     unsigned int stop_marker, int opt_in)
{
    static struct le_voice_reference r;
    struct le_voice_aec_guard g;
    struct le_voice_aec a;
    struct test_parcel q;
    struct probe_result res;
    char sock[108];
    const uint64_t epoch = 5000000000ULL;
    int fd;
    size_t bytes = sizeof(q.h) + span * sizeof(int16_t);
    unsigned int n = 0, step, j, k;
    int16_t mic[FRAME_SAMPLES] = {0};
    int16_t out[FRAME_SAMPLES] = {0};
    int16_t clean[FRAME_SAMPLES] = {0};

    memset(&res, 0, sizeof(res));
    make_tmp_path(sock, sizeof(sock), "p.s");
    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    CHECK(le_voice_reference_open(&r, sock) == 0);
    if (opt_in)
        le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    le_voice_aec_guard_init(&g, "");

    for (j = 0; j < stale; ++j) {
        fill_header(&q.h, j, (uint16_t)span, 0, (uint64_t)j * span,
                    epoch - 1000000000ULL);
        for (k = 0; k < span; ++k)
            q.pcm[k] = -4000;
        send_parcel(fd, sock, &q, bytes);
        CHECK(le_voice_reference_drain(&r) == 1);
    }

    for (step = 0; step < 2000U; ++step) {
        uint64_t at = epoch + (uint64_t)phase_ms * 1000000ULL +
                      (uint64_t)step * 10000000ULL;
        int active;
        unsigned int old_uf;

        while (n < packets + stop_marker &&
               epoch + (uint64_t)n * span * 1000000000ULL / 48000ULL <= at) {
            fill_header(&q.h, n + stale, (uint16_t)span,
                        n < packets ? 1U : 0U,
                        (uint64_t)(n + stale) * span,
                        epoch + (uint64_t)n * span * 1000000000ULL / 48000ULL);
            for (k = 0; k < span; ++k)
                q.pcm[k] = n < packets ? (int16_t)(1200 + (int)(k % 37U) * 20)
                                       : 0;
            send_parcel(fd, sock, &q, bytes);
            ++n;
        }
        CHECK(le_voice_reference_drain(&r) >= 0);
        active = le_voice_reference_active(&r, at, TIMEOUT_NS);
        if (step == 0U)
            res.before_guard = r.count;
        (void)le_voice_aec_guard_update(&g, &a, &r, active, at);
        if (step == 0U)
            res.after_guard = r.count;
        if (!active) {
            CHECK(n == packets + stop_marker);
            break;
        }
        old_uf = r.underflows;
        le_voice_reference_read(&r, out, FRAME_SAMPLES);
        le_voice_aec_process(&a, mic, out, clean);
        ++res.active_reads;
        if (step < 5U)
            memcpy(res.first_block + step * FRAME_SAMPLES, out, sizeof(out));
        if (step == 0U) {
            for (k = 0; k < FRAME_SAMPLES; ++k)
                res.first_nonzero += (out[k] != 0) ? 1U : 0U;
        }
        if (old_uf != r.underflows) {
            if ((at - epoch) * 48000ULL >=
                (uint64_t)packets * span * 1000000000ULL)
                ++res.after_nominal_end;
            else if (n <= 1U)
                ++res.before_second;
            else
                ++res.remaining_program;
        }
    }
    CHECK(step < 2000U);
    CHECK(r.discontinuities == 0U && r.malformed_packets == 0U);
    CHECK(r.packets == packets + stale + stop_marker);
    res.misses = r.underflows;
    res.edge_clears = g.edge_clears;
    res.aec_resets = g.aec_resets;
    le_voice_reference_get_diagnostics(&r, &res.diag);

    le_voice_reference_close(&r);
    le_voice_aec_destroy(&a);
    close(fd);
    return res;
}

/* T1: Real one-packet control fails while opt-in delivers exact ordered PCM. */
static void test_t1_one_packet_control_vs_optin(void)
{
    struct probe_result ctrl = run_probe(2048U, 1U, 0U, 0U, 0U, 0);
    struct probe_result opt = run_probe(2048U, 1U, 0U, 0U, 0U, 1);
    int16_t raw_in[2048];
    int16_t expected[768];
    size_t expected_len, k;

    for (k = 0; k < 2048U; ++k)
        raw_in[k] = (int16_t)(1200 + (int)(k % 37U) * 20);
    expected_len = reference_resample(raw_in, 2048U, expected, 768U);
    CHECK(expected_len == 683U);

    /* Unmodified control MUST fail to deliver nonzero reference. */
    CHECK(ctrl.before_guard == 683U);
    CHECK(ctrl.after_guard == 0U);
    CHECK(ctrl.first_nonzero == 0U);
    CHECK(ctrl.active_reads == 26U && ctrl.misses == 26U);
    CHECK(ctrl.before_second == 5U && ctrl.after_nominal_end == 21U);
    CHECK(ctrl.edge_clears == 1U);

    /* Opt-in MUST preserve all 683 samples in exact bit-identical order. */
    CHECK(opt.before_guard == 683U);
    CHECK(opt.after_guard == 683U);
    CHECK(opt.first_nonzero >= 150U);
    CHECK(opt.active_reads == 26U && opt.misses == 22U);
    CHECK(opt.before_second == 1U && opt.after_nominal_end == 21U);
    CHECK(opt.aec_resets == 0U);
    CHECK(opt.diag.edge_preserves == 1U);
    CHECK(opt.diag.read_nonzero_frames == 4U);
    CHECK(opt.diag.shortage_start_frames == 1U);
    CHECK(opt.diag.shortage_mid_frames == 0U);
    CHECK(opt.diag.shortage_after_last_frames == 21U);
    CHECK(opt.diag.shortage_start_frames + opt.diag.shortage_mid_frames +
          opt.diag.shortage_after_last_frames == opt.misses);
    CHECK(opt.diag.dry_frames == 1U);
    CHECK(opt.diag.expiry_stops == 1U);
    for (k = 0; k < expected_len; ++k)
        CHECK(opt.first_block[k] == expected[k]);
    for (k = expected_len; k < 800U; ++k)
        CHECK(opt.first_block[k] == 0);
    puts("T1 ok: one-packet control fails (0 nz), opt-in delivers exact 683 samples");
}

/* T2: Phase sweep 0..9 ms, explicit stop marker, and 1024-frame period. */
static void test_t2_phase_sweep_and_periods(void)
{
    unsigned int ph;
    struct probe_result stop_r, p1024;

    for (ph = 0; ph <= 9U; ++ph) {
        struct probe_result r = run_probe(2048U, 32U, ph, 0U, 0U, 1);

        CHECK(r.before_guard == 683U && r.after_guard == 683U);
        CHECK(r.first_nonzero >= 150U);
        CHECK(r.before_second <= 1U);
        if (ph >= 3U)
            CHECK(r.before_second == 0U);
        CHECK(r.diag.shortage_after_last_frames >= 20U &&
              r.diag.shortage_after_last_frames <= 21U);
        CHECK(r.diag.shortage_start_frames + r.diag.shortage_mid_frames +
              r.diag.shortage_after_last_frames == r.misses);
        CHECK(r.diag.edge_preserves == 1U);
        CHECK(r.aec_resets == 0U);
    }

    /* Explicit activity_mask=0 stop eliminates end-of-stream tail misses. */
    stop_r = run_probe(2048U, 32U, 0U, 0U, 1U, 1);
    CHECK(stop_r.first_nonzero >= 150U);
    CHECK(stop_r.after_nominal_end == 0U);
    CHECK(stop_r.diag.shortage_after_last_frames == 0U);
    CHECK(stop_r.diag.inactive_packets_dropped == 1U);
    CHECK(stop_r.diag.expiry_stops == 0U);
    CHECK(stop_r.diag.dry_frames == 1U);

    /* 1024-frame period (64 packets). */
    p1024 = run_probe(1024U, 64U, 0U, 0U, 0U, 1);
    CHECK(p1024.before_guard == 342U && p1024.after_guard == 342U);
    CHECK(p1024.first_nonzero >= 150U);
    CHECK(p1024.diag.shortage_after_last_frames >= 22U);
    CHECK(p1024.diag.edge_preserves == 1U);
    puts("T2 ok: phase sweep 0..9 ms, stop marker separation, 1024-frame period");
}

/* T3: Stale prefix rejection (inactive & expired) + clean resampler history. */
static void test_t3_stale_rejection_and_resampler_cleanliness(void)
{
    static struct le_voice_reference r;
    struct le_voice_aec_guard g;
    struct le_voice_aec a;
    struct test_parcel q;
    struct le_voice_reference_diag diag;
    char sock[108];
    const uint64_t epoch = 5000000000ULL;
    size_t bytes = sizeof(q.h) + 2048U * sizeof(int16_t);
    int16_t fresh_in[2048], expected[768], out[FRAME_SAMPLES];
    size_t exp_len, k;
    int fd;

    for (k = 0; k < 2048U; ++k)
        fresh_in[k] = (int16_t)(1200 + (int)(k % 37U) * 20);
    exp_len = reference_resample(fresh_in, 2048U, expected, 768U);
    CHECK(exp_len == 683U);

    /* 3a: Stale inactive packet (activity_mask=0, -4000) before fresh active. */
    {
        struct probe_result res = run_probe(2048U, 1U, 0U, 1U, 0U, 1);

        CHECK(res.after_guard == 683U);
        CHECK(res.diag.inactive_packets_dropped == 1U);
        CHECK(res.diag.edge_preserves == 1U);
        for (k = 0; k < exp_len; ++k)
            CHECK(res.first_block[k] == expected[k]);
    }

    /* 3b: Expired active packet (activity_mask=1, epoch-1s, -4000) before fresh. */
    make_tmp_path(sock, sizeof(sock), "t3b.s");
    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    CHECK(le_voice_reference_open(&r, sock) == 0);
    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    le_voice_aec_guard_init(&g, "");

    fill_header(&q.h, 0, 2048U, 1U, 0ULL, epoch - 1000000000ULL);
    for (k = 0; k < 2048U; ++k)
        q.pcm[k] = -4000;
    send_parcel(fd, sock, &q, bytes);
    CHECK(le_voice_reference_drain(&r) == 1);
    CHECK(r.count == 683U);

    /* Fresh packet arrives with consecutive sequence number after 1 s gap. */
    fill_header(&q.h, 1, 2048U, 1U, 2048ULL, epoch);
    memcpy(q.pcm, fresh_in, sizeof(fresh_in));
    send_parcel(fd, sock, &q, bytes);
    CHECK(le_voice_reference_drain(&r) == 1);
    CHECK(r.discontinuities == 0U);
    CHECK(r.count == 683U);
    CHECK(le_voice_aec_guard_update(&g, &a, &r, 1, epoch) == 0);
    CHECK(r.count == 683U);
    le_voice_reference_read(&r, out, FRAME_SAMPLES);
    for (k = 0; k < FRAME_SAMPLES; ++k)
        CHECK(out[k] == expected[k]);
    le_voice_reference_get_diagnostics(&r, &diag);
    CHECK(diag.stale_samples_dropped == 683U);
    CHECK(diag.session_resampler_resets == 2U);
    CHECK(diag.edge_preserves == 1U);
    le_voice_reference_close(&r);
    le_voice_aec_destroy(&a);

    /* 3c: Stale-only ring with NO fresh packet on forced rising edge -> cleared. */
    CHECK(le_voice_reference_open(&r, sock) == 0);
    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    le_voice_aec_guard_init(&g, "");

    fill_header(&q.h, 0, 2048U, 1U, 0ULL, epoch - 1000000000ULL);
    for (k = 0; k < 2048U; ++k)
        q.pcm[k] = -4000;
    send_parcel(fd, sock, &q, bytes);
    CHECK(le_voice_reference_drain(&r) == 1);
    CHECK(r.count == 683U);
    (void)le_voice_aec_guard_update(&g, &a, &r, 1, epoch);
    CHECK(r.count == 0U);
    CHECK(g.edge_clears == 1U);
    le_voice_reference_read(&r, out, FRAME_SAMPLES);
    for (k = 0; k < FRAME_SAMPLES; ++k)
        CHECK(out[k] == 0);
    le_voice_reference_get_diagnostics(&r, &diag);
    CHECK(diag.edge_preserves == 0U);
    CHECK(diag.stale_samples_dropped == 683U);

    le_voice_reference_close(&r);
    le_voice_aec_destroy(&a);
    close(fd);
    puts("T3 ok: stale samples and stale resampler history never replay");
}

/* T4: Burst drains (multiple fresh packets, and mixed stale+fresh burst). */
static void test_t4_burst_drains(void)
{
    static struct le_voice_reference r;
    struct le_voice_aec_guard g;
    struct le_voice_aec a;
    struct test_parcel q;
    char sock[108];
    const uint64_t epoch = 5000000000ULL;
    size_t bytes = sizeof(q.h) + 2048U * sizeof(int16_t);
    int16_t all_in[2048U * 3U];
    int16_t expected[2200];
    int16_t got[2200];
    size_t exp_len, k, pos;
    unsigned int p;
    int fd;

    for (k = 0; k < 2048U * 3U; ++k)
        all_in[k] = (int16_t)(500 + (int)(k % 500U) * 4);
    exp_len = reference_resample(all_in, 2048U * 3U, expected, 2200U);
    CHECK(exp_len >= 2047U && exp_len <= 2049U);

    make_tmp_path(sock, sizeof(sock), "t4.s");
    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    CHECK(le_voice_reference_open(&r, sock) == 0);
    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    le_voice_aec_guard_init(&g, "");

    /* Queue 1 stale active packet + 3 fresh active packets BEFORE one drain. */
    fill_header(&q.h, 0, 2048U, 1U, 0ULL, epoch - 1000000000ULL);
    for (k = 0; k < 2048U; ++k)
        q.pcm[k] = -7000;
    send_parcel(fd, sock, &q, bytes);

    for (p = 0; p < 3U; ++p) {
        uint64_t ts = epoch - (2U - p) * 42666666ULL;

        fill_header(&q.h, 1U + p, 2048U, 1U, (uint64_t)(1U + p) * 2048U, ts);
        memcpy(q.pcm, all_in + p * 2048U, 2048U * sizeof(int16_t));
        send_parcel(fd, sock, &q, bytes);
    }
    CHECK(le_voice_reference_drain(&r) == 4);
    CHECK(r.count == exp_len);
    CHECK(le_voice_aec_guard_update(&g, &a, &r, 1, epoch) == 0);
    CHECK(r.count == exp_len);

    pos = 0;
    while (pos + FRAME_SAMPLES <= exp_len) {
        le_voice_reference_read(&r, got + pos, FRAME_SAMPLES);
        pos += FRAME_SAMPLES;
    }
    CHECK(r.underflows == 0U);
    for (k = 0; k < pos; ++k)
        CHECK(got[k] == expected[k]);

    le_voice_reference_close(&r);
    le_voice_aec_destroy(&a);
    close(fd);
    puts("T4 ok: mixed stale+fresh burst drain preserves ordered continuous PCM");
}

/* T5: Silence between starts preserves learned AEC filter and fresh start. */
static void test_t5_silence_between_starts_and_aec_kept(void)
{
    static struct le_voice_reference r;
    struct le_voice_aec_guard g;
    struct le_voice_aec a;
    struct test_parcel q;
    struct le_voice_reference_diag diag;
    char sock[108];
    const uint64_t epoch = 10000000000ULL;
    const size_t bytes = sizeof(q.h) + 2048U * sizeof(int16_t);
    static int16_t s1_48k[48000U * 4U];
    static int16_t s2_48k[48000U * 2U];
    static int16_t s1_16k[16000U * 4U];
    static int16_t s2_16k[16000U * 2U];
    uint32_t rng = 0x13572468U;
    uint32_t seq = 0;
    uint64_t t_ns = epoch;
    size_t i, s1_len, s2_len;
    double mic_e = 0.0, out_e = 0.0;
    int fd;

    for (i = 0; i < sizeof(s1_48k) / sizeof(s1_48k[0]); ++i) {
        rng = rng * 1664525U + 1013904223U;
        s1_48k[i] = (int16_t)(((rng >> 16) & 0x3fffU) - 8192);
    }
    for (i = 0; i < sizeof(s2_48k) / sizeof(s2_48k[0]); ++i) {
        rng = rng * 1664525U + 1013904223U;
        s2_48k[i] = (int16_t)(((rng >> 16) & 0x3fffU) - 8192);
    }
    s1_len = reference_resample(s1_48k, 48000U * 4U, s1_16k, 16000U * 4U);
    s2_len = reference_resample(s2_48k, 48000U * 2U, s2_16k, 16000U * 2U);
    CHECK(s1_len > 60000U && s2_len > 30000U);

    make_tmp_path(sock, sizeof(sock), "t5.s");
    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    CHECK(le_voice_reference_open(&r, sock) == 0);
    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    le_voice_aec_guard_init(&g, "");

    /* Session 1: 3.5 s training with 20 ms (320 sample) acoustic delay. */
    {
        size_t pkt_idx = 0;
        size_t step;

        for (step = 0; step < 350U; ++step) {
            int16_t mic[FRAME_SAMPLES], ref_f[FRAME_SAMPLES], clean[FRAME_SAMPLES];
            uint64_t now = t_ns + (uint64_t)(step + 1U) * 10000000ULL;
            size_t base = step * FRAME_SAMPLES;

            while (pkt_idx < 84U &&
                   t_ns + (uint64_t)pkt_idx * 2048U * 1000000000ULL / 48000ULL <= now) {
                uint32_t s = seq++;

                fill_header(&q.h, s, 2048U, 1U, (uint64_t)s * 2048U,
                            t_ns + (uint64_t)pkt_idx * 2048U * 1000000000ULL / 48000ULL);
                memcpy(q.pcm, s1_48k + pkt_idx * 2048U, 2048U * sizeof(int16_t));
                send_parcel(fd, sock, &q, bytes);
                ++pkt_idx;
            }
            CHECK(le_voice_reference_drain(&r) >= 0);
            {
                int active = le_voice_reference_active(&r, now, TIMEOUT_NS);
                CHECK(le_voice_aec_guard_update(&g, &a, &r, active, now) == 0);
                for (i = 0; i < FRAME_SAMPLES; ++i)
                    mic[i] = (base + i >= 320U && base + i - 320U < s1_len)
                        ? (int16_t)(s1_16k[base + i - 320U] / 2) : 0;
                if (active) {
                    le_voice_reference_read(&r, ref_f, FRAME_SAMPLES);
                    le_voice_aec_process(&a, mic, ref_f, clean);
                } else {
                    memcpy(clean, mic, sizeof(clean));
                }
            }
        }
    }

    /* Idle silence gap of 500 ms (> 250 ms timeout without stop marker). */
    t_ns += 4000000000ULL;
    {
        int step;
        for (step = 0; step < 50; ++step) {
            uint64_t now = t_ns + (uint64_t)step * 10000000ULL;
            int active = le_voice_reference_active(&r, now, TIMEOUT_NS);

            CHECK(!active);
            CHECK(le_voice_aec_guard_update(&g, &a, &r, active, now) == 0);
        }
    }
    le_voice_reference_get_diagnostics(&r, &diag);
    CHECK(diag.expiry_stops == 1U);
    CHECK(diag.dry_frames == 50U);

    /* Session 2: consecutive sequence, immediate startup suppression check. */
    t_ns += 600000000ULL;
    {
        size_t pkt_idx = 0;
        size_t step;

        for (step = 0; step < 30U; ++step) {
            int16_t mic[FRAME_SAMPLES], ref_f[FRAME_SAMPLES], clean[FRAME_SAMPLES];
            uint64_t now = t_ns + (uint64_t)(step + 1U) * 10000000ULL;
            size_t base = step * FRAME_SAMPLES;

            while (pkt_idx < 10U &&
                   t_ns + (uint64_t)pkt_idx * 2048U * 1000000000ULL / 48000ULL <= now) {
                uint32_t s = seq++;

                fill_header(&q.h, s, 2048U, 1U, (uint64_t)s * 2048U,
                            t_ns + (uint64_t)pkt_idx * 2048U * 1000000000ULL / 48000ULL);
                memcpy(q.pcm, s2_48k + pkt_idx * 2048U, 2048U * sizeof(int16_t));
                send_parcel(fd, sock, &q, bytes);
                ++pkt_idx;
            }
            CHECK(le_voice_reference_drain(&r) >= 0);
            {
                int active = le_voice_reference_active(&r, now, TIMEOUT_NS);
                CHECK(active == 1);
                CHECK(le_voice_aec_guard_update(&g, &a, &r, active, now) == 0);
                for (i = 0; i < FRAME_SAMPLES; ++i)
                    mic[i] = (base + i >= 320U && base + i - 320U < s2_len)
                        ? (int16_t)(s2_16k[base + i - 320U] / 2) : 0;
                le_voice_reference_read(&r, ref_f, FRAME_SAMPLES);
                le_voice_aec_process(&a, mic, ref_f, clean);
                /* Measure startup frames 4..12 (40..120 ms, right after 20 ms echo). */
                if (step >= 4U && step < 12U) {
                    for (i = 0; i < FRAME_SAMPLES; ++i) {
                        mic_e += (double)mic[i] * mic[i];
                        out_e += (double)clean[i] * clean[i];
                    }
                }
            }
        }
    }
    le_voice_reference_get_diagnostics(&r, &diag);
    CHECK(g.aec_resets == 0U && r.discontinuities == 0U);
    CHECK(diag.edge_preserves == 2U);
    CHECK(mic_e > 1e6 && out_e > 0.0 && mic_e / out_e > 5.0);

    /* Explicit activity_mask=0 stop followed by Session 3: still no AEC reset. */
    t_ns += 400000000ULL;
    {
        uint32_t s = seq++;
        fill_header(&q.h, s, 2048U, 0U, (uint64_t)s * 2048U, t_ns);
    }
    memset(q.pcm, 0, sizeof(q.pcm));
    send_parcel(fd, sock, &q, bytes);
    CHECK(le_voice_reference_drain(&r) == 1);
    CHECK(!le_voice_reference_active(&r, t_ns, TIMEOUT_NS));
    CHECK(le_voice_aec_guard_update(&g, &a, &r, 0, t_ns) == 0);

    t_ns += 50000000ULL;
    {
        uint32_t s = seq++;
        fill_header(&q.h, s, 2048U, 1U, (uint64_t)s * 2048U, t_ns);
    }
    memcpy(q.pcm, s2_48k, 2048U * sizeof(int16_t));
    send_parcel(fd, sock, &q, bytes);
    CHECK(le_voice_reference_drain(&r) == 1);
    CHECK(le_voice_reference_active(&r, t_ns, TIMEOUT_NS));
    CHECK(le_voice_aec_guard_update(&g, &a, &r, 1, t_ns) == 0);
    le_voice_reference_get_diagnostics(&r, &diag);
    CHECK(g.aec_resets == 0U);
    CHECK(diag.inactive_packets_dropped == 1U);
    CHECK(diag.edge_preserves == 3U);

    le_voice_reference_close(&r);
    le_voice_aec_destroy(&a);
    close(fd);
    printf("T5 ok: learned AEC filter kept across starts (startup ratio %.1f:1)\n",
           mic_e / out_e);
}

/* T6: Distinguish silent programme (valid zeros) vs missing data vs dry state. */
static void test_t6_silent_programme_vs_missing_vs_dry(void)
{
    static struct le_voice_reference r;
    struct le_voice_aec_guard g;
    struct le_voice_aec a;
    struct test_parcel q;
    struct le_voice_reference_diag diag;
    char sock[108];
    const uint64_t epoch = 5000000000ULL;
    const size_t bytes = sizeof(q.h) + 2048U * sizeof(int16_t);
    int16_t out[FRAME_SAMPLES];
    int fd, step;

    make_tmp_path(sock, sizeof(sock), "t6.s");
    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    CHECK(le_voice_reference_open(&r, sock) == 0);
    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    le_voice_aec_guard_init(&g, "");

    /* Active all-zero packet: valid silent programme. */
    fill_header(&q.h, 0, 2048U, 1U, 0ULL, epoch);
    memset(q.pcm, 0, sizeof(q.pcm));
    send_parcel(fd, sock, &q, bytes);
    CHECK(le_voice_reference_drain(&r) == 1);

    for (step = 0; step < 30; ++step) {
        uint64_t now = epoch + (uint64_t)step * 10000000ULL;
        int active = le_voice_reference_active(&r, now, TIMEOUT_NS);

        (void)le_voice_aec_guard_update(&g, &a, &r, active, now);
        if (active)
            le_voice_reference_read(&r, out, FRAME_SAMPLES);
    }
    le_voice_reference_get_diagnostics(&r, &diag);
    CHECK(diag.read_silent_programme_frames == 4U);
    CHECK(diag.read_nonzero_frames == 0U);
    CHECK(diag.shortage_start_frames == 1U);
    CHECK(diag.shortage_after_last_frames == 21U);
    CHECK(r.underflows == 22U);
    CHECK(diag.dry_frames == 4U);
    CHECK(diag.expiry_stops == 1U);

    le_voice_reference_close(&r);
    le_voice_aec_destroy(&a);
    close(fd);
    puts("T6 ok: silent programme, missing data shortages and dry state separated");
}

/* T7: Sequence wrap, reordered/late/dup, forward gap, restart, malformed. */
static void test_t7_sequence_and_malformed(void)
{
    static struct le_voice_reference r;
    struct le_voice_aec_guard g;
    struct le_voice_aec a;
    struct test_parcel q;
    struct le_voice_reference_diag diag;
    unsigned char oversized[sizeof(struct test_parcel) + 16U];
    char sock[108];
    const size_t bytes = sizeof(q.h) + 2048U * sizeof(int16_t);
    uint64_t t = 5000000000ULL;
    const uint32_t wrap_seqs[4] = {0xFFFFFFFEU, 0xFFFFFFFFU, 0U, 1U};
    int fd, i;

    make_tmp_path(sock, sizeof(sock), "t7.s");
    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    CHECK(le_voice_reference_open(&r, sock) == 0);
    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    le_voice_aec_guard_init(&g, "");

    /* 7a: Legitimate uint32 wrap across 0xFFFFFFFF -> 0x00000000. */
    for (i = 0; i < 4; ++i) {
        fill_header(&q.h, wrap_seqs[i], 2048U, 1U, (uint64_t)i * 2048U, t);
        memset(q.pcm, 0x10, sizeof(q.pcm));
        send_parcel(fd, sock, &q, bytes);
        CHECK(le_voice_reference_drain(&r) == 1);
        CHECK(le_voice_aec_guard_update(&g, &a, &r, 1, t) == 0);
        t += 42666666ULL;
    }
    CHECK(r.discontinuities == 0U && g.aec_resets == 0U && r.packets == 4U);

    /* 7b: Duplicate (seq=1), late (seq=0), late across wrap (0xFFFFFFFF),
     *     and backward timestamp on expected seq=2 -> all dropped cleanly. */
    fill_header(&q.h, 1U, 2048U, 1U, 0ULL, t - 42666666ULL);
    send_parcel(fd, sock, &q, bytes);
    fill_header(&q.h, 0U, 2048U, 1U, 0ULL, t - 85333332ULL);
    send_parcel(fd, sock, &q, bytes);
    fill_header(&q.h, 0xFFFFFFFFU, 2048U, 1U, 0ULL, t - 128000000ULL);
    send_parcel(fd, sock, &q, bytes);
    fill_header(&q.h, 2U, 2048U, 1U, 0ULL, t - 200000000ULL);
    send_parcel(fd, sock, &q, bytes);
    CHECK(le_voice_reference_drain(&r) == 0);
    CHECK(r.discontinuities == 0U && g.aec_resets == 0U && r.packets == 4U);
    le_voice_reference_get_diagnostics(&r, &diag);
    CHECK(diag.reordered_late_packets == 4U);

    /* 7c: Forward sequence gap (expected 2, got 5) -> discontinuity & AEC reset. */
    fill_header(&q.h, 5U, 2048U, 1U, 10240ULL, t);
    send_parcel(fd, sock, &q, bytes);
    CHECK(le_voice_reference_drain(&r) == 1);
    CHECK(r.discontinuities == 1U);
    CHECK(le_voice_aec_guard_update(&g, &a, &r, 1, t) == 1);
    CHECK(g.aec_resets == 1U && g.discontinuity_resets == 1U);

    /* 7d: Sender restart (seq=0 with strictly newer timestamp) -> discontinuity. */
    t += 50000000ULL;
    fill_header(&q.h, 0U, 2048U, 1U, 0ULL, t);
    send_parcel(fd, sock, &q, bytes);
    CHECK(le_voice_reference_drain(&r) == 1);
    CHECK(r.discontinuities == 2U);
    CHECK(le_voice_aec_guard_update(&g, &a, &r, 1, t) == 1);
    CHECK(g.aec_resets == 2U && g.discontinuity_resets == 2U);

    /* 7e: Malformed lengths and headers (10 distinct malformed datagrams). */
    {
        struct sockaddr_un addr;
        socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                                     strlen(sock) + 1U);

        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strcpy(addr.sun_path, sock);

        /* 1: short header */
        CHECK(sendto(fd, &q, 12U, 0, (struct sockaddr *)&addr, alen) == 12);
        /* 2: bad magic */
        fill_header(&q.h, 1U, 2048U, 1U, 2048ULL, t);
        q.h.magic = 0x12345678U;
        send_parcel(fd, sock, &q, bytes);
        /* 3: bad version */
        fill_header(&q.h, 1U, 2048U, 1U, 2048ULL, t);
        q.h.version = 2U;
        send_parcel(fd, sock, &q, bytes);
        /* 4: bad header_bytes */
        fill_header(&q.h, 1U, 2048U, 1U, 2048ULL, t);
        q.h.header_bytes = 36U;
        send_parcel(fd, sock, &q, bytes);
        /* 5: bad sample_rate */
        fill_header(&q.h, 1U, 2048U, 1U, 2048ULL, t);
        q.h.sample_rate = 16000U;
        send_parcel(fd, sock, &q, bytes);
        /* 6: bad channels */
        fill_header(&q.h, 1U, 2048U, 1U, 2048ULL, t);
        q.h.channels = 2U;
        send_parcel(fd, sock, &q, bytes);
        /* 7: frames == 0 */
        fill_header(&q.h, 1U, 0U, 1U, 2048ULL, t);
        send_parcel(fd, sock, &q, sizeof(q.h));
        /* 8: frames > max */
        fill_header(&q.h, 1U, 2049U, 1U, 2048ULL, t);
        send_parcel(fd, sock, &q, bytes);
        /* 9: truncated payload (claims 1024 frames, sends 512) */
        fill_header(&q.h, 1U, 1024U, 1U, 2048ULL, t);
        send_parcel(fd, sock, &q, sizeof(q.h) + 512U * sizeof(int16_t));
        /* 10: oversized datagram (> sizeof(struct test_parcel)) */
        fill_header(&q.h, 1U, 2048U, 1U, 2048ULL, t);
        memset(oversized, 0, sizeof(oversized));
        memcpy(oversized, &q, bytes);
        CHECK(sendto(fd, oversized, sizeof(oversized), 0,
                     (struct sockaddr *)&addr, alen) == (ssize_t)sizeof(oversized));

        CHECK(le_voice_reference_drain(&r) == 0);
        CHECK(r.malformed_packets == 10U);
        CHECK(r.discontinuities == 2U);
    }

    le_voice_reference_close(&r);
    le_voice_aec_destroy(&a);
    close(fd);
    puts("T7 ok: wrap, late/reordered/dup, gap, restart and 10 malformed cases");
}

/* T8: Quiet near-end talker must never be gated away by missing reference. */
static void test_t8_quiet_near_end_not_gated(void)
{
    static struct le_voice_reference r;
    struct le_voice_aec_guard g;
    struct le_voice_aec a;
    struct le_voice_vad vad;
    struct test_parcel q;
    char sock[108];
    const uint64_t epoch = 5000000000ULL;
    double in_e = 0.0, out_dry_e = 0.0, in_miss_e = 0.0, out_miss_e = 0.0;
    int vad_fired_dry = 0, vad_fired_miss = 0;
    int fd, step;

    make_tmp_path(sock, sizeof(sock), "t8.s");
    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    CHECK(le_voice_reference_open(&r, sock) == 0);
    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    le_voice_aec_guard_init(&g, "");
    le_voice_vad_init(&vad);

    /* (a) Deliberately dry state: quiet near-end speech (~105 RMS). */
    for (step = 0; step < 30; ++step) {
        int16_t mic[FRAME_SAMPLES], clean[FRAME_SAMPLES];
        struct le_voice_vad_result vr;
        size_t i;

        for (i = 0; i < FRAME_SAMPLES; ++i) {
            double ph = 2.0 * 3.14159265358979323846 * 650.0 *
                        (double)(step * FRAME_SAMPLES + (int)i) / 16000.0;
            mic[i] = step < 10 ? 0 : (int16_t)lrint(150.0 * sin(ph));
        }
        (void)le_voice_aec_guard_update(&g, &a, &r, 0,
                                        epoch + (uint64_t)step * 10000000ULL);
        memcpy(clean, mic, sizeof(clean));
        vr = le_voice_vad_process(&vad, clean, FRAME_SAMPLES);
        if (step >= 12) {
            if (vr.active)
                vad_fired_dry = 1;
            for (i = 0; i < FRAME_SAMPLES; ++i) {
                in_e += (double)mic[i] * mic[i];
                out_dry_e += (double)clean[i] * clean[i];
            }
        }
    }
    CHECK(vad_fired_dry == 1);
    CHECK(fabs(out_dry_e - in_e) < 1.0);

    /* (b) Active flag with missing reference (underflowing every frame). */
    le_voice_vad_init(&vad);
    fill_header(&q.h, 0U, 48U, 1U, 0ULL, epoch + 1000000000ULL);
    memset(q.pcm, 0, 48U * sizeof(int16_t));
    send_parcel(fd, sock, &q, sizeof(q.h) + 48U * sizeof(int16_t));
    CHECK(le_voice_reference_drain(&r) == 1);

    for (step = 0; step < 24; ++step) {
        int16_t mic[FRAME_SAMPLES], far_end[FRAME_SAMPLES], clean[FRAME_SAMPLES];
        struct le_voice_vad_result vr;
        uint64_t now = epoch + 1000000000ULL + (uint64_t)step * 10000000ULL;
        size_t i;

        for (i = 0; i < FRAME_SAMPLES; ++i) {
            double ph = 2.0 * 3.14159265358979323846 * 650.0 *
                        (double)(step * FRAME_SAMPLES + (int)i) / 16000.0;
            mic[i] = step < 6 ? 0 : (int16_t)lrint(150.0 * sin(ph));
        }
        CHECK(le_voice_reference_active(&r, now, TIMEOUT_NS) == 1);
        (void)le_voice_aec_guard_update(&g, &a, &r, 1, now);
        le_voice_reference_read(&r, far_end, FRAME_SAMPLES);
        le_voice_aec_process(&a, mic, far_end, clean);
        vr = le_voice_vad_process(&vad, clean, FRAME_SAMPLES);
        if (step >= 10) {
            if (vr.active)
                vad_fired_miss = 1;
            for (i = 0; i < FRAME_SAMPLES; ++i) {
                in_miss_e += (double)mic[i] * mic[i];
                out_miss_e += (double)clean[i] * clean[i];
            }
        }
    }
    CHECK(r.underflows >= 20U);
    CHECK(vad_fired_miss == 1);
    CHECK(out_miss_e > in_miss_e * 0.80);

    le_voice_reference_close(&r);
    le_voice_aec_destroy(&a);
    close(fd);
    puts("T8 ok: quiet near-end talker (~105 RMS) preserved during dry & missing ref");
}

/* T9: Status file emits legacy keys only when disabled, + private diag when on. */
static void test_t9_status_file(void)
{
    static struct le_voice_reference r;
    struct le_voice_aec_guard g;
    char sock[108], st_off[108], st_on[108], buf[1024];
    FILE *f;
    size_t n;

    make_tmp_path(sock, sizeof(sock), "t9.s");
    make_tmp_path(st_off, sizeof(st_off), "t9_off.st");
    make_tmp_path(st_on, sizeof(st_on), "t9_on.st");

    CHECK(le_voice_reference_open(&r, sock) == 0);
    le_voice_aec_guard_init(&g, st_off);
    le_voice_aec_guard_status(&g, &r, 0, 12ULL, 1000000000ULL, 1);
    f = fopen(st_off, "r");
    CHECK(f != NULL);
    n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    CHECK(strstr(buf, "ref_packets=0\n") != NULL);
    CHECK(strstr(buf, "ref_edge_mode=") == NULL);

    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    le_voice_aec_guard_init(&g, st_on);
    le_voice_aec_guard_status(&g, &r, 1, 34ULL, 2000000000ULL, 1);
    f = fopen(st_on, "r");
    CHECK(f != NULL);
    n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    CHECK(strstr(buf, "ref_packets=0\n") != NULL);
    CHECK(strstr(buf, "ref_edge_mode=1\n") != NULL);
    CHECK(strstr(buf, "ref_short_start=0\n") != NULL);
    CHECK(strstr(buf, "ref_short_tail=0\n") != NULL);
    CHECK(strstr(buf, "ref_dry_frames=0\n") != NULL);

    le_voice_reference_close(&r);
    unlink(st_off);
    unlink(st_on);
    puts("T9 ok: status file legacy format unchanged when off, numeric diag when on");
}

/* T10: ABI size, non-blocking socket, and bounded memory footprint. */
static void test_t10_abi_and_bounds(void)
{
    static struct le_voice_reference r;
    char sock[108];
    int flags;

    CHECK(sizeof(struct le_voice_reference_header) == 40U);
    CHECK(sizeof(struct le_voice_reference) <= 24576U);
    CHECK(sizeof(struct le_voice_aec_guard) <= 1024U);

    make_tmp_path(sock, sizeof(sock), "t10.s");
    CHECK(le_voice_reference_open(&r, sock) == 0);
    flags = fcntl(le_voice_reference_fd(&r), F_GETFL, 0);
    CHECK(flags >= 0 && (flags & O_NONBLOCK) != 0);
    CHECK(le_voice_reference_drain(&r) == 0);
    le_voice_reference_close(&r);
    puts("T10 ok: 40-byte ABI, O_NONBLOCK, bounded memory footprint");
}

/* Compare every timed sample with one uninterrupted resampling pass.
 * Delivery of packet 3 can be delayed while its render timestamp stays
 * correct. The unavailable interval must be zero, never shifted PCM. */
static void check_clock(unsigned int period, unsigned int phase, int jitter)
{
    static int16_t input[12 * 2048], expected[8192];
    static struct le_voice_reference r;
    struct le_voice_aec_guard g;
    struct le_voice_aec a;
    struct test_parcel q;
    const uint64_t epoch = 5000000000ULL;
    unsigned int i, step, seq = 0, gaps = 0;
    size_t total = 12U * period / 3U;
    char sock[108];
    int fd;

    make_tmp_path(sock, sizeof(sock), "clock.s");
    fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    CHECK(le_voice_reference_open(&r, sock) == 0);
    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    le_voice_aec_guard_init(&g, "");
    for (i = 0; i < 12U * period; ++i)
        input[i] = (int16_t)((int)((i * 139U + i * i) % 16001U) - 8000);
    CHECK(reference_resample(input, 12U * period, expected, 8192) == total);
    for (step = 0; step * FRAME_SAMPLES + phase <= total; ++step) {
        int16_t block[FRAME_SAMPLES];
        unsigned int end = step * FRAME_SAMPLES + phase;
        uint64_t now = epoch + (uint64_t)end * 62500ULL;
        unsigned int received;

        while (seq < 12U) {
            uint64_t t = epoch + (uint64_t)seq * period * 1000000000ULL / 48000U;
            if (t + (jitter && seq == 3U ? 15000000ULL : 0ULL) > now)
                break;
            fill_header(&q.h, seq, (uint16_t)period, 1, seq * period, t);
            memcpy(q.pcm, input + seq * period, period * sizeof(*input));
            send_parcel(fd, sock, &q, sizeof(q.h) + period * sizeof(*input));
            ++seq;
        }
        CHECK(le_voice_reference_drain(&r) >= 0);
        CHECK(le_voice_reference_active(&r, now, TIMEOUT_NS));
        (void)le_voice_aec_guard_update(&g, &a, &r, 1, now);
        le_voice_reference_read_frame(&r, block, FRAME_SAMPLES);
        received = (seq * period + 2U) / 3U;
        for (i = 0; i < FRAME_SAMPLES; ++i) {
            int pos = (int)(end + i) - (int)FRAME_SAMPLES;
            if (pos < 0 || (unsigned int)pos >= received) {
                CHECK(block[i] == 0);
                if (pos >= 0)
                    ++gaps;
            } else {
                CHECK(block[i] == expected[pos]);
            }
        }
    }
    CHECK(r.edge.diag.aligned_starts == 1U);
    CHECK(r.edge.diag.leading_pad_samples == FRAME_SAMPLES - phase);
    CHECK((gaps > 0) == jitter);
    CHECK(r.edge.diag.late_samples_skipped == gaps);
    CHECK((r.underflows > 0) == jitter);
    CHECK(!r.discontinuities && !r.malformed_packets && !r.overruns);
    le_voice_reference_close(&r);
    le_voice_aec_destroy(&a);
    close(fd);
}

static void test_t11_clock(void)
{
    unsigned int period, phase;
    for (period = 1024; period <= 2048; period *= 2U)
        for (phase = 0; phase < FRAME_SAMPLES; phase += 16U) {
            check_clock(period, phase, 0);
            check_clock(period, phase, 1);
        }
    puts("T11 ok: 40 phase/period/delivery schedules, exact timed PCM");
}

static void test_t12_postfilter(void)
{
    struct le_voice_aec a;
    int16_t ref[FRAME_SAMPLES], mic[FRAME_SAMPLES], clean[FRAME_SAMPLES];
    int16_t original[FRAME_SAMPLES];
    unsigned int i, n;
    uint32_t seed = 0xe19a30abU;

    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    CHECK(!a.residual_enabled);
    for (i = 0; i < FRAME_SAMPLES; ++i) {
        seed = seed * 1664525U + 1013904223U;
        ref[i] = (int16_t)((int)(seed >> 18) - 8192);
        mic[i] = ref[i] / 2;
        clean[i] = original[i] = mic[i] / 2;
    }
    le_voice_aec_postfilter(&a, mic, ref, clean, 1);
    CHECK(!memcmp(original, clean, sizeof(clean)));
    a.residual_enabled = 1;
    for (n = 0; n < 12; ++n) {
        memcpy(clean, original, sizeof(clean));
        le_voice_aec_postfilter(&a, mic, ref, clean, 1);
        if (n == 0)
            CHECK(!memcmp(original, clean, sizeof(clean)));
    }
    CHECK(a.residual_blocks && a.residual.cut > 0.5f);
    for (i = 0; i < FRAME_SAMPLES; ++i)
        CHECK(abs(clean[i]) >= abs(original[i]) / 3);
    /* Even with the same strong render match, a near-end dominated
     * block must bypass the filter, with no gain hangover. */
    memcpy(clean, mic, sizeof(clean));
    le_voice_aec_postfilter(&a, mic, ref, clean, 1);
    CHECK(!memcmp(clean, mic, sizeof(clean)) && a.residual.cut == 0.0f);
    memcpy(clean, original, sizeof(clean));
    le_voice_aec_postfilter(&a, mic, ref, clean, 0);
    CHECK(!memcmp(clean, original, sizeof(clean)) && !a.residual.matches);
    memset(ref, 0, sizeof(ref));
    le_voice_aec_postfilter(&a, mic, ref, clean, 1);
    CHECK(!memcmp(clean, original, sizeof(clean)));
    le_voice_aec_reset(&a);
    CHECK(!a.residual.matches && !a.residual.cut);
    le_voice_aec_destroy(&a);
    puts("T12 ok: render match, bounded gain, double-talk and gap bypass");
}

/* Independent of the array fixture: different delays, a second reflection,
 * and an unrelated near signal after adaptation. Compare post-filter output
 * with the exact same linear samples, not against the loudspeaker input. */
static void test_t13_paths(void)
{
    const unsigned int lags[] = {116U, 427U, 1109U};
    static int16_t render[FRAME_SAMPLES * 500U];
    uint32_t seed = 0x15c1e294U;
    unsigned int j, i;
    clock_t start = clock();
    for (j = 0; j < sizeof(lags) / sizeof(lags[0]); ++j) {
        struct le_voice_aec a;
        double linear = 0.0, filtered = 0.0;
        unsigned int frame;
        uint64_t locked = 0;

        CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                                LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
        a.residual_enabled = 1;
        for (i = 0; i < sizeof(render) / sizeof(render[0]); ++i) {
            seed = seed * 1664525U + 1013904223U;
            render[i] = (int16_t)((int)(seed >> 18) - 8192);
        }
        for (frame = 0; frame < 500U; ++frame) {
            int16_t mic[FRAME_SAMPLES], clean[FRAME_SAMPLES];
            const int16_t *ref = render + frame * FRAME_SAMPLES;
            for (i = 0; i < FRAME_SAMPLES; ++i) {
                int idx = (int)(frame * FRAME_SAMPLES + i) - (int)lags[j];
                int value = idx < 0 ? 0 : render[idx] / 3;
                if (idx >= 87)
                    value += render[idx-87] / 12;
                seed = seed * 1664525U + 1013904223U;
                value += ((int)(seed >> 18) - 8192) / (frame < 400 ? 24 : 1);
                mic[i] = (int16_t)value;
            }
            le_voice_aec_process(&a, mic, ref, clean);
            if (frame >= 400)
                for (i = 0; i < FRAME_SAMPLES; ++i)
                    linear += (double)clean[i] * clean[i];
            le_voice_aec_postfilter(&a, mic, ref, clean, 1);
            if (frame == 399)
                locked = a.residual_blocks;
            if (frame >= 400)
                for (i = 0; i < FRAME_SAMPLES; ++i)
                    filtered += (double)clean[i] * clean[i];
        }
        CHECK(locked > 0 && linear > 1.0);
        CHECK(filtered >= 0.95 * linear && filtered <= 1.001 * linear);
        printf("path lag=%u matched_blocks=%llu near_delta_db=%.3f\n",
               lags[j], (unsigned long long)locked, 10.0 * log10(filtered / linear));
        le_voice_aec_destroy(&a);
    }
    printf("T13 ok: three paths and near-end takeover; cpu_ms=%.2f simulated_ms=15000\n",
           1000.0 * (double)(clock() - start) / CLOCKS_PER_SEC);
}

/* A mic read can deliver many blocks at once. The render socket is drained
 * at delivery, not at the individual capture times. Compare against the
 * uninterrupted 48 -> 16 kHz stream, including every leading silent sample. */
static unsigned int batch_replay(unsigned int period, unsigned int phase,
                                 unsigned int batch, int delayed, int fix)
{
    static struct le_voice_reference r;
    static int16_t input[12 * 2048], expected[8192];
    struct le_voice_aec_guard g;
    struct le_voice_aec a;
    struct test_parcel q;
    const uint64_t start = 5000000000ULL;
    const uint64_t origin = start - (32U * FRAME_SAMPLES - phase) * 62500ULL;
    unsigned int seq = 0, errors = 0, i, j, base;
    unsigned int total = 12U * period / 3U;
    unsigned int frames = 32U + (total - phase) / FRAME_SAMPLES;
    char path[108];
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);

    CHECK(fd >= 0);
    make_tmp_path(path, sizeof(path), "batch.s");
    CHECK(le_voice_reference_open(&r, path) == 0);
    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    le_voice_aec_guard_init(&g, "");
    CHECK(le_voice_aec_init(&a, FRAME_SAMPLES,
                            LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) == 0);
    for (i = 0; i < 12U * period; ++i)
        input[i] = (int16_t)((int)((i * 731U + i * i) % 16001U) - 8000);
    CHECK(reference_resample(input, 12U * period, expected, 8192) == total);
    for (base = 0; base < frames; ) {
        unsigned int count = base < 16U ? 1U : batch;
        uint64_t wall;

        if (count > frames - base)
            count = frames - base;
        wall = origin + (base + count) * 10000000ULL;
        if (base >= 16U && base % 3U == 1U)
            wall += 3200000ULL; /* scheduling jitter, not lost samples */
        while (seq < 12U) {
            uint64_t t = start + (uint64_t)seq * period * 1000000000ULL / 48000U;
            if (t + (delayed == 1 && seq == 3U ? 16000000ULL :
                     delayed == 2 && seq == 0U ? 35000000ULL : 0) > wall)
                break;
            fill_header(&q.h, seq, (uint16_t)period, 1, seq * period, t);
            memcpy(q.pcm, input + seq * period, period * sizeof(*input));
            send_parcel(fd, path, &q, sizeof(q.h) + period * sizeof(*input));
            ++seq;
        }
        CHECK(le_voice_reference_drain(&r) >= 0);
        for (j = 0; j < count; ++j) {
            int16_t block[FRAME_SAMPLES] = {0};
            int active;
            unsigned int ready = (seq * period + 2U) / 3U;
            int pos = ((int)(base + j) - 32) * FRAME_SAMPLES + (int)phase;

            if (fix) {
                active = le_voice_aec_guard_capture(&g, &a, &r, wall,
                    (count - j - 1U) * FRAME_SAMPLES, TIMEOUT_NS);
            } else {
                active = le_voice_reference_active(&r, wall, TIMEOUT_NS);
                (void)le_voice_aec_guard_update(&g, &a, &r, active, wall);
            }
            if (active)
                le_voice_reference_read_frame(&r, block, FRAME_SAMPLES);
            for (i = 0; i < FRAME_SAMPLES; ++i, ++pos) {
                int16_t want = pos >= 0 && (unsigned int)pos < ready ? expected[pos] : 0;
                errors += block[i] != want;
            }
        }
        base += count;
    }
    CHECK(!r.discontinuities && !r.malformed_packets && !r.overruns);
    le_voice_reference_close(&r);
    le_voice_aec_destroy(&a);
    close(fd);
    return errors;
}

static void test_t14_batches(void)
{
    const unsigned int batches[] = {1, 4, 8, 16, 19};
    unsigned int i, p, phase, late, before = 0, after = 0, runs = 0;
    for (i = 0; i < sizeof(batches) / sizeof(batches[0]); ++i)
        for (p = 1024; p <= 2048; p *= 2)
            for (phase = 0; phase < 160; phase += 32)
                for (late = 0; late < 3; ++late) {
                    before += batch_replay(p, phase, batches[i], late, 0);
                    after += batch_replay(p, phase, batches[i], late, 1);
                    ++runs;
                }
    printf("T14 batch schedules=%u mismatched samples: receipt=%u clock=%u\n",
           runs, before, after);
    CHECK(before > 0 && after == 0);
}

/* Advance the sample clock while idle; one long scheduling stall is not
 * drift. A real clock break is bounded, counted and re-anchored. */
static void test_t15_capture_bounds(void)
{
    struct le_voice_aec_guard g;
    struct le_voice_reference r = {0};
    struct le_voice_aec a = {0};
    const uint64_t t = 8000000000ULL;
    const uint64_t step = 10000000ULL;
    unsigned int i;

    le_voice_aec_guard_init(&g, "");
    CHECK(!le_voice_aec_guard_capture(&g, &a, &r, t, 160, TIMEOUT_NS));
    CHECK(g.capture_ns == 0); /* default off */
    le_voice_reference_set_preserve_fresh_edge(&r, 1, TIMEOUT_NS);
    CHECK(!le_voice_aec_guard_capture(&g, &a, &r, t + 3 * step, 480, TIMEOUT_NS));
    CHECK(g.capture_ns == t);
    for (i = 1; i <= 100; ++i) {
        uint64_t wall = t + (i < 20 ? 20 : i) * step;
        CHECK(!le_voice_aec_guard_capture(&g, &a, &r, wall, 0, TIMEOUT_NS));
        CHECK(g.capture_ns == t + i * step);
    }
    CHECK(g.max_backlog_ns == 19 * step && g.capture_reanchors == 0);
    for (i = 101; i <= 200; ++i)
        CHECK(!le_voice_aec_guard_capture(&g, &a, &r,
            t + i * step + 500000ULL, 0, TIMEOUT_NS));
    CHECK(g.capture_ns == t + 200 * step + 125000ULL);
    CHECK(!le_voice_aec_guard_capture(&g, &a, &r, t + 300 * step, 0, TIMEOUT_NS));
    CHECK(g.capture_ns == t + 300 * step && g.capture_reanchors == 1);
    /* FIONREAD can include a freshly queued burst. Never go backwards. */
    CHECK(!le_voice_aec_guard_capture(&g, &a, &r, t + 301 * step, 640, TIMEOUT_NS));
    CHECK(g.capture_ns >= t + 300 * step && g.capture_ns <= t + 301 * step);
    puts("T15 ok: dry clock, scheduling stall, drift, discontinuity and queue race");
}

int main(void)
{
    test_t1_one_packet_control_vs_optin();
    test_t2_phase_sweep_and_periods();
    test_t3_stale_rejection_and_resampler_cleanliness();
    test_t4_burst_drains();
    test_t5_silence_between_starts_and_aec_kept();
    test_t6_silent_programme_vs_missing_vs_dry();
    test_t7_sequence_and_malformed();
    test_t8_quiet_near_end_not_gated();
    test_t9_status_file();
    test_t10_abi_and_bounds();
    test_t11_clock();
    test_t12_postfilter();
    test_t13_paths();
    test_t14_batches();
    test_t15_capture_bounds();
    puts("test_voice_reference_edge: ALL 15 DISCRIMINATING SUITES PASSED");
    return 0;
}
