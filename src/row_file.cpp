#include "ngramlut/row_file.hpp"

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

class FileMapping final : public RowStorage {
public:
    FileMapping(void* address, std::size_t size) : address_(address), size_(size) {}
    ~FileMapping() override {
        if (address_ != MAP_FAILED) {
            (void)munmap(address_, size_);
        }
    }

    FileMapping(const FileMapping&) = delete;
    FileMapping& operator=(const FileMapping&) = delete;

    std::span<const std::byte> bytes() const override {
        return {static_cast<const std::byte*>(address_), size_};
    }

private:
    void* address_;
    std::size_t size_;
};

#endif

}  // namespace

std::shared_ptr<Table> open_row_file(const std::string& path, TableManifest manifest) {
#if defined(__unix__) || defined(__APPLE__)
    if (manifest.row_count == 0 || manifest.row_bytes == 0 || manifest.tablet_rows == 0) {
        throw std::invalid_argument("table dimensions must be non-zero");
    }
    if (manifest.row_count > std::numeric_limits<std::size_t>::max() / manifest.row_bytes) {
        throw std::invalid_argument("table size overflows size_t");
    }
    const auto expected = static_cast<std::size_t>(manifest.row_count) * manifest.row_bytes;

    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        throw std::system_error(errno, std::generic_category(), "open row file: " + path);
    }
    struct stat info {};
    if (fstat(fd, &info) != 0) {
        const int error = errno;
        ::close(fd);
        throw std::system_error(error, std::generic_category(), "stat row file");
    }
    if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<std::uintmax_t>(info.st_size) != expected) {
        ::close(fd);
        throw std::invalid_argument("row file size does not match manifest: " + path);
    }

    void* address = ::mmap(nullptr, expected, PROT_READ, MAP_SHARED, fd, 0);
    const int error = errno;
    ::close(fd);
    if (address == MAP_FAILED) {
        throw std::system_error(error, std::generic_category(), "map row file");
    }
    auto storage = std::make_shared<FileMapping>(address, expected);
    return std::make_shared<Table>(std::move(manifest), std::move(storage));
#else
    (void)path;
    (void)manifest;
    throw std::runtime_error("row-file mapping is only supported on POSIX platforms");
#endif
}

}  // namespace ngramlut
