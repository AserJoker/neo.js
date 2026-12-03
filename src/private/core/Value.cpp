// value.cpp - Value 构造/析构实现
//
// Value 构造调 data->ref++，析构调 data->ref--（不销毁 data，data 由 GC sweep 释放）。
// 内联 number 负载不持 data，构造/析构都不触碰引用计数。
//
// 关联 ADR: 015（Value meta+data 引用计数分层）、029（生命周期）

#include "core/Value.h"

#include <cassert>

namespace neo::core {

Value::Value(IType* type, IData* data) : type_(type) {
    payload_.data = data;
    if (payload_.data != nullptr) {
        ++payload_.data->ref_;
    }
}

Value::Value(IType* type, double number) : type_(type) {
    payload_.number = number;
    scopeRef_ |= kInlineBit;
}

Value::~Value() {
    // 仅递减 data 引用计数，不释放 data（GC sweep 在 ref 归 0 时 allocator->free）
    // 注：data_ 的最终释放由 GC 负责（GC 持 IAllocator*）
    if (!inlinePrimitive() && payload_.data != nullptr) {
        --payload_.data->ref_;
    }
}

IData* Value::replaceMeta(IType* type, IData* data) {
    // 内联临时值不可原地改写：绑定槽/对象属性始终是装箱 Value。
    assert(!inlinePrimitive() && "replaceMeta on inline value");
    // 旧 data ref--（与析构同理，不释放），返回给调用方决定是否回收
    IData* old = payload_.data;
    if (old != nullptr) {
        --old->ref_;
    }
    type_ = type;
    payload_.data = data;
    // 新 data ref++（与构造同理）
    if (data != nullptr) {
        ++data->ref_;
    }
    return old;
}

}  // namespace neo::core
