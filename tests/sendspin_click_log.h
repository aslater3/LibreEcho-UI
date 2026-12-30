/* SPDX-License-Identifier: MIT */
/*
 * Included into the Platform's engine fixture, ahead of its fake pcm_writei()
 * (test_sendspin_sdk_host.py). With LE_FAKE_PCM_CLICK_LOG it appends one line
 * per click: the frames the SDK delivered around it, and the CLOCK_MONOTONIC
 * time at which the fake DAC plays the first of them.
 *
 *   first_ns=N frame_ns=N torn=0|1 samples=N,N,...
 *
 * Taken ahead of the speaker chain, whose filters smear a click over hundreds
 * of frames. It delays every player alike.
 */
#define CLICK_LOG_BEFORE 64u
#define CLICK_LOG_FRAMES 368u
#define CLICK_LOG_LOUD 4000
#define CLICK_LOG_QUIET 9600u

static void log_clicks(const struct pcm *pcm, const void *data, unsigned int frames)
{
    static struct { int16_t sample; double at_ns; } ring[CLICK_LOG_FRAMES];
    static uint64_t next;                          /* frames seen so far */
    static uint64_t first_frame, quiet = CLICK_LOG_QUIET;
    static int pending;
    static FILE *log;
    const char *path = getenv("LE_FAKE_PCM_CLICK_LOG");
    const double frame_ns = 1e9 / rt_rate();
    unsigned int i, j;

    if (!path)
        return;
    if (!log && !(log = fopen(path, "a"))) {
        fprintf(stderr, "LE_FAKE_PCM_CLICK_LOG: %s: %s\n", path, strerror(errno));
        _exit(6);
    }
    for (i = 0; i < frames; ++i, ++next) {
        /* The lead silence is the only write that is not the staged period. */
        const int sample = data != output_lead_silence && i < g_sendspin.stage_frames
                               ? g_sendspin.stage[i * OUTPUT_CHANNELS] : 0;
        const int loud = sample > CLICK_LOG_LOUD || sample < -CLICK_LOG_LOUD;

        ring[next % CLICK_LOG_FRAMES].sample = (int16_t)sample;
        ring[next % CLICK_LOG_FRAMES].at_ns =
            (double)pcm->rt_start.tv_sec * 1e9 + (double)pcm->rt_start.tv_nsec +
            (double)(pcm->rt_written + i) * frame_ns;
        if (loud && !pending && quiet >= CLICK_LOG_QUIET && next >= CLICK_LOG_BEFORE) {
            pending = 1;
            first_frame = next - CLICK_LOG_BEFORE;
        }
        quiet = loud ? 0u : quiet + 1u;
        if (pending && next + 1u == first_frame + CLICK_LOG_FRAMES) {
            const double first_ns = ring[first_frame % CLICK_LOG_FRAMES].at_ns;
            const double span_ns = ring[next % CLICK_LOG_FRAMES].at_ns - first_ns;
            const double torn_ns = span_ns - (CLICK_LOG_FRAMES - 1u) * frame_ns;

            fprintf(log, "first_ns=%.0f frame_ns=%.6f torn=%d samples=", first_ns, frame_ns,
                    torn_ns > 100.0 || torn_ns < -100.0);
            for (j = 0; j < CLICK_LOG_FRAMES; ++j)
                fprintf(log, "%s%d", j ? "," : "",
                        ring[(first_frame + j) % CLICK_LOG_FRAMES].sample);
            fputc('\n', log);
            fflush(log);
            pending = 0;
        }
    }
}
