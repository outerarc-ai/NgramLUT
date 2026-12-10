#pragma once

#include "ngramlut/transport.hpp"
#include "ngramlut/types.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <list>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ngramlut {

class LookupRuntime;

// A handle belongs to one prefetch call. It is not safe to call finish() or
// row() concurrently on the same handle.
class PrefetchHandle {
public:
    PrefetchHandle() = default;

    [[nodiscard]] std::size_t size() const noexcept { return row_ids_.size(); }
    [[nodiscard]] bool empty() const noexcept { return row_ids_.empty(); }
    [[nodiscard]] RowId row_id(std::size_t index) const { return row_ids_.at(index); }

    // Waits for all rows. On failure, successful rows remain readable through
    // row(). A timeout leaves the handle unfinished and may be awaited again.
    Status finish(std::chrono::milliseconds timeout);

    // Returns nullptr before finish(), for a failed row, or when index is out
    // of range. Successful rows remain available after a partial failure.
    [[nodiscard]] const RowPayload* row(std::size_t index) const;

private:
    friend class LookupRuntime;

    std::vector<RowId> row_ids_;
    std::vector<std::shared_future<RowReadResult>> futures_;
    std::vector<RowReadResult> results_;
    Status finish_status_;
    bool finished_{false};
};

class LookupClient {
public:
    explicit LookupClient(std::shared_ptr<LookupRuntime> runtime)
        : runtime_(std::move(runtime)) {}

    PrefetchHandle prefetch(const PrefetchRequest& request);

private:
    std::shared_ptr<LookupRuntime> runtime_;
};

class LookupRuntime : public std::enable_shared_from_this<LookupRuntime> {
public:
    LookupRuntime(CacheConfig config, std::shared_ptr<ITransport> transport);
    ~LookupRuntime();

    LookupRuntime(const LookupRuntime&) = delete;
    LookupRuntime& operator=(const LookupRuntime&) = delete;

    PrefetchHandle prefetch(const PrefetchRequest& request);
    [[nodiscard]] std::shared_ptr<LookupClient> create_client();

    [[nodiscard]] LookupStats stats() const;
    [[nodiscard]] std::size_t cache_size() const;

private:
    struct RowKey {
        TableVersion version;
        RowId row_id{0};

        bool operator==(const RowKey& other) const {
            return row_id == other.row_id && version == other.version;
        }
    };

    struct RowKeyHash {
        std::size_t operator()(const RowKey& key) const noexcept {
            const auto version_hash = std::hash<TableVersion>{}(key.version);
            const auto row_hash = std::hash<RowId>{}(key.row_id);
            return version_hash ^ (row_hash + 0x9e3779b97f4a7c15ULL +
                                    (version_hash << 6U) + (version_hash >> 2U));
        }
    };

    struct Flight {
        std::shared_ptr<std::promise<RowReadResult>> promise;
        std::shared_future<RowReadResult> future;
        Priority priority{Priority::Decode};
        std::uint64_t generation{0};
        bool reading{false};
    };

    struct CacheEntry {
        std::shared_ptr<const RowPayload> payload;
        std::list<RowKey>::iterator lru_it;
    };

    struct Task {
        RowKey key;
        Priority priority{Priority::Decode};
        std::uint64_t sequence{0};
        std::uint64_t generation{0};
        std::shared_ptr<Flight> flight;
    };

    struct TaskCompare {
        bool operator()(const Task& lhs, const Task& rhs) const {
            if (lhs.priority != rhs.priority) {
                return static_cast<int>(lhs.priority) > static_cast<int>(rhs.priority);
            }
            return lhs.sequence > rhs.sequence;
        }
    };

    void worker_loop();
    void shutdown();

    CacheConfig config_;
    std::shared_ptr<ITransport> transport_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_{false};
    std::uint64_t next_sequence_{0};

    std::priority_queue<Task, std::vector<Task>, TaskCompare> tasks_;
    std::unordered_map<RowKey, std::shared_ptr<Flight>, RowKeyHash> flights_;
    std::list<RowKey> lru_;
    std::unordered_map<RowKey, CacheEntry, RowKeyHash> cache_;

    std::vector<std::jthread> workers_;

    std::atomic<std::uint64_t> rows_requested_{0};
    std::atomic<std::uint64_t> unique_misses_{0};
    std::atomic<std::uint64_t> cache_hits_{0};
    std::atomic<std::uint64_t> coalesced_{0};
    std::atomic<std::uint64_t> transport_reads_{0};
    std::atomic<std::uint64_t> transport_errors_{0};
};

}  // namespace ngramlut
