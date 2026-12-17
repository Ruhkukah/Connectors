#pragma once

#include "scope_exit.hpp"

#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <poll.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace moex::connector_host {
namespace command_socket_detail {
inline constexpr std::size_t max_command = 65536;
inline constexpr auto timeout = std::chrono::seconds(5);
inline constexpr auto input_timeout = std::chrono::milliseconds(250);
inline constexpr std::size_t max_frame = max_command + 80;

inline std::int64_t monotonic_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
struct Request {
    std::string_view nonce, command;
    std::int64_t deadline{};
};
inline std::optional<Request> request(std::string_view frame) {
    const auto separator = frame.find('\t'), body = frame.find('\t', separator + 1);
    if (separator != 32 || body == std::string_view::npos ||
        frame.substr(0, separator).find_first_not_of("0123456789abcdef") != std::string_view::npos)
        return std::nullopt;
    std::int64_t deadline{};
    const auto number = frame.substr(separator + 1, body - separator - 1);
    const auto parsed = std::from_chars(number.data(), number.data() + number.size(), deadline);
    if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size() || deadline <= 0)
        return std::nullopt;
    return Request{frame.substr(0, separator), frame.substr(body + 1), deadline};
}
inline std::string with_nonce(std::string_view nonce, std::string response) {
    if (nonce.empty())
        return response;
    return "{\"nonce\":\"" + std::string(nonce) + "\"," + response.substr(1);
}
inline std::string nonce() {
    std::array<unsigned char, 16> bytes{};
    const auto fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        throw std::runtime_error("cannot create command nonce");
    ScopeExit close([&] { ::close(fd); });
    std::size_t count{};
    while (count < bytes.size()) {
        const auto read = ::read(fd, bytes.data() + count, bytes.size() - count);
        if (read > 0)
            count += static_cast<std::size_t>(read);
        else if (read == 0 || errno != EINTR)
            throw std::runtime_error("cannot create command nonce");
    }
    std::string out;
    for (const auto byte : bytes) {
        out += "0123456789abcdef"[byte >> 4];
        out += "0123456789abcdef"[byte & 15];
    }
    return out;
}

inline sockaddr_un address(const std::filesystem::path& path) {
    sockaddr_un out{};
    out.sun_family = AF_UNIX;
    const auto name = path.string();
    if (name.size() >= sizeof(out.sun_path))
        throw std::invalid_argument("command socket path too long; use --command-socket with a shorter path");
    std::memcpy(out.sun_path, name.c_str(), name.size() + 1);
    return out;
}
inline void nonblocking(int fd) {
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || ::fcntl(fd, F_SETFL, O_NONBLOCK) < 0)
        throw std::runtime_error("cannot configure command socket");
}
inline bool owned_peer(int fd, uid_t owner = ::geteuid()) {
#if defined(__linux__)
    struct ucred credentials{};
    socklen_t size = sizeof(credentials);
    return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) == 0 && size == sizeof(credentials) &&
           credentials.uid == owner;
#else
    uid_t uid{};
    gid_t gid{};
    return ::getpeereid(fd, &uid, &gid) == 0 && uid == owner;
#endif
}
inline void remove_stale(const std::filesystem::path& path, const sockaddr_un& address, bool identity_lock_held) {
    struct stat original{};
    if (::lstat(path.c_str(), &original) < 0) {
        if (errno == ENOENT)
            return;
        throw std::runtime_error("cannot inspect command socket");
    }
    if (!S_ISSOCK(original.st_mode) || original.st_uid != ::geteuid())
        throw std::runtime_error("existing command endpoint is not an owned socket");
    if (!identity_lock_held)
        throw std::runtime_error("stale command cleanup requires the exclusive identity state lock");
    const auto probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe < 0)
        throw std::runtime_error("cannot probe existing command socket");
    ScopeExit close([&] { ::close(probe); });
    nonblocking(probe);
    if (::connect(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 || errno != ECONNREFUSED)
        throw std::runtime_error("existing command socket is active or cannot be verified stale");
    struct stat current{};
    if (::lstat(path.c_str(), &current) < 0 || !S_ISSOCK(current.st_mode) || current.st_uid != ::geteuid() ||
        current.st_dev != original.st_dev || current.st_ino != original.st_ino || ::unlink(path.c_str()) < 0)
        throw std::runtime_error("stale command socket changed before cleanup");
}
inline void wait(int fd, short events, std::chrono::steady_clock::time_point deadline) {
    while (std::chrono::steady_clock::now() < deadline) {
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        pollfd descriptor{.fd = fd, .events = events};
        if (::poll(&descriptor, 1, static_cast<int>(remaining.count()) + 1) > 0) {
            if (descriptor.revents & events)
                return;
            throw std::runtime_error("command socket disconnected");
        }
        if (errno != EINTR)
            break;
    }
    throw std::runtime_error("command socket timed out");
}
} // namespace command_socket_detail

// The host calls poll on its CGate owner thread. A disconnected/idle client cannot block replication.
class CommandSocket {
  public:
    explicit CommandSocket(std::filesystem::path path, bool identity_lock_held = false) : path_(std::move(path)) {
        const auto address = command_socket_detail::address(path_);
        fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd_ < 0)
            throw std::runtime_error("cannot create command socket");
        ScopeExit failed([&] {
            ::close(fd_);
            unlink_endpoint();
        });
        command_socket_detail::nonblocking(fd_);
        command_socket_detail::remove_stale(path_, address, identity_lock_held);
        {
            const auto previous_mask = ::umask(0177);
            ScopeExit restore_mask([&] { ::umask(previous_mask); });
            if (::bind(fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0)
                throw std::runtime_error(std::string("cannot bind command socket: ") + std::strerror(errno));
        }
        if (::lstat(path_.c_str(), &identity_) < 0 || !S_ISSOCK(identity_.st_mode) || identity_.st_uid != ::geteuid() ||
            ::listen(fd_, 4) < 0)
            throw std::runtime_error("cannot secure command socket");
        failed.release();
    }
    ~CommandSocket() {
        close_client();
        ::close(fd_);
        unlink_endpoint();
    }
    CommandSocket(const CommandSocket&) = delete;
    CommandSocket& operator=(const CommandSocket&) = delete;

    template <typename Execute, typename Refuse>
    void poll(Execute execute, Refuse refuse, bool measure_receipt = false) {
        if (client_ < 0) {
            client_ = ::accept(fd_, nullptr, nullptr);
            if (client_ < 0)
                return;
            if (!command_socket_detail::owned_peer(client_)) {
                (void)refuse({}, "command peer is not the socket owner");
                close_client();
                return;
            }
            try {
                command_socket_detail::nonblocking(client_);
            } catch (...) {
                close_client();
                throw;
            }
            deadline_ = std::chrono::steady_clock::now() + command_socket_detail::input_timeout;
        }
        // Drain at most the bounded listen backlog. Busy clients cannot queue
        // a command behind an idle connection and execute after timing out.
        for (int i = 0; i < 4; ++i) {
            const auto busy = ::accept(fd_, nullptr, nullptr);
            if (busy < 0)
                break;
            ScopeExit close_busy([&] { ::close(busy); });
            if (!command_socket_detail::owned_peer(busy)) {
                (void)refuse({}, "command peer is not the socket owner");
                continue;
            }
            command_socket_detail::nonblocking(busy);
            (void)refuse({}, "command channel busy");
            // This connection was never admitted, so no request nonce is available.
            (void)::send(busy, "BUSY\n", 5, 0);
        }
        // Keep malformed frames bounded in the interaction log.
        const auto rejected = [&](std::string_view error) {
            const auto header = command_socket_detail::request(input_);
            const auto body = header ? header->command : std::string_view(input_);
            return command_socket_detail::with_nonce(header ? header->nonce : std::string_view{},
                                                     refuse(body.size() <= 4096 ? body : std::string_view{}, error));
        };
        if (std::chrono::steady_clock::now() >= deadline_) {
            if (!input_.empty() && response_.empty())
                (void)rejected("incomplete command timed out");
            close_client();
            return;
        }
        if (response_.empty()) {
            while (input_.size() <= command_socket_detail::max_frame && input_.find('\n') == std::string::npos) {
                std::array<char, 4096> data{};
                const auto count = ::recv(client_, data.data(), data.size(), 0);
                if (count == 0 || (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    if (!input_.empty())
                        (void)rejected("incomplete command disconnected");
                    close_client();
                    return;
                }
                if (count < 0)
                    break;
                if (measure_receipt && input_.empty())
                    received_steady_ns_ = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count();
                input_.append(data.data(), static_cast<std::size_t>(count));
            }
            const auto newline = input_.find('\n');
            const auto header = command_socket_detail::request(input_);
            if (input_.size() > command_socket_detail::max_frame ||
                (header && header->command.size() > command_socket_detail::max_command + 1))
                response_ = rejected("command line exceeds 65536 bytes");
            else if (newline != std::string::npos) {
                if (!header)
                    response_ = rejected("command nonce and deadline required");
                else if (newline != input_.size() - 1 || header->command.size() == 1)
                    response_ = rejected("one nonempty command required");
                else if (header->deadline <= command_socket_detail::monotonic_ms() ||
                         header->deadline > command_socket_detail::monotonic_ms() + 5000)
                    response_ = rejected("command deadline expired or invalid");
                else {
                    const auto command = std::string(header->command.substr(0, header->command.size() - 1));
                    deadline_ = std::chrono::steady_clock::time_point(std::chrono::milliseconds(header->deadline));
                    if constexpr (std::is_invocable_v<Execute, std::string, std::int64_t>)
                        response_ =
                            command_socket_detail::with_nonce(header->nonce, execute(command, received_steady_ns_));
                    else
                        response_ = command_socket_detail::with_nonce(header->nonce, execute(command));
                }
            } else
                return;
            response_ += '\n';
        }
        const auto count = ::send(client_, response_.data() + sent_, response_.size() - sent_, 0);
        if (count > 0) {
            sent_ += static_cast<std::size_t>(count);
            if (sent_ == response_.size())
                close_client();
        } else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
            close_client();
    }

  private:
    void unlink_endpoint() {
        struct stat current{};
        if (::lstat(path_.c_str(), &current) == 0 && S_ISSOCK(current.st_mode) && current.st_uid == ::geteuid() &&
            current.st_dev == identity_.st_dev && current.st_ino == identity_.st_ino)
            ::unlink(path_.c_str());
    }
    void close_client() {
        if (client_ >= 0)
            ::close(client_);
        client_ = -1;
        input_.clear();
        response_.clear();
        sent_ = 0;
        received_steady_ns_ = 0;
    }
    std::filesystem::path path_;
    int fd_{-1}, client_{-1};
    struct stat identity_{};
    std::chrono::steady_clock::time_point deadline_{};
    std::string input_, response_;
    std::size_t sent_{};
    std::int64_t received_steady_ns_{};
};

inline std::string send_command(const std::filesystem::path& path, std::string command, std::int64_t until_ms = 0) {
    using namespace command_socket_detail;
    if (until_ms &&
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count() >= until_ms)
        throw std::runtime_error("command deadline reached before socket connect");
    if (until_ms)
        command = "until-ms " + std::to_string(until_ms) + " " + command;
    if (command.empty() || command.size() > max_command || command.find('\n') != std::string::npos)
        throw std::invalid_argument("one command of at most 65536 bytes required");
    const auto endpoint = address(path);
    const auto fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        throw std::runtime_error("cannot create command client");
    ScopeExit close([&] { ::close(fd); });
    nonblocking(fd);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) < 0) {
        if (errno != EINPROGRESS)
            throw std::runtime_error("cannot connect to command socket");
        wait(fd, POLLOUT, deadline);
        int error{};
        socklen_t size = sizeof(error);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error)
            throw std::runtime_error("cannot connect to command socket");
    }
    const auto id = nonce();
    command =
        id + '\t' +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(deadline.time_since_epoch()).count()) +
        '\t' + command + '\n';
    std::size_t sent{};
    bool write_failed{};
    while (sent != command.size()) {
        try {
            wait(fd, POLLOUT, deadline);
        } catch (const std::runtime_error&) {
            write_failed = true;
            break;
        }
        if (until_ms &&
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
                    .count() >= until_ms)
            throw std::runtime_error("command deadline reached before socket write");
        const auto count = ::send(fd, command.data() + sent, command.size() - sent, 0);
        if (count > 0)
            sent += static_cast<std::size_t>(count);
        else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            write_failed = true;
            break; // A busy peer can send its refusal and close before this write.
        }
    }
    std::string response;
    for (;;) {
        wait(fd, POLLIN, deadline);
        std::array<char, 4096> data{};
        const auto count = ::recv(fd, data.data(), data.size(), 0);
        if (count > 0) {
            response.append(data.data(), static_cast<std::size_t>(count));
            if (const auto newline = response.find('\n'); newline != std::string::npos) {
                if (response.substr(0, newline) == "BUSY")
                    return "{\"ok\":false,\"error\":\"command channel busy\"}";
                if (write_failed)
                    throw std::runtime_error("command socket write failed");
                if (!response.starts_with("{\"nonce\":\"" + id + "\","))
                    throw std::runtime_error("command response nonce mismatch");
                return response.substr(0, newline);
            }
        } else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
            throw std::runtime_error("command socket response missing");
    }
}
} // namespace moex::connector_host
