// RegexEngine.cpp - 正则引擎门面（ADR-062）

#include "regex/RegexEngine.h"

#include "infra/PerfProbe.h"
#include "regex/RegexCompiler.h"
#include "regex/RegexParser.h"
#include "regex/RegexPikeVM.h"
#include "regex/RegexVM.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <utility>

namespace neo::regex {

NEO_PERF_SLOT(regex_exec);
NEO_PERF_SLOT(regex_pike_exec);
NEO_PERF_SLOT(regex_backtrack_exec);
NEO_PERF_SLOT(regex_compile);
NEO_PERF_SLOT(regex_compile_cache_hit);
NEO_PERF_SLOT(regex_compile_miss);
NEO_PERF_SLOT(regex_parse);
NEO_PERF_SLOT(regex_codegen);

namespace {

std::uint8_t packFlags(Flags flags) {
    std::uint8_t bits = 0;
    if (flags.hasIndices) bits |= 1u << 0;
    if (flags.global) bits |= 1u << 1;
    if (flags.ignoreCase) bits |= 1u << 2;
    if (flags.multiline) bits |= 1u << 3;
    if (flags.dotAll) bits |= 1u << 4;
    if (flags.unicode) bits |= 1u << 5;
    if (flags.unicodeSets) bits |= 1u << 6;
    if (flags.sticky) bits |= 1u << 7;
    return bits;
}

std::uint8_t packDialect(Dialect dialect) {
    std::uint8_t bits = 0;
    if (dialect.annexB) bits |= 1u << 0;
    if (dialect.allowLookbehind) bits |= 1u << 1;
    if (dialect.allowBackrefs) bits |= 1u << 2;
    return bits;
}

}  // namespace

RegexEngine::RegexEngine(RegexHost& host,
                         std::pmr::memory_resource* memory)
    : host_(host), memory_(memory) {
    (void)memory_;
}

RegexEngine::CacheKey RegexEngine::makeKey(std::string_view pattern,
                                           Flags flags, Dialect dialect) {
    CacheKey key;
    key.pattern.assign(pattern);
    key.flags = packFlags(flags);
    key.dialect = packDialect(dialect);
    return key;
}

std::size_t RegexEngine::CacheKeyHash::operator()(const CacheKey& key) const {
    std::size_t hash = std::hash<std::string>{}(key.pattern);
    hash ^= static_cast<std::size_t>(key.flags) + 0x9e3779b9u +
            (hash << 6) + (hash >> 2);
    hash ^= static_cast<std::size_t>(key.dialect) + 0x9e3779b9u +
            (hash << 6) + (hash >> 2);
    return hash;
}

void RegexEngine::remember(const CacheKey& key,
                           std::shared_ptr<const Program> program) {
    if (cache_.size() >= kCacheCapacity) {
        const CacheKey& oldest = lru_.back();
        cache_.erase(oldest);
        lru_.pop_back();
    }
    lru_.push_front(key);
    cache_.emplace(key, CacheEntry{std::move(program), lru_.begin()});
}

CompileResult compilePattern(std::string_view pattern, Flags flags,
                             Dialect dialect) {
    if (flags.unicode && flags.unicodeSets) {
        return CompileResult{
            nullptr,
            CompileError{0,
                         "Regular expression flags 'u' and 'v' are mutually "
                         "exclusive"}};
    }

    NEO_PERF_SCOPE(regex_compile);
    ParseResult parsed;
    {
        NEO_PERF_SCOPE(regex_parse);
        RegexParser parser(pattern, flags, dialect);
        parsed = parser.parse();
    }
    if (!parsed.ok()) {
        return CompileResult{nullptr, std::move(parsed.error)};
    }

    NEO_PERF_SCOPE(regex_codegen);
    RegexCompiler compiler;
    return compiler.compile(parsed, pattern, flags, dialect);
}

CompileResult RegexEngine::compile(std::string_view pattern, Flags flags,
                                   Dialect dialect) {
    if (flags.unicode && flags.unicodeSets) {
        return CompileResult{
            nullptr,
            CompileError{0,
                         "Regular expression flags 'u' and 'v' are mutually "
                         "exclusive"}};
    }

    const CacheKey key = makeKey(pattern, flags, dialect);
    auto it = cache_.find(key);
    if (it != cache_.end()) {
        NEO_PERF_COUNT(regex_compile_cache_hit);
        lru_.splice(lru_.begin(), lru_, it->second.order);
        return CompileResult{it->second.program, std::nullopt};
    }

    NEO_PERF_COUNT(regex_compile_miss);
    CompileResult result = compilePattern(pattern, flags, dialect);
    if (result.ok()) remember(key, result.program);
    return result;
}

MatchResult RegexEngine::exec(const Program& program, const Subject& subject,
                              ExecOptions options) {
    NEO_PERF_SCOPE(regex_exec);
    NEO_PERF_GAUGE(regex_exec, static_cast<uint64_t>(subject.size()));
    // regular 子集走线性 Pike VM，避免灾难性回溯；反向引用/前后瞻仍由
    // 回溯 VM 执行（受 stepLimit 预算保护）。
    if (supportsPikeVM(program)) {
        NEO_PERF_SCOPE(regex_pike_exec);
        // Pike VM 是 O(输入长度 × 程序规模) 的线性模拟，固定预算会在合法的大
        // 输入上误判为灾难性回溯。这里把预算下限抬到与输入长度成正比，仍由
        // host_.shouldAbort 提供外部取消；stepLimit==0 表示不限，保持原样。
        ExecOptions pikeOptions = options;
        if (pikeOptions.stepLimit != 0) {
            const std::uint64_t perState =
                static_cast<std::uint64_t>(program.instructions.size()) + 1;
            const std::uint64_t length =
                static_cast<std::uint64_t>(subject.size());
            const std::uint64_t linear =
                length > std::numeric_limits<std::uint64_t>::max() / perState / 2
                    ? std::numeric_limits<std::uint64_t>::max()
                    : length * perState * 2;
            if (linear > pikeOptions.stepLimit) {
                pikeOptions.stepLimit = linear;
            }
        }
        RegexPikeVM vm(program, subject, host_);
        return vm.exec(pikeOptions);
    }
    NEO_PERF_SCOPE(regex_backtrack_exec);
    RegexVM vm(program, subject, host_);
    return vm.exec(options);
}

}  // namespace neo::regex
