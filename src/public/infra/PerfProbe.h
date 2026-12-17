// PerfProbe.h - 轻量性能探针（采样定位 + 精确夹具统计）
//
// 设计目标：与 perf 采样互补。
//   - perf 找热点函数（采样、全程序）；
//   - 探针给出精确的夹具耗时、调用次数、循环次数（零采样误差）。
//
// 编译开关 NEO_ENABLE_PERF_PROBE（默认 OFF）：
//   - OFF：所有宏展开为空，热路径零开销、无静态对象；
//   - ON ：静态 slot 注册 + 原子累加，退出时输出 JSON Lines。
//
// 使用（仅在 .cpp 的命名空间作用域定义 slot）：
//   NEO_PERF_SLOT(regex_exec);
//   void f() {
//       NEO_PERF_SCOPE(regex_exec);      // RAII 计时 + calls++
//       NEO_PERF_COUNT(regex_exec);      // 计数 +1
//       NEO_PERF_COUNT_N(regex_exec, n); // 计数 +n
//       NEO_PERF_GAUGE(regex_exec, len); // 记录输入规模
//   }
//
// 输出：环境变量 NEO_PERF_OUT=path 时进程退出写 JSON Lines；否则需显式
// 调用 perfDump()。每行：{"name","calls","ns","count","gauge"}。
//
// 关联 ADR: 010（接口-实现-工厂）、027（FFI 收口：chrono 仅在 SteadyClock.cpp）

#ifndef NEO_INFRA_PERF_PROBE_H
#define NEO_INFRA_PERF_PROBE_H

#include <atomic>
#include <cstdint>

namespace neo::infra {

// 探针槽：静态字符串名 + 原子累加器。热路径只做指针解引用与原子加。
struct PerfSlot {
    const char* name = "";
    std::atomic<uint64_t> calls{0};  // NEO_PERF_SCOPE 次数
    std::atomic<uint64_t> ns{0};     // NEO_PERF_SCOPE 累计纳秒
    std::atomic<uint64_t> count{0};  // NEO_PERF_COUNT 累计值
    std::atomic<uint64_t> gauge{0};  // NEO_PERF_GAUGE 最近值
};

// 静态初始化期登记 slot（线程安全，幂等）。
void registerPerfSlot(PerfSlot* slot);
void perfCount(PerfSlot* slot, uint64_t n);
void perfGauge(PerfSlot* slot, uint64_t value);

// 输出所有 slot（按 ns 降序）。NEO_PERF_OUT 非空时写文件，否则写 stderr。
void perfDump();

// 按名字读取单个 slot 的累计值（基准工具分段度量用）；未注册返回 false。
struct PerfSnapshot {
    uint64_t calls = 0;
    uint64_t ns = 0;
    uint64_t count = 0;
    uint64_t gauge = 0;
};
bool perfRead(const char* name, PerfSnapshot& out);

// 清零所有已注册 slot（分段度量前重置基线）。
void perfReset();

// RAII 计时：构造取纳秒时间戳，析构累加 ns 与 calls。
class PerfScope {
public:
    explicit PerfScope(PerfSlot* slot);
    ~PerfScope();
    PerfScope(const PerfScope&) = delete;
    PerfScope& operator=(const PerfScope&) = delete;

private:
    PerfSlot* slot_;
    uint64_t startNs_;
};

}  // namespace neo::infra

#if defined(NEO_PERF_PROBE)

#define NEO_PERF_SLOT(name)                                                  \
    [[maybe_unused]] static ::neo::infra::PerfSlot neo_perf_slot_##name{#name}; \
    [[maybe_unused]] static const bool neo_perf_reg_##name =                 \
        (::neo::infra::registerPerfSlot(&neo_perf_slot_##name), true)

#define NEO_PERF_CONCAT_INNER(a, b) a##b
#define NEO_PERF_CONCAT(a, b) NEO_PERF_CONCAT_INNER(a, b)
#define NEO_PERF_SCOPE(slot)                                                 \
    ::neo::infra::PerfScope NEO_PERF_CONCAT(_neo_perf_scope_, __LINE__)(     \
        &neo_perf_slot_##slot)
#define NEO_PERF_COUNT(slot) ::neo::infra::perfCount(&neo_perf_slot_##slot, 1)
#define NEO_PERF_COUNT_N(slot, n)                                            \
    ::neo::infra::perfCount(&neo_perf_slot_##slot, (n))
#define NEO_PERF_GAUGE(slot, value)                                          \
    ::neo::infra::perfGauge(&neo_perf_slot_##slot, (value))

#else

#define NEO_PERF_SLOT(name)
#define NEO_PERF_SCOPE(slot) ((void)0)
#define NEO_PERF_COUNT(slot) ((void)0)
#define NEO_PERF_COUNT_N(slot, n) ((void)0)
#define NEO_PERF_GAUGE(slot, value) ((void)0)

#endif

#endif  // NEO_INFRA_PERF_PROBE_H
