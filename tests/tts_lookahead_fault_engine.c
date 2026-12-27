/* Test-only deterministic phrase identities and an injected native failure. */
#define _POSIX_C_SOURCE 200809L
#include "tts_engine.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
struct tts_engine { unsigned int calls; };
struct tts_engine *tts_engine_init(const char *dir, const char *voice)
{ (void)dir; (void)voice; return calloc(1, sizeof(struct tts_engine)); }
int tts_engine_sample_rate(const struct tts_engine *engine)
{ (void)engine; return LE_TTS_BUS_RATE; }
int tts_engine_synthesize(struct tts_engine *engine, const char *text, short **out, size_t *frames)
{
    const char *fail = getenv("LE_TEST_FAIL_AT");
    size_t i;
    ++engine->calls;
    *out = NULL; *frames = 0;
    if (fail && engine->calls == (unsigned int)atoi(fail)) {
        struct timespec delay = {0, 120000000L};
        nanosleep(&delay, NULL);
        return -1;
    }
    *frames = !strncmp(text, "New", 3) ? 14400 : 48000;
    *out = malloc(*frames * sizeof(short));
    if (!*out) return -1;
    for (i = 0; i < *frames; ++i)
        (*out)[i] = !strncmp(text, "New", 3) ? 2000 : 1000;
    return 0;
}
void tts_engine_free_samples(short *samples) { free(samples); }
void tts_engine_destroy(struct tts_engine *engine) { free(engine); }
