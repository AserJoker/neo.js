// TestRunner.cpp - Test262 单用例执行实现

#include "TestRunner.h"

#include "Frontmatter.h"

#include "compiler/Compiler.h"
#include "core/ErrorKind.h"
#include "core/IContext.h"
#include "core/IType.h"
#include "core/Value.h"
#include "core/types/ArrayBuffer.h"
#include "core/types/Exception.h"
#include "core/types/Fatal.h"
#include "core/types/Interrupt.h"
#include "core/types/String.h"
#include "core/types/TypeBehavior.h"
#include "frontend/Node.h"
#include "frontend/Parser.h"
#include "infra/Console.h"
#include "infra/IAllocator.h"
#include "infra/IOutputSink.h"
#include "infra/MallocAllocator.h"
#include "sema/Sema.h"
#include "vm/VM.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace neo::test262 {

namespace {

using neo::core::ExceptionData;
using neo::core::FatalData;
using neo::core::IContext;
using neo::core::InterruptData;
using neo::core::StringData;
using neo::core::TypeKind;
using neo::core::Value;

class NullSink final : public neo::infra::IOutputSink {
public:
    void write(std::string_view) override {}
    void writeLine(std::string_view) override {}
    void flush() override {}
};

std::string readFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return {};
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

std::string stringOf(Value* value) {
    if (value == nullptr || value->type()->kind() != TypeKind::String) return {};
    return static_cast<StringData*>(value->data())->value;
}

std::string errorNameOf(IContext* ctx, Value* error) {
    if (error == nullptr) return {};
    switch (error->type()->kind()) {
        case TypeKind::Fatal:
            return "Fatal";
        case TypeKind::Interrupt: {
            const auto* data = static_cast<InterruptData*>(error->data());
            if (data->kind == neo::core::InterruptKind::Terminate) return "Terminate";
            return "Interrupt";
        }
        case TypeKind::Exception: {
            Value* child = static_cast<ExceptionData*>(error->data())->child;
            // negative.type 按「抛出异常的构造函数名」匹配（INTERPRETING.md）。
            // Test262Error 的 prototype 未定义 name，只有构造函数名可用。
            Value* ctor = ctx->getProperty(child, "constructor");
            if (ctor != nullptr && ctor->type()->kind() == TypeKind::Function) {
                std::string ctorName = stringOf(ctx->getProperty(ctor, "name"));
                if (!ctorName.empty()) return ctorName;
            }
            std::string name = stringOf(ctx->getProperty(child, "name"));
            return name.empty() ? "Error" : name;
        }
        case TypeKind::Error: {
            // $DONE(error) 直接收到 Error 对象（非 Exception 包装）。
            std::string name = stringOf(ctx->getProperty(error, "name"));
            return name.empty() ? "Error" : name;
        }
        case TypeKind::Object: {
            // Test262Error 等 JS 定义的错误构造函数实例是普通对象。
            Value* ctor = ctx->getProperty(error, "constructor");
            if (ctor != nullptr && ctor->type()->kind() == TypeKind::Function) {
                std::string ctorName = stringOf(ctx->getProperty(ctor, "name"));
                if (!ctorName.empty()) return ctorName;
            }
            return "Object";
        }
        default:
            return {};
    }
}

std::string errorMessageOf(IContext* ctx, Value* error) {
    if (error == nullptr) return {};
    switch (error->type()->kind()) {
        case TypeKind::Fatal:
            return static_cast<FatalData*>(error->data())->message;
        case TypeKind::Interrupt:
            return "execution interrupted";
        case TypeKind::Exception: {
            Value* child = static_cast<ExceptionData*>(error->data())->child;
            std::string message = stringOf(ctx->getProperty(child, "message"));
            if (!message.empty()) return message;
            return stringOf(ctx->getProperty(child, "name"));
        }
        case TypeKind::Error: {
            std::string message = stringOf(ctx->getProperty(error, "message"));
            if (!message.empty()) return message;
            return stringOf(ctx->getProperty(error, "name"));
        }
        default:
            return {};
    }
}

// 单测超时：到点后置 Context 停止标记，VM 在指令边界返回 Terminate。
class Watchdog {
public:
    Watchdog(IContext* ctx, int timeoutMs) {
        if (timeoutMs <= 0) return;
        thread_ = std::thread([this, ctx, timeoutMs] {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                              [this] { return done_; })) {
                timedOut_ = true;
                ctx->requestStop();
            }
        });
    }

    ~Watchdog() { stop(); }

    void stop() {
        if (!thread_.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

    bool timedOut() const { return timedOut_; }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool done_ = false;
    bool timedOut_ = false;
    std::thread thread_;
};

enum class Phase { Ok, Parse, Sema, Compile, Runtime, Timeout };

struct ScriptOutcome {
    Phase phase = Phase::Ok;
    std::string name;
    std::string message;
    Value* value = nullptr;  // Ok 时为完成值；Runtime 时为错误值
};

struct HostState {
    IContext* ctx = nullptr;
    std::string test262Root;
    std::string filename;
    int timeoutMs = 0;
    bool verbose = false;
    std::string output;
};

thread_local HostState* g_host = nullptr;

ScriptOutcome executeScript(IContext* ctx, std::string source,
                            const std::string& filename, bool strict,
                            int timeoutMs);

Value* printNative(IContext* ctx, Value* /*self*/, size_t argc, Value* argv[]) {
    std::string text;
    for (size_t i = 0; i < argc; ++i) {
        if (i > 0) text += ' ';
        Value* str = neo::core::detail::toStringValue(ctx, argv[i]);
        if (neo::core::detail::isErrorValue(str)) return str;
        text += stringOf(str);
    }
    text += '\n';
    if (g_host != nullptr) {
        g_host->output += text;
        if (g_host->verbose) std::fwrite(text.data(), 1, text.size(), stdout);
    }
    return ctx->createUndefined();
}

Value* evalScriptNative(IContext* ctx, Value* /*self*/, size_t argc,
                        Value* argv[]) {
    if (argc == 0) return ctx->createUndefined();
    Value* src = neo::core::detail::toStringValue(ctx, argv[0]);
    if (neo::core::detail::isErrorValue(src)) return src;
    const std::string source = stringOf(src);
    const std::string filename =
        g_host != nullptr ? g_host->filename + " <evalScript>" : "<evalScript>";
    ScriptOutcome outcome = executeScript(ctx, source, filename, false, 0);
    switch (outcome.phase) {
        case Phase::Ok:
            return outcome.value != nullptr ? outcome.value
                                            : ctx->createUndefined();
        case Phase::Parse:
        case Phase::Sema:
        case Phase::Compile:
            return ctx->createErrorException(neo::core::ErrorKind::SyntaxError,
                                             outcome.message);
        case Phase::Runtime:
            return outcome.value;
        case Phase::Timeout:
            return ctx->createErrorException(neo::core::ErrorKind::Error,
                                             "evalScript timed out");
    }
    return ctx->createUndefined();
}

// 宿主模块加载（ADR-069）：按已解析 id 读取 FIXTURE 文件并按 Module 目标编译。
Value* moduleLoaderNative(IContext* ctx, std::string_view id, void* userData) {
    auto* host = static_cast<HostState*>(userData);
    const std::string idText(id);
    if (host == nullptr) {
        return ctx->createErrorException(neo::core::ErrorKind::TypeError,
                                         "module loader has no host state");
    }
    const std::filesystem::path path =
        std::filesystem::path(host->test262Root) / "test" /
        std::filesystem::path(idText);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return ctx->createErrorException(
            neo::core::ErrorKind::TypeError,
            "Failed to resolve module specifier '" + idText + "'");
    }
    const std::string source = readFile(path);

    neo::frontend::Parser parser(
        source, neo::frontend::ParserOptions{neo::frontend::SourceType::Module});
    neo::frontend::ParseResult parsed = parser.parseProgram();
    if (!parsed.ok()) {
        std::string message = "module parse error";
        if (!parsed.errors.empty()) message = parsed.errors.front().message;
        return ctx->createErrorException(neo::core::ErrorKind::SyntaxError,
                                         message);
    }
    neo::sema::SemaResult sema = neo::sema::runSema(*parsed.program);
    if (!sema.ok()) {
        std::string message = "module sema error";
        if (!sema.errors.empty()) message = sema.errors.front().message;
        return ctx->createErrorException(neo::core::ErrorKind::SyntaxError,
                                         message);
    }
    neo::compiler::Compiler compiler(
        static_cast<const neo::frontend::Program&>(*parsed.program), sema,
        neo::compiler::CompilerOptions{idText});
    neo::compiler::CompileResult compiled = compiler.compile();
    if (!compiled.ok()) {
        std::string message = "module compile error";
        if (!compiled.errors.empty()) message = compiled.errors.front().message;
        return ctx->createErrorException(neo::core::ErrorKind::SyntaxError,
                                         message);
    }

    neo::core::ModuleCompilation compilation;
    compilation.code = std::move(compiled.code);
    compilation.declarePc = compiled.declarePc;
    compilation.instantiatePc = compiled.instantiatePc;
    compilation.evaluatePc = compiled.evaluatePc;
    compilation.imports = std::move(compiled.imports);
    compilation.exports = std::move(compiled.exports);
    compilation.requestedModules = std::move(compiled.requestedModules);
    if (!ctx->setModuleCompilation(id, std::move(compilation))) {
        return ctx->oomValue();
    }
    return nullptr;
}

Value* gcNative(IContext* ctx, Value* /*self*/, size_t /*argc*/,
                Value* /*argv*/[]) {
    ctx->gc()->collect();
    return ctx->createUndefined();
}

Value* detachArrayBufferNative(IContext* ctx, Value* /*self*/, size_t argc,
                               Value* argv[]) {
    if (argc == 0) {
        return neo::core::detail::typeError(ctx, "detachArrayBuffer requires a buffer");
    }
    neo::core::ArrayBufferData* data = neo::core::asArrayBuffer(argv[0]);
    if (data == nullptr || data->isShared()) {
        return neo::core::detail::typeError(ctx, "cannot detach this buffer");
    }
    // 已分离时幂等返回（部分用例会在回调内多次调用 detach）。
    if (data->detached) return ctx->createUndefined();
    data->bytes.clear();
    data->bytes.shrink_to_fit();
    data->detached = true;
    return ctx->createUndefined();
}

bool defineHostFunction(IContext* ctx, Value* target, const char* name,
                        neo::core::NativeFn fn, size_t minArgc) {
    Value* function = ctx->createNativeFunction(fn, minArgc);
    if (function == ctx->oomValue()) return false;
    ctx->setFunctionName(function, name);
    return ctx->defineProperty(target, name, function, true, false, true)
               ->type()
               ->kind() != TypeKind::Exception;
}

bool installHost(IContext* ctx) {
    Value* print = ctx->createNativeFunction(printNative, 0);
    if (print == ctx->oomValue()) return false;
    ctx->setFunctionName(print, "print");
    if (!ctx->defineGlobal("print", print, true, false, true)) return false;

    Value* host = ctx->createObject();
    if (host == ctx->oomValue()) return false;
    if (ctx->defineProperty(host, "global", ctx->globalObject(), false, false,
                            true)
            ->type()
            ->kind() == TypeKind::Exception) {
        return false;
    }
    if (!defineHostFunction(ctx, host, "evalScript", evalScriptNative, 1)) {
        return false;
    }
    if (!defineHostFunction(ctx, host, "gc", gcNative, 0)) return false;
    if (!defineHostFunction(ctx, host, "detachArrayBuffer",
                            detachArrayBufferNative, 1)) {
        return false;
    }
    return ctx->defineGlobal("$262", host, true, false, true);
}

// 模块用例：以 Module 目标编译，登记编译产物后走完整实例化/链接/求值。
// 返回值为导出对象；TLA 模块返回顶层能力 Promise（由 async 分支继续驱动）。
ScriptOutcome executeModule(IContext* ctx, const std::string& source,
                            const std::string& filename, int timeoutMs) {
    ScriptOutcome outcome;

    neo::frontend::Parser parser(
        source, neo::frontend::ParserOptions{neo::frontend::SourceType::Module});
    neo::frontend::ParseResult parsed = parser.parseProgram();
    if (!parsed.ok()) {
        outcome.phase = Phase::Parse;
        outcome.name = "SyntaxError";
        if (!parsed.errors.empty()) {
            const auto& error = parsed.errors.front();
            outcome.message = error.message + " (" +
                              std::to_string(error.location.line) + ":" +
                              std::to_string(error.location.column) + ")";
        }
        return outcome;
    }

    neo::sema::SemaResult sema = neo::sema::runSema(*parsed.program);
    if (!sema.ok()) {
        outcome.phase = Phase::Sema;
        outcome.name = "SyntaxError";
        const auto& error = sema.errors.front();
        outcome.message = error.message + " (" +
                          std::to_string(error.location.line) + ":" +
                          std::to_string(error.location.column) + ")";
        return outcome;
    }

    neo::compiler::Compiler compiler(
        static_cast<const neo::frontend::Program&>(*parsed.program), sema,
        neo::compiler::CompilerOptions{filename});
    neo::compiler::CompileResult compiled = compiler.compile();
    if (!compiled.ok()) {
        outcome.phase = Phase::Compile;
        outcome.name = "SyntaxError";
        if (!compiled.errors.empty()) {
            const auto& error = compiled.errors.front();
            outcome.message = error.message + " (" +
                              std::to_string(error.range.start.line) + ":" +
                              std::to_string(error.range.start.column) + ")";
        }
        return outcome;
    }

    neo::core::ModuleCompilation compilation;
    compilation.code = std::move(compiled.code);
    compilation.declarePc = compiled.declarePc;
    compilation.instantiatePc = compiled.instantiatePc;
    compilation.evaluatePc = compiled.evaluatePc;
    compilation.imports = std::move(compiled.imports);
    compilation.exports = std::move(compiled.exports);
    compilation.requestedModules = std::move(compiled.requestedModules);
    if (!ctx->setModuleCompilation(filename, std::move(compilation))) {
        outcome.phase = Phase::Runtime;
        outcome.name = "RangeError";
        outcome.message = "out of memory";
        return outcome;
    }

    Watchdog watchdog(ctx, timeoutMs);
    Value* result = ctx->importModule(filename);
    watchdog.stop();

    // TLA：importModule 返回顶层能力 Promise。驱动微任务直到完成，再取一次
    // 模块结果以暴露异步求值错误（negative runtime 用例依赖此路径）。
    // 模块可能含 TLA 或异步依赖：importModule 返回导出对象时求值尚未完成。
    // 驱动微任务直到静止，再取一次模块结果以暴露异步求值错误
    // （negative runtime 用例依赖此路径）。
    if (!neo::core::detail::isErrorValue(result)) {
        const auto start = std::chrono::steady_clock::now();
        bool timedOut = false;
        while (ctx->hasRunnableTask()) {
            if (timeoutMs > 0) {
                const auto elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start);
                if (elapsed.count() > timeoutMs) {
                    timedOut = true;
                    break;
                }
            }
            ctx->runOneTask();
        }
        if (timedOut) {
            outcome.phase = Phase::Timeout;
            outcome.name = "Timeout";
            outcome.message =
                "test exceeded " + std::to_string(timeoutMs) + "ms";
            return outcome;
        }
        Value* settled = ctx->importModule(filename);
        if (settled != nullptr && neo::core::detail::isErrorValue(settled)) {
            result = settled;
        }
    }

    if (watchdog.timedOut()) {
        outcome.phase = Phase::Timeout;
        outcome.name = "Timeout";
        outcome.message = "test exceeded " + std::to_string(timeoutMs) + "ms";
        return outcome;
    }
    if (result == nullptr) {
        outcome.value = ctx->createUndefined();
        return outcome;
    }
    if (neo::core::detail::isErrorValue(result) ||
        neo::core::detail::isInterruptValue(result)) {
        outcome.phase = Phase::Runtime;
        outcome.name = errorNameOf(ctx, result);
        outcome.message = errorMessageOf(ctx, result);
        outcome.value = result;
        return outcome;
    }
    outcome.value = result;
    return outcome;
}

ScriptOutcome executeScript(IContext* ctx, std::string source,
                            const std::string& filename, bool strict,
                            int timeoutMs) {
    ScriptOutcome outcome;
    if (strict) source = "\"use strict\";\n" + source;

    neo::frontend::Parser parser(
        source, neo::frontend::ParserOptions{neo::frontend::SourceType::Script});
    neo::frontend::ParseResult parsed = parser.parseProgram();
    if (!parsed.ok()) {
        outcome.phase = Phase::Parse;
        outcome.name = "SyntaxError";
        if (!parsed.errors.empty()) {
            const auto& error = parsed.errors.front();
            outcome.message = error.message + " (" +
                              std::to_string(error.location.line) + ":" +
                              std::to_string(error.location.column) + ")";
        }
        return outcome;
    }

    neo::sema::SemaResult sema = neo::sema::runSema(*parsed.program);
    if (!sema.ok()) {
        outcome.phase = Phase::Sema;
        outcome.name = "SyntaxError";
        const auto& error = sema.errors.front();
        outcome.message = error.message + " (" +
                          std::to_string(error.location.line) + ":" +
                          std::to_string(error.location.column) + ")";
        return outcome;
    }

    neo::compiler::Compiler compiler(
        static_cast<const neo::frontend::Program&>(*parsed.program), sema,
        neo::compiler::CompilerOptions{filename});
    neo::compiler::CompileResult compiled = compiler.compile();
    if (!compiled.ok()) {
        outcome.phase = Phase::Compile;
        outcome.name = "SyntaxError";
        if (!compiled.errors.empty()) {
            const auto& error = compiled.errors.front();
            outcome.message = error.message + " (" +
                              std::to_string(error.range.start.line) + ":" +
                              std::to_string(error.range.start.column) + ")";
        }
        return outcome;
    }

    neo::vm::Code* code = compiled.code.get();
    ctx->retainCode(std::move(compiled.code));

    Watchdog watchdog(ctx, timeoutMs);
    neo::vm::VM machine(ctx, code);
    Value* result = machine.run();
    watchdog.stop();

    if (watchdog.timedOut()) {
        outcome.phase = Phase::Timeout;
        outcome.name = "Timeout";
        outcome.message = "test exceeded " + std::to_string(timeoutMs) + "ms";
        return outcome;
    }
    if (result == nullptr) {
        outcome.value = ctx->createUndefined();
        return outcome;
    }
    if (neo::core::detail::isErrorValue(result) ||
        neo::core::detail::isInterruptValue(result)) {
        outcome.phase = Phase::Runtime;
        outcome.name = errorNameOf(ctx, result);
        outcome.message = errorMessageOf(ctx, result);
        outcome.value = result;
        return outcome;
    }
    outcome.value = result;
    return outcome;
}

bool shouldSkip(const Metadata& meta, const RunnerOptions& options,
                std::string& reason) {
    if (meta.hasFlag("CanBlockIsTrue")) {
        reason = "main context cannot block";
        return true;
    }
    for (const std::string& feature : meta.features) {
        for (const std::string& skipped : options.skipFeatures) {
            if (feature == skipped) {
                reason = "feature not implemented: " + feature;
                return true;
            }
        }
    }
    for (const std::string& include : meta.includes) {
        if (include == "atomicsHelper.js" || include == "testAtomics.js") {
            reason = "$262.agent not implemented (M6-3)";
            return true;
        }
        if (include == "temporalHelpers.js") {
            reason = "Temporal not implemented";
            return true;
        }
        if (include == "resizableArrayBufferUtils.js") {
            reason = "resizable ArrayBuffer not implemented";
            return true;
        }
    }
    return false;
}

// —— async 用例（flags: [async]）——
// test262 的 asyncTest 在完成时调用全局 $DONE(error?)；这里用 native $DONE
// 记录结果，脚本执行后驱动微任务队列直到 $DONE 或超时。
struct AsyncDoneState {
    bool done = false;
    bool failed = false;
    std::string errorName;
    std::string errorMessage;
};

AsyncDoneState* g_asyncDone = nullptr;

Value* asyncDoneFn(IContext* ctx, Value*, size_t argc, Value* argv[]) {
    if (g_asyncDone == nullptr) return ctx->createUndefined();
    g_asyncDone->done = true;
    if (argc > 0 && argv[0]->type()->kind() != TypeKind::Undefined) {
        g_asyncDone->failed = true;
        g_asyncDone->errorName = errorNameOf(ctx, argv[0]);
        g_asyncDone->errorMessage = errorMessageOf(ctx, argv[0]);
    }
    return ctx->createUndefined();
}

bool installAsyncDone(IContext* ctx) {
    Value* fn = ctx->createNativeFunction(asyncDoneFn, 0, {});
    if (fn == ctx->oomValue()) return false;
    ctx->setFunctionName(fn, "$DONE");
    return ctx->defineGlobal("$DONE", fn, true, false, true);
}

// 驱动微任务直到 $DONE；返回 false 表示超时或队列耗尽仍未完成。
bool drainAsync(IContext* ctx, AsyncDoneState& state, int timeoutMs,
                bool& timedOut) {
    timedOut = false;
    const auto start = std::chrono::steady_clock::now();
    while (!state.done && ctx->hasRunnableTask()) {
        if (timeoutMs > 0) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start);
            if (elapsed.count() > timeoutMs) {
                timedOut = true;
                return false;
            }
        }
        ctx->runOneTask();
    }
    return state.done;
}

bool runHarness(const RunnerOptions& options, IContext* ctx,
                const Metadata& meta, TestResult& result) {
    std::vector<std::string> files = {"sta.js", "assert.js"};
    for (const std::string& include : meta.includes) {
        if (include == "sta.js" || include == "assert.js") continue;
        files.push_back(include);
    }
    for (const std::string& file : files) {
        const std::filesystem::path path =
            std::filesystem::path(options.test262Root) / "harness" / file;
        const std::string source = readFile(path);
        if (source.empty()) {
            result.status = Status::Fail;
            result.reason = "missing harness file: " + file;
            return false;
        }
        ScriptOutcome outcome =
            executeScript(ctx, source, "harness/" + file, false, 0);
        if (outcome.phase != Phase::Ok) {
            result.status = Status::Fail;
            result.reason = "harness error in " + file + ": " + outcome.message;
            result.errorName = outcome.name;
            result.errorMessage = outcome.message;
            return false;
        }
    }
    return true;
}

bool runVariant(const RunnerOptions& options, const std::string& absPath,
                const std::string& variant, const Metadata& meta,
                TestResult& result) {
    auto alloc = neo::infra::createMallocAllocator();
    NullSink sink;
    neo::infra::Console console(&sink);
    std::unique_ptr<IContext> ctx = neo::core::createContext(alloc.get(), &console);

    // 尾调用用例需连续执行 10 万次调用；调试构建下耗时远超普通用例，
    // 对该 feature 单独放宽超时，避免把性能差异误判为失败。
    int timeoutMs = options.timeoutMs;
    if (timeoutMs > 0) {
        for (const std::string& feature : meta.features) {
            if (feature == "tail-call-optimization" && timeoutMs < 30000) {
                timeoutMs = 30000;
            }
        }
    }

    HostState host;
    host.ctx = ctx.get();
    host.test262Root = options.test262Root;
    host.filename = result.path;
    host.timeoutMs = timeoutMs;
    host.verbose = options.verbose;
    g_host = &host;
    ctx->setModuleLoader(moduleLoaderNative, &host);

    if (!installHost(ctx.get())) {
        g_host = nullptr;
        result.status = Status::Fail;
        result.reason = "failed to install host functions";
        return false;
    }

    const bool raw = meta.hasFlag("raw");
    if (!raw && !runHarness(options, ctx.get(), meta, result)) {
        g_host = nullptr;
        return false;
    }

    const bool isAsync = meta.hasFlag("async");
    AsyncDoneState asyncState;
    if (isAsync) {
        g_asyncDone = &asyncState;
        if (!installAsyncDone(ctx.get())) {
            g_asyncDone = nullptr;
            g_host = nullptr;
            result.status = Status::Fail;
            result.reason = "failed to install $DONE";
            return false;
        }
    }

    const std::string source = readFile(absPath);
    const bool isModule = meta.hasFlag("module");
    const bool strict = variant == "strict";
    ScriptOutcome outcome =
        isModule ? executeModule(ctx.get(), source, result.path, timeoutMs)
                 : executeScript(ctx.get(), source, result.path, strict,
                                 timeoutMs);

    if (isAsync && !meta.hasNegative && outcome.phase == Phase::Ok) {
        bool timedOut = false;
        const bool completed =
            drainAsync(ctx.get(), asyncState, timeoutMs, timedOut);
        if (!completed) {
            outcome.phase = timedOut ? Phase::Timeout : Phase::Runtime;
            outcome.name = timedOut ? "Timeout" : "AsyncTestError";
            outcome.message =
                timedOut ? "async test exceeded " + std::to_string(timeoutMs) + "ms"
                         : "async test did not complete";
        } else if (asyncState.failed) {
            outcome.phase = Phase::Runtime;
            outcome.name = asyncState.errorName;
            outcome.message = asyncState.errorMessage;
        }
    }
    g_asyncDone = nullptr;
    g_host = nullptr;

    if (meta.hasNegative) {
        const std::string& expectedPhase = meta.negative.phase;
        const std::string& expectedType = meta.negative.type;
        if (expectedPhase == "parse") {
            if (outcome.phase == Phase::Parse || outcome.phase == Phase::Sema ||
                outcome.phase == Phase::Compile) {
                if (expectedType.empty() || outcome.name == expectedType) {
                    return true;
                }
                result.status = Status::Fail;
                result.reason = "expected " + expectedType + " at parse, got " +
                                outcome.name;
                return false;
            }
            result.status = Status::Fail;
            result.reason = outcome.phase == Phase::Ok
                                ? "expected parse error, test completed"
                                : "expected parse error, got runtime error";
            result.errorName = outcome.name;
            result.errorMessage = outcome.message;
            return false;
        }
        if (expectedPhase == "resolution") {
            // 链接/解析期错误：编译阶段或 importModule 建链阶段返回错误。
            if (outcome.phase == Phase::Runtime ||
                outcome.phase == Phase::Parse || outcome.phase == Phase::Sema ||
                outcome.phase == Phase::Compile) {
                if (expectedType.empty() || outcome.name == expectedType) {
                    return true;
                }
                result.status = Status::Fail;
                result.reason = "expected " + expectedType +
                                " at resolution, got " + outcome.name;
                return false;
            }
            result.status = Status::Fail;
            result.reason = "expected resolution error, test completed";
            return false;
        }
        if (expectedPhase == "runtime") {
            if (outcome.phase != Phase::Runtime) {
                result.status = Status::Fail;
                result.reason = outcome.phase == Phase::Ok
                                    ? "expected runtime error, test completed"
                                    : "expected runtime error, got " +
                                          outcome.name;
                return false;
            }
            if (!expectedType.empty() && outcome.name != expectedType) {
                result.status = Status::Fail;
                result.reason = "expected " + expectedType + ", got " +
                                outcome.name;
                result.errorName = outcome.name;
                result.errorMessage = outcome.message;
                return false;
            }
            return true;
        }
        result.status = Status::Fail;
        result.reason = "unsupported negative phase: " + expectedPhase;
        return false;
    }

    if (outcome.phase != Phase::Ok) {
        result.status = Status::Fail;
        if (outcome.phase == Phase::Timeout) {
            result.reason = outcome.message;
        } else if (outcome.phase == Phase::Runtime) {
            result.reason = "uncaught " + outcome.name;
            if (!outcome.message.empty()) {
                result.reason += ": " + outcome.message;
            }
        } else {
            result.reason = "compile error: " + outcome.message;
        }
        result.errorName = outcome.name;
        result.errorMessage = outcome.message;
        return false;
    }
    return true;
}

}  // namespace

const char* statusName(Status status) {
    switch (status) {
        case Status::Pass: return "PASS";
        case Status::Fail: return "FAIL";
        case Status::Skip: return "SKIP";
    }
    return "?";
}

TestResult runTest(const RunnerOptions& options, const std::string& absPath,
                   const std::string& relPath) {
    TestResult result;
    result.path = relPath;

    const std::string source = readFile(absPath);
    if (source.empty()) {
        result.status = Status::Fail;
        result.reason = "cannot read test file";
        return result;
    }

    const Metadata meta = parseMetadata(source);
    std::string skipReason;
    if (shouldSkip(meta, options, skipReason)) {
        result.status = Status::Skip;
        result.reason = std::move(skipReason);
        return result;
    }

    std::vector<std::string> variants;
    if (meta.hasFlag("module")) {
        // 模块代码恒为严格模式，test262 不为模块生成 sloppy/strict 两变体。
        variants = {"module"};
    } else if (meta.hasFlag("raw")) {
        variants = {"raw"};
    } else if (meta.hasFlag("onlyStrict")) {
        variants = {"strict"};
    } else if (meta.hasFlag("noStrict")) {
        variants = {"sloppy"};
    } else {
        variants = {"sloppy", "strict"};
    }

    for (const std::string& variant : variants) {
        TestResult current;
        current.path = relPath;
        current.variant = variant;
        if (!runVariant(options, absPath, variant, meta, current)) {
            if (current.status == Status::Pass) current.status = Status::Fail;
            if (variants.size() > 1) {
                current.reason = "[" + variant + "] " + current.reason;
            }
            return current;
        }
    }
    result.status = Status::Pass;
    return result;
}

}  // namespace neo::test262
