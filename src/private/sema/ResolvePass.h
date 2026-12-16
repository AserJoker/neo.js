// sema/ResolvePass.h - 第二遍 walk：标识符解析与闭包穿透捕获
//
// 对每个标识符引用沿 shadow_scope 链向上查找：
//   - 同函数内找到 → Local；
//   - 跨函数边界找到 → Captured，并在被穿越的每个函数/字段初始化器上
//     登记捕获名字（闭包穿透）；
//   - 未找到 → Script 标 Global，Module 标 Unresolved（均为运行时全局查找，
//     区别在于 Module 不做隐式全局创建）。
//
// 捕获登记是“查询路径的自然结果”，不是编译期向父函数传播列表。
// 直接 eval 会破坏静态捕获的完备性，因此在所属函数上标记 hasDirectEval，
// 供 Compiler/Runtime 回退 Environment 链（ADR-025）。
//
// 关联 ADR: 001（Sema 标注）、013（闭包作用域）、014（TDZ）、025（两遍 walk）、
//           058（Sema Walker）

#ifndef NEO_SEMA_RESOLVE_PASS_H
#define NEO_SEMA_RESOLVE_PASS_H

#include "frontend/Node.h"
#include "sema/AnnotationStore.h"
#include "sema/FunctionInfo.h"
#include "sema/ScopePass.h"
#include "sema/SemaContext.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace neo::sema {

enum class BindingLocation : uint8_t {
    Local,       // 同一函数（或 Program）内
    Captured,    // 跨函数边界
    Global,      // Script 未解析：运行时全局查找
    Unresolved,  // Module 未解析：运行时全局查找，无隐式全局创建
};

// 标识符引用的解析结果。binding 指向 ScopeGraph 中稳定的 ShadowBinding。
struct IdentifierBinding final : IMeta {
    IdentifierBinding(ShadowScope* scope, ShadowBinding* binding,
                      BindingLocation location)
        : scope(scope), binding(binding), location(location) {}

    ShadowScope* scope = nullptr;
    ShadowBinding* binding = nullptr;
    BindingLocation location = BindingLocation::Unresolved;
    // 解析路径跨越了 with 作用域：运行期必须先查 with 对象，不能直接
    // 落到全局环境记录（Compiler 据此放弃 load_global 快路径）。
    bool crossedWith = false;
    // 绑定是 Script 顶层 var/函数（运行期落 global object 属性记录）。
    // 这类名字可跳过中间作用域，直接查全局对象属性（无 TDZ、无声明记录）。
    bool objectRecordBinding = false;
    // 槽位访问（ADR-070）：0=不可用，1=FunctionArguments，2=FunctionBody，
    // 3=块级词法作用域（用 slotScopeId 定位运行期作用域），
    // 4=当前函数 closureScope 内的捕获槽位（Captured）。
    // 1-3 仅同函数内（Local）、未跨越 with 的引用可用。
    uint8_t slotScope = 0;
    uint32_t slot = 0;
    // slotScope==3 时的块作用域 NodeId（Compiler 以同一 id 标记运行期作用域）。
    frontend::NodeId slotScopeId = 0;
};

// 函数级布局：参数作用域与函数体作用域的名字→槽位下标（ADR-070）。
// Compiler 据此把函数级声明的 define/initialize 与标识符读写改为槽位指令。
struct FunctionLayout final : IMeta {
    std::unordered_map<std::string, uint32_t> arguments;
    std::unordered_map<std::string, uint32_t> body;
    // 两个函数级作用域的槽位总数（Compiler 据此在序言预留槽位区间）。
    uint32_t argumentsSlotCount = 0;
    uint32_t bodySlotCount = 0;
    // 闭包捕获槽位（ADR-070 Phase 3）：closureScope 内的名字→槽位。
    // 静态捕获按该下标定义，函数体内的 Captured 引用直接读写同一槽位。
    std::unordered_map<std::string, uint32_t> captures;
    uint32_t captureSlotCount = 0;
};

// 块级布局（ADR-070 Phase 2）：Block/Catch 作用域的名字→槽位下标，
// 以作用域对应的 AST NodeId 为键。Compiler 在块入口用同一 NodeId 标记
// 运行期作用域并按下标定义/访问绑定。
struct BlockLayout final : IMeta {
    frontend::NodeId id = 0;
    std::unordered_map<std::string, uint32_t> slots;
    uint32_t slotCount = 0;
};

// 程序级标注：ResolvePass 结束时写入，供 Compiler 判定快路径是否安全。
struct ProgramInfo final : IMeta {
    // 程序任意位置含直接 eval：eval 可向中间函数作用域动态插入 var/函数
    // 绑定，未解析标识符不再保证只在全局环境记录中解析。
    bool hasDirectEval = false;
};

// 函数/字段初始化器的显式捕获列表（去重、按名字排序）。
struct FunctionCaptures final : IMeta {
    std::vector<std::string> names;
};

// for-let/const 是否需要逐迭代环境：仅当循环绑定被内层函数捕获，
// 或所在程序含直接 eval（动态捕获不可静态判定）时需要。
struct ForIterationEnv final : IMeta {
    bool needed = false;
};

void runResolvePass(frontend::Node& program, ScopeGraph& graph,
                    SemaContext& context, AnnotationStore& annotations);

}  // namespace neo::sema

#endif  // NEO_SEMA_RESOLVE_PASS_H
