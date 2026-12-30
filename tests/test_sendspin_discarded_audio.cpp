// SPDX-License-Identifier: MIT
//
// Audio the engine accepted and then discarded must leave the SDK's count of
// queued audio, and audio already in the hardware must stay in it until it has
// played. A frame booked wrongly moves the sound for the rest of the stream.
//
// The real SdkPlayerListener stands between the real compiled C99 engine sink
// and the SDK's real sync task, whose accounting steps run here on the test
// thread (compiled with -fno-access-control for SyncTask's track_sent_audio(),
// process_playback_progress() and cross_stream_boundary()). The hardware is a
// model that plays what it was handed without a gap, so the time the next frame
// plays at is known exactly.
#include "engine_sink_session.h"
#include "sdk_player_listener.h"
#include "sendspin_engine_fixture.h"

#include "player_role_impl.h"
#include "sync_task.h"

#include <sendspin/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace libreecho::sendspin;
using namespace libreecho::sendspin::test;

namespace {

constexpr uint32_t kRate = LE_AUDIO_SINK_OUTPUT_RATE;
constexpr uint32_t kFramesPerMs = kRate / 1000;
constexpr uint32_t kBlock = 480;              // 10 ms
constexpr uint32_t kQueueFrames = LE_AUDIO_SINK_MAX_CAPACITY_FRAMES;
constexpr int64_t kStartUs = 1'000'000'000;   // Engine clock: the hardware's first frame
constexpr int64_t kSdkAheadUs = 12'200'000;
constexpr int64_t kMaxErrorUs = 25;           // About a frame

struct Rig {
    // An uncalibrated speaker chain never gets a finish time from the engine.
    explicit Rig(bool calibrated = true)
        : calibrated_(calibrated), session(config()),
          player(client.add_player(player_config())), listener(session, &player),
          task(*player.impl_->sync_task) {
        CHECK(server.start(session.config().socket_path), "real sink start");
        CHECK(task.init(player.impl_.get()), "sync task init");
        player.set_listener(&listener);
        listener.set_clock_sampler(
            [this] { return ClockPair{now_us, now_us + 1 + kSdkAheadUs, now_us + 2}; });
        context.current_stream_info = ::sendspin::AudioStreamInfo(16, 2, kRate);
        context.bytes_per_frame = LE_AUDIO_SINK_BYTES_PER_FRAME;
        listener.on_stream_start();
        CHECK(session.streaming(), "stream open");
        // Set by the sync thread for as long as a stream runs.
        task.event_flags_.set(::sendspin::TASK_RUNNING);
    }
    ~Rig() {
        session.disconnect();
        server.stop();
    }

    static EngineSinkSessionConfig config() {
        EngineSinkSessionConfig cfg;
        cfg.socket_path = unique_socket_path("dis");
        return cfg;
    }
    static ::sendspin::PlayerRoleConfig player_config() {
        ::sendspin::PlayerRoleConfig cfg;
        cfg.audio_formats.push_back({::sendspin::SendspinCodecFormat::PCM, 2, 48000, 16});
        return cfg;
    }

    // The sync task offers `frames` and counts what was taken, which is returned.
    uint32_t offer(uint32_t frames, uint32_t timeout_ms) {
        const std::vector<int16_t> pcm(frames * 2, 1234);
        const size_t accepted = listener.on_audio_output(
            {reinterpret_cast<const uint8_t*>(pcm.data()), pcm.size() * sizeof(int16_t)},
            SdkPlayerListener::kEngineFormat, timeout_ms);
        task.track_sent_audio(context, context.current_stream_info, accepted);
        return static_cast<uint32_t>(accepted / LE_AUDIO_SINK_BYTES_PER_FRAME);
    }
    void write(uint32_t frames) {
        CHECK(offer(frames, 1000) == frames, "engine takes the audio");
    }
    // The engine hands `frames` to the hardware and publishes when the last of them finishes.
    void submit(uint32_t frames) {
        server.with_sink([&](le_audio_sink* sink) {
            std::vector<int16_t> out(frames * 2);
            uint64_t first = 0;
            CHECK(le_audio_sink_render(sink, out.data(), frames, &first) == frames, "render");
            le_audio_sink_commit(sink, session.epoch(), session.generation(), frames);
            in_hardware_total += frames;
            submitted += frames;
            le_audio_sink_note_timing(sink, session.epoch(), session.generation(),
                                      calibrated_ ? LE_AUDIO_SINK_PROGRESS_TIMING_VALID
                                                  : LE_AUDIO_SINK_PROGRESS_TIMING_INVALID,
                                      calibrated_ ? static_cast<uint64_t>(end_us()) : 0u);
        });
    }
    // Everything this generation handed to the hardware but `left` frames has played, just now.
    void play_all_but(uint32_t left) {
        now_us = end_us() - static_cast<int64_t>(left) * 1'000'000 / kRate;
        server.with_sink([&](le_audio_sink* sink) {
            le_audio_sink_note_playhead(sink, session.epoch(), session.generation(),
                                        submitted - left);
        });
    }
    // One round of the main loop and of the sync task's.
    void feedback() {
        listener.pump_feedback();
        read_progress();
    }
    // The sync task reads what was reported and dropped. The listener's count of what the SDK has
    // queued must then be the SDK's own.
    void read_progress() {
        task.process_playback_progress(context);
        CHECK(listener.sdk_queued_frames_ == context.queued_audio.frames(),
              "the listener counts what the SDK counts");
    }
    // Ten milliseconds of undisturbed playback. Returns how far off the SDK then is.
    int64_t play_block() {
        write(kBlock);
        submit(kBlock);
        play_all_but(0);
        feedback();
        return error_us();
    }
    // The engine drops the generation by itself, as after a PCM error, and the feedback loop opens
    // another. No boundary reaches the listener.
    void lose_generation() {
        const uint32_t lost = session.generation();
        server.with_sink([&](le_audio_sink* sink) {
            (void)le_audio_sink_cancel(sink, server.epoch(), lost);
        });
        for (int i = 0; i < 50 && session.generation() == lost; ++i) feedback();
        CHECK(session.streaming() && session.generation() > lost, "re-armed");
        submitted = 0;
        read_progress();
    }
    // A seek, as the sync thread takes it.
    void seek() {
        const uint32_t before = session.generation();
        task.cross_stream_boundary(context, ++clears);
        CHECK(session.streaming() && session.generation() > before, "seek opened a generation");
        submitted = 0;
        read_progress();
    }

    // Engine time at which what the hardware was handed has played.
    int64_t end_us() const {
        return kStartUs + static_cast<int64_t>(in_hardware_total) * 1'000'000 / kRate;
    }
    // How far the SDK's idea of when the next frame plays is off, audio still queued in the engine
    // included.
    int64_t error_us() const {
        const int64_t queued = session.accepted_frames() - submitted;
        const int64_t due = end_us() + kSdkAheadUs + queued * 1'000'000 / kRate;
        return std::abs(context.new_audio_client_playtime - due);
    }

    const bool calibrated_;
    EngineServer server;
    EngineSinkSession session;
    ::sendspin::SendspinClient client{::sendspin::SendspinClientConfig{}};
    ::sendspin::PlayerRole& player;
    SdkPlayerListener listener;
    ::sendspin::SyncTask& task;
    ::sendspin::SyncContext context;
    int64_t now_us = kStartUs;  // Engine clock
    uint64_t in_hardware_total = 0;
    uint64_t submitted = 0;  // Of the current generation
    uint32_t clears = 0;
};

// The largest error from the event on: at once, and for a second of playback after it.
int64_t worst_error_from_here(Rig& rig) {
    int64_t worst = rig.error_us();
    for (int i = 0; i < 100; ++i) worst = std::max(worst, rig.play_block());
    return worst;
}

void settle(Rig& rig) {
    for (int i = 0; i < 200; ++i) rig.play_block();
    CHECK(rig.error_us() < kMaxErrorUs, "in step before the event");
}

// `queued` frames are in the engine's queue and `in_hardware` more in the hardware, `played` of
// them already heard, when the sync task meets a seek.
struct Seek {
    const char* name;
    uint32_t in_hardware;
    uint32_t played;
    uint32_t queued;
    bool calibrated;
};

void write_all(Rig& rig, uint32_t frames) {
    for (uint32_t done = 0; done < frames;) {
        const uint32_t block = std::min<uint32_t>(frames - done, LE_AUDIO_SINK_MAX_DATA_FRAMES);
        rig.write(block);
        done += block;
    }
}

int64_t seek_error(const Seek& seek) {
    Rig rig(seek.calibrated);
    settle(rig);
    write_all(rig, seek.in_hardware);
    rig.submit(seek.in_hardware);
    rig.play_all_but(seek.in_hardware - seek.played);
    write_all(rig, seek.queued);
    // The feedback loop has seen none of this yet: what is where has to come from the engine.
    rig.seek();
    const int64_t worst = worst_error_from_here(rig);
    std::printf("seek, %s: off by at most %lld us\n", seek.name, static_cast<long long>(worst));
    return worst;
}

// 20 ms are in the hardware and `ms` more in the engine's queue when the engine drops the
// generation. More than the queue holds takes several losses, with no report between them.
int64_t rearm_with_discarded_ms(int ms) {
    Rig rig;
    settle(rig);
    rig.write(2 * kBlock);
    rig.submit(2 * kBlock);
    rig.feedback();
    uint32_t left = static_cast<uint32_t>(ms) * kFramesPerMs;
    do {
        const uint32_t part = std::min(left, kQueueFrames);
        write_all(rig, part);
        rig.lose_generation();
        left -= part;
    } while (left > 0);
    const int64_t worst = worst_error_from_here(rig);
    std::printf("re-arm, %3d ms discarded: off by at most %lld us\n", ms,
                static_cast<long long>(worst));
    return worst;
}

// A seek reaches a stream whose generation the engine has already dropped, before the feedback loop
// opened another.
int64_t seek_after_a_loss_error() {
    Rig rig;
    settle(rig);
    write_all(rig, 3 * kBlock);
    rig.submit(kBlock);
    rig.feedback();
    const uint32_t lost = rig.session.generation();
    rig.server.with_sink([&](le_audio_sink* sink) {
        (void)le_audio_sink_cancel(sink, rig.server.epoch(), lost);
    });
    rig.listener.pump_feedback();  // Meets the loss
    CHECK(!rig.session.streaming(), "generation lost");
    rig.task.cross_stream_boundary(rig.context, ++rig.clears);
    for (int i = 0; i < 50 && !rig.session.streaming(); ++i) rig.feedback();
    CHECK(rig.session.streaming(), "re-armed after the seek");
    rig.submitted = 0;
    return worst_error_from_here(rig);
}

// The engine does not answer the CANCEL of a seek in time and takes it later.
int64_t seek_with_a_late_cancel_error() {
    Rig rig;
    settle(rig);
    write_all(rig, 3 * kBlock);
    rig.submit(kBlock);
    rig.feedback();
    rig.server.pause();
    rig.task.cross_stream_boundary(rig.context, ++rig.clears);
    CHECK(!rig.session.streaming(), "no generation while the engine is stalled");
    rig.server.resume();
    for (int i = 0; i < 50 && !rig.session.streaming(); ++i) rig.feedback();
    CHECK(rig.session.streaming(), "re-armed once the engine answers");
    rig.submitted = 0;
    return worst_error_from_here(rig);
}

// A seek meets a stalled engine with a DATA it has not answered: the write gave up on it, so its
// audio counts as never sent, while the engine may still take or refuse it when it goes on. The
// CANCEL times out, and the feedback loop's OPENs for `stall_ms` more.
void test_seek_with_data_in_flight(bool full, int stall_ms) {
    Rig rig;
    settle(rig);
    write_all(rig, full ? kQueueFrames : 3 * kBlock);
    rig.feedback();
    rig.server.pause();
    CHECK(rig.offer(kBlock, 20) == 0, "a stalled engine takes nothing");
    rig.task.cross_stream_boundary(rig.context, ++rig.clears);
    for (int i = 0; i < stall_ms / 20; ++i) rig.feedback();
    const uint32_t next = rig.session.generation() + 1;
    rig.server.resume();
    for (int i = 0; i < 100 && !rig.session.streaming(); ++i) rig.feedback();
    CHECK(rig.session.streaming(), "a generation opens once the engine goes on");
    CHECK(rig.session.generation() == next, "by the first OPEN: no earlier refusal answers it");
    rig.submitted = 0;
    const int64_t worst = worst_error_from_here(rig);
    CHECK(rig.session.generation() == next, "and stays");
    CHECK(worst < kMaxErrorUs, "in step after the seek");
    std::printf("seek, DATA in flight, queue %s, stalled %3d ms on: off by at most %lld us\n",
                full ? "full" : "part full", stall_ms, static_cast<long long>(worst));
}

// A generation that is lost to the session may still play in the engine, as after a CANCEL the
// engine refused. Its audio was settled at the loss, so nothing it plays from then on may be
// reported, neither while OPENs fail nor once no more are tried.
void test_a_settled_generation_reports_no_more() {
    Rig rig;
    settle(rig);
    write_all(rig, 3 * kBlock);
    rig.submit(kBlock);
    rig.feedback();
    rig.session.request_rearm("test");
    rig.session.sink_.last_generation_ = UINT32_MAX;  // Every OPEN fails at once
    rig.play_all_but(0);
    rig.feedback();
    const uint64_t settled = rig.listener.reported_frames();
    CHECK(rig.session.rearm_pending(), "the OPEN failed");
    for (uint32_t i = 0; i < 2 * kRearmMaxFailures; ++i) {
        if (i % kRearmMaxFailures == 0) {
            rig.submit(kBlock);
            rig.play_all_but(0);
        }
        rig.feedback();
        CHECK(rig.listener.reported_frames() == settled, "settled audio is not reported again");
    }
    CHECK(!rig.session.rearm_pending(), "the budget is spent");
}

// Accounts that do not add up are a bug, but no reason to end the service: a new generation opens,
// and the SDK forgets the audio nobody can tell the whereabouts of.
void test_broken_accounts_restart_the_generation(bool by_seek) {
    Rig rig;
    settle(rig);
    write_all(rig, 3 * kBlock);
    rig.submit(3 * kBlock);
    rig.play_all_but(0);
    rig.listener.reported_frames_ = rig.session.accepted_frames() + kBlock;
    if (by_seek) {
        rig.seek();
    } else {
        rig.lose_generation();
    }
    CHECK(rig.context.queued_audio.frames() == 0, "the SDK counts nothing as queued");
    for (int i = 0; i < 3; ++i) rig.play_block();
    CHECK(worst_error_from_here(rig) < kMaxErrorUs, "in step on the new generation");
}

// The successor opens in the call that gives the old audio back, so the sync task may write into it
// before it reads that. The new audio must stay booked, whatever was `queued` of the old.
void test_broken_accounts_leave_the_successor_its_audio(uint32_t queued) {
    Rig rig;
    settle(rig);
    write_all(rig, 3 * kBlock);
    rig.submit(3 * kBlock);
    rig.play_all_but(0);
    write_all(rig, queued);
    rig.feedback();
    rig.listener.reported_frames_ = rig.session.accepted_frames() + kBlock;
    const uint32_t lost = rig.session.generation();
    rig.server.with_sink([&](le_audio_sink* sink) {
        (void)le_audio_sink_cancel(sink, rig.server.epoch(), lost);
    });
    for (int i = 0; i < 50 && rig.session.generation() == lost; ++i) rig.listener.pump_feedback();
    CHECK(rig.session.streaming() && rig.session.generation() > lost, "re-armed");
    rig.submitted = 0;
    rig.write(kBlock);
    rig.read_progress();
    CHECK(rig.context.queued_audio.frames() == kBlock, "the SDK counts the new audio, no other");
    const int64_t worst = worst_error_from_here(rig);
    std::printf("broken accounts, %u frames queued, a write before the SDK reads the drop: "
                "off by at most %lld us\n",
                queued, static_cast<long long>(worst));
    CHECK(worst < kMaxErrorUs, "in step on the new generation");
}

// A player whose re-arm budget is spent waits for the next stream start. A seek within the stream
// is a sign of life too: it starts a new budget, no larger than the first.
void test_a_seek_revives_a_spent_budget() {
    Rig rig;
    settle(rig);
    rig.server.stop();
    for (int i = 0; i < 50 && (rig.session.streaming() || rig.session.rearm_pending()); ++i)
        rig.feedback();
    CHECK(!rig.session.streaming() && !rig.session.rearm_pending(), "the budget is spent");

    rig.task.cross_stream_boundary(rig.context, ++rig.clears);
    CHECK(rig.session.rearm_pending(), "the seek starts another");
    for (int i = 0; i < 50; ++i) rig.feedback();
    CHECK(rig.session.rearm_attempts() == kRearmMaxFailures && !rig.session.rearm_pending(),
          "which ends too while the engine is gone");

    CHECK(rig.server.start(rig.session.config().socket_path), "the engine is back");
    rig.feedback();
    CHECK(!rig.session.streaming(), "nothing opens by itself");
    rig.task.cross_stream_boundary(rig.context, ++rig.clears);
    for (int i = 0; i < 50 && !rig.session.streaming(); ++i) rig.feedback();
    CHECK(rig.session.streaming(), "the next seek brings the player back");
    rig.submitted = 0;
    CHECK(worst_error_from_here(rig) < kMaxErrorUs, "in step");

    // An ended stream wants no generation.
    rig.listener.on_stream_end(::sendspin::SendspinStreamEndReason::NATURAL);
    rig.listener.on_stream_boundary(++rig.clears);
    CHECK(!rig.session.rearm_pending(), "a boundary after the stream's end opens nothing");
}

// A seek that meets the OPEN of the stream start still in flight leaves it to that OPEN.
void test_a_seek_waits_for_the_opening_generation() {
    Rig rig;
    rig.listener.on_stream_end(::sendspin::SendspinStreamEndReason::NATURAL);
    rig.server.pause();
    rig.listener.on_stream_start();
    CHECK(!rig.session.streaming(), "the OPEN is in flight");
    rig.task.cross_stream_boundary(rig.context, ++rig.clears);
    rig.server.resume();
    const uint32_t next = rig.session.generation() + 1;
    for (int i = 0; i < 50 && !rig.session.streaming(); ++i) rig.feedback();
    for (int i = 0; i < 5; ++i) rig.feedback();
    CHECK(rig.session.streaming() && rig.session.generation() == next, "one generation opens");
}

// A stream/start that updates the running stream, such as a change of codec, leaves the audio
// before it playing, and the SDK goes on counting it. The engine's format is the same for all, so
// the generation goes on.
void test_a_start_within_a_stream_keeps_its_audio() {
    Rig rig;
    settle(rig);
    write_all(rig, 3 * kBlock);
    rig.submit(kBlock);
    const uint32_t generation = rig.session.generation();
    const uint64_t accepted = rig.session.accepted_frames();
    rig.listener.on_stream_start();
    CHECK(rig.session.generation() == generation && rig.session.accepted_frames() == accepted,
          "the queued audio stays");
    CHECK(rig.error_us() < kMaxErrorUs, "still in step");
    rig.read_progress();
    rig.submit(2 * kBlock);
    CHECK(worst_error_from_here(rig) < kMaxErrorUs, "still in step after the update");

    // An ended stream is another matter: the next one starts on a generation of its own.
    rig.listener.on_stream_end(::sendspin::SendspinStreamEndReason::NATURAL);
    rig.listener.on_stream_start();
    CHECK(rig.session.streaming() && rig.session.generation() > generation, "a new generation");
}

// A stream that ends takes what the SDK counts as queued with it, however it ends. Its tail is
// still reported while it plays, and the next stream counts from zero.
void test_a_stream_end_clears_the_count(::sendspin::SendspinStreamEndReason reason) {
    Rig rig;
    settle(rig);
    write_all(rig, 3 * kBlock);
    rig.submit(kBlock);
    rig.feedback();
    CHECK(rig.context.queued_audio.frames() != 0, "audio is queued at the end");
    rig.listener.on_stream_end(reason);
    const ::sendspin::AudioStreamInfo format = rig.context.current_stream_info;
    rig.task.reset_context(rig.context);  // As the sync task does between streams
    rig.context.current_stream_info = format;
    rig.context.bytes_per_frame = LE_AUDIO_SINK_BYTES_PER_FRAME;
    rig.read_progress();
    if (reason == ::sendspin::SendspinStreamEndReason::NATURAL) {
        const uint64_t before = rig.listener.reported_frames();
        rig.submit(2 * kBlock);
        rig.play_all_but(0);
        rig.feedback();
        CHECK(rig.listener.reported_frames() > before, "the tail is reported");
    }
    rig.listener.on_stream_start();
    CHECK(rig.session.streaming(), "the next stream opens");
    rig.submitted = 0;
    rig.read_progress();
    rig.write(kBlock);
    rig.read_progress();
    CHECK(rig.context.queued_audio.frames() == kBlock, "and counts from zero");
}

}  // namespace

int main() {
    for (const Seek& seek : {
             Seek{"nothing queued", 0, 0, 0, true},
             Seek{"a full ring and a full queue", 4096, 0, 4096, true},
             Seek{"part of the ring played", 2048, 1500, 960, true},
             Seek{"all of it still queued", 0, 0, 1440, true},
             Seek{"all of it in the hardware", 2048, 100, 0, true},
             Seek{"4 ms queued", 2048, 0, 192, true},
             Seek{"uncalibrated chain", 2048, 0, 960, false},
             Seek{"uncalibrated chain, part of the ring played", 2048, 1500, 960, false},
         })
        CHECK(seek_error(seek) < kMaxErrorUs, seek.name);
    CHECK(seek_after_a_loss_error() < kMaxErrorUs, "a seek after a loss");
    CHECK(seek_with_a_late_cancel_error() < kMaxErrorUs, "a seek the engine answers late");
    for (const bool full : {false, true})
        for (const int stall_ms : {0, 40, 120}) test_seek_with_data_in_flight(full, stall_ms);
    test_a_settled_generation_reports_no_more();
    for (const bool by_seek : {true, false}) test_broken_accounts_restart_the_generation(by_seek);
    for (const uint32_t queued : {0u, 2 * kBlock})
        test_broken_accounts_leave_the_successor_its_audio(queued);
    test_a_seek_revives_a_spent_budget();
    test_a_seek_waits_for_the_opening_generation();
    test_a_start_within_a_stream_keeps_its_audio();
    for (const auto reason : {::sendspin::SendspinStreamEndReason::NATURAL,
                              ::sendspin::SendspinStreamEndReason::DISCONNECTED})
        test_a_stream_end_clears_the_count(reason);
    for (int ms : {0, 4, 10, 85, 128})
        CHECK(rearm_with_discarded_ms(ms) < kMaxErrorUs,
              "frames lost in a re-arm are booked out");
    if (g_failures != 0) return 1;
    std::puts("test_sendspin_discarded_audio: all checks passed");
    return 0;
}
