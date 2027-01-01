#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "../src/backend_linux.c"
#include <assert.h>

int main(void)
{
    static const char *const targets[] = {
        "radar_puffin", "biscuit", "octave", "lidar", "unknown", "octave-unknown"
    };
    static const char *const products[] = {
        "radar", "biscuit", "octave", "lidar", "", ""
    };
    char path[512];
    const char *tmp = getenv("TMPDIR");
    size_t i;
    int fd;
    assert(snprintf(path, sizeof(path), "%s/device-target-XXXXXX", tmp ? tmp : "build") < (int)sizeof(path));
    fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    for (i = 0; i < sizeof(targets) / sizeof(targets[0]); ++i) {
        FILE *f = fopen(path, "w");
        assert(f);
        assert(fprintf(f, "target_id=%s\n", targets[i]) > 0);
        assert(fclose(f) == 0);
        assert(!strcmp(device_product_hint(path), products[i]));
    }
    {
        FILE *f = fopen(path, "w");
        assert(f);
        assert(fclose(f) == 0);
        assert(!strcmp(device_product_hint(path), ""));
    }
    assert(unlink(path) == 0);
    assert(!strcmp(device_product_hint(path), ""));
    puts("device product identity (Radar, Biscuit, Octave/Studio, Lidar, absent/unknown): ok");
    return 0;
}
