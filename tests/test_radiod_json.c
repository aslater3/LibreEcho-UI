#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define main radiod_program_main
#include "../src/adapter/radiod.c"
#undef main

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        return 1; \
    } \
} while (0)

int main(void)
{
    char url[256];
    char response[512];
    const char request_with_url[] =
        "{\"url\":\"/music/one\\\"two\\\\backslash.mp3\"}";

    CHECK(json_string_field(request_with_url, "url", url, sizeof(url)) == 0);
    CHECK(!strcmp(url, "/music/one\"two\\backslash.mp3"));

    /*
     * The status document must publish the Opus capability so the HTTP layer
     * can gate an Opus launch before it happens.  Whatever this build's value
     * is, the field has to be present and boolean.
     */
    build_status_json(response, sizeof(response));
    CHECK(strstr(response, "\"opus\":true") != NULL ||
          strstr(response, "\"opus\":false") != NULL);

    {
        /* UI#548: XML in StreamTitle shows Artist - Title, never markup. */
        char got[TITLE_MAX + 8], md[1500];
        int fds[2];
        ssize_t n;
        const char *xml = "StreamTitle='<?xml version=\"1.0\"?><RadioInfo><Table><DB_ALBUM_NAME>x</DB_ALBUM_NAME>"
            "<DB_DALET_ARTIST_NAME>Tom &amp; Jerry</DB_DALET_ARTIST_NAME><DB_DALET_TITLE_NAME>Caf&#233; &#x263A; it&apos;s</DB_DALET_TITLE_NAME>"
            "<DB_RADIO_NAME>Radio</DB_RADIO_NAME></Table><AnimadorInfo><SHOW_NAME>Morning Show</SHOW_NAME></AnimadorInfo></RadioInfo>';StreamUrl='http://x/y';";
        const char *show = "StreamTitle='<RadioInfo><Table></Table><AnimadorInfo><SHOW_NAME>Wilson &lt;Honrado&gt;</SHOW_NAME></AnimadorInfo></RadioInfo>';";
        const char *none = "StreamTitle='<RadioInfo><Table><DB_FK_SITE_ID>1</DB_FK_SITE_ID></Table></RadioInfo>';";
        const char *plain = "StreamTitle='Artist - Track';";
        const char *tests[4] = { xml, show, none, plain };
        const char *want[4] = { "TTom & Jerry - Caf\xc3\xa9 \xe2\x98\xba it's\n", "TWilson <Honrado>\n", "T\n", "TArtist - Track\n" };
        int k;

        CHECK(pipe(fds) == 0);
        meta_out = fds[1];
        for (k = 0; k < 4; ++k) {
            metadata_block(tests[k], strlen(tests[k]));
            n = read(fds[0], got, sizeof(got) - 1);
            CHECK(n > 0);
            got[n] = '\0';
            CHECK(!strcmp(got, want[k]));
        }
        /* a long real-world sized block: still no markup and bounded */
        memset(md, 'a', sizeof(md));
        memcpy(md, "StreamTitle='<RadioInfo><Table><DB_FK_SITE_ID>", 46);
        memcpy(md + 1400, "</DB_FK_SITE_ID></Table></RadioInfo>';", 38);
        metadata_block(md, 1438);
        n = read(fds[0], got, sizeof(got) - 1);
        CHECK(n == 2 && got[0] == 'T' && got[1] == '\n');
        meta_out = -1;
        close(fds[0]);
        close(fds[1]);
    }

    {
        /* Product #494: URL safety and RFC3986 redirect reference forms. */
        char resolved[URL_MAX], host[HOST_MAX], port[16], path[PATH_MAX_LEN];
        const char *base = "https://station.example:8443/dir/start?old=1";
        const char *refs[] = {"../live#track", "./live", "/a/../live",
            "?new=2", "#same", "//cdn.example/live",
            "http://cdn.example/live", "https://cdn.example?token=1",
            "/dir/.", "/dir/..", "/../../live", "../../../live"};
        const char *want[] = {"https://station.example:8443/live",
            "https://station.example:8443/dir/live",
            "https://station.example:8443/live",
            "https://station.example:8443/dir/start?new=2",
            "https://station.example:8443/dir/start?old=1",
            "https://cdn.example/live", "http://cdn.example/live",
            "https://cdn.example/?token=1", "https://station.example:8443/dir/",
            "https://station.example:8443/", "https://station.example:8443/live",
            "https://station.example:8443/live"};
        const char *bad[] = {"", "file:///x", "ftp://host/x", "data:audio/x",
            "http://user:password@host/x", "http:///x", "/bad\r\nInjected:x",
            "/bad path", "/bad\\path", "http://host:0/x", "http://host:65536/x",
            "http://host:service/x"};
        size_t i;
        for (i = 0; i < sizeof(refs) / sizeof(refs[0]); ++i) {
            CHECK(redirect_resolve(base, refs[i], resolved, sizeof(resolved)) == 0);
            CHECK(!strcmp(resolved, want[i]));
        }
        for (i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
            CHECK(redirect_resolve(base, bad[i], resolved, sizeof(resolved)) < 0);
        CHECK(redirect_resolve(base, "/live", resolved, 10) < 0);
        CHECK(split_url("https://host:8443?token=1#ignored", host, sizeof(host),
                        port, sizeof(port), path, sizeof(path), NULL) == 0);
        CHECK(!strcmp(host, "host") && !strcmp(port, "8443"));
        CHECK(!strcmp(path, "/?token=1"));
        CHECK(header_value("Location: /too-long\r\n", "location", resolved, 4) < 0);
    }

    puts("radiod escaped URL parsing, redirect safety and status Opus capability: ok");
    return 0;
}
