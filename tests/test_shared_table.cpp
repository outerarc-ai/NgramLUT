#include "ngramlut/lookup_runtime.hpp"
#include "ngramlut/shared_table.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(__unix__)
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace std::chrono_literals;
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
void expect_throw(Fn&& fn, const std::string& message) {
    bool threw = false;
    try {
        fn();
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, message);
}

std::string unique_name(const std::string& suffix) {
    return "ngramlut-test-" + std::to_string(static_cast<long long>(::getpid())) + "-" + suffix;
}

#if defined(__unix__)

void test_create_open_and_unlink() {
    const auto name = unique_name("basic");
    unlink_shared_table(name);

    TableManifest manifest{"shared-v1", 32, 16, 8, 7};
    SharedTableOptions options{name, manifest, 0600};
    auto creator = SharedTableCreator::create(options);
    auto data = creator.writable_data();
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>(i & 0xffU);
    }

    expect_throw([&] { (void)open_shared_table(name); },
                 "unpublished table cannot be opened");
    expect_throw([&] { (void)SharedTableCreator::create(options); },
                 "duplicate shared table name is rejected");

    SharedTableOptions invalid = options;
    invalid.name = unique_name("invalid");
    invalid.manifest.version.clear();
    expect_throw([&] { (void)SharedTableCreator::create(invalid); },
                 "empty table version is rejected");
    check(!unlink_shared_table(invalid.name), "failed invalid create leaves no object");

    creator.publish();
    creator.publish();

    auto table = open_shared_table(name);
    check(table->manifest().version == "shared-v1", "version survives shared header");
    check(table->manifest().row_count == 32, "row count survives shared header");
    check(table->manifest().placement_epoch == 7, "placement epoch survives shared header");
    check(table->manifest().row_offset == 0, "default row offset remains zero");
    check(table->row(3).size() == 16, "shared row has configured width");
    check(table->row(3)[0] == std::byte{48}, "shared row points at published bytes");

    check(unlink_shared_table(name), "published object can be unlinked");
    check(!unlink_shared_table(name), "second unlink reports absent");

    check(table->row(4)[0] == std::byte{64}, "existing mapping survives unlink");
    expect_throw([&] { (void)open_shared_table(name); },
                 "unlinked name cannot be opened anew");

    const auto shard_name = unique_name("shard");
    SharedTableOptions shard_options{
        shard_name, {"shared-v1", 8, 16, 8, 7, 96}, 0600};
    auto shard_creator = SharedTableCreator::create(shard_options);
    shard_creator.publish();
    auto reopened_shard = open_shared_table(shard_name);
    check(reopened_shard->manifest().row_offset == 96,
          "global shard offset survives reopen");
    check(reopened_shard->contains(96) && reopened_shard->contains(103) &&
              !reopened_shard->contains(104),
          "reopened shard resolves only its global row range");
    shard_creator.unlink();
}

int child_main(const std::string& name, int child_index) {
    try {
        auto table = open_shared_table(name);
        auto catalog = std::make_shared<TableCatalog>();
        catalog->add(table);
        auto transport = std::make_shared<MemoryTransport>(catalog);
        auto runtime = std::make_shared<LookupRuntime>(CacheConfig{32, 2}, transport);
        auto client = runtime->create_client();

        std::vector<RowId> ids;
        for (int i = 0; i < 128; ++i) {
            ids.push_back(static_cast<RowId>((i * 7 + child_index) % 64));
        }
        auto handle = client->prefetch({"shared-v1", ids, Priority::Decode});
        const auto status = handle.finish(5s);
        if (!status.ok()) {
            std::cerr << "child lookup failed: " << status.message << '\n';
            return 2;
        }
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const auto* row = handle.row(i);
            if (row == nullptr || row->row_id != ids[i] || row->size() != 24) {
                return 3;
            }
            const auto expected = static_cast<std::byte>((ids[i] * 24) & 0xffU);
            if (row->bytes().empty() || row->bytes()[0] != expected) {
                return 4;
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "child exception: " << error.what() << '\n';
        return 5;
    }
}

void test_multiple_processes() {
    const auto name = unique_name("processes");
    unlink_shared_table(name);

    constexpr std::uint64_t rows = 64;
    constexpr std::uint32_t row_bytes = 24;
    auto creator = SharedTableCreator::create(
        {name, {"shared-v1", rows, row_bytes, 8, 0}, 0600});
    auto data = creator.writable_data();
    for (std::uint64_t row = 0; row < rows; ++row) {
        data[row * row_bytes] = static_cast<std::byte>((row * row_bytes) & 0xffU);
    }
    creator.publish();

    constexpr int child_count = 4;
    std::vector<pid_t> children;
    for (int i = 0; i < child_count; ++i) {
        const auto pid = ::fork();
        if (pid == 0) {
            _exit(child_main(name, i));
        }
        if (pid < 0) {
            ::perror("fork");
            std::exit(1);
        }
        children.push_back(pid);
    }

    bool ok = true;
    for (auto pid : children) {
        int status = 0;
        if (::waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            std::cerr << "child process failed, wait status=" << status << '\n';
            ok = false;
        }
    }
    check(ok, "four independent processes read the same table through runtime");
    creator.unlink();
}

int creator_main(const std::string& name) {
    try {
        auto creator = SharedTableCreator::create(
            {name, {"persistent-v1", 8, 8, 2, 0}, 0600});
        auto data = creator.writable_data();
        for (std::size_t i = 0; i < data.size(); ++i) {
            data[i] = static_cast<std::byte>(0x5a);
        }
        creator.publish();
        std::cout.flush();
        std::cerr.flush();
        ::_exit(0);  // Preserve the named object without running destructors.
    } catch (const std::exception& error) {
        std::cerr << "creator child exception: " << error.what() << '\n';
        return 2;
    }
}

int reader_main(const std::string& name) {
    try {
        auto table = open_shared_table(name);
        return table->row(7)[7] == std::byte{0x5a} ? 0 : 3;
    } catch (const std::exception& error) {
        std::cerr << "reader child exception: " << error.what() << '\n';
        return 4;
    }
}

void test_object_outlives_creator_process(const char* executable) {
    const auto name = unique_name("persistent");
    unlink_shared_table(name);

    const auto creator_pid = ::fork();
    if (creator_pid == 0) {
        _exit(creator_main(name));
    }
    int creator_status = 0;
    check(::waitpid(creator_pid, &creator_status, 0) == creator_pid &&
              WIFEXITED(creator_status) && WEXITSTATUS(creator_status) == 0,
          "creator process exits after publishing");

    const auto reader_pid = ::fork();
    if (reader_pid == 0) {
        ::execl(executable, executable, "--reader", name.c_str(), static_cast<char*>(nullptr));
        ::perror("execl");
        _exit(127);
    }
    int reader_status = 0;
    check(::waitpid(reader_pid, &reader_status, 0) == reader_pid &&
              WIFEXITED(reader_status) && WEXITSTATUS(reader_status) == 0,
          "fresh exec process opens object after creator exit");
    unlink_shared_table(name);
}

#endif

}  // namespace

int main(int argc, char** argv) {
#if defined(__unix__)
    if (argc == 4 && std::string(argv[1]) == "--child") {
        return child_main(argv[2], std::atoi(argv[3]));
    }
    if (argc == 3 && std::string(argv[1]) == "--create") {
        return creator_main(argv[2]);
    }
    if (argc == 3 && std::string(argv[1]) == "--reader") {
        return reader_main(argv[2]);
    }

    test_create_open_and_unlink();
    test_multiple_processes();
    test_object_outlives_creator_process(argv[0]);

    if (failures != 0) {
        std::cerr << failures << " assertion(s) failed\n";
        return 1;
    }
    std::cout << "All shared-table tests passed\n";
    return 0;
#else
    (void)argc;
    (void)argv;
    std::cout << "Shared-table tests are skipped on this platform\n";
    return 0;
#endif
}
