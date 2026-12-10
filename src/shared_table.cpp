#include "ngramlut/shared_table.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ngramlut {
namespace {

#if defined(__unix__) || defined(__APPLE__)

constexpr std::uint64_t kMagic = 0x4e4752414d4c5554ULL;  // "NGRAMLUT"
constexpr std::uint32_t kFormatVersion = 2;
constexpr std::uint64_t kHeaderBytes = 4096;
constexpr std::uint32_t kStateWriting = 0;
constexpr std::uint32_t kStateReady = 1;

struct Header {
    std::uint64_t magic;
    std::uint32_t format_version;
    std::uint32_t state;
    std::uint64_t header_bytes;
    std::uint64_t row_count;
    std::uint64_t tablet_rows;
    std::uint64_t placement_epoch;
    std::uint64_t row_offset;
    std::uint32_t row_bytes;
    std::uint32_t version_length;
    char table_version[3976];
};

static_assert(sizeof(Header) <= kHeaderBytes);
static_assert(std::atomic_ref<std::uint32_t>::required_alignment <= alignof(Header));

std::string posix_name(const std::string& name) {
    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) {
        throw std::invalid_argument("shared table name must be a single POSIX path component");
    }
    return "/" + name;
}

std::size_t checked_data_bytes(const TableManifest& manifest) {
    if (manifest.row_count == 0 || manifest.row_bytes == 0 || manifest.tablet_rows == 0) {
        throw std::invalid_argument("table dimensions must be non-zero");
    }
    if (manifest.row_count > std::numeric_limits<std::size_t>::max() / manifest.row_bytes) {
        throw std::invalid_argument("table size overflows size_t");
    }
    return static_cast<std::size_t>(manifest.row_count) * manifest.row_bytes;
}

std::uint64_t checked_total_bytes(std::size_t data_bytes) {
    if (data_bytes > std::numeric_limits<std::uint64_t>::max() - kHeaderBytes) {
        throw std::invalid_argument("shared table size overflows uint64");
    }
    return kHeaderBytes + data_bytes;
}

int errno_exception(const std::string& operation, int error = errno) {
    throw std::system_error(error, std::generic_category(), operation);
}

class MappedStorage final : public RowStorage {
public:
    MappedStorage(void* address, std::size_t bytes, bool writable)
        : address_(address), bytes_(bytes), writable_(writable) {}

    ~MappedStorage() override {
        if (address_ != MAP_FAILED) {
            ::munmap(address_, bytes_);
        }
    }

    MappedStorage(const MappedStorage&) = delete;
    MappedStorage& operator=(const MappedStorage&) = delete;

    [[nodiscard]] std::span<const std::byte> bytes() const override {
        const auto* header = static_cast<const std::byte*>(address_);
        return std::span<const std::byte>(header + kHeaderBytes, bytes_ - kHeaderBytes);
    }

    [[nodiscard]] std::span<std::byte> writable_data() const {
        if (!writable_) {
            throw std::logic_error("shared table is mapped read-only");
        }
        auto* base = static_cast<std::byte*>(address_);
        return std::span<std::byte>(base + kHeaderBytes, bytes_ - kHeaderBytes);
    }

    [[nodiscard]] Header* header() const { return static_cast<Header*>(address_); }

private:
    void* address_;
    std::size_t bytes_;
    bool writable_;
};

std::shared_ptr<MappedStorage> map_fd(int fd, std::size_t total_bytes, bool writable) {
    const int protection = PROT_READ | (writable ? PROT_WRITE : 0);
    void* address = ::mmap(nullptr, total_bytes, protection, MAP_SHARED, fd, 0);
    if (address == MAP_FAILED) {
        errno_exception("mmap shared table");
    }
    return std::make_shared<MappedStorage>(address, total_bytes, writable);
}

void validate_header(const Header& header, std::size_t file_bytes) {
    if (header.magic != kMagic || header.format_version != kFormatVersion ||
        header.header_bytes != kHeaderBytes || header.state != kStateReady) {
        throw std::runtime_error("shared table is incompatible or not ready");
    }
    if (header.row_bytes == 0 || header.row_count == 0 || header.tablet_rows == 0 ||
        header.version_length == 0 || header.version_length > sizeof(header.table_version)) {
        throw std::runtime_error("shared table header is invalid");
    }
    if (header.row_count > std::numeric_limits<std::size_t>::max() / header.row_bytes) {
        throw std::runtime_error("shared table dimensions overflow size_t");
    }
    const auto data_bytes = static_cast<std::size_t>(header.row_count) * header.row_bytes;
    if (file_bytes != kHeaderBytes + data_bytes) {
        throw std::runtime_error("shared table size does not match its header");
    }
}

#endif

}  // namespace

#if defined(__unix__) || defined(__APPLE__)

struct SharedTableCreator::Impl {
    std::string name;
    int fd{-1};
    std::size_t total_bytes{0};
    std::shared_ptr<MappedStorage> storage;
    bool published{false};
    bool unlinked{false};
};

SharedTableCreator SharedTableCreator::create(const SharedTableOptions& options) {
    if (options.manifest.version.empty() ||
        options.manifest.version.size() > sizeof(Header::table_version)) {
        throw std::invalid_argument("table version is empty or too long");
    }

    const auto data_bytes = checked_data_bytes(options.manifest);
    const auto total_bytes = checked_total_bytes(data_bytes);
    const auto name = posix_name(options.name);

    const int fd = ::shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL,
                              static_cast<mode_t>(options.mode));
    if (fd < 0) {
        errno_exception("shm_open create '" + options.name + "'");
    }

    try {
        if (::ftruncate(fd, static_cast<off_t>(total_bytes)) != 0) {
            errno_exception("ftruncate shared table");
        }
        auto storage = map_fd(fd, total_bytes, true);

        auto* header = storage->header();
        std::memset(header, 0, kHeaderBytes);
        header->magic = kMagic;
        header->format_version = kFormatVersion;
        header->state = kStateWriting;
        header->header_bytes = kHeaderBytes;
        header->row_count = options.manifest.row_count;
        header->tablet_rows = options.manifest.tablet_rows;
        header->placement_epoch = options.manifest.placement_epoch;
        header->row_offset = options.manifest.row_offset;
        header->row_bytes = options.manifest.row_bytes;
        header->version_length = static_cast<std::uint32_t>(options.manifest.version.size());
        std::memcpy(header->table_version, options.manifest.version.data(),
                    options.manifest.version.size());

        auto impl = std::make_shared<Impl>();
        impl->name = name;
        impl->fd = fd;
        impl->total_bytes = static_cast<std::size_t>(total_bytes);
        impl->storage = std::move(storage);
        return SharedTableCreator(std::move(impl));
    } catch (...) {
        ::close(fd);
        ::shm_unlink(name.c_str());
        throw;
    }
}

SharedTableCreator::SharedTableCreator(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

SharedTableCreator::SharedTableCreator(SharedTableCreator&&) noexcept = default;
SharedTableCreator& SharedTableCreator::operator=(SharedTableCreator&&) noexcept = default;

SharedTableCreator::~SharedTableCreator() {
    if (!impl_) {
        return;
    }
    if (impl_->fd >= 0) {
        ::close(impl_->fd);
        impl_->fd = -1;
    }
    if (!impl_->published && !impl_->unlinked) {
        ::shm_unlink(impl_->name.c_str());
    }
}

std::span<std::byte> SharedTableCreator::writable_data() const noexcept {
    if (!impl_ || !impl_->storage) {
        return {};
    }
    return impl_->storage->writable_data();
}

void SharedTableCreator::publish() {
    if (!impl_ || !impl_->storage) {
        throw std::logic_error("shared table creator is empty");
    }
    if (impl_->published) {
        return;
    }
    std::atomic_ref<std::uint32_t> state(impl_->storage->header()->state);
    state.store(kStateReady, std::memory_order_release);
    impl_->published = true;
}

void SharedTableCreator::unlink() noexcept {
    if (!impl_ || impl_->unlinked) {
        return;
    }
    ::shm_unlink(impl_->name.c_str());
    impl_->unlinked = true;
}

std::shared_ptr<Table> SharedTableCreator::table() const noexcept {
    if (!impl_ || !impl_->storage) {
        return nullptr;
    }
    try {
        auto* header = impl_->storage->header();
        TableManifest manifest{
            std::string(header->table_version, header->version_length),
            header->row_count,
            header->row_bytes,
            header->tablet_rows,
            header->placement_epoch,
            header->row_offset,
        };
        return std::make_shared<Table>(manifest, impl_->storage);
    } catch (...) {
        return nullptr;
    }
}

std::shared_ptr<Table> open_shared_table(const std::string& name) {
    const auto posix = posix_name(name);
    const int fd = ::shm_open(posix.c_str(), O_RDONLY, 0);
    if (fd < 0) {
        errno_exception("shm_open '" + name + "'");
    }

    struct FdGuard {
        int fd;
        ~FdGuard() { ::close(fd); }
    } guard{fd};

    struct stat info {};
    if (::fstat(fd, &info) != 0) {
        errno_exception("fstat shared table");
    }
    if (info.st_size < static_cast<off_t>(kHeaderBytes)) {
        throw std::runtime_error("shared table is smaller than its header");
    }

    const auto total_bytes = static_cast<std::size_t>(info.st_size);
    auto storage = map_fd(fd, total_bytes, false);
    const auto* header = storage->header();

    // Acquire pairs with the creator's release store of the ready state.
    const auto state = std::atomic_ref<std::uint32_t>(
                           const_cast<Header*>(header)->state)
                           .load(std::memory_order_acquire);
    if (state != kStateReady) {
        throw std::runtime_error("shared table is not ready");
    }
    validate_header(*header, total_bytes);

    TableManifest manifest{
        std::string(header->table_version, header->version_length),
        header->row_count,
        header->row_bytes,
        header->tablet_rows,
        header->placement_epoch,
        header->row_offset,
    };
    return std::make_shared<Table>(std::move(manifest), std::move(storage));
}

bool unlink_shared_table(const std::string& name) {
    const auto posix = posix_name(name);
    if (::shm_unlink(posix.c_str()) == 0) {
        return true;
    }
    if (errno == ENOENT) {
        return false;
    }
    errno_exception("shm_unlink '" + name + "'");
    return false;
}

#else

SharedTableCreator SharedTableCreator::create(const SharedTableOptions&) {
    throw std::runtime_error("POSIX shared memory is not supported on this platform");
}

SharedTableCreator::SharedTableCreator(std::shared_ptr<Impl>) {}
SharedTableCreator::SharedTableCreator(SharedTableCreator&&) noexcept = default;
SharedTableCreator& SharedTableCreator::operator=(SharedTableCreator&&) noexcept = default;
SharedTableCreator::~SharedTableCreator() = default;
std::span<std::byte> SharedTableCreator::writable_data() const noexcept { return {}; }
void SharedTableCreator::publish() {}
void SharedTableCreator::unlink() noexcept {}
std::shared_ptr<Table> SharedTableCreator::table() const noexcept { return nullptr; }

std::shared_ptr<Table> open_shared_table(const std::string&) {
    throw std::runtime_error("POSIX shared memory is not supported on this platform");
}

bool unlink_shared_table(const std::string&) {
    throw std::runtime_error("POSIX shared memory is not supported on this platform");
}

#endif

}  // namespace ngramlut
