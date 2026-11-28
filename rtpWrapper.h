#ifndef RTP_WRAPPER_H
#define RTP_WRAPPER_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace RtpWrapper {

inline constexpr std::uint8_t RTP_VERSION = 2;
inline constexpr std::uint8_t RTP_PAYLOAD_TYPE = 96;
inline constexpr std::size_t RTP_HEADER_SIZE = 12;

// Application-defined timestamp clock: one tick per microsecond.
inline constexpr std::uint32_t RTP_CLOCK_RATE = 1'000'000;

class Wrapper final {
public:
    using Clock = std::chrono::steady_clock;
    using CaptureTime = Clock::time_point;
    using Packet = std::vector<unsigned char>;

    // Creates a source with random SSRC and initial sequence/timestamp.
    Wrapper();

    // Explicit values support controlled experiments and tests.
    explicit Wrapper(
        std::uint32_t ssrc,
        std::uint16_t initialSequence = 0,
        std::uint32_t initialTimestamp = 0);

    // A wrapper represents one source stream; do not duplicate its state.
    Wrapper(const Wrapper&) = delete;
    Wrapper& operator=(const Wrapper&) = delete;
    Wrapper(Wrapper&&) = delete;
    Wrapper& operator=(Wrapper&&) = delete;

    // Preferred path: preserve time captured at MIDI input callback entry.
    [[nodiscard]] Packet wrap(
        std::span<const unsigned char> midiBytes,
        CaptureTime capturedAt);

    // Convenience path: capture time immediately upon entering wrap().
    [[nodiscard]] Packet wrap(
        std::span<const unsigned char> midiBytes);

    [[nodiscard]] std::uint32_t ssrc() const noexcept;

private:
    std::uint32_t ssrc_;
    std::uint16_t nextSequence_;
    std::uint32_t timestampBase_;

    CaptureTime sourceEpoch_{};
    bool hasSourceEpoch_{false};
};

} // namespace RtpWrapper

#endif // RTP_WRAPPER_H