// context.cpp - Context 实现
//
// 构造：用 IAllocator 创建 GC（createGcEngine(alloc)，Context 持有所有权），
// placement new 创建 global scope（parent=nullptr）和 root scope（parent=global），
// global->addChild(root)，root 入 current 栈。
// 析构：先销毁 global scope（~Scope 递归销毁整棵树：栈中残留 scope → root → global），
// 再销毁 GC（unique_ptr 析构，GC 析构时 collect 回收残留 Value，泄漏则 panic），
// IAllocator/Console 不销毁（外部持有）。
//
// pushNewScope: 新建 parent 的子 scope 并设为 current。
// popScope: 销毁 current 并回到其 parent（parent 链即调用栈）。
//
// 关联 ADR: 010（接口-实现-工厂）、011（Context 门面）、012（Scope 树）、030 阶段 4

#include "core/Context.h"
#include "core/FatalExit.h"
#include "infra/PerfProbe.h"
#include "core/ArrayBuiltins.h"
#include "core/JSONBuiltins.h"
#include "core/AsyncGeneratorBuiltins.h"
#include "core/BigIntBuiltins.h"
#include "core/CollectionBuiltins.h"
#include "core/ConsoleBuiltins.h"
#include "core/DateBuiltins.h"
#include "core/ArrayBufferBuiltins.h"
#include "core/AtomicsBuiltins.h"
#include "core/TypedArrayBuiltins.h"
#include "core/IntlBuiltins.h"
#include "core/intl/MinimalIntlBackend.h"
#include "core/FunctionInvoke.h"
#include "core/ErrorBuiltins.h"
#include "core/EvalBuiltins.h"
#include "core/GeneratorBuiltins.h"
#include "core/GlobalFunctionBuiltins.h"
#include "core/IType.h"
#include "core/MathBuiltins.h"
#include "core/IteratorBuiltins.h"
#include "core/NativeCoroutine.h"
#include "core/ObjectBuiltins.h"
#include "core/ProxyBuiltins.h"
#include "core/ReflectBuiltins.h"
#include "core/PromiseBuiltins.h"
#include "core/PrimitiveWrapperBuiltins.h"
#include "core/RegExpBuiltins.h"
#include "core/SymbolBuiltins.h"
#include "core/WeakRefBuiltins.h"
#include "core/FinalizationRegistryBuiltins.h"
#include "core/TimerBuiltins.h"
#include "core/WorkerBuiltins.h"
#include "core/PortBuiltins.h"
#include "core/types/Arguments.h"
#include "core/types/Array.h"
#include "core/types/AsyncGenerator.h"
#include "core/types/BigInt.h"
#include "core/types/Collection.h"
#include "core/types/FinalizationRegistry.h"
#include "core/types/WeakRef.h"
#include "core/types/Date.h"
#include "core/types/ArrayBuffer.h"
#include "core/types/DataView.h"
#include "core/types/TypedArray.h"
#include "core/types/IntlCollator.h"
#include "core/types/IntlDateTimeFormat.h"
#include "core/types/IntlPluralRules.h"
#include "core/types/IntlRelativeTimeFormat.h"
#include "core/types/IntlListFormat.h"
#include "core/types/IntlDisplayNames.h"
#include "core/types/IntlSegmenter.h"
#include "core/types/IntlSegments.h"
#include "core/types/IntlLocale.h"
#include "core/types/IntlNumberFormat.h"
#include "core/types/Boolean.h"
#include "core/types/Coroutine.h"
#include "core/types/Error.h"
#include "core/types/Exception.h"
#include "core/types/Fatal.h"
#include "core/types/Function.h"
#include "core/types/Interrupt.h"
#include "core/types/Iterator.h"
#include "core/types/ModuleNamespace.h"
#include "core/types/Null.h"
#include "core/types/Number.h"
#include "core/types/Object.h"
#include "core/types/PrimitiveWrapper.h"
#include "core/types/Promise.h"
#include "core/types/Proxy.h"
#include "core/types/RegExp.h"
#include "core/types/String.h"
#include "core/types/Symbol.h"
#include "core/types/TypeBehavior.h"
#include "core/types/Uninitialized.h"
#include "core/types/Undefined.h"
#include "vm/Code.h"
#include "vm/VmState.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <unordered_set>

namespace neo::core {

NEO_PERF_SLOT(scope_push);
NEO_PERF_SLOT(scope_pop);
NEO_PERF_SLOT(create_string);
NEO_PERF_SLOT(create_eph_string);
NEO_PERF_SLOT(get_property);
NEO_PERF_SLOT(ctx_load);
NEO_PERF_SLOT(ctx_store);

Context::Context(infra::IAllocator* alloc, infra::Console* console,
                 infra::IClock* clock, const NJS_IntlBackend* intl)
    : ownerThread_(std::this_thread::get_id()), alloc_(alloc),
      gc_(createGcEngine(alloc)), console_(console),
      clock_(clock != nullptr ? clock : infra::defaultClock()),
      intlBackend_((intl != nullptr && intl->abi_version == NJS_INTL_ABI_VERSION &&
                    intl->struct_size >= sizeof(NJS_IntlBackend))
                       ? intl
                       : minimalIntlBackend()) {
    // 关闭 Windows CRT/WER 的 abort 弹框：致命错误走 fatalExit() 直接退出，
    // 避免测试/CI/探针进程卡在对话框上。
    disableAbortDialog();
    // 1. 创建 global scope（根，parent=nullptr）。
    //    所有权移交 GC（ADR-044）：GC 从它出发标记可达性，并在自身析构时销毁整棵树。
    //    GlobalScope 同时是全局环境记录的对象记录门面（§9.1.1.4）：查找链末端
    //    回退到 global object 属性（内建、全局 var/函数声明）。
    void* gp = alloc_->alloc(sizeof(GlobalScope));
    global_ = new (gp) GlobalScope(nullptr, alloc_, this, nullptr);
    gc_->setRootScope(global_);
    // 2. current 暂时指向 global：global object 及其属性值需登记进根作用域。
    current_ = global_;
    // 3. 预分配 OOM 哨兵（ADR-031）：最早分配，挂 global 使其存活于 Context 生命周期。
    //    连哨兵都分配不出说明系统不可用，直接退出。
    auto* oomData = gc_->allocData<FatalData>("out of memory");
    oomValue_ =
        oomData != nullptr ? createValueRaw(getFatalType(), oomData) : nullptr;
    if (oomValue_ == nullptr) {
        fatalExit();
    }
    global_->add(oomValue_);
    global_->bind("__oom__", oomValue_);
    // 4. 创建唯一的 global object（普通对象；原型在 Object.prototype 就绪后回填）。
    globalObject_ = createObject();
    if (globalObject_ == oomValue_) fatalExit();
    static_cast<GlobalScope*>(global_)->setGlobalObject(globalObject_);
    // 5. 脚本顶层直接使用 GlobalScope：它同时是对象记录（global object 属性）
    //    与全局声明记录（顶层 let/const/class）。不再保留独立 scriptRoot_ 层。
    root_ = global_;
    // 6. current 初始 = global；顶层函数环境也指向它（this/new.target 由 VM 入口绑定）
    current_ = root_;
    currentFunctionEnv_ = root_;
    // 7. 脚本默认 sloppy：严格性由脚本指令序言、模块/class 体或函数自身标注，
    //    不再给全局作用域统一打 strict 标志。
    // 8. 全局 this = global object（§9.1.1.4 [[GlobalThisValue]]）。
    global_->setThis(globalObject_);
    // 9. 全局对象的标准属性（§19.1）：globalThis 可写/可配置，其余只读/不可配置。
    if (!defineGlobal("globalThis", globalObject_, true, false, true)) fatalExit();
    if (!defineGlobal("undefined", createUndefined(), false, false, false)) {
        fatalExit();
    }
    if (!defineGlobal("NaN", createNumber(std::numeric_limits<double>::quiet_NaN()),
                      false, false, false)) {
        fatalExit();
    }
    if (!defineGlobal("Infinity", createNumber(std::numeric_limits<double>::infinity()),
                      false, false, false)) {
        fatalExit();
    }

    // 10. 预生成全部 well-known symbols（ES2024 §6.1.5.1），挂 global 使其存活于
    //    Context 生命周期。description 与属性名一致（如 "Symbol.iterator"）。
    //    OOM 时同样 abort（系统不可用）。
    for (size_t i = 0; i < kWellKnownSymbolCount; ++i) {
        auto which = static_cast<WellKnownSymbol>(i);
        std::string desc = std::string("Symbol.") + wellKnownSymbolName(which);
        auto* data = gc_->allocData<SymbolData>(desc);
        Value* v =
            data != nullptr ? createValueRaw(getSymbolType(), data) : nullptr;
        if (v == nullptr) {
            fatalExit();
        }
        global_->add(v);
        wellKnownSymbols_[i] = v;
    }

    // 7. 建立内建原型链并注册 Object / Function 构造函数（ADR-035）。
    //    必须最先注册：其它内建创建的对象/函数据此自动挂链。
    if (!registerObjectFunctionBuiltins(this)) {
        fatalExit();
    }

    // 8. 注册 Symbol 包装类（构造函数 + prototype.toString + well-known 属性）。
    //    依赖 Object.prototype / Function.prototype 已就绪。
    if (!registerSymbolBuiltins(this)) {
        fatalExit();
    }

    // 8a. 注册 WeakRef / FinalizationRegistry（依赖 Object.prototype /
    // Function.prototype）。
    if (!registerWeakRefBuiltins(this)) {
        fatalExit();
    }
    if (!registerFinalizationRegistryBuiltins(this)) {
        fatalExit();
    }
    // global object 在 Object.prototype 就绪前创建（原型为 null），此处回填。
    static_cast<ObjectData*>(globalObject_->data())->prototype = objectPrototype_;

    // 8b. 注册 Proxy 构造函数与 Proxy.revocable（ES2024 §28.2）。
    //     依赖 Object.prototype / Function.prototype 已就绪。
    if (!registerProxyBuiltins(this)) {
        fatalExit();
    }

    // 8c. 注册 Reflect 命名空间（ES2024 §28.1）。
    //     依赖 Object.prototype 与对象内部方法层已就绪。
    if (!registerReflectBuiltins(this)) {
        fatalExit();
    }

    // 9. 注册 Array 构造函数与 Array.prototype（ADR-018 §6）。
    //    依赖 Object.prototype / Function.prototype 已就绪。
    if (!registerArrayBuiltins(this)) {
        fatalExit();
    }

    // 9b. 注册 JSON 命名空间（ES2024 §25.5）。
    //     依赖 Object.prototype / Array.prototype 已就绪。
    if (!registerJSONBuiltins(this)) {
        fatalExit();
    }

    // 9c. 注册 Math 命名空间与全局函数（ES2024 §19.2 / §21.3）。
    //     依赖 Object.prototype / Function.prototype 已就绪。
    if (!registerMathBuiltins(this)) {
        fatalExit();
    }
    if (!registerGlobalFunctionBuiltins(this)) {
        fatalExit();
    }

    // 10. 注册 Boolean/Number/String 包装类与四个包装原型（ES2024 §10.4）。
    //     依赖 Object.prototype / Function.prototype / Symbol.prototype 已就绪。
    if (!registerPrimitiveWrapperBuiltins(this)) {
        fatalExit();
    }

    // 10a. 注册 RegExp 构造函数/prototype 与 String 六个正则方法（ADR-062 R4）。
    //      依赖 Object/Function/String.prototype 已就绪。
    if (!registerRegExpBuiltins(this)) {
        fatalExit();
    }

    // 10b. 注册 BigInt 构造函数/原型（ES2024 §21.2）。
    //      依赖 Object.prototype / Function.prototype 已就绪。
    if (!registerBigIntBuiltins(this)) {
        fatalExit();
    }

    // 11. 注册 Iterator 抽象类与数组迭代器内建（ES2024 §23.1.5 / ES2025 §27.1）。
    //     依赖 Object.prototype / Function.prototype / Array.prototype 已就绪。
    if (!registerIteratorBuiltins(this)) {
        fatalExit();
    }

    // 11a. 注册 ArrayBuffer/SharedArrayBuffer/DataView（ES2024 §25）。
    // 依赖 Object.prototype。
    if (!registerArrayBufferBuiltins(this)) {
        fatalExit();
    }

    // 11a. 注册 TypedArray（ES2024 §25.2）。依赖 Object.prototype 与
    //      %Iterator.prototype%（迭代器复用 createArrayIterator）。
    if (!registerTypedArrayBuiltins(this)) {
        fatalExit();
    }

    // 11a. 注册 Atomics（ES2024 §25.4）。依赖 SharedArrayBuffer/TypedArray。
    if (!registerAtomicsBuiltins(this)) {
        fatalExit();
    }

    // 11a. 注册 Intl（ECMA-402）。依赖 Object.prototype / Array.prototype；
    //      locale 数据来自宿主注入的 NJS_IntlBackend（缺省为内置最小后端）。
    if (!registerIntlBuiltins(this)) {
        fatalExit();
    }

    // 11a. 注册 Date（ES2024 §21.4）。依赖 Object.prototype 已就绪。
    if (!registerDateBuiltins(this)) {
        fatalExit();
    }

    // 11a0. 注册宿主侧 console 与 queueMicrotask。
    if (!registerConsoleBuiltins(this)) {
        fatalExit();
    }

    // 11a. 注册 Map/Set/WeakMap/WeakSet（ES2024 §24）。
    //      依赖 Object.prototype 与 %Iterator.prototype% 已就绪。
    if (!registerCollectionBuiltins(this)) {
        fatalExit();
    }

    // 11b. 注册 %GeneratorPrototype%（ADR-045 §8）。
    //      依赖 %Iterator.prototype% 已就绪。
    if (!registerGeneratorBuiltins(this)) {
        fatalExit();
    }

    // 11c. 注册 %AsyncFunction% 与 %AsyncFunction.prototype%。
    //      依赖 %Function.prototype% 与动态源码编译管线。
    if (!registerAsyncFunctionBuiltins(this)) {
        fatalExit();
    }

    // 12. 注册全局 eval（直接 eval 判定依赖 %eval% 函数对象）。
    if (!registerEvalBuiltin(this)) {
        fatalExit();
    }

    // 12b. 注册定时器（setTimeout/setInterval/clear*），事件循环的宿主侧入口。
    //      依赖 global scope 与事件循环（本类成员）已就绪。
    if (!registerTimerBuiltins(this)) {
        fatalExit();
    }

    // 12c. 注册 Worker（独立线程 + 消息传递）。
    if (!registerWorkerBuiltins(this)) {
        fatalExit();
    }

    // 12d. 注册 MessagePort / MessageChannel（跨线程端口通道）。
    if (!registerMessagePortBuiltins(this)) {
        fatalExit();
    }

    // 13. 注册 Error 基类（%Error.prototype% + 构造函数）。
    //     依赖 Object.prototype / Function.prototype 已就绪；stack 渲染依赖调用栈。
    if (!registerErrorBuiltins(this)) {
        fatalExit();
    }

    // 14. 注册 Promise（%Promise.prototype% + 构造函数，ADR-043）。
    //     依赖 Object.prototype / Function.prototype 与事件循环（微任务队列）已就绪。
    if (!registerPromiseBuiltins(this)) {
        fatalExit();
    }

    // 15. 注册异步生成器协议（%AsyncIteratorPrototype% / %AsyncGeneratorPrototype%）。
    //     依赖 Promise 内建（capability）与 Iterator 内建已就绪。
    if (!registerAsyncGeneratorBuiltins(this)) {
        fatalExit();
    }

    // bootstrap 结束：Context 直接持有的内建原型/构造器成为显式 GC 根。
    pinBootstrapMembers();
#ifndef NDEBUG
    // GC 压力测试：bootstrap 之后频繁触发 collect，暴露 native 侧跨分配
    // 窗口未 pin 的值（bootstrap 期不启用，否则会回收尚未登记的内建）。
    {
#ifdef _WIN32
        char* stress = nullptr;
        size_t stressLen = 0;
        if (_dupenv_s(&stress, &stressLen, "NEO_GC_STRESS") == 0 &&
            stress != nullptr) {
            gc_->setCountThreshold(256);
        }
        std::free(stress);
#else
        if (std::getenv("NEO_GC_STRESS") != nullptr) {
            gc_->setCountThreshold(256);
        }
#endif
    }
#endif
}

void Context::pinMemberRoot(Value*& slot, Value* value) {
    if (slot == value) return;
    if (slot != nullptr) slot->pinRefDec();
    slot = value;
    if (value != nullptr) value->pinRefInc();
}

void Context::pinBootstrapMembers() {
    // 生成器族原型由 pinMemberRoot 在 setter 中已 pin，此处排除。
    // 立即数单例/小整数/字符串池各自有独立 pin 管理，也排除。
    for (Value** slot : {
             &globalObject_, &evalFunction_, &throwTypeError_,
             &objectPrototype_, &weakRefPrototype_,
             &finalizationRegistryPrototype_, &functionPrototype_,
             &arrayPrototype_, &booleanPrototype_, &numberPrototype_,
             &stringPrototype_, &symbolPrototype_, &bigIntPrototype_,
             &iteratorPrototype_, &iteratorCtor_, &arrayIteratorPrototype_,
             &stringIteratorPrototype_, &iteratorWrapperPrototype_,
             &iteratorHelperPrototype_, &mapPrototype_, &setPrototype_,
             &weakMapPrototype_, &weakSetPrototype_, &mapIteratorPrototype_,
             &setIteratorPrototype_, &datePrototype_, &arrayBufferPrototype_,
             &sharedArrayBufferPrototype_, &dataViewPrototype_,
             &intlNumberFormatPrototype_, &intlDateTimeFormatPrototype_,
             &intlCollatorPrototype_, &intlPluralRulesPrototype_,
             &intlRelativeTimeFormatPrototype_, &intlListFormatPrototype_,
             &intlDisplayNamesPrototype_, &intlSegmenterPrototype_,
             &intlSegmentsPrototype_, &intlLocalePrototype_,
             &workerPrototype_, &messagePortPrototype_, &errorPrototype_,
             &promisePrototype_, &promiseCtor_, &regexpPrototype_,
             &regexpCtor_, &typedArrayPrototypes_[0], &typedArrayPrototypes_[1],
             &typedArrayPrototypes_[2], &typedArrayPrototypes_[3],
             &typedArrayPrototypes_[4], &typedArrayPrototypes_[5],
             &typedArrayPrototypes_[6], &typedArrayPrototypes_[7],
             &typedArrayPrototypes_[8], &typedArrayPrototypes_[9],
             &typedArrayPrototypes_[10]}) {
        if (*slot == nullptr) continue;
        (*slot)->pinRefInc();
        memberRoots_.push_back(*slot);
    }
}

Context::~Context() {
    // immediate 值只由 VM 栈保活，所有 VM 必须先于 Context 销毁。
    assert(immediateLive_ == 0 && "immediate values leaked past Context teardown");
    for (Value* v : immediateFree_) alloc_->free(v);
    immediateFree_.clear();
    // 0. 关闭外部任务队列：Worker 线程此后投递会被拒绝，已排队任务随队列销毁。
    //    必须先于 GC 销毁（任务可能持有 WorkerState 等跨线程对象）。
    {
        std::lock_guard<std::mutex> lk(externalMutex_);
        externalClosed_ = true;
        externalTasks_.clear();
        externalWake_ = nullptr;
    }
    // 0a. 兜底上报仍待处理的未处理拒绝（ADR-043 M4），并归还它们持有的动态根。
    //     宿主可能没有排空事件循环就销毁 Context，此时未处理拒绝仍需可见。
    reportUnhandledRejections();
    // 0. 归还所有未执行任务持有的动态根（ADR-042）。任务实体不挂任何 scope，
    //    其 pinRef 由 Context 直接管理；队列里剩下的任务不会再出队，故在此统一
    //    pinRefDec，否则这些 Value 会被 GC 判为泄漏。
    releaseAllTaskRoots();
    // 0b. 清空模块表（Module 只借用作用域/导出对象，不拥有它们）。
    //     先于 GC 销毁，避免留下悬垂指针。
    modules_.clear();
    // 0c. 解除立即数化 primitive 单例的永久根，使 GC 能回收它们。
    for (Value** slot : {&trueValue_, &falseValue_, &undefinedValue_,
                         &nullValue_}) {
        if (*slot != nullptr) {
            (*slot)->pinRefDec();
            *slot = nullptr;
        }
    }
    // Context 直接持有的内建原型/构造器：归还 bootstrap 期登记的永久根。
    for (Value* v : memberRoots_) {
        if (v != nullptr) v->pinRefDec();
    }
    memberRoots_.clear();
    // 生成器族原型不属于任何全局绑定，只由 Context 成员持有：归还永久根。
    for (Value** slot : {&generatorPrototype_, &generatorFunctionPrototype_,
                         &asyncFunctionPrototype_,
                         &asyncGeneratorFunctionPrototype_,
                         &asyncIteratorPrototype_, &asyncGeneratorPrototype_}) {
        if (*slot != nullptr) {
            (*slot)->pinRefDec();
            *slot = nullptr;
        }
    }
    for (Value*& slot : smallInts_) {
        if (slot != nullptr) {
            slot->pinRefDec();
            slot = nullptr;
        }
    }
    for (Value*& slot : indexStringValues_) {
        if (slot != nullptr) {
            slot->pinRefDec();
            slot = nullptr;
        }
    }
    for (auto& entry : literalStrings_) {
        if (entry.second != nullptr) entry.second->pinRefDec();
    }
    literalStrings_.clear();
    // 1. 销毁 GC（unique_ptr 析构）。global 作用域树的所有权已移交 GC（ADR-044）：
    //    ~MarkSweepGC 先销毁根作用域树，再 collect 回收全部残留 Value
    //    （此时根树已空，所有 Value 不可达），最后若有残留则 panic 报告泄漏。
    //    注：global_/root_/current_ 在此之后悬垂，但不再被访问。
    gc_.reset();
    // 2. alloc_/console_ 由外部销毁，Context 不持有所有权
}

Scope* Context::pushNewScope(Scope* parent) {
    NEO_PERF_SCOPE(scope_push);
    void* p = alloc_->alloc(sizeof(Scope));
    if (p == nullptr) return nullptr;
    Scope* s = new (p) Scope(parent, alloc_, this);
    parent->addChild(s);
    current_ = s;
    return s;
}

Value* Context::pushWithScope(Value* obj, Scope** outScope, bool checkStrict) {
    // with 在严格模式是语法错误（ES2024 §14.11.2）。
    if (checkStrict && hasFlag("strict")) {
        return detail::errorOf(this, ErrorKind::SyntaxError,
                               "Strict mode code may not include a with statement");
    }
    // ToObject：null/undefined 抛 TypeError，原始值转包装对象，对象原样使用。
    TypeKind k = obj->type()->kind();
    if (k == TypeKind::Null || k == TypeKind::Undefined) {
        return detail::typeError(this, "Cannot convert undefined or null to object");
    }
    Value* target = obj;
    if (!detail::isObjectKind(k)) {
        target = createPrimitiveWrapper(obj);
        if (target == oomValue_) return target;
    }
    void* p = alloc_->alloc(sizeof(WithScope));
    if (p == nullptr) return oomValue_;
    auto* s = new (p) WithScope(current_, alloc_, this, target);
    current_->addChild(s);
    current_ = s;
    *outScope = s;
    return nullptr;
}

void Context::popScope() {
    NEO_PERF_SCOPE(scope_pop);
    // root/global 不可 pop（模块根与全局是持久作用域）
    if (current_ == root_ || current_ == global_) return;
    // current 的 parent 即调用栈下一层
    Scope* parent = current_->parent();
    if (parent == nullptr) return;
    Scope* top = current_;
    current_ = parent;
    // 仍被 Environment 闭包 pin 住：延迟销毁（孤儿），保留 parent_ 查找链。
    // 必须从作用域树摘除：否则其 values 中的函数对象会经 global 树永久可达，
    // 闭包永远不回收。逃逸闭包由外部持有，GC 经 FunctionData 标记环境链。
    if (top->captureRef() > 0) {
        top->markAutoDispose();
        top->detachFromParentTree();
        return;
    }
    // 注意：ADR-065 §3 的 popScope 确定性释放暂不启用。其判据只统计
    // Scope::values_ 的持有次数，无法感知 data 边（数组元素等仍存在直接
    // 保存同一 Value* 的路径），会在 scopeRef==1 时误杀仍被对象图引用的值。
    // 待 §4 跨域复制清单全部对齐后再恢复。当前由 GC 统一回收。
    // 销毁弹出的 scope：虚析构 + 递归释放子树 + 从父摘除自己
    top->destroySelf();
}

// —— Value 创建便捷方法 ——
// 统一模式：allocData<T> → createValue(type, data) → current()->add(v) 跟踪。
// 可选 name：非空则 current()->bind(name, v) 命名绑定。
// OOM：allocData/createValue 失败时返回预分配 OOM 哨兵（ADR-031），不返回 nullptr。

namespace {

// %ThrowTypeError%：unmapped arguments 的 callee 访问器。
Value* throwTypeErrorNative(IContext* ctx, Value* /*self*/, size_t /*argc*/,
                            Value* /*argv*/[]) {
    return detail::typeError(ctx,
                             "'callee' is not allowed in strict mode arguments");
}

// 把函数的 closureScope 挂到定义点环境链（Environment 模式）：
// lookup-only 挂载（不登记 children，所有权仍归 FunctionData），并沿 env → root
// 逐层 pin（captureRef++）。单调性：子 scope 被 pin 则所有祖先都被 pin。
void linkEnvironmentCapture(FunctionData* d, Scope* env) {
    if (d->capturesEnvironment || d->closureScope == nullptr || env == nullptr) return;
    d->closureScope->linkLookupParent(env);
    for (Scope* s = env; s != nullptr; s = s->parent()) s->incCaptureRef();
    d->capturesEnvironment = true;
}

// 命名绑定：add 跟踪 + bind。匿名值不登记为作用域根（P4）：它们只可能被
// VM 栈（pinRef）、命名绑定或对象图引用；Context 的 C++ 成员根由
// pinMemberRoot 显式 pin。
void trackValue(Scope* scope, Value* v, std::string_view name) {
    if (name.empty()) return;
    scope->add(v);
    scope->bind(name, v);
}

}  // namespace

void Context::captureClosuresInScopeTree(Scope* scope) {
    if (scope == nullptr) return;
    for (Value* v : scope->closures()) {
        if (v == nullptr || v->type()->kind() != TypeKind::Function) continue;
        auto* d = static_cast<FunctionData*>(v->data());
        // 已在 Environment 模式或已捕获过：幂等跳过。
        if (d->capturesEnvironment) continue;
        linkEnvironmentCapture(d, scope);
    }
    // 链接只改 captureRef/parent，不改 children_，可直接遍历。
    for (Scope* child : scope->children()) {
        captureClosuresInScopeTree(child);
    }
}

void Context::assertOwnerThread() const {
    assert(ownerThread_ == std::this_thread::get_id() &&
           "Context is thread-affine; cross-thread access must go through a "
           "MessageQueue");
}

Value* Context::createValueRaw(IType* type, IData* data) {
    ++creationStats_.byKind[static_cast<size_t>(type->kind())];
    return gc_->createValue(type, data);
}

// 创建 Value 并跟踪：data 已由调用方 allocData 分配。
// 失败时回收游离 data 并返回 OOM 哨兵（ADR-031）。
Value* Context::createTracked(IType* type, IData* data, std::string_view name) {
    assertOwnerThread();
    ++creationStats_.tracked;
    if (data == nullptr) return oomValue_;
    Value* v = createValueRaw(type, data);
    if (v == nullptr) {
        // data 已分配但 Value 创建失败，回收游离 data
        gc_->releaseData(data);
        return oomValue_;
    }
    trackValue(current(), v, name);
    return v;
}

Value* Context::createEphemeral(IType* type, IData* data) {
    assertOwnerThread();
    ++creationStats_.ephemeral;
    if (data == nullptr) return oomValue_;
    Value* v = createValueRaw(type, data);
    if (v == nullptr) {
        gc_->releaseData(data);
        return oomValue_;
    }
    return v;
}

// —— immediate（ADR-068）——
// 不进 values_、不参与标记；owner 存本 Context，pinRef 归零时即时回收。
Value* Context::createImmediateRaw(IType* type, IData* data) {
    assertOwnerThread();
    void* p;
    if (!immediateFree_.empty()) {
        p = immediateFree_.back();
        immediateFree_.pop_back();
    } else {
        p = alloc_->alloc(sizeof(Value));
        if (p == nullptr) return nullptr;
    }
    Value* v = new (p) Value(type, data);
    v->markImmediate();
    v->setImmediateOwner(this);
    ++immediateLive_;
    ++creationStats_.immediate;
    ++creationStats_.byKind[static_cast<size_t>(type->kind())];
    return v;
}

void Context::releaseImmediate(Value* v) {
    assert(v != nullptr && v->immediate() && "releaseImmediate on non-immediate");
    IData* d = v->data();
    v->~Value();
    if (d != nullptr) gc_->releaseData(d);
    if (immediateLive_ > 0) --immediateLive_;
    immediateFree_.push_back(v);
}

Value* Context::createImmediateNumber(double n) {
    if (Value* v = internSmallInt(n)) return v;
    Value* v = createImmediateRaw(getNumberType(), nullptr);
    if (v == nullptr) return oomValue_;
    v->setInlineNumber(n);
    return v;
}

Value* Context::createImmediateString(std::string_view s) {
    IData* data = internStringData(s);
    if (data == nullptr) return oomValue_;
    Value* v = createImmediateRaw(getStringType(), data);
    if (v == nullptr) {
        gc_->releaseData(data);
        return oomValue_;
    }
    return v;
}

Value* Context::createImmediateBigInt(const neo::bigint::BigInt& value) {
    IData* data = gc_->allocData<BigIntData>(value);
    if (data == nullptr) return oomValue_;
    Value* v = createImmediateRaw(getBigIntType(), data);
    if (v == nullptr) {
        gc_->releaseData(data);
        return oomValue_;
    }
    return v;
}

Value* Context::cloneValueImmediate(Value* source) {
    if (source == nullptr) return createEphemeralUndefined();
    switch (source->type()->kind()) {
        case TypeKind::Undefined:
            return createEphemeralUndefined();
        case TypeKind::Null:
            return createEphemeralNull();
        case TypeKind::Boolean:
            return createBoolean(
                static_cast<BooleanData*>(source->data())->value);
        case TypeKind::Number: {
            double n = detail::numberValue(source);
            if (Value* v = internSmallInt(n)) return v;
            Value* v = createImmediateRaw(source->type(), nullptr);
            if (v == nullptr) return oomValue_;
            v->setInlineNumber(n);
            return v;
        }
        case TypeKind::String:
        case TypeKind::BigInt:
        case TypeKind::Symbol: {
            Value* v = createImmediateRaw(source->type(), source->data());
            if (v == nullptr) return oomValue_;
            return v;
        }
        default:
            break;
    }
    // 非叶子：仍走 transient tracked 副本（共享 data）。
    Value* copy = createValueRaw(source->type(), source->data());
    if (copy == nullptr) return oomValue_;
    return copy;
}

Value* Context::materialize(Value* v) {
    if (v == nullptr || !v->immediate()) return v;
    if (v->inlinePrimitive()) {
        IData* data = gc_->allocData<NumberData>(v->inlineNumber());
        if (data == nullptr) return oomValue_;
        Value* copy = createValueRaw(v->type(), data);
        if (copy == nullptr) {
            gc_->releaseData(data);
            return oomValue_;
        }
        return copy;
    }
    Value* copy = createValueRaw(v->type(), v->data());
    if (copy == nullptr) return oomValue_;
    return copy;
}

void Context::releaseValuePin(Value* v) {
    if (v == nullptr || v->dead()) return;
    if (!v->immediate()) {
        v->pinRefDec();
        return;
    }
    if (v->pinRef() > 0) v->pinRefDec();
    if (v->pinRef() == 0) releaseImmediate(v);
}

Value* Context::createEphemeralUndefined() {
    if (undefinedValue_ != nullptr) {
        assert(undefinedValue_->type()->kind() == TypeKind::Undefined &&
               "ephemeral undefined singleton was mutated");
        return undefinedValue_;
    }
    IData* data = gc_->allocData<UndefinedData>();
    if (data == nullptr) return oomValue_;
    Value* v = createValueRaw(getUndefinedType(), data);
    if (v == nullptr) {
        gc_->releaseData(data);
        return oomValue_;
    }
    v->pinRefInc();
    undefinedValue_ = v;
    return v;
}

Value* Context::createEphemeralNull() {
    if (nullValue_ != nullptr) return nullValue_;
    IData* data = gc_->allocData<NullData>();
    if (data == nullptr) return oomValue_;
    Value* v = createValueRaw(getNullType(), data);
    if (v == nullptr) {
        gc_->releaseData(data);
        return oomValue_;
    }
    v->pinRefInc();
    nullValue_ = v;
    return v;
}

Value* Context::createEphemeralBoolean(bool b) {
    return createBoolean(b);
}

Value* Context::createEphemeralNumber(double n) {
    if (Value* v = internSmallInt(n)) return v;
    // 立即数化 L2：非小整数临时值内联 double，不分配 NumberData。
    assertOwnerThread();
    ++creationStats_.ephemeral;
    Value* v = createValueRaw(getNumberType(), nullptr);
    if (v == nullptr) return oomValue_;
    v->setInlineNumber(n);
    return v;
}

Value* Context::internSmallInt(double n) {
    if (!(n >= static_cast<double>(kSmallIntMin) &&
          n <= static_cast<double>(kSmallIntMax)) ||
        n != std::floor(n)) {
        return nullptr;
    }
    // -0.0 与 +0.0 在 Object.is / 1/x 下可区分，不能共享同一 Value。
    if (n == 0.0 && std::signbit(n)) return nullptr;
    const size_t idx = static_cast<size_t>(static_cast<int>(n) - kSmallIntMin);
    Value*& slot = smallInts_[idx];
    if (slot != nullptr) return slot;
    IData* data = gc_->allocData<NumberData>(n);
    if (data == nullptr) return oomValue_;
    Value* v = createValueRaw(getNumberType(), data);
    if (v == nullptr) {
        gc_->releaseData(data);
        return oomValue_;
    }
    v->pinRefInc();  // 永久根
    slot = v;
    return v;
}

Value* Context::createEphemeralBigInt(const neo::bigint::BigInt& value) {
    return createEphemeral(getBigIntType(), gc_->allocData<BigIntData>(value));
}

IData* Context::internStringData(std::string_view s) {
    // 只驻留短串：池查找/插入要哈希整串，长串（如拼接产物）每次驻留都是
    // O(n) 哈希，且去重收益极低。字符串相等按内容比较，不驻留不影响语义。
    constexpr std::size_t kMaxInternLength = 64;
    if (s.size() > kMaxInternLength) {
        return gc_->allocData<StringData>(s);
    }
    auto it = stringPool_.find(s);
    if (it != stringPool_.end()) return it->second;
    return gc_->allocData<StringData>(s, &stringPool_);
}

Value* Context::createEphemeralString(std::string_view s) {
    NEO_PERF_SCOPE(create_eph_string);
    return createEphemeral(getStringType(), internStringData(s));
}

Value* Context::createUndefined(std::string_view name) {
    // 具名创建是绑定槽（会被 replaceMeta 原地改写），必须新建。
    if (!name.empty()) {
        return createTracked(getUndefinedType(), gc_->allocData<UndefinedData>(), name);
    }
    // 匿名 undefined 不可变且从不作为可变绑定槽位（declareVar 用
    // createMutableUndefined），故与表达式临时值共享同一单例。
    return createEphemeralUndefined();
}

Value* Context::createMutableUndefined() {
    return createTracked(getUndefinedType(), gc_->allocData<UndefinedData>(), {});
}

Value* Context::createUninitialized() {
    return createTracked(getUninitializedType(), gc_->allocData<UninitializedData>(), {});
}

Value* Context::createNull(std::string_view name) {
    if (!name.empty()) {
        return createTracked(getNullType(), gc_->allocData<NullData>(), name);
    }
    return createEphemeralNull();
}

Value* Context::createBoolean(bool b, std::string_view name) {
    // 具名创建是绑定槽（会被 replaceMeta 原地改写），必须新建。
    if (!name.empty()) {
        return createTracked(getBooleanType(), gc_->allocData<BooleanData>(b), name);
    }
    // 匿名布尔不可变，也从不作为绑定槽位，故 true/false 共享单例。
    Value*& slot = b ? trueValue_ : falseValue_;
    if (slot != nullptr) return slot;
    IData* data = gc_->allocData<BooleanData>(b);
    if (data == nullptr) return oomValue_;
    Value* v = createValueRaw(getBooleanType(), data);
    if (v == nullptr) {
        gc_->releaseData(data);
        return oomValue_;
    }
    v->pinRefInc();  // 永久根
    slot = v;
    return v;
}

Value* Context::createNumber(double n, std::string_view name) {
    // 不做小整数单例：createNumber 的结果可能被 Scope::bind/define 直接收编为
    // 可变绑定槽（赋值走 replaceMeta），共享会互相串改。VM 字面量走
    // createEphemeralNumber 才使用小整数缓存。
    return createTracked(getNumberType(), gc_->allocData<NumberData>(n), name);
}

Value* Context::createBigInt(const neo::bigint::BigInt& value,
                             std::string_view name) {
    return createTracked(getBigIntType(), gc_->allocData<BigIntData>(value), name);
}

Value* Context::createString(std::string_view s, std::string_view name) {
    NEO_PERF_SCOPE(create_string);
    return createTracked(getStringType(), internStringData(s), name);
}

Value* Context::createIndexString(uint32_t index) {
    assertOwnerThread();
    if (index > kIndexStringCacheMax) {
        return createString(std::to_string(index));
    }
    Value*& slot = indexStringValues_[index];
    if (slot == nullptr) {
        IData* data = internStringData(std::to_string(index));
        if (data == nullptr) return oomValue_;
        Value* v = createValueRaw(getStringType(), data);
        if (v == nullptr) {
            gc_->releaseData(data);
            return oomValue_;
        }
        v->pinRefInc();  // 永久根
        slot = v;
    }
    // 索引键只作属性键读取（属性存储复制键内容，不保留 Value），与
    // createKeyString 同理可直接复用 pin 住的只读共享 Value，无需每次新建。
    return slot;
}

Value* Context::internLiteralString(std::string_view s) {
    auto it = literalStrings_.find(s);
    if (it != literalStrings_.end()) return it->second;
    IData* data = internStringData(s);
    if (data == nullptr) return oomValue_;
    Value* v = createValueRaw(getStringType(), data);
    if (v == nullptr) {
        gc_->releaseData(data);
        return oomValue_;
    }
    v->pinRefInc();  // 永久根：字面量全程序共享
    literalStrings_.emplace(std::string(s), v);
    return v;
}

Value* Context::createKeyString(std::string_view s) {
    assertOwnerThread();
    // 键只作属性键读取，直接复用共享只读 Value。
    return internLiteralString(s);
}

Value* Context::createLiteralString(std::string_view s) {
    assertOwnerThread();
    // 池化共享不可变 data，但每次新建 Value：字面量可能进入可变绑定槽，
    // 共享 Value 会被 replaceMeta 原地改写。
    return createEphemeral(getStringType(), internStringData(s));
}

Value* Context::createSymbol(std::string_view description, std::string_view name,
                             bool hasDescription) {
    // 每次创建分配独立的 SymbolData：唯一性由 data 身份保证
    return createTracked(getSymbolType(),
                         gc_->allocData<SymbolData>(description, hasDescription),
                         name);
}

// —— Symbol 注册表（ES2024 §20.4.2.1 / §20.4.2.6）——
//
// Symbol.for(key)：查全局注册表，命中返回已有 symbol，否则创建并登记。
// 注册表中的 symbol 必须存活于 Context 生命周期（否则 key 反查会悬垂），
// 故登记时挂到 global scope（从 global 树可达）。
//
// Symbol.keyFor(sym)：按 symbol data 指针反查 key；非 symbol 或未登记 → undefined。

Value* Context::symbolFor(std::string_view key) {
    std::string k(key);
    auto it = symbolRegistry_.find(k);
    if (it != symbolRegistry_.end()) return it->second;

    // 未登记：创建新 symbol（description = key）并挂 global 保活
    Value* sym = createSymbol(k);
    if (sym == oomValue_) return sym;
    static_cast<SymbolData*>(sym->data())->registered = true;
    global_->add(sym);
    symbolRegistry_.emplace(k, sym);
    symbolRegistryReverse_.emplace(sym->data(), k);
    return sym;
}

Value* Context::symbolKeyFor(Value* sym) {
    if (sym->type()->kind() != TypeKind::Symbol) return createUndefined();
    auto it = symbolRegistryReverse_.find(sym->data());
    if (it == symbolRegistryReverse_.end()) return createUndefined();
    return createString(it->second);
}

// —— 运算代理（纯代理，ADR-016 §4）——
// ctx->add(a,b) → a->type()->add(this, a, b)，Context 不持协商规则表。

Value* Context::add(Value* a, Value* b) {
    return a->type()->add(this, a, b);
}

Value* Context::sub(Value* a, Value* b) {
    return a->type()->sub(this, a, b);
}

Value* Context::mul(Value* a, Value* b) {
    return a->type()->mul(this, a, b);
}

Value* Context::div(Value* a, Value* b) {
    return a->type()->div(this, a, b);
}

Value* Context::toString(Value* self) {
    return self->type()->toString(this, self);
}

// —— 函数调用（ADR-022）——

Value** Context::materializeArgs(size_t argc, Value* argv[], Value** small,
                                 std::vector<Value*>& heap, bool& need) {
    need = false;
    if (argv == nullptr) return argv;
    for (size_t i = 0; i < argc; ++i) {
        if (argv[i] != nullptr && argv[i]->immediate()) {
            need = true;
            break;
        }
    }
    if (!need) return argv;
    Value** dst = small;
    if (argc > kInlineArgCount) {
        heap.resize(argc);
        dst = heap.data();
    }
    for (size_t i = 0; i < argc; ++i) {
        dst[i] = materialize(argv[i]);
        if (dst[i] != nullptr) dst[i]->pinRefInc();
    }
    return dst;
}

void Context::unpinArgs(size_t argc, Value** args) {
    for (size_t i = 0; i < argc; ++i) {
        if (args[i] != nullptr) args[i]->pinRefDec();
    }
}

Scope* Context::currentClosureScope() const {
    if (currentFunction_ == nullptr ||
        currentFunction_->type()->kind() != TypeKind::Function) {
        return nullptr;
    }
    return static_cast<FunctionData*>(currentFunction_->data())->closureScope;
}

void Context::noteReturnRoot(Value* v, Scope* scope) {
    pendingReturnValue_ = v;
    pendingReturnScope_ = scope;
}

void Context::takeReturnRoot(Value* v) {
    // 只摘除最近一次 invoke 登记的那一个（add 与 removeLast 成对）。
    // 非末尾（极少见：登记后同作用域又有 add）则保留，安全优先。
    if (v == nullptr || v != pendingReturnValue_) return;
    if (pendingReturnScope_ != nullptr) pendingReturnScope_->removeLast(v);
    pendingReturnValue_ = nullptr;
    pendingReturnScope_ = nullptr;
}

Value* Context::call(Value* fn, Value* thisArg, size_t argc, Value* argv[]) {
    // thisArg 也会被被调方写入函数环境（setThis），须物化并临时钉住（ADR-068）。
    bool pinThis = thisArg != nullptr && thisArg->immediate();
    if (pinThis) {
        thisArg = materialize(thisArg);
        if (thisArg != nullptr) thisArg->pinRefInc();
    }
    Value* small[kInlineArgCount];
    std::vector<Value*> heap;
    bool need = false;
    Value** args = materializeArgs(argc, argv, small, heap, need);
    Value* r = fn->type()->call(this, fn, thisArg, argc, args);
    if (need) unpinArgs(argc, args);
    if (pinThis && thisArg != nullptr) thisArg->pinRefDec();
    return r;
}

Value* Context::construct(Value* fn, size_t argc, Value* argv[]) {
    return construct(fn, fn, argc, argv);
}

Value* Context::construct(Value* fn, Value* newTarget, size_t argc, Value* argv[]) {
    // new.target 是构造期的 Context 级动态值：保存/恢复，嵌套构造不串。
    Value* saved = newTarget_;
    newTarget_ = newTarget != nullptr ? newTarget : fn;
    Value* small[kInlineArgCount];
    std::vector<Value*> heap;
    bool need = false;
    Value** args = materializeArgs(argc, argv, small, heap, need);
    Value* r = fn->type()->construct(this, fn, argc, args);
    if (need) unpinArgs(argc, args);
    // 原生构造器按 NewTarget.prototype 决定实例原型（§10.1.13
    // OrdinaryCreateFromConstructor 的子类化效果）。脚本构造器已在自身
    // 构造逻辑中处理 new.target，且可能显式返回对象，故不在此改写。
    if (r != nullptr && !detail::isErrorValue(r) && newTarget_ != fn &&
        detail::isObjectKind(r->type()->kind()) &&
        fn->type()->kind() == TypeKind::Function) {
        auto* fd = static_cast<FunctionData*>(fn->data());
        if (!fd->isScript && fd->boundTarget == nullptr) {
            Value* proto = getProperty(newTarget_, "prototype");
            if (detail::isErrorValue(proto)) {
                // GetPrototypeFromConstructor 的 abrupt 必须透传。
                r = proto;
            } else if (detail::isObjectKind(proto->type()->kind())) {
                Value* set = setPrototype(r, proto);
                if (detail::isErrorValue(set)) r = set;
            }
        }
    }
    // 构造返回的对象归属调用方作用域：class 派生构造的 this 由 super() 在
    // 内层 execScope 创建，若只返回裸指针，外层 execScope pop 后会被 GC 回收。
    if (r != nullptr && detail::isObjectKind(r->type()->kind()) && current_ != nullptr) {
        current_->add(r);
    }
    newTarget_ = saved;
    return r;
}

Value* Context::constructSuper(Value* superCtor, Value* newTarget, size_t argc,
                               Value* argv[]) {
    if (superCtor == nullptr || superCtor->type()->kind() == TypeKind::Null ||
        superCtor->type()->kind() == TypeKind::Undefined) {
        return detail::typeError(this, "Super constructor null is not a constructor");
    }
    // GetThisEnvironment：跳过箭头函数的词法 this 环境，落到外层非箭头
    // 函数环境（§9.4.2）。箭头 super() 的 BindThisValue 必须写回构造器。
    Scope* env = currentFunctionEnv_;
    while (env != nullptr && (!env->hasOwnThis() || env->lexicalThis())) {
        env = env->parent();
    }
    // §13.3.7.1：先 Construct 父构造器，再 BindThisValue；重复 super() 的
    // ReferenceError 发生在父构造器已经执行之后。
    Value* obj = construct(superCtor, newTarget, argc, argv);
    if (detail::isErrorValue(obj)) return obj;
    if (!detail::isObjectKind(obj->type()->kind())) {
        return detail::typeError(this, "Super constructor must return an object");
    }
    if (env == nullptr) {
        return detail::referenceError(
            this, "Super constructor may only be called once");
    }
    Value* current = env->thisValue();
    if (current != nullptr &&
        current->type()->kind() != TypeKind::Uninitialized) {
        return detail::referenceError(
            this, "Super constructor may only be called once");
    }
    env->setThis(obj);
    return obj;
}

Value* Context::getThis() {
    Scope* env = currentFunctionEnv_;
    Value* v = env != nullptr ? env->lookupThis() : nullptr;
    if (v == nullptr || v->type()->kind() == TypeKind::Uninitialized) {
        return detail::referenceError(
            this, "Must call super constructor before accessing 'this'");
    }
    return v;
}

void Context::initializeThis(Value* value) {
    if (currentFunctionEnv_ != nullptr) currentFunctionEnv_->setThis(value);
}

bool Context::isThisInitialized() {
    Scope* env = currentFunctionEnv_;
    Value* v = env != nullptr ? env->lookupThis() : nullptr;
    return v != nullptr && v->type()->kind() != TypeKind::Uninitialized;
}

Value* Context::getSuperProperty(Value* homeObject, Value* key, Value* receiver) {
    Value* base = getPrototype(homeObject);
    if (base == nullptr || base->type()->kind() == TypeKind::Null ||
        base->type()->kind() == TypeKind::Undefined) {
        return detail::typeError(this, "Cannot read properties of null (reading 'super')");
    }
    return getPropertyWithReceiver(this, base, key, receiver);
}

Value* Context::getSuperPropertyFromBase(Value* base, Value* key,
                                         Value* receiver) {
    return getPropertyWithReceiver(this, base, key, receiver);
}

Value* Context::setSuperPropertyFromBase(Value* base, Value* key, Value* value,
                                         Value* receiver) {
    return setPropertyWithReceiver(this, base, key, value, receiver);
}

Value* Context::setSuperProperty(Value* homeObject, Value* key, Value* value,
                                 Value* receiver) {
    Value* base = getPrototype(homeObject);
    if (base == nullptr || base->type()->kind() == TypeKind::Null ||
        base->type()->kind() == TypeKind::Undefined) {
        return detail::typeError(this, "Cannot set properties of null (setting 'super')");
    }
    return setPropertyWithReceiver(this, base, key, value, receiver);
}

namespace {

// class 构造器 → ClassData；非 class 返回 nullptr。
ClassData* classDataOf(Value* v) {
    if (v == nullptr || v->type()->kind() != TypeKind::Function) return nullptr;
    auto* d = static_cast<FunctionData*>(v->data());
    return d->isClassConstructor ? static_cast<ClassData*>(d) : nullptr;
}

// class 构造器或 class 成员（方法/字段初始化器）→ ClassData。
ClassData* classDataOfMember(Value* v) {
    if (ClassData* cd = classDataOf(v)) return cd;
    if (v != nullptr && v->type()->kind() == TypeKind::Function) {
        auto* d = static_cast<FunctionData*>(v->data());
        return classDataOf(d->ownerClass);
    }
    return nullptr;
}

// 对象的私有槽表；非对象返回 nullptr。所有对象负载都继承 ObjectData，
// 因此普通对象、函数、内建 exotic 都可承载私有槽（ADR-047 §5）。
PrivateSlots* privateSlotsOf(Value* v) {
    if (v == nullptr || !detail::isObjectKind(v->type()->kind())) return nullptr;
    return &static_cast<ObjectData*>(v->data())->slots;
}

PrivateSlot* findPrivateSlot(PrivateSlots* slots, PrivateName* name) {
    if (slots == nullptr || name == nullptr) return nullptr;
    for (PrivateSlot& s : *slots) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

Value* privateMemberError(IContext* ctx, PrivateName* name, const char* what) {
    std::string msg = "Cannot ";
    msg += what;
    msg += " private member #";
    msg += name != nullptr ? name->description : std::string();
    return detail::typeError(ctx, msg);
}

}  // namespace

void Context::addInstanceField(Value* classCtor, Value* key, Value* initializer) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr) return;
    // 字段初始化器是 class 作用域内的函数：私有名/super 都按本 class 解析。
    if (initializer != nullptr &&
        initializer->type()->kind() == TypeKind::Function) {
        auto* d = static_cast<FunctionData*>(initializer->data());
        if (d->ownerClass == nullptr) d->ownerClass = classCtor;
        // 字段初始化器的 [[HomeObject]] 是 class 原型（§15.7.10 DefineField），
        // 供初始化器内箭头函数的 super 解析。
        if (d->homeObject == nullptr) {
            Value* proto = getProperty(classCtor, "prototype");
            if (!detail::isErrorValue(proto)) d->homeObject = proto;
        }
    }
    InstanceElement e;
    e.kind = InstanceElement::Kind::PublicField;
    // 计算键来自 class 求值期的临时绑定，class 作用域弹出后即失效；
    // 实例字段在构造期才使用键，须存 data-owned 副本（ADR-065 §4）。
    e.key = copyForStorage(key);
    if (e.key == nullptr) return;
    e.initializer = initializer;
    cd->instanceElements.push_back(e);
}

void Context::addClassInitializer(Value* classCtor, Value* initializer) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr) return;
    cd->classInitializers.push_back(initializer);
}

Value* Context::initializeInstanceElements(Value* instance, Value* classCtor) {
    if (instance == nullptr || !detail::isObjectKind(instance->type()->kind())) {
        return detail::typeError(this, "instance elements initialization on non-object");
    }
    // 箭头 super()：实例元素属于词法外层的构造器类，而非箭头自身。
    if (classCtor != nullptr && classCtor->type()->kind() == TypeKind::Function) {
        auto* fd = static_cast<FunctionData*>(classCtor->data());
        if (fd->isArrow && fd->outerOwnerClass != nullptr) {
            classCtor = fd->outerOwnerClass;
        }
    }
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr) {
        return detail::typeError(this, "instance elements initialization on non-class");
    }
    PrivateSlots* slots = privateSlotsOf(instance);
    if (slots == nullptr) {
        return detail::typeError(this, "instance elements initialization on non-object");
    }

    // 1. 先给私有方法/访问器加 brand（ES2024 §10.2.1.2），与字段声明顺序无关。
    // PrivateMethodOrAccessorAdd：对象不可扩展或同名元素已存在时抛 TypeError。
    for (const PrivateElement& e : cd->privateElements) {
        Value* ext = instance->type()->isExtensible(this, instance);
        if (detail::isErrorValue(ext)) return ext;
        if (!detail::toBoolean(ext)) {
            return detail::typeError(
                this, "Cannot add private method to non-extensible object");
        }
        if (findPrivateSlot(slots, e.name) != nullptr) {
            return detail::typeError(this,
                                     "Private method already initialized");
        }
        ::neo::core::retainPrivateName(e.name);
        slots->push_back({e.name, nullptr});
    }

    // 2. public/private 字段按源码声明顺序交错初始化。
    for (const InstanceElement& elem : cd->instanceElements) {
        Value* value = createUndefined();
        if (elem.initializer != nullptr) {
            value = call(elem.initializer, instance, 0, nullptr);
            if (detail::isErrorValue(value)) return value;
        }
        if (elem.kind == InstanceElement::Kind::PublicField) {
            Value* r = defineProperty(instance, elem.key, value, true, true, true);
            if (detail::isErrorValue(r)) return r;
            for (Value* extra : elem.extraInitializers) {
                Value* er = call(extra, instance, 0, nullptr);
                if (detail::isErrorValue(er)) return er;
            }
        } else {
            // PrivateFieldAdd：不可扩展或同名槽已存在时抛 TypeError。
            Value* ext = instance->type()->isExtensible(this, instance);
            if (detail::isErrorValue(ext)) return ext;
            if (!detail::toBoolean(ext)) {
                return detail::typeError(
                    this, "Cannot add private field to non-extensible object");
            }
            // 方法 brand 槽值为 nullptr，与同名字段（非法语法，但 native class
            // 注册 API 允许）共存；只有已写入值的槽才算重复初始化。
            PrivateSlot* existing = findPrivateSlot(slots, elem.name);
            if (existing != nullptr && existing->value != nullptr) {
                return detail::typeError(this,
                                         "Private field already initialized");
            }
            // scope→data 跨域：私有槽值存 data-owned 副本（ADR-065 §4）。
            Value* stored = copyForStorage(value);
            if (stored == oomValue_) return stored;
            if (existing != nullptr) {
                existing->value = stored;
            } else {
                ::neo::core::retainPrivateName(elem.name);
                slots->push_back({elem.name, stored});
            }
        }
    }

    // 3. 装饰器 addInitializer 回调在字段之后执行。
    for (Value* init : cd->classInitializers) {
        Value* r = call(init, instance, 0, nullptr);
        if (detail::isErrorValue(r)) return r;
    }
    return createUndefined();
}

// —— 私有字段/方法/访问器（ADR-047 §5）——

PrivateName* Context::createPrivateName(std::string_view description) {
    return ::neo::core::createPrivateName(description);
}

void Context::retainPrivateName(PrivateName* name) {
    ::neo::core::retainPrivateName(name);
}

void Context::releasePrivateName(PrivateName* name) {
    ::neo::core::releasePrivateName(name);
}

void Context::addPrivateField(Value* classCtor, PrivateName* name, Value* initializer) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr || name == nullptr) return;
    ::neo::core::retainPrivateName(name);
    if (initializer != nullptr &&
        initializer->type()->kind() == TypeKind::Function) {
        auto* d = static_cast<FunctionData*>(initializer->data());
        if (d->ownerClass == nullptr) d->ownerClass = classCtor;
        if (d->homeObject == nullptr) {
            Value* proto = getProperty(classCtor, "prototype");
            if (!detail::isErrorValue(proto)) d->homeObject = proto;
        }
    }
    InstanceElement e;
    e.kind = InstanceElement::Kind::PrivateField;
    e.name = name;
    e.initializer = initializer;
    cd->instanceElements.push_back(e);
}

void Context::addStaticPrivateField(Value* classCtor, PrivateName* name,
                                    Value* initializer) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr || name == nullptr) return;
    ::neo::core::retainPrivateName(name);
    if (initializer != nullptr &&
        initializer->type()->kind() == TypeKind::Function) {
        auto* d = static_cast<FunctionData*>(initializer->data());
        if (d->ownerClass == nullptr) d->ownerClass = classCtor;
        if (d->homeObject == nullptr) d->homeObject = classCtor;
    }
    cd->staticPrivateFields.push_back({name, initializer});
}

void Context::addPrivateMethod(Value* classCtor, PrivateName* name, Value* method) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr || name == nullptr) return;
    ::neo::core::retainPrivateName(name);
    PrivateElement e;
    e.name = name;
    e.kind = PrivateElement::Kind::Method;
    e.method = method;
    cd->privateElements.push_back(e);
}

void Context::addPrivateAccessor(Value* classCtor, PrivateName* name, Value* getter,
                                 Value* setter) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr || name == nullptr) return;
    ::neo::core::retainPrivateName(name);
    PrivateElement e;
    e.name = name;
    e.kind = PrivateElement::Kind::Accessor;
    e.getter = getter;
    e.setter = setter;
    cd->privateElements.push_back(e);
}

void Context::addStaticPrivateMethod(Value* classCtor, PrivateName* name, Value* method) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr || name == nullptr) return;
    ::neo::core::retainPrivateName(name);
    PrivateElement e;
    e.name = name;
    e.kind = PrivateElement::Kind::Method;
    e.method = method;
    cd->staticPrivateElements.push_back(e);
    // 静态私有方法在声明位置即挂 brand，后续静态字段初始化器可访问；
    // 声明之前访问则 brand 尚不存在，符合求值顺序。
    if (findPrivateSlot(&cd->slots, name) == nullptr) {
        ::neo::core::retainPrivateName(name);
        cd->slots.push_back({name, nullptr});
    }
}

void Context::addStaticPrivateAccessor(Value* classCtor, PrivateName* name, Value* getter,
                                       Value* setter) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr || name == nullptr) return;
    ::neo::core::retainPrivateName(name);
    PrivateElement e;
    e.name = name;
    e.kind = PrivateElement::Kind::Accessor;
    e.getter = getter;
    e.setter = setter;
    cd->staticPrivateElements.push_back(e);
    if (findPrivateSlot(&cd->slots, name) == nullptr) {
        ::neo::core::retainPrivateName(name);
        cd->slots.push_back({name, nullptr});
    }
}

Value* Context::initializeStaticPrivateField(Value* classCtor, PrivateName* name) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr) {
        return detail::typeError(this, "static private field initialization on non-class");
    }
    const PrivateFieldDef* def = nullptr;
    for (const PrivateFieldDef& f : cd->staticPrivateFields) {
        if (f.name == name) {
            def = &f;
            break;
        }
    }
    if (def == nullptr) {
        return privateMemberError(this, name, "initialize");
    }
    Value* value = createUndefined();
    if (def->initializer != nullptr) {
        value = call(def->initializer, classCtor, 0, nullptr);
        if (detail::isErrorValue(value)) return value;
    }
    // PrivateFieldAdd：不可扩展或同名槽已存在时抛 TypeError。
    Value* ext = classCtor->type()->isExtensible(this, classCtor);
    if (detail::isErrorValue(ext)) return ext;
    if (!detail::toBoolean(ext)) {
        return detail::typeError(
            this, "Cannot add private field to non-extensible object");
    }
    PrivateSlot* existing = findPrivateSlot(&cd->slots, name);
    if (existing != nullptr && existing->value != nullptr) {
        return detail::typeError(this, "Private field already initialized");
    }
    // scope→data 跨域：私有槽值存 data-owned 副本（ADR-065 §4）。
    Value* stored = copyForStorage(value);
    if (stored == oomValue_) return stored;
    if (existing != nullptr) {
        existing->value = stored;
    } else {
        ::neo::core::retainPrivateName(name);
        cd->slots.push_back({name, stored});
    }
    return createUndefined();
}

Value* Context::initializeStaticPrivateElements(Value* classCtor) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr) {
        return detail::typeError(this, "static private elements initialization on non-class");
    }
    // 静态方法/访问器的 brand 已在 add* 时挂上；这里兜底处理手工构造的 ClassData。
    for (const PrivateElement& e : cd->staticPrivateElements) {
        if (findPrivateSlot(&cd->slots, e.name) != nullptr) continue;
        ::neo::core::retainPrivateName(e.name);
        cd->slots.push_back({e.name, nullptr});
    }
    for (const PrivateFieldDef& f : cd->staticPrivateFields) {
        PrivateSlot* slot = findPrivateSlot(&cd->slots, f.name);
        if (slot != nullptr && slot->value != nullptr) continue;  // 已按位置初始化
        Value* r = initializeStaticPrivateField(classCtor, f.name);
        if (detail::isErrorValue(r)) return r;
    }
    return createUndefined();
}

Value* Context::getPrivate(Value* obj, PrivateName* name) {
    PrivateSlot* slot = findPrivateSlot(privateSlotsOf(obj), name);
    if (slot == nullptr) return privateMemberError(this, name, "read");
    if (slot->value == nullptr) {
        return privateMemberError(this, name, "read non-field");
    }
    return slot->value;
}

Value* Context::setPrivate(Value* obj, PrivateName* name, Value* value) {
    PrivateSlot* slot = findPrivateSlot(privateSlotsOf(obj), name);
    if (slot == nullptr) return privateMemberError(this, name, "write");
    if (slot->value == nullptr) {
        return privateMemberError(this, name, "write non-field");
    }
    // scope→data 跨域：私有槽值存 data-owned 副本（ADR-065 §4）。
    Value* stored = copyForStorage(value);
    if (stored == oomValue_) return stored;
    slot->value = stored;
    return createUndefined();
}

Value* Context::privateIn(Value* obj, PrivateName* name) {
    if (obj == nullptr || !detail::isObjectKind(obj->type()->kind())) {
        return detail::typeError(
            this, "Cannot use 'in' operator to search for a private name in a non-object");
    }
    return createBoolean(hasPrivate(obj, name));
}

bool Context::hasPrivate(Value* obj, PrivateName* name) {
    return findPrivateSlot(privateSlotsOf(obj), name) != nullptr;
}

namespace {

const PrivateElement* findPrivateElement(const std::vector<PrivateElement>& elements,
                                         PrivateName* name) {
    for (const PrivateElement& e : elements) {
        if (e.name == name) return &e;
    }
    return nullptr;
}

Value* privateElementAccess(IContext* ctx, Value* obj, PrivateName* name,
                            const PrivateElement* e, int which) {
    std::string desc = name != nullptr ? name->description : std::string();
    if (e == nullptr) {
        return detail::typeError(ctx, "Private member #" + desc + " is not defined");
    }
    if (!ctx->hasPrivate(obj, name)) {
        return privateMemberError(ctx, name, "read");
    }
    if (which == 0) {
        if (e->kind != PrivateElement::Kind::Method) {
            return detail::typeError(ctx,
                                     "Private member #" + desc + " is not a method");
        }
        return e->method != nullptr ? e->method : ctx->createUndefined();
    }
    if (e->kind != PrivateElement::Kind::Accessor) {
        return detail::typeError(ctx,
                                 "Private member #" + desc + " is not an accessor");
    }
    Value* v = which == 1 ? e->getter : e->setter;
    if (v == nullptr) {
        return detail::typeError(
            ctx, "Private accessor #" + desc +
                     (which == 1 ? " has no getter" : " has no setter"));
    }
    return v;
}

}  // namespace

namespace {

// obj 是 class 构造器本身时表示静态私有访问。
const PrivateElement* lookupPrivateElement(ClassData* cd, Value* /*classCtor*/,
                                           Value* obj, PrivateName* name) {
    if (cd == nullptr) return nullptr;
    // class 绑定与定义时的构造器可能是不同 Value（initialize 会克隆槽位），
    // 因此按 ClassData 身份判断是否为静态访问。
    const auto& elements =
        classDataOf(obj) == cd ? cd->staticPrivateElements : cd->privateElements;
    return findPrivateElement(elements, name);
}

}  // namespace

namespace {
// classCtor 可以是构造器本身或 class 成员函数；统一取真正的构造器。
// 私有元素所属的 class：从函数所属 class 起沿定义点外层 class 链查找
// （内部函数/嵌套 class 可访问外层 class 的私有方法/访问器）。
struct PrivateOwner {
    ClassData* cd = nullptr;
    Value* ctor = nullptr;
};

PrivateOwner findPrivateOwner(Value* classCtor, PrivateName* name) {
    Value* cls = nullptr;
    if (classCtor != nullptr && classCtor->type()->kind() == TypeKind::Function) {
        auto* d = static_cast<FunctionData*>(classCtor->data());
        if (d->isClassConstructor) {
            cls = classCtor;
        } else {
            cls = d->ownerClass != nullptr ? d->ownerClass : d->outerOwnerClass;
        }
    }
    while (cls != nullptr) {
        ClassData* cd = classDataOfMember(cls);
        if (cd != nullptr &&
            (findPrivateElement(cd->privateElements, name) != nullptr ||
             findPrivateElement(cd->staticPrivateElements, name) != nullptr)) {
            return {cd, cls};
        }
        if (cls->type()->kind() != TypeKind::Function) break;
        cls = static_cast<FunctionData*>(cls->data())->outerOwnerClass;
    }
    return {};
}
}  // namespace

Value* Context::getPrivateMethod(Value* classCtor, Value* obj, PrivateName* name) {
    PrivateOwner owner = findPrivateOwner(classCtor, name);
    return privateElementAccess(this, obj, name,
                                lookupPrivateElement(owner.cd, owner.ctor, obj, name), 0);
}

Value* Context::getPrivateGetter(Value* classCtor, Value* obj, PrivateName* name) {
    PrivateOwner owner = findPrivateOwner(classCtor, name);
    return privateElementAccess(this, obj, name,
                                lookupPrivateElement(owner.cd, owner.ctor, obj, name), 1);
}

Value* Context::getPrivateSetter(Value* classCtor, Value* obj, PrivateName* name) {
    PrivateOwner owner = findPrivateOwner(classCtor, name);
    return privateElementAccess(this, obj, name,
                                lookupPrivateElement(owner.cd, owner.ctor, obj, name), 2);
}

void Context::setFunctionClassConstructor(Value* fn, bool isDerived, Value* superCtor) {
    if (fn == nullptr || fn->type()->kind() != TypeKind::Function) return;
    auto* d = static_cast<FunctionData*>(fn->data());
    // 只有创建时用 FunctionCreateOptions.isClassConstructor 分配了 ClassData 才可更新。
    if (!d->isClassConstructor) return;
    auto* cd = static_cast<ClassData*>(d);
    cd->isDerived = isDerived;
    cd->superConstructor = superCtor;
}

// —— native class 注册（ADR-047 扩展库）——

namespace {

// base 类未提供构造体时的默认实现：只初始化实例字段。
Value* defaultNativeClassCtor(IContext* ctx, Value* self, size_t, Value*[]) {
    return ctx->initializeInstanceElements(self, ctx->currentFunction());
}

// 创建 class 方法：不可构造、无 prototype、带 homeObject/ownerClass。
Value* createNativeMethod(IContext* ctx, NativeFn fn, size_t length, Value* homeObject,
                          Value* ownerClass) {
    FunctionCreateOptions o;
    o.constructible = false;
    o.hasPrototypeProperty = false;
    o.homeObject = homeObject;
    o.ownerClass = ownerClass;
    return ctx->createNativeFunction(fn, length, {}, o);
}

// 创建字段初始化函数（nullptr 表示无初始化器，返回 nullptr）。
Value* createNativeFieldInitializer(IContext* ctx, NativeFn fn, Value* homeObject,
                                    Value* ownerClass) {
    if (fn == nullptr) return nullptr;
    FunctionCreateOptions o;
    o.constructible = false;
    o.hasPrototypeProperty = false;
    o.homeObject = homeObject;
    o.ownerClass = ownerClass;
    return ctx->createNativeFunction(fn, 0, {}, o);
}

}  // namespace

Value* Context::registerClass(const NativeClassDef& def) {
    const bool derived = def.superCtor != nullptr;
    const bool nullSuper =
        derived && def.superCtor->type()->kind() == TypeKind::Null;
    if (derived && def.constructor == nullptr) {
        return detail::typeError(this, "derived native class requires a constructor");
    }

    Value* proto = createObject();
    if (proto == oomValue_) return proto;
    PinGuard pinProto(proto);

    FunctionCreateOptions opts;
    opts.isClassConstructor = true;
    opts.isDerived = derived;
    opts.hasPrototypeProperty = false;
    opts.superConstructor = def.superCtor;
    opts.homeObject = proto;
    NativeFn body = def.constructor != nullptr ? def.constructor : defaultNativeClassCtor;
    Value* ctor = createNativeFunction(body, def.length, {}, opts);
    if (ctor == oomValue_) return ctor;
    PinGuard pinCtor(ctor);
    static_cast<FunctionData*>(ctor->data())->ownerClass = ctor;

    Value* r = defineProperty(ctor, "prototype", proto, false, false, false);
    if (detail::isErrorValue(r)) return r;
    r = defineProperty(proto, "constructor", ctor, true, false, true);
    if (detail::isErrorValue(r)) return r;

    if (derived) {
        if (nullSuper) {
            // class extends null：prototype 链终点为 null，构造器继承 Function.prototype。
            r = setPrototype(proto, def.superCtor);
            if (detail::isErrorValue(r)) return r;
            if (functionPrototype_ != nullptr) {
                r = setPrototype(ctor, functionPrototype_);
                if (detail::isErrorValue(r)) return r;
            }
        } else {
            // ES2024 §15.7.14：superclass 必须可构造，且其 prototype 须为对象或 null。
            if (!detail::isConstructor(def.superCtor)) {
                return detail::typeError(this, "Class extends value is not a constructor");
            }
            Value* superProto = getProperty(def.superCtor, "prototype");
            if (detail::isErrorValue(superProto)) return superProto;
            TypeKind spk = superProto->type()->kind();
            if (spk != TypeKind::Null && !detail::isObjectKind(spk)) {
                return detail::typeError(
                    this, "Class extends value does not have valid prototype property");
            }
            r = setPrototype(proto, superProto);
            if (detail::isErrorValue(r)) return r;
            r = setPrototype(ctor, def.superCtor);
            if (detail::isErrorValue(r)) return r;
        }
    }
    setFunctionName(ctor, def.name);

    // —— public 实例方法 ——
    for (const NativeClassMethod& m : def.methods) {
        if (m.fn == nullptr) return detail::typeError(this, "class method has no function");
        Value* fn = createNativeMethod(this, m.fn, m.length, proto, ctor);
        if (fn == oomValue_) return fn;
        r = defineProperty(proto, m.name, fn, true, false, true);
        if (detail::isErrorValue(r)) return r;
    }
    // —— public 静态方法 ——
    for (const NativeClassMethod& m : def.staticMethods) {
        if (m.fn == nullptr) return detail::typeError(this, "class method has no function");
        Value* fn = createNativeMethod(this, m.fn, m.length, ctor, ctor);
        if (fn == oomValue_) return fn;
        r = defineProperty(ctor, m.name, fn, true, false, true);
        if (detail::isErrorValue(r)) return r;
    }

    // —— public 实例字段 ——
    for (const NativeClassField& f : def.fields) {
        Value* init = createNativeFieldInitializer(this, f.initializer, proto, ctor);
        if (f.initializer != nullptr && init == oomValue_) return init;
        addInstanceField(ctor, createString(f.name), init);
    }
    // —— public 静态字段：定义时立即求值（this = 构造器）——
    for (const NativeClassField& f : def.staticFields) {
        Value* value = createUndefined();
        if (f.initializer != nullptr) {
            Value* init = createNativeFieldInitializer(this, f.initializer, ctor, ctor);
            if (init == oomValue_) return init;
            value = call(init, ctor, 0, nullptr);
            if (detail::isErrorValue(value)) return value;
        }
        r = defineProperty(ctor, f.name, value, true, true, true);
        if (detail::isErrorValue(r)) return r;
    }

    // —— 私有实例字段 ——
    for (const NativeClassPrivateField& f : def.privateFields) {
        Value* init = createNativeFieldInitializer(this, f.initializer, proto, ctor);
        if (f.initializer != nullptr && init == oomValue_) return init;
        addPrivateField(ctor, f.name, init);
    }
    // —— 私有静态字段：按声明顺序立即初始化 ——
    for (const NativeClassPrivateField& f : def.staticPrivateFields) {
        Value* init = createNativeFieldInitializer(this, f.initializer, ctor, ctor);
        if (f.initializer != nullptr && init == oomValue_) return init;
        addStaticPrivateField(ctor, f.name, init);
        r = initializeStaticPrivateField(ctor, f.name);
        if (detail::isErrorValue(r)) return r;
    }

    // —— 私有实例方法/访问器 ——
    for (const NativeClassPrivateMethod& m : def.privateMethods) {
        if (m.fn == nullptr) return detail::typeError(this, "private method has no function");
        Value* fn = createNativeMethod(this, m.fn, 0, proto, ctor);
        if (fn == oomValue_) return fn;
        addPrivateMethod(ctor, m.name, fn);
    }
    for (const NativeClassPrivateAccessor& a : def.privateAccessors) {
        Value* getter =
            a.getter != nullptr ? createNativeMethod(this, a.getter, 0, proto, ctor) : nullptr;
        if (a.getter != nullptr && getter == oomValue_) return getter;
        Value* setter =
            a.setter != nullptr ? createNativeMethod(this, a.setter, 0, proto, ctor) : nullptr;
        if (a.setter != nullptr && setter == oomValue_) return setter;
        addPrivateAccessor(ctor, a.name, getter, setter);
    }

    // —— 私有静态方法/访问器（add* 时即挂 brand）——
    for (const NativeClassPrivateMethod& m : def.staticPrivateMethods) {
        if (m.fn == nullptr) return detail::typeError(this, "private method has no function");
        Value* fn = createNativeMethod(this, m.fn, 0, ctor, ctor);
        if (fn == oomValue_) return fn;
        addStaticPrivateMethod(ctor, m.name, fn);
    }
    for (const NativeClassPrivateAccessor& a : def.staticPrivateAccessors) {
        Value* getter =
            a.getter != nullptr ? createNativeMethod(this, a.getter, 0, ctor, ctor) : nullptr;
        if (a.getter != nullptr && getter == oomValue_) return getter;
        Value* setter =
            a.setter != nullptr ? createNativeMethod(this, a.setter, 0, ctor, ctor) : nullptr;
        if (a.setter != nullptr && setter == oomValue_) return setter;
        addStaticPrivateAccessor(ctor, a.name, getter, setter);
    }

    return ctor;
}

Value* Context::classSuperConstructor(Value* classCtor) {
    // 箭头函数自身不是 class 成员：super() 的 GetSuperConstructor 作用于
    // 词法外层构造器，故改用定义点继承的 ownerClass。
    if (classCtor != nullptr && classCtor->type()->kind() == TypeKind::Function) {
        auto* d = static_cast<FunctionData*>(classCtor->data());
        if (d->isArrow && d->outerOwnerClass != nullptr) {
            classCtor = d->outerOwnerClass;
        }
    }
    ClassData* cd = classDataOfMember(classCtor);
    if (cd == nullptr) return nullptr;
    // GetSuperConstructor 取活动函数的 [[Prototype]]（动态，可被
    // Object.setPrototypeOf 改变），而不是 extends 子句的缓存值。
    return getPrototype(classCtor);
}

Value* Context::resolveWithObject(std::string_view name) {
    // 闭包捕获的 with 属性存在 closureScope 的 withBindings_ 中，动态
    // WithScope 也可能不在当前执行链上；统一走 getWithBindingChain
    // （它同时处理直接绑定遮蔽与 @@unscopables）。
    Value* withObject = nullptr;
    Value* withKey = nullptr;
    if (current()->getWithBindingChain(name, withObject, withKey)) {
        return withObject;
    }
    return nullptr;
}

PrivateName* Context::resolvePrivateName(Value* fn,
                                         std::string_view description) {
    Value* cls = nullptr;
    if (fn != nullptr && fn->type()->kind() == TypeKind::Function) {
        auto* d = static_cast<FunctionData*>(fn->data());
        cls = d->ownerClass != nullptr ? d->ownerClass : d->outerOwnerClass;
    }
    while (cls != nullptr) {
        PrivateName* name = classPrivateName(cls, description);
        if (name != nullptr) return name;
        if (cls->type()->kind() != TypeKind::Function) break;
        cls = static_cast<FunctionData*>(cls->data())->outerOwnerClass;
    }
    return nullptr;
}

PrivateName* Context::classPrivateName(Value* classCtor, std::string_view description) {
    ClassData* cd = classDataOfMember(classCtor);
    if (cd == nullptr) return nullptr;
    auto matches = [&](PrivateName* n) {
        return n != nullptr && n->description == description;
    };
    for (const InstanceElement& e : cd->instanceElements) {
        if (e.kind == InstanceElement::Kind::PrivateField && matches(e.name)) return e.name;
    }
    for (const PrivateFieldDef& f : cd->staticPrivateFields) {
        if (matches(f.name)) return f.name;
    }
    for (const PrivateElement& e : cd->privateElements) {
        if (matches(e.name)) return e.name;
    }
    for (const PrivateElement& e : cd->staticPrivateElements) {
        if (matches(e.name)) return e.name;
    }
    return nullptr;
}

PrivateName* Context::ensureClassPrivateName(Value* classCtor,
                                             std::string_view description) {
    if (PrivateName* existing = classPrivateName(classCtor, description)) {
        retainPrivateName(existing);
        return existing;
    }
    return createPrivateName(description);
}

void Context::definePrivateElement(Value* classCtor, PrivateName* name,
                                   Value* fn, bool isStatic, uint32_t kind) {
    ClassData* cd = classDataOf(classCtor);
    if (cd == nullptr || name == nullptr || fn == nullptr) return;

    if (fn->type()->kind() == TypeKind::Function) {
        auto* d = static_cast<FunctionData*>(fn->data());
        d->ownerClass = classCtor;
        d->constructible = false;
        if (!isStatic) {
            d->homeObject = getProperty(classCtor, "prototype");
        } else {
            d->homeObject = classCtor;
        }
    }

    std::vector<PrivateElement>& elements =
        isStatic ? cd->staticPrivateElements : cd->privateElements;
    if (kind == 0) {
        if (isStatic) {
            addStaticPrivateMethod(classCtor, name, fn);
        } else {
            addPrivateMethod(classCtor, name, fn);
        }
        return;
    }

    for (PrivateElement& e : elements) {
        if (e.name != name || e.kind != PrivateElement::Kind::Accessor) continue;
        if (kind == 1) {
            e.getter = fn;
        } else {
            e.setter = fn;
        }
        return;
    }
    if (isStatic) {
        addStaticPrivateAccessor(classCtor, name, kind == 1 ? fn : nullptr,
                                 kind == 2 ? fn : nullptr);
    } else {
        addPrivateAccessor(classCtor, name, kind == 1 ? fn : nullptr,
                           kind == 2 ? fn : nullptr);
    }
}

void Context::setFunctionOwnerClass(Value* fn, Value* ownerClass) {
    if (fn == nullptr || fn->type()->kind() != TypeKind::Function) return;
    static_cast<FunctionData*>(fn->data())->ownerClass = ownerClass;
}

Value* Context::functionHomeObject(Value* fn) {
    if (fn == nullptr || fn->type()->kind() != TypeKind::Function) return nullptr;
    return static_cast<FunctionData*>(fn->data())->homeObject;
}

Value* Context::runStaticBlock(Value* classCtor, NativeFn body) {
    if (classDataOf(classCtor) == nullptr) {
        return detail::typeError(this, "static block on non-class");
    }
    if (body == nullptr) {
        return detail::typeError(this, "static block has no body");
    }
    FunctionCreateOptions o;
    o.strict = true;
    o.constructible = false;
    o.hasPrototypeProperty = false;
    o.homeObject = classCtor;
    o.ownerClass = classCtor;
    Value* fn = createNativeFunction(body, 0, {}, o);
    if (fn == oomValue_) return fn;
    // static block 是普通调用：this = class 构造器，new.target = undefined。
    return call(fn, classCtor, 0, nullptr);
}

Value* Context::instanceOf(Value* value, Value* target) {
    return detail::instanceOf(this, value, target);
}

Value* Context::createNativeFunction(NativeFn fn, size_t minArgc, std::string_view bindName,
                                     const FunctionCreateOptions& opts) {
    // closureScope 是**孤立**作用域（parent=nullptr），Sema 收集的穿透闭包变量绑定于此。
    // 不挂到 root 下：否则它常驻为 GC 根，函数对象不可达后其捕获值也不释放（ADR-036）。
    // 生命周期随 FunctionData（data ref 归 0 时析构销毁）；调用期间临时挂到 rootScope。
    void* p = alloc_->alloc(sizeof(Scope));
    if (p == nullptr) return oomValue_;
    Scope* closure = new (p) Scope(nullptr, alloc_, this);
    // 所有者 pin：FunctionData 是 closureScope 的默认持有者。与 Environment 模式
    // 闭包的外部 pin 共用 captureRef，保证「先析构的祖先函数」不会释放仍被
    // 其他闭包链引用的作用域（析构顺序由引用计数裁决）。
    closure->incCaptureRef();
    // rootScope 借用当前 root（不拥有）。class 构造器用 ClassData 承载额外内部槽。
    FunctionData* d = nullptr;
    if (opts.isClassConstructor) {
        d = gc_->allocData<ClassData>(closure, root_, fn, minArgc);
    } else {
        d = gc_->allocData<FunctionData>(closure, root_, fn, minArgc);
    }
    if (d == nullptr) {
        // data 分配失败：闭包作用域已无所有者，显式销毁（否则泄漏）
        closure->destroySelf();
        return oomValue_;
    }
    d->constructible = opts.constructible && !opts.asyncNative;
    d->asyncNative = opts.asyncNative;
    d->needsExecScope = opts.needsExecScope;
    d->isClassConstructor = opts.isClassConstructor;
    d->homeObject = opts.homeObject;
    d->ownerClass = opts.ownerClass;
    // 私有名词法可见性：默认继承定义点函数所属的最近 class。
    d->outerOwnerClass = opts.outerOwnerClass;
    if (d->outerOwnerClass == nullptr && currentFunction_ != nullptr &&
        currentFunction_->type()->kind() == TypeKind::Function) {
        auto* cur = static_cast<FunctionData*>(currentFunction_->data());
        d->outerOwnerClass =
            cur->ownerClass != nullptr ? cur->ownerClass : cur->outerOwnerClass;
    }
    d->source = opts.source;
    retainSourceText(d->source.source);
    if (opts.isClassConstructor) {
        auto* cd = static_cast<ClassData*>(d);
        cd->isDerived = opts.isDerived;
        cd->superConstructor = opts.superConstructor;
    }
    if (opts.strict) closure->setFlag("strict");
    // 定义点处于 dynamic 作用域（直接 eval 沿链继承）时，函数必须捕获运行时
    // 环境链而非静态 slot：closureScope 挂到 current 并 pin 整条链。
    // 形参初始化期间（param-init）同理：稍后形参中的直接 eval 可能引入 var，
    // 先于 eval 创建的闭包也须沿运行时环境链看到它（§9.2.12 step 20）。
    if (current_ != nullptr &&
        (current_->dynamicChain() || current_->hasFlag("param-init"))) {
        linkEnvironmentCapture(d, current_);
    }

    // bindName 仅用于变量绑定（与函数名无关）
    Value* fnValue = createTracked(getFunctionType(), d, bindName);
    if (fnValue == oomValue_) return fnValue;
    // P4：匿名函数值不再被作用域根锚定；后续 createNumber/createString/
    // createObject 可能触发 GC，须在构造窗口内显式钉住。
    PinGuard pinFn(fnValue);
    // 记录定义点作用域中创建的函数，供直接 eval 引入 var 后回溯链接闭包环境。
    // 全局作用域不记录：其 var 走对象记录，且子树含大量内建。
    if (current_ != nullptr && current_ != global_) current_->addClosure(fnValue);

    // 函数对象的原型是 Function.prototype（ADR-035）。bootstrap 期间尚未建立，跳过。
    if (functionPrototype_ != nullptr) {
        static_cast<ObjectData*>(fnValue->data())->prototype = functionPrototype_;
    }

    // —— 函数 "length" 属性（ES2024 §20.2.4.1）：形参个数 ——
    // writable=false / enumerable=false / configurable=true。
    // native 函数用 minArgc 作为形参个数。先于 name 定义，保证属性顺序
    // length → name → prototype（§10.2.9 / §20.2.4）。
    Value* lengthValue = createNumber(static_cast<double>(minArgc));
    if (lengthValue == oomValue_) return lengthValue;
    if (defineProperty(fnValue, "length", lengthValue, false, false, true)
            ->type()->kind() == TypeKind::Exception) {
        return oomValue_;
    }

    // —— 函数名作为 "name" 属性（ES2024 §20.2.4.2）——
    // writable=false / enumerable=false / configurable=true；规范缺省为空串，
    // 由 setFunctionName 更新（对应 VM 的 setname 字节码）。
    Value* anonName = createString("");
    if (anonName == oomValue_) return anonName;
    if (defineProperty(fnValue, "name", anonName, false, false, true)->type()->kind() ==
        TypeKind::Exception) {
        return oomValue_;
    }

    // —— 自动创建 prototype（ADR-034）——
    // 每个可构造函数创建时生成一个普通对象作为 fn.prototype，并在其上定义 constructor
    // 指回函数，构成 JS 的「构造函数 ↔ 原型」双向引用。两者均不可枚举（与 ES 一致）。
    // class 方法/箭头函数等 hasPrototypeProperty=false：不创建 prototype 属性。
    // 存活：fn 的属性 value 被 ObjectData::enumerateChildren 遍历 → proto 保活；
    //       proto 的 constructor 属性同理保活 fn。
    if (opts.hasPrototypeProperty && !opts.asyncNative) {
        Value* proto = createObject();
        if (proto == oomValue_) return proto;
        // fn.prototype：writable，不可枚举，不可配置
        if (defineProperty(fnValue, "prototype", proto, true, false, false)->type()->kind() ==
            TypeKind::Exception) {
            return oomValue_;
        }
        // proto.constructor：writable，不可枚举，可配置
        if (defineProperty(proto, "constructor", fnValue, true, false, true)->type()->kind() ==
            TypeKind::Exception) {
            return oomValue_;
        }
    }
    return fnValue;
}

namespace {

// script 函数不使用 native 指针；FunctionType::call 在 isScript 分支提前分派。
Value* scriptFunctionPlaceholder(IContext* ctx, Value*, size_t, Value*[]) {
    return ctx->createUndefined();
}

}  // namespace

Value* Context::createScriptFunction(const vm::Code* code, uint32_t entryPc,
                                     size_t paramCount, bool hasRest,
                                     bool constructible,
                                     bool hasPrototypeProperty,
                                     std::string_view bindName,
                                     uint32_t captureSlotCount) {
    FunctionCreateOptions opts;
    opts.constructible = constructible;
    opts.hasPrototypeProperty = hasPrototypeProperty;
    Value* fn = createNativeFunction(&scriptFunctionPlaceholder, 0, bindName, opts);
    if (fn == oomValue_) return fn;
    // P4：createNativeFunction 返回的匿名值在调用方继续分配时须显式钉住。
    PinGuard pinFn(fn);

    auto* d = static_cast<FunctionData*>(fn->data());
    d->isScript = true;
    d->code = code;
    d->entryPc = entryPc;
    d->paramCount = paramCount;
    d->hasRest = hasRest;
    // 预留静态捕获槽位（ADR-070 Phase 3）：名字绑定（具名函数表达式）与
    // 动态回退捕获都按名字追加，必须先占住 [0, captureSlotCount) 区间。
    if (captureSlotCount != 0 && d->closureScope != nullptr) {
        d->closureScope->advanceSlotCount(captureSlotCount);
    }

    // length 属性按形参个数重定义（createNativeFunction 用 minArgc=0 建过）。
    Value* length = createNumber(static_cast<double>(paramCount));
    if (length == oomValue_) return length;
    if (defineProperty(fn, "length", length, false, false, true)->type()->kind() ==
        TypeKind::Exception) {
        return oomValue_;
    }
    return fn;
}

Value* Context::createScriptClassConstructor(const vm::Code* code,
                                             uint32_t entryPc,
                                             size_t paramCount, bool hasRest,
                                             bool isDerived, Value* superCtor,
                                             std::string_view name) {
    Value* proto = createObject();
    if (proto == oomValue_) return proto;
    PinGuard pinProto(proto);

    FunctionCreateOptions opts;
    opts.isClassConstructor = true;
    opts.isDerived = isDerived;
    opts.hasPrototypeProperty = false;
    opts.superConstructor = superCtor;
    opts.homeObject = proto;
    Value* ctor = createNativeFunction(&scriptFunctionPlaceholder, 0, {}, opts);
    if (ctor == oomValue_) return ctor;
    PinGuard pinCtor(ctor);

    auto* d = static_cast<FunctionData*>(ctor->data());
    d->isScript = true;
    d->code = code;
    d->entryPc = entryPc;
    d->paramCount = paramCount;
    d->hasRest = hasRest;
    d->ownerClass = ctor;

    Value* r = defineProperty(ctor, "prototype", proto, false, false, false);
    if (detail::isErrorValue(r)) return r;
    r = defineProperty(proto, "constructor", ctor, true, false, true);
    if (detail::isErrorValue(r)) return r;

    if (isDerived) {
        const bool nullSuper =
            superCtor != nullptr && superCtor->type()->kind() == TypeKind::Null;
        if (nullSuper) {
            r = setPrototype(proto, superCtor);
            if (detail::isErrorValue(r)) return r;
            if (functionPrototype_ != nullptr) {
                r = setPrototype(ctor, functionPrototype_);
                if (detail::isErrorValue(r)) return r;
            }
        } else {
            if (!detail::isConstructor(superCtor)) {
                return detail::typeError(
                    this, "Class extends value is not a constructor");
            }
            Value* superProto = getProperty(superCtor, "prototype");
            if (detail::isErrorValue(superProto)) return superProto;
            TypeKind spk = superProto->type()->kind();
            if (spk != TypeKind::Null && !detail::isObjectKind(spk)) {
                return detail::typeError(
                    this,
                    "Class extends value does not have valid prototype property");
            }
            r = setPrototype(proto, superProto);
            if (detail::isErrorValue(r)) return r;
            r = setPrototype(ctor, superCtor);
            if (detail::isErrorValue(r)) return r;
        }
    }

    setFunctionName(ctor, name);

    Value* length = createNumber(static_cast<double>(paramCount));
    if (length == oomValue_) return length;
    r = defineProperty(ctor, "length", length, false, false, true);
    if (detail::isErrorValue(r)) return r;
    return ctor;
}

Value* Context::defineClassMethod(Value* classCtor, Value* key, Value* fn,
                                  bool isStatic, uint32_t kind) {
    if (classCtor == nullptr || fn == nullptr) {
        return detail::typeError(this, "class method missing function");
    }
    Value* target = classCtor;
    if (!isStatic) {
        target = getProperty(classCtor, "prototype");
        if (detail::isErrorValue(target)) return target;
    }
    if (fn->type()->kind() == TypeKind::Function) {
        auto* d = static_cast<FunctionData*>(fn->data());
        d->homeObject = target;
        d->ownerClass = classCtor;
        d->constructible = false;
    }

    if (kind == 0) {
        Value* r = defineProperty(target, key, fn, true, false, true);
        if (detail::isErrorValue(r)) return r;
        return classCtor;
    }

    // 访问器：与同名既有访问器合并（getter/setter 可分别声明）。
    Value* getter = kind == 1 ? fn : nullptr;
    Value* setter = kind == 2 ? fn : nullptr;
    PropertyKey pk;
    if (Value* err = neo::core::toPropertyKey(this, key, pk)) return err;
    Property desc;
    bool exists = false;
    if (Value* err =
            target->type()->getOwnProperty(this, target, pk, exists, desc)) {
        return err;
    }
    if (exists && desc.getter != nullptr) {
        if (getter == nullptr) getter = desc.getter;
    }
    if (exists && desc.setter != nullptr) {
        if (setter == nullptr) setter = desc.setter;
    }
    Value* r = defineAccessor(target, key, getter, setter, false, true);
    if (detail::isErrorValue(r)) return r;
    return classCtor;
}

Value* Context::defineClassField(Value* classCtor, Value* key,
                                 Value* initializer, bool isStatic) {
    if (classCtor == nullptr) {
        return detail::typeError(this, "class field missing constructor");
    }
    Value* init = nullptr;
    if (initializer != nullptr &&
        initializer->type()->kind() != TypeKind::Undefined) {
        init = initializer;
    }
    if (!isStatic) {
        addInstanceField(classCtor, key, init);
        return classCtor;
    }
    Value* value = createUndefined();
    if (init != nullptr) {
        if (init->type()->kind() == TypeKind::Function) {
            auto* d = static_cast<FunctionData*>(init->data());
            if (d->ownerClass == nullptr) d->ownerClass = classCtor;
            if (d->homeObject == nullptr) d->homeObject = classCtor;
        }
        value = call(init, classCtor, 0, nullptr);
        if (detail::isErrorValue(value)) return value;
    }
    Value* r = defineProperty(classCtor, key, value, true, true, true);
    if (detail::isErrorValue(r)) return r;
    return classCtor;
}

void Context::bindFunctionThis(Value* fn, Value* thisValue) {
    if (fn == nullptr || fn->type()->kind() != TypeKind::Function) return;
    static_cast<FunctionData*>(fn->data())->self = materialize(thisValue);
}

Value* Context::cloneValue(Value* source) {
    if (source == nullptr) return createUndefined();
    IData* cloned = cloneForNewValue(source);
    if (cloned == nullptr) return oomValue_;
    return createTracked(source->type(), cloned, {});
}

Value* Context::cloneValueEphemeral(Value* source) {
    if (source == nullptr) return createEphemeralUndefined();
    // 只读快照：primitive 命中立即数单例时直接复用，省一次 Value 分配；
    // 其余情况新建 Value 共享源 data（primitive data 不可变、对象 data 本就
    // 共享；绑定后续赋值走 replaceMeta 换指针，不会改写旧 data）。
    switch (source->type()->kind()) {
        case TypeKind::Undefined:
            return createEphemeralUndefined();
        case TypeKind::Null:
            return createEphemeralNull();
        case TypeKind::Boolean:
            return createBoolean(
                static_cast<BooleanData*>(source->data())->value);
        case TypeKind::Number: {
            double n = detail::numberValue(source);
            if (Value* v = internSmallInt(n)) return v;
            // 内联源复制为内联快照；装箱源走下面的共享 data 路径。
            if (source->inlinePrimitive()) {
                Value* v = createValueRaw(source->type(), nullptr);
                if (v == nullptr) return oomValue_;
                v->setInlineNumber(n);
                return v;
            }
            break;
        }
        default:
            break;
    }
    Value* copy = createValueRaw(source->type(), source->data());
    if (copy == nullptr) return oomValue_;
    return copy;
}

Value* Context::copyForStorage(Value* source) {
    if (source == nullptr) return nullptr;
    // 立即数化 L2：内联 number 落盘时物化为 NumberData（对象/数组/参数需要持有 data）。
    if (source->inlinePrimitive()) {
        IData* data = gc_->allocData<NumberData>(source->inlineNumber());
        if (data == nullptr) return oomValue_;
        Value* copy = createValueRaw(source->type(), data);
        if (copy == nullptr) {
            gc_->releaseData(data);
            return oomValue_;
        }
        return copy;
    }
    // data-owned 副本：与源共享 data，不进入当前作用域（ADR-065 §4）。
    Value* copy = createValueRaw(source->type(), source->data());
    if (copy == nullptr) return oomValue_;
    return copy;
}

void Context::setFunctionConstructor(Value* fn, NativeFn ctor) {
    // 仅对 Function 类型有效（内建注册用），其他类型忽略
    if (fn->type()->kind() != TypeKind::Function) return;
    static_cast<FunctionData*>(fn->data())->constructFn = ctor;
}

void Context::setFunctionConstructible(Value* fn, bool constructible) {
    // 仅对 Function 类型有效，其他类型忽略
    if (fn->type()->kind() != TypeKind::Function) return;
    static_cast<FunctionData*>(fn->data())->constructible = constructible;
}

void Context::setFunctionGenerator(Value* fn, bool generator) {
    // 仅对 Function 类型有效，其他类型忽略
    if (fn->type()->kind() != TypeKind::Function) return;
    auto* d = static_cast<FunctionData*>(fn->data());
    d->generator = generator;
    if (!generator) return;
    // 生成器函数不可构造（ES2024 §27.5.1）
    d->constructible = false;
    // 生成器函数对象的 [[Prototype]] 是 %GeneratorFunction.prototype%
    // （ES2024 §27.5.1.2）。bootstrap 期间尚未建立时跳过。
    if (generatorFunctionPrototype_ != nullptr) {
        static_cast<ObjectData*>(fn->data())->prototype =
            generatorFunctionPrototype_;
    }
    // fn.prototype 的 [[Prototype]] 改为 %GeneratorPrototype%，且该对象没有
    // 自有 constructor 属性（与普通函数不同，§27.5.1.2）。
    if (generatorPrototype_ != nullptr) {
        Value* proto = getProperty(fn, "prototype");
        if (detail::isObjectKind(proto->type()->kind())) {
            (void)setPrototype(proto, generatorPrototype_);
            (void)deleteProperty(proto, "constructor");
        }
    }
}

void Context::setFunctionAsyncGenerator(Value* fn, bool asyncGenerator) {
    // 仅对 Function 类型有效，其他类型忽略
    if (fn->type()->kind() != TypeKind::Function) return;
    auto* d = static_cast<FunctionData*>(fn->data());
    d->asyncGenerator = asyncGenerator;
    if (!asyncGenerator) return;
    // 异步生成器同时是生成器函数，且不可构造（ES2024 §27.6）
    d->generator = true;
    d->constructible = false;
    // 函数体由 VM 协程执行：await 拒绝以 Exception 作 sentValue 恢复时，
    // resumeScriptCoroutine 需将其转为 throw completion 注入（否则会被当作
    // yield 表达式的正常值）。
    d->asyncScript = true;
    // 异步生成器函数对象的 [[Prototype]] 是
    // %AsyncGeneratorFunction.prototype%（覆盖 setFunctionGenerator 设置的值）。
    if (asyncGeneratorFunctionPrototype_ != nullptr) {
        static_cast<ObjectData*>(fn->data())->prototype =
            asyncGeneratorFunctionPrototype_;
    }
    // fn.prototype 的 [[Prototype]] 改为 %AsyncGeneratorPrototype%，
    // 且该对象没有自有 constructor 属性。
    if (asyncGeneratorPrototype_ != nullptr) {
        Value* proto = getProperty(fn, "prototype");
        if (detail::isObjectKind(proto->type()->kind())) {
            (void)setPrototype(proto, asyncGeneratorPrototype_);
            (void)deleteProperty(proto, "constructor");
        }
    }
}

void Context::setFunctionAsync(Value* fn, bool async) {
    if (fn->type()->kind() != TypeKind::Function) return;
    auto* d = static_cast<FunctionData*>(fn->data());
    d->asyncScript = async;
    if (!async) return;
    d->constructible = false;
    // async 函数对象的 [[Prototype]] 是 %AsyncFunction.prototype%
    // （async generator 随后会被 setFunctionAsyncGenerator 覆盖为生成器族原型）。
    if (asyncFunctionPrototype_ != nullptr) {
        static_cast<ObjectData*>(fn->data())->prototype = asyncFunctionPrototype_;
    }
}

void Context::setFunctionArguments(Value* fn, bool needsArguments, bool mapped) {
    if (fn->type()->kind() != TypeKind::Function) return;
    auto* d = static_cast<FunctionData*>(fn->data());
    d->needsArguments = needsArguments;
    d->argumentsMapped = mapped;
}

void Context::setFunctionInFieldInitializer(Value* fn,
                                            bool inFieldInitializer) {
    if (fn->type()->kind() != TypeKind::Function) return;
    static_cast<FunctionData*>(fn->data())->inFieldInitializer =
        inFieldInitializer;
}

void Context::setFunctionArrow(Value* fn, bool arrow) {
    if (fn->type()->kind() != TypeKind::Function) return;
    static_cast<FunctionData*>(fn->data())->isArrow = arrow;
}

void Context::setFunctionParamNames(Value* fn,
                                    const std::vector<std::string>& names) {
    if (fn->type()->kind() != TypeKind::Function) return;
    static_cast<FunctionData*>(fn->data())->paramNames = names;
}

void Context::setFunctionName(Value* fn, std::string_view name) {
    // 仅对 Function 类型有效（setname 字节码），其他类型忽略
    if (fn->type()->kind() != TypeKind::Function) return;
    // fn 常是刚创建、尚未被任何根持有的匿名函数：createString/defineProperty
    // 都会分配，须先钉住（P4 分配窗口）。
    PinGuard pinFn(fn);
    // 函数名是 "name" 属性（writable=false），用 defineProperty 直接覆盖描述符值
    Value* nameValue = createString(name);
    if (nameValue == oomValue_) return;
    PinGuard pinName(nameValue);
    defineProperty(fn, "name", nameValue, false, false, true);
}

void Context::setFunctionNameBinding(Value* fn, std::string_view name) {
    if (fn->type()->kind() != TypeKind::Function) return;
    setFunctionName(fn, name);
    auto* d = static_cast<FunctionData*>(fn->data());
    if (d->closureScope == nullptr) return;
    // 内部名字绑定不可变，且不得遮蔽已捕获的同名外层绑定（ResolvePass 应已
    // 把函数体内的名字解析到该内部绑定）。
    if (d->closureScope->bindingKind(name) != Scope::BindingKind::None) return;
    d->closureScope->define(name, fn, false);
    if (Scope::Binding* binding = d->closureScope->lookupBinding(name)) {
        binding->assignmentSilent = true;
    }
}

void Context::setFunctionNameIfAbsent(Value* fn, std::string_view name) {
    if (fn->type()->kind() != TypeKind::Function) return;
    PinGuard pinFn(fn);
    Value* key = createString("name");
    if (key == oomValue_) return;
    PropertyKey pk;
    if (neo::core::toPropertyKey(this, key, pk) != nullptr) return;
    bool exists = false;
    Property desc;
    if (fn->type()->getOwnProperty(this, fn, pk, exists, desc) != nullptr) return;
    if (exists) {
        // 引擎创建匿名函数时预置了占位名 "<anonymous>"；它不算规范意义上的
        // 自有 "name"，可被 NamedEvaluation 覆盖。真正的自有 name（如 class
        // 的静态 name 方法）则保持不动。
        if (desc.value == nullptr ||
            desc.value->type()->kind() != TypeKind::String) {
            return;
        }
        const std::string& current =
            static_cast<StringData*>(desc.value->data())->value;
        if (current != "<anonymous>" && !current.empty()) return;
    }
    setFunctionName(fn, name);
}

void Context::setFunctionNameFromKey(Value* fn, Value* key,
                                     std::string_view prefix) {
    if (fn->type()->kind() != TypeKind::Function) return;
    PropertyKey pk;
    if (neo::core::toPropertyKey(this, key, pk) != nullptr) return;
    std::string name(prefix);
    if (pk.isSymbol) {
        const auto* data = static_cast<const SymbolData*>(pk.value->data());
        if (!data->description.empty()) {
            name += "[" + data->description + "]";
        }
    } else {
        name += pk.name;
    }
    setFunctionName(fn, name);
}

void Context::setFunctionStrict(Value* fn) {
    // 仅对 Function 类型有效，其他类型忽略。
    if (fn->type()->kind() != TypeKind::Function) return;
    // closureScope 在调用期间挂入查找链，标注后函数体内 hasFlag("strict") 为 true，
    // 且平时孤立，不会泄漏给调用方。
    auto* d = static_cast<FunctionData*>(fn->data());
    if (d->closureScope != nullptr) d->closureScope->setFlag("strict");
    // 规范禁止为严格函数/方法/生成器创建自有 caller/arguments；读写受限行为
    // 由 Function.prototype 上的访问器提供（§20.2.3.3/§20.2.3.4）。
}

void Context::setFunctionCapturesEnvironment(Value* fn) {
    if (fn->type()->kind() != TypeKind::Function) return;
    auto* d = static_cast<FunctionData*>(fn->data());
    linkEnvironmentCapture(d, current_);
}

void Context::setFunctionHomeObject(Value* fn, Value* homeObject) {
    if (fn->type()->kind() != TypeKind::Function) return;
    static_cast<FunctionData*>(fn->data())->homeObject = homeObject;
}

void Context::setFunctionSource(Value* fn, const SourceSlice& slice) {
    if (fn->type()->kind() != TypeKind::Function) return;
    auto* d = static_cast<FunctionData*>(fn->data());
    if (d->source.source == slice.source) {
        // 同一 SourceText：只更新切片，不改变引用计数。
        d->source = slice;
        return;
    }
    releaseSourceText(d->source.source);
    d->source = slice;
    retainSourceText(d->source.source);
}

Value* Context::createBoundFunction(Value* target, Value* boundThis, size_t argc,
                                    Value* argv[]) {
    // 绑定函数（ES2024 §10.4.1.3）：新建 FunctionData，记录原函数/this/前置实参。
    // native 用占位（调用时由 FunctionType::call 的 boundTarget 分支接管）。
    // 闭包作用域同样孤立（ADR-036），生命周期随 FunctionData。
    void* p = alloc_->alloc(sizeof(Scope));
    if (p == nullptr) return oomValue_;
    Scope* closure = new (p) Scope(nullptr, alloc_, this);
    auto* d = gc_->allocData<FunctionData>(closure, root_, nullptr, size_t{0});
    if (d == nullptr) {
        closure->destroySelf();
        return oomValue_;
    }
    d->boundTarget = target;
    // 先登记函数 Value，使后续 data-owned 副本在创建后即可被 GC 标记到，
    // 避免副本在挂入 boundThis/boundArgs 前被回收（ADR-065 §4 分配窗口）。
    Value* fnValue = createTracked(getFunctionType(), d, {});
    if (fnValue == oomValue_) return fnValue;
    PinGuard pinFn(fnValue);
    // scope→data 跨域：绑定 this/实参存 data-owned 副本（ADR-065 §4）。
    d->boundThis = boundThis != nullptr ? copyForStorage(boundThis)
                                        : createUndefined();
    if (d->boundThis == oomValue_) return d->boundThis;
    if (argc > 0) {
        d->boundArgs.reserve(argc);
        for (size_t i = 0; i < argc; ++i) {
            Value* copy = copyForStorage(argv[i]);
            if (copy == oomValue_) return copy;
            d->boundArgs.push_back(copy);
        }
    }
    // §10.4.1.3 step 2：绑定函数继承 target 的 [[Construct]] 能力
    // （target 可以是可构造的 Proxy）。
    d->constructible = detail::isConstructor(target);

    if (functionPrototype_ != nullptr) {
        Value* proto = copyForStorage(functionPrototype_);
        if (proto == oomValue_) return proto;
        static_cast<ObjectData*>(fnValue->data())->prototype = proto;
    }
    // 绑定函数的 name = "bound " + target.name（ES2024 §10.4.1.3 step 6）。
    // Get(Target, "name") 的错误须透传（getter 可抛）。
    Value* targetName = getProperty(target, "name");
    if (detail::isErrorValue(targetName)) return targetName;
    std::string name = "bound ";
    if (targetName->type()->kind() == TypeKind::String) {
        name += static_cast<StringData*>(targetName->data())->value;
    }
    Value* nameValue = createString(name);
    if (nameValue == oomValue_) return nameValue;
    // 绑定函数的 length（ES2024 §10.4.1.3 step 5-8）：
    //   仅当 target 有自有 "length" 且值为 Number 时参与计算；
    //   NaN→0，±∞ 按规范，其余 ToIntegerOrInfinity 后减去已绑定实参数。
    double len = 0.0;
    {
        Value* lenKey = createString("length");
        if (lenKey == oomValue_) return lenKey;
        PropertyKey pk;
        if (Value* err = neo::core::toPropertyKey(this, lenKey, pk)) return err;
        bool exists = false;
        Property desc;
        if (Value* err =
                target->type()->getOwnProperty(this, target, pk, exists, desc)) {
            return err;
        }
        if (exists) {
            Value* targetLength = getProperty(target, "length");
            if (detail::isErrorValue(targetLength)) return targetLength;
            if (targetLength->type()->kind() == TypeKind::Number) {
                const double raw =
                    detail::numberValue(targetLength);
                if (std::isnan(raw)) {
                    len = 0.0;
                } else if (std::isinf(raw)) {
                    len = raw > 0.0 ? raw : 0.0;
                } else {
                    len = std::trunc(raw) - static_cast<double>(argc);
                    // max(...,0) 同时把 -0 归一为 +0。
                    if (!(len > 0.0)) len = 0.0;
                }
            }
        }
    }
    Value* lengthValue = createNumber(len);
    if (lengthValue == oomValue_) return lengthValue;
    // 先 length 后 name：内建函数自有属性顺序为 length、name。
    defineProperty(fnValue, "length", lengthValue, false, false, true);
    defineProperty(fnValue, "name", nameValue, false, false, true);
    // 绑定函数无 prototype 属性（不可 new）
    return fnValue;
}

// —— 对象与属性（ADR-018）——

Value* Context::createObject(std::string_view bindName) {
    Value* obj = createTracked(getObjectType(), gc_->allocData<ObjectData>(), bindName);
    // 自动挂 Object.prototype（ADR-035 完整原型链）。
    // bootstrap 期间 objectPrototype_ 尚未建立，此时为 nullptr，跳过。
    if (obj != oomValue_ && objectPrototype_ != nullptr) {
        static_cast<ObjectData*>(obj->data())->prototype = objectPrototype_;
    }
    return obj;
}

Value* Context::createEphemeralObject() {
    // 对象字面量：不登记作用域，可达性由 VM 栈 pin 决定。
    Value* obj = createEphemeral(getObjectType(), gc_->allocData<ObjectData>());
    if (obj != oomValue_ && objectPrototype_ != nullptr) {
        static_cast<ObjectData*>(obj->data())->prototype = objectPrototype_;
    }
    return obj;
}

Value* Context::createProxy(Value* target, Value* handler, std::string_view bindName) {
    // ProxyCreate（ES2024 §10.5.1）：target/handler 都必须是对象。
    if (target == nullptr || !detail::isObjectKind(target->type()->kind())) {
        return detail::typeError(this, "Cannot create proxy with a non-object target");
    }
    if (handler == nullptr || !detail::isObjectKind(handler->type()->kind())) {
        return detail::typeError(this, "Cannot create proxy with a non-object handler");
    }
    auto* d = gc_->allocData<ProxyData>();
    if (d == nullptr) return oomValue_;
    d->target = target;
    d->handler = handler;
    return createTracked(getProxyType(), d, bindName);
}

Value* Context::createModuleNamespace(std::string_view bindName) {
    // 模块命名空间：对象布局 + 原型为 null（ObjectData::prototype 默认 nullptr）。
    Value* ns = createTracked(getModuleNamespaceType(), gc_->allocData<ModuleNamespaceData>(),
                              bindName);
    if (ns == oomValue_) return ns;
    PinGuard pinNs(ns);
    // @@toStringTag = "Module"（不可写/不可枚举/不可配置，§26.3.1）
    Value* tag = createString("Module");
    if (tag == oomValue_) return tag;
    auto* nsType = static_cast<ModuleNamespaceType*>(ns->type());
    Value* r = nsType->defineTag(this, ns, tag);
    return r->type()->kind() == TypeKind::Exception ? r : ns;
}

Value* Context::createArray(std::string_view bindName) {
    Value* arr = createTracked(getArrayType(), gc_->allocData<ArrayData>(), bindName);
    // 自动挂 Array.prototype（ADR-018 §6）。bootstrap 期间尚未建立，跳过。
    if (arr != oomValue_ && arrayPrototype_ != nullptr) {
        static_cast<ObjectData*>(arr->data())->prototype = arrayPrototype_;
    }
    return arr;
}

Value* Context::createEphemeralArray() {
    // 数组字面量：不登记作用域，可达性由 VM 栈 pin 决定。
    Value* arr = createEphemeral(getArrayType(), gc_->allocData<ArrayData>());
    if (arr != oomValue_ && arrayPrototype_ != nullptr) {
        static_cast<ObjectData*>(arr->data())->prototype = arrayPrototype_;
    }
    return arr;
}

Value* Context::throwTypeError() {
    if (throwTypeError_ != nullptr) return throwTypeError_;
    FunctionCreateOptions opts;
    opts.constructible = false;
    opts.hasPrototypeProperty = false;
    opts.strict = true;
    Value* thrower = createNativeFunction(throwTypeErrorNative, 0, {}, opts);
    if (thrower == oomValue_) return thrower;
    setFunctionName(thrower, "");
    // §10.2.4：%ThrowTypeError% 的 length/name 不可配置，且对象不可扩展（冻结）。
    Value* len = createNumber(0.0);
    if (len == oomValue_) return len;
    if (detail::isErrorValue(defineProperty(thrower, "length", len, false, false, false))) {
        return oomValue_;
    }
    Value* nameValue = createString("");
    if (nameValue == oomValue_) return nameValue;
    if (detail::isErrorValue(
            defineProperty(thrower, "name", nameValue, false, false, false))) {
        return oomValue_;
    }
    if (detail::isErrorValue(
            thrower->type()->preventExtensions(this, thrower))) {
        return oomValue_;
    }
    global_->add(thrower);
    throwTypeError_ = thrower;
    return thrower;
}

Value* Context::createArgumentsObject(Value* callee, size_t argc, Value* argv[],
                                      bool mapped) {
    Scope* env = currentFunctionEnv();
    auto* d = gc_->allocData<ArgumentsData>();
    if (d == nullptr) return oomValue_;
    d->scope = env;
    d->callee = callee;
    d->length = static_cast<uint32_t>(argc);
    // 逃逸的 arguments 必须保活函数环境：pin 住，popScope 会转为 autoDispose。
    if (env != nullptr) env->incCaptureRef();

    Value* obj = createTracked(getArgumentsType(), d, {});
    if (obj == oomValue_) return obj;
    PinGuard pinObj(obj);
    static_cast<ObjectData*>(obj->data())->prototype = objectPrototype_;

    // length 是普通数据属性（writable/enumerable=false/configurable=true），
    // 存进属性容器以便 delete / 重定义（§10.4.4.1）。
    {
        Value* lengthValue = createNumber(static_cast<double>(argc));
        if (lengthValue == oomValue_) return lengthValue;
        Value* r = defineProperty(obj, "length", lengthValue, true, false, true);
        if (detail::isErrorValue(r)) return r;
    }

    if (mapped) {
        auto* fd = static_cast<FunctionData*>(callee->data());
        size_t count = fd->paramNames.size() < argc ? fd->paramNames.size() : argc;
        // §10.4.4.1 步骤 10-11：从后往前，只把每个形参名的「最后一次出现」
        // 建立映射；重复形参的较早索引保持为普通数据属性（值为对应实参）。
        d->mappedNames.assign(count, std::string());
        for (size_t i = count; i-- > 0;) {
            const std::string& name = fd->paramNames[i];
            bool seen = false;
            for (size_t j = i + 1; j < count; ++j) {
                if (d->mappedNames[j] == name) {
                    seen = true;
                    break;
                }
            }
            if (!seen) d->mappedNames[i] = name;
        }
    }

    // 索引元素：映射索引由 indexedElement 实时读绑定；其余存普通属性。
    for (size_t i = 0; i < argc; ++i) {
        // 仅真正的映射索引跳过自有属性；重复形参的较早索引仍存实参值。
        if (mapped && i < d->mappedNames.size() && !d->mappedNames[i].empty()) continue;
        Value* key = createString(std::to_string(i));
        if (key == oomValue_) return key;
        Value* r = defineProperty(obj, key, argv[i], true, true, true);
        if (detail::isErrorValue(r)) return r;
    }

    // callee：mapped 为数据属性；unmapped 为抛 TypeError 的访问器（§10.4.4.6）。
    if (mapped) {
        Value* r = defineProperty(obj, "callee", callee, true, false, true);
        if (detail::isErrorValue(r)) return r;
    } else {
        Value* thrower = throwTypeError();
        if (thrower == oomValue_) return thrower;
        // 严格模式 arguments.callee 是不可配置的抛错访问器（§10.4.4.6）。
        Value* r = defineAccessor(obj, "callee", thrower, thrower, false, false);
        if (detail::isErrorValue(r)) return r;
    }

    // %Symbol.iterator% = Array.prototype.values（§10.4.4.7）。
    if (arrayPrototype_ != nullptr) {
        Value* values = getProperty(arrayPrototype_, "values");
        if (detail::isErrorValue(values)) return values;
        Value* r = defineProperty(obj, getWellKnownSymbol(WellKnownSymbol::Iterator),
                                  values, true, false, true);
        if (detail::isErrorValue(r)) return r;
    }
    return obj;
}

Value* Context::storeBinding(Scope* scope, std::string_view name,
                             Value* source) {
    if (detail::isErrorValue(source)) return source;
    if (scope == nullptr) return source;
    Scope::Binding* binding = scope->lookupBinding(name);
    if (binding == nullptr || binding->value == nullptr) return source;
    if (!binding->initialized) {
        return detail::referenceError(
            this, "Cannot access '" + std::string(name) +
                      "' before initialization");
    }
    if (!binding->mutableBinding) {
        return detail::typeError(
            this, "Assignment to constant variable '" + std::string(name) + "'");
    }
    IData* cloned = cloneForNewValue(source);
    if (cloned == nullptr) return oomValue_;
    IData* old = binding->value->replaceMeta(source->type(), cloned);
    gc_->releaseData(old);
    return binding->value;
}

namespace {

// 冻结对象（§7.3.15 SetIntegrityLevel frozen）：preventExtensions 后把每个
// 自有数据属性改为不可写/不可配置。成功返回 nullptr，失败返回错误值。
Value* freezeObject(IContext* ctx, Value* obj) {
    Value* prev = obj->type()->preventExtensions(ctx, obj);
    if (detail::isErrorValue(prev)) return prev;
    std::vector<Value*> keys;
    std::vector<std::unique_ptr<PinGuard>> keyPins;
    if (Value* err = obj->type()->ownKeys(ctx, obj, keys, &keyPins)) return err;
    for (Value* key : keys) {
        PropertyKey pk;
        if (Value* err = toPropertyKey(ctx, key, pk)) return err;
        bool exists = false;
        Property cur;
        if (Value* err =
                obj->type()->getOwnProperty(ctx, obj, pk, exists, cur)) {
            return err;
        }
        if (!exists) continue;
        Property desc = cur;
        desc.configurable = false;
        if (!isAccessorDescriptor(cur)) desc.writable = false;
        Value* r =
            isAccessorDescriptor(desc)
                ? obj->type()->defineAccessor(ctx, obj, key, desc.getter,
                                              desc.setter, desc.enumerable,
                                              desc.configurable)
                : obj->type()->defineProperty(ctx, obj, key, desc.value,
                                              desc.writable, desc.enumerable,
                                              desc.configurable);
        if (detail::isErrorValue(r)) return r;
    }
    return nullptr;
}

}  // namespace

Value* Context::createTemplateObject(
    const std::vector<std::pair<std::optional<std::string>, std::string>>&
        quasis) {
    Value* cooked = createArray();
    if (cooked == oomValue_) return cooked;
    Value* raw = createArray();
    if (raw == oomValue_) return raw;

    for (size_t i = 0; i < quasis.size(); ++i) {
        Value* key = createNumber(static_cast<double>(i));
        Value* cookedValue = quasis[i].first
                                 ? createString(*quasis[i].first)
                                 : createUndefined();
        Value* rawValue = createString(quasis[i].second);
        if (cookedValue == oomValue_ || rawValue == oomValue_) {
            return oomValue_;
        }
        Value* r = defineProperty(cooked, key, cookedValue, true, true, true);
        if (detail::isErrorValue(r)) return r;
        r = defineProperty(raw, key, rawValue, true, true, true);
        if (detail::isErrorValue(r)) return r;
    }

    Value* r = defineProperty(cooked, "raw", raw, false, false, false);
    if (detail::isErrorValue(r)) return r;
    if (Value* err = freezeObject(this, raw)) return err;
    if (Value* err = freezeObject(this, cooked)) return err;

    // 缓存对象由 Code 持有裸指针，挂到 global scope 作 GC 根。
    if (global_ != nullptr) global_->add(cooked);
    return cooked;
}

Value* Context::arrayAppend(Value* array, Value* value) {
    Value* lengthValue = getProperty(array, "length");
    if (detail::isErrorValue(lengthValue)) return lengthValue;
    Value* lengthNumber = detail::toNumberValue(this, lengthValue);
    if (detail::isErrorValue(lengthNumber)) return lengthNumber;
    double length = detail::numberValue(lengthNumber);
    Value* key = createNumber(length);
    Value* r = defineProperty(array, key, value, true, true, true);
    if (detail::isErrorValue(r)) return r;
    return array;
}

Value* Context::copyDataProperties(Value* target, Value* source,
                                   const std::vector<Value*>& excluded) {
    if (source == nullptr) return target;
    TypeKind sourceKind = source->type()->kind();
    if (sourceKind == TypeKind::Undefined || sourceKind == TypeKind::Null) {
        return target;
    }
    Value* from = detail::isObjectKind(sourceKind)
                      ? source
                      : createPrimitiveWrapper(source);
    if (detail::isErrorValue(from)) return from;

    std::vector<Value*> keys;
    std::vector<std::unique_ptr<PinGuard>> keyPins;
    if (Value* err = from->type()->ownKeys(this, from, keys, &keyPins)) return err;
    for (Value* key : keys) {
        bool skip = false;
        for (Value* excludedKey : excluded) {
            if (detail::strictEquals(key, excludedKey)) {
                skip = true;
                break;
            }
        }
        if (skip) continue;

        PropertyKey pk;
        if (Value* err = neo::core::toPropertyKey(this, key, pk)) return err;
        bool exists = false;
        Property desc;
        if (Value* err = from->type()->getOwnProperty(this, from, pk, exists,
                                                      desc)) {
            return err;
        }
        if (!exists || !desc.enumerable) continue;
        Value* value = getProperty(from, key);
        if (detail::isErrorValue(value)) return value;
        Value* r = defineProperty(target, key, value, true, true, true);
        if (detail::isErrorValue(r)) return r;
    }
    return target;
}

Value* Context::createPrimitiveWrapper(Value* primitive, std::string_view bindName) {
    // [[PrimitiveValue]] 必须是原始值之一（Boolean/Number/BigInt/String/Symbol）。
    // 调用方契约保证，非法类型返回 Exception（对外 API 边界校验）。
    Value* proto = nullptr;
    switch (primitive->type()->kind()) {
        case TypeKind::Boolean: proto = booleanPrototype_; break;
        case TypeKind::Number:  proto = numberPrototype_; break;
        case TypeKind::BigInt:  proto = bigIntPrototype_; break;
        case TypeKind::String:  proto = stringPrototype_; break;
        case TypeKind::Symbol:  proto = symbolPrototype_; break;
        default:
            return detail::typeError(this, "Primitive wrapper requires a primitive value");
    }
    primitive = materialize(primitive);
    if (primitive == oomValue_) return oomValue_;
    // materialize 可能新建一个尚未被任何根引用的托管副本；在 wrapper 建立前
    // 它只挂在 d->primitiveValue 上，createTracked 内的 maybeCollect 会把它
    // 当作不可达回收。钉住到 wrapper 构造完成。
    PinGuard pinPrimitive(primitive);
    auto* d = gc_->allocData<PrimitiveWrapperData>();
    if (d == nullptr) return oomValue_;
    d->primitiveValue = primitive;
    Value* wrapper = createTracked(getPrimitiveWrapperType(), d, bindName);
    // 自动挂对应原型（bootstrap 期间尚未建立，跳过）
    if (wrapper != oomValue_ && proto != nullptr) {
        static_cast<ObjectData*>(wrapper->data())->prototype = proto;
    }
    return wrapper;
}

Value* Context::createArrayIterator(Value* iteratedObject, ArrayIterationKind kind,
                                    std::string_view bindName) {
    iteratedObject = materialize(iteratedObject);
    if (iteratedObject == oomValue_) return oomValue_;
    PinGuard pinIterated(iteratedObject);
    auto* d = gc_->allocData<ArrayIteratorData>();
    if (d == nullptr) return oomValue_;
    d->iteratedObject = iteratedObject;
    d->nextIndex = 0;
    d->kind = kind;
    Value* iter = createTracked(getArrayIteratorType(), d, bindName);
    // 自动挂 %ArrayIteratorPrototype%（bootstrap 期间尚未建立，跳过）
    if (iter != oomValue_ && arrayIteratorPrototype_ != nullptr) {
        static_cast<ObjectData*>(iter->data())->prototype = arrayIteratorPrototype_;
    }
    return iter;
}

Value* Context::createStringIterator(Value* string, std::string_view bindName) {
    if (string == nullptr || string->type()->kind() != TypeKind::String) {
        return detail::typeError(this, "String iterator requires a string");
    }
    string = materialize(string);
    if (string == oomValue_) return oomValue_;
    PinGuard pinString(string);
    auto* d = gc_->allocData<StringIteratorData>();
    if (d == nullptr) return oomValue_;
    d->iteratedString = string;
    d->nextIndex = 0;
    Value* iter = createTracked(getStringIteratorType(), d, bindName);
    if (iter != oomValue_ && stringIteratorPrototype_ != nullptr) {
        static_cast<ObjectData*>(iter->data())->prototype =
            stringIteratorPrototype_;
    }
    return iter;
}

Value* Context::createRegExpStringIterator(Value* regexp, Value* string,
                                           bool global, bool unicode,
                                           std::string_view bindName) {
    if (regexp == nullptr || string == nullptr) {
        return detail::typeError(this, "invalid RegExp string iterator");
    }
    regexp = materialize(regexp);
    if (regexp == oomValue_) return oomValue_;
    string = materialize(string);
    if (string == oomValue_) return oomValue_;
    PinGuard pinRegexp(regexp);
    PinGuard pinString(string);
    auto* d = gc_->allocData<RegExpStringIteratorData>();
    if (d == nullptr) return oomValue_;
    d->regexp = regexp;
    d->string = string;
    d->global = global;
    d->unicode = unicode;
    d->done = false;
    Value* iter = createTracked(getRegExpStringIteratorType(), d, bindName);
    if (iter != oomValue_) {
        Value* proto = regexpStringIteratorPrototype_ != nullptr
                           ? regexpStringIteratorPrototype_
                           : iteratorPrototype_;
        if (proto != nullptr) {
            static_cast<ObjectData*>(iter->data())->prototype = proto;
        }
    }
    return iter;
}

Value* Context::createRegExp(std::string_view pattern, std::string_view flags,
                             std::string_view bindName) {
    return createRegExp(pattern, flags,
                        std::shared_ptr<const neo::regex::Program>{}, bindName);
}

Value* Context::createRegExp(
    std::string_view pattern, std::string_view flags,
    const std::shared_ptr<const neo::regex::Program>& program,
    std::string_view bindName) {
    std::shared_ptr<const neo::regex::Program> compiled = program;
    neo::regex::Flags parsedFlags;
    std::string error;
    if (compiled == nullptr) {
        if (!compileRegExp(pattern, flags, compiled, parsedFlags, error)) {
            return detail::errorOf(this, ErrorKind::SyntaxError, error);
        }
    } else {
        // 预编译产物已由 Compiler 校验；这里只解析 flags 填充布尔槽位。
        auto parsed = neo::regex::parseFlags(flags);
        if (!parsed.ok()) {
            return detail::errorOf(
                this, ErrorKind::SyntaxError,
                parsed.error ? parsed.error->message : "Invalid flags");
        }
        parsedFlags = parsed.flags;
    }

    auto* d = gc_->allocData<RegExpData>();
    if (d == nullptr) return oomValue_;
    d->source = std::string(pattern);
    d->flags = std::string(flags);
    d->program = std::move(compiled);
    d->global = parsedFlags.global;
    d->ignoreCase = parsedFlags.ignoreCase;
    d->multiline = parsedFlags.multiline;
    d->dotAll = parsedFlags.dotAll;
    d->unicode = parsedFlags.unicode;
    d->unicodeSets = parsedFlags.unicodeSets;
    d->sticky = parsedFlags.sticky;
    d->hasIndices = parsedFlags.hasIndices;

    Value* regexp = createTracked(getRegExpType(), d, bindName);
    if (regexp == oomValue_) return regexp;
    PinGuard pinRegexp(regexp);
    if (regexpPrototype_ != nullptr) {
        static_cast<ObjectData*>(regexp->data())->prototype = regexpPrototype_;
    }
    Value* result = defineProperty(regexp, "lastIndex", createNumber(0.0), true,
                                   false, false);
    return detail::isErrorValue(result) ? result : regexp;
}

Value* Context::createIteratorWrapper(Value* iterated, Value* nextMethod,
                                      std::string_view bindName) {
    iterated = materialize(iterated);
    if (iterated == oomValue_) return oomValue_;
    nextMethod = materialize(nextMethod);
    if (nextMethod == oomValue_) return oomValue_;
    PinGuard pinIterated(iterated);
    PinGuard pinNext(nextMethod);
    auto* d = gc_->allocData<IteratorWrapperData>();
    if (d == nullptr) return oomValue_;
    d->iterated = iterated;
    d->nextMethod = nextMethod;
    Value* wrapper = createTracked(getIteratorWrapperType(), d, bindName);
    // 自动挂 %WrapForValidIteratorPrototype%（bootstrap 期间尚未建立，跳过）
    if (wrapper != oomValue_ && iteratorWrapperPrototype_ != nullptr) {
        static_cast<ObjectData*>(wrapper->data())->prototype = iteratorWrapperPrototype_;
    }
    return wrapper;
}

Value* Context::createIteratorHelper(Value* underlying, Value* nextMethod,
                                     IteratorHelperKind kind, Value* callback,
                                     double counter, std::string_view bindName) {
    underlying = materialize(underlying);
    if (underlying == oomValue_) return oomValue_;
    nextMethod = materialize(nextMethod);
    if (nextMethod == oomValue_) return oomValue_;
    callback = materialize(callback);
    if (callback == oomValue_) return oomValue_;
    PinGuard pinUnderlying(underlying);
    PinGuard pinNext(nextMethod);
    PinGuard pinCallback(callback);
    auto* d = gc_->allocData<IteratorHelperData>();
    if (d == nullptr) return oomValue_;
    d->underlying = underlying;
    d->nextMethod = nextMethod;
    d->callback = callback;
    d->kind = kind;
    d->counter = counter;
    Value* helper = createTracked(getIteratorHelperType(), d, bindName);
    if (helper != oomValue_ && iteratorHelperPrototype_ != nullptr) {
        static_cast<ObjectData*>(helper->data())->prototype = iteratorHelperPrototype_;
    }
    return helper;
}

Value* Context::createWeakRef(Value* target, std::string_view bindName) {
    target = materialize(target);
    if (target == oomValue_) return oomValue_;
    PinGuard pinTarget(target);
    auto* d = gc_->allocData<WeakRefData>();
    if (d == nullptr) return oomValue_;
    d->target = target;
    Value* ref = createTracked(getWeakRefType(), d, bindName);
    if (ref == oomValue_) return ref;
    if (weakRefPrototype_ != nullptr) {
        static_cast<ObjectData*>(ref->data())->prototype = weakRefPrototype_;
    }
    return ref;
}

Value* Context::createFinalizationRegistry(Value* cleanupCallback,
                                           std::string_view bindName) {
    cleanupCallback = materialize(cleanupCallback);
    if (cleanupCallback == oomValue_) return oomValue_;
    PinGuard pinCallback(cleanupCallback);
    auto* d = gc_->allocData<FinalizationRegistryData>();
    if (d == nullptr) return oomValue_;
    d->cleanupCallback = cleanupCallback;
    Value* registry = createTracked(getFinalizationRegistryType(), d, bindName);
    if (registry == oomValue_) return registry;
    if (finalizationRegistryPrototype_ != nullptr) {
        static_cast<ObjectData*>(registry->data())->prototype =
            finalizationRegistryPrototype_;
    }
    return registry;
}

Value* Context::createCollection(CollectionKind kind, std::string_view bindName) {
    auto* d = gc_->allocData<CollectionData>();
    if (d == nullptr) return oomValue_;
    d->kind = kind;
    Value* collection = createTracked(getCollectionType(), d, bindName);
    if (collection == oomValue_) return collection;
    Value* proto = nullptr;
    switch (kind) {
        case CollectionKind::Map: proto = mapPrototype_; break;
        case CollectionKind::Set: proto = setPrototype_; break;
        case CollectionKind::WeakMap: proto = weakMapPrototype_; break;
        case CollectionKind::WeakSet: proto = weakSetPrototype_; break;
    }
    if (proto != nullptr) {
        static_cast<ObjectData*>(collection->data())->prototype = proto;
    }
    return collection;
}

Value* Context::createCollectionIterator(Value* collection,
                                         CollectionIterationKind kind,
                                         std::string_view bindName) {
    auto* d = gc_->allocData<CollectionIteratorData>();
    if (d == nullptr) return oomValue_;
    d->collection = collection;
    d->kind = kind;
    Value* iterator = createTracked(getCollectionIteratorType(), d, bindName);
    if (iterator == oomValue_) return iterator;
    CollectionData* cd = asCollection(collection);
    Value* proto = nullptr;
    if (cd != nullptr) {
        proto = cd->kind == CollectionKind::Set ? setIteratorPrototype_
                                                : mapIteratorPrototype_;
    }
    if (proto != nullptr) {
        static_cast<ObjectData*>(iterator->data())->prototype = proto;
    }
    return iterator;
}

Value* Context::createDate(double timeValue, std::string_view bindName) {
    auto* d = gc_->allocData<DateData>();
    if (d == nullptr) return oomValue_;
    d->timeValue = timeValue;
    Value* date = createTracked(getDateType(), d, bindName);
    if (date != oomValue_ && datePrototype_ != nullptr) {
        static_cast<ObjectData*>(date->data())->prototype = datePrototype_;
    }
    return date;
}

Value* Context::createArrayBuffer(size_t byteLength, std::string_view bindName) {
    auto* d = gc_->allocData<ArrayBufferData>();
    if (d == nullptr) return oomValue_;
    try {
        d->bytes.resize(byteLength);
    } catch (...) {
        return oomValue_;
    }
    Value* buffer = createTracked(getArrayBufferType(), d, bindName);
    if (buffer != oomValue_ && arrayBufferPrototype_ != nullptr) {
        static_cast<ObjectData*>(buffer->data())->prototype = arrayBufferPrototype_;
    }
    return buffer;
}

Value* Context::createSharedArrayBuffer(std::shared_ptr<SharedBufferBlock> block,
                                        std::string_view bindName) {
    if (!block) return oomValue_;
    auto* d = gc_->allocData<ArrayBufferData>();
    if (d == nullptr) return oomValue_;
    d->shared = std::move(block);
    Value* buffer = createTracked(getSharedArrayBufferType(), d, bindName);
    if (buffer != oomValue_ && sharedArrayBufferPrototype_ != nullptr) {
        static_cast<ObjectData*>(buffer->data())->prototype =
            sharedArrayBufferPrototype_;
    }
    return buffer;
}

Value* Context::createDataView(Value* buffer, size_t byteOffset, size_t byteLength,
                               std::string_view bindName) {
    auto* d = gc_->allocData<DataViewData>();
    if (d == nullptr) return oomValue_;
    d->buffer = buffer;
    d->byteOffset = byteOffset;
    d->byteLength = byteLength;
    Value* view = createTracked(getDataViewType(), d, bindName);
    if (view != oomValue_ && dataViewPrototype_ != nullptr) {
        static_cast<ObjectData*>(view->data())->prototype = dataViewPrototype_;
    }
    return view;
}

Value* Context::createTypedArray(Value* buffer, size_t byteOffset, size_t length,
                                 TypedArrayKind kind, std::string_view bindName) {
    auto* d = gc_->allocData<TypedArrayData>();
    if (d == nullptr) return oomValue_;
    d->buffer = buffer;
    d->byteOffset = byteOffset;
    d->length = length;
    d->kind = kind;
    Value* view = createTracked(getTypedArrayType(), d, bindName);
    if (view != oomValue_) {
        Value* proto = typedArrayPrototypes_[static_cast<size_t>(kind)];
        if (proto != nullptr) {
            static_cast<ObjectData*>(view->data())->prototype = proto;
        }
    }
    return view;
}

Value* Context::createIntlNumberFormat(const NJS_IntlBackend* backend,
                                       NJS_IntlFormatter* formatter,
                                       std::string_view locale,
                                       std::string_view bindName) {
    auto* d = gc_->allocData<IntlNumberFormatData>();
    if (d == nullptr) {
        if (formatter != nullptr && backend != nullptr &&
            backend->formatter_destroy != nullptr) {
            backend->formatter_destroy(formatter);
        }
        return oomValue_;
    }
    d->backend = backend;
    d->formatter = formatter;
    d->locale = std::string(locale);
    Value* object = createTracked(getIntlNumberFormatType(), d, bindName);
    if (object != oomValue_ && intlNumberFormatPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            intlNumberFormatPrototype_;
    }
    return object;
}

Value* Context::createIntlDateTimeFormat(const NJS_IntlBackend* backend,
                                         NJS_IntlFormatter* formatter,
                                         std::string_view locale,
                                         std::string_view bindName) {
    auto* d = gc_->allocData<IntlDateTimeFormatData>();
    if (d == nullptr) {
        if (formatter != nullptr && backend != nullptr &&
            backend->formatter_destroy != nullptr) {
            backend->formatter_destroy(formatter);
        }
        return oomValue_;
    }
    d->backend = backend;
    d->formatter = formatter;
    d->locale = std::string(locale);
    Value* object = createTracked(getIntlDateTimeFormatType(), d, bindName);
    if (object != oomValue_ && intlDateTimeFormatPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            intlDateTimeFormatPrototype_;
    }
    return object;
}

Value* Context::createIntlCollator(const NJS_IntlBackend* backend,
                                   NJS_IntlCollator* collator,
                                   std::string_view locale,
                                   std::string_view bindName) {
    auto* d = gc_->allocData<IntlCollatorData>();
    if (d == nullptr) {
        if (collator != nullptr && backend != nullptr &&
            backend->collator_destroy != nullptr) {
            backend->collator_destroy(collator);
        }
        return oomValue_;
    }
    d->backend = backend;
    d->collator = collator;
    d->locale = std::string(locale);
    Value* object = createTracked(getIntlCollatorType(), d, bindName);
    if (object != oomValue_ && intlCollatorPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            intlCollatorPrototype_;
    }
    return object;
}

Value* Context::createIntlPluralRules(const NJS_IntlBackend* backend,
                                      NJS_IntlPluralRules* rules,
                                      std::string_view locale,
                                      std::string_view bindName) {
    auto* d = gc_->allocData<IntlPluralRulesData>();
    if (d == nullptr) {
        if (rules != nullptr && backend != nullptr &&
            backend->plural_rules_destroy != nullptr) {
            backend->plural_rules_destroy(rules);
        }
        return oomValue_;
    }
    d->backend = backend;
    d->rules = rules;
    d->locale = std::string(locale);
    Value* object = createTracked(getIntlPluralRulesType(), d, bindName);
    if (object != oomValue_ && intlPluralRulesPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            intlPluralRulesPrototype_;
    }
    return object;
}

Value* Context::createIntlRelativeTimeFormat(
    const NJS_IntlBackend* backend, NJS_IntlRelativeTimeFormat* formatter,
    std::string_view locale, std::string_view bindName) {
    auto* d = gc_->allocData<IntlRelativeTimeFormatData>();
    if (d == nullptr) {
        if (formatter != nullptr && backend != nullptr &&
            backend->relative_time_format_destroy != nullptr) {
            backend->relative_time_format_destroy(formatter);
        }
        return oomValue_;
    }
    d->backend = backend;
    d->formatter = formatter;
    d->locale = std::string(locale);
    Value* object = createTracked(getIntlRelativeTimeFormatType(), d, bindName);
    if (object != oomValue_ && intlRelativeTimeFormatPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            intlRelativeTimeFormatPrototype_;
    }
    return object;
}

Value* Context::createIntlListFormat(const NJS_IntlBackend* backend,
                                     NJS_IntlListFormat* formatter,
                                     std::string_view locale,
                                     std::string_view bindName) {
    auto* d = gc_->allocData<IntlListFormatData>();
    if (d == nullptr) {
        if (formatter != nullptr && backend != nullptr &&
            backend->list_format_destroy != nullptr) {
            backend->list_format_destroy(formatter);
        }
        return oomValue_;
    }
    d->backend = backend;
    d->formatter = formatter;
    d->locale = std::string(locale);
    Value* object = createTracked(getIntlListFormatType(), d, bindName);
    if (object != oomValue_ && intlListFormatPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            intlListFormatPrototype_;
    }
    return object;
}

Value* Context::createIntlDisplayNames(const NJS_IntlBackend* backend,
                                       NJS_IntlDisplayNames* names,
                                       std::string_view locale,
                                       std::string_view bindName) {
    auto* d = gc_->allocData<IntlDisplayNamesData>();
    if (d == nullptr) {
        if (names != nullptr && backend != nullptr &&
            backend->display_names_destroy != nullptr) {
            backend->display_names_destroy(names);
        }
        return oomValue_;
    }
    d->backend = backend;
    d->names = names;
    d->locale = std::string(locale);
    Value* object = createTracked(getIntlDisplayNamesType(), d, bindName);
    if (object != oomValue_ && intlDisplayNamesPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            intlDisplayNamesPrototype_;
    }
    return object;
}

Value* Context::createIntlSegmenter(const NJS_IntlBackend* backend,
                                    NJS_IntlSegmenter* segmenter,
                                    std::string_view locale,
                                    std::string_view bindName) {
    auto* d = gc_->allocData<IntlSegmenterData>();
    if (d == nullptr) {
        if (segmenter != nullptr && backend != nullptr &&
            backend->segmenter_destroy != nullptr) {
            backend->segmenter_destroy(segmenter);
        }
        return oomValue_;
    }
    d->backend = backend;
    d->segmenter = segmenter;
    d->locale = std::string(locale);
    Value* object = createTracked(getIntlSegmenterType(), d, bindName);
    if (object != oomValue_ && intlSegmenterPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            intlSegmenterPrototype_;
    }
    return object;
}

Value* Context::createIntlSegments(std::string_view input,
                                   std::vector<size_t> starts,
                                   std::vector<size_t> lengths, Value* records,
                                   std::string_view bindName) {
    auto* d = gc_->allocData<IntlSegmentsData>();
    if (d == nullptr) return oomValue_;
    d->input = std::string(input);
    d->starts = std::move(starts);
    d->lengths = std::move(lengths);
    d->records = records;
    Value* object = createTracked(getIntlSegmentsType(), d, bindName);
    if (object != oomValue_ && intlSegmentsPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            intlSegmentsPrototype_;
    }
    return object;
}

Value* Context::createIntlLocale(std::string_view localeName,
                                 std::string_view timeZone,
                                 std::string_view bindName) {
    auto* d = gc_->allocData<IntlLocaleData>();
    if (d == nullptr) return oomValue_;
    d->localeName = std::string(localeName);
    d->timeZone = std::string(timeZone);
    Value* object = createTracked(getIntlLocaleType(), d, bindName);
    if (object != oomValue_ && intlLocalePrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            intlLocalePrototype_;
    }
    return object;
}

void Context::retainCode(std::unique_ptr<vm::Code> code) {
    evalCodes_.push_back(std::move(code));
}

Value* Context::createWorkerObject(IData* data, std::string_view bindName) {
    Value* object = createTracked(getWorkerType(), data, bindName);
    if (object != oomValue_ && workerPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype = workerPrototype_;
    }
    return object;
}

Value* Context::createMessagePortObject(IData* data,
                                        std::string_view bindName) {
    Value* object = createTracked(getMessagePortType(), data, bindName);
    if (object != oomValue_ && messagePortPrototype_ != nullptr) {
        static_cast<ObjectData*>(object->data())->prototype =
            messagePortPrototype_;
    }
    return object;
}

// —— Error 对象（ADR-038）——

namespace {

// 把 SourcePosition 渲染成 "filename:line:column"；未知位置返回空串。
std::string renderPosition(const SourcePosition& pos) {
    if (pos.filename.empty()) return {};
    if (pos.line == 0) return pos.filename;
    if (pos.column == 0) return pos.filename + ":" + std::to_string(pos.line);
    return pos.filename + ":" + std::to_string(pos.line) + ":" +
           std::to_string(pos.column);
}

// 渲染 stack：首行 "Name: message"（message 空则只有 Name），
// 随后每帧一行 "    at name (position)"（position 未知则只有 name）。
// 帧按最近调用在前（自顶向下）输出，与 V8 一致。
std::string renderStack(const std::vector<CallFrame>& frames, std::string_view name,
                        std::string_view message) {
    std::string out(name);
    if (!message.empty()) {
        out += ": ";
        out += message;
    }
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
        out += "\n    at ";
        out += it->name.empty() ? "<anonymous>" : it->name;
        std::string pos = renderPosition(it->position);
        if (!pos.empty()) {
            out += " (";
            out += pos;
            out += ")";
        }
    }
    return out;
}

}  // namespace

Value* Context::createError(std::string_view message, std::string_view name,
                            const SourcePosition& position, std::string_view bindName) {
    auto* d = gc_->allocData<ErrorData>();
    if (d == nullptr) return oomValue_;
    Value* err = createTracked(getErrorType(), d, bindName);
    if (err == oomValue_) return err;
    PinGuard pinErr(err);

    // 原型：%Error.prototype%（bootstrap 期间尚未建立，跳过）
    if (errorPrototype_ != nullptr) {
        static_cast<ObjectData*>(err->data())->prototype = errorPrototype_;
    }

    // message：非空才定义（ES2024 §20.5.1.1 step 3：undefined 时不建属性）
    if (!message.empty()) {
        Value* msg = createString(message);
        if (msg == oomValue_) return msg;
        if (defineProperty(err, "message", msg, true, false, true)->type()->kind() ==
            TypeKind::Exception) {
            return oomValue_;
        }
    }

    // stack：渲染调用栈快照存入 ErrorData 内部字段（Error.prototype.stack
    // 访问器读取）。用 trace(position) 而非直接读 callStack_：栈顶帧的位置
    // （出错点）只有调用方知道，trace 会 clone 并用 position 补全栈顶帧。
    d->stackText = renderStack(trace(position), name, message);
    return err;
}

// P4：属性操作内部可能分配并触发 GC。调用方常传入刚创建的匿名临时值
// （如 setProperty(obj, "length", createNumber(n))），这些值不在作用域根上，
// 必须在操作期间显式钉住，否则会在中途被回收成悬垂指针。
Value* Context::getProperty(Value* obj, Value* key) {
    NEO_PERF_SCOPE(get_property);
    PinGuard pinObj(obj);
    PinGuard pinKey(key);
    return obj->type()->getProperty(this, obj, key);
}

Value* Context::setProperty(Value* obj, Value* key, Value* value) {
    PinGuard pinObj(obj);
    PinGuard pinKey(key);
    PinGuard pinValue(value);
    return obj->type()->setProperty(this, obj, key, value);
}

Value* Context::hasProperty(Value* obj, Value* key) {
    PinGuard pinObj(obj);
    PinGuard pinKey(key);
    return obj->type()->hasProperty(this, obj, key);
}

Value* Context::deleteProperty(Value* obj, Value* key) {
    PinGuard pinObj(obj);
    PinGuard pinKey(key);
    return obj->type()->deleteProperty(this, obj, key);
}

Value* Context::deleteIdentifier(std::string_view name) {
    // with 对象属性：DeleteBinding 作用于对象环境记录。
    Value* withObject = nullptr;
    Value* withKey = nullptr;
    if (current()->getWithBindingChain(name, withObject, withKey)) {
        return deleteProperty(withObject, withKey);
    }
    // 声明绑定（函数内 var/形参、全局 let/const）不可删除；只有 sloppy
    // 直接 eval 新建的 var/函数绑定可删除（§19.2.1.3）。
    for (Scope* s = current(); s != nullptr; s = s->parent()) {
        if (s->deleteBinding(name)) return createBoolean(true);
        if (s->lookupBinding(name) != nullptr) return createBoolean(false);
    }
    // 全局对象记录：只有自有属性可删；不存在视为已删除（返回 true）。
    Value* key = createString(name);
    if (key == oomValue_) return key;
    PropertyKey pk;
    if (Value* err = neo::core::toPropertyKey(this, key, pk)) return err;
    bool exists = false;
    Property out;
    if (Value* err = globalObject_->type()->getOwnProperty(
            this, globalObject_, pk, exists, out)) {
        return err;
    }
    if (!exists) return createBoolean(true);
    return deleteProperty(globalObject_, key);
}

// 内部 [[DefineOwnProperty]] / [[SetPrototypeOf]] 返回 Boolean：
// false 表示操作失败，公共 API 按规范转为 TypeError；Exception 原样透传。
Value* Context::defineProperty(Value* obj, Value* key, Value* value,
                               bool writable, bool enumerable, bool configurable) {
    PinGuard pinObj(obj);
    PinGuard pinKey(key);
    PinGuard pinValue(value);
    Value* r = obj->type()->defineProperty(this, obj, key, value, writable, enumerable,
                                           configurable);
    if (detail::isErrorValue(r)) return r;
    // Boolean = 规范结果；其他值 = 透传型（Uninitialized/Interrupt）原样返回。
    if (r->type()->kind() != TypeKind::Boolean) return r;
    if (!detail::toBoolean(r)) return detail::typeError(this, "Cannot define property");
    return value;
}

Value* Context::defineAccessor(Value* obj, Value* key, Value* getter, Value* setter,
                               bool enumerable, bool configurable) {
    Value* r = obj->type()->defineAccessor(this, obj, key, getter, setter, enumerable,
                                           configurable);
    if (detail::isErrorValue(r)) return r;
    if (r->type()->kind() != TypeKind::Boolean) return r;
    if (!detail::toBoolean(r)) return detail::typeError(this, "Cannot define accessor property");
    return obj;
}

Value* Context::defineAccessorPartial(Value* obj, Value* key, Value* getter,
                                      bool hasGetter, Value* setter,
                                      bool hasSetter, bool enumerable,
                                      bool configurable) {
    PropertyKey pk;
    if (Value* err = neo::core::toPropertyKey(this, key, pk)) return err;
    PropertyDescriptor desc;
    desc.hasGetter = hasGetter;
    desc.getter = hasGetter ? getter : nullptr;
    desc.hasSetter = hasSetter;
    desc.setter = hasSetter ? setter : nullptr;
    desc.hasEnumerable = true;
    desc.enumerable = enumerable;
    desc.hasConfigurable = true;
    desc.configurable = configurable;
    Value* r = obj->type()->definePropertyFromDescriptor(this, obj, pk, desc);
    if (detail::isErrorValue(r)) return r;
    if (r->type()->kind() == TypeKind::Boolean && !detail::toBoolean(r)) {
        return detail::typeError(this, "Cannot define accessor property");
    }
    return obj;
}

Value* Context::getPrototype(Value* obj) {
    return obj->type()->getPrototype(this, obj);
}

Value* Context::setPrototype(Value* obj, Value* proto) {
    Value* r = obj->type()->setPrototype(this, obj, proto);
    if (detail::isErrorValue(r)) return r;
    if (r->type()->kind() != TypeKind::Boolean) return r;
    if (!detail::toBoolean(r)) return detail::typeError(this, "Cannot set prototype");
    return obj;
}

Value* Context::ownPropertyKeys(Value* obj, bool enumerableOnly, bool includeSymbols) {
    std::vector<Value*> keys;
    std::vector<std::unique_ptr<PinGuard>> keyPins;
    if (Value* err = neo::core::ownPropertyKeys(this, obj, enumerableOnly, includeSymbols,
                                               keys, &keyPins)) {
        return err;
    }
    Value* arr = createArray();
    if (arr == oomValue_) return arr;
    auto* d = static_cast<ArrayData*>(arr->data());
    for (size_t i = 0; i < keys.size(); ++i) {
        d->setElement(static_cast<uint32_t>(i), keys[i]);
    }
    return arr;
}

Value* Context::ownEnumerableStringKeys(Value* obj) {
    return ownPropertyKeys(obj, true, false);
}

Value* Context::forInKeys(Value* obj) {
    TypeKind kind = obj->type()->kind();
    if (kind == TypeKind::Null || kind == TypeKind::Undefined) {
        return createArray();
    }
    Value* target = obj;
    if (!detail::isObjectKind(kind)) {
        target = createPrimitiveWrapper(obj);
        if (target == oomValue_) return target;
    }
    PinGuard pinTarget(target);

    // 扁平条目 [owner, key, owner, key, ...]：保留 owner 以便处理时重新
    // 查询描述符（删除/非 enumerable 的键必须跳过）。
    // entries 中的 Value 只被 C++ 向量引用，后续 ownPropertyKeys/createArray
    // 等分配可能触发 GC，必须逐个 pin 住，否则会被回收后复用成别的类型。
    std::vector<Value*> entries;
    std::vector<std::unique_ptr<PinGuard>> entryPins;
    // ownPropertyKeys 返回的键是匿名 Value，须在整轮枚举期间保活。
    std::vector<std::unique_ptr<PinGuard>> keyPins;
    std::unordered_set<std::string> seen;
    Value* current = target;
    while (current != nullptr &&
           detail::isObjectKind(current->type()->kind())) {
        std::vector<Value*> own;
        if (Value* err = neo::core::ownPropertyKeys(this, current, false, false,
                                                    own, &keyPins)) {
            return err;
        }
        for (Value* key : own) {
            if (key->type()->kind() != TypeKind::String) continue;
            const std::string& name =
                static_cast<StringData*>(key->data())->value;
            // 遮蔽判定不看 enumerable：前层处理过的名字不再从原型产出。
            if (!seen.insert(name).second) continue;
            entries.push_back(current);
            entryPins.push_back(std::make_unique<PinGuard>(current));
            entries.push_back(key);
            entryPins.push_back(std::make_unique<PinGuard>(key));
        }
        Value* proto = getPrototype(current);
        if (detail::isErrorValue(proto)) return proto;
        current = proto;
    }

    Value* arr = createArray();
    if (arr == oomValue_) return arr;
    PinGuard pinArr(arr);
    auto* data = static_cast<ArrayData*>(arr->data());
    for (size_t i = 0; i < entries.size(); ++i) {
        data->setElement(static_cast<uint32_t>(i), entries[i]);
    }
    return arr;
}

Value* Context::isEnumerableOwn(Value* obj, Value* key) {
    PropertyKey pk;
    if (Value* err = neo::core::toPropertyKey(this, key, pk)) return err;
    Property desc;
    bool exists = false;
    if (Value* err = obj->type()->getOwnProperty(this, obj, pk, exists, desc)) {
        return err;
    }
    return createBoolean(exists && desc.enumerable);
}

Value* Context::setClosure(Value* fn, std::string_view name) {
    // 仅对 Function 类型有效
    if (fn->type()->kind() != TypeKind::Function) {
        std::string msg = std::string(fn->type()->name()) + " is not a function";
        return detail::typeError(this, msg);
    }
    auto* d = static_cast<FunctionData*>(fn->data());
    // Environment 模式：名字运行时沿定义点环境链查找，不做静态 slot 捕获。
    // 否则静态捕获会遮蔽 eval 之后注入的绑定（under-capture）。
    if (d->capturesEnvironment) return fn;
    // with 属性：复制对象环境记录（withObject + key），而非当前值。
    // 属性后续被 setProperty 重新赋值时，闭包仍能读到新值。
    Value* withObject = nullptr;
    Value* withKey = nullptr;
    if (current()->withBindingCaptureChain(name, withObject, withKey)) {
        (void)d->closureScope->defineWith(name, withObject, withKey);
        return fn;
    }
    // 导入绑定：复制共享槽位（不是当前值），闭包读取始终看到导出方最新值。
    if (current()->bindingKindChain(name) == Scope::BindingKind::Import) {
        // 已捕获同名绑定视为幂等（与直接绑定的 define 语义一致）。
        (void)current()->copyImportBindingTo(d->closureScope, name);
        return fn;
    }
    // 沿当前作用域链查找闭包变量
    Value* v = current()->lookupChain(name);
    if (v == nullptr) {
        std::string msg = "Closure variable '" + std::string(name) + "' is not defined";
        return detail::referenceError(this, msg);
    }
    if (detail::isErrorValue(v)) return v;
    // 全局对象属性（内建、全局 var/函数声明）没有 Binding 条目：不能捕获
    // 当前值快照——全局函数声明会先占位 undefined、随后 store 替换属性值，
    // 快照会永久指向占位值。此类名字留给运行时沿作用域链（GlobalScope）
    // 动态读取。
    const Scope::Binding* source = current()->lookupBindingChain(name);
    if (source == nullptr) return fn;
    // 绑定 = 共享同一 Value（ADR-013 §2）：closureScope 登记同一 Value。
    // mutability 属于绑定，捕获时必须复制（const 捕获后仍不可写）。
    // 捕获时仍在 TDZ 的槽位：外层 initialize 会原地替换同一 Value 的 meta，
    // 故标记 sharedTdz，由读取方按槽位当前类型动态判定。
    d->closureScope->define(
        name, v, source->mutableBinding, true, false,
        v->type()->kind() == TypeKind::Uninitialized);
    if (Scope::Binding* captured = d->closureScope->lookupBinding(name)) {
        captured->assignmentSilent = source->assignmentSilent;
    }
    return fn;
}

Value* Context::setClosureAt(Value* fn, std::string_view name,
                             uint32_t slot) {
    if (fn->type()->kind() != TypeKind::Function) {
        std::string msg = std::string(fn->type()->name()) + " is not a function";
        return detail::typeError(this, msg);
    }
    auto* d = static_cast<FunctionData*>(fn->data());
    if (d->capturesEnvironment) return fn;
    // with 属性与导入绑定按名字定义（槽位留空，读取侧回退名字查找）。
    Value* withObject = nullptr;
    Value* withKey = nullptr;
    if (current()->withBindingCaptureChain(name, withObject, withKey)) {
        (void)d->closureScope->defineWith(name, withObject, withKey);
        return fn;
    }
    if (current()->bindingKindChain(name) == Scope::BindingKind::Import) {
        (void)current()->copyImportBindingTo(d->closureScope, name);
        return fn;
    }
    Value* v = current()->lookupChain(name);
    if (v == nullptr) {
        std::string msg = "Closure variable '" + std::string(name) + "' is not defined";
        return detail::referenceError(this, msg);
    }
    if (detail::isErrorValue(v)) return v;
    const Scope::Binding* source = current()->lookupBindingChain(name);
    if (source == nullptr) return fn;
    // 静态捕获槽位：与 setClosure 相同的共享 Value / mutability / sharedTdz。
    d->closureScope->defineAtSlot(
        slot, name, v, source->mutableBinding, true, false,
        v->type()->kind() == TypeKind::Uninitialized);
    if (Scope::Binding* captured = d->closureScope->lookupBinding(name)) {
        captured->assignmentSilent = source->assignmentSilent;
    }
    return fn;
}

Value* Context::captureValue(Value* fn, std::string_view name, Value* value) {
    if (fn->type()->kind() != TypeKind::Function) {
        return detail::typeError(this, "captureValue target is not a function");
    }
    auto* d = static_cast<FunctionData*>(fn->data());
    // 直接注入闭包作用域（不查作用域链）。重复注入同名视为内部错误。
    if (!d->closureScope->define(name, value)) {
        return detail::typeError(this, "captureValue: duplicate name '" +
                                           std::string(name) + "'");
    }
    return fn;
}

// —— Promise（ADR-043）——

Value* Context::createPromise(std::string_view bindName) {
    auto* d = gc_->allocData<PromiseData>();
    if (d == nullptr) return oomValue_;
    // [[PromiseResult]] 在 Pending 期间为 undefined
    d->result = createUndefined();
    if (d->result == oomValue_) return d->result;
    Value* p = createTracked(getPromiseType(), d, bindName);
    if (p == oomValue_) return p;
    if (promisePrototype_ != nullptr) {
        static_cast<ObjectData*>(p->data())->prototype = promisePrototype_;
    }
    return p;
}

// —— 控制流信号（ADR-046）——

Value* Context::createInterrupt(InterruptKind kind, uint64_t offset, Value* value) {
    // 无载荷时用 undefined（value 契约上永不为 nullptr）
    Value* payload = value != nullptr ? value : createUndefined();
    payload = materialize(payload);
    if (payload == oomValue_) return payload;
    PinGuard pinPayload(payload);
    auto* d = gc_->allocData<InterruptData>(kind, offset, payload);
    if (d == nullptr) return oomValue_;
    return createTracked(getInterruptType(), d, {});
}

// —— 协程（ADR-045）——

Value* Context::createCoroutine(Value* target, Value* receiver, size_t argc, Value* argv[],
                                std::string_view bindName) {
    if (target == nullptr || target->type()->kind() != TypeKind::Function) {
        return detail::typeError(this, "coroutine target is not a function");
    }
    auto* fd = static_cast<FunctionData*>(target->data());
    // 绑定函数没有自己的函数体，不能作为协程 target。
    if (fd->boundTarget != nullptr) {
        return detail::typeError(this, "coroutine target is not resumable");
    }
    if (!fd->isScript && fd->native == nullptr) {
        return detail::typeError(this, "coroutine target is not resumable");
    }

    // 参数会写入协程执行作用域，须先物化 immediate（ADR-068）。
    receiver = materialize(receiver);
    if (receiver == oomValue_) return receiver;
    // 物化产物在写入协程 data 前只被 C++ 局部变量持有；后续 materialize 或
    // createTracked 内的 maybeCollect 会把它们当作不可达回收，须逐个钉住。
    PinGuard pinReceiver(receiver);
    std::vector<Value*> matArgs;
    std::vector<std::unique_ptr<PinGuard>> argPins;
    Value** args = argv;
    if (argc > 0) {
        matArgs.resize(argc);
        argPins.reserve(argc);
        for (size_t i = 0; i < argc; ++i) {
            matArgs[i] = materialize(argv[i]);
            if (matArgs[i] == oomValue_) return matArgs[i];
            argPins.push_back(std::make_unique<PinGuard>(matArgs[i]));
        }
        args = matArgs.data();
    }

    // script 生成器：调用时同步执行参数绑定（可能抛错），保存 BodyStart 现场。
    // async 函数也走协程，但不是生成器（无 BodyStart），仍由首次 resume 运行。
    GeneratorPrelude prelude;
    if (fd->isScript && fd->generator) {
        prelude = prepareGeneratorCoroutine(this, target, receiver, argc, args);
        if (prelude.error != nullptr) return prelude.error;
    }

    auto* d = gc_->allocData<CoroutineData>();
    if (d == nullptr) {
        if (prelude.execScope != nullptr) prelude.execScope->destroySelf();
        delete prelude.vmState;
        return oomValue_;
    }
    d->state = CoroutineState::Suspended;
    d->resumePoint = 0;
    d->target = target;
    d->receiver = receiver != nullptr ? receiver : createUndefined();
    if (d->receiver == oomValue_) return d->receiver;
    d->yielded = createUndefined();
    if (d->yielded == oomValue_) return d->yielded;
    d->sentValue = createUndefined();
    if (d->sentValue == oomValue_) return d->sentValue;
    if (argc > 0) d->initialArgs.assign(args, args + argc);
    d->execScope = prelude.execScope;
    d->vmState = prelude.vmState;
    // 恢复驱动按 target 种类选择：script 函数走 VM 状态快照，native 走阶段机。
    d->resume = fd->isScript ? resumeScriptCoroutine : resumeNativeCoroutine;

    Value* co = createTracked(getCoroutineType(), d, bindName);
    if (co == oomValue_) return co;
    PinGuard pinCo(co);
    // 实例原型取 target.prototype（OrdinaryCreateFromConstructor 语义）：
    // 生成器函数的 fn.prototype 已挂到 %GeneratorPrototype% 下；
    // 取不到对象原型时回退 Object.prototype。
    Value* proto = getProperty(target, "prototype");
    if (detail::isObjectKind(proto->type()->kind())) {
        static_cast<ObjectData*>(co->data())->prototype = proto;
    } else if (generatorPrototype_ != nullptr) {
        // GetPrototypeFromConstructor 的 intrinsicDefaultProto 是
        // %GeneratorPrototype%（§27.5.1.2）。
        static_cast<ObjectData*>(co->data())->prototype = generatorPrototype_;
    } else if (objectPrototype_ != nullptr) {
        static_cast<ObjectData*>(co->data())->prototype = objectPrototype_;
    }
    return co;
}

Value* Context::createAsyncGenerator(Value* target, Value* receiver, size_t argc,
                                     Value* argv[], std::string_view bindName) {
    if (target == nullptr || target->type()->kind() != TypeKind::Function) {
        return detail::typeError(this, "async generator target is not a function");
    }
    auto* fd = static_cast<FunctionData*>(target->data());
    if (fd->boundTarget != nullptr || fd->native == nullptr) {
        return detail::typeError(this, "async generator target is not resumable");
    }

    // 参数会写入协程执行作用域，须先物化 immediate（ADR-068）。
    receiver = materialize(receiver);
    if (receiver == oomValue_) return receiver;
    // 同 createCoroutine：物化产物在写入 data 前须逐个钉住。
    PinGuard pinReceiver(receiver);
    std::vector<Value*> matArgs;
    std::vector<std::unique_ptr<PinGuard>> argPins;
    Value** args = argv;
    if (argc > 0) {
        matArgs.resize(argc);
        argPins.reserve(argc);
        for (size_t i = 0; i < argc; ++i) {
            matArgs[i] = materialize(argv[i]);
            if (matArgs[i] == oomValue_) return matArgs[i];
            argPins.push_back(std::make_unique<PinGuard>(matArgs[i]));
        }
        args = matArgs.data();
    }

    // script 异步生成器：参数绑定同样在调用时同步完成。
    GeneratorPrelude prelude;
    if (fd->isScript && fd->generator) {
        prelude = prepareGeneratorCoroutine(this, target, receiver, argc, args);
        if (prelude.error != nullptr) return prelude.error;
    }

    auto* d = gc_->allocData<AsyncGeneratorData>();
    if (d == nullptr) {
        if (prelude.execScope != nullptr) prelude.execScope->destroySelf();
        delete prelude.vmState;
        return oomValue_;
    }
    d->state = CoroutineState::Suspended;
    d->asyncState = AsyncGeneratorState::SuspendedStart;
    d->resumePoint = 0;
    d->target = target;
    d->receiver = receiver != nullptr ? receiver : createUndefined();
    if (d->receiver == oomValue_) return d->receiver;
    d->yielded = createUndefined();
    if (d->yielded == oomValue_) return d->yielded;
    d->sentValue = createUndefined();
    if (d->sentValue == oomValue_) return d->sentValue;
    if (argc > 0) d->initialArgs.assign(args, args + argc);
    d->execScope = prelude.execScope;
    d->vmState = prelude.vmState;
    d->resume = fd->isScript ? resumeScriptCoroutine : resumeNativeCoroutine;

    Value* gen = createTracked(getAsyncGeneratorType(), d, bindName);
    if (gen == oomValue_) return gen;
    PinGuard pinGen(gen);
    Value* proto = getProperty(target, "prototype");
    if (detail::isObjectKind(proto->type()->kind())) {
        static_cast<ObjectData*>(gen->data())->prototype = proto;
    } else if (asyncGeneratorPrototype_ != nullptr) {
        // intrinsicDefaultProto 是 %AsyncGeneratorPrototype%（§27.6.1.2）。
        static_cast<ObjectData*>(gen->data())->prototype =
            asyncGeneratorPrototype_;
    } else if (objectPrototype_ != nullptr) {
        static_cast<ObjectData*>(gen->data())->prototype = objectPrototype_;
    }
    return gen;
}

Value* Context::resumeCoroutine(Value* coroutine, Value* sentValue) {
    auto* co = asCoroutine(coroutine);
    if (co == nullptr) {
        return detail::typeError(this, "resume target is not a coroutine");
    }
    if (co->state == CoroutineState::Running) {
        return detail::typeError(this, "coroutine is already running");
    }
    if (co->state == CoroutineState::Completed) {
        return createUndefined();
    }
    if (co->resume == nullptr) {
        return detail::typeError(this, "coroutine has no resume driver");
    }

    Value* sent = sentValue != nullptr ? sentValue : createUndefined();
    sent = materialize(sent);
    if (sent == oomValue_) return sent;
    co->sentValue = sent;

    // 协程对象在恢复期间必须存活：它持有孤立的 execScope，而 execScope 只能
    // 经协程对象在标记时递归进来（ADR-044）。栈本身不是 GC 根，故显式钉住。
    coroutine->pinRefInc();
    coroutineStack_.push_back(coroutine);
    CoroutineState prev = co->state;
    co->state = CoroutineState::Running;

    Value* res = co->resume(this, coroutine, sent);

    // runner 正常会写回 Suspended/Completed；若中途异常返回，恢复原状态以便重试。
    if (co->state == CoroutineState::Running) co->state = prev;
    coroutineStack_.pop_back();
    coroutine->pinRefDec();
    return res;
}

// —— 错误值创建（ADR-006 异常即值 + ADR-017 §4 Fatal）——

Value* Context::createException(Value* child) {
    child = materialize(child);
    if (child == oomValue_) return child;
    PinGuard pinChild(child);
    return createTracked(getExceptionType(), gc_->allocData<ExceptionData>(child), {});
}

Value* Context::createFatal(const char* msg) {
    return createTracked(getFatalType(), gc_->allocData<FatalData>(msg), {});
}

// 规范错误异常（ADR-039）：创建对应 Error 对象并包进 Exception 通道。
// 子类实例的原型改挂到 global 上对应构造函数（bootstrap 期间可能尚未就绪，
// 此时保留 createError 挂的 %Error.prototype%，不影响错误传播）。
Value* Context::createErrorException(ErrorKind kind, std::string_view message,
                                     const SourcePosition& position) {
    const char* name = errorKindName(kind);
    Value* err = createError(message, name, position);
    if (err == oomValue_) return err;
    PinGuard pinErr(err);

    if (kind != ErrorKind::Error) {
        Value* ctor = global()->lookup(name);
        if (ctor != nullptr) {
            Value* proto = getProperty(ctor, "prototype");
            if (proto->type()->kind() != TypeKind::Exception) {
                Value* r = setPrototype(err, proto);
                if (r->type()->kind() == TypeKind::Exception) return r;
            }
        }
    }
    return createException(err);
}

// —— 变量定义与赋值（ADR-030 阶段 5）——

namespace {
inline bool isErrorValue(Value* v) {
    return v->type()->kind() == TypeKind::Exception ||
           v->type()->kind() == TypeKind::Fatal;
}
}  // namespace

// 为新 Value 接管而克隆 data（调用方随后 createValue/replaceMeta，会再计一次引用）。
// 简单类型 clone 返回新 data（ref=0），直接交给新 Value 计数即可。
// 复杂对象 clone 按 ADR-019 §2 共享 data 并已 ref++，与新 Value 的计数重复，
// 故此处抵消一次，保证 ref 数恒等于指向该 data 的 Value 数（否则 data 永不释放）。
IData* Context::cloneForNewValue(Value* source) {
    // 立即数化 L2：内联 number 落盘时物化为 NumberData（ref=0，由新 Value 接管）。
    if (source->inlinePrimitive()) {
        return gc_->allocData<NumberData>(source->inlineNumber());
    }
    IData* cloned = source->data()->clone(alloc_);
    if (cloned == nullptr) return nullptr;
    if (cloned == source->data()) {
        cloned->refDec();
    }
    return cloned;
}

// clone source 的 data 到 scope 定义新槽位。失败返回 OOM 哨兵（ADR-031）。
Value* Context::defineCloned(Scope* scope, std::string_view name, Value* source,
                             bool mutableBinding, bool initialized,
                             bool varBinding) {
    IData* cloned = cloneForNewValue(source);
    if (cloned == nullptr) return oomValue_;
    Value* slot = createValueRaw(source->type(), cloned);
    if (slot == nullptr) {
        gc_->releaseData(cloned);
        return oomValue_;
    }
    scope->define(name, slot, mutableBinding, initialized, varBinding);
    return slot;
}

Value* Context::define(std::string_view name, Value* source, bool mutableBinding,
                       bool initialized, bool varBinding) {
    // Exception/Fatal 永远不出现在左右值，提前透传
    if (isErrorValue(source)) return source;
    // 同一作用域重复定义无条件报错：var/let/const 的差异在 Sema 阶段已抹平，
    // 到达 Engine 时定义语义统一（同 scope 不可重复声明，与 strict 无关）。
    // 用 bindingKind 而非 lookup：with 对象属性不是本作用域的声明，不应阻止定义。
    if (current()->bindingKind(name) != Scope::BindingKind::None) {
        std::string msg = "Identifier '" + std::string(name) + "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    return defineCloned(current(), name, source, mutableBinding, initialized,
                        varBinding);
}

Value* Context::initialize(std::string_view name, Value* source) {
    if (isErrorValue(source)) return source;

    for (Scope* s = current(); s != nullptr; s = s->parent()) {
        Scope::Binding* binding = s->lookupBinding(name);
        if (binding == nullptr) continue;
        if (binding->initialized) {
            return detail::typeError(
                this, "Binding '" + std::string(name) +
                          "' has already been initialized");
        }
        IData* cloned = cloneForNewValue(source);
        if (cloned == nullptr) return oomValue_;
        IData* old = binding->value->replaceMeta(source->type(), cloned);
        gc_->releaseData(old);
        binding->initialized = true;
        return binding->value;
    }
    return detail::referenceError(
        this, "Binding '" + std::string(name) + "' is not defined");
}

Value* Context::load(std::string_view name) {
    NEO_PERF_SCOPE(ctx_load);
    for (Scope* s = current(); s != nullptr; s = s->parent()) {
        // with 对象环境记录优先于外层绑定（§9.1.1.2）：内层 with 的属性
        // 遮蔽外层同名变量，必须在继续向外查找前解析。
        Value* withObj = s->withBindingObject(name);
        if (withObj != nullptr) {
            if (detail::isErrorValue(withObj)) return withObj;
            Value* key = createKeyString(name);
            if (key == oomValue()) return key;
            // HasBinding 已返回 true；GetBindingValue 步骤 2 再查一次
            // HasProperty（属性可能在两次检查间被删除）。
            Value* has = hasProperty(withObj, key);
            if (detail::isErrorValue(has)) return has;
            if (!detail::toBoolean(has)) {
                if (hasFlag("strict")) {
                    return detail::referenceError(
                        this, "'" + std::string(name) + "' is not defined");
                }
                return createUndefined();
            }
            return getProperty(withObj, key);
        }
        Scope::Binding* binding = s->lookupBinding(name);
        if (binding != nullptr) {
            // 闭包捕获的绑定共享同一 Value*，其 initialized 标志在捕获时已置真；
            // 外层稍后 initialize 会原地替换 Value 的 meta，故 sharedTdz 绑定
            // 还须看槽位当前是否为 Uninitialized 哨兵。
            if (!binding->initialized ||
                (binding->sharedTdz && binding->value != nullptr &&
                 binding->value->type()->kind() == TypeKind::Uninitialized)) {
                return detail::referenceError(
                    this, "Cannot access '" + std::string(name) +
                              "' before initialization");
            }
            return binding->value;
        }
        // 直接绑定已由上面 lookupBinding 排除，只需判定间接绑定。
        const Scope::BindingKind indirect = s->indirectBindingKind(name);
        if (indirect == Scope::BindingKind::Import) {
            Value* slot = s->lookup(name);
            if (slot != nullptr &&
                slot->type()->kind() == TypeKind::Uninitialized) {
                return detail::referenceError(
                    this, "Cannot access '" + std::string(name) +
                              "' before initialization");
            }
            return slot;
        }
        // 闭包捕获的 with 绑定（不在动态 WithScope 上）：按 GetBindingValue
        // 先 HasProperty 再 Get（HasBinding 已在解析期完成）。
        if (indirect == Scope::BindingKind::With) {
            Value* wobj = nullptr;
            Value* wkey = nullptr;
            bool bound = false;
            Value* err = s->withBindingLookup(name, wobj, wkey, bound);
            if (err != nullptr) return err;
            if (bound) {
                Value* has = hasProperty(wobj, wkey);
                if (detail::isErrorValue(has)) return has;
                if (!detail::toBoolean(has)) {
                    if (hasFlag("strict")) {
                        return detail::referenceError(
                            this, "'" + std::string(name) + "' is not defined");
                    }
                    return createUndefined();
                }
                return getProperty(wobj, wkey);
            }
        }
        // 到达全局作用域：本作用域的直接/间接绑定已在上方排除，只需查
        // global object 属性记录，避免 GlobalScope::lookup 重复探测声明绑定。
        if (s == global_) {
            Value* value =
                static_cast<GlobalScope*>(global_)->lookupObjectRecord(name);
            if (value != nullptr) return value;
            return detail::referenceError(
                this, "'" + std::string(name) + "' is not defined");
        }
    }
    // 作用域链未到达 global_（异常链）：保守回退完整查找。
    // 全局对象记录（GlobalScope::lookup 内含 HasProperty + Get）。
    // 不再从 current() 重新 lookupChain：那会让 with 代理的 HasBinding 被
    // 重复触发（解析期已查过一次）。
    Value* value = global_->lookup(name);
    if (value != nullptr) return value;
    return detail::referenceError(
        this, "'" + std::string(name) + "' is not defined");
}

Value* Context::loadGlobal(std::string_view name) {
    NEO_PERF_SCOPE(ctx_load);
    // Sema 保证该名字是 Script 顶层 var/函数（global object 属性记录），且
    // 未跨越 with、程序无直接 eval：跳过中间作用域与声明记录，直接查对象属性。
    Value* value =
        static_cast<GlobalScope*>(global_)->lookupObjectRecord(name);
    if (value != nullptr) return value;
    return detail::referenceError(
        this, "'" + std::string(name) + "' is not defined");
}

Value* Context::loadSoft(std::string_view name) {
    // typeof 未声明标识符不抛错：完全未解析时返回 undefined。
    // 已解析但未初始化（TDZ/import）仍按 load 报 ReferenceError。
    for (Scope* s = current(); s != nullptr; s = s->parent()) {
        Scope::Binding* binding = s->lookupBinding(name);
        if (binding != nullptr) {
            if (!binding->initialized ||
                (binding->sharedTdz && binding->value != nullptr &&
                 binding->value->type()->kind() == TypeKind::Uninitialized)) {
                return detail::referenceError(
                    this, "Cannot access '" + std::string(name) +
                              "' before initialization");
            }
            return binding->value;
        }
        if (s->indirectBindingKind(name) == Scope::BindingKind::Import) {
            Value* slot = s->lookup(name);
            if (slot != nullptr &&
                slot->type()->kind() == TypeKind::Uninitialized) {
                return detail::referenceError(
                    this, "Cannot access '" + std::string(name) +
                              "' before initialization");
            }
            return slot;
        }
    }
    Value* value = current()->lookupChain(name);
    if (value != nullptr) return value;
    return createUndefined();
}

Value* Context::declareVar(std::string_view name) {
    // eval 的 var 声明：只补缺失槽，不覆盖已有绑定（§19.2.1.3）。
    Scope* target = evalVarScope_ != nullptr ? evalVarScope_ : current();
    // 变量环境与调用点之间的直接绑定只能是词法声明（var/函数已提升到变量
    // 环境），与之同名时 var 声明是早期错误（§19.2.1.3）。
    for (Scope* s = current(); s != nullptr && s != target; s = s->parent()) {
        Scope::Binding* binding = s->lookupBinding(name);
        if (binding == nullptr) continue;
        // 变量环境绑定（var/函数/形参）可同名复用。
        if (binding->varBinding) continue;
        // Annex B.3.4：简单 catch 参数允许 var 同名；初始化器随后经 store
        // 写入 catch 参数，而 var 绑定仍建在变量环境。
        if (s->hasFlag("catch")) continue;
        std::string msg = "Identifier '" + std::string(name) +
                          "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    // 形参求值期间（存在形参表达式）直接 eval 的变量环境是参数环境：
    // 普通函数不能在这里声明 `arguments`（参数环境无 arguments 绑定，
    // §19.2.1.3）；箭头函数没有 arguments 对象，允许创建该绑定。
    const bool arrowFunction =
        currentFunction_ != nullptr &&
        currentFunction_->type()->kind() == TypeKind::Function &&
        static_cast<FunctionData*>(currentFunction_->data())->isArrow;
    if (!arrowFunction && target->hasFlag("param-init") &&
        name == "arguments") {
        std::string msg = "Identifier '" + std::string(name) +
                          "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    if (Scope::Binding* existing = target->lookupBinding(name)) {
        // 形参求值期间（存在形参表达式）直接 eval 引入的 var 不得与形参
        // 同名（§9.2.12 step 20 注 / §19.2.1.3）。
        if (target->hasFlag("param-init") && existing->varBinding) {
            std::string msg = "Identifier '" + std::string(name) +
                              "' has already been declared";
            return detail::errorOf(this, ErrorKind::SyntaxError, msg);
        }
        // 变量环境已有 var 绑定：复用。
        if (existing->varBinding) return nullptr;
        // 全局变量环境：同名词法声明是早期错误（§19.2.1.3 step 3.a）。
        if (target == global_) {
            std::string msg = "Identifier '" + std::string(name) +
                              "' has already been declared";
            return detail::errorOf(this, ErrorKind::SyntaxError, msg);
        }
        // 参数/函数体作用域合并时，词法声明与变量环境在同一记录：同名 var
        // 是早期错误（§19.2.1.3：HasLexicalDeclaration 为真）。
        if (target->hasFlag("merged-body")) {
            std::string msg = "Identifier '" + std::string(name) +
                              "' has already been declared";
            return detail::errorOf(this, ErrorKind::SyntaxError, msg);
        }
        // 函数变量环境：已有绑定（arguments/形参/函数名）直接复用，
        // 不新建槽（§19.2.1.3 step 18.b）。
        return nullptr;
    }
    // 全局变量环境是对象记录：var 声明落到 global object 属性上，
    // 已存在的属性（如内建 Math）不重复定义（§9.1.1.4.16 CreateGlobalVarBinding）。
    if (target == global_) return declareGlobalVar(name, true);
    Value* value = createMutableUndefined();
    if (value == oomValue_) return value;
    if (!target->define(name, value, true, true, true)) {
        std::string msg =
            "Identifier '" + std::string(name) + "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    // 直接 eval 新增 var：先于该 var 创建的闭包也须沿运行时环境链看到它。
    if (evalVarScope_ != nullptr && target == evalVarScope_ &&
        target != global_) {
        // eval 新建的绑定可删除（CreateMutableBinding 的 deletable=true）：
        // `delete name` 移除后，闭包沿环境链查找即得到 ReferenceError。
        if (Scope::Binding* created = target->lookupBinding(name)) {
            created->deletable = true;
        }
        captureClosuresInScopeTree(target);
    }
    return nullptr;
}

bool Context::defineGlobal(std::string_view name, Value* value, bool writable,
                           bool enumerable, bool configurable) {
    if (globalObject_ == nullptr) return false;
    Value* r = defineProperty(globalObject_, name, value, writable, enumerable,
                              configurable);
    return !detail::isErrorValue(r);
}

Value* Context::defineGlobalLexical(std::string_view name, Value* value,
                                    bool mutableBinding, bool initialized) {
    if (isErrorValue(value)) return value;
    // 全局声明记录固定是 global_，不随 current() 变化（模块/函数体不走这里）。
    if (global_->bindingKind(name) != Scope::BindingKind::None) {
        std::string msg = "Identifier '" + std::string(name) +
                          "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    return defineCloned(global_, name, value, mutableBinding, initialized, false);
}

Value* Context::declareGlobalVar(std::string_view name, bool configurable) {
    // 声明记录（global_ 的 let/const/class）与 var 同名是早期错误。
    if (global_->lookupBinding(name) != nullptr) {
        std::string msg = "Identifier '" + std::string(name) +
                          "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    Value* key = createString(name);
    if (key == oomValue_) return key;
    PropertyKey pk;
    if (Value* err = neo::core::toPropertyKey(this, key, pk)) return err;
    bool exists = false;
    Property out;
    if (Value* err = globalObject_->type()->getOwnProperty(
            this, globalObject_, pk, exists, out)) {
        return err;
    }
    // 属性已存在：CreateGlobalVarBinding 是 no-op（复用已有属性，如内建）。
    if (exists) return nullptr;
    Value* ext = globalObject_->type()->isExtensible(this, globalObject_);
    if (detail::isErrorValue(ext)) return ext;
    if (!detail::toBoolean(ext)) {
        return detail::typeError(this, "Cannot define global variable '" +
                                           std::string(name) + "'");
    }
    Value* value = createUndefined();
    if (value == oomValue_) return value;
    Value* r = defineProperty(globalObject_, key, value, true, true, configurable);
    return detail::isErrorValue(r) ? r : nullptr;
}

Value* Context::declareGlobalFunction(std::string_view name, bool configurable) {
    if (global_->lookupBinding(name) != nullptr) {
        std::string msg = "Identifier '" + std::string(name) +
                          "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    Value* key = createString(name);
    if (key == oomValue_) return key;
    PropertyKey pk;
    if (Value* err = neo::core::toPropertyKey(this, key, pk)) return err;
    bool exists = false;
    Property out;
    if (Value* err = globalObject_->type()->getOwnProperty(
            this, globalObject_, pk, exists, out)) {
        return err;
    }
    if (exists) {
        // CreateGlobalFunctionBinding：不可配置属性必须已是可写、可枚举的数据属性。
        if (!out.configurable &&
            (out.getter != nullptr || out.setter != nullptr || !out.writable ||
             !out.enumerable)) {
            return detail::typeError(this, "Cannot redefine global function '" +
                                               std::string(name) + "'");
        }
        Value* value = createUndefined();
        if (value == oomValue_) return value;
        Value* r = defineProperty(globalObject_, key, value, true, true,
                                  out.configurable && configurable);
        return detail::isErrorValue(r) ? r : nullptr;
    }
    Value* ext = globalObject_->type()->isExtensible(this, globalObject_);
    if (detail::isErrorValue(ext)) return ext;
    if (!detail::toBoolean(ext)) {
        return detail::typeError(this, "Cannot define global function '" +
                                           std::string(name) + "'");
    }
    Value* value = createUndefined();
    if (value == oomValue_) return value;
    Value* r = defineProperty(globalObject_, key, value, true, true, configurable);
    return detail::isErrorValue(r) ? r : nullptr;
}

Value* Context::checkGlobalFunction(std::string_view name) {
    // 仅变量环境是全局对象记录时需要 CanDeclareGlobalFunction：
    // eval 走 evalVarScope_；脚本顶层由 VM 在脚本作用域上打 "global-script" 标记。
    if (evalVarScope_ != global_ &&
        !(evalVarScope_ == nullptr && current()->hasFlag("global-script"))) {
        return nullptr;
    }
    if (global_->lookupBinding(name) != nullptr) {
        std::string msg = "Identifier '" + std::string(name) +
                          "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    Value* key = createString(name);
    if (key == oomValue_) return key;
    PropertyKey pk;
    if (Value* err = neo::core::toPropertyKey(this, key, pk)) return err;
    bool exists = false;
    Property out;
    if (Value* err = globalObject_->type()->getOwnProperty(
            this, globalObject_, pk, exists, out)) {
        return err;
    }
    if (!exists || out.configurable) return nullptr;
    const bool data = out.getter == nullptr && out.setter == nullptr;
    if (data && out.writable && out.enumerable) return nullptr;
    return detail::typeError(this, "Cannot redefine global function '" +
                                       std::string(name) + "'");
}

Value* Context::storeEvalFunction(std::string_view name, Value* value) {
    if (evalVarScope_ == global_) {
        // CreateGlobalFunctionBinding：可重配置既有全局属性，再写函数对象。
        Value* declared = declareGlobalFunction(name, true);
        if (declared != nullptr && detail::isErrorValue(declared)) {
            return declared;
        }
    }
    return store(name, value);
}

Value* Context::checkGlobalLexical(std::string_view name) {
    // HasLexicalDeclaration：同名 let/const/class 已存在。
    if (global_->lookupBinding(name) != nullptr) {
        std::string msg = "Identifier '" + std::string(name) +
                          "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    Value* key = createString(name);
    if (key == oomValue_) return key;
    PropertyKey pk;
    if (Value* err = neo::core::toPropertyKey(this, key, pk)) return err;
    bool exists = false;
    Property out;
    if (Value* err = globalObject_->type()->getOwnProperty(
            this, globalObject_, pk, exists, out)) {
        return err;
    }
    // HasRestrictedGlobalProperty：不可配置的全局对象属性不能被 let/const 遮蔽。
    if (exists && !out.configurable) {
        std::string msg = "Identifier '" + std::string(name) +
                          "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    return nullptr;
}

Value* Context::checkGlobalVar(std::string_view name) {
    // HasLexicalDeclaration：var/函数声明不得与既有 let/const/class 同名。
    if (global_->lookupBinding(name) != nullptr) {
        std::string msg = "Identifier '" + std::string(name) +
                          "' has already been declared";
        return detail::errorOf(this, ErrorKind::SyntaxError, msg);
    }
    // CanDeclareGlobalVar：已有自有属性即可；否则要求全局对象可扩展。
    Value* key = createString(name);
    if (key == oomValue_) return key;
    PropertyKey pk;
    if (Value* err = neo::core::toPropertyKey(this, key, pk)) return err;
    bool exists = false;
    Property out;
    if (Value* err = globalObject_->type()->getOwnProperty(
            this, globalObject_, pk, exists, out)) {
        return err;
    }
    if (exists) return nullptr;
    Value* ext = globalObject_->type()->isExtensible(this, globalObject_);
    if (detail::isErrorValue(ext)) return ext;
    if (!detail::toBoolean(ext)) {
        return detail::typeError(this, "Cannot define global variable '" +
                                           std::string(name) + "'");
    }
    return nullptr;
}

Value* Context::resolveBindingSlot(std::string_view name) {
    for (Scope* s = current(); s != nullptr; s = s->parent()) {
        switch (s->bindingKind(name)) {
            case Scope::BindingKind::Direct: {
                Scope::Binding* binding = s->lookupBinding(name);
                return binding != nullptr ? binding->value : nullptr;
            }
            case Scope::BindingKind::Import:
                return s->lookup(name);
            case Scope::BindingKind::With:
            case Scope::BindingKind::None:
                break;
        }
    }
    return nullptr;
}

Value* Context::loadFromSlot(Value* slot, std::string_view name) {
    for (Scope* s = current(); s != nullptr; s = s->parent()) {
        const Scope::BindingKind kind = s->bindingKind(name);
        if (kind == Scope::BindingKind::Import) {
            if (s->lookup(name) != slot) continue;
            return cloneValue(slot);
        }
        if (kind != Scope::BindingKind::Direct) continue;
        Scope::Binding* binding = s->lookupBinding(name);
        if (binding == nullptr || binding->value != slot) continue;
        if (!binding->initialized ||
            (binding->sharedTdz &&
             slot->type()->kind() == TypeKind::Uninitialized)) {
            return detail::referenceError(
                this, "Cannot access '" + std::string(name) +
                          "' before initialization");
        }
        return cloneValue(slot);
    }
    return nullptr;
}

Value* Context::storeToSlot(Value* slot, std::string_view name,
                            Value* source) {
    if (isErrorValue(source)) return source;
    for (Scope* s = current(); s != nullptr; s = s->parent()) {
        const Scope::BindingKind kind = s->bindingKind(name);
        if (kind == Scope::BindingKind::Import) {
            if (s->lookup(name) != slot) continue;
            return detail::typeError(
                this, "Assignment to import binding '" + std::string(name) + "'");
        }
        if (kind != Scope::BindingKind::Direct) continue;
        Scope::Binding* binding = s->lookupBinding(name);
        if (binding == nullptr || binding->value != slot) continue;
        Value* target = binding->value;
        if (!binding->initialized ||
            (binding->sharedTdz &&
             target->type()->kind() == TypeKind::Uninitialized)) {
            return detail::referenceError(
                this, "Cannot access '" + std::string(name) +
                          "' before initialization");
        }
        if (!binding->mutableBinding) {
            if (binding->assignmentSilent && !hasFlag("strict")) return source;
            return detail::typeError(
                this, "Assignment to constant variable '" + std::string(name) + "'");
        }
        IData* cloned = cloneForNewValue(source);
        if (cloned == nullptr) return oomValue_;
        IData* old = target->replaceMeta(source->type(), cloned);
        gc_->releaseData(old);
        return target;
    }
    return nullptr;
}

Value* Context::defineLocalSlot(Scope* scope, uint32_t slot,
                               std::string_view name, Value* source,
                               bool mutableBinding, bool initialized,
                               bool varBinding) {
    if (scope == nullptr) return nullptr;
    if (isErrorValue(source)) return source;
    // 槽位已存在同名绑定：静态布局与运行期不一致（不应发生），回退到
    // 按名字定义会让调用方误以为成功；这里明确报错以便暴露问题。
    if (scope->bindingKind(name) != Scope::BindingKind::None) {
        return detail::errorOf(this, ErrorKind::SyntaxError,
                               "Identifier '" + std::string(name) +
                                   "' has already been declared");
    }
    IData* cloned = cloneForNewValue(source);
    if (cloned == nullptr) return oomValue_;
    Value* value = createValueRaw(source->type(), cloned);
    if (value == nullptr) {
        gc_->releaseData(cloned);
        return oomValue_;
    }
    if (!scope->defineAtSlot(slot, name, value, mutableBinding, initialized,
                             varBinding)) {
        gc_->releaseData(cloned);
        return detail::errorOf(this, ErrorKind::SyntaxError,
                               "Identifier '" + std::string(name) +
                                   "' has already been declared");
    }
    return value;
}

Value* Context::loadLocalSlot(Scope* scope, uint32_t slot,
                              std::string_view name) {
    if (scope == nullptr || !scope->hasSlot(slot)) return nullptr;
    Scope::Binding* binding = &scope->slotAt(slot);
    Value* target = binding->value;
    if (!binding->initialized ||
        (binding->sharedTdz &&
         target->type()->kind() == TypeKind::Uninitialized)) {
        return detail::referenceError(
            this, "Cannot access '" + std::string(name) +
                      "' before initialization");
    }
    return target;
}

Value* Context::storeLocalSlot(Scope* scope, uint32_t slot,
                               std::string_view name, Value* source) {
    if (scope == nullptr || !scope->hasSlot(slot)) return nullptr;
    if (isErrorValue(source)) return source;
    Scope::Binding* binding = &scope->slotAt(slot);
    Value* target = binding->value;
    if (!binding->initialized ||
        (binding->sharedTdz &&
         target->type()->kind() == TypeKind::Uninitialized)) {
        return detail::referenceError(
            this, "Cannot access '" + std::string(name) +
                      "' before initialization");
    }
    if (!binding->mutableBinding) {
        if (binding->assignmentSilent && !hasFlag("strict")) return source;
        return detail::typeError(
            this, "Assignment to constant variable '" + std::string(name) +
                      "'");
    }
    IData* cloned = cloneForNewValue(source);
    if (cloned == nullptr) return oomValue_;
    IData* old = target->replaceMeta(source->type(), cloned);
    gc_->releaseData(old);
    return target;
}

Value* Context::store(std::string_view name, Value* source) {
    NEO_PERF_SCOPE(ctx_store);
    // Exception/Fatal 永远不出现在左右值，提前透传
    if (isErrorValue(source)) return source;

    // 沿作用域链查找：with 对象优先（对象环境记录），其次直接/间接绑定。
    for (Scope* s = current(); s != nullptr; s = s->parent()) {
        // with 对象属性写入：必须走 setProperty（访问器/原型/只读语义），
        // 不能像普通槽位那样原地 replaceMeta。
        Value* result = nullptr;
        Scope::StoreOutcome outcome = s->store(this, name, source, result);
        if (outcome == Scope::StoreOutcome::Handled) return result;
        if (outcome == Scope::StoreOutcome::Error) return result;

        switch (s->bindingKind(name)) {
            case Scope::BindingKind::Import:
                // 导入绑定只读：必须在解析前拦截，否则会写穿到导出方槽位。
                // 放在运行时而非 Sema，是因为 eval/with 等动态路径绕过静态分析。
                return detail::typeError(
                    this, "Assignment to import binding '" + std::string(name) + "'");
            case Scope::BindingKind::Direct: {
                Scope::Binding* binding = s->lookupBinding(name);
                if (binding == nullptr) break;  // 内部契约：Direct 必有条目
                Value* target = binding->value;
                if (target == nullptr) break;
                // TDZ：声明已提升但尚未初始化。闭包捕获的绑定共享同一
                // Value*，其 initialized 在捕获时已置真，须再看槽位哨兵。
                if (!binding->initialized ||
                    (binding->sharedTdz &&
                     target->type()->kind() == TypeKind::Uninitialized)) {
                    return detail::referenceError(
                        this, "Cannot access '" + std::string(name) +
                                  "' before initialization");
                }
                // 不可赋值（const 声明）：拦截并报错。具名函数表达式的内部
                // 名字在非严格模式下是静默失败（§9.1.1.1 SetMutableBinding）。
                if (!binding->mutableBinding) {
                    if (binding->assignmentSilent && !hasFlag("strict")) {
                        return source;
                    }
                    return detail::typeError(
                        this, "Assignment to constant variable '" + std::string(name) + "'");
                }
                // 找到：clone source 的 data，替换 target 的 type+data
                IData* cloned = cloneForNewValue(source);
                if (cloned == nullptr) return oomValue_;  // clone 失败，target 不变
                IData* old = target->replaceMeta(source->type(), cloned);
                // 旧 data 已从 Value 摘除，collect 遍历不到，需显式回收（ref 归 0 才释放）
                gc_->releaseData(old);
                return target;
            }
            case Scope::BindingKind::With:
                // 已在 s->store 中处理（闭包捕获的 with 属性）。
                break;
            case Scope::BindingKind::None:
                break;
        }
    }
    // 未找到：按当前作用域链的 strict 标注分派
    if (hasFlag("strict")) {
        std::string msg = "Assignment to undeclared identifier '" + std::string(name) + "'";
        return detail::referenceError(this, msg);
    }
    // 非严格模式：在 global object 上创建全局变量属性（对象记录）。
    return setProperty(globalObject_, name, source);
}

Value* Context::storeGlobal(std::string_view name, Value* source) {
    NEO_PERF_SCOPE(ctx_store);
    if (isErrorValue(source)) return source;
    // Sema 保证该名字是 Script 顶层 var/函数（global object 属性记录）：
    // 跳过中间作用域与声明记录，直接走对象记录的 SetMutableBinding。
    Value* result = nullptr;
    Scope::StoreOutcome outcome =
        static_cast<GlobalScope*>(global_)->store(this, name, source, result);
    if (outcome == Scope::StoreOutcome::Handled) return result;
    if (outcome == Scope::StoreOutcome::Error) return result;
    // NotFound：严格模式属性不存在 → ReferenceError；宽松模式兜底创建。
    if (hasFlag("strict")) {
        return detail::referenceError(
            this, "Assignment to undeclared identifier '" + std::string(name) + "'");
    }
    return setProperty(globalObject_, name, source);
}

Value* Context::storeGlobalVar(std::string_view name, Value* source) {
    if (isErrorValue(source)) return source;
    // 全局环境记录是对象记录：SetMutableBinding 即对已有全局属性赋值，
    // 保留其属性特性（如既有属性的 non-enumerable）。属性不存在时不做任何
    // 事——Annex B 门控跳过的声明本就不该创建全局绑定。
    Value* key = createString(name);
    if (key == oomValue_) return key;
    Value* has = hasProperty(globalObject_, key);
    if (isErrorValue(has)) return has;
    if (!detail::toBoolean(has)) return source;
    return setProperty(globalObject_, key, source);
}

Value* Context::storeVar(std::string_view name, Value* source) {
    if (isErrorValue(source)) return source;
    // 变量环境：eval 用调用方变量环境；普通函数用函数体 "var-scope" 作用域
    // （execScope 只承载 this/new.target，var 绑定在其子作用域）。
    Scope* target = evalVarScope_;
    if (target == nullptr) {
        for (Scope* s = current(); s != nullptr; s = s->parent()) {
            if (!s->hasFlag("var-scope")) continue;
            target = s;
            break;
        }
    }
    if (target == nullptr) {
        target = currentFunctionEnv_ != nullptr ? currentFunctionEnv_ : root_;
    }
    // 全局环境记录是对象记录：var 绑定落在 global object 属性上，
    // Scope::lookupBinding 看不到。SetMutableBinding 即对属性赋值；只写
    // 已存在的属性（由 declareVar/CreateGlobalVarBinding 建立），避免为被
    // Annex B 门控跳过的声明意外创建全局属性。
    if (target == global_) return storeGlobalVar(name, source);
    Scope::Binding* binding =
        target != nullptr ? target->lookupBinding(name) : nullptr;
    // 变量环境没有该绑定（动态路径）：回退普通 store。
    if (binding == nullptr || binding->value == nullptr) {
        return store(name, source);
    }
    if (!binding->initialized) {
        return detail::referenceError(
            this, "Cannot access '" + std::string(name) +
                      "' before initialization");
    }
    if (!binding->mutableBinding) {
        return detail::typeError(
            this, "Assignment to constant variable '" + std::string(name) + "'");
    }
    IData* cloned = cloneForNewValue(source);
    if (cloned == nullptr) return oomValue_;
    IData* old = binding->value->replaceMeta(source->type(), cloned);
    gc_->releaseData(old);
    return binding->value;
}

// —— 可赋值性（ADR-030 阶段 5）——

void Context::setBindingMutable(Scope* scope, std::string_view name, bool m) {
    if (scope == nullptr) return;
    Scope::Binding* binding = scope->lookupBinding(name);
    if (binding != nullptr) binding->mutableBinding = m;
}

bool Context::isBindingMutable(const Scope* scope,
                               std::string_view name) const {
    if (scope == nullptr) return true;
    const Scope::Binding* binding = scope->lookupBinding(name);
    return binding == nullptr || binding->mutableBinding;
}

// —— 作用域标注（ADR-030 阶段 5）——

void Context::setFlag(std::string_view name) {
    current()->setFlag(name);
}

bool Context::hasFlag(std::string_view name) const {
    return current()->lookupFlagChain(name);
}

// —— 调用栈（纯展示信息，ADR-037）——

void Context::pushFrame(const SourcePosition& callSite, std::string_view fnName) {
    // 一次 push 跨两帧：调用点写进调用者帧，再压入新帧。
    // 栈空时是最外层调用，没有「调用者」，只压入新帧。
    if (!callStack_.empty()) {
        callStack_.back().position = callSite;
    }
    callStack_.push_back(CallFrame(std::string(fnName), SourcePosition{}));
}

std::vector<CallFrame> Context::trace(const SourcePosition& callSite) const {
    // clone 一份，用出错位置补全栈顶帧（栈顶帧的位置平时是未知的）
    std::vector<CallFrame> snapshot = callStack_;
    if (!snapshot.empty()) {
        snapshot.back().position = callSite;
    }
    return snapshot;
}

void Context::setExceptionPosition(Value* exception,
                                   const SourcePosition& position) {
    // 只有 Exception 且载荷是 Error 对象时才需要重渲染 stack。
    if (exception == nullptr || exception->type()->kind() != TypeKind::Exception) {
        return;
    }
    Value* err = static_cast<ExceptionData*>(exception->data())->child;
    if (err == nullptr || err->type()->kind() != TypeKind::Error) return;

    std::string name = "Error";
    std::string message;
    Value* nameValue = getProperty(err, "name");
    if (!detail::isErrorValue(nameValue)) name = detail::valueToString(nameValue);
    Value* messageValue = getProperty(err, "message");
    if (!detail::isErrorValue(messageValue)) {
        message = detail::valueToString(messageValue);
    }

    static_cast<ErrorData*>(err->data())->stackText =
        renderStack(trace(position), name, message);
}

// —— 事件循环（非阻塞调度）——

// 任务实体作为动态 GC 根（ADR-042/044）：**不挂任何 scope**，由 Context 直接
// 增减 pinRef。这样队列里的任务不会因为挂到 global 而在运行期长期保活，
// Context 析构时也能精确地一次性归还全部根（见 ~Context）。
void Context::retainTaskRoot(Value* entity) {
    size_t& refs = taskRootRefs_[entity];
    if (refs == 0) entity->pinRefInc();  // 首个任务：成为 GC 根
    ++refs;
}

void Context::releaseTaskRoot(Value* entity) {
    auto it = taskRootRefs_.find(entity);
    if (it == taskRootRefs_.end()) return;
    if (--it->second == 0) {
        taskRootRefs_.erase(it);
        entity->pinRefDec();  // 最后一个任务已出队/取消：解除 GC 根
    }
}

void Context::releaseAllTaskRoots() {
    // Context 析构专用：队列里未执行的任务不再有机会出队，必须在这里统一归还
    // 它们持有的 pinRef，否则 GC 最终 collect 会把这些 Value 判为泄漏。
    for (auto& [entity, refs] : taskRootRefs_) {
        for (size_t i = 0; i < refs; ++i) entity->pinRefDec();
    }
    taskRootRefs_.clear();
    microtasks_.clear();
    macrotasks_.clear();
}

void Context::insertOrdered(const Task& task) {
    QueuedTask qt{task, nextSeq_++};
    // 按 (due, seq) 升序：due 相同则保持入队顺序（稳定）
    auto pos = std::lower_bound(
        macrotasks_.begin(), macrotasks_.end(), qt,
        [](const QueuedTask& a, const QueuedTask& b) {
            if (a.task.due() != b.task.due()) return a.task.due() < b.task.due();
            return a.seq < b.seq;
        });
    macrotasks_.insert(pos, qt);
}

uint64_t Context::enqueue(Value* entity, uint64_t timeout, bool loop, TaskRunner run) {
    assertOwnerThread();
    if (entity == nullptr) return 0;
    Task task;
    task.id = nextTaskId_++;
    task.start = clock_->nowMs();
    task.timeout = timeout;
    task.loop = loop;
    task.entity = entity;
    task.run = run != nullptr ? run : defaultTaskRunner;
    retainTaskRoot(entity);
    insertOrdered(task);
    return task.id;
}

bool Context::postExternalTask(std::function<void(IContext*)> task) {
    // 线程安全：Worker 线程可调用。不触碰任何 Value/Scope。
    if (!task) return false;
    std::function<void()> wake;
    {
        std::lock_guard<std::mutex> lk(externalMutex_);
        if (externalClosed_) return false;
        externalTasks_.push_back(std::move(task));
        wake = externalWake_;
    }
    // 唤醒回调在锁外执行（它可能阻塞在消息队列上）。
    if (wake) wake();
    return true;
}

void Context::setExternalTaskWake(std::function<void()> wake) {
    std::lock_guard<std::mutex> lk(externalMutex_);
    externalWake_ = std::move(wake);
}

uint64_t Context::postMicrotask(Value* entity, TaskRunner run) {
    assertOwnerThread();
    if (entity == nullptr) return 0;
    Task task;
    task.id = nextTaskId_++;
    task.start = clock_->nowMs();
    task.timeout = 0;  // 微任务无延迟
    task.loop = false; // 微任务不循环
    task.entity = entity;
    task.run = run != nullptr ? run : defaultTaskRunner;
    retainTaskRoot(entity);
    microtasks_.push_back(QueuedTask{task, nextSeq_++});  // FIFO
    return task.id;
}

uint64_t Context::postTask(Value* entity, uint64_t timeout, TaskRunner run) {
    return enqueue(entity, timeout, false, run);
}

uint64_t Context::postLoopTask(Value* entity, uint64_t timeout, TaskRunner run) {
    return enqueue(entity, timeout, true, run);
}

bool Context::eraseTask(uint64_t id) {
    for (auto* queue : {&microtasks_, &macrotasks_}) {
        for (auto it = queue->begin(); it != queue->end(); ++it) {
            if (it->task.id != id) continue;
            Value* entity = it->task.entity;
            queue->erase(it);
            releaseTaskRoot(entity);
            return true;
        }
    }
    return false;
}

bool Context::cancelTask(uint64_t id) {
    assertOwnerThread();
    return eraseTask(id);
}

bool Context::hasRunnableTask() const {
    assertOwnerThread();
    // 微任务永远优先：只要微任务队列非空即可运行
    if (!microtasks_.empty()) return true;
    // 外部任务（Worker 消息）按宏任务处理，无延迟。
    {
        std::lock_guard<std::mutex> lk(externalMutex_);
        if (!externalTasks_.empty()) return true;
    }
    return !macrotasks_.empty() && macrotasks_.front().task.due() <= clock_->nowMs();
}

Value* Context::executeTask(const Task& task) {
    Value* result = task.run(this, task.entity);
    bool fatal = result != nullptr && result->type()->kind() == TypeKind::Fatal;

    // 循环任务：以当前时刻为起点重新入队（Fatal 时终止循环，不再入队）
    if (task.loop && !fatal) {
        Task next = task;
        next.start = clock_->nowMs();
        retainTaskRoot(next.entity);
        insertOrdered(next);
    }

    // 释放本次任务持有的根引用（循环任务已重新持有，计数不减到 0）
    releaseTaskRoot(task.entity);

    // Fatal 透传（ADR-017 §4）
    if (fatal) return result;
    return result != nullptr ? result : createUndefined();
}

Value* Context::runOneTask() {
    assertOwnerThread();
    // 微任务优先：每次只取一个，排空微任务后才轮到宏任务。
    // 注意：这里**不**做未处理拒绝检查点。检查点是宿主的 microtask checkpoint
    // 职责（§27.2.1.9），时机应是「宏任务结束 / 脚本结束」，而不是「每排空
    // 一批微任务」——后者会过早上报那些计划在下一个宏任务里 catch 的拒绝。
    // 宿主在事件循环空闲时调用 reportUnhandledRejections()；~Context 兜底一次。
    if (!microtasks_.empty()) {
        Task task = microtasks_.front().task;
        microtasks_.erase(microtasks_.begin());
        return executeTask(task);
    }
    // 外部任务：先取出再执行（执行期间可能继续投递新任务）。
    std::function<void(IContext*)> external;
    {
        std::lock_guard<std::mutex> lk(externalMutex_);
        if (!externalTasks_.empty()) {
            external = std::move(externalTasks_.front());
            externalTasks_.pop_front();
        }
    }
    if (external) {
        external(this);
        return createUndefined();
    }
    if (!macrotasks_.empty() && macrotasks_.front().task.due() <= clock_->nowMs()) {
        Task task = macrotasks_.front().task;
        macrotasks_.erase(macrotasks_.begin());
        return executeTask(task);
    }
    return createUndefined();
}

// —— 未处理拒绝上报（ES2024 §27.2.1.9，ADR-043 M4）——

void Context::hostPromiseRejectionTracker(Value* promise, bool handled) {
    if (promise == nullptr) return;
    auto it = pendingRejections_.find(promise);
    if (!handled) {
        // 拒绝且尚未被接住 → 登记为动态根，等待上报
        if (it == pendingRejections_.end()) {
            pendingRejections_.emplace(promise, true);
            promise->pinRefInc();
        }
        return;
    }
    // 已被接住 → 移出待上报集合并归还根引用
    if (it != pendingRejections_.end()) {
        pendingRejections_.erase(it);
        promise->pinRefDec();
    }
}

void Context::reportUnhandledRejections() {
    if (pendingRejections_.empty()) return;
    for (auto& [promise, pending] : pendingRejections_) {
        (void)pending;
        // 上报前再确认一次：登记之后可能已有 then/catch 接住（tracker 会移出集合，
        // 但同一轮内若先登记后接住又被重新登记，这里仍以 isHandled 为准）。
        PromiseData* d = asPromise(promise);
        if (d != nullptr && d->isHandled) {
            promise->pinRefDec();
            continue;
        }
        std::string reason = d != nullptr ? detail::describeValue(this, d->result)
                                          : "undefined";
        console_->printLine("Unhandled promise rejection: {}", reason);
        promise->pinRefDec();
    }
    pendingRejections_.clear();
}

}  // namespace neo::core

std::unique_ptr<neo::core::IContext> neo::core::createContext(
    infra::IAllocator* alloc, infra::Console* console, infra::IClock* clock,
    const NJS_IntlBackend* intl) {
    return std::make_unique<Context>(alloc, console, clock, intl);
}
