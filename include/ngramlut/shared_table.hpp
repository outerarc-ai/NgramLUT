#pragma once

#include "ngramlut/table.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace ngramlut {

struct SharedTableOptions {
    // POSIX object name without the leading slash, e.g. "ngramlut-demo-v1".
    std::string name;
    TableManifest manifest;
    std::uint32_t mode{0600};
};

// Creates a new POSIX shared-memory object with O_EXCL. Duplicate names are
// rejected; remove stale objects explicitly with unlink_shared_table().
class SharedTableCreator {
public:
    static SharedTableCreator create(const SharedTableOptions& options);
    ~SharedTableCreator();

    SharedTableCreator(const SharedTableCreator&) = delete;
    SharedTableCreator& operator=(const SharedTableCreator&) = delete;
    SharedTableCreator(SharedTableCreator&&) noexcept;
    SharedTableCreator& operator=(SharedTableCreator&&) noexcept;

    // Writable before publish(). Do not modify it after publishing.
    [[nodiscard]] std::span<std::byte> writable_data() const noexcept;

    // Releases a complete table to readers. Idempotent.
    void publish();

    // Unlinks the POSIX name. Existing mappings remain valid. Idempotent.
    void unlink() noexcept;

    [[nodiscard]] std::shared_ptr<Table> table() const noexcept;

private:
    struct Impl;
    explicit SharedTableCreator(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
};

// Opens an existing published table read-only. Throws std::runtime_error if it
// is missing, incomplete, or incompatible with the shared-table format.
std::shared_ptr<Table> open_shared_table(const std::string& name);

// Removes a POSIX shared-memory name. Returns false when it does not exist.
bool unlink_shared_table(const std::string& name);

}  // namespace ngramlut
