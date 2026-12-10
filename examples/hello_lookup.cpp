#include "ngramlut/lookup_runtime.hpp"

#include <chrono>
#include <cstddef>
#include <iostream>
#include <memory>
#include <vector>

using namespace std::chrono_literals;

int main() {
    constexpr std::uint64_t row_count = 1024;
    constexpr std::uint32_t row_bytes = 128;

    ngramlut::TableManifest manifest{"demo-v1", row_count, row_bytes, 128, 0};
    std::vector<std::byte> data(static_cast<std::size_t>(row_count) * row_bytes);
    for (std::uint64_t row = 0; row < row_count; ++row) {
        for (std::uint32_t col = 0; col < row_bytes; ++col) {
            data[row * row_bytes + col] = static_cast<std::byte>((row + col) & 0xffU);
        }
    }

    auto catalog = std::make_shared<ngramlut::TableCatalog>();
    catalog->add(std::make_shared<ngramlut::Table>(manifest, std::move(data)));

    auto transport = std::make_shared<ngramlut::MemoryTransport>(catalog);
    auto runtime = std::make_shared<ngramlut::LookupRuntime>(
        ngramlut::CacheConfig{256, 4}, transport);
    auto client = runtime->create_client();

    // In an inference engine, submit at the start of the decoder step and run
    // other work before calling finish() near the PLE/Engram consumer.
    auto handle = client->prefetch(
        {"demo-v1", {42, 7, 42, 99}, ngramlut::Priority::Decode});
    const auto status = handle.finish(1s);
    if (!status.ok()) {
        std::cerr << "lookup failed: " << status.message << '\n';
        return 1;
    }

    for (std::size_t i = 0; i < handle.size(); ++i) {
        const auto* row = handle.row(i);
        if (row == nullptr || row->bytes.size() != row_bytes) {
            std::cerr << "missing row at position " << i << '\n';
            return 1;
        }
    }

    std::cout << "loaded " << handle.size() << " logical rows; "
              << transport->read_count() << " transport reads\n";
    return 0;
}
