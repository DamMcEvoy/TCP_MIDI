#include <openssl/ssl.h>
#include <openssl/err.h>
#include <signal.h>
#include <sys/types.h>
#include <memory>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fstream>
#include <algorithm>
#include <cmath>
#include "recoveryJournal.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <condition_variable>
#include <deque>

#define PORT 443
#define CERT_FILE "server.crt"
#define KEY_FILE "server.key"
#define BUFFER_SIZE 256
#define SERVER_ID_BYTES 8

namespace {
constexpr uint32_t MIDI_FRAME_MAGIC = 0x4D494449;
constexpr uint16_t MIDI_FRAME_VERSION = 1;
constexpr uint16_t MIDI_FRAME_FLAGS_RAW_MIDI = 0x0001;
constexpr uint16_t MIDI_FRAME_FLAGS_JR_CLOCK = 0x0002;
constexpr uint16_t MIDI_FRAME_FLAGS_RECOVERY_JOURNAL = 0x0004;
constexpr uint16_t MIDI_FRAME_FLAGS_RTP = 0x0008;
constexpr uint16_t MIDI_FRAME_HEADER_SIZE = 24;
constexpr uint32_t MAX_RTP_PACKET_SIZE = 256;
constexpr uint32_t MIDI_FRAME_TOTAL_MAX = MIDI_FRAME_HEADER_SIZE + MAX_RTP_PACKET_SIZE;

constexpr std::size_t kFrameOffsetSequence = 8;
constexpr std::size_t kFrameOffsetPayloadLen = 20;
constexpr std::size_t kFrameOffsetFlags = 22;

constexpr auto JR_CLOCK_INTERVAL = std::chrono::milliseconds(250);

constexpr bool kLogRecoveryJournal = false;
constexpr bool kLogServerInfo = false;
constexpr bool kLogMidiClockRx = true;

constexpr bool kLogServerTiming = true;

constexpr std::size_t kFrameOffsetTimestamp = 12;
constexpr std::size_t kJrPayloadClockOffset = MIDI_FRAME_HEADER_SIZE + 6;
constexpr std::size_t kRtpSeqOffset  = MIDI_FRAME_HEADER_SIZE + 2;
constexpr std::size_t kRtpTsOffset   = MIDI_FRAME_HEADER_SIZE + 4;
constexpr std::size_t kRtpSsrcOffset = MIDI_FRAME_HEADER_SIZE + 8;

struct SendStats {
    uint32_t sslWriteCalls = 0;
    uint32_t wantRetries = 0;
};

struct QueuedFrame {
    std::vector<uint8_t> bytes;
    uint64_t enqueueNs = 0;
};

#define LOG_ERROR(expr) \
    do { std::cerr << expr << std::endl; } while (0)

#define LOG_RECOVERY(expr) \
    do { if (kLogRecoveryJournal) { std::cerr << expr << std::endl; } } while (0)

#define LOG_INFO(expr) \
    do { if (kLogServerInfo) { std::cerr << expr << std::endl; } } while (0)

struct ClientSession {
    SSL* ssl = nullptr;
    int client_id = 0;

    std::atomic<bool> readyForBroadcasts{false};

    std::mutex queueMutex;
    std::condition_variable queueCv;
    //std::deque<std::vector<uint8_t>> outboundQueue;
    std::deque<QueuedFrame> outboundQueue;

    std::atomic<bool> stopSender{false};
    std::thread senderThread;
};

struct JrClockAuthority {
  std::mutex mutex;
  uint64_t emissionCount = 0;
  int32_t reportedDriftPpm = 0;

  int32_t recordEmissionAndGetPpm(uint64_t /* emitNs */) {
    std::lock_guard<std::mutex> lock(mutex);
    ++emissionCount;
    return reportedDriftPpm;
  }

  std::string statusString() {
    std::lock_guard<std::mutex> lock(mutex);
    std::ostringstream oss;
    oss << "emissions=" << emissionCount
        << " driftPpm=" << reportedDriftPpm
        << " mode=static-authority";
    return oss.str();
  }
};

std::atomic<int> client_id_counter{0};
std::atomic<uint32_t> event_seq_counter{0};
std::atomic<uint64_t> transport_epoch_counter{1};
std::atomic<bool> shutdown_requested{false};
std::mutex client_map_mutex;
std::map<int, std::shared_ptr<ClientSession>> clients;
JrClockAuthority g_jrClockAuthority;

uint64_t monotonic_time_ns() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}


void append_u16_be(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(value & 0xFF));
}

void append_u32_be(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(value & 0xFF));
}

void append_u64_be(std::vector<uint8_t>& out, uint64_t value) {
    out.push_back(static_cast<uint8_t>((value >> 56) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 48) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 40) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 32) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(value & 0xFF));
}

void print_hex(const uint8_t* buffer, size_t len) {
    std::cout << std::hex << std::setfill('0');
    for (size_t i = 0; i < len; ++i) {
        std::cout << std::setw(2) << static_cast<unsigned>(buffer[i]) << ' ';
    }
    std::cout << std::dec << std::endl;
}

const char* ssl_error_name(int err) {
    switch (err) {
        case SSL_ERROR_NONE: return "SSL_ERROR_NONE";
        case SSL_ERROR_SSL: return "SSL_ERROR_SSL";
        case SSL_ERROR_WANT_READ: return "SSL_ERROR_WANT_READ";
        case SSL_ERROR_WANT_WRITE: return "SSL_ERROR_WANT_WRITE";
        case SSL_ERROR_WANT_X509_LOOKUP: return "SSL_ERROR_WANT_X509_LOOKUP";
        case SSL_ERROR_SYSCALL: return "SSL_ERROR_SYSCALL";
        case SSL_ERROR_ZERO_RETURN: return "SSL_ERROR_ZERO_RETURN";
        case SSL_ERROR_WANT_CONNECT: return "SSL_ERROR_WANT_CONNECT";
        case SSL_ERROR_WANT_ACCEPT: return "SSL_ERROR_WANT_ACCEPT";
#ifdef SSL_ERROR_WANT_ASYNC
        case SSL_ERROR_WANT_ASYNC: return "SSL_ERROR_WANT_ASYNC";
#endif
#ifdef SSL_ERROR_WANT_ASYNC_JOB
        case SSL_ERROR_WANT_ASYNC_JOB: return "SSL_ERROR_WANT_ASYNC_JOB";
#endif
#ifdef SSL_ERROR_WANT_CLIENT_HELLO_CB
        case SSL_ERROR_WANT_CLIENT_HELLO_CB: return "SSL_ERROR_WANT_CLIENT_HELLO_CB";
#endif
        default: return "SSL_ERROR_UNKNOWN";
    }
}

std::vector<uint8_t> build_framed_packet(const uint8_t* payload,
                                         uint16_t payload_len,
                                         uint16_t flags,
                                         uint32_t out_sequence,
                                         uint64_t& out_timestamp_ns) {
    std::vector<uint8_t> packet;
    packet.reserve(MIDI_FRAME_HEADER_SIZE + payload_len);

    out_timestamp_ns = monotonic_time_ns();

    append_u32_be(packet, MIDI_FRAME_MAGIC);
    append_u16_be(packet, MIDI_FRAME_VERSION);
    append_u16_be(packet, MIDI_FRAME_HEADER_SIZE);
    append_u32_be(packet, out_sequence);
    append_u64_be(packet, out_timestamp_ns);
    append_u16_be(packet, payload_len);
    append_u16_be(packet, flags);

    if (payload_len > 0 && payload != nullptr) {
        packet.insert(packet.end(), payload, payload + payload_len);
    }

    return packet;
}

std::vector<uint8_t> build_timestamped_packet_with_journal(
    const uint8_t* midi_bytes,
    uint16_t midi_len,
    const uint8_t* journal_bytes,
    uint16_t journal_len,
    uint32_t out_sequence,
    uint64_t& out_timestamp_ns) {

    std::vector<uint8_t> payload;
    payload.reserve(2 + midi_len + 2 + journal_len);

    append_u16_be(payload, midi_len);
    if (midi_len > 0 && midi_bytes != nullptr) {
        payload.insert(payload.end(), midi_bytes, midi_bytes + midi_len);
    }

    append_u16_be(payload, journal_len);
    if (journal_len > 0 && journal_bytes != nullptr) {
        payload.insert(payload.end(), journal_bytes, journal_bytes + journal_len);
    }

    auto packet = build_framed_packet(
        payload.data(),
        static_cast<uint16_t>(payload.size()),
        static_cast<uint16_t>(MIDI_FRAME_FLAGS_RAW_MIDI |
                              MIDI_FRAME_FLAGS_RECOVERY_JOURNAL),
        out_sequence,
        out_timestamp_ns);

    LOG_RECOVERY("[RecoveryJournal][Server] built journaled packet"
                 << " seq=" << out_sequence
                 << " midiBytes=" << midi_len
                 << " journalBytes=" << journal_len
                 << " tsNs=" << out_timestamp_ns);

    return packet;
}

std::vector<uint8_t> build_timestamped_packet(const uint8_t* midi_bytes,
                                              uint16_t midi_len,
                                              uint32_t out_sequence,
                                              uint64_t& out_timestamp_ns) {
    return build_framed_packet(midi_bytes,
                               midi_len,
                               MIDI_FRAME_FLAGS_RAW_MIDI,
                               out_sequence,
                               out_timestamp_ns);
}

std::vector<uint8_t> build_minimal_recovery_journal(const uint8_t* midi_bytes,
                                                    uint16_t midi_len,
                                                    uint32_t sequence_base) {
    RecoveryJournal::Snapshot snapshot;
    snapshot.wireVersion = RecoveryJournal::kJournalWireVersion;
    snapshot.journalType = RecoveryJournal::kJournalTypeCheckpoint;
    snapshot.sequenceBase = sequence_base;
    snapshot.transportEpoch = transport_epoch_counter.load();
    snapshot.transportRunning = false;
    snapshot.hasSongPosition = false;
    snapshot.songPositionBeats = -1;
    snapshot.transportDiscontinuity = false;

    if (midi_len > 0 && midi_bytes != nullptr) {
        snapshot.recoveryCommands.assign(midi_bytes, midi_bytes + midi_len);
    }

    return RecoveryJournal::encode(snapshot);
}

std::vector<uint8_t> build_timestamped_packet_maybe_with_journal(
    const uint8_t* midi_bytes,
    uint16_t midi_len,
    const std::vector<uint8_t>& journal_bytes,
    uint32_t out_sequence,
    uint64_t& out_timestamp_ns)
{
    if (!journal_bytes.empty()) {
        LOG_RECOVERY("[RecoveryJournal][Server] attaching journal bytes="
                     << journal_bytes.size());

        return build_timestamped_packet_with_journal(
            midi_bytes,
            midi_len,
            journal_bytes.data(),
            static_cast<uint16_t>(journal_bytes.size()),
            out_sequence,
            out_timestamp_ns);
    }

    return build_timestamped_packet(
        midi_bytes,
        midi_len,
        out_sequence,
        out_timestamp_ns);
}

std::vector<uint8_t> build_jr_clock_packet(uint32_t& out_sequence,
                                           uint64_t& out_timestamp_ns) {
    out_sequence = ++event_seq_counter;
    
    const uint64_t jrClockNs = monotonic_time_ns();
    const int32_t driftPpm = g_jrClockAuthority.recordEmissionAndGetPpm(jrClockNs);

    std::vector<uint8_t> payload;
    payload.reserve(2 + 4 + 8);
    append_u16_be(payload, 0x0002);
    append_u32_be(payload, static_cast<uint32_t>(driftPpm));
    append_u64_be(payload, jrClockNs);

    return build_framed_packet(payload.data(),
                             static_cast<uint16_t>(payload.size()),
                             MIDI_FRAME_FLAGS_JR_CLOCK,
                             out_sequence,
                             out_timestamp_ns);
}

bool ssl_write_all(SSL* ssl, const uint8_t* data, size_t len,
                   int peer_id = -1, SendStats* stats = nullptr) {
    size_t total_sent = 0;

    while (total_sent < len && !shutdown_requested.load()) {
        const int sent = SSL_write(
            ssl,
            data + total_sent,
            static_cast<int>(len - total_sent));

        if (stats) ++stats->sslWriteCalls;

        if (sent > 0) {
            total_sent += static_cast<size_t>(sent);
            continue;
        }

        const int err = SSL_get_error(ssl, sent);

        if (err == SSL_ERROR_WANT_READ ||
            err == SSL_ERROR_WANT_WRITE) {
            if (stats) ++stats->wantRetries;
            std::this_thread::sleep_for(
                std::chrono::milliseconds(1));
            continue;
        }

        std::cerr
            << "[Server] SSL_write failed"
            << (peer_id >= 0
                    ? " for Client " + std::to_string(peer_id)
                    : std::string())
            << ": error=" << err
            << " (" << ssl_error_name(err) << ")"
            << std::endl;

        if (err == SSL_ERROR_SSL) {
            ERR_print_errors_fp(stderr);
        }

        return false;
    }

    return total_sent == len;
}

uint32_t read_u32_be(const uint8_t* data) {
    return (static_cast<uint32_t>(data[0]) << 24) |
        (static_cast<uint32_t>(data[1]) << 16) |
        (static_cast<uint32_t>(data[2]) << 8) |
        static_cast<uint32_t>(data[3]);
}

void write_u32_be(uint8_t* out, uint32_t value) {
    out[0] = static_cast<uint8_t>((value >> 24) & 0xFF);
    out[1] = static_cast<uint8_t>((value >> 16) & 0xFF);
    out[2] = static_cast<uint8_t>((value >> 8) & 0xFF);
    out[3] = static_cast<uint8_t>(value & 0xFF);
}

uint16_t read_u16_be(const uint8_t* data) {
    return (static_cast<uint16_t>(data[0]) << 8) |
        static_cast<uint16_t>(data[1]);
}

uint64_t read_u64_be(const uint8_t* d) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | d[i];
    return v;
}

void log_timing_line(const std::string& line) {
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    std::cerr << line << '\n';
}

void log_tx_timing(int client_id, const std::vector<uint8_t>& p,
                   uint64_t enqueueNs, uint64_t dequeueNs,
                   uint64_t writeDoneNs, std::size_t depthAfterPop,
                   const SendStats& st) {
    if (!kLogServerTiming || p.size() < MIDI_FRAME_HEADER_SIZE) return;
    const uint16_t flags = read_u16_be(p.data() + kFrameOffsetFlags);
    const uint64_t outerNs = read_u64_be(p.data() + kFrameOffsetTimestamp);
    uint64_t originNs = outerNs;
    std::ostringstream o;
    o << "[SRV_TX] client=" << client_id
      << " outerSeq=" << read_u32_be(p.data() + kFrameOffsetSequence)
      << " outerNs=" << outerNs;
    if ((flags & MIDI_FRAME_FLAGS_JR_CLOCK) &&
        p.size() >= kJrPayloadClockOffset + 8) {
        originNs = read_u64_be(p.data() + kJrPayloadClockOffset);
        o << " kind=jr jrClockNs=" << originNs;
    } else if ((flags & MIDI_FRAME_FLAGS_RTP) &&
               p.size() >= kRtpSsrcOffset + 4) {
        o << " kind=rtp ssrc=" << read_u32_be(p.data() + kRtpSsrcOffset)
          << " rtpSeq=" << read_u16_be(p.data() + kRtpSeqOffset)
          << " rtpTs=" << read_u32_be(p.data() + kRtpTsOffset);
    } else {
        o << " kind=other flags=" << flags;
    }
    o << " enqueueNs=" << enqueueNs
      << " dequeueNs=" << dequeueNs
      << " writeDoneNs=" << writeDoneNs
      << " queueWaitNs=" << static_cast<int64_t>(dequeueNs - enqueueNs)
      << " writeNs=" << static_cast<int64_t>(writeDoneNs - dequeueNs)
      << " originToWriteDoneNs=" << static_cast<int64_t>(writeDoneNs - originNs)
      << " depthAfterPop=" << depthAfterPop
      << " sslWriteCalls=" << st.sslWriteCalls
      << " wantRetries=" << st.wantRetries;
    log_timing_line(o.str());
}

void log_rx_timing(int client_id, uint32_t outerSeq, uint64_t outerNs,
                   uint64_t readDoneNs, int readBytes,
                   const std::vector<uint8_t>& rtp) {
    if (!kLogServerTiming || rtp.size() < 12) return;
    std::ostringstream o;
    o << "[SRV_RX] client=" << client_id
      << " outerSeq=" << outerSeq
      << " outerNs=" << outerNs
      << " readDoneNs=" << readDoneNs
      << " stampAfterReadNs=" << static_cast<int64_t>(outerNs - readDoneNs)
      << " readBytes=" << readBytes
      << " ssrc=" << read_u32_be(rtp.data() + 8)
      << " rtpSeq=" << read_u16_be(rtp.data() + 2)
      << " rtpTs=" << read_u32_be(rtp.data() + 4);
    log_timing_line(o.str());
}

void enqueue_packet(const std::shared_ptr<ClientSession>& session,
                    const std::vector<uint8_t>& packet,
                    const char* source) {
    if (!session || 
        !session->readyForBroadcasts.load(std::memory_order_acquire)) {
        return;
    }

    const uint64_t enqueueNs = monotonic_time_ns();
    // ...inside the existing lock_guard scope:
    //session->outboundQueue.push_back(
    //QueuedFrame{std::move(initialClockPacket), monotonic_time_ns()});

    uint32_t sequence = 0;
    uint16_t flags = 0;
    std::size_t queueDepth = 0;

    if (packet.size() >= MIDI_FRAME_HEADER_SIZE) {
        sequence = read_u32_be(packet.data() + kFrameOffsetSequence);
        flags = read_u16_be(packet.data() + kFrameOffsetFlags);
    }

    {
        std::lock_guard<std::mutex> lock(session->queueMutex);
        session->outboundQueue.push_back(
            QueuedFrame{packet, monotonic_time_ns()});
        queueDepth = session->outboundQueue.size();
    }

    LOG_INFO("[Server] Enqueued packet for Client " << session->client_id
             << " source=" << source
             << " seq=" << sequence
             << " flags=0x" << std::hex << flags << std::dec
             << " queueDepth=" << queueDepth);

    session->queueCv.notify_one();
}

void client_sender_loop(const std::shared_ptr<ClientSession>& session) {
    while (!shutdown_requested.load()) {
        QueuedFrame frame;
        std::size_t remainingQueueDepth = 0;

        {
            std::unique_lock<std::mutex> lock(session->queueMutex);
            session->queueCv.wait(lock, [&]{
                return shutdown_requested.load() ||
                    session->stopSender.load() ||
                    !session->outboundQueue.empty();

            });

            const uint64_t dequeueNs = monotonic_time_ns();
            const std::vector<uint8_t>& packet = frame.bytes;

            if ((shutdown_requested.load() || session->stopSender.load()) && 
                session->outboundQueue.empty()) {
                break;
            }

            frame = std::move(session->outboundQueue.front());
            session->outboundQueue.pop_front();
            remainingQueueDepth = session->outboundQueue.size();
        }

        const uint64_t dequeueNs = monotonic_time_ns();
        const std::vector<uint8_t>& packet = frame.bytes;
        
        uint32_t sequence = 0;
        uint16_t flags = 0;

        if (packet.size() >= MIDI_FRAME_HEADER_SIZE) {
            sequence = read_u32_be(packet.data() + kFrameOffsetSequence);
            flags = read_u16_be(packet.data() + kFrameOffsetFlags);
        }

        const bool isJrOnly =
            (flags & MIDI_FRAME_FLAGS_JR_CLOCK) != 0 &&
            (flags & MIDI_FRAME_FLAGS_RAW_MIDI) == 0 &&
            (flags & MIDI_FRAME_FLAGS_RECOVERY_JOURNAL) == 0;

        if (!isJrOnly || remainingQueueDepth > 0) {
            LOG_INFO("[Server] Sending packet to Client " << session->client_id
                      << " seq=" << sequence
                      << " flags=0x" << std::hex << flags << std::dec
                      << " remainingQueueDepth=" << remainingQueueDepth
                      << std::endl);
        }
                      
        uint8_t lengthPrefix[4];
        write_u32_be(lengthPrefix, static_cast<uint32_t>(packet.size()));

        SendStats stats;
        const bool sentOk =
            ssl_write_all(session->ssl, lengthPrefix, sizeof(lengthPrefix),
                  session->client_id, &stats) &&
            ssl_write_all(session->ssl, packet.data(), packet.size(),
                  session->client_id, &stats);
        const uint64_t writeDoneNs = monotonic_time_ns();

        if (!sentOk) {
            std::cerr
                << "[Server] Send failed for Client "
                << session->client_id
                << "; stopping sender."
                << std::endl;

            session->stopSender.store(true);
            break;
        }

        log_tx_timing(session->client_id, packet, frame.enqueueNs,
                        dequeueNs, writeDoneNs, remainingQueueDepth, stats);
    }
}

void signal_handler(int) {
    shutdown_requested = true;
}

void shutdown_session_resources(const std::shared_ptr<ClientSession>& session) {
    if (!session) {
        return;
    }

    session->stopSender = true;
    session->queueCv.notify_all();

    if (session->senderThread.joinable()) {
        session->senderThread.join();
    }
}

void remove_client(int client_id) {
    std::shared_ptr<ClientSession> session;

    {
        std::lock_guard<std::mutex> lock(client_map_mutex);
        auto it = clients.find(client_id);
        if (it == clients.end()) {
            return;
        }

        session = it->second;
        clients.erase(it);
    }

    shutdown_session_resources(session);
}

void broadcast_to_other_clients(int sender_client_id, const std::vector<uint8_t>& packet) {
    std::vector<std::shared_ptr<ClientSession>> snapshot;

    {
        std::lock_guard<std::mutex> lock(client_map_mutex);
        for (const auto& [other_id, other_session] : clients) {
            if (other_id != sender_client_id) {
                snapshot.push_back(other_session);
            }
        }
    }

    for (const auto& other_session : snapshot) {
        enqueue_packet(other_session, packet, "broadcast-other");
    }
}

void broadcast_to_all_clients(const std::vector<uint8_t>& packet) {
    std::vector<std::shared_ptr<ClientSession>> snapshot;

    {
        std::lock_guard<std::mutex> lock(client_map_mutex);
        for (const auto& [other_id, other_session] : clients) {
            snapshot.push_back(other_session);
        }
    }

    for (const auto& other_session : snapshot) {
        enqueue_packet(other_session, packet, "broadcast-all");
    }
}

void cleanup_clients() {
    std::vector<std::shared_ptr<ClientSession>> sessions;

    {
        std::lock_guard<std::mutex> lock(client_map_mutex);
        for (auto& [id, session] : clients) {
            sessions.push_back(session);
        }
        clients.clear();
    }

    for (auto& session : sessions) {
        shutdown_session_resources(session);
    }
}

void handle_client(std::shared_ptr<ClientSession> session,
                   sockaddr_in addr) {
    const int client_id = session->client_id;
    SSL* ssl = session->ssl;
    const int fd = SSL_get_fd(ssl);
    int flag = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));

    timeval recvTimeout{};
    recvTimeout.tv_sec = 0;
    recvTimeout.tv_usec = 10000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &recvTimeout, sizeof(recvTimeout));

    timeval sendTimeout{};
    sendTimeout.tv_sec = 0;
    sendTimeout.tv_usec = 100000;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));

    char client_ip[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, &(addr.sin_addr), client_ip, INET_ADDRSTRLEN);
    const int client_port = ntohs(addr.sin_port);

    std::cout << "Client connected: ID=" << client_id
              << ", IP=" << client_ip
              << ", Port=" << client_port << std::endl;

    std::ostringstream oss;
    oss << std::setw(SERVER_ID_BYTES) << std::setfill('0') << client_id;
    const std::string client_id_bytes = oss.str();
    if (!ssl_write_all(ssl,
                       reinterpret_cast<const uint8_t*>(client_id_bytes.data()),
                       SERVER_ID_BYTES,
                       client_id)) {
        std::cerr << "[Server] Failed to send client ID to Client " << client_id << std::endl;
        remove_client(client_id);
        SSL_shutdown(ssl);
        SSL_free(ssl);
        if (fd >= 0) {
            close(fd);
        }
        return;
    }

    auto last_clock = std::chrono::steady_clock::now();

    uint32_t initialClockSequence = 0;
    uint64_t initialClocktimestamp_ns = 0;
    auto initialClockPacket = build_jr_clock_packet(
        initialClockSequence, initialClocktimestamp_ns);

    {
        std::lock_guard<std::mutex> lock(session->queueMutex);
        session->outboundQueue.push_back(
            QueuedFrame{std::move(initialClockPacket), monotonic_time_ns()});
        session->readyForBroadcasts.store(true, std::memory_order_release);
    }
    session->queueCv.notify_one();

    uint8_t buffer[BUFFER_SIZE];
    std::vector<uint8_t> receiveBuffer;

    while (!shutdown_requested.load()) {
        auto now = std::chrono::steady_clock::now();
        if (now - last_clock >= JR_CLOCK_INTERVAL) {
            const int64_t emitGapNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now - last_clock).count();
            uint32_t clockSequence = 0;
            uint64_t clocktimestamp_ns = 0;
            auto clockPacket = build_jr_clock_packet(clockSequence, clocktimestamp_ns);
            enqueue_packet(session, clockPacket, "jr-periodic");
            last_clock = now;
            if (kLogServerTiming) {
                std::ostringstream o;
                o << "[SRV_JR_EMIT] client=" << client_id
                  << " outerSeq=" << clockSequence
                  << " emitGapNs=" << emitGapNs
                  << " lateVsIntervalNs=" << (emitGapNs - 250'000'000LL);
                log_timing_line(o.str());
            }
        }

        const int ret = SSL_read(ssl, buffer, BUFFER_SIZE);
        const uint64_t readDoneNs = monotonic_time_ns();
        if (ret > 0) {
            receiveBuffer.insert(
                receiveBuffer.end(),
                buffer,
                buffer + ret);

            bool invalidRecord = false;

            while (receiveBuffer.size() >= 4) {
                const uint32_t rtpPacketLength =
                    (static_cast<uint32_t>(receiveBuffer[0]) << 24) |
                    (static_cast<uint32_t>(receiveBuffer[1]) << 16) |
                    (static_cast<uint32_t>(receiveBuffer[2]) << 8) |
                    static_cast<uint32_t>(receiveBuffer[3]);

                if (rtpPacketLength < 13 ||
                    rtpPacketLength > MAX_RTP_PACKET_SIZE) {
                    std::cerr
                        << "[Server] Invalid RTP packet length from client "
                        << client_id << ": " << rtpPacketLength
                        << std::endl;

                    invalidRecord = true;
                    break;
                }

                const std::size_t recordSize = 4 + rtpPacketLength;
                if (receiveBuffer.size() < recordSize) {
                    break;
                }

                const std::vector<uint8_t> rtpPacket(
                    receiveBuffer.begin() + 4,
                    receiveBuffer.begin() + recordSize);

                receiveBuffer.erase(
                    receiveBuffer.begin(),
                    receiveBuffer.begin() + recordSize);

                const uint32_t sequence = ++event_seq_counter;
                uint64_t timestamp_ns = 0;

                auto packet = build_framed_packet(
                    rtpPacket.data(),
                    static_cast<uint16_t>(rtpPacket.size()),
                    MIDI_FRAME_FLAGS_RTP,
                    sequence,
                    timestamp_ns);

                broadcast_to_other_clients(client_id, packet);
                log_rx_timing(client_id, sequence, timestamp_ns, readDoneNs, ret, rtpPacket);
            }

            if (invalidRecord) {
                break;
            }

            continue;
        }

        const int err = SSL_get_error(ssl, ret);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        if (err == SSL_ERROR_ZERO_RETURN) {
            std::cout << "[Server] Client " << client_id << " closed TLS session cleanly." << std::endl;
            break;
        }

        if (err == SSL_ERROR_SYSCALL && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        std::cerr << "[Server] SSL_read failed for Client " << client_id
                  << ": ret=" << ret
                  << " error=" << err << " (" << ssl_error_name(err) << ")"
                  << " errno=" << errno << std::endl;
        if (err == SSL_ERROR_SSL) {
            ERR_print_errors_fp(stderr);
        }
        break;
    }

    remove_client(client_id);

    SSL_shutdown(ssl);
    SSL_free(ssl);
    if (fd >= 0) {
        close(fd);
    }

    std::cout << "Client disconnected: ID=" << client_id
              << ", IP=" << client_ip
              << ", Port=" << client_port << std::endl;
              
} // handle_client

} // namespace

std::string trim(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }

    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::set<std::string> load_allowed_ips(const std::string& file_path) {
    std::set<std::string> allowed_ips;
    std::ifstream file(file_path);

    if (!file.is_open()) {
        LOG_ERROR("[Server] Failed to open allowed IP file: " << file_path);
        return allowed_ips;
    }

    std::string line;
    while (std::getline(file, line)) {
        line = trim(line);

        if (line.empty()) {
            continue;
        }

        if (line[0] == '#') {
            continue;
        }

        allowed_ips.insert(line);
    }

    return allowed_ips;
}

int main() {
    const std::string allowed_ips_file = "allowed_ips.txt";
    std::set<std::string> allowedIPs = load_allowed_ips(allowed_ips_file);
    std::cerr << "[Server] JR_CLOCK_AUTHORITY_ACTIVE intervalMs="
          << std::chrono::duration_cast<std::chrono::milliseconds>(JR_CLOCK_INTERVAL).count()
          << " driftPpmMode=static-0 monotonicTimestampLive=yes"
          << std::endl;

    if (allowedIPs.empty()) {
        LOG_ERROR("[Server] No allowed IPs loaded from " << allowed_ips_file);
        return 1;
    }

    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_all_algorithms();

    const SSL_METHOD* method = TLS_server_method();
    SSL_CTX* ctx = SSL_CTX_new(method);
    if (!ctx) {
        ERR_print_errors_fp(stderr);
        return 1;
    }

    if (SSL_CTX_use_certificate_file(ctx, CERT_FILE, SSL_FILETYPE_PEM) <= 0 ||
        SSL_CTX_use_PrivateKey_file(ctx, KEY_FILE, SSL_FILETYPE_PEM) <= 0) {
        ERR_print_errors_fp(stderr);
        SSL_CTX_free(ctx);
        return 1;
    }

    int sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sockfd < 0) {
        perror("Socket creation failed");
        SSL_CTX_free(ctx);
        return 1;
    }

    int opt = 1;
    setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(sockfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        perror("Bind failed");
        SSL_CTX_free(ctx);
        close(sockfd);
        return 1;
    }

    if (listen(sockfd, 5) < 0) {
        perror("Listen failed");
        SSL_CTX_free(ctx);
        close(sockfd);
        return 1;
    }

    std::cout << "Server listening on port " << PORT << std::endl;

    struct sigaction sa = {};
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    while (!shutdown_requested.load()) {
        sockaddr_in client_addr{};
        socklen_t len = sizeof(client_addr);
        int client_fd = accept(sockfd, reinterpret_cast<sockaddr*>(&client_addr), &len);
        if (client_fd < 0) {
            if (shutdown_requested.load()) {
                std::cout << "\nShutting down server...\n" << std::endl;
                break;
            }
            perror("Accept failed");
            continue;
        }

        char client_ip[INET_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET, &(client_addr.sin_addr), client_ip, INET_ADDRSTRLEN);
        if (allowedIPs.find(std::string(client_ip)) == allowedIPs.end()) {
            std::cerr << "Connection rejected from IP: " << client_ip << std::endl;
            close(client_fd);
            continue;
        }

        SSL* ssl = SSL_new(ctx);
        if (!ssl) {
            std::cerr << "Failed to create SSL object for client " << client_ip << std::endl;
            close(client_fd);
            continue;
        }
        SSL_set_fd(ssl, client_fd);
        if (SSL_accept(ssl) <= 0) {
            ERR_print_errors_fp(stderr);
            SSL_free(ssl);
            close(client_fd);
            continue;
        }

        const int client_id = ++client_id_counter;
        auto session = std::make_shared<ClientSession>();
        session->ssl = ssl;
        session->client_id = client_id;
        session->senderThread = std::thread(client_sender_loop, session);

        {
            std::lock_guard<std::mutex> lock(client_map_mutex);
            clients[client_id] = session;
        }

        std::thread(handle_client, session, client_addr).detach();
    }

    cleanup_clients();
    close(sockfd);
    SSL_CTX_free(ctx);
    return 0;
}