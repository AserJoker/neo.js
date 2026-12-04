// ModuleNamespace.cpp - 模块命名空间 exotic 对象实现
//
// 关联 ADR: 018（对象模型）、044（可达性标记）

#include "core/types/ModuleNamespace.h"

#include "core/IContext.h"
#include "core/IGCEngine.h"
#include "core/types/Symbol.h"
#include "core/types/TypeBehavior.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace neo::core {

Value* ModuleNamespaceType::getProperty(IContext* ctx, Value* self, Value* key) {
    Value* value = ObjectType::getProperty(ctx, self, key);
    if (detail::isErrorValue(value)) return value;
    // 导出槽位尚未初始化（TDZ）：namespace 读取同样抛 ReferenceError。
    if (value != nullptr && value->type()->kind() == TypeKind::Uninitialized) {
        return detail::referenceError(
            ctx, "Cannot access '" + detail::valueToString(key) +
                     "' before initialization");
    }
    return value;
}

Value* ModuleNamespaceType::setWithReceiver(IContext* ctx, Value* /*self*/,
                                            const PropertyKey& /*key*/,
                                            Value* /*value*/,
                                            Value* /*receiver*/) {
    // §10.4.6.6 [[Set]]：模块命名空间不可写，恒返回 false。
    return ctx->createBoolean(false);
}

Value* ModuleNamespaceType::setProperty(IContext* ctx, Value* self, Value* key,
                                        Value* value) {
    PropertyKey pk;
    if (Value* err = toPropertyKey(ctx, key, pk)) return err;
    Value* r = setWithReceiver(ctx, self, pk, value, self);
    if (detail::isErrorValue(r)) return r;
    if (!detail::toBoolean(r)) {
        // sloppy 赋值静默失败（表达式值仍为 RHS），strict 抛 TypeError。
        if (!ctx->hasFlag("strict")) return value;
        std::string name = pk.isSymbol ? detail::valueToString(key) : pk.name;
        return detail::typeError(
            ctx, "Cannot assign to read only property '" + name +
                     "' of module namespace");
    }
    return value;
}

Value* ModuleNamespaceType::hasProperty(IContext* ctx, Value* self, Value* key) {
    auto* d = static_cast<ModuleNamespaceData*>(self->data());
    PropertyKey pk;
    if (Value* err = toPropertyKey(ctx, key, pk)) return err;
    if (pk.isSymbol) {
        Value* tag = ctx->getWellKnownSymbol(WellKnownSymbol::ToStringTag);
        return ctx->createBoolean(tag != nullptr && pk.symbol == tag->data());
    }
    return ctx->createBoolean(d->properties.find(pk.name) != d->properties.end());
}

Value* ModuleNamespaceType::deleteProperty(IContext* ctx, Value* self, Value* key) {
    PropertyKey pk;
    if (Value* err = toPropertyKey(ctx, key, pk)) return err;
    auto* d = static_cast<ModuleNamespaceData*>(self->data());
    if (pk.isSymbol) {
        Value* tag = ctx->getWellKnownSymbol(WellKnownSymbol::ToStringTag);
        if (tag != nullptr && pk.symbol == tag->data()) {
            return ctx->createBoolean(false);
        }
        return ctx->createBoolean(true);
    }
    // 导出键不可删；不存在的键视为已删除（§10.4.6.5）。
    return ctx->createBoolean(d->properties.find(pk.name) == d->properties.end());
}

Value* ModuleNamespaceType::defineAccessor(IContext* ctx, Value* /*self*/, Value* /*key*/,
                                           Value* /*getter*/, Value* /*setter*/,
                                           bool /*enumerable*/, bool /*configurable*/) {
    return ctx->createBoolean(false);
}

Value* ModuleNamespaceType::setPrototype(IContext* ctx, Value* /*self*/, Value* proto) {
    // §10.4.6.2：原型恒为 null；请求设为 null 视为成功，其余失败。
    return ctx->createBoolean(proto != nullptr &&
                              proto->type()->kind() == TypeKind::Null);
}

Value* ModuleNamespaceType::defineProperty(IContext* ctx, Value* self,
                                           Value* key, Value* value,
                                           bool writable, bool enumerable,
                                           bool configurable) {
    // §10.4.6.4 [[DefineOwnProperty]]：只接受与现有描述符完全一致的请求
    // （即无实际变更），其余一律失败。导出由内部 defineExport 建立。
    auto* d = static_cast<ModuleNamespaceData*>(self->data());
    PropertyKey pk;
    if (Value* err = toPropertyKey(ctx, key, pk)) return err;
    const Property* current = nullptr;
    if (pk.isSymbol) {
        Value* tag = ctx->getWellKnownSymbol(WellKnownSymbol::ToStringTag);
        if (tag == nullptr || pk.symbol != tag->data()) {
            return ctx->createBoolean(false);
        }
        auto it = d->symbols.find(pk.symbol);
        if (it == d->symbols.end()) return ctx->createBoolean(false);
        current = &it->second.prop;
    } else {
        auto it = d->properties.find(pk.name);
        if (it == d->properties.end()) return ctx->createBoolean(false);
        current = &it->second;
    }
    const bool same = detail::sameValue(current->value, value) &&
                      current->writable == writable &&
                      current->enumerable == enumerable &&
                      current->configurable == configurable &&
                      !isAccessorDescriptor(*current);
    return ctx->createBoolean(same);
}

Value* ModuleNamespaceType::defineExport(IContext* ctx, Value* self,
                                         std::string_view name, Value* slot) {
    auto* d = static_cast<ModuleNamespaceData*>(self->data());
    // 活绑定：Property::value 直接指向模块作用域中的 Value*（不 clone）。
    // 规范 [[GetOwnProperty]] 报告 writable=true，但 [[Set]] 恒失败。
    auto it = d->properties.find(std::string(name));
    if (it != d->properties.end()) {
        it->second.value = slot;
        it->second.writable = true;
        it->second.enumerable = true;
        it->second.configurable = false;
        it->second.getter = nullptr;
        it->second.setter = nullptr;
        it->second.accessor = false;
        return ctx->createBoolean(true);
    }
    d->properties.emplace(std::string(name),
                          Property{slot, true, true, false, nullptr, nullptr});
    d->order.push_back(std::string(name));
    return ctx->createBoolean(true);
}

void ModuleNamespaceType::markAmbiguous(Value* self, std::string_view name) {
    auto* d = static_cast<ModuleNamespaceData*>(self->data());
    std::string key(name);
    d->properties.erase(key);
    d->order.erase(std::remove(d->order.begin(), d->order.end(), key),
                   d->order.end());
    d->ambiguous.insert(std::move(key));
}

Value* ModuleNamespaceType::defineTag(IContext* ctx, Value* self,
                                      Value* tagValue) {
    Value* tag = ctx->getWellKnownSymbol(WellKnownSymbol::ToStringTag);
    if (tag == nullptr) return ctx->oomValue();
    return ObjectType::defineProperty(ctx, self, tag, tagValue, false, false,
                                      false);
}

Value* ModuleNamespaceType::getOwnProperty(IContext* ctx, Value* self,
                                           const PropertyKey& key, bool& exists,
                                           Property& out) const {
    auto* d = static_cast<ModuleNamespaceData*>(self->data());
    if (key.isSymbol) {
        Value* tag = ctx->getWellKnownSymbol(WellKnownSymbol::ToStringTag);
        if (tag != nullptr && key.symbol == tag->data()) {
            auto it = d->symbols.find(key.symbol);
            if (it != d->symbols.end()) {
                out = it->second.prop;
                out.writable = false;
                out.enumerable = false;
                out.configurable = false;
                exists = true;
                return nullptr;
            }
        }
        exists = false;
        return nullptr;
    }
    auto it = d->properties.find(key.name);
    if (it == d->properties.end()) {
        exists = false;
        return nullptr;
    }
    // §10.4.6.4 [[GetOwnProperty]]：绑定尚未初始化时读取描述符同样抛
    // ReferenceError（hasOwnProperty / keys / propertyIsEnumerable 均经此）。
    if (it->second.value != nullptr &&
        it->second.value->type()->kind() == TypeKind::Uninitialized) {
        return detail::referenceError(
            ctx, "Cannot access '" + key.name + "' before initialization");
    }
    out = it->second;
    out.writable = true;
    out.enumerable = true;
    out.configurable = false;
    exists = true;
    return nullptr;
}

Value* ModuleNamespaceType::ownKeys(
    IContext* ctx, Value* self, std::vector<Value*>& out,
    std::vector<std::unique_ptr<PinGuard>>* pins) const {
    auto* d = static_cast<ModuleNamespaceData*>(self->data());
    // §10.4.6.11：字符串导出按码元升序，后接 @@toStringTag。
    std::vector<std::string> names = d->order;
    std::sort(names.begin(), names.end());
    for (const std::string& name : names) {
        Value* k = ctx->createString(name);
        if (k == ctx->oomValue()) return k;
        out.push_back(k);
        if (pins != nullptr) pins->push_back(std::make_unique<PinGuard>(k));
    }
    Value* tag = ctx->getWellKnownSymbol(WellKnownSymbol::ToStringTag);
    if (tag != nullptr) {
        auto it = d->symbols.find(tag->data());
        if (it != d->symbols.end()) {
            Value* k = it->second.key;
            out.push_back(k);
            if (pins != nullptr) pins->push_back(std::make_unique<PinGuard>(k));
        }
    }
    return nullptr;
}

Value* ModuleNamespaceType::isExtensible(IContext* ctx, Value* /*self*/) {
    return ctx->createBoolean(false);
}

Value* ModuleNamespaceType::preventExtensions(IContext* ctx, Value* /*self*/) {
    return ctx->createBoolean(true);
}

Value* findExportSlot(Value* exports, std::string_view name) {
    if (exports == nullptr ||
        exports->type()->kind() != TypeKind::ModuleNamespace) {
        return nullptr;
    }
    auto* d = static_cast<ModuleNamespaceData*>(exports->data());
    auto it = d->properties.find(std::string(name));
    if (it == d->properties.end()) return nullptr;
    return it->second.value;
}

}  // namespace neo::core
