#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace ngramlut {

using RowId = std::uint64_t;
using TableVersion = std::string;

enum class StatusCode {
    Ok = 0,
    InvalidArgument,
    NotFound,
    TransportError,
    DeadlineExceeded,
    EpochStale,
    AccessExpired,
    NotSubmitted,
    ShuttingDown,
};

struct Status {
    StatusCode code{StatusCode::Ok};
    std::string message;

    static Status success() { return {}; }
    static Status failure(StatusCode code, std::string message = {}) {
        return {code, std::move(message)};
    }

    [[nodiscard]] bool ok() const { return code == StatusCode::Ok; }
};

struct TableManifest {
    TableVersion version;
    // Number of rows in this physical table/shard, not the global table size.
    std::uint64_t row_count{0};
    std::uint32_t row_bytes{0};
    std::uint64_t tablet_rows{0};
    std::uint64_t placement_epoch{0};
    // Global row ID of the first row in this shard. Zero for a complete table.
    std::uint64_t row_offset{0};
};

class RowStorage {
public:
    virtual ~RowStorage() = default;
    [[nodiscard]] virtual std::span<const std::byte> bytes() const = 0;
};

struct RowPayload {
    RowId row_id{0};
    std::span<const std::byte> row_bytes;
    std::shared_ptr<const RowStorage> storage;

    [[nodiscard]] std::span<const std::byte> bytes() const { return row_bytes; }
    [[nodiscard]] std::size_t size() const { return row_bytes.size(); }
};

struct RowReadResult {
    Status status;
    std::shared_ptr<const RowPayload> row;
};

enum class Priority : int {
    Decode = 0,
    Mtp = 1,
    Prefill = 2,
    Warmup = 3,
};

struct PrefetchRequest {
    TableVersion table_version;
    std::vector<RowId> row_ids;
    Priority priority{Priority::Decode};
};

struct CacheConfig {
    std::size_t max_rows{4096};
    std::size_t worker_count{4};
};

struct LookupStats {
    std::uint64_t rows_requested{0};
    std::uint64_t unique_misses{0};
    std::uint64_t cache_hits{0};
    std::uint64_t coalesced{0};
    std::uint64_t transport_reads{0};
    std::uint64_t transport_errors{0};
};

}  // namespace ngramlut
