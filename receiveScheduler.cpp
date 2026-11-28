#include "receiveScheduler.h"
#include "ClientLog.h"
#include <chrono>
#include <cstdint>
#include <iostream>
#include <utility>
#include <algorithm>
#include <cmath>

namespace {
constexpr int64_t kDefaultJitterBufferNs = 80'000'000; // 80 ms
}

ReceiveScheduler::ReceiveScheduler(
    TimeSync& timeSync,
    ClockState& clockState,
    std::chrono::nanoseconds outputLead)
    : timeSync_(timeSync),
      clockState_(clockState),
      outputLead_(outputLead),
      outputCallback_(nullptr),
      running_(false) {}

ReceiveScheduler::~ReceiveScheduler() {
    stop();
}

void ReceiveScheduler::setOutputCallback(OutputCallback callback) {
    std::lock_guard lock(mutex_);
    outputCallback_ = std::move(callback);
}

void ReceiveScheduler::start() {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true)) {
        return;
    }

    workerThread_ = std::thread(&ReceiveScheduler::workerLoop, this);
}

void ReceiveScheduler::stop() {
    bool expected = true;
    if (!running_.compare_exchange_strong(expected, false)) {
        return;
    }

    cv_.notify_all();

    if (workerThread_.joinable()) {
        workerThread_.join();
    }
}

void ReceiveScheduler::reset() {
    std::lock_guard lock(mutex_);
    flushQueuedEventsLocked("reset");
    sourceTiming_.clear();
    timeSync_.reset();
    lastRunningState_ = false;
    haveLastSongPosition_ = false;
    lastSongPosition_ = 0;
    cv_.notify_all();
}

bool ReceiveScheduler::shouldFlushForTransportJump(const ClockState::Snapshot& snap) const {
    if (snap.running != lastRunningState_) {
        return true;
    }

    if (snap.hasSongPosition) {
        if (!haveLastSongPosition_) {
            return true;
        }
        if (snap.songPositionBeats != lastSongPosition_) {
            return true;
        }
    }

    return false;
}

bool ReceiveScheduler::shouldReleaseEvent(const ScheduledMidiMessage& msg,
                                          const ClockState::Snapshot& snap) const {
    if (snap.hasSongPosition && msg.hasSongPositionAtEnqueue) {
        if (snap.songPositionBeats != msg.songPositionAtEnqueue &&
            snap.pulseCount < msg.pulseCountAtEnqueue) {
            return false;
        }
    }
    return true;
}

void ReceiveScheduler::flushQueuedEventsLocked(const char* reason) {
    if (!queue_.empty()) {
        std::cerr << "[ReceiveScheduler] Flushing queue. reason=" << reason
                  << " flushed=" << queue_.size() << std::endl;
    }

    while (!queue_.empty()) {
        queue_.pop();
    }
}

uint64_t ReceiveScheduler::mapSourceTimeToServerNsLocked(
    const TimedMidiEvent& event) {
    if (!event.hasSourceTiming) {
        return event.serverTimestampNs;
    }

    // RTP_CLOCK_RATE is 1,000,000 ticks per second: 1 tick = 1000 ns.
    constexpr uint64_t kNsPerSourceTick = 1000;

    SourceTimingState& state = sourceTiming_[event.sourceSsrc];

    if (!state.anchored) {
        state.anchored = true;
        state.lastTimestampTicks = event.sourceTimestampTicks;
        state.elapsedSourceTicks = 0;
        state.anchorServerTimestampNs = event.serverTimestampNs;
        state.lastServerTimestampNs = event.serverTimestampNs;
        return event.serverTimestampNs;
    }

    // Unsigned subtraction handles 32-bit wrap; the signed cast detects backward steps.
    constexpr int64_t kTickWrap = 4'294'967'296LL;

    const uint32_t rawDeltaTicks =
        event.sourceTimestampTicks - state.lastTimestampTicks;

    const int64_t serverDeltaTicks =
        (static_cast<int64_t>(event.serverTimestampNs) -
         static_cast<int64_t>(state.lastServerTimestampNs)) / 1000;

    const int64_t wraps = std::llround(
        (static_cast<double>(serverDeltaTicks) -
         static_cast<double>(rawDeltaTicks)) /
        static_cast<double>(kTickWrap));

    const int64_t deltaTicks =
        static_cast<int64_t>(rawDeltaTicks) + wraps * kTickWrap;

    if (deltaTicks < 0) {
        std::cerr << "[ReceiveScheduler] Source timestamp moved backward. Re-anchoring ssrc="
                  << event.sourceSsrc << std::endl;
        state.lastTimestampTicks = event.sourceTimestampTicks;
        state.lastServerTimestampNs = event.serverTimestampNs;
        state.elapsedSourceTicks = 0;
        state.anchorServerTimestampNs = event.serverTimestampNs;
        state.deadlineValid = false;
        return event.serverTimestampNs;
    }

    state.lastTimestampTicks = event.sourceTimestampTicks;
    state.lastServerTimestampNs = event.serverTimestampNs;
    state.elapsedSourceTicks += static_cast<uint64_t>(deltaTicks);

    return state.anchorServerTimestampNs +
           state.elapsedSourceTicks * kNsPerSourceTick;
}

void ReceiveScheduler::enqueue(const TimedMidiEvent& event) {
    if (event.hasJrClock) {
        if (event.midiMessage.empty() && ClientLog::enabled(ClientLog::Tag::Verbose))  {
            std::cerr << "[ReceiveScheduler] Received JR timing event with no MIDI payload." << std::endl;
        }
        return;
    }

    if (event.midiMessage.empty()) {
        return;
    }

    const auto snap = clockState_.snapshot();
    uint64_t schedulingTimestampNs = event.serverTimestampNs;

    {

        std::lock_guard<std::mutex> lock(mutex_);

        if (shouldFlushForTransportJump(snap)) {
            if (!snap.running) {
                flushQueuedEventsLocked("transport-stop");
            } else if (snap.hasSongPosition && haveLastSongPosition_ && snap.songPositionBeats != lastSongPosition_) {
                flushQueuedEventsLocked("song-position-change");
            }
        }

        lastRunningState_ = snap.running;
        if (snap.hasSongPosition) {
            haveLastSongPosition_ = true;
            lastSongPosition_ = snap.songPositionBeats;
        }

        schedulingTimestampNs = mapSourceTimeToServerNsLocked(event);
    }

    constexpr auto kMaxFreshJrAge =
    std::chrono::milliseconds(250);

    const bool jrAvailable = timeSync_.hasJrClock();

    const bool jrFresh =
        jrAvailable &&
        timeSync_.hasFreshJrClock(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                kMaxFreshJrAge));

    const auto jrAge = timeSync_.jrSampleAge();

    const char* schedulingModeText =
        !jrAvailable ? "initial-anchor"
                     : (jrFresh ? "jr-tracking" : "jr-holdover");

    const auto candidatePlayAt =
        timeSync_.computeServerDeadline(
            schedulingTimestampNs,
            std::chrono::nanoseconds(kDefaultJitterBufferNs));

    auto playAt = candidatePlayAt;

    int64_t mappingCorrectionNs = 0;
    int64_t mappingResidualNs = 0;

    if (event.hasSourceTiming) {
        std::lock_guard<std::mutex> lock(mutex_);

        auto& state = sourceTiming_[event.sourceSsrc];

        if (state.deadlineValid &&
            schedulingTimestampNs >=
                state.lastDeadlineServerTimestampNs) {

            const uint64_t sourceDeltaNs =
                schedulingTimestampNs -
                state.lastDeadlineServerTimestampNs;

            const auto predictedPlayAt =
                state.lastDeadline +
                std::chrono::nanoseconds(
                    static_cast<int64_t>(sourceDeltaNs));

            const int64_t requestedCorrectionNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    candidatePlayAt - predictedPlayAt).count();

            // Experimental mapping-slew limit: 0.1% of source elapsed time.
            // This is not a measured or transmitted clock-drift value.
            const int64_t maxCorrectionNs =
                static_cast<int64_t>(sourceDeltaNs / 1000);

            mappingCorrectionNs =
                std::clamp(
                    requestedCorrectionNs,
                    -maxCorrectionNs,
                    maxCorrectionNs);

            playAt =
                predictedPlayAt +
                std::chrono::nanoseconds(mappingCorrectionNs);

            mappingResidualNs =
                requestedCorrectionNs - mappingCorrectionNs;
        }

        state.deadlineValid = true;
        state.lastDeadlineServerTimestampNs = schedulingTimestampNs;
        state.lastDeadline = playAt;
    }

    const auto estimatedWaitNs = 
        std::chrono::duration_cast<std::chrono::nanoseconds>(playAt - event.arrivalLocalTime).count();

    const bool isSingleF8 =
        event.midiMessage.size() == 1 &&
        event.midiMessage[0] == 0xF8;

    if (isSingleF8 &&
        ClientLog::enabled(ClientLog::Tag::Schedule)) {
        const auto arrivalNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                event.arrivalLocalTime.time_since_epoch()).count();

        const auto playAtNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                playAt.time_since_epoch()).count();

        std::cerr
            << "[SCHED F8]"
            << " hasSourceTiming=" << event.hasSourceTiming
            << " ssrc=" << event.sourceSsrc
            << " rtpSeq=" << event.sourceSequence
            << " rtpTs=" << event.sourceTimestampTicks
            << " outerSeq=" << event.sequence
            << " outerServerNs=" << event.serverTimestampNs
            << " mappedServerNs=" << schedulingTimestampNs
            << " arrivalLocalNs=" << arrivalNs
            << " mode=" << schedulingModeText
            << " jrAgeNs=" << jrAge.count()
            << " mappingCorrectionNs=" << mappingCorrectionNs
            << " mappingResidualNs=" << mappingResidualNs
            << " playAtLocalNs=" << playAtNs
            << " arrivalToDeadlineNs=" << estimatedWaitNs
            << '\n';
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push(ScheduledMidiMessage{
            event.sequence,
            event.serverTimestampNs,
            event.arrivalLocalTime,
            playAt,
            estimatedWaitNs,
            event.midiMessage,
            snap.running,
            snap.hasSongPosition,
            snap.pulseCount,
            snap.songPositionBeats,

            // Preserve inner RTP identity for matching SCHED and OUT traces.
            event.hasSourceTiming,
            event.sourceSsrc,
            event.sourceSequence,
            event.sourceTimestampTicks
        });
        
        if (ClientLog::enabled(ClientLog::Tag::Verbose)) {
            std::cerr << "[ReceiveScheduler] Enqueued seq=" << event.sequence
                      << " schedulingMode=" << schedulingModeText
                      << " mappingCorrectionNs=" << mappingCorrectionNs
                      << " mappingResidualNs=" << mappingResidualNs
                      << " estimatedWaitNs=" << estimatedWaitNs
                      << " jrSampleAgeNs=" << jrAge.count()
                      << " transportRunning=" << (snap.running ? "yes" : "no")
                      << " pulseCount=" << snap.pulseCount
                      << " queueDepth=" << queue_.size() 
                      << std::endl;
        }
    }

    cv_.notify_one();
}

std::size_t ReceiveScheduler::queueDepth() const {
    std::lock_guard lock(mutex_);
    return queue_.size();
}

void ReceiveScheduler::workerLoop() {
    while (running_.load()) {
        std::unique_lock lock(mutex_);

        cv_.wait(lock, [this] {
            return !running_.load() || !queue_.empty();
        });

        while (running_.load() && !queue_.empty()) {
            const auto next = queue_.top();

            const auto dispatchAt =
                next.playAt - outputLead_;

            const auto now =
                std::chrono::steady_clock::now();

            if (now < dispatchAt) {
                cv_.wait_until(
                    lock,
                    dispatchAt,
                    [this, &next] {
                        if (!running_.load() || queue_.empty()) {
                            return true;
                        }

                        const auto& top = queue_.top();

                        if (top.playAt != next.playAt) {
                            return top.playAt < next.playAt;
                        }

                        return top.sequence < next.sequence;
                    });

                continue;
            }

            queue_.pop();

            auto callback = outputCallback_;
            const auto snap = clockState_.snapshot();

            if (!shouldReleaseEvent(next, snap)) {
                std::cerr
                    << "[ReceiveScheduler] Dropping seq="
                    << next.sequence
                    << " at release. transportRunning="
                    << (snap.running ? "yes" : "no")
                    << " pulseCount=" << snap.pulseCount
                    << " remainingQueueDepth=" << queue_.size()
                    << std::endl;

                continue;
            }

            if (ClientLog::enabled(ClientLog::Tag::Verbose)) {
                std::cerr
                    << "[ReceiveScheduler] Releasing seq="
                    << next.sequence
                    << " remainingQueueDepth=" << queue_.size()
                    << " pulseCount=" << snap.pulseCount
                    << std::endl;
            }

            lock.unlock();

            if (callback) {
                callback(next);
            } else {
                std::cerr
                    << "[ReceiveScheduler] No output callback registered."
                    << std::endl;
            }

            lock.lock();
        }
    }
}
