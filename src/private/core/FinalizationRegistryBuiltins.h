// FinalizationRegistryBuiltins.h - FinalizationRegistry（ES2024 §26.2）
//
// 关联 ADR: 020（标准库组织）

#ifndef NEO_CORE_PRIVATE_FINALIZATIONREGISTRY_BUILTINS_H
#define NEO_CORE_PRIVATE_FINALIZATIONREGISTRY_BUILTINS_H

namespace neo::core {

class IContext;

// 注册 FinalizationRegistry 构造函数与 prototype.register/unregister。
// 依赖 Object.prototype / Function.prototype 已就绪。
bool registerFinalizationRegistryBuiltins(IContext* ctx);

}  // namespace neo::core

#endif  // NEO_CORE_PRIVATE_FINALIZATIONREGISTRY_BUILTINS_H
