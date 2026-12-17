// VM.h - 一次逻辑执行的 VM（ADR-060）
//
// 一个 VM 只负责一次逻辑执行（函数调用 / 模块顶层 / eval）。V0 只保留
// pc + 操作数栈：try/label 栈按纵向切片推迟到 V3/V4。
//
// 字节码是扁平字节数组，pc 是**字节偏移**。主循环只负责取 opcode、查分派表
// 调用对应成员函数、消费返回值；**pc 的推进由各处理函数自己完成**——只有它
// 知道本条指令有几个、什么类型的操作数。
//
// 处理函数返回 Value*：
//   - nullptr：正常执行完，继续下一条；
//   - 非空：执行信号（ret 的值 / Exception / Fatal / Interrupt），主循环立即返回。
//
// 操作数栈不是 GC 根：GC 只从 Engine 图（scope/data）与 pinRef 标记。
// 栈为每个元素持有一个 pinRef（「栈引用」），push 加、pop 转移给借用期、
// 截断/析构释放。栈值本身仍由 Engine 创建，VM 不负责其 data 生命周期。
//
// 关联 ADR: 004（执行模型）、006（异常即值）、022（函数调用）、
//          024（字节码指令集）、037（调用栈）、060（VM 框架）

#ifndef NEO_VM_VM_H
#define NEO_VM_VM_H

#include "core/CallStack.h"
#include "core/IContext.h"
#include "core/IGCEngine.h"
#include "core/IImmediateFactory.h"
#include "core/OperatorKind.h"
#include "core/Value.h"
#include "vm/Code.h"
#include "vm/VmState.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace neo::core {
class IContext;
class Scope;
}  // namespace neo::core

namespace neo::vm {

class VM {
public:
    // ctx 借用；code 借用（生命周期由 Module / script Function 持有）。
    // 入口作用域取 ctx->current()，root 取 ctx->root()。
    VM(neo::core::IContext* ctx, const Code* code);
    ~VM();

    // 从 entryPc 执行到 ret/hlt/失败，返回执行结果值。
    // 函数调用即「借用同一份 Code + 从函数地址（entryPc）开始执行」，
    // 故入口 pc 由调用方（Function::invoke）传入；模块顶层/eval 传 0。
    //
    // 返回值自描述，调用方按类型分派，不需要额外 status：
    //   - Interrupt：协程/异步挂起信号；
    //   - Exception：未捕获异常；
    //   - Fatal：不可恢复异常；
    //   - 其他：正常返回（ret 的值 / hlt 与自然结束的 undefined）。
    neo::core::Value* run(uint32_t entryPc = 0);

    // 从挂起状态恢复执行。sent 是外部注入值：
    //   - 普通值：压栈作为 yield/await 表达式的结果；
    //   - Interrupt(Throw)：在挂起点抛出其 value；
    //   - Interrupt(Return)：在挂起点执行 return 展开。
    neo::core::Value* resume(const VmState& state, neo::core::Value* sent);

    // 保存当前执行状态（协程挂起时调用）。
    // 栈上的 immediate 会被物化为 tracked：VmState 只持有 GC 可标记的值，
    // 否则 VM 析构释放栈引用后 VmState 中的 immediate 变成悬垂指针（ADR-068）。
    VmState snapshot();
    // 恢复执行状态（resume 内部使用）。
    void restore(const VmState& state);

    // 当前指令对应的源码位置（SourceMap 反查）；无映射返回空位置。
    neo::core::SourcePosition currentPosition() const;

    uint32_t pc() const { return pc_; }
    const std::vector<neo::core::Value*>& stack() const { return stack_; }

    // 供 Function::invoke 在启动 VM 前压入形参与 self（ADR-022）。
    // 栈持有每个元素一个 pinRef（「栈引用」）：GC 不感知栈，栈值靠 pinRef 存活。
    void push(neo::core::Value* value) {
        if (value != nullptr) value->pinRefInc();
        // 调用结果已由栈引用接管：摘除 invoke 在调用方作用域登记的那一个
        // 瞬态根，避免长寿命作用域无限累积调用结果（GC 标记集膨胀）。
        if (ctx_ != nullptr) ctx_->takeReturnRoot(value);
        stack_.push_back(value);
    }

private:
    // 指令处理函数：自行读取操作数并推进 pc。
    // 返回 nullptr 表示继续；非空表示执行信号，由 run 消费。
    using Handler = neo::core::Value* (VM::*)();

    // 分派表（OpCode → 成员函数指针）。
    static const Handler* handlers();

    // pop 把值从操作数栈摘下：栈引用转移给 borrowed_，下一条指令开始时统一解除。
    // 借用期 pin 保证后续可能触发分配/GC 的调用期间值存活（ADR-065 §6）。
    neo::core::Value* pop() {
        neo::core::Value* value = stack_.back();
        stack_.pop_back();
        borrowed_.push_back(value);
        return value;
    }
    void releaseBorrowed() {
        for (neo::core::Value* v : borrowed_) {
            releaseStackRef(v);
        }
        borrowed_.clear();
    }
    // 截断到 depth：被丢弃的栈元素逐个解除栈引用。
    void truncateStack(size_t depth) {
        for (size_t i = depth; i < stack_.size(); ++i) {
            releaseStackRef(stack_[i]);
        }
        stack_.resize(depth);
    }
    // 清空栈并解除全部栈引用。
    void releaseStack() {
        for (neo::core::Value* v : stack_) {
            releaseStackRef(v);
        }
        stack_.clear();
    }
    // 解除一个栈引用：immediate 归零即回收（ADR-068），其余只减 pinRef。
    void releaseStackRef(neo::core::Value* v) {
        if (v == nullptr) return;
        if (immediate_ != nullptr) {
            immediate_->releaseValuePin(v);
        } else {
            v->pinRefDec();
        }
    }
    neo::core::Value* top() const { return stack_.back(); }

    // 指令失败：补全异常栈后返回错误值（Exception/Fatal）。
    neo::core::Value* fail(neo::core::Value* error);
    // 内部字节码错误（栈下溢/常量下标越界/操作数截断）。
    neo::core::Value* badBytecode(const char* message);

    // 消费 Break/Continue Interrupt：解析 label 栈并跳转。
    // 成功返回 nullptr（pc 已更新），失败返回错误值。
    neo::core::Value* handleLabelInterrupt(neo::core::Value* interrupt);

    // 回到 try 帧入口：截断操作数栈、回退 label 栈、回退作用域。
    void restoreFrame(const TryFrame& frame);
    // 把 pending 值挂到帧入口作用域，保证 restore/GC 期间存活。
    // 返回物化后的值（immediate 会转为 tracked，调用方须使用返回值）。
    neo::core::Value* trackRes(TryFrame& frame, neo::core::Value* res);
    // res 分派：Exception 找 catch；Interrupt 走 label；其他按返回值消费 finally。
    neo::core::Value* dispatchPending(neo::core::Value* res);
    // 返回值展开：消费 finally，耗尽后返回 value；跳转时返回 nullptr。
    neo::core::Value* unwindReturn(neo::core::Value* value);
    // 异常展开：从当前帧向外找 catch；无处理器时返回 exception。
    neo::core::Value* dispatchException(neo::core::Value* exception);
    // 三个出口信号。
    neo::core::Value* handleTryBodyEnd();
    neo::core::Value* handleCatchEnd();
    neo::core::Value* handleFinallyEnd();
    // 弹出一个作用域并同步维护 lexScopes_（出块摘除；逐迭代子作用域
    // 出栈时把映射恢复到同 id 的父循环作用域）。
    void popScopeTracked();

    // yield* 单步：把 sent（正常值/Throw/Return）转发给被委托迭代器。
    // 返回 nullptr 表示委托完成（结果已压栈）；否则返回 Yield Interrupt 或错误。
    neo::core::Value* delegateStep(neo::core::Value* sent);
    // 异步委托：await 得到内层结果后按其来源继续（next/throw 或 return）。
    neo::core::Value* delegateStepResult(neo::core::Value* result);
    neo::core::Value* delegateReturnResult(neo::core::Value* result);
    // 内层方法结果需 Await 时返回 Await Interrupt（由异步生成器 runner 消费）。
    neo::core::Value* awaitDelegate(neo::core::Value* value);
    // 结束委托状态。
    void clearDelegate();

    // 取 Code::strings[index]；越界返回 nullptr。
    const std::string* stringOperand(uint32_t index) const;

#ifndef NDEBUG
    // P2a 调试审计（不改变语义）：校验操作数栈的所有权不变式。
    // 栈值必须非空、未析构；native-owned 值必须是 leaf（复杂值须 copyForNative）。
    void auditStack(const char* where) const;
    // 截断/清空/析构前校验 [from, size) 将被丢弃的栈值全部为 GC-owned：
    // native-owned 值必须由生产方显式 freeUnowned，静默丢弃即泄漏。
    void auditDiscarded(size_t from, const char* where) const;
#endif

    // 二元运算公共实现（算术/关系处理函数委托到此）。
    neo::core::Value* binary(neo::core::BinaryOperator op);

    // —— 指令处理函数 ——
    neo::core::Value* opPushUndefined();
    neo::core::Value* opPushUninitialized();
    neo::core::Value* opPushNull();
    neo::core::Value* opPushTrue();
    neo::core::Value* opPushFalse();
    neo::core::Value* opPushNumber();
    neo::core::Value* opPushString();
    neo::core::Value* opPushKey();
    neo::core::Value* opPushBigInt();
    neo::core::Value* opPushRegExp();
    neo::core::Value* opDeclareVar();
    neo::core::Value* opDeclareGlobalVar();
    neo::core::Value* opDeclareGlobalFunction();
    neo::core::Value* opCheckGlobalLexical();
    neo::core::Value* opDefineGlobalLexical();
    neo::core::Value* opDirectEval();
    neo::core::Value* opDirectEvalSpread();
    neo::core::Value* opPop();
    neo::core::Value* opDup();
    neo::core::Value* opClone();
    neo::core::Value* opSwap();
    neo::core::Value* opDup2();
    neo::core::Value* opDeleteProp();
    neo::core::Value* opDeleteIdentifier();
    neo::core::Value* opSetPropKeep();
    neo::core::Value* opSetSuperPropKeep();
    neo::core::Value* opDefine();
    neo::core::Value* opInitialize();
    neo::core::Value* opLoad();
    neo::core::Value* opLoadSoft();
    neo::core::Value* opLoadGlobal();
    neo::core::Value* opDefineIfMissing();
    neo::core::Value* opEnableCompletion();
    neo::core::Value* opMergeCompletion();
    neo::core::Value* opCompletionToUndefined();
    neo::core::Value* opUpdateLoopValue();
    neo::core::Value* opLoopEnd();
    neo::core::Value* opLabelledEnd();
    neo::core::Value* opLoadCompletionResult();
    neo::core::Value* opUpdatePendingCompletion();
    neo::core::Value* opSetFunctionLength();
    neo::core::Value* opSetFunctionSloppy();
    neo::core::Value* opStore();
    neo::core::Value* opStoreGlobal();
    neo::core::Value* opStoreVar();
    neo::core::Value* opStoreGlobalVar();
    neo::core::Value* opUpdateLocal();
    neo::core::Value* opUpdateGlobal();
    // —— 函数级槽位（ADR-070 Phase 1）——
    neo::core::Value* opReserveSlots();
    neo::core::Value* opDefineSlot();
    neo::core::Value* opLoadSlot();
    neo::core::Value* opStoreSlot();
    neo::core::Value* opUpdateSlot();
    // —— 块级词法作用域槽位（ADR-070 Phase 2）——
    neo::core::Value* opPushLexScope();
    neo::core::Value* opDefineLexSlot();
    neo::core::Value* opLoadLexSlot();
    neo::core::Value* opStoreLexSlot();
    neo::core::Value* opUpdateLexSlot();
    neo::core::Value* updateLexSlot(uint32_t scopeId, uint32_t slot,
                                    const std::string& name, bool increment,
                                    bool postfix);
    // 恢复执行时按当前作用域链重建 id→块作用域映射。
    void rebuildLexScopes();
    // —— 闭包捕获槽位（ADR-070 Phase 3）——
    // 当前函数的 closureScope（入口 execScope 的父）；非函数入口返回 nullptr。
    neo::core::Scope* closureScope() const;
    neo::core::Value* opSetClosureAt();
    neo::core::Value* opLoadClosureSlot();
    neo::core::Value* opStoreClosureSlot();
    neo::core::Value* opUpdateClosureSlot();
    neo::core::Value* updateClosureSlot(uint32_t slot, const std::string& name,
                                        bool increment, bool postfix);
    // scopeKind → 执行作用域（1=参数作用域，2=函数体作用域）；无效返回 nullptr。
    neo::core::Scope* slotScope(uint32_t scopeKind) const;
    neo::core::Value* updateSlot(uint32_t scopeKind, uint32_t slot,
                                 const std::string& name, bool increment,
                                 bool postfix);
    // UpdateLocal/UpdateGlobal 共享实现：global 决定读写走 load/store 还是
    // loadGlobal/storeGlobal。
    neo::core::Value* updateIdentifier(const std::string& name, bool increment,
                                       bool postfix, bool global);
    neo::core::Value* opResolveWithRef();
    neo::core::Value* opStoreWithRef();
    neo::core::Value* opLoadWithRef();
    neo::core::Value* opLoadWithRefMethod();
    neo::core::Value* opStoreWithRefKeep();
    // 引用写回：base 按 isWith/hasSlot 解释；都不成立时回退到作用域链 store。
    neo::core::Value* storeRefValue(neo::core::Value* base, bool isWith,
                                    bool hasSlot, const std::string& name,
                                    neo::core::Value* value);
    neo::core::Value* opGetProp();
    neo::core::Value* opSetProp();
    neo::core::Value* opNewObject();
    neo::core::Value* opNewArray();
    neo::core::Value* opDefineProp();
    neo::core::Value* opDefineAccessor();
    neo::core::Value* opSetHomeObject();
    neo::core::Value* opInheritHomeObject();
    neo::core::Value* opSetProtoLiteral();
    neo::core::Value* opTemplateObject();
    neo::core::Value* opArrayAppend();
    neo::core::Value* opArrayGrow();
    neo::core::Value* opArraySpread();
    neo::core::Value* opObjectSpread();
    neo::core::Value* opObjectRest();
    neo::core::Value* opObjectRestDynamic();
    neo::core::Value* opForInKeys();
    neo::core::Value* opIsEnumerableOwn();
    neo::core::Value* opGetIterator();
    neo::core::Value* opIteratorNext();
    neo::core::Value* opIteratorNextCached();
    neo::core::Value* opIteratorClose();
    neo::core::Value* opGetAsyncIterator();
    neo::core::Value* opAsyncIteratorClose();
    neo::core::Value* opAdd();
    neo::core::Value* opSub();
    neo::core::Value* opMul();
    neo::core::Value* opDiv();
    neo::core::Value* opInc();
    neo::core::Value* opDec();
    neo::core::Value* increment(bool inc);
    neo::core::Value* opLt();
    neo::core::Value* opGt();
    neo::core::Value* opLe();
    neo::core::Value* opGe();
    neo::core::Value* opStrictEqual();
    neo::core::Value* opIn();
    neo::core::Value* opInstanceOf();
    neo::core::Value* opBinary();
    neo::core::Value* opUnary();
    neo::core::Value* opToString();
    neo::core::Value* opJmp();
    neo::core::Value* opJTrue();
    neo::core::Value* opJFalse();
    neo::core::Value* opJNotNullish();
    neo::core::Value* opTryBegin();
    neo::core::Value* opTryBeginInternal();
    neo::core::Value* opTryBodyEnd();
    neo::core::Value* opCatchEnd();
    neo::core::Value* opFinallyEnd();
    neo::core::Value* opThrow();
    neo::core::Value* opPushLabel();
    neo::core::Value* opPopLabel();
    neo::core::Value* opPopLabelIfTop();
    neo::core::Value* opBreak();
    neo::core::Value* opContinue();
    neo::core::Value* opBreakValue();
    neo::core::Value* opContinueValue();
    neo::core::Value* opPushScope();
    neo::core::Value* opPushVarScope();
    neo::core::Value* opMergeBodyScope();
    neo::core::Value* opPopScope();
    neo::core::Value* opPushWithScope();
    neo::core::Value* opIterationEnv();
    neo::core::Value* opCommitIterationEnv();
    neo::core::Value* opPushFunction();
    neo::core::Value* opSetParamNames();
    neo::core::Value* opSetClosure();
    neo::core::Value* opSetFuncName();
    neo::core::Value* opSetFuncNameBinding();
    neo::core::Value* opSetFuncNameIfAbsent();
    neo::core::Value* opSetFuncNameFromKey();
    neo::core::Value* opThrowReferenceError();
    neo::core::Value* opBodyStart();
    neo::core::Value* opThrowTypeError();
    neo::core::Value* opToPropertyKey();
    neo::core::Value* opToNumeric();
    neo::core::Value* opResolveSlot();
    neo::core::Value* opLoadSlotRef();
    neo::core::Value* opStoreSlotRef();
    neo::core::Value* opResolveRef();
    neo::core::Value* opStoreRef();
    neo::core::Value* opCheckGlobalVar();
    neo::core::Value* opCheckGlobalFunction();
    neo::core::Value* opStoreEvalFunction();
    neo::core::Value* opDirectEvalMethod();
    neo::core::Value* opDirectEvalMethodSpread();
    neo::core::Value* opDirectEvalMethodTail();
    neo::core::Value* opMarkParamInit();
    neo::core::Value* opDirectEvalTail();
    neo::core::Value* opInheritNewTarget();
    neo::core::Value* opBindThis();
    neo::core::Value* opLoadThis();
    neo::core::Value* opStoreThis();
    neo::core::Value* opCall();
    neo::core::Value* opCallMethod();
    neo::core::Value* opCallSpread();
    neo::core::Value* opCallMethodSpread();
    neo::core::Value* opTailCall();
    neo::core::Value* opTailCallMethod();
    neo::core::Value* opNew();
    neo::core::Value* opNewSpread();
    neo::core::Value* opLoadNewTarget();
    neo::core::Value* opImportMeta();
    neo::core::Value* opDynamicImport();
    neo::core::Value* opYield();
    neo::core::Value* opYieldDelegate();
    neo::core::Value* opAwait();
    neo::core::Value* opRestArgs();
    neo::core::Value* opPushClass();
    neo::core::Value* opSetStrict();
    neo::core::Value* opSetScopeStrict();
    neo::core::Value* opMarkCatchScope();
    neo::core::Value* opInitInstanceElements();
    neo::core::Value* opConstructSuper();
    neo::core::Value* opConstructSuperSpread();
    neo::core::Value* opGetSuperProp();
    neo::core::Value* opSetSuperProp();
    neo::core::Value* opGetSuperBase();
    neo::core::Value* opGetSuperPropFromBase();
    neo::core::Value* opSetSuperPropFromBase();
    neo::core::Value* opSetSuperPropFromBaseKeep();
    neo::core::Value* opDefineClassMethod();
    neo::core::Value* opDefineClassField();
    neo::core::Value* opDefinePrivateField();
    neo::core::Value* opDefinePrivateMethod();
    neo::core::Value* opGetPrivateField();
    neo::core::Value* opGetPrivateMethod();
    neo::core::Value* opGetPrivateGetter();
    neo::core::Value* opSetPrivateField();
    neo::core::Value* opSetPrivateSetter();
    neo::core::Value* opSetPrivateFieldKeep();
    neo::core::Value* opSetPrivateSetterKeep();
    neo::core::Value* opSetOwnerClass();
    neo::core::Value* opPrivateIn();
    neo::core::Value* opRet();
    neo::core::Value* opHalt();

    // 执行循环主体（run/resume 共用）。
    neo::core::Value* execute();
    // 返回值物化（ADR-068）：execute 可能返回栈上的 immediate，须在 VM 析构
    // 释放栈引用前转为 tracked，否则调用方拿到悬垂指针。
    neo::core::Value* finishResult(neo::core::Value* result);

    neo::core::IContext* ctx_;
    // immediate 工厂（dynamic_cast 一次并缓存；Context 是唯一实现）。
    neo::core::IImmediateFactory* immediate_ = nullptr;
    const Code* code_;
    uint32_t pc_ = 0;
    // 当前指令的起始字节偏移：处理函数推进 pc 后，异常位置仍能反查到本条指令。
    uint32_t instructionPc_ = 0;
    std::vector<neo::core::Value*> stack_;
    // 本指令期间从栈 pop 出来、被 C++ 局部借用的值（已 pin，下条指令解除）。
    std::vector<neo::core::Value*> borrowed_;
    std::vector<LabelFrame> labelStack_;
    std::vector<TryFrame> tryStack_;
    // yield* 委托中的被委托迭代器（nullptr = 不在委托中）。
    neo::core::Value* delegateIterator_ = nullptr;
    // GetIterator 时缓存的 [[NextMethod]]（Iterator Record 的一部分）。
    neo::core::Value* delegateNext_ = nullptr;
    // 被委托迭代器是否为异步（异步生成器的 yield*）。
    bool delegateAsync_ = false;
    // 正在等待的内层方法结果：0=无，1=next/throw 结果，2=return 结果，
    // 3=throw 且 done=true 时要 await 的 value。
    uint8_t delegateAwait_ = 0;
    // 当前等待的结果来自 throw()（done=true 时需 await value）。
    bool delegateThrow_ = false;

    // eval 完成值模式（ADR-033）：break/continue 携带完成值，try 帧做
    // UpdateEmpty(abrupt, undefined) 归一化。
    bool completionMode_ = false;
    // 最近一次被消费的 break 的完成值（EMPTY 用 Uninitialized 哨兵）。
    bool hasPendingBreak_ = false;
    bool pendingBreakEmpty_ = true;
    neo::core::Value* pendingBreakValue_ = nullptr;

    // 本次执行的入口作用域与模块根作用域（借用，V0 仅记录）。
    neo::core::Scope* entryScope_ = nullptr;
    neo::core::Scope* rootScope_ = nullptr;
    // 函数级槽位区间（ADR-070 Phase 1）：[1]=参数作用域（execScope），
    // [2] 索引为 1；[1] 为函数体作用域（push_var_scope）。基线为序言
    // 预留区间在 slots_ 中的起始下标。
    neo::core::Scope* slotScopes_[2] = {nullptr, nullptr};
    uint32_t slotBases_[2] = {0, 0};
    // 块级词法作用域：AST NodeId → (运行期 Scope, 槽位区间基线)。
    struct LexScope {
        neo::core::Scope* scope = nullptr;
        uint32_t base = 0;
    };
    std::unordered_map<uint32_t, LexScope> lexScopes_;
};

}  // namespace neo::vm

#endif  // NEO_VM_VM_H
