#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

#include <nimblefix/status.hpp>

namespace nimblefix::cli {

class ControlSocketServer {
public:
    ControlSocketServer() noexcept = default;
    ControlSocketServer(const ControlSocketServer&) = delete;
    ControlSocketServer& operator=(const ControlSocketServer&) = delete;
    ControlSocketServer(ControlSocketServer&& other) noexcept;
    ControlSocketServer& operator=(ControlSocketServer&& other) noexcept;
    ~ControlSocketServer();

    [[nodiscard]] Status bind(const std::filesystem::path& socket_path) noexcept;
    void close() noexcept;
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    // Non-blocking accept + dispatch of pending local control requests.
    // Callback receives a single request line (without trailing '\n') and returns a JSON response line.
    void poll(const std::function<std::string(std::string_view)>& handler) noexcept;

private:
    int fd_{-1};
    std::filesystem::path path_{};
};

// Sends one newline-terminated control request over a local Unix domain socket
// and receives the server's single-line JSON response.
[[nodiscard]] Status control_socket_request(const std::filesystem::path& socket_path,
                                            std::string_view request_line,
                                            std::string& response_out,
                                            std::uint32_t timeout_ms = 5000) noexcept;

} // namespace nimblefix::cli
