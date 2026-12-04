// Value.h - 语言的最小值单元（meta + data + pinRef）
//
// Value 是 GC 管理的单元（ADR-012/015）：meta=IType* 描述类型，data=IData* 持数据负载。
// 可达性由 GC 从 global 作用域树出发标记（ADR-044），**不**由 scope 跟踪计数决定。
// pinRef 是统一的 native 引用计数（默认 0），语义按所有权区分：
//   - GC-owned：>0 时该 Value 作为额外根被标记（调度器、借用期 pin 等）；
//   - native-owned：即生命周期计数，归 0 时由 GC 引擎销毁。
// C++ 多位置共享/传递 Value 直接走 IGCEngine::ref/unref，无需外层 shared_ptr。
// Value 构造 data->ref++，析构 data->ref--（不销毁 data；data 由 GC sweep 在 ref 归 0 时释放）。
// Value 内存走 IAllocator + placement new（GC 负责分配/释放，ADR-029 §7）。
//
// 关联 ADR: 012（Scope 树）、015（Value meta+data）、016（Type 体系）、029（生命周期）、
//          044（GC 从作用域树可达性标记）

#ifndef NEO_CORE_VALUE_H
#define NEO_CORE_VALUE_H

#include "core/IData.h"

#include <cstdint>

namespace neo::core {

// 前向声明：Type 是 meta（ADR-016，抽象接口，具体实现后续补充）。
// 本阶段 Value 只持 IType* 指针，不需要 Type 完整定义。
class IType;

// 语言的值单元。GC 创建并持有所有权；可达性由 GC 从 global 作用域树标记。
//
// 负载有两种形态（立即数化 L2）：
//   - 装箱：payload_.data 指向 IData（NumberData/StringData/ObjectData/…）；
//   - 内联：payload_.number 直接持 double（仅 Number 临时值），data() 返回 nullptr。
// 内联标记复用 scopeRef_ 的空闲位，Value 仍为 32 字节。
class Value {
    IType* type_;          // meta：类型描述（单例/共享，GC 不管理 Type 生命周期）
    union Payload {
        IData* data;       // 装箱负载（引用计数管理，ADR-015）
        double number;     // 内联 number 负载
        Payload() : data(nullptr) {}
    } payload_;
    int   pinRef_ = 0;     // 手工钉住计数（>0 即额外 GC 根，ADR-044）
    // 被 Scope::values_ 登记的出现次数（ADR-065 两域所有权）。
    // 仅作 popScope 提前释放的提示，不参与 GC 根判定。
    uint32_t scopeRef_ = 0;

public:
    // 构造时 data->ref++（建立"Value 指向 data"引用关系）
    Value(IType* type, IData* data);
    // 内联 number 构造：不分配 data，payload_.number 直接持值。
    Value(IType* type, double number);
    // 析构时 data->ref--（不销毁 data；data 由 GC sweep 在 ref 归 0 时释放）
    ~Value();

    Value(const Value&) = delete;
    Value& operator=(const Value&) = delete;
    Value(Value&&) = delete;
    Value& operator=(Value&&) = delete;

    IType* type() const { return type_; }
    // 内联值没有 data（返回 nullptr）；装箱值返回其负载。
    IData* data() const { return inlinePrimitive() ? nullptr : payload_.data; }
    int   pinRef() const { return pinRef_; }

    // —— 内联 number 负载（立即数化 L2）——
    bool inlinePrimitive() const { return (scopeRef_ & kInlineBit) != 0; }
    double inlineNumber() const { return payload_.number; }
    // 仅用于以 nullptr data 构造后的 Value；写入内联负载并置标记位。
    void setInlineNumber(double number) {
        payload_.number = number;
        scopeRef_ |= kInlineBit;
    }

    // 手工钉住/解除（ADR-044）：>0 时该 Value 是 GC 根，与作用域树可达性无关。
    // 供调度器（Task::entity）等 GC 图之外的强引用使用。
    void pinRefInc() { ++pinRef_; }
    void pinRefDec() { --pinRef_; }

    // 作用域登记计数（ADR-065）：Scope::add 递增、remove 递减。
    // 最高位借作 dead 标记（popScope 已析构、等待 GC 释放内存），
    // 次高位借作 gcOwned 标记（所有权已转移给 GC；未标记 = C++ 拥有），
    // 再次高位借作 inline 标记（负载为内联 number），使 Value 保持 32 字节布局。
    static constexpr uint32_t kDeadBit = 0x80000000u;
    static constexpr uint32_t kGcOwnedBit = 0x40000000u;
    static constexpr uint32_t kInlineBit = 0x20000000u;
    // immediate（L3，ADR-068）：叶子值不进 GC 跟踪表，只由 VM 栈引用保活。
    static constexpr uint32_t kImmediateBit = 0x10000000u;
    static constexpr uint32_t kFlagMask =
        kDeadBit | kGcOwnedBit | kInlineBit | kImmediateBit;
    bool dead() const { return (scopeRef_ & kDeadBit) != 0; }
    void markDead() { scopeRef_ |= kDeadBit; }
    // 所有权：true = 已登记进 GC（GC 负责回收）；false = C++ 拥有。
    bool gcOwned() const { return (scopeRef_ & kGcOwnedBit) != 0; }
    void markGcOwned() { scopeRef_ |= kGcOwnedBit; }
    // immediate：不进 values_、不参与标记；由 VM 栈 pinRef 保活，
    // 归零时经 owner（Context/IImmediateFactory）即时回收（ADR-068）。
    bool immediate() const { return (scopeRef_ & kImmediateBit) != 0; }
    void markImmediate() { scopeRef_ |= kImmediateBit; }
    // immediate 专用：复用 markEpoch_ 存 owner 指针（immediate 永不被标记）。
    void setImmediateOwner(void* owner) {
        markEpoch_ = reinterpret_cast<uint64_t>(owner);
    }
    void* immediateOwner() const { return reinterpret_cast<void*>(markEpoch_); }
    uint32_t scopeRef() const { return scopeRef_ & ~kFlagMask; }
    void scopeRefInc() {
        if (!dead()) {
            scopeRef_ = (scopeRef_ & kFlagMask) | (scopeRef() + 1);
        }
    }
    void scopeRefDec() {
        uint32_t n = scopeRef();
        if (n > 0) scopeRef_ = (scopeRef_ & kFlagMask) | (n - 1);
    }

    // 替换 meta+data（赋值语义，ADR-030 阶段 5）：
    // 旧 data ref--，新 data ref++，type_ 和 data_ 同时替换。
    // Value 本体不变（指针地址不变），仅内部 meta+data 被替换。
    // 返回旧 data（调用方交给 gc->releaseData 回收；ref 归 0 才真正释放）。
    // 目标必须是装箱 Value（绑定槽）；内联临时值不可原地改写。
    IData* replaceMeta(IType* type, IData* data);

    // GC 标记内部用：markEpoch 是「最近一次标记到本 Value 的 GC 代数」。
    // 每轮 collect 用新的单调递增代数，故无需在标记前重置所有 Value
    // （STW 下代数唯一；未活过本轮的 Value 下一轮已不存在，不会出现旧标记
    // 被误认为本轮标记的回环问题）。
    uint64_t markEpoch() const { return markEpoch_; }
    void setMarkEpoch(uint64_t epoch) { markEpoch_ = epoch; }

private:
    uint64_t markEpoch_ = 0;  // 最近一次标记的 GC 代数（0 = 从未标记）
};

// 内联标记复用 scopeRef_ 空闲位，Value 必须保持 32 字节（缓存/内存预算）。
static_assert(sizeof(Value) == 32, "Value must stay 32 bytes");

// 借用值的临时 GC 根（ADR-065 §5）：C++ 局部变量不是 GC 根，从 VM 栈 / 作用域
// 弹出后跨「可能触发分配」的调用（getProperty / call / binaryOp…）持有的值，
// 须用 PinGuard 钉住，否则中途 GC 可能把它当作不可达回收。
// RAII：构造 pinRefInc、析构 pinRefDec；reset 切换目标（先解除旧值）。
class PinGuard {
public:
    PinGuard() = default;
    explicit PinGuard(Value* v) : value_(v) {
        if (value_ != nullptr) value_->pinRefInc();
    }
    ~PinGuard() { release(); }

    PinGuard(const PinGuard&) = delete;
    PinGuard& operator=(const PinGuard&) = delete;

    void reset(Value* v) {
        if (v == value_) return;
        release();
        value_ = v;
        if (value_ != nullptr) value_->pinRefInc();
    }

    Value* get() const { return value_; }

private:
    void release() {
        if (value_ != nullptr) {
            value_->pinRefDec();
            value_ = nullptr;
        }
    }

    Value* value_ = nullptr;
};

}  // namespace neo::core

#endif  // NEO_CORE_VALUE_H
