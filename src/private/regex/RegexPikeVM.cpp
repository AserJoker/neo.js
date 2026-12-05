// RegexPikeVM.cpp - 线性 NFA 模拟（Pike VM）兜底（ADR-062 R6）

#include "regex/RegexPikeVM.h"

#include "infra/PerfProbe.h"
#include "regex/RegexUnicode.h"

#include <algorithm>
#include <limits>
#include <new>
#include <utility>

namespace neo::regex {

NEO_PERF_SLOT(regex_pike_steps);
NEO_PERF_SLOT(regex_pike_inranges);

namespace {

constexpr std::size_t kUnset = std::numeric_limits<std::size_t>::max();

std::size_t visitedHash(std::uint32_t pc, const std::uint32_t* scratch,
                        std::size_t scratchSlots) {
    std::size_t hash = pc;
    for (std::size_t i = 0; i < scratchSlots; ++i) {
        hash = (hash ^ scratch[i]) * 0x9E3779B1u;
    }
    return hash;
}

}  // namespace

bool supportsPikeVM(const Program& program) {
    if (program.scratchKinds.size() != program.scratchCount ||
        program.scratchLimits.size() != program.scratchCount) {
        return false;
    }
    for (const Instruction& instruction : program.instructions) {
        switch (instruction.op) {
            case OpCode::Backref:
            case OpCode::BackrefList:
            case OpCode::Lookahead:
            case OpCode::Lookbehind:
                return false;
            default:
                break;
        }
    }
    return true;
}

void RegexPikeVM::VisitedTable::init(std::size_t capacityHint,
                                     std::size_t scratchSlotsValue) {
    scratchSlots = scratchSlotsValue;
    capacity = 16;
    while (capacity < capacityHint) capacity <<= 1;
    pcs.assign(capacity, 0);
    stamps.assign(capacity, 0);
    if (scratchSlots != 0) {
        scratches.assign(capacity * scratchSlots, 0);
    } else {
        scratches.clear();
    }
    // epoch 从 1 开始：stamp 初始为 0，保证未 reset 时也不会把空槽误判为占用。
    epoch = 1;
    count = 0;
}

void RegexPikeVM::VisitedTable::reset() {
    ++epoch;
    if (epoch == 0) {
        // epoch 回绕：清空 stamp 后从 1 重新开始。
        std::fill(stamps.begin(), stamps.end(), 0);
        epoch = 1;
    }
    count = 0;
}

bool RegexPikeVM::VisitedTable::mark(std::uint32_t pc,
                                     const std::uint32_t* scratch) {
    if ((count + 1) * 10 > capacity * 7) grow();
    const std::size_t mask = capacity - 1;
    std::size_t slot = visitedHash(pc, scratch, scratchSlots) & mask;
    for (;;) {
        if (stamps[slot] != epoch) {
            stamps[slot] = epoch;
            pcs[slot] = pc;
            if (scratchSlots != 0) {
                std::uint32_t* dst =
                    scratches.data() + slot * scratchSlots;
                for (std::size_t i = 0; i < scratchSlots; ++i) {
                    dst[i] = scratch[i];
                }
            }
            ++count;
            return true;
        }
        if (pcs[slot] == pc) {
            if (scratchSlots == 0) return false;
            const std::uint32_t* existing =
                scratches.data() + slot * scratchSlots;
            bool same = true;
            for (std::size_t i = 0; i < scratchSlots; ++i) {
                if (existing[i] != scratch[i]) {
                    same = false;
                    break;
                }
            }
            if (same) return false;
        }
        slot = (slot + 1) & mask;
    }
}

void RegexPikeVM::VisitedTable::grow() {
    const std::size_t newCapacity = capacity == 0 ? 16 : capacity * 2;
    std::vector<std::uint32_t> newPcs(newCapacity, 0);
    std::vector<std::uint32_t> newStamps(newCapacity, 0);
    std::vector<std::uint32_t> newScratches;
    if (scratchSlots != 0) {
        newScratches.assign(newCapacity * scratchSlots, 0);
    }
    const std::size_t mask = newCapacity - 1;
    for (std::size_t oldSlot = 0; oldSlot < capacity; ++oldSlot) {
        if (stamps[oldSlot] != epoch) continue;
        const std::uint32_t* oldScratch =
            scratchSlots != 0 ? scratches.data() + oldSlot * scratchSlots
                              : nullptr;
        std::size_t slot =
            visitedHash(pcs[oldSlot], oldScratch, scratchSlots) & mask;
        while (newStamps[slot] == epoch) slot = (slot + 1) & mask;
        newStamps[slot] = epoch;
        newPcs[slot] = pcs[oldSlot];
        if (scratchSlots != 0) {
            std::uint32_t* dst = newScratches.data() + slot * scratchSlots;
            for (std::size_t i = 0; i < scratchSlots; ++i) {
                dst[i] = oldScratch[i];
            }
        }
    }
    pcs.swap(newPcs);
    scratches.swap(newScratches);
    stamps.swap(newStamps);
    capacity = newCapacity;
}

RegexPikeVM::RegexPikeVM(const Program& program, const Subject& subject,
                         RegexHost& host)
    : program_(program), subject_(subject), host_(host) {}

bool RegexPikeVM::step() {
    NEO_PERF_COUNT(regex_pike_steps);
    ++steps_;
    if (stepLimit_ != 0 && steps_ > stepLimit_) {
        aborted_ = true;
        return false;
    }
    if ((steps_ & 1023u) == 0 && host_.shouldAbort(steps_)) {
        aborted_ = true;
        return false;
    }
    return true;
}

MatchResult RegexPikeVM::exec(ExecOptions options) {
    MatchResult result;
    result.captures.resize(program_.captureCount + 1);
    steps_ = 0;
    aborted_ = false;
    stepLimit_ = options.stepLimit;

    bool matched = false;
    Thread best;

    try {
        std::size_t start = options.startIndex;
        if (start > subject_.size()) start = subject_.size();

        // 输入边界：每个元素是一个 UTF-16 码元位置。u 模式按码点推进，
        // 与回溯 VM 的外层起点扫描保持一致。
        std::vector<std::size_t> unitPos;
        unitPos.reserve(subject_.size() + 1);
        unitPos.push_back(start);
        std::size_t cursor = start;
        while (cursor < subject_.size()) {
            if (program_.flags.unicode) {
                std::size_t width = 0;
                (void)subject_.codePointAt(cursor, width);
                cursor += width;
            } else {
                ++cursor;
            }
            unitPos.push_back(cursor);
        }
        const std::size_t count = unitPos.size();

        const std::vector<std::size_t> initialCaptures(
            (static_cast<std::size_t>(program_.captureCount) + 1) * 2, kUnset);
        const std::vector<std::uint32_t> initialScratch(
            program_.scratchCount, 0);

        std::vector<Thread> clist;
        // 复用每个输入位置的容器，避免逐位置重建 vector 的堆分配。
        // nextList 与 clist 通过 swap 轮换，每轮开头 clear 保留容量。
        std::vector<Thread> nextList;
        const std::size_t visitedCapacityHint =
            program_.instructions.size() * 2 + 16;
        visited_.init(visitedCapacityHint, program_.scratchCount);
        nextVisited_.init(visitedCapacityHint, program_.scratchCount);
        clist.reserve(program_.instructions.size());
        nextList.reserve(program_.instructions.size());

        for (std::size_t index = 0; index < count; ++index) {
            const std::size_t pos = unitPos[index];
            nextList.clear();
            nextVisited_.reset();

            // 非 sticky：每个起点以最低优先级加入，保证 leftmost-first。
            if (!matched && (!options.anchored || index == 0)) {
                visited_.reset();
                Thread startThread;
                startThread.pc = 0;
                startThread.captures = initialCaptures;
                startThread.scratch = initialScratch;
                (void)addThread(clist, visited_, std::move(startThread), pos,
                                best, matched);
            }

            const std::size_t nextPos =
                index + 1 < count ? unitPos[index + 1] : pos;

            for (Thread& thread : clist) {
                if (aborted_) break;
                if (thread.pc >= program_.instructions.size()) continue;
                if (!step()) break;

                const Instruction& instruction =
                    program_.instructions[thread.pc];
                const bool ignoreCase =
                    (instruction.flags & kModifierIgnoreCase) != 0;
                bool consumed = false;
                switch (instruction.op) {
                    case OpCode::Char: {
                        if (pos < subject_.size()) {
                            if (program_.flags.unicode) {
                                std::size_t width = 0;
                                const std::uint32_t codePoint =
                                    subject_.codePointAt(pos, width);
                                consumed = matchChar(codePoint, instruction.a,
                                                     ignoreCase);
                            } else {
                                consumed = matchChar(
                                    static_cast<std::uint32_t>(subject_[pos]),
                                    instruction.a, ignoreCase);
                            }
                        }
                        break;
                    }
                    case OpCode::CharClass: {
                        if (pos < subject_.size() &&
                            instruction.a < program_.classes.size()) {
                            if (program_.flags.unicode) {
                                std::size_t width = 0;
                                const std::uint32_t codePoint =
                                    subject_.codePointAt(pos, width);
                                consumed = classMatches(
                                    program_.classes[instruction.a], codePoint,
                                    ignoreCase);
                            } else {
                                consumed = classMatches(
                                    program_.classes[instruction.a],
                                    static_cast<std::uint32_t>(subject_[pos]),
                                    ignoreCase);
                            }
                        }
                        break;
                    }
                    case OpCode::Any: {
                        if (pos < subject_.size()) {
                            if (program_.flags.unicode) {
                                std::size_t width = 0;
                                const std::uint32_t codePoint =
                                    subject_.codePointAt(pos, width);
                                consumed =
                                    (instruction.flags & kModifierDotAll) != 0 ||
                                    !isLineTerminator(codePoint);
                            } else {
                                consumed =
                                    (instruction.flags & kModifierDotAll) != 0 ||
                                    !isLineTerminator(subject_[pos]);
                            }
                        }
                        break;
                    }
                    default:
                        // clist 只应包含消费指令；epsilon 指令在 addThread
                        // 中已展开。
                        continue;
                }
                if (!consumed) continue;

                // 进入下一个输入位置：进度标记（Mark 写入的位置）失效。
                for (std::size_t slot = 0;
                     slot < thread.scratch.size() &&
                     slot < program_.scratchKinds.size();
                     ++slot) {
                    if (program_.scratchKinds[slot] ==
                        ScratchKind::Progress) {
                        thread.scratch[slot] = 0;
                    }
                }
                thread.pc += 1;
                if (addThread(nextList, nextVisited_, std::move(thread),
                              nextPos, best, matched)) {
                    // 找到更高优先级的 Match：截断剩余更低优先级线程。
                    break;
                }
            }

            if (aborted_) break;
            if (index + 1 >= count) break;
            if (matched && nextList.empty()) break;
            clist.swap(nextList);
        }
    } catch (const std::bad_alloc&) {
        result.status = MatchStatus::Oom;
        return result;
    }

    if (aborted_) {
        result.status = MatchStatus::Aborted;
        return result;
    }
    if (!matched) {
        result.status = MatchStatus::NoMatch;
        return result;
    }

    result.status = MatchStatus::Matched;
    const std::size_t captureStart = best.captures[0];
    const std::size_t captureEnd = best.captures[1];
    result.start = captureStart != kUnset ? captureStart : 0;
    result.end = captureEnd != kUnset ? captureEnd : result.start;
    for (std::uint32_t i = 0; i <= program_.captureCount; ++i) {
        const std::size_t begin =
            best.captures[static_cast<std::size_t>(i) * 2];
        const std::size_t end =
            best.captures[static_cast<std::size_t>(i) * 2 + 1];
        result.captures[i] =
            Capture{begin != kUnset && end != kUnset, begin, end};
    }
    return result;
}

bool RegexPikeVM::addThread(std::vector<Thread>& list, VisitedTable& visited,
                            Thread thread, std::size_t pos, Thread& best,
                            bool& matched) {
    stack_.clear();
    stack_.push_back(std::move(thread));

    while (!stack_.empty()) {
        if (aborted_) return false;
        Thread current = std::move(stack_.back());
        stack_.pop_back();
        if (current.pc >= program_.instructions.size()) continue;
        if (!step()) return false;

        if (!visited.mark(current.pc, current.scratch.data())) continue;

        const Instruction instruction = program_.instructions[current.pc];
        switch (instruction.op) {
            case OpCode::Char:
            case OpCode::CharClass:
            case OpCode::Any:
                list.push_back(std::move(current));
                break;
            case OpCode::Split: {
                Thread fallback = current;
                fallback.pc = instruction.b;
                current.pc = instruction.a;
                stack_.push_back(std::move(fallback));
                stack_.push_back(std::move(current));
                break;
            }
            case OpCode::Jmp:
                current.pc = instruction.a;
                stack_.push_back(std::move(current));
                break;
            case OpCode::Save:
                if (instruction.a < current.captures.size()) {
                    current.captures[instruction.a] = pos;
                }
                current.pc += 1;
                stack_.push_back(std::move(current));
                break;
            case OpCode::AssertStart: {
                const bool ok =
                    pos == 0 ||
                    ((instruction.flags & kModifierMultiline) != 0 &&
                     pos > 0 &&
                     isLineTerminator(
                         static_cast<std::uint32_t>(subject_[pos - 1])));
                if (ok) {
                    current.pc += 1;
                    stack_.push_back(std::move(current));
                }
                break;
            }
            case OpCode::AssertEnd: {
                const bool ok =
                    pos == subject_.size() ||
                    ((instruction.flags & kModifierMultiline) != 0 &&
                     pos < subject_.size() &&
                     isLineTerminator(subject_[pos]));
                if (ok) {
                    current.pc += 1;
                    stack_.push_back(std::move(current));
                }
                break;
            }
            case OpCode::AssertWordBoundary: {
                const bool ignoreCase =
                    (instruction.flags & kModifierIgnoreCase) != 0;
                if (isWordBefore(pos, ignoreCase) !=
                    isWordAt(pos, ignoreCase)) {
                    current.pc += 1;
                    stack_.push_back(std::move(current));
                }
                break;
            }
            case OpCode::AssertNotWordBoundary: {
                const bool ignoreCase =
                    (instruction.flags & kModifierIgnoreCase) != 0;
                if (isWordBefore(pos, ignoreCase) ==
                    isWordAt(pos, ignoreCase)) {
                    current.pc += 1;
                    stack_.push_back(std::move(current));
                }
                break;
            }
            case OpCode::Mark:
                if (instruction.a < current.scratch.size()) {
                    current.scratch[instruction.a] = 1;
                }
                current.pc += 1;
                stack_.push_back(std::move(current));
                break;
            case OpCode::Progress:
                // RepeatMatcher 步骤 2.b：min=0 且本轮未推进时该线程失败。
                // 原子内部的其他备选与量词退出分支已作为独立线程存在，
                // 直接丢弃当前线程即可。
                if (instruction.a < current.scratch.size() &&
                    current.scratch[instruction.a] != 0) {
                    break;
                }
                current.pc += 1;
                stack_.push_back(std::move(current));
                break;
            case OpCode::SetCounter:
                if (instruction.a < current.scratch.size()) {
                    const std::uint32_t limit =
                        instruction.a < program_.scratchLimits.size()
                            ? program_.scratchLimits[instruction.a]
                            : instruction.b;
                    current.scratch[instruction.a] =
                        std::min(instruction.b, limit);
                }
                current.pc += 1;
                stack_.push_back(std::move(current));
                break;
            case OpCode::IncCounter:
                if (instruction.a < current.scratch.size()) {
                    const std::uint32_t limit =
                        instruction.a < program_.scratchLimits.size()
                            ? program_.scratchLimits[instruction.a]
                            : std::numeric_limits<std::uint32_t>::max();
                    if (current.scratch[instruction.a] < limit) {
                        ++current.scratch[instruction.a];
                    }
                }
                current.pc += 1;
                stack_.push_back(std::move(current));
                break;
            case OpCode::CounterLt:
                if (instruction.a < current.scratch.size() &&
                    current.scratch[instruction.a] < instruction.b) {
                    current.pc = instruction.c;
                } else {
                    current.pc += 1;
                }
                stack_.push_back(std::move(current));
                break;
            case OpCode::Match:
                best = std::move(current);
                matched = true;
                return true;
            case OpCode::ResetCaptures:
                for (std::uint32_t group = instruction.a;
                     group <= instruction.b; ++group) {
                    const std::size_t slot = static_cast<std::size_t>(group) * 2;
                    if (slot < current.captures.size())
                        current.captures[slot] = kUnset;
                    if (slot + 1 < current.captures.size())
                        current.captures[slot + 1] = kUnset;
                }
                current.pc += 1;
                stack_.push_back(std::move(current));
                break;
            case OpCode::Backref:
            case OpCode::BackrefList:
            case OpCode::Lookahead:
            case OpCode::Lookbehind:
                // supportsPikeVM 已排除；防御性忽略。
                break;
        }
    }
    return false;
}

bool RegexPikeVM::matchChar(std::uint32_t value, std::uint32_t pattern,
                            bool ignoreCase) const {
    if (value == pattern) return true;
    if (!ignoreCase) return false;
    if (program_.flags.unicode) {
        return simpleFold(value) == simpleFold(pattern);
    }
    return asciiUpper(value) == asciiUpper(pattern);
}

bool RegexPikeVM::classMatches(const CharClassTable& table,
                               std::uint32_t codePoint,
                               bool ignoreCase) const {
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

bool RegexPikeVM::inRanges(const std::vector<CharRange>& ranges,
                           std::uint32_t codePoint) {
    NEO_PERF_COUNT(regex_pike_inranges);
    // ranges 已由 RegexCompiler::normalize 按 from 排序且合并；
    // 用二分替代线性扫描（属性转义类可达数百个区间）。
    const auto it = std::upper_bound(
        ranges.begin(), ranges.end(), codePoint,
        [](std::uint32_t value, const CharRange& range) {
            return value < range.from;
        });
    if (it == ranges.begin()) return false;
    return codePoint <= (it - 1)->to;
}

std::uint32_t RegexPikeVM::asciiUpper(std::uint32_t codePoint) {
    if (codePoint >= 'a' && codePoint <= 'z') return codePoint - 32;
    return codePoint;
}

std::uint32_t RegexPikeVM::asciiLower(std::uint32_t codePoint) {
    if (codePoint >= 'A' && codePoint <= 'Z') return codePoint + 32;
    return codePoint;
}

bool RegexPikeVM::isLineTerminator(std::uint32_t codePoint) {
    return codePoint == 0x0A || codePoint == 0x0D || codePoint == 0x2028 ||
           codePoint == 0x2029;
}

bool RegexPikeVM::isWord(std::uint32_t value, bool ignoreCase) const {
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

bool RegexPikeVM::isWordAt(std::size_t pos, bool ignoreCase) const {
    if (pos >= subject_.size()) return false;
    if (!program_.flags.unicode) {
        return isWord(static_cast<std::uint32_t>(subject_[pos]), ignoreCase);
    }
    std::size_t width = 0;
    return isWord(subject_.codePointAt(pos, width), ignoreCase);
}

bool RegexPikeVM::isWordBefore(std::size_t pos, bool ignoreCase) const {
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
