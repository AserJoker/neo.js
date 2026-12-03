# ADR-066: 性能探针（PerfProbe）

- 状态: 已接受 (2026-12-03)
- 决策者: aserjoker（项目负责人） + CodeAgent
- 关联: ADR-010（接口-实现-工厂）、ADR-027（FFI 收口）、ADR-062（正则引擎）

## 背景

性能优化需要两类互补的信息：

- **采样定位**：`perf record` 找全程序热点函数，但采样有误差，且无法回答
  「某个夹具到底花了多少时间」「循环执行了多少次」。
- **精确归因**：在夹具开始/结束处计时、在热循环处计数，零采样误差。

现有 `GCStats` / `ValueCreationStats` / `neo_gc_probe` 只覆盖 GC 与创建路径，
缺少统一的埋点、聚合与输出设施。本 ADR 引入 `PerfProbe`。

## 决策

### 1. 编译开关

`NEO_ENABLE_PERF_PROBE`（CMake option，默认 OFF）：

- OFF：所有宏展开为空，热路径零开销、无静态对象；
- ON ：静态 slot 注册 + 原子累加，进程退出时输出。

`NEO_PROFILE`（默认 OFF）在 Release 下追加 `-fno-omit-frame-pointer`，供 perf
回溯调用栈。二者独立：探针不依赖帧指针，perf 不依赖探针。

### 2. 原语

| 宏 | 语义 |
|---|---|
| `NEO_PERF_SLOT(name)` | 在 .cpp 命名空间作用域定义并登记 slot |
| `NEO_PERF_SCOPE(slot)` | RAII 计时：析构累加 `ns` 与 `calls` |
| `NEO_PERF_COUNT(slot)` | 计数 +1（热循环用） |
| `NEO_PERF_COUNT_N(slot, n)` | 计数 +n |
| `NEO_PERF_GAUGE(slot, value)` | 记录最近一次输入规模 |

`PerfSlot` 为 4 个 `std::atomic<uint64_t>`（calls/ns/count/gauge），热路径只做
指针解引用与 relaxed 原子加。slot 按 TU 定义，避免跨 TU 的 extern 复杂度。

### 3. 分层纪律

- **夹具级**用 `NEO_PERF_SCOPE`：正则 `exec`、GC `collect`/`mark`/`sweep`；
- **热循环**只计数：VM 指令、Pike/回溯步数、`inRanges`、数组索引读写；
- **GC 标记内部**不加计时：标记是 O(对象数) 的热循环，计时本身会失真。

### 4. 输出

环境变量 `NEO_PERF_OUT=path` 时进程退出写 JSON Lines；未设置则需显式调用
`infra::perfDump()`（写 stderr）。按 `ns` 降序，每行：

```json
{"name":"regex_exec","calls":8,"ns":80900,"count":0,"gauge":3}
```

纳秒时钟经 `infra::monotonicNowNs()`（实现在 `SteadyClock.cpp`），保持 ADR-027
「chrono 只在 SteadyClock.cpp」的 FFI 收口。

### 5. perf 工作流（WSL2）

WSL2 通常无硬件 PMU，用软件事件兜底：

```bash
# 构建（Release + 帧指针 + 探针）
cmake -S . -B build/wsl-perf -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_BUILD_TYPE=Release -DNEO_PROFILE=ON -DNEO_ENABLE_PERF_PROBE=ON
cmake --build build/wsl-perf -j

# 采样
perf record -g -e cpu-clock -- ./build/wsl-perf/bin/neo_test262 ...
perf report

# 精确夹具
NEO_PERF_OUT=/tmp/perf.json ./build/wsl-perf/bin/neo_test262 ... --no-isolation
```

注意：`neo_test262` 默认按 chunk 起子进程，探针数据在子进程内；需要父进程
聚合时用 `--no-isolation`，或在每个子进程上单独设置 `NEO_PERF_OUT`。

## 当前埋点

| slot | 位置 | 类型 |
|---|---|---|
| `vm_instructions` | `VM::run` 主循环 | count |
| `regex_exec` / `regex_pike_exec` / `regex_backtrack_exec` | `RegexEngine::exec` | scope + gauge |
| `regex_pike_steps` / `regex_pike_inranges` | `RegexPikeVM` | count |
| `regex_backtrack_steps` / `regex_backtrack_inranges` | `RegexVM` | count |
| `array_get_index` / `array_set_index` / `array_sparse_migrate` | `Array.cpp` | count |
| `gc_collect` / `gc_snapshot` / `gc_mark` / `gc_sweep` | `MarkSweepGC::collect` | scope |

## 风险

- 探针开启后原子加会改变热路径耗时；测量时应同时给出「开/关」两组数据。
- slot 名字符串是静态字面量，输出不做 JSON 转义；slot 名限定为 `[a-z0-9_]`。
- 进程退出时才 dump，长驻进程需显式调用 `perfDump()` 做阶段性快照。
