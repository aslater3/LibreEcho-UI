#define _POSIX_C_SOURCE 200809L

/*
 * Discriminating tests for the separate, strictly opt-in experimental
 * overlapping three-beam group selector in candidate/ui/src/adapter/mic_beamformer.c.
 */

#include "adapter/mic_array_geometry.h"
#include "adapter/mic_beamformer.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define BG_PI 3.14159265358979323846
#define SECONDS 2U
#define FRAMES (LE_VOICE_RATE * SECONDS)

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static struct le_beamformer g_bf;
static float g_src[FRAMES];
static int16_t g_frames[FRAMES][LE_VOICE_LOGICAL_CHANNELS];
static int16_t g_out[FRAMES];

static void mic_pos(unsigned int lane, double *x, double *y)
{
    double r = LE_MIC_ARRAY_RING_RADIUS_UM * 1e-6;
    double a;

    if (lane == LE_MIC_ARRAY_CENTRE_LANE) {
        *x = 0.0;
        *y = 0.0;
        return;
    }
    a = (LE_MIC_ARRAY_LANE0_AZIMUTH_DEG +
         (double)lane * LE_MIC_ARRAY_RING_STEP_DEG) * BG_PI / 180.0;
    *x = r * cos(a);
    *y = r * sin(a);
}

static void synthesize_plane_wave(double az_deg, const float *src, size_t n,
                                  int16_t (*out)[LE_VOICE_LOGICAL_CHANNELS])
{
    double c = LE_MIC_ARRAY_SPEED_OF_SOUND_MM_S * 1e-3;
    double ux = cos(az_deg * BG_PI / 180.0);
    double uy = sin(az_deg * BG_PI / 180.0);
    unsigned int m;

    for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
        double x, y, delay;
        size_t i;

        mic_pos(m, &x, &y);
        delay = -(x * ux + y * uy) / c * (double)LE_VOICE_RATE;
        for (i = 0; i < n; ++i) {
            double acc = 0.0;
            int k;

            for (k = -12; k <= 12; ++k) {
                double t = (double)k - delay;
                double h = fabs(t) < 1e-9 ? 1.0
                                          : sin(BG_PI * t) / (BG_PI * t);
                double w = 0.5 + 0.5 * cos(BG_PI * t / 13.0);
                long j = (long)i - k;

                if (j >= 0 && (size_t)j < n)
                    acc += h * w * (double)src[j];
            }
            out[i][m] = (int16_t)lrint(acc);
        }
    }
}

static double rms_tail(const int16_t *s, size_t n, size_t skip)
{
    double acc = 0.0;
    size_t i;

    for (i = skip; i < n; ++i)
        acc += (double)s[i] * s[i];
    return sqrt(acc / (double)(n - skip));
}

static int angle_err(int a, int b)
{
    int e = abs(a - b) % 360;

    return e > 180 ? 360 - e : e;
}

static int run_bursts_at(double az_deg, int group_opt_in,
                         unsigned long *switches_out)
{
    uint32_t seed = 0x777123U;
    size_t i;

    for (i = 0; i < FRAMES; ++i) {
        int on = (i % 9600U) < 4000U && i > 4800U;

        seed = seed * 1103515245U + 12345U;
        g_src[i] = on ? (float)((int)((seed >> 16) % 8001U) - 4000) : 0.0f;
    }
    synthesize_plane_wave(az_deg, g_src, FRAMES, g_frames);
    CHECK(le_beamformer_init(&g_bf, LE_BEAM_DEFAULT_MIC_MASK,
                             LE_BEAM_DEFAULT_BEAMS) == 0);
    CHECK(g_bf.experimental_group_select == 0);
    if (group_opt_in)
        le_beamformer_set_experimental_group_select(&g_bf, 1);
    for (i = 0; i < FRAMES; ++i) {
        unsigned int m;

        for (m = 0; m < LE_VOICE_LOGICAL_CHANNELS; ++m) {
            seed = seed * 1103515245U + 12345U;
            g_frames[i][m] = (int16_t)(g_frames[i][m] +
                                       (int)((seed >> 16) % 61U) - 30);
        }
        g_out[i] = le_beamformer_sample(&g_bf, g_frames[i]);
    }
    if (switches_out)
        *switches_out = g_bf.switches;
    return le_beamformer_selected_azimuth(&g_bf);
}

int main(void)
{
    static const double tones[4] = {500.0, 1000.0, 2000.0, 3500.0};
    static const double midway[4] = {15.0, 75.0, 135.0, 225.0};
    unsigned int ti, mi;

    /* 1. Opt-in preserves on-axis unity gain (+/- 1 dB). */
    for (ti = 0; ti < 4U; ++ti) {
        size_t i;
        double gain, db;

        CHECK(le_beamformer_init(&g_bf, LE_BEAM_DEFAULT_MIC_MASK,
                                 LE_BEAM_DEFAULT_BEAMS) == 0);
        le_beamformer_set_experimental_group_select(&g_bf, 1);
        le_beamformer_lock(&g_bf, 60);
        for (i = 0; i < FRAMES; ++i)
            g_src[i] = (float)(8000.0 * sin(2.0 * BG_PI * tones[ti] *
                                            (double)i / (double)LE_VOICE_RATE));
        synthesize_plane_wave(60.0, g_src, FRAMES, g_frames);
        for (i = 0; i < FRAMES; ++i)
            g_out[i] = le_beamformer_sample(&g_bf, g_frames[i]);
        gain = rms_tail(g_out, FRAMES, LE_VOICE_RATE) / (8000.0 / sqrt(2.0));
        db = 20.0 * log10(gain);
        CHECK(fabs(db) <= 1.0);
    }

    /* 2. Steady off-axis tone does NOT steal selection in opt-in mode. */
    {
        size_t i;

        CHECK(le_beamformer_init(&g_bf, LE_BEAM_DEFAULT_MIC_MASK,
                                 LE_BEAM_DEFAULT_BEAMS) == 0);
        le_beamformer_set_experimental_group_select(&g_bf, 1);
        for (i = 0; i < FRAMES; ++i)
            g_src[i] = (float)(8000.0 * sin(2.0 * BG_PI * 1000.0 *
                                            (double)i / (double)LE_VOICE_RATE));
        synthesize_plane_wave(90.0, g_src, FRAMES, g_frames);
        for (i = 0; i < FRAMES; ++i)
            (void)le_beamformer_sample(&g_bf, g_frames[i]);
        CHECK(le_beamformer_selected_azimuth(&g_bf) == 0);
        CHECK(g_bf.switches == 0U);
    }

    /* 3. Midway-angle bursts acquire within +/- 30 deg of talker azimuth. */
    for (mi = 0; mi < 4U; ++mi) {
        unsigned long sw_def = 0, sw_grp = 0;
        int az_def = run_bursts_at(midway[mi], 0, &sw_def);
        int az_grp = run_bursts_at(midway[mi], 1, &sw_grp);
        int err_grp = angle_err(az_grp, (int)midway[mi]);

        printf("mic_beam_group: az=%.0f deg -> default=%d (sw=%lu) group=%d (sw=%lu)\n",
               midway[mi], az_def, sw_def, az_grp, sw_grp);
        CHECK(err_grp <= 30);
    }

    /* 4. Rollback toggle disables experimental mode cleanly. */
    CHECK(le_beamformer_init(&g_bf, LE_BEAM_DEFAULT_MIC_MASK,
                             LE_BEAM_DEFAULT_BEAMS) == 0);
    le_beamformer_set_experimental_group_select(&g_bf, 1);
    CHECK(g_bf.experimental_group_select == 1);
    le_beamformer_set_experimental_group_select(&g_bf, 0);
    CHECK(g_bf.experimental_group_select == 0);

    puts("test_mic_beam_group: on-axis unity, steady rejection, midway steering, rollback ok");
    return 0;
}
