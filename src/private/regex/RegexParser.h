// RegexParser.h - 正则 pattern 语法分析（ADR-062）
//
// 只负责语法：把 pattern 解析成 RegexAST，并做 flags/分组/引用等早期校验。
// 不做匹配，也不依赖 JS 运行时。错误以 CompileError{offset,message} 返回。
//
// 关联 ADR: 062（正则引擎）

#ifndef NEO_REGEX_PARSER_H
#define NEO_REGEX_PARSER_H

#include "regex/RegexAst.h"
#include "regex/RegexFlags.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace neo::regex {

class RegexParser {
public:
    RegexParser(std::string_view pattern, Flags flags, Dialect dialect);

    ParseResult parse();

private:
    struct QuantSpec {
        std::size_t offset = 0;
        std::uint32_t min = 0;
        std::uint32_t max = 0;
        bool greedy = true;
    };

    enum class QuantResult { None, Spec, Error };

    struct BackrefRef {
        std::size_t offset = 0;
        std::uint32_t index = 0;
        std::string name;
        Backreference* node = nullptr;
    };

    // —— 语法 ——
    NodePtr parseDisjunction();
    NodePtr parseAlternative();
    NodePtr parseTerm();
    NodePtr parseAtom();
    NodePtr parseAssertion();
    NodePtr parseGroup();
    NodePtr parseCharacterClass();
    NodePtr parseVCharacterClass();
    std::shared_ptr<CharacterClass> parseVClassUnion();
    bool parseVClassAtom(ClassItem& item, bool& singleCodePoint,
                         std::uint32_t& codePoint);
    bool parseVClassEscape(ClassItem& item, bool& singleCodePoint,
                           std::uint32_t& codePoint);
    // \q{...} 内的一个 ClassSetCharacter（字面量或转义），返回码点。
    bool parseClassStringChar(std::uint32_t& codePoint);
    NodePtr parseAtomEscape();
    bool parseClassAtom(ClassItem& item);
    bool parseClassEscape(ClassItem& item);
    bool parsePropertyName(std::string& name);
    bool parseGroupName(std::string& name);
    bool parseDecimal(std::uint32_t& out);
    bool parseHex(std::uint32_t digits, std::uint32_t& out);
    // u 模式下把 `\uD8xx\uDCxx` 合成一个码点。
    void combineLeadSurrogate(std::uint32_t& value);
    QuantResult tryParseQuantifierSpec(QuantSpec& spec);

    // —— 输入 ——
    bool atEnd() const { return pos_ >= pattern_.size(); }
    std::size_t here() const { return pos_; }
    std::uint32_t peek();
    std::uint32_t peekNext();
    std::uint32_t advance();
    bool eat(std::uint32_t codePoint);

    void fail(std::size_t offset, std::string message);
    void validateBackrefs();
    // 同名组只允许出现在互斥的 Alternative 中；返回 false 时已记录错误。
    bool checkDuplicateName(const std::string& name, std::size_t offset);
    bool parseGroupNameEscape(std::uint32_t& out);

    // 已解析的命名组定义（源码顺序），path 为 (disjunction id, alternative
    // index) 的嵌套路径，用于判断两个同名组是否可能同时参与匹配。
    struct NamedGroupDef {
        std::string name;
        std::uint32_t index = 0;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> path;
    };

    std::string_view pattern_;
    std::size_t pos_ = 0;
    Flags flags_;
    Dialect dialect_;

    bool failed_ = false;
    std::optional<CompileError> error_;
    std::uint32_t captureCount_ = 0;
    std::vector<NamedGroupDef> namedGroupDefs_;
    std::unordered_set<std::string> namedGroupNames_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> altPath_;
    std::uint32_t disjunctionCounter_ = 0;
    std::vector<BackrefRef> backrefs_;
    // Annex B 下把裸 \k 当字面量的位置；若模式含命名组则应为语法错误。
    std::vector<std::size_t> bareKOffsets_;
};

}  // namespace neo::regex

#endif  // NEO_REGEX_PARSER_H
