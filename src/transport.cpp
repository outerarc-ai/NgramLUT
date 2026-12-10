#include "ngramlut/transport.hpp"

#include <thread>
#include <utility>

namespace ngramlut {

MemoryTransport::MemoryTransport(std::shared_ptr<TableCatalog> catalog)
    : catalog_(std::move(catalog)) {}

void MemoryTransport::set_delay(std::chrono::microseconds delay) noexcept {
    delay_us_.store(delay.count(), std::memory_order_relaxed);
}

RowReadResult MemoryTransport::read(const TableVersion& version, RowId row_id) {
    read_count_.fetch_add(1, std::memory_order_relaxed);

    const auto delay = std::chrono::microseconds(
        delay_us_.load(std::memory_order_relaxed));
    if (delay.count() > 0) {
        std::this_thread::sleep_for(delay);
    }
    if (!available_.load(std::memory_order_relaxed)) {
        return {Status::failure(StatusCode::TransportError, "memory node unavailable"), nullptr};
    }

    auto table = catalog_->get(version);
    if (!table) {
        return {Status::failure(StatusCode::NotFound, "unknown table version"), nullptr};
    }

    try {
        const auto bytes = table->row(row_id);
        auto payload = std::make_shared<RowPayload>();
        payload->row_id = row_id;
        payload->row_bytes = bytes;
        payload->storage = table->storage();
        return {Status::success(), std::move(payload)};
    } catch (const std::out_of_range& error) {
        return {Status::failure(StatusCode::NotFound, error.what()), nullptr};
    }
}

ShardedMemoryTransport::ShardedMemoryTransport(
    std::vector<std::shared_ptr<MemoryTransport>> nodes,
    std::uint64_t tablet_rows)
    : nodes_(std::move(nodes)), tablet_rows_(tablet_rows) {
    if (nodes_.empty() || tablet_rows_ == 0) {
        throw std::invalid_argument("at least one node and non-zero tablet size required");
    }
}

RowReadResult ShardedMemoryTransport::read(const TableVersion& version, RowId row_id) {
    const auto tablet = row_id / tablet_rows_;
    const auto index = tablet % nodes_.size();
    return nodes_[index]->read(version, row_id);
}

}  // namespace ngramlut
