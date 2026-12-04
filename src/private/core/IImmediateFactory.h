// IImmediateFactory.h (private) - VM 内部 immediate 值工厂（ADR-068）
//
// immediate 是执行器内部表示：叶子值不进 GC 跟踪表，只由 VM 操作数栈的
// pinRef 保活。它**不进入 IContext 公共接口**——引擎 API 面向 native 扩展
// 作者，必须保持窄而稳定。
//
// VM / FunctionInvoke / Module 等 private 执行层在构造时
// dynamic_cast<IImmediateFactory*>(ctx) 一次并缓存。
//
// 关联 ADR: 068（L3 立即数化）、067（ephemeral 去跟踪评估）

#ifndef NEO_CORE_PRIVATE_I_IMMEDIATE_FACTORY_H
#define NEO_CORE_PRIVATE_I_IMMEDIATE_FACTORY_H

#include <cstddef>
#include <string_view>

namespace neo::bigint {
class BigInt;
}  // namespace neo::bigint

namespace neo::core {

class Value;

class IImmediateFactory {
public:
    virtual ~IImmediateFactory() = default;

    // 创建 immediate 叶子值（不登记 values_，不触发 GC）。
    // 小整数 / undefined / null / boolean 仍复用 tracked 单例。
    virtual Value* createImmediateNumber(double n) = 0;
    virtual Value* createImmediateString(std::string_view s) = 0;
    virtual Value* createImmediateBigInt(const neo::bigint::BigInt& value) = 0;

    // 读取快照：叶子类型返回 immediate（或单例），其余返回 transient tracked 副本。
    virtual Value* cloneValueImmediate(Value* source) = 0;

    // 把 immediate 物化为 tracked Value（返回新指针；非 immediate 原样返回）。
    virtual Value* materialize(Value* v) = 0;

    // 栈引用释放：immediate 且 pinRef 归零则即时回收，否则 pinRefDec。
    virtual void releaseValuePin(Value* v) = 0;

    // 当前存活的 immediate 数（诊断/泄漏断言）。
    virtual size_t immediateCount() const = 0;
};

}  // namespace neo::core

#endif  // NEO_CORE_PRIVATE_I_IMMEDIATE_FACTORY_H
