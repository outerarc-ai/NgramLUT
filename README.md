# NgramLUT

[English](README_EN.md) | 简体中文

面向 LLM 推理的共享 N-gram 嵌入表读取库，适用于 Qwen PLE、Engram 等按 row ID 查询的只读大表。

当前版本提供可运行的 C++20 硬件无关原型：

- 多客户端异步预取：`prefetch → 模型计算 → finish`
- row 去重、并发 single-flight 和 LRU 缓存
- Decode / MTP / Prefill / Warmup 优先级
- 不可变表校验与按 tablet 分片的内存传输
- Qwen4 N-gram row-ID 哈希及 decode 上下文接口
- 明确的超时、传输错误和关闭状态；失败不会返回零行

## 构建

依赖：CMake 3.24+、C++20 编译器、Ninja（可选）。

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/ngramlut_hello
```

运行并发 benchmark：

```bash
./build/ngramlut_bench 8 200 256
```

benchmark 使用小型合成工作集，只用于功能和本地调度测试，不代表真实 PLE 命中率、RDMA 吞吐或端到端 TPOT。

## 使用

```cpp
auto runtime = std::make_shared<ngramlut::LookupRuntime>(
    ngramlut::CacheConfig{4096, 4}, transport);
auto client = runtime->create_client();

auto handle = client->prefetch(
    {"table-v1", row_ids, ngramlut::Priority::Decode});

// 在这里执行不依赖查表结果的计算。

auto status = handle.finish(std::chrono::milliseconds(1));
if (!status.ok()) {
    // 等待、重试副本或让请求失败；不要把缺失行当成零向量。
}

const ngramlut::RowPayload* row = handle.row(position);
```

完整示例见 [hello_lookup.cpp](examples/hello_lookup.cpp)。

Qwen4 适配器根据模型配置生成质数表、offset 和 SplitMix 乘数：

```cpp
ngramlut::QwenNGramConfig config;
config.vocab_size = 248320;
config.ngram_vocab_size_base = 10000000;
config.heads_per_ngram = 8;
config.seed = 0;

ngramlut::QwenNGramHasher hasher(config);
auto row_ids = hasher.hash_next(previous_tokens, current_token);
```

实际接入时必须使用目标模型 `config.json` 中的值，并从 checkpoint 加载对应行宽的权重。哈希结果不含 embedding 数据。

## 接入现有项目

```cmake
add_subdirectory(path/to/NgramLUT)
target_link_libraries(your_target PRIVATE ngramlut::core)
```

安装后也可使用：

```cmake
find_package(ngramlut CONFIG REQUIRED)
target_link_libraries(your_target PRIVATE ngramlut::core)
```

## 当前边界

尚未实现：

- RDMA verbs、跨节点内存池和跨进程共享内存
- GPU row cache、CUDA Graph 和 vLLM/SGLang 适配
- 副本切换、lease、placement 服务和 checkpoint 读取器
- packed sequence 的 `seq_idx` 分段；当前 EOS 分段和连续 decode 上下文已覆盖

当前 `MemoryTransport` 会复制行数据，主要用于测试和作为后续传输实现的参考。

## 许可证

[Apache License 2.0](LICENSE)
