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
    static const char studio[] = "amzn,octave-prq\0amzn,octave\0mediatek,mt8167";
    static const char lidar[] = "amzn,lidar-pvt\0amzn,lidar\0mediatek,mt8167";
    const char *fallback = compatible_product(studio, sizeof(studio));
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
        assert(!strcmp(device_product_hint(path, fallback), products[i]));
    }
    {
        FILE *f = fopen(path, "w");
        assert(f);
        assert(fclose(f) == 0);
        assert(!strcmp(device_product_hint(path, fallback), ""));
    }
    assert(unlink(path) == 0);
    assert(!strcmp(device_product_hint(path, fallback), "octave"));
    assert(!strcmp(compatible_product(lidar, sizeof(lidar)), "lidar"));
#define CHECK_DT(s, expected) assert(!strcmp(compatible_product(s, sizeof(s)), expected))
    CHECK_DT("amzn,octave-prq", "octave");
    CHECK_DT("vendor,board\0amzn,octave", "octave");
    CHECK_DT("amzn,octave-unknown", "");
    CHECK_DT("mediatek,mt8167", "");
    CHECK_DT("MT8167B", "");
    assert(!*compatible_product(studio, sizeof(studio)-1));
    assert(!*compatible_product(studio, 0));
    puts("device product identity (Radar, Biscuit, Octave/Studio, Lidar, absent/unknown): ok");
    return 0;
}
