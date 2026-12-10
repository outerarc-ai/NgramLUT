#include "ngramlut/lookup_runtime.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <thread>
#include <vector>

using namespace ngramlut;
using namespace std::chrono_literals;

int main(int argc, char** argv) {
    int clients = argc > 1 ? std::stoi(argv[1]) : 8;
    int steps = argc > 2 ? std::stoi(argv[2]) : 200;
    std::size_t rows_per_step = argc > 3 ? static_cast<std::size_t>(std::stoull(argv[3])) : 256;
    constexpr std::uint64_t table_rows = 1u << 18;
    constexpr std::uint32_t row_bytes = 256;

    TableManifest manifest{"bench", table_rows, row_bytes, 4096, 0};
    std::vector<std::byte> data(static_cast<std::size_t>(table_rows) * row_bytes,
                                std::byte{0x5a});
    auto table = std::make_shared<Table>(manifest, std::move(data));
    auto catalog = std::make_shared<TableCatalog>();
    catalog->add(table);

    auto memory = std::make_shared<MemoryTransport>(catalog);
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{8192, 8}, memory);

    std::atomic<bool> start{false};
    std::atomic<int> failed{0};
    std::vector<std::thread> workers;
    const auto begin = std::chrono::steady_clock::now();

    for (int client = 0; client < clients; ++client) {
        workers.emplace_back([&, client] {
            auto sdk = runtime->create_client();
            std::mt19937_64 rng(1234 + client);
            std::vector<RowId> ids(rows_per_step);
            while (!start.load(std::memory_order_acquire)) {
            }
            for (int step = 0; step < steps; ++step) {
                for (auto& id : ids) {
                    // A bounded working set creates cross-client reuse.
                    id = rng() % 4096;
                }
                auto handle = sdk->prefetch({"bench", ids, Priority::Decode});
                if (!handle.finish(5s).ok()) {
                    failed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (auto& worker : workers) {
        worker.join();
    }
    const auto end = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(end - begin).count();
    const auto stats = runtime->stats();
    const auto logical_rows = static_cast<std::uint64_t>(clients) * steps * rows_per_step;

    std::cout << std::fixed << std::setprecision(2)
              << "clients=" << clients << " steps=" << steps
              << " rows/step=" << rows_per_step << "\n"
              << "logical_rows=" << logical_rows << "\n"
              << "seconds=" << seconds << "\n"
              << "rows/s=" << logical_rows / seconds << "\n"
              << "cache_hits=" << stats.cache_hits << "\n"
              << "coalesced=" << stats.coalesced << "\n"
              << "transport_reads=" << stats.transport_reads << "\n"
              << "cache_size=" << runtime->cache_size() << "\n"
              << "failed_batches=" << failed.load() << '\n';

    return failed.load() == 0 ? 0 : 1;
}
