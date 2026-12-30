/*
 * LE_AUDIO_SINK/1 companion bridge — pinned Sendspin SDK binding.
 *
 * SdkPlayerListener implements the SDK's PlayerRoleListener and forwards each
 * callback into an EngineSinkSession. It is the thin, testable layer named by
 * the landed UI AGENTS.md C++20 companion exception:
 *
 *   on_audio_output (SDK sync thread) -> session.write()  (acked BYTES)
 *   on_stream_start / on_stream_end   -> session.start_stream() / session control
 *   main-loop feedback pump           -> session.poll() -> role->notify_audio_played()
 *
 * Threading mirrors the SDK contract exactly: on_audio_output() and on_stream_boundary()
 * run on the sync task's background thread; the start/end callbacks and the
 * feedback pump run on the main loop. EngineSinkSession serializes the two with a bounded per-op
 * timeout, so the main loop is never blocked for more than one short op.
 *
 * notify_audio_played() contract (derived from the pinned source + protocol):
 *
 *   The SDK's sync task (sync_task.cpp process_playback_progress()) does
 *
 *       new_audio_client_playtime = finish_timestamp + frames_to_us(buffered_frames)
 *
 *   where buffered_frames is (frames this sink ACCEPTED - frames it reported
 *   PLAYED). So the timestamp passed for a reported played count must be the
 *   finish time of exactly those played frames, or the SDK double-counts the
 *   still-buffered audio ("double finish-delay").
 *
 *   The engine's PROGRESS reply publishes:
 *     * played_frames     — hardware-played source cursor (what we report);
 *     * submitted_frames  — cumulative frames handed to the hardware timeline;
 *     * finish_us         — estimated finish of the last SUBMITTED source frame.
 *
 *   finish_us is the end of the whole submitted tail, NOT of the played cursor.
 *   The played cursor's own finish is therefore
 *
 *       played_finish_us = finish_us - frames_to_us(submitted_frames - played_frames)
 *
 *   (the still-in-flight hardware frames). Reporting the played delta against
 *   this timestamp makes the SDK's own arithmetic land on the true buffer
 *   endpoint (finish_us + frames_to_us(queued)), and reports nothing the engine
 *   has not actually played — no enqueue-as-playback, no fabricated DAC time.
 *
 *   The report is emitted exactly once per played-cursor advance, including the
 *   final natural tail: the engine keeps publishing progress for a FINISHed
 *   generation, so the last frames played are reported as the cursor reaches the
 *   exact tail.
 *
 *   A generation that is over accounts for every frame it accepted: played ones
 *   are reported, those already in the hardware are reported with the time they
 *   will finish, and the rest, which the engine discarded, are given back as
 *   dropped. A frame left out keeps the rest of the stream late by its length.
 *
 *   All of the above is engine time (CLOCK_MONOTONIC). The SDK takes its own
 *   clock, so the finish time is converted last, with a clock pair read for
 *   this report (clock_conversion.h).
 *
 *   When the engine has never published a finish forecast (an unmeasured
 *   speaker chain keeps its timing uncalibrated), the played prefix is still
 *   reported, stamped with the local sample time: an approximation that misses
 *   the chain's unmeasured output delay. Suppressing the report instead
 *   deadlocks the SDK (initial_decode only clears on a nonzero played count),
 *   so such a chain stays silent. Once the engine has forecast a finish, the
 *   chain is calibrated and a later gap in the horizon, or a timing ERROR
 *   (xrun, reconcile), stays fail closed: nothing is reported until a valid
 *   horizon returns.
 *
 * This header has the SDK dependency and is compiled only by the companion's
 * own opt-in target, never by the C99 daemon or the dependency-free suite.
 */

#ifndef LIBREECHO_SENDPIN_SDK_PLAYER_LISTENER_H
#define LIBREECHO_SENDPIN_SDK_PLAYER_LISTENER_H

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <sendspin/client.h>
#include <sendspin/player_role.h>

#include "clock_conversion.h"
#include "engine_sink_session.h"
#include "pcm_mute.h"
#include "volume_bridge.h"

namespace libreecho {
namespace sendspin {

// CLOCK_MONOTONIC microseconds, the domain of the engine's finish_us.
inline int64_t engine_now_us() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
}

// Reads the engine's clock and the SDK's as close together as they come.
inline ClockPair read_clock_pair() {
    ClockPair pair{};
    pair.mono_before_us = engine_now_us();
    pair.sdk_us = ::sendspin::SendspinClient::now_us();
    pair.mono_after_us = engine_now_us();
    return pair;
}

class SdkPlayerListener : public ::sendspin::PlayerRoleListener {
public:
    SdkPlayerListener(EngineSinkSession& session, ::sendspin::PlayerRole* role)
        : session_(session), role_(role) {}

    void set_role(::sendspin::PlayerRole* role) { std::lock_guard<std::recursive_mutex> guard(mu_); role_ = role; }

    // Main loop only, like every VolumeBridge call; set before client start.
    void set_volume_bridge(VolumeBridge* bridge) { volume_ = bridge; }

    // Tests only: where the clock pairs of a report come from.
    void set_clock_sampler(std::function<ClockPair()> sampler) {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        sample_clocks_ = std::move(sampler);
    }

    // --- SDK sync thread ---------------------------------------------------

    // Returns the engine-acknowledged BYTES (whole frames, <= length). Bytes
    // merely queued to the kernel, or never credited before the deadline, are
    // never counted; the SDK re-issues the unaccepted tail.
    size_t on_audio_output(std::span<const uint8_t> pcm,
                           const ::sendspin::AudioFormat& format,
                           uint32_t timeout_ms) override {
        bool full = false;
        const size_t length = pcm.size();
        const size_t accepted = write_locked(pcm, format, timeout_ms, &full);
        // A full engine queue frees a period at a time. Wait a little before
        // the SDK offers again (outside the lock, so feedback keeps flowing):
        // offering at once only floods the engine with refusals.
        if (full && accepted < length && timeout_ms > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(
                std::min<uint32_t>(timeout_ms, kFullBackoffMs)));
        return accepted;
    }

    static constexpr uint32_t kFullBackoffMs = 4;

    // The one format the engine sink takes, and the only one sendspind offers.
    static constexpr ::sendspin::AudioFormat kEngineFormat{
        .sample_rate = LE_AUDIO_SINK_OUTPUT_RATE,
        .channels = LE_AUDIO_SINK_OUTPUT_CHANNELS,
        .bits_per_sample = 16};

    // --- SDK main loop -----------------------------------------------------

    // One diagnostic line per start outcome (#392): no line at all means the
    // server never sent a stream start; a line means the engine answered.
    void log_start_result(const char* what, uint64_t n, SinkResult r) const {
        char engine[96];
        if (r == SinkResult::Ok)
            std::snprintf(engine, sizeof engine, "ok");
        else if (r == SinkResult::Timeout)
            std::snprintf(engine, sizeof engine, "timeout (open still in flight)");
        else
            std::snprintf(engine, sizeof engine, "failed: result %d error %u",
                          static_cast<int>(r), static_cast<unsigned>(session_.last_error()));
        std::fprintf(stderr, "sendspind: %s #%llu -> engine %s generation %u\n", what,
                     static_cast<unsigned long long>(n), engine,
                     static_cast<unsigned>(session_.generation()));
    }

    void on_stream_start() override {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        ++stream_starts_;
        format_refused_ = false;
        if (stream_open_) {
            // An update of the running stream. The SDK goes on counting the
            // audio before it, and the engine's format is the same for every
            // stream, so the generation goes on too.
            std::fprintf(stderr, "sendspind: stream start #%llu updates the running stream\n",
                         static_cast<unsigned long long>(stream_starts_));
            if (!session_.streaming() && !pending_start_) session_.request_rearm("stream update");
            return;
        }
        stream_open_ = true;
        have_boundary_ = false;
        pending_finish_ = false;
        ledger_open_ = false;  // The SDK starts a stream with nothing queued
        // The engine may still be opening its PCM; a timed-out OPEN stays in
        // flight and the feedback loop resumes it (bounded per call).
        const SinkResult started = session_.start_stream();
        log_start_result("stream start", stream_starts_, started);
        if (started == SinkResult::Ok) open_ledger_locked();
        pending_start_ = started == SinkResult::Timeout;
        // Any other failure keeps the SDK stream open with no generation: retry
        // from the feedback pump within the bounded re-arm budget.
        if (started != SinkResult::Ok && !pending_start_) session_.request_rearm("stream start");
    }

    // Requires the downstream SDK patch that adds the end reason. Natural
    // completion must FINISH rather than CANCEL; removal also cancels a tail
    // that has already been FINISHed but has not reached the hardware playhead.
    void on_stream_end(::sendspin::SendspinStreamEndReason reason) override {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        ++stream_ends_;
        stream_open_ = false;
        ledger_open_ = false;
        sdk_queued_frames_ = 0;  // The SDK drops its count with the stream
        pending_start_ = false;
        if (reason == ::sendspin::SendspinStreamEndReason::NATURAL)
            std::fprintf(stderr, "sendspind: stream end #%llu reason natural\n",
                         static_cast<unsigned long long>(stream_ends_));
        else
            std::fprintf(stderr, "sendspind: stream end #%llu reason other(%d)\n",
                         static_cast<unsigned long long>(stream_ends_), static_cast<int>(reason));
        if (reason == ::sendspin::SendspinStreamEndReason::NATURAL) {
            pending_finish_ = session_.stop_stream() != SinkResult::Ok;
        } else {
            pending_finish_ = false;
            session_.cancel_stream();
        }
    }

    // Server mute silences Sendspin audio only (alarms, timers and voice
    // still play), ramping from the next frame the engine accepts.
    void on_mute_changed(bool muted) override {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        mute_.set_muted(muted, session_.accepted_frames());
    }

    // Server volume is the device master volume, set through audiod. Not
    // under mu_: a slow audiod must never stall the sync thread's writes.
    // If audiod refuses, the next local poll reports the real device level.
    void on_volume_changed(uint8_t volume) override {
        if (volume_ != nullptr && !volume_->apply_server_volume(volume)) volume_->forget();
    }

    bool muted() const { std::lock_guard<std::recursive_mutex> guard(mu_); return mute_.muted(); }

    uint32_t on_stream_boundary(uint32_t token) override {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        if (have_boundary_ && token == boundary_token_) return 0;
        have_boundary_ = true;
        boundary_token_ = token;
        // Lost, and the feedback loop has not opened a successor yet or has given
        // up on it: the seek starts a new re-arm budget. An OPEN still in flight
        // becomes the successor by itself.
        if (!session_.streaming()) {
            const uint32_t dropped = close_ledger_locked(session_.accepted_frames());
            if (stream_open_ && !pending_start_) session_.request_rearm("boundary");
            return dropped;
        }
        // CANCEL discards what the engine has queued. What it already handed to
        // the hardware plays on, so it is reported, not returned.
        const uint64_t accepted = session_.accepted_frames();  // CANCEL clears it
        EngineSinkTiming final_progress{};
        const SinkResult cancelled = session_.cancel_stream(&final_progress);
        if (final_progress.epoch != 0) last_timing_ = final_progress;
        const uint32_t dropped = close_ledger_locked(accepted);
        if (cancelled != SinkResult::Ok) {
            // The successor's OPEN fences the generation if the CANCEL did not.
            session_.request_rearm("boundary cancel");
            return dropped;
        }
        const SinkResult started = session_.start_stream();
        if (started == SinkResult::Ok) open_ledger_locked();
        pending_start_ = started == SinkResult::Timeout;
        if (started != SinkResult::Ok && !pending_start_) session_.request_rearm("boundary restart");
        return dropped;
    }

    // Frequency (Hz) the engine reports frames in; the frozen ABI is 48 kHz.
    static constexpr uint32_t kRateHz = LE_AUDIO_SINK_OUTPUT_RATE;

    // frames -> microseconds, checked against 64-bit overflow.
    static bool frames_to_us(uint64_t frames, uint64_t* out_us) {
        if (frames > UINT64_MAX / 1000000u) return false;
        *out_us = frames * 1000000u / kRateHz;
        return true;
    }

    // Derive the finish time of the played cursor from an engine timing sample.
    // Returns false (never a fabricated value) when the sample is invalid, the
    // cursors are inconsistent, or the back-off would underflow.
    static bool derive_played_finish_us(const EngineSinkTiming& timing,
                                        int64_t* out_finish_us) {
        if (!timing.valid || timing.finish_us == 0) return false;
        if (timing.submitted_frames < timing.played_frames) return false;
        const uint64_t in_flight = timing.submitted_frames - timing.played_frames;
        uint64_t in_flight_us = 0;
        if (!frames_to_us(in_flight, &in_flight_us)) return false;
        if (in_flight_us > timing.finish_us || timing.finish_us > INT64_MAX) return false;
        *out_finish_us = static_cast<int64_t>(timing.finish_us - in_flight_us);
        return true;
    }

    // Main-loop feedback pump: report the engine's played-cursor delta with the
    // finish time of exactly those played frames (see the file header).
    // Returns true when a report was made.
    bool pump_feedback() {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        if (role_ == nullptr) return false;
        // The engine dropped the live generation under a still-open SDK stream
        // (for example a PCM error while voice output held the speaker). Open a
        // successor so playback resumes without the server restarting the stream.
        if (session_.rearm_pending()) {
            // Settled first: opening the successor clears the accepted count.
            const uint32_t dropped = close_ledger_locked(session_.accepted_frames());
            if (dropped > 0) role_->notify_audio_dropped(dropped);
            if (session_.rearm_stream() != SinkResult::Ok) return false;
            open_ledger_locked();
        }
        if (pending_start_) {
            const auto result = session_.start_stream();
            if (result == SinkResult::Timeout) return false;
            // Logged once, on the transition out of the in-flight state.
            log_start_result("pending stream start resolved", stream_starts_, result);
            pending_start_ = false;
            if (result != SinkResult::Ok) {
                session_.request_rearm("stream start");
                return false;
            }
            open_ledger_locked();
        }
        if (pending_finish_) {
            const auto result = session_.stop_stream();
            if (result == SinkResult::Ok || result == SinkResult::NotOpen) pending_finish_ = false;
            else return false;
        }
        // Settled, and no successor opened: the engine may still play the old
        // generation, but the SDK has all of it booked.
        if (stream_open_ && !ledger_open_) return false;
        EngineSinkTiming timing{};
        if (session_.poll(&timing) != SinkResult::Ok) return false;
        last_timing_ = timing;
        // A physically played tail may have its CREDIT held for the SDK's
        // identical retry. Report only the known acknowledged source prefix;
        // derive that prefix's finish time from the same engine endpoint.
        timing.played_frames = std::min(timing.played_frames, session_.accepted_frames());
        if (timing.played_frames < reported_frames_) return false;
        const uint64_t delta = timing.played_frames - reported_frames_;
        if (delta == 0) return false;
        const ClockPair clocks = narrowest_clock_pair(sample_clocks_);
        int64_t finish_us = 0;
        if (timing.valid && timing.finish_us != 0) {
            horizon_seen_ = true;
            if (!derive_played_finish_us(timing, &finish_us)) return false;
        } else {
            // A calibrated engine (it has forecast before) or an explicit
            // timing ERROR: the gap is transient, so never fabricate a finish.
            if (timing.error || horizon_seen_) return false;
            // The engine reports TIMING_INVALID while its speaker chain's output
            // latency is unmeasured. Refusing the report too would deadlock the
            // SDK: initial_decode only clears on a nonzero played count, so it
            // would send priming silence forever and no announcement would open
            // the sink. Report the played prefix with the sample time as its
            // finish, the closest estimate available without a forecast.
            finish_us = clocks.mono_after_us;
        }
        // Judged on the engine's clock: the SDK's may fall behind it, which says
        // nothing about the audio.
        if (finish_us < last_report_engine_us_) return false;
        const uint64_t chunk =
            std::min<uint64_t>(delta, static_cast<uint64_t>(UINT32_MAX));
        report_locked(static_cast<uint32_t>(chunk), finish_us, clocks);
        return true;
    }

    // Explicit natural end (companion control path; not the ambiguous callback).
    SinkResult stop_stream(bool* completed_out = nullptr) {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        return session_.stop_stream(completed_out);
    }

    uint64_t reported_frames() const { std::lock_guard<std::recursive_mutex> guard(mu_); return reported_frames_; }
    uint64_t stream_starts() const { std::lock_guard<std::recursive_mutex> guard(mu_); return stream_starts_; }
    uint64_t stream_ends() const { std::lock_guard<std::recursive_mutex> guard(mu_); return stream_ends_; }
    // Observability for tests (and truthful status): the pair last handed to
    // notify_audio_played(), the timestamp on the SDK's clock.
    uint32_t last_report_frames() const { std::lock_guard<std::recursive_mutex> guard(mu_); return last_report_frames_; }
    int64_t last_report_timestamp_us() const { std::lock_guard<std::recursive_mutex> guard(mu_); return last_report_timestamp_us_; }
    uint64_t report_count() const { std::lock_guard<std::recursive_mutex> guard(mu_); return report_count_; }
    // A stream is open on the engine sink (between stream start and its end).
    bool streaming() const { std::lock_guard<std::recursive_mutex> guard(mu_); return session_.streaming(); }

private:
    size_t write_locked(std::span<const uint8_t> pcm, const ::sendspin::AudioFormat& format,
                        uint32_t timeout_ms, bool* full) {
        std::lock_guard<std::recursive_mutex> guard(mu_);
        if (!session_.streaming()) return 0;
        if (format != kEngineFormat) {
            if (!format_refused_)
                std::fprintf(stderr,
                             "sendspind: refusing audio in %u Hz, %u channels, %u bits; "
                             "the engine takes 48000 Hz, 2 channels, 16 bits\n",
                             static_cast<unsigned>(format.sample_rate),
                             static_cast<unsigned>(format.channels),
                             static_cast<unsigned>(format.bits_per_sample));
            format_refused_ = true;
            return 0;
        }
        size_t accepted;
        // Source-only mute, applied to a copy: the SDK re-presents frames the
        // engine did not accept, so the input must stay unscaled.
        const size_t frames = pcm.size() / LE_AUDIO_SINK_BYTES_PER_FRAME;
        if (frames != 0 && (mute_.muted() || mute_.gain_at(session_.accepted_frames()) !=
                                                 PcmMute::kUnity)) {
            scratch_.resize(frames * LE_AUDIO_SINK_OUTPUT_CHANNELS);
            std::memcpy(scratch_.data(), pcm.data(), frames * LE_AUDIO_SINK_BYTES_PER_FRAME);
            mute_.apply(scratch_.data(), scratch_.data(), frames,
                        LE_AUDIO_SINK_OUTPUT_CHANNELS, session_.accepted_frames());
            accepted = session_.write(reinterpret_cast<uint8_t*>(scratch_.data()),
                                      frames * LE_AUDIO_SINK_BYTES_PER_FRAME, timeout_ms);
        } else {
            accepted = session_.write(pcm.data(), pcm.size(), timeout_ms);
        }
        *full = session_.last_write_full();
        sdk_queued_frames_ += accepted / LE_AUDIO_SINK_BYTES_PER_FRAME;
        return accepted;
    }

    // Hands the SDK `frames` as played, the last of them finishing at
    // `finish_us` on the engine's clock.
    void report_locked(uint32_t frames, int64_t finish_us, const ClockPair& clocks) {
        const int64_t sdk_finish_us = engine_to_sdk_us(finish_us, clocks);
        role_->notify_audio_played(frames, sdk_finish_us);
        reported_frames_ += frames;
        leave_sdk_queue_locked(frames);
        last_report_engine_us_ = finish_us;
        last_report_timestamp_us_ = sdk_finish_us;
        last_report_frames_ = frames;
        ++report_count_;
    }

    // Takes `frames`, played or dropped, off the SDK's count, which stops at zero
    // too. Returns how many it held.
    uint32_t leave_sdk_queue_locked(uint64_t frames) {
        const uint64_t held = std::min<uint64_t>({frames, sdk_queued_frames_, UINT32_MAX});
        sdk_queued_frames_ -= held;
        return static_cast<uint32_t>(held);
    }

    // Settles the generation that just ended, of which the engine accepted
    // `accepted` frames: those handed to the hardware and not reported yet play
    // on and are reported ahead of time, with the finish time of the last.
    // Returns the rest, which never plays. Once per generation.
    //
    // Accounts that do not add up leave open what of it still plays. All the SDK
    // counts as queued is then given back, and a new generation starts from zero.
    // By number, because the SDK may read it after writing into the successor.
    uint32_t close_ledger_locked(uint64_t accepted) {
        if (!ledger_open_ || role_ == nullptr) return 0;
        ledger_open_ = false;
        if (accepted < reported_frames_ || accepted - reported_frames_ > UINT32_MAX) {
            std::fprintf(stderr,
                         "sendspind: ERROR generation %u accepted %llu frames but %llu were "
                         "reported as played; the SDK's count starts over\n",
                         static_cast<unsigned>(session_.generation()),
                         static_cast<unsigned long long>(accepted),
                         static_cast<unsigned long long>(reported_frames_));
            session_.request_rearm("frame accounts do not add up");
            return leave_sdk_queue_locked(sdk_queued_frames_);
        }
        const uint64_t in_hardware = std::max(last_timing_.submitted_frames, reported_frames_);
        const uint64_t played = std::min(in_hardware, accepted);
        if (in_hardware > reported_frames_) {
            const ClockPair clocks = narrowest_clock_pair(sample_clocks_);
            report_locked(static_cast<uint32_t>(played - reported_frames_),
                          hardware_end_us_locked(in_hardware, clocks.mono_after_us), clocks);
        }
        // What the engine accepted decides, not the count kept for accounts that do not add up.
        const uint64_t dropped = accepted - played;
        leave_sdk_queue_locked(dropped);
        return static_cast<uint32_t>(dropped);
    }

    // When the last frame handed to the hardware finishes, on the engine's
    // clock. Without a forecast it is counted on from the last report, or from
    // now when there was none.
    int64_t hardware_end_us_locked(uint64_t in_hardware, int64_t now_us) const {
        if (last_timing_.valid && last_timing_.finish_us != 0 &&
            last_timing_.finish_us <= static_cast<uint64_t>(INT64_MAX))
            return std::max(static_cast<int64_t>(last_timing_.finish_us), last_report_engine_us_);
        const bool reported = report_count_ != 0;
        const uint64_t left =
            in_hardware - (reported ? reported_frames_ : last_timing_.played_frames);
        return (reported ? last_report_engine_us_ : now_us) +
               static_cast<int64_t>(left * 1000000u / kRateHz);
    }

    // Starts the accounts of a generation just opened.
    void open_ledger_locked() {
        ledger_open_ = true;
        last_timing_ = EngineSinkTiming{};
        mute_.reset_stream();
        reported_frames_ = 0;
        last_report_engine_us_ = 0;
        last_report_timestamp_us_ = 0;
        last_report_frames_ = 0;
        report_count_ = 0;
    }
    mutable std::recursive_mutex mu_;
    bool pending_finish_ = false;
    bool pending_start_ = false;
    bool stream_open_ = false;  // Between a stream's start and its end
    bool have_boundary_ = false;
    uint32_t boundary_token_ = 0;
    EngineSinkSession& session_;
    ::sendspin::PlayerRole* role_ = nullptr;
    // The live generation's accounts. Open from a successful OPEN until every
    // frame the generation accepted is reported or given back as dropped.
    bool ledger_open_ = false;
    EngineSinkTiming last_timing_{};  // Newest progress of it, epoch 0 before the first
    uint64_t reported_frames_ = 0;
    // What the SDK counts as queued, across generations, once it has read every
    // report and drop: taken from it, and neither played nor dropped.
    uint64_t sdk_queued_frames_ = 0;
    uint32_t last_report_frames_ = 0;
    int64_t last_report_engine_us_ = 0;     // Engine clock
    int64_t last_report_timestamp_us_ = 0;  // SDK clock
    uint64_t report_count_ = 0;
    // The engine has published a finish forecast on this session, so its
    // chain is calibrated. Deliberately not reset per stream: calibration is
    // a property of the speaker chain, not of one stream.
    bool horizon_seen_ = false;
    uint64_t stream_starts_ = 0;
    uint64_t stream_ends_ = 0;
    std::function<ClockPair()> sample_clocks_ = read_clock_pair;
    bool format_refused_ = false;  // Logged once per stream
    PcmMute mute_;
    std::vector<int16_t> scratch_;
    VolumeBridge* volume_ = nullptr;
};

}  // namespace sendspin
}  // namespace libreecho

#endif  // LIBREECHO_SENDPIN_SDK_PLAYER_LISTENER_H
