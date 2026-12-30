// NetworkReadiness: the interfaces are looked at when first asked and then at most once per
// interval, however often the SDK asks. The test sets the time itself. Pure logic; no SDK.
#include "network_readiness.h"

#include <cstdio>

using libreecho::sendspin::NetworkReadiness;

static int g_failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::fprintf(stderr, "FAIL: %s\n", msg); ++g_failures; } } while (0)

int main() {
    constexpr int64_t kStart = 7000000, kSecond = 1000000, kLoop = 5000;
    bool up = true;
    int looks = 0;
    const auto look = [&] { ++looks; return up; };

    NetworkReadiness network(kSecond);
    CHECK(network.at(kStart, look) && looks == 1, "the first answer comes from a look, not from a default");
    for (int64_t t = kStart + kLoop; t < kStart + kSecond; t += kLoop) network.at(t, look);
    CHECK(looks == 1, "one look for all passes of the main loop within the interval");

    up = false;
    CHECK(network.at(kStart + kSecond - 1, look), "the last answer stands until the interval is over");
    CHECK(!network.at(kStart + kSecond, look) && looks == 2, "a lost network is seen after one interval");
    up = true;
    CHECK(!network.at(kStart + 2 * kSecond - 1, look) && looks == 2, "a missing network is not looked for more often");
    CHECK(network.at(kStart + 2 * kSecond, look) && looks == 3, "a network that is back is seen after one interval");

    // A main loop that stalled looks once, not once for every interval it missed.
    network.at(kStart + 9 * kSecond, look);
    network.at(kStart + 9 * kSecond + kLoop, look);
    CHECK(looks == 4, "one look after a stall");

    // Started before Wi-Fi is up, on a clock near zero as right after boot.
    up = false;
    NetworkReadiness early(kSecond);
    CHECK(!early.at(0, look) && looks == 5, "not ready before the network is up");
    up = true;
    CHECK(early.at(kSecond, look) && looks == 6, "ready one interval later at the latest");

    if (g_failures) return 1;
    std::fprintf(stderr, "test_sendspin_network_readiness: all checks passed\n");
    return 0;
}
