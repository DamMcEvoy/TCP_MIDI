#ifndef RECEIVE_SCHEDULER_H
#define RECEIVE_SCHEDULER_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_map>
#include <vector>

#include <libremidi/libremidi.hpp>

#include "clockState.h"
#include "timeSync.h"
#include "TimedMidiEvent.h"

struct ScheduledMidiMessage {
    uint32_t sequence = 0;
    uint64_t serverTimestampNs = 0;
    std::chrono::steady_clock::time_point arrivalLocalTime{};
    std::chrono::steady_clock::time_point playAt{};
    int64_t estimatedWaitNs = 0;
    libremidi::midi_bytes midiMessage;
    bool runningAtEnqueue = false;
    bool hasSongPositionAtEnqueue = false;
    uint64_t pulseCountAtEnqueue = 0;
    int songPositionAtEnqueue = -1;
    // Diagnostic metadata: does not affect ordering or scheduling.
    bool hasSourceTiming = false;
    uint32_t sourceSsrc = 0;
    uint16_t sourceSequence = 0;
    uint32_t sourceTimestampTicks = 0;
};

struct ScheduledMidiCompare {
    bool operator()(const ScheduledMidiMessage& a,
                    const ScheduledMidiMessage& b) const {
        if (a.playAt != b.playAt) {
            return a.playAt > b.playAt;
        }

        return a.sequence > b.sequence;
    }
};

class ReceiveScheduler {
public:
    using OutputCallback =
        std::function<void(const ScheduledMidiMessage&)>;

    ReceiveScheduler(
    TimeSync& timeSync,
    ClockState& clockState,
    std::chrono::nanoseconds outputLead);
    ~ReceiveScheduler();

    void setOutputCallback(OutputCallback callback);
    void start();
    void stop();
    void reset();
    void enqueue(const TimedMidiEvent& event);
    std::size_t queueDepth() const;

private:
        struct SourceTimingState {
        bool anchored = false;
        uint32_t lastTimestampTicks = 0;
        uint64_t elapsedSourceTicks = 0;
        uint64_t anchorServerTimestampNs = 0;
        uint64_t lastServerTimestampNs = 0;

        bool deadlineValid = false;
        uint64_t lastDeadlineServerTimestampNs = 0;
        std::chrono::steady_clock::time_point lastDeadline{};
    };

    bool shouldFlushForTransportJump(
        const ClockState::Snapshot& snap) const;

    bool shouldReleaseEvent(
        const ScheduledMidiMessage& msg,
        const ClockState::Snapshot& snap) const;

    void flushQueuedEventsLocked(const char* reason);
    uint64_t mapSourceTimeToServerNsLocked(const TimedMidiEvent& event);
    void workerLoop();

    TimeSync& timeSync_;
    ClockState& clockState_;
    const std::chrono::nanoseconds outputLead_;

    OutputCallback outputCallback_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;

    // Per-source timing state; protected by mutex_.
    std::unordered_map<uint32_t, SourceTimingState> sourceTiming_;

    std::priority_queue<
        ScheduledMidiMessage,
        std::vector<ScheduledMidiMessage>,
        ScheduledMidiCompare
    > queue_;

    std::atomic<bool> running_;
    std::thread workerThread_;

    bool lastRunningState_ = false;
    bool haveLastSongPosition_ = false;
    int lastSongPosition_ = -1;
};

#endif // RECEIVE_SCHEDULER_H