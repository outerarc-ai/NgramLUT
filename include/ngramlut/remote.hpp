#pragma once

#include "ngramlut/table.hpp"
#include "ngramlut/transport.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace ngramlut {

struct TcpEndpoint {
    std::string host{"127.0.0.1"};
    std::uint16_t port{0};
};

struct TcpTransportConfig {
    std::chrono::milliseconds io_timeout{5000};
    std::size_t max_idle_connections{8};
    std::uint32_t max_row_bytes{16U * 1024U * 1024U};
    // Optional integrity check: reject a different checkpoint row width.
    std::uint32_t required_row_bytes{0};
};

class TcpRowTransport final : public ITransport {
public:
    TcpRowTransport(TcpEndpoint endpoint, TcpTransportConfig config = {});
    ~TcpRowTransport() override;

    TcpRowTransport(const TcpRowTransport&) = delete;
    TcpRowTransport& operator=(const TcpRowTransport&) = delete;

    RowReadResult read(const TableVersion& version, RowId row_id) override;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

struct RemoteServerConfig {
    std::string host{"127.0.0.1"};
    std::uint16_t port{0};
    std::chrono::milliseconds io_timeout{5000};
    std::uint32_t max_row_bytes{16U * 1024U * 1024U};
};

class RemoteTableServer final {
public:
    RemoteTableServer(std::shared_ptr<TableCatalog> catalog, RemoteServerConfig config);
    ~RemoteTableServer();

    RemoteTableServer(const RemoteTableServer&) = delete;
    RemoteTableServer& operator=(const RemoteTableServer&) = delete;

    void start();
    void stop();
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] bool running() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ngramlut
