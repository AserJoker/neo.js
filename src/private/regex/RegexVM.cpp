// RegexVM.cpp - 回溯匹配执行器（ADR-062）

#include "regex/RegexVM.h"

#include "infra/PerfProbe.h"
#include "regex/RegexUnicode.h"

#include <algorithm>
#include <limits>
#include <new>
#include <utility>

namespace neo::regex {

NEO_PERF_SLOT(regex_backtrack_steps);
NEO_PERF_SLOT(regex_backtrack_inranges);

namespace {

constexpr std::size_t kUnset = std::numeric_limits<std::size_t>::max();

}  // namespace

RegexVM::RegexVM(const Program& program, const Subject& subject,
                 RegexHost& host)
    : program_(program), subject_(subject), host_(host) {}

MatchResult RegexVM::exec(ExecOptions options) {
    MatchResult result;
    result.captures.resize(program_.captureCount + 1);
    steps_ = 0;
    aborted_ = false;
    stepLimit_ = options.stepLimit;

    try {
        std::size_t start = options.startIndex;
        if (start > subject_.size()) start = subject_.size();
        for (;;) {
            if (runAt(start, result)) {
                result.status = MatchStatus::Matched;
                return result;
            }
            if (aborted_) {
                result.status = MatchStatus::Aborted;
                return result;
            }
            if (options.anchored || start >= subject_.size()) break;
            if (program_.flags.unicode) {
                std::size_t width = 0;
                (void)subject_.codePointAt(start, width);
                start += width;
            } else {
                ++start;
            }
        }
    } catch (const std::bad_alloc&) {
        result.status = MatchStatus::Oom;
        return result;
    }

    result.status = MatchStatus::NoMatch;
    return result;
}

bool RegexVM::runAt(std::size_t start, MatchResult& out) {
    captures_.assign((static_cast<std::size_t>(program_.captureCount) + 1) * 2,
                     kUnset);

    std::size_t matchEnd = 0;
    if (!execute(program_.instructions, program_.classes,
                 program_.scratchCount, captures_, start, &matchEnd, 1)) {
        return false;
    }

    out.start = captures_[0] != kUnset ? captures_[0] : start;
    out.end = captures_[1] != kUnset ? captures_[1] : matchEnd;
    for (std::uint32_t i = 0; i <= program_.captureCount; ++i) {
        const std::size_t captureStart =
            captures_[static_cast<std::size_t>(i) * 2];
        const std::size_t captureEnd =
            captures_[static_cast<std::size_t>(i) * 2 + 1];
        out.captures[i] = Capture{captureStart != kUnset &&
                                      captureEnd != kUnset,
                                  captureStart, captureEnd};
    }
    return true;
}

bool RegexVM::runSub(const SubProgram& sub, std::size_t start,
                     std::vector<std::size_t>& captures,
                     std::size_t* matchEnd) {
    return execute(sub.instructions, sub.classes, sub.scratchCount, captures,
                   start, matchEnd, 1);
}

bool RegexVM::runSubReverse(const SubProgram& sub, std::size_t start,
                            std::vector<std::size_t>& captures) {
    std::size_t matchEnd = 0;
    return execute(sub.instructions, sub.classes, sub.scratchCount, captures,
                   start, &matchEnd, -1);
}

bool RegexVM::execute(const std::vector<Instruction>& instructions,
                      const std::vector<CharClassTable>& classes,
                      std::uint32_t scratchCount,
                      std::vector<std::size_t>& captures, std::size_t start,
                      std::size_t* matchEnd, int dir) {
    std::vector<Frame> stack;
    std::vector<Undo> undo;
    std::vector<std::size_t> scratch(scratchCount, 0);
    std::size_t pc = 0;
    std::size_t pos = start;

    // 解码 pos 之前的一个码点（反向匹配用）；pos==0 时返回 false。
    auto prevCodePoint = [&](std::uint32_t& codePoint,
                             std::size_t& width) -> bool {
        if (pos == 0) return false;
        if (!program_.flags.unicode) {
            width = 1;
            codePoint = static_cast<std::uint32_t>(subject_[pos - 1]);
            return true;
        }
        const char16_t last = subject_[pos - 1];
        if (last >= 0xDC00 && last <= 0xDFFF && pos >= 2) {
            const char16_t high = subject_[pos - 2];
            if (high >= 0xD800 && high <= 0xDBFF) {
                std::size_t decodedWidth = 0;
                const std::uint32_t decoded =
                    subject_.codePointAt(pos - 2, decodedWidth);
                if (decodedWidth == 2) {
                    width = 2;
                    codePoint = decoded;
                    return true;
                }
            }
        }
        width = 1;
        codePoint = static_cast<std::uint32_t>(last);
        return true;
    };

    auto backtrack = [&]() -> bool {
        if (stack.empty()) return false;
        const Frame frame = stack.back();
        stack.pop_back();
        while (undo.size() > frame.undoMark) {
            const Undo entry = undo.back();
            undo.pop_back();
            captures[entry.slot] = entry.oldValue;
        }
        pc = frame.pc;
        pos = frame.pos;
        return true;
    };

    // 断言子程序直接改写 captures（未走外层 undo），成功时把差异登记到
    // 外层 undo，使后续回退能恢复到断言前的捕获状态。
    auto recordCaptureChanges = [&](const std::vector<std::size_t>& before) {
        for (std::size_t slot = 0; slot < captures.size(); ++slot) {
            if (captures[slot] != before[slot]) {
                undo.push_back(
                    Undo{static_cast<std::uint32_t>(slot), before[slot]});
            }
        }
    };

    for (;;) {
        if (aborted_) return false;
        if (pc >= instructions.size()) return false;
        const Instruction instruction = instructions[pc];
        NEO_PERF_COUNT(regex_backtrack_steps);
        ++steps_;
        if (stepLimit_ != 0 && steps_ > stepLimit_) {
            aborted_ = true;
            return false;
        }
        if ((steps_ & 1023u) == 0 && host_.shouldAbort(steps_)) {
            aborted_ = true;
            return false;
        }

        const bool ignoreCase =
            (instruction.flags & kModifierIgnoreCase) != 0;
        switch (instruction.op) {
            case OpCode::Char: {
                bool matched = false;
                if (dir > 0) {
                    if (pos < subject_.size()) {
                        if (program_.flags.unicode) {
                            std::size_t width = 0;
                            const std::uint32_t codePoint =
                                subject_.codePointAt(pos, width);
                            if (matchChar(codePoint, instruction.a, ignoreCase)) {
                                pos += width;
                                matched = true;
                            }
                        } else if (matchChar(
                                       static_cast<std::uint32_t>(subject_[pos]),
                                       instruction.a, ignoreCase)) {
                            ++pos;
                            matched = true;
                        }
                    }
                } else {
                    std::uint32_t codePoint = 0;
                    std::size_t width = 0;
                    if (prevCodePoint(codePoint, width) &&
                        matchChar(codePoint, instruction.a, ignoreCase)) {
                        pos -= width;
                        matched = true;
                    }
                }
                if (matched) {
                    ++pc;
                } else if (!backtrack()) {
                    return false;
                }
                break;
            }
            case OpCode::CharClass: {
                bool matched = false;
                if (dir > 0) {
                    if (pos < subject_.size()) {
                        if (program_.flags.unicode) {
                            std::size_t width = 0;
                            const std::uint32_t codePoint =
                                subject_.codePointAt(pos, width);
                            if (classMatches(classes[instruction.a], codePoint,
                                             ignoreCase)) {
                                pos += width;
                                matched = true;
                            }
                        } else if (classMatches(
                                       classes[instruction.a],
                                       static_cast<std::uint32_t>(subject_[pos]),
                                       ignoreCase)) {
                            ++pos;
                            matched = true;
                        }
                    }
                } else {
                    std::uint32_t codePoint = 0;
                    std::size_t width = 0;
                    if (prevCodePoint(codePoint, width) &&
                        classMatches(classes[instruction.a], codePoint,
                                     ignoreCase)) {
                        pos -= width;
                        matched = true;
                    }
                }
                if (matched) {
                    ++pc;
                } else if (!backtrack()) {
                    return false;
                }
                break;
            }
            case OpCode::Any: {
                bool matched = false;
                if (dir > 0) {
                    if (pos < subject_.size()) {
                        if (program_.flags.unicode) {
                            std::size_t width = 0;
                            const std::uint32_t codePoint =
                                subject_.codePointAt(pos, width);
                            if ((instruction.flags & kModifierDotAll) != 0 ||
                                !isLineTerminator(codePoint)) {
                                pos += width;
                                matched = true;
                            }
                        } else if ((instruction.flags & kModifierDotAll) != 0 ||
                                   !isLineTerminator(subject_[pos])) {
                            ++pos;
                            matched = true;
                        }
                    }
                } else {
                    std::uint32_t codePoint = 0;
                    std::size_t width = 0;
                    if (prevCodePoint(codePoint, width) &&
                        ((instruction.flags & kModifierDotAll) != 0 ||
                         !isLineTerminator(codePoint))) {
                        pos -= width;
                        matched = true;
                    }
                }
                if (matched) {
                    ++pc;
                } else if (!backtrack()) {
                    return false;
                }
                break;
            }
            case OpCode::Split:
                stack.push_back(Frame{instruction.b, pos, undo.size()});
                pc = instruction.a;
                break;
            case OpCode::Jmp:
                pc = instruction.a;
                break;
            case OpCode::Save:
                undo.push_back(Undo{instruction.a, captures[instruction.a]});
                captures[instruction.a] = pos;
                ++pc;
                break;
            case OpCode::AssertStart:
                if (pos == 0 ||
                    ((instruction.flags & kModifierMultiline) != 0 &&
                     isLineTerminator(subject_[pos - 1]))) {
                    ++pc;
                } else if (!backtrack()) {
                    return false;
                }
                break;
            case OpCode::AssertEnd:
                if (pos == subject_.size() ||
                    ((instruction.flags & kModifierMultiline) != 0 &&
                     pos < subject_.size() &&
                     isLineTerminator(subject_[pos]))) {
                    ++pc;
                } else if (!backtrack()) {
                    return false;
                }
                break;
            case OpCode::AssertWordBoundary: {
                const bool previous = isWordBefore(pos, ignoreCase);
                const bool current = isWordAt(pos, ignoreCase);
                if (previous != current) {
                    ++pc;
                } else if (!backtrack()) {
                    return false;
                }
                break;
            }
            case OpCode::AssertNotWordBoundary: {
                const bool previous = isWordBefore(pos, ignoreCase);
                const bool current = isWordAt(pos, ignoreCase);
                if (previous == current) {
                    ++pc;
                } else if (!backtrack()) {
                    return false;
                }
                break;
            }
            case OpCode::Mark:
                scratch[instruction.a] = pos;
                ++pc;
                break;
            case OpCode::Progress:
                if (scratch[instruction.a] == pos) {
                    // RepeatMatcher 步骤 2.b：min=0 且本轮未推进时该轮失败，
                    // 回退到原子内部的其他备选；全部失败后自然回退到量词
                    // 的退出分支（c(x)），捕获组随之恢复。
                    if (!backtrack()) return false;
                } else {
                    ++pc;
                }
                break;
            case OpCode::SetCounter:
                scratch[instruction.a] = instruction.b;
                ++pc;
                break;
            case OpCode::IncCounter:
                ++scratch[instruction.a];
                ++pc;
                break;
            case OpCode::CounterLt:
                if (scratch[instruction.a] < instruction.b) {
                    pc = instruction.c;
                } else {
                    ++pc;
                }
                break;
            case OpCode::Backref: {
                const std::size_t group = instruction.a;
                bool ok = true;
                if (group == 0 || group > program_.captureCount) {
                    ok = false;
                } else {
                    const std::size_t begin = captures[group * 2];
                    const std::size_t end = captures[group * 2 + 1];
                    // 未参与匹配的捕获组按空串处理。
                    if (begin != kUnset && end != kUnset) {
                        const std::size_t length = end - begin;
                        if (dir > 0) {
                            if (pos + length > subject_.size()) {
                                ok = false;
                            } else {
                                for (std::size_t i = 0; i < length; ++i) {
                                    if (!matchChar(subject_[pos + i],
                                                   subject_[begin + i],
                                                   ignoreCase)) {
                                        ok = false;
                                        break;
                                    }
                                }
                                if (ok) pos += length;
                            }
                        } else {
                            if (pos < length) {
                                ok = false;
                            } else {
                                for (std::size_t i = 0; i < length; ++i) {
                                    if (!matchChar(subject_[pos - length + i],
                                                   subject_[begin + i],
                                                   ignoreCase)) {
                                        ok = false;
                                        break;
                                    }
                                }
                                if (ok) pos -= length;
                            }
                        }
                    }
                }
                if (ok) {
                    ++pc;
                } else if (!backtrack()) {
                    return false;
                }
                break;
            }
            case OpCode::BackrefList: {
                // 同名多组：取源码顺序中首个已参与匹配的组；都未参与则
                // 按空串处理。
                bool ok = true;
                const auto& groups = program_.backrefGroups[instruction.a];
                std::size_t begin = kUnset;
                std::size_t end = kUnset;
                for (const std::uint32_t group : groups) {
                    if (group == 0 || group > program_.captureCount) continue;
                    if (captures[group * 2] != kUnset &&
                        captures[group * 2 + 1] != kUnset) {
                        begin = captures[group * 2];
                        end = captures[group * 2 + 1];
                        break;
                    }
                }
                if (begin != kUnset && end != kUnset) {
                    const std::size_t length = end - begin;
                    if (dir > 0) {
                        if (pos + length > subject_.size()) {
                            ok = false;
                        } else {
                            for (std::size_t i = 0; i < length; ++i) {
                                if (!matchChar(subject_[pos + i],
                                               subject_[begin + i],
                                               ignoreCase)) {
                                    ok = false;
                                    break;
                                }
                            }
                            if (ok) pos += length;
                        }
                    } else {
                        if (pos < length) {
                            ok = false;
                        } else {
                            for (std::size_t i = 0; i < length; ++i) {
                                if (!matchChar(subject_[pos - length + i],
                                               subject_[begin + i],
                                               ignoreCase)) {
                                    ok = false;
                                    break;
                                }
                            }
                            if (ok) pos -= length;
                        }
                    }
                }
                if (ok) {
                    ++pc;
                } else if (!backtrack()) {
                    return false;
                }
                break;
            }
            case OpCode::ResetCaptures: {
                for (std::uint32_t group = instruction.a;
                     group <= instruction.b; ++group) {
                    const std::size_t slot = static_cast<std::size_t>(group) * 2;
                    if (captures[slot] != kUnset) {
                        undo.push_back(Undo{static_cast<std::uint32_t>(slot),
                                            captures[slot]});
                        captures[slot] = kUnset;
                    }
                    if (captures[slot + 1] != kUnset) {
                        undo.push_back(
                            Undo{static_cast<std::uint32_t>(slot + 1),
                                 captures[slot + 1]});
                        captures[slot + 1] = kUnset;
                    }
                }
                ++pc;
                break;
            }
            case OpCode::Lookahead: {
                const SubProgram& sub =
                    program_.subPrograms[instruction.a];
                const bool negate = instruction.b != 0;
                std::vector<std::size_t> snapshot = captures;
                std::size_t subEnd = 0;
                const bool matched = runSub(sub, pos, captures, &subEnd);
                if (aborted_) return false;
                if (negate) {
                    captures = std::move(snapshot);
                    if (matched) {
                        if (!backtrack()) return false;
                    } else {
                        ++pc;
                    }
                } else if (matched) {
                    // 子程序共享 captures 但有自己的 undo 栈；把成功断言写入
                    // 的捕获变更登记到外层 undo，后续回退（例如零长度量词轮
                    // 次被丢弃）才能恢复。
                    recordCaptureChanges(snapshot);
                    ++pc;
                } else {
                    captures = std::move(snapshot);
                    if (!backtrack()) return false;
                }
                break;
            }
            case OpCode::Lookbehind: {
                const SubProgram& sub =
                    program_.subPrograms[instruction.a];
                const bool negate = instruction.b != 0;
                // 后瞻按规范以方向 -1 求值：从断言点向左消费，因而变长、
                // 交替顺序与捕获/反向引用都按反向语义得到正确结果。
                const std::vector<std::size_t> snapshot = captures;
                const bool found = runSubReverse(sub, pos, captures);
                if (aborted_) return false;

                if (negate) {
                    captures = snapshot;
                    if (found) {
                        if (!backtrack()) return false;
                    } else {
                        ++pc;
                    }
                } else if (found) {
                    recordCaptureChanges(snapshot);
                    ++pc;
                } else {
                    captures = snapshot;
                    if (!backtrack()) return false;
                }
                break;
            }
            case OpCode::Match:
                *matchEnd = pos;
                return true;
        }
    }
}

bool RegexVM::matchChar(std::uint32_t value, std::uint32_t pattern,
                        bool ignoreCase) const {
    if (value == pattern) return true;
    if (!ignoreCase) return false;
    if (program_.flags.unicode) {
        return simpleFold(value) == simpleFold(pattern);
    }
    return asciiUpper(value) == asciiUpper(pattern);
}

bool RegexVM::classMatches(const CharClassTable& table,
                           std::uint32_t codePoint, bool ignoreCase) const {
    bool matched = inRanges(table.ranges, codePoint);
    if (!matched && ignoreCase) {
        if (program_.flags.unicode) {
            const FoldPair* begin = foldOrbitBegin(codePoint);
            const FoldPair* end = foldOrbitEnd(codePoint);
            for (const FoldPair* it = begin; it != end; ++it) {
                if (inRanges(table.ranges, it->to)) {
                    matched = true;
                    break;
                }
            }
        } else {
            matched = inRanges(table.ranges, asciiUpper(codePoint)) ||
                      inRanges(table.ranges, asciiLower(codePoint));
        }
    }
    return table.negated ? !matched : matched;
}

bool RegexVM::inRanges(const std::vector<CharRange>& ranges,
                       std::uint32_t codePoint) {
    NEO_PERF_COUNT(regex_backtrack_inranges);
    // ranges 已由 RegexCompiler::normalize 按 from 排序且合并。
    const auto it = std::upper_bound(
        ranges.begin(), ranges.end(), codePoint,
        [](std::uint32_t value, const CharRange& range) {
            return value < range.from;
        });
    if (it == ranges.begin()) return false;
    return codePoint <= (it - 1)->to;
}

std::uint32_t RegexVM::asciiUpper(std::uint32_t codePoint) {
    if (codePoint >= 'a' && codePoint <= 'z') return codePoint - 32;
    return codePoint;
}

std::uint32_t RegexVM::asciiLower(std::uint32_t codePoint) {
    if (codePoint >= 'A' && codePoint <= 'Z') return codePoint + 32;
    return codePoint;
}

bool RegexVM::isLineTerminator(std::uint32_t codePoint) {
    return codePoint == 0x0A || codePoint == 0x0D || codePoint == 0x2028 ||
           codePoint == 0x2029;
}

bool RegexVM::isWord(std::uint32_t value, bool ignoreCase) const {
    const auto asciiWord = [](std::uint32_t codePoint) {
        return (codePoint >= u'A' && codePoint <= u'Z') ||
               (codePoint >= u'a' && codePoint <= u'z') ||
               (codePoint >= u'0' && codePoint <= u'9') ||
               codePoint == u'_';
    };
    if (asciiWord(value)) return true;
    if (program_.flags.unicode && ignoreCase) {
        return asciiWord(simpleFold(value));
    }
    return false;
}

bool RegexVM::isWordAt(std::size_t pos, bool ignoreCase) const {
    if (pos >= subject_.size()) return false;
    if (!program_.flags.unicode) {
        return isWord(static_cast<std::uint32_t>(subject_[pos]), ignoreCase);
    }
    std::size_t width = 0;
    return isWord(subject_.codePointAt(pos, width), ignoreCase);
}

bool RegexVM::isWordBefore(std::size_t pos, bool ignoreCase) const {
    if (pos == 0) return false;
    if (!program_.flags.unicode) {
        return isWord(static_cast<std::uint32_t>(subject_[pos - 1]),
                      ignoreCase);
    }
    std::size_t start = pos - 1;
    if (start > 0 && subject_[start] >= 0xDC00 && subject_[start] <= 0xDFFF &&
        subject_[start - 1] >= 0xD800 && subject_[start - 1] <= 0xDBFF) {
        --start;
    }
    std::size_t width = 0;
    return isWord(subject_.codePointAt(start, width), ignoreCase);
}

}  // namespace neo::regex
