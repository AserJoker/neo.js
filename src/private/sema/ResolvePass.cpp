// sema/ResolvePass.cpp - 标识符解析与闭包穿透捕获实现

#include "sema/ResolvePass.h"

#include "sema/Walker.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace neo::sema {

namespace {

using frontend::ArrayPattern;
using frontend::ArrowFunctionExpression;
using frontend::AssignmentPattern;
using frontend::CallExpression;
using frontend::CatchClause;
using frontend::ClassDeclaration;
using frontend::ClassExpression;
using frontend::ExportAllDeclaration;
using frontend::ExportNamedDeclaration;
using frontend::ExportSpecifier;
using frontend::FunctionDeclaration;
using frontend::FunctionExpression;
using frontend::Identifier;
using frontend::ImportAttribute;
using frontend::ImportDefaultSpecifier;
using frontend::ImportNamespaceSpecifier;
using frontend::ImportSpecifier;
using frontend::MemberExpression;
using frontend::MetaProperty;
using frontend::MethodDefinition;
using frontend::Node;
using frontend::NodeId;
using frontend::NodeKind;
using frontend::NodeList;
using frontend::NodePtr;
using frontend::ObjectPattern;
using frontend::Program;
using frontend::Property;
using frontend::PropertyDefinition;
using frontend::RestElement;
using frontend::SourceType;
using frontend::VariableDeclarator;

class ResolveVisitor final : public IVisitor {
public:
    ResolveVisitor(Program& program, ScopeGraph& graph,
                   AnnotationStore& annotations)
        : graph_(graph), annotations_(annotations), programId_(program.id()),
          module_(program.sourceType == SourceType::Module) {
        buildScopeOwners();
    }

    void enter(Walker& /*walker*/, SemaContext& /*context*/,
               Node& node) override {
        // 字段初始化器在构造期执行，是独立捕获边界；但计算属性 key 在类
        // 定义期求值，不属于该边界，因此只在 value 子树激活。
        const auto field = fieldOwnerForValue_.find(node.id());
        if (field != fieldOwnerForValue_.end()) {
            pushOwner(field->second);
        }

        switch (node.kind()) {
            case NodeKind::Program:
                pushOwner(node.id());
                break;
            case NodeKind::FunctionDeclaration:
            case NodeKind::FunctionExpression:
            case NodeKind::ArrowFunctionExpression:
                markFunctionBindings(node);
                pushOwner(node.id());
                break;
            case NodeKind::StaticBlock:
                // static block 体按规范是独立函数对象，构成捕获边界。
                pushOwner(node.id());
                break;
            case NodeKind::PropertyDefinition: {
                auto& definition = static_cast<PropertyDefinition&>(node);
                if (!definition.computed) {
                    markNonReference(definition.key.get());
                }
                if (definition.value) {
                    fieldOwnerForValue_[definition.value->id()] = node.id();
                }
                break;
            }
            case NodeKind::MethodDefinition: {
                auto& definition = static_cast<MethodDefinition&>(node);
                if (!definition.computed) {
                    markNonReference(definition.key.get());
                }
                break;
            }
            case NodeKind::Property: {
                auto& property = static_cast<Property&>(node);
                if (!property.computed) {
                    markNonReference(property.key.get());
                }
                break;
            }
            case NodeKind::MemberExpression: {
                auto& member = static_cast<MemberExpression&>(node);
                if (!member.computed) {
                    markNonReference(member.property.get());
                }
                break;
            }
            case NodeKind::VariableDeclarator: {
                auto& declarator = static_cast<VariableDeclarator&>(node);
                markBindingPattern(declarator.id.get());
                break;
            }
            case NodeKind::CatchClause: {
                auto& clause = static_cast<CatchClause&>(node);
                markBindingPattern(clause.param.get());
                break;
            }
            case NodeKind::ClassDeclaration: {
                auto& declaration = static_cast<ClassDeclaration&>(node);
                markNonReference(declaration.id.get());
                break;
            }
            case NodeKind::ClassExpression: {
                auto& expression = static_cast<ClassExpression&>(node);
                markNonReference(expression.id.get());
                break;
            }
            case NodeKind::ImportSpecifier: {
                auto& specifier = static_cast<ImportSpecifier&>(node);
                markNonReference(specifier.imported.get());
                markNonReference(specifier.local.get());
                break;
            }
            case NodeKind::ImportDefaultSpecifier: {
                auto& specifier =
                    static_cast<ImportDefaultSpecifier&>(node);
                markNonReference(specifier.local.get());
                break;
            }
            case NodeKind::ImportNamespaceSpecifier: {
                auto& specifier =
                    static_cast<ImportNamespaceSpecifier&>(node);
                markNonReference(specifier.local.get());
                break;
            }
            case NodeKind::ImportAttribute: {
                auto& attribute = static_cast<ImportAttribute&>(node);
                markNonReference(attribute.key.get());
                break;
            }
            case NodeKind::ExportSpecifier: {
                auto& specifier = static_cast<ExportSpecifier&>(node);
                markNonReference(specifier.exported.get());
                break;
            }
            case NodeKind::ExportNamedDeclaration: {
                auto& declaration =
                    static_cast<ExportNamedDeclaration&>(node);
                // export { x } from "m"：local 指向源模块导出名，不是本地引用。
                if (declaration.source) {
                    for (NodePtr& specifier : declaration.specifiers) {
                        if (!specifier ||
                            specifier->kind() != NodeKind::ExportSpecifier) {
                            continue;
                        }
                        auto& entry =
                            static_cast<ExportSpecifier&>(*specifier);
                        markNonReference(entry.local.get());
                    }
                }
                break;
            }
            case NodeKind::ExportAllDeclaration: {
                auto& declaration = static_cast<ExportAllDeclaration&>(node);
                markNonReference(declaration.exported.get());
                break;
            }
            case NodeKind::MetaProperty: {
                auto& property = static_cast<MetaProperty&>(node);
                markNonReference(property.meta.get());
                markNonReference(property.property.get());
                break;
            }
            case NodeKind::CallExpression:
                checkDirectEval(node);
                break;
            case NodeKind::Identifier:
                resolve(static_cast<Identifier&>(node));
                break;
            default:
                break;
        }
    }

    void leave(Walker& /*walker*/, SemaContext& /*context*/,
               Node& node) override {
        switch (node.kind()) {
            case NodeKind::Program:
            case NodeKind::FunctionDeclaration:
            case NodeKind::FunctionExpression:
            case NodeKind::ArrowFunctionExpression:
            case NodeKind::StaticBlock:
                popOwner();
                break;
            default:
                break;
        }

        if (fieldOwnerForValue_.count(node.id()) != 0) {
            popOwner();
        }
    }

    void finish() {
        annotations_.emplace<ProgramInfo>(programId_).hasDirectEval =
            anyDirectEval_;
        // 函数级布局：参数与函数体作用域的名字→槽位（ADR-070 Phase 1）。
        for (const auto& entry : graph_.functions) {
            // static block 只有一个作用域（arguments 为空），不参与函数级
            // 槽位布局；其 var 仍按名字路径处理。
            if (entry.second.arguments == nullptr ||
                entry.second.body == nullptr) {
                continue;
            }
            auto& layout = annotations_.emplace<FunctionLayout>(entry.first);
            for (const auto& binding : entry.second.arguments->bindings) {
                layout.arguments[binding.first] = binding.second.slot;
            }
            for (const auto& binding : entry.second.body->bindings) {
                layout.body[binding.first] = binding.second.slot;
            }
            layout.argumentsSlotCount = entry.second.arguments->slotCount;
            layout.bodySlotCount = entry.second.body->slotCount;
        }
        // 闭包捕获布局（ADR-070 Phase 3）：仅真实函数（有 FunctionLayout）。
        for (const auto& entry : captureSlots_) {
            auto* layout = annotations_.get<FunctionLayout>(entry.first);
            if (layout == nullptr) continue;
            layout->captures = entry.second;
            layout->captureSlotCount =
                static_cast<uint32_t>(entry.second.size());
        }
        // 块级布局：Block 作用域（含 switch CaseBlock）的槽位表。
        for (const auto& entry : graph_.scopes) {
            ShadowScope* scope = entry.second;
            if (scope == nullptr || scope->owner == 0 ||
                (scope->kind != ShadowScopeKind::Block &&
                 scope->kind != ShadowScopeKind::Catch &&
                 scope->kind != ShadowScopeKind::For)) {
                continue;
            }
            auto& layout = annotations_.emplace<BlockLayout>(scope->owner);
            layout.id = scope->owner;
            for (const auto& binding : scope->bindings) {
                layout.slots[binding.first] = binding.second.slot;
            }
            layout.slotCount = scope->slotCount;
        }
        for (auto& entry : captures_) {
            if (entry.first == programId_) continue;
            std::vector<std::string> names(entry.second.begin(),
                                           entry.second.end());
            std::sort(names.begin(), names.end());
            annotations_.emplace<FunctionCaptures>(entry.first).names =
                std::move(names);
        }
        // for-let/const 的逐迭代环境只在绑定可被闭包观察时需要。
        // 直接 eval 可动态捕获任意绑定，无法静态判定，保守地全部保留。
        for (const auto& entry : graph_.scopes) {
            ShadowScope* scope = entry.second;
            if (scope == nullptr || scope->kind != ShadowScopeKind::For) {
                continue;
            }
            bool needed = anyDirectEval_;
            for (const auto& binding : scope->bindings) {
                if (binding.second.captured) {
                    needed = true;
                    break;
                }
            }
            annotations_.emplace<ForIterationEnv>(entry.first).needed = needed;
        }
    }

private:
    void buildScopeOwners() {
        if (!graph_.root) return;
        assignScopeOwner(graph_.root.get(), programId_);
    }

    void assignScopeOwner(ShadowScope* scope, NodeId owner) {
        if (scope->kind == ShadowScopeKind::FunctionClosure ||
            scope->kind == ShadowScopeKind::StaticBlock) {
            const auto it = graph_.closureOwners.find(scope);
            if (it != graph_.closureOwners.end()) {
                owner = it->second;
            }
        }
        scopeOwner_[scope] = owner;
        for (auto& child : scope->children) {
            assignScopeOwner(child.get(), owner);
        }
    }

    void pushOwner(NodeId owner) { ownerStack_.push_back(owner); }

    void popOwner() {
        assert(!ownerStack_.empty());
        ownerStack_.pop_back();
    }

    void markNonReference(Node* node) {
        if (node && node->kind() == NodeKind::Identifier) {
            nonReference_.insert(node->id());
        }
    }

    void markFunctionBindings(Node& node) {
        Node* id = nullptr;
        NodeList* params = nullptr;
        switch (node.kind()) {
            case NodeKind::FunctionDeclaration: {
                auto& function = static_cast<FunctionDeclaration&>(node);
                id = function.id.get();
                params = &function.params;
                break;
            }
            case NodeKind::FunctionExpression: {
                auto& function = static_cast<FunctionExpression&>(node);
                id = function.id.get();
                params = &function.params;
                break;
            }
            case NodeKind::ArrowFunctionExpression: {
                auto& function = static_cast<ArrowFunctionExpression&>(node);
                params = &function.params;
                break;
            }
            default:
                return;
        }

        markNonReference(id);
        if (params) {
            for (NodePtr& param : *params) {
                markBindingPattern(param.get());
            }
        }
    }

    // 绑定模式中的 Identifier 是声明而非引用；默认值右侧仍是引用。
    void markBindingPattern(Node* node) {
        if (!node) return;
        switch (node->kind()) {
            case NodeKind::Identifier:
                nonReference_.insert(node->id());
                break;
            case NodeKind::ObjectPattern: {
                auto& pattern = static_cast<ObjectPattern&>(*node);
                for (NodePtr& property : pattern.properties) {
                    if (!property) continue;
                    if (property->kind() == NodeKind::Property) {
                        auto& entry = static_cast<Property&>(*property);
                        if (!entry.computed) {
                            markNonReference(entry.key.get());
                        }
                        markBindingPattern(entry.value.get());
                    } else if (property->kind() == NodeKind::RestElement) {
                        auto& rest = static_cast<RestElement&>(*property);
                        markBindingPattern(rest.argument.get());
                    }
                }
                break;
            }
            case NodeKind::ArrayPattern: {
                auto& pattern = static_cast<ArrayPattern&>(*node);
                for (NodePtr& element : pattern.elements) {
                    markBindingPattern(element.get());
                }
                break;
            }
            case NodeKind::AssignmentPattern: {
                auto& pattern = static_cast<AssignmentPattern&>(*node);
                markBindingPattern(pattern.left.get());
                break;
            }
            case NodeKind::RestElement: {
                auto& rest = static_cast<RestElement&>(*node);
                markBindingPattern(rest.argument.get());
                break;
            }
            default:
                break;
        }
    }

    void checkDirectEval(Node& node) {
        auto& call = static_cast<CallExpression&>(node);
        if (!call.callee || call.callee->kind() != NodeKind::Identifier) {
            return;
        }
        const auto& callee = static_cast<Identifier&>(*call.callee);
        if (callee.name != "eval") return;

        assert(!ownerStack_.empty());
        annotations_.emplace<FunctionInfo>(ownerStack_.back()).hasDirectEval =
            true;
        anyDirectEval_ = true;
        // eval 可能动态读取任意外层函数的 arguments；静态无法判定，保守地
        // 让所有外层函数都创建 arguments 对象。箭头不创建，标记无副作用。
        for (const NodeId owner : ownerStack_) {
            annotations_.emplace<FunctionInfo>(owner).usesArguments = true;
        }
    }

    void resolve(Identifier& identifier) {
        if (nonReference_.count(identifier.id()) != 0) return;

        const auto nodeScope = graph_.nodeScopes.find(identifier.id());
        if (nodeScope == graph_.nodeScopes.end() || !nodeScope->second) {
            return;
        }

        ShadowScope* scope = nodeScope->second;
        ShadowScope* found = nullptr;
        // with 作用域是动态的：名字是否绑定要到运行时才知道。若查找路径
        // 穿过 with，则嵌套函数必须在创建时捕获该 with 绑定（withObject +
        // key），否则调用期作用域链里没有动态 with 作用域。
        ShadowScope* crossedWith = nullptr;
        for (ShadowScope* current = scope; current != nullptr;
             current = current->parent) {
            if (current->bindings.find(identifier.name) !=
                current->bindings.end()) {
                found = current;
                break;
            }
            if (crossedWith == nullptr &&
                current->kind == ShadowScopeKind::With) {
                crossedWith = current;
            }
        }

        if (!found) {
            if (crossedWith != nullptr && !ownerStack_.empty()) {
                const NodeId withOwner = scopeOwner(crossedWith);
                if (ownerStack_.back() != withOwner) {
                    registerCaptures(identifier.name, withOwner);
                }
            }
            const BindingLocation location =
                module_ ? BindingLocation::Unresolved
                        : BindingLocation::Global;
            annotations_.emplace<IdentifierBinding>(
                identifier.id(), nullptr, nullptr, location)
                .crossedWith = crossedWith != nullptr;
            return;
        }

        ShadowBinding& binding = found->bindings.at(identifier.name);
        assert(!ownerStack_.empty());
        const NodeId currentOwner = ownerStack_.back();
        const NodeId bindingOwner = scopeOwner(found);
        const BindingLocation location =
            currentOwner == bindingOwner ? BindingLocation::Local
                                         : BindingLocation::Captured;
        if (location == BindingLocation::Captured) binding.captured = true;

        auto& annotation = annotations_.emplace<IdentifierBinding>(
            identifier.id(), found, &binding, location);
        annotation.crossedWith = crossedWith != nullptr;
        annotation.objectRecordBinding =
            bindingOwner == programId_ &&
            (binding.kind == ShadowBindingKind::Var ||
             binding.kind == ShadowBindingKind::Function);
        // 函数级槽位：仅同函数内、未跨越 with 的引用。参数与函数体绑定
        // 分别落在 execScope / varScope；arguments 与函数名走名字回退。
        if (location == BindingLocation::Local && crossedWith == nullptr &&
            binding.kind != ShadowBindingKind::Arguments &&
            binding.kind != ShadowBindingKind::FunctionName) {
            if (found->kind == ShadowScopeKind::FunctionArguments) {
                annotation.slotScope = 1;
                annotation.slot = binding.slot;
            } else if (found->kind == ShadowScopeKind::FunctionBody) {
                annotation.slotScope = 2;
                annotation.slot = binding.slot;
            } else if ((found->kind == ShadowScopeKind::Block ||
                        found->kind == ShadowScopeKind::Catch ||
                        found->kind == ShadowScopeKind::For) &&
                       found->owner != 0) {
                // 块级词法作用域（ADR-070 Phase 2）：以作用域 NodeId 定位。
                // catch 参数与 catch 块的词法声明共享该作用域（重叠名是
                // 早期错误，故运行期单作用域与规范等价）。
                annotation.slotScope = 3;
                annotation.slot = binding.slot;
                annotation.slotScopeId = found->owner;
            }
        } else if (location == BindingLocation::Captured &&
                   crossedWith == nullptr &&
                   binding.kind != ShadowBindingKind::Import &&
                   graph_.functions.count(currentOwner) != 0) {
            // 闭包捕获槽位（ADR-070 Phase 3）：穿透捕获保证该名字已登记到
            // 当前函数；其 closureScope 静态布局由 registerCaptures 分配下标。
            registerCaptures(identifier.name, bindingOwner);
            const auto ownerIt = captureSlots_.find(currentOwner);
            if (ownerIt != captureSlots_.end()) {
                const auto slotIt = ownerIt->second.find(identifier.name);
                if (slotIt != ownerIt->second.end()) {
                    annotation.slotScope = 4;
                    annotation.slot = slotIt->second;
                }
            }
        }

        if (binding.kind == ShadowBindingKind::Arguments) {
            annotations_.emplace<FunctionInfo>(bindingOwner).usesArguments =
                true;
        } else if (identifier.name == "arguments" &&
                   (binding.kind == ShadowBindingKind::Var ||
                    binding.kind == ShadowBindingKind::Function)) {
            // 函数内的 var/function arguments 声明是 no-op（§10.2.1.2），
            // 运行时仍指向隐式 arguments 绑定；向上找到该绑定并标记。
            for (ShadowScope* current = found; current != nullptr;
                 current = current->parent) {
                const auto it = current->bindings.find("arguments");
                if (it != current->bindings.end() &&
                    it->second.kind == ShadowBindingKind::Arguments) {
                    annotations_.emplace<FunctionInfo>(scopeOwner(current))
                        .usesArguments = true;
                    break;
                }
            }
        }

        if (location == BindingLocation::Captured) {
            registerCaptures(identifier.name, bindingOwner);
        }
    }

    NodeId scopeOwner(ShadowScope* scope) const {
        const auto it = scopeOwner_.find(scope);
        return it == scopeOwner_.end() ? programId_ : it->second;
    }

    void registerCaptures(const std::string& name, NodeId bindingOwner) {
        for (auto it = ownerStack_.rbegin(); it != ownerStack_.rend(); ++it) {
            if (*it == bindingOwner) break;
            if (*it == programId_) continue;
            captures_[*it].insert(name);
            // 捕获槽位下标：同一次解析内按首次登记顺序稳定分配。
            auto& slots = captureSlots_[*it];
            if (slots.find(name) == slots.end()) {
                slots.emplace(name, static_cast<uint32_t>(slots.size()));
            }
        }
    }

    ScopeGraph& graph_;
    AnnotationStore& annotations_;
    NodeId programId_;
    bool module_;
    std::unordered_map<ShadowScope*, NodeId> scopeOwner_;
    std::unordered_map<NodeId, NodeId> fieldOwnerForValue_;
    std::unordered_set<NodeId> nonReference_;
    std::unordered_map<NodeId, std::unordered_set<std::string>> captures_;
    std::unordered_map<NodeId, std::unordered_map<std::string, uint32_t>>
        captureSlots_;
    std::vector<NodeId> ownerStack_;
    bool anyDirectEval_ = false;
};

}  // namespace

void runResolvePass(frontend::Node& program, ScopeGraph& graph,
                    SemaContext& context, AnnotationStore& annotations) {
    auto& programNode = static_cast<Program&>(program);
    auto visitor = std::make_unique<ResolveVisitor>(programNode, graph,
                                                    annotations);
    ResolveVisitor* raw = visitor.get();

    Walker walker(annotations);
    walker.addAll(std::move(visitor));
    walker.walk(program, context);

    raw->finish();
}

}  // namespace neo::sema
