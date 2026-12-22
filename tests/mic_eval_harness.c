#define _POSIX_C_SOURCE 200809L

/*
 * Deterministic offline evaluation harness for the Radar microphone front end.
 *
 * Links directly against the real candidate C modules:
 *   voice_dsp.c, mic_beamformer.c, voice_reference.c,
 *   voice_aec_guard.c, voice_aec.c, voice_ns.c.
 *
 * Uses synthetic signals or operator-provided public fixtures only.
 * Synthetic scores are diagnostic engineering controls and are NOT claims of
 * room acoustic performance, stock firmware parity, or speech-recognition WER.
 */

#include "adapter/mic_array_geometry.h"
#include "adapter/mic_beamformer.h"
#include "adapter/voice_aec.h"
#include "adapter/voice_aec_guard.h"
#include "adapter/voice_dsp.h"
#include "adapter/voice_ns.h"
#include "adapter/voice_reference.h"

#include <errno.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define EVAL_PI 3.14159265358979323846
#define EVAL_RATE LE_VOICE_RATE
#define EVAL_REF_RATE LE_VOICE_REFERENCE_INPUT_RATE
#define EVAL_FRAME LE_VOICE_AEC_FRAME_SAMPLES
#define EVAL_REF_PERIOD LE_VOICE_REFERENCE_MAX_PACKET_FRAMES
#define EVAL_TIMEOUT_NS 250000000ULL
#define EVAL_SECONDS 6U
#define EVAL_SAMPLES (EVAL_RATE * EVAL_SECONDS)
#define EVAL_REF_SAMPLES (EVAL_REF_RATE * EVAL_SECONDS)

enum eval_stage {
    STAGE_RAW_LANE = 0,
    STAGE_CAL_SINGLE,
    STAGE_CAL_AVERAGE,
    STAGE_FIXED_BEAM,
    STAGE_EXP_GROUP_BEAM,
    STAGE_BEAM_AEC_CONTROL,
    STAGE_BEAM_AEC_OPTIN,
    STAGE_BEAM_AEC_NS,
    STAGE_COUNT
};

static const char *stage_names[STAGE_COUNT] = {
    "raw_lane",
    "cal_single",
    "cal_average",
    "fixed_beam",
    "exp_group_beam",
    "beam_aec_control",
    "beam_aec_optin",
    "beam_aec_ns"
};

struct eval_packet {
    struct le_voice_reference_header header;
    int16_t samples[EVAL_REF_PERIOD];
};

struct eval_metrics {
    double speech_band_db;
    double noise_floor_db;
    double speech_snr_db;
    double distortion_pct;
    double correlation;
    double residual_echo_db;
    double startup_echo_db;
    double erle_db;
    double chain_db;
    double linear_erle_db;
    uint64_t residual_blocks;
    int erle_valid;
    double cal_gain_err_db;
    unsigned long clip_count;
    double clip_pct;
    int latency_samples;
    double latency_ms;
    unsigned long beam_switches;
    int selected_az_deg;
    unsigned int ref_underflows;
    struct le_voice_reference_diag ref_diag;
};

struct scenario_config {
    const char *name;
    double speech_az_deg;
    double speech_amp;
    double fan_az_deg;
    double fan_amp;
    double sensor_noise_rms;
    double echo_gain;
    int has_speech;
    int has_farend;
    int farend_two_sessions;
    int farend_uncorrelated_ref;
    int farend_missing_ref;
    int overdrive_clip;
};

/* Realistic non-unity IDME Q14 calibration gains (unity = 16384). */
static const int default_miccal[LE_VOICE_LOGICAL_CHANNELS] = {
    15400, 17300, 15900, 17100, 15100, 16384, 16700
};

static uint8_t g_raw_buf[EVAL_SAMPLES * LE_VOICE_RAW_FRAME_BYTES];
static int16_t g_clean_ref[EVAL_SAMPLES];
static int16_t g_echo_mic[EVAL_SAMPLES];
static int16_t g_farend_48k[EVAL_REF_SAMPLES];
static int16_t g_farend_ref_48k[EVAL_REF_SAMPLES];
static int16_t g_stage_out[EVAL_SAMPLES];
/* Scratch for synthetic scoring only. Fixture mode accepts variable lengths. */
static int16_t g_before_aec[EVAL_SAMPLES];
static int16_t g_after_linear[EVAL_SAMPLES];
static float g_tmp_speech[EVAL_SAMPLES];
static float g_tmp_fan[EVAL_SAMPLES];
static float g_lane_accum[EVAL_SAMPLES][LE_VOICE_LOGICAL_CHANNELS];

static uint32_t rng_next(uint32_t *state)
{
    *state = (*state) * 1664525U + 1013904223U;
    return *state;
}

static double rng_gaussian(uint32_t *state)
{
    double sum = 0.0;
    int i;

    for (i = 0; i < 12; ++i)
        sum += (double)(rng_next(state) >> 8) / 16777216.0;
    return sum - 6.0;
}

static int16_t clamp_s16(double v)
{
    if (v > 32767.0)
        return 32767;
    if (v < -32768.0)
        return -32768;
    return (int16_t)lrint(v);
}

static void pack_s16_to_s24_3le(int16_t sample, uint8_t out[3])
{
    uint32_t word = ((uint32_t)(int32_t)sample << 8) & 0x00ffffffU;

    out[0] = (uint8_t)word;
    out[1] = (uint8_t)(word >> 8);
    out[2] = (uint8_t)(word >> 16);
}

static void mic_xy(unsigned int lane, double *x, double *y)
{
    double radius = LE_MIC_ARRAY_RING_RADIUS_UM * 1e-6;
    double angle;

    if (lane == LE_MIC_ARRAY_CENTRE_LANE) {
        *x = 0.0;
        *y = 0.0;
        return;
    }
    angle = (LE_MIC_ARRAY_LANE0_AZIMUTH_DEG +
             (double)lane * LE_MIC_ARRAY_RING_STEP_DEG) * EVAL_PI / 180.0;
    *x = radius * cos(angle);
    *y = radius * sin(angle);
}

/* Add a far-field plane wave from azimuth_deg onto all 7 microphones. */
static void add_plane_wave(const float *src, size_t n, double az_deg,
                           float (*lanes)[LE_VOICE_LOGICAL_CHANNELS])
{
    double c = LE_MIC_ARRAY_SPEED_OF_SOUND_MM_S * 1e-3;
    double ux = cos(az_deg * EVAL_PI / 180.0);
    double uy = sin(az_deg * EVAL_PI / 180.0);
    unsigned int m;

    for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
        double x, y, delay;
        size_t i;

        mic_xy(m, &x, &y);
        delay = -(x * ux + y * uy) / c * (double)EVAL_RATE;
        for (i = 0; i < n; ++i) {
            double acc = 0.0;
            int k;

            for (k = -8; k <= 8; ++k) {
                double t = (double)k - delay;
                double h = fabs(t) < 1e-9 ? 1.0
                                          : sin(EVAL_PI * t) / (EVAL_PI * t);
                double w = 0.5 + 0.5 * cos(EVAL_PI * t / 9.0);
                long j = (long)i - k;

                if (j >= 0 && (size_t)j < n)
                    acc += h * w * (double)src[j];
            }
            lanes[i][m] += (float)acc;
        }
    }
}

/*
 * Speech-like active intervals: 2.0..5.6 s, syllabic 220 ms on / 180 ms off
 * after a 2.0 s settling/noise-floor preamble.
 */
static int in_speech_window(size_t i)
{
    size_t start = EVAL_RATE * 2U;
    size_t end = EVAL_RATE * 5U + EVAL_RATE * 6U / 10U;
    size_t period = EVAL_RATE * 4U / 10U;
    size_t on = EVAL_RATE * 22U / 100U;

    if (i < start || i >= end)
        return 0;
    return ((i - start) % period) < on;
}

static int in_farend_window(const struct scenario_config *sc, size_t i_16k)
{
    if (!sc->has_farend)
        return 0;
    if (sc->farend_two_sessions) {
        /*
         * Packet-aligned sessions with matching 2 ms phase mod 10 ms:
         *   Session 1: 0.128..3.584 s (trains AEC)
         *   Idle gap:  3.584..3.968 s (384 ms > 250 ms timeout)
         *   Session 2: 3.968..5.760 s (tests rising-edge preservation)
         */
        size_t s1_a = 2048U;
        size_t s1_b = 57344U;
        size_t s2_a = 63488U;
        size_t s2_b = 92160U;

        return (i_16k >= s1_a && i_16k < s1_b) ||
               (i_16k >= s2_a && i_16k < s2_b);
    }
    return i_16k >= EVAL_RATE / 2U && i_16k < EVAL_RATE * 55U / 10U;
}

static void synthesize_scenario(const struct scenario_config *sc,
                                const int miccal[LE_VOICE_LOGICAL_CHANNELS])
{
    uint32_t seed_speech = 0x51a7c001U;
    uint32_t seed_fan = 0xfa009911U;
    uint32_t seed_far = 0x3c0055aaU;
    uint32_t seed_uncorr = 0x99887766U;
    uint32_t seed_sensor = 0x11223344U;
    size_t i;
    unsigned int m;

    memset(g_lane_accum, 0, sizeof(g_lane_accum));
    memset(g_clean_ref, 0, sizeof(g_clean_ref));
    memset(g_echo_mic, 0, sizeof(g_echo_mic));
    memset(g_farend_48k, 0, sizeof(g_farend_48k));
    memset(g_farend_ref_48k, 0, sizeof(g_farend_ref_48k));

    /* 1. Synthesize clean near-end speech-like bursts (300-3400 Hz formants). */
    for (i = 0; i < EVAL_SAMPLES; ++i) {
        double v = 0.0;

        if (sc->has_speech && in_speech_window(i)) {
            double t = (double)i / (double)EVAL_RATE;
            size_t local = (i - EVAL_RATE * 2U) % (EVAL_RATE * 4U / 10U);
            double env = 1.0;

            if (local < 160U)
                env = (double)local / 160.0;
            else if (local > (EVAL_RATE * 22U / 100U) - 160U)
                env = (double)((EVAL_RATE * 22U / 100U) - local) / 160.0;
            v = 0.42 * sin(2.0 * EVAL_PI * 520.0 * t) +
                0.30 * sin(2.0 * EVAL_PI * 1180.0 * t + 0.4) +
                0.20 * sin(2.0 * EVAL_PI * 2250.0 * t + 1.1) +
                0.12 * sin(2.0 * EVAL_PI * 3100.0 * t + 2.0) +
                0.12 * rng_gaussian(&seed_speech);
            v *= env * sc->speech_amp;
        }
        g_tmp_speech[i] = (float)v;
        g_clean_ref[i] = clamp_s16(v);
    }
    if (sc->has_speech)
        add_plane_wave(g_tmp_speech, EVAL_SAMPLES, sc->speech_az_deg,
                       g_lane_accum);

    /* 2. Synthesize steady directional fan-like noise. */
    if (sc->fan_amp > 0.0) {
        for (i = 0; i < EVAL_SAMPLES; ++i) {
            double t = (double)i / (double)EVAL_RATE;
            double fan = 0.35 * sin(2.0 * EVAL_PI * 180.0 * t) +
                         0.20 * sin(2.0 * EVAL_PI * 360.0 * t + 0.7) +
                         0.65 * rng_gaussian(&seed_fan);
            g_tmp_fan[i] = (float)(fan * sc->fan_amp);
        }
        add_plane_wave(g_tmp_fan, EVAL_SAMPLES, sc->fan_az_deg, g_lane_accum);
    }

    /* 3. Synthesize 48 kHz far-end programme and its acoustic echo at 16 kHz. */
    if (sc->has_farend) {
        for (i = 0; i < EVAL_REF_SAMPLES; ++i) {
            size_t i_16k = i / 3U;

            if (in_farend_window(sc, i_16k)) {
                double p = 7000.0 * rng_gaussian(&seed_far);
                double u = 7000.0 * rng_gaussian(&seed_uncorr);

                g_farend_48k[i] = clamp_s16(p);
                g_farend_ref_48k[i] = sc->farend_uncorrelated_ref
                    ? clamp_s16(u) : g_farend_48k[i];
            }
        }
        /* Acoustic speaker->mic impulse response: direct + reflection. */
        for (i = 0; i < EVAL_SAMPLES; ++i) {
            double echo = 0.0;

            if (i >= 320U) {
                size_t idx = (i - 320U) * 3U;
                double s16 = ((double)g_farend_48k[idx] +
                              (double)g_farend_48k[idx + 1U] +
                              (double)g_farend_48k[idx + 2U]) / 3.0;
                echo += 0.78 * s16;
            }
            if (i >= 448U) {
                size_t idx = (i - 448U) * 3U;
                double s16 = ((double)g_farend_48k[idx] +
                              (double)g_farend_48k[idx + 1U] +
                              (double)g_farend_48k[idx + 2U]) / 3.0;
                echo += 0.22 * s16;
            }
            echo *= sc->echo_gain;
            g_echo_mic[i] = clamp_s16(echo);
            for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m)
                g_lane_accum[i][m] += (float)echo;
        }
    }

    /* 4. Add sensor floor, apply inverse miccal (simulating uncalibrated ADC
     *    sensitivity so direct Q14 calibration recovers unity), and pack 9-ch
     *    left-justified S24_3LE with sentinel data on reserved lanes 7 & 8. */
    for (i = 0; i < EVAL_SAMPLES; ++i) {
        uint8_t *frame = g_raw_buf + i * LE_VOICE_RAW_FRAME_BYTES;

        for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
            double s = (double)g_lane_accum[i][m] +
                       sc->sensor_noise_rms * rng_gaussian(&seed_sensor);
            double uncal = s * ((double)LE_VOICE_MICCAL_UNITY /
                                (double)miccal[m]);

            if (sc->overdrive_clip)
                uncal *= 12.0;
            pack_s16_to_s24_3le(clamp_s16(uncal),
                                frame + m * LE_VOICE_BYTES_PER_SAMPLE);
        }
        /* Reserved lanes 7 & 8: unrelated sentinel (never loopback). */
        pack_s16_to_s24_3le((i & 16U) ? 12000 : -12000,
                            frame + 7U * LE_VOICE_BYTES_PER_SAMPLE);
        pack_s16_to_s24_3le((i & 8U) ? -9000 : 9000,
                            frame + 8U * LE_VOICE_BYTES_PER_SAMPLE);
    }
}

/* Compute speech-band (300-3400 Hz) RMS via 256-pt windowed DFT blocks. */
static double speech_band_rms(const int16_t *pcm, size_t first, size_t count)
{
    double total_energy = 0.0;
    size_t blocks = 0;
    size_t pos;

    if (count < 256U)
        return 0.0;
    for (pos = first; pos + 256U <= first + count; pos += 128U) {
        unsigned int k;
        double band_e = 0.0;

        /* Bins 5..54 at 16 kHz / 256 = 312.5..3375 Hz. */
        for (k = 5U; k <= 54U; ++k) {
            double re = 0.0, im = 0.0;
            unsigned int n;
            double wstep = -2.0 * EVAL_PI * (double)k / 256.0;

            for (n = 0; n < 256U; ++n) {
                double win = 0.5 - 0.5 * cos(2.0 * EVAL_PI * (double)n / 256.0);
                double x = (double)pcm[pos + n] * win;
                double ang = wstep * (double)n;

                re += x * cos(ang);
                im += x * sin(ang);
            }
            /* Parseval factor for Hann window (sum(w^2) = 96) and 2x one-sided. */
            band_e += 2.0 * (re * re + im * im) / (256.0 * 96.0);
        }
        total_energy += band_e;
        ++blocks;
    }
    return blocks ? sqrt(total_energy / (double)blocks) : 0.0;
}

static double rms_range(const int16_t *pcm, size_t first, size_t count)
{
    double acc = 0.0;
    size_t i;

    if (count == 0)
        return 0.0;
    for (i = 0; i < count; ++i) {
        double v = (double)pcm[first + i];
        acc += v * v;
    }
    return sqrt(acc / (double)count);
}

static double to_dbfs(double rms)
{
    return 20.0 * log10((rms + 1e-6) / 32768.0);
}

static int find_best_lag(const int16_t *ref, const int16_t *out,
                         size_t first, size_t count, int max_lag,
                         double *out_corr, double *out_dist_pct)
{
    double best_corr = -2.0;
    int best_lag = 0;
    int lag;

    for (lag = 0; lag <= max_lag; ++lag) {
        double dot = 0.0, er = 0.0, eo = 0.0;
        size_t i;

        for (i = 0; i < count; ++i) {
            double r = (double)ref[first + i];
            double o = (double)out[first + i + (size_t)lag];

            dot += r * o;
            er += r * r;
            eo += o * o;
        }
        if (er > 1.0 && eo > 1.0) {
            double corr = dot / sqrt(er * eo);

            if (corr > best_corr) {
                best_corr = corr;
                best_lag = lag;
            }
        }
    }
    if (out_corr)
        *out_corr = best_corr > -1.0 ? best_corr : 0.0;
    if (out_dist_pct) {
        /* Scale-invariant residual error % vs delayed clean reference. */
        double dot = 0.0, er = 0.0, err = 0.0;
        double gain;
        size_t i;

        for (i = 0; i < count; ++i) {
            double r = (double)ref[first + i];
            double o = (double)out[first + i + (size_t)best_lag];

            dot += r * o;
            er += r * r;
        }
        gain = er > 1.0 ? dot / er : 0.0;
        for (i = 0; i < count; ++i) {
            double d = (double)out[first + i + (size_t)best_lag] -
                       gain * (double)ref[first + i];

            err += d * d;
        }
        *out_dist_pct = er > 1.0 ? 100.0 * sqrt(err / er) : 0.0;
    }
    return best_lag;
}

static int make_sock_path(char *buf, size_t size, unsigned int id)
{
    const char *tmp = getenv("TMPDIR");
    int n;

    if (!tmp || !tmp[0])
        tmp = "/tmp";
    n = snprintf(buf, size, "%s/m%ld_%u.s", tmp, (long)getpid(), id);
    return (n > 0 && (size_t)n < size) ? 0 : -1;
}

static int run_stage_on_buffers(
    enum eval_stage stage,
    const uint8_t *raw_frames,
    size_t num_frames,
    const int16_t *ref_48k,
    size_t ref_48k_samples,
    const int miccal[LE_VOICE_LOGICAL_CHANNELS],
    int has_farend,
    int missing_ref_during_active,
    int ns_attenuation_db,
    int16_t *out_pcm,
    struct eval_metrics *metrics)
{
    static const uint8_t identity[LE_VOICE_LOGICAL_CHANNELS] =
        {0, 1, 2, 3, 4, 5, 6};
    static struct le_beamformer bf;
    static struct le_voice_reference ref;
    static struct le_voice_ns ns;
    struct le_voice_calibration cal;
    struct le_voice_highpass hpf;
    struct le_voice_aec_guard guard;
    struct le_voice_aec aec;
    struct sockaddr_un addr;
    char sock_path[108];
    int use_aec = (stage == STAGE_BEAM_AEC_CONTROL ||
                   stage == STAGE_BEAM_AEC_OPTIN ||
                   stage == STAGE_BEAM_AEC_NS);
    int use_ns = (stage == STAGE_BEAM_AEC_NS);
    int opt_in_ref = (stage == STAGE_BEAM_AEC_OPTIN ||
                      stage == STAGE_BEAM_AEC_NS);
    int sender_fd = -1;
    uint32_t seq = 0;
    size_t ref_pos = 0;
    uint64_t epoch = 10000000000ULL;
    size_t i;
    int rc = 0;

    memset(&ref, 0, sizeof(ref));
    ref.fd = -1;
    memset(&aec, 0, sizeof(aec));
    memset(metrics, 0, sizeof(*metrics));
    le_voice_calibration_init(&cal, miccal, identity,
                              LE_VOICE_CALIBRATION_DIRECT_Q14);
    le_voice_highpass_init(&hpf);
    if (le_beamformer_init(&bf, LE_BEAM_DEFAULT_MIC_MASK,
                           LE_BEAM_DEFAULT_BEAMS) < 0)
        return -1;
    if (stage == STAGE_EXP_GROUP_BEAM)
        le_beamformer_set_experimental_group_select(&bf, 1);

    if (use_aec) {
        if (make_sock_path(sock_path, sizeof(sock_path), (unsigned int)stage) < 0)
            return -1;
        if (le_voice_reference_open(&ref, sock_path) < 0)
            return -1;
        if (opt_in_ref)
            le_voice_reference_set_preserve_fresh_edge(&ref, 1, EVAL_TIMEOUT_NS);
        if (le_voice_aec_init(&aec, EVAL_FRAME,
                              LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES) < 0) {
            le_voice_reference_close(&ref);
            return -1;
        }
        aec.residual_enabled = opt_in_ref;
        le_voice_aec_guard_init(&guard, "");
        sender_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
        if (sender_fd < 0) {
            rc = -1;
            goto cleanup;
        }
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strcpy(addr.sun_path, sock_path);
    }
    if (use_ns) {
        if (le_voice_ns_init(&ns, ns_attenuation_db) < 0) {
            rc = -1;
            goto cleanup;
        }
        le_voice_ns_set_bootstrap(&ns, 1);
    }

    /* Process 10 ms (160-sample) frames identically to micd -> waked -> ns. */
    for (i = 0; i + EVAL_FRAME <= num_frames; i += EVAL_FRAME) {
        int16_t mono[EVAL_FRAME];
        int16_t clean[EVAL_FRAME];
        size_t k;
        uint64_t now_ns = epoch + (uint64_t)i * 1000000000ULL / EVAL_RATE;

        for (k = 0; k < EVAL_FRAME; ++k) {
            const uint8_t *rf =
                raw_frames + (i + k) * LE_VOICE_RAW_FRAME_BYTES;
            int16_t logical[LE_VOICE_LOGICAL_CHANNELS];
            int16_t s;

            if (stage == STAGE_RAW_LANE) {
                mono[k] = le_voice_unpack_s24_3le(rf);
                continue;
            }
            le_voice_decode_calibrated(rf, &cal, logical);
            s = le_beamformer_sample(&bf, logical);
            if (stage == STAGE_CAL_SINGLE)
                s = le_mic_mix_single(logical, LE_BEAM_DEFAULT_MIC_MASK, -1);
            else if (stage == STAGE_CAL_AVERAGE)
                s = le_mic_mix_average(logical, LE_BEAM_DEFAULT_MIC_MASK);
            mono[k] = le_voice_highpass_sample(&hpf, s);
        }

        if (use_aec) {
            if (out_pcm == g_stage_out && num_frames == EVAL_SAMPLES) {
                memcpy(g_before_aec + i, mono, sizeof(mono));
                memcpy(g_after_linear + i, mono, sizeof(mono));
            }
            /* Publish 48 kHz reference packets whose nominal time <= now_ns. */
            while (has_farend && ref_48k &&
                   ref_pos + EVAL_REF_PERIOD <= ref_48k_samples) {
                uint64_t pkt_ns = epoch + (uint64_t)ref_pos * 1000000000ULL /
                                              EVAL_REF_RATE;
                int any_nz = 0;
                size_t p;

                if (pkt_ns > now_ns)
                    break;
                for (p = 0; p < EVAL_REF_PERIOD; ++p) {
                    if (ref_48k[ref_pos + p] != 0) {
                        any_nz = 1;
                        break;
                    }
                }
                /* Only publish while far-end audio is active (matching Platform
                 * audio_engine which closes PCM while idle). */
                if (any_nz) {
                    if (missing_ref_during_active &&
                        ((ref_pos / EVAL_REF_PERIOD) % 5U) != 0U) {
                        /* Deliver only 1 of every 5 packets (~213 ms < 250 ms
                         * timeout) so AEC stays active while missing reference
                         * causes heavy underflows across quiet near speech. */
                        ref_pos += EVAL_REF_PERIOD;
                        continue;
                    }
                    {
                        struct eval_packet pkt;
                        size_t bytes = sizeof(pkt.header) +
                                       EVAL_REF_PERIOD * sizeof(int16_t);

                        memset(&pkt.header, 0, sizeof(pkt.header));
                        pkt.header.magic = LE_VOICE_REFERENCE_MAGIC;
                        pkt.header.version = LE_VOICE_REFERENCE_VERSION;
                        pkt.header.header_bytes = sizeof(pkt.header);
                        pkt.header.sequence = seq++;
                        pkt.header.sample_rate = EVAL_REF_RATE;
                        pkt.header.channels = 1;
                        pkt.header.frames = missing_ref_during_active
                            ? 48U : EVAL_REF_PERIOD;
                        pkt.header.activity_mask = 1;
                        pkt.header.render_sample = ref_pos;
                        pkt.header.monotonic_ns = pkt_ns;
                        if (missing_ref_during_active) {
                            memset(pkt.samples, 0,
                                   pkt.header.frames * sizeof(int16_t));
                            bytes = sizeof(pkt.header) +
                                    pkt.header.frames * sizeof(int16_t);
                        } else {
                            memcpy(pkt.samples, ref_48k + ref_pos,
                                   EVAL_REF_PERIOD * sizeof(int16_t));
                        }
                        if (sendto(sender_fd, &pkt, bytes, MSG_DONTWAIT,
                                   (const struct sockaddr *)&addr,
                                   (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                                               strlen(sock_path) + 1U)) != (ssize_t)bytes) {
                            rc = -1;
                            goto cleanup;
                        }
                    }
                }
                ref_pos += EVAL_REF_PERIOD;
            }
            if (le_voice_reference_drain(&ref) < 0) {
                rc = -1;
                goto cleanup;
            }
            {
                int active = le_voice_reference_active(&ref, now_ns,
                                                       EVAL_TIMEOUT_NS);
                int16_t far_end[EVAL_FRAME];

                (void)le_voice_aec_guard_update(&guard, &aec, &ref, active,
                                                now_ns);
                if (active) {
                    unsigned int before = ref.underflows;
                    le_voice_reference_read_frame(&ref, far_end, EVAL_FRAME);
                    le_voice_aec_process(&aec, mono, far_end, clean);
                    if (out_pcm == g_stage_out && num_frames == EVAL_SAMPLES)
                        memcpy(g_after_linear + i, clean, sizeof(clean));
                    le_voice_aec_postfilter(&aec, mono, far_end, clean,
                                            before == ref.underflows);
                } else {
                    memcpy(clean, mono, sizeof(clean));
                }
            }
        } else {
            memcpy(clean, mono, sizeof(clean));
        }

        if (use_ns)
            le_voice_ns_process(&ns, clean, EVAL_FRAME);
        memcpy(out_pcm + i, clean, sizeof(clean));
    }

    /* Count clipping over full output. */
    for (i = 0; i < num_frames; ++i) {
        if (out_pcm[i] == INT16_MAX || out_pcm[i] == INT16_MIN)
            ++metrics->clip_count;
    }
    metrics->clip_pct = num_frames
        ? 100.0 * (double)metrics->clip_count / (double)num_frames
        : 0.0;
    metrics->beam_switches = bf.switches;
    metrics->selected_az_deg = le_beamformer_selected_azimuth(&bf);
    if (use_aec) {
        metrics->ref_underflows = ref.underflows;
        metrics->residual_blocks = aec.residual_blocks;
        le_voice_reference_get_diagnostics(&ref, &metrics->ref_diag);
    }

cleanup:
    if (sender_fd >= 0)
        close(sender_fd);
    if (use_aec) {
        le_voice_aec_destroy(&aec);
        le_voice_reference_close(&ref);
    }
    return rc;
}

static void score_synthetic(const struct scenario_config *sc,
                            enum eval_stage stage,
                            const int16_t *out,
                            struct eval_metrics *m)
{
    int max_lag = (stage == STAGE_BEAM_AEC_NS) ? 600 : 350;
    size_t lag_offset = 0;

    if (sc->has_speech) {
        /* Measure latency and waveform fidelity on settled speech (3.2..4.8 s). */
        m->latency_samples = find_best_lag(g_clean_ref, out, EVAL_RATE * 32U / 10U,
                                           EVAL_RATE * 14U / 10U, max_lag,
                                           &m->correlation, &m->distortion_pct);
        m->latency_ms = 1000.0 * (double)m->latency_samples / (double)EVAL_RATE;
        lag_offset = (size_t)(m->latency_samples > 0 ? m->latency_samples : 0);

        /* Speech-band RMS over a clean burst interior (3.25..3.40 s). */
        {
            double sp = speech_band_rms(out, EVAL_RATE * 325U / 100U + lag_offset,
                                        EVAL_RATE * 15U / 100U);
            double ref_sp = speech_band_rms(g_clean_ref,
                                            EVAL_RATE * 325U / 100U,
                                            EVAL_RATE * 15U / 100U);
            double nf = rms_range(out, EVAL_RATE * 12U / 10U + lag_offset,
                                  EVAL_RATE * 5U / 10U);

            m->speech_band_db = to_dbfs(sp);
            m->noise_floor_db = to_dbfs(nf);
            m->speech_snr_db = 20.0 * log10((sp + 1e-6) / (nf + 1e-6));
            m->cal_gain_err_db = 20.0 * log10((sp + 1e-6) / (ref_sp + 1e-6));
        }
    } else {
        m->latency_samples = (stage >= STAGE_FIXED_BEAM)
            ? (stage == STAGE_BEAM_AEC_NS
                   ? (int)(LE_BEAM_FFT + LE_VOICE_NS_LATENCY_SAMPLES)
                   : (int)LE_BEAM_FFT)
            : 0;
        m->latency_ms = 1000.0 * (double)m->latency_samples / (double)EVAL_RATE;
        lag_offset = (size_t)m->latency_samples;
        m->noise_floor_db = to_dbfs(
            rms_range(out, EVAL_RATE * 365U / 100U + lag_offset,
                      EVAL_RATE * 2U / 10U));
    }

    if (sc->has_farend) {
        size_t echo_start = sc->farend_two_sessions
            ? 63488U : EVAL_RATE * 5U / 10U;
        size_t steady_start = sc->farend_two_sessions
            ? EVAL_RATE * 46U / 10U : EVAL_RATE * 40U / 10U;
        size_t startup_win = 640U; /* first 40 ms of session 2 (packet 93) */
        size_t steady_win = EVAL_RATE * 8U / 10U;
        double in_steady = rms_range(g_echo_mic, steady_start, steady_win);
        double out_steady = rms_range(out, steady_start + lag_offset,
                                      steady_win);
        /* Delay by acoustic echo delay (20 ms = 320 samples) to inspect exact
         * echo arrival window of the first packet after idle->active edge. */
        double out_startup = rms_range(out, echo_start + 320U + lag_offset,
                                       startup_win);

        m->residual_echo_db = to_dbfs(out_steady);
        m->startup_echo_db = to_dbfs(out_startup);
        /* Echo-only measurements: the old chain score includes array
         * attenuation. Do not count it as cancellation. Score both AEC
         * variants at the same sample positions and exclude post-NS,
         * missing-reference and mixed speech from the ERLE column. */
        if (!sc->has_speech && sc->echo_gain > 0.0) {
            m->chain_db = 20.0 * log10((in_steady + 1e-6) / (out_steady + 1e-6));
            if (stage == STAGE_BEAM_AEC_CONTROL || stage == STAGE_BEAM_AEC_OPTIN) {
                double pre = rms_range(g_before_aec, steady_start + lag_offset,
                                       steady_win);
                double linear = rms_range(g_after_linear, steady_start + lag_offset,
                                          steady_win);
                m->linear_erle_db = 20.0 * log10((pre + 1e-6) / (linear + 1e-6));
                m->erle_valid = pre > 1.0 && out_steady > 0.0 && linear > 0.0;
                m->erle_db = 20.0 * log10((pre + 1e-6) / (out_steady + 1e-6));
            }
        }
    }
}

static int write_wav_s16_mono(const char *path, const int16_t *samples,
                              size_t count, uint32_t sample_rate)
{
    uint8_t hdr[44];
    uint32_t data_bytes = (uint32_t)(count * 2U);
    uint32_t riff_bytes = 36U + data_bytes;
    uint32_t byte_rate = sample_rate * 2U;
    FILE *f = fopen(path, "wb");

    if (!f)
        return -1;
    memcpy(hdr + 0, "RIFF", 4);
    hdr[4] = (uint8_t)(riff_bytes & 0xffU);
    hdr[5] = (uint8_t)((riff_bytes >> 8) & 0xffU);
    hdr[6] = (uint8_t)((riff_bytes >> 16) & 0xffU);
    hdr[7] = (uint8_t)((riff_bytes >> 24) & 0xffU);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    hdr[16] = 16; hdr[17] = 0; hdr[18] = 0; hdr[19] = 0;
    hdr[20] = 1;  hdr[21] = 0; /* PCM */
    hdr[22] = 1;  hdr[23] = 0; /* mono */
    hdr[24] = (uint8_t)(sample_rate & 0xffU);
    hdr[25] = (uint8_t)((sample_rate >> 8) & 0xffU);
    hdr[26] = (uint8_t)((sample_rate >> 16) & 0xffU);
    hdr[27] = (uint8_t)((sample_rate >> 24) & 0xffU);
    hdr[28] = (uint8_t)(byte_rate & 0xffU);
    hdr[29] = (uint8_t)((byte_rate >> 8) & 0xffU);
    hdr[30] = (uint8_t)((byte_rate >> 16) & 0xffU);
    hdr[31] = (uint8_t)((byte_rate >> 24) & 0xffU);
    hdr[32] = 2;  hdr[33] = 0; /* block align */
    hdr[34] = 16; hdr[35] = 0; /* bits per sample */
    memcpy(hdr + 36, "data", 4);
    hdr[40] = (uint8_t)(data_bytes & 0xffU);
    hdr[41] = (uint8_t)((data_bytes >> 8) & 0xffU);
    hdr[42] = (uint8_t)((data_bytes >> 16) & 0xffU);
    hdr[43] = (uint8_t)((data_bytes >> 24) & 0xffU);

    if (fwrite(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        fwrite(samples, sizeof(int16_t), count, f) != count) {
        (void)fclose(f);
        return -1;
    }
    return fclose(f) == 0 ? 0 : -1;
}

static int parse_stage(const char *name)
{
    int s;

    for (s = 0; s < STAGE_COUNT; ++s) {
        if (strcmp(name, stage_names[s]) == 0)
            return s;
    }
    return -1;
}

static int parse_miccal_csv(const char *csv, int out[LE_VOICE_LOGICAL_CHANNELS])
{
    const char *p = csv;
    int i;

    for (i = 0; i < LE_VOICE_LOGICAL_CHANNELS; ++i) {
        char *end = NULL;
        long v;

        errno = 0;
        v = strtol(p, &end, 10);
        if (errno || end == p || v <= 0 || v > 65535)
            return -1;
        out[i] = (int)v;
        if (i + 1 < LE_VOICE_LOGICAL_CHANNELS) {
            if (*end != ',')
                return -1;
            p = end + 1;
        } else if (*end != '\0') {
            return -1;
        }
    }
    return 0;
}

static int run_fixture_mode(const char *in_raw, const char *in_ref,
                            const char *out_dir, const char *stage_arg,
                            const int miccal[LE_VOICE_LOGICAL_CHANNELS],
                            int ns_db)
{
    FILE *f_raw = NULL;
    FILE *f_ref = NULL;
    uint8_t *raw_data = NULL;
    int16_t *ref_data = NULL;
    int16_t *out_data = NULL;
    long raw_bytes = 0, ref_bytes = 0;
    size_t num_frames = 0, ref_samples = 0;
    int first_stage = 0, last_stage = STAGE_COUNT - 1, s;
    int rc = -1;

    if (!in_raw || !out_dir) {
        fprintf(stderr, "fixture mode requires --in-raw and --out-dir\n");
        return -1;
    }
    if (stage_arg && strcmp(stage_arg, "all") != 0) {
        first_stage = parse_stage(stage_arg);
        if (first_stage < 0) {
            fprintf(stderr, "unknown stage: %s\n", stage_arg);
            return -1;
        }
        last_stage = first_stage;
    }
    f_raw = fopen(in_raw, "rb");
    if (!f_raw || fseek(f_raw, 0, SEEK_END) != 0 ||
        (raw_bytes = ftell(f_raw)) <= 0 || fseek(f_raw, 0, SEEK_SET) != 0) {
        fprintf(stderr, "unable to read raw fixture: %s\n", in_raw);
        goto out;
    }
    num_frames = (size_t)raw_bytes / LE_VOICE_RAW_FRAME_BYTES;
    num_frames -= num_frames % EVAL_FRAME;
    if (num_frames == 0) {
        fprintf(stderr, "raw fixture too short (< 160 frames)\n");
        goto out;
    }
    raw_data = (uint8_t *)malloc(num_frames * LE_VOICE_RAW_FRAME_BYTES);
    out_data = (int16_t *)calloc(num_frames, sizeof(int16_t));
    if (!raw_data || !out_data ||
        fread(raw_data, LE_VOICE_RAW_FRAME_BYTES, num_frames, f_raw) !=
            num_frames)
        goto out;

    if (in_ref && in_ref[0]) {
        f_ref = fopen(in_ref, "rb");
        if (!f_ref || fseek(f_ref, 0, SEEK_END) != 0 ||
            (ref_bytes = ftell(f_ref)) < 0 || fseek(f_ref, 0, SEEK_SET) != 0) {
            fprintf(stderr, "unable to read ref fixture: %s\n", in_ref);
            goto out;
        }
        ref_samples = (size_t)ref_bytes / sizeof(int16_t);
        if (ref_samples > 0) {
            ref_data = (int16_t *)malloc(ref_samples * sizeof(int16_t));
            if (!ref_data ||
                fread(ref_data, sizeof(int16_t), ref_samples, f_ref) !=
                    ref_samples)
                goto out;
        }
    }

    (void)mkdir(out_dir, 0755);
    for (s = first_stage; s <= last_stage; ++s) {
        struct eval_metrics m;
        char wav_path[512];
        char meta_path[512];
        FILE *mf;
        double sb_db;

        if (run_stage_on_buffers((enum eval_stage)s, raw_data, num_frames,
                                 ref_data, ref_samples, miccal,
                                 ref_data != NULL, 0, ns_db, out_data, &m) < 0)
            goto out;
        sb_db = to_dbfs(speech_band_rms(out_data, 0, num_frames));
        if (snprintf(wav_path, sizeof(wav_path), "%s/%s.wav",
                     out_dir, stage_names[s]) >= (int)sizeof(wav_path) ||
            snprintf(meta_path, sizeof(meta_path), "%s/%s.meta.json",
                     out_dir, stage_names[s]) >= (int)sizeof(meta_path))
            goto out;
        if (write_wav_s16_mono(wav_path, out_data, num_frames, EVAL_RATE) < 0)
            goto out;
        mf = fopen(meta_path, "w");
        if (!mf)
            goto out;
        fprintf(
            mf,
            "{\n"
            "  \"stage\": \"%s\",\n"
            "  \"sample_rate\": %u,\n"
            "  \"channels\": 1,\n"
            "  \"frames\": %zu,\n"
            "  \"opt_in_ref_edge\": %s,\n"
            "  \"residual_blocks\": %llu,\n"
            "  \"ns_bootstrap\": %s,\n"
            "  \"opt_in_beam_group\": %s,\n"
            "  \"ns_attenuation_db\": %d,\n"
            "  \"speech_band_dbfs\": %.2f,\n"
            "  \"clip_count\": %lu,\n"
            "  \"clip_pct\": %.4f,\n"
            "  \"beam_switches\": %lu,\n"
            "  \"selected_azimuth_deg\": %d,\n"
            "  \"ref_underflows\": %u,\n"
            "  \"ref_short_start\": %llu,\n"
            "  \"ref_short_mid\": %llu,\n"
            "  \"ref_short_after_last\": %llu,\n"
            "  \"ref_dry_frames\": %llu,\n"
            "  \"ref_edge_preserves\": %llu,\n"
            "  \"scoring_note\": \"Score WAV with frozen external recognizer for WER and first/last-word retention\"\n"
            "}\n",
            stage_names[s], (unsigned)EVAL_RATE, num_frames,
            (s == STAGE_BEAM_AEC_OPTIN || s == STAGE_BEAM_AEC_NS)
                ? "true" : "false",
            (unsigned long long)m.residual_blocks,
            s == STAGE_BEAM_AEC_NS ? "true" : "false",
            (s == STAGE_EXP_GROUP_BEAM) ? "true" : "false",
            (s == STAGE_BEAM_AEC_NS) ? ns_db : 0,
            sb_db, m.clip_count, m.clip_pct,
            m.beam_switches, m.selected_az_deg,
            m.ref_underflows,
            (unsigned long long)m.ref_diag.shortage_start_frames,
            (unsigned long long)m.ref_diag.shortage_mid_frames,
            (unsigned long long)m.ref_diag.shortage_after_last_frames,
            (unsigned long long)m.ref_diag.dry_frames,
            (unsigned long long)m.ref_diag.edge_preserves);
        if (fclose(mf) != 0)
            goto out;
    }
    rc = 0;

out:
    if (f_raw)
        fclose(f_raw);
    if (f_ref)
        fclose(f_ref);
    free(raw_data);
    free(ref_data);
    free(out_data);
    return rc;
}

static int write_synthetic_fixture(const char *dir)
{
    struct scenario_config sc = {
        "fixture_doubletalk", 30.0, 2800.0, 210.0, 350.0, 14.0, 0.35,
        1, 1, 1, 0, 0, 0
    };
    char raw_path[512];
    char ref_path[512];
    FILE *f;

    (void)mkdir(dir, 0755);
    synthesize_scenario(&sc, default_miccal);
    if (snprintf(raw_path, sizeof(raw_path), "%s/capture_9ch_s24_3le.raw",
                 dir) >= (int)sizeof(raw_path) ||
        snprintf(ref_path, sizeof(ref_path), "%s/playback_48k_s16.raw",
                 dir) >= (int)sizeof(ref_path))
        return -1;
    f = fopen(raw_path, "wb");
    if (!f)
        return -1;
    if (fwrite(g_raw_buf, 1, sizeof(g_raw_buf), f) != sizeof(g_raw_buf)) {
        (void)fclose(f);
        return -1;
    }
    if (fclose(f) != 0)
        return -1;
    f = fopen(ref_path, "wb");
    if (!f)
        return -1;
    if (fwrite(g_farend_ref_48k, sizeof(int16_t), EVAL_REF_SAMPLES, f) !=
            EVAL_REF_SAMPLES) {
        (void)fclose(f);
        return -1;
    }
    return fclose(f) == 0 ? 0 : -1;
}

static int run_synthetic_matrix(const char *csv_path)
{
    static const struct scenario_config scenarios[] = {
        /* S1: Known clean on-axis reference control */
        {"S1_clean_on_axis", 0.0, 4500.0, 0.0, 0.0, 12.0, 0.0,
         1, 0, 0, 0, 0, 0},
        /* S2: Clean midway between beams (15 deg) */
        {"S2_clean_midway_15deg", 15.0, 4500.0, 0.0, 0.0, 12.0, 0.0,
         1, 0, 0, 0, 0, 0},
        /* S3: Quiet distant speech (135 deg, ~80-100 RMS) */
        {"S3_quiet_distant_135deg", 135.0, 220.0, 0.0, 0.0, 12.0, 0.0,
         1, 0, 0, 0, 0, 0},
        /* S4: Speech + steady directional fan noise */
        {"S4_steady_fan_noise", 60.0, 2800.0, 210.0, 900.0, 12.0, 0.0,
         1, 0, 0, 0, 0, 0},
        /* S5: Far-end only, two sessions (measures startup edge & ERLE) */
        {"S5_farend_only_startup", 0.0, 0.0, 0.0, 0.0, 10.0, 0.45,
         0, 1, 1, 0, 0, 0},
        /* S6: Simultaneous near speech + competing playback */
        {"S6_doubletalk", 30.0, 2800.0, 0.0, 0.0, 12.0, 0.35,
         1, 1, 1, 0, 0, 0},
        /* S7: Quiet near speech with active playback flag & missing ref */
        {"S7_quiet_near_missing_ref", 0.0, 240.0, 0.0, 0.0, 10.0, 0.0,
         1, 1, 0, 0, 1, 0},
        /* S8: Negative control #1 — uncorrelated / wrong reference */
        {"S8_neg_uncorrelated_ref", 0.0, 0.0, 0.0, 0.0, 10.0, 0.45,
         0, 1, 0, 1, 0, 0},
        /* S9: Negative control #2 — overdriven clipping distortion */
        {"S9_neg_overdriven_clip", 0.0, 4500.0, 0.0, 0.0, 12.0, 0.0,
         1, 0, 0, 0, 0, 1}
    };
    const size_t n_sc = sizeof(scenarios) / sizeof(scenarios[0]);
    FILE *csv = NULL;
    size_t si;
    int failures = 0;

    if (csv_path && csv_path[0]) {
        csv = fopen(csv_path, "w");
        if (!csv) {
            fprintf(stderr, "unable to open csv report: %s\n", csv_path);
            return 1;
        }
        fprintf(csv,
                "scenario,stage,speech_dbfs,noise_dbfs,snr_db,cal_err_db,"
                "dist_pct,corr,clip_count,lat_samp,startup_echo_dbfs,"
                "resid_echo_dbfs,erle_db,beam_sw,sel_deg,ref_uf,short_start,"
                "short_mid,short_tail,dry_frames,edge_preserves,chain_db,erle_valid,aligned_starts,pad_samples,linear_erle_db,residual_blocks\n");
    }

    printf("mic_eval_harness: synthetic control matrix (NOT room/stock/WER parity)\n");
    printf("%-25s %-16s %7s %7s %6s %6s %5s %5s %7s %7s %6s %3s\n",
           "scenario", "stage", "sp_dB", "snr_dB", "cal_dB", "dist%",
           "clips", "lat", "st_ec", "rs_ec", "erle", "sw");

    for (si = 0; si < n_sc; ++si) {
        const struct scenario_config *sc = &scenarios[si];
        struct eval_metrics res[STAGE_COUNT];
        int st;

        synthesize_scenario(sc, default_miccal);
        for (st = 0; st < STAGE_COUNT; ++st) {
            if (run_stage_on_buffers(
                    (enum eval_stage)st, g_raw_buf, EVAL_SAMPLES,
                    g_farend_ref_48k, EVAL_REF_SAMPLES, default_miccal,
                    sc->has_farend, sc->farend_missing_ref,
                    LE_VOICE_NS_DEFAULT_ATTENUATION_DB,
                    g_stage_out, &res[st]) < 0) {
                fprintf(stderr, "FAIL: stage %s failed on %s\n",
                        stage_names[st], sc->name);
                if (csv)
                    fclose(csv);
                return 1;
            }
            score_synthetic(sc, (enum eval_stage)st, g_stage_out, &res[st]);
            printf("%-25s %-16s %7.1f %7.1f %+6.2f %6.2f %5lu %5d %7.1f %7.1f %6.1f %3lu\n",
                   sc->name, stage_names[st],
                   res[st].speech_band_db, res[st].speech_snr_db,
                   res[st].cal_gain_err_db, res[st].distortion_pct,
                   res[st].clip_count, res[st].latency_samples,
                   res[st].startup_echo_db, res[st].residual_echo_db,
                   res[st].erle_db, res[st].beam_switches);
            if (csv) {
                fprintf(csv,
                        "%s,%s,%.2f,%.2f,%.2f,%.3f,%.3f,%.4f,%lu,%d,%.2f,%.2f,"
                        "%.2f,%lu,%d,%u,%llu,%llu,%llu,%llu,%llu,%.2f,%d,%llu,%llu,%.2f,%llu\n",
                        sc->name, stage_names[st],
                        res[st].speech_band_db, res[st].noise_floor_db,
                        res[st].speech_snr_db, res[st].cal_gain_err_db,
                        res[st].distortion_pct, res[st].correlation,
                        res[st].clip_count, res[st].latency_samples,
                        res[st].startup_echo_db, res[st].residual_echo_db,
                        res[st].erle_db, res[st].beam_switches,
                        res[st].selected_az_deg, res[st].ref_underflows,
                        (unsigned long long)res[st].ref_diag.shortage_start_frames,
                        (unsigned long long)res[st].ref_diag.shortage_mid_frames,
                        (unsigned long long)res[st].ref_diag.shortage_after_last_frames,
                        (unsigned long long)res[st].ref_diag.dry_frames,
                        (unsigned long long)res[st].ref_diag.edge_preserves,
                        res[st].chain_db, res[st].erle_valid,
                        (unsigned long long)res[st].ref_diag.aligned_starts,
                        (unsigned long long)res[st].ref_diag.leading_pad_samples,
                        res[st].linear_erle_db,
                        (unsigned long long)res[st].residual_blocks);
            }
        }

        /* Discriminating invariants so broken or silent runs cannot pass. */
        if (strcmp(sc->name, "S1_clean_on_axis") == 0) {
            /* Calibration must recover unity gain within 0.5 dB vs raw lane's
             * intentional +0.54 dB uncalibrated offset (16384/15400). */
            if (fabs(res[STAGE_CAL_SINGLE].cal_gain_err_db) > 0.5 ||
                fabs(res[STAGE_FIXED_BEAM].cal_gain_err_db) > 0.8 ||
                fabs(res[STAGE_EXP_GROUP_BEAM].cal_gain_err_db) > 0.8) {
                fprintf(stderr, "FAIL S1: calibration/beam gain error too large\n");
                ++failures;
            }
            if (res[STAGE_CAL_SINGLE].clip_count != 0 ||
                res[STAGE_FIXED_BEAM].clip_count != 0) {
                fprintf(stderr, "FAIL S1: unexpected clipping on clean control\n");
                ++failures;
            }
            if (res[STAGE_CAL_SINGLE].latency_samples > 2 ||
                abs(res[STAGE_FIXED_BEAM].latency_samples - (int)LE_BEAM_FFT) > 4 ||
                abs(res[STAGE_BEAM_AEC_NS].latency_samples -
                    (int)(LE_BEAM_FFT + LE_VOICE_NS_LATENCY_SAMPLES)) > 8) {
                fprintf(stderr, "FAIL S1: unexpected stage latency (%d / %d / %d)\n",
                        res[STAGE_CAL_SINGLE].latency_samples,
                        res[STAGE_FIXED_BEAM].latency_samples,
                        res[STAGE_BEAM_AEC_NS].latency_samples);
                ++failures;
            }
        } else if (strcmp(sc->name, "S3_quiet_distant_135deg") == 0) {
            /* Quiet near-end speech must survive without gating. */
            if (res[STAGE_BEAM_AEC_OPTIN].speech_band_db < -60.0 ||
                res[STAGE_BEAM_AEC_OPTIN].correlation < 0.85) {
                fprintf(stderr, "FAIL S3: quiet speech degraded (%.1f dB, corr=%.2f)\n",
                        res[STAGE_BEAM_AEC_OPTIN].speech_band_db,
                        res[STAGE_BEAM_AEC_OPTIN].correlation);
                ++failures;
            }
        } else if (strcmp(sc->name, "S4_steady_fan_noise") == 0) {
            /* NS stage must reduce steady fan floor relative to fixed beam. */
            if (res[STAGE_BEAM_AEC_NS].speech_band_db <
                    res[STAGE_FIXED_BEAM].speech_band_db - 1.0 ||
                res[STAGE_BEAM_AEC_NS].noise_floor_db >=
                res[STAGE_FIXED_BEAM].noise_floor_db - 6.0) {
                fprintf(stderr, "FAIL S4: NS did not suppress steady fan noise\n");
                ++failures;
            }
        } else if (strcmp(sc->name, "S5_farend_only_startup") == 0) {
            /* Opt-in path must preserve session-2 rising edge and cut startup
             * residual echo materially below the control rising-edge clear. */
            if (res[STAGE_BEAM_AEC_OPTIN].ref_diag.edge_preserves < 2U) {
                fprintf(stderr, "FAIL S5: opt-in did not exercise rising-edge preserve\n");
                ++failures;
            }
            if (!res[STAGE_BEAM_AEC_CONTROL].erle_valid ||
                !res[STAGE_BEAM_AEC_OPTIN].erle_valid ||
                res[STAGE_BEAM_AEC_OPTIN].ref_diag.aligned_starts != 2U ||
                res[STAGE_BEAM_AEC_OPTIN].residual_blocks == 0U ||
                res[STAGE_BEAM_AEC_OPTIN].linear_erle_db <
                    res[STAGE_BEAM_AEC_CONTROL].linear_erle_db - 0.25 ||
                res[STAGE_BEAM_AEC_OPTIN].chain_db < 10.0 ||
                res[STAGE_BEAM_AEC_OPTIN].erle_db < 10.0) {
                fprintf(stderr, "FAIL S5: opt-in steady ERLE too low (%.1f dB)\n",
                        res[STAGE_BEAM_AEC_OPTIN].erle_db);
                ++failures;
            }
            if (res[STAGE_BEAM_AEC_OPTIN].startup_echo_db >=
                res[STAGE_BEAM_AEC_CONTROL].startup_echo_db - 3.0) {
                fprintf(stderr,
                        "FAIL S5: opt-in startup echo (%.1f dB) did not improve "
                        "over control (%.1f dB)\n",
                        res[STAGE_BEAM_AEC_OPTIN].startup_echo_db,
                        res[STAGE_BEAM_AEC_CONTROL].startup_echo_db);
                ++failures;
            }
        } else if (strcmp(sc->name, "S6_doubletalk") == 0) {
            const struct eval_metrics *base = &res[STAGE_BEAM_AEC_CONTROL];
            const struct eval_metrics *exp = &res[STAGE_BEAM_AEC_OPTIN];
            if (exp->speech_band_db < base->speech_band_db - 1.0 ||
                exp->correlation < base->correlation - 0.01 ||
                exp->clip_count != 0 || exp->erle_valid) {
                fprintf(stderr, "FAIL S6: double-talk speech or metric validity\n");
                ++failures;
            }
        } else if (strcmp(sc->name, "S7_quiet_near_missing_ref") == 0) {
            /* Missing reference underflows must NOT gate quiet near-end speech. */
            if (res[STAGE_BEAM_AEC_OPTIN].ref_underflows == 0U ||
                res[STAGE_BEAM_AEC_OPTIN].residual_blocks != 0U) {
                fprintf(stderr, "FAIL S7: missing-ref scenario did not exercise underflow\n");
                ++failures;
            }
            if (fabs(res[STAGE_BEAM_AEC_OPTIN].cal_gain_err_db) > 2.0 ||
                res[STAGE_BEAM_AEC_OPTIN].correlation < 0.85) {
                fprintf(stderr,
                        "FAIL S7: quiet near-end gated on missing ref "
                        "(gain_err=%.2f dB, corr=%.2f)\n",
                        res[STAGE_BEAM_AEC_OPTIN].cal_gain_err_db,
                        res[STAGE_BEAM_AEC_OPTIN].correlation);
                ++failures;
            }
        } else if (strcmp(sc->name, "S8_neg_uncorrelated_ref") == 0) {
            /* Negative control #1: uncorrelated ref must NOT show fake ERLE. */
            if (!res[STAGE_BEAM_AEC_OPTIN].erle_valid ||
                res[STAGE_BEAM_AEC_OPTIN].residual_blocks != 0U ||
                fabs(res[STAGE_BEAM_AEC_OPTIN].erle_db) > 3.0) {
                fprintf(stderr,
                        "FAIL S8 (negative control): spurious ERLE %.1f dB on "
                        "uncorrelated reference\n",
                        res[STAGE_BEAM_AEC_OPTIN].erle_db);
                ++failures;
            }
        } else if (strcmp(sc->name, "S9_neg_overdriven_clip") == 0) {
            /* Negative control #2: overdriven signal must trigger clip & distortion. */
            if (res[STAGE_CAL_SINGLE].clip_count < 100U ||
                res[STAGE_CAL_SINGLE].distortion_pct < 5.0) {
                fprintf(stderr,
                        "FAIL S9 (negative control): clipping/distortion missed "
                        "(clips=%lu, dist=%.2f%%)\n",
                        res[STAGE_CAL_SINGLE].clip_count,
                        res[STAGE_CAL_SINGLE].distortion_pct);
                ++failures;
            }
        }
    }

    if (csv)
        fclose(csv);
    if (failures > 0) {
        fprintf(stderr, "mic_eval_harness: %d invariant failure(s)\n", failures);
        return 1;
    }
    printf("mic_eval_harness: all %zu synthetic scenarios and negative controls ok\n",
           n_sc);
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode = "synthetic";
    const char *csv_path = NULL;
    const char *in_raw = NULL;
    const char *in_ref = NULL;
    const char *out_dir = NULL;
    const char *stage_arg = "all";
    const char *write_fix_dir = NULL;
    int miccal[LE_VOICE_LOGICAL_CHANNELS];
    int ns_db = LE_VOICE_NS_DEFAULT_ATTENUATION_DB;
    int i;

    memcpy(miccal, default_miccal, sizeof(miccal));
    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            mode = argv[++i];
        } else if (strcmp(argv[i], "--report-csv") == 0 && i + 1 < argc) {
            csv_path = argv[++i];
        } else if (strcmp(argv[i], "--in-raw") == 0 && i + 1 < argc) {
            in_raw = argv[++i];
        } else if (strcmp(argv[i], "--in-ref") == 0 && i + 1 < argc) {
            in_ref = argv[++i];
        } else if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (strcmp(argv[i], "--stage") == 0 && i + 1 < argc) {
            stage_arg = argv[++i];
        } else if (strcmp(argv[i], "--miccal") == 0 && i + 1 < argc) {
            if (parse_miccal_csv(argv[++i], miccal) < 0) {
                fprintf(stderr, "invalid --miccal list\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--ns-db") == 0 && i + 1 < argc) {
            ns_db = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--write-synthetic-fixture") == 0 &&
                   i + 1 < argc) {
            write_fix_dir = argv[++i];
        } else {
            fprintf(stderr,
                    "Usage: %s [--mode synthetic|fixture] [--report-csv PATH] "
                    "[--in-raw PATH --in-ref PATH --out-dir DIR --stage NAME] "
                    "[--miccal g0..g6] [--ns-db N] "
                    "[--write-synthetic-fixture DIR]\n",
                    argv[0]);
            return 2;
        }
    }

    if (write_fix_dir) {
        if (write_synthetic_fixture(write_fix_dir) < 0) {
            fprintf(stderr, "failed to write synthetic fixture to %s\n",
                    write_fix_dir);
            return 1;
        }
        printf("mic_eval_harness: synthetic fixture written to %s\n",
               write_fix_dir);
        return 0;
    }
    if (strcmp(mode, "fixture") == 0) {
        if (run_fixture_mode(in_raw, in_ref, out_dir, stage_arg, miccal,
                             ns_db) < 0)
            return 1;
        printf("mic_eval_harness: fixture processing complete (%s)\n", out_dir);
        return 0;
    }
    return run_synthetic_matrix(csv_path);
}
