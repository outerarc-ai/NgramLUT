#include "ngramlut/lookup_runtime.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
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

template <typename Fn>
void test(const std::string& name, Fn&& fn) {
    const auto before = failures;
    try {
        fn();
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << name << " threw: " << error.what() << '\n';
        ++failures;
        return;
    }
    if (failures == before) {
        std::cout << "PASS: " << name << '\n';
    }
}

std::shared_ptr<Table> make_table(std::uint64_t rows = 64,
                                  std::uint32_t row_bytes = 32,
                                  const std::string& version = "v1") {
    TableManifest manifest{version, rows, row_bytes, 8, 0};
    std::vector<std::byte> data(static_cast<std::size_t>(rows) * row_bytes);
    for (std::uint64_t row = 0; row < rows; ++row) {
        for (std::uint32_t col = 0; col < row_bytes; ++col) {
            data[row * row_bytes + col] = static_cast<std::byte>((row + col) & 0xffU);
        }
    }
    return std::make_shared<Table>(manifest, std::move(data));
}

std::shared_ptr<TableCatalog> catalog_with(std::shared_ptr<Table> table) {
    auto catalog = std::make_shared<TableCatalog>();
    catalog->add(std::move(table));
    return catalog;
}

void test_table_validation() {
    auto table = make_table();
    auto bytes = table->row(3);
    check(bytes.size() == 32, "row width matches manifest");
    check(bytes[0] == std::byte{3}, "row offset is correct");

    bool threw = false;
    try {
        (void)table->row(64);
    } catch (const std::out_of_range&) {
        threw = true;
    }
    check(threw, "out-of-range row is rejected");

    auto bad = make_table(4, 8);
    TableManifest manifest = bad->manifest();
    std::vector<std::byte> wrong_size(4);
    threw = false;
    try {
        Table invalid(manifest, std::move(wrong_size));
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw, "mismatched backing storage is rejected");
}

void test_prefetch_preserves_positions() {
    auto catalog = catalog_with(make_table());
    auto memory = std::make_shared<MemoryTransport>(catalog);
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{16, 2}, memory);
    auto client = runtime->create_client();

    PrefetchRequest request{"v1", {7, 2, 7, 9, 2}, Priority::Decode};
    auto handle = client->prefetch(request);
    check(handle.finish(1s).ok(), "mixed batch completes");
    check(handle.size() == 5, "logical row count is preserved");
    check(handle.row(0) == handle.row(2), "duplicate positions resolve to same row");
    check(handle.row(0) && handle.row(0)->row_id == 7, "first row ID is preserved");
    check(handle.row(1) && handle.row(1)->row_id == 2, "second row ID is preserved");
    check(memory->read_count() == 3, "duplicate rows are read once");

    auto cached = client->prefetch({"v1", {7, 2}, Priority::Decode});
    check(cached.finish(1s).ok(), "cached batch completes");
    check(memory->read_count() == 3, "cache hits avoid transport reads");
}

void test_timeout_is_retryable() {
    auto catalog = catalog_with(make_table());
    auto memory = std::make_shared<MemoryTransport>(catalog);
    memory->set_delay(40ms);
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{8, 1}, memory);
    auto client = runtime->create_client();

    auto handle = client->prefetch({"v1", {4}, Priority::Decode});
    auto first = handle.finish(1ms);
    check(first.code == StatusCode::DeadlineExceeded, "short deadline returns timeout");
    auto second = handle.finish(1s);
    check(second.ok(), "same handle can be awaited after timeout");
    check(handle.row(0) != nullptr, "row is available after later completion");
}

void test_error_does_not_become_zero_row() {
    auto catalog = catalog_with(make_table());
    auto memory = std::make_shared<MemoryTransport>(catalog);
    memory->set_available(false);
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{8, 1}, memory);
    auto client = runtime->create_client();

    auto handle = client->prefetch({"v1", {1}, Priority::Decode});
    auto status = handle.finish(1s);
    check(status.code == StatusCode::TransportError, "transport error is surfaced");
    check(handle.row(0) == nullptr, "failed lookup exposes no payload");

    memory->set_available(true);
    auto retry = client->prefetch({"v1", {1}, Priority::Decode});
    check(retry.finish(1s).ok(), "failed flight can be retried");
}

void test_lru() {
    auto catalog = catalog_with(make_table());
    auto memory = std::make_shared<MemoryTransport>(catalog);
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{2, 1}, memory);
    auto client = runtime->create_client();

    auto load = [&](RowId id) {
        auto handle = client->prefetch({"v1", {id}, Priority::Decode});
        return handle.finish(1s).ok();
    };

    check(load(0) && load(1), "initial rows load");
    check(load(0), "row zero is touched");
    check(load(2), "row two evicts least recently used row one");
    const auto reads_before = memory->read_count();
    check(load(0), "row zero remains cached");
    check(memory->read_count() == reads_before, "hot row zero avoids read");
    check(load(1), "evicted row one loads again");
    check(memory->read_count() == reads_before + 1, "row one was evicted");
}

class BlockingTransport final : public ITransport {
public:
    explicit BlockingTransport(std::shared_ptr<TableCatalog> catalog)
        : catalog_(std::move(catalog)) {}

    RowReadResult read(const TableVersion& version, RowId row_id) override {
        entered_.fetch_add(1);
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return release_; });
        auto table = catalog_->get(version);
        auto bytes = table->row(row_id);
        auto payload = std::make_shared<RowPayload>();
        payload->row_id = row_id;
        payload->row_bytes = bytes;
        payload->storage = table->storage();
        return {Status::success(), payload};
    }

    void wait_entered() {
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, 1s, [this] { return entered_.load() > 0; });
    }

    void release_all() {
        {
            std::lock_guard lock(mutex_);
            release_ = true;
        }
        cv_.notify_all();
    }

private:
    std::shared_ptr<TableCatalog> catalog_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool release_{false};
    std::atomic<int> entered_{0};
};

void test_concurrent_single_flight() {
    auto catalog = catalog_with(make_table());
    auto transport = std::make_shared<BlockingTransport>(catalog);
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{0, 1}, transport);
    auto client_a = runtime->create_client();
    auto client_b = runtime->create_client();

    auto first = client_a->prefetch({"v1", {11}, Priority::Decode});
    transport->wait_entered();

    auto second = client_b->prefetch({"v1", {11, 11}, Priority::Decode});
    auto third = client_a->prefetch({"v1", {11}, Priority::Prefill});
    std::this_thread::sleep_for(20ms);

    transport->release_all();
    check(first.finish(1s).ok(), "first client completes");
    check(second.finish(1s).ok(), "second client completes");
    check(third.finish(1s).ok(), "third client completes");
    check(second.row(0) && second.row(1), "coalesced duplicates retain both positions");

    const auto stats = runtime->stats();
    check(stats.unique_misses == 1, "only one unique miss is scheduled");
    check(stats.coalesced == 3, "all repeated logical rows join the existing flight");
}

void test_sharded_transport() {
    auto catalog = catalog_with(make_table(32, 8));
    std::vector<std::shared_ptr<MemoryTransport>> nodes;
    for (int i = 0; i < 4; ++i) {
        nodes.push_back(std::make_shared<MemoryTransport>(catalog));
    }
    ShardedMemoryTransport transport(nodes, 4);
    for (RowId row = 0; row < 16; ++row) {
        auto result = transport.read("v1", row);
        check(result.status.ok(), "sharded row read succeeds");
    }
    std::uint64_t total = 0;
    for (auto& node : nodes) {
        total += node->read_count();
    }
    check(total == 16, "every sharded read is counted once");
}

class FlakyTransport final : public ITransport {
public:
    explicit FlakyTransport(std::shared_ptr<TableCatalog> catalog)
        : memory_(std::make_shared<MemoryTransport>(std::move(catalog))) {}

    RowReadResult read(const TableVersion& version, RowId row_id) override {
        if (throw_once_.exchange(false)) {
            throw std::runtime_error("injected transport exception");
        }
        return memory_->read(version, row_id);
    }

    void fail_next() { throw_once_.store(true); }

private:
    std::shared_ptr<MemoryTransport> memory_;
    std::atomic<bool> throw_once_{false};
};

void test_transport_exception_keeps_worker_alive() {
    auto catalog = catalog_with(make_table());
    auto transport = std::make_shared<FlakyTransport>(catalog);
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{8, 1}, transport);
    auto client = runtime->create_client();

    transport->fail_next();
    auto failed = client->prefetch({"v1", {1}, Priority::Decode});
    check(failed.finish(1s).code == StatusCode::TransportError,
          "thrown exception becomes a transport status");

    auto next = client->prefetch({"v1", {2}, Priority::Decode});
    check(next.finish(1s).ok(), "worker remains usable after an exception");
}

class SelectiveFailureTransport final : public ITransport {
public:
    SelectiveFailureTransport(std::shared_ptr<TableCatalog> catalog, RowId failed_row)
        : memory_(std::make_shared<MemoryTransport>(std::move(catalog))),
          failed_row_(failed_row) {}

    RowReadResult read(const TableVersion& version, RowId row_id) override {
        if (row_id == failed_row_) {
            return {Status::failure(StatusCode::TransportError, "injected row failure"), nullptr};
        }
        return memory_->read(version, row_id);
    }

private:
    std::shared_ptr<MemoryTransport> memory_;
    RowId failed_row_;
};

void test_partial_failure_preserves_successful_rows() {
    auto catalog = catalog_with(make_table());
    auto transport = std::make_shared<SelectiveFailureTransport>(catalog, 1);
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{16, 2}, transport);
    auto client = runtime->create_client();

    auto handle = client->prefetch({"v1", {2, 1, 3}, Priority::Decode});
    check(handle.finish(1s).code == StatusCode::TransportError,
          "batch reports the first row error");
    check(handle.row(0) != nullptr && handle.row(0)->row_id == 2,
          "successful row before the error remains readable");
    check(handle.row(1) == nullptr, "failed row has no payload");
    check(handle.row(2) != nullptr && handle.row(2)->row_id == 3,
          "successful row after the error remains readable");
}

class PriorityTransport final : public ITransport {
public:
    explicit PriorityTransport(std::shared_ptr<TableCatalog> catalog)
        : catalog_(std::move(catalog)) {}

    RowReadResult read(const TableVersion& version, RowId row_id) override {
        {
            std::lock_guard lock(mutex_);
            order_.push_back(row_id);
        }
        if (row_id == 10) {
            entered_.store(true);
            cv_.notify_all();
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return release_; });
        }

        auto table = catalog_->get(version);
        auto bytes = table->row(row_id);
        auto payload = std::make_shared<RowPayload>();
        payload->row_id = row_id;
        payload->row_bytes = bytes;
        payload->storage = table->storage();
        return {Status::success(), payload};
    }

    void wait_entered() {
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, 1s, [this] { return entered_.load(); });
    }

    void release_first() {
        {
            std::lock_guard lock(mutex_);
            release_ = true;
        }
        cv_.notify_all();
    }

    std::vector<RowId> order() {
        std::lock_guard lock(mutex_);
        return order_;
    }

private:
    std::shared_ptr<TableCatalog> catalog_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> entered_{false};
    bool release_{false};
    std::vector<RowId> order_;
};

void test_priority_inheritance_for_queued_flight() {
    auto catalog = catalog_with(make_table(64, 8));
    auto transport = std::make_shared<PriorityTransport>(catalog);
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{0, 1}, transport);
    auto client = runtime->create_client();

    auto first = client->prefetch({"v1", {10}, Priority::Prefill});
    transport->wait_entered();
    auto low = client->prefetch({"v1", {20, 21}, Priority::Prefill});
    auto high = client->prefetch({"v1", {20, 30}, Priority::Decode});

    transport->release_first();
    check(first.finish(1s).ok(), "blocking row completes");
    check(low.finish(1s).ok(), "low-priority request completes");
    check(high.finish(1s).ok(), "coalescing high-priority request completes");

    const auto order = transport->order();
    check(order.size() >= 4 && order[0] == 10 && order[1] == 20 && order[2] == 30,
          "queued flight inherits decode priority");
}

}  // namespace

int main() {
    test("table validation", test_table_validation);
    test("prefetch preserves positions", test_prefetch_preserves_positions);
    test("timeout is retryable", test_timeout_is_retryable);
    test("transport error is explicit", test_error_does_not_become_zero_row);
    test("exact LRU", test_lru);
    test("concurrent single-flight", test_concurrent_single_flight);
    test("sharded transport", test_sharded_transport);
    test("transport exception keeps worker alive", test_transport_exception_keeps_worker_alive);
    test("partial failure preserves successful rows", test_partial_failure_preserves_successful_rows);
    test("priority inheritance for queued flight", test_priority_inheritance_for_queued_flight);

    if (failures != 0) {
        std::cerr << failures << " assertion(s) failed\n";
        return 1;
    }
    std::cout << "All tests passed\n";
    return 0;
}
