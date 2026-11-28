#include "rtpWrapper.h"

#include <algorithm>
#include <random>
#include <stdexcept>

namespace RtpWrapper {

namespace {

std::uint32_t randomUint32()
{
    std::random_device device;
    std::uniform_int_distribution<std::uint32_t> distribution;
    return distribution(device);
}

void writeUint16(
    unsigned char* destination,
    std::uint16_t value) noexcept
{
    destination[0] =
        static_cast<unsigned char>((value >> 8) & 0xFFu);

    destination[1] =
        static_cast<unsigned char>(value & 0xFFu);
}

void writeUint32(
    unsigned char* destination,
    std::uint32_t value) noexcept
{
    destination[0] =
        static_cast<unsigned char>((value >> 24) & 0xFFu);

    destination[1] =
        static_cast<unsigned char>((value >> 16) & 0xFFu);

    destination[2] =
        static_cast<unsigned char>((value >> 8) & 0xFFu);

    destination[3] =
        static_cast<unsigned char>(value & 0xFFu);
}

} // namespace

Wrapper::Wrapper()
    : Wrapper(
          randomUint32(),
          static_cast<std::uint16_t>(randomUint32()),
          randomUint32())
{
}

Wrapper::Wrapper(
    std::uint32_t ssrc,
    std::uint16_t initialSequence,
    std::uint32_t initialTimestamp)
    : ssrc_(ssrc),
      nextSequence_(initialSequence),
      timestampBase_(initialTimestamp)
{
}

Wrapper::Packet Wrapper::wrap(
    std::span<const unsigned char> midiBytes)
{
    const auto capturedAt = Clock::now();
    return wrap(midiBytes, capturedAt);
}

Wrapper::Packet Wrapper::wrap(
    std::span<const unsigned char> midiBytes,
    CaptureTime capturedAt)
{
    if (midiBytes.empty()) {
        throw std::invalid_argument(
            "RTP wrapper requires a nonempty event");
    }

    Packet packet;

    if (midiBytes.size() > packet.max_size() - RTP_HEADER_SIZE) {
        throw std::length_error(
            "Event exceeds RTP packet storage capacity");
    }

    // Allocate before committing sequence or source-epoch state.
    packet.resize(RTP_HEADER_SIZE + midiBytes.size(), 0);

    const auto epoch =
        hasSourceEpoch_ ? sourceEpoch_ : capturedAt;

    using RtpTicks =
        std::chrono::duration<
            std::int64_t,
            std::ratio<1, RTP_CLOCK_RATE>>;

    const auto elapsedTicks =
        std::chrono::duration_cast<RtpTicks>(
            capturedAt - epoch).count();

    // Conversion and unsigned addition preserve modulo-2^32 wrapping.
    const std::uint32_t timestamp =
        timestampBase_ +
        static_cast<std::uint32_t>(elapsedTicks);

    // V=2, P=0, X=0, CC=0.
    packet[0] =
        static_cast<unsigned char>(RTP_VERSION << 6);

    // M=0; application-defined payload type.
    packet[1] =
        static_cast<unsigned char>(RTP_PAYLOAD_TYPE & 0x7Fu);

    writeUint16(packet.data() + 2, nextSequence_);
    writeUint32(packet.data() + 4, timestamp);
    writeUint32(packet.data() + 8, ssrc_);

    std::copy(
        midiBytes.begin(),
        midiBytes.end(),
        packet.begin() + RTP_HEADER_SIZE);

    if (!hasSourceEpoch_) {
        sourceEpoch_ = capturedAt;
        hasSourceEpoch_ = true;
    }

    nextSequence_ = static_cast<std::uint16_t>(
        static_cast<std::uint32_t>(nextSequence_) + 1u);

    return packet;
}

std::uint32_t Wrapper::ssrc() const noexcept
{
    return ssrc_;
}

} // namespace RtpWrapper