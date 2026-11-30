// RegexParserTest.cpp - 正则 Parser / flags / Subject 单测（ADR-062 R0）
//
// 引擎单测不依赖 IContext：TestHost 只提供空的 Unicode 表与永不中止策略。

#include "regex/RegexAst.h"
#include "regex/RegexEngine.h"
#include "regex/RegexFlags.h"
#include "regex/RegexHost.h"
#include "regex/RegexParser.h"
#include "regex/RegexSubject.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace {

using neo::regex::CompileResult;
using neo::regex::Flags;
using neo::regex::RegexEngine;
using neo::regex::RegexHost;
using neo::regex::Subject;
using neo::regex::UnicodeTables;

class TestUnicodeTables final : public UnicodeTables {};

class TestHost final : public RegexHost {
public:
    const UnicodeTables& unicode() const override { return tables_; }
    bool shouldAbort(std::uint64_t) override { return false; }

private:
    TestUnicodeTables tables_;
};

struct Fixture {
    TestHost host;
    RegexEngine engine{host};

    CompileResult compile(const std::string& pattern,
                          const std::string& flags = "") {
        auto parsed = neo::regex::parseFlags(flags);
        EXPECT_TRUE(parsed.ok())
            << (parsed.error ? parsed.error->message : std::string());
        return engine.compile(pattern, parsed.flags);
    }

    // 只测语法：不进入 Compiler，允许 R2/R3 才实现的节点。
    neo::regex::ParseResult parse(const std::string& pattern,
                                  const std::string& flags = "") {
        auto parsed = neo::regex::parseFlags(flags);
        EXPECT_TRUE(parsed.ok())
            << (parsed.error ? parsed.error->message : std::string());
        neo::regex::RegexParser parser(pattern, parsed.flags, {});
        return parser.parse();
    }
};

void expectError(const CompileResult& result, const char* needle) {
    ASSERT_FALSE(result.ok());
    ASSERT_TRUE(result.error.has_value());
    EXPECT_NE(result.error->message.find(needle), std::string::npos)
        << result.error->message;
}

}  // namespace

TEST(RegexFlagsTest, ParsesAllFlags) {
    auto result = neo::regex::parseFlags("dgimsuy");
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.flags.hasIndices);
    EXPECT_TRUE(result.flags.global);
    EXPECT_TRUE(result.flags.ignoreCase);
    EXPECT_TRUE(result.flags.multiline);
    EXPECT_TRUE(result.flags.dotAll);
    EXPECT_TRUE(result.flags.unicode);
    EXPECT_FALSE(result.flags.unicodeSets);
    EXPECT_TRUE(result.flags.sticky);
}

TEST(RegexFlagsTest, ParsesUnicodeSets) {
    auto result = neo::regex::parseFlags("v");
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.flags.unicodeSets);
    EXPECT_FALSE(result.flags.unicode);
}

TEST(RegexFlagsTest, RejectsDuplicateFlag) {
    auto result = neo::regex::parseFlags("gg");
    EXPECT_FALSE(result.ok());
}

TEST(RegexFlagsTest, RejectsUnknownFlag) {
    auto result = neo::regex::parseFlags("z");
    EXPECT_FALSE(result.ok());
}

TEST(RegexFlagsTest, RejectsUnicodeAndUnicodeSets) {
    auto result = neo::regex::parseFlags("uv");
    EXPECT_FALSE(result.ok());
}

TEST(RegexParserTest, RejectsDoubledReservedPunctuatorInVClass) {
    Fixture f;
    const char* patterns[] = {
        "[!!]", "[##]", "[$$]", "[%%]", "[**]", "[++]", "[,,]", "[..]",
        "[::]", "[;;]", "[<<]", "[==]", "[>>]", "[??]", "[@@]", "[``]",
        "[~~]", "[^^^]", "[_^^]",
    };
    for (const char* pattern : patterns) {
        CompileResult result = f.compile(pattern, "v");
        EXPECT_FALSE(result.ok()) << pattern;
    }
}

TEST(RegexParserTest, AllowsSingleAndEscapedReservedPunctuatorsInVClass) {
    Fixture f;
    EXPECT_TRUE(f.compile("[!]", "v").ok());
    EXPECT_TRUE(f.compile("[\\!\\!]", "v").ok());
    EXPECT_TRUE(f.compile("[^^]", "v").ok());  // 起始 ^ 为取反，随后单个 ^
    EXPECT_TRUE(f.compile("[!!]", "u").ok());  // u 模式无此限制
}

TEST(RegexParserTest, CompilesSimplePattern) {
    Fixture f;
    CompileResult result = f.compile("abc");
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.program->source, "abc");
    EXPECT_EQ(result.program->captureCount, 0u);
}

TEST(RegexParserTest, CompilesAlternationWithEmptyAlternative) {
    Fixture f;
    EXPECT_TRUE(f.compile("a|b|").ok());
}

TEST(RegexParserTest, CountsCapturesAndNamedGroups) {
    Fixture f;
    CompileResult result = f.compile("(a)(?:b)(?<name>c)");
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.program->captureCount, 2u);
    ASSERT_EQ(result.program->namedGroups.size(), 1u);
    EXPECT_EQ(result.program->namedGroups.front().name, "name");
    ASSERT_EQ(result.program->namedGroups.front().indices.size(), 1u);
    EXPECT_EQ(result.program->namedGroups.front().indices.front(), 2u);
}

TEST(RegexParserTest, ParsesQuantifiers) {
    Fixture f;
    EXPECT_TRUE(f.compile("a*b+?c{2}d{2,}e{2,3}?").ok());
}

TEST(RegexParserTest, ParsesCharacterClass) {
    Fixture f;
    EXPECT_TRUE(f.parse("[a-z\\d\\p{Letter}]", "u").ok());
}

TEST(RegexParserTest, ParsesAssertions) {
    Fixture f;
    EXPECT_TRUE(f.parse("^$\\b\\B(?=a)(?!b)(?<=c)(?<!d)").ok());
}

TEST(RegexParserTest, ParsesBackreferences) {
    Fixture f;
    EXPECT_TRUE(f.parse("(a)\\1").ok());
    EXPECT_TRUE(f.parse("(?<x>a)\\k<x>").ok());
}

TEST(RegexParserTest, ParsesUnicodeCodePointEscape) {
    Fixture f;
    EXPECT_TRUE(f.compile("\\u{1F600}", "u").ok());
}

TEST(RegexParserTest, RejectsUnterminatedGroup) {
    Fixture f;
    expectError(f.compile("(a"), "Unterminated group");
}

TEST(RegexParserTest, RejectsUnterminatedCharacterClass) {
    Fixture f;
    expectError(f.compile("[a"), "Unterminated character class");
}

TEST(RegexParserTest, RejectsNothingToRepeat) {
    Fixture f;
    expectError(f.compile("*a"), "Nothing to repeat");
}

TEST(RegexParserTest, RejectsQuantifierOutOfOrder) {
    Fixture f;
    expectError(f.compile("a{3,2}"), "out of order");
}

TEST(RegexParserTest, RejectsDuplicateNamedGroup) {
    Fixture f;
    expectError(f.compile("(?<x>a)(?<x>b)"), "Duplicate capture group name");
    // 嵌套：外层 Alternative 与内层同名组可同时参与匹配。
    expectError(f.compile("((?<x>a)|b)(?<x>c)"),
                "Duplicate capture group name");
}

TEST(RegexParserTest, AllowsDuplicateNamedGroupInDistinctAlternatives) {
    Fixture f;
    CompileResult result = f.compile("(?<x>a)|(?<x>b)");
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.program->namedGroups.size(), 1u);
    const auto& info = result.program->namedGroups.front();
    EXPECT_EQ(info.name, "x");
    ASSERT_EQ(info.indices.size(), 2u);
    EXPECT_EQ(info.indices[0], 1u);
    EXPECT_EQ(info.indices[1], 2u);
}

TEST(RegexParserTest, NamedGroupOrderFollowsFirstOccurrence) {
    Fixture f;
    CompileResult result = f.compile("(?<y>a)(?<x>a)|(?<x>b)(?<y>b)");
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.program->namedGroups.size(), 2u);
    EXPECT_EQ(result.program->namedGroups[0].name, "y");
    EXPECT_EQ(result.program->namedGroups[1].name, "x");
    ASSERT_EQ(result.program->namedGroups[0].indices.size(), 2u);
    EXPECT_EQ(result.program->namedGroups[0].indices[0], 1u);
    EXPECT_EQ(result.program->namedGroups[0].indices[1], 4u);
}

TEST(RegexParserTest, ControlEscapeRequiresAsciiLetterInUnicodeMode) {
    Fixture f;
    expectError(f.compile("\\c", "u"), "Invalid control escape");
    expectError(f.compile("[\\c0]", "u"), "Invalid control escape");
    // Annex B：ClassControlLetter 允许数字/下划线；AtomEscape 非法时退化为
    // 字面量 "\\c"。
    EXPECT_TRUE(f.compile("[\\c0]").ok());
    EXPECT_TRUE(f.compile("\\c0").ok());
}

TEST(RegexParserTest, AcceptsHugeQuantifierBySaturating) {
    Fixture f;
    EXPECT_TRUE(f.compile("b{9007199254740991}").ok());
    EXPECT_TRUE(f.compile("b{9007199254740991,}?").ok());
    EXPECT_TRUE(f.compile("b{9007199254740991,9007199254740991}").ok());
}

TEST(RegexParserTest, ParsesEscapedUnicodeGroupNames) {
    Fixture f;
    CompileResult result = f.compile("(?<\\u03C0>a)(?<\\u{1D4D1}>b)");
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.program->namedGroups.size(), 2u);
    EXPECT_EQ(result.program->namedGroups[0].name, std::string("\xCF\x80"));
    EXPECT_EQ(result.program->namedGroups[1].name,
              std::string("\xF0\x9D\x93\x91"));

    // 代理对转义在组名中始终组合。
    CompileResult surrogate = f.compile("(?<\\uD835\\uDCD1>a)");
    ASSERT_TRUE(surrogate.ok());
    ASSERT_EQ(surrogate.program->namedGroups.size(), 1u);
    EXPECT_EQ(surrogate.program->namedGroups[0].name,
              std::string("\xF0\x9D\x93\x91"));
}

TEST(RegexParserTest, RejectsInvalidEscapedGroupNames) {
    Fixture f;
    // 空格不是 ID_Start；组合记号不是 ID_Start。
    expectError(f.compile("(?<\\u0020>a)"), "Invalid capture group name");
    expectError(f.compile("(?<\\u0301>a)"), "Invalid capture group name");
    expectError(f.compile("(?<\\x41>a)"), "Invalid capture group name");
}

TEST(RegexParserTest, RejectsUnknownNamedBackreference) {
    Fixture f;
    // u 模式没有 Annex B 退化，未知命名引用是语法错误。
    expectError(f.compile("\\k<x>", "u"), "Invalid named capture");
    // 存在命名组时，未知名字同样是语法错误（非 u 模式亦然）。
    expectError(f.compile("(?<a>.)\\k<b>"), "Invalid named capture");
}

TEST(RegexParserTest, RejectsUnknownBackreference) {
    Fixture f;
    // Annex B 下 \1 退化为 LegacyOctalEscapeSequence；u 模式仍报错。
    expectError(f.compile("\\1", "u"), "Invalid backreference");
}

TEST(RegexParserTest, RejectsInvalidGroup) {
    Fixture f;
    expectError(f.compile("(?a)"), "Invalid group");
}

TEST(RegexParserTest, RejectsOutOfRangeUnicodeEscape) {
    Fixture f;
    expectError(f.compile("\\u{110000}", "u"), "Invalid Unicode escape");
}

TEST(RegexSubjectTest, AsciiView) {
    Subject subject = Subject::fromAscii("abc");
    EXPECT_EQ(subject.size(), 3u);
    EXPECT_EQ(subject[1], u'b');
    std::size_t width = 0;
    EXPECT_EQ(subject.codePointAt(1, width), 0x62u);
    EXPECT_EQ(width, 1u);
}

TEST(RegexSubjectTest, Utf16SurrogatePair) {
    const char16_t units[] = {u'a', 0xD83D, 0xDE00, u'b'};
    Subject subject = Subject::fromUtf16(std::u16string_view(units, 4));
    EXPECT_EQ(subject.size(), 4u);
    EXPECT_EQ(subject[1], 0xD83D);
    std::size_t width = 0;
    EXPECT_EQ(subject.codePointAt(1, width), 0x1F600u);
    EXPECT_EQ(width, 2u);
    EXPECT_EQ(subject.codePointAt(3, width), 0x62u);
    EXPECT_EQ(width, 1u);
}

TEST(RegexParserTest, InlineModifierSyntaxErrors) {
    Fixture f;
    expectError(f.compile("(?-:a)"), "Invalid group");
    expectError(f.compile("(?i-i:a)"), "Invalid group");
    expectError(f.compile("(?ii:a)"), "Duplicate modifier");
    expectError(f.compile("(?x:a)"), "Invalid group");
}
