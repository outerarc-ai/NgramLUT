#include "ngramlut/row_file.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace ngramlut;

namespace {

int failures = 0;

void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

template <typename Fn>
void expect_error(Fn&& fn, const std::string& message) {
    try {
        fn();
        check(false, message);
    } catch (const std::exception&) {
        check(true, message);
    }
}

class TempFile {
public:
    explicit TempFile(std::size_t bytes) {
        static int counter = 0;
        path_ = std::filesystem::temp_directory_path() /
                 ("ngramlut-row-file-" + std::to_string(::getpid()) + "-" +
                  std::to_string(counter++) + ".bin");
        std::vector<char> data(bytes);
        for (std::size_t i = 0; i < bytes; ++i) {
            data[i] = static_cast<char>(i & 0xffU);
        }
        std::ofstream out(path_, std::ios::binary | std::ios::trunc);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }

    ~TempFile() { std::filesystem::remove(path_); }
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

}  // namespace

int main() {
#if defined(__unix__) || defined(__APPLE__)
    constexpr std::uint64_t kRows = 8;
    constexpr std::uint32_t kWidth = 16;
    TempFile file(kRows * kWidth);
    TableManifest manifest{"file-v1", kRows, kWidth, 4, 2, 100};
    auto table = open_row_file(file.path().string(), manifest);
    check(table->manifest().row_offset == 100, "row-file manifest preserves global offset");
    check(table->contains(100) && table->contains(107) && !table->contains(108),
          "row-file exposes only its global range");
    const auto row = table->row(103);
    check(row.size() == kWidth, "mapped row has configured width");
    check(row[0] == static_cast<std::byte>((3 * kWidth) & 0xffU),
          "global row ID is converted to the correct local file offset");

    expect_error([&] { (void)open_row_file(file.path().string(), {"file-v1", kRows + 1, kWidth}); },
                 "short file is rejected");
    expect_error([&] { (void)open_row_file(file.path().string(), {"file-v1", kRows, kWidth + 1}); },
                 "row width mismatch is rejected");
    expect_error([&] { (void)open_row_file(file.path().string() + ".missing", manifest); },
                 "missing file reports an error");

    TempFile extra(kRows * kWidth + 1);
    expect_error([&] { (void)open_row_file(extra.path().string(), manifest); },
                 "trailing bytes are rejected");
#else
    std::cout << "row-file mapping unsupported on this platform; test skipped\n";
#endif
    if (failures != 0) {
        std::cerr << failures << " assertion(s) failed\n";
        return 1;
    }
    std::cout << "All row-file tests passed\n";
    return 0;
}
