// bench/main.cpp - ADR-070 分层执行模型基准
//
// 三个独立 workload，与 URI 全局基准分开报告：
//   - locals   ：函数局部变量密集（Phase 1 槽位主路径）
//   - closures ：闭包捕获（Phase 3 捕获槽位主路径）
//   - props    ：属性/数组读写（非槽位，作为对照）
//
// 每个 workload 编译一次后重复执行同一个 Code，wall 时间只覆盖 VM 执行
// （解析/Sema/编译在计时之外，bootstrap 不计入）。同时报告 PerfProbe 的
// ctx_load/ctx_store/scope_push/scope_pop/vm_run 计数与耗时。
//
// 需要 -DNEO_ENABLE_PERF_PROBE=ON 才有探针数据；OFF 时计数恒为 0，wall
// 时间仍然有效。

#include "compiler/Compiler.h"
#include "core/Context.h"
#include "core/IContext.h"
#include "core/IGCEngine.h"
#include "core/IType.h"
#include "core/Value.h"
#include "core/types/Exception.h"
#include "core/types/String.h"
#include "core/types/TypeBehavior.h"
#include "frontend/Parser.h"
#include "infra/Console.h"
#include "infra/IAllocator.h"
#include "infra/PerfProbe.h"
#include "sema/Sema.h"
#include "vm/VM.h"

#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using neo::compiler::Compiler;
using neo::compiler::CompilerOptions;
using neo::core::Context;
using neo::core::IContext;
using neo::core::TypeKind;
using neo::core::Value;
using neo::frontend::Parser;
using neo::frontend::ParserOptions;
using neo::frontend::Program;
using neo::frontend::SourceType;
using neo::infra::Console;
using neo::infra::createMallocAllocator;
using neo::infra::IOutputSink;
using neo::infra::PerfSnapshot;
using neo::infra::perfRead;
using neo::infra::perfReset;
using neo::sema::runSema;
using neo::vm::Code;
using neo::vm::VM;

class NullSink final : public IOutputSink {
public:
    void write(std::string_view) override {}
    void writeLine(std::string_view) override {}
    void flush() override {}
};

// 单个 Code 的执行结果。失败时打印异常并返回 false。
bool execute(IContext* ctx, Code* code) {
    VM machine(ctx, code);
    Value* result = machine.run();
    if (!neo::core::detail::isErrorValue(result)) return true;
    neo::core::PinGuard pinResult(result);
    Value* errorObject =
        static_cast<neo::core::ExceptionData*>(result->data())->child;
    neo::core::PinGuard pinError(errorObject);
    Value* errorName = ctx->getProperty(errorObject, "name");
    neo::core::PinGuard pinName(errorName);
    Value* message = ctx->getProperty(errorObject, "message");
    neo::core::PinGuard pinMessage(message);
    std::fprintf(stderr, "  runtime error: %s: %s\n",
                 errorName != nullptr && errorName->type()->kind() == TypeKind::String
                     ? static_cast<neo::core::StringData*>(errorName->data())
                           ->value.c_str()
                     : "?",
                 message != nullptr && message->type()->kind() == TypeKind::String
                     ? static_cast<neo::core::StringData*>(message->data())
                           ->value.c_str()
                     : "?");
    return false;
}

struct Workload {
    const char* name;
    const char* source;
    int runs;
};

void printProbe(const char* name) {
    PerfSnapshot snap;
    if (!perfRead(name, snap)) {
        std::printf("  %-12s (not registered)\n", name);
        return;
    }
    std::printf("  %-12s calls %10llu  ns %12llu  count %10llu\n", name,
                static_cast<unsigned long long>(snap.calls),
                static_cast<unsigned long long>(snap.ns),
                static_cast<unsigned long long>(snap.count));
}

}  // namespace

int main() {
    const std::vector<Workload> workloads = {
        {"locals",
         "(function () {\n"
         "  function f(n) {\n"
         "    let a = 1, b = 2, c = 3, d = 4, e = 5, g = 6, h = 7, s = 0;\n"
         "    for (let i = 0; i < n; i++) {\n"
         "      a = a + 1; b = b + 2; c = c + 3; d = d + 4;\n"
         "      e = e + 5; g = g + 6; h = h + 7;\n"
         "      s = a + b + c + d + e + g + h;\n"
         "    }\n"
         "    return s;\n"
         "  }\n"
         "  return f(20000);\n"
         "})();\n",
         10},
        {"closures",
         "(function () {\n"
         "  let s = 0;\n"
         "  for (let i = 0; i < 5000; i++) {\n"
         "    const f = function () { return i; };\n"
         "    s = s + f();\n"
         "  }\n"
         "  return s;\n"
         "})();\n",
         10},
        {"props",
         "(function () {\n"
         "  let o = { a: 1, b: 2 };\n"
         "  let arr = [1, 2, 3, 4];\n"
         "  let s = 0;\n"
         "  for (let i = 0; i < 50000; i++) {\n"
         "    o.a = o.a + i;\n"
         "    arr[0] = arr[0] + 1;\n"
         "    s = s + o.a + o.b + arr[0];\n"
         "  }\n"
         "  return s;\n"
         "})();\n",
         10},
    };

    std::printf("neo.js bench (ADR-070)\n");
    std::printf("(每个 workload 独立 Context，编译不计入 wall；探针需 PERF_PROBE=ON)\n");

    auto alloc = createMallocAllocator();
    NullSink sink;
    Console console(&sink);
    std::unique_ptr<IContext> ctx =
        neo::core::createContext(alloc.get(), &console);

    for (const Workload& w : workloads) {
        Parser parser(w.source, ParserOptions{SourceType::Script});
        auto parsed = parser.parseProgram();
        if (!parsed.ok()) {
            std::fprintf(stderr, "[%s] parse error\n", w.name);
            return 1;
        }
        auto sema = runSema(*parsed.program);
        if (!sema.ok()) {
            std::fprintf(stderr, "[%s] sema error: %s\n", w.name,
                         sema.errors.empty() ? "?"
                                             : sema.errors.front().message.c_str());
            return 1;
        }
        Compiler compiler(static_cast<const Program&>(*parsed.program), sema,
                          CompilerOptions{w.name});
        auto compiled = compiler.compile();
        if (!compiled.ok()) {
            std::fprintf(stderr, "[%s] compile error\n", w.name);
            return 1;
        }
        Code* code = compiled.code.get();
        ctx->retainCode(std::move(compiled.code));

        // 预热一次并重置探针，排除首次执行的一次性初始化。
        if (!execute(ctx.get(), code)) return 1;
        perfReset();

        const auto start = std::chrono::steady_clock::now();
        bool ok = true;
        for (int i = 0; i < w.runs && ok; ++i) {
            ok = execute(ctx.get(), code);
        }
        const auto end = std::chrono::steady_clock::now();
        if (!ok) return 1;

        const double wallMs =
            static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    end - start)
                                    .count()) /
            1e6;
        std::printf("\n== %s ==\n", w.name);
        std::printf("  runs %d | wall %.2f ms | %.3f ms/run\n", w.runs, wallMs,
                    wallMs / static_cast<double>(w.runs));

        for (const char* probe :
             {"vm_run", "ctx_load", "ctx_store", "scope_push", "scope_pop"}) {
            printProbe(probe);
        }

        ctx->gc()->collect();
    }
    return 0;
}
