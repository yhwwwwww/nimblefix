#include "control_socket.hpp"

#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace nimblefix::cli {
namespace {

constexpr std::size_t kMaxControlLineBytes = 16U * 1024U;

bool fill_unix_addr(const std::filesystem::path& path, sockaddr_un& addr) noexcept {
    const std::string s = path.string();
    if (s.empty() || s.size() >= sizeof(addr.sun_path)) return false;
    addr = sockaddr_un{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, s.data(), s.size());
    return true;
}

bool read_line_with_timeout(int fd, std::string& out, int timeout_ms) noexcept {
    out.clear();
    char buf[1024];
    for (;;) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) return false;
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        if (n == 0) return !out.empty();
        try {
            for (ssize_t i = 0; i < n; ++i) {
                if (buf[i] == '\n') return true;
                if (out.size() >= kMaxControlLineBytes) return false;
                out.push_back(buf[i]);
            }
        } catch (...) {
            return false;
        }
    }
}

bool write_all(int fd, std::string_view data, int timeout_ms) noexcept {
    std::size_t sent = 0;
    while (sent < data.size()) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        const int pr = ::poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) return false;
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace

ControlSocketServer::ControlSocketServer(ControlSocketServer&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)), path_(std::move(other.path_)) {}

ControlSocketServer& ControlSocketServer::operator=(ControlSocketServer&& other) noexcept {
    if (this == &other) return *this;
    close();
    fd_ = std::exchange(other.fd_, -1);
    path_ = std::move(other.path_);
    return *this;
}

ControlSocketServer::~ControlSocketServer() {
    close();
}

Status ControlSocketServer::bind(const std::filesystem::path& socket_path) noexcept {
    close();
    sockaddr_un addr{};
    if (!fill_unix_addr(socket_path, addr)) return Status{ErrorCode::invalid_config};
    try {
        std::error_code ec;
        if (socket_path.has_parent_path()) {
            std::filesystem::create_directories(socket_path.parent_path(), ec);
            if (ec) return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(ec.value())};
        }
        struct stat st{};
        if (::lstat(socket_path.c_str(), &st) == 0) {
            if (!S_ISSOCK(st.st_mode)) return Status{ErrorCode::invalid_config};
            (void)::unlink(socket_path.c_str());
        }
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(errno)};
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            const int err = errno;
            ::close(fd);
            return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(err)};
        }
        (void)::chmod(socket_path.c_str(), 0600);
        if (::listen(fd, 16) != 0) {
            const int err = errno;
            ::close(fd);
            (void)::unlink(socket_path.c_str());
            return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(err)};
        }
        fd_ = fd;
        path_ = socket_path;
        return Status::success();
    } catch (...) {
        return Status{ErrorCode::capacity_exceeded};
    }
}

void ControlSocketServer::close() noexcept {
    if (fd_ >= 0) {
        (void)::close(fd_);
        fd_ = -1;
    }
    if (!path_.empty()) {
        (void)::unlink(path_.c_str());
        path_.clear();
    }
}

void ControlSocketServer::poll(const std::function<std::string(std::string_view)>& handler) noexcept {
    if (fd_ < 0 || !handler) return;
    for (int i = 0; i < 16; ++i) {
        const int client = ::accept4(fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
            break;
        }
        std::string req;
        if (read_line_with_timeout(client, req, 200)) {
            try {
                std::string resp = handler(req);
                if (resp.empty() || resp.back() != '\n') resp.push_back('\n');
                (void)write_all(client, resp, 200);
            } catch (...) {
                (void)write_all(client, "{\"ok\":false,\"message\":\"internal control error\"}\n", 200);
            }
        }
        (void)::close(client);
    }
}

Status control_socket_request(const std::filesystem::path& socket_path,
                              std::string_view request_line,
                              std::string& response_out,
                              std::uint32_t timeout_ms) noexcept {
    sockaddr_un addr{};
    if (!fill_unix_addr(socket_path, addr)) return Status{ErrorCode::invalid_config};
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(errno)};
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        const int err = errno;
        ::close(fd);
        return Status{ErrorCode::io_error, 0, static_cast<std::size_t>(err)};
    }
    try {
        std::string payload{request_line};
        payload.push_back('\n');
        const int tmo = static_cast<int>(timeout_ms);
        if (!write_all(fd, payload, tmo)) {
            ::close(fd);
            return Status{ErrorCode::io_error};
        }
        if (!read_line_with_timeout(fd, response_out, tmo)) {
            ::close(fd);
            return Status{ErrorCode::io_error};
        }
        ::close(fd);
        return Status::success();
    } catch (...) {
        ::close(fd);
        return Status{ErrorCode::capacity_exceeded};
    }
}

} // namespace nimblefix::cli
