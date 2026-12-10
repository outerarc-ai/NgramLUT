#include "ngramlut/remote.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using namespace ngramlut;

namespace {

std::shared_ptr<Table> make_table(RowId offset, std::uint64_t rows) {
    constexpr std::uint32_t kRowBytes = 128;
    TableManifest manifest{"demo-v1", rows, kRowBytes, rows, 1, offset};
    std::vector<std::byte> data(static_cast<std::size_t>(rows) * kRowBytes, std::byte{0});
    for (std::uint64_t row = 0; row < rows; ++row) {
        data[static_cast<std::size_t>(row) * kRowBytes] =
            static_cast<std::byte>((offset + row) & 0xffU);
    }
    return std::make_shared<Table>(manifest, std::move(data));
}

}  // namespace

int main() {
    constexpr std::uint64_t kRowsPerNode = 16;
    auto catalog_a = std::make_shared<TableCatalog>();
    auto catalog_b = std::make_shared<TableCatalog>();
    catalog_a->add(make_table(0, kRowsPerNode));
    catalog_b->add(make_table(kRowsPerNode, kRowsPerNode));

    RemoteTableServer server_a(catalog_a, {"127.0.0.1", 0});
    RemoteTableServer server_b(catalog_b, {"127.0.0.1", 0});
    server_a.start();
    server_b.start();

    auto placement = std::make_shared<Placement>(
        "demo-v1", 2 * kRowsPerNode, kRowsPerNode, 1,
        std::vector<TabletPlacement>{
            {0, {{"a"}}},
            {1, {{"b"}}},
        });
    std::unordered_map<std::string, std::shared_ptr<ITransport>> nodes{
        {"a", std::make_shared<TcpRowTransport>(TcpEndpoint{"127.0.0.1", server_a.port()})},
        {"b", std::make_shared<TcpRowTransport>(TcpEndpoint{"127.0.0.1", server_b.port()})},
    };
    PlacementTransport transport(placement, nodes);

    for (RowId row_id : {RowId{3}, RowId{20}}) {
        auto result = transport.read("demo-v1", row_id);
        if (!result.status.ok() || !result.row) {
            std::cerr << "lookup failed for row " << row_id << ": " << result.status.message << '\n';
            return 1;
        }
        std::cout << "row " << row_id << " first byte "
                  << static_cast<unsigned>(result.row->bytes()[0]) << '\n';
    }

    server_b.stop();
    server_a.stop();
    std::cout << "remote lookup completed\n";
    return 0;
}
