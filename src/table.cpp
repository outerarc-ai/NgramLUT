#include "ngramlut/table.hpp"

#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace ngramlut {
namespace {

std::size_t checked_table_size(const TableManifest& manifest) {
    if (manifest.row_count == 0 || manifest.row_bytes == 0 || manifest.tablet_rows == 0) {
        throw std::invalid_argument("table dimensions must be non-zero");
    }
    if (manifest.row_count > std::numeric_limits<std::size_t>::max() / manifest.row_bytes) {
        throw std::invalid_argument("table size overflows size_t");
    }
    return static_cast<std::size_t>(manifest.row_count) * manifest.row_bytes;
}

}  // namespace

Table::Table(TableManifest manifest, std::vector<std::byte> data)
    : manifest_(std::move(manifest)), data_(std::move(data)) {
    const auto expected = checked_table_size(manifest_);
    if (data_.size() != expected) {
        throw std::invalid_argument("table data size does not match manifest");
    }
}

std::span<const std::byte> Table::row(RowId row_id) const {
    if (row_id >= manifest_.row_count) {
        throw std::out_of_range("row ID is outside the table");
    }
    const auto offset = static_cast<std::size_t>(row_id) * manifest_.row_bytes;
    return std::span<const std::byte>(data_.data() + offset, manifest_.row_bytes);
}

void TableCatalog::add(std::shared_ptr<Table> table) {
    if (!table) {
        throw std::invalid_argument("table must not be null");
    }
    std::unique_lock lock(mutex_);
    const auto version = table->manifest().version;
    if (tables_.contains(version)) {
        throw std::invalid_argument("duplicate table version: " + version);
    }
    tables_.emplace(version, std::move(table));
}

std::shared_ptr<Table> TableCatalog::get(const TableVersion& version) const {
    std::shared_lock lock(mutex_);
    const auto it = tables_.find(version);
    return it == tables_.end() ? nullptr : it->second;
}

}  // namespace ngramlut
