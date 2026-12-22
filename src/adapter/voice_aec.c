#include "voice_aec.h"

#include <speex/speex_echo.h>

#include <string.h>

int le_voice_aec_init(struct le_voice_aec *aec,
                      unsigned int frame_samples,
                      unsigned int filter_samples)
{
    SpeexEchoState *state;
    int sample_rate = LE_VOICE_AEC_RATE;

    if (!aec || frame_samples == 0 || filter_samples < frame_samples)
        return -1;
    memset(aec, 0, sizeof(*aec));
    state = speex_echo_state_init((int)frame_samples, (int)filter_samples);
    if (!state)
        return -1;
    if (speex_echo_ctl(state, SPEEX_ECHO_SET_SAMPLING_RATE,
                       &sample_rate) != 0) {
        speex_echo_state_destroy(state);
        return -1;
    }
    aec->echo_state = state;
    aec->frame_samples = frame_samples;
    aec->filter_samples = filter_samples;
    return 0;
}

void le_voice_aec_reset(struct le_voice_aec *aec)
{
    if (aec && aec->echo_state) {
        speex_echo_state_reset((SpeexEchoState *)aec->echo_state);
        le_voice_aec_clear_residual(aec);
    }
}

void le_voice_aec_process(struct le_voice_aec *aec,
                          const int16_t *microphone,
                          const int16_t *reference,
                          int16_t *output)
{
    if (!aec || !aec->echo_state || !microphone || !reference || !output)
        return;
    speex_echo_cancellation((SpeexEchoState *)aec->echo_state,
                            microphone, reference, output);
}

void le_voice_aec_clear_residual(struct le_voice_aec *aec)
{
    if (aec)
        memset(&aec->residual, 0, sizeof(aec->residual));
}

/* Squared, normalized correlation at one render lag. Use wide products
 * (full-scale frames overflow int32). Neither the capture nor its residual
 * is retained. An uninformative render block cannot establish a match. */
static float render_match(const int16_t *mic, const int16_t *ref, float energy)
{
    int64_t dot = 0, power = 0;
    unsigned int i;

    for (i = 0; i < LE_VOICE_AEC_FRAME_SAMPLES; ++i) {
        dot += (int32_t)mic[i] * ref[i];
        power += (int32_t)ref[i] * ref[i];
    }
    if (power < LE_VOICE_AEC_FRAME_SAMPLES * 32 * 32 || energy <= 0.0f)
        return 0.0f;
    return (float)dot * (float)dot / (energy * (float)power);
}

void le_voice_aec_postfilter(struct le_voice_aec *aec,
                             const int16_t *mic, const int16_t *render,
                             int16_t *clean, int complete)
{
    const unsigned int n = LE_VOICE_AEC_FRAME_SAMPLES;
    const unsigned int span = n * LE_VOICE_AEC_SEARCH_BLOCKS;
    struct le_voice_residual *s;
    int64_t in = 0, out = 0, far = 0;
    unsigned int i;
    float target, start;

    if (!aec || !aec->residual_enabled || aec->frame_samples != n ||
        !mic || !clean || !render)
        return;
    s = &aec->residual;
    for (i = 0; i < n; ++i) {
        in += (int32_t)mic[i] * mic[i];
        out += (int32_t)clean[i] * clean[i];
        far += (int32_t)render[i] * render[i];
    }
    if (!complete || far < n * 32U * 32U) {
        le_voice_aec_clear_residual(aec);
        return;
    }
    memmove(s->render, s->render + n, span * sizeof(int16_t));
    memcpy(s->render + span, render, n * sizeof(int16_t));

    /* Fail open on weak evidence or double talk. Require Speex itself to
     * remove more than half the input energy, then an independent match
     * at the SAME lag on successive blocks. Scan at most 10 ms of lags
     * per call while unlocked; no fixed acoustic path delay assumed. */
    if (in < n * 32U * 32U || 2 * out >= in) {
        s->cut = 0.0f;
        s->matches = 0;
        return;
    }
    if (render_match(mic, s->render + span - s->lag, (float)in) < 0.10f) {
        float best = 0.10f;
        unsigned int begin = s->scan * n;
        s->scan = (s->scan + 1U) % LE_VOICE_AEC_SEARCH_BLOCKS;
        s->matches = 0;
        s->cut = 0.0f;
        for (i = begin; i < begin + n; ++i) {
            float confidence = render_match(mic, s->render + span - i,
                                            (float)in);
            if (confidence > best) {
                best = confidence;
                s->lag = i;
                s->matches = 1;
            }
        }
        return;
    }
    if (s->matches < 2U)
        ++s->matches;
    if (s->matches < 2U)
        return;

    /* Bounded residual attenuation with a nonzero floor. Taper
     * to unity as near-end energy returns. Bypass above releases at once. */
    target = 2.0f - 4.0f * ((float)out / (float)in);
    if (target > 0.625f)
        target = 0.625f;
    start = s->cut;
    s->cut = target < start ? target : start + 0.5f * (target - start);
    for (i = 0; i < n; ++i) {
        float cut = start + (s->cut - start) * (float)(i + 1U) / (float)n;
        float v = (float)clean[i] * (1.0f - cut);
        clean[i] = (int16_t)(v < 0.0f ? v - 0.5f : v + 0.5f);
    }
    ++aec->residual_blocks;
}

void le_voice_aec_destroy(struct le_voice_aec *aec)
{
    if (!aec)
        return;
    if (aec->echo_state)
        speex_echo_state_destroy((SpeexEchoState *)aec->echo_state);
    memset(aec, 0, sizeof(*aec));
}
