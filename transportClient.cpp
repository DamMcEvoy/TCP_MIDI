#include "transportClient.h"
#include <arpa/inet.h>
#include <csignal>
#include <cerrno>
#include <cstring>
#include <sstream>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <chrono>
#include <cstdint>
#include "recoveryJournal.h"
#include "ClientLog.h"

namespace {
constexpr uint32_t kMidiFrameMagic = 0x4D494449;
constexpr uint16_t kMidiFrameVersion = 1;
constexpr uint16_t kMidiFrameHeaderSize = 24;
constexpr uint32_t kMaxFrameSize = 4096;

const char* packetKindString(uint16_t flags) {
    if ((flags & MidiFrameFlags::Rtp) != 0) {
        return flags == MidiFrameFlags::Rtp ? "rtp" : "rtp+other-flags";
    }
    const bool hasRawMidi = (flags & MidiFrameFlags::RawMidi) != 0;
    const bool hasJrClock = (flags & MidiFrameFlags::JrClock) != 0;
    const bool hasRecoveryJournal = (flags & MidiFrameFlags::RecoveryJournal) != 0;

    if (hasJrClock && !hasRawMidi && !hasRecoveryJournal) return "jr-only";
    if (hasRawMidi && !hasJrClock && !hasRecoveryJournal) return "raw-midi";
    if (hasRecoveryJournal && !hasRawMidi && !hasJrClock) return "midi+journal";
    if (hasRawMidi && hasJrClock && !hasRecoveryJournal) return "raw-midi+jr";
    if (hasRawMidi && hasRecoveryJournal && !hasJrClock) return "raw-midi+journal";
    if (hasRawMidi && hasJrClock && hasRecoveryJournal) return "raw-midi+jr+journal";
    if (!hasRawMidi && hasJrClock && hasRecoveryJournal) return "jr+journal";

    return "unknown";
}
}

TransportClient::TransportClient(const std::string& serverIp, int serverPort)
    : serverIp_(serverIp),
      serverPort_(serverPort),
      socketFd_(-1),
      sslContext_(nullptr),
      ssl_(nullptr),
      connected_(false),
      recvRunning_(false) {
    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_all_algorithms();
    signal(SIGPIPE, SIG_IGN);
}

TransportClient::~TransportClient() {
    disconnect();

    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        receiveCallback_ = nullptr;
    }

    EVP_cleanup();
}

bool TransportClient::initSslContext() {
    const SSL_METHOD* method = TLS_client_method();
    sslContext_ = SSL_CTX_new(method);
    if (!sslContext_) {
        std::cerr << "[TransportClient] Failed to create SSL context." << std::endl;
        return false;
    }
    return true;
}

bool TransportClient::createSocketAndConnect() {
    socketFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (socketFd_ < 0) {
        std::cerr << "[TransportClient] Failed to create socket." << std::endl;
        return false;
    }

    int flag = 1;
    setsockopt(socketFd_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&flag), sizeof(flag));

    sockaddr_in addr{};
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(serverPort_);

    if (inet_pton(AF_INET, serverIp_.c_str(), &addr.sin_addr) != 1) {
        std::cerr << "[TransportClient] Invalid IP address." << std::endl;
        close(socketFd_);
        socketFd_ = -1;
        return false;
    }

    if (connect(socketFd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "[TransportClient] Connect failed: server unavailable or refused connection." << std::endl;
        close(socketFd_);
        socketFd_ = -1;
        return false;
    }

    setSocketRecvTimeout(2500);
    return true;
}

void TransportClient::setSocketRecvTimeout(int timeoutMs) {
    timeval timeout{};
    timeout.tv_sec = timeoutMs / 1000;
    timeout.tv_usec = (timeoutMs % 1000) * 1000;
    setsockopt(socketFd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
}

bool TransportClient::receiveClientId() {
    char idBuffer[9] = {0};
    std::size_t totalRead = 0;

    while (totalRead < 8) {
        const int bytesRead = SSL_read(ssl_, idBuffer + totalRead, static_cast<int>(8 - totalRead));
        if (bytesRead > 0) {
            totalRead += static_cast<std::size_t>(bytesRead);
            continue;
        }

        const int err = SSL_get_error(ssl_, bytesRead);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            continue;
        }

        std::cerr << "[TransportClient] Failed to receive client ID. SSL error=" << err << std::endl;
        return false;
    }

    clientId_ = std::string(idBuffer, 8);
    std::cerr << "[TransportClient] Received client ID=" << clientId_ << std::endl;
    return true;
}

bool TransportClient::connectToServer() {
    if (!initSslContext()) {
        return false;
    }

    if (!createSocketAndConnect()) {
        disconnect();
        return false;
    }

    ssl_ = SSL_new(sslContext_);
    if (!ssl_) {
        std::cerr << "[TransportClient] Failed to create SSL session." << std::endl;
        disconnect();
        return false;
    }

    SSL_set_fd(ssl_, socketFd_);

    if (SSL_connect(ssl_) <= 0) {
        std::cerr << "[TransportClient] SSL connect failed." << std::endl;
        ERR_print_errors_fp(stderr);
        disconnect();
        return false;
    }

    if (!receiveClientId()) {
        disconnect();
        return false;
    }

    connected_ = true;
    startReceiveLoop();
    return true;
}

void TransportClient::disconnect() {
    bool wasConnected = connected_.exchange(false);
    recvRunning_ = false;

    if (receiveThread_.joinable()) {
        receiveThread_.join();
    }

    std::lock_guard<std::mutex> sendLock(sendMutex_);

    if (ssl_) {
        SSL_shutdown(ssl_);
        SSL_free(ssl_);
        ssl_ = nullptr;
    }

    if (socketFd_ >= 0) {
        shutdown(socketFd_, SHUT_RDWR);
        close(socketFd_);
        socketFd_ = -1;
    }

    if (sslContext_) {
        SSL_CTX_free(sslContext_);
        sslContext_ = nullptr;
    }

    if (wasConnected) {
        std::cerr << "[TransportClient] Disconnected cleanly." << std::endl;
    }
}

bool TransportClient::isConnected() const {
    return connected_.load();
}

bool TransportClient::sendMidiMessage(
    const libremidi::midi_bytes& midiMessage) {
    if (!connected_.load() || midiMessage.empty()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(sendMutex_);
    return writeAll(midiMessage.data(), midiMessage.size());
}

bool TransportClient::sendRtpPacket(
    const std::vector<unsigned char>& rtpPacket) {

    const bool traceTx =
        ClientLog::enabled(ClientLog::Tag::Tx);

    using Clock = std::chrono::steady_clock;

    const auto entryTime =
        traceTx ? Clock::now() : Clock::time_point{};

    if (!connected_.load() || rtpPacket.empty()) {
        return false;
    }

    if (rtpPacket.size() > 0xFFFFFFFFULL) {
        return false;
    }

    const auto length =
        static_cast<std::uint32_t>(rtpPacket.size());

    const unsigned char prefix[4] = {
        static_cast<unsigned char>((length >> 24) & 0xFFu),
        static_cast<unsigned char>((length >> 16) & 0xFFu),
        static_cast<unsigned char>((length >> 8) & 0xFFu),
        static_cast<unsigned char>(length & 0xFFu)
    };

    Clock::time_point lockAcquiredTime{};
    Clock::time_point writeDoneTime{};
    bool sentOk = false;

    {
        std::lock_guard<std::mutex> lock(sendMutex_);

        if (traceTx) {
            lockAcquiredTime = Clock::now();
        }

        sentOk =
            writeAll(prefix, sizeof(prefix)) &&
            writeAll(rtpPacket.data(), rtpPacket.size());

        if (traceTx) {
            writeDoneTime = Clock::now();
        }
    }

    if (traceTx) {
        const auto toNs = [](Clock::time_point time) {
            return std::chrono::duration_cast<
                std::chrono::nanoseconds>(
                    time.time_since_epoch()).count();
        };

        const auto entryNs = toNs(entryTime);
        const auto lockAcquiredNs = toNs(lockAcquiredTime);
        const auto writeDoneNs = toNs(writeDoneTime);

        const bool hasRtpIdentity =
            rtpPacket.size() >= 12;

        std::ostringstream diagnostic;
        diagnostic
            << "[TX]"
            << " rtpBytes=" << rtpPacket.size()
            << " hasRtpIdentity="
            << (hasRtpIdentity ? 1 : 0);

        if (hasRtpIdentity) {
            diagnostic
                << " ssrc=" << readBe32(rtpPacket.data() + 8)
                << " rtpSeq=" << readBe16(rtpPacket.data() + 2)
                << " rtpTs=" << readBe32(rtpPacket.data() + 4);
        }

        diagnostic
            << " entryLocalNs=" << entryNs
            << " lockAcquiredLocalNs=" << lockAcquiredNs
            << " writeDoneLocalNs=" << writeDoneNs
            << " entryToLockNs="
            << (lockAcquiredNs - entryNs)
            << " writeNs="
            << (writeDoneNs - lockAcquiredNs)
            << " totalNs="
            << (writeDoneNs - entryNs)
            << " sendReturnedSuccess="
            << (sentOk ? 1 : 0);

        std::cerr << diagnostic.str() << '\n';
    }

    return sentOk;
}

void TransportClient::setReceiveCallback(ReceiveCallback callback) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    receiveCallback_ = std::move(callback);
}

bool TransportClient::getClientId(std::string& outClientId) const {
    if (clientId_.empty()) {
        return false;
    }
    outClientId = clientId_;
    return true;
}

void TransportClient::startReceiveLoop() {
    if (recvRunning_.load()) {
        std::cerr << "[TransportClient] startReceiveLoop already running" << std::endl;
        return;
    }

    std::cerr << "[TransportClient] startReceiveLoop launching thread" << std::endl;
    recvRunning_ = true;
    receiveThread_ = std::thread(&TransportClient::receiveLoop, this);
}

void TransportClient::stopReceiveLoop() {
    recvRunning_ = false;
    if (socketFd_ >= 0) {
        shutdown(socketFd_, SHUT_RD);
    }
    if (receiveThread_.joinable()) {
        receiveThread_.join();
    }
}

void TransportClient::receiveLoop() {
    std::cerr << "[TransportClient] receiveLoop entered" << std::endl;
    uint32_t lastSequence = 0;
    bool haveSequence = false;

    while (recvRunning_.load() && connected_.load()) {
        uint8_t lengthBytes[4];
        if (!readExact(lengthBytes, sizeof(lengthBytes))) break;
        const uint32_t totalLength = readBe32(lengthBytes);
        //std::cerr << "[TransportClient] Length prefix totalLength=" << totalLength << std::endl;
        if (totalLength < kMidiFrameHeaderSize || totalLength > kMaxFrameSize) {
            std::cerr << "[TransportClient] Invalid frame length: " << totalLength << std::endl;
            connected_ = false;
            recvRunning_ = false;
            break;
        }

        std::vector<uint8_t> frame(totalLength);
        if (!readExact(frame.data(), frame.size())) break;
        const auto arrivalLocalTime = std::chrono::steady_clock::now();

        const uint32_t magic = readBe32(frame.data());
        const uint16_t version = readBe16(frame.data() + 4);
        const uint16_t headerSize = readBe16(frame.data() + 6);
        const uint32_t sequence = readBe32(frame.data() + 8);
        const uint64_t serverTimestampNs = readBe64(frame.data() + 12);
        const uint16_t payloadSize = readBe16(frame.data() + 20);
        const uint16_t flags = readBe16(frame.data() + 22);

        if (magic != kMidiFrameMagic || version != kMidiFrameVersion || headerSize != kMidiFrameHeaderSize) {
            std::cerr << "[TransportClient] Invalid frame header. magic=0x" << std::hex << magic << std::dec
                      << " version=" << version << " headerSize=" << headerSize << std::endl;
            connected_ = false;
            recvRunning_ = false;
            break;
        }

        if (headerSize + payloadSize != totalLength) {
            std::cerr << "[TransportClient] Frame size mismatch. header=" << headerSize
                      << " payload=" << payloadSize << " total=" << totalLength << std::endl;
            connected_ = false;
            recvRunning_ = false;
            break;
        }

        if (haveSequence && sequence != lastSequence + 1) {
            const uint32_t expected = lastSequence + 1;
            const bool isJrClockOnly =
                ((flags & MidiFrameFlags::JrClock) != 0) &&
                ((flags & MidiFrameFlags::RawMidi) == 0) &&
                ((flags & MidiFrameFlags::RecoveryJournal) == 0) && 
                ((flags & MidiFrameFlags::Rtp) == 0);

            if (!isJrClockOnly
                && ClientLog::enabled(ClientLog::Tag::Verbose)) {
                std::cerr << "[TransportClient] Non-contiguous server sequence on this client stream. "
                          << "expected=" << expected
                          << " current=" << sequence
                          << " delta=" << (sequence - expected)
                          << " flags=0x" << std::hex << flags << std::dec
                          << std::endl;
            }
        }

        lastSequence = sequence;
        haveSequence = true;

        TimedMidiEvent event;
        event.sequence = sequence;
        event.serverTimestampNs = serverTimestampNs;
        event.flags = flags;
        event.arrivalLocalTime = arrivalLocalTime;

        const uint8_t* payload = frame.data() + headerSize;
        const std::size_t payloadBytes = payloadSize;
        const bool hasRawMidi = (flags & MidiFrameFlags::RawMidi) != 0;
        const bool hasJrClock = (flags & MidiFrameFlags::JrClock) != 0;
        const bool hasRecoveryJournal = (flags & MidiFrameFlags::RecoveryJournal) != 0;

        if ((flags & MidiFrameFlags::Rtp) != 0) {
            // Support only the RTP-only frame emitted by the server.
            if (flags != MidiFrameFlags::Rtp) {
                std::cerr
                    << "[TransportClient] Unsupported RTP frame flags=0x"
                    << std::hex << flags << std::dec << std::endl;
                connected_ = false;
                recvRunning_ = false;
                break;
            }

            constexpr std::size_t rtpHeaderSize = 12;

            if (payloadBytes <= rtpHeaderSize) {
                std::cerr
                    << "[TransportClient] RTP payload too short."
                    << std::endl;
                connected_ = false;
                recvRunning_ = false;
                break;
            }

            // Current wrapper: V=2, P=0, X=0, CC=0, M=0, PT=96.
            if (payload[0] != 0x80u || payload[1] != 96u) {
                std::cerr
                    << "[TransportClient] Unsupported RTP header."
                    << std::endl;
                connected_ = false;
                recvRunning_ = false;
                break;
            }

            event.sourceSequence = readBe16(payload + 2);
            event.sourceTimestampTicks = readBe32(payload + 4);
            event.sourceSsrc = readBe32(payload + 8);

            event.midiMessage.assign(
                payload + rtpHeaderSize,
                payload + payloadBytes);

            event.hasSourceTiming = true;

        } else if (hasJrClock && !hasRawMidi && !hasRecoveryJournal) {
            event.midiMessage.assign(payload, payload + payloadBytes);

            if (payloadBytes >= 14) {
                event.hasJrClock = true;
                event.jrFreqPpm =
                    (static_cast<int32_t>(payload[2]) << 24) |
                    (static_cast<int32_t>(payload[3]) << 16) |
                    (static_cast<int32_t>(payload[4]) << 8) |
                    static_cast<int32_t>(payload[5]);

                uint64_t jrClockNs = 0;
                for (int i = 6; i < 14; ++i) {
                    jrClockNs = (jrClockNs << 8) | payload[i];
                }
                event.jrServerClockNs = jrClockNs;
            }

        } else if (hasRawMidi && hasRecoveryJournal && !hasJrClock) {
            if (payloadBytes < 4) {
                std::cerr << "[TransportClient] Recovery-journal payload too short." << std::endl;
                connected_ = false;
                recvRunning_ = false;
                break;
            }

            const uint16_t midiLen = readBe16(payload);
            const std::size_t midiStart = 2;
            const std::size_t journalLenField = midiStart + midiLen;

            if (journalLenField + 2 > payloadBytes) {
                std::cerr << "[TransportClient] Invalid recovery-journal payload: midiLen exceeds payload."
                          << " midiLen=" << midiLen
                          << " payloadBytes=" << payloadBytes << std::endl;
                connected_ = false;
                recvRunning_ = false;
                break;
            }

            const uint16_t journalLen = readBe16(payload + journalLenField);
            const std::size_t journalStart = journalLenField + 2;

            if (journalStart + journalLen > payloadBytes) {
                std::cerr << "[TransportClient] Invalid recovery-journal payload: journalLen exceeds payload."
                          << " journalLen=" << journalLen
                          << " payloadBytes=" << payloadBytes << std::endl;
                connected_ = false;
                recvRunning_ = false;
                break;
            }

            event.midiMessage.assign(payload + midiStart, payload + midiStart + midiLen);
            event.journalBytes.assign(payload + journalStart, payload + journalStart + journalLen);

            auto decoded = RecoveryJournal::decode(event.journalBytes);
            if (decoded.ok) {
                const bool sequenceMatches =
                    decoded.snapshot.sequenceBase == sequence;

                // Log a few successful checks, but every mismatch.
                static unsigned int matchingChecksLogged = 0;

                if (!sequenceMatches || matchingChecksLogged < 5) {
                    std::cerr
                        << "[TransportClient] Journal sequence check"
                        << " frameSeq=" << sequence
                        << " journalSequenceBase="
                        << decoded.snapshot.sequenceBase
                        << " result="
                        << (sequenceMatches ? "MATCH" : "MISMATCH")
                        << std::endl;

                    if (sequenceMatches) {
                        ++matchingChecksLogged;
                    }
                }

                RecoveryJournal::applyToEvent(decoded.snapshot, event);
            } else {
                std::cerr << "[TransportClient] Recovery journal decode failed for seq="
                          << sequence << ": " << decoded.error << std::endl;
            }

        } else if (hasRawMidi && !hasJrClock && !hasRecoveryJournal) {
            event.midiMessage.assign(payload, payload + payloadBytes);

        } else {
            std::cerr << "[TransportClient] Fallback parse for flags=0x"
                      << std::hex << flags << std::dec
                      << " kind=" << packetKindString(flags) << std::endl;

            event.midiMessage.assign(payload, payload + payloadBytes);
        }

        const char* kind = packetKindString(flags);

        if (std::strcmp(kind, "jr-only") != 0
            && ClientLog::enabled(ClientLog::Tag::Verbose))
        {
            std::cerr << "[TransportClient] RX seq=" << sequence
                      << " flags=0x" << std::hex << flags << std::dec
                      << " kind=" << kind
                      << " payloadBytes=" << payloadBytes
                      << " midiBytes=" << event.midiMessage.size()
                      << " journalBytes=" << event.journalBytes.size()
                      << " hasJrClock=" << (event.hasJrClock ? "yes" : "no")
                      << std::endl;
        }

        ReceiveCallback callback;
        
        {
            std::lock_guard<std::mutex> lock(callbackMutex_);
            callback = receiveCallback_;
        }

        if (callback) {
            callback(event);
        }
    }

    {
        std::lock_guard<std::mutex> lock(shutdownMutex_);
        shutdownCv_.notify_all();
    }
}

bool TransportClient::readExact(uint8_t* dest,
                                std::size_t bytesToRead) {
    std::size_t totalRead = 0;

    while (recvRunning_.load() &&
           connected_.load() &&
           totalRead < bytesToRead) {
        ERR_clear_error();
        errno = 0;

        const int bytesRead = SSL_read(
            ssl_,
            dest + totalRead,
            static_cast<int>(bytesToRead - totalRead));

        const int savedErrno = errno;

        if (bytesRead > 0) {
            totalRead += static_cast<std::size_t>(bytesRead);
            continue;
        }

        const int sslError = SSL_get_error(ssl_, bytesRead);

        if (sslError == SSL_ERROR_WANT_READ ||
            sslError == SSL_ERROR_WANT_WRITE) {
            continue;
        }

        std::ostringstream diagnostic;
        diagnostic << "[TransportClient] readExact failed"
                   << " bytesToRead=" << bytesToRead
                   << " totalRead=" << totalRead
                   << " bytesRead=" << bytesRead
                   << " sslErr=" << sslError
                   << " errno=" << savedErrno
                   << " errnoText="
                   << (savedErrno != 0
                           ? std::strerror(savedErrno)
                           : "none");

        unsigned long errorCode = 0;
        while ((errorCode = ERR_get_error()) != 0) {
            char errorText[256];
            ERR_error_string_n(errorCode, errorText,
                               sizeof(errorText));
            diagnostic << " opensslError=" << errorText;
        }

        std::cerr << diagnostic.str() << std::endl;

        connected_ = false;
        recvRunning_ = false;
        return false;
    }

    return totalRead == bytesToRead;
}

bool TransportClient::writeAll(const uint8_t* data, std::size_t bytesToWrite) {
    std::size_t totalWritten = 0;

    while (connected_.load() && totalWritten < bytesToWrite) {
        const int bytesWritten = SSL_write(ssl_, data + totalWritten, static_cast<int>(bytesToWrite - totalWritten));
        if (bytesWritten > 0) {
            totalWritten += static_cast<std::size_t>(bytesWritten);
            continue;
        }

        const int err = SSL_get_error(ssl_, bytesWritten);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            continue;
        }

        std::cerr << "[TransportClient] SSL_write failed, error=" << err << std::endl;
        connected_ = false;
        return false;
    }

    return totalWritten == bytesToWrite;
}

uint16_t TransportClient::readBe16(const uint8_t* data) const {
    return (static_cast<uint16_t>(data[0]) << 8) |
           static_cast<uint16_t>(data[1]);
}

uint32_t TransportClient::readBe32(const uint8_t* data) const {
    return (static_cast<uint32_t>(data[0]) << 24) |
           (static_cast<uint32_t>(data[1]) << 16) |
           (static_cast<uint32_t>(data[2]) << 8) |
           static_cast<uint32_t>(data[3]);
}

uint64_t TransportClient::readBe64(const uint8_t* data) const {
    return (static_cast<uint64_t>(data[0]) << 56) |
           (static_cast<uint64_t>(data[1]) << 48) |
           (static_cast<uint64_t>(data[2]) << 40) |
           (static_cast<uint64_t>(data[3]) << 32) |
           (static_cast<uint64_t>(data[4]) << 24) |
           (static_cast<uint64_t>(data[5]) << 16) |
           (static_cast<uint64_t>(data[6]) << 8) |
           static_cast<uint64_t>(data[7]);
}
