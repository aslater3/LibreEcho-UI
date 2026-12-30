// SPDX-License-Identifier: MIT
//
// The engine reports finish times on CLOCK_MONOTONIC, the SDK keeps time on its
// own clock (SendspinClient::now_us(), CLOCK_MONOTONIC_RAW on Linux). This
// checks the conversion between them and what the real SdkPlayerListener hands
// the SDK, against the real compiled C99 engine sink. No hardware paths.
#include "clock_conversion.h"
#include "engine_sink_session.h"
#include "sdk_player_listener.h"
#include "sendspin_engine_fixture.h"

#include <sendspin/client.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <vector>

using namespace libreecho::sendspin;
using namespace libreecho::sendspin::test;

namespace {

constexpr uint32_t kRate = LE_AUDIO_SINK_OUTPUT_RATE;

// Hands out the given pairs in order, then the last one again.
std::function<ClockPair()> samples(std::vector<ClockPair> pairs) {
    return [pairs, next = size_t{0}]() mutable {
        const ClockPair pair = pairs[next];
        if (next + 1 < pairs.size()) ++next;
        return pair;
    };
}

int64_t monotonic_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// The listener between a real engine sink and a real, not started SDK player.
struct Rig {
    EngineServer server;
    EngineSinkSession session;
    ::sendspin::SendspinClient client{::sendspin::SendspinClientConfig{}};
    ::sendspin::PlayerRole& player;
    SdkPlayerListener listener;

    Rig() : session(config()), player(client.add_player(player_config())),
            listener(session, &player) {
        CHECK(server.start(session.config().socket_path), "real sink start");
        listener.on_stream_start();
        CHECK(session.streaming(), "stream open");
    }
    ~Rig() {
        session.disconnect();
        server.stop();
    }

    static EngineSinkSessionConfig config() {
        EngineSinkSessionConfig cfg;
        cfg.socket_path = unique_socket_path("clk");
        return cfg;
    }
    static ::sendspin::PlayerRoleConfig player_config() {
        ::sendspin::PlayerRoleConfig cfg;
        cfg.audio_formats.push_back({::sendspin::SendspinCodecFormat::PCM, 2, 48000, 16});
        return cfg;
    }

    void write(size_t frames) {
        const std::vector<int16_t> pcm(frames * 2, 1234);
        CHECK(listener.on_audio_output({reinterpret_cast<const uint8_t*>(pcm.data()),
                                        pcm.size() * sizeof(int16_t)},
                                       SdkPlayerListener::kEngineFormat, 1000) ==
                  pcm.size() * sizeof(int16_t),
              "engine takes the block");
    }
    // The engine hands `frames` more to its hardware, and all handed over so far has played,
    // the last of it finishing at `finish_us` (0: the speaker chain is not calibrated).
    void play(size_t frames, uint64_t finish_us) {
        server.with_sink([&](le_audio_sink* sink) {
            std::vector<int16_t> out(frames * 2);
            uint64_t first = 0;
            CHECK(le_audio_sink_render(sink, out.data(), frames, &first) == frames, "render");
            le_audio_sink_commit(sink, session.epoch(), session.generation(), frames);
            submitted += frames;
            le_audio_sink_note_playhead(sink, session.epoch(), session.generation(), submitted);
            le_audio_sink_note_timing(sink, session.epoch(), session.generation(),
                                      finish_us != 0 ? LE_AUDIO_SINK_PROGRESS_TIMING_VALID
                                                     : LE_AUDIO_SINK_PROGRESS_TIMING_INVALID,
                                      finish_us);
        });
    }
    uint64_t submitted = 0;
};

void test_conversion_arithmetic() {
    CHECK(engine_to_sdk_us(1'000'000, {500, 12'200'510, 520}) == 13'200'000,
          "offset taken at the midpoint");
    CHECK(engine_to_sdk_us(12'200'510, {12'200'500, 500, 12'200'520}) == 500,
          "an SDK clock behind the engine's");
    CHECK(engine_to_sdk_us(90'000, {50'000, 1'050'000, 50'000}) == 1'090'000,
          "a finish time still ahead");

    const ClockPair wide_40ms{1'000, 2'038'000, 41'000};
    const ClockPair narrow_2us{50'000, 2'049'001, 50'002};
    const ClockPair wide_1ms{60'000, 2'059'900, 61'000};
    CHECK(narrowest_clock_pair(samples({wide_40ms, narrow_2us, wide_1ms})).sdk_us ==
              narrow_2us.sdk_us,
          "preemption");
    CHECK(narrowest_clock_pair(samples({narrow_2us, wide_40ms, wide_1ms})).sdk_us ==
              narrow_2us.sdk_us,
          "preemption after the narrowest");
    CHECK(narrowest_clock_pair(samples({wide_40ms, wide_1ms, narrow_2us})).sdk_us ==
              narrow_2us.sdk_us,
          "preemption before the narrowest");
}

// How far the last of three reports is off when the clocks move apart by `slew_us` before each of
// them, in microseconds. A remembered offset is off by the slew.
int64_t reported_error_after(int64_t slew_us) {
    Rig rig;
    constexpr int64_t kOffset = 12'200'000;
    int64_t offset = kOffset;
    rig.listener.set_clock_sampler([&offset] {
        return ClockPair{7'000'000, 7'000'001 + offset, 7'000'002};
    });
    int64_t error = 0;
    for (int i = 1; i <= 3; ++i) {
        const int64_t finish_us = 5'000'000 + i * 10'000;
        rig.write(480);
        rig.play(480, static_cast<uint64_t>(finish_us));
        offset += slew_us;
        CHECK(rig.listener.pump_feedback(), "one report for each block");
        CHECK(rig.listener.last_report_frames() == 480, "the block's frames");
        error = std::max(error,
                         std::abs(rig.listener.last_report_timestamp_us() - finish_us - offset));
    }
    CHECK(rig.listener.report_count() == 3, "every block reported");
    return error;
}

// The engine's clock is the one that must not run backwards. An SDK clock that falls behind it by
// more than the audio reported is no reason to hold a report back.
void test_regression_is_judged_on_the_engine_clock() {
    CHECK(reported_error_after(-30'000) == 0, "a report later on the engine clock is made");

    Rig rig;
    rig.write(960);
    rig.play(480, 5'000'000);
    CHECK(rig.listener.pump_feedback(), "first report");
    rig.play(480, 4'990'000);
    CHECK(!rig.listener.pump_feedback(), "a finish time that went back is not reported");
}

// With the real clocks: the reported time lies where the clock pairs taken around the report put
// it. 5 us allow for the pairs' own width and the rounding to microseconds.
void test_real_clocks() {
    const auto offset_now = [] {
        const ClockPair pair = narrowest_clock_pair(read_clock_pair);
        return engine_to_sdk_us(0, pair);
    };
    Rig rig;
    rig.write(960);
    const int64_t finish_us = monotonic_us() + 30'000;
    rig.play(480, static_cast<uint64_t>(finish_us));
    const int64_t before = offset_now();
    CHECK(rig.listener.pump_feedback(), "report");
    const int64_t after = offset_now();
    const int64_t used = rig.listener.last_report_timestamp_us() - finish_us;
    CHECK(used >= std::min(before, after) - 5 && used <= std::max(before, after) + 5,
          "the finish time is handed over on the SDK's clock");

    // The substitute for a chain that has no forecast is the SDK's present time.
    Rig uncalibrated;
    uncalibrated.write(480);
    uncalibrated.play(480, 0);
    const int64_t from = ::sendspin::SendspinClient::now_us();
    CHECK(uncalibrated.listener.pump_feedback(), "report without a forecast");
    const int64_t to = ::sendspin::SendspinClient::now_us();
    CHECK(uncalibrated.listener.last_report_timestamp_us() >= from - 5 &&
              uncalibrated.listener.last_report_timestamp_us() <= to + 5,
          "the substitute goes through the same conversion");
}

}  // namespace

int main() {
    test_conversion_arithmetic();
    constexpr int64_t clock_slews_by_500us = 500;
    CHECK(reported_error_after(clock_slews_by_500us) < 5, "no offset is remembered");
    test_regression_is_judged_on_the_engine_clock();
    test_real_clocks();
    if (g_failures != 0) return 1;
    std::puts("test_sendspin_clock_conversion: all checks passed");
    return 0;
}
