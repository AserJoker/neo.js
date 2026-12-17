// VM.cpp - V0 执行循环（ADR-060）
//
// 主循环只取 opcode、查分派表、消费处理函数返回的信号；pc 由处理函数推进。
// 所有 JS 语义（转换/运算/绑定规则）都交给 Engine 原语，VM 不重复编排。
//
// 关联 ADR: 004（执行模型）、006（异常即值）、016（运算符原语）、
//          024（字节码指令集）、037（调用栈）、060（VM 框架）

#include "vm/VM.h"

#include "core/ErrorKind.h"
#include "core/IContext.h"
#include "core/InterruptKind.h"
#include "core/OperatorKind.h"
#include "core/Scope.h"
#include "core/types/Exception.h"
#include "core/types/Function.h"
#include "core/types/Interrupt.h"
#include "core/types/Number.h"
#include "core/types/TypeBehavior.h"

#include "bigint/BigInt.h"
#include "infra/PerfProbe.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>

namespace neo::vm {

NEO_PERF_SLOT(vm_instructions);
NEO_PERF_SLOT(vm_run);
NEO_PERF_SLOT(binary_slow);

#if defined(NEO_PERF_PROBE)
namespace {
// JS 函数调用会新建 VM 并嵌套进入 execute()；只在最外层计时，
// 避免嵌套累加把 vm_run 放大成「包含子调用」的 inclusive 时间。
thread_local int g_vmRunDepth = 0;

// 按 opcode 计数：定位 VM 指令开销集中在哪些指令上。
struct OpcodeProbe {
    std::array<::neo::infra::PerfSlot, kOpCodeCount> slots;
    OpcodeProbe() {
        for (std::size_t i = 0; i < kOpCodeCount; ++i) {
            slots[i].name = opCodeName(static_cast<OpCode>(i));
            ::neo::infra::registerPerfSlot(&slots[i]);
        }
    }
};
OpcodeProbe& opcodeProbe() {
    static OpcodeProbe probe;
    return probe;
}
}  // namespace
#endif

namespace detail = neo::core::detail;

namespace {
// VM 临时值引用：语义同 PinGuard，但释放统一走 immediate 工厂。
// immediate 的 pinRef 归零必须由工厂回收槽位（ADR-068）；直接 pinRefDec
// 会让值既不在栈上也不在 free-list，形成泄漏。
class TempValueRef {
public:
    TempValueRef(neo::core::IImmediateFactory* factory, neo::core::Value* v)
        : factory_(factory), value_(v) {
        if (value_ != nullptr) value_->pinRefInc();
    }
    ~TempValueRef() { release(); }
    TempValueRef(const TempValueRef&) = delete;
    TempValueRef& operator=(const TempValueRef&) = delete;

    neo::core::Value* get() const { return value_; }

private:
    void release() {
        if (value_ != nullptr) {
            factory_->releaseValuePin(value_);
            value_ = nullptr;
        }
    }

    neo::core::IImmediateFactory* factory_;
    neo::core::Value* value_;
};
}  // namespace

using neo::core::BinaryOperator;
using neo::core::ErrorKind;
using neo::core::IContext;
using neo::core::IImmediateFactory;
using neo::core::Scope;
using neo::core::SourcePosition;
using neo::core::TypeKind;
using neo::core::Value;

namespace {

// 把类数组的 length 个元素读入 out（展开调用实参用）。
// 成功返回 nullptr，失败返回错误值。
Value* readArrayElements(IContext* ctx, Value* array,
                         std::vector<Value*>& out) {
    Value* lengthValue = ctx->getProperty(array, "length");
    if (detail::isErrorValue(lengthValue)) return lengthValue;
    Value* lengthNumber = ctx->toNumber(lengthValue);
    if (detail::isErrorValue(lengthNumber)) return lengthNumber;
    double length = neo::core::detail::numberValue(lengthNumber);
    if (length <= 0.0) return nullptr;
    const size_t count = static_cast<size_t>(length);
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        Value* value =
            ctx->getProperty(array, ctx->createString(std::to_string(i)));
        if (detail::isErrorValue(value)) return value;
        out.push_back(value);
    }
    return nullptr;
}

uint16_t readU16(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t readU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

}  // namespace

const char* opCodeName(OpCode op) {
    switch (op) {
        case OpCode::PushUndefined: return "push_undefined";
        case OpCode::PushUninitialized: return "push_uninitialized";
        case OpCode::PushNull:      return "push_null";
        case OpCode::PushTrue:      return "push_true";
        case OpCode::PushFalse:     return "push_false";
        case OpCode::PushNumber:    return "push_number";
        case OpCode::PushString:    return "push_string";
        case OpCode::PushKey:       return "push_key";
        case OpCode::PushBigInt:    return "push_bigint";
        case OpCode::Pop:           return "pop";
        case OpCode::Dup:           return "dup";
        case OpCode::Clone:         return "clone";
        case OpCode::Swap:          return "swap";
        case OpCode::Define:        return "define";
        case OpCode::Initialize:    return "initialize";
        case OpCode::Load:          return "load";
        case OpCode::LoadSoft:      return "load_soft";
        case OpCode::LoadGlobal:    return "load_global";
        case OpCode::DefineIfMissing: return "define_if_missing";
        case OpCode::Store:         return "store";
        case OpCode::StoreGlobal:   return "store_global";
        case OpCode::StoreVar:      return "store_var";
        case OpCode::ResolveWithRef: return "resolve_with_ref";
        case OpCode::StoreWithRef:  return "store_with_ref";
        case OpCode::LoadWithRef:   return "load_with_ref";
        case OpCode::LoadWithRefMethod: return "load_with_ref_method";
        case OpCode::ResolveRef:    return "resolve_ref";
        case OpCode::StoreRef:      return "store_ref";
        case OpCode::CheckGlobalVar:      return "check_global_var";
        case OpCode::CheckGlobalFunction: return "check_global_function";
        case OpCode::StoreEvalFunction:   return "store_eval_function";
        case OpCode::DirectEvalMethod:    return "direct_eval_method";
        case OpCode::DirectEvalMethodSpread: return "direct_eval_method_spread";
        case OpCode::DirectEvalMethodTail: return "direct_eval_method_tail";
        case OpCode::StoreGlobalVar: return "store_global_var";
        case OpCode::UpdateLocal: return "update_local";
        case OpCode::UpdateGlobal: return "update_global";
        case OpCode::ReserveSlots: return "reserve_slots";
        case OpCode::DefineSlot: return "define_slot";
        case OpCode::LoadSlot: return "load_slot";
        case OpCode::StoreSlot: return "store_slot";
        case OpCode::UpdateSlot: return "update_slot";
        case OpCode::PushLexScope: return "push_lex_scope";
        case OpCode::DefineLexSlot: return "define_lex_slot";
        case OpCode::LoadLexSlot: return "load_lex_slot";
        case OpCode::StoreLexSlot: return "store_lex_slot";
        case OpCode::UpdateLexSlot: return "update_lex_slot";
        case OpCode::SetClosureAt: return "set_closure_at";
        case OpCode::LoadClosureSlot: return "load_closure_slot";
        case OpCode::StoreClosureSlot: return "store_closure_slot";
        case OpCode::UpdateClosureSlot: return "update_closure_slot";
        case OpCode::StoreWithRefKeep: return "store_with_ref_keep";
        case OpCode::GetProp:       return "get_prop";
        case OpCode::SetProp:       return "set_prop";
        case OpCode::NewObject:     return "new_object";
        case OpCode::NewArray:      return "new_array";
        case OpCode::DefineProp:    return "define_prop";
        case OpCode::DefineAccessor: return "define_accessor";
        case OpCode::SetHomeObject: return "set_home_object";
        case OpCode::InheritHomeObject: return "inherit_home_object";
        case OpCode::SetProtoLiteral: return "set_proto_literal";
        case OpCode::TemplateObject: return "template_object";
        case OpCode::ArrayAppend:   return "array_append";
        case OpCode::ArrayGrow:     return "array_grow";
        case OpCode::ArraySpread:   return "array_spread";
        case OpCode::ObjectSpread:  return "object_spread";
        case OpCode::ObjectRest:    return "object_rest";
        case OpCode::ObjectRestDynamic: return "object_rest_dynamic";
        case OpCode::ForInKeys:     return "for_in_keys";
        case OpCode::IsEnumerableOwn: return "is_enumerable_own";
        case OpCode::GetIterator:   return "get_iterator";
        case OpCode::IteratorNext:  return "iterator_next";
        case OpCode::IteratorNextCached: return "iterator_next_cached";
        case OpCode::IteratorClose: return "iterator_close";
        case OpCode::Add:           return "add";
        case OpCode::Sub:           return "sub";
        case OpCode::Mul:           return "mul";
        case OpCode::Div:           return "div";
        case OpCode::Inc:           return "inc";
        case OpCode::Dec:           return "dec";
        case OpCode::ToNumeric:     return "to_numeric";
        case OpCode::ResolveSlot:   return "resolve_slot";
        case OpCode::LoadSlotRef:   return "load_slot_ref";
        case OpCode::StoreSlotRef:  return "store_slot_ref";
        case OpCode::MarkParamInit: return "mark_param_init";
        case OpCode::DirectEvalTail: return "direct_eval_tail";
        case OpCode::InheritNewTarget: return "inherit_new_target";
        case OpCode::Lt:            return "lt";
        case OpCode::Gt:            return "gt";
        case OpCode::Le:            return "le";
        case OpCode::Ge:            return "ge";
        case OpCode::StrictEqual:   return "strict_equal";
        case OpCode::In:            return "in";
        case OpCode::InstanceOf:    return "instance_of";
        case OpCode::Binary:        return "binary";
        case OpCode::Unary:         return "unary";
        case OpCode::ToString:      return "to_string";
        case OpCode::Jmp:           return "jmp";
        case OpCode::JTrue:         return "jtrue";
        case OpCode::JFalse:        return "jfalse";
        case OpCode::JNotNullish:   return "jnotnullish";
        case OpCode::TryBegin:      return "try_begin";
        case OpCode::TryBeginInternal: return "try_begin_internal";
        case OpCode::TryBodyEnd:    return "try_body_end";
        case OpCode::CatchEnd:      return "catch_end";
        case OpCode::FinallyEnd:    return "finally_end";
        case OpCode::Throw:         return "throw";
        case OpCode::PushLabel:     return "push_label";
        case OpCode::PopLabel:      return "pop_label";
        case OpCode::PopLabelIfTop: return "pop_label_if_top";
        case OpCode::Break:         return "break";
        case OpCode::Continue:      return "continue";
        case OpCode::BreakValue:    return "break_value";
        case OpCode::ContinueValue: return "continue_value";
        case OpCode::EnableCompletion: return "enable_completion";
        case OpCode::MergeCompletion: return "merge_completion";
        case OpCode::CompletionToUndefined: return "completion_to_undefined";
        case OpCode::UpdateLoopValue: return "update_loop_value";
        case OpCode::LoopEnd:       return "loop_end";
        case OpCode::LabelledEnd:   return "labelled_end";
        case OpCode::LoadCompletionResult: return "load_completion_result";
        case OpCode::UpdatePendingCompletion: return "update_pending_completion";
        case OpCode::SetFunctionLength: return "set_function_length";
        case OpCode::SetFunctionSloppy: return "set_function_sloppy";
        case OpCode::PushScope:     return "push_scope";
        case OpCode::PushVarScope:  return "push_var_scope";
        case OpCode::MergeBodyScope: return "merge_body_scope";
        case OpCode::PopScope:      return "pop_scope";
        case OpCode::PushWithScope: return "push_with_scope";
        case OpCode::IterationEnv:  return "iteration_env";
        case OpCode::CommitIterationEnv: return "commit_iteration_env";
        case OpCode::PushFunction:  return "push_function";
        case OpCode::SetParamNames: return "set_param_names";
        case OpCode::SetClosure:    return "set_closure";
        case OpCode::SetFuncName:   return "set_func_name";
        case OpCode::SetFuncNameBinding: return "set_func_name_binding";
        case OpCode::SetFuncNameIfAbsent: return "set_func_name_if_absent";
        case OpCode::SetFuncNameFromKey:  return "set_func_name_from_key";
        case OpCode::ThrowReferenceError: return "throw_reference_error";
        case OpCode::BodyStart:     return "body_start";
        case OpCode::ThrowTypeError: return "throw_type_error";
        case OpCode::ToPropertyKey: return "to_property_key";
        case OpCode::BindThis:      return "bind_this";
        case OpCode::LoadThis:      return "load_this";
        case OpCode::StoreThis:     return "store_this";
        case OpCode::Call:          return "call";
        case OpCode::CallMethod:    return "call_method";
        case OpCode::CallSpread:    return "call_spread";
        case OpCode::CallMethodSpread: return "call_method_spread";
        case OpCode::TailCall:      return "tail_call";
        case OpCode::TailCallMethod: return "tail_call_method";
        case OpCode::New:           return "new";
        case OpCode::NewSpread:     return "new_spread";
        case OpCode::LoadNewTarget: return "load_new_target";
        case OpCode::Yield:         return "yield";
        case OpCode::Await:         return "await";
        case OpCode::Ret:           return "ret";
        case OpCode::Halt:          return "hlt";
        case OpCode::RestArgs:      return "rest_args";
        case OpCode::PushClass:     return "push_class";
        case OpCode::SetStrict:     return "set_strict";
        case OpCode::MarkCatchScope: return "mark_catch_scope";
        case OpCode::InitInstanceElements: return "init_instance_elements";
        case OpCode::ConstructSuper: return "construct_super";
        case OpCode::ConstructSuperSpread: return "construct_super_spread";
        case OpCode::GetSuperProp:  return "get_super_prop";
        case OpCode::SetSuperProp:  return "set_super_prop";
        case OpCode::GetSuperBase:  return "get_super_base";
        case OpCode::GetSuperPropFromBase: return "get_super_prop_from_base";
        case OpCode::SetSuperPropFromBase: return "set_super_prop_from_base";
        case OpCode::SetSuperPropFromBaseKeep:
            return "set_super_prop_from_base_keep";
        case OpCode::DefineClassMethod: return "define_class_method";
        case OpCode::DefineClassField: return "define_class_field";
        case OpCode::YieldDelegate: return "yield_delegate";
        case OpCode::Dup2:          return "dup2";
        case OpCode::DeleteProp:    return "delete_prop";
        case OpCode::DeleteIdentifier: return "delete_identifier";
        case OpCode::SetPropKeep:   return "set_prop_keep";
        case OpCode::SetSuperPropKeep: return "set_super_prop_keep";
        case OpCode::DefinePrivateField: return "define_private_field";
        case OpCode::DefinePrivateMethod: return "define_private_method";
        case OpCode::GetPrivateField: return "get_private_field";
        case OpCode::GetPrivateMethod: return "get_private_method";
        case OpCode::GetPrivateGetter: return "get_private_getter";
        case OpCode::SetPrivateField: return "set_private_field";
        case OpCode::SetPrivateSetter: return "set_private_setter";
        case OpCode::SetPrivateFieldKeep: return "set_private_field_keep";
        case OpCode::SetPrivateSetterKeep: return "set_private_setter_keep";
        case OpCode::SetOwnerClass: return "set_owner_class";
        case OpCode::PrivateIn:     return "private_in";
        case OpCode::ImportMeta:    return "import_meta";
        case OpCode::DynamicImport: return "dynamic_import";
        case OpCode::GetAsyncIterator: return "get_async_iterator";
        case OpCode::AsyncIteratorClose: return "async_iterator_close";
        case OpCode::PushRegExp:    return "push_regexp";
        case OpCode::DeclareVar:    return "declare_var";
        case OpCode::DeclareGlobalVar: return "declare_global_var";
        case OpCode::DeclareGlobalFunction: return "declare_global_function";
        case OpCode::CheckGlobalLexical: return "check_global_lexical";
        case OpCode::DefineGlobalLexical: return "define_global_lexical";
        case OpCode::DirectEval:    return "direct_eval";
        case OpCode::DirectEvalSpread: return "direct_eval_spread";
        case OpCode::SetScopeStrict: return "set_scope_strict";
    }
    return "<unknown>";
}

VM::VM(IContext* ctx, const Code* code)
    : ctx_(ctx),
      immediate_(dynamic_cast<IImmediateFactory*>(ctx)),
      code_(code),
      entryScope_(ctx->current()),
      rootScope_(ctx->root()) {
    assert(immediate_ != nullptr && "IContext must implement IImmediateFactory");
}

VM::~VM() {
#ifndef NDEBUG
    auditDiscarded(0, "~VM");
#endif
    releaseBorrowed();
    releaseStack();
}

#ifndef NDEBUG
namespace {
// 统计 data 的直接子 Value 数：native-owned 栈值只允许 leaf。
class StackChildCounter final : public neo::core::IGCVisitor {
public:
    size_t count = 0;
    void visit(Value*) override { ++count; }
    void visitScope(Scope*) override {}
};
}  // namespace

void VM::auditStack(const char* where) const {
    (void)where;
    for (size_t i = 0; i < stack_.size(); ++i) {
        Value* v = stack_[i];
        assert(v != nullptr && "VM stack holds null value");
        if (v == nullptr) continue;
        assert(!v->dead() && "VM stack holds dead value");
        assert(v->pinRef() > 0 && "VM stack value missing its stack ref");
        if (!v->gcOwned() && !v->immediate() && v->data() != nullptr) {
            StackChildCounter counter;
            v->data()->enumerateChildren(&counter);
            assert(counter.count == 0 &&
                   "VM stack holds native-owned complex value (use copyForNative)");
        }
    }
}

void VM::auditDiscarded(size_t from, const char* where) const {
    (void)where;
    for (size_t i = from; i < stack_.size(); ++i) {
        Value* v = stack_[i];
        assert(v != nullptr && "VM is discarding a null stack value");
        if (v == nullptr) continue;
        assert(v->pinRef() > 0 && "VM is discarding a value without its stack ref");
        assert((v->gcOwned() || v->immediate()) &&
               "VM is discarding a native-owned stack value (freeUnowned first)");
    }
}
#endif

const VM::Handler* VM::handlers() {
    static const Handler table[kOpCodeCount] = {
        &VM::opPushUndefined,
        &VM::opPushUninitialized,
        &VM::opPushNull,
        &VM::opPushTrue,
        &VM::opPushFalse,
        &VM::opPushNumber,
        &VM::opPushString,
        &VM::opPushKey,
        &VM::opPushBigInt,
        &VM::opPop,
        &VM::opDup,
        &VM::opClone,
        &VM::opSwap,
        &VM::opDefine,
        &VM::opInitialize,
        &VM::opLoad,
        &VM::opLoadSoft,
        &VM::opLoadGlobal,
        &VM::opDefineIfMissing,
        &VM::opStore,
        &VM::opStoreGlobal,
        &VM::opStoreVar,
        &VM::opResolveWithRef,
        &VM::opStoreWithRef,
        &VM::opLoadWithRef,
        &VM::opStoreWithRefKeep,
        &VM::opGetProp,
        &VM::opSetProp,
        &VM::opNewObject,
        &VM::opNewArray,
        &VM::opDefineProp,
        &VM::opDefineAccessor,
        &VM::opSetHomeObject,
        &VM::opInheritHomeObject,
        &VM::opSetProtoLiteral,
        &VM::opTemplateObject,
        &VM::opArrayAppend,
        &VM::opArrayGrow,
        &VM::opArraySpread,
        &VM::opObjectSpread,
        &VM::opObjectRest,
        &VM::opObjectRestDynamic,
        &VM::opForInKeys,
        &VM::opIsEnumerableOwn,
        &VM::opGetIterator,
        &VM::opIteratorNext,
        &VM::opIteratorNextCached,
        &VM::opIteratorClose,
        &VM::opAdd,
        &VM::opSub,
        &VM::opMul,
        &VM::opDiv,
        &VM::opInc,
        &VM::opDec,
        &VM::opLt,
        &VM::opGt,
        &VM::opLe,
        &VM::opGe,
        &VM::opStrictEqual,
        &VM::opIn,
        &VM::opUnary,
        &VM::opToString,
        &VM::opJmp,
        &VM::opJTrue,
        &VM::opJFalse,
        &VM::opJNotNullish,
        &VM::opTryBegin,
        &VM::opTryBeginInternal,
        &VM::opTryBodyEnd,
        &VM::opCatchEnd,
        &VM::opFinallyEnd,
        &VM::opThrow,
        &VM::opPushLabel,
        &VM::opPopLabel,
        &VM::opPopLabelIfTop,
        &VM::opBreak,
        &VM::opContinue,
        &VM::opBreakValue,
        &VM::opContinueValue,
        &VM::opEnableCompletion,
        &VM::opMergeCompletion,
        &VM::opCompletionToUndefined,
        &VM::opUpdateLoopValue,
        &VM::opLoopEnd,
        &VM::opLabelledEnd,
        &VM::opLoadCompletionResult,
        &VM::opUpdatePendingCompletion,
        &VM::opSetFunctionLength,
        &VM::opSetFunctionSloppy,
        &VM::opPushScope,
        &VM::opPushVarScope,
        &VM::opPopScope,
        &VM::opPushWithScope,
        &VM::opIterationEnv,
        &VM::opCommitIterationEnv,
        &VM::opPushFunction,
        &VM::opSetParamNames,
        &VM::opSetClosure,
        &VM::opSetFuncName,
        &VM::opSetFuncNameBinding,
        &VM::opBindThis,
        &VM::opLoadThis,
        &VM::opStoreThis,
        &VM::opCall,
        &VM::opCallMethod,
        &VM::opCallSpread,
        &VM::opCallMethodSpread,
        &VM::opTailCall,
        &VM::opTailCallMethod,
        &VM::opNew,
        &VM::opNewSpread,
        &VM::opLoadNewTarget,
        &VM::opYield,
        &VM::opAwait,
        &VM::opRet,
        &VM::opHalt,
        &VM::opRestArgs,
        &VM::opPushClass,
        &VM::opSetStrict,
        &VM::opMarkCatchScope,
        &VM::opInitInstanceElements,
        &VM::opConstructSuper,
        &VM::opConstructSuperSpread,
        &VM::opGetSuperProp,
        &VM::opSetSuperProp,
        &VM::opGetSuperBase,
        &VM::opGetSuperPropFromBase,
        &VM::opSetSuperPropFromBase,
        &VM::opSetSuperPropFromBaseKeep,
        &VM::opDefineClassMethod,
        &VM::opDefineClassField,
        &VM::opYieldDelegate,
        &VM::opDup2,
        &VM::opDeleteProp,
        &VM::opDeleteIdentifier,
        &VM::opSetPropKeep,
        &VM::opSetSuperPropKeep,
        &VM::opDefinePrivateField,
        &VM::opDefinePrivateMethod,
        &VM::opGetPrivateField,
        &VM::opGetPrivateMethod,
        &VM::opGetPrivateGetter,
        &VM::opSetPrivateField,
        &VM::opSetPrivateSetter,
        &VM::opSetPrivateFieldKeep,
        &VM::opSetPrivateSetterKeep,
        &VM::opSetOwnerClass,
        &VM::opPrivateIn,
        &VM::opImportMeta,
        &VM::opDynamicImport,
        &VM::opGetAsyncIterator,
        &VM::opAsyncIteratorClose,
        &VM::opPushRegExp,
        &VM::opDeclareVar,
        &VM::opDeclareGlobalVar,
        &VM::opDeclareGlobalFunction,
        &VM::opCheckGlobalLexical,
        &VM::opDefineGlobalLexical,
        &VM::opDirectEval,
        &VM::opDirectEvalSpread,
        &VM::opSetScopeStrict,
        &VM::opInstanceOf,
        &VM::opBinary,
        &VM::opSetFuncNameIfAbsent,
        &VM::opSetFuncNameFromKey,
        &VM::opThrowReferenceError,
        &VM::opBodyStart,
        &VM::opThrowTypeError,
        &VM::opToPropertyKey,
        &VM::opToNumeric,
        &VM::opResolveSlot,
        &VM::opLoadSlotRef,
        &VM::opStoreSlotRef,
        &VM::opMarkParamInit,
        &VM::opDirectEvalTail,
        &VM::opInheritNewTarget,
        &VM::opLoadWithRefMethod,
        &VM::opResolveRef,
        &VM::opStoreRef,
        &VM::opCheckGlobalVar,
        &VM::opCheckGlobalFunction,
        &VM::opStoreEvalFunction,
        &VM::opDirectEvalMethod,
        &VM::opDirectEvalMethodSpread,
        &VM::opDirectEvalMethodTail,
        &VM::opStoreGlobalVar,
        &VM::opUpdateLocal,
        &VM::opUpdateGlobal,
        &VM::opReserveSlots,
        &VM::opDefineSlot,
        &VM::opLoadSlot,
        &VM::opStoreSlot,
        &VM::opUpdateSlot,
        &VM::opPushLexScope,
        &VM::opDefineLexSlot,
        &VM::opLoadLexSlot,
        &VM::opStoreLexSlot,
        &VM::opUpdateLexSlot,
        &VM::opSetClosureAt,
        &VM::opLoadClosureSlot,
        &VM::opStoreClosureSlot,
        &VM::opUpdateClosureSlot,
        &VM::opMergeBodyScope,
    };
    return table;
}

SourcePosition VM::currentPosition() const {
    const SourcePosition* position = code_->sourceMap.lookup(instructionPc_);
    return position == nullptr ? SourcePosition{} : *position;
}

const std::string* VM::stringOperand(uint32_t index) const {
    if (index >= code_->strings.size()) return nullptr;
    return &code_->strings[index];
}

Value* VM::fail(Value* error) {
    // Engine 原语创建错误时不知道 pc；VM 用 SourceMap 补全异常栈顶位置。
    // 异常展开由 run 主循环统一处理（Fatal 不参与）。
    ctx_->setExceptionPosition(error, currentPosition());
    return error;
}

Value* VM::badBytecode(const char* message) {
    return fail(ctx_->createErrorException(ErrorKind::Error, message));
}

void VM::restoreFrame(const TryFrame& frame) {
#ifndef NDEBUG
    if (stack_.size() > frame.stackDepth) {
        auditDiscarded(frame.stackDepth, "restoreFrame");
    }
#endif
    if (stack_.size() > frame.stackDepth) truncateStack(frame.stackDepth);
    if (labelStack_.size() > frame.labelDepth) {
        labelStack_.resize(frame.labelDepth);
    }
    while (ctx_->current() != nullptr && ctx_->current() != frame.scope) {
        popScopeTracked();
    }
}

void VM::popScopeTracked() {
    if (Scope* scope = ctx_->current()) {
        const uint32_t id = scope->lexicalId();
        if (id != 0) {
            lexScopes_.erase(id);
            // 逐迭代子作用域出栈：映射回到仍在外层的循环作用域（同一 id）。
            Scope* parent = scope->parent();
            if (parent != nullptr && parent->lexicalId() == id) {
                lexScopes_[id] = LexScope{parent, parent->lexicalBase()};
            }
        }
    }
    ctx_->popScope();
}

Value* VM::trackRes(TryFrame& frame, Value* res) {
    if (res == nullptr) return res;
    res = immediate_->materialize(res);
    if (frame.scope != nullptr) frame.scope->add(res);
    return res;
}

Value* VM::unwindReturn(Value* value) {
    while (!tryStack_.empty()) {
        TryFrame& frame = tryStack_.back();
        if (frame.finallyStart != 0) {
            uint32_t finallyPc = frame.finallyStart;
            frame.finallyStart = 0;
            // 进入 finally 后不得再回到同一 try 的 catch。
            frame.catchStart = 0;
            value = trackRes(frame, value);
            frame.res = value;
            restoreFrame(frame);
            pc_ = finallyPc;
            return nullptr;
        }
        restoreFrame(frame);
        tryStack_.pop_back();
    }
    return value;
}

Value* VM::dispatchException(Value* exception) {
    while (!tryStack_.empty()) {
        TryFrame& frame = tryStack_.back();
        if (frame.catchStart != 0) {
            uint32_t catchPc = frame.catchStart;
            frame.catchStart = 0;
            // restore 可能 pop 作用域并触发 GC，先把异常挂到入口作用域。
            trackRes(frame, exception);
            restoreFrame(frame);

            Value* child =
                static_cast<neo::core::ExceptionData*>(exception->data())->child;
            // catch 作用域由编译器创建；在此之前先挂在入口作用域保活。
            trackRes(frame, child);
            push(child);
            pc_ = catchPc;
            return nullptr;
        }
        if (frame.finallyStart != 0) {
            uint32_t finallyPc = frame.finallyStart;
            frame.finallyStart = 0;
            // 进入 finally 后不得再回到同一 try 的 catch。
            frame.catchStart = 0;
            frame.res = exception;
            trackRes(frame, exception);
            restoreFrame(frame);
            pc_ = finallyPc;
            return nullptr;
        }
        restoreFrame(frame);
        tryStack_.pop_back();
    }
    return exception;
}

Value* VM::dispatchPending(Value* res) {
    if (res == nullptr) return nullptr;
    if (res->type()->kind() == neo::core::TypeKind::Exception) {
        return dispatchException(res);
    }
    if (detail::isInterruptValue(res)) {
        auto* data = neo::core::asInterrupt(res);
        if (data != nullptr &&
            (data->kind == neo::core::InterruptKind::Break ||
             data->kind == neo::core::InterruptKind::Continue)) {
            return handleLabelInterrupt(res);
        }
    }
    return unwindReturn(res);
}

Value* VM::handleTryBodyEnd() {
    if (tryStack_.empty()) return badBytecode("try_body_end: empty try stack");
    TryFrame& frame = tryStack_.back();
    if (frame.finallyStart != 0) {
        uint32_t finallyPc = frame.finallyStart;
        frame.finallyStart = 0;
        // 进入 finally 后不得再回到同一 try 的 catch。
        frame.catchStart = 0;
        restoreFrame(frame);
        pc_ = finallyPc;
        return nullptr;
    }
    uint32_t endPc = frame.tryEnd;
    restoreFrame(frame);
    tryStack_.pop_back();
    pc_ = endPc;
    return nullptr;
}

Value* VM::handleCatchEnd() {
    if (tryStack_.empty()) return badBytecode("catch_end: empty try stack");
    TryFrame& frame = tryStack_.back();
    if (frame.finallyStart != 0) {
        uint32_t finallyPc = frame.finallyStart;
        frame.finallyStart = 0;
        restoreFrame(frame);
        pc_ = finallyPc;
        return nullptr;
    }
    uint32_t endPc = frame.tryEnd;
    restoreFrame(frame);
    tryStack_.pop_back();
    pc_ = endPc;
    return nullptr;
}

Value* VM::handleFinallyEnd() {
    if (tryStack_.empty()) return badBytecode("finally_end: empty try stack");
    TryFrame& frame = tryStack_.back();
    Value* res = frame.res;
    uint32_t endPc = frame.tryEnd;
    restoreFrame(frame);
    tryStack_.pop_back();

    if (res == nullptr) {
        pc_ = endPc;
        return nullptr;
    }
    // try/finally 返回 UpdateEmpty(F, undefined)：break/continue 的 EMPTY
    // 完成值在离开 try 时归一化为 undefined。
    if (completionMode_ && frame.normalizeAbruptCompletion &&
        detail::isInterruptValue(res)) {
        auto* data = neo::core::asInterrupt(res);
        if (data != nullptr &&
            (data->kind == neo::core::InterruptKind::Break ||
             data->kind == neo::core::InterruptKind::Continue) &&
            data->value != nullptr &&
            data->value->type()->kind() == neo::core::TypeKind::Uninitialized) {
            data->value = ctx_->createUndefined();
        }
    }
    // 帧已弹出：先把 pending 值挂到当前作用域，跨帧展开期间保活。
    if (ctx_->current() != nullptr) ctx_->current()->add(res);
    return dispatchPending(res);
}

VmState VM::snapshot() {
    VmState state;
    state.pc = pc_;
    // 栈上的 immediate 不能被 VmState 直接持有：VM 析构会释放其栈引用，
    // 而 VmState 只靠 GC 标记存活。物化为 tracked 副本，并临时 pin 住，
    // 避免构建期间（createValueRaw 可能触发 GC）副本被回收。
    state.stack.reserve(stack_.size());
    std::vector<Value*> materialized;
    for (Value* v : stack_) {
        if (v != nullptr && v->immediate()) {
            Value* copy = immediate_->materialize(v);
            if (copy == nullptr || copy == ctx_->oomValue()) {
                // OOM：保留原 immediate 并额外 pin，宁可泄漏也不能悬垂。
                v->pinRefInc();
                state.stack.push_back(v);
                continue;
            }
            copy->pinRefInc();
            materialized.push_back(copy);
            state.stack.push_back(copy);
        } else {
            state.stack.push_back(v);
        }
    }
    for (Value* copy : materialized) copy->pinRefDec();
    state.labelStack = labelStack_;
    state.tryStack = tryStack_;
    state.entryScope = entryScope_;
    state.rootScope = rootScope_;
    state.currentScope = ctx_->current();
    for (int i = 0; i < 2; ++i) {
        state.slotScopes[i] = slotScopes_[i];
        state.slotBases[i] = slotBases_[i];
    }
    state.delegateIterator = delegateIterator_;
    state.delegateNext = delegateNext_;
    state.delegateAsync = delegateAsync_;
    state.delegateAwait = delegateAwait_;
    state.delegateThrow = delegateThrow_;
    return state;
}

void VM::restore(const VmState& state) {
    pc_ = state.pc;
    instructionPc_ = state.pc;
#ifndef NDEBUG
    auditDiscarded(0, "restore");
#endif
    // 归还当前栈引用，再从快照重建并取得新的栈引用。
    // VmState 不持有 pinRef：挂起期间其栈值由协程对象 visitVmState 标记。
    releaseStack();
    stack_ = state.stack;
    for (Value* v : stack_) {
        if (v != nullptr) v->pinRefInc();
    }
    labelStack_ = state.labelStack;
    tryStack_ = state.tryStack;
    entryScope_ = state.entryScope;
    rootScope_ = state.rootScope;
    for (int i = 0; i < 2; ++i) {
        slotScopes_[i] = state.slotScopes[i];
        slotBases_[i] = state.slotBases[i];
    }
    delegateIterator_ = state.delegateIterator;
    delegateNext_ = state.delegateNext;
    delegateAsync_ = state.delegateAsync;
    delegateAwait_ = state.delegateAwait;
    delegateThrow_ = state.delegateThrow;
    if (state.currentScope != nullptr) {
        ctx_->setCurrentScope(state.currentScope);
    }
    // 块级词法作用域映射不是快照的一部分：按恢复后的作用域链重建。
    rebuildLexScopes();
}

Value* VM::resume(const VmState& state, Value* sent) {
    restore(state);
    // yield* 挂起点：把注入值转发给被委托迭代器，而不是当作普通 yield 结果。
    // 被委托值 await 失败后的 throw 已自行关闭迭代器，直接作用于 yield* 表达式。
    const bool skipDelegate =
        detail::isInterruptValue(sent) && asInterrupt(sent)->skipDelegate;
    // 被委托值 await 失败已关闭内层迭代器：yield* 以 throw 终止，清空委托状态，
    // 避免后续挂起点把消费者输入误转发给已关闭的迭代器。
    if (skipDelegate && delegateIterator_ != nullptr) clearDelegate();
    // 异步委托：等待的是内层 next/return/throw 返回的 Promise 结果，而不是
    // 消费者输入。拒绝（Throw 注入）直接抛到 yield* 表达式，规范不做 IteratorClose。
    if (delegateIterator_ != nullptr && delegateAwait_ != 0 && !skipDelegate) {
        const uint8_t phase = delegateAwait_;
        delegateAwait_ = 0;
        if (detail::isInterruptValue(sent) &&
            asInterrupt(sent)->kind == neo::core::InterruptKind::Throw) {
            clearDelegate();
            Value* pending = dispatchException(asInterrupt(sent)->value);
            if (pending != nullptr) return pending;
            return finishResult(execute());
        }
        Value* resolved = sent != nullptr ? sent : ctx_->createUndefined();
        Value* pending = nullptr;
        if (phase == 3) {
            // throw 且 done=true：await 后的值作为 yield* 表达式的值。
            clearDelegate();
            push(resolved);
        } else if (phase == 4) {
            // 无 return 方法：await 后的 received 值作为返回 completion。
            clearDelegate();
            pending = unwindReturn(resolved);
        } else if (phase == 2) {
            pending = delegateReturnResult(resolved);
        } else {
            pending = delegateStepResult(resolved);
        }
        if (pending != nullptr) {
            if (pending->type()->kind() == neo::core::TypeKind::Exception) {
                Value* error = dispatchException(pending);
                if (error != nullptr) return error;
            } else {
                return pending;
            }
        }
        return finishResult(execute());
    }
    if (delegateIterator_ != nullptr && !skipDelegate) {
        Value* pending = delegateStep(sent);
        if (pending != nullptr) {
            // 被委托迭代器协议错误（如缺少 throw 方法）是普通异常，
            // 须进入 yield* 所在 try 帧展开，而不是直接逃逸到调用方。
            if (pending->type()->kind() == neo::core::TypeKind::Exception) {
                Value* error = dispatchException(pending);
                if (error != nullptr) return error;
            } else {
                return pending;
            }
        }
        return finishResult(execute());
    }
    if (sent != nullptr && detail::isInterruptValue(sent)) {
        auto* data = neo::core::asInterrupt(sent);
        if (data != nullptr) {
            Value* pending = nullptr;
            if (data->kind == neo::core::InterruptKind::Throw) {
                pending = dispatchException(data->value);
            } else if (data->kind == neo::core::InterruptKind::Return) {
                pending = unwindReturn(data->value);
            }
            if (pending != nullptr) return pending;
        }
    } else {
        push(sent != nullptr ? sent : ctx_->createUndefined());
    }
    return finishResult(execute());
}

Value* VM::finishResult(Value* result) {
    if (result != nullptr && result->immediate() && immediate_ != nullptr) {
        return immediate_->materialize(result);
    }
    return result;
}

Value* VM::run(uint32_t entryPc) {
    // 当前脚本/模块 id：eval 的动态 import 需以调用方脚本为 referrer。
    // 嵌套 VM（eval）退出时恢复外层 id。
    const std::string savedScriptId(ctx_->currentScriptId());
    struct ScriptIdGuard {
        neo::core::IContext* ctx;
        const std::string& saved;
        ~ScriptIdGuard() { ctx->setCurrentScriptId(saved); }
    } scriptIdGuard{ctx_, savedScriptId};
    ctx_->setCurrentScriptId(code_->moduleId);

    // 脚本默认 sloppy：为本次执行建立临时作用域，只有源码含 "use strict"
    // 时才标注 strict。作用域只承载执行模式，声明仍落 GlobalScope/global object。
    Scope* scriptScope = nullptr;
    // entryPc == 0 表示脚本顶层入口（同一 Code 内的函数体入口 pc 非 0，
    // 不能误判为脚本全局代码）。
    if (code_->isScriptProgram && entryPc == 0) {
        // 脚本（含 $262.evalScript 嵌套执行）都建立带 "global-script" 标记的
        // 执行作用域：声明仍落 GlobalScope/global object，标记供
        // GlobalDeclarationInstantiation 预检判定变量环境。
        scriptScope = ctx_->pushNewScope(ctx_->current());
        if (scriptScope == nullptr) return ctx_->oomValue();
        // 标记脚本全局代码：GlobalDeclarationInstantiation 预检据此判定
        // 变量环境是全局对象记录（严格 eval 的自有作用域不带此标记）。
        scriptScope->setFlag("global-script");
        if (code_->strict) scriptScope->setFlag("strict");
    }
    pc_ = entryPc;
    instructionPc_ = entryPc;
    Value* result = finishResult(execute());
    // 异常路径可能遗留未弹出的块级作用域：先回到脚本作用域再弹出。
    if (scriptScope != nullptr) {
        while (ctx_->current() != nullptr && ctx_->current() != scriptScope) {
            popScopeTracked();
        }
        if (ctx_->current() == scriptScope) popScopeTracked();
    }
    return result;
}

Value* VM::execute() {
#if defined(NEO_PERF_PROBE)
    const bool perfRoot = g_vmRunDepth == 0;
    ++g_vmRunDepth;
    struct VmRunDepthGuard {
        ~VmRunDepthGuard() { --g_vmRunDepth; }
    } depthGuard;
    std::optional<::neo::infra::PerfScope> perfScope;
    if (perfRoot) perfScope.emplace(&neo_perf_slot_vm_run);
    // 指令计数在热循环里用局部变量累加，退出时一次性提交，
    // 避免每条指令一次原子加把测量本身放大成主要开销。
    uint64_t localInstructions = 0;
    struct InstructionCountGuard {
        uint64_t& count;
        ~InstructionCountGuard() {
            if (count != 0) {
                ::neo::infra::perfCount(&neo_perf_slot_vm_instructions, count);
            }
        }
    } instructionCountGuard{localInstructions};
    std::array<uint64_t, kOpCodeCount> opcodeCounts{};
    struct OpcodeCountGuard {
        std::array<uint64_t, kOpCodeCount>& counts;
        ~OpcodeCountGuard() {
            auto& probe = opcodeProbe();
            for (std::size_t i = 0; i < kOpCodeCount; ++i) {
                if (counts[i] != 0) {
                    ::neo::infra::perfCount(&probe.slots[i], counts[i]);
                }
            }
        }
    } opcodeCountGuard{opcodeCounts};
#endif
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (pc_ > bytes.size()) {
        return badBytecode("run: entry pc out of range");
    }
#ifndef NDEBUG
    auditStack("execute");
#endif

    const Handler* table = handlers();
    // 停止标记按批检查：isStopRequested 是虚函数 + acquire 原子读，
    // 每条指令检查一次会显著抬高分派成本；1024 条指令的延迟对
    // worker terminate/调试器复用可接受。
    uint32_t stopCheckCountdown = 1024;
    while (pc_ < bytes.size()) {
        // 上一条指令借用的操作数到此已用完（结果要么在栈上，要么已挂到 data/绑定）。
        releaseBorrowed();
        // 终止是不可捕获的控制信号，不进入 try 展开。
        if (--stopCheckCountdown == 0) {
            stopCheckCountdown = 1024;
            if (ctx_->isStopRequested()) {
                return ctx_->createInterrupt(
                    neo::core::InterruptKind::Terminate, pc_, nullptr);
            }
        }
        if (bytes.size() - pc_ < 2) {
            return badBytecode("truncated opcode");
        }
        uint16_t op = readU16(bytes.data() + pc_);
#if defined(NEO_PERF_PROBE)
        ++localInstructions;
        if (op < kOpCodeCount) ++opcodeCounts[op];
#endif
        if (op >= kOpCodeCount) {
            return badBytecode("unknown opcode");
        }

        instructionPc_ = pc_;
        pc_ += 2;  // 取指：跳过 opcode，处理函数继续推进操作数
        Value* signal = (this->*table[op])();
        if (signal != nullptr) {
            // VM 内部信号：由主循环消费，不逃逸到调用方。
            if (detail::isInterruptValue(signal)) {
                auto* data = neo::core::asInterrupt(signal);
                if (data != nullptr) {
                    Value* error = nullptr;
                    switch (data->kind) {
                        case neo::core::InterruptKind::Break:
                        case neo::core::InterruptKind::Continue:
                            error = handleLabelInterrupt(signal);
                            break;
                        case neo::core::InterruptKind::TryBodyEnd:
                            error = handleTryBodyEnd();
                            break;
                        case neo::core::InterruptKind::CatchEnd:
                            error = handleCatchEnd();
                            break;
                        case neo::core::InterruptKind::FinallyEnd:
                            error = handleFinallyEnd();
                            break;
                        default:
                            return signal;  // Yield/Await 交给调用方
                    }
                    if (error != nullptr) return error;
                    continue;
                }
            }
            // Exception 进入 try 展开；Fatal 与正常返回值直接返回。
            if (signal->type()->kind() == neo::core::TypeKind::Exception) {
                Value* error = dispatchException(signal);
                if (error != nullptr) return error;
                continue;
            }
            return signal;
        }
    }
    // 指令流自然结束：等价于 hlt。
    return ctx_->createUndefined();
}

// —— 字面量 ——

Value* VM::opPushUndefined() {
    // 表达式临时值：只由操作数栈（GC 根）保活，不登记 current scope。
    push(ctx_->createEphemeralUndefined());
    return nullptr;
}

Value* VM::opPushUninitialized() {
    push(ctx_->createUninitialized());
    return nullptr;
}

Value* VM::opPushNull() {
    push(ctx_->createEphemeralNull());
    return nullptr;
}

Value* VM::opPushTrue() {
    push(ctx_->createEphemeralBoolean(true));
    return nullptr;
}

Value* VM::opPushFalse() {
    push(ctx_->createEphemeralBoolean(false));
    return nullptr;
}

Value* VM::opPushNumber() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("push_number: truncated operand");
    }
    uint32_t index = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (index >= code_->numbers.size()) {
        return badBytecode("push_number: constant index out of range");
    }
    push(immediate_->createImmediateNumber(code_->numbers[index]));
    return nullptr;
}

Value* VM::opPushString() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("push_string: truncated operand");
    }
    uint32_t index = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* value = stringOperand(index);
    if (value == nullptr) {
        return badBytecode("push_string: constant index out of range");
    }
    // 字面量共享不可变 StringData（内容索引），每次新建 Value。
    push(ctx_->createLiteralString(*value));
    return nullptr;
}

Value* VM::opPushKey() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("push_key: truncated operand");
    }
    uint32_t index = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* value = stringOperand(index);
    if (value == nullptr) {
        return badBytecode("push_key: constant index out of range");
    }
    // 属性键只作键读取，复用内容索引中的共享只读 Value。
    push(ctx_->createKeyString(*value));
    return nullptr;
}

Value* VM::opPushBigInt() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("push_bigint: truncated operand");
    }
    uint32_t index = readU32(bytes.data() + pc_);
    pc_ += 4;
    uint32_t radix = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* digits = stringOperand(index);
    if (digits == nullptr) {
        return badBytecode("push_bigint: constant index out of range");
    }
    neo::bigint::BigInt value;
    if (!neo::bigint::BigInt::parse(*digits, static_cast<int>(radix), value)) {
        return badBytecode("push_bigint: invalid literal");
    }
    push(immediate_->createImmediateBigInt(value));
    return nullptr;
}

Value* VM::opPushRegExp() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 12) {
        return badBytecode("push_regexp: truncated operand");
    }
    const uint32_t patternIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const uint32_t flagsIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const uint32_t programIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* pattern = stringOperand(patternIndex);
    const std::string* flags = stringOperand(flagsIndex);
    if (pattern == nullptr || flags == nullptr) {
        return badBytecode("push_regexp: constant index out of range");
    }
    Value* regexp = nullptr;
    if (programIndex == Code::kNoRegexProgram) {
        regexp = ctx_->createRegExp(*pattern, *flags);
    } else {
        if (programIndex >= code_->regexPrograms.size()) {
            return badBytecode("push_regexp: program index out of range");
        }
        regexp = ctx_->createRegExp(*pattern, *flags,
                                    code_->regexPrograms[programIndex]);
    }
    if (detail::isErrorValue(regexp)) return regexp;
    push(regexp);
    return nullptr;
}

// —— 栈操作 ——

Value* VM::opPop() {
    if (stack_.empty()) return badBytecode("pop: operand stack underflow");
    pop();
    return nullptr;
}

Value* VM::opDup() {
    if (stack_.empty()) return badBytecode("dup: operand stack underflow");
    push(top());
    return nullptr;
}

Value* VM::opClone() {
    if (stack_.empty()) return badBytecode("clone: operand stack underflow");
    Value* copy = immediate_->cloneValueImmediate(top());
    if (copy == ctx_->oomValue()) return copy;
    push(copy);
    return nullptr;
}

Value* VM::opSwap() {
    if (stack_.size() < 2) return badBytecode("swap: operand stack underflow");
    std::swap(stack_[stack_.size() - 1], stack_[stack_.size() - 2]);
    return nullptr;
}

Value* VM::opDup2() {
    if (stack_.size() < 2) return badBytecode("dup2: operand stack underflow");
    Value* a = stack_[stack_.size() - 2];
    Value* b = stack_[stack_.size() - 1];
    push(a);
    push(b);
    return nullptr;
}

Value* VM::opDeleteProp() {
    if (stack_.size() < 2) {
        return badBytecode("delete_prop: operand stack underflow");
    }
    Value* key = pop();
    Value* object = pop();
    // delete 的基值先 ToObject：null/undefined 抛 TypeError（§13.5.1.2）。
    const neo::core::TypeKind baseKind = object->type()->kind();
    if (baseKind == neo::core::TypeKind::Null ||
        baseKind == neo::core::TypeKind::Undefined) {
        return fail(detail::typeError(ctx_, "Cannot convert to object"));
    }
    Value* result = ctx_->deleteProperty(object, key);
    if (detail::isErrorValue(result)) return fail(result);
    // 严格模式：删除失败（不可配置属性）抛 TypeError（§13.5.1.2）。
    if (!ctx_->toBoolean(result) && ctx_->hasFlag("strict")) {
        return fail(detail::typeError(ctx_, "Cannot delete property"));
    }
    push(result);
    return nullptr;
}

Value* VM::opDeleteIdentifier() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("delete_identifier: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("delete_identifier: name index out of range");
    }
    Value* result = ctx_->deleteIdentifier(*name);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opSetPropKeep() {
    if (stack_.size() < 4) {
        return badBytecode("set_prop_keep: operand stack underflow");
    }
    Value* keep = pop();
    Value* value = pop();
    Value* key = pop();
    Value* object = pop();
    Value* result = ctx_->setProperty(object, key, value);
    if (detail::isErrorValue(result)) return fail(result);
    push(keep);
    return nullptr;
}

Value* VM::opSetSuperPropKeep() {
    if (stack_.size() < 3) {
        return badBytecode("set_super_prop_keep: operand stack underflow");
    }
    Value* keep = pop();
    Value* value = pop();
    Value* key = pop();
    Value* homeObject = ctx_->functionHomeObject(ctx_->currentFunction());
    Value* receiver = ctx_->getThis();
    if (detail::isErrorValue(receiver)) return fail(receiver);
    Value* result =
        ctx_->setSuperProperty(homeObject, key, value, receiver);
    if (detail::isErrorValue(result)) return fail(result);
    push(keep);
    return nullptr;
}

// —— 绑定 ——

Value* VM::opDefine() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("define: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    uint32_t flags = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("define: name index out of range");
    if (stack_.empty()) return badBytecode("define: operand stack underflow");

    Value* result = ctx_->define(*name, pop(),
                                 (flags & kDefineMutable) != 0,
                                 (flags & kDefineInitialized) != 0,
                                 (flags & kDefineVar) != 0);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opInitialize() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("initialize: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("initialize: name index out of range");
    if (stack_.empty()) return badBytecode("initialize: operand stack underflow");

    Value* result = ctx_->initialize(*name, pop());
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opLoad() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("load: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("load: name index out of range");

    Value* result = ctx_->load(*name);
    if (detail::isErrorValue(result)) return fail(result);
    // 绑定槽位是活引用（赋值原地 replaceMeta），表达式读取须取快照，
    // 否则值被存入对象/数组后会被后续赋值改写。
    Value* snapshot = immediate_->cloneValueImmediate(result);
    if (snapshot == ctx_->oomValue()) return fail(snapshot);
    push(snapshot);
    return nullptr;
}

Value* VM::opLoadSoft() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("load_soft: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("load_soft: name index out of range");
    }

    Value* result = ctx_->loadSoft(*name);
    if (detail::isErrorValue(result)) return fail(result);
    Value* snapshot = immediate_->cloneValueImmediate(result);
    if (snapshot == ctx_->oomValue()) return fail(snapshot);
    push(snapshot);
    return nullptr;
}

Value* VM::opLoadGlobal() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("load_global: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("load_global: name index out of range");
    }

    Value* result = ctx_->loadGlobal(*name);
    if (detail::isErrorValue(result)) return fail(result);
    Value* snapshot = immediate_->cloneValueImmediate(result);
    if (snapshot == ctx_->oomValue()) return fail(snapshot);
    push(snapshot);
    return nullptr;
}

Value* VM::opDefineIfMissing() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("define_if_missing: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("define_if_missing: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("define_if_missing: operand stack underflow");
    }
    Value* value = pop();
    Scope* scope = ctx_->current();
    if (scope == nullptr) return badBytecode("define_if_missing: no scope");
    if (scope->bindingKind(*name) != Scope::BindingKind::None) return nullptr;
    // 绑定槽必须拥有独立的 Value：栈上的值可能是共享单例或借用值，
    // 直接 adopt 会让后续赋值原地改写它。走 define 克隆 data 建新槽。
    Value* result = ctx_->define(*name, value, true, true, false);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

namespace {
// 完成值寄存器当前是否为 EMPTY（用 Uninitialized 哨兵表示）。
bool isCompletionEmpty(Value* value) {
    return value != nullptr &&
           value->type()->kind() == TypeKind::Uninitialized;
}
}  // namespace

Value* VM::opEnableCompletion() {
    completionMode_ = true;
    return nullptr;
}

Value* VM::opMergeCompletion() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("merge_completion: truncated operands");
    }
    uint32_t completionIndex = readU32(bytes.data() + pc_);
    uint32_t slotIndex = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;

    const std::string* completionName = stringOperand(completionIndex);
    const std::string* slotName = stringOperand(slotIndex);
    if (completionName == nullptr || slotName == nullptr) {
        return badBytecode("merge_completion: name index out of range");
    }
    Value* current = ctx_->load(*completionName);
    if (detail::isErrorValue(current)) return fail(current);
    if (!isCompletionEmpty(current)) return nullptr;
    Value* outer = ctx_->load(*slotName);
    if (detail::isErrorValue(outer)) return fail(outer);
    Value* result = ctx_->store(*completionName, outer);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opCompletionToUndefined() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("completion_to_undefined: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("completion_to_undefined: name index out of range");
    }
    Value* current = ctx_->load(*name);
    if (detail::isErrorValue(current)) return fail(current);
    if (!isCompletionEmpty(current)) return nullptr;
    Value* result = ctx_->store(*name, ctx_->createUndefined());
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opUpdateLoopValue() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("update_loop_value: truncated operands");
    }
    uint32_t completionIndex = readU32(bytes.data() + pc_);
    uint32_t slotIndex = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;

    const std::string* completionName = stringOperand(completionIndex);
    const std::string* slotName = stringOperand(slotIndex);
    if (completionName == nullptr || slotName == nullptr) {
        return badBytecode("update_loop_value: name index out of range");
    }
    Value* current = ctx_->load(*completionName);
    if (detail::isErrorValue(current)) return fail(current);
    if (isCompletionEmpty(current)) return nullptr;
    Value* result = ctx_->store(*slotName, current);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opLoopEnd() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("loop_end: truncated operands");
    }
    uint32_t completionIndex = readU32(bytes.data() + pc_);
    uint32_t slotIndex = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;

    const std::string* completionName = stringOperand(completionIndex);
    const std::string* slotName = stringOperand(slotIndex);
    if (completionName == nullptr || slotName == nullptr) {
        return badBytecode("loop_end: name index out of range");
    }
    Value* value = nullptr;
    if (completionMode_ && hasPendingBreak_ && !pendingBreakEmpty_) {
        value = pendingBreakValue_;
    } else {
        value = ctx_->load(*slotName);
        if (detail::isErrorValue(value)) return fail(value);
    }
    hasPendingBreak_ = false;
    Value* result = ctx_->store(*completionName, value);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opLabelledEnd() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("labelled_end: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("labelled_end: name index out of range");
    }
    if (!completionMode_ || !hasPendingBreak_) return nullptr;
    Value* value = pendingBreakEmpty_ ? ctx_->createUninitialized()
                                      : pendingBreakValue_;
    hasPendingBreak_ = false;
    Value* result = ctx_->store(*name, value);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opLoadCompletionResult() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("load_completion_result: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("load_completion_result: name index out of range");
    }
    Value* current = ctx_->load(*name);
    if (detail::isErrorValue(current)) return fail(current);
    push(isCompletionEmpty(current) ? ctx_->createUndefined() : current);
    return nullptr;
}

// finally 内执行：当前 try 帧的 abrupt 完成（break/continue）若携带 EMPTY，
// 用槽位值替换，实现 CaseBlockEvaluation 的 UpdateEmpty(R, V)。
Value* VM::opUpdatePendingCompletion() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("update_pending_completion: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode(
            "update_pending_completion: name index out of range");
    }
    if (tryStack_.empty()) return nullptr;
    Value* res = tryStack_.back().res;
    if (res == nullptr || !detail::isInterruptValue(res)) return nullptr;
    auto* data = neo::core::asInterrupt(res);
    if (data == nullptr ||
        (data->kind != neo::core::InterruptKind::Break &&
         data->kind != neo::core::InterruptKind::Continue)) {
        return nullptr;
    }
    if (data->value == nullptr ||
        data->value->type()->kind() != neo::core::TypeKind::Uninitialized) {
        return nullptr;
    }
    Value* value = ctx_->load(*name);
    if (detail::isErrorValue(value)) return fail(value);
    data->value = value;
    return nullptr;
}

Value* VM::opSetFunctionLength() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("set_function_length: truncated operand");
    }
    uint32_t length = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.empty()) {
        return badBytecode("set_function_length: operand stack underflow");
    }
    Value* fn = top();
    Value* value = ctx_->createNumber(static_cast<double>(length));
    if (detail::isErrorValue(value)) return fail(value);
    Value* result = ctx_->defineProperty(fn, "length", value, false, false, true);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

// 非严格普通函数：Annex B.3.5 风格的自有 caller/arguments。
// 本引擎不实现 legacy caller 扩展，故值为 undefined（而非 null）：调用方
// 据此可判定扩展不受支持（test262 明确接受该形式），同时保持非可写、
// 非可配置数据属性的值稳定，满足 [[GetOwnProperty]] 不变量。
// 严格函数/方法/生成器/箭头不调用本指令，读写走 Function.prototype 受限访问器。
Value* VM::opSetFunctionSloppy() {
    if (stack_.empty()) {
        return badBytecode("set_function_sloppy: operand stack underflow");
    }
    Value* fn = top();
    Value* undefinedValue = ctx_->createUndefined();
    if (detail::isErrorValue(undefinedValue)) return fail(undefinedValue);
    for (const char* name : {"caller", "arguments"}) {
        Value* result = ctx_->defineProperty(fn, name, undefinedValue, false,
                                             false, false);
        if (detail::isErrorValue(result)) return fail(result);
    }
    return nullptr;
}

Value* VM::opStore() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("store: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("store: name index out of range");
    if (stack_.empty()) return badBytecode("store: operand stack underflow");

    Value* result = ctx_->store(*name, pop());
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opStoreGlobal() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("store_global: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("store_global: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("store_global: operand stack underflow");
    }

    Value* value = pop();
    Value* result = ctx_->storeGlobal(*name, value);
    if (detail::isErrorValue(result)) return fail(result);
    // 赋值表达式结果即 RHS（与 store_ref 一致）。
    push(value);
    return nullptr;
}

Value* VM::opStoreVar() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("store_var: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("store_var: name index out of range");
    if (stack_.empty()) return badBytecode("store_var: operand stack underflow");

    Value* result = ctx_->storeVar(*name, pop());
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opStoreGlobalVar() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("store_global_var: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("store_global_var: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("store_global_var: operand stack underflow");
    }

    Value* result = ctx_->storeGlobalVar(*name, pop());
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

// 标识符 ++/-- 融合（§13.4.4/§13.4.5）。与 load/toNumeric/clone/inc/store
// 序列逐步骤等价：读取快照 → ToNumeric → ±1 → 写回 → 压结果（后缀取
// ToNumeric(old)，前缀取新值）。
Value* VM::opUpdateLocal() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("update_local: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    uint32_t flags = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("update_local: name index out of range");
    }
    return updateIdentifier(*name, (flags & 1u) != 0, (flags & 2u) != 0, false);
}

Value* VM::opUpdateGlobal() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("update_global: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    uint32_t flags = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("update_global: name index out of range");
    }
    return updateIdentifier(*name, (flags & 1u) != 0, (flags & 2u) != 0, true);
}

Scope* VM::slotScope(uint32_t scopeKind) const {
    if (scopeKind == 1) return slotScopes_[0];
    if (scopeKind == 2) return slotScopes_[1];
    return nullptr;
}

Value* VM::opReserveSlots() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("reserve_slots: truncated operands");
    }
    uint32_t scopeKind = readU32(bytes.data() + pc_);
    uint32_t count = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;
    if (scopeKind != 1 && scopeKind != 2) {
        return badBytecode("reserve_slots: invalid scope kind");
    }
    Scope* scope = scopeKind == 1 ? entryScope_ : slotScopes_[1];
    if (scope == nullptr) return badBytecode("reserve_slots: no scope");
    slotScopes_[scopeKind - 1] = scope;
    slotBases_[scopeKind - 1] = static_cast<uint32_t>(scope->slotCount());
    // 预留区间直接占位，后续按名字 define/bind 追加到区间之后。
    scope->advanceSlotCount(count);
    return nullptr;
}

Value* VM::opDefineSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 16) {
        return badBytecode("define_slot: truncated operands");
    }
    uint32_t scopeKind = readU32(bytes.data() + pc_);
    uint32_t slot = readU32(bytes.data() + pc_ + 4);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 8);
    uint32_t flags = readU32(bytes.data() + pc_ + 12);
    pc_ += 16;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("define_slot: name index out of range");
    Scope* scope = slotScope(scopeKind);
    if (scope == nullptr) return badBytecode("define_slot: no scope");
    if (stack_.empty()) return badBytecode("define_slot: operand stack underflow");
    Value* result = ctx_->defineLocalSlot(
        scope, slotBases_[scopeKind - 1] + slot, *name, pop(),
        (flags & kDefineMutable) != 0, (flags & kDefineInitialized) != 0,
        (flags & kDefineVar) != 0);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opLoadSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 12) {
        return badBytecode("load_slot: truncated operands");
    }
    uint32_t scopeKind = readU32(bytes.data() + pc_);
    uint32_t slot = readU32(bytes.data() + pc_ + 4);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 8);
    pc_ += 12;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("load_slot: name index out of range");
    Value* result = nullptr;
    if (Scope* scope = slotScope(scopeKind)) {
        result = ctx_->loadLocalSlot(scope, slotBases_[scopeKind - 1] + slot,
                                     *name);
    }
    // 槽位缺失（静态布局与运行期不一致）时回退按名字查找，保证语义正确。
    if (result == nullptr) result = ctx_->load(*name);
    if (detail::isErrorValue(result)) return fail(result);
    Value* snapshot = immediate_->cloneValueImmediate(result);
    if (snapshot == ctx_->oomValue()) return fail(snapshot);
    push(snapshot);
    return nullptr;
}

Value* VM::opStoreSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 12) {
        return badBytecode("store_slot: truncated operands");
    }
    uint32_t scopeKind = readU32(bytes.data() + pc_);
    uint32_t slot = readU32(bytes.data() + pc_ + 4);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 8);
    pc_ += 12;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("store_slot: name index out of range");
    if (stack_.empty()) return badBytecode("store_slot: operand stack underflow");
    Value* value = pop();
    Value* result = nullptr;
    if (Scope* scope = slotScope(scopeKind)) {
        result = ctx_->storeLocalSlot(scope, slotBases_[scopeKind - 1] + slot,
                                      *name, value);
    }
    if (result == nullptr) result = ctx_->store(*name, value);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opUpdateSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 16) {
        return badBytecode("update_slot: truncated operands");
    }
    uint32_t scopeKind = readU32(bytes.data() + pc_);
    uint32_t slot = readU32(bytes.data() + pc_ + 4);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 8);
    uint32_t flags = readU32(bytes.data() + pc_ + 12);
    pc_ += 16;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("update_slot: name index out of range");
    return updateSlot(scopeKind, slot, *name, (flags & 1u) != 0,
                      (flags & 2u) != 0);
}

Value* VM::updateSlot(uint32_t scopeKind, uint32_t slot,
                      const std::string& name, bool increment, bool postfix) {
    Scope* scope = slotScope(scopeKind);
    const uint32_t absolute =
        static_cast<uint32_t>(slotBases_[scopeKind - 1]) + slot;
    Value* binding = nullptr;
    if (scope != nullptr) {
        binding = ctx_->loadLocalSlot(scope, absolute, name);
        if (binding != nullptr && detail::isErrorValue(binding)) return fail(binding);
    }
    const bool useSlot = binding != nullptr;
    if (!useSlot) {
        binding = ctx_->load(name);
        if (detail::isErrorValue(binding)) return fail(binding);
    }
    TempValueRef bindingPin(immediate_, binding);
    auto storeUpdated = [&](Value* updated) -> Value* {
        Value* stored = nullptr;
        if (useSlot) {
            stored = ctx_->storeLocalSlot(scope, absolute, name, updated);
        }
        if (stored == nullptr) stored = ctx_->store(name, updated);
        return stored;
    };
    if (binding->type()->kind() == TypeKind::Number) {
        const double n = detail::numberValue(binding);
        Value* updated =
            immediate_->createImmediateNumber(increment ? n + 1.0 : n - 1.0);
        if (detail::isErrorValue(updated)) return fail(updated);
        TempValueRef updatedPin(immediate_, updated);
        Value* stored = storeUpdated(updated);
        if (detail::isErrorValue(stored)) return fail(stored);
        push(postfix ? immediate_->createImmediateNumber(n) : updated);
        return nullptr;
    }
    Value* old = immediate_->cloneValueImmediate(binding);
    if (old == ctx_->oomValue()) return fail(old);
    TempValueRef oldPin(immediate_, old);
    Value* numeric = detail::toNumericValue(ctx_, old);
    if (detail::isErrorValue(numeric)) return fail(numeric);
    TempValueRef numericPin(immediate_, numeric);
    Value* one = numeric->type()->kind() == TypeKind::BigInt
                     ? immediate_->createImmediateBigInt(neo::bigint::BigInt(1))
                     : immediate_->createImmediateNumber(1.0);
    if (detail::isErrorValue(one)) return fail(one);
    TempValueRef onePin(immediate_, one);
    Value* updated = ctx_->binaryOp(
        increment ? BinaryOperator::Add : BinaryOperator::Sub, numeric, one);
    if (detail::isErrorValue(updated)) return fail(updated);
    if (detail::isInterruptValue(updated)) return updated;
    TempValueRef updatedPin(immediate_, updated);
    Value* stored = storeUpdated(updated);
    if (detail::isErrorValue(stored)) return fail(stored);
    push(postfix ? numeric : updated);
    return nullptr;
}

void VM::rebuildLexScopes() {
    lexScopes_.clear();
    for (Scope* s = ctx_->current(); s != nullptr; s = s->parent()) {
        // 逐迭代环境可能与循环作用域共享同一 id：由内向外遍历，最近者优先。
        if (s->lexicalId() != 0 &&
            lexScopes_.find(s->lexicalId()) == lexScopes_.end()) {
            lexScopes_[s->lexicalId()] = LexScope{s, s->lexicalBase()};
        }
        if (s == entryScope_) break;
    }
}

Value* VM::opPushLexScope() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("push_lex_scope: truncated operands");
    }
    uint32_t scopeId = readU32(bytes.data() + pc_);
    uint32_t count = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;
    Scope* scope = ctx_->pushNewScope(ctx_->current());
    if (scope == nullptr) return ctx_->oomValue();
    const uint32_t base = static_cast<uint32_t>(scope->slotCount());
    scope->markLexicalScope(scopeId, base);
    scope->advanceSlotCount(count);
    lexScopes_[scopeId] = LexScope{scope, base};
    return nullptr;
}

Value* VM::opDefineLexSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 16) {
        return badBytecode("define_lex_slot: truncated operands");
    }
    uint32_t scopeId = readU32(bytes.data() + pc_);
    uint32_t slot = readU32(bytes.data() + pc_ + 4);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 8);
    uint32_t flags = readU32(bytes.data() + pc_ + 12);
    pc_ += 16;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("define_lex_slot: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("define_lex_slot: operand stack underflow");
    }
    Value* value = pop();
    const auto it = lexScopes_.find(scopeId);
    Value* result = nullptr;
    if (it != lexScopes_.end()) {
        result = ctx_->defineLocalSlot(
            it->second.scope, it->second.base + slot, *name, value,
            (flags & kDefineMutable) != 0, (flags & kDefineInitialized) != 0,
            (flags & kDefineVar) != 0);
    }
    if (it == lexScopes_.end()) result = ctx_->define(*name, value);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opLoadLexSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 12) {
        return badBytecode("load_lex_slot: truncated operands");
    }
    uint32_t scopeId = readU32(bytes.data() + pc_);
    uint32_t slot = readU32(bytes.data() + pc_ + 4);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 8);
    pc_ += 12;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("load_lex_slot: name index out of range");
    }
    Value* result = nullptr;
    const auto it = lexScopes_.find(scopeId);
    if (it != lexScopes_.end()) {
        result = ctx_->loadLocalSlot(it->second.scope, it->second.base + slot,
                                     *name);
    }
    if (result == nullptr) result = ctx_->load(*name);
    if (detail::isErrorValue(result)) return fail(result);
    Value* snapshot = immediate_->cloneValueImmediate(result);
    if (snapshot == ctx_->oomValue()) return fail(snapshot);
    push(snapshot);
    return nullptr;
}

Value* VM::opStoreLexSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 12) {
        return badBytecode("store_lex_slot: truncated operands");
    }
    uint32_t scopeId = readU32(bytes.data() + pc_);
    uint32_t slot = readU32(bytes.data() + pc_ + 4);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 8);
    pc_ += 12;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("store_lex_slot: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("store_lex_slot: operand stack underflow");
    }
    Value* value = pop();
    Value* result = nullptr;
    const auto it = lexScopes_.find(scopeId);
    if (it != lexScopes_.end()) {
        result = ctx_->storeLocalSlot(it->second.scope, it->second.base + slot,
                                      *name, value);
    }
    if (result == nullptr) result = ctx_->store(*name, value);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opUpdateLexSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 16) {
        return badBytecode("update_lex_slot: truncated operands");
    }
    uint32_t scopeId = readU32(bytes.data() + pc_);
    uint32_t slot = readU32(bytes.data() + pc_ + 4);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 8);
    uint32_t flags = readU32(bytes.data() + pc_ + 12);
    pc_ += 16;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("update_lex_slot: name index out of range");
    }
    return updateLexSlot(scopeId, slot, *name, (flags & 1u) != 0,
                         (flags & 2u) != 0);
}

Value* VM::updateLexSlot(uint32_t scopeId, uint32_t slot,
                         const std::string& name, bool increment,
                         bool postfix) {
    const auto it = lexScopes_.find(scopeId);
    Scope* scope = it != lexScopes_.end() ? it->second.scope : nullptr;
    const uint32_t absolute =
        it != lexScopes_.end() ? it->second.base + slot : 0;
    Value* binding = nullptr;
    if (scope != nullptr) {
        binding = ctx_->loadLocalSlot(scope, absolute, name);
        if (binding != nullptr && detail::isErrorValue(binding)) return fail(binding);
    }
    const bool useSlot = binding != nullptr;
    if (!useSlot) {
        binding = ctx_->load(name);
        if (detail::isErrorValue(binding)) return fail(binding);
    }
    TempValueRef bindingPin(immediate_, binding);
    auto storeUpdated = [&](Value* updated) -> Value* {
        Value* stored = nullptr;
        if (useSlot) {
            stored = ctx_->storeLocalSlot(scope, absolute, name, updated);
        }
        if (stored == nullptr) stored = ctx_->store(name, updated);
        return stored;
    };
    if (binding->type()->kind() == TypeKind::Number) {
        const double n = detail::numberValue(binding);
        Value* updated =
            immediate_->createImmediateNumber(increment ? n + 1.0 : n - 1.0);
        if (detail::isErrorValue(updated)) return fail(updated);
        TempValueRef updatedPin(immediate_, updated);
        Value* stored = storeUpdated(updated);
        if (detail::isErrorValue(stored)) return fail(stored);
        push(postfix ? immediate_->createImmediateNumber(n) : updated);
        return nullptr;
    }
    Value* old = immediate_->cloneValueImmediate(binding);
    if (old == ctx_->oomValue()) return fail(old);
    TempValueRef oldPin(immediate_, old);
    Value* numeric = detail::toNumericValue(ctx_, old);
    if (detail::isErrorValue(numeric)) return fail(numeric);
    TempValueRef numericPin(immediate_, numeric);
    Value* one = numeric->type()->kind() == TypeKind::BigInt
                     ? immediate_->createImmediateBigInt(neo::bigint::BigInt(1))
                     : immediate_->createImmediateNumber(1.0);
    if (detail::isErrorValue(one)) return fail(one);
    TempValueRef onePin(immediate_, one);
    Value* updated = ctx_->binaryOp(
        increment ? BinaryOperator::Add : BinaryOperator::Sub, numeric, one);
    if (detail::isErrorValue(updated)) return fail(updated);
    if (detail::isInterruptValue(updated)) return updated;
    TempValueRef updatedPin(immediate_, updated);
    Value* stored = storeUpdated(updated);
    if (detail::isErrorValue(stored)) return fail(stored);
    push(postfix ? numeric : updated);
    return nullptr;
}

Value* VM::updateIdentifier(const std::string& name, bool increment,
                            bool postfix, bool global) {
    // 绑定槽是活引用：先取快照，避免写回时原地改写正在读取的值。
    Value* binding = global ? ctx_->loadGlobal(name) : ctx_->load(name);
    if (detail::isErrorValue(binding)) return fail(binding);
    TempValueRef bindingPin(immediate_, binding);
    // 数字快路径（ADR-068 L3-2）：跳过 clone/toNumeric/通用二元运算。
    if (binding->type()->kind() == TypeKind::Number) {
        const double n = detail::numberValue(binding);
        Value* updated =
            immediate_->createImmediateNumber(increment ? n + 1.0 : n - 1.0);
        if (detail::isErrorValue(updated)) return fail(updated);
        TempValueRef updatedPin(immediate_, updated);
        Value* stored =
            global ? ctx_->storeGlobal(name, updated) : ctx_->store(name, updated);
        if (detail::isErrorValue(stored)) return fail(stored);
        push(postfix ? immediate_->createImmediateNumber(n) : updated);
        return nullptr;
    }
    Value* old = immediate_->cloneValueImmediate(binding);
    if (old == ctx_->oomValue()) return fail(old);
    TempValueRef oldPin(immediate_, old);

    Value* numeric = detail::toNumericValue(ctx_, old);
    if (detail::isErrorValue(numeric)) return fail(numeric);
    TempValueRef numericPin(immediate_, numeric);

    Value* one = numeric->type()->kind() == TypeKind::BigInt
                    ? immediate_->createImmediateBigInt(neo::bigint::BigInt(1))
                    : immediate_->createImmediateNumber(1.0);
    if (detail::isErrorValue(one)) return fail(one);
    TempValueRef onePin(immediate_, one);

    Value* updated = ctx_->binaryOp(
        increment ? BinaryOperator::Add : BinaryOperator::Sub, numeric, one);
    if (detail::isErrorValue(updated)) return fail(updated);
    if (detail::isInterruptValue(updated)) return updated;
    TempValueRef updatedPin(immediate_, updated);

    Value* stored =
        global ? ctx_->storeGlobal(name, updated) : ctx_->store(name, updated);
    if (detail::isErrorValue(stored)) return fail(stored);
    push(postfix ? numeric : updated);
    return nullptr;
}

Value* VM::opResolveWithRef() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("resolve_with_ref: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("resolve_with_ref: name index out of range");
    }
    // 引用表示为 [base, isWith, hasSlot]：
    //   isWith  → base 是 with 对象（对象环境记录）；
    //   否则 hasSlot → base 是声明式绑定槽位；
    //   都不是 → 运行时按名字重新解析（全局对象/未声明）。
    Value* object = ctx_->resolveWithObject(*name);
    if (object != nullptr && detail::isErrorValue(object)) return fail(object);
    const bool isWith = object != nullptr;
    Value* slot = nullptr;
    if (!isWith) {
        slot = ctx_->resolveBindingSlot(*name);
        if (slot != nullptr && detail::isErrorValue(slot)) return fail(slot);
    }
    const bool hasSlot = slot != nullptr;
    push(isWith ? object
                : (hasSlot ? slot : ctx_->createUndefined()));
    push(ctx_->createBoolean(isWith));
    push(ctx_->createBoolean(hasSlot));
    return nullptr;
}

Value* VM::storeRefValue(Value* base, bool isWith, bool hasSlot,
                         const std::string& name, Value* value) {
    Value* result = nullptr;
    if (isWith) {
        // 对象环境记录 SetMutableBinding（§9.1.1.4.5）步骤 2：写入前先
        // HasProperty。属性在解析后消失时，严格模式抛 ReferenceError，
        // 宽松模式静默忽略（不得在对象上重新创建属性）。
        Value* key = ctx_->createKeyString(name);
        if (key == ctx_->oomValue()) return fail(key);
        Value* has = ctx_->hasProperty(base, key);
        if (detail::isErrorValue(has)) return fail(has);
        if (!detail::toBoolean(has) && ctx_->hasFlag("strict")) {
            return fail(detail::referenceError(
                ctx_, "Assignment to undeclared identifier '" + name + "'"));
        }
        // 宽松模式即使属性已消失仍执行 Set（§9.1.1.4.5 步骤 4）。
        result = ctx_->setProperty(base, key, value);
    } else if (hasSlot) {
        // 声明式绑定：写回 RHS 求值前捕获的槽位，避免 eval 注入更内层
        // 同名 var 后写错目标。
        result = ctx_->storeToSlot(base, name, value);
        if (result == nullptr) result = ctx_->store(name, value);
    } else {
        // 解析阶段已确认既非 with 绑定也非声明式绑定：只剩全局对象记录或
        // 未声明。直接写全局对象，避免再次沿作用域链解析而重复触发 with
        // 代理的 HasBinding（InitializeReferencedBinding 复用已捕获引用）。
        Value* key = ctx_->createKeyString(name);
        if (key == ctx_->oomValue()) return fail(key);
        Value* has = ctx_->hasProperty(ctx_->globalObject(), key);
        if (detail::isErrorValue(has)) return fail(has);
        if (!detail::toBoolean(has) && ctx_->hasFlag("strict")) {
            return fail(detail::referenceError(
                ctx_, "Assignment to undeclared identifier '" + name + "'"));
        }
        result = ctx_->setProperty(ctx_->globalObject(), key, value);
    }
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opStoreWithRef() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("store_with_ref: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("store_with_ref: name index out of range");
    }
    if (stack_.size() < 4) {
        return badBytecode("store_with_ref: operand stack underflow");
    }
    Value* value = pop();
    Value* hasSlot = pop();
    Value* isWith = pop();
    Value* base = pop();
    Value* result = storeRefValue(base, detail::toBoolean(isWith),
                                  detail::toBoolean(hasSlot), *name, value);
    if (result != nullptr) return result;
    push(value);
    return nullptr;
}

Value* VM::opLoadWithRef() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("load_with_ref: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("load_with_ref: name index out of range");
    }
    if (stack_.size() < 3) {
        return badBytecode("load_with_ref: operand stack underflow");
    }
    Value* hasSlot = pop();
    Value* isWith = pop();
    Value* base = pop();
    const bool withRef = detail::toBoolean(isWith);
    const bool slotRef = detail::toBoolean(hasSlot);
    Value* result = nullptr;
    if (withRef) {
        Value* key = ctx_->createKeyString(*name);
        if (key == ctx_->oomValue()) return fail(key);
        // GetBindingValue（§9.1.1.2.6）：引用解析与取值之间属性可能已被
        // 删除（例如 @@unscopables getter）。严格模式抛 ReferenceError，
        // 非严格模式返回 undefined。
        Value* has = ctx_->hasProperty(base, key);
        if (detail::isErrorValue(has)) return fail(has);
        if (!detail::toBoolean(has)) {
            if (ctx_->hasFlag("strict")) {
                return fail(detail::referenceError(
                    ctx_, "'" + *name + "' is not defined"));
            }
            result = ctx_->createUndefined();
        } else {
            result = ctx_->getProperty(base, key);
        }
    } else if (slotRef) {
        result = ctx_->loadFromSlot(base, *name);
        if (result == nullptr) result = ctx_->load(*name);
    } else {
        result = ctx_->load(*name);
    }
    if (detail::isErrorValue(result)) return fail(result);
    push(base);
    push(isWith);
    push(hasSlot);
    push(result);
    return nullptr;
}

Value* VM::opLoadWithRefMethod() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("load_with_ref_method: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("load_with_ref_method: name index out of range");
    }
    if (stack_.size() < 3) {
        return badBytecode("load_with_ref_method: operand stack underflow");
    }
    Value* hasSlot = pop();
    Value* isWith = pop();
    Value* base = pop();
    const bool withRef = detail::toBoolean(isWith);
    const bool slotRef = detail::toBoolean(hasSlot);
    Value* fn = nullptr;
    // WithBaseObject（§9.1.1.2.1）：命中 with 对象时 this 为该对象。
    Value* thisArg = ctx_->createUndefined();
    if (withRef) {
        Value* key = ctx_->createKeyString(*name);
        if (key == ctx_->oomValue()) return fail(key);
        Value* has = ctx_->hasProperty(base, key);
        if (detail::isErrorValue(has)) return fail(has);
        if (!detail::toBoolean(has)) {
            if (ctx_->hasFlag("strict")) {
                return fail(detail::referenceError(
                    ctx_, "'" + *name + "' is not defined"));
            }
            fn = ctx_->createUndefined();
        } else {
            fn = ctx_->getProperty(base, key);
        }
        thisArg = base;
    } else if (slotRef) {
        fn = ctx_->loadFromSlot(base, *name);
        if (fn == nullptr) fn = ctx_->load(*name);
    } else {
        // 解析阶段已确认既非 with 绑定也非声明式绑定：只剩全局对象记录
        // 或未声明。直接查 global，避免再次触发 with 代理的 HasBinding。
        fn = ctx_->global()->lookup(*name);
        if (fn == nullptr) {
            return fail(detail::referenceError(
                ctx_, "'" + *name + "' is not defined"));
        }
    }
    if (detail::isErrorValue(fn)) return fail(fn);
    push(thisArg);
    push(fn);
    return nullptr;
}

Value* VM::opStoreWithRefKeep() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("store_with_ref_keep: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("store_with_ref_keep: name index out of range");
    }
    if (stack_.size() < 5) {
        return badBytecode("store_with_ref_keep: operand stack underflow");
    }
    Value* value = pop();
    Value* old = pop();
    Value* hasSlot = pop();
    Value* isWith = pop();
    Value* base = pop();
    Value* result = storeRefValue(base, detail::toBoolean(isWith),
                                  detail::toBoolean(hasSlot), *name, value);
    if (result != nullptr) return result;
    push(old);
    return nullptr;
}

// —— 属性 ——

Value* VM::opGetProp() {
    if (stack_.size() < 2) {
        return badBytecode("get_prop: operand stack underflow");
    }
    Value* key = pop();
    Value* object = pop();
    Value* result = ctx_->getProperty(object, key);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opSetProp() {
    if (stack_.size() < 3) {
        return badBytecode("set_prop: operand stack underflow");
    }
    Value* value = pop();
    Value* key = pop();
    Value* object = pop();
    Value* result = ctx_->setProperty(object, key, value);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opNewObject() {
    // 对象字面量是临时值：不登记作用域，创建后立即压栈（压栈即 pin）。
    Value* object = ctx_->createEphemeralObject();
    if (object == ctx_->oomValue()) return object;
    push(object);
    return nullptr;
}

Value* VM::opNewArray() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("new_array: truncated operand");
    }
    uint32_t length = readU32(bytes.data() + pc_);
    pc_ += 4;

    Value* array = ctx_->createEphemeralArray();
    if (array == ctx_->oomValue()) return array;
    // 临时数组尚未压栈，defineProperty 可能触发 GC，先钉住。
    neo::core::PinGuard pinArray(array);
    if (length != 0) {
        Value* result = ctx_->defineProperty(
            array, "length", ctx_->createNumber(static_cast<double>(length)),
            true, false, false);
        if (detail::isErrorValue(result)) return fail(result);
    }
    push(array);
    return nullptr;
}

Value* VM::opDefineProp() {
    if (stack_.size() < 3) {
        return badBytecode("define_prop: operand stack underflow");
    }
    Value* value = pop();
    Value* key = pop();
    Value* object = pop();
    Value* result = ctx_->defineProperty(object, key, value);
    if (detail::isErrorValue(result)) return fail(result);
    push(object);
    return nullptr;
}

Value* VM::opDefineAccessor() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("define_accessor: truncated operand");
    }
    uint32_t flags = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < 4) {
        return badBytecode("define_accessor: operand stack underflow");
    }
    Value* setter = pop();
    Value* getter = pop();
    Value* key = pop();
    Value* object = pop();
    Value* result = ctx_->defineAccessorPartial(
        object, key, getter, (flags & 1u) != 0, setter, (flags & 2u) != 0,
        true, true);
    if (detail::isErrorValue(result)) return fail(result);
    push(object);
    return nullptr;
}

Value* VM::opSetHomeObject() {
    if (stack_.size() < 3) {
        return badBytecode("set_home_object: operand stack underflow");
    }
    Value* fn = stack_.back();
    Value* homeObject = stack_[stack_.size() - 3];
    if (fn->type()->kind() == TypeKind::Function) {
        ctx_->setFunctionHomeObject(fn, homeObject);
    }
    return nullptr;
}

Value* VM::opInheritHomeObject() {
    if (stack_.empty()) {
        return badBytecode("inherit_home_object: operand stack underflow");
    }
    Value* fn = top();
    Value* outer = ctx_->currentFunction();
    if (fn->type()->kind() == TypeKind::Function && outer != nullptr) {
        Value* homeObject = ctx_->functionHomeObject(outer);
        if (homeObject != nullptr) {
            ctx_->setFunctionHomeObject(fn, homeObject);
        }
    }
    return nullptr;
}

Value* VM::opSetProtoLiteral() {
    if (stack_.size() < 2) {
        return badBytecode("set_proto_literal: operand stack underflow");
    }
    Value* proto = pop();
    Value* object = pop();
    // B.3.1：proto 既非 Object 也非 null 时静默忽略。
    if (proto->type()->kind() == TypeKind::Null ||
        proto->type()->hasObjectLayout()) {
        Value* result = ctx_->setPrototype(object, proto);
        if (detail::isErrorValue(result)) return fail(result);
    }
    push(object);
    return nullptr;
}

Value* VM::opTemplateObject() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("template_object: truncated operand");
    }
    uint32_t count = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (bytes.size() - pc_ < static_cast<size_t>(count) * 8) {
        return badBytecode("template_object: truncated quasis");
    }
    std::vector<std::pair<std::optional<std::string>, std::string>> quasis;
    quasis.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t cookedIndex = readU32(bytes.data() + pc_);
        pc_ += 4;
        uint32_t rawIndex = readU32(bytes.data() + pc_);
        pc_ += 4;
        const std::string* raw = stringOperand(rawIndex);
        if (raw == nullptr) {
            return badBytecode("template_object: string index out of range");
        }
        if (cookedIndex == Code::kUndefinedString) {
            quasis.emplace_back(std::nullopt, *raw);
            continue;
        }
        const std::string* cooked = stringOperand(cookedIndex);
        if (cooked == nullptr) {
            return badBytecode("template_object: string index out of range");
        }
        quasis.emplace_back(*cooked, *raw);
    }
    for (const auto& entry : code_->templateCache) {
        if (entry.first == instructionPc_) {
            push(entry.second);
            return nullptr;
        }
    }
    Value* object = ctx_->createTemplateObject(quasis);
    if (detail::isErrorValue(object)) return fail(object);
    code_->templateCache.emplace_back(instructionPc_, object);
    push(object);
    return nullptr;
}

Value* VM::opArrayAppend() {
    if (stack_.size() < 2) {
        return badBytecode("array_append: operand stack underflow");
    }
    Value* value = pop();
    Value* array = pop();
    Value* result = ctx_->arrayAppend(array, value);
    if (detail::isErrorValue(result)) return fail(result);
    push(array);
    return nullptr;
}

Value* VM::opArrayGrow() {
    if (stack_.empty()) {
        return badBytecode("array_grow: operand stack underflow");
    }
    Value* array = pop();
    Value* lengthValue = ctx_->getProperty(array, "length");
    if (detail::isErrorValue(lengthValue)) return fail(lengthValue);
    Value* lengthNumber = ctx_->toNumber(lengthValue);
    if (detail::isErrorValue(lengthNumber)) return fail(lengthNumber);
    double length = neo::core::detail::numberValue(lengthNumber);
    Value* newLength = ctx_->createNumber(length + 1.0);
    Value* result = ctx_->setProperty(array, "length", newLength);
    if (detail::isErrorValue(result)) return fail(result);
    push(array);
    return nullptr;
}

Value* VM::opArraySpread() {
    if (stack_.size() < 2) {
        return badBytecode("array_spread: operand stack underflow");
    }
    Value* iterable = pop();
    Value* array = pop();
    Value* iterator = detail::getIterator(ctx_, iterable);
    if (detail::isErrorValue(iterator)) return fail(iterator);

    while (true) {
        Value* result = detail::iteratorNext(ctx_, iterator);
        if (detail::isErrorValue(result)) {
            (void)detail::iteratorClose(ctx_, iterator, nullptr);
            return fail(result);
        }
        Value* done = ctx_->getProperty(result, "done");
        if (detail::isErrorValue(done)) {
            (void)detail::iteratorClose(ctx_, iterator, nullptr);
            return fail(done);
        }
        if (detail::toBoolean(done)) break;
        Value* value = ctx_->getProperty(result, "value");
        if (detail::isErrorValue(value)) {
            (void)detail::iteratorClose(ctx_, iterator, nullptr);
            return fail(value);
        }
        Value* appended = ctx_->arrayAppend(array, value);
        if (detail::isErrorValue(appended)) {
            (void)detail::iteratorClose(ctx_, iterator, nullptr);
            return fail(appended);
        }
    }
    push(array);
    return nullptr;
}

Value* VM::opObjectSpread() {
    if (stack_.size() < 2) {
        return badBytecode("object_spread: operand stack underflow");
    }
    Value* source = pop();
    Value* target = pop();
    Value* result = ctx_->copyDataProperties(target, source);
    if (detail::isErrorValue(result)) return fail(result);
    push(target);
    return nullptr;
}

Value* VM::opObjectRest() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("object_rest: truncated operand");
    }
    uint32_t count = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (bytes.size() - pc_ < static_cast<size_t>(count) * 4) {
        return badBytecode("object_rest: truncated keys");
    }
    std::vector<Value*> excluded;
    excluded.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t index = readU32(bytes.data() + pc_);
        pc_ += 4;
        const std::string* key = stringOperand(index);
        if (key == nullptr) {
            return badBytecode("object_rest: string index out of range");
        }
        excluded.push_back(ctx_->createString(*key));
    }
    if (stack_.size() < 2) {
        return badBytecode("object_rest: operand stack underflow");
    }
    Value* source = pop();
    Value* target = pop();
    Value* result = ctx_->copyDataProperties(target, source, excluded);
    if (detail::isErrorValue(result)) return fail(result);
    push(target);
    return nullptr;
}

Value* VM::opObjectRestDynamic() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("object_rest_dynamic: truncated operand");
    }
    uint32_t count = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < static_cast<size_t>(count) + 2) {
        return badBytecode("object_rest_dynamic: operand stack underflow");
    }
    std::vector<Value*> excluded;
    excluded.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        excluded.push_back(pop());
    }
    Value* source = pop();
    Value* target = pop();
    Value* result = ctx_->copyDataProperties(target, source, excluded);
    if (detail::isErrorValue(result)) return fail(result);
    push(target);
    return nullptr;
}

Value* VM::opForInKeys() {
    if (stack_.empty()) {
        return badBytecode("for_in_keys: operand stack underflow");
    }
    Value* object = pop();
    Value* keys = ctx_->forInKeys(object);
    if (detail::isErrorValue(keys)) return fail(keys);
    push(keys);
    return nullptr;
}

Value* VM::opIsEnumerableOwn() {
    if (stack_.size() < 2) {
        return badBytecode("is_enumerable_own: operand stack underflow");
    }
    Value* key = pop();
    Value* object = pop();
    Value* result = ctx_->isEnumerableOwn(object, key);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opGetIterator() {
    if (stack_.empty()) {
        return badBytecode("get_iterator: operand stack underflow");
    }
    Value* iterable = pop();
    Value* iterator = detail::getIterator(ctx_, iterable);
    if (detail::isErrorValue(iterator)) return fail(iterator);
    push(iterator);
    return nullptr;
}

Value* VM::opIteratorNext() {
    if (stack_.empty()) {
        return badBytecode("iterator_next: operand stack underflow");
    }
    Value* iterator = pop();
    Value* result = detail::iteratorNext(ctx_, iterator);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opIteratorNextCached() {
    if (stack_.size() < 2) {
        return badBytecode("iterator_next_cached: operand stack underflow");
    }
    Value* next = pop();
    Value* iterator = pop();
    if (!detail::isCallable(next)) {
        return fail(detail::typeError(ctx_, "iterator next is not a function"));
    }
    Value* result = ctx_->call(next, iterator, 0, nullptr);
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    if (!detail::isObjectKind(result->type()->kind())) {
        return fail(detail::typeError(ctx_, "iterator result is not an object"));
    }
    push(result);
    return nullptr;
}

Value* VM::opIteratorClose() {
    if (stack_.empty()) {
        return badBytecode("iterator_close: operand stack underflow");
    }
    Value* iterator = pop();
    Value* error = detail::iteratorClose(ctx_, iterator, nullptr);
    if (error != nullptr && detail::isErrorValue(error)) {
        // 已有异常在展开时，IteratorClose 的错误不覆盖原异常（§7.4.6）。
        if (!tryStack_.empty() && tryStack_.back().res != nullptr &&
            tryStack_.back().res->type()->kind() ==
                neo::core::TypeKind::Exception) {
            return nullptr;
        }
        return fail(error);
    }
    return nullptr;
}

Value* VM::opGetAsyncIterator() {
    if (stack_.empty()) {
        return badBytecode("get_async_iterator: operand stack underflow");
    }
    Value* iterable = pop();
    Value* iterator = detail::getAsyncIterator(ctx_, iterable);
    if (detail::isErrorValue(iterator)) return fail(iterator);
    push(iterator);
    return nullptr;
}

Value* VM::opAsyncIteratorClose() {
    if (stack_.empty()) {
        return badBytecode("async_iterator_close: operand stack underflow");
    }
    Value* iterator = pop();
    Value* result = nullptr;
    Value* error = detail::asyncIteratorClose(ctx_, iterator, result);
    if (error != nullptr && detail::isErrorValue(error)) {
        // 已有异常在展开时，close 的错误不覆盖原异常（§7.4.7）。
        if (!tryStack_.empty() && tryStack_.back().res != nullptr &&
            tryStack_.back().res->type()->kind() ==
                neo::core::TypeKind::Exception) {
            push(ctx_->createUndefined());
            return nullptr;
        }
        return fail(error);
    }
    push(result != nullptr ? result : ctx_->createUndefined());
    return nullptr;
}

// —— 算术 ——

Value* VM::binary(BinaryOperator op) {
    if (stack_.size() < 2) {
        return badBytecode("binary op: operand stack underflow");
    }
    Value* right = pop();
    Value* left = pop();
    // 数字快路径（ADR-068 L3-2）：双 Number 直接计算并 push immediate，
    // 绕过通用运算符层（其结果仍是 transient tracked）。
    if (left->type()->kind() == TypeKind::Number &&
        right->type()->kind() == TypeKind::Number) {
        const double a = detail::numberValue(left);
        const double b = detail::numberValue(right);
        switch (op) {
            case BinaryOperator::Add:
                push(immediate_->createImmediateNumber(a + b));
                return nullptr;
            case BinaryOperator::Sub:
                push(immediate_->createImmediateNumber(a - b));
                return nullptr;
            case BinaryOperator::Mul:
                push(immediate_->createImmediateNumber(a * b));
                return nullptr;
            case BinaryOperator::Div:
                push(immediate_->createImmediateNumber(a / b));
                return nullptr;
            case BinaryOperator::LessThan:
                push(ctx_->createBoolean(a < b));
                return nullptr;
            case BinaryOperator::GreaterThan:
                push(ctx_->createBoolean(a > b));
                return nullptr;
            case BinaryOperator::LessThanOrEqual:
                push(ctx_->createBoolean(a <= b));
                return nullptr;
            case BinaryOperator::GreaterThanOrEqual:
                push(ctx_->createBoolean(a >= b));
                return nullptr;
            case BinaryOperator::StrictEqual:
                push(ctx_->createBoolean(a == b));
                return nullptr;
            default:
                break;
        }
    }
    Value* result;
    {
        NEO_PERF_SCOPE(binary_slow);
        result = ctx_->binaryOp(op, left, right);
    }
    if (detail::isErrorValue(result)) return fail(result);
    // Interrupt 是控制流信号（协程/异步挂起），原样交给外部消费。
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opAdd() { return binary(BinaryOperator::Add); }
Value* VM::opSub() { return binary(BinaryOperator::Sub); }

// UpdateExpression（§13.4.4/§13.4.5）：ToNumeric(old) 后按同一数值类型 ±1。
Value* VM::increment(bool inc) {
    if (stack_.empty()) {
        return badBytecode("inc/dec: operand stack underflow");
    }
    Value* old = pop();
    Value* numeric = detail::toNumericValue(ctx_, old);
    if (detail::isErrorValue(numeric)) return fail(numeric);
    // 数字快路径（ADR-068 L3-2）：直接计算并 push immediate。
    if (numeric->type()->kind() == TypeKind::Number) {
        const double n = detail::numberValue(numeric);
        push(immediate_->createImmediateNumber(inc ? n + 1.0 : n - 1.0));
        return nullptr;
    }
    Value* one = numeric->type()->kind() == TypeKind::BigInt
                    ? immediate_->createImmediateBigInt(neo::bigint::BigInt(1))
                    : immediate_->createImmediateNumber(1.0);
    if (detail::isErrorValue(one)) return fail(one);
    // one 仅由 C++ 局部持有，binaryOp 可能触发分配/GC，须钉住。
    TempValueRef onePin(immediate_, one);
    Value* result = ctx_->binaryOp(inc ? BinaryOperator::Add : BinaryOperator::Sub,
                                   numeric, one);
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opInc() { return increment(true); }
Value* VM::opDec() { return increment(false); }
Value* VM::opMul() { return binary(BinaryOperator::Mul); }
Value* VM::opDiv() { return binary(BinaryOperator::Div); }

Value* VM::opLt() { return binary(BinaryOperator::LessThan); }
Value* VM::opGt() { return binary(BinaryOperator::GreaterThan); }
Value* VM::opLe() { return binary(BinaryOperator::LessThanOrEqual); }
Value* VM::opGe() { return binary(BinaryOperator::GreaterThanOrEqual); }
Value* VM::opStrictEqual() { return binary(BinaryOperator::StrictEqual); }

Value* VM::opIn() {
    // 走统一二元运算入口：inOperator 负责 RHS 必须是对象的 TypeError 检查。
    return binary(BinaryOperator::In);
}

Value* VM::opInstanceOf() {
    if (stack_.size() < 2) {
        return badBytecode("instance_of: operand stack underflow");
    }
    Value* right = pop();
    Value* left = pop();
    Value* result = ctx_->instanceOf(left, right);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opBinary() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("binary: truncated operand");
    }
    const uint32_t op = readU32(bytes.data() + pc_);
    pc_ += 4;
    return binary(static_cast<BinaryOperator>(op));
}

Value* VM::opUnary() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) return badBytecode("unary: truncated operand");
    uint32_t op = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.empty()) return badBytecode("unary: operand stack underflow");
    Value* value = pop();
    Value* result =
        ctx_->unaryOp(static_cast<neo::core::UnaryOperator>(op), value);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opToString() {
    if (stack_.empty()) return badBytecode("to_string: operand stack underflow");
    Value* value = pop();
    Value* result = ctx_->toString(value);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

// —— 控制流 ——

Value* VM::opJmp() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) return badBytecode("jmp: truncated operand");
    uint32_t target = readU32(bytes.data() + pc_);
    if (target > bytes.size()) return badBytecode("jmp: target out of range");
    pc_ = target;
    return nullptr;
}

Value* VM::opJTrue() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) return badBytecode("jtrue: truncated operand");
    uint32_t target = readU32(bytes.data() + pc_);
    if (target > bytes.size()) return badBytecode("jtrue: target out of range");
    pc_ += 4;
    if (stack_.empty()) return badBytecode("jtrue: operand stack underflow");
    if (ctx_->toBoolean(pop())) pc_ = target;
    return nullptr;
}

Value* VM::opJFalse() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) return badBytecode("jfalse: truncated operand");
    uint32_t target = readU32(bytes.data() + pc_);
    if (target > bytes.size()) return badBytecode("jfalse: target out of range");
    pc_ += 4;
    if (stack_.empty()) return badBytecode("jfalse: operand stack underflow");
    if (!ctx_->toBoolean(pop())) pc_ = target;
    return nullptr;
}

Value* VM::opJNotNullish() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("jnotnullish: truncated operand");
    }
    uint32_t target = readU32(bytes.data() + pc_);
    if (target > bytes.size()) {
        return badBytecode("jnotnullish: target out of range");
    }
    pc_ += 4;
    if (stack_.empty()) {
        return badBytecode("jnotnullish: operand stack underflow");
    }
    neo::core::TypeKind kind = pop()->type()->kind();
    if (kind != neo::core::TypeKind::Null &&
        kind != neo::core::TypeKind::Undefined) {
        pc_ = target;
    }
    return nullptr;
}

// —— try ——

Value* VM::opTryBegin() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 12) {
        return badBytecode("try_begin: truncated operand");
    }
    TryFrame frame;
    frame.catchStart = readU32(bytes.data() + pc_);
    frame.finallyStart = readU32(bytes.data() + pc_ + 4);
    frame.tryEnd = readU32(bytes.data() + pc_ + 8);
    pc_ += 12;
    frame.scope = ctx_->current();
    frame.stackDepth = stack_.size();
    frame.labelDepth = labelStack_.size();
    frame.normalizeAbruptCompletion = true;
    tryStack_.push_back(frame);
    return nullptr;
}

Value* VM::opTryBeginInternal() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 12) {
        return badBytecode("try_begin_internal: truncated operand");
    }
    TryFrame frame;
    frame.catchStart = readU32(bytes.data() + pc_);
    frame.finallyStart = readU32(bytes.data() + pc_ + 4);
    frame.tryEnd = readU32(bytes.data() + pc_ + 8);
    pc_ += 12;
    frame.scope = ctx_->current();
    frame.stackDepth = stack_.size();
    frame.labelDepth = labelStack_.size();
    frame.normalizeAbruptCompletion = false;
    tryStack_.push_back(frame);
    return nullptr;
}

Value* VM::opTryBodyEnd() {
    return ctx_->createInterrupt(neo::core::InterruptKind::TryBodyEnd, pc_, nullptr);
}

Value* VM::opCatchEnd() {
    return ctx_->createInterrupt(neo::core::InterruptKind::CatchEnd, pc_, nullptr);
}

Value* VM::opFinallyEnd() {
    return ctx_->createInterrupt(neo::core::InterruptKind::FinallyEnd, pc_, nullptr);
}

Value* VM::opThrow() {
    if (stack_.empty()) return badBytecode("throw: operand stack underflow");
    Value* value = pop();
    Value* exception = ctx_->createException(value);
    if (exception == ctx_->oomValue()) return exception;
    return fail(exception);
}

// —— label 栈 ——

Value* VM::opPushLabel() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 16) {
        return badBytecode("push_label: truncated operand");
    }
    uint32_t labelIndex = readU32(bytes.data() + pc_);
    uint32_t startPc = readU32(bytes.data() + pc_ + 4);
    uint32_t endPc = readU32(bytes.data() + pc_ + 8);
    uint32_t loopValueName = readU32(bytes.data() + pc_ + 12);
    pc_ += 16;

    const std::string* label = stringOperand(labelIndex);
    if (label == nullptr) {
        return badBytecode("push_label: label index out of range");
    }
    labelStack_.push_back(LabelFrame{*label, startPc, endPc, loopValueName,
                                     ctx_->current(), stack_.size(),
                                     tryStack_.size()});
    return nullptr;
}

Value* VM::opPopLabel() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("pop_label: truncated operand");
    }
    uint32_t labelIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* label = stringOperand(labelIndex);
    if (label == nullptr) {
        return badBytecode("pop_label: label index out of range");
    }
    if (labelStack_.empty()) {
        return badBytecode("pop_label: label stack underflow");
    }
    if (labelStack_.back().label != *label) {
        return badBytecode("pop_label: label mismatch");
    }
    labelStack_.pop_back();
    return nullptr;
}

Value* VM::opPopLabelIfTop() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("pop_label_if_top: truncated operand");
    }
    uint32_t labelIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* label = stringOperand(labelIndex);
    if (label == nullptr) {
        return badBytecode("pop_label_if_top: label index out of range");
    }
    if (!labelStack_.empty() && labelStack_.back().label == *label) {
        labelStack_.pop_back();
    }
    return nullptr;
}

Value* VM::opBreak() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) return badBytecode("break: truncated operand");
    uint32_t labelIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    Value* interrupt = ctx_->createInterrupt(neo::core::InterruptKind::Break,
                                             labelIndex, nullptr);
    return interrupt;
}

Value* VM::opContinue() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("continue: truncated operand");
    }
    uint32_t labelIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    Value* interrupt = ctx_->createInterrupt(
        neo::core::InterruptKind::Continue, labelIndex, nullptr);
    return interrupt;
}

Value* VM::opBreakValue() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("break_value: truncated operand");
    }
    uint32_t labelIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.empty()) return badBytecode("break_value: stack underflow");
    Value* value = pop();
    return ctx_->createInterrupt(neo::core::InterruptKind::Break, labelIndex,
                                 value);
}

Value* VM::opContinueValue() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("continue_value: truncated operand");
    }
    uint32_t labelIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.empty()) return badBytecode("continue_value: stack underflow");
    Value* value = pop();
    return ctx_->createInterrupt(neo::core::InterruptKind::Continue, labelIndex,
                                 value);
}

Value* VM::handleLabelInterrupt(Value* interrupt) {
    auto* data = neo::core::asInterrupt(interrupt);
    if (data == nullptr) return badBytecode("label interrupt: bad payload");
    uint32_t labelIndex = static_cast<uint32_t>(data->offset);
    const std::string* label = stringOperand(labelIndex);
    if (label == nullptr) {
        return badBytecode("label interrupt: label index out of range");
    }

    bool isBreak = data->kind == neo::core::InterruptKind::Break;
    size_t targetIndex = labelStack_.size();
    for (size_t i = labelStack_.size(); i > 0; --i) {
        const LabelFrame& frame = labelStack_[i - 1];
        if (!isBreak && frame.startPc == 0) continue;
        if (!label->empty() && frame.label != *label) continue;
        targetIndex = i - 1;
        break;
    }
    if (targetIndex == labelStack_.size()) {
        return badBytecode(isBreak ? "break: label not found"
                                   : "continue: loop label not found");
    }

    // 先消费目标 try 深度之上的 finally/帧；目标 label 在 try 外，索引保持有效。
    const size_t targetTryDepth = labelStack_[targetIndex].tryDepth;
    while (tryStack_.size() > targetTryDepth) {
        TryFrame& frame = tryStack_.back();
        if (frame.finallyStart != 0) {
            uint32_t finallyPc = frame.finallyStart;
            frame.finallyStart = 0;
            // 进入 finally 后不得再回到同一 try 的 catch。
            frame.catchStart = 0;
            frame.res = interrupt;
            trackRes(frame, interrupt);
            restoreFrame(frame);
            pc_ = finallyPc;
            return nullptr;
        }
        // try 语句返回 UpdateEmpty(abrupt, undefined)：break/continue 的
        // EMPTY 完成值在跨出 try 时归一化为 undefined。
        if (completionMode_ && frame.normalizeAbruptCompletion &&
            data->value != nullptr &&
            data->value->type()->kind() == neo::core::TypeKind::Uninitialized) {
            data->value = ctx_->createUndefined();
        }
        restoreFrame(frame);
        tryStack_.pop_back();
    }

    const LabelFrame target = labelStack_[targetIndex];
    while (ctx_->current() != nullptr && ctx_->current() != target.scope) {
        popScopeTracked();
    }
#ifndef NDEBUG
    if (stack_.size() > target.stackDepth) {
        auditDiscarded(target.stackDepth, "handleLabelInterrupt");
    }
#endif
    if (stack_.size() > target.stackDepth) truncateStack(target.stackDepth);

    if (isBreak) {
        if (completionMode_) {
            hasPendingBreak_ = true;
            pendingBreakEmpty_ =
                data->value != nullptr &&
                data->value->type()->kind() == neo::core::TypeKind::Uninitialized;
            pendingBreakValue_ = data->value;
        }
        labelStack_.resize(targetIndex);
        pc_ = target.endPc;
    } else {
        // §14.7.5.7 step m：continue 的完成值非 EMPTY 时写入目标循环的 V。
        if (completionMode_ && target.loopValueName != UINT32_MAX &&
            data->value != nullptr && !isCompletionEmpty(data->value)) {
            const std::string* slotName = stringOperand(target.loopValueName);
            if (slotName == nullptr) {
                return badBytecode("continue: loop value index out of range");
            }
            Value* stored = ctx_->store(*slotName, data->value);
            if (detail::isErrorValue(stored)) return fail(stored);
        }
        labelStack_.resize(targetIndex + 1);
        pc_ = target.startPc;
    }
    return nullptr;
}

// —— 作用域 ——

Value* VM::opPushScope() {
    if (ctx_->pushNewScope(ctx_->current()) == nullptr) return ctx_->oomValue();
    return nullptr;
}

Value* VM::opPushVarScope() {
    // 函数体开始：形参初始化阶段结束，闭包不再需要按形参环境动态捕获。
    if (Scope* parent = ctx_->current()) parent->clearFlag("param-init");
    Scope* scope = ctx_->pushNewScope(ctx_->current());
    if (scope == nullptr) return ctx_->oomValue();
    scope->setFlag("var-scope");
    // 函数体作用域（ADR-070）：槽位指令按 (scopeKind=2) 寻址此作用域。
    slotScopes_[1] = scope;
    return nullptr;
}

Value* VM::opMergeBodyScope() {
    // 简单形参列表：函数只有一个 Environment Record（§10.2.1.2），
    // 参数与函数体共享当前作用域（ADR-070 Phase 4）。
    Scope* scope = ctx_->current();
    if (scope == nullptr) return badBytecode("merge_body_scope: no scope");
    scope->clearFlag("param-init");
    scope->setFlag("var-scope");
    // 标记合并形态：变量环境里可能同时存在词法声明（let/const/class），
    // 供直接 eval 的 var 声明做同名早期错误判定。
    scope->setFlag("merged-body");
    slotScopes_[1] = scope;
    return nullptr;
}

Value* VM::opMarkParamInit() {
    if (Scope* scope = ctx_->current()) scope->setFlag("param-init");
    return nullptr;
}

Value* VM::opPopScope() {
    popScopeTracked();
    return nullptr;
}

Value* VM::opPushWithScope() {
    if (stack_.empty()) {
        return badBytecode("push_with_scope: operand stack underflow");
    }
    Value* object = pop();
    Scope* scope = nullptr;
    Value* result = ctx_->pushWithScope(object, &scope, false);
    if (result != nullptr && detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opIterationEnv() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("iteration_env: truncated count");
    }
    uint32_t count = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (count > (bytes.size() - pc_) / 4) {
        return badBytecode("iteration_env: truncated names");
    }
    std::vector<const std::string*> names;
    names.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t index = readU32(bytes.data() + pc_);
        pc_ += 4;
        const std::string* name = stringOperand(index);
        if (name == nullptr) {
            return badBytecode("iteration_env: name index out of range");
        }
        names.push_back(name);
    }

    Scope* parent = ctx_->current();
    Scope* child = ctx_->pushNewScope(parent);
    if (child == nullptr) return ctx_->oomValue();
    // 逐迭代子作用域与循环作用域共享同一词法 id 与槽位布局，使函数体内
    // 对循环绑定的槽位引用定位到本次迭代的副本（ADR-070 Phase 2 for-let）。
    const uint32_t lexId = parent->lexicalId();
    if (lexId != 0) {
        child->markLexicalScope(lexId, parent->lexicalBase());
        child->advanceSlotCount(parent->slotCount());
    }
    for (const std::string* name : names) {
        const Scope::Binding* binding = parent->lookupBinding(*name);
        if (binding == nullptr) continue;
        // 每次迭代用独立 Value：闭包捕获本次迭代的槽位，后续迭代的赋值
        // 只改写新 Value，不会回写已捕获的旧 Value。
        Value* copy = ctx_->cloneValue(binding->value);
        if (copy == ctx_->oomValue()) return copy;
        uint32_t slot = 0;
        if (lexId != 0 && parent->findSlot(*name, slot)) {
            child->defineAtSlot(slot, *name, copy, binding->mutableBinding,
                                binding->initialized);
            continue;
        }
        child->define(*name, copy, binding->mutableBinding, binding->initialized);
    }
    if (lexId != 0) lexScopes_[lexId] = LexScope{child, child->lexicalBase()};
    return nullptr;
}

Value* VM::opCommitIterationEnv() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("commit_iteration_env: truncated count");
    }
    uint32_t count = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (count > (bytes.size() - pc_) / 4) {
        return badBytecode("commit_iteration_env: truncated names");
    }
    std::vector<const std::string*> names;
    names.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t index = readU32(bytes.data() + pc_);
        pc_ += 4;
        const std::string* name = stringOperand(index);
        if (name == nullptr) {
            return badBytecode("commit_iteration_env: name index out of range");
        }
        names.push_back(name);
    }

    Scope* current = ctx_->current();
    Scope* parent = current->parent();
    if (parent == nullptr) {
        return badBytecode("commit_iteration_env: no parent scope");
    }
    for (const std::string* name : names) {
        const Scope::Binding* source = current->lookupBinding(*name);
        if (source == nullptr || source->value == nullptr) continue;
        Scope::Binding* target = parent->lookupBinding(*name);
        if (target == nullptr) continue;
        Value* old = target->value;
        Value* value = source->value;
        if (value->scopeRef() == 1 && value->pinRef() == 0) {
            // 未被闭包捕获（只登记在本次迭代作用域）：直接把同一 Value
            // 移交给父作用域，避免每轮 clone 一个种子在循环作用域累积。
            current->remove(value);
            target->value = value;
            parent->add(value);
        } else {
            // 已被闭包捕获：下一轮必须是新 Value，update 的原地赋值
            // 不能改到闭包看到的值。
            Value* seed = ctx_->cloneValue(value);
            if (seed == ctx_->oomValue()) return seed;
            target->value = seed;
            parent->add(seed);
        }
        target->initialized = source->initialized;
        // 上一轮种子已被替换：从父作用域摘除，避免每轮累积一个 Value。
        if (old != nullptr && old != target->value) parent->remove(old);
    }
    popScopeTracked();
    return nullptr;
}

// —— 函数定义 ——

Value* VM::opPushFunction() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 24) {
        return badBytecode("push_function: truncated operand");
    }
    uint32_t entryPc = readU32(bytes.data() + pc_);
    uint32_t paramCount = readU32(bytes.data() + pc_ + 4);
    uint32_t flags = readU32(bytes.data() + pc_ + 8);
    uint32_t sourceOffset = readU32(bytes.data() + pc_ + 12);
    uint32_t sourceLength = readU32(bytes.data() + pc_ + 16);
    uint32_t captureSlotCount = readU32(bytes.data() + pc_ + 20);
    pc_ += 24;

    Value* fn = ctx_->createScriptFunction(
        code_, entryPc, paramCount, (flags & kFunctionHasRest) != 0,
        (flags & kFunctionConstructible) != 0,
        (flags & kFunctionHasPrototype) != 0, {}, captureSlotCount);
    if (fn == ctx_->oomValue()) return fn;
    if (code_->sourceText != nullptr && sourceLength != 0) {
        ctx_->setFunctionSource(
            fn, neo::core::SourceSlice{code_->sourceText, sourceOffset,
                                       sourceLength});
    }
    ctx_->setFunctionArguments(fn, (flags & kFunctionHasArguments) != 0,
                               (flags & kFunctionArgumentsMapped) != 0);
    if ((flags & kFunctionInFieldInitializer) != 0) {
        ctx_->setFunctionInFieldInitializer(fn, true);
    }
    if ((flags & kFunctionArrow) != 0) {
        ctx_->setFunctionArrow(fn, true);
    }
    if ((flags & kFunctionLexicalSuper) != 0) {
        // 箭头 super() 需要外层构造器的函数环境（BindThisValue / 重复调用检测）。
        ctx_->setFunctionCapturesEnvironment(fn);
    }
    if ((flags & kFunctionGenerator) != 0) {
        ctx_->setFunctionGenerator(fn, true);
    }
    if ((flags & kFunctionAsync) != 0) {
        ctx_->setFunctionAsync(fn, true);
    }
    if ((flags & kFunctionAsyncGenerator) != 0) {
        ctx_->setFunctionAsyncGenerator(fn, true);
    }
    push(fn);
    return nullptr;
}

Value* VM::opSetParamNames() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("set_param_names: truncated operand");
    }
    uint32_t count = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.empty()) {
        return badBytecode("set_param_names: operand stack underflow");
    }
    std::vector<std::string> names;
    names.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (bytes.size() - pc_ < 4) {
            return badBytecode("set_param_names: truncated name index");
        }
        uint32_t nameIndex = readU32(bytes.data() + pc_);
        pc_ += 4;
        const std::string* name = stringOperand(nameIndex);
        if (name == nullptr) {
            return badBytecode("set_param_names: invalid name index");
        }
        names.push_back(*name);
    }
    ctx_->setFunctionParamNames(top(), names);
    return nullptr;
}

Value* VM::opSetClosure() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("set_closure: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("set_closure: name index out of range");
    if (stack_.empty()) return badBytecode("set_closure: operand stack underflow");

    Value* result = ctx_->setClosure(top(), *name);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opSetClosureAt() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("set_closure_at: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    uint32_t slot = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("set_closure_at: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("set_closure_at: operand stack underflow");
    }
    Value* result = ctx_->setClosureAt(top(), *name, slot);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Scope* VM::closureScope() const {
    // 脚本函数调用：execScope 的直接父是 closureScope（FunctionInvoke）。
    // 模块顶层/静态块等没有独立 closureScope 的入口返回 nullptr。
    return entryScope_ != nullptr ? entryScope_->parent() : nullptr;
}

Value* VM::opLoadClosureSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("load_closure_slot: truncated operands");
    }
    uint32_t slot = readU32(bytes.data() + pc_);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("load_closure_slot: name index out of range");
    }
    Value* result = nullptr;
    if (Scope* scope = closureScope()) {
        result = ctx_->loadLocalSlot(scope, slot, *name);
    }
    // 槽位缺失（with/导入回退、Environment 模式）按名字查找。
    if (result == nullptr) result = ctx_->load(*name);
    if (detail::isErrorValue(result)) return fail(result);
    Value* snapshot = immediate_->cloneValueImmediate(result);
    if (snapshot == ctx_->oomValue()) return fail(snapshot);
    push(snapshot);
    return nullptr;
}

Value* VM::opStoreClosureSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("store_closure_slot: truncated operands");
    }
    uint32_t slot = readU32(bytes.data() + pc_);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("store_closure_slot: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("store_closure_slot: operand stack underflow");
    }
    Value* value = pop();
    Value* result = nullptr;
    if (Scope* scope = closureScope()) {
        result = ctx_->storeLocalSlot(scope, slot, *name, value);
    }
    if (result == nullptr) result = ctx_->store(*name, value);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opUpdateClosureSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 12) {
        return badBytecode("update_closure_slot: truncated operands");
    }
    uint32_t slot = readU32(bytes.data() + pc_);
    uint32_t nameIndex = readU32(bytes.data() + pc_ + 4);
    uint32_t flags = readU32(bytes.data() + pc_ + 8);
    pc_ += 12;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("update_closure_slot: name index out of range");
    }
    return updateClosureSlot(slot, *name, (flags & 1u) != 0,
                             (flags & 2u) != 0);
}

Value* VM::updateClosureSlot(uint32_t slot, const std::string& name,
                             bool increment, bool postfix) {
    Scope* scope = closureScope();
    Value* binding = nullptr;
    if (scope != nullptr) {
        binding = ctx_->loadLocalSlot(scope, slot, name);
        if (binding != nullptr && detail::isErrorValue(binding)) {
            return fail(binding);
        }
    }
    const bool useSlot = binding != nullptr;
    if (!useSlot) {
        binding = ctx_->load(name);
        if (detail::isErrorValue(binding)) return fail(binding);
    }
    TempValueRef bindingPin(immediate_, binding);
    auto storeUpdated = [&](Value* updated) -> Value* {
        Value* stored = nullptr;
        if (useSlot) stored = ctx_->storeLocalSlot(scope, slot, name, updated);
        if (stored == nullptr) stored = ctx_->store(name, updated);
        return stored;
    };
    if (binding->type()->kind() == TypeKind::Number) {
        const double n = detail::numberValue(binding);
        Value* updated =
            immediate_->createImmediateNumber(increment ? n + 1.0 : n - 1.0);
        if (detail::isErrorValue(updated)) return fail(updated);
        TempValueRef updatedPin(immediate_, updated);
        Value* stored = storeUpdated(updated);
        if (detail::isErrorValue(stored)) return fail(stored);
        push(postfix ? immediate_->createImmediateNumber(n) : updated);
        return nullptr;
    }
    Value* old = immediate_->cloneValueImmediate(binding);
    if (old == ctx_->oomValue()) return fail(old);
    TempValueRef oldPin(immediate_, old);
    Value* numeric = detail::toNumericValue(ctx_, old);
    if (detail::isErrorValue(numeric)) return fail(numeric);
    TempValueRef numericPin(immediate_, numeric);
    Value* one = numeric->type()->kind() == TypeKind::BigInt
                     ? immediate_->createImmediateBigInt(neo::bigint::BigInt(1))
                     : immediate_->createImmediateNumber(1.0);
    if (detail::isErrorValue(one)) return fail(one);
    TempValueRef onePin(immediate_, one);
    Value* updated = ctx_->binaryOp(
        increment ? BinaryOperator::Add : BinaryOperator::Sub, numeric, one);
    if (detail::isErrorValue(updated)) return fail(updated);
    if (detail::isInterruptValue(updated)) return updated;
    TempValueRef updatedPin(immediate_, updated);
    Value* stored = storeUpdated(updated);
    if (detail::isErrorValue(stored)) return fail(stored);
    push(postfix ? numeric : updated);
    return nullptr;
}

Value* VM::opSetFuncName() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("set_func_name: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("set_func_name: name index out of range");
    if (stack_.empty()) return badBytecode("set_func_name: operand stack underflow");

    ctx_->setFunctionName(top(), *name);
    return nullptr;
}

Value* VM::opSetFuncNameBinding() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("set_func_name_binding: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("set_func_name_binding: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("set_func_name_binding: operand stack underflow");
    }

    ctx_->setFunctionNameBinding(top(), *name);
    return nullptr;
}

Value* VM::opSetFuncNameIfAbsent() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("set_func_name_if_absent: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;

    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("set_func_name_if_absent: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("set_func_name_if_absent: operand stack underflow");
    }

    ctx_->setFunctionNameIfAbsent(top(), *name);
    return nullptr;
}

Value* VM::opSetFuncNameFromKey() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("set_func_name_from_key: truncated operand");
    }
    uint32_t prefixIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* prefix = stringOperand(prefixIndex);
    if (prefix == nullptr) {
        return badBytecode("set_func_name_from_key: prefix index out of range");
    }
    // 栈：[..., key, fn]；只读不弹。
    if (stack_.size() < 2) {
        return badBytecode("set_func_name_from_key: operand stack underflow");
    }
    ctx_->setFunctionNameFromKey(stack_[stack_.size() - 1],
                                 stack_[stack_.size() - 2], *prefix);
    return nullptr;
}

Value* VM::opThrowReferenceError() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("throw_reference_error: truncated operand");
    }
    uint32_t messageIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* message = stringOperand(messageIndex);
    if (message == nullptr) {
        return badBytecode("throw_reference_error: message index out of range");
    }
    return fail(detail::referenceError(ctx_, *message));
}

Value* VM::opBodyStart() {
    // 参数绑定已完成：把控制权交还调用方，由其保存现场并创建协程。
    return ctx_->createInterrupt(neo::core::InterruptKind::BodyStart, 0,
                                 ctx_->createUndefined());
}

Value* VM::opThrowTypeError() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("throw_type_error: truncated operand");
    }
    uint32_t messageIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* message = stringOperand(messageIndex);
    if (message == nullptr) {
        return badBytecode("throw_type_error: message index out of range");
    }
    return fail(detail::typeError(ctx_, *message));
}

Value* VM::opToPropertyKey() {
    if (stack_.empty()) {
        return badBytecode("to_property_key: operand stack underflow");
    }
    Value* key = pop();
    Value* result = ctx_->toPropertyKey(key);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opToNumeric() {
    if (stack_.empty()) {
        return badBytecode("to_numeric: operand stack underflow");
    }
    Value* value = pop();
    Value* result = detail::toNumericValue(ctx_, value);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opResolveSlot() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("resolve_slot: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("resolve_slot: name index out of range");
    }
    Value* slot = ctx_->resolveBindingSlot(*name);
    if (slot != nullptr && detail::isErrorValue(slot)) return fail(slot);
    const bool found = slot != nullptr;
    push(found ? slot : ctx_->createUndefined());
    push(ctx_->createBoolean(found));
    return nullptr;
}

Value* VM::opLoadSlotRef() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("load_slot_ref: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("load_slot_ref: name index out of range");
    }
    if (stack_.size() < 2) {
        return badBytecode("load_slot_ref: operand stack underflow");
    }
    Value* flag = pop();
    Value* slot = pop();
    Value* result = nullptr;
    if (detail::toBoolean(flag)) {
        result = ctx_->loadFromSlot(slot, *name);
        if (result == nullptr) result = ctx_->load(*name);
    } else {
        result = ctx_->load(*name);
    }
    if (detail::isErrorValue(result)) return fail(result);
    push(slot);
    push(flag);
    push(result);
    return nullptr;
}

Value* VM::opStoreSlotRef() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("store_slot_ref: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("store_slot_ref: name index out of range");
    }
    if (stack_.size() < 3) {
        return badBytecode("store_slot_ref: operand stack underflow");
    }
    Value* value = pop();
    Value* flag = pop();
    Value* slot = pop();
    Value* result = nullptr;
    if (detail::toBoolean(flag)) {
        result = ctx_->storeToSlot(slot, *name, value);
        if (result == nullptr) result = ctx_->store(*name, value);
    } else {
        result = ctx_->store(*name, value);
    }
    if (detail::isErrorValue(result)) return fail(result);
    push(value);
    return nullptr;
}

Value* VM::opResolveRef() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("resolve_ref: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("resolve_ref: name index out of range");
    }
    Value* slot = ctx_->resolveBindingSlot(*name);
    if (slot != nullptr && detail::isErrorValue(slot)) return fail(slot);
    const bool hasSlot = slot != nullptr;
    bool resolvable = hasSlot;
    if (!resolvable) {
        Value* key = ctx_->createKeyString(*name);
        if (key == ctx_->oomValue()) return fail(key);
        Value* has = ctx_->hasProperty(ctx_->globalObject(), key);
        if (detail::isErrorValue(has)) return fail(has);
        resolvable = detail::toBoolean(has);
    }
    push(hasSlot ? slot : ctx_->createUndefined());
    push(ctx_->createBoolean(hasSlot));
    push(ctx_->createBoolean(resolvable));
    return nullptr;
}

Value* VM::opStoreRef() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("store_ref: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("store_ref: name index out of range");
    }
    if (stack_.size() < 4) {
        return badBytecode("store_ref: operand stack underflow");
    }
    Value* value = pop();
    Value* resolvable = pop();
    Value* hasSlot = pop();
    Value* slot = pop();
    Value* result = nullptr;
    if (detail::toBoolean(hasSlot)) {
        result = ctx_->storeToSlot(slot, *name, value);
        if (result == nullptr) result = ctx_->store(*name, value);
    } else if (detail::toBoolean(resolvable)) {
        result = ctx_->store(*name, value);
    } else if (ctx_->hasFlag("strict")) {
        return fail(detail::referenceError(
            ctx_, "Assignment to undeclared identifier '" + *name + "'"));
    } else {
        result = ctx_->store(*name, value);
    }
    if (detail::isErrorValue(result)) return fail(result);
    push(value);
    return nullptr;
}

Value* VM::opCheckGlobalVar() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("check_global_var: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("check_global_var: name index out of range");
    }
    Value* result = ctx_->checkGlobalVar(*name);
    if (result != nullptr && detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opCheckGlobalFunction() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("check_global_function: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("check_global_function: name index out of range");
    }
    Value* result = ctx_->checkGlobalFunction(*name);
    if (result != nullptr && detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opStoreEvalFunction() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("store_eval_function: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("store_eval_function: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("store_eval_function: operand stack underflow");
    }
    Value* result = ctx_->storeEvalFunction(*name, pop());
    if (result != nullptr && detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opDirectEvalMethod() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("direct_eval_method: truncated operand");
    }
    uint32_t argc = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < static_cast<size_t>(argc) + 2) {
        return badBytecode("direct_eval_method: operand stack underflow");
    }
    std::vector<Value*> args(argc);
    for (uint32_t i = argc; i > 0; --i) args[i - 1] = pop();
    Value* fn = pop();
    Value* receiver = pop();

    Value* result = nullptr;
    // with 对象未绑定该名字时 receiver 为 undefined；此时若被调函数仍是
    // 内建 %eval%，按直接 eval 在调用方作用域执行（§19.2.1.1）。
    if (receiver->type()->kind() == neo::core::TypeKind::Undefined &&
        fn->data() == ctx_->evalFunction()->data()) {
        Value* source = argc > 0 ? args[0] : ctx_->createUndefined();
        result = ctx_->evalSource(source, ctx_->current(), true);
    } else {
        result = ctx_->call(fn, receiver, argc, args.data());
    }
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opDirectEvalMethodSpread() {
    if (stack_.size() < 3) {
        return badBytecode("direct_eval_method_spread: operand stack underflow");
    }
    Value* argsArray = pop();
    Value* fn = pop();
    Value* receiver = pop();
    std::vector<Value*> args;
    if (Value* err = readArrayElements(ctx_, argsArray, args)) return fail(err);
    Value* result = nullptr;
    if (receiver->type()->kind() == neo::core::TypeKind::Undefined &&
        fn->data() == ctx_->evalFunction()->data()) {
        Value* source = !args.empty() ? args[0] : ctx_->createUndefined();
        result = ctx_->evalSource(source, ctx_->current(), true);
    } else {
        result = ctx_->call(fn, receiver, static_cast<size_t>(args.size()),
                            args.data());
    }
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opDirectEvalMethodTail() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("direct_eval_method_tail: truncated operand");
    }
    uint32_t argc = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < static_cast<size_t>(argc) + 2) {
        return badBytecode("direct_eval_method_tail: operand stack underflow");
    }
    std::vector<Value*> args(argc);
    for (uint32_t i = argc; i > 0; --i) args[i - 1] = pop();
    Value* fn = pop();
    Value* receiver = pop();

    // with 对象未绑定该名字且被调函数仍是内建 %eval%：直接 eval 在调用方
    // 作用域执行，不参与尾调用（§19.2.1.1）。
    if (receiver->type()->kind() == neo::core::TypeKind::Undefined &&
        fn->data() == ctx_->evalFunction()->data()) {
        Value* source = argc > 0 ? args[0] : ctx_->createUndefined();
        Value* result = ctx_->evalSource(source, ctx_->current(), true);
        if (detail::isErrorValue(result)) return fail(result);
        if (detail::isInterruptValue(result)) return result;
        push(result);
        return nullptr;
    }
    // 其余情况（with 对象绑定的方法）尾位置按尾调用处理（§12.3.4.2 step 7）。
    Value* signal =
        ctx_->createInterrupt(neo::core::InterruptKind::TailCall, pc_, nullptr);
    if (detail::isErrorValue(signal)) return signal;
    // signal 是匿名信号值；materialize 可能触发 GC，须钉住否则 data 被回收。
    neo::core::PinGuard signalPin(signal);
    auto* data = neo::core::asInterrupt(signal);
    data->tailFn = immediate_->materialize(fn);
    data->tailThis = immediate_->materialize(receiver);
    data->tailArgs.resize(args.size());
    for (size_t i = 0; i < args.size(); ++i) {
        data->tailArgs[i] = immediate_->materialize(args[i]);
    }
    return unwindReturn(signal);
}

Value* VM::opBindThis() {
    if (stack_.size() < 2) {
        return badBytecode("bind_this: operand stack underflow");
    }
    Value* self = pop();
    ctx_->bindFunctionThis(top(), self);
    return nullptr;
}

Value* VM::opLoadThis() {
    Value* value = ctx_->getThis();
    if (detail::isErrorValue(value)) return fail(value);
    push(value);
    return nullptr;
}

Value* VM::opStoreThis() {
    if (stack_.empty()) return badBytecode("store_this: operand stack underflow");
    ctx_->initializeThis(pop());
    return nullptr;
}

// —— 调用 ——

Value* VM::opCall() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) return badBytecode("call: truncated operand");
    uint32_t argc = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < static_cast<size_t>(argc) + 1) {
        return badBytecode("call: operand stack underflow");
    }

    std::vector<Value*> args(argc);
    for (uint32_t i = argc; i > 0; --i) args[i - 1] = pop();
    Value* fn = pop();

    Value* result = ctx_->call(fn, ctx_->createUndefined(), argc, args.data());
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opDeclareVar() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) return badBytecode("declare_var: truncated operand");
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) return badBytecode("declare_var: name index out of range");

    Value* result = ctx_->declareVar(*name);
    if (result != nullptr && detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opDeclareGlobalVar() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("declare_global_var: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("declare_global_var: name index out of range");
    }
    // 脚本顶层 var：CreateGlobalVarBinding，属性不可配置（§9.1.1.4.17）。
    Value* result = ctx_->declareGlobalVar(*name, false);
    if (result != nullptr && detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opDeclareGlobalFunction() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("declare_global_function: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("declare_global_function: name index out of range");
    }
    // 脚本顶层函数声明：属性不可配置（§9.1.1.4.18）。
    Value* result = ctx_->declareGlobalFunction(*name, false);
    if (result != nullptr && detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opCheckGlobalLexical() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("check_global_lexical: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("check_global_lexical: name index out of range");
    }
    Value* result = ctx_->checkGlobalLexical(*name);
    if (result != nullptr && detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opDefineGlobalLexical() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 8) {
        return badBytecode("define_global_lexical: truncated operand");
    }
    uint32_t nameIndex = readU32(bytes.data() + pc_);
    uint32_t flags = readU32(bytes.data() + pc_ + 4);
    pc_ += 8;
    const std::string* name = stringOperand(nameIndex);
    if (name == nullptr) {
        return badBytecode("define_global_lexical: name index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("define_global_lexical: operand stack underflow");
    }
    Value* result = ctx_->defineGlobalLexical(
        *name, pop(), (flags & kDefineMutable) != 0,
        (flags & kDefineInitialized) != 0);
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opDirectEval() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) return badBytecode("direct_eval: truncated operand");
    uint32_t argc = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < static_cast<size_t>(argc) + 1) {
        return badBytecode("direct_eval: operand stack underflow");
    }

    std::vector<Value*> args(argc);
    for (uint32_t i = argc; i > 0; --i) args[i - 1] = pop();
    Value* fn = pop();

    Value* result = nullptr;
    // 按 data 身份判定：表达式读取会 clone 出新的 Value（共享同一 data）。
    if (fn->data() == ctx_->evalFunction()->data()) {
        // 直接 eval：在调用方当前作用域执行（§19.2.1.1）。
        Value* source = argc > 0 ? args[0] : ctx_->createUndefined();
        result = ctx_->evalSource(source, ctx_->current(), true);
    } else {
        // eval 被遮蔽：按普通函数调用处理。
        result = ctx_->call(fn, ctx_->createUndefined(), argc, args.data());
    }
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opDirectEvalTail() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("direct_eval_tail: truncated operand");
    }
    uint32_t argc = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < static_cast<size_t>(argc) + 1) {
        return badBytecode("direct_eval_tail: operand stack underflow");
    }

    std::vector<Value*> args(argc);
    for (uint32_t i = argc; i > 0; --i) args[i - 1] = pop();
    Value* fn = pop();

    // 内建 %eval%：直接 eval 在调用方作用域执行，不参与尾调用。
    if (fn->data() == ctx_->evalFunction()->data()) {
        Value* source = argc > 0 ? args[0] : ctx_->createUndefined();
        Value* result = ctx_->evalSource(source, ctx_->current(), true);
        if (detail::isErrorValue(result)) return fail(result);
        if (detail::isInterruptValue(result)) return result;
        push(result);
        return nullptr;
    }
    // eval 被遮蔽：尾位置按尾调用处理（§12.3.4.2 step 7）。
    Value* signal =
        ctx_->createInterrupt(neo::core::InterruptKind::TailCall, pc_, nullptr);
    if (detail::isErrorValue(signal)) return signal;
    neo::core::PinGuard signalPin(signal);
    auto* data = neo::core::asInterrupt(signal);
    data->tailFn = immediate_->materialize(fn);
    data->tailThis = ctx_->createUndefined();
    data->tailArgs.resize(args.size());
    for (size_t i = 0; i < args.size(); ++i) {
        data->tailArgs[i] = immediate_->materialize(args[i]);
    }
    return unwindReturn(signal);
}

Value* VM::opInheritNewTarget() {
    if (stack_.empty()) {
        return badBytecode("inherit_new_target: operand stack underflow");
    }
    Value* fn = stack_.back();
    if (fn->type()->kind() != neo::core::TypeKind::Function) return nullptr;
    auto* d = static_cast<neo::core::FunctionData*>(fn->data());
    if (d->closureScope == nullptr) return nullptr;
    // 箭头函数定义点的外层 new.target；顶层/普通调用为 undefined。
    Value* inherited = ctx_->current() != nullptr
                           ? ctx_->current()->lookupNewTarget()
                           : nullptr;
    d->closureScope->setNewTarget(inherited != nullptr
                                      ? inherited
                                      : ctx_->createUndefined());
    return nullptr;
}

Value* VM::opDirectEvalSpread() {
    if (stack_.size() < 2) {
        return badBytecode("direct_eval_spread: operand stack underflow");
    }
    Value* argsArray = pop();
    Value* fn = pop();
    std::vector<Value*> args;
    if (Value* err = readArrayElements(ctx_, argsArray, args)) return fail(err);

    Value* result = nullptr;
    if (fn->data() == ctx_->evalFunction()->data()) {
        Value* source = args.empty() ? ctx_->createUndefined() : args[0];
        result = ctx_->evalSource(source, ctx_->current(), true);
    } else {
        result = ctx_->call(fn, ctx_->createUndefined(),
                            static_cast<size_t>(args.size()), args.data());
    }
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opCallMethod() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) return badBytecode("call_method: truncated operand");
    uint32_t argc = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < static_cast<size_t>(argc) + 2) {
        return badBytecode("call_method: operand stack underflow");
    }

    std::vector<Value*> args(argc);
    for (uint32_t i = argc; i > 0; --i) args[i - 1] = pop();
    Value* fn = pop();
    Value* receiver = pop();

    Value* result = ctx_->call(fn, receiver, argc, args.data());
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opCallSpread() {
    if (stack_.size() < 2) {
        return badBytecode("call_spread: operand stack underflow");
    }
    Value* argsArray = pop();
    Value* fn = pop();
    std::vector<Value*> args;
    if (Value* err = readArrayElements(ctx_, argsArray, args)) return fail(err);
    Value* result =
        ctx_->call(fn, ctx_->createUndefined(),
                   static_cast<size_t>(args.size()), args.data());
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opCallMethodSpread() {
    if (stack_.size() < 3) {
        return badBytecode("call_method_spread: operand stack underflow");
    }
    Value* argsArray = pop();
    Value* fn = pop();
    Value* receiver = pop();
    std::vector<Value*> args;
    if (Value* err = readArrayElements(ctx_, argsArray, args)) return fail(err);
    Value* result = ctx_->call(fn, receiver, static_cast<size_t>(args.size()),
                               args.data());
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opTailCall() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("tail_call: truncated operand");
    }
    uint32_t argc = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < static_cast<size_t>(argc) + 1) {
        return badBytecode("tail_call: operand stack underflow");
    }
    std::vector<Value*> args(argc);
    for (uint32_t i = argc; i > 0; --i) args[i - 1] = pop();
    Value* fn = pop();
    Value* signal =
        ctx_->createInterrupt(neo::core::InterruptKind::TailCall, pc_, nullptr);
    if (detail::isErrorValue(signal)) return signal;
    neo::core::PinGuard signalPin(signal);
    auto* data = neo::core::asInterrupt(signal);
    data->tailFn = immediate_->materialize(fn);
    data->tailThis = ctx_->createUndefined();
    data->tailArgs.resize(args.size());
    for (size_t i = 0; i < args.size(); ++i) {
        data->tailArgs[i] = immediate_->materialize(args[i]);
    }
    // 尾调用等价于 return <call>：先展开本帧剩余的 finally（若有），
    // 展开完毕才把信号交给调用方复用执行帧。
    return unwindReturn(signal);
}

Value* VM::opTailCallMethod() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("tail_call_method: truncated operand");
    }
    uint32_t argc = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < static_cast<size_t>(argc) + 2) {
        return badBytecode("tail_call_method: operand stack underflow");
    }
    std::vector<Value*> args(argc);
    for (uint32_t i = argc; i > 0; --i) args[i - 1] = pop();
    Value* fn = pop();
    Value* receiver = pop();
    Value* signal =
        ctx_->createInterrupt(neo::core::InterruptKind::TailCall, pc_, nullptr);
    if (detail::isErrorValue(signal)) return signal;
    neo::core::PinGuard signalPin(signal);
    auto* data = neo::core::asInterrupt(signal);
    data->tailFn = immediate_->materialize(fn);
    data->tailThis = immediate_->materialize(receiver);
    data->tailArgs.resize(args.size());
    for (size_t i = 0; i < args.size(); ++i) {
        data->tailArgs[i] = immediate_->materialize(args[i]);
    }
    return unwindReturn(signal);
}

Value* VM::opNew() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) return badBytecode("new: truncated operand");
    uint32_t argc = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < static_cast<size_t>(argc) + 1) {
        return badBytecode("new: operand stack underflow");
    }

    std::vector<Value*> args(argc);
    for (uint32_t i = argc; i > 0; --i) args[i - 1] = pop();
    Value* ctor = pop();

    Value* result = ctx_->construct(ctor, argc, args.data());
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opNewSpread() {
    if (stack_.size() < 2) {
        return badBytecode("new_spread: operand stack underflow");
    }
    Value* argsArray = pop();
    Value* ctor = pop();
    std::vector<Value*> args;
    if (Value* err = readArrayElements(ctx_, argsArray, args)) return fail(err);
    Value* result =
        ctx_->construct(ctor, static_cast<size_t>(args.size()), args.data());
    if (detail::isErrorValue(result)) return fail(result);
    if (detail::isInterruptValue(result)) return result;
    push(result);
    return nullptr;
}

Value* VM::opImportMeta() {
    Value* meta = ctx_->importMeta(code_->moduleId);
    if (detail::isErrorValue(meta)) return fail(meta);
    push(meta);
    return nullptr;
}

Value* VM::opDynamicImport() {
    if (stack_.empty()) {
        return badBytecode("dynamic_import: operand stack underflow");
    }
    Value* specifier = pop();
    Value* promise = ctx_->importModuleDynamic(specifier, code_->moduleId);
    if (detail::isErrorValue(promise)) return fail(promise);
    push(promise);
    return nullptr;
}

Value* VM::opLoadNewTarget() {
    Value* value = ctx_->current() != nullptr
                       ? ctx_->current()->lookupNewTarget()
                       : nullptr;
    push(value != nullptr ? value : ctx_->createUndefined());
    return nullptr;
}

// —— 结束 ——

Value* VM::opYield() {
    if (stack_.empty()) return badBytecode("yield: operand stack underflow");
    Value* value = pop();
    return ctx_->createInterrupt(neo::core::InterruptKind::Yield, pc_, value);
}

Value* VM::opYieldDelegate() {
    if (stack_.empty()) {
        return badBytecode("yield_delegate: operand stack underflow");
    }
    Value* iterable = pop();
    // 异步生成器的 yield* 走异步迭代协议；同步可迭代对象由
    // GetIterator(obj, async) 包成 %AsyncFromSyncIterator%。
    Value* fn = ctx_->currentFunction();
    bool asyncDelegate = false;
    if (fn != nullptr && fn->type()->kind() == TypeKind::Function) {
        auto* fd = static_cast<neo::core::FunctionData*>(fn->data());
        asyncDelegate = fd->generator && fd->asyncScript;
    }
    Value* iterator = asyncDelegate ? detail::getAsyncIterator(ctx_, iterable)
                                    : detail::getIterator(ctx_, iterable);
    if (detail::isErrorValue(iterator)) return fail(iterator);
    // GetIterator 同时取一次 [[NextMethod]] 并缓存到 Iterator Record；后续迭代
    // 只用缓存的方法调用，不再重复读取 next 属性（§7.4.2）。
    Value* nextMethod = ctx_->getProperty(iterator, "next");
    if (detail::isErrorValue(nextMethod)) return fail(nextMethod);
    delegateIterator_ = iterator;
    delegateNext_ = nextMethod;
    delegateAsync_ = asyncDelegate;
    delegateAwait_ = 0;
    delegateThrow_ = false;
    Value* pending = delegateStep(ctx_->createUndefined());
    if (pending != nullptr) return pending;
    return nullptr;
}

void VM::clearDelegate() {
    delegateIterator_ = nullptr;
    delegateNext_ = nullptr;
    delegateAsync_ = false;
    delegateAwait_ = 0;
    delegateThrow_ = false;
}

Value* VM::awaitDelegate(Value* value) {
    return ctx_->createInterrupt(neo::core::InterruptKind::Await, pc_, value);
}

Value* VM::delegateStepResult(Value* result) {
    // IteratorNext 的结果必须是对象（§7.4.2）。
    if (!detail::isObjectKind(result->type()->kind())) {
        clearDelegate();
        return fail(detail::typeError(ctx_, "iterator result is not an object"));
    }
    Value* done = ctx_->getProperty(result, "done");
    if (detail::isErrorValue(done)) {
        clearDelegate();
        return fail(done);
    }
    if (ctx_->toBoolean(done)) {
        Value* value = ctx_->getProperty(result, "value");
        if (detail::isErrorValue(value)) {
            clearDelegate();
            return fail(value);
        }
        // 异步 throw 且 done=true：规范要求先 Await(value) 再作为 yield* 的值。
        if (delegateAsync_ && delegateThrow_) {
            delegateAwait_ = 3;
            delegateThrow_ = false;
            return awaitDelegate(value);
        }
        clearDelegate();
        push(value);
        return nullptr;
    }
    // done=false：不读取 value，直接把迭代器结果对象交给 GeneratorYield
    // （§14.4.14 步骤 v），由生成器原样返回给调用方。
    Value* signal = ctx_->createInterrupt(neo::core::InterruptKind::Yield, pc_, result);
    if (detail::isInterruptValue(signal)) {
        neo::core::asInterrupt(signal)->delegateResult = true;
        neo::core::asInterrupt(signal)->delegateIterator = delegateIterator_;
    }
    delegateAwait_ = 0;
    delegateThrow_ = false;
    return signal;
}

Value* VM::delegateReturnResult(Value* result) {
    if (!detail::isObjectKind(result->type()->kind())) {
        clearDelegate();
        return fail(detail::typeError(ctx_, "iterator result is not an object"));
    }
    Value* done = ctx_->getProperty(result, "done");
    if (detail::isErrorValue(done)) {
        clearDelegate();
        return fail(done);
    }
    if (ctx_->toBoolean(done)) {
        Value* value = ctx_->getProperty(result, "value");
        if (detail::isErrorValue(value)) {
            clearDelegate();
            return fail(value);
        }
        clearDelegate();
        // 异步生成器的 return 值由 runner 在 Return 分支 Await（kind=1）。
        return unwindReturn(value);
    }
    // done=false：不读取 value，原样产出迭代器结果对象
    // （§14.4.14 步骤 c.viii GeneratorYield(innerReturnResult)）。
    Value* signal = ctx_->createInterrupt(neo::core::InterruptKind::Yield, pc_, result);
    if (detail::isInterruptValue(signal)) {
        neo::core::asInterrupt(signal)->delegateResult = true;
        neo::core::asInterrupt(signal)->delegateIterator = delegateIterator_;
    }
    delegateAwait_ = 0;
    return signal;
}

Value* VM::delegateStep(Value* sent) {
    Value* iterator = delegateIterator_;
    if (iterator == nullptr) return badBytecode("yield_delegate: missing iterator");

    bool isThrow = false;
    bool isReturn = false;
    Value* payload = nullptr;
    if (sent != nullptr && detail::isInterruptValue(sent)) {
        auto* data = neo::core::asInterrupt(sent);
        if (data != nullptr) {
            isThrow = data->kind == neo::core::InterruptKind::Throw;
            isReturn = data->kind == neo::core::InterruptKind::Return;
            payload = data->value;
        }
    }

    if (isThrow) {
        // 注入的 Throw 信号承载 Exception 包装；转发给迭代器 throw 的应是
        // 原始抛出值（§27.5.3.3），否则 Exception 会被当作控制信号传播。
        if (payload != nullptr &&
            payload->type()->kind() == neo::core::TypeKind::Exception) {
            payload = static_cast<neo::core::ExceptionData*>(payload->data())
                          ->child;
        }
        Value* method = ctx_->getProperty(iterator, "throw");
        if (detail::isErrorValue(method)) {
            clearDelegate();
            return fail(method);
        }
        const TypeKind methodKind = method->type()->kind();
        const bool missing = methodKind == neo::core::TypeKind::Undefined ||
                             methodKind == neo::core::TypeKind::Null;
        if (missing || !detail::isCallable(method)) {
            // 无 throw：先关闭迭代器，其错误优先于“缺少 throw 方法”的 TypeError
            // （§14.4.14 步骤 b.iii.2）。异步迭代器此时 completion 已是 throw，
            // AsyncIteratorClose 只调用 return() 而不等待其结果。
            Value* closeErr = detail::iteratorClose(ctx_, iterator, nullptr);
            clearDelegate();
            if (closeErr != nullptr && detail::isErrorValue(closeErr)) {
                return fail(closeErr);
            }
            if (!missing) {
                return fail(detail::typeError(ctx_, "iterator throw is not a function"));
            }
            return fail(detail::typeError(
                ctx_, "The iterator does not provide a 'throw' method"));
        }
        Value* result = ctx_->call(method, iterator, 1, &payload);
        if (detail::isErrorValue(result)) {
            clearDelegate();
            return fail(result);
        }
        if (delegateAsync_) {
            delegateAwait_ = 1;
            delegateThrow_ = true;
            return awaitDelegate(result);
        }
        return delegateStepResult(result);
    }

    if (isReturn) {
        Value* method = ctx_->getProperty(iterator, "return");
        if (detail::isErrorValue(method)) {
            clearDelegate();
            return fail(method);
        }
        const TypeKind methodKind = method->type()->kind();
        if (methodKind == neo::core::TypeKind::Undefined ||
            methodKind == neo::core::TypeKind::Null) {
            // §14.4.14 步骤 c.iii.1：异步生成器在返回 completion 前先
            // Await(received.[[Value]])。
            if (delegateAsync_) {
                delegateAwait_ = 4;
                return awaitDelegate(payload != nullptr
                                         ? payload
                                         : ctx_->createUndefined());
            }
            clearDelegate();
            return unwindReturn(payload);
        }
        if (!detail::isCallable(method)) {
            clearDelegate();
            return fail(detail::typeError(ctx_, "iterator return is not a function"));
        }
        Value* result = ctx_->call(method, iterator, 1, &payload);
        if (detail::isErrorValue(result)) {
            clearDelegate();
            return fail(result);
        }
        if (delegateAsync_) {
            delegateAwait_ = 2;
            return awaitDelegate(result);
        }
        return delegateReturnResult(result);
    }

    Value* method = delegateNext_;
    if (method == nullptr) {
        clearDelegate();
        return fail(detail::typeError(
            ctx_, "The iterator does not provide a 'next' method"));
    }
    if (!detail::isCallable(method)) {
        clearDelegate();
        return fail(detail::typeError(ctx_, "iterator next is not a function"));
    }
    Value* arg = sent != nullptr ? sent : ctx_->createUndefined();
    Value* result = ctx_->call(method, iterator, 1, &arg);
    if (detail::isErrorValue(result)) {
        clearDelegate();
        return fail(result);
    }
    if (delegateAsync_) {
        delegateAwait_ = 1;
        delegateThrow_ = false;
        return awaitDelegate(result);
    }
    return delegateStepResult(result);
}

Value* VM::opAwait() {
    if (stack_.empty()) return badBytecode("await: operand stack underflow");
    Value* value = pop();
    return ctx_->createInterrupt(neo::core::InterruptKind::Await, pc_, value);
}

Value* VM::opRet() {
    Value* value = stack_.empty() ? ctx_->createUndefined() : pop();
    return unwindReturn(value);
}

Value* VM::opHalt() {
    return ctx_->createUndefined();
}

Value* VM::opPushClass() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 12) {
        return badBytecode("push_class: truncated operand");
    }
    uint32_t entryPc = readU32(bytes.data() + pc_);
    uint32_t paramCount = readU32(bytes.data() + pc_ + 4);
    uint32_t flags = readU32(bytes.data() + pc_ + 8);
    pc_ += 12;

    if (stack_.empty()) return badBytecode("push_class: missing super constructor");
    Value* superCtor = pop();
    bool isDerived = (flags & kClassDerived) != 0;
    // extends 校验（构造器/prototype）在 createScriptClassConstructor 内完成，
    // 保证 Get(superclass, "prototype") 只求值一次。
    Value* ctor = ctx_->createScriptClassConstructor(
        code_, entryPc, paramCount, (flags & kFunctionHasRest) != 0, isDerived,
        superCtor, "");
    if (detail::isErrorValue(ctor)) return fail(ctor);
    ctx_->setFunctionArguments(ctor, (flags & kFunctionHasArguments) != 0,
                               (flags & kFunctionArgumentsMapped) != 0);
    push(ctor);
    return nullptr;
}

Value* VM::opSetStrict() {
    if (stack_.empty()) return badBytecode("set_strict: operand stack underflow");
    ctx_->setFunctionStrict(top());
    return nullptr;
}

Value* VM::opSetScopeStrict() {
    ctx_->current()->setFlag("strict");
    return nullptr;
}

Value* VM::opMarkCatchScope() {
    ctx_->current()->setFlag("catch");
    return nullptr;
}

Value* VM::opInitInstanceElements() {
    Value* thisValue = ctx_->getThis();
    if (detail::isErrorValue(thisValue)) return fail(thisValue);
    Value* result =
        ctx_->initializeInstanceElements(thisValue, ctx_->currentFunction());
    if (detail::isErrorValue(result)) return fail(result);
    return nullptr;
}

Value* VM::opConstructSuper() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("construct_super: truncated operand");
    }
    uint32_t argc = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < argc) {
        return badBytecode("construct_super: operand stack underflow");
    }
    std::vector<Value*> args(argc);
    for (uint32_t i = argc; i > 0; --i) args[i - 1] = pop();

    Value* superCtor = ctx_->classSuperConstructor(ctx_->currentFunction());
    // new.target 是词法绑定：箭头 super() 取定义点捕获的值，而非当前
    // Context 的动态构造目标。
    Value* lexicalNewTarget = ctx_->current() != nullptr
                                  ? ctx_->current()->lookupNewTarget()
                                  : nullptr;
    Value* result = ctx_->constructSuper(
        superCtor, lexicalNewTarget != nullptr ? lexicalNewTarget : ctx_->newTarget(),
        argc, args.empty() ? nullptr : args.data());
    if (detail::isErrorValue(result)) return fail(result);
    // super() 返回后初始化当前 class 的实例元素（字段/私有 brand）。
    Value* init =
        ctx_->initializeInstanceElements(result, ctx_->currentFunction());
    if (detail::isErrorValue(init)) return fail(init);
    push(result);
    return nullptr;
}

Value* VM::opConstructSuperSpread() {
    if (stack_.empty()) {
        return badBytecode("construct_super_spread: operand stack underflow");
    }
    Value* argsArray = pop();
    std::vector<Value*> args;
    if (Value* err = readArrayElements(ctx_, argsArray, args)) return fail(err);

    Value* superCtor = ctx_->classSuperConstructor(ctx_->currentFunction());
    Value* lexicalNewTarget = ctx_->current() != nullptr
                                  ? ctx_->current()->lookupNewTarget()
                                  : nullptr;
    Value* result = ctx_->constructSuper(
        superCtor, lexicalNewTarget != nullptr ? lexicalNewTarget : ctx_->newTarget(),
        args.size(), args.data());
    if (detail::isErrorValue(result)) return fail(result);
    Value* init =
        ctx_->initializeInstanceElements(result, ctx_->currentFunction());
    if (detail::isErrorValue(init)) return fail(init);
    push(result);
    return nullptr;
}

Value* VM::opGetSuperProp() {
    if (stack_.empty()) return badBytecode("get_super_prop: operand stack underflow");
    Value* key = pop();
    Value* homeObject = ctx_->functionHomeObject(ctx_->currentFunction());
    Value* receiver = ctx_->getThis();
    if (detail::isErrorValue(receiver)) return fail(receiver);
    Value* result = ctx_->getSuperProperty(homeObject, key, receiver);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opSetSuperProp() {
    if (stack_.size() < 2) {
        return badBytecode("set_super_prop: operand stack underflow");
    }
    Value* value = pop();
    Value* key = pop();
    Value* homeObject = ctx_->functionHomeObject(ctx_->currentFunction());
    Value* receiver = ctx_->getThis();
    if (detail::isErrorValue(receiver)) return fail(receiver);
    Value* result =
        ctx_->setSuperProperty(homeObject, key, value, receiver);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opGetSuperBase() {
    Value* fn = ctx_->currentFunction();
    if (fn == nullptr || fn->type()->kind() != TypeKind::Function) {
        return fail(detail::typeError(ctx_, "Cannot read properties of null (reading 'super')"));
    }
    Value* homeObject = ctx_->functionHomeObject(fn);
    if (homeObject == nullptr) {
        return fail(detail::typeError(ctx_, "Cannot read properties of null (reading 'super')"));
    }
    Value* base = ctx_->getPrototype(homeObject);
    if (detail::isErrorValue(base)) return fail(base);
    // GetSuperBase 对 null 原型返回 null 而不抛错；实际的 ToObject 检查由
    // 后续 GetValue/PutValue 完成（§13.15.2 赋值需先求值 RHS）。
    push(base);
    return nullptr;
}

Value* VM::opGetSuperPropFromBase() {
    if (stack_.size() < 2) {
        return badBytecode("get_super_prop_from_base: operand stack underflow");
    }
    Value* key = pop();
    Value* base = pop();
    Value* receiver = ctx_->getThis();
    if (detail::isErrorValue(receiver)) return fail(receiver);
    Value* result = ctx_->getSuperPropertyFromBase(base, key, receiver);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opSetSuperPropFromBase() {
    if (stack_.size() < 3) {
        return badBytecode("set_super_prop_from_base: operand stack underflow");
    }
    Value* value = pop();
    Value* key = pop();
    Value* base = pop();
    Value* receiver = ctx_->getThis();
    if (detail::isErrorValue(receiver)) return fail(receiver);
    Value* result =
        ctx_->setSuperPropertyFromBase(base, key, value, receiver);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opSetSuperPropFromBaseKeep() {
    if (stack_.size() < 4) {
        return badBytecode("set_super_prop_from_base_keep: operand stack underflow");
    }
    Value* keep = pop();
    Value* value = pop();
    Value* key = pop();
    Value* base = pop();
    Value* receiver = ctx_->getThis();
    if (detail::isErrorValue(receiver)) return fail(receiver);
    Value* result =
        ctx_->setSuperPropertyFromBase(base, key, value, receiver);
    if (detail::isErrorValue(result)) return fail(result);
    push(keep);
    return nullptr;
}

Value* VM::opDefineClassMethod() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("define_class_method: truncated operand");
    }
    uint32_t flags = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < 3) {
        return badBytecode("define_class_method: operand stack underflow");
    }
    Value* fn = pop();
    Value* key = pop();
    Value* ctor = pop();
    bool isStatic = (flags & 1u) != 0;
    uint32_t kind = (flags >> 1) & 3u;
    Value* result = ctx_->defineClassMethod(ctor, key, fn, isStatic, kind);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opDefineClassField() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    if (bytes.size() - pc_ < 4) {
        return badBytecode("define_class_field: truncated operand");
    }
    uint32_t flags = readU32(bytes.data() + pc_);
    pc_ += 4;
    if (stack_.size() < 3) {
        return badBytecode("define_class_field: operand stack underflow");
    }
    Value* initializer = pop();
    Value* key = pop();
    Value* ctor = pop();
    Value* result =
        ctx_->defineClassField(ctor, key, initializer, (flags & 1u) != 0);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

namespace {
// 私有元素操作数：u32 名字下标（不含 '#'）。
bool readPrivateName(VM* /*vm*/, const std::vector<uint8_t>& bytes, uint32_t& pc,
                     uint32_t& index) {
    if (bytes.size() - pc < 4) return false;
    index = readU32(bytes.data() + pc);
    pc += 4;
    return true;
}
}  // namespace

Value* VM::opDefinePrivateField() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    uint32_t nameIndex = 0;
    if (!readPrivateName(this, bytes, pc_, nameIndex)) {
        return badBytecode("define_private_field: truncated operand");
    }
    if (bytes.size() - pc_ < 4) {
        return badBytecode("define_private_field: truncated operand");
    }
    uint32_t flags = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* desc = stringOperand(nameIndex);
    if (desc == nullptr) {
        return badBytecode("define_private_field: string index out of range");
    }
    if (stack_.size() < 2) {
        return badBytecode("define_private_field: operand stack underflow");
    }
    Value* initializer = pop();
    Value* ctor = pop();
    // `#x;`（无初始化器）与 `#x = undefined` 语义相同：槽位初始化为 undefined。
    // 编译器对无初始化器直接压 undefined，这里归一为 nullptr，避免把 undefined
    // 当作可调用初始化器。
    if (initializer != nullptr &&
        initializer->type()->kind() == neo::core::TypeKind::Undefined) {
        initializer = nullptr;
    }
    neo::core::PrivateName* name = ctx_->ensureClassPrivateName(ctor, *desc);
    bool isStatic = (flags & 1u) != 0;
    if (initializer != nullptr &&
        initializer->type()->kind() == neo::core::TypeKind::Function) {
        ctx_->setFunctionOwnerClass(initializer, ctor);
    }
    if (isStatic) {
        ctx_->addStaticPrivateField(ctor, name, initializer);
        Value* result = ctx_->initializeStaticPrivateField(ctor, name);
        ctx_->releasePrivateName(name);
        if (detail::isErrorValue(result)) return fail(result);
    } else {
        ctx_->addPrivateField(ctor, name, initializer);
        ctx_->releasePrivateName(name);
    }
    push(ctor);
    return nullptr;
}

Value* VM::opDefinePrivateMethod() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    uint32_t nameIndex = 0;
    if (!readPrivateName(this, bytes, pc_, nameIndex)) {
        return badBytecode("define_private_method: truncated operand");
    }
    if (bytes.size() - pc_ < 4) {
        return badBytecode("define_private_method: truncated operand");
    }
    uint32_t flags = readU32(bytes.data() + pc_);
    pc_ += 4;
    const std::string* desc = stringOperand(nameIndex);
    if (desc == nullptr) {
        return badBytecode("define_private_method: string index out of range");
    }
    if (stack_.size() < 2) {
        return badBytecode("define_private_method: operand stack underflow");
    }
    Value* fn = pop();
    Value* ctor = pop();
    neo::core::PrivateName* name = ctx_->ensureClassPrivateName(ctor, *desc);
    ctx_->definePrivateElement(ctor, name, fn, (flags & 1u) != 0,
                               (flags >> 1) & 3u);
    ctx_->releasePrivateName(name);
    push(ctor);
    return nullptr;
}

namespace {
// 解析当前函数所属 class 的私有名；未声明返回 nullptr。
neo::core::PrivateName* resolvePrivateName(neo::core::IContext* ctx,
                                std::string_view description) {
    return ctx->resolvePrivateName(ctx->currentFunction(), description);
}
}  // namespace

Value* VM::opGetPrivateField() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    uint32_t nameIndex = 0;
    if (!readPrivateName(this, bytes, pc_, nameIndex)) {
        return badBytecode("get_private_field: truncated operand");
    }
    const std::string* desc = stringOperand(nameIndex);
    if (desc == nullptr) {
        return badBytecode("get_private_field: string index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("get_private_field: operand stack underflow");
    }
    Value* object = pop();
    neo::core::PrivateName* name = resolvePrivateName(ctx_, *desc);
    if (name == nullptr) {
        return fail(detail::typeError(
            ctx_, "Private member #" + *desc + " is not defined"));
    }
    Value* result = ctx_->getPrivate(object, name);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opGetPrivateMethod() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    uint32_t nameIndex = 0;
    if (!readPrivateName(this, bytes, pc_, nameIndex)) {
        return badBytecode("get_private_method: truncated operand");
    }
    const std::string* desc = stringOperand(nameIndex);
    if (desc == nullptr) {
        return badBytecode("get_private_method: string index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("get_private_method: operand stack underflow");
    }
    Value* object = pop();
    neo::core::PrivateName* name = resolvePrivateName(ctx_, *desc);
    if (name == nullptr) {
        return fail(detail::typeError(
            ctx_, "Private member #" + *desc + " is not defined"));
    }
    Value* result =
        ctx_->getPrivateMethod(ctx_->currentFunction(), object, name);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opGetPrivateGetter() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    uint32_t nameIndex = 0;
    if (!readPrivateName(this, bytes, pc_, nameIndex)) {
        return badBytecode("get_private_getter: truncated operand");
    }
    const std::string* desc = stringOperand(nameIndex);
    if (desc == nullptr) {
        return badBytecode("get_private_getter: string index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("get_private_getter: operand stack underflow");
    }
    Value* object = pop();
    neo::core::PrivateName* name = resolvePrivateName(ctx_, *desc);
    if (name == nullptr) {
        return fail(detail::typeError(
            ctx_, "Private member #" + *desc + " is not defined"));
    }
    Value* getter =
        ctx_->getPrivateGetter(ctx_->currentFunction(), object, name);
    if (detail::isErrorValue(getter)) return fail(getter);
    Value* result = ctx_->call(getter, object, 0, nullptr);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opSetPrivateField() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    uint32_t nameIndex = 0;
    if (!readPrivateName(this, bytes, pc_, nameIndex)) {
        return badBytecode("set_private_field: truncated operand");
    }
    const std::string* desc = stringOperand(nameIndex);
    if (desc == nullptr) {
        return badBytecode("set_private_field: string index out of range");
    }
    if (stack_.size() < 2) {
        return badBytecode("set_private_field: operand stack underflow");
    }
    Value* value = pop();
    Value* object = pop();
    neo::core::PrivateName* name = resolvePrivateName(ctx_, *desc);
    if (name == nullptr) {
        return fail(detail::typeError(
            ctx_, "Private member #" + *desc + " is not defined"));
    }
    Value* result = ctx_->setPrivate(object, name, value);
    if (detail::isErrorValue(result)) return fail(result);
    push(value);
    return nullptr;
}

Value* VM::opSetPrivateSetter() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    uint32_t nameIndex = 0;
    if (!readPrivateName(this, bytes, pc_, nameIndex)) {
        return badBytecode("set_private_setter: truncated operand");
    }
    const std::string* desc = stringOperand(nameIndex);
    if (desc == nullptr) {
        return badBytecode("set_private_setter: string index out of range");
    }
    if (stack_.size() < 2) {
        return badBytecode("set_private_setter: operand stack underflow");
    }
    Value* value = pop();
    Value* object = pop();
    neo::core::PrivateName* name = resolvePrivateName(ctx_, *desc);
    if (name == nullptr) {
        return fail(detail::typeError(
            ctx_, "Private member #" + *desc + " is not defined"));
    }
    Value* setter =
        ctx_->getPrivateSetter(ctx_->currentFunction(), object, name);
    if (detail::isErrorValue(setter)) return fail(setter);
    Value* result = ctx_->call(setter, object, 1, &value);
    if (detail::isErrorValue(result)) return fail(result);
    push(value);
    return nullptr;
}

Value* VM::opSetPrivateFieldKeep() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    uint32_t nameIndex = 0;
    if (!readPrivateName(this, bytes, pc_, nameIndex)) {
        return badBytecode("set_private_field_keep: truncated operand");
    }
    const std::string* desc = stringOperand(nameIndex);
    if (desc == nullptr) {
        return badBytecode("set_private_field_keep: string index out of range");
    }
    if (stack_.size() < 3) {
        return badBytecode("set_private_field_keep: operand stack underflow");
    }
    Value* keep = pop();
    Value* value = pop();
    Value* object = pop();
    neo::core::PrivateName* name = resolvePrivateName(ctx_, *desc);
    if (name == nullptr) {
        return fail(detail::typeError(
            ctx_, "Private member #" + *desc + " is not defined"));
    }
    Value* result = ctx_->setPrivate(object, name, value);
    if (detail::isErrorValue(result)) return fail(result);
    push(keep);
    return nullptr;
}

Value* VM::opSetPrivateSetterKeep() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    uint32_t nameIndex = 0;
    if (!readPrivateName(this, bytes, pc_, nameIndex)) {
        return badBytecode("set_private_setter_keep: truncated operand");
    }
    const std::string* desc = stringOperand(nameIndex);
    if (desc == nullptr) {
        return badBytecode("set_private_setter_keep: string index out of range");
    }
    if (stack_.size() < 3) {
        return badBytecode("set_private_setter_keep: operand stack underflow");
    }
    Value* keep = pop();
    Value* value = pop();
    Value* object = pop();
    neo::core::PrivateName* name = resolvePrivateName(ctx_, *desc);
    if (name == nullptr) {
        return fail(detail::typeError(
            ctx_, "Private member #" + *desc + " is not defined"));
    }
    Value* setter =
        ctx_->getPrivateSetter(ctx_->currentFunction(), object, name);
    if (detail::isErrorValue(setter)) return fail(setter);
    Value* result = ctx_->call(setter, object, 1, &value);
    if (detail::isErrorValue(result)) return fail(result);
    push(keep);
    return nullptr;
}

Value* VM::opSetOwnerClass() {
    if (stack_.size() < 2) {
        return badBytecode("set_owner_class: operand stack underflow");
    }
    Value* ctor = pop();
    Value* fn = pop();
    ctx_->setFunctionOwnerClass(fn, ctor);
    push(fn);
    return nullptr;
}

Value* VM::opPrivateIn() {
    const std::vector<uint8_t>& bytes = code_->bytecode;
    uint32_t nameIndex = 0;
    if (!readPrivateName(this, bytes, pc_, nameIndex)) {
        return badBytecode("private_in: truncated operand");
    }
    const std::string* desc = stringOperand(nameIndex);
    if (desc == nullptr) {
        return badBytecode("private_in: string index out of range");
    }
    if (stack_.empty()) {
        return badBytecode("private_in: operand stack underflow");
    }
    Value* object = pop();
    neo::core::PrivateName* name = resolvePrivateName(ctx_, *desc);
    if (name == nullptr) {
        return fail(detail::typeError(
            ctx_, "Private member #" + *desc + " is not defined"));
    }
    Value* result = ctx_->privateIn(object, name);
    if (detail::isErrorValue(result)) return fail(result);
    push(result);
    return nullptr;
}

Value* VM::opRestArgs() {
    // 序言栈上此时只剩 argv[paramCount..]：栈顶是第一个 rest 实参。
    Value* array = ctx_->createArray();
    if (array == ctx_->oomValue()) return array;
    for (size_t i = stack_.size(); i > 0; --i) {
        Value* result = ctx_->arrayAppend(array, stack_[i - 1]);
        if (detail::isErrorValue(result)) return fail(result);
    }
#ifndef NDEBUG
    auditDiscarded(0, "restArgs");
#endif
    releaseStack();
    push(array);
    return nullptr;
}

}  // namespace neo::vm
