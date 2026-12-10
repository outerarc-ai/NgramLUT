#include "ngramlut/remote.hpp"
#include "ngramlut/row_file.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace ngramlut;

namespace {

std::atomic<bool> stop_requested{false};

void handle_signal(int) { stop_requested.store(true); }

std::string arg_value(int argc, char** argv, const std::string& name,
                      const std::string& fallback) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (name == argv[i]) {
            return argv[i + 1];
        }
    }
    return fallback;
}

std::uint64_t arg_u64(int argc, char** argv, const std::string& name,
                      std::uint64_t fallback) {
    const auto value = arg_value(argc, argv, name, "");
    return value.empty() ? fallback : std::stoull(value);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && (std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h")) {
        std::cout << "Usage: ngramlut_server [--host 127.0.0.1] [--port 9100] "
                     "[--rows 1000000] [--row-bytes 256] [--row-offset 0] "
                     "[--version demo-v1] [--row-file path]\n"
                     "Without --row-file, serves a deterministic synthetic table.\n";
        return 0;
    }

    try {
        const auto host = arg_value(argc, argv, "--host", "127.0.0.1");
        const auto port = static_cast<std::uint16_t>(arg_u64(argc, argv, "--port", 9100));
        const auto rows = arg_u64(argc, argv, "--rows", 1000000);
        const auto row_bytes = static_cast<std::uint32_t>(
            arg_u64(argc, argv, "--row-bytes", 256));
        const auto offset = arg_u64(argc, argv, "--row-offset", 0);
        const auto version = arg_value(argc, argv, "--version", "demo-v1");
        const auto row_file = arg_value(argc, argv, "--row-file", "");

        TableManifest manifest{version, rows, row_bytes, rows, 0, offset};
        std::shared_ptr<Table> table;
        if (!row_file.empty()) {
            table = open_row_file(row_file, manifest);
        } else {
            std::vector<std::byte> data(static_cast<std::size_t>(rows) * row_bytes, std::byte{0});
            for (std::uint64_t row = 0; row < rows; ++row) {
                data[static_cast<std::size_t>(row) * row_bytes] =
                    static_cast<std::byte>((offset + row) & 0xffU);
            }
            table = std::make_shared<Table>(manifest, std::move(data));
        }
        auto catalog = std::make_shared<TableCatalog>();
        catalog->add(std::move(table));

        RemoteTableServer server(catalog, {host, port});
        server.start();
        std::signal(SIGINT, handle_signal);
        std::signal(SIGTERM, handle_signal);
        std::cout << "listening on " << host << ':' << server.port() << " version=" << version
                  << " rows=" << rows << " offset=" << offset << " row_bytes=" << row_bytes
                  << std::endl;
        while (!stop_requested.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        server.stop();
    } catch (const std::exception& error) {
        std::cerr << "server error: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
