// RegExpTest.cpp - RegExp 类型/内建与 String 正则方法端到端测试（ADR-062 R4）

#include "compiler/Compiler.h"
#include "core/IContext.h"
#include "core/Scope.h"
#include "core/types/Array.h"
#include "core/types/Boolean.h"
#include "core/types/Number.h"
#include "core/types/String.h"
#include "frontend/Parser.h"
#include "infra/Console.h"
#include "infra/IAllocator.h"
#include "infra/MallocAllocator.h"
#include "sema/Sema.h"
#include "vm/VM.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>

namespace {

using neo::compiler::CompileResult;
using neo::compiler::Compiler;
using neo::compiler::CompilerOptions;
using neo::core::BooleanData;
using neo::core::IContext;
using neo::core::NumberData;
using neo::core::StringData;
using neo::core::TypeKind;
using neo::core::Value;
using neo::core::createContext;
using neo::frontend::Parser;
using neo::frontend::ParserOptions;
using neo::frontend::Program;
using neo::frontend::SourceType;
using neo::infra::Console;
using neo::infra::IOutputSink;
using neo::infra::createMallocAllocator;
using neo::sema::SemaResult;
using neo::sema::runSema;
using neo::vm::VM;

class NullSink : public IOutputSink {
public:
    void write(std::string_view) override {}
    void writeLine(std::string_view) override {}
    void flush() override {}
};

struct Fixture {
    std::unique_ptr<neo::infra::IAllocator> alloc = createMallocAllocator();
    NullSink sink;
    Console console{&sink};
    std::unique_ptr<IContext> ctx = createContext(alloc.get(), &console);
};

CompileResult compileSource(const std::string& source) {
    Parser parser(source, ParserOptions{SourceType::Script});
    auto parsed = parser.parseProgram();
    EXPECT_TRUE(parsed.ok());
    SemaResult sema = runSema(*parsed.program);
    EXPECT_TRUE(sema.ok());
    Compiler compiler(static_cast<const Program&>(*parsed.program), sema,
                      CompilerOptions{"test.js"});
    return compiler.compile();
}

Value* runScript(Fixture& f, const std::string& source) {
    CompileResult result = compileSource(source);
    EXPECT_TRUE(result.ok())
        << (result.errors.empty() ? std::string() : result.errors[0].message);
    if (!result.ok()) return nullptr;
    VM vm(f.ctx.get(), result.code.get());
    (void)vm.run();
    return f.ctx->root()->lookupChain("result");
}

std::string stringValue(Value* value) {
    EXPECT_NE(value, nullptr);
    if (value == nullptr || value->type()->kind() != TypeKind::String) {
        return {};
    }
    return static_cast<StringData*>(value->data())->value;
}

double numberValue(Value* value) {
    EXPECT_NE(value, nullptr);
    if (value == nullptr || value->type()->kind() != TypeKind::Number) {
        return 0.0;
    }
    return static_cast<NumberData*>(value->data())->value;
}

bool boolValue(Value* value) {
    EXPECT_NE(value, nullptr);
    if (value == nullptr || value->type()->kind() != TypeKind::Boolean) {
        return false;
    }
    return static_cast<BooleanData*>(value->data())->value;
}

}  // namespace

TEST(RegExpTest, LiteralTestAndProperties) {
    Fixture f;
    Value* result = runScript(
        f,
        "var r = /ab+c/i;"
        "var result = r.test('xxABBC') + ':' + r.source + ':' + r.flags;");
    EXPECT_EQ(stringValue(result), "true:ab+c:i");
}

TEST(RegExpTest, ExecUpdatesLastIndexForGlobal) {
    Fixture f;
    Value* result = runScript(
        f,
        "var r = /a/g;"
        "var m = r.exec('aXa');"
        "var result = m[0] + ':' + m.index + ':' + r.lastIndex;");
    EXPECT_EQ(stringValue(result), "a:0:1");
}

TEST(RegExpTest, ConstructorAndCaptures) {
    Fixture f;
    Value* result = runScript(
        f,
        "var m = new RegExp('a(\\\\d+)').exec('xa12');"
        "var result = m[0] + ':' + m[1];");
    EXPECT_EQ(stringValue(result), "a12:12");
}

TEST(RegExpTest, NamedGroupsAndIndices) {
    Fixture f;
    Value* result = runScript(
        f,
        "var m = /(?<year>\\d{4})-(?<month>\\d{2})/d.exec('2026-11');"
        "var result = m.groups.year + ':' + m.groups.month + ':' +"
        " m.indices[1][0] + ':' + m.indices.groups.month[0];");
    EXPECT_EQ(stringValue(result), "2026:11:0:5");
}

TEST(RegExpTest, StringMatchGlobal) {
    Fixture f;
    Value* result = runScript(
        f,
        "var m = 'a1b2'.match(/\\d/g);"
        "var result = m[0] + ':' + m[1] + ':' + m.length;");
    EXPECT_EQ(stringValue(result), "1:2:2");
}

TEST(RegExpTest, StringReplaceWithCapture) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = 'a1b2'.replace(/(\\d)/g, '[$1]');");
    EXPECT_EQ(stringValue(result), "a[1]b[2]");
}

TEST(RegExpTest, StringReplaceAllStringPattern) {
    Fixture f;
    Value* result = runScript(
        f, "var result = 'aXbXc'.replaceAll('X', '-');");
    EXPECT_EQ(stringValue(result), "a-b-c");
}

TEST(RegExpTest, MatchAllIteratorPrototypeAndToStringTag) {
    Fixture f;
    Value* result = runScript(
        f,
        "var it = /./[Symbol.matchAll]('');\n"
        "var p = Object.getPrototypeOf(it);\n"
        "var iterProto = Object.getPrototypeOf(\n"
        "    Object.getPrototypeOf([][Symbol.iterator]()));\n"
        "var result = typeof p.next + '|' + p[Symbol.toStringTag] + '|' +\n"
        "             (Object.getPrototypeOf(p) === iterProto);");
    EXPECT_EQ(stringValue(result), "function|RegExp String Iterator|true");
}

TEST(RegExpTest, MatchAllIteratorCoercesMatchZeroToString) {
    Fixture f;
    Value* result = runScript(
        f,
        "var re = /./g;\n"
        "var iter = re[Symbol.matchAll]('');\n"
        "var internal;\n"
        "RegExp.prototype.exec = function() {\n"
        "  internal = this;\n"
        "  return { get 0() { return { toString: function() { return ''; } }; } };\n"
        "};\n"
        "iter.next();\n"
        "var result = internal.lastIndex;");
    EXPECT_DOUBLE_EQ(numberValue(result), 1.0);
}

TEST(RegExpTest, MatchAllIteratorPropagatesToStringError) {
    Fixture f;
    Value* result = runScript(
        f,
        "var re = /./g;\n"
        "var iter = re[Symbol.matchAll]('');\n"
        "RegExp.prototype.exec = function() {\n"
        "  return { get 0() { return { toString: function() { throw new Error('boom'); } }; } };\n"
        "};\n"
        "var result;\n"
        "try { iter.next(); result = 'no'; }\n"
        "catch (e) { result = e.message; }");
    EXPECT_EQ(stringValue(result), "boom");
}

TEST(RegExpTest, StringSearch) {
    Fixture f;
    Value* result = runScript(f, "var result = 'abc'.search(/b/);");
    EXPECT_DOUBLE_EQ(numberValue(result), 1.0);
}

TEST(RegExpTest, StringSplit) {
    Fixture f;
    Value* result = runScript(
        f,
        "var parts = 'a1b2c'.split(/\\d/);"
        "var result = parts.join(':');");
    EXPECT_EQ(stringValue(result), "a:b:c");
}

TEST(RegExpTest, StringSplitTreatsStringSeparatorLiterally) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = 'a.b.c'.split('.').join(':');");
    EXPECT_EQ(stringValue(result), "a:b:c");
}

TEST(RegExpTest, StringSplitUndefinedSeparatorReturnsWholeString) {
    Fixture f;
    Value* result = runScript(
        f,
        "var parts = 'undefined'.split();"
        "var result = parts.length + ':' + parts[0];");
    EXPECT_EQ(stringValue(result), "1:undefined");
}

TEST(RegExpTest, StringSplitEmptySeparatorSplitsCodePoints) {
    Fixture f;
    Value* result = runScript(
        f,
        "var parts = '\\u{1F600}x'.split('');"
        "var result = parts.length + ':' + parts[0];");
    EXPECT_EQ(stringValue(result), "2:\xF0\x9F\x98\x80");
}

TEST(RegExpTest, StringReplaceTreatsStringPatternLiterally) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = 'a.b'.replace('.', '-');");
    EXPECT_EQ(stringValue(result), "a-b");
}

TEST(RegExpTest, MatchAllIterator) {
    Fixture f;
    Value* result = runScript(
        f,
        "var it = 'a1b2'.matchAll(/(\\d)/g);"
        "var a = it.next().value;"
        "var b = it.next().value;"
        "var result = a[0] + ':' + b[0];");
    EXPECT_EQ(stringValue(result), "1:2");
}

TEST(RegExpTest, SymbolMethods) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = /b/[Symbol.search]('abc');");
    EXPECT_DOUBLE_EQ(numberValue(result), 1.0);
}

TEST(RegExpTest, InvalidPatternThrowsSyntaxError) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = 'none';"
        "try { new RegExp('['); }"
        "catch (e) { result = e.name; }");
    EXPECT_EQ(stringValue(result), "SyntaxError");
}

TEST(RegExpTest, SymbolSpeciesReturnsThis) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = RegExp[Symbol.species] === RegExp;");
    EXPECT_TRUE(boolValue(result));
}

TEST(RegExpTest, VModeUnicodeSets) {
    Fixture f;
    Value* result = runScript(
        f,
        "var a = /[\\p{ASCII}&&\\p{Letter}]+/v.test('abc');"
        "var b = /[[a-z]--[aeiou]]+/v.test('bcdf');"
        "var result = a && b;");
    EXPECT_TRUE(boolValue(result));
}

TEST(RegExpTest, AnnexBLegacyOctalInLiteral) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = /^\\1$/.test('\\x01');");
    EXPECT_TRUE(boolValue(result));
}

TEST(RegExpTest, SourceEscapesPattern) {
    Fixture f;
    Value* result = runScript(
        f,
        "var a = new RegExp('').source;"
        "var b = new RegExp('a/b').source;"
        "var c = new RegExp('\\n').source;"
        "var d = new RegExp('\\u2028').source;"
        "var result = a + '|' + b + '|' + c + '|' + d;");
    EXPECT_EQ(stringValue(result), "(?:)|a\\/b|\\n|\\u2028");
}

TEST(RegExpTest, ToStringUsesEscapedSource) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = new RegExp('').toString();");
    EXPECT_EQ(stringValue(result), "/(?:)/");
}

TEST(RegExpTest, SymbolSearchRestoresLastIndex) {
    Fixture f;
    Value* result = runScript(
        f,
        "var r = /b/;"
        "r.lastIndex = 5;"
        "var index = r[Symbol.search]('abc');"
        "var result = index + ':' + r.lastIndex;");
    EXPECT_EQ(stringValue(result), "1:5");
}

TEST(RegExpTest, CompileReinitializesInPlace) {
    Fixture f;
    Value* result = runScript(
        f,
        "var r = /a/;"
        "r.compile('b+', 'g');"
        "var matched = r.test('bbb');"
        "var result = r.source + ':' + r.flags + ':' + matched + ':' + r.lastIndex;");
    EXPECT_EQ(stringValue(result), "b+:g:true:3");
}

TEST(RegExpTest, SplitUsesStickyClone) {
    Fixture f;
    Value* result = runScript(
        f,
        "var r = /,/y;"
        "r.lastIndex = 99;"
        "var parts = 'a,b,c'.split(r);"
        "var result = parts.join('|') + ':' + r.lastIndex;");
    EXPECT_EQ(stringValue(result), "a|b|c:99");
}

TEST(RegExpTest, TestUsesOverridableExec) {
    Fixture f;
    Value* result = runScript(
        f,
        "var r = /a/;"
        "r.exec = function() { return null; };"
        "var result = r.test('a');");
    EXPECT_FALSE(boolValue(result));
}

TEST(RegExpTest, MatchAllDoesNotMutateLastIndex) {
    Fixture f;
    Value* result = runScript(
        f,
        "var r = /(\\d)/g;"
        "r.lastIndex = 0;"
        "var it = r[Symbol.matchAll]('a1b2');"
        "var before = r.lastIndex;"
        "var first = it.next().value;"
        "var result = before + ':' + first[0] + ':' + r.lastIndex;");
    EXPECT_EQ(stringValue(result), "0:1:0");
}

TEST(RegExpTest, UnicodeSetsGetterRejectsOrdinaryObject) {
    Fixture f;
    Value* result = runScript(
        f,
        "var g = Object.getOwnPropertyDescriptor("
        "RegExp.prototype, 'unicodeSets').get;"
        "var threw = false;"
        "try { g.call({}); } catch (e) { threw = e instanceof TypeError; }"
        "var protoVal = g.call(RegExp.prototype);"
        "var result = threw + ':' + (protoVal === undefined);");
    EXPECT_EQ(stringValue(result), "true:true");
}

TEST(RegExpTest, SymbolMatchUsesOverridableExec) {
    Fixture f;
    Value* result = runScript(
        f,
        "var r = /a/;"
        "r.exec = function() { return null; };"
        "var result = r[Symbol.match]('a');");
    EXPECT_EQ(result->type()->kind(), TypeKind::Null);
}

TEST(RegExpTest, SymbolSearchUsesOverridableExec) {
    Fixture f;
    Value* result = runScript(
        f,
        "var r = /a/;"
        "r.exec = function() { return null; };"
        "var result = r[Symbol.search]('a');");
    EXPECT_DOUBLE_EQ(numberValue(result), -1.0);
}

TEST(RegExpTest, SymbolReplaceUsesOverridableExec) {
    Fixture f;
    Value* result = runScript(
        f,
        "var r = /a/;"
        "r.exec = function() { return null; };"
        "var result = 'a'.replace(r, 'x') + ':' + "
        "'a'.replace(r, function() { return 'y'; });");
    EXPECT_EQ(stringValue(result), "a:a");
}

TEST(RegExpTest, MatchAllAdvancesOnEmptyMatches) {
    Fixture f;
    Value* result = runScript(
        f,
        "var it = 'ab'.matchAll(/(?:)/g);"
        "var count = 0;"
        "while (!it.next().done) count++;"
        "var result = count;");
    EXPECT_DOUBLE_EQ(numberValue(result), 3.0);
}

TEST(RegExpTest, PrototypeGetterAndMethodLengths) {
    Fixture f;
    Value* result = runScript(
        f,
        "var sourceGetter = Object.getOwnPropertyDescriptor("
        "  RegExp.prototype, 'source').get;"
        "var result ="
        "  (sourceGetter.call(RegExp.prototype) === '(?:)') + ':' +"
        "  RegExp.prototype.exec.length + ':' +"
        "  RegExp.prototype.test.length + ':' +"
        "  RegExp.prototype.compile.length;");
    EXPECT_EQ(stringValue(result), "true:1:1:2");
}

TEST(RegExpTest, ExecReadsLastIndexOnceWithoutWritingWhenNonGlobal) {
    Fixture f;
    Value* result = runScript(
        f,
        "var gets = 0;"
        "var counter = { valueOf() { gets++; return 0; } };"
        "var r = /./;"
        "r.lastIndex = counter;"
        "var m = r.exec('abc');"
        "var result = (m[0] === 'a') + ':' + gets + ':' +"
        "  (r.lastIndex === counter);");
    EXPECT_EQ(stringValue(result), "true:1:true");
}

TEST(RegExpTest, MatchAllToStringPrecedesFlagsAndIsGeneric) {
    Fixture f;
    Value* result = runScript(
        f,
        "var order = [];"
        "var receiver = {"
        "  get flags() { order.push('flags'); return 'g'; }"
        "};"
        "var arg = { toString() { order.push('arg'); return 'a'; } };"
        "RegExp.prototype[Symbol.matchAll].call(receiver, arg);"
        "var result = order.join(',');");
    EXPECT_EQ(stringValue(result), "arg,flags");
}

TEST(RegExpTest, StringMatchAllRejectsNonGlobalOrUndefinedFlags) {
    Fixture f;
    Value* result = runScript(
        f,
        "var nonGlobal = false;"
        "try { ''.matchAll(/a/); } catch (e) { nonGlobal = e instanceof TypeError; }"
        "var undefinedFlags = false;"
        "var re = /a/g;"
        "Object.defineProperty(re, 'flags', { value: undefined });"
        "try { ''.matchAll(re); } catch (e) {"
        "  undefinedFlags = e instanceof TypeError;"
        "}"
        "var result = nonGlobal + ':' + undefinedFlags;");
    EXPECT_EQ(stringValue(result), "true:true");
}

TEST(RegExpTest, GroupsObjectHasNullPrototypeAndIsUnconditional) {
    Fixture f;
    Value* result = runScript(
        f,
        "var named = /(?<__proto__>a)/.exec('a');"
        "var plain = /a/.exec('a');"
        "var withIndices = /a/d.exec('a');"
        "var result ="
        "  (Object.getPrototypeOf(named.groups) === null) + ':' +"
        "  (named.groups.__proto__ === 'a') + ':' +"
        "  plain.hasOwnProperty('groups') + ':' +"
        "  (plain.groups === undefined) + ':' +"
        "  withIndices.indices.hasOwnProperty('groups') + ':' +"
        "  (withIndices.indices.groups === undefined);");
    EXPECT_EQ(stringValue(result), "true:true:true:true:true:true");
}

TEST(RegExpTest, EscapeSpecialCharacters) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = RegExp.escape('a.b*c');");
    EXPECT_EQ(stringValue(result), "\\x61\\.b\\*c");
}

TEST(RegExpTest, EscapeLeadingDigitAndPunctuator) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = RegExp.escape('1') + ':' + RegExp.escape('-');");
    EXPECT_EQ(stringValue(result), "\\x31:\\x2d");
}

TEST(RegExpTest, EscapeWhitespaceAndLineTerminators) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = RegExp.escape(' \\n\\t\\u3000');");
    EXPECT_EQ(stringValue(result), "\\x20\\n\\t\\u3000");
}

TEST(RegExpTest, EscapeSurrogateAndNonAscii) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = RegExp.escape('\\uD800') + ':' + RegExp.escape('中');");
    EXPECT_EQ(stringValue(result), "\\ud800:中");
}

TEST(RegExpTest, EscapeRoundTripsAsPattern) {
    Fixture f;
    Value* result = runScript(
        f,
        "var s = 'a.b*c? [d]';"
        "var result = new RegExp('^' + RegExp.escape(s) + '$').test(s);");
    EXPECT_TRUE(boolValue(result));
}

TEST(RegExpTest, EscapeRejectsNonString) {
    Fixture f;
    Value* result = runScript(
        f,
        "var result = 'none';"
        "try { RegExp.escape(1); }"
        "catch (e) { result = e.name; }");
    EXPECT_EQ(stringValue(result), "TypeError");
}
