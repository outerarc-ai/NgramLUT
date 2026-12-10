#include "ngramlut/lookup_runtime.hpp"
#include "ngramlut/transport.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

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

std::shared_ptr<TableCatalog> catalog(std::uint64_t rows = 32) {
    TableManifest manifest{"v1", rows, 8, 4, 3};
    std::vector<std::byte> data(static_cast<std::size_t>(rows * 8), std::byte{0x3c});
    auto table = std::make_shared<Table>(manifest, std::move(data));
    auto result = std::make_shared<TableCatalog>();
    result->add(std::move(table));
    return result;
}

std::shared_ptr<Placement> make_placement() {
    return std::make_shared<Placement>(
        "v1", 10, 4, 9,
        std::vector<TabletPlacement>{
            {0, {{"node-a"}, {"node-b"}}},
            {1, {{"node-b"}, {"node-c"}}},
            {2, {{"node-c"}, {"node-a"}}},
        });
}

void test_placement_validation_and_routing() {
    auto placement = make_placement();
    check(placement->tablet_for_row(0).tablet_id == 0, "first row routes to tablet zero");
    check(placement->tablet_for_row(4).tablet_id == 1, "row four routes to tablet one");
    check(placement->tablet_for_row(9).tablet_id == 2, "partial last tablet is addressable");

    bool threw = false;
    try {
        (void)placement->tablet_for_row(10);
    } catch (const std::out_of_range&) {
        threw = true;
    }
    check(threw, "row outside placement is rejected");

    threw = false;
    try {
        Placement invalid("v1", 10, 4, 1, {{0, {{"a"}}}});
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    check(threw, "missing tablets are rejected");

    Placement large("v1", UINT64_MAX, UINT64_MAX, 0, {{0, {{"a"}}}});
    check(large.tablet_count() == 1, "tablet count avoids addition overflow");
    check(large.tablet_for_row(UINT64_MAX - 1).tablet_id == 0,
          "maximum representable row count routes final row");
}

void test_replica_failover() {
    auto placement = make_placement();
    auto node_a = std::make_shared<MemoryTransport>(catalog());
    auto node_b = std::make_shared<MemoryTransport>(catalog());
    auto node_c = std::make_shared<MemoryTransport>(catalog());
    std::unordered_map<std::string, std::shared_ptr<ITransport>> nodes{
        {"node-a", node_a}, {"node-b", node_b}, {"node-c", node_c}};

    PlacementTransport transport(placement, nodes);
    node_a->set_available(false);

    auto result = transport.read("v1", 2);  // tablet 0: a -> b
    check(result.status.ok() && result.row, "tablet zero fails over from a to b");
    check(node_a->read_count() == 1 && node_b->read_count() == 1,
          "only primary and selected backup are read");

    result = transport.read("v1", 5);  // tablet 1: b -> c
    check(result.status.ok(), "tablet one reads from primary b");
    check(node_b->read_count() == 2, "tablet one uses node b");

    result = transport.read("stale-version", 2);
    check(result.status.code == StatusCode::EpochStale,
          "mismatched table version is rejected before node read");

    result = transport.read("v1", 100);
    check(result.status.code == StatusCode::NotFound,
          "out-of-range row is returned as not found");
}

void test_all_replicas_fail_and_attempt_limit() {
    auto placement = make_placement();
    auto node_a = std::make_shared<MemoryTransport>(catalog());
    auto node_b = std::make_shared<MemoryTransport>(catalog());
    auto node_c = std::make_shared<MemoryTransport>(catalog());
    std::unordered_map<std::string, std::shared_ptr<ITransport>> nodes{
        {"node-a", node_a}, {"node-b", node_b}, {"node-c", node_c}};

    node_a->set_available(false);
    node_b->set_available(false);
    PlacementTransport transport(placement, nodes);
    auto result = transport.read("v1", 2);
    check(result.status.code == StatusCode::TransportError,
          "all failed replicas return an explicit error");
    check(!result.row, "failed replica reads expose no row");

    auto limited_b = std::make_shared<MemoryTransport>(catalog());
    auto limited_c = std::make_shared<MemoryTransport>(catalog());
    std::unordered_map<std::string, std::shared_ptr<ITransport>> limited_nodes{
        {"node-a", node_a}, {"node-b", limited_b}, {"node-c", limited_c}};
    PlacementTransport limited(placement, limited_nodes, {1});
    result = limited.read("v1", 2);
    check(result.status.code == StatusCode::TransportError,
          "attempt limit prevents fallback");
    check(limited_b->read_count() == 0, "backup was not attempted under limit one");
}

void test_runtime_coalesces_failover_result() {
    auto placement = make_placement();
    auto node_a = std::make_shared<MemoryTransport>(catalog());
    auto node_b = std::make_shared<MemoryTransport>(catalog());
    auto node_c = std::make_shared<MemoryTransport>(catalog());
    node_a->set_available(false);
    std::unordered_map<std::string, std::shared_ptr<ITransport>> nodes{
        {"node-a", node_a}, {"node-b", node_b}, {"node-c", node_c}};

    auto transport = std::make_shared<PlacementTransport>(placement, nodes);
    auto runtime = std::make_shared<LookupRuntime>(CacheConfig{16, 2}, transport);
    auto first = runtime->create_client();
    auto second = runtime->create_client();

    auto a = first->prefetch({"v1", {2, 2}, Priority::Decode});
    auto b = second->prefetch({"v1", {2}, Priority::Decode});
    check(a.finish(1s).ok(), "first client receives failover row");
    check(b.finish(1s).ok(), "second client shares coalesced failover result");
    check(a.row(0) && a.row(1) && b.row(0), "all duplicate positions retain payloads");
    check(node_b->read_count() == 1, "only one backup read serves concurrent duplicates");
}

}  // namespace

int main() {
    test_placement_validation_and_routing();
    test_replica_failover();
    test_all_replicas_fail_and_attempt_limit();
    test_runtime_coalesces_failover_result();

    if (failures != 0) {
        std::cerr << failures << " assertion(s) failed\n";
        return 1;
    }
    std::cout << "All placement tests passed\n";
    return 0;
}
