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

bool Table::contains(RowId row_id) const noexcept {
    if (row_id < manifest_.row_offset) {
        return false;
    }
    const auto local_id = row_id - manifest_.row_offset;
    return local_id < manifest_.row_count;
}

std::span<const std::byte> Table::row(RowId row_id) const {
    if (!contains(row_id)) {
        throw std::out_of_range("row ID is outside the table shard");
    }
    const auto local_id = row_id - manifest_.row_offset;
    const auto offset = static_cast<std::size_t>(local_id) * manifest_.row_bytes;
    return storage_->bytes().subspan(offset, manifest_.row_bytes);
}

std::size_t Table::size_bytes() const noexcept {
    return storage_ ? storage_->bytes().size() : 0;
}

void TableCatalog::add(std::shared_ptr<Table> table) {
    if (!table) {
        throw std::invalid_argument("table must not be null");
    }
    const auto& incoming = table->manifest();
    std::unique_lock lock(mutex_);
    auto it = tables_.find(incoming.version);
    if (it != tables_.end()) {
        for (const auto& existing : it->second) {
            const auto& current = existing->manifest();
            if (current.row_bytes != incoming.row_bytes ||
                current.tablet_rows != incoming.tablet_rows ||
                current.placement_epoch != incoming.placement_epoch) {
                throw std::invalid_argument("table shard layout mismatch");
            }
            const bool overlap = incoming.row_offset >= current.row_offset
                                     ? incoming.row_offset - current.row_offset < current.row_count
                                     : current.row_offset - incoming.row_offset < incoming.row_count;
            if (overlap) {
                throw std::invalid_argument("overlapping table shard row range");
            }
        }
    } else {
        it = tables_.emplace(incoming.version, std::vector<std::shared_ptr<Table>>{}).first;
    }
    it->second.push_back(std::move(table));
}

std::shared_ptr<Table> TableCatalog::find_row(const TableVersion& version, RowId row_id) const {
    std::shared_lock lock(mutex_);
    const auto it = tables_.find(version);
    if (it == tables_.end()) {
        return nullptr;
    }
    for (const auto& table : it->second) {
        if (table->contains(row_id)) {
            return table;
        }
    }
    return nullptr;
}

std::shared_ptr<Table> TableCatalog::get(const TableVersion& version) const {
    std::shared_lock lock(mutex_);
    const auto it = tables_.find(version);
    return it == tables_.end() || it->second.empty() ? nullptr : it->second.front();
}

std::vector<std::shared_ptr<Table>> TableCatalog::get_all(const TableVersion& version) const {
    std::shared_lock lock(mutex_);
    const auto it = tables_.find(version);
    return it == tables_.end() ? std::vector<std::shared_ptr<Table>>{} : it->second;
}

}  // namespace ngramlut
