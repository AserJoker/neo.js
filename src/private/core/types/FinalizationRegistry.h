// types/FinalizationRegistry.h - FinalizationRegistry 对象（ES2024 §26.2）
//
// 普通对象 + [[CleanupCallback]] 与 [[Cells]] 内部槽。属性/原型语义复用
// ObjectData。当前以强引用保存 cell（未接入弱引用 GC 与清理回调调度），
// 仅实现可观察的 register/unregister 语义。
//
// 关联 ADR: 015（data 持子 value）、018（对象模型）

#ifndef NEO_CORE_PRIVATE_TYPES_FINALIZATIONREGISTRY_H
#define NEO_CORE_PRIVATE_TYPES_FINALIZATIONREGISTRY_H

#include "core/IData.h"
#include "core/IType.h"
#include "core/types/Object.h"
#include "infra/IAllocator.h"

#include <vector>

namespace neo::core {

class Value;

class FinalizationRegistryType : public ObjectType {
public:
    FinalizationRegistryType() : ObjectType(TypeKind::FinalizationRegistry) {}
    const char* name() const override { return "finalizationregistry"; }
};

// [[Cells]] 的一项。unregisterToken 为 nullptr 表示 undefined。
struct FinalizationRegistryCell {
    Value* target = nullptr;
    Value* heldValue = nullptr;
    Value* unregisterToken = nullptr;
};

class FinalizationRegistryData : public ObjectData {
public:
    Value* cleanupCallback = nullptr;  // [[CleanupCallback]]
    std::vector<FinalizationRegistryCell> cells;  // [[Cells]]

    void enumerateChildren(IGCVisitor* visitor) override;
    IData* clone(neo::infra::IAllocator* alloc) const override;
};

FinalizationRegistryData* asFinalizationRegistry(Value* v);

}  // namespace neo::core

#endif  // NEO_CORE_PRIVATE_TYPES_FINALIZATIONREGISTRY_H
