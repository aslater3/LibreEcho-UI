/* Only included in OCTAVE control-only builds. No simulated feature services. */
#include <arpa/inet.h>
#include <sys/stat.h>
static int octave_status(const char *path, char data[LE_ADAPTER_MSG_MAX])
{
    struct le_adapter *adapter = le_adapter_connect(path, 500);
    int rc;
    if (!adapter) return -1;
    data[0] = 0;
    le_adapter_set_io_timeout(adapter, 2500);
    rc = le_adapter_call(adapter, "status", NULL, data, LE_ADAPTER_MSG_MAX);
    le_adapter_close(adapter);
    return rc;
}
static int octave_ready(void)
{
    struct stat st;
    struct in_addr ip;
    char data[LE_ADAPTER_MSG_MAX], text[64];
    int muted, playback, diagnostic, volume;
    const char *items;
    size_t len;
    if (stat("/run/libreecho/log.sock", &st) || !S_ISSOCK(st.st_mode)) return 1;
    if (octave_status(LE_ADAPTER_TIMER_SOCK, data) ||
        json_get_array_top_level(data, "timers", &items, &len) != 1) return 2;
    if (octave_status(LE_ADAPTER_AUDIO_SOCK, data) ||
        json_get_bool(data,"diagnostic",&diagnostic)!=1 || !diagnostic ||
        json_get_bool(data,"muted",&muted)!=1 || !muted ||
        json_get_bool(data,"playback_available",&playback)!=1 || playback ||
        json_get_int(data,"volume",&volume)!=1 || volume<0 || volume>100) return 3;
    if (octave_status(LE_ADAPTER_NETWORK_SOCK, data) ||
        json_get_string(data,"state",text,sizeof text)!=1 || strcmp(text,"connected") ||
        json_get_string(data,"ip",text,sizeof text)!=1 || inet_pton(AF_INET,text,&ip)!=1 || !ip.s_addr ||
        json_get_string(data,"gateway",text,sizeof text)!=1 || inet_pton(AF_INET,text,&ip)!=1 || !ip.s_addr) return 4;
    return 0;
}
