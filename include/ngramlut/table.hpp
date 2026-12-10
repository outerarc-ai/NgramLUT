#pragma once

#include "ngramlut/types.hpp"

#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace ngramlut {

class Table {
public:
    Table(TableManifest manifest, std::vector<std::byte> data);
    Table(TableManifest manifest, std::shared_ptr<const RowStorage> storage);

    [[nodiscard]] const TableManifest& manifest() const noexcept { return manifest_; }
    [[nodiscard]] std::span<const std::byte> row(RowId row_id) const;
    [[nodiscard]] std::size_t size_bytes() const noexcept;

    // Keeps the underlying allocation or shared mapping alive for async users.
    [[nodiscard]] std::shared_ptr<const RowStorage> storage() const noexcept {
        return storage_;
    }

private:
    TableManifest manifest_;
    std::shared_ptr<const RowStorage> storage_;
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
