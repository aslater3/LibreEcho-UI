/*
 * Engine clock to SDK clock.
 *
 * The engine's finish times are CLOCK_MONOTONIC, which NTP slews. The SDK keeps
 * time on a clock of its own, SendspinClient::now_us(), which on Linux is
 * CLOCK_MONOTONIC_RAW. The two drift apart by whatever NTP corrects, seconds
 * over days, so the offset is measured for every conversion and never kept.
 */

#ifndef LIBREECHO_SENDSPIN_CLOCK_CONVERSION_H
#define LIBREECHO_SENDSPIN_CLOCK_CONVERSION_H

#include <cstdint>
#include <functional>

namespace libreecho {
namespace sendspin {

// One reading of the SDK clock between two of the engine's. How far the latter
// are apart bounds the error of the pair.
struct ClockPair {
    int64_t mono_before_us;
    int64_t sdk_us;
    int64_t mono_after_us;
};

// The narrowest of three samples: a sample the scheduler interrupted is wide,
// and its midpoint is off by up to half its width.
inline ClockPair narrowest_clock_pair(const std::function<ClockPair()>& sample) {
    ClockPair best = sample();
    for (int i = 1; i < 3; ++i) {
        const ClockPair pair = sample();
        if (pair.mono_after_us - pair.mono_before_us < best.mono_after_us - best.mono_before_us)
            best = pair;
    }
    return best;
}

inline int64_t engine_to_sdk_us(int64_t engine_us, const ClockPair& pair) {
    const int64_t midpoint_us =
        pair.mono_before_us + (pair.mono_after_us - pair.mono_before_us) / 2;
    return engine_us + (pair.sdk_us - midpoint_us);
}

}  // namespace sendspin
}  // namespace libreecho

#endif  // LIBREECHO_SENDSPIN_CLOCK_CONVERSION_H
