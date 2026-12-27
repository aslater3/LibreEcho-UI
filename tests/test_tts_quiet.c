#include <assert.h>
#define main ttsd_entry
#include "../src/adapter/ttsd.c"
#undef main
int main(void) {
    enum { w = LE_TTS_BUS_RATE / 200 };
    int16_t pcm[2 * (6*w + 3)] = {0};
    size_t front, back;
    char *phrases[LE_TTS_STREAM_MAX_PHRASES];
    size_t n = split_lookahead_phrases("Dr. Brown heard the breeze. Birds sang.", phrases);
    assert(n == 2 && !strcmp(phrases[0], "Dr. Brown heard the breeze."));
    free_stream_phrases(phrases, n);
    assert(!quiet_edges(pcm, 6*w, &front, &back));
    assert(!quiet_edges(pcm, 0, &front, &back));
    for (int i = w; i < 4*w; ++i) pcm[2*i+1] = -32768;
    assert(quiet_edges(pcm, 6*w, &front, &back));
    assert(front == w && back == 2*w);
    pcm[2*(6*w+2)] = 32767;
    assert(quiet_edges(pcm, 6*w+3, &front, &back));
    assert(front == w && back == 0);
    puts("tts quiet edges: ok");
    return 0;
}
