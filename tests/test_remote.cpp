#include "ngramlut/lookup_runtime.hpp"
#include "ngramlut/placement.hpp"
#include "ngramlut/remote.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using namespace ngramlut;

namespace {

int failures = 0;

void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

std::shared_ptr<Table> make_shard(RowId offset, std::uint64_t rows, std::uint32_t width = 8) {
    TableManifest manifest{"v1", rows, width, 4, 1, offset};
    std::vector<std::byte> data(static_cast<std::size_t>(rows) * width, std::byte{0x5a});
    for (std::uint64_t row = 0; row < rows; ++row) {
        data[static_cast<std::size_t>(row * width)] =
            static_cast<std::byte>((offset + row) & 0xffU);
    }
    return std::make_shared<Table>(manifest, std::move(data));
}

std::shared_ptr<TableCatalog> catalog_with(std::shared_ptr<Table> table) {
    auto catalog = std::make_shared<TableCatalog>();
    catalog->add(std::move(table));
    return catalog;
}

struct ServerFixture {
    explicit ServerFixture(RowId offset, std::uint64_t rows = 16)
        : server(catalog_with(make_shard(offset, rows)),
                 RemoteServerConfig{"127.0.0.1", 0, 2000ms}) {
        server.start();
    }

    TcpEndpoint endpoint() const { return {"127.0.0.1", server.port()}; }
    RemoteTableServer server;
};

void check_row(const RowReadResult& result, RowId row_id) {
    check(result.status.ok() && result.row, "remote row succeeds for " + std::to_string(row_id));
    if (!result.row) {
        return;
    }
    check(result.row->row_id == row_id, "response retains the requested global row ID");
    check(result.row->size() == 8, "response has the expected row width");
    check(result.row->bytes()[0] == static_cast<std::byte>(row_id & 0xffU),
          "shard offset is applied to remote row content");
}

void test_sharded_reads_and_errors() {
    ServerFixture first(0, 8);
    ServerFixture second(8, 8);
    TcpRowTransport a(first.endpoint());
    TcpRowTransport b(second.endpoint());

    check_row(a.read("v1", 3), 3);
    check_row(b.read("v1", 12), 12);
    check(a.read("v1", 9).status.code == StatusCode::NotFound,
          "node does not serve another node's shard");
    check(a.read("missing", 1).status.code == StatusCode::NotFound,
          "unknown version returns not found");

    TcpTransportConfig wrong_width;
    wrong_width.required_row_bytes = 16;
    TcpRowTransport invalid(first.endpoint(), wrong_width);
    check(invalid.read("v1", 1).status.code == StatusCode::TransportError,
          "row width mismatch is rejected");

    TcpRowTransport unreachable({"127.0.0.1", 1}, {20ms});
    const auto failure = unreachable.read("v1", 1);
    check(!failure.status.ok() && !failure.row, "connection failure returns no row");
}

void test_placement_failover() {
    ServerFixture backup(0, 16);
    auto primary = std::make_unique<ServerFixture>(0, 16);
    auto placement = std::make_shared<Placement>(
        "v1", 16, 16, 1,
        std::vector<TabletPlacement>{{0, {{"primary"}, {"backup"}}}});
    std::unordered_map<std::string, std::shared_ptr<ITransport>> nodes{
        {"primary", std::make_shared<TcpRowTransport>(primary->endpoint())},
        {"backup", std::make_shared<TcpRowTransport>(backup.endpoint())},
    };
    PlacementTransport transport(placement, nodes);
    primary->server.stop();
    primary.reset();

    check_row(transport.read("v1", 7), 7);
}

void test_concurrent_clients() {
    ServerFixture fixture(0, 64);
    auto transport = std::make_shared<TcpRowTransport>(fixture.endpoint());
    std::atomic<int> bad{0};
    std::vector<std::thread> clients;
    for (int client = 0; client < 8; ++client) {
        clients.emplace_back([transport, client, &bad] {
            for (int i = 0; i < 40; ++i) {
                const RowId row = static_cast<RowId>((client * 7 + i) % 64);
                auto result = transport->read("v1", row);
                if (!result.status.ok() || !result.row || result.row->row_id != row ||
                    result.row->size() != 8 ||
                    result.row->bytes()[0] != static_cast<std::byte>(row & 0xffU)) {
                    ++bad;
                }
            }
        });
    }
    for (auto& thread : clients) {
        thread.join();
    }
    check(bad.load() == 0, "eight threads share one TCP transport without corrupted responses");
}

void test_lookup_runtime_over_tcp() {
    ServerFixture fixture(0, 16);
    auto transport = std::make_shared<TcpRowTransport>(fixture.endpoint());
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{8, 2}, transport);
    auto first = runtime->create_client();
    auto second = runtime->create_client();
    auto a = first->prefetch({"v1", {4, 4}, Priority::Decode});
    auto b = second->prefetch({"v1", {4}, Priority::Decode});
    check(a.finish(2s).ok(), "runtime finishes remote prefetch");
    check(b.finish(2s).ok(), "coalesced remote prefetch finishes");
    check(a.row(0) && a.row(1) && b.row(0), "duplicate positions retain independent row views");
    if (a.row(0)) {
        check(a.row(0)->bytes()[0] == std::byte{4}, "runtime row references remote storage correctly");
    }
}

int listen_socket(std::uint16_t& port) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        listen(fd, 1) != 0) {
        close(fd);
        return -1;
    }
    socklen_t length = sizeof(address);
    getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length);
    port = ntohs(address.sin_port);
    return fd;
}

void test_read_timeout() {
    std::uint16_t port = 0;
    const int listener = listen_socket(port);
    check(listener >= 0, "timeout fixture listens on loopback");
    if (listener < 0) {
        return;
    }
    std::thread stall([listener] {
        const int fd = accept(listener, nullptr, nullptr);
        if (fd >= 0) {
            std::this_thread::sleep_for(250ms);
            close(fd);
        }
        close(listener);
    });

    TcpTransportConfig config;
    config.io_timeout = 30ms;
    TcpRowTransport client({"127.0.0.1", port}, config);
    const auto start = std::chrono::steady_clock::now();
    auto result = client.read("v1", 1);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    check(result.status.code == StatusCode::DeadlineExceeded,
          "stalled response maps to deadline exceeded");
    check(elapsed < 200ms, "socket timeout returns before the stalled peer closes");
    stall.join();
}

void test_catalog_shard_ranges() {
    auto catalog = std::make_shared<TableCatalog>();
    catalog->add(make_shard(100, 10));
    catalog->add(make_shard(110, 5));
    check(catalog->find_row("v1", 104) != nullptr, "first shard resolves global row");
    check(catalog->find_row("v1", 112) != nullptr, "second shard resolves global row");
    check(catalog->find_row("v1", 109)->contains(109), "shard end boundary is inclusive");
    check(catalog->find_row("v1", 115) == nullptr, "row after final shard is absent");

    bool threw = false;
    try {
        catalog->add(make_shard(105, 10));
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw, "overlapping shard ranges are rejected");
}

}  // namespace

int main() {
    test_catalog_shard_ranges();
    test_sharded_reads_and_errors();
    test_placement_failover();
    test_concurrent_clients();
    test_lookup_runtime_over_tcp();
    test_read_timeout();

    if (failures != 0) {
        std::cerr << failures << " assertion(s) failed\n";
        return 1;
    }
    std::cout << "All remote transport tests passed\n";
    return 0;
}
