// RegexCompiler.h - RegexAST -> Program 指令流（ADR-062）
//
// 一个 AST 节点一个 compile 函数；量词编译为 Split/计数循环，捕获组用
// Save 槽位。Unicode 属性在编译期展开为字符类范围表；未知属性记录
// CompileError，不生成语义错误的指令流。
//
// 关联 ADR: 062（正则引擎）

#ifndef NEO_REGEX_COMPILER_H
#define NEO_REGEX_COMPILER_H

#include "regex/RegexAst.h"
#include "regex/RegexFlags.h"
#include "regex/RegexProgram.h"
#include "regex/RegexUnicode.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace neo::regex {

class RegexCompiler {
public:
    CompileResult compile(const ParseResult& parsed, std::string_view source,
                          Flags flags, Dialect dialect);

private:
    std::uint32_t emit(OpCode op, std::uint32_t a = 0, std::uint32_t b = 0,
                       std::uint32_t c = 0);
    std::uint32_t here() const {
        return static_cast<std::uint32_t>(program_.instructions.size());
    }
    void patchA(std::uint32_t index, std::uint32_t value);
    void patchB(std::uint32_t index, std::uint32_t value);
    void patchC(std::uint32_t index, std::uint32_t value);

    void compileNode(const Node& node);
    void compileDisjunction(const Disjunction& node);
    void compileAlternative(const Alternative& node);
    void compileCharacter(const Character& node);
    void compileCharacterClass(const CharacterClass& node);
    void compileGroup(const Group& node);
    void compileLookaround(const Group& node, bool behind, bool negate);
    void compileBackreference(const Backreference& node);
    void compilePropertyEscape(const PropertyEscape& node);
    void compileQuantifier(const Quantifier& node);
    void compileAssertion(const Assertion& node);
    // 收集子树内捕获组编号的闭区间；无捕获组时返回 false。
    static bool collectCaptureRange(const Node& node, std::uint32_t& lo,
                                    std::uint32_t& hi);

    void appendRange(CharClassTable& table, std::uint32_t from,
                     std::uint32_t to);
    void appendEscape(CharClassTable& table, ClassItem::EscapeKind kind,
                      bool ignoreCase);
    void appendProperty(CharClassTable& table, const ClassItem& item);
    // v 模式字符类求值结果：单码点用 ranges 表示，多码点字符串单独保存。
    struct ClassSet {
        std::vector<CharRange> ranges;
        std::vector<std::vector<std::uint32_t>> strings;
    };
    void collectClassSet(const CharacterClass& node, ClassSet& out);
    // 把求值后的字符类发射为「字符串字面量序列 + 字符类」交替。
    void emitClassSet(ClassSet set, bool negated);
    // properties of strings：单码点项折入 ranges，多码点项保留为 strings。
    static void appendStringProperty(ClassSet& out,
                                     const UnicodeStringProperty& property);
    static std::vector<CharRange> intersectRanges(
        std::vector<CharRange> left, std::vector<CharRange> right);
    static std::vector<CharRange> subtractRanges(
        std::vector<CharRange> left, std::vector<CharRange> right);
    static std::vector<std::vector<std::uint32_t>> intersectStrings(
        const std::vector<std::vector<std::uint32_t>>& left,
        const std::vector<std::vector<std::uint32_t>>& right);
    static std::vector<std::vector<std::uint32_t>> subtractStrings(
        const std::vector<std::vector<std::uint32_t>>& left,
        const std::vector<std::vector<std::uint32_t>>& right);
    void emitLegacyOctal(const std::string& digits);
    static bool resolveProperty(std::string_view name,
                                UnicodeProperty& property);
    static void appendComplement(std::vector<CharRange>& out,
                                 std::vector<CharRange> base);
    static void normalize(std::vector<CharRange>& ranges);

    void error(const Node& node, std::string message);
    void error(std::size_t offset, std::string message);

    Program program_;
    // 当前生效的内联修饰符位（kModifier*）；emit 写入每条指令。
    std::uint8_t currentModifiers_ = 0;
    // 反向编译（后瞻子程序）：序列按逆序发射，捕获组 Save 槽交换，
    // 使 VM 以方向 -1 执行时得到规范的右到左语义。
    bool reverse_ = false;
    bool failed_ = false;
    std::optional<CompileError> error_;
    std::uint32_t scratchCount_ = 0;
    std::vector<ScratchKind> scratchKinds_;
    std::vector<std::uint32_t> scratchLimits_;
};

}  // namespace neo::regex

#endif  // NEO_REGEX_COMPILER_H
