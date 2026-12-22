#ifndef LIBREECHO_VOICE_AEC_H
#define LIBREECHO_VOICE_AEC_H

#include <stddef.h>
#include <stdint.h>

#define LE_VOICE_AEC_RATE 16000
#define LE_VOICE_AEC_FRAME_SAMPLES 160
#define LE_VOICE_AEC_DEFAULT_FILTER_SAMPLES 3200

/* Render history only; no microphone history or extra capture latency. */
#define LE_VOICE_AEC_SEARCH_BLOCKS 12U
struct le_voice_residual {
    int16_t render[(LE_VOICE_AEC_SEARCH_BLOCKS + 1U) * LE_VOICE_AEC_FRAME_SAMPLES];
    unsigned int lag, scan, matches;
    float cut;
};

struct le_voice_aec {
    void *echo_state;
    unsigned int frame_samples;
    unsigned int filter_samples;
    int residual_enabled;
    uint64_t residual_blocks;
    struct le_voice_residual residual;
};

int le_voice_aec_init(struct le_voice_aec *aec,
                      unsigned int frame_samples,
                      unsigned int filter_samples);
void le_voice_aec_reset(struct le_voice_aec *aec);
void le_voice_aec_process(struct le_voice_aec *aec,
                          const int16_t *microphone,
                          const int16_t *reference,
                          int16_t *output);
/* Optional post-filter; call on untouched Speex output. */
void le_voice_aec_postfilter(struct le_voice_aec *aec,
                             const int16_t *mic, const int16_t *render,
                             int16_t *clean, int complete);
void le_voice_aec_clear_residual(struct le_voice_aec *aec);
void le_voice_aec_destroy(struct le_voice_aec *aec);

#endif
