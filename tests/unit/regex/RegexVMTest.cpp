// RegexVMTest.cpp - 正则 Compiler + 回溯 VM 端到端单测（ADR-062 R1）

#include "regex/RegexEngine.h"
#include "regex/RegexFlags.h"
#include "regex/RegexHost.h"
#include "regex/RegexMatch.h"
#include "regex/RegexPikeVM.h"
#include "regex/RegexProgram.h"
#include "regex/RegexSubject.h"
#include "regex/RegexVM.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {

using neo::regex::CompileResult;
using neo::regex::ExecOptions;
using neo::regex::MatchResult;
using neo::regex::RegexEngine;
using neo::regex::RegexHost;
using neo::regex::Subject;
using neo::regex::UnicodeTables;

class TestUnicodeTables final : public UnicodeTables {};

class TestHost final : public RegexHost {
public:
    bool abort = false;

    const UnicodeTables& unicode() const override { return tables_; }
    bool shouldAbort(std::uint64_t) override { return abort; }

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

    MatchResult exec(const CompileResult& compiled, std::string_view subject,
                     ExecOptions options = {}) {
        EXPECT_TRUE(compiled.ok())
            << (compiled.error ? compiled.error->message : std::string());
        Subject view = Subject::fromAscii(subject);
        return engine.exec(*compiled.program, view, options);
    }

    MatchResult execUtf16(const CompileResult& compiled,
                          std::u16string_view subject,
                          ExecOptions options = {}) {
        EXPECT_TRUE(compiled.ok())
            << (compiled.error ? compiled.error->message : std::string());
        Subject view = Subject::fromUtf16(subject);
        return engine.exec(*compiled.program, view, options);
    }
};

void expectMatch(const MatchResult& result, std::size_t start,
                 std::size_t end) {
    ASSERT_TRUE(result.matched());
    EXPECT_EQ(result.start, start);
    EXPECT_EQ(result.end, end);
}

void expectCapture(const MatchResult& result, std::size_t index,
                   std::size_t start, std::size_t end) {
    ASSERT_LT(index, result.captures.size());
    EXPECT_TRUE(result.captures[index].matched);
    EXPECT_EQ(result.captures[index].start, start);
    EXPECT_EQ(result.captures[index].end, end);
}

void expectCompileError(const CompileResult& result, const char* needle) {
    ASSERT_FALSE(result.ok());
    ASSERT_TRUE(result.error.has_value());
    EXPECT_NE(result.error->message.find(needle), std::string::npos)
        << result.error->message;
}

}  // namespace

TEST(RegexVMTest, MatchesLiteral) {
    Fixture f;
    auto compiled = f.compile("abc");
    expectMatch(f.exec(compiled, "xabcx"), 1, 4);
}

TEST(RegexVMTest, AnchoredSearch) {
    Fixture f;
    auto compiled = f.compile("abc");
    ExecOptions anchored;
    anchored.startIndex = 1;
    anchored.anchored = true;
    expectMatch(f.exec(compiled, "xabcx", anchored), 1, 4);

    anchored.startIndex = 0;
    EXPECT_FALSE(f.exec(compiled, "xabcx", anchored).matched());
}

TEST(RegexVMTest, DotHonorsDotAll) {
    Fixture f;
    auto compiled = f.compile("a.c");
    EXPECT_FALSE(f.exec(compiled, "a\nc").matched());

    auto dotAll = f.compile("a.c", "s");
    expectMatch(f.exec(dotAll, "a\nc"), 0, 3);
}

TEST(RegexVMTest, CharacterClassAndEscapes) {
    Fixture f;
    auto letters = f.compile("[a-c]+");
    expectMatch(f.exec(letters, "xxabc"), 2, 5);

    auto notLetters = f.compile("[^a-c]+");
    expectMatch(f.exec(notLetters, "abcxyz"), 3, 6);

    auto digits = f.compile("\\d+");
    expectMatch(f.exec(digits, "ab123"), 2, 5);

    auto word = f.compile("\\w+");
    expectMatch(f.exec(word, "!a_1 "), 1, 4);

    auto space = f.compile("\\s+");
    expectMatch(f.exec(space, "a \t b"), 1, 4);
}

TEST(RegexVMTest, Quantifiers) {
    Fixture f;
    expectMatch(f.exec(f.compile("a*"), "aaa"), 0, 3);
    expectMatch(f.exec(f.compile("a+?"), "aaa"), 0, 1);
    expectMatch(f.exec(f.compile("a{2,3}"), "aaaa"), 0, 3);
    expectMatch(f.exec(f.compile("a{2,}"), "aaaa"), 0, 4);
    expectMatch(f.exec(f.compile("a{0}"), "aaa"), 0, 0);
}

TEST(RegexVMTest, AlternationIsLeftmostFirst) {
    Fixture f;
    auto compiled = f.compile("a|ab");
    expectMatch(f.exec(compiled, "ab"), 0, 1);

    auto backtracking = f.compile("(a|ab)c");
    MatchResult result = f.exec(backtracking, "abc");
    expectMatch(result, 0, 3);
    expectCapture(result, 1, 0, 2);
}

TEST(RegexVMTest, Captures) {
    Fixture f;
    auto compiled = f.compile("(a)(b)");
    MatchResult result = f.exec(compiled, "ab");
    expectMatch(result, 0, 2);
    expectCapture(result, 0, 0, 2);
    expectCapture(result, 1, 0, 1);
    expectCapture(result, 2, 1, 2);
}

TEST(RegexVMTest, QuantifierKeepsLastCapture) {
    Fixture f;
    auto compiled = f.compile("(a)+");
    MatchResult result = f.exec(compiled, "aaa");
    expectMatch(result, 0, 3);
    expectCapture(result, 1, 2, 3);
}

TEST(RegexVMTest, UnmatchedOptionalCapture) {
    Fixture f;
    auto compiled = f.compile("(a)?b");
    MatchResult result = f.exec(compiled, "b");
    expectMatch(result, 0, 1);
    ASSERT_GT(result.captures.size(), 1u);
    EXPECT_FALSE(result.captures[1].matched);
}

TEST(RegexVMTest, AnchorsAndMultiline) {
    Fixture f;
    auto anchored = f.compile("^abc$");
    EXPECT_TRUE(f.exec(anchored, "abc").matched());
    EXPECT_FALSE(f.exec(anchored, "xabc").matched());

    auto multiline = f.compile("^b", "m");
    expectMatch(f.exec(multiline, "a\nb"), 2, 3);
}

TEST(RegexVMTest, WordBoundaries) {
    Fixture f;
    auto boundary = f.compile("\\bcat\\b");
    expectMatch(f.exec(boundary, "a cat!"), 2, 5);

    auto notBoundary = f.compile("\\Bcat");
    expectMatch(f.exec(notBoundary, "scat"), 1, 4);
}

TEST(RegexVMTest, IgnoreCase) {
    Fixture f;
    auto literal = f.compile("abc", "i");
    expectMatch(f.exec(literal, "ABC"), 0, 3);

    auto range = f.compile("[a-z]+", "i");
    expectMatch(f.exec(range, "ABC"), 0, 3);
}

TEST(RegexVMTest, EmptyQuantifierDoesNotLoopForever) {
    Fixture f;
    auto compiled = f.compile("(a*)*");
    MatchResult result = f.exec(compiled, "b");
    ASSERT_TRUE(result.matched());
    EXPECT_EQ(result.start, 0u);
    EXPECT_EQ(result.end, 0u);

    auto optional = f.compile("(a?)*");
    EXPECT_TRUE(f.exec(optional, "").matched());
}

TEST(RegexVMTest, StepBudgetAborts) {
    Fixture f;
    f.host.abort = true;
    auto compiled = f.compile("a+");
    std::string subject(2000, 'a');
    MatchResult result = f.exec(compiled, subject);
    EXPECT_EQ(result.status, neo::regex::MatchStatus::Aborted);
}

TEST(RegexVMTest, Backreferences) {
    Fixture f;
    auto literal = f.compile("(a)\\1");
    MatchResult result = f.exec(literal, "aa");
    expectMatch(result, 0, 2);
    expectCapture(result, 1, 0, 1);

    auto alternative = f.compile("(a|b)\\1");
    expectMatch(f.exec(alternative, "bb"), 0, 2);

    auto named = f.compile("(?<x>a)\\k<x>");
    expectMatch(f.exec(named, "aa"), 0, 2);

    auto quantified = f.compile("(a)\\1+");
    expectMatch(f.exec(quantified, "aaa"), 0, 3);

    auto ignoreCase = f.compile("(a)\\1", "i");
    expectMatch(f.exec(ignoreCase, "aA"), 0, 2);
}

TEST(RegexVMTest, BackreferenceToUnmatchedGroupMatchesEmpty) {
    Fixture f;
    auto compiled = f.compile("(a)?\\1b");
    expectMatch(f.exec(compiled, "b"), 0, 1);
}

TEST(RegexVMTest, DuplicateNamedGroupsMatchFirstParticipatingGroup) {
    Fixture f;
    auto compiled = f.compile("(?<x>a)|(?<x>b)");

    MatchResult first = f.exec(compiled, "bab");
    expectMatch(first, 0, 1);
    ASSERT_EQ(first.captures.size(), 3u);
    EXPECT_FALSE(first.captures[1].matched);
    expectCapture(first, 2, 0, 1);

    auto reversed = f.compile("(?<x>b)|(?<x>a)");
    MatchResult result = f.exec(reversed, "bab");
    expectMatch(result, 0, 1);
    expectCapture(result, 1, 0, 1);
    EXPECT_FALSE(result.captures[2].matched);
}

TEST(RegexVMTest, DuplicateNamedBackreferenceUsesParticipatingGroup) {
    Fixture f;
    auto compiled = f.compile("(?:(?<x>a)|(?<x>b))\\k<x>");
    expectMatch(f.exec(compiled, "aa"), 0, 2);
    expectMatch(f.exec(compiled, "bb"), 0, 2);
    EXPECT_FALSE(f.exec(compiled, "ab").matched());
}

TEST(RegexVMTest, QuantifierResetsDuplicateNamedCaptures) {
    Fixture f;
    auto compiled = f.compile("(?:(?:(?<x>a)|(?<x>b))\\k<x>){2}");
    MatchResult result = f.exec(compiled, "aabb");
    expectMatch(result, 0, 4);
    ASSERT_EQ(result.captures.size(), 3u);
    // 第二轮重置了第一轮的捕获，只剩最后参与的组 2。
    EXPECT_FALSE(result.captures[1].matched);
    expectCapture(result, 2, 2, 3);
}

TEST(RegexVMTest, Lookahead) {
    Fixture f;
    expectMatch(f.exec(f.compile("a(?=b)"), "ab"), 0, 1);
    EXPECT_FALSE(f.exec(f.compile("a(?=b)"), "ac").matched());
    expectMatch(f.exec(f.compile("a(?!b)"), "ac"), 0, 1);
    EXPECT_FALSE(f.exec(f.compile("a(?!b)"), "ab").matched());
    expectMatch(f.exec(f.compile("(?=ab)a"), "ab"), 0, 1);
}

TEST(RegexVMTest, LookaheadCaptureSemantics) {
    Fixture f;
    auto positive = f.compile("(?=(a))a");
    MatchResult kept = f.exec(positive, "a");
    expectMatch(kept, 0, 1);
    expectCapture(kept, 1, 0, 1);

    auto negative = f.compile("(?!(a))b");
    MatchResult discarded = f.exec(negative, "b");
    expectMatch(discarded, 0, 1);
    ASSERT_GT(discarded.captures.size(), 1u);
    EXPECT_FALSE(discarded.captures[1].matched);
}

TEST(RegexVMTest, Lookbehind) {
    Fixture f;
    expectMatch(f.exec(f.compile("(?<=a)b"), "ab"), 1, 2);
    EXPECT_FALSE(f.exec(f.compile("(?<=a)b"), "cb").matched());
    expectMatch(f.exec(f.compile("(?<!a)b"), "cb"), 1, 2);
    EXPECT_FALSE(f.exec(f.compile("(?<!a)b"), "ab").matched());
    expectMatch(f.exec(f.compile("(?<!a)b"), "b"), 0, 1);
}

TEST(RegexVMTest, VariableLengthLookbehind) {
    Fixture f;
    auto plain = f.compile("(?<=a+)b");
    expectMatch(f.exec(plain, "aaab"), 3, 4);

    auto captured = f.compile("(?<=(a+))b");
    MatchResult result = f.exec(captured, "aaab");
    expectMatch(result, 3, 4);
    expectCapture(result, 1, 0, 3);
}

// 后瞻按方向 -1 求值：交替项从左到右尝试，先匹配的 `..` 胜出，
// 而不是按候选起点取最长匹配。
TEST(RegexVMTest, LookbehindAlternationOrder) {
    Fixture f;
    auto compiled = f.compile(".*(?<=(..|...|....))(.*)");
    MatchResult result = f.exec(compiled, "xabcd");
    expectMatch(result, 0, 5);
    expectCapture(result, 1, 3, 5);
    expectCapture(result, 2, 5, 5);
}

// 反向匹配下量词内捕获组的“最后一次迭代”是最左字符。
TEST(RegexVMTest, LookbehindReverseCapture) {
    Fixture f;
    auto compiled = f.compile("(?<=(\\w){3})def");
    MatchResult result = f.exec(compiled, "abcdef");
    expectMatch(result, 3, 6);
    expectCapture(result, 1, 0, 1);
}

// 反向序列先匹配右侧的 (\w+)，再让 \1 在其左侧匹配，回溯得到 "ab"。
TEST(RegexVMTest, LookbehindReverseBackreference) {
    Fixture f;
    auto compiled = f.compile("(?<=\\1(\\w+))c");
    MatchResult result = f.exec(compiled, "ababc");
    expectMatch(result, 4, 5);
    expectCapture(result, 1, 2, 4);
}

TEST(RegexVMTest, NestedLookaround) {
    Fixture f;
    auto compiled = f.compile("(?=a(?=b))ab");
    expectMatch(f.exec(compiled, "ab"), 0, 2);
}

TEST(RegexVMTest, NamedCaptureIndices) {
    Fixture f;
    auto compiled = f.compile("(?<year>\\d{4})-(?<month>\\d{2})", "d");
    MatchResult result = f.exec(compiled, "2026-11");
    expectMatch(result, 0, 7);
    expectCapture(result, 1, 0, 4);
    expectCapture(result, 2, 5, 7);
}

TEST(RegexVMTest, UnicodeModeMatchesCodePoints) {
    Fixture f;
    const std::u16string emoji = u"\U0001F600";

    auto dot = f.compile(".", "u");
    expectMatch(f.execUtf16(dot, emoji), 0, 2);

    auto literal = f.compile("\\u{1F600}", "u");
    expectMatch(f.execUtf16(literal, emoji), 0, 2);

    auto classLiteral = f.compile("[\\u{1F600}]", "u");
    expectMatch(f.execUtf16(classLiteral, emoji), 0, 2);

    auto range = f.compile("[\\u{1F600}-\\u{1F64F}]", "u");
    expectMatch(f.execUtf16(range, emoji), 0, 2);

    auto emojiProperty = f.compile("\\p{Emoji}", "u");
    expectMatch(f.execUtf16(emojiProperty, emoji), 0, 2);
}

TEST(RegexVMTest, NonUnicodeModeUsesCodeUnits) {
    Fixture f;
    const std::u16string emoji = u"\U0001F600";

    auto dot = f.compile(".");
    expectMatch(f.execUtf16(dot, emoji), 0, 1);

    auto high = f.compile("\\uD83D");
    expectMatch(f.execUtf16(high, emoji), 0, 1);

    auto highUnicode = f.compile("\\uD83D", "u");
    EXPECT_FALSE(f.execUtf16(highUnicode, emoji).matched());
}

TEST(RegexVMTest, UnicodeGeneralCategoryProperties) {
    Fixture f;
    expectMatch(f.exec(f.compile("\\p{Letter}+", "u"), "abc"), 0, 3);
    expectMatch(f.exec(f.compile("\\p{Lu}+", "u"), "ABC"), 0, 3);
    EXPECT_FALSE(f.exec(f.compile("\\p{Lu}+", "u"), "abc").matched());
    expectMatch(f.exec(f.compile("\\p{ASCII}+", "u"), "abc"), 0, 3);
    expectMatch(f.exec(f.compile("\\P{Letter}+", "u"), "123"), 0, 3);
    expectMatch(f.exec(f.compile("\\p{General_Category=Lu}+", "u"), "ABC"),
                0, 3);
}

TEST(RegexVMTest, UnicodeScriptProperties) {
    Fixture f;
    const std::u16string greek = u"\u03B1\u03B2\u03B3";
    expectMatch(f.execUtf16(f.compile("\\p{Script=Greek}+", "u"), greek), 0,
                3);
    expectMatch(f.execUtf16(f.compile("\\p{sc=Grek}+", "u"), greek), 0, 3);
    expectMatch(f.execUtf16(f.compile("\\p{scx=Greek}+", "u"), greek), 0, 3);
}

TEST(RegexVMTest, UnicodePropertyInsideClass) {
    Fixture f;
    auto compiled = f.compile("[\\p{Lu}\\p{Nd}]+", "u");
    expectMatch(f.exec(compiled, "A1"), 0, 2);
    EXPECT_FALSE(f.exec(compiled, "a").matched());
}

TEST(RegexVMTest, UnicodeIgnoreCaseUsesSimpleFolding) {
    Fixture f;
    const std::u16string kelvin = u"\u212A";

    auto k = f.compile("k", "iu");
    expectMatch(f.execUtf16(k, kelvin), 0, 1);

    auto kelvinPattern = f.compile("\\u{212A}", "iu");
    expectMatch(f.exec(kelvinPattern, "k"), 0, 1);

    auto range = f.compile("[a-z]+", "iu");
    expectMatch(f.execUtf16(range, kelvin), 0, 1);

    auto greek = f.compile("\\u{3B1}", "iu");
    expectMatch(f.execUtf16(greek, u"\u0391"), 0, 1);

    auto sharpS = f.compile("\\u{1E9E}", "iu");
    expectMatch(f.execUtf16(sharpS, u"\u00DF"), 0, 1);
}

TEST(RegexVMTest, UnicodeIgnoreCaseWordBoundary) {
    Fixture f;
    auto compiled = f.compile("\\b\\u{212A}\\b", "iu");
    expectMatch(f.execUtf16(compiled, u"\u212A"), 0, 1);
}

TEST(RegexVMTest, NonUnicodeIgnoreCaseStaysAscii) {
    Fixture f;
    auto compiled = f.compile("k", "i");
    EXPECT_FALSE(f.execUtf16(compiled, u"\u212A").matched());
}

TEST(RegexVMTest, CompilerRejectsUnknownProperty) {
    Fixture f;
    expectCompileError(f.compile("\\p{NotAProperty}", "u"),
                       "Invalid property name");
    expectCompileError(f.compile("\\p{Script=NotAScript}", "u"),
                       "Invalid property name");
}

// —— R5：v 模式（Unicode sets） ——

TEST(RegexVMTest, VModeIntersection) {
    Fixture f;
    auto letters = f.compile("[\\p{ASCII}&&\\p{Letter}]+", "v");
    expectMatch(f.exec(letters, "abc"), 0, 3);
    expectMatch(f.exec(letters, "a1"), 0, 1);
}

TEST(RegexVMTest, VModeSubtraction) {
    Fixture f;
    auto consonants = f.compile("[[a-z]--[aeiou]]+", "v");
    expectMatch(f.exec(consonants, "bcdf"), 0, 4);
    EXPECT_FALSE(f.exec(consonants, "ae").matched());
}

TEST(RegexVMTest, VModeNestedNegatedClass) {
    Fixture f;
    auto notA = f.compile("[[a-z]&&[^a]]+", "v");
    expectMatch(f.exec(notA, "bcd"), 0, 3);
    EXPECT_FALSE(f.exec(notA, "a").matched());
}

TEST(RegexVMTest, VModeQStrings) {
    Fixture f;
    auto compiled = f.compile("[\\q{a|b}]+", "v");
    expectMatch(f.exec(compiled, "abba"), 0, 4);
    EXPECT_FALSE(f.exec(compiled, "c").matched());
}

TEST(RegexVMTest, VModeReservedDashRequiresEscape) {
    Fixture f;
    expectCompileError(f.compile("[a-]", "v"), "Invalid character class");
    auto escaped = f.compile("[a\\-]", "v");
    expectMatch(f.exec(escaped, "-"), 0, 1);
}

TEST(RegexVMTest, VModeMultiCodePointQString) {
    Fixture f;
    auto compiled = f.compile("[\\q{ab}]", "v");
    expectMatch(f.exec(compiled, "ab"), 0, 2);
    EXPECT_FALSE(f.exec(compiled, "a").matched());
}

// —— R5：Annex B 兼容 ——

TEST(RegexVMTest, AnnexBIdentityEscapeEightNine) {
    Fixture f;
    expectMatch(f.exec(f.compile("\\8"), "8"), 0, 1);
    expectMatch(f.exec(f.compile("\\9"), "9"), 0, 1);
    expectCompileError(f.compile("\\8", "u"), "Invalid backreference");
}

TEST(RegexVMTest, AnnexBLegacyOctalBackreference) {
    Fixture f;
    expectMatch(f.exec(f.compile("\\1"), std::string_view("\x01", 1)), 0, 1);
    expectMatch(f.exec(f.compile("\\12"), std::string_view("\x0A", 1)), 0, 1);
    // 首位 4-7 只取两位八进制：\118 -> \011 + '8'。
    expectMatch(f.exec(f.compile("\\118"), std::string_view("\x09" "8", 2)),
                0, 2);
}

TEST(RegexVMTest, AnnexBValidBackreferenceStillWins) {
    Fixture f;
    auto compiled = f.compile("(a)\\1");
    expectMatch(f.exec(compiled, "aa"), 0, 2);
}

TEST(RegexVMTest, AnnexBClassControlEscapeFallsBack) {
    Fixture f;
    auto compiled = f.compile("[\\c]");
    expectMatch(f.exec(compiled, "c"), 0, 1);
    expectMatch(f.exec(compiled, "\\"), 0, 1);
}

TEST(RegexVMTest, AnnexBClassEscapeAsRangeEndpoint) {
    Fixture f;
    auto compiled = f.compile("[\\d-a]+");
    expectMatch(f.exec(compiled, "5-a"), 0, 3);
    EXPECT_FALSE(f.exec(compiled, "b").matched());
}

// —— R6：Program 缓存、步数预算与随机压力 ——

TEST(RegexVMTest, CacheReturnsSameProgram) {
    Fixture f;
    auto first = f.compile("a+b");
    auto second = f.compile("a+b");
    ASSERT_TRUE(first.ok());
    ASSERT_TRUE(second.ok());
    EXPECT_EQ(first.program.get(), second.program.get());
    EXPECT_EQ(f.engine.cacheSize(), 1u);

    auto caseInsensitive = f.compile("a+b", "i");
    EXPECT_NE(first.program.get(), caseInsensitive.program.get());
    EXPECT_EQ(f.engine.cacheSize(), 2u);
}

TEST(RegexVMTest, CacheEvictsLeastRecentlyUsed) {
    Fixture f;
    auto first = f.compile("a0");
    ASSERT_TRUE(first.ok());

    for (std::size_t i = 1; i <= RegexEngine::kCacheCapacity; ++i) {
        auto compiled = f.compile("a" + std::to_string(i));
        ASSERT_TRUE(compiled.ok());
    }
    EXPECT_EQ(f.engine.cacheSize(), RegexEngine::kCacheCapacity);

    auto reloaded = f.compile("a0");
    ASSERT_TRUE(reloaded.ok());
    EXPECT_NE(first.program.get(), reloaded.program.get());
}

TEST(RegexVMTest, PikeVMHandlesCatastrophicBacktracking) {
    Fixture f;
    auto compiled = f.compile("(a+)+$");
    ASSERT_TRUE(compiled.ok());

    std::string subject(30, 'a');
    subject.push_back('X');
    ExecOptions options;
    options.stepLimit = 5000;
    MatchResult result = f.exec(compiled, subject, options);
    // regular 子集走 Pike VM：不产生指数级回溯，预算内直接判定不匹配。
    EXPECT_EQ(result.status, neo::regex::MatchStatus::NoMatch);
}

TEST(RegexVMTest, BacktrackingVMAbortsCatastrophicBacktracking) {
    Fixture f;
    auto compiled = f.compile("(a+)+$");
    ASSERT_TRUE(compiled.ok());

    std::string subject(30, 'a');
    subject.push_back('X');
    Subject view = Subject::fromAscii(subject);
    ExecOptions options;
    options.stepLimit = 5000;
    neo::regex::RegexVM vm(*compiled.program, view, f.host);
    MatchResult result = vm.exec(options);
    EXPECT_EQ(result.status, neo::regex::MatchStatus::Aborted);
}

TEST(RegexVMTest, PikeVMMatchesBacktrackingSemantics) {
    Fixture f;
    const std::vector<std::string> patterns = {
        "a|ab",       "ab|a",        "(a|b)*c",   "a*?b",
        "(a+)+",      "(a)?b",       "a{2,3}",    "a{0,2}?",
        "\\bcat\\b",  "^a.*z$",      "[a-c]+",    "(ab|a)(b?)",
        "(a*)*",      "(a?)*",       "a(b|c)*d",  "(a|ab)c",
    };
    const std::vector<std::string> subjects = {
        "", "a", "ab", "aaab", "xabcabcz", "cat", "aXb", "aaaa",
    };

    for (const std::string& pattern : patterns) {
        auto compiled = f.compile(pattern);
        ASSERT_TRUE(compiled.ok()) << pattern;
        for (const std::string& subject : subjects) {
            Subject view = Subject::fromAscii(subject);
            MatchResult pike = f.engine.exec(*compiled.program, view);
            neo::regex::RegexVM backtracking(*compiled.program, view, f.host);
            MatchResult slow = backtracking.exec(ExecOptions{});

            EXPECT_EQ(pike.status, slow.status) << pattern << " / " << subject;
            if (pike.status != neo::regex::MatchStatus::Matched) continue;
            EXPECT_EQ(pike.start, slow.start) << pattern << " / " << subject;
            EXPECT_EQ(pike.end, slow.end) << pattern << " / " << subject;
            ASSERT_EQ(pike.captures.size(), slow.captures.size());
            for (std::size_t i = 0; i < pike.captures.size(); ++i) {
                EXPECT_EQ(pike.captures[i].matched,
                          slow.captures[i].matched)
                    << pattern << " / " << subject << " #" << i;
                if (!pike.captures[i].matched) continue;
                EXPECT_EQ(pike.captures[i].start, slow.captures[i].start)
                    << pattern << " / " << subject << " #" << i;
                EXPECT_EQ(pike.captures[i].end, slow.captures[i].end)
                    << pattern << " / " << subject << " #" << i;
            }
        }
    }
}

TEST(RegexVMTest, PikeVMUnicodeMatchesBacktracking) {
    Fixture f;
    auto compiled = f.compile("(.+?)(b)", "u");
    ASSERT_TRUE(compiled.ok());
    std::u16string subject = u"a";
    subject.push_back(static_cast<char16_t>(0xD83D));
    subject.push_back(static_cast<char16_t>(0xDE00));
    subject.push_back(u'b');
    Subject view = Subject::fromUtf16(subject);

    MatchResult pike = f.engine.exec(*compiled.program, view);
    neo::regex::RegexVM backtracking(*compiled.program, view, f.host);
    MatchResult slow = backtracking.exec(ExecOptions{});

    ASSERT_EQ(pike.status, slow.status);
    EXPECT_EQ(pike.start, slow.start);
    EXPECT_EQ(pike.end, slow.end);
    ASSERT_EQ(pike.captures.size(), slow.captures.size());
    for (std::size_t i = 0; i < pike.captures.size(); ++i) {
        EXPECT_EQ(pike.captures[i].matched, slow.captures[i].matched);
        if (!pike.captures[i].matched) continue;
        EXPECT_EQ(pike.captures[i].start, slow.captures[i].start);
        EXPECT_EQ(pike.captures[i].end, slow.captures[i].end);
    }
}

TEST(RegexVMTest, RandomRegularPatternsMatchBacktracking) {
    Fixture f;
    std::mt19937 rng(0x5EEDu);
    const std::string patternAlphabet =
        "ab()[]{}|*+?\\^$.-0123dDsSwW";
    const std::string subjectAlphabet = "ab01- \n";

    for (int iteration = 0; iteration < 500; ++iteration) {
        std::string pattern;
        const std::size_t patternLength = 1 + rng() % 10;
        for (std::size_t i = 0; i < patternLength; ++i) {
            pattern.push_back(patternAlphabet[rng() % patternAlphabet.size()]);
        }
        auto compiled = f.compile(pattern);
        if (!compiled.ok()) continue;
        if (!neo::regex::supportsPikeVM(*compiled.program)) continue;

        std::string subject;
        const std::size_t subjectLength = rng() % 9;
        for (std::size_t i = 0; i < subjectLength; ++i) {
            subject.push_back(subjectAlphabet[rng() % subjectAlphabet.size()]);
        }

        Subject view = Subject::fromAscii(subject);
        ExecOptions options;
        options.stepLimit = 1000000;
        MatchResult pike = f.engine.exec(*compiled.program, view, options);
        neo::regex::RegexVM backtracking(*compiled.program, view, f.host);
        MatchResult slow = backtracking.exec(options);
        if (pike.status == neo::regex::MatchStatus::Aborted ||
            slow.status == neo::regex::MatchStatus::Aborted) {
            continue;
        }

        EXPECT_EQ(pike.status, slow.status) << pattern << " / " << subject;
        if (pike.status != neo::regex::MatchStatus::Matched) continue;
        EXPECT_EQ(pike.start, slow.start) << pattern << " / " << subject;
        EXPECT_EQ(pike.end, slow.end) << pattern << " / " << subject;
        ASSERT_EQ(pike.captures.size(), slow.captures.size());
        for (std::size_t i = 0; i < pike.captures.size(); ++i) {
            EXPECT_EQ(pike.captures[i].matched, slow.captures[i].matched)
                << pattern << " / " << subject << " #" << i;
            if (!pike.captures[i].matched) continue;
            EXPECT_EQ(pike.captures[i].start, slow.captures[i].start)
                << pattern << " / " << subject << " #" << i;
            EXPECT_EQ(pike.captures[i].end, slow.captures[i].end)
                << pattern << " / " << subject << " #" << i;
        }
    }
}

TEST(RegexVMTest, StepLimitAllowsNormalMatch) {
    Fixture f;
    auto compiled = f.compile("a+");
    ExecOptions options;
    options.stepLimit = 100;
    expectMatch(f.exec(compiled, "aaa", options), 0, 3);
}

TEST(RegexVMTest, RandomPatternsDoNotCrash) {
    Fixture f;
    std::mt19937 rng(0xC0FFEEu);
    const std::string patternAlphabet =
        "ab()[]{}|*+?\\^$.-0123456789dDsSwWpPq&";
    const std::string subjectAlphabet = "ab01- \n";

    for (int iteration = 0; iteration < 300; ++iteration) {
        std::string pattern;
        const std::size_t patternLength = 1 + rng() % 12;
        for (std::size_t i = 0; i < patternLength; ++i) {
            pattern.push_back(patternAlphabet[rng() % patternAlphabet.size()]);
        }
        std::string subject;
        const std::size_t subjectLength = rng() % 16;
        for (std::size_t i = 0; i < subjectLength; ++i) {
            subject.push_back(subjectAlphabet[rng() % subjectAlphabet.size()]);
        }

        auto compiled = f.engine.compile(pattern, neo::regex::Flags{});
        if (!compiled.ok()) continue;

        ExecOptions options;
        options.stepLimit = 20000;
        MatchResult result = f.exec(compiled, subject, options);
        EXPECT_TRUE(result.status == neo::regex::MatchStatus::Matched ||
                    result.status == neo::regex::MatchStatus::NoMatch ||
                    result.status == neo::regex::MatchStatus::Aborted ||
                    result.status == neo::regex::MatchStatus::Oom)
            << "pattern=" << pattern;
    }
}

TEST(RegexVMTest, CharacterEscapesOutsideClass) {
    Fixture f;
    auto newline = f.compile("a\\nb");
    expectMatch(f.exec(newline, "a\nb"), 0, 3);
    auto tab = f.compile("[\\t]");
    expectMatch(f.exec(tab, "x\ty"), 1, 2);
}

TEST(RegexVMTest, InlineModifiersAddAndRemove) {
    Fixture f;
    auto add = f.compile("(?i:ab)");
    expectMatch(f.exec(add, "AB"), 0, 2);

    auto remove = f.compile("(?i:a(?-i:b)c)");
    expectMatch(f.exec(remove, "AbC"), 0, 3);
    EXPECT_FALSE(f.exec(remove, "ABC").matched());

    auto multiline = f.compile("(?m:es$)");
    expectMatch(f.exec(multiline, "es\ns"), 0, 2);

    auto dotAll = f.compile("(?s:a.c)");
    expectMatch(f.exec(dotAll, "a\nc"), 0, 3);
}

TEST(RegexVMTest, InlineModifiersAffectNegatedSets) {
    Fixture f;
    // \P{Lu} 是集合级补集：i 下 'A' 的折叠变体 'a' 不在 Lu 中。
    auto property = f.compile("(?i:\\P{Lu})", "u");
    expectMatch(f.exec(property, "A"), 0, 1);
    expectMatch(f.exec(property, "a"), 0, 1);

    // \W 先按 GetWordCharacters 扩展词集，ſ 折叠为 'S' 故不是非词字符。
    auto notWord = f.compile("(?i:\\W)", "u");
    EXPECT_FALSE(f.execUtf16(notWord, u"\u017F").matched());
    expectMatch(f.execUtf16(notWord, u"!"), 0, 1);
}

TEST(RegexVMTest, VModeStringSetUnion) {
    Fixture f;
    auto two = f.compile("^[\\q{ab|cd}]+$", "v");
    expectMatch(f.exec(two, "ab"), 0, 2);
    expectMatch(f.exec(two, "cdab"), 0, 4);
    EXPECT_FALSE(f.exec(two, "a").matched());
    EXPECT_FALSE(f.exec(two, "abc").matched());
}

TEST(RegexVMTest, VModeStringSetUnionWithCharacters) {
    Fixture f;
    auto mixed = f.compile("^[\\q{ab}c]+$", "v");
    expectMatch(f.exec(mixed, "abc"), 0, 3);
    expectMatch(f.exec(mixed, "cab"), 0, 3);
    EXPECT_FALSE(f.exec(mixed, "a").matched());
}

TEST(RegexVMTest, VModeStringSetIntersectionAndSubtraction) {
    Fixture f;
    auto intersection = f.compile("^[\\q{ab|cd}&&\\q{cd|ef}]+$", "v");
    expectMatch(f.exec(intersection, "cd"), 0, 2);
    EXPECT_FALSE(f.exec(intersection, "ab").matched());

    auto difference = f.compile("^[\\q{ab|cd}--\\q{cd}]+$", "v");
    expectMatch(f.exec(difference, "ab"), 0, 2);
    EXPECT_FALSE(f.exec(difference, "cd").matched());
}

TEST(RegexVMTest, VModeStringSetUnicodeEscapeInQ) {
    Fixture f;
    auto escaped = f.compile("^[\\q{a\\u0062}]+$", "v");
    expectMatch(f.exec(escaped, "ab"), 0, 2);
    EXPECT_FALSE(f.exec(escaped, "a").matched());
}

TEST(RegexVMTest, VModePropertyOfStringsKeycapSequence) {
    Fixture f;
    auto keycap = f.compile("^\\p{Emoji_Keycap_Sequence}+$", "v");
    expectMatch(f.execUtf16(keycap, u"1\uFE0F\u20E3"), 0, 3);
    expectMatch(f.execUtf16(keycap, u"#\uFE0F\u20E3*\uFE0F\u20E3"), 0, 6);
    EXPECT_FALSE(f.execUtf16(keycap, u"1").matched());
    EXPECT_FALSE(f.execUtf16(keycap, u"1\uFE0F").matched());
}

TEST(RegexVMTest, VModePropertyOfStringsInClass) {
    Fixture f;
    auto mixed = f.compile("^[\\p{Emoji_Keycap_Sequence}_]+$", "v");
    expectMatch(f.execUtf16(mixed, u"1\uFE0F\u20E3_"), 0, 4);
    EXPECT_FALSE(f.execUtf16(mixed, u"7").matched());
}

TEST(RegexVMTest, VModePropertyOfStringsBasicEmoji) {
    Fixture f;
    auto basic = f.compile("^\\p{Basic_Emoji}$", "v");
    // 单码点项按字符匹配，多码点项按序列匹配。
    expectMatch(f.execUtf16(basic, u"\u231A"), 0, 1);
    expectMatch(f.execUtf16(basic, u"\u00A9\uFE0F"), 0, 2);
    EXPECT_FALSE(f.execUtf16(basic, u"\u00A9").matched());
}

TEST(RegexVMTest, VModePropertyOfStringsRejectsPAndUMode) {
    Fixture f;
    // properties of strings 不允许 \P 取反。
    auto negated = f.compile("\\P{Emoji_Keycap_Sequence}", "v");
    EXPECT_FALSE(negated.ok());
    // u 模式下不是合法属性名。
    auto unicode = f.compile("\\p{Emoji_Keycap_Sequence}", "u");
    EXPECT_FALSE(unicode.ok());
    // 含字符串的字符类不允许取反。
    auto negatedClass = f.compile("[^\\p{Basic_Emoji}]", "v");
    EXPECT_FALSE(negatedClass.ok());
    auto negatedString = f.compile("[^\\q{ab}]", "v");
    EXPECT_FALSE(negatedString.ok());
}

TEST(RegexVMTest, BinaryPropertyAliases) {
    Fixture f;
    // AHex 是 ASCII_Hex_Digit 的短名。
    auto hex = f.compile("^\\p{AHex}+$", "u");
    expectMatch(f.exec(hex, "0aF"), 0, 3);
    EXPECT_FALSE(f.exec(hex, "g").matched());
    // Alpha 是 Alphabetic 的短名。
    auto alpha = f.compile("^\\p{Alpha}$", "u");
    expectMatch(f.execUtf16(alpha, u"\u00E9"), 0, 1);
    EXPECT_FALSE(f.exec(alpha, "1").matched());
    // Bidi_M / CWKCF 分别来自 UnicodeData 字段与 DerivedNormalizationProps。
    auto mirrored = f.compile("^\\p{Bidi_M}$", "u");
    expectMatch(f.exec(mirrored, "("), 0, 1);
    EXPECT_FALSE(f.exec(mirrored, "A").matched());
    auto nfkcCf = f.compile("^\\p{CWKCF}$", "u");
    expectMatch(f.exec(nfkcCf, "A"), 0, 1);
    EXPECT_FALSE(f.exec(nfkcCf, "a").matched());
    // LC / Cased_Letter 是 Lu|Ll|Lt 的并集。
    auto cased = f.compile("^\\p{LC}$", "u");
    expectMatch(f.exec(cased, "A"), 0, 1);
    expectMatch(f.execUtf16(cased, u"\u01C5"), 0, 1);  // Lt
    EXPECT_FALSE(f.exec(cased, "1").matched());
    auto casedLong = f.compile("^\\p{Cased_Letter}$", "u");
    expectMatch(f.exec(casedLong, "a"), 0, 1);
    // 非白名单属性即使有别名也不接受。
    auto other = f.compile("\\p{OAlpha}", "u");
    EXPECT_FALSE(other.ok());
}
