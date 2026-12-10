#pragma once

#include "ngramlut/types.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ngramlut {

struct ReplicaPlacement {
    std::string node_id;
};

struct TabletPlacement {
    std::uint64_t tablet_id{0};
    std::vector<ReplicaPlacement> replicas;
};

class Placement {
public:
    Placement(TableVersion table_version,
              std::uint64_t row_count,
              std::uint64_t tablet_rows,
              std::uint64_t epoch,
              std::vector<TabletPlacement> tablets);

    [[nodiscard]] const TableVersion& table_version() const noexcept { return table_version_; }
    [[nodiscard]] std::uint64_t row_count() const noexcept { return row_count_; }
    [[nodiscard]] std::uint64_t tablet_rows() const noexcept { return tablet_rows_; }
    [[nodiscard]] std::uint64_t epoch() const noexcept { return epoch_; }
    [[nodiscard]] std::uint64_t tablet_count() const noexcept { return tablets_.size(); }

    [[nodiscard]] const TabletPlacement& tablet_for_row(RowId row_id) const;
    [[nodiscard]] const TabletPlacement& tablet(std::uint64_t tablet_id) const;

private:
    TableVersion table_version_;
    std::uint64_t row_count_;
    std::uint64_t tablet_rows_;
    std::uint64_t epoch_;
    std::vector<TabletPlacement> tablets_;
};

}  // namespace ngramlut
