// types/ModuleNamespace.h - 模块命名空间 exotic 对象（ES2024 §10.4.6）
//
// 模块导出对象不是普通 Object：
//   - 原型为 null；
//   - 导出属性是**活绑定**：Property::value 直接持有模块作用域里的 Value*，
//     **不 clone**。模块作用域的 store 会原地替换该 Value 的 meta+data，
//     因此导入方读取导出属性时总能看到最新值；
//   - 导出属性不可写、不可配置（enumerable 为 true），外部不能赋值/删除/改访问器；
//   - 原型不可改。
//
// 内存安全：导出 Value 是模块顶层绑定，由模块 root scope 跟踪（从 global 树可达）；
// Property 只是"虚"的对象-字段关系，不额外持有生命周期，也不需要 clone。
//
// 对象布局复用 ObjectData（属性容器/GC 遍历），只替换类型与属性语义。
//
// 关联 ADR: 018（对象模型）、044（可达性标记）、059（模块绑定与槽位共享 import）

#ifndef NEO_CORE_PRIVATE_TYPES_MODULE_NAMESPACE_H
#define NEO_CORE_PRIVATE_TYPES_MODULE_NAMESPACE_H

#include "core/types/Object.h"

#include <string_view>
#include <unordered_set>

namespace neo::core {

// 模块命名空间专用布局。所有导出（含 re-export）都统一为 Property::value
// 指向导出方的绑定槽位，link 期建立，不再有读取时二次解析的间接导出。
class ModuleNamespaceData : public ObjectData {
public:
    // export * 冲突的导出名：ResolveExport 返回 ambiguous，读取/导入时抛
    // SyntaxError（§16.2.1.6.3）。
    std::unordered_set<std::string> ambiguous;
};

class ModuleNamespaceType : public ObjectType {
public:
    ModuleNamespaceType() : ObjectType(TypeKind::ModuleNamespace) {}
    const char* name() const override { return "module namespace"; }

    // 读取：导出槽位尚未初始化（TDZ）时返回 ReferenceError。
    Value* getProperty(IContext* ctx, Value* self, Value* key) override;

    // §10.4.6 内部方法：导出只读、不可删、不可扩展、键序排序。
    Value* setProperty(IContext* ctx, Value* self, Value* key, Value* value) override;
    // §10.4.6.7 [[HasProperty]]：只看导出名，不读取绑定值（未初始化也返回 true）。
    Value* hasProperty(IContext* ctx, Value* self, Value* key) override;
    Value* setWithReceiver(IContext* ctx, Value* self, const PropertyKey& key,
                           Value* value, Value* receiver) override;
    Value* deleteProperty(IContext* ctx, Value* self, Value* key) override;
    Value* getOwnProperty(IContext* ctx, Value* self, const PropertyKey& key,
                          bool& exists, Property& out) const override;
    Value* ownKeys(IContext* ctx, Value* self, std::vector<Value*>& out,
                   std::vector<std::unique_ptr<PinGuard>>* pins) const override;
    Value* isExtensible(IContext* ctx, Value* self) override;
    Value* preventExtensions(IContext* ctx, Value* self) override;
    Value* defineAccessor(IContext* ctx, Value* self, Value* key, Value* getter,
                          Value* setter, bool enumerable, bool configurable) override;
    Value* setPrototype(IContext* ctx, Value* self, Value* proto) override;

    // 公开 [[DefineOwnProperty]] 一律失败（导出由内部 defineExport 建立）。
    Value* defineProperty(IContext* ctx, Value* self, Value* key, Value* value,
                          bool writable, bool enumerable,
                          bool configurable) override;

    // 内部导出入口：直接存 Value*（不 clone），writable=true /
    // enumerable=true / configurable=false。已存在的同名导出更新指针（活绑定）。
    Value* defineExport(IContext* ctx, Value* self, std::string_view name,
                        Value* slot);
    // 内部 @@toStringTag 定义（writable/enumerable/configurable 均为 false）。
    Value* defineTag(IContext* ctx, Value* self, Value* tagValue);
    // export * 冲突：撤销该导出名并标记为 ambiguous。
    void markAmbiguous(Value* self, std::string_view name);
};

// 取导出名对应的绑定槽位（Property::value），不读取槽位当前值。
// 不存在返回 nullptr。供 link 期 import/re-export 直接别名。
Value* findExportSlot(Value* exports, std::string_view name);

}  // namespace neo::core

#endif  // NEO_CORE_PRIVATE_TYPES_MODULE_NAMESPACE_H
