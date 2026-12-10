# NgramLUT

English | [简体中文](README.md)

Shared lookup for read-only N-gram embedding tables in LLM inference, including Qwen PLE and Engram-style tables addressed by row ID.

The current release is a working hardware-independent C++20 prototype with:

- Asynchronous `prefetch → model work → finish`
- Row deduplication, cross-client single-flight, and LRU caching
- Decode / MTP / Prefill / Warmup priorities
- Immutable table validation, tablet placement, read-replica failover, and POSIX shared tables on one host
- Zero-copy rows from shared mappings, with mapping ownership held by asynchronous handles
- Qwen4 N-gram row-ID hashing with a decode-context API
- Explicit timeout, transport, and shutdown statuses; failures never become zero rows

## Build

Requirements: CMake 3.24+, a C++20 compiler, and optionally Ninja.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/ngramlut_hello
```

Run the concurrency benchmark:

```bash
./build/ngramlut_bench 8 200 256
```

The benchmark uses a small synthetic working set. It validates local scheduling only; it does not represent real PLE hit rates, RDMA throughput, or end-to-end TPOT.

## Usage

```cpp
auto runtime = std::make_shared<ngramlut::LookupRuntime>(
    ngramlut::CacheConfig{4096, 4}, transport);
auto client = runtime->create_client();

auto handle = client->prefetch(
    {"table-v1", row_ids, ngramlut::Priority::Decode});

// Run work that does not depend on the fetched rows here.

auto status = handle.finish(std::chrono::milliseconds(1));
if (!status.ok()) {
    // Keep waiting, retry another replica, or fail the request.
    // Never substitute missing rows with zero vectors implicitly.
}

const ngramlut::RowPayload* row = handle.row(position);
```

See [hello_lookup.cpp](examples/hello_lookup.cpp) for a complete example.

### Share one table across processes on one host

A creator fills a `SharedTableCreator` and calls `publish()`. Other processes open it read-only:

```cpp
auto table = ngramlut::open_shared_table("ngramlut-qwen4-v1");
auto catalog = std::make_shared<ngramlut::TableCatalog>();
catalog->add(table);
auto transport = std::make_shared<ngramlut::MemoryTransport>(catalog);
```

Names are single POSIX components, usually backed by `/dev/shm`. Include the model weight version in the name. Duplicate creation is rejected. The creator's normal destructor unlinks the name; existing mappings remain valid, but new processes cannot reopen it. Keep the creator alive or use a separate loader when later processes must open the object. Use `unlink_shared_table(name)` to remove objects left by crashed processes.

See [shared_table.cpp](examples/shared_table.cpp).

### Tablets and replica routing

`Placement` is an immutable snapshot mapping row IDs to fixed ranges and ordered replicas. `PlacementTransport` tries replicas in order after transport failures.

```cpp
auto placement = std::make_shared<ngramlut::Placement>(
    "table-v1", row_count, tablet_rows, epoch, tablets);
auto transport = std::make_shared<ngramlut::PlacementTransport>(
    placement, node_transports);
```

`node_transports` is keyed by `node_id`. Background health checks, automatic migration, and a placement control service are not included; the caller publishes new layouts.

The Qwen4 adapter derives prime table sizes, offsets, and SplitMix multipliers from the model configuration:

```cpp
ngramlut::QwenNGramConfig config;
config.vocab_size = 248320;
config.ngram_vocab_size_base = 10000000;
config.heads_per_ngram = 8;
config.seed = 0;

ngramlut::QwenNGramHasher hasher(config);
auto row_ids = hasher.hash_next(previous_tokens, current_token);
```

Use the values from the target model's `config.json` and load rows with the checkpoint's actual width. The hasher returns row IDs, not embedding values.

## Integration

```cmake
add_subdirectory(path/to/NgramLUT)
target_link_libraries(your_target PRIVATE ngramlut::core)
```

After installation:

```cmake
find_package(ngramlut CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE ngramlut::core)
```

## Current limitations

Not implemented yet:

- RDMA verbs and a cross-node memory pool
- GPU row cache, CUDA Graph support, and vLLM/SGLang integration
- Replica failover, leases, placement service, and checkpoint reader
- Packed-sequence `seq_idx` boundaries; EOS boundaries and contiguous decode context are supported

`MemoryTransport` returns zero-copy row views for both ordinary vectors and shared mappings. Its interface remains a synchronous single-row read; a future RDMA transport will reuse the cache and prefetch layer. Shared tables are tested on Linux/POSIX; other platforms are unsupported.

## License

[Apache License 2.0](LICENSE)
