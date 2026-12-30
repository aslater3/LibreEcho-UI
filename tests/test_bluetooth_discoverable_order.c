/*
 * The kernel rejects MGMT SET_DISCOVERABLE unless the controller is already
 * connectable, for the disable request too (net/bluetooth/mgmt.c).  The
 * standalone btd command used to send it alone, so the web API turned every
 * discoverable request into a 501.  A socketpair stands in for the management
 * channel and records the opcodes btd sends.
 */
#include "adapter/adapter.h"
#include <string.h>
#include <sys/socket.h>
#include <errno.h>
/* Never open a host Bluetooth controller, including failure-path tests. */
static int fixture_socket(int family, int type, int protocol)
{
    if (family != AF_UNIX) { errno = EAFNOSUPPORT; return -1; }
    return socket(family, type, protocol);
}
#define socket fixture_socket
static unsigned ring_starts, ring_stops;
static struct le_adapter *fixture_connect(const char *path, int timeout)
{ (void)timeout; return !strcmp(path, LE_ADAPTER_LED_SOCK) ? (struct le_adapter *)&ring_starts : NULL; }
static int fixture_call(struct le_adapter *a, const char *cmd, const char *args, char *out, size_t size)
{
    (void)a; (void)out; (void)size;
    if (strcmp(cmd, "pattern")) return LE_ADAPTER_ERR_CONNECT;
    if (strstr(args, "\"name\":\"pulse\"") && strstr(args, "\"owner\":\"bluetooth\"")) ring_starts++;
    if (strstr(args, "\"name\":\"stop\"")) ring_stops++;
    return LE_ADAPTER_OK;
}
static void fixture_close(struct le_adapter *a) { (void)a; }
#define le_adapter_connect fixture_connect
#define le_adapter_call fixture_call
#define le_adapter_close fixture_close
#define main btd_main
#include "adapter/btd.c"
#undef main

#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/wait.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        return 1; \
    } \
} while (0)

int le_profile_open(struct le_profiles *p, const char *name)
{
    (void)p; (void)name; return -1;
}
void le_profile_close(struct le_profiles *p) { (void)p; }
int le_profile_poll_setup(struct le_profiles *p, struct pollfd *pollfds,
                          int max_fds, int *fd_map)
{
    (void)p; (void)pollfds; (void)max_fds; (void)fd_map; return 0;
}
void le_profile_poll_events(struct le_profiles *p, const struct pollfd *pollfds,
                            const int *fd_map, int count)
{
    (void)p; (void)pollfds; (void)fd_map; (void)count;
}
int le_profile_registered_sdp(const struct le_profiles *p) { (void)p; return 0; }
int le_profile_registered_a2dp_sink(const struct le_profiles *p) { (void)p; return 0; }
int le_profile_registered_avrcp(const struct le_profiles *p) { (void)p; return 0; }
int le_profile_stream_active(const struct le_profiles *p) { (void)p; return 0; }
void le_profile_set_volume_handler(struct le_profiles *p,
                                   int (*set)(void *context, int percent),
                                   void *context)
{ (void)p; (void)set; (void)context; }
void le_profile_set_local_volume(struct le_profiles *p, int percent)
{ (void)p; (void)percent; }
/* release/0.14.7's btd also drives the SPP gadget profile. */
int le_profile_registered_spp(const struct le_profiles *p) { (void)p; return 0; }
int le_profile_spp_enable(struct le_profiles *p, struct le_gadget *gadget)
{ (void)p; (void)gadget; return 0; }
int le_profile_spp_enabled(const struct le_profiles *p) { (void)p; return 0; }
int le_profile_spp_connect(struct le_profiles *p, const uint8_t *address, int type)
{ (void)p; (void)address; (void)type; return -1; }
int le_profile_spp_session_open(const struct le_profiles *p) { (void)p; return 0; }
int le_profile_spp_connected(const struct le_profiles *p) { (void)p; return 0; }
void le_profile_spp_tick(struct le_profiles *p, time_t now) { (void)p; (void)now; }
int le_profile_spp_resync(struct le_profiles *p) { (void)p; return -1; }
void le_profile_spp_sync_alerts(struct le_profiles *p, const char *timers_json)
{ (void)p; (void)timers_json; }

static char fixture_dir[512];

static int read_full(int fd, void *buffer, size_t size)
{
    char *at = buffer;
    while (size) {
        ssize_t count = read(fd, at, size);
        if (count <= 0)
            return -1;
        at += count;
        size -= (size_t)count;
    }
    return 0;
}

static int write_full(int fd, const void *buffer, size_t size)
{
    const char *at = buffer;
    while (size) {
        ssize_t count = write(fd, at, size);
        if (count <= 0)
            return -1;
        at += count;
        size -= (size_t)count;
    }
    return 0;
}

/* Answers each management command with a successful command-complete and
 * records "opcode value" in order. */
static void serve_mgmt(int fd, const char *log_path, int commands)
{
    uint8_t header[sizeof(struct mgmt_hdr_wire)];
    uint8_t payload[MGMT_PACKET_MAX];
    uint8_t response[sizeof(struct mgmt_hdr_wire) + 3];
    FILE *log = fopen(log_path, "w");
    int i;

    if (!log)
        _exit(1);
    for (i = 0; i < commands; ++i) {
        uint16_t opcode, length;

        if (read_full(fd, header, sizeof(header)) != 0)
            _exit(2);
        memcpy(&opcode, header, sizeof(opcode));
        memcpy(&length, header + 4, sizeof(length));
        if (length > sizeof(payload) ||
            read_full(fd, payload, length) != 0)
            _exit(3);
        fprintf(log, "%04x %u\n", opcode, length ? payload[0] : 0);
        fflush(log);
        memset(response, 0, sizeof(response));
        memcpy(response, "\x01\x00", 2);
        memcpy(response + 4, "\x03\x00", 2);
        memcpy(response + 6, header, 2);
        if (write_full(fd, response, sizeof(response)) != 0)
            _exit(4);
    }
    fclose(log);
    _exit(0);
}

static pid_t spawn_responder(int fd, const char *log_path, int commands)
{
    pid_t pid = fork();
    if (pid == 0)
        serve_mgmt(fd, log_path, commands);
    return pid;
}

static int request(struct bt_context *context, const char *command,
                   int enabled, char *response, size_t response_size)
{
    char message[LE_ADAPTER_MSG_MAX];

    snprintf(message, sizeof(message),
             "{\"v\":1,\"id\":1,\"cmd\":\"%s\",\"args\":{\"enabled\":%s}}",
             command, enabled ? "true" : "false");
    return handle_request(context, message, response, response_size);
}

static int check_log(const char *path, const char *expected)
{
    FILE *file = fopen(path, "r");
    char actual[4096];
    size_t used;

    if (!file)
        return -1;
    used = fread(actual, 1, sizeof(actual) - 1, file);
    fclose(file);
    actual[used] = '\0';
    return strcmp(actual, expected) == 0 ? 0 : -1;
}

static int test_discoverable_enables_connectable_first(void)
{
    struct bt_context context;
    char response[LE_ADAPTER_MSG_MAX];
    char log_path[600];
    int pair[2], fd;
    pid_t pid;

    memset(&context, 0, sizeof(context));
    context.enabled = 1;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    snprintf(log_path, sizeof(log_path), "%s/order.XXXXXX", fixture_dir);
    fd = mkstemp(log_path);
    CHECK(fd >= 0);
    close(fd);
    pid = spawn_responder(pair[1], log_path, 4);
    CHECK(pid > 0);
    close(pair[1]);
    context.mgmt_fd = pair[0];

    CHECK(request(&context, "set_discoverable", 1, response,
                  sizeof(response)) > 0);
    CHECK(strstr(response, "\"ok\":true") != NULL);
    CHECK(context.current_settings & MGMT_SETTING_CONNECTABLE);
    CHECK(context.current_settings & MGMT_SETTING_DISCOVERABLE);

    CHECK(request(&context, "set_discoverable", 0, response,
                  sizeof(response)) > 0);
    CHECK(strstr(response, "\"ok\":true") != NULL);
    CHECK(!(context.current_settings & MGMT_SETTING_CONNECTABLE));
    CHECK(!(context.current_settings & MGMT_SETTING_DISCOVERABLE));
    CHECK(context.discoverable_auto_connectable == 0);

    close(pair[0]);
    CHECK(waitpid(pid, NULL, 0) == pid);
    CHECK(check_log(log_path,
                    "0007 1\n0006 1\n0006 0\n0007 0\n") == 0);
    unlink(log_path);
    return 0;
}

static int test_discoverable_keeps_existing_connectable(void)
{
    struct bt_context context;
    char response[LE_ADAPTER_MSG_MAX];
    char log_path[600];
    int pair[2], fd;
    pid_t pid;

    memset(&context, 0, sizeof(context));
    context.enabled = 1;
    context.current_settings = MGMT_SETTING_CONNECTABLE;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    snprintf(log_path, sizeof(log_path), "%s/order.XXXXXX", fixture_dir);
    fd = mkstemp(log_path);
    CHECK(fd >= 0);
    close(fd);
    pid = spawn_responder(pair[1], log_path, 2);
    CHECK(pid > 0);
    close(pair[1]);
    context.mgmt_fd = pair[0];

    CHECK(request(&context, "set_discoverable", 1, response,
                  sizeof(response)) > 0);
    CHECK(request(&context, "set_discoverable", 0, response,
                  sizeof(response)) > 0);

    close(pair[0]);
    CHECK(waitpid(pid, NULL, 0) == pid);
    CHECK(check_log(log_path, "0006 1\n0006 0\n") == 0);
    CHECK(context.current_settings & MGMT_SETTING_CONNECTABLE);
    CHECK(!(context.current_settings & MGMT_SETTING_DISCOVERABLE));
    unlink(log_path);
    return 0;
}

/* Discoverable was turned on while the controller was not connectable, so it
 * enabled connectable implicitly; then the power-on path made the controller
 * connectable itself. Turning discoverable off afterwards must not turn
 * connectable off with it. */
static int test_power_on_clears_implicit_connectable(void)
{
    struct bt_context context;
    char response[LE_ADAPTER_MSG_MAX];
    char log_path[600];
    int pair[2], fd;
    pid_t pid;

    memset(&context, 0, sizeof(context));
    context.enabled = 1;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    snprintf(log_path, sizeof(log_path), "%s/order.XXXXXX", fixture_dir);
    fd = mkstemp(log_path);
    CHECK(fd >= 0);
    close(fd);
    pid = spawn_responder(pair[1], log_path, 4);
    CHECK(pid > 0);
    close(pair[1]);
    context.mgmt_fd = pair[0];

    CHECK(request(&context, "set_discoverable", 1, response,
                  sizeof(response)) > 0);
    CHECK(strstr(response, "\"ok\":true") != NULL);
    CHECK(context.discoverable_auto_connectable == 1);

    CHECK(set_connectable_on_power(&context) == 0);
    CHECK(context.discoverable_auto_connectable == 0);

    CHECK(request(&context, "set_discoverable", 0, response,
                  sizeof(response)) > 0);
    CHECK(strstr(response, "\"ok\":true") != NULL);
    CHECK(context.current_settings & MGMT_SETTING_CONNECTABLE);
    CHECK(!(context.current_settings & MGMT_SETTING_DISCOVERABLE));

    close(pair[0]);
    CHECK(waitpid(pid, NULL, 0) == pid);
    CHECK(check_log(log_path,
                    "0007 1\n0006 1\n0007 1\n0006 0\n") == 0);
    unlink(log_path);
    return 0;
}

static int test_disable_when_not_connectable_sends_nothing(void)
{
    struct bt_context context;
    char response[LE_ADAPTER_MSG_MAX];

    memset(&context, 0, sizeof(context));
    context.enabled = 1;
    context.mgmt_fd = -1;

    CHECK(request(&context, "set_discoverable", 0, response,
                  sizeof(response)) > 0);
    CHECK(strstr(response, "\"ok\":true") != NULL);
    CHECK(strstr(response, "\"changed\":false") != NULL);
    CHECK(context.current_settings == 0);
    CHECK(context.discoverable_auto_connectable == 0);
    return 0;
}

static int pairing_request(struct bt_context *context, const char *args, char *response)
{
    char message[512];
    snprintf(message, sizeof(message), "{\"v\":1,\"id\":1,\"cmd\":\"pairing_mode\",\"args\":%s}", args);
    return handle_request(context, message, response, LE_ADAPTER_MSG_MAX);
}

static int test_pairing_window(void)
{
    struct bt_context context;
    char response[LE_ADAPTER_MSG_MAX], log_path[600];
    int pair[2], fd, status;
    pid_t pid;
    uint64_t deadline;

    memset(&context, 0, sizeof(context));
    context.mgmt_fd = -1;
    CHECK(pairing_request(&context, "{\"enabled\":true,\"timeout_ms\":120000}", response) > 0);
    CHECK(strstr(response, "\"ok\":false") && !context.enabled && !context.pairing_mode);
    CHECK(context.pairing_deadline_ms == 0 && ring_starts == 0);
    context.enabled = context.capability_ready = 1;
    context.audio_sink_uuid_published = 1;
    context.pairing_mode = 1; /* a legacy manual session stays untimed */
    CHECK(pairing_request(&context, "{\"enabled\":true}", response) > 0);
    CHECK(strstr(response, "\"ok\":true") && !context.pairing_deadline_ms);
    context.pairing_mode = 0;
    CHECK(pairing_request(&context, "{\"enabled\":true,\"timeout_ms\":120001}", response) > 0);
    CHECK(strstr(response, "\"ok\":false"));
    CHECK(pairing_request(&context, "{\"enabled\":true,\"timeout_ms\":1.5}", response) > 0);
    CHECK(strstr(response, "\"ok\":false"));
    /* No controller response: no window or success ring on failure. */
    CHECK(pairing_request(&context, "{\"enabled\":true,\"timeout_ms\":120000}", response) > 0);
    CHECK(strstr(response, "\"ok\":false") && !context.pairing_mode);
    CHECK(context.pairing_deadline_ms == 0 && ring_starts == 0);

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    snprintf(log_path, sizeof(log_path), "%s/pairing.XXXXXX", fixture_dir);
    fd = mkstemp(log_path); CHECK(fd >= 0); close(fd);
    /* class + local name + three enable settings + three restores */
    pid = spawn_responder(pair[1], log_path, 8); CHECK(pid > 0);
    close(pair[1]); context.mgmt_fd = pair[0];
    context.current_settings = MGMT_SETTING_CONNECTABLE;
    CHECK(pairing_request(&context, "{\"enabled\":true,\"timeout_ms\":120000}", response) > 0);
    CHECK(strstr(response, "\"ok\":true") && context.pairing_mode);
    CHECK(ring_starts == 1 && ring_stops == 0);
    deadline = context.pairing_deadline_ms;
    CHECK(deadline && deadline <= bt_monotonic_ms() + 120000);
    CHECK(pairing_request(&context, "{\"enabled\":true,\"timeout_ms\":120000}", response) > 0);
    CHECK(context.pairing_deadline_ms == deadline && ring_starts == 1);
    CHECK(pairing_request(&context, "{\"enabled\":true}", response) > 0);
    CHECK(context.pairing_deadline_ms == deadline);
    pairing_mode_expire(&context, deadline - 1);
    CHECK(context.pairing_mode && ring_stops == 0);
    {
        int saved = context.mgmt_fd;
        context.mgmt_fd = -1; /* controller unavailable at timeout */
        pairing_mode_expire(&context, deadline);
        CHECK(context.pairing_mode && context.pairing_deadline_ms == deadline);
        CHECK(ring_stops == 0); /* no false cleanup success */
        context.mgmt_fd = saved;
    }
    pairing_mode_expire(&context, deadline);
    CHECK(!context.pairing_mode && !context.pairing_deadline_ms);
    CHECK(context.current_settings == MGMT_SETTING_CONNECTABLE);
    CHECK(ring_stops == 1);
    pairing_mode_expire(&context, deadline + 1);
    CHECK(ring_stops == 1);
    close(pair[0]); CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(check_log(log_path, "000f 76\n000e 4\n0009 1\n0007 1\n0006 1\n0006 0\n0007 1\n0009 0\n") == 0);
    unlink(log_path);
    return 0;
}

static int test_pairing_cancel(int disable)
{
    struct bt_context context;
    char response[LE_ADAPTER_MSG_MAX], log_path[600];
    int pair[2], fd, status;
    pid_t pid;
    unsigned stops = ring_stops;
    memset(&context, 0, sizeof(context));
    context.enabled = context.capability_ready = context.pairing_mode = 1;
    context.pairing_deadline_ms = 1000;
    context.current_settings = MGMT_SETTING_DISCOVERABLE | MGMT_SETTING_BONDABLE | MGMT_SETTING_CONNECTABLE;
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    snprintf(log_path, sizeof(log_path), "%s/cancel.XXXXXX", fixture_dir);
    fd = mkstemp(log_path); CHECK(fd >= 0); close(fd);
    pid = spawn_responder(pair[1], log_path, 3 + disable); CHECK(pid > 0);
    close(pair[1]); context.mgmt_fd = pair[0];
    CHECK(request(&context, disable ? "set_enabled" : "pairing_mode", 0, response, sizeof(response)) > 0);
    CHECK(strstr(response, "\"ok\":true"));
    CHECK(!context.pairing_mode && !context.pairing_deadline_ms);
    CHECK(context.enabled == !disable && ring_stops > stops);
    stops = ring_stops;
    pairing_mode_expire(&context, 1001);
    CHECK(ring_stops == stops);
    close(pair[0]); CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    unlink(log_path);
    return 0;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    alarm(30);
    snprintf(fixture_dir, sizeof(fixture_dir), "%s/btd-order-XXXXXX",
             getenv("TMPDIR") ? getenv("TMPDIR") : ".");
    CHECK(mkdtemp(fixture_dir) != NULL);
    if (test_pairing_window() || test_pairing_cancel(0) || test_pairing_cancel(1) ||
        test_discoverable_enables_connectable_first() ||
        test_discoverable_keeps_existing_connectable() ||
        test_power_on_clears_implicit_connectable() ||
        test_disable_when_not_connectable_sends_nothing())
        return 1;
    CHECK(rmdir(fixture_dir) == 0);
    printf("bluetooth discoverable order and bounded pairing: ok\n");
    return 0;
}
