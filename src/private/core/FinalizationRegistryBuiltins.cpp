// FinalizationRegistryBuiltins.cpp - FinalizationRegistry 注册实现（ES2024 §26.2）
//
// FinalizationRegistry(cleanupCallback)：
//   - 仅 new 调用；cleanupCallback 须可调用。
//   - 实例为普通对象 + [[CleanupCallback]] / [[Cells]] 内部槽。
// prototype.register(target, heldValue[, unregisterToken])：
//   - target 须可被弱持有；target 与 heldValue 不得 SameValue；
//   - unregisterToken 非 undefined 时须可被弱持有。
//   - 追加 cell，返回 undefined。
// prototype.unregister(unregisterToken)：
//   - token 须可被弱持有；移除 token 匹配的 cell，返回是否移除。
//
// 当前以强引用保存 cell，未接入弱引用 GC 与清理回调调度，仅实现可观察语义。
//
// 关联 ADR: 020（标准库组织）、016（Type 体系）

#include "core/FinalizationRegistryBuiltins.h"

#include "core/IContext.h"
#include "core/IGCEngine.h"
#include "core/IType.h"
#include "core/Value.h"
#include "core/types/FinalizationRegistry.h"
#include "core/types/Function.h"
#include "core/types/Proxy.h"
#include "core/types/TypeBehavior.h"

#include <string>

namespace neo::core {

FinalizationRegistryData* asFinalizationRegistry(Value* v) {
    if (v == nullptr || v->type()->kind() != TypeKind::FinalizationRegistry) {
        return nullptr;
    }
    return static_cast<FinalizationRegistryData*>(v->data());
}

void FinalizationRegistryData::enumerateChildren(IGCVisitor* visitor) {
    ObjectData::enumerateChildren(visitor);
    if (cleanupCallback != nullptr) visitor->visit(cleanupCallback);
    for (const FinalizationRegistryCell& cell : cells) {
        if (cell.target != nullptr) visitor->visit(cell.target);
        if (cell.heldValue != nullptr) visitor->visit(cell.heldValue);
        if (cell.unregisterToken != nullptr) visitor->visit(cell.unregisterToken);
    }
}

IData* FinalizationRegistryData::clone(neo::infra::IAllocator* /*alloc*/) const {
    auto* self = const_cast<FinalizationRegistryData*>(this);
    self->refInc();
    return self;
}

namespace {

// CanBeHeldWeakly（ES2024 §7.2.11）：对象或未注册 symbol。
bool canBeHeldWeakly(IContext* ctx, Value* v) {
    const TypeKind k = v->type()->kind();
    if (detail::isObjectKind(k)) return true;
    if (k != TypeKind::Symbol) return false;
    Value* key = ctx->symbolKeyFor(v);
    return !detail::isErrorValue(key) &&
           key->type()->kind() == TypeKind::Undefined;
}

Value* finalizationRegistryCtor(IContext* ctx, Value* /*self*/, size_t /*argc*/,
                                Value* /*argv*/[]) {
    return detail::typeError(
        ctx, "Constructor FinalizationRegistry requires 'new'");
}

Value* finalizationRegistryConstruct(IContext* ctx, Value* /*self*/, size_t argc,
                                     Value* argv[]) {
    Value* cleanupCallback = argc > 0 ? argv[0] : ctx->createUndefined();
    if (!detail::isCallable(cleanupCallback)) {
        return detail::typeError(ctx, "cleanupCallback must be callable");
    }
    // GetPrototypeFromConstructor(newTarget, %FinalizationRegistry.prototype%)。
    Value* newTarget = ctx->newTarget();
    Value* proto = ctx->getProperty(newTarget, "prototype");
    if (detail::isErrorValue(proto)) return proto;
    if (!detail::isObjectKind(proto->type()->kind())) {
        // 单 realm：仅已撤销 Proxy 会使 GetFunctionRealm 失败。
        Value* cur = newTarget;
        while (cur != nullptr && cur->type()->kind() == TypeKind::Function) {
            auto* d = static_cast<FunctionData*>(cur->data());
            if (d->boundTarget == nullptr) break;
            cur = d->boundTarget;
        }
        if (cur != nullptr && cur->type()->kind() == TypeKind::Proxy &&
            proxyHandler(cur) == nullptr) {
            return detail::typeError(
                ctx, "Cannot get function realm from revoked Proxy");
        }
        Value* defaultProto = ctx->getProperty(
            ctx->getProperty(ctx->globalObject(), "FinalizationRegistry"),
            "prototype");
        if (detail::isErrorValue(defaultProto)) return defaultProto;
        proto = defaultProto;
    }
    Value* registry = ctx->createFinalizationRegistry(cleanupCallback);
    if (detail::isErrorValue(registry)) return registry;
    Value* r = ctx->setPrototype(registry, proto);
    if (detail::isErrorValue(r)) return r;
    return registry;
}

Value* finalizationRegistryRegister(IContext* ctx, Value* self, size_t argc,
                                    Value* argv[]) {
    FinalizationRegistryData* d = asFinalizationRegistry(self);
    if (d == nullptr) {
        return detail::typeError(
            ctx,
            "FinalizationRegistry.prototype.register called on incompatible "
            "receiver");
    }
    Value* target = argc > 0 ? argv[0] : ctx->createUndefined();
    Value* heldValue = argc > 1 ? argv[1] : ctx->createUndefined();
    Value* unregisterToken = argc > 2 ? argv[2] : ctx->createUndefined();
    if (!canBeHeldWeakly(ctx, target)) {
        return detail::typeError(ctx, "Invalid value used as weak target");
    }
    if (detail::sameValue(target, heldValue)) {
        return detail::typeError(ctx,
                                 "target and heldValue must not be the same");
    }
    if (unregisterToken->type()->kind() != TypeKind::Undefined &&
        !canBeHeldWeakly(ctx, unregisterToken)) {
        return detail::typeError(ctx,
                                 "Invalid unregister token");
    }
    FinalizationRegistryCell cell;
    cell.target = target;
    cell.heldValue = heldValue;
    cell.unregisterToken =
        unregisterToken->type()->kind() == TypeKind::Undefined
            ? nullptr
            : unregisterToken;
    d->cells.push_back(cell);
    return ctx->createUndefined();
}

Value* finalizationRegistryUnregister(IContext* ctx, Value* self, size_t argc,
                                      Value* argv[]) {
    FinalizationRegistryData* d = asFinalizationRegistry(self);
    if (d == nullptr) {
        return detail::typeError(
            ctx,
            "FinalizationRegistry.prototype.unregister called on incompatible "
            "receiver");
    }
    Value* token = argc > 0 ? argv[0] : ctx->createUndefined();
    if (!canBeHeldWeakly(ctx, token)) {
        return detail::typeError(ctx, "Invalid unregister token");
    }
    bool removed = false;
    for (size_t i = 0; i < d->cells.size();) {
        Value* cellToken = d->cells[i].unregisterToken;
        if (cellToken != nullptr && detail::sameValue(cellToken, token)) {
            d->cells.erase(d->cells.begin() + static_cast<std::ptrdiff_t>(i));
            removed = true;
        } else {
            ++i;
        }
    }
    return ctx->createBoolean(removed);
}

bool defineMethod(IContext* ctx, Value* target, const char* name, NativeFn fn,
                  size_t length) {
    FunctionCreateOptions opts;
    opts.constructible = false;
    opts.hasPrototypeProperty = false;
    Value* f = ctx->createNativeFunction(fn, 0, {}, opts);
    if (f == ctx->oomValue()) return false;
    ctx->setFunctionName(f, name);
    if (ctx->defineProperty(f, "length",
                            ctx->createNumber(static_cast<double>(length)), false,
                            false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    return ctx->defineProperty(target, name, f, true, false, true)
               ->type()->kind() != TypeKind::Exception;
}

}  // namespace

bool registerFinalizationRegistryBuiltins(IContext* ctx) {
    Value* proto = ctx->createObject();
    if (proto == ctx->oomValue()) return false;

    Value* ctor = ctx->createNativeFunction(finalizationRegistryCtor, 0);
    if (ctor == ctx->oomValue()) return false;
    ctx->setFunctionName(ctor, "FinalizationRegistry");
    ctx->setFunctionConstructor(ctor, finalizationRegistryConstruct);
    if (ctx->defineProperty(ctor, "length", ctx->createNumber(1.0), false, false,
                            true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    if (ctx->defineProperty(ctor, "prototype", proto, false, false, false)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    if (ctx->defineProperty(proto, "constructor", ctor, true, false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    if (!defineMethod(ctx, proto, "register", finalizationRegistryRegister, 2)) {
        return false;
    }
    if (!defineMethod(ctx, proto, "unregister", finalizationRegistryUnregister,
                      1)) {
        return false;
    }
    if (ctx->defineProperty(proto,
                            ctx->getWellKnownSymbol(WellKnownSymbol::ToStringTag),
                            ctx->createString("FinalizationRegistry"), false,
                            false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }

    ctx->setFinalizationRegistryPrototype(proto);
    return ctx->defineGlobal("FinalizationRegistry", ctor, true, false, true);
}

}  // namespace neo::core
