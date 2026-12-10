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

class VectorStorage final : public RowStorage {
public:
    explicit VectorStorage(std::vector<std::byte> data) : data_(std::move(data)) {}

    [[nodiscard]] std::span<const std::byte> bytes() const override { return data_; }

private:
    std::vector<std::byte> data_;
};

}  // namespace

Table::Table(TableManifest manifest, std::vector<std::byte> data)
    : Table(manifest, std::make_shared<VectorStorage>(std::move(data))) {}

Table::Table(TableManifest manifest, std::shared_ptr<const RowStorage> storage)
    : manifest_(std::move(manifest)), storage_(std::move(storage)) {
    const auto expected = checked_table_size(manifest_);
    if (!storage_ || storage_->bytes().size() != expected) {
        throw std::invalid_argument("table storage size does not match manifest");
    }
}

std::span<const std::byte> Table::row(RowId row_id) const {
    if (row_id >= manifest_.row_count) {
        throw std::out_of_range("row ID is outside the table");
    }
    const auto offset = static_cast<std::size_t>(row_id) * manifest_.row_bytes;
    return storage_->bytes().subspan(offset, manifest_.row_bytes);
}

std::size_t Table::size_bytes() const noexcept {
    return storage_ ? storage_->bytes().size() : 0;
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
