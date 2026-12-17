// Compiler.cpp - AST + Sema 标注 → 字节码（ADR-061）
//
// 分派函数只做 kind → 具体函数的路由；具体函数只发射本节点的字节码。
// 当前最小链路覆盖 V0/V1 的字面量、表达式语句、return、块、标识符与二元运算。

#include "compiler/Compiler.h"

#include "core/OperatorKind.h"
#include "core/SourceText.h"
#include "regex/RegexEngine.h"
#include "sema/FunctionInfo.h"
#include "sema/ResolvePass.h"

#include <memory>
#include <string>
#include <unordered_set>
#include <utility>

namespace neo::compiler {

namespace {

// 指令序言中是否含 "use strict"（只看开头 Directive 序列）。
bool hasUseStrictDirective(const frontend::NodeList& body) {
    for (const frontend::NodePtr& statement : body) {
        if (!statement || statement->kind() != frontend::NodeKind::Directive) {
            break;
        }
        if (static_cast<const frontend::Directive&>(*statement).isUseStrict()) {
            return true;
        }
    }
    return false;
}

}  // namespace

using frontend::Node;
using frontend::NodeKind;
using frontend::NodePtr;
using frontend::SourceType;

namespace {

// for-in/of 的编译器内部槽位（JS 标识符不可能包含 '*'，不会与用户绑定冲突）。
constexpr std::string_view kEvalCompletion = "*eval-completion*";
constexpr std::string_view kForKeys = "*for-keys*";
constexpr std::string_view kForIndex = "*for-index*";
constexpr std::string_view kForValue = "*for-value*";
constexpr std::string_view kForOwner = "*for-owner*";
constexpr std::string_view kForIterator = "*for-iterator*";
constexpr std::string_view kForNext = "*for-next*";
constexpr std::string_view kForResult = "*for-result*";
constexpr std::string_view kForDone = "*for-done*";
// 迭代器 next/value 取值的异常不触发 IteratorClose（§14.7.5.13）。
constexpr std::string_view kForSkipClose = "*for-skip-close*";
constexpr std::string_view kSwitchDisc = "*switch-disc*";

// 收集绑定模式中的标识符名（解构声明/参数提升用）。
void collectPatternNames(const frontend::Node& pattern,
                         std::vector<std::string>& names) {
    switch (pattern.kind()) {
        case NodeKind::Identifier:
            names.push_back(
                static_cast<const frontend::Identifier&>(pattern).name);
            break;
        case NodeKind::AssignmentPattern: {
            const auto& node =
                static_cast<const frontend::AssignmentPattern&>(pattern);
            if (node.left) collectPatternNames(*node.left, names);
            break;
        }
        case NodeKind::RestElement: {
            const auto& node =
                static_cast<const frontend::RestElement&>(pattern);
            if (node.argument) collectPatternNames(*node.argument, names);
            break;
        }
        case NodeKind::ArrayPattern: {
            const auto& node =
                static_cast<const frontend::ArrayPattern&>(pattern);
            for (const frontend::NodePtr& element : node.elements) {
                if (element) collectPatternNames(*element, names);
            }
            break;
        }
        case NodeKind::ObjectPattern: {
            const auto& node =
                static_cast<const frontend::ObjectPattern&>(pattern);
            for (const frontend::NodePtr& property : node.properties) {
                if (!property) continue;
                if (property->kind() == NodeKind::Property) {
                    const auto& prop =
                        static_cast<const frontend::Property&>(*property);
                    if (prop.value) collectPatternNames(*prop.value, names);
                } else if (property->kind() == NodeKind::RestElement) {
                    const auto& rest =
                        static_cast<const frontend::RestElement&>(*property);
                    if (rest.argument) {
                        collectPatternNames(*rest.argument, names);
                    }
                }
            }
            break;
        }
        default:
            break;
    }
}

// 函数源码切片范围：括号化会改写 Node::range_，函数自身范围另存于
// sourceRange（FunctionExpression/ArrowFunctionExpression）。
frontend::SourceRange functionSourceRange(const frontend::Node& node) {
    if (node.kind() == frontend::NodeKind::FunctionExpression) {
        return static_cast<const frontend::FunctionExpression&>(node)
            .sourceRange;
    }
    if (node.kind() == frontend::NodeKind::ArrowFunctionExpression) {
        return static_cast<const frontend::ArrowFunctionExpression&>(node)
            .sourceRange;
    }
    return node.range();
}

std::string exportNameOf(const Node* node) {
    if (node == nullptr) return {};
    if (node->kind() == NodeKind::Identifier) {
        return static_cast<const frontend::Identifier&>(*node).name;
    }
    if (node->kind() == NodeKind::StringLiteral) {
        return static_cast<const frontend::StringLiteral&>(*node).value;
    }
    return {};
}

}  // namespace

Compiler::Compiler(const frontend::Program& program,
                   const sema::SemaResult& sema, CompilerOptions options)
    : program_(program), sema_(sema), options_(std::move(options)) {
    moduleCode_ = program.sourceType == SourceType::Module;
}

CompileResult Compiler::compile() {
    // 动态 import 的相对说明符以本 Code 所属模块 id 为基准。
    code_->moduleId = options_.filename;
    // 源码文本由 Code 持有（引用计数），函数的 SourceSlice 指向它。
    if (!program_.source.empty()) {
        code_->sourceText = neo::core::createSourceText(program_.source);
    }
    // 前置条件被破坏时不在错误 AST 上继续生成字节码。
    if (!sema_.ok()) {
        errors_.push_back({program_.range(), "compiler: sema reported errors"});
    } else if (options_.eval || program_.sourceType == SourceType::Eval) {
        compileEvalProgram();
    } else if (program_.sourceType == SourceType::Module) {
        compileModule();
    } else {
        compileProgram();
    }

    CompileResult result;
    result.code = std::move(code_);
    result.errors = std::move(errors_);
    result.declarePc = declarePc_;
    result.instantiatePc = instantiatePc_;
    result.evaluatePc = evaluatePc_;
    result.imports = std::move(imports_);
    result.exports = std::move(exports_);
    result.requestedModules = std::move(requestedModules_);
    return result;
}

void Compiler::compileProgram() {
    strict_ = hasUseStrictDirective(program_.body);
    code_->isScriptProgram = true;
    code_->strict = strict_;
    globalCode_ = true;
    // GlobalDeclarationInstantiation：所有声明校验（lex/var/function）先于
    // 任何绑定创建，冲突时脚本不留下部分绑定。
    checkGlobalScriptDeclarations(program_.body);
    // B.3.3.2：sloppy 脚本的块级函数声明同样受早期错误门控。
    if (!strict_) computeAnnexBGated(program_.body, {});
    hoistScope(program_.body, true);
    for (const frontend::NodePtr& statement : program_.body) {
        if (statement) compileStatement(*statement);
    }
    code_->halt();
}

void Compiler::compileEvalProgram() {
    strict_ = options_.evalStrict;
    globalCode_ = false;
    // EvalDeclarationInstantiation：函数声明的 CanDeclareGlobalFunction 预检
    // 必须先于任何 var/函数绑定创建（否则冲突时已创建的全局 var 残留）。
    checkEvalGlobalFunctions(program_.body);
    // sloppy direct eval：var/函数声明进入调用方变量环境（declare_var 只建
    // 缺失的槽，不覆盖已有绑定）；let/const 进入 eval 自己的词法作用域。
    if (!options_.evalStrict) {
        // B.3.3.3：先判定哪些块级函数声明因“替换为 var 会产生早期错误”
        // 而不得提升，再据此建 var 槽与函数对象。
        computeAnnexBGated(program_.body, {});
        hoistVarSlots(program_.body, true);
        hoistEvalFunctions(program_.body);
    }
    code_->pushScope();
    // 严格 eval 的 eval 词法作用域自身带 strict 标志，供 with/未声明赋值/
    // delete 等运行期严格性判定使用；sloppy eval 保持继承的宽松语义。
    if (options_.evalStrict) code_->setScopeStrict();
    if (options_.evalStrict) {
        hoistVarSlots(program_.body, true);
        hoistEvalFunctions(program_.body);
    }
    hoistLexicalSlots(program_.body);

    // 完成值寄存器：初始 EMPTY（Uninitialized 哨兵），由各语句按
    // Completion Record 规则写入；嵌套函数体不参与。
    code_->pushUninitialized();
    code_->define(kEvalCompletion, true, true);
    code_->enableCompletion();
    evalCompletion_ = true;
    for (const frontend::NodePtr& statement : program_.body) {
        if (statement) compileStatement(*statement);
    }
    evalCompletion_ = false;
    code_->loadCompletionResult(kEvalCompletion);
    // 作用域由 evalSource 在返回值归属调用方后再弹出（异常路径也统一收口）。
    code_->ret();
}

std::string Compiler::newCompletionSlot(std::string_view prefix) {
    return std::string(prefix) + std::to_string(completionSlotCounter_++);
}

void Compiler::emitDefineCompletionSlot(const std::string& slot) {
    code_->pushUndefined();
    code_->defineIfMissing(slot);
}

void Compiler::emitSaveCompletion(const std::string& slot) {
    code_->load(kEvalCompletion);
    code_->store(slot);
    code_->pushUninitialized();
    code_->store(kEvalCompletion);
}

void Compiler::emitMergeCompletion(const std::string& slot) {
    code_->mergeCompletion(kEvalCompletion, slot);
}

void Compiler::emitCompletionToUndefined() {
    code_->completionToUndefined(kEvalCompletion);
}

void Compiler::emitClearCompletion() {
    code_->pushUninitialized();
    code_->store(kEvalCompletion);
}

void Compiler::emitUpdateLoopValue(const std::string& slot) {
    code_->updateLoopValue(kEvalCompletion, slot);
}

void Compiler::emitLoopEnd(const std::string& slot) {
    code_->loopEnd(kEvalCompletion, slot);
}

void Compiler::emitLabelledEnd() {
    code_->labelledEnd(kEvalCompletion);
}

void Compiler::compileModule() {
    strict_ = true;
    globalCode_ = false;
    // [1] 符号定义区：只建槽。所有模块先声明，再统一 link。
    declarePc_ = code_->here();
    hoistSlots(program_.body, true);
    // export default 的匿名函数/表达式需要一个隐藏槽位承载默认导出值。
    for (const NodePtr& statement : program_.body) {
        if (statement && statement->kind() == NodeKind::ExportDefaultDeclaration &&
            usesDefaultSlot(static_cast<const frontend::ExportDefaultDeclaration&>(
                *statement))) {
            code_->pushUninitialized();
            code_->define(kDefaultSlot, false, false);
            break;
        }
    }
    code_->halt();

    // [2] 函数定义区：import 绑定完成后创建函数对象。
    instantiatePc_ = code_->here();
    hoistFunctions(program_.body);
    // 匿名 export default function 也是函数声明，须在实例化阶段创建并初始化
    // 默认槽位（§16.2.1.6.2），否则导入方在求值前读取会命中 TDZ。
    for (const NodePtr& statement : program_.body) {
        if (!statement ||
            statement->kind() != NodeKind::ExportDefaultDeclaration) {
            continue;
        }
        const auto& exportDefault =
            static_cast<const frontend::ExportDefaultDeclaration&>(*statement);
        if (!exportDefault.declaration ||
            exportDefault.declaration->kind() != NodeKind::FunctionDeclaration) {
            continue;
        }
        const auto& function = static_cast<const frontend::FunctionDeclaration&>(
            *exportDefault.declaration);
        if (function.id || !function.body) continue;
        compileFunctionObject(*exportDefault.declaration, function.params,
                              *function.body, false, "default",
                              function.generator, function.async);
        code_->initialize(kDefaultSlot);
    }
    code_->halt();

    // [3] 源码逻辑入口：求值阶段执行。
    evaluatePc_ = code_->here();
    for (const NodePtr& statement : program_.body) {
        if (statement) compileStatement(*statement);
    }
    code_->halt();
}

void Compiler::compileStatement(const Node& node) {
    uint32_t begin = code_->here();
    switch (node.kind()) {
        case NodeKind::EmptyStatement:
        case NodeKind::DebuggerStatement:
            // debugger 暂为 no-op；指令序言（"use strict"）只影响 Sema/编译选项。
            break;
        case NodeKind::Directive:
            // 指令序言仍是 ExpressionStatement（§12.1），其字符串值参与完成值。
            if (evalCompletion_) {
                code_->push(static_cast<const frontend::Directive&>(node).value);
                code_->dup();
                code_->store(kEvalCompletion);
                code_->pop();
            }
            break;
        case NodeKind::ExpressionStatement:
            compileExpressionStatement(
                static_cast<const frontend::ExpressionStatement&>(node));
            break;
        case NodeKind::ReturnStatement:
            compileReturnStatement(
                static_cast<const frontend::ReturnStatement&>(node));
            break;
        case NodeKind::BlockStatement:
            compileBlockStatement(
                static_cast<const frontend::BlockStatement&>(node));
            break;
        case NodeKind::FunctionDeclaration:
            // 已在作用域入口提升并创建，执行期无操作。
            break;
        case NodeKind::ClassDeclaration:
            compileClassDeclaration(
                static_cast<const frontend::ClassDeclaration&>(node));
            break;
        case NodeKind::VariableDeclaration:
            compileVariableDeclaration(
                static_cast<const frontend::VariableDeclaration&>(node));
            break;
        case NodeKind::IfStatement:
            compileIfStatement(
                static_cast<const frontend::IfStatement&>(node));
            break;
        case NodeKind::ForStatement:
            compileForStatement(
                static_cast<const frontend::ForStatement&>(node));
            break;
        case NodeKind::ForInStatement:
            compileForInStatement(
                static_cast<const frontend::ForInStatement&>(node));
            break;
        case NodeKind::ForOfStatement:
            compileForOfStatement(
                static_cast<const frontend::ForOfStatement&>(node));
            break;
        case NodeKind::SwitchStatement:
            compileSwitchStatement(
                static_cast<const frontend::SwitchStatement&>(node));
            break;
        case NodeKind::WhileStatement:
            compileWhileStatement(
                static_cast<const frontend::WhileStatement&>(node));
            break;
        case NodeKind::DoWhileStatement:
            compileDoWhileStatement(
                static_cast<const frontend::DoWhileStatement&>(node));
            break;
        case NodeKind::LabeledStatement:
            compileLabeledStatement(
                static_cast<const frontend::LabeledStatement&>(node));
            break;
        case NodeKind::BreakStatement:
            compileBreakStatement(
                static_cast<const frontend::BreakStatement&>(node));
            break;
        case NodeKind::ContinueStatement:
            compileContinueStatement(
                static_cast<const frontend::ContinueStatement&>(node));
            break;
        case NodeKind::ThrowStatement:
            compileThrowStatement(
                static_cast<const frontend::ThrowStatement&>(node));
            break;
        case NodeKind::WithStatement:
            compileWithStatement(
                static_cast<const frontend::WithStatement&>(node));
            break;
        case NodeKind::TryStatement:
            compileTryStatement(
                static_cast<const frontend::TryStatement&>(node));
            break;
        case NodeKind::ImportDeclaration:
            compileImportDeclaration(
                static_cast<const frontend::ImportDeclaration&>(node));
            break;
        case NodeKind::ExportNamedDeclaration:
            compileExportNamedDeclaration(
                static_cast<const frontend::ExportNamedDeclaration&>(node));
            break;
        case NodeKind::ExportDefaultDeclaration:
            compileExportDefaultDeclaration(
                static_cast<const frontend::ExportDefaultDeclaration&>(node));
            break;
        case NodeKind::ExportAllDeclaration:
            compileExportAllDeclaration(
                static_cast<const frontend::ExportAllDeclaration&>(node));
            break;
        default:
            error(node, "compiler: unsupported statement node kind " +
                            std::to_string(static_cast<int>(node.kind())));
            break;
    }
    mapNode(node, begin);
}

void Compiler::compileExpression(const Node& node) {
    // 尾位置只作用于当前表达式；嵌套子表达式默认不在尾位置，除非复合表达式
    // 显式向尾子表达式传播（逗号末项/条件分支/逻辑右侧/标签模板 tag）。
    const bool isTail = tailPosition_;
    tailPosition_ = false;
    const bool savedTail = currentTail_;
    currentTail_ = isTail;
    uint32_t begin = code_->here();
    switch (node.kind()) {
        case NodeKind::Identifier:
            compileIdentifier(static_cast<const frontend::Identifier&>(node));
            break;
        case NodeKind::NumericLiteral:
            compileNumericLiteral(
                static_cast<const frontend::NumericLiteral&>(node));
            break;
        case NodeKind::BigIntLiteral:
            compileBigIntLiteral(
                static_cast<const frontend::BigIntLiteral&>(node));
            break;
        case NodeKind::StringLiteral:
            compileStringLiteral(
                static_cast<const frontend::StringLiteral&>(node));
            break;
        case NodeKind::RegExpLiteral:
            compileRegExpLiteral(
                static_cast<const frontend::RegExpLiteral&>(node));
            break;
        case NodeKind::BooleanLiteral:
            compileBooleanLiteral(
                static_cast<const frontend::BooleanLiteral&>(node));
            break;
        case NodeKind::NullLiteral:
            compileNullLiteral(static_cast<const frontend::NullLiteral&>(node));
            break;
        case NodeKind::BinaryExpression:
            compileBinaryExpression(
                static_cast<const frontend::BinaryExpression&>(node));
            break;
        case NodeKind::UnaryExpression:
            compileUnaryExpression(
                static_cast<const frontend::UnaryExpression&>(node));
            break;
        case NodeKind::LogicalExpression:
            compileLogicalExpression(
                static_cast<const frontend::LogicalExpression&>(node));
            break;
        case NodeKind::ConditionalExpression:
            compileConditionalExpression(
                static_cast<const frontend::ConditionalExpression&>(node));
            break;
        case NodeKind::SequenceExpression:
            compileSequenceExpression(
                static_cast<const frontend::SequenceExpression&>(node));
            break;
        case NodeKind::FunctionExpression:
            compileFunctionExpression(
                static_cast<const frontend::FunctionExpression&>(node));
            break;
        case NodeKind::ArrowFunctionExpression:
            compileArrowFunctionExpression(
                static_cast<const frontend::ArrowFunctionExpression&>(node));
            break;
        case NodeKind::CallExpression:
            compileCallExpression(
                static_cast<const frontend::CallExpression&>(node));
            break;
        case NodeKind::NewExpression:
            compileNewExpression(
                static_cast<const frontend::NewExpression&>(node));
            break;
        case NodeKind::MetaProperty:
            compileMetaProperty(
                static_cast<const frontend::MetaProperty&>(node));
            break;
        case NodeKind::ImportExpression:
            compileImportExpression(
                static_cast<const frontend::ImportExpression&>(node));
            break;
        case NodeKind::TemplateLiteral:
            compileTemplateLiteral(
                static_cast<const frontend::TemplateLiteral&>(node));
            break;
        case NodeKind::TaggedTemplateExpression:
            compileTaggedTemplateExpression(
                static_cast<const frontend::TaggedTemplateExpression&>(node));
            break;
        case NodeKind::MemberExpression:
            compileMemberExpression(
                static_cast<const frontend::MemberExpression&>(node));
            break;
        case NodeKind::ChainExpression:
            compileChainExpression(
                static_cast<const frontend::ChainExpression&>(node));
            break;
        case NodeKind::ClassExpression:
            compileClassExpression(
                static_cast<const frontend::ClassExpression&>(node));
            break;
        case NodeKind::ObjectExpression:
            compileObjectExpression(
                static_cast<const frontend::ObjectExpression&>(node));
            break;
        case NodeKind::ArrayExpression:
            compileArrayExpression(
                static_cast<const frontend::ArrayExpression&>(node));
            break;
        case NodeKind::ThisExpression:
            compileThisExpression(
                static_cast<const frontend::ThisExpression&>(node));
            break;
        case NodeKind::YieldExpression:
            compileYieldExpression(
                static_cast<const frontend::YieldExpression&>(node));
            break;
        case NodeKind::AwaitExpression:
            compileAwaitExpression(
                static_cast<const frontend::AwaitExpression&>(node));
            break;
        case NodeKind::AssignmentExpression:
            compileAssignmentExpression(
                static_cast<const frontend::AssignmentExpression&>(node));
            break;
        case NodeKind::UpdateExpression:
            compileUpdateExpression(
                static_cast<const frontend::UpdateExpression&>(node));
            break;
        case NodeKind::SuperExpression:
            error(node, "compiler: super is not supported");
            code_->pushUndefined();
            break;
        default:
            error(node, "compiler: unsupported expression node kind " +
                            std::to_string(static_cast<int>(node.kind())));
            // 保持“表达式留下一个值”的栈契约，便于诊断后续指令。
            code_->pushUndefined();
            break;
    }
    currentTail_ = savedTail;
    mapNode(node, begin);
}

bool Compiler::isAnonymousFunctionDefinition(const frontend::Node& node) {
    switch (node.kind()) {
        case NodeKind::FunctionExpression:
            return static_cast<const frontend::FunctionExpression&>(node).id ==
                   nullptr;
        case NodeKind::ArrowFunctionExpression:
            return true;
        case NodeKind::ClassExpression:
            return static_cast<const frontend::ClassExpression&>(node).id ==
                   nullptr;
        default:
            return false;
    }
}

void Compiler::compileNamedExpression(const frontend::Node& node,
                                      std::string_view name) {
    if (node.kind() == NodeKind::ClassExpression) {
        // 匿名 class 的推断名须在静态字段初始化前生效，故传入编译入口；
        // 具名 class 不参与推断。class 可能有静态 name 方法占用自有
        // "name"，用 setFuncNameIfAbsent 不覆盖。
        const auto& cls = static_cast<const frontend::ClassExpression&>(node);
        const bool infer = cls.id == nullptr && !name.empty();
        compileClassExpression(cls, infer ? name : std::string_view{});
        return;
    }
    compileExpression(node);
    if (name.empty() || !isAnonymousFunctionDefinition(node)) return;
    code_->setFuncName(name);
}

void Compiler::compileNamedExpressionForKey(const frontend::Node& node,
                                            std::string_view prefix) {
    compileExpression(node);
    if (!isAnonymousFunctionDefinition(node)) return;
    code_->setFuncNameFromKey(prefix);
}

std::string Compiler::staticKeyName(const frontend::Node* key) {
    if (!key) return {};
    switch (key->kind()) {
        case NodeKind::Identifier:
            return static_cast<const frontend::Identifier&>(*key).name;
        case NodeKind::StringLiteral:
            return static_cast<const frontend::StringLiteral&>(*key).value;
        default:
            return {};
    }
}

// —— 语句 ——

bool Compiler::blockNeedsOwnScope(const frontend::NodeList& body) {
    for (const frontend::NodePtr& statement : body) {
        if (!statement) continue;
        const frontend::Node* declaration = declarationOf(*statement);
        if (declaration == nullptr) continue;
        switch (declaration->kind()) {
            case frontend::NodeKind::VariableDeclaration: {
                const auto& variable =
                    static_cast<const frontend::VariableDeclaration&>(
                        *declaration);
                if (variable.variableKind != frontend::VariableKind::Var) {
                    return true;
                }
                break;
            }
            case frontend::NodeKind::ClassDeclaration:
            case frontend::NodeKind::FunctionDeclaration:
                return true;
            default:
                break;
        }
    }
    return false;
}

void Compiler::compileBlockStatement(const frontend::BlockStatement& node) {
    // 无直接词法声明的块（如循环体 `{ s = s + 1; }`）不需要独立作用域：
    // 每轮迭代省一次 Scope 分配/销毁。var 声明提升到函数作用域，不受影响。
    // with 体内例外：解构等编译器临时绑定若定义在 WithScope 上，标识符查找会
    // 先查询 with 对象（可观测的 has trap），必须保留一层块作用域遮蔽。
    const bool needsScope = withDepth_ > 0 || blockNeedsOwnScope(node.body);
    // 块级槽位（ADR-070 Phase 2）：仅当该块有静态布局时启用，运行期以同一
    // NodeId 标记作用域，槽位指令据此定位。
    const sema::BlockLayout* blockLayout = nullptr;
    if (needsScope && slotOps_ && withDepth_ == 0) {
        blockLayout = sema_.annotations.get<sema::BlockLayout>(node.id());
    }
    if (blockLayout != nullptr) {
        code_->pushLexScope(node.id(), blockLayout->slotCount);
    } else if (needsScope) {
        code_->pushScope();
    }
    const sema::BlockLayout* savedBlockLayout = blockLayout_;
    const frontend::NodeId savedBlockScopeId = blockScopeId_;
    blockLayout_ = blockLayout;
    blockScopeId_ = blockLayout != nullptr ? node.id() : 0;
    hoistScope(node.body, false, true);
    for (const frontend::NodePtr& statement : node.body) {
        if (statement) compileStatement(*statement);
    }
    blockLayout_ = savedBlockLayout;
    blockScopeId_ = savedBlockScopeId;
    if (needsScope) code_->popScope();
}

void Compiler::compileExpressionStatement(
    const frontend::ExpressionStatement& node) {
    if (!node.expression) return;
    compileExpression(*node.expression);
    if (evalCompletion_) {
        code_->dup();
        code_->store(kEvalCompletion);
    }
    code_->pop();
}

void Compiler::compileReturnStatement(const frontend::ReturnStatement& node) {
    if (node.argument) {
        // 尾调用（§15.10.1）：return 的参数整体处于尾位置，由复合表达式
        // （逗号末项/条件分支/逻辑右侧/标签模板 tag）继续向内传播。
        // 待执行 finally / for-of close 时调用不在尾位置。
        // 只有函数体内的 return 才可能是尾调用（脚本/模块顶层无 return）。
        tailPosition_ = functionDepth_ > 0 && tailUnsafeDepth_ == 0;
        compileExpression(*node.argument);
        tailPosition_ = false;
        // async generator 的 `return expr` 在语句处 Await（§13.10.1 步骤 3）；
        // 隐式完成与 `return;` 不经过 Await。
        if (asyncGeneratorBody_) code_->awaitValue();
    } else {
        code_->pushUndefined();
    }
    code_->ret();
}

void Compiler::compileIfStatement(const frontend::IfStatement& node) {
    if (!node.test) return;
    std::string completionSlot;
    uint32_t tryBeginPc = 0;
    if (evalCompletion_) {
        completionSlot = newCompletionSlot("*eval-if-");
        emitDefineCompletionSlot(completionSlot);
        emitSaveCompletion(completionSlot);
        // IfStatement 返回 UpdateEmpty(branch, undefined)：分支的 abrupt
        // 完成若携带 EMPTY（如 break），跨出 if 时归一化为 undefined。
        tryBeginPc = code_->tryBegin();
    }
    compileExpression(*node.test);
    uint32_t toElse = code_->jfalse();
    auto compileBranch = [&](const frontend::NodePtr& branch) {
        if (!branch) return;
        // Annex B.3.3：if 子句中的函数声明按合成块处理。
        if (!strict_ && branch->kind() == NodeKind::FunctionDeclaration) {
            compileAnnexBFunction(
                static_cast<const frontend::FunctionDeclaration&>(*branch),
                true);
            return;
        }
        compileStatement(*branch);
    };
    compileBranch(node.consequent);
    if (node.alternate) {
        uint32_t toEnd = code_->jmp();
        code_->patchU32(toElse + 2, code_->here());
        compileBranch(node.alternate);
        code_->patchU32(toEnd + 2, code_->here());
    } else {
        code_->patchU32(toElse + 2, code_->here());
    }
    if (evalCompletion_) {
        emitCompletionToUndefined();
        code_->tryBodyEnd();
        uint32_t tryEnd = code_->here();
        code_->patchU32(tryBeginPc + 2, 0);
        code_->patchU32(tryBeginPc + 6, 0);
        code_->patchU32(tryBeginPc + 10, tryEnd);
        emitMergeCompletion(completionSlot);
    }
}

void Compiler::compileForStatement(
    const frontend::ForStatement& node,
    const std::vector<std::string>& labels) {
    // for 的 let/const 初始化器不在外层提升：在循环作用域内直接建槽。
    const frontend::VariableDeclaration* lexicalInit = nullptr;
    if (node.init && node.init->kind() == NodeKind::VariableDeclaration) {
        const auto& declaration =
            static_cast<const frontend::VariableDeclaration&>(*node.init);
        if (declaration.variableKind != frontend::VariableKind::Var) {
            lexicalInit = &declaration;
        }
    }

    std::string outerSlot;
    std::string loopSlot;
    if (evalCompletion_) {
        outerSlot = newCompletionSlot("*eval-loop-outer-");
        loopSlot = newCompletionSlot("*eval-loop-v-");
        emitDefineCompletionSlot(outerSlot);
        emitDefineCompletionSlot(loopSlot);
        emitSaveCompletion(outerSlot);
        code_->pushUndefined();
        code_->store(loopSlot);
    }

    // 循环作用域只承载 let/const 槽位与逐迭代环境；var 循环没有需要
    // 锚定的绑定，不再建空作用域（匿名临时值本就不是 GC 根）。
    std::vector<std::string> iterationNames;
    if (lexicalInit != nullptr) {
        for (const NodePtr& declarator : lexicalInit->declarations) {
            if (!declarator ||
                declarator->kind() != NodeKind::VariableDeclarator) {
                continue;
            }
            const auto& decl =
                static_cast<const frontend::VariableDeclarator&>(*declarator);
            if (decl.id && decl.id->kind() == NodeKind::Identifier) {
                iterationNames.push_back(
                    static_cast<const frontend::Identifier&>(*decl.id).name);
            }
        }
    }
    const bool hasLexical = lexicalInit != nullptr;
    // 逐迭代环境仅在绑定可被闭包观察时需要（sema 标注）；缺标注时保守保留。
    const sema::ForIterationEnv* iterationInfo =
        sema_.annotations.get<sema::ForIterationEnv>(node.id());
    const bool perIteration =
        hasLexical && (iterationInfo == nullptr || iterationInfo->needed);
    // 循环作用域槽位化（ADR-070 Phase 2 for-let）：有静态布局时用 NodeId
    // 标记运行期作用域；逐迭代子作用域在 VM 侧复制同一布局的槽位。
    const sema::BlockLayout* blockLayout = nullptr;
    if (hasLexical && slotOps_) {
        blockLayout = sema_.annotations.get<sema::BlockLayout>(node.id());
    }
    if (hasLexical) {
        if (blockLayout != nullptr) {
            code_->pushLexScope(node.id(), blockLayout->slotCount);
        } else {
            code_->pushScope();
        }
    }
    const sema::BlockLayout* savedBlockLayout = blockLayout_;
    const frontend::NodeId savedBlockScopeId = blockScopeId_;
    if (hasLexical) {
        // 无论是否有静态布局都要切换编译期块状态：无布局时置空，避免循环
        // 内声明误用外层块的布局槽位。
        blockLayout_ = blockLayout;
        blockScopeId_ = blockLayout != nullptr ? node.id() : 0;
    }

    if (node.init) {
        if (node.init->kind() != NodeKind::VariableDeclaration) {
            compileExpression(*node.init);
            code_->pop();
        } else if (lexicalInit == nullptr) {
            compileVariableDeclaration(
                static_cast<const frontend::VariableDeclaration&>(*node.init));
        } else {
            bool mutableBinding =
                lexicalInit->variableKind == frontend::VariableKind::Let;
            // 先为所有绑定建 TDZ 槽：初始化器求值期间（含后续 declarator）
            // 这些名字必须可见但不可读（ES2024 §14.7.1）。
            for (const NodePtr& declarator : lexicalInit->declarations) {
                if (!declarator ||
                    declarator->kind() != NodeKind::VariableDeclarator) {
                    continue;
                }
                const auto& decl = static_cast<const frontend::VariableDeclarator&>(
                    *declarator);
                if (!decl.id) continue;
                std::vector<std::string> names;
                collectPatternNames(*decl.id, names);
                for (const std::string& name : names) {
                    code_->pushUninitialized();
                    if (!emitBlockDefineFromStack(name, mutableBinding, false,
                                                  false)) {
                        code_->define(name, mutableBinding, false);
                    }
                }
            }
            for (const NodePtr& declarator : lexicalInit->declarations) {
                if (!declarator ||
                    declarator->kind() != NodeKind::VariableDeclarator) {
                    continue;
                }
                const auto& decl = static_cast<const frontend::VariableDeclarator&>(
                    *declarator);
                if (!decl.id) continue;
                if (decl.init) {
                    if (decl.id->kind() == NodeKind::Identifier) {
                        compileNamedExpression(
                            *decl.init,
                            static_cast<const frontend::Identifier&>(*decl.id)
                                .name);
                    } else {
                        compileExpression(*decl.init);
                    }
                } else {
                    code_->pushUndefined();
                }
                compileBindingPattern(*decl.id, true, 0);
            }
        }
    }

    std::vector<std::string> effective = labels;
    if (effective.empty()) effective.push_back("");
    const uint32_t loopValueName =
        evalCompletion_ ? code_->addString(loopSlot) : UINT32_MAX;

    {
        // 逐迭代环境：循环作用域持有 let/const 槽；每次迭代复制到子作用域，
        // 闭包捕获的是该迭代的子作用域，迭代结束后写回循环作用域。
        // 绑定未被闭包捕获时复用循环作用域，省掉每轮两次 Scope 分配。
        uint32_t loop = code_->here();
        if (perIteration) code_->iterationEnv(iterationNames);
        // label 帧指向本次迭代作用域：continue 不会提前弹掉它。
        std::vector<uint32_t> pushes;
        for (const std::string& label : effective) {
            pushes.push_back(code_->pushLabel(label, 0, 0, loopValueName));
        }

        uint32_t toEnd = 0;
        if (node.test) {
            compileExpression(*node.test);
            toEnd = code_->jfalse();
        }
        if (evalCompletion_) emitClearCompletion();
        if (node.body) compileStatement(*node.body);
        if (evalCompletion_) emitUpdateLoopValue(loopSlot);

        // continue 目标是 update；先清理本次迭代的 label 帧，再写回并弹出作用域。
        uint32_t updatePc = code_->here();
        for (uint32_t push : pushes) code_->patchU32(push + 6, updatePc);
        for (auto it = effective.rbegin(); it != effective.rend(); ++it) {
            code_->popLabelIfTop(*it);
        }
        if (perIteration) code_->commitIterationEnv(iterationNames);
        // update 直接在当前作用域执行：临时值匿名，不进入作用域根。
        if (node.update) {
            compileExpression(*node.update);
            code_->pop();
        }
        code_->jmp(loop);

        // 正常退出：清理 label、迭代作用域（仅词法循环）与循环作用域。
        uint32_t exitPc = code_->here();
        if (toEnd != 0) code_->patchU32(toEnd + 2, exitPc);
        for (auto it = effective.rbegin(); it != effective.rend(); ++it) {
            code_->popLabelIfTop(*it);
        }
        if (hasLexical) {
            if (perIteration) code_->popScope();  // 迭代作用域
            code_->popScope();                    // 循环作用域
        }
        uint32_t done = code_->jmp();

        // break 已由 VM 回退到本次迭代作用域，只需弹剩余作用域。
        uint32_t breakTarget = code_->here();
        if (hasLexical) {
            if (perIteration) code_->popScope();
            code_->popScope();
        }
        code_->patchU32(done + 2, code_->here());
        for (uint32_t push : pushes) code_->patchU32(push + 10, breakTarget);
        if (evalCompletion_) {
            emitLoopEnd(loopSlot);
            emitMergeCompletion(outerSlot);
        }
        blockLayout_ = savedBlockLayout;
        blockScopeId_ = savedBlockScopeId;
        return;
    }
}

void Compiler::compileForTarget(const frontend::NodePtr& left,
                                std::string_view tempName) {
    // 前置条件：栈顶是本次迭代的值。
    if (!left) {
        error(program_, "compiler: for-in/of missing binding target");
        code_->pop();
        return;
    }
    if (left->kind() == NodeKind::CallExpression) {
        // Annex B web-compat：先求值调用，再抛 ReferenceError。
        code_->pop();  // 丢弃本次迭代值
        compileExpression(*left);
        code_->pop();
        code_->throwReferenceError(
            "Invalid left-hand side in for-in/of loop");
        return;
    }
    if (left->kind() == NodeKind::VariableDeclaration) {
        const auto& declaration =
            static_cast<const frontend::VariableDeclaration&>(*left);
        const frontend::NodePtr* target = nullptr;
        for (const frontend::NodePtr& declarator : declaration.declarations) {
            if (declarator &&
                declarator->kind() == NodeKind::VariableDeclarator) {
                target = &static_cast<const frontend::VariableDeclarator&>(
                             *declarator)
                             .id;
                break;
            }
        }
        if (target == nullptr || !*target) {
            error(*left, "compiler: for-in/of missing binding target");
            code_->pop();
            return;
        }
        const frontend::Node& pattern = **target;
        if (pattern.kind() == NodeKind::Identifier) {
            const std::string& name =
                static_cast<const frontend::Identifier&>(pattern).name;
            const bool mutableBinding =
                declaration.variableKind == frontend::VariableKind::Let;
            if (declaration.variableKind == frontend::VariableKind::Var) {
                code_->store(name);
            } else if (!emitBlockDefineFromStack(name, mutableBinding, true,
                                                 false)) {
                code_->define(name, mutableBinding);
            }
            return;
        }
        if (pattern.kind() == NodeKind::ArrayPattern ||
            pattern.kind() == NodeKind::ObjectPattern) {
            // var 的名字已在函数/模块作用域提升；let/const 在当前迭代作用域建槽。
            if (declaration.variableKind != frontend::VariableKind::Var) {
                const bool mutableBinding =
                    declaration.variableKind == frontend::VariableKind::Let;
                std::vector<std::string> names;
                collectPatternNames(pattern, names);
                for (const std::string& name : names) {
                    code_->pushUninitialized();
                    if (!emitBlockDefineFromStack(name, mutableBinding, false,
                                                  false)) {
                        code_->define(name, mutableBinding, false);
                    }
                }
                // 解构临时槽位放在独立子作用域，避免下一轮重复 define。
                code_->pushScope();
                compileBindingPattern(pattern, true, 0);
                code_->popScope();
            } else {
                code_->pushScope();
                compileBindingPattern(pattern, false, 0);
                code_->popScope();
            }
            return;
        }
        error(*left, "compiler: unsupported for-in/of binding pattern");
        code_->pop();
        return;
    }
    if (left->kind() == NodeKind::ArrayPattern ||
        left->kind() == NodeKind::ObjectPattern) {
        code_->pushScope();
        compileBindingPattern(*left, false, 0);
        code_->popScope();
        return;
    }
    if (left->kind() == NodeKind::Identifier) {
        code_->store(static_cast<const frontend::Identifier&>(*left).name);
        return;
    }
    if (left->kind() == NodeKind::MemberExpression) {
        const auto& member =
            static_cast<const frontend::MemberExpression&>(*left);
        if (member.optional) {
            error(*left, "compiler: optional chaining not supported");
            code_->pop();
            return;
        }
        if (!member.object) {
            error(*left, "compiler: for-in/of target missing object");
            code_->pop();
            return;
        }
        code_->store(tempName);
        compileExpression(*member.object);
        if (member.property &&
            member.property->kind() == NodeKind::PrivateIdentifier) {
            const std::string& name =
                static_cast<const frontend::PrivateIdentifier&>(*member.property)
                    .name;
            const PrivateInfo* info = findPrivateInfo(name);
            if (info == nullptr) {
                error(*left, "compiler: undeclared private name #" + name);
                code_->pop();
                return;
            }
            code_->load(tempName);
            if (info->field) {
                code_->setPrivateField(name);
            } else {
                code_->setPrivateSetter(name);
            }
            code_->pop();
            return;
        }
        compileMemberKey(member);
        code_->load(tempName);
        code_->setProp();
        code_->pop();
        return;
    }
    error(*left, "compiler: unsupported for-in/of binding target");
    code_->pop();
}

void Compiler::compileForInStatement(
    const frontend::ForInStatement& node,
    const std::vector<std::string>& labels) {
    if (!node.right) {
        error(node, "compiler: for-in missing right-hand side");
        return;
    }

    const frontend::VariableDeclaration* declaration = nullptr;
    if (node.left && node.left->kind() == NodeKind::VariableDeclaration) {
        declaration = &static_cast<const frontend::VariableDeclaration&>(
            *node.left);
    }
    bool lexical = declaration != nullptr &&
                   declaration->variableKind != frontend::VariableKind::Var;
    // 逐迭代作用域槽位化（ADR-070 Phase 2）：RHS 的 TDZ 环境与每轮迭代
    // 作用域都用同一 NodeId 标记，绑定按静态槽位定义。
    const sema::BlockLayout* blockLayout = nullptr;
    if (lexical && slotOps_) {
        blockLayout = sema_.annotations.get<sema::BlockLayout>(node.id());
    }

    std::vector<std::string> effective = labels;
    if (effective.empty()) effective.push_back("");

    std::string outerSlot;
    std::string loopSlot;
    if (evalCompletion_) {
        outerSlot = newCompletionSlot("*eval-loop-outer-");
        loopSlot = newCompletionSlot("*eval-loop-v-");
        emitDefineCompletionSlot(outerSlot);
        emitDefineCompletionSlot(loopSlot);
        emitSaveCompletion(outerSlot);
        code_->pushUndefined();
        code_->store(loopSlot);
    }
    const uint32_t loopValueName =
        evalCompletion_ ? code_->addString(loopSlot) : UINT32_MAX;

    code_->pushScope();
    code_->pushUndefined();
    code_->define(kForKeys);
    code_->pushUndefined();
    code_->define(kForIndex);
    code_->pushUndefined();
    code_->define(kForValue);
    code_->pushUndefined();
    code_->define(kForOwner);

    // ForIn/OfHeadEvaluation：BoundNames 先建 TDZ 环境，RHS 在其中求值
    // （ES2024 §14.7.5.12 步骤 2）。
    const sema::BlockLayout* savedBlockLayout = blockLayout_;
    const frontend::NodeId savedBlockScopeId = blockScopeId_;
    if (lexical) {
        if (blockLayout != nullptr) {
            code_->pushLexScope(node.id(), blockLayout->slotCount);
        } else {
            code_->pushScope();
        }
        blockLayout_ = blockLayout;
        blockScopeId_ = blockLayout != nullptr ? node.id() : 0;
        const bool mutableBinding =
            declaration->variableKind == frontend::VariableKind::Let;
        for (const frontend::NodePtr& declarator : declaration->declarations) {
            if (!declarator) continue;
            const auto& entry =
                static_cast<const frontend::VariableDeclarator&>(*declarator);
            std::vector<std::string> names;
            if (entry.id) collectPatternNames(*entry.id, names);
            for (const std::string& name : names) {
                code_->pushUninitialized();
                if (!emitBlockDefineFromStack(name, mutableBinding, false,
                                              false)) {
                    code_->define(name, mutableBinding, false);
                }
            }
        }
    }
    // Annex B B.3.6：sloppy `for (var x = init in obj)` 的初始化器在 RHS
    // 之前求值一次，并初始化 var 绑定（后续每轮迭代会覆盖它）。
    if (!lexical && declaration != nullptr) {
        for (const frontend::NodePtr& declarator : declaration->declarations) {
            if (!declarator) continue;
            const auto& entry =
                static_cast<const frontend::VariableDeclarator&>(*declarator);
            if (!entry.init || !entry.id ||
                entry.id->kind() != NodeKind::Identifier) {
                continue;
            }
            const std::string& name =
                static_cast<const frontend::Identifier&>(*entry.id).name;
            compileNamedExpression(*entry.init, name);
            code_->store(name);
        }
    }
    compileExpression(*node.right);
    if (lexical) {
        blockLayout_ = savedBlockLayout;
        blockScopeId_ = savedBlockScopeId;
        code_->popScope();
    }
    code_->forInKeys();
    code_->store(kForKeys);
    code_->push(0.0);
    code_->store(kForIndex);

    std::vector<uint32_t> pushes;
    for (const std::string& label : effective) {
        pushes.push_back(code_->pushLabel(label, 0, 0, loopValueName));
    }
    uint32_t loop = code_->here();

    // index < keys.length
    code_->load(kForIndex);
    code_->load(kForKeys);
    code_->push("length");
    code_->getProp();
    code_->lt();
    uint32_t toEnd = code_->jfalse();

    // owner = entries[index]; key = entries[index + 1]
    code_->load(kForKeys);
    code_->load(kForIndex);
    code_->getProp();
    code_->store(kForOwner);
    code_->load(kForKeys);
    code_->load(kForIndex);
    code_->push(1.0);
    code_->add();
    code_->getProp();
    code_->store(kForValue);

    // 处理时重新检查：属性可能已被删除或改为非 enumerable。
    code_->load(kForOwner);
    code_->load(kForValue);
    code_->isEnumerableOwn();
    uint32_t toSkip = code_->jfalse();

    if (lexical) {
        if (blockLayout != nullptr) {
            code_->pushLexScope(node.id(), blockLayout->slotCount);
        } else {
            code_->pushScope();
        }
        blockLayout_ = blockLayout;
        blockScopeId_ = blockLayout != nullptr ? node.id() : 0;
    }
    code_->load(kForValue);
    compileForTarget(node.left, kForValue);
    if (evalCompletion_) emitClearCompletion();
    if (node.body) compileStatement(*node.body);
    if (evalCompletion_) emitUpdateLoopValue(loopSlot);
    if (lexical) {
        blockLayout_ = savedBlockLayout;
        blockScopeId_ = savedBlockScopeId;
        code_->popScope();
    }

    uint32_t skipPc = code_->here();
    code_->patchU32(toSkip + 2, skipPc);
    // continue 跳到索引递增处（不是循环条件），否则会重复处理同一个键。
    for (uint32_t push : pushes) code_->patchU32(push + 6, skipPc);
    code_->load(kForIndex);
    code_->push(2.0);
    code_->add();
    code_->store(kForIndex);
    code_->jmp(loop);

    uint32_t exitPc = code_->here();
    code_->patchU32(toEnd + 2, exitPc);
    for (auto it = effective.rbegin(); it != effective.rend(); ++it) {
        code_->popLabel(*it);
    }
    // break 已由 VM 回退到循环作用域，只需跳过 pop_label；循环作用域仍须
    // 由随后的 pop_scope 清理（与 switch 一致）。
    uint32_t breakTarget = code_->here();
    code_->popScope();
    for (uint32_t push : pushes) code_->patchU32(push + 10, breakTarget);
    if (evalCompletion_) {
        emitLoopEnd(loopSlot);
        emitMergeCompletion(outerSlot);
    }
}

void Compiler::compileForOfStatement(
    const frontend::ForOfStatement& node,
    const std::vector<std::string>& labels) {
    if (!node.right) {
        error(node, "compiler: for-of missing right-hand side");
        return;
    }

    const frontend::VariableDeclaration* declaration = nullptr;
    if (node.left && node.left->kind() == NodeKind::VariableDeclaration) {
        declaration = &static_cast<const frontend::VariableDeclaration&>(
            *node.left);
    }
    bool lexical = declaration != nullptr &&
                   declaration->variableKind != frontend::VariableKind::Var;
    const sema::BlockLayout* blockLayout = nullptr;
    if (lexical && slotOps_) {
        blockLayout = sema_.annotations.get<sema::BlockLayout>(node.id());
    }

    std::vector<std::string> effective = labels;
    if (effective.empty()) effective.push_back("");

    std::string outerSlot;
    std::string loopSlot;
    if (evalCompletion_) {
        outerSlot = newCompletionSlot("*eval-loop-outer-");
        loopSlot = newCompletionSlot("*eval-loop-v-");
        emitDefineCompletionSlot(outerSlot);
        emitDefineCompletionSlot(loopSlot);
        emitSaveCompletion(outerSlot);
        code_->pushUndefined();
        code_->store(loopSlot);
    }
    const uint32_t loopValueName =
        evalCompletion_ ? code_->addString(loopSlot) : UINT32_MAX;

    code_->pushScope();
    code_->pushUndefined();
    code_->define(kForIterator);
    code_->pushUndefined();
    code_->define(kForNext);
    code_->pushUndefined();
    code_->define(kForResult);
    code_->pushUndefined();
    code_->define(kForValue);
    code_->pushUndefined();
    code_->define(kForDone);
    code_->pushUndefined();
    code_->define(kForSkipClose);

    // ForIn/OfHeadEvaluation：BoundNames 先建 TDZ 环境，RHS 在其中求值
    // （ES2024 §14.7.5.12 步骤 2）。
    const sema::BlockLayout* savedBlockLayout = blockLayout_;
    const frontend::NodeId savedBlockScopeId = blockScopeId_;
    if (lexical) {
        if (blockLayout != nullptr) {
            code_->pushLexScope(node.id(), blockLayout->slotCount);
        } else {
            code_->pushScope();
        }
        blockLayout_ = blockLayout;
        blockScopeId_ = blockLayout != nullptr ? node.id() : 0;
        const bool mutableBinding =
            declaration->variableKind == frontend::VariableKind::Let;
        for (const frontend::NodePtr& declarator : declaration->declarations) {
            if (!declarator) continue;
            const auto& entry =
                static_cast<const frontend::VariableDeclarator&>(*declarator);
            std::vector<std::string> names;
            if (entry.id) collectPatternNames(*entry.id, names);
            for (const std::string& name : names) {
                code_->pushUninitialized();
                if (!emitBlockDefineFromStack(name, mutableBinding, false,
                                              false)) {
                    code_->define(name, mutableBinding, false);
                }
            }
        }
    }
    compileExpression(*node.right);
    if (lexical) {
        blockLayout_ = savedBlockLayout;
        blockScopeId_ = savedBlockScopeId;
        code_->popScope();
    }
    if (node.await) {
        if (functionDepth_ == 0) code_->hasTopLevelAwait = true;
        code_->getAsyncIterator();
    } else {
        code_->getIterator();
    }
    code_->store(kForIterator);
    // GetIterator 在序言缓存 [[NextMethod]]（§7.4.2 步骤 4），循环内不再
    // 重新读取 iterator.next。
    code_->load(kForIterator);
    code_->push("next");
    code_->getProp();
    code_->store(kForNext);
    code_->pushBoolean(false);
    code_->store(kForDone);

    // try/finally：非正常完成（break/return/throw）时 IteratorClose。
    // 内部实现帧：跨出时不把 break/continue 的 EMPTY 完成值归一化为
    // undefined（该归一化只属于用户 try 语句）。
    uint32_t tryBeginPc = code_->tryBeginInternal();
    std::vector<uint32_t> pushes;
    for (const std::string& label : effective) {
        pushes.push_back(code_->pushLabel(label, 0, 0, loopValueName));
    }
    uint32_t loop = code_->here();
    for (uint32_t push : pushes) code_->patchU32(push + 6, loop);

    // next()/value 取值的 abrupt completion 直接返回，不 IteratorClose；
    // 只有赋值与循环体异常才关闭（§14.7.5.13）。
    code_->pushBoolean(true);
    code_->store(kForSkipClose);
    code_->load(kForIterator);
    code_->load(kForNext);
    code_->iteratorNextCached();
    if (node.await) code_->awaitValue();
    code_->store(kForResult);

    code_->load(kForResult);
    code_->push("done");
    code_->getProp();
    uint32_t toNotDone = code_->jfalse();

    // done：标记正常完成并跳到出口（不 close）。
    code_->pushBoolean(true);
    code_->store(kForDone);
    uint32_t toExit = code_->jmp();

    uint32_t notDone = code_->here();
    code_->patchU32(toNotDone + 2, notDone);
    code_->load(kForResult);
    code_->push("value");
    code_->getProp();
    code_->store(kForValue);
    code_->pushBoolean(false);
    code_->store(kForSkipClose);

    if (lexical) {
        if (blockLayout != nullptr) {
            code_->pushLexScope(node.id(), blockLayout->slotCount);
        } else {
            code_->pushScope();
        }
        blockLayout_ = blockLayout;
        blockScopeId_ = blockLayout != nullptr ? node.id() : 0;
    }
    code_->load(kForValue);
    compileForTarget(node.left, kForValue);
    if (evalCompletion_) emitClearCompletion();
    // for-of 的 return 之后仍须 IteratorClose，调用不在尾位置。
    ++tailUnsafeDepth_;
    if (node.body) compileStatement(*node.body);
    --tailUnsafeDepth_;
    if (evalCompletion_) emitUpdateLoopValue(loopSlot);
    if (lexical) {
        blockLayout_ = savedBlockLayout;
        blockScopeId_ = savedBlockScopeId;
        code_->popScope();
    }
    code_->jmp(loop);

    uint32_t exitPc = code_->here();
    code_->patchU32(toExit + 2, exitPc);
    for (auto it = effective.rbegin(); it != effective.rend(); ++it) {
        code_->popLabelIfTop(*it);
    }
    uint32_t breakTarget = code_->here();
    for (uint32_t push : pushes) code_->patchU32(push + 10, breakTarget);
    code_->tryBodyEnd();

    uint32_t finallyStart = code_->here();
    code_->load(kForDone);
    uint32_t toSkipClose = code_->jtrue();
    code_->load(kForSkipClose);
    uint32_t toSkipClose2 = code_->jtrue();
    code_->load(kForIterator);
    if (node.await) {
        // AsyncIteratorClose：调用 return 并 Await 其结果（§7.4.7）。
        code_->asyncIteratorClose();
        code_->awaitValue();
        code_->pop();
    } else {
        code_->iteratorClose();
    }
    uint32_t skipClose = code_->here();
    code_->patchU32(toSkipClose + 2, skipClose);
    code_->patchU32(toSkipClose2 + 2, skipClose);
    code_->finallyEnd();

    uint32_t tryEnd = code_->here();
    code_->patchU32(tryBeginPc + 2, 0);
    code_->patchU32(tryBeginPc + 6, finallyStart);
    code_->patchU32(tryBeginPc + 10, tryEnd);
    if (evalCompletion_) {
        emitLoopEnd(loopSlot);
        emitMergeCompletion(outerSlot);
    }

    code_->popScope();
}

void Compiler::compileSwitchStatement(
    const frontend::SwitchStatement& node,
    const std::vector<std::string>& labels) {
    if (!node.discriminant) {
        error(node, "compiler: switch missing discriminant");
        return;
    }

    std::string outerSlot;
    std::string loopSlot;
    if (evalCompletion_) {
        outerSlot = newCompletionSlot("*eval-loop-outer-");
        loopSlot = newCompletionSlot("*eval-loop-v-");
        emitDefineCompletionSlot(outerSlot);
        emitDefineCompletionSlot(loopSlot);
        emitSaveCompletion(outerSlot);
        // CaseBlockEvaluation：V 从 undefined 开始（不是 EMPTY）。
        code_->pushUndefined();
        code_->store(loopSlot);
    }

    // 判别式在旧的词法环境中求值（§14.12.3 步骤 1-2）。
    compileExpression(*node.discriminant);

    // CaseBlock 共享一个词法作用域：为所有 clause 的 let/const/函数建槽。
    // 与块语句一致，有静态布局时走 NodeId 定位的槽位作用域（ADR-070 Phase 2）。
    const sema::BlockLayout* blockLayout = nullptr;
    if (slotOps_) {
        blockLayout = sema_.annotations.get<sema::BlockLayout>(node.id());
    }
    if (blockLayout != nullptr) {
        code_->pushLexScope(node.id(), blockLayout->slotCount);
    } else {
        code_->pushScope();
    }
    const sema::BlockLayout* savedBlockLayout = blockLayout_;
    const frontend::NodeId savedBlockScopeId = blockScopeId_;
    blockLayout_ = blockLayout;
    blockScopeId_ = blockLayout != nullptr ? node.id() : 0;
    code_->pushUndefined();
    code_->define(kSwitchDisc);
    for (const NodePtr& caseNode : node.cases) {
        if (!caseNode || caseNode->kind() != NodeKind::SwitchCase) continue;
        hoistScope(
            static_cast<const frontend::SwitchCase&>(*caseNode).consequent,
            false, true);
    }
    code_->store(kSwitchDisc);

    std::vector<std::string> effective = labels;
    if (effective.empty()) effective.push_back("");
    std::vector<uint32_t> pushes;
    for (const std::string& label : effective) {
        pushes.push_back(code_->pushLabel(label, 0, 0));
    }

    // CaseBlockEvaluation 的 abrupt 完成需 UpdateEmpty(R, V)：用无 catch 的
    // try/finally 包住 case 体，finally 内把 break/continue 的 EMPTY 换成 V。
    uint32_t tryBeginPc = 0;
    if (evalCompletion_) tryBeginPc = code_->tryBegin();

    // 先发射全部 case 测试（default 跳过），匹配后跳到对应 body。
    std::vector<uint32_t> matchJumps(node.cases.size(), 0);
    int defaultIndex = -1;
    for (size_t i = 0; i < node.cases.size(); ++i) {
        const NodePtr& caseNode = node.cases[i];
        if (!caseNode || caseNode->kind() != NodeKind::SwitchCase) continue;
        const auto& switchCase =
            static_cast<const frontend::SwitchCase&>(*caseNode);
        if (!switchCase.test) {
            defaultIndex = static_cast<int>(i);
            continue;
        }
        code_->load(kSwitchDisc);
        compileExpression(*switchCase.test);
        code_->strictEqual();
        matchJumps[i] = code_->jtrue();
    }
    uint32_t noMatch = code_->jmp();

    // 顺序发射 case body，支持 fallthrough。
    std::vector<uint32_t> bodyPc(node.cases.size(), 0);
    for (size_t i = 0; i < node.cases.size(); ++i) {
        bodyPc[i] = code_->here();
        const NodePtr& caseNode = node.cases[i];
        if (!caseNode || caseNode->kind() != NodeKind::SwitchCase) continue;
        const auto& switchCase =
            static_cast<const frontend::SwitchCase&>(*caseNode);
        // 每个 clause 从 EMPTY 开始；正常完成后若非 EMPTY 则更新 V。
        if (evalCompletion_) emitClearCompletion();
        for (const NodePtr& statement : switchCase.consequent) {
            if (statement) compileStatement(*statement);
        }
        if (evalCompletion_) emitUpdateLoopValue(loopSlot);
    }
    uint32_t normalEnd = code_->here();

    for (size_t i = 0; i < matchJumps.size(); ++i) {
        if (matchJumps[i] != 0) code_->patchU32(matchJumps[i] + 2, bodyPc[i]);
    }
    code_->patchU32(noMatch + 2,
                    defaultIndex >= 0 ? bodyPc[static_cast<size_t>(defaultIndex)]
                                      : normalEnd);

    for (auto it = effective.rbegin(); it != effective.rend(); ++it) {
        code_->popLabel(*it);
    }
    if (evalCompletion_) {
        code_->tryBodyEnd();
        uint32_t finallyStart = code_->here();
        code_->updatePendingCompletion(loopSlot);
        code_->finallyEnd();
        uint32_t tryEnd = code_->here();
        code_->patchU32(tryBeginPc + 2, 0);
        code_->patchU32(tryBeginPc + 6, finallyStart);
        code_->patchU32(tryBeginPc + 10, tryEnd);
    }
    // break 已由 VM 回退到 switch 作用域，只需跳过 pop_label 清理作用域。
    uint32_t breakTarget = code_->here();
    if (evalCompletion_) {
        // 有 pending break 时取 break 值（EMPTY 则取 V），否则取 V。
        emitLoopEnd(loopSlot);
        emitMergeCompletion(outerSlot);
    }
    blockLayout_ = savedBlockLayout;
    blockScopeId_ = savedBlockScopeId;
    code_->popScope();
    uint32_t endPc = code_->here();
    for (uint32_t push : pushes) code_->patchU32(push + 10, breakTarget);
    (void)endPc;
}

void Compiler::compileWhileStatement(
    const frontend::WhileStatement& node,
    const std::vector<std::string>& labels) {
    if (!node.test) return;

    std::string outerSlot;
    std::string loopSlot;
    if (evalCompletion_) {
        outerSlot = newCompletionSlot("*eval-loop-outer-");
        loopSlot = newCompletionSlot("*eval-loop-v-");
        emitDefineCompletionSlot(outerSlot);
        emitDefineCompletionSlot(loopSlot);
        emitSaveCompletion(outerSlot);
        code_->pushUndefined();
        code_->store(loopSlot);
    }

    std::vector<std::string> effective = labels;
    if (effective.empty()) effective.push_back("");
    const uint32_t loopValueName =
        evalCompletion_ ? code_->addString(loopSlot) : UINT32_MAX;
    std::vector<uint32_t> pushes;
    for (const std::string& label : effective) {
        pushes.push_back(code_->pushLabel(label, 0, 0, loopValueName));
    }
    // continue/回跳目标在 push_label 之后，避免重复压帧。
    // 不再为每轮迭代建空作用域：匿名临时值本就不是 GC 根，无需靠作用域
    // 销毁收敛；块内 let/const 由块自身的作用域承载。
    uint32_t loop = code_->here();
    for (uint32_t push : pushes) code_->patchU32(push + 6, loop);

    compileExpression(*node.test);
    uint32_t toEnd = code_->jfalse();
    if (evalCompletion_) emitClearCompletion();
    if (node.body) compileStatement(*node.body);
    if (evalCompletion_) emitUpdateLoopValue(loopSlot);
    code_->jmp(loop);

    uint32_t exitPc = code_->here();
    code_->patchU32(toEnd + 2, exitPc);
    for (auto it = effective.rbegin(); it != effective.rend(); ++it) {
        code_->popLabel(*it);
    }
    uint32_t endPc = code_->here();
    for (uint32_t push : pushes) code_->patchU32(push + 10, endPc);
    if (evalCompletion_) {
        emitLoopEnd(loopSlot);
        emitMergeCompletion(outerSlot);
    }
}

void Compiler::compileDoWhileStatement(
    const frontend::DoWhileStatement& node,
    const std::vector<std::string>& labels) {
    if (!node.test) return;

    std::string outerSlot;
    std::string loopSlot;
    if (evalCompletion_) {
        outerSlot = newCompletionSlot("*eval-loop-outer-");
        loopSlot = newCompletionSlot("*eval-loop-v-");
        emitDefineCompletionSlot(outerSlot);
        emitDefineCompletionSlot(loopSlot);
        emitSaveCompletion(outerSlot);
        code_->pushUndefined();
        code_->store(loopSlot);
    }

    std::vector<std::string> effective = labels;
    if (effective.empty()) effective.push_back("");
    const uint32_t loopValueName =
        evalCompletion_ ? code_->addString(loopSlot) : UINT32_MAX;
    std::vector<uint32_t> pushes;
    for (const std::string& label : effective) {
        pushes.push_back(code_->pushLabel(label, 0, 0, loopValueName));
    }
    uint32_t loop = code_->here();
    // body 与 test 不再各包一个逐迭代作用域：匿名临时值本就不是 GC 根。
    if (evalCompletion_) emitClearCompletion();
    if (node.body) compileStatement(*node.body);
    if (evalCompletion_) emitUpdateLoopValue(loopSlot);
    uint32_t testPc = code_->here();
    for (uint32_t push : pushes) code_->patchU32(push + 6, testPc);
    compileExpression(*node.test);
    uint32_t toExit = code_->jfalse();
    code_->jmp(loop);

    uint32_t exitPc = code_->here();
    code_->patchU32(toExit + 2, exitPc);
    for (auto it = effective.rbegin(); it != effective.rend(); ++it) {
        code_->popLabel(*it);
    }
    uint32_t endPc = code_->here();
    for (uint32_t push : pushes) code_->patchU32(push + 10, endPc);
    if (evalCompletion_) {
        emitLoopEnd(loopSlot);
        emitMergeCompletion(outerSlot);
    }
    (void)exitPc;
}

void Compiler::compileLabeledStatement(
    const frontend::LabeledStatement& node) {
    // 收集嵌套标签：a: b: while (...) 共享同一 start/end。
    std::vector<std::string> labels;
    const frontend::Node* body = &node;
    while (body != nullptr && body->kind() == NodeKind::LabeledStatement) {
        const auto& labeled = static_cast<const frontend::LabeledStatement&>(*body);
        labels.push_back(labeled.label);
        body = labeled.body.get();
    }
    if (body == nullptr) return;

    // Annex B.3.3：标签函数声明按 var 语义创建（Sema 已按 var-like 绑定）。
    if (!strict_ && body->kind() == NodeKind::FunctionDeclaration) {
        compileAnnexBFunction(
            static_cast<const frontend::FunctionDeclaration&>(*body), false);
        return;
    }

    if (body->kind() == NodeKind::ForStatement) {
        compileForStatement(
            static_cast<const frontend::ForStatement&>(*body), labels);
        return;
    }
    if (body->kind() == NodeKind::ForInStatement) {
        compileForInStatement(
            static_cast<const frontend::ForInStatement&>(*body), labels);
        return;
    }
    if (body->kind() == NodeKind::ForOfStatement) {
        compileForOfStatement(
            static_cast<const frontend::ForOfStatement&>(*body), labels);
        return;
    }
    if (body->kind() == NodeKind::SwitchStatement) {
        compileSwitchStatement(
            static_cast<const frontend::SwitchStatement&>(*body), labels);
        return;
    }
    if (body->kind() == NodeKind::WhileStatement) {
        compileWhileStatement(
            static_cast<const frontend::WhileStatement&>(*body), labels);
        return;
    }
    if (body->kind() == NodeKind::DoWhileStatement) {
        compileDoWhileStatement(
            static_cast<const frontend::DoWhileStatement&>(*body), labels);
        return;
    }

    // 非循环标签：startPc=0（不可 continue），endPc 为 break 目标。
    std::string outerSlot;
    if (evalCompletion_) {
        outerSlot = newCompletionSlot("*eval-label-");
        emitDefineCompletionSlot(outerSlot);
        emitSaveCompletion(outerSlot);
    }
    std::vector<uint32_t> pushes;
    for (const std::string& label : labels) {
        pushes.push_back(code_->pushLabel(label, 0, 0));
    }
    compileStatement(*body);
    for (auto it = labels.rbegin(); it != labels.rend(); ++it) {
        code_->popLabel(*it);
    }
    uint32_t endPc = code_->here();
    for (uint32_t push : pushes) code_->patchU32(push + 10, endPc);
    if (evalCompletion_) {
        // 匹配 label 的 break 转 NormalCompletion(break 值)，EMPTY 保持 EMPTY；
        // 再由外层 StatementList 的 UpdateEmpty 填入先前值。
        emitLabelledEnd();
        emitMergeCompletion(outerSlot);
    }
}

void Compiler::compileBreakStatement(
    const frontend::BreakStatement& node) {
    if (evalCompletion_) {
        // break 的完成值 = 当前 StatementList 值（UpdateEmpty(break, sl)）。
        // EMPTY 用 Uninitialized 哨兵携带，由消费方（循环/switch/标签）裁决。
        code_->load(kEvalCompletion);
        code_->breakValue(node.label);
        return;
    }
    code_->breakTo(node.label);
}

void Compiler::compileContinueStatement(
    const frontend::ContinueStatement& node) {
    if (evalCompletion_) {
        code_->load(kEvalCompletion);
        code_->continueValue(node.label);
        return;
    }
    code_->continueTo(node.label);
}

void Compiler::compileThrowStatement(const frontend::ThrowStatement& node) {
    if (node.argument) {
        compileExpression(*node.argument);
    } else {
        code_->pushUndefined();
    }
    code_->throwValue();
}

void Compiler::compileWithStatement(const frontend::WithStatement& node) {
    if (!node.object) {
        error(node, "compiler: with missing object");
        return;
    }
    compileExpression(*node.object);
    code_->pushWithScope();
    // WithStatement 返回 UpdateEmpty(C, undefined)：正常路径把 EMPTY 归一为
    // undefined；abrupt 路径借一个无目标的 try 帧做同样的归一化。
    uint32_t tryBeginPc = 0;
    if (evalCompletion_) {
        tryBeginPc = code_->tryBegin();
        emitClearCompletion();
    }
    ++withDepth_;
    if (node.body) compileStatement(*node.body);
    --withDepth_;
    if (evalCompletion_) {
        emitCompletionToUndefined();
        code_->tryBodyEnd();
        uint32_t tryEnd = code_->here();
        code_->patchU32(tryBeginPc + 2, 0);
        code_->patchU32(tryBeginPc + 6, 0);
        code_->patchU32(tryBeginPc + 10, tryEnd);
    }
    code_->popScope();
}

void Compiler::compileTryStatement(const frontend::TryStatement& node) {
    // catch/finally 是 out-of-line 块；出口由 try_body_end/catch_end/finally_end
    // 产生 Interrupt，VM 负责跳转与 try 帧平衡，编译器不发射 jmp。
    uint32_t tryBeginPc = code_->tryBegin();

    // try 体内的 return 调用不处于尾位置：被调方抛出的异常必须回到本 try
    // 帧交给 catch，且返回时仍须执行 finally。尾调用会复用 C++ 帧并绕过
    // try 帧，导致异常逃逸 catch。catch/finally 体内自身可继续尾调用
    // （catch 的异常向外传播，不再回到本 try）。
    ++tailUnsafeDepth_;
    // try 体独立求值：B 从 EMPTY 开始（不继承外层 StatementList 值）。
    if (evalCompletion_) emitClearCompletion();
    if (node.block) compileStatement(*node.block);
    // try/catch（无 finally）：C = B，正常出口做 UpdateEmpty(C, undefined)。
    if (evalCompletion_ && !node.finalizer) emitCompletionToUndefined();
    code_->tryBodyEnd();
    --tailUnsafeDepth_;

    uint32_t catchStart = 0;
    if (node.handler) {
        if (node.handler->kind() != NodeKind::CatchClause) {
            error(*node.handler, "compiler: unsupported catch clause");
        } else {
            catchStart = code_->here();
            // catch 内 return 之后若有 finally 仍须执行，故不处于尾位置。
            if (node.finalizer) ++tailUnsafeDepth_;
            // catch 只在异常路径进入：C 从 catch 体求值开始，先清空寄存器。
            if (evalCompletion_) emitClearCompletion();
            compileCatchClause(
                static_cast<const frontend::CatchClause&>(*node.handler));
            // try/catch（无 finally）：UpdateEmpty(C, undefined)。
            if (evalCompletion_ && !node.finalizer) emitCompletionToUndefined();
            code_->catchEnd();
            if (node.finalizer) --tailUnsafeDepth_;
        }
    }

    uint32_t finallyStart = 0;
    if (node.finalizer) {
        finallyStart = code_->here();
        std::string finallySlot;
        if (evalCompletion_) {
            // 保存 B/C（可能 EMPTY），清空寄存器供 finally 求值。
            finallySlot = newCompletionSlot("*eval-finally-");
            emitDefineCompletionSlot(finallySlot);
            emitSaveCompletion(finallySlot);
        }
        compileStatement(*node.finalizer);
        if (evalCompletion_) {
            // F normal → F = B/C（恢复保存值），再 UpdateEmpty(F, undefined)。
            // F abrupt 时由 finally_end 分派 frame.res，寄存器不参与。
            code_->load(finallySlot);
            code_->store(kEvalCompletion);
            emitCompletionToUndefined();
        }
        code_->finallyEnd();
    }

    uint32_t tryEnd = code_->here();
    code_->patchU32(tryBeginPc + 2, catchStart);
    code_->patchU32(tryBeginPc + 6, finallyStart);
    code_->patchU32(tryBeginPc + 10, tryEnd);
}

void Compiler::compileCatchClause(const frontend::CatchClause& node) {
    // 异常 child 由 VM 压在栈顶；catch 建立自己的作用域并绑定参数。
    // Sema 把 catch 参数与 catch 块合并为同一作用域（重叠名是早期错误），
    // 有静态布局时用 NodeId 标记运行期作用域并走槽位（ADR-070 Phase 2）。
    const sema::BlockLayout* blockLayout = nullptr;
    if (slotOps_) {
        blockLayout = sema_.annotations.get<sema::BlockLayout>(node.id());
    }
    if (blockLayout != nullptr) {
        code_->pushLexScope(node.id(), blockLayout->slotCount);
    } else {
        code_->pushScope();
    }
    const sema::BlockLayout* savedBlockLayout = blockLayout_;
    const frontend::NodeId savedBlockScopeId = blockScopeId_;
    blockLayout_ = blockLayout;
    blockScopeId_ = blockLayout != nullptr ? node.id() : 0;
    if (node.param) {
        if (node.param->kind() == NodeKind::Identifier) {
            // Annex B.3.4：简单 catch 参数允许 eval 的 var 同名声明。
            code_->markCatchScope();
            const std::string& name =
                static_cast<const frontend::Identifier&>(*node.param).name;
            if (!emitBlockDefineFromStack(name, true, true, false)) {
                code_->define(name);
            }
        } else if (node.param->kind() == NodeKind::ArrayPattern ||
                   node.param->kind() == NodeKind::ObjectPattern) {
            // 先为模式中的名字建槽，再用解构写入（与参数模式同策略）。
            std::vector<std::string> names;
            collectPatternNames(*node.param, names);
            for (const std::string& name : names) {
                code_->pushUndefined();
                if (!emitBlockDefineFromStack(name, true, true, false)) {
                    code_->define(name);
                }
            }
            compileBindingPattern(*node.param, false, 0);
        } else {
            error(*node.param, "compiler: unsupported catch parameter");
            code_->pop();
        }
    } else {
        code_->pop();
    }

    if (node.body) {
        if (node.body->kind() == NodeKind::BlockStatement) {
            if (blockLayout != nullptr) {
                // 块作用域已由 catch 建立：直接把块体提升/编译进同一作用域，
                // 不再额外 push 一层（Sema 的 reuseBlocks_ 语义）。
                const auto& block =
                    static_cast<const frontend::BlockStatement&>(*node.body);
                hoistScope(block.body, false, true);
                for (const frontend::NodePtr& statement : block.body) {
                    if (statement) compileStatement(*statement);
                }
            } else {
                compileBlockStatement(
                    static_cast<const frontend::BlockStatement&>(*node.body));
            }
        } else {
            compileStatement(*node.body);
        }
    }
    blockLayout_ = savedBlockLayout;
    blockScopeId_ = savedBlockScopeId;
    code_->popScope();
}

// —— 模块声明 ——

void Compiler::compileImportDeclaration(
    const frontend::ImportDeclaration& node) {
    // import 不产生运行期字节码：槽位别名在 link 阶段建立。
    if (!node.source || node.source->kind() != NodeKind::StringLiteral) {
        error(node, "compiler: import source must be a string literal");
        return;
    }
    const std::string& specifier =
        static_cast<const frontend::StringLiteral&>(*node.source).value;
    requestedModules_.push_back(specifier);

    // 副作用导入（import "x" / import {} from "x"）：无本地绑定，但仍须
    // 记录依赖，以便 link/求值阶段加载并执行该模块。
    if (node.specifiers.empty()) {
        imports_.push_back(
            neo::core::ModuleImportBinding{"", specifier, "", false});
        return;
    }

    for (const NodePtr& specifierNode : node.specifiers) {
        if (!specifierNode) continue;
        std::string localName;
        std::string importName;
        bool namespaceImport = false;
        switch (specifierNode->kind()) {
            case NodeKind::ImportDefaultSpecifier: {
                const auto& entry =
                    static_cast<const frontend::ImportDefaultSpecifier&>(
                        *specifierNode);
                if (entry.local &&
                    entry.local->kind() == NodeKind::Identifier) {
                    localName =
                        static_cast<const frontend::Identifier&>(*entry.local)
                            .name;
                }
                importName = "default";
                break;
            }
            case NodeKind::ImportNamespaceSpecifier: {
                const auto& entry =
                    static_cast<const frontend::ImportNamespaceSpecifier&>(
                        *specifierNode);
                if (entry.local &&
                    entry.local->kind() == NodeKind::Identifier) {
                    localName =
                        static_cast<const frontend::Identifier&>(*entry.local)
                            .name;
                }
                namespaceImport = true;
                break;
            }
            case NodeKind::ImportSpecifier: {
                const auto& entry =
                    static_cast<const frontend::ImportSpecifier&>(
                        *specifierNode);
                if (entry.local &&
                    entry.local->kind() == NodeKind::Identifier) {
                    localName =
                        static_cast<const frontend::Identifier&>(*entry.local)
                            .name;
                }
                importName = exportNameOf(entry.imported.get());
                break;
            }
            default:
                error(*specifierNode, "compiler: unsupported import specifier");
                continue;
        }
        if (localName.empty()) {
            error(*specifierNode, "compiler: import binding must be an identifier");
            continue;
        }
        imports_.push_back(
            neo::core::ModuleImportBinding{localName, specifier, importName,
                                           namespaceImport});
    }
}

void Compiler::compileExportNamedDeclaration(
    const frontend::ExportNamedDeclaration& node) {
    if (node.declaration) {
        const Node& declaration = *node.declaration;
        switch (declaration.kind()) {
            case NodeKind::VariableDeclaration:
                compileVariableDeclaration(
                    static_cast<const frontend::VariableDeclaration&>(
                        declaration));
                break;
            case NodeKind::FunctionDeclaration:
                // 函数对象在实例化阶段创建，逻辑入口无操作。
                break;
            case NodeKind::ClassDeclaration:
                compileClassDeclaration(
                    static_cast<const frontend::ClassDeclaration&>(
                        declaration));
                break;
            default:
                error(declaration,
                      "compiler: unsupported exported declaration");
                break;
        }
        // export var/let/const/function：导出名即本地绑定名。
        const Node* inner = declarationOf(declaration);
        if (inner != nullptr) {
            switch (inner->kind()) {
                case NodeKind::VariableDeclaration: {
                    const auto& variables =
                        static_cast<const frontend::VariableDeclaration&>(
                            *inner);
                    for (const NodePtr& declarator : variables.declarations) {
                        if (!declarator ||
                            declarator->kind() != NodeKind::VariableDeclarator) {
                            continue;
                        }
                        const auto& entry =
                            static_cast<const frontend::VariableDeclarator&>(
                                *declarator);
                        if (!entry.id) continue;
                        if (entry.id->kind() == NodeKind::Identifier) {
                            const std::string& name =
                                static_cast<const frontend::Identifier&>(
                                    *entry.id)
                                    .name;
                            exports_.push_back(neo::core::ModuleExportBinding{
                                name, name, {}, {}, false});
                            continue;
                        }
                        // export const { a, b } = ...：解构模式中的每个名字
                        // 都是导出绑定。
                        std::vector<std::string> names;
                        collectPatternNames(*entry.id, names);
                        for (const std::string& name : names) {
                            exports_.push_back(neo::core::ModuleExportBinding{
                                name, name, {}, {}, false});
                        }
                    }
                    break;
                }
                case NodeKind::FunctionDeclaration: {
                    const auto& function =
                        static_cast<const frontend::FunctionDeclaration&>(
                            *inner);
                    if (function.id &&
                        function.id->kind() == NodeKind::Identifier) {
                        const std::string& name =
                            static_cast<const frontend::Identifier&>(
                                *function.id)
                                .name;
                        exports_.push_back(neo::core::ModuleExportBinding{
                            name, name, {}, {}, false});
                    }
                    break;
                }
                case NodeKind::ClassDeclaration: {
                    const auto& klass =
                        static_cast<const frontend::ClassDeclaration&>(*inner);
                    if (klass.id &&
                        klass.id->kind() == NodeKind::Identifier) {
                        const std::string& name =
                            static_cast<const frontend::Identifier&>(*klass.id)
                                .name;
                        exports_.push_back(neo::core::ModuleExportBinding{
                            name, name, {}, {}, false});
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }

    std::string source;
    if (node.source && node.source->kind() == NodeKind::StringLiteral) {
        source = static_cast<const frontend::StringLiteral&>(*node.source).value;
        requestedModules_.push_back(source);
    }
    // `export {} from "x"` 没有导出项，但仍须请求并实例化该模块（§16.2.1.6）。
    if (node.specifiers.empty() && !source.empty()) {
        imports_.push_back(
            neo::core::ModuleImportBinding{"", source, "", false});
    }
    if (!node.specifiers.empty()) {
        for (const NodePtr& specifierNode : node.specifiers) {
            if (!specifierNode ||
                specifierNode->kind() != NodeKind::ExportSpecifier) {
                continue;
            }
            const auto& entry =
                static_cast<const frontend::ExportSpecifier&>(*specifierNode);
            std::string exportName = exportNameOf(entry.exported.get());
            std::string localName = exportNameOf(entry.local.get());
            if (exportName.empty() || localName.empty()) {
                error(*specifierNode, "compiler: invalid export specifier");
                continue;
            }
            if (source.empty()) {
                exports_.push_back(neo::core::ModuleExportBinding{
                    exportName, localName, {}, {}, false});
            } else {
                exports_.push_back(neo::core::ModuleExportBinding{
                    exportName, {}, source, localName, false});
            }
        }
    }
}

void Compiler::compileExportDefaultDeclaration(
    const frontend::ExportDefaultDeclaration& node) {
    if (!node.declaration) {
        error(node, "compiler: export default missing declaration");
        return;
    }
    const Node& declaration = *node.declaration;

    // export default function f() {}：f 是模块作用域绑定，默认导出指向它。
    if (declaration.kind() == NodeKind::FunctionDeclaration) {
        const auto& function =
            static_cast<const frontend::FunctionDeclaration&>(declaration);
        if (function.id &&
            function.id->kind() == NodeKind::Identifier) {
            const std::string& name =
                static_cast<const frontend::Identifier&>(*function.id).name;
            exports_.push_back(
                neo::core::ModuleExportBinding{"default", name, {}, {}, false});
            return;
        }
        if (!function.body) {
            error(declaration, "compiler: function missing body");
            code_->pushUndefined();
            return;
        }
        // 函数对象已在实例化区创建并初始化默认槽位，这里只登记导出。
        exports_.push_back(neo::core::ModuleExportBinding{
            "default", std::string(kDefaultSlot), {}, {}, false});
        return;
    }

    if (declaration.kind() == NodeKind::ClassDeclaration) {
        const auto& klass =
            static_cast<const frontend::ClassDeclaration&>(declaration);
        const bool named =
            klass.id && klass.id->kind() == NodeKind::Identifier;
        compileClassDeclaration(klass, !named, named ? "" : "default");
        // §15.2.3.11 step 4：仅当类没有自有 "name"（如 static name 方法）
        // 时才按 default 推断名字。
        if (!named) code_->setFuncNameIfAbsent("default");
        if (named) {
            const std::string& name =
                static_cast<const frontend::Identifier&>(*klass.id).name;
            exports_.push_back(
                neo::core::ModuleExportBinding{"default", name, {}, {}, false});
        } else {
            code_->initialize(kDefaultSlot);
            exports_.push_back(neo::core::ModuleExportBinding{
                "default", std::string(kDefaultSlot), {}, {}, false});
        }
        return;
    }

    // export default <expression>：求值后存入隐藏槽位。
    // 匿名函数/类按 NamedEvaluation 取名字 "default"。
    compileNamedExpression(declaration, "default");
    code_->initialize(kDefaultSlot);
    exports_.push_back(neo::core::ModuleExportBinding{
        "default", std::string(kDefaultSlot), {}, {}, false});
}

void Compiler::compileExportAllDeclaration(
    const frontend::ExportAllDeclaration& node) {
    if (!node.source || node.source->kind() != NodeKind::StringLiteral) {
        error(node, "compiler: export source must be a string literal");
        return;
    }
    std::string specifier =
        static_cast<const frontend::StringLiteral&>(*node.source).value;
    requestedModules_.push_back(specifier);
    if (node.exported) {
        // export * as ns from "m"：导出命名空间对象本身。
        std::string exportName = exportNameOf(node.exported.get());
        if (exportName.empty()) {
            error(node, "compiler: invalid export name");
            return;
        }
        exports_.push_back(neo::core::ModuleExportBinding{
            exportName, {}, specifier, {}, false});
    } else {
        exports_.push_back(
            neo::core::ModuleExportBinding{{}, {}, specifier, {}, true});
    }
}

// —— 表达式 ——

void Compiler::compileIdentifier(const frontend::Identifier& node) {
    if (const sema::IdentifierBinding* binding = slotBindingRef(node)) {
        emitSlotLoad(*binding, node.name);
        return;
    }
    if (isGlobalFastBinding(node)) {
        code_->loadGlobal(node.name);
        return;
    }
    code_->load(node.name);
}

void Compiler::compileNumericLiteral(const frontend::NumericLiteral& node) {
    code_->push(node.value);
}

void Compiler::compileBigIntLiteral(const frontend::BigIntLiteral& node) {
    code_->pushBigInt(node.digits, static_cast<uint32_t>(node.radix));
}

void Compiler::compileStringLiteral(const frontend::StringLiteral& node) {
    code_->push(node.value);
}

void Compiler::compileRegExpLiteral(const frontend::RegExpLiteral& node) {
    // 字面量在编译期预编译 Program，运行期直接复用。Sema 已做过早期校验，
    // 这里的失败只可能是内部不一致；此时回退到运行期编译路径。
    std::shared_ptr<const neo::regex::Program> program;
    auto parsed = neo::regex::parseFlags(node.flags);
    if (parsed.ok()) {
        auto compiled = neo::regex::compilePattern(node.pattern, parsed.flags);
        if (compiled.ok()) program = std::move(compiled.program);
    }
    code_->pushRegExp(node.pattern, node.flags, std::move(program));
}

void Compiler::compileBooleanLiteral(const frontend::BooleanLiteral& node) {
    code_->pushBoolean(node.value);
}

void Compiler::compileNullLiteral(const frontend::NullLiteral&) {
    code_->pushNull();
}

void Compiler::compileBinaryExpression(
    const frontend::BinaryExpression& node) {
    if (!node.left || !node.right) {
        error(node, "compiler: binary expression missing operand");
        code_->pushUndefined();
        return;
    }
    // `#x in obj`：左操作数是私有名，不是普通表达式。
    if (node.op == frontend::BinaryOperator::In &&
        node.left->kind() == NodeKind::PrivateIdentifier) {
        const std::string& name =
            static_cast<const frontend::PrivateIdentifier&>(*node.left).name;
        if (findPrivateInfo(name) == nullptr) {
            error(*node.left, "compiler: undeclared private name #" + name);
            code_->pushUndefined();
            return;
        }
        compileExpression(*node.right);
        code_->privateIn(name);
        return;
    }
    compileExpression(*node.left);
    compileExpression(*node.right);

    switch (node.op) {
        case frontend::BinaryOperator::Add:              code_->add(); break;
        case frontend::BinaryOperator::Subtract:         code_->sub(); break;
        case frontend::BinaryOperator::Multiply:         code_->mul(); break;
        case frontend::BinaryOperator::Divide:           code_->div(); break;
        case frontend::BinaryOperator::LessThan:         code_->lt(); break;
        case frontend::BinaryOperator::LessThanEqual:    code_->le(); break;
        case frontend::BinaryOperator::GreaterThan:      code_->gt(); break;
        case frontend::BinaryOperator::GreaterThanEqual: code_->ge(); break;
        case frontend::BinaryOperator::StrictEqual:      code_->strictEqual(); break;
        case frontend::BinaryOperator::In:               code_->in(); break;
        case frontend::BinaryOperator::InstanceOf:       code_->instanceOf(); break;
        case frontend::BinaryOperator::Remainder:
            code_->binary(static_cast<uint32_t>(neo::core::BinaryOperator::Mod));
            break;
        case frontend::BinaryOperator::Exponentiate:
            code_->binary(static_cast<uint32_t>(neo::core::BinaryOperator::Exp));
            break;
        case frontend::BinaryOperator::Equal:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::AbstractEqual));
            break;
        case frontend::BinaryOperator::NotEqual:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::AbstractEqual));
            code_->unary(static_cast<uint32_t>(
                neo::core::UnaryOperator::LogicalNot));
            break;
        case frontend::BinaryOperator::LeftShift:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::ShiftLeft));
            break;
        case frontend::BinaryOperator::RightShift:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::ShiftRight));
            break;
        case frontend::BinaryOperator::UnsignedRightShift:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::UnsignedShiftRight));
            break;
        case frontend::BinaryOperator::BitAnd:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::BitAnd));
            break;
        case frontend::BinaryOperator::BitOr:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::BitOr));
            break;
        case frontend::BinaryOperator::BitXor:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::BitXor));
            break;
        case frontend::BinaryOperator::StrictNotEqual:
            code_->strictEqual();
            code_->unary(static_cast<uint32_t>(
                neo::core::UnaryOperator::LogicalNot));
            break;
        default:
            error(node, "compiler: unsupported binary operator " +
                            std::to_string(static_cast<int>(node.op)));
            break;
    }
}

void Compiler::compileDeleteExpression(const frontend::Node& argument) {
    if (argument.kind() == NodeKind::MemberExpression) {
        const auto& member =
            static_cast<const frontend::MemberExpression&>(argument);
        if (member.object &&
            member.object->kind() == NodeKind::SuperExpression) {
            // SuperReference 不可删除：求值到 delete 时抛 ReferenceError，
            // 且属性键不求值（§13.5.1.2）。
            code_->throwReferenceError("Unsupported reference to 'super'");
            return;
        }
        if (!member.object) {
            error(argument, "compiler: delete target missing object");
            code_->pushUndefined();
            return;
        }
        if (member.optional) {
            // 未包在 ChainExpression 中的可选成员（防御性处理）。
            const bool savedDelete = deleteChain_;
            deleteChain_ = true;
            deleteChainTarget_ = true;
            compileMemberExpression(member);
            deleteChain_ = savedDelete;
            return;
        }
        compileExpression(*member.object);
        compileMemberKey(member);
        code_->deleteProp();
        return;
    }
    if (argument.kind() == NodeKind::ChainExpression) {
        const auto& chain =
            static_cast<const frontend::ChainExpression&>(argument);
        const bool target =
            chain.expression &&
            chain.expression->kind() == NodeKind::MemberExpression;
        compileDeleteChain(chain);
        if (!target) {
            // 非引用（如 `delete a?.()`）：求值后返回 true。
            code_->pop();
            code_->pushBoolean(true);
        }
        return;
    }
    if (argument.kind() == NodeKind::Identifier) {
        // sloppy `delete Identifier`：声明绑定 false，全局对象属性按可配置性，
        // 未解析引用 true。strict 下 Sema 已提前报错。
        code_->deleteIdentifier(
            static_cast<const frontend::Identifier&>(argument).name);
        return;
    }
    // 非引用：求值副作用后返回 true。
    compileExpression(argument);
    code_->pop();
    code_->pushBoolean(true);
}

void Compiler::compileUnaryExpression(const frontend::UnaryExpression& node) {
    if (!node.argument) {
        error(node, "compiler: unary expression missing operand");
        code_->pushUndefined();
        return;
    }
    if (node.op == frontend::UnaryOperator::Delete) {
        compileDeleteExpression(*node.argument);
        return;
    }

    neo::core::UnaryOperator op = neo::core::UnaryOperator::Plus;
    switch (node.op) {
        case frontend::UnaryOperator::Plus:       op = neo::core::UnaryOperator::Plus; break;
        case frontend::UnaryOperator::Minus:      op = neo::core::UnaryOperator::Minus; break;
        case frontend::UnaryOperator::LogicalNot: op = neo::core::UnaryOperator::LogicalNot; break;
        case frontend::UnaryOperator::BitNot:     op = neo::core::UnaryOperator::BitNot; break;
        case frontend::UnaryOperator::TypeOf:     op = neo::core::UnaryOperator::TypeOf; break;
        case frontend::UnaryOperator::Void:       op = neo::core::UnaryOperator::Void; break;
        default:
            error(node, "compiler: unsupported unary operator");
            code_->pushUndefined();
            return;
    }

    // typeof 裸标识符：未声明时求值为 undefined，不能走会抛 ReferenceError
    // 的普通 load（§13.5.3）。
    if (node.op == frontend::UnaryOperator::TypeOf &&
        node.argument->kind() == NodeKind::Identifier) {
        const auto& id = static_cast<const frontend::Identifier&>(*node.argument);
        code_->loadSoft(id.name);
        code_->unary(static_cast<uint32_t>(op));
        return;
    }

    compileExpression(*node.argument);
    code_->unary(static_cast<uint32_t>(op));
}

void Compiler::compileLogicalExpression(
    const frontend::LogicalExpression& node) {
    if (!node.left || !node.right) {
        error(node, "compiler: logical expression missing operand");
        code_->pushUndefined();
        return;
    }
    compileExpression(*node.left);
    code_->dup();

    uint32_t jump = 0;
    switch (node.op) {
        case frontend::LogicalOperator::And:
            jump = code_->jfalse();
            break;
        case frontend::LogicalOperator::Or:
            jump = code_->jtrue();
            break;
        case frontend::LogicalOperator::Nullish:
            jump = code_->jNotNullish();
            break;
        default:
            error(node, "compiler: unsupported logical operator");
            code_->pop();
            code_->pushUndefined();
            return;
    }

    // 短路：保留左值；否则丢弃左值并求右值。右操作数继承逻辑表达式的尾位置。
    code_->pop();
    tailPosition_ = currentTail_;
    compileExpression(*node.right);
    tailPosition_ = false;
    code_->patchU32(jump + 2, code_->here());
}

void Compiler::compileConditionalExpression(
    const frontend::ConditionalExpression& node) {
    if (!node.test || !node.consequent || !node.alternate) {
        error(node, "compiler: conditional expression missing operand");
        code_->pushUndefined();
        return;
    }
    compileExpression(*node.test);
    uint32_t toElse = code_->jfalse();
    tailPosition_ = currentTail_;
    compileExpression(*node.consequent);
    tailPosition_ = false;
    uint32_t toEnd = code_->jmp();
    code_->patchU32(toElse + 2, code_->here());
    tailPosition_ = currentTail_;
    compileExpression(*node.alternate);
    tailPosition_ = false;
    code_->patchU32(toEnd + 2, code_->here());
}

void Compiler::compileSequenceExpression(
    const frontend::SequenceExpression& node) {
    if (node.expressions.empty()) {
        code_->pushUndefined();
        return;
    }
    for (size_t i = 0; i < node.expressions.size(); ++i) {
        const frontend::NodePtr& expression = node.expressions[i];
        const bool last = i + 1 == node.expressions.size();
        // 逗号表达式只有最后一项继承尾位置。
        if (last) tailPosition_ = currentTail_;
        if (!expression) {
            code_->pushUndefined();
        } else {
            compileExpression(*expression);
        }
        tailPosition_ = false;
        if (!last) code_->pop();
    }
}

void Compiler::compileFunctionExpression(
    const frontend::FunctionExpression& node) {
    std::string name;
    if (node.id && node.id->kind() == NodeKind::Identifier) {
        name = static_cast<const frontend::Identifier&>(*node.id).name;
    }
    if (!node.body) {
        error(node, "compiler: function expression missing body");
        code_->pushUndefined();
        return;
    }
    compileFunctionObject(node, node.params, *node.body, false, name,
                          node.generator, node.async, false, !name.empty());
}

void Compiler::compileArrowFunctionExpression(
    const frontend::ArrowFunctionExpression& node) {
    if (!node.body) {
        error(node, "compiler: arrow function missing body");
        code_->pushUndefined();
        return;
    }
    compileFunctionObject(node, node.params, *node.body, true, {}, false,
                          node.async);
}

void Compiler::compileCallExpression(const frontend::CallExpression& node) {
    // 先消费尾位置：callee/实参内部的嵌套调用不是尾位置。
    const bool tailCall = currentTail_;
    if (!node.callee) {
        error(node, "compiler: call expression missing callee");
        code_->pushUndefined();
        return;
    }
    if (node.callee->kind() == NodeKind::SuperExpression) {
        bool hasSpread = false;
        for (const frontend::NodePtr& argument : node.arguments) {
            if (argument && argument->kind() == NodeKind::SpreadElement) {
                hasSpread = true;
                break;
            }
        }
        if (hasSpread) {
            compileArgumentsArray(node.arguments);
            code_->constructSuperSpread();
            return;
        }
        uint32_t argc = 0;
        for (const frontend::NodePtr& argument : node.arguments) {
            if (!argument) continue;
            compileExpression(*argument);
            ++argc;
        }
        code_->constructSuper(argc);
        return;
    }

    // `(a?.b)()`：括号内可选链的 callee 是 ChainExpression。括号不破坏引用
    // 语义，调用仍须保留 receiver（this），故展开到内层成员访问。
    const frontend::Node* calleeNode = node.callee.get();
    bool calleeFromChain = false;
    if (calleeNode != nullptr &&
        calleeNode->kind() == NodeKind::ChainExpression) {
        calleeNode =
            static_cast<const frontend::ChainExpression&>(*calleeNode)
                .expression.get();
        calleeFromChain = true;
    }
    bool isMember = calleeNode != nullptr &&
                    calleeNode->kind() == NodeKind::MemberExpression;
    bool chainOptional = node.optional;
    if (isMember) {
        const auto& member =
            static_cast<const frontend::MemberExpression&>(*calleeNode);
        chainOptional = chainOptional || member.optional;
        if (!member.object) {
            error(node, "compiler: member call missing object");
            code_->pushUndefined();
            return;
        }
        if (member.property &&
            member.property->kind() == NodeKind::PrivateIdentifier) {
            compilePrivateCall(member, node);
            return;
        }
        if (member.object->kind() == NodeKind::SuperExpression) {
            // super.m()：receiver 是当前 this，方法从 homeObject 原型链取。
            code_->loadThis();
            compileMemberKey(member);
            code_->getSuperProp();
            // 后续实参与 call_method 复用下面的公共路径。
            bool hasSpread = false;
            for (const frontend::NodePtr& argument : node.arguments) {
                if (argument && argument->kind() == NodeKind::SpreadElement) {
                    hasSpread = true;
                    break;
                }
            }
            if (hasSpread) {
                compileArgumentsArray(node.arguments);
                code_->callMethodSpread();
                return;
            }
            uint32_t argc = 0;
            for (const frontend::NodePtr& argument : node.arguments) {
                if (!argument) continue;
                compileExpression(*argument);
                ++argc;
            }
            code_->callMethod(argc);
            return;
        }
        // receiver 只求值一次：栈上保留一份作为 thisArg，另一份用于取方法。
        compileExpression(*member.object);
        if (member.optional && calleeFromChain) {
            // `(a?.b)()`：括号内的可选链短路只产出 undefined，外层调用
            // 仍继续（对 undefined 调用会抛 TypeError），不能跳到链尾。
            code_->dup();
            uint32_t cont = code_->jNotNullish();
            code_->pop();
            code_->pushUndefined();  // thisArg
            code_->pushUndefined();  // fn
            uint32_t callSite = code_->jmp();
            code_->patchU32(cont + 2, code_->here());
            code_->dup();
            compileMemberKey(member);
            code_->getProp();
            code_->patchU32(callSite + 2, code_->here());
        } else {
            if (member.optional) emitOptionalGuard();
            code_->dup();
            compileMemberKey(member);
            code_->getProp();
        }
        // `obj.m?.()`：fn 为 nullish 时 receiver 与 fn 都要丢弃。
        if (node.optional) emitOptionalGuard(1);
    }
    // with 内的标识符调用：引用可能命中 with 对象，此时 this 必须是该对象
    // （WithBaseObject，§9.1.1.2.1）。用 resolve_with_ref + load_with_ref_method
    // 产出 [thisArg, fn]，按成员调用布局执行。
    bool withCall = false;
    bool withEvalCall = false;
    if (!isMember) {
        if (withDepth_ > 0 && !node.optional && calleeNode != nullptr &&
            calleeNode->kind() == NodeKind::Identifier) {
            const std::string& name =
                static_cast<const frontend::Identifier&>(*calleeNode).name;
            code_->resolveWithRef(name);
            code_->loadWithRefMethod(name);
            withCall = true;
            // with 内的 `eval(...)`：若 with 对象未绑定该名字，运行时按
            // 直接 eval 执行（引用不是属性引用）；绑定到对象时按方法调用。
            withEvalCall = name == "eval";
        } else {
            compileExpression(*calleeNode);
            if (node.optional) emitOptionalGuard();
        }
    }

    // 直接 eval 候选点：无成员访问、非可选调用。VM 在执行期校验被调函数
    // 是否仍是内建 %eval%（被遮蔽时回退普通调用）。with 路径已按引用调用，
    // 不再走直接 eval。
    const bool directEvalCandidate =
        !isMember && !node.optional && !withCall && calleeNode != nullptr &&
        calleeNode->kind() == NodeKind::Identifier &&
        static_cast<const frontend::Identifier&>(*calleeNode).name == "eval";

    bool hasSpread = false;
    for (const frontend::NodePtr& argument : node.arguments) {
        if (argument && argument->kind() == NodeKind::SpreadElement) {
            hasSpread = true;
            break;
        }
    }
    if (hasSpread) {
        compileArgumentsArray(node.arguments);
        if (withEvalCall) {
            code_->directEvalMethodSpread();
        } else if (isMember || withCall) {
            code_->callMethodSpread();
        } else if (directEvalCandidate) {
            code_->directEvalSpread();
        } else {
            code_->callSpread();
        }
        return;
    }

    uint32_t argc = 0;
    for (const frontend::NodePtr& argument : node.arguments) {
        if (!argument) continue;
        compileExpression(*argument);
        ++argc;
    }
    if (withEvalCall) {
        // with 内的 eval：运行时判定是否为直接 eval（with 对象未绑定时）；
        // 尾位置且被 with 对象绑定时按尾调用处理。
        if (tailCall && !chainOptional) {
            code_->directEvalMethodTail(argc);
        } else {
            code_->directEvalMethod(argc);
        }
    } else if (isMember || withCall) {
        // with 内的标识符调用已按 [thisArg, fn] 布局压栈，走成员调用路径。
        if (tailCall && !chainOptional) {
            code_->tailCallMethod(argc);
        } else {
            code_->callMethod(argc);
        }
    } else if (directEvalCandidate) {
        // 尾位置：内建 eval 仍按直接 eval 执行，被遮蔽时按尾调用处理。
        if (tailCall && !chainOptional) {
            code_->directEvalTail(argc);
        } else {
            code_->directEval(argc);
        }
    } else if (tailCall && !chainOptional) {
        code_->tailCall(argc);
    } else {
        code_->call(argc);
    }
}

void Compiler::compileArgumentsArray(const frontend::NodeList& arguments) {
    code_->newArray(0);
    for (const frontend::NodePtr& argument : arguments) {
        if (!argument) continue;
        if (argument->kind() == NodeKind::SpreadElement) {
            const auto& spread =
                static_cast<const frontend::SpreadElement&>(*argument);
            if (spread.argument) {
                compileExpression(*spread.argument);
            } else {
                code_->pushUndefined();
            }
            code_->arraySpread();
            continue;
        }
        compileExpression(*argument);
        code_->arrayAppend();
    }
}

void Compiler::compileNewExpression(const frontend::NewExpression& node) {
    if (!node.callee) {
        error(node, "compiler: new expression missing callee");
        code_->pushUndefined();
        return;
    }
    compileExpression(*node.callee);

    bool hasSpread = false;
    for (const frontend::NodePtr& argument : node.arguments) {
        if (argument && argument->kind() == NodeKind::SpreadElement) {
            hasSpread = true;
            break;
        }
    }
    if (hasSpread) {
        compileArgumentsArray(node.arguments);
        code_->constructSpread();
        return;
    }

    uint32_t argc = 0;
    for (const frontend::NodePtr& argument : node.arguments) {
        if (!argument) continue;
        compileExpression(*argument);
        ++argc;
    }
    code_->construct(argc);
}

void Compiler::compileMetaProperty(const frontend::MetaProperty& node) {
    if (node.meta != nullptr && node.property != nullptr &&
        node.meta->kind() == NodeKind::Identifier &&
        node.property->kind() == NodeKind::Identifier) {
        const std::string& meta =
            static_cast<const frontend::Identifier&>(*node.meta).name;
        const std::string& property =
            static_cast<const frontend::Identifier&>(*node.property).name;
        if (meta == "new" && property == "target") {
            code_->loadNewTarget();
            return;
        }
        if (meta == "import" && property == "meta") {
            code_->importMeta();
            return;
        }
        error(node, "compiler: unsupported meta property " + meta + "." +
                        property);
        code_->pushUndefined();
        return;
    }
    error(node, "compiler: malformed meta property");
    code_->pushUndefined();
}

void Compiler::compileImportExpression(
    const frontend::ImportExpression& node) {
    // 动态 import：specifier 先求值；options（若存在）求值后丢弃——
    // 本引擎没有 host import attributes，但仍需保持求值副作用。
    if (node.source) {
        compileExpression(*node.source);
    } else {
        code_->pushUndefined();
    }
    if (node.options) {
        compileExpression(*node.options);
        code_->pop();
    }
    code_->dynamicImport();
}

void Compiler::compileTemplateLiteral(
    const frontend::TemplateLiteral& node) {
    if (node.quasis.empty()) {
        code_->push("");
        return;
    }
    const auto& first =
        static_cast<const frontend::TemplateElement&>(*node.quasis[0]);
    code_->push(first.cooked);

    for (size_t i = 0; i < node.expressions.size(); ++i) {
        if (node.expressions[i]) {
            compileExpression(*node.expressions[i]);
            code_->toString();
            code_->add();
        }
        const size_t next = i + 1;
        if (next < node.quasis.size() && node.quasis[next]) {
            const auto& quasi =
                static_cast<const frontend::TemplateElement&>(
                    *node.quasis[next]);
            code_->push(quasi.cooked);
            code_->add();
        }
    }
}

void Compiler::compileTaggedTemplateExpression(
    const frontend::TaggedTemplateExpression& node) {
    if (!node.tag || !node.quasi ||
        node.quasi->kind() != NodeKind::TemplateLiteral) {
        error(node, "compiler: malformed tagged template");
        code_->pushUndefined();
        return;
    }
    const auto& quasi =
        static_cast<const frontend::TemplateLiteral&>(*node.quasi);

    // 标签模板的 tag 调用继承尾位置（§15.10.1）。
    const bool tailCall = currentTail_;

    bool isMember = node.tag->kind() == NodeKind::MemberExpression;
    if (isMember) {
        const auto& member =
            static_cast<const frontend::MemberExpression&>(*node.tag);
        if (member.optional) {
            error(node, "compiler: optional chaining not supported");
            code_->pushUndefined();
            return;
        }
        if (!member.object) {
            error(node, "compiler: tagged template missing receiver");
            code_->pushUndefined();
            return;
        }
        compileExpression(*member.object);
        code_->dup();
        compileMemberKey(member);
        code_->getProp();
    } else {
        compileExpression(*node.tag);
    }

    std::vector<std::pair<std::optional<std::string>, std::string>> quasis;
    quasis.reserve(quasi.quasis.size());
    for (const frontend::NodePtr& element : quasi.quasis) {
        if (!element ||
            element->kind() != NodeKind::TemplateElement) {
            error(node, "compiler: malformed template element");
            continue;
        }
        const auto& el =
            static_cast<const frontend::TemplateElement&>(*element);
        if (el.cookedValid) {
            quasis.emplace_back(el.cooked, el.raw);
        } else {
            quasis.emplace_back(std::nullopt, el.raw);
        }
    }
    code_->templateObject(quasis);

    uint32_t argc = 1;
    for (const frontend::NodePtr& expression : quasi.expressions) {
        if (!expression) continue;
        compileExpression(*expression);
        ++argc;
    }

    if (isMember) {
        if (tailCall) {
            code_->tailCallMethod(argc);
        } else {
            code_->callMethod(argc);
        }
    } else if (tailCall) {
        code_->tailCall(argc);
    } else {
        code_->call(argc);
    }
}

void Compiler::compileMemberExpression(
    const frontend::MemberExpression& node) {
    if (!node.object) {
        error(node, "compiler: member expression missing object");
        code_->pushUndefined();
        return;
    }
    if (node.property &&
        node.property->kind() == NodeKind::PrivateIdentifier) {
        compilePrivateRead(node);
        return;
    }
    if (node.object->kind() == NodeKind::SuperExpression) {
        // GetThisBinding 先于属性表达式求值（§13.3.7.1 步骤 2）。
        code_->loadThis();
        code_->pop();
        compileMemberKey(node);
        code_->getSuperProp();
        return;
    }
    const bool deleteTarget = deleteChainTarget_;
    deleteChainTarget_ = false;
    compileExpression(*node.object);
    if (node.optional) emitOptionalGuard();
    compileMemberKey(node);
    if (deleteTarget) {
        code_->deleteProp();
    } else {
        code_->getProp();
    }
}

void Compiler::compileDeleteChain(const frontend::ChainExpression& node) {
    if (!node.expression) {
        error(node, "compiler: chain expression missing operand");
        code_->pushBoolean(true);
        return;
    }
    const bool savedDelete = deleteChain_;
    const bool savedTarget = deleteChainTarget_;
    deleteChain_ = true;
    deleteChainTarget_ = node.expression->kind() == NodeKind::MemberExpression;
    chainEndPatches_.emplace_back();
    compileExpression(*node.expression);
    std::vector<uint32_t> ends = std::move(chainEndPatches_.back());
    chainEndPatches_.pop_back();
    uint32_t endPc = code_->here();
    for (uint32_t patch : ends) code_->patchU32(patch + 2, endPc);
    deleteChain_ = savedDelete;
    deleteChainTarget_ = savedTarget;
}

void Compiler::compileChainExpression(
    const frontend::ChainExpression& node) {
    if (!node.expression) {
        error(node, "compiler: chain expression missing operand");
        code_->pushUndefined();
        return;
    }
    chainEndPatches_.emplace_back();
    compileExpression(*node.expression);
    std::vector<uint32_t> ends = std::move(chainEndPatches_.back());
    chainEndPatches_.pop_back();
    uint32_t endPc = code_->here();
    for (uint32_t patch : ends) code_->patchU32(patch + 2, endPc);
}

void Compiler::emitOptionalGuard(uint32_t extraPops) {
    code_->dup();
    uint32_t cont = code_->jNotNullish();
    code_->pop();
    for (uint32_t i = 0; i < extraPops; ++i) code_->pop();
    if (deleteChain_) {
        code_->pushBoolean(true);  // delete 可选链短路结果为 true。
    } else {
        code_->pushUndefined();
    }
    uint32_t end = code_->jmp();
    if (!chainEndPatches_.empty()) {
        chainEndPatches_.back().push_back(end);
    } else {
        // 可选节点必然位于 ChainExpression 内；兜底避免留下悬空跳转。
        code_->patchU32(end + 2, code_->here());
    }
    code_->patchU32(cont + 2, code_->here());
}

void Compiler::compileMemberKey(const frontend::MemberExpression& node) {
    if (!node.property) {
        error(node, "compiler: member expression missing property");
        code_->pushUndefined();
        return;
    }
    if (node.computed) {
        compileExpression(*node.property);
        return;
    }
    if (node.property->kind() != NodeKind::Identifier) {
        error(*node.property, "compiler: unsupported property key");
        code_->pushUndefined();
        return;
    }
    code_->pushKey(
        static_cast<const frontend::Identifier&>(*node.property).name);
}

void Compiler::compileObjectExpression(
    const frontend::ObjectExpression& node) {
    code_->newObject();
    for (const frontend::NodePtr& property : node.properties) {
        if (!property) continue;
        if (property->kind() == NodeKind::SpreadElement) {
            const auto& spread =
                static_cast<const frontend::SpreadElement&>(*property);
            if (spread.argument) {
                compileExpression(*spread.argument);
            } else {
                code_->pushUndefined();
            }
            code_->objectSpread();
            continue;
        }
        if (property->kind() != NodeKind::Property) {
            error(*property, "compiler: unsupported object literal element");
            continue;
        }
        const auto& prop = static_cast<const frontend::Property&>(*property);
        if (prop.propertyKind != frontend::PropertyKind::Init) {
            // get/set：缺失的一侧压 null（引擎按无访问器处理）。
            code_->dup();
            compilePropertyKey(prop);
            // ComputedPropertyName 求值即含 ToPropertyKey（§13.2.5.4），
            // 必须早于访问器函数求值。
            if (prop.computed) code_->toPropertyKey();
            const bool getter =
                prop.propertyKind == frontend::PropertyKind::Get;
            const std::string accessorKey =
                prop.computed ? std::string() : staticKeyName(prop.key.get());
            const std::string accessorName =
                accessorKey.empty()
                    ? std::string()
                    : (getter ? "get " + accessorKey : "set " + accessorKey);
            const auto compileAccessor = [&]() {
                const auto& function =
                    static_cast<const frontend::FunctionExpression&>(
                        *prop.value);
                if (!function.body) {
                    error(*prop.value, "compiler: accessor missing body");
                    code_->pushUndefined();
                    return;
                }
                // 访问器是方法定义：不可构造、无自有 prototype（§15.4）。
                if (prop.computed) {
                    compileFunctionObject(function, function.params,
                                          *function.body, false, {},
                                          function.generator, function.async,
                                          true);
                    code_->setFuncNameFromKey(getter ? "get " : "set ");
                } else {
                    compileFunctionObject(
                        function, function.params, *function.body, false,
                        accessorName, function.generator, function.async, true);
                }
            };
            if (getter) {
                if (prop.value) {
                    compileAccessor();
                } else {
                    code_->pushUndefined();
                }
                code_->setHomeObject();
                code_->pushNull();
            } else {
                if (prop.value) {
                    compileAccessor();
                } else {
                    code_->pushUndefined();
                }
                code_->setHomeObject();
                code_->pushNull();
                code_->swap();  // [obj, key, setter, null] → [obj, key, null, setter]
            }
            code_->defineAccessor(getter, !getter);
            code_->pop();
            continue;
        }
        // __proto__: value 是设置原型而非定义自有属性（B.3.1）；
        // 仅限非 computed、非 shorthand、非方法的 Init 属性。
        if (!prop.computed && !prop.shorthand && !prop.method && prop.key &&
            prop.key->kind() == NodeKind::Identifier &&
            static_cast<const frontend::Identifier&>(*prop.key).name ==
                "__proto__") {
            code_->dup();
            if (prop.value) {
                compileExpression(*prop.value);
            } else {
                code_->pushUndefined();
            }
            code_->setProtoLiteral();
            code_->pop();
            continue;
        }

        // define_prop 消费 obj，栈上保留一份继续累积属性。
        code_->dup();
        compilePropertyKey(prop);
        // ComputedPropertyName 求值即含 ToPropertyKey（§13.2.5.4），
        // 必须早于值表达式求值。
        if (prop.computed) code_->toPropertyKey();
        if (prop.value) {
            if (prop.method &&
                prop.value->kind() == NodeKind::FunctionExpression) {
                // 简洁方法/访问器：函数不可构造，普通方法无 prototype 属性。
                const auto& function =
                    static_cast<const frontend::FunctionExpression&>(
                        *prop.value);
                std::string prefix;
                if (prop.propertyKind == frontend::PropertyKind::Get) {
                    prefix = "get ";
                } else if (prop.propertyKind == frontend::PropertyKind::Set) {
                    prefix = "set ";
                }
                if (!function.body) {
                    error(*prop.value, "compiler: method missing body");
                    code_->pushUndefined();
                } else if (prop.computed) {
                    compileFunctionObject(function, function.params,
                                          *function.body, false, {},
                                          function.generator, function.async,
                                          true);
                    code_->setFuncNameFromKey(prefix);
                } else {
                    compileFunctionObject(
                        function, function.params, *function.body, false,
                        prefix + staticKeyName(prop.key.get()),
                        function.generator, function.async, true);
                }
            } else if (prop.computed) {
                compileNamedExpressionForKey(*prop.value);
            } else {
                compileNamedExpression(*prop.value,
                                       staticKeyName(prop.key.get()));
            }
        } else {
            code_->pushUndefined();
        }
        // 简洁方法定义 [[HomeObject]] 为对象字面量本身（§13.2.5.5）。
        if (prop.method) code_->setHomeObject();
        code_->defineProp();
        code_->pop();
    }
}

void Compiler::compileArrayExpression(const frontend::ArrayExpression& node) {
    bool hasSpread = false;
    for (const frontend::NodePtr& element : node.elements) {
        if (element && element->kind() == NodeKind::SpreadElement) {
            hasSpread = true;
            break;
        }
    }

    if (!hasSpread) {
        code_->newArray(static_cast<uint32_t>(node.elements.size()));
        uint32_t index = 0;
        for (const frontend::NodePtr& element : node.elements) {
            // 空指针是 elision：跳过该下标，保留 length 造成的空洞。
            if (element) {
                code_->dup();
                code_->push(static_cast<double>(index));
                compileExpression(*element);
                code_->defineProp();
                code_->pop();
            }
            ++index;
        }
        return;
    }

    // 含展开：长度动态增长，普通元素逐个 append；elision 只推进 length。
    code_->newArray(0);
    for (const frontend::NodePtr& element : node.elements) {
        if (!element) {
            // elision：只推进 length，保留空洞。
            code_->arrayGrow();
            continue;
        }
        if (element->kind() == NodeKind::SpreadElement) {
            const auto& spread =
                static_cast<const frontend::SpreadElement&>(*element);
            if (spread.argument) {
                compileExpression(*spread.argument);
            } else {
                code_->pushUndefined();
            }
            code_->arraySpread();
            continue;
        }
        compileExpression(*element);
        code_->arrayAppend();
    }
}

void Compiler::compilePropertyKey(const frontend::Property& node) {
    if (!node.key) {
        error(node, "compiler: property missing key");
        code_->pushUndefined();
        return;
    }
    if (node.computed) {
        compileExpression(*node.key);
        return;
    }
    switch (node.key->kind()) {
        case NodeKind::Identifier:
            code_->pushKey(
                static_cast<const frontend::Identifier&>(*node.key).name);
            break;
        case NodeKind::StringLiteral:
            code_->pushKey(
                static_cast<const frontend::StringLiteral&>(*node.key).value);
            break;
        case NodeKind::NumericLiteral:
            code_->push(
                static_cast<const frontend::NumericLiteral&>(*node.key).value);
            break;
        case NodeKind::BigIntLiteral: {
            // BigInt 字面量键：运行时按 ToPropertyKey 转成十进制字符串。
            const auto& literal =
                static_cast<const frontend::BigIntLiteral&>(*node.key);
            code_->pushBigInt(literal.digits,
                              static_cast<uint32_t>(literal.radix));
            break;
        }
        default:
            error(*node.key, "compiler: unsupported property key");
            code_->pushUndefined();
            break;
    }
}

void Compiler::compileThisExpression(const frontend::ThisExpression&) {
    // 模块顶层 this 为 undefined；函数体内仍按调用期 this 解析。
    if (moduleCode_ && functionDepth_ == 0) {
        code_->pushUndefined();
        return;
    }
    code_->loadThis();
}

void Compiler::compileYieldExpression(const frontend::YieldExpression& node) {
    if (node.delegate) {
        if (node.argument) {
            compileExpression(*node.argument);
        } else {
            code_->pushUndefined();
        }
        code_->yieldDelegate();
        return;
    }
    if (node.argument) {
        compileExpression(*node.argument);
    } else {
        code_->pushUndefined();
    }
    code_->yieldValue();
}

void Compiler::compileAwaitExpression(const frontend::AwaitExpression& node) {
    if (functionDepth_ == 0) code_->hasTopLevelAwait = true;
    if (node.argument) {
        compileExpression(*node.argument);
    } else {
        code_->pushUndefined();
    }
    code_->awaitValue();
}

uint32_t Compiler::emitLogicalShortCircuit(
    frontend::AssignmentOperator op) {
    switch (op) {
        case frontend::AssignmentOperator::LogicalAnd:
            return code_->jfalse();
        case frontend::AssignmentOperator::LogicalOr:
            return code_->jtrue();
        case frontend::AssignmentOperator::Nullish:
            return code_->jNotNullish();
        default:
            return code_->jmp();
    }
}

void Compiler::compileAssignmentExpression(
    const frontend::AssignmentExpression& node) {
    if (!node.left) {
        error(node, "compiler: assignment missing target");
        code_->pushUndefined();
        return;
    }
    if (!node.right) {
        error(node, "compiler: assignment missing right-hand side");
        code_->pushUndefined();
        return;
    }
    const bool logical =
        node.op == frontend::AssignmentOperator::LogicalAnd ||
        node.op == frontend::AssignmentOperator::LogicalOr ||
        node.op == frontend::AssignmentOperator::Nullish;
    if (node.left->kind() == NodeKind::ArrayPattern ||
        node.left->kind() == NodeKind::ObjectPattern) {
        if (node.op != frontend::AssignmentOperator::Assign) {
            error(node, "compiler: compound destructuring assignment not supported");
            code_->pushUndefined();
            return;
        }
        compileExpression(*node.right);
        // 赋值表达式的值就是 RHS：保留一份，模式消费另一份。
        code_->dup();
        compileBindingPattern(*node.left, false, 0);
        return;
    }
    if (node.left->kind() == NodeKind::MemberExpression) {
        const auto& member =
            static_cast<const frontend::MemberExpression&>(*node.left);
        if (member.optional) {
            error(node, "compiler: optional chaining not supported");
            code_->pushUndefined();
            return;
        }
        if (!member.object) {
            error(node, "compiler: assignment target missing object");
            code_->pushUndefined();
            return;
        }
        bool compound = node.op != frontend::AssignmentOperator::Assign;
        if (member.property &&
            member.property->kind() == NodeKind::PrivateIdentifier) {
            compilePrivateWrite(member, node);
            return;
        }
        if (member.object->kind() == NodeKind::SuperExpression) {
            // GetThisBinding 先于属性表达式求值（§13.3.7.1 步骤 2）。
            code_->loadThis();
            code_->pop();
            compileMemberKey(member);
            // GetSuperBase 先于 ToPropertyKey（§13.3.7.3 MakeSuperPropertyReference）：
            // 键的 toString 可能改变原型，base 必须在此之前固定。
            code_->getSuperBase();  // [key, base]
            code_->swap();          // [base, key]
            // 复合/逻辑赋值需先读旧值，键须在此之前定型；普通赋值把
            // ToPropertyKey 推迟到 RHS 求值后的 PutValue（§13.15.2）。
            if ((compound || logical) && member.computed) {
                code_->toPropertyKey();
            }
            if (logical) {
                code_->dup2();                    // [base, key, base, key]
                code_->getSuperPropFromBase();    // [base, key, old]
                code_->dup();
                uint32_t keep = emitLogicalShortCircuit(node.op);
                code_->pop();                     // [base, key]
                compileExpression(*node.right);   // [base, key, new]
                code_->setSuperPropFromBase();    // [new]
                uint32_t end = code_->jmp();
                code_->patchU32(keep + 2, code_->here());  // [base, key, old]
                code_->swap();                    // [base, old, key]
                code_->pop();                     // [base, old]
                code_->swap();                    // [old, base]
                code_->pop();                     // [old]
                code_->patchU32(end + 2, code_->here());
                return;
            }
            if (compound) {
                code_->dup2();                    // [base, key, base, key]
                code_->getSuperPropFromBase();    // [base, key, old]
                compileExpression(*node.right);
                if (!emitCompoundBinary(node.op, node)) return;
                code_->setSuperPropFromBase();    // [new]
            } else {
                compileExpression(*node.right);   // [base, key, value]
                code_->setSuperPropFromBase();    // [value]
            }
            return;
        }
        compileExpression(*member.object);
        compileMemberKey(member);
        // 读取旧值（复合/逻辑赋值）前须检查基值可强制转换；普通赋值不读取，
        // 基值检查与 ToPropertyKey 都推迟到 RHS 求值后的 PutValue（§13.15.2）。
        if (compound || logical) {
            code_->swap();  // [key, obj]
            code_->dup();
            uint32_t coercible = code_->jNotNullish();
            code_->throwTypeError("Cannot read properties of null or undefined");
            code_->patchU32(coercible + 2, code_->here());
            code_->swap();  // [obj, key]
            if (member.computed) code_->toPropertyKey();
        }
        if (logical) {
            // obj/key 只求值一次；短路时丢弃 obj/key，只保留旧值。
            code_->dup2();
            code_->getProp();  // [obj, key, old]
            code_->dup();
            uint32_t keep = emitLogicalShortCircuit(node.op);  // [obj, key, old]
            code_->pop();                                      // [obj, key]
            compileExpression(*node.right);                    // [obj, key, new]
            code_->setProp();                                  // [new]
            uint32_t end = code_->jmp();
            code_->patchU32(keep + 2, code_->here());          // [obj, key, old]
            code_->swap();                                     // [obj, old, key]
            code_->pop();                                      // [obj, old]
            code_->swap();                                     // [old, obj]
            code_->pop();                                      // [old]
            code_->patchU32(end + 2, code_->here());
            return;
        }
        if (compound) {
            // obj/key 只求值一次：复制一份用于读取旧值。
            code_->dup2();
            code_->getProp();
            compileExpression(*node.right);
            if (!emitCompoundBinary(node.op, node)) return;
            code_->setProp();
        } else {
            // 成员赋值不是 IdentifierRef，不触发 NamedEvaluation。
            compileExpression(*node.right);
            code_->setProp();
        }
        return;
    }
    if (node.left->kind() == NodeKind::CallExpression) {
        // Annex B web-compat：调用表达式作为赋值目标时先求值调用（副作用
        // 保留），随后抛 ReferenceError；RHS 不求值。
        compileExpression(*node.left);
        code_->pop();
        code_->throwReferenceError("Invalid left-hand side in assignment");
        return;
    }
    if (node.left->kind() != NodeKind::Identifier) {
        error(node, "compiler: assignment target must be an identifier");
        code_->pushUndefined();
        return;
    }
    const std::string& name =
        static_cast<const frontend::Identifier&>(*node.left).name;

    if (node.op == frontend::AssignmentOperator::Assign) {
        if (withDepth_ > 0) {
            // with 内：赋值引用在 RHS 求值前解析（§13.15.2），RHS 删除属性
            // 后仍写回同一个 with 对象。
            code_->resolveWithRef(name);
            if (node.left->isParenthesized()) {
                compileExpression(*node.right);
            } else {
                compileNamedExpression(*node.right, name);
            }
            code_->storeWithRef(name);
            return;
        }
        // Script 顶层 var/函数固定在 global object 属性上：引用不会在 RHS
        // 求值期间改变（无 with、无直接 eval），可直接求值 RHS 后写回。
        if (isGlobalFastBinding(*node.left)) {
            if (node.left->isParenthesized()) {
                compileExpression(*node.right);
            } else {
                compileNamedExpression(*node.right, name);
            }
            code_->storeGlobal(name);
            return;
        }
        // 函数级槽位（ADR-070）：静态绑定下标直接寻址，无需名字查找与
        // 引用捕获（该程序无直接 eval / with，引用不会在 RHS 期间改变）。
        if (const sema::IdentifierBinding* slotBinding =
                slotBindingRef(*node.left)) {
            if (node.left->isParenthesized()) {
                compileExpression(*node.right);
            } else {
                compileNamedExpression(*node.right, name);
            }
            code_->dup();
            emitSlotStore(*slotBinding, name);
            return;
        }
        // 声明式绑定：引用在 RHS 前捕获（§13.15.2），避免直接 eval 注入
        // 更内层同名 var 后写错目标。
        const bool slotRef = isDeclarativeBinding(*node.left);
        if (slotRef) {
            code_->resolveSlot(name);
        } else {
            // 全局/未声明引用同样在 RHS 前捕获：严格模式下未声明引用即使被
            // RHS 创建了同名全局属性也须抛 ReferenceError（§13.15.2 步骤 5a）。
            code_->resolveRef(name);
        }
        // (fn) = ... 不是 IdentifierRef，不做 NamedEvaluation。
        if (node.left->isParenthesized()) {
            compileExpression(*node.right);
        } else {
            compileNamedExpression(*node.right, name);
        }
        if (slotRef) {
            code_->storeSlotRef(name);
        } else {
            code_->storeRef(name);
        }
        return;
    }

    if (logical) {
        // x &&= rhs：旧值短路时保留旧值，否则求值 rhs 并写回。
        const bool globalFast = isGlobalFastBinding(*node.left);
        const sema::IdentifierBinding* slotBinding =
            slotBindingRef(*node.left);
        if (slotBinding != nullptr) {
            emitSlotLoad(*slotBinding, name);
        } else if (globalFast) {
            code_->loadGlobal(name);
        } else {
            code_->load(name);
        }
        code_->dup();
        uint32_t keep = emitLogicalShortCircuit(node.op);
        code_->pop();
        compileNamedExpression(*node.right, name);
        if (slotBinding != nullptr) {
            code_->dup();
            emitSlotStore(*slotBinding, name);
        } else if (globalFast) {
            // storeGlobal 已把赋值结果压回栈。
            code_->storeGlobal(name);
        } else {
            code_->dup();
            code_->store(name);
        }
        uint32_t end = code_->jmp();
        code_->patchU32(keep + 2, code_->here());
        code_->patchU32(end + 2, code_->here());
        return;
    }

    if (withDepth_ > 0) {
        // with 内：引用在 GetValue/RHS 前解析，写回同一对象（§13.15.2）。
        code_->resolveWithRef(name);
        code_->loadWithRef(name);
        compileExpression(*node.right);
        if (!emitCompoundBinary(node.op, node)) return;
        code_->storeWithRef(name);
        return;
    }
    // Script 顶层 var/函数：读写直接走全局对象属性记录。
    if (isGlobalFastBinding(*node.left)) {
        code_->loadGlobal(name);
        compileExpression(*node.right);
        if (!emitCompoundBinary(node.op, node)) return;
        code_->storeGlobal(name);
        return;
    }
    // 函数级槽位：直接读写同一槽位（无 eval/with 时引用不会改变）。
    if (const sema::IdentifierBinding* slotBinding =
            slotBindingRef(*node.left)) {
        emitSlotLoad(*slotBinding, name);
        compileExpression(*node.right);
        if (!emitCompoundBinary(node.op, node)) return;
        code_->dup();
        emitSlotStore(*slotBinding, name);
        return;
    }
    // 复合赋值：引用捕获 → 读旧值 → 右值 → 运算 → 写回同一引用。
    if (isDeclarativeBinding(*node.left)) {
        code_->resolveSlot(name);
        code_->loadSlotRef(name);
        compileExpression(*node.right);
        if (!emitCompoundBinary(node.op, node)) return;
        code_->storeSlotRef(name);
        return;
    }
    code_->load(name);
    compileExpression(*node.right);
    if (!emitCompoundBinary(node.op, node)) return;
    code_->dup();
    code_->store(name);
}

bool Compiler::isDeclarativeBinding(const frontend::Node& identifier) const {
    const auto* binding =
        sema_.annotations.get<sema::IdentifierBinding>(identifier.id());
    if (binding == nullptr) return false;
    return binding->location == sema::BindingLocation::Local ||
           binding->location == sema::BindingLocation::Captured;
}

bool Compiler::isGlobalFastBinding(const frontend::Node& identifier) const {
    const auto* binding =
        sema_.annotations.get<sema::IdentifierBinding>(identifier.id());
    if (binding == nullptr) return false;
    // 直接 eval 代码继承调用方的词法/变量环境：未解析标识符可能在调用方
    // 作用域链中动态解析，不能直接落到全局环境记录。
    if (options_.eval || program_.sourceType == SourceType::Eval) {
        return false;
    }
    if (binding->crossedWith) return false;
    // 直接 eval 可向中间函数作用域动态插入绑定。
    const auto* program =
        sema_.annotations.get<sema::ProgramInfo>(program_.id());
    if (program != nullptr && program->hasDirectEval) return false;
    // Script 顶层 var/函数落 global object 属性记录：无 TDZ、无声明记录，
    // 可直接查对象属性。Module 顶层绑定留在模块作用域，不能快路径。
    return !moduleCode_ && binding->objectRecordBinding;
}

const sema::IdentifierBinding* Compiler::slotBindingRef(
    const frontend::Node& identifier) const {
    if (!slotOps_ || layout_ == nullptr) return nullptr;
    const auto* binding =
        sema_.annotations.get<sema::IdentifierBinding>(identifier.id());
    if (binding == nullptr || binding->slotScope == 0) return nullptr;
    // 直接 eval 可向函数作用域动态插入同名绑定，静态槽位不再可靠。
    if (binding->crossedWith) return nullptr;
    return binding;
}

bool Compiler::functionSlot(
    const std::unordered_map<std::string, uint32_t>& layout,
    const std::string& name, uint32_t& slot) const {
    if (!slotOps_ || layout_ == nullptr) return false;
    const auto it = layout.find(name);
    if (it == layout.end()) return false;
    slot = it->second;
    return true;
}

void Compiler::emitDefineFromStack(const std::string& name,
                                   bool mutableBinding, bool initialized,
                                   bool varBinding) {
    uint32_t slot = 0;
    if (layout_ != nullptr && functionSlot(layout_->body, name, slot)) {
        code_->defineSlot(2, slot, name, mutableBinding, initialized,
                          varBinding);
        return;
    }
    code_->define(name, mutableBinding, initialized, varBinding);
}

void Compiler::emitSlotLoad(const sema::IdentifierBinding& binding,
                            const std::string& name) {
    if (binding.slotScope == 3) {
        code_->loadLexSlot(binding.slotScopeId, binding.slot, name);
        return;
    }
    if (binding.slotScope == 4) {
        code_->loadClosureSlot(binding.slot, name);
        return;
    }
    code_->loadSlot(binding.slotScope, binding.slot, name);
}

void Compiler::emitSlotStore(const sema::IdentifierBinding& binding,
                             const std::string& name) {
    if (binding.slotScope == 3) {
        code_->storeLexSlot(binding.slotScopeId, binding.slot, name);
        return;
    }
    if (binding.slotScope == 4) {
        code_->storeClosureSlot(binding.slot, name);
        return;
    }
    code_->storeSlot(binding.slotScope, binding.slot, name);
}

void Compiler::emitSlotUpdate(const sema::IdentifierBinding& binding,
                              const std::string& name, bool increment,
                              bool postfix) {
    if (binding.slotScope == 3) {
        code_->updateLexSlot(binding.slotScopeId, binding.slot, name, increment,
                             postfix);
        return;
    }
    if (binding.slotScope == 4) {
        code_->updateClosureSlot(binding.slot, name, increment, postfix);
        return;
    }
    code_->updateSlot(binding.slotScope, binding.slot, name, increment, postfix);
}

bool Compiler::emitBlockDefineFromStack(const std::string& name,
                                        bool mutableBinding, bool initialized,
                                        bool varBinding) {
    if (blockLayout_ == nullptr) return false;
    const auto it = blockLayout_->slots.find(name);
    if (it == blockLayout_->slots.end()) return false;
    code_->defineLexSlot(blockScopeId_, it->second, name, mutableBinding,
                         initialized, varBinding);
    return true;
}

bool Compiler::emitCompoundBinary(frontend::AssignmentOperator op,
                                  const frontend::Node& node) {
    switch (op) {
        case frontend::AssignmentOperator::Add:      code_->add(); return true;
        case frontend::AssignmentOperator::Subtract: code_->sub(); return true;
        case frontend::AssignmentOperator::Multiply: code_->mul(); return true;
        case frontend::AssignmentOperator::Divide:   code_->div(); return true;
        case frontend::AssignmentOperator::Remainder:
            code_->binary(static_cast<uint32_t>(neo::core::BinaryOperator::Mod));
            return true;
        case frontend::AssignmentOperator::Exponentiate:
            code_->binary(static_cast<uint32_t>(neo::core::BinaryOperator::Exp));
            return true;
        case frontend::AssignmentOperator::LeftShift:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::ShiftLeft));
            return true;
        case frontend::AssignmentOperator::RightShift:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::ShiftRight));
            return true;
        case frontend::AssignmentOperator::UnsignedRightShift:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::UnsignedShiftRight));
            return true;
        case frontend::AssignmentOperator::BitAnd:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::BitAnd));
            return true;
        case frontend::AssignmentOperator::BitOr:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::BitOr));
            return true;
        case frontend::AssignmentOperator::BitXor:
            code_->binary(static_cast<uint32_t>(
                neo::core::BinaryOperator::BitXor));
            return true;
        default:
            error(node, "compiler: unsupported assignment operator " +
                            std::to_string(static_cast<int>(op)));
            code_->pop();
            code_->pop();
            code_->pushUndefined();
            return false;
    }
}

void Compiler::compileUpdateExpression(
    const frontend::UpdateExpression& node) {
    if (node.argument &&
        node.argument->kind() == NodeKind::CallExpression) {
        // Annex B web-compat：先求值调用，再抛 ReferenceError（不做 ToNumeric）。
        compileExpression(*node.argument);
        code_->pop();
        code_->throwReferenceError(
            "Invalid left-hand side expression in update");
        return;
    }
    if (node.argument &&
        node.argument->kind() == NodeKind::MemberExpression) {
        const auto& member =
            static_cast<const frontend::MemberExpression&>(*node.argument);
        if (member.optional) {
            error(node, "compiler: optional chaining not supported");
            code_->pushUndefined();
            return;
        }
        if (!member.object) {
            error(node, "compiler: update target missing object");
            code_->pushUndefined();
            return;
        }
        if (member.property &&
            member.property->kind() == NodeKind::PrivateIdentifier) {
            compilePrivateUpdate(member, node);
            return;
        }
        if (member.object->kind() == NodeKind::SuperExpression) {
            // GetThisBinding 先于属性表达式求值（§13.3.7.1 步骤 2）。
            code_->loadThis();
            code_->pop();
            compileMemberKey(member);
            code_->getSuperBase();  // [key, base]
            code_->swap();          // [base, key]
            if (member.computed) code_->toPropertyKey();
            code_->dup2();                    // [base, key, base, key]
            code_->getSuperPropFromBase();    // [base, key, old]
            if (!node.prefix) {
                // 后缀表达式结果 = ToNumeric(old)（§13.4.4），不是原始旧值。
                code_->toNumeric();           // [base, key, num]
                code_->clone();
            }
            if (node.op == frontend::UpdateOperator::Increment) {
                code_->inc();
            } else {
                code_->dec();
            }
            if (node.prefix) {
                code_->setSuperPropFromBase();  // [new]
            } else {
                // 后缀：栈为 [base, key, old, new]，交换成 [base, key, new, old]。
                code_->swap();
                code_->setSuperPropFromBaseKeep();  // [old]
            }
            return;
        }
        compileExpression(*member.object);
        compileMemberKey(member);
        // 引用求值：先检查基值可强制转换，再 ToPropertyKey（各一次，§13.4.4/§13.4.5）。
        // 顺序不可颠倒：base 为 null/undefined 时不得触发键的 toString；
        // 且键只转换一次，否则 getProp/setProp 会各触发一次用户 toString。
        code_->swap();  // [key, obj]
        code_->dup();
        uint32_t coercible = code_->jNotNullish();
        code_->throwTypeError("Cannot read properties of null or undefined");
        code_->patchU32(coercible + 2, code_->here());
        code_->swap();  // [obj, key]
        if (member.computed) code_->toPropertyKey();
        code_->dup2();
        code_->getProp();
        if (!node.prefix) {
            // 后缀表达式结果 = ToNumeric(old)（§13.4.4），不是原始旧值。
            code_->toNumeric();
            code_->clone();
        }
        if (node.op == frontend::UpdateOperator::Increment) {
            code_->inc();
        } else {
            code_->dec();
        }
        if (node.prefix) {
            code_->setProp();
        } else {
            // 后缀：栈为 [obj, key, old, new]，交换成 [obj, key, new, old]。
            code_->swap();
            code_->setPropKeep();
        }
        return;
    }
    if (!node.argument || node.argument->kind() != NodeKind::Identifier) {
        error(node, "compiler: update target must be an identifier or member");
        code_->pushUndefined();
        return;
    }
    const std::string& name =
        static_cast<const frontend::Identifier&>(*node.argument).name;

    if (withDepth_ > 0) {
        // with 内：引用在 GetValue 前解析，写回同一对象（§13.4.4/§13.4.5）。
        code_->resolveWithRef(name);
        code_->loadWithRef(name);  // [obj, old]
        if (node.prefix) {
            if (node.op == frontend::UpdateOperator::Increment) {
                code_->inc();
            } else {
                code_->dec();
            }
            code_->storeWithRef(name);  // [new]（storeWithRef 已压回新值）
        } else {
            // 后缀表达式结果 = ToNumeric(old)（§13.4.4）。
            code_->toNumeric();  // [obj, num]
            code_->dup();        // [obj, num, num]
            if (node.op == frontend::UpdateOperator::Increment) {
                code_->inc();
            } else {
                code_->dec();
            }
            code_->storeWithRefKeep(name);  // [old]
        }
        return;
    }
    // 标识符 ++/-- 融合为单条指令：load/toNumeric/(clone/swap)/inc/store 的
    // 逐步语义由 VM 在一条指令内完成，省去中间栈流量与分派。
    const bool increment = node.op == frontend::UpdateOperator::Increment;
    if (const sema::IdentifierBinding* slotBinding =
            slotBindingRef(*node.argument)) {
        emitSlotUpdate(*slotBinding, name, increment, !node.prefix);
    } else if (isGlobalFastBinding(*node.argument)) {
        code_->updateGlobal(name, increment, !node.prefix);
    } else {
        code_->updateLocal(name, increment, !node.prefix);
    }
}

// —— 函数 ——

void Compiler::defineScratch(const std::string& name) {
    // 栈顶值写入临时槽：绑定不存在时 define，已存在时 store。
    // 解构模式在循环体内会重复执行，临时槽不能每次 define（同作用域重复声明）。
    code_->dup();
    code_->defineIfMissing(name);
    code_->store(name);
}

void Compiler::compileBindingPattern(const frontend::Node& pattern,
                                     bool lexical, uint32_t depth) {
    // 临时变量名用全局唯一编号，避免同一作用域内多个解构模式重名。
    const uint32_t tempId = destTempId_++;
    switch (pattern.kind()) {
        case NodeKind::Identifier: {
            const std::string& name =
                static_cast<const frontend::Identifier&>(pattern).name;
            if (lexical) {
                code_->initialize(name);
            } else {
                code_->store(name);
            }
            return;
        }
        case NodeKind::AssignmentPattern: {
            const auto& node =
                static_cast<const frontend::AssignmentPattern&>(pattern);
            if (!node.left) {
                error(pattern, "compiler: assignment pattern missing target");
                code_->pop();
                return;
            }
            // [v] → [v, v === undefined]；非 undefined 跳过后面的默认值。
            code_->dup();
            code_->pushUndefined();
            code_->strictEqual();
            uint32_t keep = code_->jfalse();
            code_->pop();
            if (node.right) {
                // [f = function(){}]：默认值按绑定目标名做 NamedEvaluation。
                if (node.left->kind() == NodeKind::Identifier) {
                    compileNamedExpression(
                        *node.right,
                        static_cast<const frontend::Identifier&>(*node.left)
                            .name);
                } else {
                    compileExpression(*node.right);
                }
            } else {
                code_->pushUndefined();
            }
            code_->patchU32(keep + 2, code_->here());
            compileBindingPattern(*node.left, lexical, depth + 1);
            return;
        }
        case NodeKind::ArrayPattern: {
            const auto& node =
                static_cast<const frontend::ArrayPattern&>(pattern);
            const std::string iterName =
                "*dest-iter-" + std::to_string(tempId) + "*";
            const std::string resultName =
                "*dest-res-" + std::to_string(tempId) + "*";
            const std::string doneName =
                "*dest-done-" + std::to_string(tempId) + "*";
            code_->getIterator();
            defineScratch(iterName);
            code_->pushUndefined();
            defineScratch(resultName);
            code_->pushBoolean(false);
            defineScratch(doneName);

            // 整个解构包在 try/finally 中：正常或异常退出时，若迭代器尚未
            // 耗尽则 IteratorClose（§8.6.3 / §14.3.3.5）。
            uint32_t tryBeginPc = code_->tryBegin();

            for (const frontend::NodePtr& element : node.elements) {
                if (!element) {
                    // elision：推进迭代器，记录 done 后丢弃结果。
                    // 先假定 Done=true：IteratorNext/IteratorComplete 抛错时
                    // 规范置 [[Done]]=true，不再 IteratorClose（§7.4.5）。
                    code_->pushBoolean(true);
                    code_->store(doneName);
                    code_->load(iterName);
                    code_->iteratorNext();
                    code_->store(resultName);
                    code_->load(resultName);
                    code_->push("done");
                    code_->getProp();
                    code_->store(doneName);
                    code_->load(doneName);
                    uint32_t notDone = code_->jfalse();
                    code_->patchU32(notDone + 2, code_->here());
                    continue;
                }
                if (element->kind() == NodeKind::RestElement) {
                    const auto& rest =
                        static_cast<const frontend::RestElement&>(*element);
                    const std::string arrayName =
                        "*dest-rest-" + std::to_string(tempId) + "*";
                    // 成员 rest 目标：Reference 在迭代之前求值
                    // （§13.15.5.4 AssignmentRestElement 步骤 1）。
                    const frontend::MemberExpression* restMember = nullptr;
                    const frontend::PrivateIdentifier* restPrivate = nullptr;
                    const PrivateInfo* restInfo = nullptr;
                    if (!lexical && rest.argument &&
                        rest.argument->kind() == NodeKind::MemberExpression) {
                        restMember =
                            static_cast<const frontend::MemberExpression*>(
                                rest.argument.get());
                        if (restMember->optional) {
                            error(*restMember,
                                  "compiler: optional chaining not supported");
                            continue;
                        }
                        if (!restMember->object) {
                            error(*restMember,
                                  "compiler: assignment target missing object");
                            continue;
                        }
                        compileExpression(*restMember->object);
                        if (restMember->property &&
                            restMember->property->kind() ==
                                NodeKind::PrivateIdentifier) {
                            restPrivate =
                                static_cast<const frontend::PrivateIdentifier*>(
                                    restMember->property.get());
                            restInfo = findPrivateInfo(restPrivate->name);
                            if (restInfo == nullptr) {
                                error(*restMember,
                                      "compiler: undeclared private name #" +
                                          restPrivate->name);
                                code_->pop();
                                continue;
                            }
                        } else {
                            compileMemberKey(*restMember);
                        }
                    }
                    code_->newArray(0);
                    defineScratch(arrayName);
                    uint32_t loop = code_->here();
                    code_->pushBoolean(true);
                    code_->store(doneName);
                    code_->load(iterName);
                    code_->iteratorNext();
                    code_->store(resultName);
                    code_->load(resultName);
                    code_->push("done");
                    code_->getProp();
                    code_->store(doneName);
                    code_->load(doneName);
                    uint32_t notDone = code_->jfalse();
                    uint32_t exit = code_->jmp();
                    code_->patchU32(notDone + 2, code_->here());
                    code_->load(arrayName);
                    code_->load(resultName);
                    code_->push("value");
                    code_->getProp();
                    code_->arrayAppend();
                    code_->pop();
                    code_->jmp(loop);
                    code_->patchU32(exit + 2, code_->here());
                    code_->load(arrayName);
                    if (restMember != nullptr) {
                        if (restPrivate != nullptr) {
                            if (restInfo->field) {
                                code_->setPrivateField(restPrivate->name);
                            } else {
                                code_->setPrivateSetter(restPrivate->name);
                            }
                        } else {
                            code_->setProp();
                        }
                        code_->pop();
                    } else if (rest.argument) {
                        compileBindingPattern(*rest.argument, lexical,
                                              depth + 1);
                    } else {
                        code_->pop();
                    }
                    continue;
                }

                // 成员目标：Reference 在 IteratorStep 之前求值
                // （§13.15.5.3 步骤 1），但 ToPropertyKey/PutValue 仍在取得值之后。
                if (!lexical &&
                    element->kind() == NodeKind::MemberExpression) {
                    const auto& member =
                        static_cast<const frontend::MemberExpression&>(*element);
                    if (member.optional) {
                        error(member, "compiler: optional chaining not supported");
                        code_->pop();
                        continue;
                    }
                    if (!member.object) {
                        error(member,
                              "compiler: assignment target missing object");
                        code_->pop();
                        continue;
                    }
                    compileExpression(*member.object);
                    const frontend::PrivateIdentifier* privateKey = nullptr;
                    const PrivateInfo* info = nullptr;
                    if (member.property &&
                        member.property->kind() ==
                            NodeKind::PrivateIdentifier) {
                        privateKey =
                            static_cast<const frontend::PrivateIdentifier*>(
                                member.property.get());
                        info = findPrivateInfo(privateKey->name);
                        if (info == nullptr) {
                            error(member,
                                  "compiler: undeclared private name #" +
                                      privateKey->name);
                            code_->pop();
                            continue;
                        }
                    } else {
                        compileMemberKey(member);
                    }
                    code_->pushBoolean(true);
                    code_->store(doneName);
                    code_->load(iterName);
                    code_->iteratorNext();
                    code_->store(resultName);
                    code_->load(resultName);
                    code_->push("done");
                    code_->getProp();
                    code_->store(doneName);
                    code_->load(doneName);
                    uint32_t haveValue = code_->jfalse();
                    code_->pushUndefined();
                    uint32_t gotValue = code_->jmp();
                    code_->patchU32(haveValue + 2, code_->here());
                    code_->load(resultName);
                    code_->push("value");
                    code_->getProp();
                    code_->patchU32(gotValue + 2, code_->here());
                    if (privateKey != nullptr) {
                        if (info->field) {
                            code_->setPrivateField(privateKey->name);
                        } else {
                            code_->setPrivateSetter(privateKey->name);
                        }
                    } else {
                        code_->setProp();
                    }
                    code_->pop();
                    continue;
                }

                code_->pushBoolean(true);
                code_->store(doneName);
                code_->load(iterName);
                code_->iteratorNext();
                code_->store(resultName);
                code_->load(resultName);
                code_->push("done");
                code_->getProp();
                code_->store(doneName);
                code_->load(doneName);
                uint32_t haveValue = code_->jfalse();
                code_->pushUndefined();
                uint32_t gotValue = code_->jmp();
                code_->patchU32(haveValue + 2, code_->here());
                code_->load(resultName);
                code_->push("value");
                code_->getProp();
                code_->patchU32(gotValue + 2, code_->here());
                compileBindingPattern(*element, lexical, depth + 1);
            }

            code_->tryBodyEnd();
            uint32_t finallyStart = code_->here();
            code_->load(doneName);
            uint32_t skipClose = code_->jtrue();
            code_->load(iterName);
            code_->iteratorClose();
            code_->patchU32(skipClose + 2, code_->here());
            code_->finallyEnd();
            uint32_t tryEnd = code_->here();
            code_->patchU32(tryBeginPc + 2, 0);  // 无 catch
            code_->patchU32(tryBeginPc + 6, finallyStart);
            code_->patchU32(tryBeginPc + 10, tryEnd);
            return;
        }
        case NodeKind::ObjectPattern: {
            const auto& node =
                static_cast<const frontend::ObjectPattern&>(pattern);
            const std::string objectName =
                "*dest-obj-" + std::to_string(tempId) + "*";
            // RequireObjectCoercible：null/undefined 不能做对象解构（§13.3.3.5）。
            code_->dup();
            uint32_t coercible = code_->jNotNullish();
            code_->throwTypeError(
                "Cannot destructure null or undefined");
            code_->patchU32(coercible + 2, code_->here());
            defineScratch(objectName);

            // computed 键只求值一次：非 rest 属性在解构时把键存入临时槽，
            // rest 再按源码顺序取回，避免重复求值（可能带副作用）。
            std::vector<std::string> keySlots(node.properties.size());
            uint32_t computedIndex = 0;
            for (size_t i = 0; i < node.properties.size(); ++i) {
                const frontend::NodePtr& property = node.properties[i];
                if (!property || property->kind() != NodeKind::Property) {
                    continue;
                }
                const auto& prop =
                    static_cast<const frontend::Property&>(*property);
                if (prop.computed) {
                    keySlots[i] = "*dest-key-" + std::to_string(tempId) + "-" +
                                  std::to_string(computedIndex++) + "*";
                }
            }

            size_t propertyIndex = 0;
            for (const frontend::NodePtr& property : node.properties) {
                const size_t index = propertyIndex++;
                if (!property) continue;
                if (property->kind() == NodeKind::RestElement) {
                    const auto& rest =
                        static_cast<const frontend::RestElement&>(*property);
                    code_->newObject();
                    code_->load(objectName);
                    uint32_t excludedCount = 0;
                    for (size_t i = 0; i < index; ++i) {
                        const frontend::NodePtr& other = node.properties[i];
                        if (!other || other->kind() != NodeKind::Property) {
                            continue;
                        }
                        const auto& prop =
                            static_cast<const frontend::Property&>(*other);
                        if (prop.computed) {
                            code_->load(keySlots[i]);
                        } else {
                            compilePropertyKey(prop);
                            if (prop.key &&
                                prop.key->kind() == NodeKind::NumericLiteral) {
                                code_->toPropertyKey();
                            }
                        }
                        ++excludedCount;
                    }
                    code_->objectRestDynamic(excludedCount);
                    if (rest.argument) {
                        compileBindingPattern(*rest.argument, lexical,
                                              depth + 1);
                    } else {
                        code_->pop();
                    }
                    continue;
                }
                if (property->kind() != NodeKind::Property) {
                    error(*property, "compiler: unsupported object pattern element");
                    continue;
                }
                const auto& prop =
                    static_cast<const frontend::Property&>(*property);
                if (prop.propertyKind != frontend::PropertyKind::Init) {
                    error(*property, "compiler: accessor in pattern not supported");
                    continue;
                }
                // 赋值目标的 Reference 在 GetV 之前求值（§13.15.5.3）：
                // 成员目标的 object/key 必须先于读取源属性。
                if (!lexical && prop.value &&
                    prop.value->kind() == NodeKind::MemberExpression) {
                    const auto& member =
                        static_cast<const frontend::MemberExpression&>(
                            *prop.value);
                    if (member.optional) {
                        error(member, "compiler: optional chaining not supported");
                        code_->pop();
                        continue;
                    }
                    if (!member.object) {
                        error(member,
                              "compiler: assignment target missing object");
                        code_->pop();
                        continue;
                    }
                    // 1. 源 PropertyName 先求值（computed 需 ToPropertyKey）
                    //    （§13.15.5.2 步骤 1）。
                    const std::string srcKeySlot =
                        prop.computed
                            ? keySlots[index]
                            : "*dest-srckey-" + std::to_string(tempId) + "-" +
                                  std::to_string(index) + "*";
                    compilePropertyKey(prop);
                    if (prop.computed) code_->toPropertyKey();
                    defineScratch(srcKeySlot);
                    // 2. 目标 Reference（§13.15.5.4 步骤 1）。
                    compileExpression(*member.object);
                    const frontend::PrivateIdentifier* privateKey = nullptr;
                    const PrivateInfo* info = nullptr;
                    if (member.property &&
                        member.property->kind() ==
                            NodeKind::PrivateIdentifier) {
                        privateKey =
                            static_cast<const frontend::PrivateIdentifier*>(
                                member.property.get());
                        info = findPrivateInfo(privateKey->name);
                        if (info == nullptr) {
                            error(member,
                                  "compiler: undeclared private name #" +
                                      privateKey->name);
                            code_->pop();
                            continue;
                        }
                    } else {
                        compileMemberKey(member);
                    }
                    // 3. GetV(value, propertyName)。
                    code_->load(objectName);
                    code_->load(srcKeySlot);
                    code_->getProp();
                    if (privateKey != nullptr) {
                        if (info->field) {
                            code_->setPrivateField(privateKey->name);
                        } else {
                            code_->setPrivateSetter(privateKey->name);
                        }
                    } else {
                        code_->setProp();
                    }
                    code_->pop();
                    continue;
                }
                // `{ [k]: obj[key] = default } = src`：目标 Reference 同样须在
                // GetV 之前求值；ToPropertyKey 推迟到 PutValue（§13.15.5.4/6）。
                if (!lexical && prop.value &&
                    prop.value->kind() == NodeKind::AssignmentPattern) {
                    const auto& ap = static_cast<const frontend::AssignmentPattern&>(
                        *prop.value);
                    if (ap.left &&
                        ap.left->kind() == NodeKind::MemberExpression) {
                        const auto& member =
                            static_cast<const frontend::MemberExpression&>(
                                *ap.left);
                        if (!member.optional && member.object &&
                            !(member.property &&
                              member.property->kind() ==
                                  NodeKind::PrivateIdentifier)) {
                            const std::string srcKeySlot =
                                prop.computed
                                    ? keySlots[index]
                                    : "*dest-srckey-" + std::to_string(tempId) +
                                          "-" + std::to_string(index) + "*";
                            const std::string objSlot =
                                "*dest-tobj-" + std::to_string(tempId) + "-" +
                                std::to_string(index) + "*";
                            const std::string keySlot =
                                "*dest-tkey-" + std::to_string(tempId) + "-" +
                                std::to_string(index) + "*";
                            const std::string valSlot =
                                "*dest-tval-" + std::to_string(tempId) + "-" +
                                std::to_string(index) + "*";
                            // 1. 源 PropertyName。
                            compilePropertyKey(prop);
                            if (prop.computed) code_->toPropertyKey();
                            defineScratch(srcKeySlot);
                            // 2. 目标 Reference（object 与 key 表达式，键未定型）。
                            compileExpression(*member.object);
                            defineScratch(objSlot);
                            compileMemberKey(member);
                            defineScratch(keySlot);
                            // 3. GetV。
                            code_->load(objectName);
                            code_->load(srcKeySlot);
                            code_->getProp();
                            // 4. 默认值。
                            code_->dup();
                            code_->pushUndefined();
                            code_->strictEqual();
                            uint32_t keep = code_->jfalse();
                            code_->pop();
                            if (ap.right) {
                                compileExpression(*ap.right);
                            } else {
                                code_->pushUndefined();
                            }
                            code_->patchU32(keep + 2, code_->here());
                            // 5. PutValue（此处才 ToPropertyKey 目标键）。
                            defineScratch(valSlot);
                            code_->load(objSlot);
                            code_->load(keySlot);
                            code_->load(valSlot);
                            code_->setProp();
                            code_->pop();
                            continue;
                        }
                    }
                }
                // 绑定目标为标识符且有初始化器：ResolveBinding(target) 必须先于
                // GetV（§13.15.5.3 步骤 1→2→3）。with 环境下这次解析会触发
                // HasBinding，故用 with 感知的引用捕获。
                if (!lexical && prop.value &&
                    prop.value->kind() == NodeKind::AssignmentPattern) {
                    const auto& ap =
                        static_cast<const frontend::AssignmentPattern&>(
                            *prop.value);
                    if (ap.left && ap.left->kind() == NodeKind::Identifier) {
                        const std::string& name =
                            static_cast<const frontend::Identifier&>(*ap.left)
                                .name;
                        const std::string keySlot =
                            prop.computed
                                ? keySlots[index]
                                : "*dest-srckey-" + std::to_string(tempId) +
                                      "-" + std::to_string(index) + "*";
                        // 1. 源 PropertyName（computed 需 ToPropertyKey）。
                        compilePropertyKey(prop);
                        if (prop.computed) code_->toPropertyKey();
                        defineScratch(keySlot);
                        // 2. ResolveBinding(target)。
                        code_->resolveWithRef(name);
                        // 3. GetV。
                        code_->load(objectName);
                        code_->load(keySlot);
                        code_->getProp();
                        // 4. 默认值。
                        code_->dup();
                        code_->pushUndefined();
                        code_->strictEqual();
                        uint32_t keep = code_->jfalse();
                        code_->pop();
                        if (ap.right) {
                            compileNamedExpression(*ap.right, name);
                        } else {
                            code_->pushUndefined();
                        }
                        code_->patchU32(keep + 2, code_->here());
                        // 5. 写回捕获的引用。
                        code_->storeWithRef(name);
                        code_->pop();
                        continue;
                    }
                }
                code_->load(objectName);
                compilePropertyKey(prop);
                if (prop.computed) {
                    // 键先 ToPropertyKey，rest 排除按属性键比较（§13.15.5.3）。
                    code_->toPropertyKey();
                    // 保留一份键值给 rest 排除；define 弹走副本。
                    code_->dup();
                    defineScratch(keySlots[index]);
                }
                code_->getProp();
                if (prop.value) {
                    compileBindingPattern(*prop.value, lexical, depth + 1);
                } else {
                    code_->pop();
                }
            }
            return;
        }
        case NodeKind::MemberExpression: {
            const auto& member =
                static_cast<const frontend::MemberExpression&>(pattern);
            if (member.optional) {
                error(pattern, "compiler: optional chaining not supported");
                code_->pop();
                return;
            }
            if (!member.object) {
                error(pattern, "compiler: assignment target missing object");
                code_->pop();
                return;
            }
            const std::string valueName =
                "*dest-val-" + std::to_string(tempId) + "*";
            defineScratch(valueName);
            compileExpression(*member.object);
            if (member.property &&
                member.property->kind() == NodeKind::PrivateIdentifier) {
                const std::string& name =
                    static_cast<const frontend::PrivateIdentifier&>(
                        *member.property)
                        .name;
                const PrivateInfo* info = findPrivateInfo(name);
                if (info == nullptr) {
                    error(member, "compiler: undeclared private name #" + name);
                    code_->pop();
                    return;
                }
                code_->load(valueName);
                if (info->field) {
                    code_->setPrivateField(name);
                } else {
                    code_->setPrivateSetter(name);
                }
                code_->pop();
                return;
            }
            compileMemberKey(member);
            code_->load(valueName);
            code_->setProp();
            code_->pop();
            return;
        }
        default:
            error(pattern, "compiler: unsupported binding pattern");
            code_->pop();
            return;
    }
}

void Compiler::compileVariableDeclaration(
    const frontend::VariableDeclaration& node) {
    for (const frontend::NodePtr& declarator : node.declarations) {
        if (!declarator || declarator->kind() != NodeKind::VariableDeclarator) {
            continue;
        }
        const auto& decl =
            static_cast<const frontend::VariableDeclarator&>(*declarator);
        if (!decl.id) continue;
        const bool lexical =
            node.variableKind != frontend::VariableKind::Var;

        // var x;（无初始化）是 no-op：提升阶段已建槽，不能把已有值重置为
        // undefined（尤其 var arguments 不能覆盖隐式 arguments 对象）。
        if (!lexical && !decl.init &&
            decl.id->kind() == NodeKind::Identifier) {
            continue;
        }

        // with 内：var 的绑定引用在初始化器求值前解析（§14.3.2.1），
        // 初始化器删除同名属性后仍写回同一个 with 对象。
        if (!lexical && withDepth_ > 0 && decl.init &&
            decl.id->kind() == NodeKind::Identifier) {
            const std::string& name =
                static_cast<const frontend::Identifier&>(*decl.id).name;
            code_->resolveWithRef(name);
            compileNamedExpression(*decl.init, name);
            code_->storeWithRef(name);
            continue;
        }

        if (decl.init) {
            if (decl.id->kind() == NodeKind::Identifier) {
                compileNamedExpression(
                    *decl.init,
                    static_cast<const frontend::Identifier&>(*decl.id).name);
            } else {
                compileExpression(*decl.init);
            }
        } else {
            code_->pushUndefined();
        }

        compileBindingPattern(*decl.id, lexical, 0);
    }
}

void Compiler::compileClassDeclaration(
    const frontend::ClassDeclaration& node, bool leaveValue,
    std::string_view inferredName) {
    if (!node.body || node.body->kind() != NodeKind::ClassBody) {
        error(node, "compiler: class declaration missing body");
        code_->pushUndefined();
        return;
    }
    std::string name;
    if (node.id && node.id->kind() == NodeKind::Identifier) {
        name = static_cast<const frontend::Identifier&>(*node.id).name;
    }
    const auto& body = static_cast<const frontend::ClassBody&>(*node.body);
    // 具名 class 声明同样建立独立的 classScope 与不可变类名绑定
    // （§15.7.14 step 2-4）：heritage、静态初始化器与方法都闭包到它，
    // 而不是外层可变的 let 绑定。
    if (!name.empty()) {
        code_->pushScope();
        code_->pushUninitialized();
        code_->define(name, false, false);
    }
    if (node.superClass) {
        compileExpression(*node.superClass);
    } else {
        code_->pushUndefined();
    }
    privateScopes_.push_back(collectPrivateElements(body));
    compileClassConstructor(body, node.superClass != nullptr, name);
    // 静态元素执行期间类名必须可见：先初始化内层绑定，再定义元素。
    if (!name.empty()) {
        code_->dup();
        code_->initialize(name);
    }
    // 匿名 export default class 的推断名也必须在静态字段初始化器执行前生效
    // （§15.7.14 step 18），否则 `static f = this.name` 观察到空名字。
    if (name.empty() && !inferredName.empty()) {
        code_->setFuncNameIfAbsent(inferredName);
    }
    compileClassElements(body);
    privateScopes_.pop_back();
    if (!name.empty()) {
        code_->popScope();
        // 内层 classScope 已退出：把类值写入外层的 let/const 绑定。
        code_->dup();
        code_->initialize(name);
    }
    if (!leaveValue) code_->pop();
}

void Compiler::compileClassExpression(const frontend::ClassExpression& node,
                                      std::string_view inferredName) {
    if (!node.body || node.body->kind() != NodeKind::ClassBody) {
        error(node, "compiler: class expression missing body");
        code_->pushUndefined();
        return;
    }
    std::string name;
    if (node.id && node.id->kind() == NodeKind::Identifier) {
        name = static_cast<const frontend::Identifier&>(*node.id).name;
    }
    const auto& body = static_cast<const frontend::ClassBody&>(*node.body);
    // 具名 class 表达式在类体内建立不可变的 ClassName 绑定（§15.7.14）。
    // classScope 必须在求值 heritage 之前建立：heritage 中创建的闭包要能
    // 捕获到这个（稍后初始化的）类名绑定。
    if (!name.empty()) {
        code_->pushScope();
        code_->pushUninitialized();
        code_->define(name, false, false);
    }
    if (node.superClass) {
        compileExpression(*node.superClass);
    } else {
        code_->pushUndefined();
    }
    privateScopes_.push_back(collectPrivateElements(body));
    compileClassConstructor(body, node.superClass != nullptr, name);
    if (!name.empty()) {
        code_->dup();
        code_->initialize(name);
    }
    // 匿名 class 的名字推断（NamedEvaluation）必须在静态字段初始化器执行前
    // 完成，否则 `static f = this.name` 观察到空名字（§15.7.14 step 18）。
    if (name.empty() && !inferredName.empty()) {
        code_->setFuncNameIfAbsent(inferredName);
    }
    compileClassElements(body);
    privateScopes_.pop_back();
    if (!name.empty()) code_->popScope();
}

void Compiler::compileClassConstructor(const frontend::ClassBody& body,
                                       bool isDerived,
                                       std::string_view name) {
    const frontend::MethodDefinition* constructor = nullptr;
    for (const frontend::NodePtr& element : body.elements) {
        if (!element || element->kind() != NodeKind::MethodDefinition) continue;
        const auto& method =
            static_cast<const frontend::MethodDefinition&>(*element);
        if (method.methodKind == frontend::MethodKind::Constructor) {
            constructor = &method;
            break;
        }
    }

    uint32_t skip = code_->jmp();
    uint32_t entryPc = code_->here();
    uint32_t paramCount = 0;
    uint32_t lengthCount = 0;
    bool lengthStopped = false;
    bool hasRest = false;

    if (constructor != nullptr && constructor->value &&
        constructor->value->kind() == NodeKind::FunctionExpression) {
        const auto& function = static_cast<const frontend::FunctionExpression&>(
            *constructor->value);
        for (const frontend::NodePtr& param : function.params) {
            if (!param) continue;
            if (param->kind() == NodeKind::RestElement) {
                hasRest = true;
                lengthStopped = true;
            } else {
                ++paramCount;
                if (!lengthStopped) {
                    if (param->kind() == NodeKind::AssignmentPattern) {
                        lengthStopped = true;
                    } else {
                        ++lengthCount;
                    }
                }
            }
        }
        if (function.body) {
            compileFunctionBody(function.params, *function.body, false,
                                !isDerived, true, true, false,
                                constructor->value->id());
        } else {
            error(*constructor->value,
                  "compiler: class constructor missing body");
            code_->pushUndefined();
            code_->ret();
        }
    } else if (isDerived) {
        // 默认派生构造器：constructor(...args) { super(...args); }
        hasRest = true;
        code_->storeThis();
        code_->restArgs();
        code_->constructSuperSpread();
        code_->pop();
        code_->pushUndefined();
        code_->ret();
    } else {
        // 默认基类构造器：初始化实例元素后返回 undefined。
        code_->storeThis();
        code_->initInstanceElements();
        code_->pushUndefined();
        code_->ret();
    }

    uint32_t afterBody = code_->here();
    code_->patchU32(skip + 2, afterBody);

    uint32_t flags = isDerived ? vm::kClassDerived : 0;
    if (hasRest) flags |= vm::kFunctionHasRest;
    // class 构造器是严格代码：不建立形参映射。arguments 对象同样按需创建
    // （默认构造器不引用 arguments，无需创建）。
    bool needsArguments = false;
    if (constructor != nullptr && constructor->value) {
        const sema::FunctionInfo* constructorInfo =
            sema_.annotations.get<sema::FunctionInfo>(constructor->value->id());
        needsArguments = constructorInfo == nullptr ||
                         constructorInfo->usesArguments ||
                         constructorInfo->hasDirectEval;
    }
    if (needsArguments) flags |= vm::kFunctionHasArguments;
    code_->pushClass(entryPc, paramCount, flags);
    if (lengthCount != paramCount) code_->setFunctionLength(lengthCount);
    if (!name.empty()) code_->setFuncName(name);
    code_->setStrict();

    if (constructor != nullptr && constructor->value) {
        if (const auto* captures = sema_.annotations.get<sema::FunctionCaptures>(
                constructor->value->id())) {
            for (const std::string& capture : captures->names) {
                code_->setClosure(capture);
            }
        }
    }
}

std::unordered_map<std::string, Compiler::PrivateInfo>
Compiler::collectPrivateElements(const frontend::ClassBody& body) const {
    std::unordered_map<std::string, PrivateInfo> result;
    for (const frontend::NodePtr& element : body.elements) {
        if (!element) continue;
        if (element->kind() == NodeKind::MethodDefinition) {
            const auto& method =
                static_cast<const frontend::MethodDefinition&>(*element);
            if (!method.key ||
                method.key->kind() != NodeKind::PrivateIdentifier) {
                continue;
            }
            const std::string& name =
                static_cast<const frontend::PrivateIdentifier&>(*method.key)
                    .name;
            PrivateInfo& info = result[name];
            switch (method.methodKind) {
                case frontend::MethodKind::Get:
                    info.getter = true;
                    break;
                case frontend::MethodKind::Set:
                    info.setter = true;
                    break;
                case frontend::MethodKind::Constructor:
                    break;
                default:
                    info.method = true;
                    break;
            }
            continue;
        }
        if (element->kind() == NodeKind::PropertyDefinition) {
            const auto& field =
                static_cast<const frontend::PropertyDefinition&>(*element);
            if (!field.key ||
                field.key->kind() != NodeKind::PrivateIdentifier) {
                continue;
            }
            result[static_cast<const frontend::PrivateIdentifier&>(*field.key)
                       .name]
                .field = true;
        }
    }
    return result;
}

const Compiler::PrivateInfo* Compiler::findPrivateInfo(
    std::string_view name) const {
    for (auto it = privateScopes_.rbegin(); it != privateScopes_.rend(); ++it) {
        const auto found = it->find(std::string(name));
        if (found != it->end()) return &found->second;
    }
    // 直接 eval：继承调用方 PrivateEnvironment（最外层可见集）。
    const auto inherited = options_.privateEnvironment.find(std::string(name));
    if (inherited != options_.privateEnvironment.end()) return &inherited->second;
    return nullptr;
}

void Compiler::compilePrivateRead(
    const frontend::MemberExpression& member) {
    if (!member.property ||
        member.property->kind() != NodeKind::PrivateIdentifier) {
        error(member, "compiler: malformed private member");
        code_->pushUndefined();
        return;
    }
    const std::string& name =
        static_cast<const frontend::PrivateIdentifier&>(*member.property).name;
    const PrivateInfo* info = findPrivateInfo(name);
    if (info == nullptr) {
        error(member, "compiler: undeclared private name #" + name);
        code_->pushUndefined();
        return;
    }
    if (!member.object) {
        error(member, "compiler: private member missing object");
        code_->pushUndefined();
        return;
    }
    compileExpression(*member.object);
    if (member.optional) emitOptionalGuard();
    if (info->field) {
        code_->getPrivateField(name);
    } else if (info->method) {
        code_->getPrivateMethod(name);
    } else {
        code_->getPrivateGetter(name);
    }
}

void Compiler::compilePrivateWrite(
    const frontend::MemberExpression& member,
    const frontend::AssignmentExpression& node) {
    if (!member.property ||
        member.property->kind() != NodeKind::PrivateIdentifier) {
        error(member, "compiler: malformed private member");
        code_->pushUndefined();
        return;
    }
    const std::string& name =
        static_cast<const frontend::PrivateIdentifier&>(*member.property).name;
    const PrivateInfo* info = findPrivateInfo(name);
    if (info == nullptr) {
        error(member, "compiler: undeclared private name #" + name);
        code_->pushUndefined();
        return;
    }
    if (!member.object) {
        error(member, "compiler: private member missing object");
        code_->pushUndefined();
        return;
    }
    compileExpression(*member.object);
    bool compound = node.op != frontend::AssignmentOperator::Assign;
    const bool logical =
        node.op == frontend::AssignmentOperator::LogicalAnd ||
        node.op == frontend::AssignmentOperator::LogicalOr ||
        node.op == frontend::AssignmentOperator::Nullish;
    if (logical) {
        code_->dup();
        if (info->field) {
            code_->getPrivateField(name);
        } else if (info->method) {
            code_->getPrivateMethod(name);
        } else {
            code_->getPrivateGetter(name);
        }
        code_->dup();  // [obj, old, old]
        uint32_t keep = emitLogicalShortCircuit(node.op);  // [obj, old]
        code_->pop();                                      // [obj]
        compileExpression(*node.right);                    // [obj, new]
        if (info->field) {
            code_->setPrivateField(name);
        } else {
            code_->setPrivateSetter(name);
        }                                                  // [new]
        uint32_t end = code_->jmp();
        code_->patchU32(keep + 2, code_->here());          // [obj, old]
        code_->swap();                                     // [old, obj]
        code_->pop();                                      // [old]
        code_->patchU32(end + 2, code_->here());
        return;
    }
    if (compound) {
        code_->dup();
        if (info->field) {
            code_->getPrivateField(name);
        } else if (info->method) {
            code_->getPrivateMethod(name);
        } else {
            code_->getPrivateGetter(name);
        }
        compileExpression(*node.right);
        if (!emitCompoundBinary(node.op, node)) return;
    } else {
        compileExpression(*node.right);
    }
    if (info->field) {
        code_->setPrivateField(name);
    } else {
        code_->setPrivateSetter(name);
    }
}

void Compiler::compilePrivateUpdate(
    const frontend::MemberExpression& member,
    const frontend::UpdateExpression& node) {
    if (!member.property ||
        member.property->kind() != NodeKind::PrivateIdentifier) {
        error(member, "compiler: malformed private member");
        code_->pushUndefined();
        return;
    }
    const std::string& name =
        static_cast<const frontend::PrivateIdentifier&>(*member.property).name;
    const PrivateInfo* info = findPrivateInfo(name);
    if (info == nullptr) {
        error(member, "compiler: undeclared private name #" + name);
        code_->pushUndefined();
        return;
    }
    if (!member.object) {
        error(member, "compiler: private member missing object");
        code_->pushUndefined();
        return;
    }
    compileExpression(*member.object);
    code_->dup();
    if (info->field) {
        code_->getPrivateField(name);
    } else if (info->method) {
        code_->getPrivateMethod(name);
    } else {
        code_->getPrivateGetter(name);
    }
    if (!node.prefix) code_->clone();
    code_->push(1.0);
    if (node.op == frontend::UpdateOperator::Increment) {
        code_->add();
    } else {
        code_->sub();
    }
    if (node.prefix) {
        if (info->field) {
            code_->setPrivateField(name);
        } else {
            code_->setPrivateSetter(name);
        }
        return;
    }
    // 后缀：栈为 [obj, old, new]，交换成 [obj, new, old] 保留旧值。
    code_->swap();
    if (info->field) {
        code_->setPrivateFieldKeep(name);
    } else {
        code_->setPrivateSetterKeep(name);
    }
}

void Compiler::compilePrivateCall(
    const frontend::MemberExpression& member,
    const frontend::CallExpression& node) {
    if (!member.property ||
        member.property->kind() != NodeKind::PrivateIdentifier) {
        error(member, "compiler: malformed private member");
        code_->pushUndefined();
        return;
    }
    const std::string& name =
        static_cast<const frontend::PrivateIdentifier&>(*member.property).name;
    const PrivateInfo* info = findPrivateInfo(name);
    if (info == nullptr) {
        error(member, "compiler: undeclared private name #" + name);
        code_->pushUndefined();
        return;
    }
    if (!member.object) {
        error(member, "compiler: private member missing object");
        code_->pushUndefined();
        return;
    }
    compileExpression(*member.object);
    code_->dup();
    if (info->method) {
        code_->getPrivateMethod(name);
    } else if (info->field) {
        code_->getPrivateField(name);
    } else {
        code_->getPrivateGetter(name);
    }

    bool hasSpread = false;
    for (const frontend::NodePtr& argument : node.arguments) {
        if (argument && argument->kind() == NodeKind::SpreadElement) {
            hasSpread = true;
            break;
        }
    }
    if (hasSpread) {
        compileArgumentsArray(node.arguments);
        code_->callMethodSpread();
        return;
    }
    uint32_t argc = 0;
    for (const frontend::NodePtr& argument : node.arguments) {
        if (!argument) continue;
        compileExpression(*argument);
        ++argc;
    }
    code_->callMethod(argc);
}

void Compiler::compileClassElements(const frontend::ClassBody& body) {
    // §15.7.14 step 28：所有计算属性名按声明顺序先求值，静态字段初始化器
    // 与 static block 在其后（step 34）才执行。先把计算键存入临时绑定。
    std::vector<std::string> keyTemps(body.elements.size());
    for (size_t i = 0; i < body.elements.size(); ++i) {
        const frontend::NodePtr& element = body.elements[i];
        if (!element) continue;
        const frontend::Node* key = nullptr;
        bool computed = false;
        if (element->kind() == NodeKind::MethodDefinition) {
            const auto& method =
                static_cast<const frontend::MethodDefinition&>(*element);
            if (method.methodKind == frontend::MethodKind::Constructor) continue;
            key = method.key.get();
            computed = method.computed;
        } else if (element->kind() == NodeKind::PropertyDefinition) {
            const auto& field =
                static_cast<const frontend::PropertyDefinition&>(*element);
            key = field.key.get();
            computed = field.computed;
        }
        if (key == nullptr || !computed) continue;
        std::string temp = "*class-key*" + std::to_string(classKeyTempId_++);
        compileClassKey(*key, true);
        code_->define(temp, true, true, false);
        keyTemps[i] = std::move(temp);
    }

    for (size_t elementIndex = 0; elementIndex < body.elements.size();
         ++elementIndex) {
        const frontend::NodePtr& element = body.elements[elementIndex];
        if (!element) continue;
        switch (element->kind()) {
            case NodeKind::MethodDefinition: {
                const auto& method =
                    static_cast<const frontend::MethodDefinition&>(*element);
                if (method.methodKind == frontend::MethodKind::Constructor) {
                    continue;  // 已作为构造器编译
                }
                if (!method.value ||
                    method.value->kind() != NodeKind::FunctionExpression) {
                    error(*element, "compiler: malformed class method");
                    continue;
                }
                const auto& function =
                    static_cast<const frontend::FunctionExpression&>(
                        *method.value);
                if (method.key &&
                    method.key->kind() == NodeKind::PrivateIdentifier) {
                    const std::string& privateName =
                        static_cast<const frontend::PrivateIdentifier&>(
                            *method.key)
                            .name;
                    std::string privateFnName = "#" + privateName;
                    if (method.methodKind == frontend::MethodKind::Get) {
                        privateFnName = "get " + privateFnName;
                    } else if (method.methodKind == frontend::MethodKind::Set) {
                        privateFnName = "set " + privateFnName;
                    }
                    compileMethodFunction(function, privateFnName);
                    uint32_t privateKind = 0;
                    if (method.methodKind == frontend::MethodKind::Get) {
                        privateKind = 1;
                    }
                    if (method.methodKind == frontend::MethodKind::Set) {
                        privateKind = 2;
                    }
                    uint32_t flags =
                        (method.isStatic ? 1u : 0u) | (privateKind << 1);
                    code_->definePrivateMethod(privateName, flags);
                    break;
                }
                // 访问器函数名带 "get "/"set " 前缀（§15.7.14 / §10.2.9）。
                std::string namePrefix;
                if (method.methodKind == frontend::MethodKind::Get) {
                    namePrefix = "get ";
                } else if (method.methodKind == frontend::MethodKind::Set) {
                    namePrefix = "set ";
                }
                std::string methodName;
                if (!method.computed && method.key &&
                    method.key->kind() == NodeKind::Identifier) {
                    methodName = namePrefix +
                                 static_cast<const frontend::Identifier&>(
                                     *method.key)
                                     .name;
                }
                if (method.computed) {
                    code_->load(keyTemps[elementIndex]);
                } else {
                    compileClassKey(*method.key, false);
                }
                compileMethodFunction(function, methodName);
                if (method.computed) {
                    code_->setFuncNameFromKey(namePrefix);
                }
                uint32_t kind = 0;
                if (method.methodKind == frontend::MethodKind::Get) kind = 1;
                if (method.methodKind == frontend::MethodKind::Set) kind = 2;
                uint32_t flags = (method.isStatic ? 1u : 0u) | (kind << 1);
                code_->defineClassMethod(flags);
                break;
            }
            case NodeKind::PropertyDefinition: {
                const auto& field =
                    static_cast<const frontend::PropertyDefinition&>(*element);
                if (field.key &&
                    field.key->kind() == NodeKind::PrivateIdentifier) {
                    const std::string& privateName =
                        static_cast<const frontend::PrivateIdentifier&>(
                            *field.key)
                            .name;
                    if (field.value) {
                        compileFieldInitializer(*field.value, field.id(),
                                                "#" + privateName);
                    } else {
                        code_->pushUndefined();
                    }
                    code_->definePrivateField(
                        privateName, field.isStatic ? 1u : 0u);
                    break;
                }
                if (field.key) {
                    if (field.computed) {
                        code_->load(keyTemps[elementIndex]);
                    } else {
                        compileClassKey(*field.key, false);
                    }
                } else {
                    error(*element, "compiler: class field missing key");
                    code_->pushUndefined();
                }
                if (field.value) {
                    compileFieldInitializer(
                        *field.value, field.id(),
                        field.computed ? std::string()
                                       : staticKeyName(field.key.get()));
                } else {
                    code_->pushUndefined();
                }
                code_->defineClassField(field.isStatic ? 1u : 0u);
                break;
            }
            case NodeKind::StaticBlock: {
                const auto& block =
                    static_cast<const frontend::StaticBlock&>(*element);
                // 保留构造器：call_method 会消费 receiver；多留一份供
                // set_owner_class 使用后仍保留类声明栈上的构造器。
                code_->dup();
                code_->dup();
                uint32_t skip = code_->jmp();
                uint32_t entryPc = code_->here();
                code_->storeThis();
                code_->pushScope();
                // static block 是独立执行上下文（函数体语义）：其 let/var 不得
                // 提升为全局词法/全局 var，否则会与同名外层绑定冲突。
                const bool savedGlobalCode = globalCode_;
                globalCode_ = false;
                hoistScope(block.body, true);
                // static block 是独立执行上下文：不写外层 eval 完成值槽。
                const bool savedEvalCompletion = evalCompletion_;
                evalCompletion_ = false;
                for (const frontend::NodePtr& statement : block.body) {
                    if (statement) compileStatement(*statement);
                }
                evalCompletion_ = savedEvalCompletion;
                globalCode_ = savedGlobalCode;
                code_->pushUndefined();
                code_->ret();
                uint32_t afterBody = code_->here();
                code_->patchU32(skip + 2, afterBody);
                code_->pushFunction(entryPc, 0, 0);
                code_->setStrict();
                if (const auto* captures =
                        sema_.annotations.get<sema::FunctionCaptures>(
                            element->id())) {
                    for (const std::string& capture : captures->names) {
                        code_->setClosure(capture);
                    }
                }
                // static block 函数需要 ownerClass 才能解析私有名。
                // 栈为 [ctor, receiver, ctor, fn]：swap 后 [ctor, receiver, fn, ctor]，
                // set_owner_class 消费 fn/ctor 并压回 fn → [ctor, receiver, fn]。
                code_->swap();
                code_->setOwnerClass();
                // static block 的 homeObject 是类构造器本身，super 基对象取其
                // [[Prototype]]（父类）（§15.7.14 ClassStaticBlockDefinition）。
                // 栈 [ctor, receiver, fn]：set_home_object 取 size-3 作 homeObject。
                code_->setHomeObject();
                // this = class 构造器；丢弃返回值。
                code_->callMethod(0);
                code_->pop();
                break;
            }
            default:
                error(*element, "compiler: unsupported class element");
                break;
        }
    }
}

void Compiler::compileFieldInitializer(const frontend::Node& value,
                                       frontend::NodeId owner,
                                       std::string_view name) {
    uint32_t skip = code_->jmp();
    uint32_t entryPc = code_->here();
    code_->storeThis();
    code_->pushScope();
    const bool savedInFieldInitializer = inFieldInitializer_;
    inFieldInitializer_ = true;
    // 初始化器是独立函数：其 this 由调用方（实例/构造器）提供，不能按
    // 模块顶层 this=undefined 处理（§15.7.14 静态字段初始化）。
    ++functionDepth_;
    compileNamedExpression(value, name);
    --functionDepth_;
    inFieldInitializer_ = savedInFieldInitializer;
    code_->ret();
    uint32_t afterBody = code_->here();
    code_->patchU32(skip + 2, afterBody);
    code_->pushFunction(entryPc, 0, vm::kFunctionInFieldInitializer);
    code_->setStrict();
    if (const auto* captures =
            sema_.annotations.get<sema::FunctionCaptures>(owner)) {
        for (const std::string& capture : captures->names) {
            code_->setClosure(capture);
        }
    }
}

void Compiler::compileMethodFunction(
    const frontend::FunctionExpression& function, std::string_view name) {
    if (!function.body) {
        error(function, "compiler: class method missing body");
        code_->pushUndefined();
        return;
    }
    compileFunctionObject(function, function.params, *function.body, false,
                          name, function.generator, function.async, true,
                          false, true);
}

void Compiler::compileClassKey(const frontend::Node& key, bool computed) {
    if (computed) {
        compileExpression(key);
        // 计算属性名按 ToPropertyKey 求值（§13.2.5.5 / §7.1.19）。
        code_->toPropertyKey();
        return;
    }
    switch (key.kind()) {
        case NodeKind::Identifier:
            code_->push(static_cast<const frontend::Identifier&>(key).name);
            return;
        case NodeKind::StringLiteral:
            code_->push(static_cast<const frontend::StringLiteral&>(key).value);
            return;
        case NodeKind::NumericLiteral:
            compileNumericLiteral(
                static_cast<const frontend::NumericLiteral&>(key));
            return;
        case NodeKind::BigIntLiteral: {
            const auto& literal =
                static_cast<const frontend::BigIntLiteral&>(key);
            code_->pushBigInt(literal.digits,
                              static_cast<uint32_t>(literal.radix));
            return;
        }
        case NodeKind::PrivateIdentifier:
            error(key, "compiler: private class elements not supported");
            code_->pushUndefined();
            return;
        default:
            error(key, "compiler: unsupported class element key");
            code_->pushUndefined();
            return;
    }
}

void Compiler::compileFunctionObject(const Node& node,
                                     const frontend::NodeList& params,
                                     const Node& body, bool arrow,
                                     std::string_view name, bool generator,
                                     bool async, bool method,
                                     bool namedExpression, bool classMethod) {
    // 函数严格性：class 方法恒严格；对象字面量方法按 Sema 标注（可非严格）。
    const sema::FunctionInfo* info =
        sema_.annotations.get<sema::FunctionInfo>(node.id());
    const bool strict = classMethod || (info != nullptr && info->isStrict);

    // 函数体内联在当前位置，执行路径先跳过它。
    uint32_t skip = code_->jmp();
    uint32_t entryPc = code_->here();
    // 普通函数是 arguments 与字段初始化器上下文的边界；箭头继承外层。
    const bool savedInFieldInitializer = inFieldInitializer_;
    if (!arrow) inFieldInitializer_ = false;
    // 尾位置上下文按函数边界重置：生成器/async/构造器内不做尾调用。
    const int savedTailUnsafe = tailUnsafeDepth_;
    const bool savedAsyncGeneratorBody = asyncGeneratorBody_;
    const bool isConstructor = info != nullptr && info->isConstructor;
    tailUnsafeDepth_ = (generator || async || isConstructor) ? 1 : 0;
    asyncGeneratorBody_ = generator && async;
    compileFunctionBody(params, body, arrow || method, false, !arrow, strict,
                        generator, node.id());
    asyncGeneratorBody_ = savedAsyncGeneratorBody;
    tailUnsafeDepth_ = savedTailUnsafe;
    inFieldInitializer_ = savedInFieldInitializer;
    uint32_t afterBody = code_->here();
    code_->patchU32(skip + 2, afterBody);

    uint32_t paramCount = 0;
    uint32_t lengthCount = 0;
    bool lengthStopped = false;
    bool hasRest = false;
    for (const frontend::NodePtr& param : params) {
        if (!param) continue;
        if (param->kind() == NodeKind::Identifier ||
            param->kind() == NodeKind::ArrayPattern ||
            param->kind() == NodeKind::ObjectPattern ||
            param->kind() == NodeKind::AssignmentPattern) {
            ++paramCount;
            // length：默认值之前的形参个数（§10.2.9）。
            if (!lengthStopped) {
                if (param->kind() == NodeKind::AssignmentPattern) {
                    lengthStopped = true;
                } else {
                    ++lengthCount;
                }
            }
        } else if (param->kind() == NodeKind::RestElement) {
            hasRest = true;
            lengthStopped = true;
        } else {
            error(*param, "compiler: unsupported parameter pattern");
        }
    }

    // arguments（§10.4.4）：非箭头函数都创建；仅非严格 + 简单形参列表建立映射。
    std::vector<std::string> paramNames;
    bool simpleParams = true;
    for (const frontend::NodePtr& param : params) {
        if (param && param->kind() == NodeKind::Identifier) {
            paramNames.push_back(
                static_cast<const frontend::Identifier&>(*param).name);
        } else if (param) {
            simpleParams = false;
        }
    }
    const bool mapped = !arrow && !strict && simpleParams;

    // 形参已绑定名为 arguments 的标识符时不创建 arguments 对象（§10.4.4
    // FunctionDeclarationInstantiation 的 argumentsObjectNeeded）。
    bool hasArgumentsParam = false;
    for (const frontend::NodePtr& param : params) {
        if (!param) continue;
        std::vector<std::string> boundNames;
        collectPatternNames(*param, boundNames);
        for (const std::string& boundName : boundNames) {
            if (boundName == "arguments") {
                hasArgumentsParam = true;
                break;
            }
        }
        if (hasArgumentsParam) break;
    }

    uint32_t flags = 0;
    if (hasRest) flags |= vm::kFunctionHasRest;
    if (arrow) flags |= vm::kFunctionArrow;
    // 派生构造器内的箭头可能调用 super()：捕获定义点环境链，调用期才能
    // 找到外层构造器的函数环境执行 BindThisValue。
    if (arrow && info != nullptr && info->lexicalSuperCall) {
        flags |= vm::kFunctionLexicalSuper;
    }
    // arguments 对象按需创建：仅当函数体（含默认参数与嵌套箭头）静态引用
    // arguments，或含直接 eval（动态读取）时才需要。info 缺失时保守创建。
    const bool needsArguments =
        info == nullptr || info->usesArguments || info->hasDirectEval;
    if (!arrow && !hasArgumentsParam && needsArguments) {
        flags |= vm::kFunctionHasArguments;
    }
    if (arrow && inFieldInitializer_) flags |= vm::kFunctionInFieldInitializer;
    if (mapped) flags |= vm::kFunctionArgumentsMapped;
    if (method) {
        // class 方法/字段初始化器：不可构造；生成器方法仍有 prototype
        // （挂 %GeneratorPrototype% / %AsyncGeneratorPrototype%）。
        if (generator && async) {
            flags |= vm::kFunctionGenerator | vm::kFunctionAsyncGenerator |
                     vm::kFunctionHasPrototype;
        } else if (generator) {
            flags |= vm::kFunctionGenerator | vm::kFunctionHasPrototype;
        } else if (async) {
            flags |= vm::kFunctionAsync;
        }
    } else if (generator && async) {
        // async generator：不可构造，有 prototype（挂 %AsyncGeneratorPrototype%）。
        flags |= vm::kFunctionGenerator | vm::kFunctionAsyncGenerator |
                 vm::kFunctionHasPrototype;
    } else if (generator) {
        // 生成器函数不可构造，但有 prototype 属性（其原型链挂 %GeneratorPrototype%）。
        flags |= vm::kFunctionGenerator | vm::kFunctionHasPrototype;
    } else if (async) {
        // async 函数不可构造、无 prototype 属性。
        flags |= vm::kFunctionAsync;
    } else if (!arrow) {
        flags |= vm::kFunctionConstructible | vm::kFunctionHasPrototype;
    }
    const frontend::SourceRange fnRange = functionSourceRange(node);
    const uint32_t sourceOffset =
        static_cast<uint32_t>(fnRange.start.offset);
    const uint32_t sourceLength = static_cast<uint32_t>(
        fnRange.end.offset > fnRange.start.offset
            ? fnRange.end.offset - fnRange.start.offset
            : 0);
    // 闭包捕获布局（ADR-070 Phase 3）：预留静态槽位后再逐个按槽位捕获。
    const sema::FunctionLayout* fnLayout =
        sema_.annotations.get<sema::FunctionLayout>(node.id());
    const uint32_t captureSlotCount =
        fnLayout != nullptr ? fnLayout->captureSlotCount : 0;
    code_->pushFunction(entryPc, paramCount, flags, sourceOffset, sourceLength,
                        captureSlotCount);
    if (lengthCount != paramCount) code_->setFunctionLength(lengthCount);
    // 非严格普通函数带自有 caller/arguments（Annex B.3.5）；严格函数、方法、
    // 生成器/async、箭头不创建（§10.2.1.2）。
    if (!strict && !arrow && !generator && !async && !method) {
        code_->setFunctionSloppy();
    }
    if (mapped) code_->setParamNames(paramNames);
    if (strict) code_->setStrict();

    if (!name.empty()) {
        // 具名函数表达式的名字是函数自身闭包作用域内的不可变绑定；
        // 函数声明/方法的名字属于外层绑定，不能在此重复定义。
        if (namedExpression) {
            code_->setFuncNameBinding(name);
        } else {
            code_->setFuncName(name);
        }
    }

    // Sema 的捕获列表（穿透捕获）：逐个从定义点作用域链绑进闭包。
    if (const auto* captures =
            sema_.annotations.get<sema::FunctionCaptures>(node.id())) {
        for (const std::string& capture : captures->names) {
            if (fnLayout != nullptr) {
                const auto it = fnLayout->captures.find(capture);
                if (it != fnLayout->captures.end()) {
                    code_->setClosureAt(capture, it->second);
                    continue;
                }
            }
            code_->setClosure(capture);
        }
    }

    // 箭头函数在定义点焊死外层 this（class 方法不绑定），并继承外层
    // [[HomeObject]]（箭头自身没有，super 解析走外层方法）。
    if (arrow && !method) {
        code_->inheritHomeObject();
        code_->inheritNewTarget();
        // 派生构造器内的箭头可能出现在 super() 之前：此时 this 尚未初始化，
        // 不能在此读取。改为调用期沿捕获的环境链取外层 this（见 FunctionInvoke）。
        const bool lexicalSuper =
            info != nullptr && info->lexicalSuperCall;
        if (!lexicalSuper) {
            code_->loadThis();
            code_->bindThis();
        }
    }
}

void Compiler::compileFunctionBody(const frontend::NodeList& params,
                                   const Node& body, bool arrow,
                                   bool initInstanceElements,
                                   bool hasArguments, bool strict,
                                   bool generatorBody,
                                   frontend::NodeId functionId) {
    // 函数体是独立执行上下文：不写外层 eval 的完成值槽。
    ++functionDepth_;
    const sema::FunctionLayout* savedLayout = layout_;
    const bool savedSlotOps = slotOps_;
    // 函数体有自己的帧布局，不属于外层块作用域。
    const sema::BlockLayout* savedBlockLayout = blockLayout_;
    const frontend::NodeId savedBlockScopeId = blockScopeId_;
    blockLayout_ = nullptr;
    blockScopeId_ = 0;
    layout_ = sema_.annotations.get<sema::FunctionLayout>(functionId);
    // 直接 eval 可向函数作用域动态插入同名绑定，静态槽位不再可靠：整函数
    // 回退到按名字路径。eval 代码本身继承调用方环境，同样不槽位化。
    const auto* programInfo =
        sema_.annotations.get<sema::ProgramInfo>(program_.id());
    slotOps_ = layout_ != nullptr && !options_.eval &&
               program_.sourceType != SourceType::Eval &&
               (programInfo == nullptr || !programInfo->hasDirectEval);
    if (slotOps_ && layout_->argumentsSlotCount > 0) {
        code_->reserveSlots(1, layout_->argumentsSlotCount);
    }
    const bool savedEvalCompletion = evalCompletion_;
    evalCompletion_ = false;
    const bool savedGlobalCode = globalCode_;
    globalCode_ = false;
    const bool savedHasArguments = hasArgumentsBinding_;
    hasArgumentsBinding_ = hasArguments;
    const bool savedStrict = strict_;
    strict_ = strict;
    // 形参建槽（argument_scope）：先全部置 TDZ，再按从左到右的顺序初始化，
    // 使默认值引用自身/后续形参时抛 ReferenceError（§10.2.1.2）。
    // sloppy 下重复形参共享同一绑定，只建一次槽。
    std::unordered_set<std::string> definedParams;
    auto defineParam = [&](const std::string& name) {
        if (!definedParams.insert(name).second) return;
        code_->pushUninitialized();
        uint32_t slot = 0;
        if (layout_ != nullptr && functionSlot(layout_->arguments, name, slot)) {
            code_->defineSlot(1, slot, name, true, false, true);
        } else {
            code_->define(name, true, false, true);
        }
    };
    for (const frontend::NodePtr& param : params) {
        if (!param) continue;
        if (param->kind() == NodeKind::Identifier) {
            const auto& id = static_cast<const frontend::Identifier&>(*param);
            defineParam(id.name);
        } else if (param->kind() == NodeKind::RestElement) {
            const auto& rest = static_cast<const frontend::RestElement&>(*param);
            if (rest.argument) {
                std::vector<std::string> names;
                collectPatternNames(*rest.argument, names);
                for (const std::string& name : names) defineParam(name);
            }
        } else if (param->kind() == NodeKind::ArrayPattern ||
                   param->kind() == NodeKind::ObjectPattern ||
                   param->kind() == NodeKind::AssignmentPattern) {
            std::vector<std::string> names;
            collectPatternNames(*param, names);
            for (const std::string& name : names) defineParam(name);
        } else {
            error(*param, "compiler: unsupported parameter pattern");
        }
    }

    // 非简单形参列表：形参求值期间标记 param-init，供直接 eval 的 var
    // 声明检测与形参同名（§9.2.12 step 20 注）。
    bool hasParameterExpressions = false;
    for (const frontend::NodePtr& param : params) {
        if (param && param->kind() != NodeKind::Identifier) {
            hasParameterExpressions = true;
            break;
        }
    }
    if (hasParameterExpressions) code_->markParamInit();

    // 栈顶是 self，先消费；随后按顺序绑定实参（栈上 argv0 在顶）。
    code_->storeThis();
    if (initInstanceElements) code_->initInstanceElements();
    // 重复形参共享绑定：后续同名参数用 store 覆盖（最后一个实参生效）。
    std::unordered_set<std::string> initializedParams;
    for (const frontend::NodePtr& param : params) {
        if (!param) continue;
        if (param->kind() == NodeKind::Identifier) {
            const auto& id = static_cast<const frontend::Identifier&>(*param);
            if (initializedParams.insert(id.name).second) {
                code_->initialize(id.name);
            } else {
                code_->store(id.name);
            }
        } else if (param->kind() == NodeKind::RestElement) {
            const auto& rest = static_cast<const frontend::RestElement&>(*param);
            code_->restArgs();
            if (rest.argument) {
                compileBindingPattern(*rest.argument, true, 0);
            } else {
                code_->pop();
            }
        } else if (param->kind() == NodeKind::ArrayPattern ||
                   param->kind() == NodeKind::ObjectPattern ||
                   param->kind() == NodeKind::AssignmentPattern) {
            compileBindingPattern(*param, true, 0);
        }
    }

    // 简单形参列表（全部是标识符）时规范只建一个函数环境记录（§10.2.1.2），
    // 参数作用域可直接复用为函数体作用域，省去每调用一次的作用域分配。
    bool simpleParams = true;
    for (const frontend::NodePtr& param : params) {
        if (param && param->kind() != NodeKind::Identifier) {
            simpleParams = false;
            break;
        }
    }
    if (simpleParams) {
        code_->mergeBodyScope();
    } else {
        code_->pushVarScope();
    }
    if (slotOps_ && layout_->bodySlotCount > 0) {
        code_->reserveSlots(2, layout_->bodySlotCount);
    }

    // 生成器参数绑定在调用时同步完成；BodyStart 让调用方在此保存现场、
    // 创建协程，函数体待首次 next() 才执行（§27.5.1.1 / §27.6.1.1）。
    if (generatorBody) code_->bodyStart();

    if (arrow && body.kind() != NodeKind::BlockStatement) {
        // 表达式体箭头：表达式值即返回值。
        compileExpression(body);
        code_->ret();
        evalCompletion_ = savedEvalCompletion;
        hasArgumentsBinding_ = savedHasArguments;
        strict_ = savedStrict;
        globalCode_ = savedGlobalCode;
        layout_ = savedLayout;
        slotOps_ = savedSlotOps;
        blockLayout_ = savedBlockLayout;
        blockScopeId_ = savedBlockScopeId;
        --functionDepth_;
        return;
    }

    if (body.kind() == NodeKind::BlockStatement) {
        const auto& block = static_cast<const frontend::BlockStatement&>(body);
        const auto* savedParamNames = paramNames_;
        paramNames_ = &definedParams;
        // B.3.3.1：函数体内块级函数声明的早期错误门控；形参同名也跳过。
        const auto savedGated = gatedAnnexBFunctions_;
        gatedAnnexBFunctions_.clear();
        if (!strict_) computeAnnexBGated(block.body, definedParams);
        hoistScope(block.body, true, false, true);
        paramNames_ = savedParamNames;
        for (const frontend::NodePtr& statement : block.body) {
            if (statement) compileStatement(*statement);
        }
        gatedAnnexBFunctions_ = savedGated;
    } else {
        error(body, "compiler: unsupported function body");
    }

    // 编译器统一补隐式 return undefined（ADR-024）。
    code_->pushUndefined();
    code_->ret();
    evalCompletion_ = savedEvalCompletion;
    hasArgumentsBinding_ = savedHasArguments;
    strict_ = savedStrict;
    globalCode_ = savedGlobalCode;
    layout_ = savedLayout;
    slotOps_ = savedSlotOps;
    blockLayout_ = savedBlockLayout;
    blockScopeId_ = savedBlockScopeId;
    --functionDepth_;
}

// —— 声明提升 ——

const Node* Compiler::declarationOf(const Node& node) {
    switch (node.kind()) {
        case NodeKind::ExportNamedDeclaration:
            return static_cast<const frontend::ExportNamedDeclaration&>(node)
                .declaration.get();
        case NodeKind::ExportDefaultDeclaration:
            return static_cast<const frontend::ExportDefaultDeclaration&>(node)
                .declaration.get();
        default:
            return &node;
    }
}

bool Compiler::usesDefaultSlot(
    const frontend::ExportDefaultDeclaration& node) {
    if (!node.declaration) return false;
    const Node& declaration = *node.declaration;
    if (declaration.kind() == NodeKind::FunctionDeclaration) {
        const auto& function =
            static_cast<const frontend::FunctionDeclaration&>(declaration);
        return !(function.id &&
                 function.id->kind() == NodeKind::Identifier);
    }
    if (declaration.kind() == NodeKind::ClassDeclaration) {
        const auto& klass =
            static_cast<const frontend::ClassDeclaration&>(declaration);
        return !(klass.id && klass.id->kind() == NodeKind::Identifier);
    }
    return true;
}

void Compiler::hoistScope(const frontend::NodeList& body, bool varScope,
                          bool annexB, bool functionBody) {
    hoistSlots(body, varScope, functionBody);
    hoistFunctions(body, annexB);
}

void Compiler::hoistSlots(const frontend::NodeList& body, bool varScope,
                          bool functionBody) {
    std::unordered_set<std::string> varNames;
    if (varScope) hoistVarSlots(body, false, &varNames);
    hoistLexicalSlots(body, varScope && globalCode_, functionBody);

    // 直接函数声明：先建 undefined 槽（函数对象在 hoistFunctions 创建）。
    for (const frontend::NodePtr& statement : body) {
        const Node* declaration = statement ? declarationOf(*statement)
                                            : nullptr;
        if (declaration == nullptr ||
            declaration->kind() != NodeKind::FunctionDeclaration) {
            continue;
        }
        const auto& function =
            static_cast<const frontend::FunctionDeclaration&>(*declaration);
        if (!function.id || function.id->kind() != NodeKind::Identifier) {
            // 匿名 export default function 由隐藏槽位承载。
            if (statement->kind() != NodeKind::ExportDefaultDeclaration) {
                error(*statement, "compiler: function declaration missing name");
            }
            continue;
        }
        const std::string& name =
            static_cast<const frontend::Identifier&>(*function.id).name;
        if (globalCode_ && varScope) {
            // 全局函数声明：属性落到 global object（CreateGlobalFunctionBinding）。
            code_->declareGlobalFunction(name);
        } else if (varNames.count(name) != 0) {
            // 同名 var 已建槽：函数声明复用该绑定，不再重复 define
            // （§10.2.1.3 中 var 与函数声明同名合法）。
        } else if (!varScope && !strict_) {
            // Annex B B.3.3.4/B.3.3.5：sloppy 块级（含 switch CaseBlock）
            // 重复函数声明共享同一绑定，后声明覆盖前声明。
            code_->pushUndefined();
            code_->defineIfMissing(name);
        } else {
            code_->pushUndefined();
            if (functionBody) {
                emitDefineFromStack(name, true, true, true);
            } else if (!emitBlockDefineFromStack(name, true, true, true)) {
                code_->define(name, true, true, true);
            }
        }
    }
}

void Compiler::hoistVarSlots(const frontend::NodeList& body, bool declare,
                             std::unordered_set<std::string>* outNames) {
    // var：递归收集（不进入嵌套函数），在函数/模块/eval 变量环境建槽。
    std::vector<std::string> varNames;
    for (const frontend::NodePtr& statement : body) {
        if (!statement) continue;
        collectVarNames(*statement, varNames);
        // Annex B.3.3：非严格模式下块级/if 子句函数声明也建 var 绑定。
        if (!strict_) collectAnnexBFunctionNames(*statement, varNames, true);
    }
    std::unordered_set<std::string> seen;
    for (const std::string& name : varNames) {
        if (!seen.insert(name).second) continue;
        if (outNames != nullptr) outNames->insert(name);
        // 函数已有隐式 arguments 绑定：var arguments 是 no-op（§10.2.1.2）。
        if (hasArgumentsBinding_ && name == "arguments") continue;
        // var 与形参同名：不新建槽、不覆盖形参值（§10.2.1.2）。
        if (paramNames_ != nullptr && paramNames_->count(name) != 0) continue;
        if (declare) {
            code_->declareVar(name);
        } else if (globalCode_) {
            // 脚本全局 var：属性落到 global object（CreateGlobalVarBinding）。
            code_->declareGlobalVar(name);
        } else {
            code_->pushUndefined();
            emitDefineFromStack(name, true, true, true);
        }
    }
}

void Compiler::hoistLexicalSlots(const frontend::NodeList& body,
                                 bool globalLexical, bool functionBody) {
    // 直接 let/const：建 uninitialized 槽（TDZ）。
    for (const frontend::NodePtr& statement : body) {
        const Node* declaration = statement ? declarationOf(*statement)
                                            : nullptr;
        if (declaration != nullptr &&
            declaration->kind() == NodeKind::ClassDeclaration) {
            const auto& klass =
                static_cast<const frontend::ClassDeclaration&>(*declaration);
            if (klass.id && klass.id->kind() == NodeKind::Identifier) {
                const std::string& name =
                    static_cast<const frontend::Identifier&>(*klass.id).name;
                code_->pushUninitialized();
                if (globalLexical) {
                    code_->checkGlobalLexical(name);
                    code_->defineGlobalLexical(name, true, false);
                } else if (functionBody) {
                    emitDefineFromStack(name, true, false, false);
                } else if (!emitBlockDefineFromStack(name, true, false, false)) {
                    code_->define(name, true, false);
                }
            }
            continue;
        }
        if (declaration == nullptr ||
            declaration->kind() != NodeKind::VariableDeclaration) {
            continue;
        }
        const auto& variables =
            static_cast<const frontend::VariableDeclaration&>(*declaration);
        if (variables.variableKind == frontend::VariableKind::Var) continue;
        bool mutableBinding =
            variables.variableKind == frontend::VariableKind::Let;
        for (const frontend::NodePtr& declarator : variables.declarations) {
            if (!declarator ||
                declarator->kind() != NodeKind::VariableDeclarator) {
                continue;
            }
            const auto& decl =
                static_cast<const frontend::VariableDeclarator&>(*declarator);
            if (!decl.id) continue;
            std::vector<std::string> names;
            collectPatternNames(*decl.id, names);
            for (const std::string& name : names) {
                code_->pushUninitialized();
                if (globalLexical) {
                    code_->checkGlobalLexical(name);
                    code_->defineGlobalLexical(name, mutableBinding, false);
                } else if (functionBody) {
                    emitDefineFromStack(name, mutableBinding, false, false);
                } else if (!emitBlockDefineFromStack(name, mutableBinding, false,
                                                     false)) {
                    code_->define(name, mutableBinding, false);
                }
            }
        }
    }
}

void Compiler::hoistFunctions(const frontend::NodeList& body, bool annexB) {
    for (const frontend::NodePtr& statement : body) {
        const Node* declaration = statement ? declarationOf(*statement)
                                            : nullptr;
        if (declaration == nullptr ||
            declaration->kind() != NodeKind::FunctionDeclaration) {
            continue;
        }
        const auto& function =
            static_cast<const frontend::FunctionDeclaration&>(*declaration);
        if (!function.id || function.id->kind() != NodeKind::Identifier ||
            !function.body) {
            continue;
        }
        const std::string& name =
            static_cast<const frontend::Identifier&>(*function.id).name;
        compileFunctionObject(*declaration, function.params, *function.body,
                              false, name, function.generator,
                              function.async);
        code_->store(name);
        // Annex B.3.3：块级函数在块入口同步写入外层 var 绑定。
        // 仅适用于普通 FunctionDeclaration（生成器/async 不在 Annex B 范围）。
        if (annexB && !strict_ && !function.generator && !function.async &&
            gatedAnnexBFunctions_.count(declaration) == 0) {
            code_->load(name);
            if (globalCode_) {
                code_->storeGlobalVar(name);
            } else {
                code_->storeVar(name);
            }
        }
    }
}

void Compiler::compileAnnexBFunction(
    const frontend::FunctionDeclaration& function, bool blockScoped) {
    if (!function.id || function.id->kind() != NodeKind::Identifier ||
        !function.body) {
        return;
    }
    const std::string& name =
        static_cast<const frontend::Identifier&>(*function.id).name;
    if (blockScoped) code_->pushScope();
    if (blockScoped) {
        code_->pushUndefined();
        code_->define(name);
    }
    compileFunctionObject(function, function.params, *function.body, false,
                          name, function.generator, function.async);
    code_->store(name);
    if (blockScoped) {
        // 同步写入外层变量环境（Annex B.3.3）；被 B.3.3.3 门控的声明不写回。
        if (gatedAnnexBFunctions_.count(&function) == 0) {
            code_->load(name);
            if (globalCode_) {
                code_->storeGlobalVar(name);
            } else {
                code_->storeVar(name);
            }
        }
        code_->popScope();
    }
}

void Compiler::checkGlobalScriptDeclarations(const frontend::NodeList& body) {
    // 1. lexNames：与既有 var/lexical/受限全局属性冲突 → SyntaxError。
    for (const frontend::NodePtr& statement : body) {
        const Node* declaration = statement ? declarationOf(*statement)
                                            : nullptr;
        if (declaration == nullptr) continue;
        if (declaration->kind() == NodeKind::ClassDeclaration) {
            const auto& klass =
                static_cast<const frontend::ClassDeclaration&>(*declaration);
            if (klass.id && klass.id->kind() == NodeKind::Identifier) {
                code_->checkGlobalLexical(
                    static_cast<const frontend::Identifier&>(*klass.id).name);
            }
            continue;
        }
        if (declaration->kind() != NodeKind::VariableDeclaration) continue;
        const auto& variables =
            static_cast<const frontend::VariableDeclaration&>(*declaration);
        if (variables.variableKind == frontend::VariableKind::Var) continue;
        for (const frontend::NodePtr& declarator : variables.declarations) {
            if (!declarator ||
                declarator->kind() != NodeKind::VariableDeclarator) {
                continue;
            }
            const auto& decl =
                static_cast<const frontend::VariableDeclarator&>(*declarator);
            if (!decl.id) continue;
            std::vector<std::string> names;
            collectPatternNames(*decl.id, names);
            for (const std::string& name : names) {
                code_->checkGlobalLexical(name);
            }
        }
    }

    // 2. varNames（含函数声明名）：与既有 lexical 冲突 → SyntaxError；
    //    CanDeclareGlobalVar 失败 → TypeError。
    std::vector<std::string> varNames;
    for (const frontend::NodePtr& statement : body) {
        if (!statement) continue;
        collectVarNames(*statement, varNames);
        if (!strict_) collectAnnexBFunctionNames(*statement, varNames, true);
        const Node* declaration = declarationOf(*statement);
        if (declaration != nullptr &&
            declaration->kind() == NodeKind::FunctionDeclaration) {
            const auto& function =
                static_cast<const frontend::FunctionDeclaration&>(*declaration);
            if (function.id && function.id->kind() == NodeKind::Identifier) {
                varNames.push_back(
                    static_cast<const frontend::Identifier&>(*function.id).name);
            }
        }
    }
    std::unordered_set<std::string> seen;
    for (const std::string& name : varNames) {
        if (!seen.insert(name).second) continue;
        code_->checkGlobalVar(name);
    }

    // 3. 函数声明：CanDeclareGlobalFunction（不可配置属性冲突 → TypeError）。
    for (const frontend::NodePtr& statement : body) {
        const Node* declaration = statement ? declarationOf(*statement)
                                            : nullptr;
        if (declaration == nullptr ||
            declaration->kind() != NodeKind::FunctionDeclaration) {
            continue;
        }
        const auto& function =
            static_cast<const frontend::FunctionDeclaration&>(*declaration);
        if (!function.id || function.id->kind() != NodeKind::Identifier ||
            !function.body) {
            continue;
        }
        code_->checkGlobalFunction(
            static_cast<const frontend::Identifier&>(*function.id).name);
    }
}

void Compiler::checkEvalGlobalFunctions(const frontend::NodeList& body) {
    for (const frontend::NodePtr& statement : body) {
        const Node* declaration = statement ? declarationOf(*statement)
                                            : nullptr;
        if (declaration == nullptr ||
            declaration->kind() != NodeKind::FunctionDeclaration) {
            continue;
        }
        const auto& function =
            static_cast<const frontend::FunctionDeclaration&>(*declaration);
        if (!function.id || function.id->kind() != NodeKind::Identifier ||
            !function.body) {
            continue;
        }
        code_->checkGlobalFunction(
            static_cast<const frontend::Identifier&>(*function.id).name);
    }
}

void Compiler::hoistEvalFunctions(const frontend::NodeList& body) {
    // sloppy eval：函数声明进入变量环境；declareVar 只补缺失槽，
    // 随后 storeEvalFunction 覆盖为函数对象（全局走 CreateGlobalFunctionBinding）。
    for (const frontend::NodePtr& statement : body) {
        const Node* declaration = statement ? declarationOf(*statement)
                                            : nullptr;
        if (declaration == nullptr ||
            declaration->kind() != NodeKind::FunctionDeclaration) {
            continue;
        }
        const auto& function =
            static_cast<const frontend::FunctionDeclaration&>(*declaration);
        if (!function.id || function.id->kind() != NodeKind::Identifier ||
            !function.body) {
            continue;
        }
        code_->checkGlobalFunction(
            static_cast<const frontend::Identifier&>(*function.id).name);
    }
    // sloppy eval：函数声明进入变量环境；declareVar 只补缺失槽，
    // 随后 storeEvalFunction 覆盖为函数对象（全局走 CreateGlobalFunctionBinding）。
    for (const frontend::NodePtr& statement : body) {
        const Node* declaration = statement ? declarationOf(*statement)
                                            : nullptr;
        if (declaration == nullptr ||
            declaration->kind() != NodeKind::FunctionDeclaration) {
            continue;
        }
        const auto& function =
            static_cast<const frontend::FunctionDeclaration&>(*declaration);
        if (!function.id || function.id->kind() != NodeKind::Identifier ||
            !function.body) {
            continue;
        }
        const std::string& name =
            static_cast<const frontend::Identifier&>(*function.id).name;
        code_->declareVar(name);
        compileFunctionObject(*declaration, function.params, *function.body,
                              false, name, function.generator,
                              function.async);
        code_->storeEvalFunction(name);
    }
}

// —— B.3.3.3 早期错误门控 ——
//
// 判定“把块级 FunctionDeclaration f 原地替换成 var f 是否会给 eval body
// 带来 Early Error”。冲突来源是各层词法作用域里的同名声明：块/switch 的
// let/const/class/块级函数、for 头部 let/const、catch 解构参数、eval 顶层
// let/const/class。简单标识符 catch 参数按 B.3.5 例外放行。函数边界不再下探。

namespace {

// 把 let/const/class 声明的名字加入 names（var 与函数声明不算词法名）。
void addEvalLexicalNames(const frontend::Node& node,
                         std::unordered_set<std::string>& names) {
    if (node.kind() == NodeKind::VariableDeclaration) {
        const auto& declaration =
            static_cast<const frontend::VariableDeclaration&>(node);
        if (declaration.variableKind == frontend::VariableKind::Var) return;
        for (const frontend::NodePtr& declarator : declaration.declarations) {
            if (!declarator ||
                declarator->kind() != NodeKind::VariableDeclarator) {
                continue;
            }
            const auto& entry =
                static_cast<const frontend::VariableDeclarator&>(*declarator);
            if (!entry.id) continue;
            std::vector<std::string> bound;
            collectPatternNames(*entry.id, bound);
            names.insert(bound.begin(), bound.end());
        }
        return;
    }
    if (node.kind() == NodeKind::ClassDeclaration) {
        const auto& klass =
            static_cast<const frontend::ClassDeclaration&>(node);
        if (klass.id && klass.id->kind() == NodeKind::Identifier) {
            names.insert(
                static_cast<const frontend::Identifier&>(*klass.id).name);
        }
    }
}

}  // namespace

void Compiler::gateEvalFunction(
    const frontend::Node& declaration,
    const std::unordered_set<std::string>& conflict) {
    const auto& function =
        static_cast<const frontend::FunctionDeclaration&>(declaration);
    if (function.generator || function.async) return;
    if (!function.id || function.id->kind() != NodeKind::Identifier) return;
    const std::string& name =
        static_cast<const frontend::Identifier&>(*function.id).name;
    if (conflict.count(name) != 0) {
        gatedAnnexBFunctions_.insert(&declaration);
    }
}

void Compiler::computeAnnexBGated(
    const frontend::NodeList& body,
    const std::unordered_set<std::string>& extraConflict) {
    gatedAnnexBFunctions_.clear();
    walkEvalStatements(body, extraConflict, false);
}

void Compiler::walkEvalStatements(
    const frontend::NodeList& body,
    const std::unordered_set<std::string>& outer, bool blockLevel) {
    std::unordered_set<std::string> lexical;   // let/const/class
    std::unordered_set<std::string> functions;  // 块级函数声明
    for (const frontend::NodePtr& statement : body) {
        if (!statement) continue;
        if (statement->kind() == NodeKind::FunctionDeclaration) {
            const auto& function =
                static_cast<const frontend::FunctionDeclaration&>(*statement);
            if (!function.generator && !function.async && function.id &&
                function.id->kind() == NodeKind::Identifier) {
                functions.insert(
                    static_cast<const frontend::Identifier&>(*function.id).name);
            }
            continue;
        }
        addEvalLexicalNames(*statement, lexical);
    }

    // 直接块级函数候选：与祖先作用域或本层 let/const/class 冲突即门控。
    std::unordered_set<std::string> conflict = outer;
    conflict.insert(lexical.begin(), lexical.end());
    // 嵌套作用域可见的名字：祖先 + 本层词法名 +（块级时）本层函数名。
    std::unordered_set<std::string> childOuter = outer;
    childOuter.insert(lexical.begin(), lexical.end());
    if (blockLevel) childOuter.insert(functions.begin(), functions.end());

    for (const frontend::NodePtr& statement : body) {
        if (!statement) continue;
        if (statement->kind() == NodeKind::FunctionDeclaration) {
            if (blockLevel) gateEvalFunction(*statement, conflict);
            continue;  // 不进入函数体
        }
        walkEvalStatement(statement, childOuter);
    }
}

void Compiler::walkEvalStatement(
    const frontend::NodePtr& statement,
    const std::unordered_set<std::string>& outer) {
    if (!statement) return;
    // 循环/if/标签体上的函数声明按合成块处理：var 落在当前作用域。
    auto handleBody = [&](const frontend::NodePtr& body,
                          const std::unordered_set<std::string>& scope) {
        if (!body) return;
        if (body->kind() == NodeKind::FunctionDeclaration) {
            gateEvalFunction(*body, scope);
        } else {
            walkEvalStatement(body, scope);
        }
    };

    switch (statement->kind()) {
        case NodeKind::BlockStatement: {
            const auto& block =
                static_cast<const frontend::BlockStatement&>(*statement);
            walkEvalStatements(block.body, outer, true);
            return;
        }
        case NodeKind::IfStatement: {
            const auto& node =
                static_cast<const frontend::IfStatement&>(*statement);
            handleBody(node.consequent, outer);
            handleBody(node.alternate, outer);
            return;
        }
        case NodeKind::ForStatement: {
            const auto& node =
                static_cast<const frontend::ForStatement&>(*statement);
            std::unordered_set<std::string> head = outer;
            if (node.init) addEvalLexicalNames(*node.init, head);
            handleBody(node.body, head);
            return;
        }
        case NodeKind::ForInStatement: {
            const auto& node =
                static_cast<const frontend::ForInStatement&>(*statement);
            std::unordered_set<std::string> head = outer;
            if (node.left) addEvalLexicalNames(*node.left, head);
            handleBody(node.body, head);
            return;
        }
        case NodeKind::ForOfStatement: {
            const auto& node =
                static_cast<const frontend::ForOfStatement&>(*statement);
            std::unordered_set<std::string> head = outer;
            if (node.left) addEvalLexicalNames(*node.left, head);
            handleBody(node.body, head);
            return;
        }
        case NodeKind::WhileStatement: {
            const auto& node =
                static_cast<const frontend::WhileStatement&>(*statement);
            handleBody(node.body, outer);
            return;
        }
        case NodeKind::DoWhileStatement: {
            const auto& node =
                static_cast<const frontend::DoWhileStatement&>(*statement);
            handleBody(node.body, outer);
            return;
        }
        case NodeKind::WithStatement: {
            const auto& node =
                static_cast<const frontend::WithStatement&>(*statement);
            handleBody(node.body, outer);
            return;
        }
        case NodeKind::LabeledStatement: {
            const auto& node =
                static_cast<const frontend::LabeledStatement&>(*statement);
            handleBody(node.body, outer);
            return;
        }
        case NodeKind::SwitchStatement: {
            const auto& node =
                static_cast<const frontend::SwitchStatement&>(*statement);
            // CaseBlock 的词法声明（跨 case 共享一个作用域）。
            std::unordered_set<std::string> caseLexical;
            for (const frontend::NodePtr& caseNode : node.cases) {
                if (!caseNode || caseNode->kind() != NodeKind::SwitchCase) {
                    continue;
                }
                const auto& switchCase =
                    static_cast<const frontend::SwitchCase&>(*caseNode);
                for (const frontend::NodePtr& child : switchCase.consequent) {
                    if (child) addEvalLexicalNames(*child, caseLexical);
                }
            }
            std::unordered_set<std::string> caseOuter = outer;
            caseOuter.insert(caseLexical.begin(), caseLexical.end());
            for (const frontend::NodePtr& caseNode : node.cases) {
                if (!caseNode || caseNode->kind() != NodeKind::SwitchCase) {
                    continue;
                }
                const auto& switchCase =
                    static_cast<const frontend::SwitchCase&>(*caseNode);
                walkEvalStatements(switchCase.consequent, caseOuter, true);
            }
            return;
        }
        case NodeKind::TryStatement: {
            const auto& node =
                static_cast<const frontend::TryStatement&>(*statement);
            if (node.block) walkEvalStatement(node.block, outer);
            if (node.handler &&
                node.handler->kind() == NodeKind::CatchClause) {
                const auto& handler =
                    static_cast<const frontend::CatchClause&>(*node.handler);
                std::unordered_set<std::string> catchOuter = outer;
                // B.3.5：简单标识符 catch 参数允许同名 var；解构模式冲突。
                if (handler.param &&
                    handler.param->kind() != NodeKind::Identifier) {
                    std::vector<std::string> bound;
                    collectPatternNames(*handler.param, bound);
                    catchOuter.insert(bound.begin(), bound.end());
                }
                if (handler.body) walkEvalStatement(handler.body, catchOuter);
            }
            if (node.finalizer) walkEvalStatement(node.finalizer, outer);
            return;
        }
        default:
            return;
    }
}

void Compiler::collectVarNames(const frontend::Node& statement,
                               std::vector<std::string>& names) {
    switch (statement.kind()) {
        case NodeKind::ExportNamedDeclaration:
        case NodeKind::ExportDefaultDeclaration: {
            const Node* declaration = declarationOf(statement);
            if (declaration != nullptr) collectVarNames(*declaration, names);
            break;
        }
        case NodeKind::VariableDeclaration: {
            const auto& declaration =
                static_cast<const frontend::VariableDeclaration&>(statement);
            if (declaration.variableKind != frontend::VariableKind::Var) break;
            for (const frontend::NodePtr& declarator : declaration.declarations) {
                if (!declarator ||
                    declarator->kind() != NodeKind::VariableDeclarator) {
                    continue;
                }
                const auto& decl =
                    static_cast<const frontend::VariableDeclarator&>(*declarator);
                if (decl.id) collectPatternNames(*decl.id, names);
            }
            break;
        }
        case NodeKind::BlockStatement: {
            const auto& block =
                static_cast<const frontend::BlockStatement&>(statement);
            for (const frontend::NodePtr& child : block.body) {
                if (child) collectVarNames(*child, names);
            }
            break;
        }
        case NodeKind::IfStatement: {
            const auto& node =
                static_cast<const frontend::IfStatement&>(statement);
            if (node.consequent) collectVarNames(*node.consequent, names);
            if (node.alternate) collectVarNames(*node.alternate, names);
            break;
        }
        case NodeKind::WhileStatement: {
            const auto& node =
                static_cast<const frontend::WhileStatement&>(statement);
            if (node.body) collectVarNames(*node.body, names);
            break;
        }
        case NodeKind::DoWhileStatement: {
            const auto& node =
                static_cast<const frontend::DoWhileStatement&>(statement);
            if (node.body) collectVarNames(*node.body, names);
            break;
        }
        case NodeKind::ForStatement: {
            const auto& node =
                static_cast<const frontend::ForStatement&>(statement);
            if (node.init) collectVarNames(*node.init, names);
            if (node.body) collectVarNames(*node.body, names);
            break;
        }
        case NodeKind::ForInStatement: {
            const auto& node =
                static_cast<const frontend::ForInStatement&>(statement);
            if (node.left) collectVarNames(*node.left, names);
            if (node.body) collectVarNames(*node.body, names);
            break;
        }
        case NodeKind::ForOfStatement: {
            const auto& node =
                static_cast<const frontend::ForOfStatement&>(statement);
            if (node.left) collectVarNames(*node.left, names);
            if (node.body) collectVarNames(*node.body, names);
            break;
        }
        case NodeKind::LabeledStatement: {
            const auto& node =
                static_cast<const frontend::LabeledStatement&>(statement);
            if (node.body) collectVarNames(*node.body, names);
            break;
        }
        case NodeKind::WithStatement: {
            // with 不建立变量环境，体内 var 仍提升到外层函数/全局。
            const auto& node =
                static_cast<const frontend::WithStatement&>(statement);
            if (node.body) collectVarNames(*node.body, names);
            break;
        }
        case NodeKind::TryStatement: {
            const auto& node =
                static_cast<const frontend::TryStatement&>(statement);
            if (node.block) collectVarNames(*node.block, names);
            if (node.handler) collectVarNames(*node.handler, names);
            if (node.finalizer) collectVarNames(*node.finalizer, names);
            break;
        }
        case NodeKind::CatchClause: {
            const auto& node =
                static_cast<const frontend::CatchClause&>(statement);
            if (node.body) collectVarNames(*node.body, names);
            break;
        }
        case NodeKind::SwitchStatement: {
            const auto& node =
                static_cast<const frontend::SwitchStatement&>(statement);
            for (const frontend::NodePtr& caseNode : node.cases) {
                if (!caseNode || caseNode->kind() != NodeKind::SwitchCase) {
                    continue;
                }
                const auto& switchCase =
                    static_cast<const frontend::SwitchCase&>(*caseNode);
                for (const frontend::NodePtr& child : switchCase.consequent) {
                    if (child) collectVarNames(*child, names);
                }
            }
            break;
        }
        default:
            // 函数/类边界：var 不穿透。
            break;
    }
}

// Annex B.3.3：收集非顶层（块/if 子句/标签）函数声明的名字。
// 顶层函数声明已由 hoistFunctions 在变量环境建槽，不在此重复。
void Compiler::collectAnnexBFunctionNames(const frontend::Node& statement,
                                          std::vector<std::string>& names,
                                          bool topLevel) {
    switch (statement.kind()) {
        case NodeKind::FunctionDeclaration: {
            if (topLevel) return;
            // B.3.3.3 门控：替换为 var 会产生早期错误的声明不得建 var 绑定。
            if (gatedAnnexBFunctions_.count(&statement) != 0) return;
            const auto& function =
                static_cast<const frontend::FunctionDeclaration&>(statement);
            // Annex B.3.3 只覆盖普通 FunctionDeclaration。
            if (!function.generator && !function.async && function.id &&
                function.id->kind() == NodeKind::Identifier) {
                names.push_back(
                    static_cast<const frontend::Identifier&>(*function.id).name);
            }
            return;
        }
        case NodeKind::ClassDeclaration:
        case NodeKind::ClassExpression:
        case NodeKind::FunctionExpression:
        case NodeKind::ArrowFunctionExpression:
            return;
        case NodeKind::BlockStatement: {
            const auto& block =
                static_cast<const frontend::BlockStatement&>(statement);
            for (const frontend::NodePtr& child : block.body) {
                if (child) collectAnnexBFunctionNames(*child, names, false);
            }
            return;
        }
        case NodeKind::IfStatement: {
            const auto& node =
                static_cast<const frontend::IfStatement&>(statement);
            if (node.consequent) {
                collectAnnexBFunctionNames(*node.consequent, names, false);
            }
            if (node.alternate) {
                collectAnnexBFunctionNames(*node.alternate, names, false);
            }
            return;
        }
        case NodeKind::WhileStatement: {
            const auto& node =
                static_cast<const frontend::WhileStatement&>(statement);
            if (node.body) collectAnnexBFunctionNames(*node.body, names, false);
            return;
        }
        case NodeKind::DoWhileStatement: {
            const auto& node =
                static_cast<const frontend::DoWhileStatement&>(statement);
            if (node.body) collectAnnexBFunctionNames(*node.body, names, false);
            return;
        }
        case NodeKind::ForStatement: {
            const auto& node =
                static_cast<const frontend::ForStatement&>(statement);
            if (node.body) collectAnnexBFunctionNames(*node.body, names, false);
            return;
        }
        case NodeKind::ForInStatement: {
            const auto& node =
                static_cast<const frontend::ForInStatement&>(statement);
            if (node.body) collectAnnexBFunctionNames(*node.body, names, false);
            return;
        }
        case NodeKind::ForOfStatement: {
            const auto& node =
                static_cast<const frontend::ForOfStatement&>(statement);
            if (node.body) collectAnnexBFunctionNames(*node.body, names, false);
            return;
        }
        case NodeKind::LabeledStatement: {
            const auto& node =
                static_cast<const frontend::LabeledStatement&>(statement);
            if (node.body) collectAnnexBFunctionNames(*node.body, names, false);
            return;
        }
        case NodeKind::TryStatement: {
            const auto& node =
                static_cast<const frontend::TryStatement&>(statement);
            if (node.block) collectAnnexBFunctionNames(*node.block, names, false);
            if (node.handler) {
                collectAnnexBFunctionNames(*node.handler, names, false);
            }
            if (node.finalizer) {
                collectAnnexBFunctionNames(*node.finalizer, names, false);
            }
            return;
        }
        case NodeKind::CatchClause: {
            const auto& node =
                static_cast<const frontend::CatchClause&>(statement);
            if (node.body) collectAnnexBFunctionNames(*node.body, names, false);
            return;
        }
        case NodeKind::SwitchStatement: {
            const auto& node =
                static_cast<const frontend::SwitchStatement&>(statement);
            for (const frontend::NodePtr& caseNode : node.cases) {
                if (!caseNode || caseNode->kind() != NodeKind::SwitchCase) {
                    continue;
                }
                const auto& switchCase =
                    static_cast<const frontend::SwitchCase&>(*caseNode);
                for (const frontend::NodePtr& child : switchCase.consequent) {
                    if (child) {
                        collectAnnexBFunctionNames(*child, names, false);
                    }
                }
            }
            return;
        }
        default:
            return;
    }
}

// —— 辅助 ——

void Compiler::error(const Node& node, std::string message) {
    errors_.push_back(CompileError{node.range(), std::move(message)});
}

void Compiler::mapNode(const Node& node, uint32_t begin) {
    uint32_t end = code_->here();
    if (end <= begin) return;
    code_->mapSource(begin, end,
                    core::SourcePosition(options_.filename,
                                         node.range().start.line,
                                         node.range().start.column));
}

}  // namespace neo::compiler
