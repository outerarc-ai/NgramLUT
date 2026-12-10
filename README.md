# NgramLUT

[English](README_EN.md) | 简体中文

面向 LLM 推理的共享 N-gram 嵌入表读取库，适用于 Qwen PLE、Engram 等按 row ID 查询的只读大表。

当前版本提供可运行的 C++20 硬件无关原型：

- 多客户端异步预取：`prefetch → 模型计算 → finish`
- row 去重、并发 single-flight 和 LRU 缓存
- Decode / MTP / Prefill / Warmup 优先级
- 不可变表校验、按全局 row ID 分片、tablet placement 和副本故障切换
- 同机 POSIX 共享表零拷贝读取，异步 handle 持有映射所有权
- 可实际启动的 TCP 分片服务与带连接池的客户端，作为跨节点功能回退
- 只读原始行文件 `mmap`，通过 OS 页缓存共享磁盘权重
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

### 同机多进程共享一张表

创建者用 `SharedTableCreator` 填充数据并调用 `publish()`；其他进程只需只读打开：

```cpp
auto table = ngramlut::open_shared_table("ngramlut-qwen4-v1");
auto catalog = std::make_shared<ngramlut::TableCatalog>();
catalog->add(table);
auto transport = std::make_shared<ngramlut::MemoryTransport>(catalog);
```

共享对象使用单个 POSIX 名称，通常位于 `/dev/shm`。名称应包含模型权重版本；重复创建同名对象会被拒绝。创建者正常析构时会 unlink 名称，已有映射继续有效，但新进程无法再打开。需要供后续进程打开时，请让创建者存活或由独立 loader 管理生命周期。异常退出留下的对象可用 `unlink_shared_table(name)` 清理。

示例见 [shared_table.cpp](examples/shared_table.cpp)。

### Tablet 与副本路由

`Placement` 是不可变快照，将 row ID 映射到固定行区间和有序副本；`PlacementTransport` 在传输失败时按顺序尝试副本。

```cpp
auto placement = std::make_shared<ngramlut::Placement>(
    "table-v1", row_count, tablet_rows, epoch, tablets);
auto transport = std::make_shared<ngramlut::PlacementTransport>(
    placement, node_transports);
```

`node_transports` 以 `node_id` 为键。当前没有后台健康检查、自动迁移或控制面服务；新布局由调用方发布。

### 跨节点分片服务

每个节点通过 `TableManifest::row_offset` 只保存自己的全局行区间。客户端使用 `TcpRowTransport`，并可与 `PlacementTransport` 组合实现副本切换。

```bash
./build/ngramlut_server --host 0.0.0.0 --port 9100 \
  --rows 1000000 --row-bytes 256 --row-offset 0 --version demo-v1 \
  --row-file /data/ple-shard-0.bin
```

`--row-file` 是无 header 的连续行主序文件，大小必须严格等于 `rows × row_bytes`，内容对应当前分片从 `row-offset` 开始的行。省略该参数时生成确定性的合成行，用于协议和性能测试。当前尚未直接读取 safetensors checkpoint。两个进程内分片的完整示例见 [remote_lookup.cpp](examples/remote_lookup.cpp)。TCP 路径是连接池上的逐行请求/响应，不是计划中的 RDMA 数据面；目前没有认证和 TLS，只应部署在可信内网。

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

- RDMA verbs、注册内存和 one-sided 跨节点内存池
- GPU row cache、CUDA Graph 和 vLLM/SGLang 适配
- lease、placement 控制面、自动副本迁移和 checkpoint 读取器
- packed sequence 的 `seq_idx` 分段；当前 EOS 分段和连续 decode 上下文已覆盖

`MemoryTransport` 对普通内存表和共享映射提供零拷贝行视图；`TcpRowTransport` 会接收行数据副本。`ITransport` 仍是同步单行读取，由上层工作线程池实现异步预取，后续 RDMA 后端会复用缓存、去重和副本路由。Linux/POSIX 共享表与 TCP 已在 loopback 测试，其他平台暂未验证。

## 许可证

[Apache License 2.0](LICENSE)
