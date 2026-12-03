#include <nimblefix/ha_replication.hpp>

#include "../store/crc32c.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace nimblefix::ha {

namespace {

constexpr std::array<unsigned char, 4> kWireMagic{'N', 'F', 'H', 'A'};
constexpr std::uint16_t kWireVersion = 1;
constexpr std::size_t kFrameHeaderBytes = 24;
constexpr std::size_t kFrameCrcOffset = 12;
constexpr std::uint32_t kMaxFrameBodyBytes = 16U * 1024U * 1024U;

constexpr std::array<unsigned char, 8> kCheckpointMagic{'N', 'F', 'X', 'C', 'K', 'P', '2', 0};
constexpr std::size_t kCheckpointFixedSize = 128;
constexpr std::size_t kCheckpointCrcOffset = 12;

enum class FrameType : std::uint16_t {
    hello = 1,
    hello_ack = 2,
    record = 3,
    ack = 4,
    heartbeat = 5,
    retention = 6,
};

void put_u16(unsigned char* dst, std::uint16_t v) noexcept {
    dst[0] = static_cast<unsigned char>(v & 0xffU);
    dst[1] = static_cast<unsigned char>((v >> 8U) & 0xffU);
}

void put_u32(unsigned char* dst, std::uint32_t v) noexcept {
    dst[0] = static_cast<unsigned char>(v & 0xffU);
    dst[1] = static_cast<unsigned char>((v >> 8U) & 0xffU);
    dst[2] = static_cast<unsigned char>((v >> 16U) & 0xffU);
    dst[3] = static_cast<unsigned char>((v >> 24U) & 0xffU);
}

void put_u64(unsigned char* dst, std::uint64_t v) noexcept {
    for (std::size_t i = 0; i < 8; ++i) {
        dst[i] = static_cast<unsigned char>((v >> (i * 8U)) & 0xffU);
    }
}

[[nodiscard]] std::uint16_t get_u16(const unsigned char* src) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(src[0]) |
                                      (static_cast<std::uint16_t>(src[1]) << 8U));
}

[[nodiscard]] std::uint32_t get_u32(const unsigned char* src) noexcept {
    return static_cast<std::uint32_t>(src[0]) |
           (static_cast<std::uint32_t>(src[1]) << 8U) |
           (static_cast<std::uint32_t>(src[2]) << 16U) |
           (static_cast<std::uint32_t>(src[3]) << 24U);
}

[[nodiscard]] std::uint64_t get_u64(const unsigned char* src) noexcept {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        v |= static_cast<std::uint64_t>(src[i]) << (i * 8U);
    }
    return v;
}

[[nodiscard]] std::uint32_t compute_frame_crc(const unsigned char* bytes, std::size_t size) noexcept {
    return store::crc32c_with_hole(bytes, size, kFrameCrcOffset, sizeof(std::uint32_t));
}

void encode_frame(FrameType type,
                  std::uint64_t stream_seq,
                  std::span<const unsigned char> body,
                  std::vector<unsigned char>& out) {
    out.resize(kFrameHeaderBytes + body.size());
    std::memcpy(out.data(), kWireMagic.data(), kWireMagic.size());
    put_u16(out.data() + 4, kWireVersion);
    put_u16(out.data() + 6, static_cast<std::uint16_t>(type));
    put_u32(out.data() + 8, static_cast<std::uint32_t>(body.size()));
    put_u32(out.data() + 12, 0);
    put_u64(out.data() + 16, stream_seq);
    if (!body.empty()) {
        std::memcpy(out.data() + kFrameHeaderBytes, body.data(), body.size());
    }
    const std::uint32_t crc = compute_frame_crc(out.data(), out.size());
    put_u32(out.data() + kFrameCrcOffset, crc);
}

void configure_socket(int fd) noexcept {
    int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

[[nodiscard]] bool send_all_nonblocking(int fd,
                                        const unsigned char* data,
                                        std::size_t size,
                                        const std::atomic<bool>& stop_flag,
                                        std::uint32_t timeout_ms = 5000) noexcept {
    std::size_t sent = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (sent < size) {
        if (stop_flag.load(std::memory_order_acquire)) return false;
        const ssize_t n = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            const int pr = ::poll(&pfd, 1, 20);
            if (pr < 0 && errno != EINTR) return false;
            if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
            continue;
        }
        return false;
    }
    return true;
}

struct PrimaryRetentionWatermark {
    std::uint64_t generation{};
    std::uint32_t epoch{1};
    std::uint64_t lowest_outbound_seq{1};
    RecordId lowest_retained_record_id{0};
    std::uint64_t completed_inbound_seq{0};
    bool valid{false};
};

struct CheckpointStatCache {
    ino_t ino{};
    off_t size{};
    std::int64_t mtime_sec{};
    std::int64_t mtime_nsec{};
    bool valid{false};
};

// Lock-free O_RDONLY reader for Primary's atomically-renamed `<journal_path>.ckp` file.
// Uses stat() inode/mtime caching to avoid redundant file reads when unchanged.
[[nodiscard]] bool poll_primary_checkpoint_retention(const std::string& ckp_path,
                                                     CheckpointStatCache& cache,
                                                     std::vector<unsigned char>& scratch,
                                                     PrimaryRetentionWatermark& out) noexcept {
    struct stat st{};
    if (::stat(ckp_path.c_str(), &st) != 0 || st.st_size < static_cast<off_t>(kCheckpointFixedSize) ||
        st.st_size > 16 * 1024 * 1024) {
        return false;
    }
    if (cache.valid && cache.ino == st.st_ino && cache.size == st.st_size &&
        cache.mtime_sec == static_cast<std::int64_t>(st.st_mtim.tv_sec) &&
        cache.mtime_nsec == static_cast<std::int64_t>(st.st_mtim.tv_nsec)) {
        return false;
    }
    const int fd = ::open(ckp_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat fst{};
    if (::fstat(fd, &fst) != 0 || fst.st_size < static_cast<off_t>(kCheckpointFixedSize) ||
        fst.st_size > 16 * 1024 * 1024) {
        ::close(fd);
        return false;
    }
    try {
        scratch.resize(static_cast<std::size_t>(fst.st_size));
    } catch (...) {
        ::close(fd);
        return false;
    }
    std::size_t got = 0;
    while (got < scratch.size()) {
        const ssize_t n = ::read(fd, scratch.data() + got, scratch.size() - got);
        if (n > 0) {
            got += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        ::close(fd);
        return false;
    }
    ::close(fd);

    if (std::memcmp(scratch.data(), kCheckpointMagic.data(), kCheckpointMagic.size()) != 0 ||
        get_u32(scratch.data() + 8) != 2U) {
        return false;
    }
    const std::uint32_t wire_crc = get_u32(scratch.data() + kCheckpointCrcOffset);
    const std::uint32_t calc_crc =
        store::crc32c_with_hole(scratch.data(), scratch.size(), kCheckpointCrcOffset, sizeof(std::uint32_t));
    if (wire_crc != calc_crc) return false;

    cache.ino = fst.st_ino;
    cache.size = fst.st_size;
    cache.mtime_sec = static_cast<std::int64_t>(fst.st_mtim.tv_sec);
    cache.mtime_nsec = static_cast<std::int64_t>(fst.st_mtim.tv_nsec);
    cache.valid = true;

    out.generation = get_u64(scratch.data() + 16);
    out.lowest_outbound_seq = get_u64(scratch.data() + 68);
    out.lowest_retained_record_id = get_u64(scratch.data() + 76);
    out.epoch = get_u32(scratch.data() + 92);
    out.completed_inbound_seq = get_u64(scratch.data() + 96);
    out.valid = true;
    return true;
}

struct DecodedFrame {
    FrameType type{};
    std::uint64_t stream_seq{};
    std::vector<unsigned char> body{};
};

// Nonblocking incremental frame reader for a TCP socket.
class FrameReader {
public:
    void reset() noexcept {
        buf_.clear();
        read_pos_ = 0;
    }

    [[nodiscard]] Status poll_frame(int fd, DecodedFrame& out) noexcept {
        try {
            if (try_pop_frame(out)) return Status::success();
            std::array<unsigned char, 16384> tmp{};
            for (int reads = 0; reads < 8; ++reads) {
                const ssize_t n = ::recv(fd, tmp.data(), tmp.size(), 0);
                if (n > 0) {
                    buf_.insert(buf_.end(), tmp.data(), tmp.data() + n);
                    if (try_pop_frame(out)) return Status::success();
                    continue;
                }
                if (n == 0) return Status{ErrorCode::connection_closed};
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                return Status{ErrorCode::io_error};
            }
            return try_pop_frame(out) ? Status::success() : Status{ErrorCode::need_more};
        } catch (...) {
            return Status{ErrorCode::capacity_exceeded};
        }
    }

private:
    [[nodiscard]] bool try_pop_frame(DecodedFrame& out) {
        const std::size_t avail = buf_.size() - read_pos_;
        if (avail < kFrameHeaderBytes) return false;
        const unsigned char* hdr = buf_.data() + read_pos_;
        if (std::memcmp(hdr, kWireMagic.data(), kWireMagic.size()) != 0 ||
            get_u16(hdr + 4) != kWireVersion) {
            throw std::runtime_error("bad magic/version");
        }
        const std::uint16_t raw_type = get_u16(hdr + 6);
        const std::uint32_t body_len = get_u32(hdr + 8);
        if (body_len > kMaxFrameBodyBytes) {
            throw std::runtime_error("frame too large");
        }
        const std::size_t total = kFrameHeaderBytes + static_cast<std::size_t>(body_len);
        if (avail < total) return false;

        const std::uint32_t wire_crc = get_u32(hdr + kFrameCrcOffset);
        const std::uint32_t calc_crc = compute_frame_crc(hdr, total);
        if (wire_crc != calc_crc) {
            throw std::runtime_error("crc mismatch");
        }

        out.type = static_cast<FrameType>(raw_type);
        out.stream_seq = get_u64(hdr + 16);
        out.body.assign(hdr + kFrameHeaderBytes, hdr + total);
        read_pos_ += total;
        if (read_pos_ == buf_.size()) {
            buf_.clear();
            read_pos_ = 0;
        } else if (read_pos_ >= 65536) {
            buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(read_pos_));
            read_pos_ = 0;
        }
        return true;
    }

    std::vector<unsigned char> buf_{};
    std::size_t read_pos_{0};
};

[[nodiscard]] Status bind_listen_socket(const std::string& host,
                                        std::uint16_t port,
                                        int& out_fd,
                                        TcpEndpoint& out_bound) noexcept {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    const std::string port_str = std::to_string(port);
    struct addrinfo* res = nullptr;
    const char* node = host.empty() ? nullptr : host.c_str();
    if (::getaddrinfo(node, port_str.c_str(), &hints, &res) != 0 || res == nullptr) {
        return Status{ErrorCode::invalid_config};
    }

    int fd = -1;
    for (auto* p = res; p != nullptr; p = p->ai_next) {
        fd = ::socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol);
        if (fd < 0) continue;
        int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (::bind(fd, p->ai_addr, p->ai_addrlen) == 0 && ::listen(fd, 8) == 0) {
            break;
        }
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0) return Status{ErrorCode::io_error};

    configure_socket(fd);

    struct sockaddr_storage ss{};
    socklen_t slen = sizeof(ss);
    if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&ss), &slen) != 0) {
        ::close(fd);
        return Status{ErrorCode::io_error};
    }
    char ipbuf[INET6_ADDRSTRLEN]{};
    if (ss.ss_family == AF_INET) {
        const auto* sa = reinterpret_cast<const struct sockaddr_in*>(&ss);
        (void)::inet_ntop(AF_INET, &sa->sin_addr, ipbuf, sizeof(ipbuf));
        out_bound.host = ipbuf;
        out_bound.port = ntohs(sa->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        const auto* sa6 = reinterpret_cast<const struct sockaddr_in6*>(&ss);
        (void)::inet_ntop(AF_INET6, &sa6->sin6_addr, ipbuf, sizeof(ipbuf));
        out_bound.host = ipbuf;
        out_bound.port = ntohs(sa6->sin6_port);
    }
    out_fd = fd;
    return Status::success();
}

[[nodiscard]] int connect_tcp(const TcpEndpoint& ep,
                              std::uint32_t timeout_ms,
                              const std::atomic<bool>& stop_flag) noexcept {
    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    const std::string port_str = std::to_string(ep.port);
    struct addrinfo* res = nullptr;
    if (::getaddrinfo(ep.host.c_str(), port_str.c_str(), &hints, &res) != 0 || res == nullptr) {
        return -1;
    }

    int fd = -1;
    for (auto* p = res; p != nullptr && !stop_flag.load(std::memory_order_acquire); p = p->ai_next) {
        fd = ::socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, p->ai_protocol);
        if (fd < 0) continue;
        const int rc = ::connect(fd, p->ai_addr, p->ai_addrlen);
        if (rc == 0) {
            configure_socket(fd);
            break;
        }
        if (errno == EINPROGRESS) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            bool connected = false;
            while (!stop_flag.load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < deadline) {
                struct pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLOUT;
                const int pr = ::poll(&pfd, 1, 25);
                if (pr > 0) {
                    int so_err = 0;
                    socklen_t len = sizeof(so_err);
                    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                        connected = true;
                    }
                    break;
                }
                if (pr < 0 && errno != EINTR) break;
            }
            if (connected) {
                configure_socket(fd);
                break;
            }
        }
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    return fd;
}

[[nodiscard]] bool cursor_at_least(std::uint32_t cur_epoch,
                                   std::uint64_t cur_seq,
                                   std::uint32_t target_epoch,
                                   std::uint64_t target_seq) noexcept {
    if (cur_epoch > target_epoch) return true;
    return cur_epoch == target_epoch && cur_seq >= target_seq;
}

} // namespace

// ============================================================================
// Path & Key Helpers
// ============================================================================

std::string session_key(FixVersion version,
                        std::string_view local_comp_id,
                        std::string_view remote_comp_id,
                        std::string_view qualifier) {
    return make_session_key(version, local_comp_id, remote_comp_id, qualifier);
}

std::filesystem::path session_journal_path(const std::filesystem::path& storage_directory,
                                           std::string_view key) {
    std::string hex_key;
    hex_key.reserve(key.size() * 2);
    constexpr char digits[] = "0123456789abcdef";
    for (const unsigned char ch : key) {
        hex_key.push_back(digits[ch >> 4U]);
        hex_key.push_back(digits[ch & 0x0fU]);
    }
    std::filesystem::path dir = storage_directory / "sessions";
    for (std::size_t offset = 0; offset < hex_key.size(); offset += 64) {
        dir /= hex_key.substr(offset, std::min<std::size_t>(64, hex_key.size() - offset));
    }
    return dir / "session.nfxj";
}

// ============================================================================
// JournalReplicationPrimary
// ============================================================================

struct JournalReplicationPrimary::Impl {
    PrimaryReplicationConfig config{};
    int listen_fd{-1};
    int wake_fd{-1};
    TcpEndpoint bound{};
    std::atomic<bool> stop_flag{false};
    std::thread worker{};

    mutable std::mutex mu{};
    mutable std::condition_variable cv{};
    PrimaryReplicationStatus st{};
    std::uint64_t barrier_requested{0};
    std::uint64_t barrier_completed{0};
    RecordId barrier_target_id{0};

    ~Impl() { stop(); }

    void wake_worker() const noexcept {
        if (wake_fd >= 0) {
            const std::uint64_t one = 1;
            const ssize_t r = ::write(wake_fd, &one, sizeof(one));
            (void)r;
        }
    }

    void stop() noexcept {
        stop_flag.store(true, std::memory_order_release);
        wake_worker();
        cv.notify_all();
        if (worker.joinable()) worker.join();
        if (listen_fd >= 0) {
            ::close(listen_fd);
            listen_fd = -1;
        }
        if (wake_fd >= 0) {
            ::close(wake_fd);
            wake_fd = -1;
        }
        std::lock_guard lock(mu);
        st.running = false;
        st.standby_connected = false;
    }

    void run_loop() noexcept {
        struct ClientConn {
            int fd{-1};
            bool handshake_done{false};
            std::uint32_t standby_hello_epoch{1};
            std::uint64_t standby_hello_next_in{1};
            std::uint64_t standby_hello_next_out{1};
            std::uint64_t standby_hello_completed_in{0};
            std::uint64_t stream_seq{0};
            bool sent_initial_sync_hb{false};
            std::uint32_t sent_ret_epoch{0};
            std::uint64_t sent_ret_out{0};
            std::uint64_t sent_ret_comp_in{0};
            std::uint32_t current_epoch{1};
            std::optional<JournalTailer> tailer{};
            std::map<RecordId, std::uint64_t> inbound_id_to_seq{};
            FrameReader reader{};
            std::chrono::steady_clock::time_point last_tx{};

            void prune_inbound_map(RecordId floor_id, std::uint64_t completed_in_seq) noexcept {
                if (floor_id > 0 && !inbound_id_to_seq.empty()) {
                    inbound_id_to_seq.erase(
                        inbound_id_to_seq.begin(), inbound_id_to_seq.lower_bound(floor_id));
                }
                if (completed_in_seq > 0) {
                    while (!inbound_id_to_seq.empty() &&
                           inbound_id_to_seq.begin()->second <= completed_in_seq) {
                        inbound_id_to_seq.erase(inbound_id_to_seq.begin());
                    }
                }
            }

            void close_conn() noexcept {
                if (fd >= 0) {
                    ::close(fd);
                    fd = -1;
                }
                handshake_done = false;
                sent_initial_sync_hb = false;
                sent_ret_epoch = 0;
                sent_ret_out = 0;
                sent_ret_comp_in = 0;
                current_epoch = 1;
                tailer.reset();
                inbound_id_to_seq.clear();
                reader.reset();
            }
        } client{};

        std::vector<unsigned char> body;
        std::vector<unsigned char> frame;
        std::vector<unsigned char> ckp_scratch;
        CheckpointStatCache ckp_cache{};
        PrimaryRetentionWatermark primary_ret{};

        const std::string journal_path_str = config.journal_path.string();
        const std::string ckp_path_str = journal_path_str + ".ckp";
        std::string resolved_key = config.session_key;

        auto open_tailer = [&](std::optional<JournalTailer>& out) -> bool {
            if (!std::filesystem::exists(journal_path_str)) return false;
            JournalTailerConfig tcfg{};
            tcfg.path = journal_path_str;
            tcfg.session_key = resolved_key;
            tcfg.start = JournalTailStart::beginning;
            tcfg.verify_crc = config.verify_crc;
            auto opened = JournalTailer::open(tcfg);
            if (!opened.ok()) return false;
            if (resolved_key.empty()) resolved_key = std::string{opened.value().session_key()};
            out.emplace(std::move(opened).value());
            return true;
        };

        auto disconnect_client = [&](Status reason) {
            client.close_conn();
            {
                std::lock_guard lock(mu);
                st.standby_connected = false;
                st.tracked_inbound_dependencies = 0;
                if (!reason.ok()) st.last_error = reason;
            }
            cv.notify_all();
        };

        auto maybe_send_retention = [&]() -> bool {
            if (client.fd < 0 || !client.handshake_done) return true;
            (void)poll_primary_checkpoint_retention(ckp_path_str, ckp_cache, ckp_scratch, primary_ret);
            if (!primary_ret.valid) return true;
            if (primary_ret.epoch == client.current_epoch) {
                client.prune_inbound_map(primary_ret.lowest_retained_record_id,
                                         primary_ret.completed_inbound_seq);
            } else if (primary_ret.epoch > client.current_epoch) {
                client.prune_inbound_map(primary_ret.lowest_retained_record_id, 0);
            }
            {
                std::lock_guard lock(mu);
                st.tracked_inbound_dependencies = client.inbound_id_to_seq.size();
            }
            const bool advanced =
                primary_ret.epoch > client.sent_ret_epoch ||
                (primary_ret.epoch == client.sent_ret_epoch &&
                 (primary_ret.lowest_outbound_seq > client.sent_ret_out ||
                  primary_ret.completed_inbound_seq > client.sent_ret_comp_in));
            if (!advanced) return true;
            body.resize(24);
            put_u32(body.data(), primary_ret.epoch);
            put_u32(body.data() + 4, 0);
            put_u64(body.data() + 8, primary_ret.lowest_outbound_seq);
            put_u64(body.data() + 16, primary_ret.completed_inbound_seq);
            encode_frame(FrameType::retention, client.stream_seq, body, frame);
            if (!send_all_nonblocking(client.fd, frame.data(), frame.size(), stop_flag)) {
                disconnect_client(Status{ErrorCode::connection_closed});
                return false;
            }
            client.sent_ret_epoch = primary_ret.epoch;
            client.sent_ret_out = primary_ret.lowest_outbound_seq;
            client.sent_ret_comp_in = primary_ret.completed_inbound_seq;
            client.last_tx = std::chrono::steady_clock::now();
            return true;
        };

        while (!stop_flag.load(std::memory_order_acquire)) {
            std::array<struct pollfd, 3> pfds{};
            nfds_t nfds = 0;
            pfds[nfds++] = pollfd{listen_fd, POLLIN, 0};
            pfds[nfds++] = pollfd{wake_fd, POLLIN, 0};
            if (client.fd >= 0) {
                pfds[nfds++] = pollfd{client.fd, POLLIN, 0};
            }

            std::uint64_t pending_req = 0;
            {
                std::lock_guard lock(mu);
                if (barrier_completed < barrier_requested) pending_req = barrier_requested;
            }

            const int wait_ms =
                pending_req != 0
                    ? 0
                    : (client.fd >= 0 && client.handshake_done
                           ? static_cast<int>(std::max<std::uint32_t>(1U, config.poll_interval_ms))
                           : 15);
            const int pr = ::poll(pfds.data(), nfds, wait_ms);
            if (pr < 0 && errno != EINTR) break;

            // Drain wake_fd if signaled.
            if (pr > 0 && (pfds[1].revents & POLLIN)) {
                std::uint64_t sink = 0;
                while (::read(wake_fd, &sink, sizeof(sink)) > 0) {}
            }

            // Capture latest barrier request AFTER draining wake_fd so any record committed
            // prior to wait_caught_up() is guaranteed to be seen in the scan below.
            std::uint64_t active_barrier_req = 0;
            {
                std::lock_guard lock(mu);
                if (barrier_completed < barrier_requested) active_barrier_req = barrier_requested;
            }

            // 1. Accept incoming Standby connection (replaces any previous stale Standby).
            if (pr > 0 && (pfds[0].revents & POLLIN)) {
                const int accepted = ::accept4(listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (accepted >= 0) {
                    if (client.fd >= 0) disconnect_client(Status::success());
                    configure_socket(accepted);
                    client.fd = accepted;
                    client.last_tx = std::chrono::steady_clock::now();
                }
            }

            // 2. Read incoming frames from Standby (Hello or Ack).
            if (client.fd >= 0) {
                for (;;) {
                    DecodedFrame incoming{};
                    const Status rs = client.reader.poll_frame(client.fd, incoming);
                    if (rs.code == ErrorCode::need_more) break;
                    if (!rs.ok()) {
                        disconnect_client(rs);
                        break;
                    }
                    if (!client.handshake_done) {
                        if (incoming.type != FrameType::hello || incoming.body.size() < 36) {
                            disconnect_client(Status{ErrorCode::protocol_error});
                            break;
                        }
                        const std::uint32_t s_ep = get_u32(incoming.body.data());
                        const std::uint64_t s_next_in = get_u64(incoming.body.data() + 8);
                        const std::uint64_t s_next_out = get_u64(incoming.body.data() + 16);
                        const std::uint64_t s_comp_in = get_u64(incoming.body.data() + 24);
                        const std::uint32_t klen = get_u32(incoming.body.data() + 32);
                        if (incoming.body.size() != 36U + klen) {
                            disconnect_client(Status{ErrorCode::protocol_error});
                            break;
                        }
                        const std::string standby_key(
                            reinterpret_cast<const char*>(incoming.body.data() + 36), klen);

                        (void)open_tailer(client.tailer);
                        if (!resolved_key.empty() && !standby_key.empty() && resolved_key != standby_key) {
                            body.resize(28);
                            put_u32(body.data(), static_cast<std::uint32_t>(ErrorCode::identity_mismatch));
                            put_u32(body.data() + 4, 1);
                            put_u64(body.data() + 8, 1);
                            put_u64(body.data() + 16, 1);
                            put_u32(body.data() + 24, 0);
                            encode_frame(FrameType::hello_ack, 0, body, frame);
                            (void)send_all_nonblocking(client.fd, frame.data(), frame.size(), stop_flag, 1000);
                            disconnect_client(Status{ErrorCode::identity_mismatch});
                            break;
                        }
                        if (resolved_key.empty()) resolved_key = standby_key;

                        client.standby_hello_epoch = s_ep;
                        client.standby_hello_next_in = s_next_in;
                        client.standby_hello_next_out = s_next_out;
                        client.standby_hello_completed_in = s_comp_in;

                        body.resize(28 + resolved_key.size());
                        put_u32(body.data(), 0);
                        put_u32(body.data() + 4, st.primary_epoch);
                        put_u64(body.data() + 8, 1);
                        put_u64(body.data() + 16, 1);
                        put_u32(body.data() + 24, static_cast<std::uint32_t>(resolved_key.size()));
                        if (!resolved_key.empty()) {
                            std::memcpy(body.data() + 28, resolved_key.data(), resolved_key.size());
                        }
                        encode_frame(FrameType::hello_ack, 0, body, frame);
                        if (!send_all_nonblocking(client.fd, frame.data(), frame.size(), stop_flag)) {
                            disconnect_client(Status{ErrorCode::connection_closed});
                            break;
                        }
                        client.handshake_done = true;
                        client.last_tx = std::chrono::steady_clock::now();
                        {
                            std::lock_guard lock(mu);
                            st.standby_connected = true;
                            st.acked_epoch = s_ep;
                            st.acked_inbound_seq = s_next_in > 0 ? s_next_in - 1 : 0;
                            st.acked_outbound_seq = s_next_out > 0 ? s_next_out - 1 : 0;
                            st.acked_completed_inbound_seq = s_comp_in;
                            st.last_error = Status::success();
                        }
                        cv.notify_all();
                    } else if (incoming.type == FrameType::ack && incoming.body.size() >= 48) {
                        const std::uint32_t a_ep = get_u32(incoming.body.data());
                        const RecordId a_src_id = get_u64(incoming.body.data() + 8);
                        const std::uint64_t a_in = get_u64(incoming.body.data() + 16);
                        const std::uint64_t a_out = get_u64(incoming.body.data() + 24);
                        const std::uint64_t a_comp = get_u64(incoming.body.data() + 32);
                        const std::uint64_t a_cnt = get_u64(incoming.body.data() + 40);
                        {
                            std::lock_guard lock(mu);
                            st.acked_epoch = a_ep;
                            if (a_src_id > st.acked_source_record_id) {
                                st.acked_source_record_id = a_src_id;
                            }
                            st.acked_inbound_seq = a_in;
                            st.acked_outbound_seq = a_out;
                            st.acked_completed_inbound_seq = a_comp;
                            st.acked_records = a_cnt;
                        }
                        cv.notify_all();
                    }
                }
            }

            // 3. Push any Primary retention watermark advancement BEFORE streaming new records
            //    so Standby reclaims sealed segments in lockstep with Primary.
            if (client.fd >= 0 && client.handshake_done) {
                if (!maybe_send_retention()) continue;
            }

            // 4. Stream incremental .nfxj records from Primary's lock-free JournalTailer to Standby.
            if (client.fd >= 0 && client.handshake_done) {
                if (!client.tailer.has_value()) {
                    (void)open_tailer(client.tailer);
                }
                if (client.tailer.has_value()) {
                    bool saw_head = false;
                    bool sent_any_in_pass = false;
                    for (int batch = 0; batch < 1024; ++batch) {
                        JournalRecord rec{};
                        const Status ts = client.tailer->next(rec);
                        if (ts.code == ErrorCode::need_more) {
                            saw_head = true;
                            break;
                        }
                        if (!ts.ok()) {
                            std::lock_guard lock(mu);
                            st.last_error = ts;
                            break;
                        }

                        // Refresh Primary retention floor before streaming each record when updated.
                        if (!maybe_send_retention()) break;

                        std::uint64_t dep_seq = 0;
                        if (rec.kind == RecordKind::inbound) {
                            client.current_epoch = rec.epoch;
                            client.inbound_id_to_seq[rec.id] = rec.seq;
                        } else if (rec.kind == RecordKind::epoch_reset) {
                            client.current_epoch = rec.epoch + 1U;
                            client.inbound_id_to_seq.clear();
                        } else if (rec.dependency != 0) {
                            const auto dit = client.inbound_id_to_seq.find(rec.dependency);
                            if (dit != client.inbound_id_to_seq.end()) {
                                dep_seq = dit->second;
                            } else if (rec.kind == RecordKind::delivery) {
                                dep_seq = rec.seq;
                            }
                            if (rec.kind == RecordKind::delivery) {
                                client.inbound_id_to_seq.erase(rec.dependency);
                            }
                        }
                        if (primary_ret.valid && primary_ret.epoch == client.current_epoch) {
                            client.prune_inbound_map(primary_ret.lowest_retained_record_id,
                                                     primary_ret.completed_inbound_seq);
                        }

                        const std::uint32_t post_epoch =
                            (rec.kind == RecordKind::epoch_reset) ? (rec.epoch + 1U) : rec.epoch;
                        {
                            std::lock_guard lock(mu);
                            st.primary_epoch = std::max(st.primary_epoch, post_epoch);
                            st.tracked_inbound_dependencies = client.inbound_id_to_seq.size();
                            if (rec.id > st.latest_source_record_id) {
                                st.latest_source_record_id = rec.id;
                            }
                        }

                        bool skip = false;
                        if (rec.epoch < client.standby_hello_epoch) {
                            skip = true;
                        } else if (rec.epoch == client.standby_hello_epoch) {
                            if (rec.kind == RecordKind::inbound && rec.seq < client.standby_hello_next_in) {
                                skip = true;
                            } else if (rec.kind == RecordKind::outbound && rec.seq < client.standby_hello_next_out) {
                                skip = true;
                            } else if (rec.kind == RecordKind::delivery && rec.seq <= client.standby_hello_completed_in) {
                                skip = true;
                            }
                        }
                        if (skip) continue;

                        body.resize(52 + rec.payload.size());
                        body[0] = static_cast<unsigned char>(rec.kind);
                        body[1] = 0;
                        body[2] = 0;
                        body[3] = 0;
                        put_u32(body.data() + 4, rec.epoch);
                        put_u64(body.data() + 8, rec.id);
                        put_u64(body.data() + 16, rec.seq);
                        put_u64(body.data() + 24, rec.receipt);
                        put_u64(body.data() + 32, dep_seq);
                        put_u64(body.data() + 40, rec.next_seq);
                        put_u32(body.data() + 48, static_cast<std::uint32_t>(rec.payload.size()));
                        if (!rec.payload.empty()) {
                            std::memcpy(body.data() + 52, rec.payload.data(), rec.payload.size());
                        }
                        ++client.stream_seq;
                        encode_frame(FrameType::record, client.stream_seq, body, frame);
                        if (!send_all_nonblocking(client.fd, frame.data(), frame.size(), stop_flag)) {
                            disconnect_client(Status{ErrorCode::connection_closed});
                            break;
                        }
                        sent_any_in_pass = true;
                        client.last_tx = std::chrono::steady_clock::now();
                        {
                            std::lock_guard lock(mu);
                            ++st.replicated_records;
                        }
                    }

                    if (saw_head && client.fd >= 0) {
                        RecordId head_id = 0;
                        {
                            std::lock_guard lock(mu);
                            head_id = st.latest_source_record_id;
                            if (active_barrier_req > barrier_completed) {
                                barrier_target_id = head_id;
                                barrier_completed = active_barrier_req;
                            }
                        }
                        const auto now = std::chrono::steady_clock::now();
                        const bool due_hb =
                            !client.sent_initial_sync_hb ||
                            (active_barrier_req != 0 && !sent_any_in_pass) ||
                            (now - client.last_tx >= std::chrono::milliseconds(
                                                         std::max<std::uint32_t>(50U, config.heartbeat_interval_ms)));
                        if (due_hb) {
                            body.resize(8);
                            put_u64(body.data(), head_id);
                            encode_frame(FrameType::heartbeat, client.stream_seq, body, frame);
                            if (!send_all_nonblocking(client.fd, frame.data(), frame.size(), stop_flag)) {
                                disconnect_client(Status{ErrorCode::connection_closed});
                            } else {
                                client.sent_initial_sync_hb = true;
                                client.last_tx = now;
                            }
                        }
                        cv.notify_all();
                    }
                }
            }
        }
        client.close_conn();
    }
};

JournalReplicationPrimary::JournalReplicationPrimary() noexcept = default;
JournalReplicationPrimary::JournalReplicationPrimary(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

JournalReplicationPrimary::JournalReplicationPrimary(JournalReplicationPrimary&&) noexcept = default;
JournalReplicationPrimary& JournalReplicationPrimary::operator=(JournalReplicationPrimary&&) noexcept = default;
JournalReplicationPrimary::~JournalReplicationPrimary() = default;

Result<JournalReplicationPrimary> JournalReplicationPrimary::start(
    PrimaryReplicationConfig config) noexcept {
    try {
        if (config.journal_path.empty()) return Status{ErrorCode::invalid_config};
        auto impl = std::make_unique<Impl>();
        impl->config = std::move(config);
        impl->wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (impl->wake_fd < 0) return Status{ErrorCode::io_error};
        const Status bound_st = bind_listen_socket(
            impl->config.bind_host, impl->config.bind_port, impl->listen_fd, impl->bound);
        if (!bound_st.ok()) return bound_st;
        impl->st.running = true;
        Impl* raw = impl.get();
        impl->worker = std::thread([raw]() noexcept { raw->run_loop(); });
        return JournalReplicationPrimary{std::move(impl)};
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

void JournalReplicationPrimary::stop() noexcept {
    if (impl_) impl_->stop();
}

TcpEndpoint JournalReplicationPrimary::bound_endpoint() const noexcept {
    return impl_ ? impl_->bound : TcpEndpoint{};
}

ReplicationMode JournalReplicationPrimary::mode() const noexcept {
    return impl_ ? impl_->config.mode : ReplicationMode::async;
}

PrimaryReplicationStatus JournalReplicationPrimary::status() const noexcept {
    if (!impl_) return {};
    std::lock_guard lock(impl_->mu);
    return impl_->st;
}

Status JournalReplicationPrimary::wait_replicated_outbound(std::uint32_t epoch,
                                                           std::uint64_t outbound_seq,
                                                           std::uint32_t timeout_ms) const noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    std::unique_lock lock(impl_->mu);
    if (cursor_at_least(impl_->st.acked_epoch, impl_->st.acked_outbound_seq, epoch, outbound_seq)) {
        return Status::success();
    }
    impl_->wake_worker();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const bool ok = impl_->cv.wait_until(lock, deadline, [&] {
        if (impl_->stop_flag.load(std::memory_order_acquire)) return true;
        return cursor_at_least(impl_->st.acked_epoch, impl_->st.acked_outbound_seq, epoch, outbound_seq);
    });
    if (cursor_at_least(impl_->st.acked_epoch, impl_->st.acked_outbound_seq, epoch, outbound_seq)) {
        return Status::success();
    }
    if (impl_->stop_flag.load(std::memory_order_acquire)) return Status{ErrorCode::engine_stopped};
    return ok ? Status::success() : Status{ErrorCode::write_stalled};
}

Status JournalReplicationPrimary::wait_replicated_inbound(std::uint32_t epoch,
                                                          std::uint64_t inbound_seq,
                                                          std::uint32_t timeout_ms) const noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    std::unique_lock lock(impl_->mu);
    if (cursor_at_least(impl_->st.acked_epoch, impl_->st.acked_inbound_seq, epoch, inbound_seq)) {
        return Status::success();
    }
    impl_->wake_worker();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const bool ok = impl_->cv.wait_until(lock, deadline, [&] {
        if (impl_->stop_flag.load(std::memory_order_acquire)) return true;
        return cursor_at_least(impl_->st.acked_epoch, impl_->st.acked_inbound_seq, epoch, inbound_seq);
    });
    if (cursor_at_least(impl_->st.acked_epoch, impl_->st.acked_inbound_seq, epoch, inbound_seq)) {
        return Status::success();
    }
    if (impl_->stop_flag.load(std::memory_order_acquire)) return Status{ErrorCode::engine_stopped};
    return ok ? Status::success() : Status{ErrorCode::write_stalled};
}

Status JournalReplicationPrimary::wait_replicated_record(RecordId source_id,
                                                         std::uint32_t timeout_ms) const noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    std::unique_lock lock(impl_->mu);
    if (impl_->st.acked_source_record_id >= source_id) return Status::success();
    impl_->wake_worker();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const bool ok = impl_->cv.wait_until(lock, deadline, [&] {
        if (impl_->stop_flag.load(std::memory_order_acquire)) return true;
        return impl_->st.acked_source_record_id >= source_id;
    });
    if (impl_->st.acked_source_record_id >= source_id) return Status::success();
    if (impl_->stop_flag.load(std::memory_order_acquire)) return Status{ErrorCode::engine_stopped};
    return ok ? Status::success() : Status{ErrorCode::write_stalled};
}

Status JournalReplicationPrimary::wait_caught_up(std::uint32_t timeout_ms) const noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    std::unique_lock lock(impl_->mu);
    if (impl_->stop_flag.load(std::memory_order_acquire)) return Status{ErrorCode::engine_stopped};
    const std::uint64_t target_barrier = ++impl_->barrier_requested;
    impl_->wake_worker();
    if (timeout_ms == 0) return Status{ErrorCode::write_stalled};

    const auto predicate = [&] {
        if (impl_->stop_flag.load(std::memory_order_acquire)) return true;
        return impl_->st.standby_connected &&
               impl_->barrier_completed >= target_barrier &&
               impl_->st.acked_source_record_id >= impl_->barrier_target_id;
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    const bool ok = impl_->cv.wait_until(lock, deadline, predicate);
    if (impl_->st.standby_connected &&
        impl_->barrier_completed >= target_barrier &&
        impl_->st.acked_source_record_id >= impl_->barrier_target_id) {
        return Status::success();
    }
    if (impl_->stop_flag.load(std::memory_order_acquire)) return Status{ErrorCode::engine_stopped};
    return ok ? Status::success() : Status{ErrorCode::write_stalled};
}

Status JournalReplicationPrimary::require_sync_ack(std::uint32_t epoch,
                                                   std::uint64_t outbound_seq,
                                                   std::uint32_t timeout_ms) const noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    if (impl_->config.mode == ReplicationMode::async) return Status::success();
    return wait_replicated_outbound(epoch, outbound_seq, timeout_ms);
}

// ============================================================================
// JournalReplicationStandby
// ============================================================================

struct JournalReplicationStandby::Impl {
    StandbyReplicationConfig config{};
    std::optional<Journal> journal{};
    std::map<std::pair<std::uint32_t, std::uint64_t>, RecordId> inbound_by_epoch_seq{};
    std::atomic<bool> stop_flag{false};
    std::thread worker{};

    mutable std::mutex mu{};
    StandbyReplicationStatus st{};
    std::uint64_t records_since_checkpoint{0};

    ~Impl() { stop(); }

    void sync_status_from_journal_locked() noexcept {
        if (!journal.has_value()) return;
        const auto cp = journal->checkpoint();
        st.epoch = cp.epoch;
        st.next_inbound_seq = journal->next_inbound_seq();
        st.next_outbound_seq = journal->next_outbound_seq();
        st.completed_inbound_seq = journal->completed_inbound_seq();
        st.lowest_retained_outbound_seq = journal->lowest_retained_outbound_seq();
    }

    void publish_safe_checkpoint() noexcept {
        if (!journal.has_value()) return;
        const auto cp = journal->checkpoint();
        const RecordId delivery_cursor = journal->completed_inbound_record_id();
        const std::uint64_t replay_cursor =
            std::max(cp.replay_cursor, journal->lowest_retained_outbound_seq());
        (void)journal->publish_checkpoint(delivery_cursor, replay_cursor);
        (void)journal->flush_maintenance();
    }

    void prune_inbound_map_below_retained() noexcept {
        if (!journal.has_value()) return;
        const RecordId floor_id = journal->lowest_retained_record_id();
        for (auto it = inbound_by_epoch_seq.begin(); it != inbound_by_epoch_seq.end();) {
            if (it->second < floor_id) {
                it = inbound_by_epoch_seq.erase(it);
            } else {
                ++it;
            }
        }
    }

    void apply_retention_floor_safe(std::uint32_t target_epoch,
                                    std::uint64_t requested_lowest_out,
                                    std::uint64_t requested_completed_in) noexcept {
        if (!journal.has_value()) return;
        const auto cp = journal->checkpoint();
        if (target_epoch != cp.epoch) return;

        const std::uint64_t min_out =
            std::max(journal->lowest_retained_outbound_seq(), cp.replay_cursor);
        const std::uint64_t max_out = journal->next_outbound_seq();
        const std::uint64_t floor_out = std::clamp(requested_lowest_out, min_out, max_out);

        // Compute highest contiguous delivered local inbound RecordId <= requested_completed_in.
        RecordId floor_delivery = cp.delivery_cursor;
        const RecordId local_completed_id = journal->completed_inbound_record_id();
        if (requested_completed_in >= journal->completed_inbound_seq()) {
            if (local_completed_id > floor_delivery) floor_delivery = local_completed_id;
        } else if (requested_completed_in > 0) {
            for (const auto& rec : journal->records()) {
                if (rec.epoch != cp.epoch || rec.kind != RecordKind::inbound) continue;
                if (!rec.delivered) break;
                const std::uint64_t end_seq = rec.next_seq > rec.seq ? rec.next_seq - 1 : rec.seq;
                if (end_seq > requested_completed_in) break;
                if (rec.id > floor_delivery) floor_delivery = rec.id;
            }
        }

        if (floor_out > journal->lowest_retained_outbound_seq() ||
            floor_delivery > cp.delivery_cursor) {
            const auto rs = journal->set_retention_floor(floor_out, floor_delivery);
            if (rs.ok()) {
                prune_inbound_map_below_retained();
                if (journal->needs_maintenance()) (void)journal->poll_maintenance();
                std::lock_guard lock(mu);
                sync_status_from_journal_locked();
            }
        }
    }

    void maybe_apply_local_retention_cap() noexcept {
        if (!journal.has_value() || config.retain_outbound_messages == 0) return;
        const auto cp = journal->checkpoint();
        const std::uint64_t latest =
            journal->next_outbound_seq() > 1 ? journal->next_outbound_seq() - 1 : 0;
        if (latest < config.retain_outbound_messages) return;
        const std::uint64_t cap_floor = latest - config.retain_outbound_messages + 1;
        apply_retention_floor_safe(cp.epoch, cap_floor, journal->completed_inbound_seq());
    }

    void stop() noexcept {
        stop_flag.store(true, std::memory_order_release);
        if (worker.joinable()) worker.join();
        if (journal.has_value()) {
            publish_safe_checkpoint();
            journal.reset();
        }
        std::lock_guard lock(mu);
        st.running = false;
        st.connected = false;
    }

    [[nodiscard]] Status send_ack(int fd,
                                  RecordId source_id,
                                  std::vector<unsigned char>& body,
                                  std::vector<unsigned char>& frame) noexcept {
        const auto cp = journal->checkpoint();
        const std::uint64_t ack_in = journal->next_inbound_seq() > 0 ? journal->next_inbound_seq() - 1 : 0;
        const std::uint64_t ack_out = journal->next_outbound_seq() > 0 ? journal->next_outbound_seq() - 1 : 0;
        const std::uint64_t ack_comp = journal->completed_inbound_seq();
        std::uint64_t applied = 0;
        {
            std::lock_guard lock(mu);
            applied = st.applied_records;
        }
        body.resize(48);
        put_u32(body.data(), cp.epoch);
        put_u32(body.data() + 4, 0);
        put_u64(body.data() + 8, source_id);
        put_u64(body.data() + 16, ack_in);
        put_u64(body.data() + 24, ack_out);
        put_u64(body.data() + 32, ack_comp);
        put_u64(body.data() + 40, applied);
        encode_frame(FrameType::ack, 0, body, frame);
        return send_all_nonblocking(fd, frame.data(), frame.size(), stop_flag)
                   ? Status::success()
                   : Status{ErrorCode::connection_closed};
    }

    [[nodiscard]] Status apply_record(const std::vector<unsigned char>& body,
                                      RecordId& out_source_id) noexcept {
        if (body.size() < 52) return Status{ErrorCode::protocol_error};
        const auto kind = static_cast<RecordKind>(body[0]);
        const std::uint32_t rec_epoch = get_u32(body.data() + 4);
        const RecordId source_id = get_u64(body.data() + 8);
        const std::uint64_t seq = get_u64(body.data() + 16);
        const std::uint64_t receipt = get_u64(body.data() + 24);
        const std::uint64_t dep_seq = get_u64(body.data() + 32);
        const std::uint64_t next_seq = get_u64(body.data() + 40);
        const std::uint32_t plen = get_u32(body.data() + 48);
        if (body.size() != 52U + plen) return Status{ErrorCode::protocol_error};
        const std::string_view payload(reinterpret_cast<const char*>(body.data() + 52), plen);
        out_source_id = source_id;

        const auto cp = journal->checkpoint();
        const std::uint32_t local_epoch = cp.epoch;

        if (rec_epoch < local_epoch) {
            std::lock_guard lock(mu);
            ++st.skipped_duplicates;
            return Status::success();
        }
        if (rec_epoch == local_epoch) {
            if (kind == RecordKind::inbound && seq < journal->next_inbound_seq()) {
                std::lock_guard lock(mu);
                ++st.skipped_duplicates;
                return Status::success();
            }
            if (kind == RecordKind::outbound && seq < journal->next_outbound_seq()) {
                std::lock_guard lock(mu);
                ++st.skipped_duplicates;
                return Status::success();
            }
            if (kind == RecordKind::delivery) {
                const auto it = inbound_by_epoch_seq.find({rec_epoch, seq});
                if (it != inbound_by_epoch_seq.end()) {
                    const auto* existing = journal->find_record(it->second);
                    if (existing != nullptr && existing->delivered) {
                        std::lock_guard lock(mu);
                        ++st.skipped_duplicates;
                        return Status::success();
                    }
                } else if (seq <= journal->completed_inbound_seq()) {
                    std::lock_guard lock(mu);
                    ++st.skipped_duplicates;
                    return Status::success();
                }
            }
        }

        Status apply_st = Status::success();
        if (kind == RecordKind::inbound) {
            auto res = journal->append(RecordKind::inbound, seq, receipt, 0, payload, next_seq);
            if (!res.ok()) {
                apply_st = res.status();
            } else {
                inbound_by_epoch_seq[{rec_epoch, seq}] = res.value().id;
            }
        } else if (kind == RecordKind::outbound) {
            RecordId local_dep = 0;
            if (dep_seq != 0) {
                const auto it = inbound_by_epoch_seq.find({rec_epoch, dep_seq});
                if (it != inbound_by_epoch_seq.end()) local_dep = it->second;
            }
            auto res = journal->append(RecordKind::outbound, seq, receipt, local_dep, payload, next_seq);
            if (!res.ok()) apply_st = res.status();
        } else if (kind == RecordKind::delivery) {
            const auto it = inbound_by_epoch_seq.find({rec_epoch, dep_seq != 0 ? dep_seq : seq});
            if (it == inbound_by_epoch_seq.end()) {
                apply_st = Status{ErrorCode::history_unavailable};
            } else {
                auto res = journal->append(RecordKind::delivery, seq, 0, it->second, {}, 0);
                if (!res.ok()) apply_st = res.status();
            }
        } else if (kind == RecordKind::epoch_reset) {
            const std::string_view reason = payload.empty() ? std::string_view{"replicated epoch reset"} : payload;
            apply_st = journal->begin_epoch(reason);
            if (apply_st.ok()) {
                inbound_by_epoch_seq.clear();
            }
        } else {
            apply_st = Status{ErrorCode::protocol_error};
        }

        if (!apply_st.ok()) return apply_st;

        maybe_apply_local_retention_cap();
        if (journal->needs_maintenance()) {
            (void)journal->poll_maintenance();
        }
        ++records_since_checkpoint;
        if (config.checkpoint_every_records != 0 &&
            records_since_checkpoint >= config.checkpoint_every_records) {
            publish_safe_checkpoint();
            records_since_checkpoint = 0;
        }
        {
            std::lock_guard lock(mu);
            ++st.applied_records;
            sync_status_from_journal_locked();
        }
        return Status::success();
    }

    void run_loop() noexcept {
        std::vector<unsigned char> body;
        std::vector<unsigned char> frame;
        FrameReader reader;

        while (!stop_flag.load(std::memory_order_acquire)) {
            const int fd = connect_tcp(config.primary_endpoint, config.connect_timeout_ms, stop_flag);
            if (fd < 0) {
                const auto wait_end = std::chrono::steady_clock::now() +
                                      std::chrono::milliseconds(std::max<std::uint32_t>(10U, config.reconnect_delay_ms));
                while (!stop_flag.load(std::memory_order_acquire) &&
                       std::chrono::steady_clock::now() < wait_end) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                continue;
            }

            reader.reset();
            const auto cp = journal->checkpoint();
            body.resize(36 + config.session_key.size());
            put_u32(body.data(), cp.epoch);
            put_u32(body.data() + 4, 0);
            put_u64(body.data() + 8, journal->next_inbound_seq());
            put_u64(body.data() + 16, journal->next_outbound_seq());
            put_u64(body.data() + 24, journal->completed_inbound_seq());
            put_u32(body.data() + 32, static_cast<std::uint32_t>(config.session_key.size()));
            if (!config.session_key.empty()) {
                std::memcpy(body.data() + 36, config.session_key.data(), config.session_key.size());
            }
            encode_frame(FrameType::hello, 0, body, frame);
            if (!send_all_nonblocking(fd, frame.data(), frame.size(), stop_flag)) {
                ::close(fd);
                continue;
            }

            bool handshake_ok = false;
            Status conn_err = Status::success();
            while (!stop_flag.load(std::memory_order_acquire)) {
                struct pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLIN;
                const int pr = ::poll(&pfd, 1, 20);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    conn_err = Status{ErrorCode::io_error};
                    break;
                }
                if (pr == 0) continue;

                bool break_conn = false;
                for (;;) {
                    DecodedFrame incoming{};
                    const Status rs = reader.poll_frame(fd, incoming);
                    if (rs.code == ErrorCode::need_more) break;
                    if (!rs.ok()) {
                        conn_err = rs;
                        break_conn = true;
                        break;
                    }
                    if (!handshake_ok) {
                        if (incoming.type != FrameType::hello_ack || incoming.body.size() < 28) {
                            conn_err = Status{ErrorCode::protocol_error};
                            break_conn = true;
                            break;
                        }
                        const auto code = static_cast<ErrorCode>(get_u32(incoming.body.data()));
                        if (code != ErrorCode::none) {
                            conn_err = Status{code};
                            break_conn = true;
                            break;
                        }
                        handshake_ok = true;
                        {
                            std::lock_guard lock(mu);
                            st.connected = true;
                            st.last_error = Status::success();
                        }
                    } else if (incoming.type == FrameType::retention && incoming.body.size() >= 24) {
                        const std::uint32_t ret_epoch = get_u32(incoming.body.data());
                        const std::uint64_t ret_out = get_u64(incoming.body.data() + 8);
                        const std::uint64_t ret_comp_in = get_u64(incoming.body.data() + 16);
                        apply_retention_floor_safe(ret_epoch, ret_out, ret_comp_in);
                    } else if (incoming.type == FrameType::record) {
                        RecordId src_id = 0;
                        const Status ast = apply_record(incoming.body, src_id);
                        if (!ast.ok()) {
                            conn_err = ast;
                            break_conn = true;
                            break;
                        }
                        const Status ack_st = send_ack(fd, src_id, body, frame);
                        if (!ack_st.ok()) {
                            conn_err = ack_st;
                            break_conn = true;
                            break;
                        }
                    } else if (incoming.type == FrameType::heartbeat) {
                        const RecordId head_id =
                            incoming.body.size() >= 8 ? get_u64(incoming.body.data()) : 0;
                        const Status ack_st = send_ack(fd, head_id, body, frame);
                        if (!ack_st.ok()) {
                            conn_err = ack_st;
                            break_conn = true;
                            break;
                        }
                    }
                }
                if (break_conn) break;
            }

            ::close(fd);
            {
                std::lock_guard lock(mu);
                st.connected = false;
                if (!conn_err.ok()) st.last_error = conn_err;
            }
            if (!stop_flag.load(std::memory_order_acquire)) {
                const auto wait_end = std::chrono::steady_clock::now() +
                                      std::chrono::milliseconds(std::max<std::uint32_t>(10U, config.reconnect_delay_ms));
                while (!stop_flag.load(std::memory_order_acquire) &&
                       std::chrono::steady_clock::now() < wait_end) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
        }
    }
};

JournalReplicationStandby::JournalReplicationStandby() noexcept = default;
JournalReplicationStandby::JournalReplicationStandby(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

JournalReplicationStandby::JournalReplicationStandby(JournalReplicationStandby&&) noexcept = default;
JournalReplicationStandby& JournalReplicationStandby::operator=(JournalReplicationStandby&&) noexcept = default;
JournalReplicationStandby::~JournalReplicationStandby() = default;

Result<JournalReplicationStandby> JournalReplicationStandby::start(
    StandbyReplicationConfig config) noexcept {
    try {
        if (config.journal_path.empty() || config.session_key.empty() ||
            config.primary_endpoint.host.empty() || config.primary_endpoint.port == 0) {
            return Status{ErrorCode::invalid_config};
        }
        auto impl = std::make_unique<Impl>();
        impl->config = std::move(config);

        const std::string path_str = impl->config.journal_path.string();
        JournalConfig jcfg{};
        jcfg.path = path_str;
        jcfg.session_key = impl->config.session_key;
        jcfg.capacity_bytes = impl->config.capacity_bytes;
        jcfg.max_records = impl->config.max_records;
        jcfg.segment_bytes = impl->config.segment_bytes;
        jcfg.max_segments = impl->config.max_segments;
        jcfg.max_readers = 0;
        jcfg.async_maintenance = false;

        auto opened = Journal::open(jcfg);
        if (!opened.ok()) return opened.status();
        impl->journal.emplace(std::move(opened).value());

        for (const auto& rec : impl->journal->records()) {
            if (rec.kind == RecordKind::inbound) {
                impl->inbound_by_epoch_seq[{rec.epoch, rec.seq}] = rec.id;
            }
        }
        {
            std::lock_guard lock(impl->mu);
            impl->st.running = true;
            impl->sync_status_from_journal_locked();
        }
        Impl* raw = impl.get();
        impl->worker = std::thread([raw]() noexcept { raw->run_loop(); });
        return JournalReplicationStandby{std::move(impl)};
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

Result<StandbyPromotionResult> JournalReplicationStandby::promote(
    std::function<Status()> pre_promote_fence) noexcept {
    if (!impl_) return Status{ErrorCode::invalid_config};
    {
        std::lock_guard lock(impl_->mu);
        if (impl_->st.promoted) return Status{ErrorCode::invalid_config};
    }
    // Verify external Primary fencing BEFORE stopping Standby or releasing local LOCK_EX.
    if (pre_promote_fence) {
        Status fence_st = Status::success();
        try {
            fence_st = pre_promote_fence();
        } catch (...) {
            fence_st = Status{ErrorCode::callback_failed};
        }
        if (!fence_st.ok()) return fence_st;
    }

    impl_->stop_flag.store(true, std::memory_order_release);
    if (impl_->worker.joinable()) impl_->worker.join();
    if (!impl_->journal.has_value()) return Status{ErrorCode::invalid_config};

    impl_->publish_safe_checkpoint();
    StandbyPromotionResult result{};
    result.journal_path = impl_->config.journal_path;
    result.session_key = impl_->config.session_key;
    result.epoch = impl_->journal->checkpoint().epoch;
    result.next_inbound_seq = impl_->journal->next_inbound_seq();
    result.next_outbound_seq = impl_->journal->next_outbound_seq();
    result.completed_inbound_seq = impl_->journal->completed_inbound_seq();
    {
        std::lock_guard lock(impl_->mu);
        result.applied_records = impl_->st.applied_records;
        impl_->st.running = false;
        impl_->st.connected = false;
        impl_->st.promoted = true;
        impl_->sync_status_from_journal_locked();
    }
    // Release Standby's local Journal LOCK_EX so the promoted Engine / DirectInitiator can open it.
    impl_->journal.reset();
    return result;
}

void JournalReplicationStandby::stop() noexcept {
    if (impl_) impl_->stop();
}

StandbyReplicationStatus JournalReplicationStandby::status() const noexcept {
    if (!impl_) return {};
    std::lock_guard lock(impl_->mu);
    return impl_->st;
}

} // namespace nimblefix::ha
