# NgramLUT

English | [简体中文](README.md)

Shared lookup for read-only N-gram embedding tables in LLM inference, including Qwen PLE and Engram-style tables addressed by row ID.

The current release is a working hardware-independent C++20 prototype with:

- Asynchronous `prefetch → model work → finish`
- Row deduplication, cross-client single-flight, and LRU caching
- Decode / MTP / Prefill / Warmup priorities
- Immutable table validation and tablet-sharded memory transport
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

- RDMA verbs, a cross-node memory pool, and cross-process shared memory
- GPU row cache, CUDA Graph support, and vLLM/SGLang integration
- Replica failover, leases, placement service, and checkpoint reader
- Packed-sequence `seq_idx` boundaries; EOS boundaries and contiguous decode context are supported

`MemoryTransport` currently copies row payloads. It is intended for tests and as a reference for future transports.

## License

[Apache License 2.0](LICENSE)
