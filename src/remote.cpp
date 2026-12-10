#include "ngramlut/remote.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ngramlut {
namespace {

constexpr std::array<std::byte, 4> kMagic{std::byte{'N'}, std::byte{'L'}, std::byte{'U'}, std::byte{'T'}};
constexpr std::uint16_t kProtocol = 1;
constexpr std::uint8_t kRequest = 1;
constexpr std::uint8_t kResponse = 2;
constexpr std::size_t kRequestHeader = 28;
constexpr std::size_t kResponseHeader = 24;
constexpr std::uint32_t kMaxVersionBytes = 64U * 1024U;
constexpr std::uint32_t kMaxErrorBytes = 64U * 1024U;

void append_u16(std::vector<std::byte>& out, std::uint16_t value) {
    const auto network = htons(value);
    const auto* bytes = reinterpret_cast<const std::byte*>(&network);
    out.insert(out.end(), bytes, bytes + sizeof(network));
}

void append_u32(std::vector<std::byte>& out, std::uint32_t value) {
    const auto network = htonl(value);
    const auto* bytes = reinterpret_cast<const std::byte*>(&network);
    out.insert(out.end(), bytes, bytes + sizeof(network));
}

void append_u64(std::vector<std::byte>& out, std::uint64_t value) {
    std::array<std::byte, 8> bytes{};
    for (int i = 0; i < 8; ++i) {
        bytes[7 - i] = static_cast<std::byte>(value & 0xffU);
        value >>= 8U;
    }
    out.insert(out.end(), bytes.begin(), bytes.end());
}

std::uint16_t read_u16(const std::byte* p) {
    std::uint16_t value = 0;
    std::memcpy(&value, p, sizeof(value));
    return ntohs(value);
}

std::uint32_t read_u32(const std::byte* p) {
    std::uint32_t value = 0;
    std::memcpy(&value, p, sizeof(value));
    return ntohl(value);
}

std::uint64_t read_u64(const std::byte* p) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value = (value << 8U) | static_cast<std::uint8_t>(p[i]);
    }
    return value;
}

bool valid_prefix(const std::byte* header, std::uint8_t expected_type) {
    return std::memcmp(header, kMagic.data(), kMagic.size()) == 0 &&
           read_u16(header + 4) == kProtocol &&
           static_cast<std::uint8_t>(header[6]) == expected_type;
}

void set_io_timeout(int fd, std::chrono::milliseconds timeout) {
    timeval value{};
    value.tv_sec = static_cast<decltype(value.tv_sec)>(timeout.count() / 1000);
    value.tv_usec = static_cast<decltype(value.tv_usec)>((timeout.count() % 1000) * 1000);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &value, sizeof(value));
#ifdef SO_NOSIGPIPE
    int enabled = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
}

int connect_socket(const TcpEndpoint& endpoint, std::chrono::milliseconds timeout) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    if (getaddrinfo(endpoint.host.c_str(), std::to_string(endpoint.port).c_str(), &hints, &results) != 0) {
        return -1;
    }

    int connected = -1;
    for (auto* entry = results; entry != nullptr; entry = entry->ai_next) {
        const int fd = socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
        if (fd < 0) {
            continue;
        }
        const auto flags = fcntl(fd, F_GETFL, 0);
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        const int rc = connect(fd, entry->ai_addr, entry->ai_addrlen);
        if (rc == 0) {
            connected = fd;
            break;
        }
        if (errno == EINPROGRESS) {
            pollfd pfd{fd, POLLOUT, 0};
            const auto wait = poll(&pfd, 1, static_cast<int>(timeout.count()));
            int error = 0;
            socklen_t length = sizeof(error);
            if (wait == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0) {
                connected = fd;
                break;
            }
        }
        close(fd);
    }
    freeaddrinfo(results);
    if (connected >= 0) {
        (void)fcntl(connected, F_SETFL, fcntl(connected, F_GETFL, 0) & ~O_NONBLOCK);
        set_io_timeout(connected, timeout);
    }
    return connected;
}

bool send_all(int fd, const std::byte* data, std::size_t size) {
    while (size > 0) {
#ifdef MSG_NOSIGNAL
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const auto sent = send(fd, data, size, flags);
        if (sent > 0) {
            data += sent;
            size -= static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent == 0) {
            errno = EPIPE;
        }
        return false;
    }
    return true;
}

bool recv_exact(int fd, std::byte* data, std::size_t size) {
    while (size > 0) {
        const auto received = recv(fd, data, size, 0);
        if (received > 0) {
            data += received;
            size -= static_cast<std::size_t>(received);
            continue;
        }
        if (received < 0 && errno == EINTR) {
            continue;
        }
        if (received == 0) {
            errno = ECONNRESET;
        }
        return false;
    }
    return true;
}

bool send_bytes(int fd, const std::vector<std::byte>& bytes) {
    return send_all(fd, bytes.data(), bytes.size());
}

Status map_remote_status(std::uint8_t code, std::string message) {
    auto status = StatusCode::TransportError;
    switch (code) {
        case 2: status = StatusCode::NotFound; break;
        case 3: status = StatusCode::InvalidArgument; break;
        case 4: status = StatusCode::EpochStale; break;
        case 5: status = StatusCode::ShuttingDown; break;
        default: break;
    }
    return Status::failure(status, std::move(message));
}

std::string error_message(const char* fallback) {
    return std::string(fallback) + ": " + std::strerror(errno);
}

Status socket_failure(const char* fallback) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return Status::failure(StatusCode::DeadlineExceeded, fallback);
    }
    return Status::failure(StatusCode::TransportError, error_message(fallback));
}

}  // namespace

class TcpRowTransport::Impl {
public:
    Impl(TcpEndpoint endpoint, TcpTransportConfig config)
        : endpoint_(std::move(endpoint)), config_(config) {}

    ~Impl() {
        std::lock_guard lock(mutex_);
        for (int fd : idle_) {
            close(fd);
        }
    }

    RowReadResult read(const TableVersion& version, RowId row_id) {
        if (version.empty() || version.size() > kMaxVersionBytes) {
            return {Status::failure(StatusCode::InvalidArgument, "invalid table version length"), nullptr};
        }
        const auto request_id = next_id_.fetch_add(1, std::memory_order_relaxed);
        std::vector<std::byte> request;
        request.reserve(kRequestHeader + version.size());
        request.insert(request.end(), kMagic.begin(), kMagic.end());
        append_u16(request, kProtocol);
        request.push_back(static_cast<std::byte>(kRequest));
        request.push_back(std::byte{0});
        append_u64(request, request_id);
        append_u64(request, row_id);
        append_u32(request, static_cast<std::uint32_t>(version.size()));
        const auto* version_bytes = reinterpret_cast<const std::byte*>(version.data());
        request.insert(request.end(), version_bytes, version_bytes + version.size());

        int fd = acquire();
        if (fd < 0) {
            return {socket_failure("connect failed"), nullptr};
        }
        bool reusable = false;
        auto result = exchange(fd, request_id, row_id, request, reusable);
        release(fd, reusable);
        return result;
    }

private:
    int acquire() {
        std::lock_guard lock(mutex_);
        if (!idle_.empty()) {
            const int fd = idle_.back();
            idle_.pop_back();
            return fd;
        }
        return connect_socket(endpoint_, config_.io_timeout);
    }

    void release(int fd, bool reusable) {
        if (!reusable) {
            close(fd);
            return;
        }
        std::lock_guard lock(mutex_);
        if (idle_.size() >= config_.max_idle_connections) {
            close(fd);
        } else {
            idle_.push_back(fd);
        }
    }

    RowReadResult exchange(int fd, std::uint64_t request_id, RowId row_id,
                           const std::vector<std::byte>& request, bool& reusable) {
        reusable = false;
        if (!send_bytes(fd, request)) {
            return {socket_failure("send failed"), nullptr};
        }
        std::vector<std::byte> header(kResponseHeader);
        if (!recv_exact(fd, header.data(), header.size())) {
            return {socket_failure("response header failed"), nullptr};
        }
        if (!valid_prefix(header.data(), kResponse)) {
            return {Status::failure(StatusCode::TransportError, "invalid response prefix"), nullptr};
        }
        if (read_u64(header.data() + 8) != request_id) {
            return {Status::failure(StatusCode::TransportError, "response request ID mismatch"), nullptr};
        }
        const auto remote_code = static_cast<std::uint8_t>(header[7]);
        const auto row_bytes = read_u32(header.data() + 16);
        const auto payload_len = read_u32(header.data() + 20);
        const bool ok = remote_code == 0;
        const auto limit = ok ? config_.max_row_bytes : kMaxErrorBytes;
        if (payload_len > limit || (ok && (payload_len == 0 || row_bytes != payload_len))) {
            return {Status::failure(StatusCode::TransportError, "invalid response payload length"), nullptr};
        }
        if (config_.required_row_bytes != 0 && ok && row_bytes != config_.required_row_bytes) {
            return {Status::failure(StatusCode::TransportError, "response row width mismatch"), nullptr};
        }

        std::vector<std::byte> payload(payload_len);
        if (!recv_exact(fd, payload.data(), payload.size())) {
            return {socket_failure("response payload failed"), nullptr};
        }
        reusable = true;
        if (!ok) {
            const auto* message = reinterpret_cast<const char*>(payload.data());
            return {map_remote_status(remote_code, std::string(message, payload.size())), nullptr};
        }

        auto storage = std::make_shared<std::vector<std::byte>>(std::move(payload));
        auto row = std::make_shared<RowPayload>();
        row->row_id = row_id;
        row->row_bytes = *storage;
        row->storage = std::make_shared<VectorRowStorage>(storage);
        return {Status::success(), std::move(row)};
    }

    struct VectorRowStorage final : RowStorage {
        explicit VectorRowStorage(std::shared_ptr<std::vector<std::byte>> data)
            : data_(std::move(data)) {}
        std::span<const std::byte> bytes() const override { return *data_; }
        std::shared_ptr<std::vector<std::byte>> data_;
    };

    TcpEndpoint endpoint_;
    TcpTransportConfig config_;
    std::atomic<std::uint64_t> next_id_{1};
    std::mutex mutex_;
    std::vector<int> idle_;
};

TcpRowTransport::TcpRowTransport(TcpEndpoint endpoint, TcpTransportConfig config)
    : impl_(std::make_unique<Impl>(std::move(endpoint), config)) {}
TcpRowTransport::~TcpRowTransport() = default;
RowReadResult TcpRowTransport::read(const TableVersion& version, RowId row_id) {
    return impl_->read(version, row_id);
}

class RemoteTableServer::Impl {
public:
    Impl(std::shared_ptr<TableCatalog> catalog, RemoteServerConfig config)
        : catalog_(std::move(catalog)), config_(std::move(config)) {}

    ~Impl() { stop(); }

    void start() {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true)) {
            throw std::runtime_error("server is already running");
        }
        listen_fd_ = create_listener();
        if (listen_fd_ < 0) {
            running_ = false;
            throw std::runtime_error(error_message("listen failed"));
        }
        sockaddr_storage address{};
        socklen_t length = sizeof(address);
        if (getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
            if (address.ss_family == AF_INET) {
                port_ = ntohs(reinterpret_cast<sockaddr_in*>(&address)->sin_port);
            } else if (address.ss_family == AF_INET6) {
                port_ = ntohs(reinterpret_cast<sockaddr_in6*>(&address)->sin6_port);
            }
        }
        accept_thread_ = std::thread([this] { accept_loop(); });
    }

    void stop() {
        if (!running_.exchange(false)) {
            if (listen_fd_ >= 0) {
                close(listen_fd_);
                listen_fd_ = -1;
            }
            return;
        }
        if (listen_fd_ >= 0) {
            shutdown(listen_fd_, SHUT_RDWR);
        }
        if (accept_thread_.joinable()) {
            accept_thread_.join();
        }
        {
            std::lock_guard lock(sessions_mutex_);
            for (auto& session : sessions_) {
                shutdown(session->fd, SHUT_RDWR);
            }
        }
        std::vector<std::unique_ptr<Session>> sessions;
        {
            std::lock_guard lock(sessions_mutex_);
            sessions.swap(sessions_);
        }
        for (auto& session : sessions) {
            if (session->thread.joinable()) {
                session->thread.join();
            }
        }
        if (listen_fd_ >= 0) {
            close(listen_fd_);
            listen_fd_ = -1;
        }
        port_ = 0;
    }

    std::uint16_t port() const noexcept { return port_.load(); }
    bool running() const noexcept { return running_.load(); }

private:
    struct Session {
        int fd{-1};
        std::atomic<bool> done{false};
        std::thread thread;
    };

    int create_listener() {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_PASSIVE;
        addrinfo* results = nullptr;
        if (getaddrinfo(config_.host.c_str(), std::to_string(config_.port).c_str(), &hints, &results) != 0) {
            return -1;
        }
        int listener = -1;
        for (auto* entry = results; entry != nullptr; entry = entry->ai_next) {
            listener = socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
            if (listener < 0) {
                continue;
            }
            int one = 1;
            setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            if (bind(listener, entry->ai_addr, entry->ai_addrlen) == 0 &&
                listen(listener, 128) == 0) {
                break;
            }
            close(listener);
            listener = -1;
        }
        freeaddrinfo(results);
        return listener;
    }

    void reap_sessions() {
        std::lock_guard lock(sessions_mutex_);
        for (auto it = sessions_.begin(); it != sessions_.end();) {
            if ((*it)->done.load()) {
                if ((*it)->thread.joinable()) {
                    (*it)->thread.join();
                }
                it = sessions_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void accept_loop() {
        while (running_.load()) {
            reap_sessions();
            pollfd pfd{listen_fd_, POLLIN, 0};
            const auto ready = poll(&pfd, 1, 250);
            if (ready <= 0) {
                continue;
            }
            const int fd = accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (!running_.load()) {
                    break;
                }
                continue;
            }
            set_io_timeout(fd, config_.io_timeout);
            auto session = std::make_unique<Session>();
            session->fd = fd;
            session->thread = std::thread([this, raw = session.get()] { serve_session(raw); });
            std::lock_guard lock(sessions_mutex_);
            sessions_.push_back(std::move(session));
        }
    }

    static std::vector<std::byte> response_header(std::uint64_t request_id, std::uint8_t status,
                                                   std::uint32_t row_bytes, std::uint32_t payload_len) {
        std::vector<std::byte> header;
        header.reserve(kResponseHeader);
        header.insert(header.end(), kMagic.begin(), kMagic.end());
        append_u16(header, kProtocol);
        header.push_back(static_cast<std::byte>(kResponse));
        header.push_back(static_cast<std::byte>(status));
        append_u64(header, request_id);
        append_u32(header, row_bytes);
        append_u32(header, payload_len);
        return header;
    }

    bool send_error(int fd, std::uint64_t request_id, std::uint8_t code, const std::string& message) {
        const std::string bounded = message.substr(0, kMaxErrorBytes);
        auto header = response_header(request_id, code, 0, static_cast<std::uint32_t>(bounded.size()));
        if (!send_bytes(fd, header)) {
            return false;
        }
        const auto* data = reinterpret_cast<const std::byte*>(bounded.data());
        return send_all(fd, data, bounded.size());
    }

    void serve_session(Session* session) {
        const int fd = session->fd;
        while (running_.load()) {
            std::vector<std::byte> header(kRequestHeader);
            if (!recv_exact(fd, header.data(), header.size())) {
                break;
            }
            if (!valid_prefix(header.data(), kRequest)) {
                break;
            }
            const auto request_id = read_u64(header.data() + 8);
            const auto row_id = read_u64(header.data() + 16);
            const auto version_len = read_u32(header.data() + 24);
            if (version_len == 0 || version_len > kMaxVersionBytes) {
                (void)send_error(fd, request_id, 3, "invalid table version length");
                break;
            }
            std::vector<std::byte> version_bytes(version_len);
            if (!recv_exact(fd, version_bytes.data(), version_bytes.size())) {
                break;
            }
            const TableVersion version(reinterpret_cast<const char*>(version_bytes.data()), version_bytes.size());
            auto table = catalog_->find_row(version, row_id);
            if (!table) {
                if (!send_error(fd, request_id, 2, "row is not hosted by this node")) {
                    break;
                }
                continue;
            }
            try {
                const auto row = table->row(row_id);
                if (row.size() > config_.max_row_bytes || row.size() > UINT32_MAX) {
                    (void)send_error(fd, request_id, 3, "row exceeds configured limit");
                    break;
                }
                auto response = response_header(request_id, 0,
                                                static_cast<std::uint32_t>(row.size()),
                                                static_cast<std::uint32_t>(row.size()));
                if (!send_bytes(fd, response) || !send_all(fd, row.data(), row.size())) {
                    break;
                }
            } catch (const std::exception& error) {
                if (!send_error(fd, request_id, 1, error.what())) {
                    break;
                }
            }
        }
        close(fd);
        session->done.store(true);
    }

    std::shared_ptr<TableCatalog> catalog_;
    RemoteServerConfig config_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint16_t> port_{0};
    int listen_fd_{-1};
    std::thread accept_thread_;
    std::mutex sessions_mutex_;
    std::vector<std::unique_ptr<Session>> sessions_;
};

RemoteTableServer::RemoteTableServer(std::shared_ptr<TableCatalog> catalog, RemoteServerConfig config)
    : impl_(std::make_unique<Impl>(std::move(catalog), std::move(config))) {}
RemoteTableServer::~RemoteTableServer() = default;
void RemoteTableServer::start() { impl_->start(); }
void RemoteTableServer::stop() { impl_->stop(); }
std::uint16_t RemoteTableServer::port() const noexcept { return impl_->port(); }
bool RemoteTableServer::running() const noexcept { return impl_->running(); }

}  // namespace ngramlut
