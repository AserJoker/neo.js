// AsyncGeneratorBuiltins.cpp - 异步生成器协议与驱动（ES2024 §27.6 / ADR-045）
//
// 协议要点：
//   - 每个 next/return/throw 创建一个新 Promise（capability）并入队；
//   - 请求串行处理：同一时刻只有一个请求在 Executing/Awaiting*；
//   - yield 的值先 Await（Promise.resolve(v).then）再 resolve {value,done:false}；
//   - Await 拒绝时以 Exception 注入生成器（yield 表达式处），由函数体决定 catch/finally；
//   - 正常完成/return 的值 await 后 resolve {value,done:true}；
//   - 未启动时 return 直接完成、throw 直接 reject，不运行函数体；
//   - 已完成时 next resolve {undefined,true}、return resolve {value,true}、throw reject。
//
// 驱动是同步 resume + 微任务 await 的组合：resumeCoroutine 是同步原语，
// await 通过 Promise.then 回调在后续微任务里继续。
//
// 关联 ADR: 043（Promise）、045（协程抽象）、046（Interrupt）

#include "core/AsyncGeneratorBuiltins.h"

#include "core/IContext.h"
#include "core/IType.h"
#include "core/PromiseCapability.h"
#include "core/Scope.h"
#include "core/Value.h"
#include "core/types/AsyncGenerator.h"
#include "core/types/Exception.h"
#include "core/types/Interrupt.h"
#include "core/types/Number.h"
#include "core/types/String.h"
#include "core/types/TypeBehavior.h"

namespace neo::core {

namespace {

// —— 小工具 ——

Value* undefinedOf(IContext* ctx) { return ctx->createUndefined(); }

// 迭代器结果对象 { value, done }（ES2024 §7.4.1 CreateIterResultObject）。
Value* createIterResult(IContext* ctx, Value* value, bool done) {
    Value* result = ctx->createObject();
    if (result == ctx->oomValue()) return result;
    Value* r = ctx->defineProperty(result, "value", value, true, true, true);
    if (detail::isErrorValue(r)) return r;
    r = ctx->defineProperty(result, "done", ctx->createBoolean(done), true, true, true);
    return detail::isErrorValue(r) ? r : result;
}

// 取当前 native 函数闭包作用域里的捕获值（与 PromiseBuiltins 同模式）。
Value* captured(IContext* ctx, const char* name) {
    Scope* cur = ctx->current();
    Scope* closure = cur != nullptr ? cur->parent() : nullptr;
    return closure != nullptr ? closure->lookup(name) : nullptr;
}

// 异常值 → 拒绝原因（Exception 携带的 Error 对象；其他值原样）。
Value* reasonOf(Value* v) {
    if (v != nullptr && v->type()->kind() == TypeKind::Exception) {
        return static_cast<ExceptionData*>(v->data())->child;
    }
    return v;
}

// throw 注入：内部已是 Exception 通道值则原样，否则包装成可捕获异常。
Value* asException(IContext* ctx, Value* e) {
    if (e->type()->kind() == TypeKind::Exception) return e;
    return ctx->createException(e);
}

// —— 前向声明 ——
void asyncGeneratorResumeNext(IContext* ctx, Value* gen);
void resumeBody(IContext* ctx, Value* gen, Value* sent);
void awaitValue(IContext* ctx, Value* gen, Value* value, int kind,
                Value* delegateIterator = nullptr);
void settleReject(IContext* ctx, AsyncGeneratorData* ag, Value* reason);

// yield* 委托值 await 失败：先关闭内层迭代器（原始 throw completion 优先）。
void closeDelegate(IContext* ctx, Value* delegateIterator) {
    if (delegateIterator != nullptr) {
        (void)detail::iteratorClose(ctx, delegateIterator, nullptr);
    }
}

// await 建立阶段的 abrupt completion。
// kind=2（suspendedYield 的 return）：以 throw 注入函数体（yield 处），
// 由函数体决定捕获或透传；其余 kind 直接拒绝当前请求。
void awaitAbrupt(IContext* ctx, Value* gen, AsyncGeneratorData* ag, Value* err,
                 int kind, Value* delegateIterator = nullptr) {
    if (kind == 2) {
        // script 生成器体由 VM 恢复：throw 必须以 Interrupt(Throw) 注入，
        // 裸 Exception 会被当作 yield 表达式的结果值。
        Value* intr = ctx->createInterrupt(InterruptKind::Throw, ag->resumePoint,
                                           asException(ctx, reasonOf(err)));
        resumeBody(ctx, gen, intr);
        return;
    }
    if (kind == 0) closeDelegate(ctx, delegateIterator);
    ag->asyncState = AsyncGeneratorState::Completed;
    settleReject(ctx, ag, reasonOf(err));
    asyncGeneratorResumeNext(ctx, gen);
}

// —— 请求 settle ——

void settleResolve(IContext* ctx, AsyncGeneratorData* ag, Value* value, bool done) {
    Value* resolve = ag->currentResolve;
    Value* reject = ag->currentReject;
    ag->currentResolve = nullptr;
    ag->currentReject = nullptr;
    if (resolve == nullptr) return;
    Value* result = createIterResult(ctx, value, done);
    if (detail::isErrorValue(result)) {
        // 结果对象创建失败：改为拒绝
        if (reject != nullptr) ctx->call(reject, undefinedOf(ctx), 1, &result);
        return;
    }
    ctx->call(resolve, undefinedOf(ctx), 1, &result);
}

void settleReject(IContext* ctx, AsyncGeneratorData* ag, Value* reason) {
    Value* reject = ag->currentReject;
    ag->currentResolve = nullptr;
    ag->currentReject = nullptr;
    if (reject == nullptr) return;
    ctx->call(reject, undefinedOf(ctx), 1, &reason);
}

// —— await 回调 ——

// kind: 0 = yield 值（resolve {value,false}），1 = 完成/return 值（resolve {value,true}）
Value* awaitFulfilled(IContext* ctx, Value*, size_t argc, Value* argv[]) {
    Value* gen = captured(ctx, "__gen");
    Value* kindV = captured(ctx, "__kind");
    AsyncGeneratorData* ag = asAsyncGenerator(gen);
    if (ag == nullptr || kindV == nullptr) return undefinedOf(ctx);
    int kind = static_cast<int>(static_cast<NumberData*>(kindV->data())->value);
    Value* v = argc > 0 ? argv[0] : undefinedOf(ctx);

    if (kind == 0) {
        ag->asyncState = AsyncGeneratorState::SuspendedYield;
        settleResolve(ctx, ag, v, false);
    } else if (kind == 2) {
        // suspendedYield 的 return：值已 await，以 return completion 恢复函数体，
        // finally 正常参与（§27.6.3.5 步骤 7.c）。
        Value* intr =
            ctx->createInterrupt(InterruptKind::Return, ag->resumePoint, v);
        resumeBody(ctx, gen, intr);
        return undefinedOf(ctx);
    } else {
        ag->asyncState = AsyncGeneratorState::Completed;
        settleResolve(ctx, ag, v, true);
    }
    asyncGeneratorResumeNext(ctx, gen);
    return undefinedOf(ctx);
}

Value* awaitRejected(IContext* ctx, Value*, size_t argc, Value* argv[]) {
    Value* gen = captured(ctx, "__gen");
    Value* kindV = captured(ctx, "__kind");
    AsyncGeneratorData* ag = asAsyncGenerator(gen);
    if (ag == nullptr || kindV == nullptr) return undefinedOf(ctx);
    int kind = static_cast<int>(static_cast<NumberData*>(kindV->data())->value);
    Value* reason = argc > 0 ? argv[0] : undefinedOf(ctx);
    Value* delegate = captured(ctx, "__delegate");

    if (kind == 0) {
        // yield 值 await 失败：先关闭 yield* 的内层迭代器，再以 throw completion
        // 注入 yield* 表达式（skipDelegate 避免再次转发给已关闭的内层迭代器）。
        if (delegate != nullptr) {
            closeDelegate(ctx, delegate);
            Value* intr = ctx->createInterrupt(
                InterruptKind::Throw, ag->resumePoint,
                asException(ctx, reason));
            if (detail::isInterruptValue(intr)) {
                asInterrupt(intr)->skipDelegate = true;
            }
            resumeBody(ctx, gen, intr);
        } else {
            Value* exc = asException(ctx, reason);
            resumeBody(ctx, gen, exc);
        }
    } else if (kind == 2) {
        // suspendedYield 的 return 值 await 失败：以 throw completion 恢复函数体。
        Value* intr = ctx->createInterrupt(InterruptKind::Throw, ag->resumePoint,
                                           asException(ctx, reason));
        resumeBody(ctx, gen, intr);
    } else {
        ag->asyncState = AsyncGeneratorState::Completed;
        settleReject(ctx, ag, reason);
        asyncGeneratorResumeNext(ctx, gen);
    }
    return undefinedOf(ctx);
}

// —— Await(value)：Promise.resolve(value).then(onFulfilled, onRejected) ——

void awaitValue(IContext* ctx, Value* gen, Value* value, int kind,
                Value* delegateIterator) {
    AsyncGeneratorData* ag = asAsyncGenerator(gen);
    Value* ctor = ctx->promiseCtor();
    if (ag == nullptr || ctor == nullptr) {
        // 内建未就绪（不应发生）：退化为立即 settle
        if (ag != nullptr) {
            if (kind == 0) {
                ag->asyncState = AsyncGeneratorState::SuspendedYield;
                settleResolve(ctx, ag, value, false);
            } else {
                ag->asyncState = AsyncGeneratorState::Completed;
                settleResolve(ctx, ag, value, true);
            }
            asyncGeneratorResumeNext(ctx, gen);
        }
        return;
    }

    Value* resolveFn = ctx->getProperty(ctor, "resolve");
    if (detail::isErrorValue(resolveFn)) {
        awaitAbrupt(ctx, gen, ag, resolveFn, kind, delegateIterator);
        return;
    }
    Value* promise = ctx->call(resolveFn, ctor, 1, &value);
    if (detail::isErrorValue(promise)) {
        awaitAbrupt(ctx, gen, ag, promise, kind, delegateIterator);
        return;
    }

    Value* thenFn = ctx->getProperty(promise, "then");
    if (detail::isErrorValue(thenFn)) {
        awaitAbrupt(ctx, gen, ag, thenFn, kind, delegateIterator);
        return;
    }

    Value* onFulfilled = ctx->createNativeFunction(awaitFulfilled, 1);
    Value* onRejected = ctx->createNativeFunction(awaitRejected, 1);
    if (onFulfilled == ctx->oomValue() || onRejected == ctx->oomValue()) {
        awaitAbrupt(ctx, gen, ag, ctx->oomValue(), kind, delegateIterator);
        return;
    }
    // 捕获生成器与 kind：job 在后续微任务执行，必须让 GC 保活生成器。
    ctx->captureValue(onFulfilled, "__gen", gen);
    ctx->captureValue(onFulfilled, "__kind",
                      ctx->createNumber(static_cast<double>(kind)));
    ctx->captureValue(onRejected, "__gen", gen);
    ctx->captureValue(onRejected, "__kind",
                      ctx->createNumber(static_cast<double>(kind)));
    if (delegateIterator != nullptr) {
        ctx->captureValue(onRejected, "__delegate", delegateIterator);
    }

    Value* args[2] = {onFulfilled, onRejected};
    Value* r = ctx->call(thenFn, promise, 2, args);
    if (detail::isErrorValue(r)) {
        awaitAbrupt(ctx, gen, ag, r, kind, delegateIterator);
    }
}

// —— script async generator 的 await：等待后继续 resume 函数体 ——

Value* scriptAwaitFulfilled(IContext* ctx, Value*, size_t argc, Value* argv[]) {
    Value* gen = captured(ctx, "__gen");
    if (gen == nullptr) return undefinedOf(ctx);
    Value* v = argc > 0 ? argv[0] : undefinedOf(ctx);
    resumeBody(ctx, gen, v);
    return undefinedOf(ctx);
}

Value* scriptAwaitRejected(IContext* ctx, Value*, size_t argc, Value* argv[]) {
    Value* gen = captured(ctx, "__gen");
    if (gen == nullptr) return undefinedOf(ctx);
    Value* reason = argc > 0 ? argv[0] : undefinedOf(ctx);
    Value* thrown = ctx->createInterrupt(InterruptKind::Throw, 0,
                                         asException(ctx, reason));
    resumeBody(ctx, gen, thrown);
    return undefinedOf(ctx);
}

void awaitScriptValue(IContext* ctx, Value* gen, Value* value) {
    AsyncGeneratorData* ag = asAsyncGenerator(gen);
    Value* ctor = ctx->promiseCtor();
    if (ag == nullptr || ctor == nullptr) return;

    Value* resolveFn = ctx->getProperty(ctor, "resolve");
    if (detail::isErrorValue(resolveFn)) {
        ag->asyncState = AsyncGeneratorState::Completed;
        settleReject(ctx, ag, reasonOf(resolveFn));
        asyncGeneratorResumeNext(ctx, gen);
        return;
    }
    Value* promise = ctx->call(resolveFn, ctor, 1, &value);
    if (detail::isErrorValue(promise)) {
        ag->asyncState = AsyncGeneratorState::Completed;
        settleReject(ctx, ag, reasonOf(promise));
        asyncGeneratorResumeNext(ctx, gen);
        return;
    }
    Value* thenFn = ctx->getProperty(promise, "then");
    if (detail::isErrorValue(thenFn)) {
        ag->asyncState = AsyncGeneratorState::Completed;
        settleReject(ctx, ag, reasonOf(thenFn));
        asyncGeneratorResumeNext(ctx, gen);
        return;
    }
    Value* onFulfilled = ctx->createNativeFunction(scriptAwaitFulfilled, 1);
    Value* onRejected = ctx->createNativeFunction(scriptAwaitRejected, 1);
    if (onFulfilled == ctx->oomValue() || onRejected == ctx->oomValue()) {
        ag->asyncState = AsyncGeneratorState::Completed;
        settleReject(ctx, ag, ctx->oomValue());
        asyncGeneratorResumeNext(ctx, gen);
        return;
    }
    ctx->captureValue(onFulfilled, "__gen", gen);
    ctx->captureValue(onRejected, "__gen", gen);

    Value* args[2] = {onFulfilled, onRejected};
    Value* r = ctx->call(thenFn, promise, 2, args);
    if (detail::isErrorValue(r)) {
        ag->asyncState = AsyncGeneratorState::Completed;
        settleReject(ctx, ag, reasonOf(r));
        asyncGeneratorResumeNext(ctx, gen);
    }
}

// —— resume 一次函数体并解释结果 ——

void resumeBody(IContext* ctx, Value* gen, Value* sent) {
    AsyncGeneratorData* ag = asAsyncGenerator(gen);
    if (ag == nullptr) return;
    ag->asyncState = AsyncGeneratorState::Executing;

    Value* res = ctx->resumeCoroutine(gen, sent);
    if (res == nullptr) res = undefinedOf(ctx);

    TypeKind k = res->type()->kind();
    if (k == TypeKind::Exception || k == TypeKind::Fatal) {
        ag->asyncState = AsyncGeneratorState::Completed;
        settleReject(ctx, ag, reasonOf(res));
        asyncGeneratorResumeNext(ctx, gen);
        return;
    }

    if (detail::isInterruptValue(res)) {
        InterruptData* ir = asInterrupt(res);
        if (ir->kind == InterruptKind::Yield) {
            Value* yielded = ir->value;
            // yield* 委托：载荷是迭代器结果对象，异步生成器须读取其 value
            // 后产出（§15.5.5 步骤 b.vi）；失败时关闭内层迭代器。
            Value* delegate = nullptr;
            if (ir->delegateResult) {
                delegate = ir->delegateIterator;
                PinGuard pinDelegate(delegate);
                yielded = ctx->getProperty(yielded, "value");
                if (detail::isErrorValue(yielded)) {
                    closeDelegate(ctx, delegate);
                    ag->asyncState = AsyncGeneratorState::Completed;
                    settleReject(ctx, ag, reasonOf(yielded));
                    asyncGeneratorResumeNext(ctx, gen);
                    return;
                }
            }
            ag->asyncState = AsyncGeneratorState::AwaitingYield;
            awaitValue(ctx, gen, yielded, 0, delegate);
            return;
        }
        if (ir->kind == InterruptKind::Await) {
            // script async generator：等待 await 值后继续 resume 函数体。
            ag->asyncState = AsyncGeneratorState::Executing;
            awaitScriptValue(ctx, gen, ir->value);
            return;
        }
        if (ir->kind == InterruptKind::Throw) {
            ag->asyncState = AsyncGeneratorState::Completed;
            settleReject(ctx, ag, reasonOf(ir->value));
            asyncGeneratorResumeNext(ctx, gen);
            return;
        }
        // Return：await 返回值后 resolve {value,true}
        ag->asyncState = AsyncGeneratorState::AwaitingReturn;
        awaitValue(ctx, gen, ir->value, 1);
        return;
    }

    // 正常完成：await 返回值后 resolve {value,true}
    ag->asyncState = AsyncGeneratorState::AwaitingReturn;
    awaitValue(ctx, gen, res, 1);
}

// —— 队列驱动 ——

void asyncGeneratorResumeNext(IContext* ctx, Value* gen) {
    AsyncGeneratorData* ag = asAsyncGenerator(gen);
    if (ag == nullptr) return;
    // 正在执行或等待 await：由后续回调再次驱动
    if (ag->asyncState == AsyncGeneratorState::Executing ||
        ag->asyncState == AsyncGeneratorState::AwaitingYield ||
        ag->asyncState == AsyncGeneratorState::AwaitingReturn) {
        return;
    }
    if (ag->queue.empty()) return;

    // 已完成：按请求类型立即 settle，逐个排空
    if (ag->asyncState == AsyncGeneratorState::Completed) {
        while (!ag->queue.empty()) {
            AsyncGeneratorRequest req = ag->queue.front();
            ag->queue.erase(ag->queue.begin());
            ag->currentResolve = req.resolve;
            ag->currentReject = req.reject;
            switch (req.type) {
                case AsyncGeneratorRequestType::Next:
                    settleResolve(ctx, ag, undefinedOf(ctx), true);
                    break;
                case AsyncGeneratorRequestType::Return:
                    // §27.6.3.7 AsyncGeneratorAwaitReturn：return 值需先 await
                    // （PromiseResolve(%Promise%, value) 后再 settle）。
                    ag->asyncState = AsyncGeneratorState::AwaitingReturn;
                    awaitValue(ctx, gen, req.value, 1);
                    return;
                case AsyncGeneratorRequestType::Throw:
                    settleReject(ctx, ag, req.value);
                    break;
            }
        }
        return;
    }

    AsyncGeneratorRequest req = ag->queue.front();
    ag->queue.erase(ag->queue.begin());
    ag->currentResolve = req.resolve;
    ag->currentReject = req.reject;

    if (ag->asyncState == AsyncGeneratorState::SuspendedStart) {
        // 未启动：return 直接完成、throw 直接拒绝，不运行函数体
        if (req.type == AsyncGeneratorRequestType::Return) {
            // §27.6.3.7：suspendedStart 的 return 同样先 await 其值。
            ag->asyncState = AsyncGeneratorState::AwaitingReturn;
            awaitValue(ctx, gen, req.value, 1);
            return;
        }
        if (req.type == AsyncGeneratorRequestType::Throw) {
            ag->asyncState = AsyncGeneratorState::Completed;
            settleReject(ctx, ag, req.value);
            asyncGeneratorResumeNext(ctx, gen);
            return;
        }
        // 首次 next 的实参按规范被丢弃
        resumeBody(ctx, gen, undefinedOf(ctx));
        return;
    }

    // SuspendedYield
    Value* sent = nullptr;
    switch (req.type) {
        case AsyncGeneratorRequestType::Next:
            sent = req.value;
            break;
        case AsyncGeneratorRequestType::Return:
            // §27.6.3.5 步骤 7.c：suspendedYield 的 return 先进入 awaiting-return，
            // 对值做 PromiseResolve 后再以 return/throw completion 恢复函数体。
            ag->asyncState = AsyncGeneratorState::AwaitingReturn;
            awaitValue(ctx, gen, req.value, 2);
            return;
        case AsyncGeneratorRequestType::Throw:
            sent = ctx->createInterrupt(InterruptKind::Throw, ag->resumePoint,
                                        asException(ctx, req.value));
            break;
    }
    resumeBody(ctx, gen, sent);
}

// —— 入队 ——

Value* asyncGeneratorEnqueue(IContext* ctx, Value* gen,
                             AsyncGeneratorRequestType type, Value* value) {
    // 规范 AsyncGeneratorEnqueue：先建 promise capability，再校验 [[AsyncGeneratorState]]。
    // 校验失败时以 TypeError 拒绝并返回该 promise，而不是同步抛出（§27.6.3.3 步骤 3）。
    Value* ctor = ctx->promiseCtor();
    if (ctor == nullptr) {
        return detail::typeError(ctx, "Promise intrinsic is not available");
    }
    PromiseCapability cap;
    if (Value* err = createPromiseCapability(ctx, ctor, cap)) return err;

    AsyncGeneratorData* ag = asAsyncGenerator(gen);
    if (ag == nullptr) {
        Value* exc = detail::typeError(
            ctx, "AsyncGenerator method called on incompatible receiver");
        if (detail::isErrorValue(exc) &&
            exc->type()->kind() == TypeKind::Exception) {
            exc = static_cast<ExceptionData*>(exc->data())->child;
        }
        Value* rejectArgs[1] = {exc};
        Value* r = ctx->call(cap.reject, ctx->createUndefined(), 1, rejectArgs);
        if (detail::isErrorValue(r)) return r;
        return cap.promise;
    }

    AsyncGeneratorRequest req;
    req.type = type;
    req.value = value;
    req.promise = cap.promise;
    req.resolve = cap.resolve;
    req.reject = cap.reject;
    ag->queue.push_back(req);

    asyncGeneratorResumeNext(ctx, gen);
    return cap.promise;
}

// —— %AsyncGeneratorPrototype% 方法 ——

Value* asyncGeneratorNext(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* v = argc > 0 ? argv[0] : undefinedOf(ctx);
    return asyncGeneratorEnqueue(ctx, self, AsyncGeneratorRequestType::Next, v);
}

Value* asyncGeneratorReturn(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* v = argc > 0 ? argv[0] : undefinedOf(ctx);
    return asyncGeneratorEnqueue(ctx, self, AsyncGeneratorRequestType::Return, v);
}

Value* asyncGeneratorThrow(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* v = argc > 0 ? argv[0] : undefinedOf(ctx);
    return asyncGeneratorEnqueue(ctx, self, AsyncGeneratorRequestType::Throw, v);
}

Value* asyncIterator(IContext* /*ctx*/, Value* self, size_t /*argc*/,
                     Value* /*argv*/[]) {
    return self;
}

// —— 注册辅助 ——

// %AsyncGeneratorFunction%(...args)（ES2024 §27.4.1）：前 n-1 个参数是形参源码，
// 最后一个参数是函数体源码，在全局环境创建异步生成器函数。
Value* asyncGeneratorFunctionCtor(IContext* ctx, Value* /*self*/, size_t argc,
                                  Value* argv[]) {
    std::string params;
    std::string body;
    for (size_t i = 0; i < argc; ++i) {
        Value* text = ctx->toString(argv[i]);
        if (detail::isErrorValue(text)) return text;
        const std::string& str = static_cast<StringData*>(text->data())->value;
        if (i + 1 == argc) {
            body = str;
        } else {
            if (!params.empty()) params += ",";
            params += str;
        }
    }
    std::string source =
        "(async function* anonymous(" + params + "\n) {\n" + body + "\n})";
    Value* src = ctx->createString(source);
    if (src == ctx->oomValue()) return src;
    return ctx->evalSource(src, nullptr, false);
}

bool defineMethod(IContext* ctx, Value* obj, const char* name, NativeFn fn,
                  size_t length) {
    // 内建方法：不可构造、无自有 prototype。
    FunctionCreateOptions opts;
    opts.constructible = false;
    opts.hasPrototypeProperty = false;
    Value* m = ctx->createNativeFunction(fn, 0, {}, opts);
    if (m == ctx->oomValue()) return false;
    ctx->setFunctionName(m, name);
    Value* len = ctx->createNumber(static_cast<double>(length));
    if (len == ctx->oomValue()) return false;
    if (ctx->defineProperty(m, "length", len, false, false, true)->type()->kind() ==
        TypeKind::Exception) {
        return false;
    }
    return ctx->defineProperty(obj, name, m, true, false, true)->type()->kind() !=
           TypeKind::Exception;
}

}  // namespace

bool registerAsyncGeneratorBuiltins(IContext* ctx) {
    // —— %AsyncIteratorPrototype%（原型 = Object.prototype）——
    Value* asyncIterProto = ctx->createObject();
    if (asyncIterProto == ctx->oomValue()) return false;
    if (ctx->objectPrototype() != nullptr &&
        ctx->setPrototype(asyncIterProto, ctx->objectPrototype())->type()->kind() ==
            TypeKind::Exception) {
        return false;
    }
    Value* iterMethod = ctx->createNativeFunction(asyncIterator, 0);
    if (iterMethod == ctx->oomValue()) return false;
    ctx->setFunctionName(iterMethod, "[Symbol.asyncIterator]");
    if (ctx->defineProperty(asyncIterProto,
                            ctx->getWellKnownSymbol(WellKnownSymbol::AsyncIterator),
                            iterMethod, true, false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    ctx->setAsyncIteratorPrototype(asyncIterProto);

    // —— %AsyncGeneratorPrototype%（原型 = %AsyncIteratorPrototype%）——
    Value* asyncGenProto = ctx->createObject();
    if (asyncGenProto == ctx->oomValue()) return false;
    if (ctx->setPrototype(asyncGenProto, asyncIterProto)->type()->kind() ==
        TypeKind::Exception) {
        return false;
    }
    ctx->setAsyncGeneratorPrototype(asyncGenProto);

    // —— %AsyncGeneratorFunction.prototype%（原型 = %Function.prototype%）——
    // 异步生成器函数对象的 [[Prototype]]（ES2024 §27.6.1.2）。
    Value* asyncGenFuncProto = ctx->createObject();
    if (asyncGenFuncProto == ctx->oomValue()) return false;
    if (Value* fnProto = ctx->functionPrototype()) {
        if (ctx->setPrototype(asyncGenFuncProto, fnProto)->type()->kind() ==
            TypeKind::Exception) {
            return false;
        }
    }
    ctx->setAsyncGeneratorFunctionPrototype(asyncGenFuncProto);
    // prototype：%AsyncGeneratorPrototype%，writable=false / enumerable=false /
    // configurable=true（§27.4.3.2）。
    if (ctx->defineProperty(asyncGenFuncProto, "prototype", asyncGenProto,
                            false, false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }

    // —— %AsyncGeneratorFunction%（§27.4.1）——
    Value* asyncGenFuncCtor =
        ctx->createNativeFunction(asyncGeneratorFunctionCtor, 0);
    if (asyncGenFuncCtor == ctx->oomValue()) return false;
    ctx->setFunctionName(asyncGenFuncCtor, "AsyncGeneratorFunction");
    ctx->setFunctionConstructor(asyncGenFuncCtor, asyncGeneratorFunctionCtor);
    if (ctx->defineProperty(asyncGenFuncCtor, "length", ctx->createNumber(1.0),
                            false, false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    // %AsyncGeneratorFunction%.prototype = %AsyncGeneratorFunction.prototype%
    // （writable=false / enumerable=false / configurable=false）。
    if (ctx->defineProperty(asyncGenFuncCtor, "prototype", asyncGenFuncProto,
                            false, false, false)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    // %AsyncGeneratorFunction.prototype%.constructor = %AsyncGeneratorFunction%
    // （writable=false / enumerable=false / configurable=true）。
    if (ctx->defineProperty(asyncGenFuncProto, "constructor", asyncGenFuncCtor,
                            false, false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    if (ctx->defineProperty(asyncGenFuncProto,
                            ctx->getWellKnownSymbol(WellKnownSymbol::ToStringTag),
                            ctx->createString("AsyncGeneratorFunction"), false,
                            false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    // %AsyncGeneratorPrototype%.constructor = %AsyncGenerator%（即
    // %AsyncGeneratorFunction.prototype% 对象），writable/enumerable=false、
    // configurable=true（§27.6.3.2）。
    if (ctx->defineProperty(asyncGenProto, "constructor", asyncGenFuncProto,
                            false, false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }

    if (!defineMethod(ctx, asyncGenProto, "next", asyncGeneratorNext, 1)) return false;
    if (!defineMethod(ctx, asyncGenProto, "return", asyncGeneratorReturn, 1)) {
        return false;
    }
    if (!defineMethod(ctx, asyncGenProto, "throw", asyncGeneratorThrow, 1)) return false;

    if (ctx->defineProperty(asyncGenProto,
                            ctx->getWellKnownSymbol(WellKnownSymbol::ToStringTag),
                            ctx->createString("AsyncGenerator"), false, false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    return true;
}

}  // namespace neo::core
