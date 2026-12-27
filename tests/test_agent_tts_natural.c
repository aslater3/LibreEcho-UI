/* Focused host test: production stream dispatch and real bounded queue,
 * without a worker, network, audio, or a device. See test_tts_natural.sh. */
#define _POSIX_C_SOURCE 200809L
#define main agent_program_main
#include "../src/adapter/agentd.c"
#undef main
#include <assert.h>

static struct agent_state state;
static struct response_stream stream;
static int provider_event(const char *data, char *delta, size_t n)
{
    if (!strcmp(data, "DONE")) return LE_LLM_STREAM_COMPLETE;
    assert(strlen(data) < n);
    strcpy(delta, data);
    return LE_LLM_STREAM_DELTA;
}
static const struct le_llm_provider provider = { .stream_event = provider_event };

static void reset(const char *natural, const char *aggregate)
{
    if (natural) assert(!setenv("LE_AGENT_TTS_NATURAL", natural, 1));
    else assert(!unsetenv("LE_AGENT_TTS_NATURAL"));
    if (aggregate) assert(!setenv("LE_AGENT_TTS_AGGREGATE", aggregate, 1));
    else assert(!unsetenv("LE_AGENT_TTS_AGGREGATE"));
    state.playback.count = state.playback.read_index = state.playback.write_index = 0;
    state.playback.cancelled = 0;
    init_response_stream(&stream, &state);
}
static void feed(const char *text, size_t width)
{
    while (*text) {
        char delta[1024];
        size_t n = strlen(text);
        if (n > width) n = width;
        assert(n < sizeof(delta));
        memcpy(delta, text, n); delta[n] = 0;
        assert(!response_event(&stream, delta));
        text += n;
    }
}
static void conserved(const char *expected)
{
    char joined[LE_LLM_TEXT_MAX] = "";
    size_t i;
    for (i = 0; i < state.playback.count; ++i)
        strcat(joined, state.playback.items[i]);
    assert(!strcmp(joined, expected));
    assert(!strcmp(stream.full_text, expected));
    assert(stream.natural_sent == stream.used);
}
int main(void)
{
    const char *text = "Hello there. Dr. Smith paid 3.14 at 12:30.\n"
        "A sufficiently long introductory clause, followed by detail; next item!\n"
        "Final unpunctuated tail";
    size_t width, split, length = strlen(text);
    assert(!pthread_mutex_init(&state.metrics_mutex, NULL));
    assert(!pthread_mutex_init(&state.playback.mutex, NULL));
    assert(!pthread_cond_init(&state.playback.ready, NULL));
    assert(!pthread_cond_init(&state.playback.idle, NULL));
    state.playback.running = 1;
    state.provider = &provider;

    for (width = 1; width <= length; ++width) {
        reset("1", NULL); feed(text, width);
        assert(!response_event(&stream, "DONE"));
        assert(state.playback.count == 5);
        conserved(text);
        assert(!finish_response_reply(&stream)); /* no duplicate finish */
        assert(state.playback.count == 5);
    }
    for (split = 0; split <= length; ++split) {
        char prefix[512];
        reset("1", NULL);
        memcpy(prefix, text, split); prefix[split] = 0;
        assert(!response_event(&stream, prefix));
        assert(!response_event(&stream, text + split));
        assert(!finish_response_reply(&stream)); /* no provider DONE fallback */
        assert(state.playback.count == 5);
        conserved(text);
    }
    reset("1", NULL);
    feed("A long punctuation free response that must not split simply because it has reached forty eight characters", 1);
    assert(state.playback.count == 0);
    assert(!finish_response_reply(&stream));
    assert(state.playback.count == 1);

    reset("1", NULL);
    text = "Dr. Mrs. Prof. J. Smith uses e.g. U.S. examples at example.com and 3.14, 12:30 without a break";
    feed(text, 1); assert(state.playback.count == 0);
    assert(!finish_response_reply(&stream)); conserved(text);

    reset("1", NULL);
    feed("Really?", 1); assert(!state.playback.count);
    feed("!\"", 1); assert(!state.playback.count);
    feed(" Next line\r", 1); assert(state.playback.count == 1);
    feed("\nSecond line\nTail", 1); assert(state.playback.count == 3);
    assert(!finish_response_reply(&stream));
    conserved("Really?!\" Next line\r\nSecond line\nTail");

    reset("1", NULL);
    text = "Caf\xc3\xa9 \xe2\x98\x95 is ready. Next line\nTail";
    feed(text, 1); assert(!finish_response_reply(&stream)); conserved(text);

    reset("1", NULL); feed("Keep this", 1);
    le_voice_playback_cancel(&state.playback);
    assert(response_event(&stream, "\n") == -1);
    assert(!state.playback.count && !stream.natural_sent);
    assert(!strcmp(stream.full_text, "Keep this\n"));

    reset("1", NULL);
    state.playback.count = LE_VOICE_PLAYBACK_QUEUE;
    assert(response_event(&stream, "Queue full\n") == -1);
    assert(!stream.natural_sent && !strcmp(stream.full_text, "Queue full\n"));
    state.playback.count = 0;
    assert(!finish_response_reply(&stream));
    assert(!strcmp(state.playback.items[0], "Queue full\n"));

    reset("1", NULL);
    text = "A sufficiently long introductory clause: another sufficiently long useful clause; a final sufficiently lengthy clause, and tail";
    feed(text, 1); assert(state.playback.count == 3);
    assert(!finish_response_reply(&stream)); conserved(text);
    reset("1", NULL);
    feed("Wait... still thinking", 1); assert(!state.playback.count);
    assert(!finish_response_reply(&stream));
    reset("1", NULL); feed("\n \r\n", 1);
    assert(!finish_response_reply(&stream) && !state.playback.count);

    reset("1", NULL);
    state.playback.count = LE_VOICE_PLAYBACK_QUEUE - 1;
    assert(response_event(&stream, "First line\nSecond line\nTail") == -1);
    assert(stream.natural_sent == strlen("First line\n"));
    assert(!strcmp(state.playback.items[0], "First line\n"));
    state.playback.count = 0; /* consumer drained accepted text */
    assert(!finish_response_reply(&stream));
    assert(state.playback.count == 2);
    assert(!strcmp(state.playback.items[1], "Second line\n"));
    assert(!strcmp(state.playback.items[2], "Tail"));

    reset("1", NULL);
    {
        char block[1024]; memset(block, 'x', 1023); block[1023] = 0;
        for (width = 0; width < 4; ++width) assert(!response_event(&stream, block));
        assert(!response_event(&stream, "xxx")); /* 4095 fits exactly */
        assert(!finish_response_reply(&stream));
        assert(strlen(state.playback.items[0]) == 4095);
        reset("1", NULL);
        for (width = 0; width < 4; ++width) assert(!response_event(&stream, block));
        assert(response_event(&stream, "xxxx") == -1); /* transcript bound */
        assert(!state.playback.count && stream.used == 4092 && !stream.natural_sent);
        assert(strlen(stream.full_text) == 4092); /* rejected delta is not truncated */
    }
    reset(NULL, NULL); assert(!stream.natural_tts);
    feed("Legacy reply.", 1); assert(state.playback.count == 1);
    reset("true", NULL); assert(!stream.natural_tts);
    reset("1", "1"); assert(!stream.natural_tts && stream.aggregate_tts);
    feed("One sentence. Second sentence.", 1);
    assert(!finish_response_reply(&stream)); assert(!state.playback.count);
    assert(!flush_aggregated_tts(&stream)); assert(state.playback.count == 1);
    assert(!strcmp(state.playback.items[0], "One sentence. Second sentence."));
    reset("1", "0"); assert(stream.natural_tts);
    assert(!setenv("LE_AGENT_TTS_NATURAL", "0", 1));
    assert(stream.natural_tts); /* per-turn snapshot */
    init_response_stream(&stream, &state); assert(!stream.natural_tts);
    pthread_cond_destroy(&state.playback.ready);
    pthread_cond_destroy(&state.playback.idle);
    pthread_mutex_destroy(&state.playback.mutex);
    pthread_mutex_destroy(&state.metrics_mutex);
    puts("natural TTS: delta partitions, exact text/order, punctuation, newline, UTF-8, bounds, cancellation, queue failure and legacy modes: ok");
    return 0;
}
