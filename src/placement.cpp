#include "ngramlut/placement.hpp"

#include <stdexcept>
#include <utility>

namespace ngramlut {

Placement::Placement(TableVersion table_version,
                     std::uint64_t row_count,
                     std::uint64_t tablet_rows,
                     std::uint64_t epoch,
                     std::vector<TabletPlacement> tablets)
    : table_version_(std::move(table_version)),
      row_count_(row_count),
      tablet_rows_(tablet_rows),
      epoch_(epoch),
      tablets_(std::move(tablets)) {
    if (table_version_.empty() || row_count_ == 0 || tablet_rows_ == 0 || tablets_.empty()) {
        throw std::invalid_argument("placement dimensions and version must be non-zero");
    }

    const auto expected_count = row_count_ / tablet_rows_ +
                                (row_count_ % tablet_rows_ != 0 ? 1U : 0U);
    if (tablets_.size() != expected_count) {
        throw std::invalid_argument("placement tablet count does not match row count");
    }

    for (std::size_t i = 0; i < tablets_.size(); ++i) {
        const auto& tablet = tablets_[i];
        if (tablet.tablet_id != i || tablet.replicas.empty()) {
            throw std::invalid_argument("tablet IDs must be contiguous and replicas non-empty");
        }
        for (const auto& replica : tablet.replicas) {
            if (replica.node_id.empty()) {
                throw std::invalid_argument("replica node ID must not be empty");
            }
        }
    }
}

const TabletPlacement& Placement::tablet_for_row(RowId row_id) const {
    if (row_id >= row_count_) {
        throw std::out_of_range("row ID is outside placement");
    }
    return tablet(row_id / tablet_rows_);
}

const TabletPlacement& Placement::tablet(std::uint64_t tablet_id) const {
    if (tablet_id >= tablets_.size()) {
        throw std::out_of_range("tablet ID is outside placement");
    }
    return tablets_[static_cast<std::size_t>(tablet_id)];
}

}  // namespace ngramlut
