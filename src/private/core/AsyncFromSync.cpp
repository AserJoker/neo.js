// AsyncFromSync.cpp - %AsyncFromSyncIteratorPrototype%（ES2024 §27.1.4）
//
// GetIterator(obj, async) 在缺少 @@asyncIterator 时回退同步 @@iterator，并用本
// 包装器把同步迭代器适配成异步迭代器：
//   - next/return/throw 返回 Promise；
//   - AsyncFromSyncIteratorContinuation 对结果 value 做 PromiseResolve 再 Await；
//   - next/throw 在 value 拒绝且 done=false 时 IteratorClose 同步迭代器。
//
// 三个方法都是 native async 阶段机（ADR-045），状态经 captureValue 绑定到
// 各自函数的闭包作用域，跨 Await 的临时值经 storeNativeLocal 写入 execScope。
//
// 关联 ADR: 043（Promise）、045（协程抽象）、046（Interrupt）

#include "core/IContext.h"
#include "core/Scope.h"
#include "core/Value.h"
#include "core/AsyncNative.h"
#include "core/types/Boolean.h"
#include "core/types/Coroutine.h"
#include "core/types/Exception.h"
#include "core/types/Interrupt.h"
#include "core/types/TypeBehavior.h"

namespace neo::core::detail {

namespace {

Value* undefinedOf(IContext* ctx) { return ctx->createUndefined(); }

// 取当前 native 函数闭包作用域里的捕获值（与 AsyncNative 同模式）。
Value* captured(IContext* ctx, const char* name) {
    Scope* cur = ctx->current();
    Scope* closure = cur != nullptr ? cur->parent() : nullptr;
    return closure != nullptr ? closure->lookup(name) : nullptr;
}

bool localBool(IContext* ctx, const char* name) {
    Value* v = loadNativeLocal(ctx, name);
    return v != nullptr && ctx->toBoolean(v);
}

// CreateIterResultObject（§7.4.1）。
Value* createIterResult(IContext* ctx, Value* value, bool done) {
    Value* result = ctx->createObject();
    if (result == ctx->oomValue()) return result;
    Value* r = ctx->defineProperty(result, "value", value, true, true, true);
    if (isErrorValue(r)) return r;
    r = ctx->defineProperty(result, "done", ctx->createBoolean(done), true, true,
                            true);
    return isErrorValue(r) ? r : result;
}

Value* awaitStage(IContext* ctx, uint64_t stage, Value* value) {
    return ctx->createInterrupt(InterruptKind::Await, stage, value);
}

// 读取结果对象的 done/value，存入本地状态；成功返回 nullptr。
Value* readResult(IContext* ctx, Value* result, bool closeOnRejection) {
    if (!isObjectKind(result->type()->kind())) {
        return typeError(ctx, "iterator result is not an object");
    }
    Value* doneErr = nullptr;
    const bool done = iteratorComplete(ctx, result, doneErr);
    if (doneErr != nullptr) return doneErr;
    Value* value = iteratorValue(ctx, result);
    if (isErrorValue(value)) return value;
    storeNativeLocal(ctx, "__done", ctx->createBoolean(done));
    storeNativeLocal(ctx, "__close",
                     ctx->createBoolean(closeOnRejection && !done));
    return awaitStage(ctx, 1, value);
}

// continuation 恢复：value 已 Await。拒绝时按需关闭同步迭代器，再透传原因。
Value* continuation(IContext* ctx, CoroutineData* co) {
    Value* sent = co->sentValue;
    const bool done = localBool(ctx, "__done");
    if (isErrorValue(sent)) {
        if (localBool(ctx, "__close")) {
            Value* iterator = captured(ctx, "__iterator");
            if (iterator != nullptr) {
                // 原始 throw completion 优先于 close 自身的错误（§7.4.6）。
                (void)iteratorClose(ctx, iterator, nullptr);
            }
        }
        return sent;
    }
    return createIterResult(ctx, sent, done);
}

Value* asyncFromSyncNext(IContext* ctx, Value*, size_t argc, Value* argv[]) {
    CoroutineData* co = asCoroutine(ctx->getCurrentCoroutine());
    if (co == nullptr) return typeError(ctx, "missing coroutine");
    if (co->resumePoint != 0) return continuation(ctx, co);

    Value* iterator = captured(ctx, "__iterator");
    Value* nextFn = captured(ctx, "__next");
    if (iterator == nullptr || nextFn == nullptr) {
        return typeError(ctx, "invalid AsyncFromSyncIterator");
    }
    Value* result = argc > 0 ? ctx->call(nextFn, iterator, 1, argv)
                             : ctx->call(nextFn, iterator, 0, nullptr);
    if (isErrorValue(result)) return result;
    return readResult(ctx, result, /*closeOnRejection=*/true);
}

Value* asyncFromSyncReturn(IContext* ctx, Value*, size_t argc, Value* argv[]) {
    CoroutineData* co = asCoroutine(ctx->getCurrentCoroutine());
    if (co == nullptr) return typeError(ctx, "missing coroutine");
    if (co->resumePoint != 0) return continuation(ctx, co);

    Value* iterator = captured(ctx, "__iterator");
    if (iterator == nullptr) {
        return typeError(ctx, "invalid AsyncFromSyncIterator");
    }
    Value* value = argc > 0 ? argv[0] : undefinedOf(ctx);
    Value* returnFn = ctx->getProperty(iterator, "return");
    if (isErrorValue(returnFn)) return returnFn;
    if (returnFn->type()->kind() == TypeKind::Undefined ||
        returnFn->type()->kind() == TypeKind::Null) {
        return createIterResult(ctx, value, true);
    }
    if (!isCallable(returnFn)) {
        return typeError(ctx, "iterator return is not a function");
    }
    Value* result = argc > 0 ? ctx->call(returnFn, iterator, 1, argv)
                             : ctx->call(returnFn, iterator, 0, nullptr);
    if (isErrorValue(result)) return result;
    return readResult(ctx, result, /*closeOnRejection=*/false);
}

Value* asyncFromSyncThrow(IContext* ctx, Value*, size_t argc, Value* argv[]) {
    CoroutineData* co = asCoroutine(ctx->getCurrentCoroutine());
    if (co == nullptr) return typeError(ctx, "missing coroutine");
    if (co->resumePoint != 0) return continuation(ctx, co);

    Value* iterator = captured(ctx, "__iterator");
    if (iterator == nullptr) {
        return typeError(ctx, "invalid AsyncFromSyncIterator");
    }
    Value* throwFn = ctx->getProperty(iterator, "throw");
    if (isErrorValue(throwFn)) return throwFn;
    if (throwFn->type()->kind() == TypeKind::Undefined ||
        throwFn->type()->kind() == TypeKind::Null) {
        // 无 throw：先 IteratorClose(record, normal)，其错误优先；再拒绝 TypeError。
        Value* closeErr = iteratorClose(ctx, iterator, nullptr);
        // iteratorClose 正常完成时返回 nullptr（无 completion）。
        if (closeErr != nullptr && isErrorValue(closeErr)) return closeErr;
        return typeError(ctx, "The iterator does not provide a 'throw' method");
    }
    if (!isCallable(throwFn)) {
        return typeError(ctx, "iterator throw is not a function");
    }
    Value* value = argc > 0 ? argv[0] : undefinedOf(ctx);
    Value* result = ctx->call(throwFn, iterator, 1, &value);
    if (isErrorValue(result)) return result;
    return readResult(ctx, result, /*closeOnRejection=*/true);
}

Value* makeMethod(IContext* ctx, NativeFn fn, const char* name, Value* iterator,
                  Value* nextFn) {
    FunctionCreateOptions opts;
    opts.constructible = false;
    opts.hasPrototypeProperty = false;
    opts.asyncNative = true;
    Value* method = ctx->createNativeFunction(fn, 0, {}, opts);
    if (method == ctx->oomValue()) return method;
    ctx->setFunctionName(method, name);
    Value* length = ctx->createNumber(1);
    if (isErrorValue(ctx->defineProperty(method, "length", length, false, false,
                                         true))) {
        return ctx->oomValue();
    }
    if (isErrorValue(ctx->captureValue(method, "__iterator", iterator))) {
        return ctx->oomValue();
    }
    if (nextFn != nullptr &&
        isErrorValue(ctx->captureValue(method, "__next", nextFn))) {
        return ctx->oomValue();
    }
    return method;
}

}  // namespace

Value* createAsyncFromSyncIterator(IContext* ctx, Value* syncIterator) {
    Value* nextFn = ctx->getProperty(syncIterator, "next");
    if (isErrorValue(nextFn)) return nextFn;
    if (!isCallable(nextFn)) {
        return typeError(ctx, "iterator next is not a function");
    }

    Value* wrapper = ctx->createObject();
    if (wrapper == ctx->oomValue()) return wrapper;

    struct Entry {
        NativeFn fn;
        const char* name;
        bool needsNext;
    };
    const Entry entries[] = {
        {asyncFromSyncNext, "next", true},
        {asyncFromSyncReturn, "return", false},
        {asyncFromSyncThrow, "throw", false},
    };
    for (const Entry& entry : entries) {
        Value* method =
            makeMethod(ctx, entry.fn, entry.name, syncIterator,
                       entry.needsNext ? nextFn : nullptr);
        if (method == ctx->oomValue()) return method;
        Value* r = ctx->defineProperty(wrapper, entry.name, method, true, false,
                                       true);
        if (isErrorValue(r)) return r;
    }
    return wrapper;
}

}  // namespace neo::core::detail
