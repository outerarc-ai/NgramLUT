#include "ngramlut/transport.hpp"

#include <algorithm>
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

    auto table = catalog_->find_row(version, row_id);
    if (!table) {
        return {Status::failure(StatusCode::NotFound, "row is not hosted by this node"), nullptr};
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

PlacementTransport::PlacementTransport(
    std::shared_ptr<const Placement> placement,
    std::unordered_map<std::string, std::shared_ptr<ITransport>> nodes,
    PlacementTransportConfig config)
    : placement_(std::move(placement)),
      nodes_(std::move(nodes)),
      config_(config) {
    if (!placement_) {
        throw std::invalid_argument("placement must not be null");
    }
    for (std::uint64_t tablet = 0; tablet < placement_->tablet_count(); ++tablet) {
        for (const auto& replica : placement_->tablet(tablet).replicas) {
            if (!nodes_.contains(replica.node_id) || !nodes_.at(replica.node_id)) {
                throw std::invalid_argument("missing transport for replica node: " +
                                            replica.node_id);
            }
        }
    }
}

RowReadResult PlacementTransport::read(const TableVersion& version, RowId row_id) {
    if (version != placement_->table_version()) {
        return {Status::failure(StatusCode::EpochStale,
                                "table version does not match placement"), nullptr};
    }

    const TabletPlacement* tablet = nullptr;
    try {
        tablet = &placement_->tablet_for_row(row_id);
    } catch (const std::out_of_range& error) {
        return {Status::failure(StatusCode::NotFound, error.what()), nullptr};
    }

    const auto replica_count = tablet->replicas.size();
    const auto max_attempts = config_.max_attempts == 0
                                  ? replica_count
                                  : std::min(config_.max_attempts, replica_count);
    Status last_status = Status::failure(StatusCode::TransportError, "no replica attempted");

    for (std::size_t i = 0; i < max_attempts; ++i) {
        const auto& node_id = tablet->replicas[i].node_id;
        auto node_it = nodes_.find(node_id);
        if (node_it == nodes_.end() || !node_it->second) {
            last_status = Status::failure(StatusCode::NotSubmitted,
                                          "no transport for node " + node_id);
            continue;
        }

        auto result = node_it->second->read(version, row_id);
        if (result.status.ok() && result.row) {
            return result;
        }
        last_status = result.status;
        if (last_status.code != StatusCode::TransportError &&
            last_status.code != StatusCode::DeadlineExceeded &&
            last_status.code != StatusCode::ShuttingDown &&
            last_status.code != StatusCode::NotFound) {
            return result;
        }
    }
    return {std::move(last_status), nullptr};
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
