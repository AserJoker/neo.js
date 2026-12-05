// TypeBehavior.h (private) - Type 行为方法共享转换辅助
//
// 转换链（ES2024 §7.1）：
//   ToPrimitive / OrdinaryToPrimitive —— §7.1.1 / §7.1.1.1
//     @@toPrimitive（exotic）优先，否则按 hint 依次尝试 valueOf / toString。
//   ToNumber / ToString / ToPropertyKey —— §7.1.4 / §7.1.14 / §7.1.19
//     对象先 ToPrimitive 再递归；错误经 Value* 通道传播（异常即值）。
//   Add / 数值二元运算 —— §13.15.3（任一侧 ToPrimitive 为 string → 拼接）
//
// 另有纯原始值的快速辅助（toNumber/numberToString/valueToString），不触发用户代码，
// 供不涉及对象的内部路径使用。
//
// 关联 ADR: 016（Type 体系修订 §5/§6）、017（Exception/Fatal 透传）、006（异常即值）

#ifndef NEO_CORE_PRIVATE_TYPES_TYPE_BEHAVIOR_H
#define NEO_CORE_PRIVATE_TYPES_TYPE_BEHAVIOR_H

#include "core/BigIntOps.h"
#include "core/IContext.h"
#include "core/IType.h"
#include "core/Value.h"
#include "core/types/Array.h"
#include "core/types/Boolean.h"
#include "core/types/Function.h"
#include "core/types/Null.h"
#include "core/types/Number.h"
#include "core/types/PrimitiveWrapper.h"
#include "core/types/Proxy.h"
#include "core/types/String.h"
#include "unicode/Utf8.h"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace neo::core::detail {

// —— StringToNumber（ES2024 §7.1.4.1）——
// trim 空白后，"" → +0，"Infinity"/"+Infinity"/"-Infinity" → ±Infinity，
// 其余走 strtod 解析（"42"→42, "3.14"→3.14, "1e309"→Infinity, "x"→NaN）。
// 注意 JS 只认精确大小写的 "Infinity"（"infinity"/"INF" → NaN），
// 而 strtod 大小写不敏感会解析 "inf"/"infinity" → inf，故需特判拦截。
// JS WhiteSpace（ES2024 §11.2）：TAB/VT/FF/SP/NBSP/BOM + Unicode Zs + 行终止符。
inline bool isJsWhiteSpace(uint32_t cp) {
    switch (cp) {
        case 0x0009: case 0x000A: case 0x000B: case 0x000C: case 0x000D:
        case 0x0020: case 0x00A0: case 0x1680: case 0x2028: case 0x2029:
        case 0x202F: case 0x205F: case 0x3000: case 0xFEFF:
            return true;
        default:
            return cp >= 0x2000 && cp <= 0x200A;
    }
}

// 解析无符号非十进制整数字面量（0x/0o/0b 的 digits 部分）。
// 至少一位且全部合法，否则 NaN。
inline double parseRadixInteger(std::string_view digits, unsigned radix) {
    if (digits.empty()) return std::nan("");
    long double value = 0.0L;
    for (const char ch : digits) {
        unsigned d = 0;
        if (ch >= '0' && ch <= '9') d = static_cast<unsigned>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = static_cast<unsigned>(ch - 'a') + 10;
        else if (ch >= 'A' && ch <= 'F') d = static_cast<unsigned>(ch - 'A') + 10;
        else return std::nan("");
        if (d >= radix) return std::nan("");
        value = value * static_cast<long double>(radix) + static_cast<long double>(d);
    }
    return static_cast<double>(value);
}

// StrDecimalLiteral 文法校验（不含 Infinity，已在调用方特判）：
//   [+-] ( DecimalDigits [. DecimalDigits?] | . DecimalDigits ) [ExponentPart]
inline bool isValidDecimalLiteral(std::string_view t) {
    size_t i = 0;
    const size_t n = t.size();
    if (i < n && (t[i] == '+' || t[i] == '-')) ++i;
    bool digits = false;
    while (i < n && t[i] >= '0' && t[i] <= '9') { ++i; digits = true; }
    if (i < n && t[i] == '.') {
        ++i;
        while (i < n && t[i] >= '0' && t[i] <= '9') { ++i; digits = true; }
    }
    if (!digits) return false;
    if (i < n && (t[i] == 'e' || t[i] == 'E')) {
        ++i;
        if (i < n && (t[i] == '+' || t[i] == '-')) ++i;
        const size_t expStart = i;
        while (i < n && t[i] >= '0' && t[i] <= '9') ++i;
        if (i == expStart) return false;
    }
    return i == n;
}

inline double stringToNumber(const std::string& s) {
    // 按码点裁剪 JS WhiteSpace（含 NBSP/BOM/Unicode Zs）。
    size_t begin = 0;
    while (begin < s.size()) {
        size_t i = begin;
        uint32_t cp = 0;
        if (!unicode::decodeCodePoint(s, i, cp) || !isJsWhiteSpace(cp)) break;
        begin = i;
    }
    size_t end = begin;
    size_t scan = begin;
    while (scan < s.size()) {
        size_t i = scan;
        uint32_t cp = 0;
        if (!unicode::decodeCodePoint(s, i, cp)) {
            ++scan;
            end = scan;
            continue;
        }
        if (!isJsWhiteSpace(cp)) end = i;
        scan = i;
    }
    if (begin >= end) return 0.0;  // 空串或全空白 → +0
    const std::string_view t(s.data() + begin, end - begin);

    // Infinity 仅精确匹配（strtod 大小写不敏感会误判 "inf"/"INF"）。
    if (t == "Infinity") return std::numeric_limits<double>::infinity();
    if (t == "+Infinity") return std::numeric_limits<double>::infinity();
    if (t == "-Infinity") return -std::numeric_limits<double>::infinity();

    // 非十进制整数字面量：0x/0o/0b（不允许前导符号）。
    if (t.size() >= 2 && t[0] == '0') {
        switch (t[1]) {
            case 'x': case 'X': return parseRadixInteger(t.substr(2), 16);
            case 'o': case 'O': return parseRadixInteger(t.substr(2), 8);
            case 'b': case 'B': return parseRadixInteger(t.substr(2), 2);
            default: break;
        }
    }

    // 十进制：先按文法校验，再交给 strtod 做正确舍入
    // （strtod 会接受 0x/hex、inf/nan 等 JS 不接受的扩展，须前置拦截）。
    if (!isValidDecimalLiteral(t)) return std::nan("");
    const std::string tmp(t);
    return std::strtod(tmp.c_str(), nullptr);
}

// —— ToBoolean 转换（ES2024 §7.1.2）——
// undefined/null → false；±0/NaN → false，其余 number → true；"" → false，其余 string → true；
// symbol → true；对象（含包装对象/数组/函数）→ true。
inline bool toBoolean(Value* v) {
    switch (v->type()->kind()) {
        case TypeKind::Undefined:
        case TypeKind::Null:
            return false;
        case TypeKind::Boolean:
            return static_cast<BooleanData*>(v->data())->value;
        case TypeKind::Number: {
            double n = detail::numberValue(v);
            return n != 0.0 && !std::isnan(n);
        }
        case TypeKind::BigInt:
            return !bigIntValue(v).isZero();
        case TypeKind::String:
            return !static_cast<StringData*>(v->data())->value.empty();
        default:
            return true;  // symbol / object / function / array / wrapper
    }
}

// —— IsStrictlyEqual（ES2024 §7.2.16）——
// 类型必须相同；Number 的 NaN 不等、+0 == -0；对象/符号按 data 身份比较。
inline bool strictEquals(Value* a, Value* b) {
    TypeKind ak = a->type()->kind();
    if (ak != b->type()->kind()) return false;
    switch (ak) {
        case TypeKind::Undefined:
        case TypeKind::Null:
            return true;
        case TypeKind::Boolean:
            return static_cast<BooleanData*>(a->data())->value ==
                   static_cast<BooleanData*>(b->data())->value;
        case TypeKind::Number: {
            double x = detail::numberValue(a);
            double y = detail::numberValue(b);
            return x == y;  // NaN != NaN，+0 == -0
        }
        case TypeKind::BigInt:
            return bigIntValue(a) == bigIntValue(b);
        case TypeKind::String:
            return static_cast<StringData*>(a->data())->value ==
                   static_cast<StringData*>(b->data())->value;
        default:
            // 对象/函数/数组/symbol 等引用语义：data 身份相同才相等
            return a->data() == b->data();
    }
}

// —— SameValue（ES2024 §7.2.11）——
// 与 strictEquals 的差异：NaN 等于 NaN，+0 不等于 -0。
inline bool sameValue(Value* a, Value* b) {
    TypeKind ak = a->type()->kind();
    if (ak != b->type()->kind()) return false;
    if (ak == TypeKind::Number) {
        double x = detail::numberValue(a);
        double y = detail::numberValue(b);
        if (std::isnan(x) && std::isnan(y)) return true;
        if (x == 0.0 && y == 0.0) return std::signbit(x) == std::signbit(y);
        return x == y;
    }
    return strictEquals(a, b);
}

// —— ToPrimitive（ES2024 §7.1.1 / §7.1.1.1）——
// preferredType 缺省（Default）在 OrdinaryToPrimitive 中等价于 NUMBER，
// 仅 @@toPrimitive 的 hint 字符串区分 "default"。
enum class PreferredType { Default, Number, String };

// 是否为对象（可走 ToPrimitive/ToObject 的类型）。
// 判定下沉到 IType::hasObjectLayout()（各 Type 构造时声明），新增 exotic 对象类型
// 无需改这里。
inline bool isObjectKind(TypeKind k) {
    return kindHasObjectLayout(k);
}

// 结果是否为错误值（Exception/Fatal）
inline bool isErrorValue(Value* v) {
    TypeKind k = v->type()->kind();
    return k == TypeKind::Exception || k == TypeKind::Fatal;
}

// 是否为控制流信号值（Interrupt，ADR-046）。与 isErrorValue 互不包含：
// Interrupt 不是错误，不参与 try-catch；只在协程/VM 边界产生与消费。
inline bool isInterruptValue(Value* v) {
    return v != nullptr && v->type()->kind() == TypeKind::Interrupt;
}

// —— 规范错误异常（ADR-039）——
// 引擎内部报错统一走这里：按 ES2024 规定的错误类型创建 Error 对象，
// 再包进 Exception 通道（ADR-006）。避免各处硬编码 ErrorKind。
inline Value* errorOf(IContext* ctx, ErrorKind kind, const std::string& msg) {
    return ctx->createErrorException(kind, msg);
}

// TypeError：类型不符/不可调用/不可构造/不可写等（ES2024 §7.2.7 等）
inline Value* typeError(IContext* ctx, const std::string& msg) {
    return errorOf(ctx, ErrorKind::TypeError, msg);
}

// RangeError：数值越界（如数组长度）
inline Value* rangeError(IContext* ctx, const std::string& msg) {
    return errorOf(ctx, ErrorKind::RangeError, msg);
}

// ReferenceError：引用未定义的标识符
inline Value* referenceError(IContext* ctx, const std::string& msg) {
    return errorOf(ctx, ErrorKind::ReferenceError, msg);
}

// 是否为可调用值（Function 或指向可调用 target 的 Proxy）。
inline bool isCallable(Value* v) {
    if (v == nullptr) return false;
    TypeKind k = v->type()->kind();
    if (k == TypeKind::Function) return true;
    if (k == TypeKind::Proxy) {
        Value* target = proxyTarget(v);
        return target != nullptr && isCallable(target);
    }
    return false;
}

// IsConstructor(argument)（ES2024 §7.2.4）：
//   Function 由 FunctionData::constructible 显式标记；绑定函数在创建时继承
//   target 的可构造性（§10.4.1.3）；Proxy 继承 target 的可构造性。
inline bool isConstructor(Value* v) {
    if (v == nullptr) return false;
    TypeKind k = v->type()->kind();
    if (k == TypeKind::Proxy) {
        Value* target = proxyTarget(v);
        return target != nullptr && isConstructor(target);
    }
    if (k != TypeKind::Function) return false;
    return static_cast<FunctionData*>(v->data())->constructible;
}

// OrdinaryToPrimitive(O, hint)（ES2024 §7.1.1.1）：
// hint=String → 依次尝试 toString、valueOf；hint=Number → 依次尝试 valueOf、toString。
// 方法可调用则调用，结果非对象即返回；全部失败返回 Exception（TypeError）。
// 方法调用抛出的 Exception/Fatal 直接透传。
inline Value* ordinaryToPrimitive(IContext* ctx, Value* obj, PreferredType hint) {
    const char* names[2];
    if (hint == PreferredType::String) {
        names[0] = "toString";
        names[1] = "valueOf";
    } else {
        names[0] = "valueOf";
        names[1] = "toString";
    }
    for (const char* name : names) {
        Value* method = ctx->getProperty(obj, name);
        if (isErrorValue(method)) return method;
        if (!isCallable(method)) continue;
        Value* result = ctx->call(method, obj, 0, nullptr);
        if (isErrorValue(result)) return result;
        if (!isObjectKind(result->type()->kind())) return result;
    }
    return typeError(ctx, "Cannot convert object to primitive value");
}

// ToPrimitive(input, preferredType)（ES2024 §7.1.1）：
//   非对象原样返回；
//   对象先查 @@toPrimitive（可调用则以其结果为准，结果仍为对象则报错）；
//   否则 OrdinaryToPrimitive（缺省 hint 按 Number）。
inline Value* toPrimitive(IContext* ctx, Value* input,
                          PreferredType preferred = PreferredType::Default) {
    if (!isObjectKind(input->type()->kind())) return input;

    Value* exotic = ctx->getProperty(input, ctx->getWellKnownSymbol(WellKnownSymbol::ToPrimitive));
    if (isErrorValue(exotic)) return exotic;
    // @@toPrimitive 为 undefined/null 视作未定义（GetMethod 语义），继续回退。
    if (exotic->type()->kind() != TypeKind::Undefined &&
        exotic->type()->kind() != TypeKind::Null) {
        if (!isCallable(exotic)) {
            return typeError(ctx, "Symbol.toPrimitive is not a function");
        }
        const char* hint = preferred == PreferredType::String   ? "string"
                           : preferred == PreferredType::Number ? "number"
                                                                : "default";
        Value* argv[1] = {ctx->createString(hint)};
        Value* result = ctx->call(exotic, input, 1, argv);
        if (isErrorValue(result)) return result;
        if (isObjectKind(result->type()->kind())) {
            return typeError(ctx, "Cannot convert object to primitive value");
        }
        return result;
    }
    // 缺省 hint 等价于 NUMBER（ES2024 §7.1.1 step 1.c）
    return ordinaryToPrimitive(
        ctx, input, preferred == PreferredType::String ? PreferredType::String
                                                       : PreferredType::Number);
}

// —— ToNumber 转换（ES2024 §7.1.5）——
// undefined → NaN, null → +0, true → 1, false → 0, string → 解析。
// 仅处理原始值：Number 由 toNumberValue 直接返回，对象（Array/包装对象等）
// 已由 toNumberValue 走 ToPrimitive，不会到达这里。
inline double toNumber(Value* v) {
    switch (v->type()->kind()) {
        case TypeKind::Undefined: return std::nan("");
        case TypeKind::Null:      return 0.0;
        case TypeKind::Boolean:   return static_cast<BooleanData*>(v->data())->value ? 1.0 : 0.0;
        case TypeKind::String:    return stringToNumber(static_cast<StringData*>(v->data())->value);
        default: return std::nan("");  // Number 由调用方短路；Exception/Fatal 入口拦截
    }
}

// —— NumberToString（ES2024 §6.1.6.1.20）——
// 取最短可回读的十进制有效数字，再按规范阈值选择定点/指数形式：
//   k ≤ n ≤ 21 → 数字后补零；0 < n ≤ 21 → 小数点插在第 n 位；
//   -6 < n ≤ 0 → "0." + 补零 + 数字；否则 d.dddde±(n-1)。
inline std::string numberToString(double n) {
    if (std::isnan(n)) return "NaN";
    if (std::isinf(n)) return n > 0 ? "Infinity" : "-Infinity";
    if (n == 0.0) return "0";  // +0 和 -0 都 → "0"

    // 整数快路径：数组索引/计数等绝大多数是安全整数，直接整数格式化，
    // 避免走 scientific → stoi → 字符串重排的慢路径（属性键转换在热路径上）。
    if (std::trunc(n) == n && n >= -9007199254740992.0 &&
        n <= 9007199254740992.0) {
        char ibuf[32];
        std::to_chars_result ir =
            n < 0 ? std::to_chars(ibuf, ibuf + sizeof ibuf,
                                  static_cast<int64_t>(n))
                  : std::to_chars(ibuf, ibuf + sizeof ibuf,
                                  static_cast<uint64_t>(n));
        return std::string(ibuf, ir.ptr);
    }

    const bool negative = n < 0;
    // scientific 形式给出最短可回读的有效数字（如 "1.2345e-03"）。
    char buf[64];
    auto result = std::to_chars(buf, buf + sizeof buf, std::fabs(n),
                                std::chars_format::scientific);
    std::string sci(buf, result.ptr);
    const size_t epos = sci.find('e');
    const int exponent = std::stoi(sci.substr(epos + 1));

    std::string digits;
    for (size_t i = 0; i < epos; ++i) {
        if (sci[i] != '.') digits.push_back(sci[i]);
    }
    const int k = static_cast<int>(digits.size());
    const int point = exponent + 1;  // 值 = 0.digits × 10^point

    std::string out;
    if (k <= point && point <= 21) {
        out = digits + std::string(static_cast<size_t>(point - k), '0');
    } else if (0 < point && point <= 21) {
        out = digits.substr(0, static_cast<size_t>(point)) + "." +
              digits.substr(static_cast<size_t>(point));
    } else if (-6 < point && point <= 0) {
        out = "0." + std::string(static_cast<size_t>(-point), '0') + digits;
    } else {
        const int e = point - 1;
        out = digits.substr(0, 1);
        if (k > 1) out += "." + digits.substr(1);
        out += 'e';
        out += e >= 0 ? '+' : '-';
        out += std::to_string(std::abs(e));
    }
    return negative ? "-" + out : out;
}

// —— ToString 转换（ES2024 §7.1.14，无对象 ToPrimitive 退化）——
// 按 type 分派，返回字符串内容（不创建 Value，由调用方包装）。
// 注：Array 分支供 arrayToString 处理嵌套数组元素（[1,[2,3]] → "1,2,3"），
// 其余对象类型由 toStringValue 先走 ToPrimitive，不会到达这里。
inline std::string valueToString(Value* v) {
    switch (v->type()->kind()) {
        case TypeKind::Undefined: return "undefined";
        case TypeKind::Null:      return "null";
        case TypeKind::Boolean:   return static_cast<BooleanData*>(v->data())->value ? "true" : "false";
        case TypeKind::Number:    return numberToString(detail::numberValue(v));
        case TypeKind::BigInt:    return bigIntValue(v).toString();
        case TypeKind::String:    return static_cast<StringData*>(v->data())->value;
        case TypeKind::Array:     return arrayToString(static_cast<ArrayData*>(v->data()));
        default: return "";  // 包装对象走 ToPrimitive；Exception/Fatal 入口拦截
    }
}

// 把任意值渲染成人类可读描述（诊断 / 未处理拒绝上报用）。
// Error 对象走其 toString（"Name: message"），String 取内容，其余走 valueToString；
// 对象无字符串表示时退化为类型名（避免打印空串）。
inline std::string describeValue(IContext* ctx, Value* v) {
    if (v == nullptr) return "undefined";
    TypeKind k = v->type()->kind();
    if (k == TypeKind::Error) {
        Value* toString = ctx->getProperty(v, "toString");
        if (!isErrorValue(toString) && isCallable(toString)) {
            Value* s = ctx->call(toString, v, 0, nullptr);
            if (!isErrorValue(s) && s->type()->kind() == TypeKind::String) {
                return static_cast<StringData*>(s->data())->value;
            }
        }
    }
    if (k == TypeKind::String) return static_cast<StringData*>(v->data())->value;
    std::string s = valueToString(v);
    if (s.empty() && isObjectKind(k)) return std::string(v->type()->name());
    return s;
}

// —— 完整转换（返回 Value*，可携带 Exception/Fatal，ES2024 §7.1.4/§7.1.14/§7.1.19）——

// ToNumber(argument)（ES2024 §7.1.4）：
//   对象先 ToPrimitive(NUMBER)，再对原始值递归；Symbol 抛 TypeError。
inline Value* toNumberValue(IContext* ctx, Value* v) {
    TypeKind k = v->type()->kind();
    if (k == TypeKind::Number) return v;
    if (k == TypeKind::BigInt) {
        return typeError(ctx, "Cannot convert a BigInt value to a number");
    }
    if (k == TypeKind::Symbol) {
        return typeError(ctx, "Cannot convert a Symbol value to a number");
    }
    if (isObjectKind(k)) {
        Value* prim = toPrimitive(ctx, v, PreferredType::Number);
        if (isErrorValue(prim)) return prim;
        return toNumberValue(ctx, prim);
    }
    return ctx->createNumber(toNumber(v));
}

// ToNumeric(argument)（ES2024 §7.1.3）：对象先 ToPrimitive(NUMBER)，
// BigInt 原样返回，其余走 ToNumber。
inline Value* toNumericValue(IContext* ctx, Value* v) {
    TypeKind k = v->type()->kind();
    if (k == TypeKind::BigInt) return v;
    if (isObjectKind(k)) {
        Value* prim = toPrimitive(ctx, v, PreferredType::Number);
        if (isErrorValue(prim)) return prim;
        return toNumericValue(ctx, prim);
    }
    return toNumberValue(ctx, v);
}

// ToString(argument)（ES2024 §7.1.14）：
//   对象先 ToPrimitive(STRING)，再对原始值递归；Symbol 抛 TypeError。
inline Value* toStringValue(IContext* ctx, Value* v) {
    TypeKind k = v->type()->kind();
    if (k == TypeKind::String) return v;
    if (k == TypeKind::Symbol) {
        return typeError(ctx, "Cannot convert a Symbol value to a string");
    }
    if (isObjectKind(k)) {
        Value* prim = toPrimitive(ctx, v, PreferredType::String);
        if (isErrorValue(prim)) return prim;
        return toStringValue(ctx, prim);
    }
    return ctx->createString(valueToString(v));
}

// ToLength(argument)（ES2024 §7.1.20）：
//   ToIntegerOrInfinity 后截断到 [0, 2^53-1]，再转 uint32（数组/迭代器场景）。
// 成功返回 nullptr 并写入 out；失败返回 Exception/Fatal。
// 供 Array.prototype / 迭代器 / Array.from / TypedArray 等所有按 length 展开的路径复用。
inline Value* toLengthValue(IContext* ctx, Value* v, uint32_t& out) {
    Value* nv = toNumberValue(ctx, v);
    if (isErrorValue(nv)) return nv;
    double n = detail::numberValue(nv);
    if (n != n || n <= 0.0) n = 0.0;                 // NaN / 负数 → 0
    if (n > 4294967295.0) n = 4294967295.0;          // 上限 2^32-1（数组长度上限）
    out = static_cast<uint32_t>(n);
    return nullptr;
}

// 读 obj.length 并 ToLength（对象 → length 属性的常见组合，ES2024 §7.1.20）。
// 成功返回 nullptr 并写入 out；失败返回 Exception/Fatal。
inline Value* lengthOf(IContext* ctx, Value* obj, uint32_t& out) {
    Value* lenValue = ctx->getProperty(obj, "length");
    if (isErrorValue(lenValue)) return lenValue;
    return toLengthValue(ctx, lenValue, out);
}

// ToPropertyKey(argument)（ES2024 §7.1.19）：
//   先 ToPrimitive(STRING)；结果为 Symbol 则原样返回，否则 ToString。
// 返回的 Value* 可能是 Symbol（调用方据此分流到 symbols 容器）。
inline Value* toPropertyKeyValue(IContext* ctx, Value* v) {
    Value* key = toPrimitive(ctx, v, PreferredType::String);
    if (isErrorValue(key)) return key;
    if (key->type()->kind() == TypeKind::Symbol) return key;
    return toStringValue(ctx, key);
}

// Add(lVal, rVal)（ES2024 §13.15.3）：
//   两侧 ToPrimitive（缺省 hint）；任一为 string → 字符串拼接，否则数值相加。
inline Value* addValues(IContext* ctx, Value* l, Value* r) {
    Value* lp = toPrimitive(ctx, l);
    if (isErrorValue(lp)) return lp;
    Value* rp = toPrimitive(ctx, r);
    if (isErrorValue(rp)) return rp;
    if (lp->type()->kind() == TypeKind::String || rp->type()->kind() == TypeKind::String) {
        // 拼接前两侧都要 ToString：Symbol 在此抛 TypeError（ES2024 §7.1.14）
        Value* ls = toStringValue(ctx, lp);
        if (isErrorValue(ls)) return ls;
        Value* rs = toStringValue(ctx, rp);
        if (isErrorValue(rs)) return rs;
        // 拼接边界上的高/低代理合并为单一码点，保证字符串表示规范。
        std::string joined;
        unicode::appendCanonical(joined, valueToString(ls));
        unicode::appendCanonical(joined, valueToString(rs));
        // 运算符结果：不登记 scope，由 VM 立即压栈（栈引用保活）。
        return ctx->createEphemeralString(joined);
    }
    // 数值相加：两侧 ToNumeric（Symbol 在此抛 TypeError，ES2024 §7.1.4）
    Value* ln = toNumericValue(ctx, lp);
    if (isErrorValue(ln)) return ln;
    Value* rn = toNumericValue(ctx, rp);
    if (isErrorValue(rn)) return rn;
    const TypeKind lk = ln->type()->kind();
    const TypeKind rk = rn->type()->kind();
    if (lk == TypeKind::BigInt || rk == TypeKind::BigInt) {
        if (lk != rk) {
            return typeError(ctx,
                             "Cannot mix BigInt and other types, use explicit conversions");
        }
        return createBigIntValue(ctx, bigIntValue(ln) + bigIntValue(rn));
    }
    return ctx->createEphemeralNumber(
        detail::numberValue(ln) +
        detail::numberValue(rn));
}

// 数值二元运算（- * /，ES2024 §13.15.4 / §6.1.6.2）：
//   两侧 ToPrimitive(NUMBER) 后 ToNumeric，再按 op 计算。
//   BigInt 与 Number 混用抛 TypeError；BigInt 除零抛 RangeError。
// op 为 '-'、'*'、'/' 之一。
inline Value* numericOp(IContext* ctx, char op, Value* l, Value* r) {
    // 规范顺序：ToNumeric(lval) 完整求值后再 ToNumeric(rval)。
    // 不能先对两侧都做 ToPrimitive——否则左侧 ToNumeric 抛错前，右侧的
    // valueOf 已被调用（求值顺序可观测）。
    Value* ln = toNumericValue(ctx, l);
    if (isErrorValue(ln)) return ln;
    Value* rn = toNumericValue(ctx, r);
    if (isErrorValue(rn)) return rn;
    const TypeKind lk = ln->type()->kind();
    const TypeKind rk = rn->type()->kind();
    if (lk == TypeKind::BigInt || rk == TypeKind::BigInt) {
        if (lk != rk) {
            return typeError(ctx,
                             "Cannot mix BigInt and other types, use explicit conversions");
        }
        const neo::bigint::BigInt& a = bigIntValue(ln);
        const neo::bigint::BigInt& b = bigIntValue(rn);
        switch (op) {
            case '-': return createBigIntValue(ctx, a - b);
            case '*': return createBigIntValue(ctx, a * b);
            default:
                if (b.isZero()) return rangeError(ctx, "Division by zero");
                return createBigIntValue(ctx, a / b);
        }
    }
    double a = detail::numberValue(ln);
    double b = detail::numberValue(rn);
    switch (op) {
        case '-': return ctx->createEphemeralNumber(a - b);
        case '*': return ctx->createEphemeralNumber(a * b);
        default:  return ctx->createEphemeralNumber(a / b);
    }
}

// —— 迭代协议（ES2024 §7.4）——
// for-of / spread / 解构 / Array.from / Map/Set 构造 / yield* 全部走这三个原语。
// 本阶段只有数组迭代器，但接口按通用协议实现：任何带 @@iterator 的对象都可用。

// GetIterator(obj, sync)（ES2024 §7.4.2）：
//   取 obj[@@iterator] → 必须是函数 → 调用得到 iterator（须为对象）。
// 成功返回迭代器 Value；失败返回 Exception/Fatal。
inline Value* getIterator(IContext* ctx, Value* obj) {
    Value* method =
        ctx->getProperty(obj, ctx->getWellKnownSymbol(WellKnownSymbol::Iterator));
    if (isErrorValue(method)) return method;
    if (!isCallable(method)) {
        return typeError(ctx, "value is not iterable");
    }
    Value* iter = ctx->call(method, obj, 0, nullptr);
    if (isErrorValue(iter)) return iter;
    if (!isObjectKind(iter->type()->kind())) {
        return typeError(ctx, "iterator result is not an object");
    }
    return iter;
}

// 用同步迭代器创建 %AsyncFromSyncIterator%（定义在 AsyncFromSync.cpp）。
Value* createAsyncFromSyncIterator(IContext* ctx, Value* syncIterator);

// GetIterator(obj, async)（ES2024 §7.4.2）：优先 @@asyncIterator；缺失时回退
// 同步 @@iterator 并包成 AsyncFromSyncIterator（for await 允许同步可迭代对象）。
inline Value* getAsyncIterator(IContext* ctx, Value* obj) {
    Value* method = ctx->getProperty(
        obj, ctx->getWellKnownSymbol(WellKnownSymbol::AsyncIterator));
    if (isErrorValue(method)) return method;
    // GetMethod：undefined/null 视为缺失并回退同步迭代器；其他非可调用值
    // 直接抛 TypeError，不再读取 @@iterator（§7.3.10）。
    TypeKind methodKind = method->type()->kind();
    if (methodKind != TypeKind::Undefined && methodKind != TypeKind::Null) {
        if (!isCallable(method)) {
            return typeError(ctx, "[Symbol.asyncIterator] is not a function");
        }
        Value* iter = ctx->call(method, obj, 0, nullptr);
        if (isErrorValue(iter)) return iter;
        if (!isObjectKind(iter->type()->kind())) {
            return typeError(ctx, "iterator result is not an object");
        }
        return iter;
    }
    Value* syncIterator = getIterator(ctx, obj);
    if (isErrorValue(syncIterator)) return syncIterator;
    return createAsyncFromSyncIterator(ctx, syncIterator);
}

// IteratorNext(iterator, value)（ES2024 §7.4.3）：
//   调 iterator.next()，结果须为对象。成功返回结果对象；失败返回 Exception/Fatal。
inline Value* iteratorNext(IContext* ctx, Value* iterator) {
    Value* next = ctx->getProperty(iterator, "next");
    if (isErrorValue(next)) return next;
    if (!isCallable(next)) {
        return typeError(ctx, "iterator next is not a function");
    }
    Value* result = ctx->call(next, iterator, 0, nullptr);
    if (isErrorValue(result)) return result;
    if (!isObjectKind(result->type()->kind())) {
        return typeError(ctx, "iterator result is not an object");
    }
    return result;
}

// IteratorComplete(iterResult)（ES2024 §7.4.4）：ToBoolean(result.done)
inline bool iteratorComplete(IContext* ctx, Value* iterResult, Value*& err) {
    err = nullptr;
    Value* done = ctx->getProperty(iterResult, "done");
    if (isErrorValue(done)) {
        err = done;
        return true;
    }
    return toBoolean(done);
}

// IteratorValue(iterResult)（ES2024 §7.4.5）：result.value
inline Value* iteratorValue(IContext* ctx, Value* iterResult) {
    return ctx->getProperty(iterResult, "value");
}

// IteratorClose(iterator, completion)（ES2024 §7.4.6）：
//   调 iterator.return()（无 return 则忽略）；结果须为对象。
// completion 为已发生的异常时优先返回它（异常不被 return 覆盖）。
inline Value* iteratorClose(IContext* ctx, Value* iterator, Value* completion) {
    Value* ret = ctx->getProperty(iterator, "return");
    if (isErrorValue(ret)) return completion != nullptr ? completion : ret;
    if (ret->type()->kind() == TypeKind::Undefined || ret->type()->kind() == TypeKind::Null) {
        return completion;
    }
    if (!isCallable(ret)) {
        return completion != nullptr
                   ? completion
                   : typeError(ctx, "iterator return is not a function");
    }
    Value* r = ctx->call(ret, iterator, 0, nullptr);
    if (isErrorValue(r)) return completion != nullptr ? completion : r;
    if (!isObjectKind(r->type()->kind())) {
        return completion != nullptr
                   ? completion
                   : typeError(ctx, "iterator result is not an object");
    }
    return completion;
}

// AsyncIteratorClose(iterator)（ES2024 §7.4.7）：取 return 并调用。
// 无 return 时 result=undefined；否则 result 为 return() 的返回值（调用方负责
// Await）。成功返回 nullptr，失败返回错误值。
inline Value* asyncIteratorClose(IContext* ctx, Value* iterator,
                                 Value*& result) {
    result = nullptr;
    Value* ret = ctx->getProperty(iterator, "return");
    if (isErrorValue(ret)) return ret;
    if (ret->type()->kind() == TypeKind::Undefined ||
        ret->type()->kind() == TypeKind::Null) {
        result = ctx->createUndefined();
        return nullptr;
    }
    if (!isCallable(ret)) {
        return typeError(ctx, "iterator return is not a function");
    }
    Value* r = ctx->call(ret, iterator, 0, nullptr);
    if (isErrorValue(r)) return r;
    result = r;
    return nullptr;
}

// IterableToList(items)（ES2024 §7.4.2.1）：
//   取 @@iterator 并逐个 next 收集 value，直到 done。
// 成功返回 nullptr 并把元素写入 out；失败返回 Exception/Fatal。
// 异常路径按 §7.4.7 调 IteratorClose（completion 优先于 return 的错误）。
inline Value* iterableToList(IContext* ctx, Value* items, std::vector<Value*>& out) {
    Value* iterator = getIterator(ctx, items);
    if (isErrorValue(iterator)) return iterator;
    for (;;) {
        Value* result = iteratorNext(ctx, iterator);
        if (isErrorValue(result)) return iteratorClose(ctx, iterator, result);
        Value* err = nullptr;
        bool done = iteratorComplete(ctx, result, err);
        if (err != nullptr) return iteratorClose(ctx, iterator, err);
        if (done) return nullptr;
        Value* value = iteratorValue(ctx, result);
        if (isErrorValue(value)) return iteratorClose(ctx, iterator, value);
        out.push_back(value);
    }
}

// —— instanceof（ES2024 §13.10.2 / §7.3.21）——

// OrdinaryHasInstance(C, O)（ES2024 §7.3.21）：
//   1. C 不可调用 → false
//   2. C 是绑定函数 → 以 [[BoundTargetFunction]] 递归
//   3. O 非对象 → false
//   4. P = C.prototype，非对象 → TypeError
//   5. 沿 O 的原型链找 P
// 成功返回 Boolean；失败返回 Exception/Fatal。
inline Value* ordinaryHasInstance(IContext* ctx, Value* ctor, Value* obj) {
    if (!isCallable(ctor)) return ctx->createBoolean(false);

    // 绑定函数：以被绑定目标递归（§7.3.21 step 2）。
    // Proxy 没有 [[BoundTargetFunction]] 内部槽，直接走 prototype 查找。
    if (ctor->type()->kind() == TypeKind::Function) {
        auto* fd = static_cast<FunctionData*>(ctor->data());
        if (fd->boundTarget != nullptr) {
            return ordinaryHasInstance(ctx, fd->boundTarget, obj);
        }
    }

    if (!isObjectKind(obj->type()->kind())) return ctx->createBoolean(false);

    Value* proto = ctx->getProperty(ctor, "prototype");
    if (isErrorValue(proto)) return proto;
    if (!isObjectKind(proto->type()->kind())) {
        return typeError(ctx, "Function has non-object prototype in instanceof check");
    }

    // 逐跳 [[GetPrototypeOf]]：Proxy 等可抛错，错误须透传而非当作链终止。
    Value* cur = ctx->getPrototype(obj);
    while (true) {
        if (isErrorValue(cur)) return cur;
        if (cur == nullptr || !isObjectKind(cur->type()->kind())) break;
        // 原型跨域复制后 Value* 不同但共享 data，按对象身份比较 data（ADR-065 §4）。
        if (cur->data() == proto->data()) return ctx->createBoolean(true);
        cur = ctx->getPrototype(cur);
    }
    return ctx->createBoolean(false);
}

// InstanceofOperator(V, target)（ES2024 §13.10.2）：
//   1. target 非对象 → TypeError
//   2. 取 target[@@hasInstance]；存在则以其结果为准（ToBoolean）
//   3. 否则 target 须可调用 → OrdinaryHasInstance
// 成功返回 Boolean；失败返回 Exception/Fatal。
inline Value* instanceOf(IContext* ctx, Value* value, Value* target) {
    if (!isObjectKind(target->type()->kind())) {
        return typeError(ctx, "Right-hand side of 'instanceof' is not an object");
    }
    Value* handler =
        ctx->getProperty(target, ctx->getWellKnownSymbol(WellKnownSymbol::HasInstance));
    if (isErrorValue(handler)) return handler;
    if (handler->type()->kind() != TypeKind::Undefined &&
        handler->type()->kind() != TypeKind::Null) {
        if (!isCallable(handler)) {
            return typeError(ctx, "Symbol.hasInstance is not a function");
        }
        Value* r = ctx->call(handler, target, 1, &value);
        if (isErrorValue(r)) return r;
        return ctx->createBoolean(toBoolean(r));
    }
    if (!isCallable(target)) {
        return typeError(ctx, "Right-hand side of 'instanceof' is not callable");
    }
    return ordinaryHasInstance(ctx, target, value);
}

// —— 透传拦截（ADR-017 §4 Fatal 透传 + ADR-006 异常即值）——
// 行为方法入口检查右操作数 b：Fatal/Exception 时透传返回（左操作数 a 的分派已走对应 Type，
// 不会进入此函数）。Fatal 优先于 Exception。
inline Value* passthrough(Value* a, Value* b) {
    (void)a;  // a 非 Fatal/Exception（分派保证），仅查 b
    if (b->type()->kind() == TypeKind::Fatal)     return b;
    if (b->type()->kind() == TypeKind::Exception) return b;
    return nullptr;
}

// —— 非函数类型调用报错（ADR-022）——
// 非函数类型被调用时返回 Exception("<TypeName> is not a function")。
// 各基础类型的 call 统一走此辅助。self 是被调用的非函数 Value。
inline Value* notAFunction(IContext* ctx, Value* self) {
    std::string msg = std::string(self->type()->name()) + " is not a function";
    return typeError(ctx, msg);
}

// —— 非构造函数 new 报错（ADR-034）——
// 非函数类型被 new 时返回 Exception("<TypeName> is not a constructor")。
inline Value* notAConstructor(IContext* ctx, Value* self) {
    std::string msg = std::string(self->type()->name()) + " is not a constructor";
    return typeError(ctx, msg);
}

// —— 属性键转字符串（ToPropertyKey 的字符串部分，ES2024 §7.1.19）——
// 非 symbol 键转成字符串用于 properties 容器；symbol 由调用方分流到 symbols。
// Object/Function 作键需 ToPrimitive（暂未实现），返回空串（调用方自行处理）。
inline std::string keyToString(Value* key) {
    switch (key->type()->kind()) {
        case TypeKind::Undefined: return "undefined";
        case TypeKind::Null:      return "null";
        case TypeKind::Boolean:   return static_cast<BooleanData*>(key->data())->value ? "true" : "false";
        case TypeKind::Number:    return numberToString(detail::numberValue(key));
        case TypeKind::BigInt:    return bigIntValue(key).toString();
        case TypeKind::String:    return static_cast<StringData*>(key->data())->value;
        case TypeKind::Array:     return arrayToString(static_cast<ArrayData*>(key->data()));
        // 包装对象 ToPropertyKey：拆 [[PrimitiveValue]] 后递归（ES2024 §7.1.19）
        case TypeKind::PrimitiveWrapper:
            return keyToString(static_cast<PrimitiveWrapperData*>(key->data())->primitiveValue);
        default: return {};  // Symbol 走 symbols 容器；Exception/Fatal/Object 不可达
    }
}

// 属性键 → 字符串（ToPropertyKey 的字符串部分，ES2024 §7.1.19）。
// 成功返回 nullptr 并写入 out；失败返回 Exception/Fatal（对象键的 ToPrimitive 抛错等）。
// 调用方负责先分流 symbol 键（symbol 不进 properties 容器）。
inline Value* propertyKeyString(IContext* ctx, Value* key, std::string& out) {
    Value* k = toPropertyKeyValue(ctx, key);
    if (isErrorValue(k)) return k;
    out = keyToString(k);
    return nullptr;
}

// 字符串原始值的 length/索引读取快路径：命中直接返回结果，未命中返回 nullptr
// 走通用 ToObject 路径。避免为每次 `str[i]` 创建临时包装对象与属性键字符串。
// 索引/length 是 String exotic 的自有属性，命中时必然遮蔽原型链，语义等价。
inline Value* fastStringPrimitiveGet(IContext* ctx, Value* self, Value* key) {
    const std::string& s = static_cast<StringData*>(self->data())->value;
    bool wantLength = false;
    bool wantIndex = false;
    uint32_t index = 0;
    const TypeKind kk = key->type()->kind();
    if (kk == TypeKind::Number) {
        const double n = numberValue(key);
        // 仅处理 [0, 2^32-1) 的整数；其余（含 NaN/Infinity/负数）回落通用路径。
        if (!(n >= 0.0 && n <= 4294967294.0)) return nullptr;
        const uint32_t u = static_cast<uint32_t>(n);
        if (static_cast<double>(u) != n) return nullptr;
        wantIndex = true;
        index = u;
    } else if (kk == TypeKind::String) {
        const std::string& kv = static_cast<StringData*>(key->data())->value;
        if (kv == "length") {
            wantLength = true;
        } else if (parseArrayIndex(kv, index)) {
            wantIndex = true;
        } else {
            return nullptr;
        }
    } else {
        return nullptr;
    }

    size_t i = 0;
    uint32_t unitIndex = 0;
    while (i < s.size()) {
        size_t next = i;
        uint32_t cp = 0;
        if (!unicode::decodeCodePoint(s, next, cp)) {
            cp = static_cast<unsigned char>(s[i]);
            next = i + 1;
        }
        const uint32_t units = cp > 0xFFFF ? 2 : 1;
        if (wantIndex && index < unitIndex + units) {
            uint16_t unit;
            if (units == 2) {
                const uint32_t v = cp - 0x10000;
                unit = static_cast<uint16_t>(
                    index == unitIndex ? 0xD800 + (v >> 10) : 0xDC00 + (v & 0x3FF));
            } else {
                unit = static_cast<uint16_t>(cp);
            }
            std::string out;
            unicode::encodeCodePoint(unit, out);
            return ctx->createString(out);
        }
        unitIndex += units;
        i = next;
    }
    if (wantLength) return ctx->createNumber(static_cast<double>(unitIndex));
    // 索引越界：原型链上可能有同名属性，交回通用路径。
    return nullptr;
}

// —— 非对象类型属性操作（ADR-018）——
// 原始值的属性读取先 ToObject（ES2024 §7.1.18）——包装成临时对象后走对象查找，
// 使 "abc".length / (1).toString() 这类写法可用；写入/定义仍返回 Exception
// （严格模式下给原始值赋属性报错）。
// 注：Boolean/Number 的包装对象无自有属性，查找会落到各自 prototype。
inline Value* primitiveGetProperty(IContext* ctx, Value* self, Value* key) {
    // undefined/null 无法 ToObject（ES2024 §7.1.18）：属性读取抛 TypeError。
    TypeKind k = self->type()->kind();
    if (k == TypeKind::Undefined || k == TypeKind::Null) {
        return typeError(ctx, "Cannot read properties of " +
                                  std::string(self->type()->name()));
    }
    if (k == TypeKind::String) {
        if (Value* fast = fastStringPrimitiveGet(ctx, self, key)) return fast;
    }
    Value* wrapper = ctx->createPrimitiveWrapper(self);
    if (wrapper->type()->kind() == TypeKind::Exception) return wrapper;
    // wrapper 匿名：属性查找（字符串索引等）可能分配并触发 GC。
    PinGuard pinWrapper(wrapper);
    // receiver 保持原始值：严格模式访问器中的 this 不应被 ToObject。
    return ctx->getSuperPropertyFromBase(wrapper, key, self);
}

inline Value* primitiveSetProperty(IContext* ctx, Value* self, Value* key,
                                   Value* value) {
    // null/undefined 的 PutValue 恒抛 TypeError（§7.1.5），与严格性无关。
    const TypeKind kind = self->type()->kind();
    if (kind == TypeKind::Null || kind == TypeKind::Undefined) {
        std::string msg = "Cannot set property '" + keyToString(key) + "' of " +
                          std::string(self->type()->name());
        return typeError(ctx, msg);
    }
    // value == nullptr 是 defineProperty 的哨兵：原始值上不能定义自有属性。
    if (value == nullptr) {
        return typeError(ctx, "Cannot define property '" + keyToString(key) +
                                  "' of " + std::string(self->type()->name()));
    }
    // 其余原始值：PutValue 先 ToObject(base)，再以原始值为 receiver 执行 [[Set]]。
    // 这样原型链上的 setter / Proxy set trap 仍会被触发（§6.2.5.6）。
    Value* wrapper = ctx->createPrimitiveWrapper(self);
    if (wrapper->type()->kind() == TypeKind::Exception) return wrapper;
    PinGuard pinWrapper(wrapper);
    // setPropertyWithReceiver 已按严格性处理 [[Set]] 失败（sloppy 返回 RHS，
    // strict 抛 TypeError），成功时返回写入值；这里直接透传。
    return ctx->setSuperPropertyFromBase(wrapper, key, value, self);
}

// —— 非对象类型原型操作（ADR-018 §1）——
// 基础类型无原型：读取返回 undefined（与 getProperty 一致），设置返回 Exception。
inline Value* primitiveGetPrototype(IContext* ctx, Value* /*self*/) {
    return ctx->createUndefined();
}

inline Value* primitiveSetPrototype(IContext* ctx, Value* self, Value* /*proto*/) {
    std::string msg = "Cannot set prototype of " + std::string(self->type()->name());
    return typeError(ctx, msg);
}

}  // namespace neo::core::detail

#endif  // NEO_CORE_PRIVATE_TYPES_TYPE_BEHAVIOR_H
