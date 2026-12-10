#pragma once

#include "ngramlut/types.hpp"

#include <shared_mutex>
#include <span>
#include <unordered_map>

namespace ngramlut {

class Table {
public:
    Table(TableManifest manifest, std::vector<std::byte> data);

    [[nodiscard]] const TableManifest& manifest() const noexcept { return manifest_; }
    [[nodiscard]] std::span<const std::byte> row(RowId row_id) const;
    [[nodiscard]] std::size_t size_bytes() const noexcept { return data_.size(); }

private:
    TableManifest manifest_;
    std::vector<std::byte> data_;
};

class TableCatalog {
public:
    void add(std::shared_ptr<Table> table);
    [[nodiscard]] std::shared_ptr<Table> get(const TableVersion& version) const;

private:
    mutable std::shared_mutex mutex_;
    std::unordered_map<TableVersion, std::shared_ptr<Table>> tables_;
};

}  // namespace ngramlut
