#pragma once

#include "ngramlut/table.hpp"
#include "ngramlut/types.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <vector>

namespace ngramlut {

class ITransport {
public:
    virtual ~ITransport() = default;
    virtual RowReadResult read(const TableVersion& version, RowId row_id) = 0;
};

class MemoryTransport final : public ITransport {
public:
    explicit MemoryTransport(std::shared_ptr<TableCatalog> catalog);

    RowReadResult read(const TableVersion& version, RowId row_id) override;

    void set_available(bool available) noexcept { available_.store(available); }
    void set_delay(std::chrono::microseconds delay) noexcept;
    [[nodiscard]] std::uint64_t read_count() const noexcept {
        return read_count_.load(std::memory_order_relaxed);
    }

private:
    std::shared_ptr<TableCatalog> catalog_;
    std::atomic<bool> available_{true};
    std::atomic<std::int64_t> delay_us_{0};
    std::atomic<std::uint64_t> read_count_{0};
};

class ShardedMemoryTransport final : public ITransport {
public:
    ShardedMemoryTransport(std::vector<std::shared_ptr<MemoryTransport>> nodes,
                           std::uint64_t tablet_rows);

    RowReadResult read(const TableVersion& version, RowId row_id) override;
    [[nodiscard]] std::size_t shard_count() const noexcept { return nodes_.size(); }
    [[nodiscard]] MemoryTransport& node(std::size_t index) { return *nodes_.at(index); }

private:
    std::vector<std::shared_ptr<MemoryTransport>> nodes_;
    std::uint64_t tablet_rows_;
};

}  // namespace ngramlut
