#define _POSIX_C_SOURCE 200809L
#include <time.h>
static time_t fixed_now;
static time_t clock_test_time(time_t *out)
{
    if (out) *out = fixed_now;
    return fixed_now;
}
/* Exercise both real entry points without an environment-controlled clock in
 * production. All dependencies other than wall-clock time are real. */
#define LE_TIMEZONE_RECHECK_SECONDS 0
#define time clock_test_time
#define main agentd_program_main
#include "../src/adapter/agentd.c"
#undef main
#undef time
#include <assert.h>
#include <sys/socket.h>
#include <sys/wait.h>

static void typed(struct agent_state *state, const char *text, const char *expected)
{
    int sockets[2];
    char args[512], response[LE_ADAPTER_MSG_MAX];
    ssize_t n;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    snprintf(args, sizeof(args), "{\"text\":\"%s\"}", text);
    assert(command_respond(state, args, sockets[0], 1) == 0);
    n = read(sockets[1], response, sizeof(response) - 1);
    assert(n > 0);
    response[n] = 0;
    assert(strstr(response, expected));
    close(sockets[0]);
    close(sockets[1]);
}

static void check_time(struct agent_state *state, time_t epoch, const char *expected)
{
    fixed_now = epoch;
    typed(state, "What time is it?", expected);
}

int main(void)
{
    struct agent_state state;
    struct le_voice_pipeline_turn turn;
    const struct le_voice_turn_record *record;
    const char *negative[] = {NULL, "", "time", "date", "what time is it in Tokyo",
        "what time is it tomorrow", "don't tell me the time", "do not tell me the time",
        "set a timer for five minutes", "what time is my alarm", "how much time is left",
        "what is a date", "what date is Christmas", "what time is it and play music",
        "translate what time is it", "what day was it yesterday", "stop", "update",
        "'what time is it'", "\xe2\x80\x98what time is it\xe2\x80\x99",
        "what 'time' is it", "what time is it''"};
    char oversized[256];
    char directory[192], path[224];
    FILE *config;
    int audio, child_status;
    pid_t child;
    size_t i;

    alarm(30);
    memset(&state, 0, sizeof(state));
    memset(&turn, 0, sizeof(turn));
    assert(pthread_mutex_init(&state.control_mutex, NULL) == 0);
    assert(pthread_mutex_init(&state.metrics_mutex, NULL) == 0);
    config_defaults(&state.config);
    le_voice_history_init(&state.voice_history);
    /* No provider, credentials, network, timer or TTS daemon exists. */
    assert(setenv("TZ", "GMT0BST,M3.5.0/1,M10.5.0/2", 1) == 0);
    assert(setenv("LE_TIMEZONE_CONFIG", "/nonexistent/clock-test", 1) == 0);
    agent_timezone_follow(NULL);
    for (i = 0; i < sizeof(negative) / sizeof(negative[0]); ++i)
        assert(le_clock_intent_parse(negative[i]) == LE_CLOCK_INTENT_NONE);
    memset(oversized, ' ', sizeof(oversized));
    memcpy(oversized, "what time is it", 15);
    oversized[sizeof(oversized) - 1] = 0;
    assert(le_clock_intent_parse(oversized) == LE_CLOCK_INTENT_NONE);
    assert(le_clock_intent_parse("Alexa, PLEASE what's the time?!") == LE_CLOCK_INTENT_TIME);
    assert(le_clock_intent_parse("What\xe2\x80\x99s today\xe2\x80\x99s date please?") == LE_CLOCK_INTENT_DATE);
    assert(le_clock_intent_parse("tell me the date and time") == LE_CLOCK_INTENT_DATETIME);

    /* London winter, summer, spring jump and autumn repeated hour (UTC epochs). */
    check_time(&state, 1768478400, "It is 12:00 PM."); /* 15 Jan 2026 12 UTC */
    check_time(&state, 1784116800, "It is 1:00 PM.");  /* 15 Jul 2026 12 UTC */
    check_time(&state, 1774745940, "It is 12:59 AM."); /* 29 Mar 00:59 UTC */
    check_time(&state, 1774746000, "It is 2:00 AM.");
    check_time(&state, 1792889940, "It is 1:59 AM.");  /* 25 Oct 00:59 UTC */
    check_time(&state, 1792890000, "It is 1:00 AM.");
    strcpy(state.config.clock_format, "24");
    check_time(&state, 1784116800, "It is 13:00.");
    fixed_now = 1784158200; /* 15 July 23:30 UTC -> 16 July locally */
    typed(&state, "What's today's date?", "Thursday 16 July 2026");
    typed(&state, "what is the date and time", "Thursday 16 July 2026, 00:30");
    fixed_now = 0;
    typed(&state, "what time is it", "until the clock is set");
    typed(&state, "what time is it in Tokyo", "LLM provider is not configured");

    /* Voice takes the same path before the disabled/signed-out model gate,
     * stores the actual answer, resets follow-up, and reports TTS failure. */
    fixed_now = 1784116800;
    state.follow_up_armed = 1;
    state.follow_up_depth = 2;
    voice_turn_begin(&state, 0);
    voice_transcript(&state, "what time is it", &turn);
    record = le_voice_history_at(&state.voice_history, 0);
    assert(record && !strcmp(record->response, "It is 13:00."));
    assert(!strcmp(record->transcript, "what time is it"));
    assert(record->status == LE_VOICE_TURN_TTS_FAILED);
    assert(!state.follow_up_armed && !state.follow_up_depth);
    voice_turn_begin(&state, 0);
    voice_transcript(&state, "what is the date", &turn);
    record = le_voice_history_at(&state.voice_history, 0);
    assert(record && strstr(record->response, "Wednesday 15 July 2026"));
    assert(record->status == LE_VOICE_TURN_TTS_FAILED);
    voice_turn_begin(&state, 0);
    voice_transcript(&state, "what's the date and time", &turn);
    record = le_voice_history_at(&state.voice_history, 0);
    assert(record && strstr(record->response, "Wednesday 15 July 2026, 13:00"));
    /* A history clear during recognition cannot be repopulated by a native turn. */
    voice_turn_begin(&state, 0);
    le_voice_history_clear(&state.voice_history);
    voice_transcript(&state, "what time is it", &turn);
    assert(le_voice_history_at(&state.voice_history, 0) == NULL);

    /* A private local audio fixture proves success and the config timezone
     * source, not merely an inherited host TZ. No actual audio/device access. */
    snprintf(directory, sizeof(directory), "%s/clock-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "build");
    assert(mkdtemp(directory));
    snprintf(path, sizeof(path), "%s/web.json", directory);
    config = fopen(path, "w");
    assert(config);
    assert(fputs("{\"timezone\":\"EST5\"}", config) >= 0);
    assert(fclose(config) == 0);
    snprintf(state.web_config_path, sizeof(state.web_config_path), "%s", path);
    snprintf(state.audio_socket, sizeof(state.audio_socket), "%s/audio", directory);
    audio = le_adapter_listen(state.audio_socket);
    assert(audio >= 0);
    child = fork();
    assert(child >= 0);
    if (!child) {
        char request[LE_ADAPTER_MSG_MAX], response[256];
        int client = le_adapter_accept(audio);
        ssize_t n;
        assert(client >= 0);
        n = read(client, request, sizeof(request) - 1);
        assert(n > 0);
        request[n] = 0;
        assert(strstr(request, "It is 07:00."));
        n = le_adapter_respond_ok(response, sizeof(response), 1, "{}");
        assert(n > 0 && write(client, response, (size_t)n) == n);
        close(client);
        _exit(0);
    }
    /* The test disables the recheck throttle, not the config reader. */
    voice_turn_begin(&state, 0);
    voice_transcript(&state, "what time is it", &turn);
    record = le_voice_history_at(&state.voice_history, 0);
    assert(record && !strcmp(record->response, "It is 07:00."));
    assert(record->status == LE_VOICE_TURN_COMPLETED);
    assert(waitpid(child, &child_status, 0) == child);
    assert(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);
    close(audio);
    unlink(state.audio_socket);
    unlink(path);
    rmdir(directory);
    pthread_mutex_destroy(&state.control_mutex);
    pthread_mutex_destroy(&state.metrics_mutex);
    puts("agentd clock: offline typed/voice, history/TTS, London DST, timezone config and negatives: ok");
    return 0;
}
