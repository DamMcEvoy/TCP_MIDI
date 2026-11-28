#ifndef TIMESYNC_H
#define TIMESYNC_H

#include <chrono>
#include <cstdint>
#include <mutex>
#include <deque>
#include <cstddef>

class TimeSync {
public:

    enum class SchedulingMode {
        None,
        Anchor,
        FreshJr
    };

    struct Snapshot {
        bool anchorValid = false;
        uint64_t firstServerTimestampNs = 0;
        bool jrClockValid = false;
        uint64_t jrServerClockNs = 0;
        int32_t jrFreqPpm = 0;
        std::chrono::steady_clock::time_point jrLocalArrival{};
        std::chrono::milliseconds initialJitterBuffer{80};
    };

    TimeSync();

    void reset();
    bool anchored() const;
    bool hasJrClock() const;
    bool hasFreshJrClock(std::chrono::nanoseconds maxAge) const;
    Snapshot snapshot() const;
    static constexpr std::size_t kJrOffsetWindowSamples = 16;
    std::size_t jrWindowSamples() const;
    std::chrono::nanoseconds jrSampleAge() const;
    SchedulingMode schedulingMode(std::chrono::nanoseconds maxFreshJrAge) const;

    void updateJrClock(uint64_t serverClockNs, int32_t freqPpm);
    uint64_t extrapolate_ns() const;
    std::chrono::steady_clock::time_point extrapolate_ns(int64_t offsetNs) const;
    std::chrono::steady_clock::time_point computePlayTime(uint64_t serverTimestampNs);
    std::chrono::steady_clock::time_point computeServerDeadline(
        uint64_t serverTimestampNs,
        std::chrono::nanoseconds buffer);

private:
    mutable std::mutex mutex_;

    bool anchorValid_;
    uint64_t firstServerTimestampNs_;
    std::chrono::steady_clock::time_point anchorLocalPlayTime_;
    std::chrono::milliseconds initialJitterBuffer_;

    bool jrClockValid_;
    uint64_t jrServerClockNs_;
    int32_t jrFreqPpm_;
    std::chrono::steady_clock::time_point jrLocalArrival_;

    // Local deadline correction for transition from fallback to server clock.
    long double clockTransitionCorrectionNs_ = 0.0L;

    bool jrFilterInitialized_;
    long double filteredJrServerClockNs_;
    std::chrono::steady_clock::time_point filteredJrLocalArrival_;
    std::deque<int64_t> jrOffsetWindowNs_;
};

#endif // TIMESYNC_H
