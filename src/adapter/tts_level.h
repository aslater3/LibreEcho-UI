#ifndef LE_TTS_LEVEL_H
#define LE_TTS_LEVEL_H
#include <stdint.h>
#include <stddef.h>
#include <math.h>

/* 48 kHz duplicated mono only. K-weight the analysis path, never the audio.
 * 400 ms windows, 100 ms hops, absolute and relative BS.1770 gates. */
static double tts_level(int16_t *pcm, size_t frames)
{
    enum { hop = 4800, ceiling = 26028 }; /* -2 dBFS sample peak */
    double blocks[300], ring[4] = {0}, sum = 0, total = 0, gain = 1;
    double a = 0, b = 0, c = 0, d = 0;
    const double absolute = 1.1724653e-7;
    size_t n = 0, accepted = 0, i;
    int peak = 0;
    if (!pcm || !frames || frames > 300U * hop)
        return 1;
    for (i = 0; i < frames; ++i) {
        int v = pcm[2*i];
        double x = v / 32768.0;
        double y = 1.53512485958697*x + a;
        double z = y + c;
        a = -2.69169618940638*x + 1.69065929318241*y + b;
        b = 1.19839281085285*x - 0.73248077421585*y;
        c = -2*y + 1.99004745483398*z + d;
        d = y - 0.99007225036621*z;
        if (pcm[2*i+1] != v) return 1;
        if (v < 0) v = -v;
        if (v > peak) peak = v;
        sum += z*z;
        if ((i+1) % hop == 0) {
            ring[(i/hop)%4] = sum;
            sum = 0;
            if (i/hop >= 3) {
                double power = (ring[0]+ring[1]+ring[2]+ring[3]) / (2*hop);
                if (power > absolute) {
                    blocks[n++] = power;
                    total += power;
                }
            }
        }
    }
    if (n) {
        double gate = total / n * 0.1;
        total = 0;
        for (i = 0; i < n; ++i) {
            if (blocks[i] > gate) { total += blocks[i]; ++accepted; }
        }
        if (accepted) {
            double loudness = -0.691 + 10*log10(total / accepted);
            /* Avoid lifting noise-only buffers. Preserve within-phrase dynamics. */
            if (loudness > -50) {
                double db = -23 - loudness;
                if (db > 6) db = 6;
                if (db < -6) db = -6;
                gain = pow(10.0, db / 20);
            }
        }
    }
    if (peak * gain > ceiling) gain = (double)ceiling / peak;
    if (gain != 1) {
        for (i = 0; i < frames; ++i) {
            double v = pcm[2*i] * gain;
            pcm[2*i] = pcm[2*i+1] = (int16_t)(v < 0 ? v-0.5 : v+0.5);
        }
    }
    return gain;
}
#endif
