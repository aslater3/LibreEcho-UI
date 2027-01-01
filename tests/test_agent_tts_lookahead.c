/* Real production completion loop: fill the bounded next-request slot while
 * current speech is busy, then wait for the whole daemon queue to drain. */
#define _POSIX_C_SOURCE 200809L
#define main agent_program_main
#define clock_gettime test_clock_gettime
#define nanosleep test_nanosleep
#include "../src/adapter/agentd.c"
#undef main
#undef clock_gettime
#undef nanosleep
#include <assert.h>
static uint64_t elapsed;
static uint64_t idle_at = 100, complete_every;
static uint64_t unresponsive_until;
static int max_completed = 3;
static int speaks, enqueues, stops, fail_peer, cancel_after_enqueue;
int test_clock_gettime(clockid_t id, struct timespec *t)
{ (void)id; t->tv_sec = elapsed / 1000; t->tv_nsec = elapsed % 1000 * 1000000; return 0; }
int test_nanosleep(const struct timespec *t, struct timespec *rem)
{ (void)rem; elapsed += t->tv_sec * 1000 + t->tv_nsec / 1000000; assert(elapsed < 2000000); return 0; }
struct le_adapter { int dummy; };
struct le_adapter *le_adapter_connect(const char *path, int timeout)
{ static struct le_adapter a; (void)path; (void)timeout; return &a; }
void le_adapter_close(struct le_adapter *a) { (void)a; }
int le_adapter_call(struct le_adapter *a, const char *cmd, const char *args, char *out, size_t n)
{
    (void)a; (void)args;
    if (!strcmp(cmd, "speak")) ++speaks;
    if (!strcmp(cmd, "enqueue_speech")) {
        ++enqueues;
        assert(elapsed < 100); /* enqueue must happen BEFORE current completion */
    }
    if (!strcmp(cmd, "stop_speech")) ++stops;
    if (!strcmp(cmd, "status") && elapsed < unresponsive_until)
        return LE_ADAPTER_ERR_TIMEOUT;
    int completed = complete_every ? (int)(elapsed / complete_every) : 0;
    if (completed > max_completed) completed = max_completed;
    snprintf(out, n, "{\"speaking\":%s,\"engine\":\"sherpa-onnx\","
             "\"lookahead\":true,\"completed_requests\":%d,"
             "\"accepts_next\":true,\"failed\":%s}", elapsed < idle_at ? "true" : "false",
             completed, fail_peer ? "true" : "false");
    return LE_ADAPTER_OK;
}
int le_voice_playback_cancelled(struct le_voice_playback *p)
{ (void)p; return cancel_after_enqueue && enqueues; }
int main(void)
{
    static struct agent_state s;
    pthread_mutex_init(&s.metrics_mutex, NULL);
    pthread_mutex_init(&s.playback.mutex, NULL);
    strcpy(s.tts_socket, "/dev/null");
    strcpy(s.playback.items[0], "Second sentence.");
    strcpy(s.playback.items[1], "Third sentence.");
    s.playback.count = 2;
    assert(play_sentence_internal(&s, "First sentence.", 1) == 0);
    assert(speaks == 1 && enqueues == 2 && !stops && elapsed == 100);
    assert(!s.playback.count && !s.turn_tts_failed);
    elapsed = 0; enqueues = 0; fail_peer = 1;
    assert(play_sentence_internal(&s, "Failed render.", 1) == -1);
    assert(s.turn_tts_failed && !enqueues);
    fail_peer = 0; s.turn_tts_failed = 0; s.playback.cancelled = 0; stops = 0;
    s.playback.read_index = 0; s.playback.count = 1;
    cancel_after_enqueue = 1;
    assert(play_sentence_internal(&s, "Cancel during prefetch.", 1) == 0);
    assert(enqueues == 1 && stops == 2 && !s.turn_tts_failed);
    elapsed = 0; enqueues = stops = 0; cancel_after_enqueue = 0;
    s.playback.cancelled = 0; s.playback.read_index = 0; s.playback.count = 2;
    idle_at = 300000; complete_every = 100000;
    assert(play_sentence_internal(&s, "A progressing long queue.", 1) == 0);
    assert(elapsed == 300000 && enqueues == 2 && !stops && !s.turn_tts_failed);
    elapsed = 0; enqueues = stops = 0;
    idle_at = UINT64_MAX; complete_every = 0;
    s.playback.count = 1;
    assert(play_sentence_internal(&s, "A stalled item.", 1) == -1);
    assert(elapsed == 180000 && stops == 2 && s.turn_tts_failed);
    assert(s.playback.cancelled && !s.playback.count);
    elapsed = 0; enqueues = stops = 0; s.turn_tts_failed = 0;
    s.playback.cancelled = 0; s.playback.count = 1; s.playback.read_index = 0;
    complete_every = 100000; max_completed = 1;
    assert(play_sentence_internal(&s, "One completion then a stall.", 1) == -1);
    assert(elapsed == 280000 && stops == 2 && s.turn_tts_failed);
    assert(s.playback.cancelled && !s.playback.count);
    puts("agent progress deadlines: 300s progressing queue passes; stalled items stop+fence at 180s/280s: ok");
    elapsed = 0; enqueues = stops = 0; s.turn_tts_failed = 0;
    s.playback.cancelled = 0; complete_every = 0;
    unresponsive_until = 35000; idle_at = 36000;
    assert(play_sentence_internal(&s, "Legacy local preparation blocks status.", 1) == 0);
    assert(elapsed == 36000 && !stops && !s.turn_tts_failed);
    puts("legacy unresponsive preparation: original local budget retained: ok");
    puts("agent TTS lookahead: cross-request dispatch before idle, whole-queue drain, error and cancellation: ok");
    return 0;
}
