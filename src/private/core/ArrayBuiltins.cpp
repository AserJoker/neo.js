// ArrayBuiltins.cpp - Array 构造函数与 Array.prototype 注册实现
//
// bootstrap 顺序（依赖 Object/Function 内建已就绪）：
//   1. Array.prototype（数组，原型 = Object.prototype）
//   2. setArrayPrototype —— 此后 createArray 自动挂链
//   3. Array 构造函数（替换自动生成的 prototype 属性为 Array.prototype）
//   4. 双向 constructor 引用
//   5. prototype 方法
//   6. 注册到 global
//
// 构造函数语义（ES2024 §23.1.1.1）：
//   Array()            → 空数组
//   new Array(n)       → 长度 n（n 为 0..2^32-1 的整数，否则 Exception）
//   new Array(a, b, c) → 元素数组
//
// 关联 ADR: 020（标准库组织）、018（对象模型 §6）、034（原型-构造函数）

#include "core/ArrayBuiltins.h"

#include "core/AsyncNative.h"
#include "core/ObjectBuiltins.h"
#include "core/IContext.h"
#include "core/IType.h"
#include "core/InterruptKind.h"
#include "core/Scope.h"
#include "core/Value.h"
#include "core/types/Array.h"
#include "core/types/Coroutine.h"
#include "core/types/Number.h"
#include "core/types/Proxy.h"
#include "core/types/String.h"
#include "core/types/TypeBehavior.h"
#include "unicode/Utf8.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace neo::core {

namespace {

// ToObject（ES2024 §7.1.18）：null/undefined 抛 TypeError，原始值装箱。
Value* toObject(IContext* ctx, Value* v, const char* method) {
    TypeKind k = v->type()->kind();
    if (k == TypeKind::Undefined || k == TypeKind::Null) {
        return detail::typeError(
            ctx, std::string("Array.prototype.") + method + " called on null or undefined");
    }
    if (detail::isObjectKind(k)) return v;
    return ctx->createPrimitiveWrapper(v);
}

// LengthOfArrayLike（ES2024 §7.3.20）：ToLength(Get(O, "length"))。
// 引擎数组长度上限为 2^32-1，超出按上限截断。
Value* lengthOfArrayLike(IContext* ctx, Value* obj, uint32_t& out) {
    Value* lenV = ctx->getProperty(obj, "length");
    if (detail::isErrorValue(lenV)) return lenV;
    Value* nv = detail::toNumberValue(ctx, lenV);
    if (detail::isErrorValue(nv)) return nv;
    double n = static_cast<NumberData*>(nv->data())->value;
    if (std::isnan(n) || n <= 0.0) {
        out = 0;
        return nullptr;
    }
    if (n >= static_cast<double>(kArrayMaxLength)) {
        out = kArrayMaxLength;
        return nullptr;
    }
    out = static_cast<uint32_t>(std::floor(n));
    return nullptr;
}

// LengthOfArrayLike 的完整值（不截断到 2^32-1）：concat 需按 §23.1.3.2
// 检查 n + len > 2^53-1，截断会漏掉溢出并造成超长循环。
Value* lengthOfArrayLikeFull(IContext* ctx, Value* obj, double& out) {
    Value* lenV = ctx->getProperty(obj, "length");
    if (detail::isErrorValue(lenV)) return lenV;
    Value* nv = detail::toNumberValue(ctx, lenV);
    if (detail::isErrorValue(nv)) return nv;
    double n = static_cast<NumberData*>(nv->data())->value;
    if (std::isnan(n) || n <= 0.0) {
        out = 0.0;
        return nullptr;
    }
    constexpr double kMaxSafeInteger = 9007199254740991.0;
    out = n > kMaxSafeInteger ? kMaxSafeInteger : std::floor(n);
    return nullptr;
}

Value* indexKey(IContext* ctx, uint32_t index) {
    return ctx->createIndexString(index);
}

// 索引键（支持到 2^53-1）：splice 的数组类对象长度可超过 2^32-1。
Value* indexKeyFromDouble(IContext* ctx, double index) {
    // [0, 2^32-1] 的整数索引走缓存路径（小索引共享 StringData）；
    // 其余（含非整数/超大值）仍按 numberToString 生成。
    if (index >= 0.0 && index <= 4294967295.0 && std::floor(index) == index) {
        return ctx->createIndexString(static_cast<uint32_t>(index));
    }
    return ctx->createString(detail::numberToString(index));
}

// ArrayCreate(length)（ES2024 §10.4.2.2）：length > 2^32-1 抛 RangeError。
Value* arrayCreateLength(IContext* ctx, double length) {
    if (!std::isfinite(length) || length < 0.0 ||
        length > static_cast<double>(kArrayMaxLength) ||
        std::floor(length) != length) {
        return detail::rangeError(ctx, "Invalid array length");
    }
    Value* arr = ctx->createArray();
    if (arr == ctx->oomValue()) return arr;
    if (length > 0.0) {
        static_cast<ArrayData*>(arr->data())->setLength(
            static_cast<uint32_t>(length));
    }
    return arr;
}

// DeletePropertyOrThrow：[[Delete]] 返回 false 时抛 TypeError。
Value* deletePropertyOrThrow(IContext* ctx, Value* obj, Value* key) {
    Value* r = ctx->deleteProperty(obj, key);
    if (detail::isErrorValue(r)) return r;
    if (!detail::toBoolean(r)) {
        return detail::typeError(ctx, "Cannot delete property");
    }
    return nullptr;
}

// ToIntegerOrInfinity（ES2024 §7.1.5），用于 slice/indexOf 的索引参数。
// 走完整 ToNumber（对象参数先 ToPrimitive），失败时写入 err 并返回 0。
double toIntegerOrInfinity(IContext* ctx, Value* v, Value*& err) {
    Value* nv = detail::toNumberValue(ctx, v);
    if (detail::isErrorValue(nv)) {
        err = nv;
        return 0.0;
    }
    double n = static_cast<NumberData*>(nv->data())->value;
    if (std::isnan(n) || n == 0.0) return 0.0;
    if (std::isinf(n)) return n;
    return std::trunc(n);
}

// 把相对索引（可负）归一化到 [0, len]（len 为完整 ToLength，最大 2^53-1）。
double clampIndexDouble(double idx, double len) {
    if (idx < 0.0) {
        double fromEnd = len + idx;
        return fromEnd <= 0.0 ? 0.0 : fromEnd;
    }
    return idx >= len ? len : idx;
}

// HasProperty 的布尔读取；失败返回错误值（定义见迭代方法区）。
Value* hasElement(IContext* ctx, Value* obj, Value* key, bool& out);

// ArraySpeciesCreate（定义见构造函数区）。
Value* arraySpeciesCreate(IContext* ctx, Value* original, double length);

// —— 构造函数 ——

Value* arrayCtor(IContext* ctx, Value* /*self*/, size_t argc, Value* argv[]) {
    if (argc == 0) return ctx->createArray();
    // 单参数且为 number → 长度
    if (argc == 1 && argv[0]->type()->kind() == TypeKind::Number) {
        double n = static_cast<NumberData*>(argv[0]->data())->value;
        if (!std::isfinite(n) || n < 0.0 || n > static_cast<double>(kArrayMaxLength) ||
            std::floor(n) != n) {
            return detail::rangeError(ctx, "Invalid array length");
        }
        Value* arr = ctx->createArray();
        if (arr == ctx->oomValue()) return arr;
        auto* d = static_cast<ArrayData*>(arr->data());
        d->setLength(static_cast<uint32_t>(n));
        return arr;
    }
    // 其余：元素数组
    Value* arr = ctx->createArray();
    if (arr == ctx->oomValue()) return arr;
    auto* d = static_cast<ArrayData*>(arr->data());
    for (size_t i = 0; i < argc; ++i) {
        d->setElement(static_cast<uint32_t>(i), argv[i]);
    }
    return arr;
}

// Array.isArray(v)
Value* arrayIsArray(IContext* ctx, Value* /*self*/, size_t argc, Value* argv[]) {
    if (argc == 0) return ctx->createBoolean(false);
    // IsArray（ES2024 §7.2.2）：Proxy 递归检查 target。
    Value* v = argv[0];
    while (v != nullptr && v->type()->kind() == TypeKind::Proxy) {
        // 已撤销的 Proxy：IsArray 抛 TypeError（§7.2.2）。
        if (proxyHandler(v) == nullptr) {
            return detail::typeError(ctx,
                                     "Cannot perform IsArray on a revoked proxy");
        }
        v = proxyTarget(v);
    }
    return ctx->createBoolean(v != nullptr && v->type()->kind() == TypeKind::Array);
}

// —— prototype 方法 ——

// push(...items)：追加元素，返回新长度（ES2024 §23.1.3.23）
Value* arrayPush(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "push");
    if (detail::isErrorValue(obj)) return obj;
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    if (len + static_cast<double>(argc) > 9007199254740991.0) {
        return detail::typeError(ctx, "Invalid array length");
    }
    for (size_t i = 0; i < argc; ++i) {
        Value* r = ctx->setProperty(
            obj, indexKeyFromDouble(ctx, len + static_cast<double>(i)), argv[i]);
        if (detail::isErrorValue(r)) return r;
    }
    double newLen = len + static_cast<double>(argc);
    Value* r = ctx->setProperty(obj, "length", ctx->createNumber(newLen));
    if (detail::isErrorValue(r)) return r;
    return ctx->createNumber(newLen);
}

// pop()：移除并返回最后一个元素；空数组返回 undefined（ES2024 §23.1.3.20）
Value* arrayPop(IContext* ctx, Value* self, size_t /*argc*/, Value* /*argv*/[]) {
    Value* obj = toObject(ctx, self, "pop");
    if (detail::isErrorValue(obj)) return obj;
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    if (len == 0.0) {
        Value* r = ctx->setProperty(obj, "length", ctx->createNumber(0));
        return detail::isErrorValue(r) ? r : ctx->createUndefined();
    }
    Value* key = indexKeyFromDouble(ctx, len - 1.0);
    Value* value = ctx->getProperty(obj, key);
    if (detail::isErrorValue(value)) return value;
    if (Value* err = deletePropertyOrThrow(ctx, obj, key)) return err;
    Value* r = ctx->setProperty(obj, "length", ctx->createNumber(len - 1.0));
    if (detail::isErrorValue(r)) return r;
    return value;
}

// shift()：移除并返回首元素（ES2024 §23.1.3.29）。
Value* arrayShift(IContext* ctx, Value* self, size_t /*argc*/, Value* /*argv*/[]) {
    Value* obj = toObject(ctx, self, "shift");
    if (detail::isErrorValue(obj)) return obj;
    // 完整 ToLength（2^53-1）：截断到 2^32-1 会漏掉近上限索引并造成超长循环。
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    if (len == 0.0) {
        Value* r = ctx->setProperty(obj, "length", ctx->createNumber(0));
        return detail::isErrorValue(r) ? r : ctx->createUndefined();
    }
    Value* first = ctx->getProperty(obj, indexKey(ctx, 0));
    if (detail::isErrorValue(first)) return first;
    for (double k = 1.0; k < len; k += 1.0) {
        Value* fromKey = indexKeyFromDouble(ctx, k);
        Value* toKey = indexKeyFromDouble(ctx, k - 1.0);
        Value* has = ctx->hasProperty(obj, fromKey);
        if (detail::isErrorValue(has)) return has;
        if (detail::toBoolean(has)) {
            Value* v = ctx->getProperty(obj, fromKey);
            if (detail::isErrorValue(v)) return v;
            Value* r = ctx->setProperty(obj, toKey, v);
            if (detail::isErrorValue(r)) return r;
        } else {
            if (Value* err = deletePropertyOrThrow(ctx, obj, toKey)) return err;
        }
    }
    if (Value* err = deletePropertyOrThrow(ctx, obj, indexKeyFromDouble(ctx, len - 1.0))) {
        return err;
    }
    Value* r = ctx->setProperty(obj, "length", ctx->createNumber(len - 1.0));
    if (detail::isErrorValue(r)) return r;
    return first;
}

// unshift(...items)：前插并返回新长度（ES2024 §23.1.3.34）。
Value* arrayUnshift(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "unshift");
    if (detail::isErrorValue(obj)) return obj;
    // 完整 ToLength（2^53-1）：截断到 2^32-1 会漏掉近上限索引并造成超长循环。
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    const double argCount = static_cast<double>(argc);
    if (argCount > 0.0) {
        // §23.1.3.34 step 4.a：len + argCount > 2^53-1 抛 TypeError。
        constexpr double kMaxSafeInteger = 9007199254740991.0;
        if (len + argCount > kMaxSafeInteger) {
            return detail::typeError(ctx, "Invalid array length");
        }
        for (double k = len; k > 0.0; k -= 1.0) {
            Value* fromKey = indexKeyFromDouble(ctx, k - 1.0);
            Value* toKey = indexKeyFromDouble(ctx, k + argCount - 1.0);
            Value* has = ctx->hasProperty(obj, fromKey);
            if (detail::isErrorValue(has)) return has;
            if (detail::toBoolean(has)) {
                Value* v = ctx->getProperty(obj, fromKey);
                if (detail::isErrorValue(v)) return v;
                Value* r = ctx->setProperty(obj, toKey, v);
                if (detail::isErrorValue(r)) return r;
            } else {
                if (Value* err = deletePropertyOrThrow(ctx, obj, toKey)) return err;
            }
        }
        for (size_t j = 0; j < argc; ++j) {
            Value* r = ctx->setProperty(obj, indexKeyFromDouble(ctx, static_cast<double>(j)),
                                        argv[j]);
            if (detail::isErrorValue(r)) return r;
        }
    }
    double newLen = len + argCount;
    Value* r = ctx->setProperty(obj, "length", ctx->createNumber(newLen));
    if (detail::isErrorValue(r)) return r;
    return ctx->createNumber(newLen);
}

// toLocaleString()：逐元素调用其 toLocaleString 后以 "," 连接（§23.1.3.32）。
Value* arrayToLocaleString(IContext* ctx, Value* self, size_t /*argc*/,
                           Value* /*argv*/[]) {
    Value* obj = toObject(ctx, self, "toLocaleString");
    if (detail::isErrorValue(obj)) return obj;
    uint32_t len = 0;
    if (Value* err = lengthOfArrayLike(ctx, obj, len)) return err;
    std::string out;
    for (uint32_t i = 0; i < len; ++i) {
        if (i > 0) out += ",";
        Value* v = ctx->getProperty(obj, indexKey(ctx, i));
        if (detail::isErrorValue(v)) return v;
        TypeKind k = v->type()->kind();
        if (k == TypeKind::Undefined || k == TypeKind::Null) continue;
        Value* fn = ctx->getProperty(v, "toLocaleString");
        if (detail::isErrorValue(fn)) return fn;
        if (!detail::isCallable(fn)) {
            return detail::typeError(ctx, "toLocaleString is not a function");
        }
        Value* s = ctx->call(fn, v, 0, nullptr);
        if (detail::isErrorValue(s)) return s;
        Value* str = ctx->toString(s);
        if (detail::isErrorValue(str)) return str;
        out += static_cast<StringData*>(str->data())->value;
    }
    return ctx->createString(out);
}

// join(separator)：默认 ","；空洞/null/undefined 元素按空串。
// 分隔符与元素都走 ToString（ES2024 §23.1.3.15），可触发用户 toString。
Value* arrayJoin(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "join");
    if (detail::isErrorValue(obj)) return obj;
    uint32_t len = 0;
    if (Value* err = lengthOfArrayLike(ctx, obj, len)) return err;
    std::string sep = ",";
    if (argc > 0 && argv[0]->type()->kind() != TypeKind::Undefined) {
        Value* s = detail::toStringValue(ctx, argv[0]);
        if (detail::isErrorValue(s)) return s;
        sep = detail::valueToString(s);
    }
    std::string result;
    for (uint32_t i = 0; i < len; ++i) {
        if (i > 0) result += sep;
        Value* v = ctx->getProperty(obj, indexKey(ctx, i));
        if (detail::isErrorValue(v)) return v;
        TypeKind k = v->type()->kind();
        if (k == TypeKind::Undefined || k == TypeKind::Null) continue;
        Value* s = detail::toStringValue(ctx, v);
        if (detail::isErrorValue(s)) return s;
        result += detail::valueToString(s);
    }
    return ctx->createString(result);
}

// toString()：Get(O, "join") 可调用则以 O 为 this 调用（ES2024 §23.1.3.36）
Value* arrayToStringFn(IContext* ctx, Value* self, size_t /*argc*/, Value* /*argv*/[]) {
    Value* obj = toObject(ctx, self, "toString");
    if (detail::isErrorValue(obj)) return obj;
    Value* join = ctx->getProperty(obj, "join");
    if (detail::isErrorValue(join)) return join;
    if (detail::isCallable(join)) return ctx->call(join, obj, 0, nullptr);
    // join 不可调用：直接调用 %Object.prototype.toString% 内在函数，
    // 而非读原型属性（用户可能已删除/改写它，§23.1.3.36 步骤 3）。
    return objectPrototypeToString(ctx, obj);
}

// slice(start, end)：浅拷贝区间到新数组（保留空洞，ES2024 §23.1.3.25）
Value* arraySlice(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "slice");
    if (detail::isErrorValue(obj)) return obj;
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    Value* err = nullptr;
    double start = 0.0;
    if (argc > 0) {
        double raw = toIntegerOrInfinity(ctx, argv[0], err);
        if (err != nullptr) return err;
        start = clampIndexDouble(raw, len);
    }
    double end = len;
    if (argc > 1 && argv[1]->type()->kind() != TypeKind::Undefined) {
        double raw = toIntegerOrInfinity(ctx, argv[1], err);
        if (err != nullptr) return err;
        end = clampIndexDouble(raw, len);
    }
    const double count = end > start ? end - start : 0.0;
    // ArraySpeciesCreate(O, count)：count > 2^32-1 时默认 ArrayCreate 抛
    // RangeError，避免对超长数组类对象逐元素循环。
    Value* result = arraySpeciesCreate(ctx, obj, count);
    if (detail::isErrorValue(result)) return result;
    for (double k = 0.0; k < count; k += 1.0) {
        Value* key = indexKeyFromDouble(ctx, start + k);
        Value* has = ctx->hasProperty(obj, key);
        if (detail::isErrorValue(has)) return has;
        if (!detail::toBoolean(has)) continue;
        Value* v = ctx->getProperty(obj, key);
        if (detail::isErrorValue(v)) return v;
        Value* r = ctx->defineProperty(result, indexKeyFromDouble(ctx, k), v, true,
                                       true, true);
        if (detail::isErrorValue(r)) return r;
    }
    Value* r = ctx->setProperty(result, "length", ctx->createNumber(count));
    return detail::isErrorValue(r) ? r : result;
}

// indexOf(searchElement, fromIndex)：严格相等，未找到返回 -1（ES2024 §23.1.3.13）
Value* arrayIndexOf(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "indexOf");
    if (detail::isErrorValue(obj)) return obj;
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    if (len == 0.0) return ctx->createNumber(-1.0);
    Value* target = argc > 0 ? argv[0] : ctx->createUndefined();
    double from = 0.0;
    if (argc > 1) {
        Value* err = nullptr;
        double raw = toIntegerOrInfinity(ctx, argv[1], err);
        if (err != nullptr) return err;
        if (std::isinf(raw) && raw > 0.0) return ctx->createNumber(-1.0);
        if (raw >= 0.0) {
            from = raw;
        } else {
            from = len + raw;
            if (from < 0.0) from = 0.0;
        }
        if (from >= len) return ctx->createNumber(-1.0);
    }
    for (double k = from; k < len; k += 1.0) {
        Value* key = indexKeyFromDouble(ctx, k);
        bool present = false;
        if (Value* e = hasElement(ctx, obj, key, present)) return e;
        if (!present) continue;
        Value* v = ctx->getProperty(obj, key);
        if (detail::isErrorValue(v)) return v;
        if (detail::strictEquals(v, target)) return ctx->createNumber(k);
    }
    return ctx->createNumber(-1.0);
}

// —— 迭代/查找/变换方法（ES2024 §23.1.3）——

// IsArray（§7.2.2）：Proxy 递归穿透 target。
bool isArrayValue(Value* v) {
    while (v != nullptr && v->type()->kind() == TypeKind::Proxy) {
        v = proxyTarget(v);
    }
    return v != nullptr && v->type()->kind() == TypeKind::Array;
}

Value* requireCallable(IContext* ctx, Value* cb, const char* method) {
    if (detail::isCallable(cb)) return nullptr;
    return detail::typeError(ctx, std::string("Array.prototype.") + method +
                                      " callback is not a function");
}

Value* argOrUndefined(IContext* ctx, size_t argc, Value* argv[], size_t i) {
    return i < argc ? argv[i] : ctx->createUndefined();
}

// HasProperty 的布尔读取；失败返回错误值。
Value* hasElement(IContext* ctx, Value* obj, Value* key, bool& out) {
    Value* h = ctx->hasProperty(obj, key);
    if (detail::isErrorValue(h)) return h;
    out = detail::toBoolean(h);
    return nullptr;
}

// CreateDataProperty（§7.3.3）：writable/enumerable/configurable 全 true。
// 成功返回 nullptr，失败返回错误值（便于遍历回调直接透传）。
Value* createData(IContext* ctx, Value* obj, Value* key, Value* value) {
    // Context::defineProperty 成功时返回被定义的值（可能是 undefined），
    // 失败已转成 TypeError；这里只需区分错误与成功。
    Value* r = ctx->defineProperty(obj, key, value, true, true, true);
    return detail::isErrorValue(r) ? r : nullptr;
}

// ArraySpeciesCreate（§23.1.3.1）：子类构造器可覆盖返回类型。
Value* arraySpeciesCreate(IContext* ctx, Value* original, double length) {
    // IsArray 为 false：直接 ArrayCreate(length)（含 RangeError 检查）。
    if (!isArrayValue(original)) return arrayCreateLength(ctx, length);
    Value* ctor = ctx->getProperty(original, "constructor");
    if (detail::isErrorValue(ctor)) return ctor;
    if (detail::isObjectKind(ctor->type()->kind())) {
        Value* species =
            ctx->getProperty(ctor, ctx->getWellKnownSymbol(WellKnownSymbol::Species));
        if (detail::isErrorValue(species)) return species;
        TypeKind sk = species->type()->kind();
        ctor = (sk == TypeKind::Undefined || sk == TypeKind::Null)
                   ? ctx->createUndefined()
                   : species;
    }
    if (ctor->type()->kind() == TypeKind::Undefined) {
        return arrayCreateLength(ctx, length);
    }
    if (!detail::isCallable(ctor)) {
        return detail::typeError(ctx, "Array species constructor is not a constructor");
    }
    Value* arrayCtor = ctx->global()->lookup("Array");
    if (ctor == arrayCtor) return arrayCreateLength(ctx, length);
    Value* len = ctx->createNumber(length);
    PinGuard pinLen(len);
    return ctx->construct(ctor, 1, &len);
}

// 回调驱动的遍历：visitor 返回 nullptr 表示继续，返回其他值表示提前返回。
template <typename Visitor>
Value* iterateArrayLike(IContext* ctx, Value* obj, uint32_t len, bool skipHoles,
                        Visitor&& visitor) {
    // 仅当原型链上不可能有索引属性时，才用「自有元素」快路径。
    bool fastArray = obj->type()->kind() == TypeKind::Array;
    if (fastArray) {
        Value* proto = obj->type()->getPrototype(ctx, obj);
        if (detail::isErrorValue(proto)) return proto;
        if (proto != nullptr &&
            !(proto->type()->kind() == TypeKind::Array &&
              static_cast<ArrayData*>(proto->data())->elements.empty())) {
            fastArray = false;
        }
    }
    for (uint32_t k = 0; k < len; ++k) {
        Value* key = nullptr;
        // 索引键是朝生暮死的表达式临时值：不登记 execScope，仅在本轮遍历
        // 期间由 PinGuard 钉住（getProperty / hasElement 可能触发 GC）。
        PinGuard keyPin;
        if (skipHoles) {
            bool present = false;
            if (fastArray) {
                // 稀疏数组空洞直接查内部表，避免每轮分配索引字符串。
                present = static_cast<ArrayData*>(obj->data())->hasElement(k);
            }
            // 自有元素缺失（空洞或被回调删除）时仍须走完整 HasProperty：
            // 原型链上的索引属性（可能在本轮回调期间新增）同样算 present。
            if (!present) {
                key = ctx->createEphemeralString(std::to_string(k));
                keyPin.reset(key);
                if (Value* err = hasElement(ctx, obj, key, present)) return err;
            }
            if (!present) continue;
        }
        if (key == nullptr) {
            key = ctx->createEphemeralString(std::to_string(k));
            keyPin.reset(key);
        }
        Value* value = ctx->getProperty(obj, key);
        if (detail::isErrorValue(value)) return value;
        Value* r = visitor(k, value);
        if (r != nullptr) return r;
    }
    return nullptr;
}

Value* arrayForEach(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "forEach");
    if (detail::isErrorValue(obj)) return obj;
    Value* cb = argOrUndefined(ctx, argc, argv, 0);
    Value* thisArg = argOrUndefined(ctx, argc, argv, 1);
    // §23.1.3.13 步骤 2-3：先 LengthOfArrayLike，再 IsCallable。
    uint32_t len = 0;
    if (Value* err = lengthOfArrayLike(ctx, obj, len)) return err;
    if (Value* err = requireCallable(ctx, cb, "forEach")) return err;
    Value* err = iterateArrayLike(ctx, obj, len, true, [&](uint32_t k, Value* v) -> Value* {
        Value* index = ctx->createEphemeralNumber(static_cast<double>(k));
        PinGuard indexPin(index);
        Value* callArgs[3] = {v, index, obj};
        Value* r = ctx->call(cb, thisArg, 3, callArgs);
        return detail::isErrorValue(r) ? r : nullptr;
    });
    return err != nullptr ? err : ctx->createUndefined();
}

Value* arrayMap(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "map");
    if (detail::isErrorValue(obj)) return obj;
    Value* cb = argOrUndefined(ctx, argc, argv, 0);
    Value* thisArg = argOrUndefined(ctx, argc, argv, 1);
    // §23.1.3.19 步骤 2-4：先 LengthOfArrayLike，再 IsCallable，再 SpeciesCreate。
    // 用完整 ToLength（2^53-1）：ArraySpeciesCreate 对超过 2^32-1 的长度
    // 抛 RangeError，不能先截断到 2^32-1 再进入超长循环。
    double lenD = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, lenD)) return err;
    if (Value* err = requireCallable(ctx, cb, "map")) return err;
    Value* result = arraySpeciesCreate(ctx, obj, lenD);
    if (detail::isErrorValue(result)) return result;
    const uint32_t len = static_cast<uint32_t>(lenD);
    Value* err = iterateArrayLike(ctx, obj, len, true, [&](uint32_t k, Value* v) -> Value* {
        Value* index = ctx->createEphemeralNumber(static_cast<double>(k));
        PinGuard indexPin(index);
        Value* callArgs[3] = {v, index, obj};
        Value* mapped = ctx->call(cb, thisArg, 3, callArgs);
        if (detail::isErrorValue(mapped)) return mapped;
        return createData(ctx, result, indexKey(ctx, k), mapped);
    });
    return err != nullptr ? err : result;
}

Value* arrayFilter(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "filter");
    if (detail::isErrorValue(obj)) return obj;
    Value* cb = argOrUndefined(ctx, argc, argv, 0);
    Value* thisArg = argOrUndefined(ctx, argc, argv, 1);
    // §23.1.3.8 步骤 2-4：先 LengthOfArrayLike，再 IsCallable，再 SpeciesCreate。
    uint32_t len = 0;
    if (Value* err = lengthOfArrayLike(ctx, obj, len)) return err;
    if (Value* err = requireCallable(ctx, cb, "filter")) return err;
    Value* result = arraySpeciesCreate(ctx, obj, 0);
    if (detail::isErrorValue(result)) return result;
    uint32_t to = 0;
    Value* err = iterateArrayLike(ctx, obj, len, true, [&](uint32_t k, Value* v) -> Value* {
        Value* index = ctx->createEphemeralNumber(static_cast<double>(k));
        PinGuard indexPin(index);
        Value* callArgs[3] = {v, index, obj};
        Value* selected = ctx->call(cb, thisArg, 3, callArgs);
        if (detail::isErrorValue(selected)) return selected;
        if (!detail::toBoolean(selected)) return nullptr;
        Value* r = createData(ctx, result, indexKey(ctx, to), v);
        if (r != nullptr) return r;
        ++to;
        return nullptr;
    });
    return err != nullptr ? err : result;
}

Value* arraySome(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "some");
    if (detail::isErrorValue(obj)) return obj;
    Value* cb = argOrUndefined(ctx, argc, argv, 0);
    Value* thisArg = argOrUndefined(ctx, argc, argv, 1);
    // §23.1.3.30 步骤 2-3：先 LengthOfArrayLike，再 IsCallable。
    uint32_t len = 0;
    if (Value* err = lengthOfArrayLike(ctx, obj, len)) return err;
    if (Value* err = requireCallable(ctx, cb, "some")) return err;
    Value* err = iterateArrayLike(ctx, obj, len, true, [&](uint32_t k, Value* v) -> Value* {
        Value* index = ctx->createEphemeralNumber(static_cast<double>(k));
        PinGuard indexPin(index);
        Value* callArgs[3] = {v, index, obj};
        Value* r = ctx->call(cb, thisArg, 3, callArgs);
        if (detail::isErrorValue(r)) return r;
        return detail::toBoolean(r) ? ctx->createBoolean(true) : nullptr;
    });
    if (err != nullptr) return err;
    return ctx->createBoolean(false);
}

Value* arrayEvery(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "every");
    if (detail::isErrorValue(obj)) return obj;
    Value* cb = argOrUndefined(ctx, argc, argv, 0);
    Value* thisArg = argOrUndefined(ctx, argc, argv, 1);
    // §23.1.3.5 步骤 2-3：先 LengthOfArrayLike，再 IsCallable。
    uint32_t len = 0;
    if (Value* err = lengthOfArrayLike(ctx, obj, len)) return err;
    if (Value* err = requireCallable(ctx, cb, "every")) return err;
    Value* err = iterateArrayLike(ctx, obj, len, true, [&](uint32_t k, Value* v) -> Value* {
        Value* index = ctx->createEphemeralNumber(static_cast<double>(k));
        PinGuard indexPin(index);
        Value* callArgs[3] = {v, index, obj};
        Value* r = ctx->call(cb, thisArg, 3, callArgs);
        if (detail::isErrorValue(r)) return r;
        return detail::toBoolean(r) ? nullptr : ctx->createBoolean(false);
    });
    if (err != nullptr) return err;
    return ctx->createBoolean(true);
}

Value* arrayFindImpl(IContext* ctx, Value* self, size_t argc, Value* argv[],
                     bool fromEnd, bool returnIndex) {
    const char* method = fromEnd ? (returnIndex ? "findLastIndex" : "findLast")
                                 : (returnIndex ? "findIndex" : "find");
    Value* obj = toObject(ctx, self, method);
    if (detail::isErrorValue(obj)) return obj;
    Value* cb = argOrUndefined(ctx, argc, argv, 0);
    Value* thisArg = argOrUndefined(ctx, argc, argv, 1);
    // §23.1.3.10 步骤 2-3：先 LengthOfArrayLike，再 IsCallable。
    // 完整 ToLength（2^53-1）：findLast 从末尾开始，截断会漏掉近上限索引。
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    if (Value* err = requireCallable(ctx, cb, method)) return err;
    if (len == 0.0) return returnIndex ? ctx->createNumber(-1.0) : ctx->createUndefined();
    for (double step = 0.0; step < len; step += 1.0) {
        double k = fromEnd ? len - 1.0 - step : step;
        Value* v = ctx->getProperty(obj, indexKeyFromDouble(ctx, k));
        if (detail::isErrorValue(v)) return v;
        Value* index = ctx->createEphemeralNumber(static_cast<double>(k));
        PinGuard indexPin(index);
        Value* callArgs[3] = {v, index, obj};
        Value* r = ctx->call(cb, thisArg, 3, callArgs);
        if (detail::isErrorValue(r)) return r;
        if (!detail::toBoolean(r)) continue;
        return returnIndex ? ctx->createNumber(static_cast<double>(k)) : v;
    }
    return returnIndex ? ctx->createNumber(-1.0) : ctx->createUndefined();
}

Value* arrayFind(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    return arrayFindImpl(ctx, self, argc, argv, false, false);
}
Value* arrayFindIndex(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    return arrayFindImpl(ctx, self, argc, argv, false, true);
}
Value* arrayFindLast(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    return arrayFindImpl(ctx, self, argc, argv, true, false);
}
Value* arrayFindLastIndex(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    return arrayFindImpl(ctx, self, argc, argv, true, true);
}

Value* arrayReduceImpl(IContext* ctx, Value* self, size_t argc, Value* argv[],
                       bool fromEnd) {
    Value* obj = toObject(ctx, self, fromEnd ? "reduceRight" : "reduce");
    if (detail::isErrorValue(obj)) return obj;
    Value* cb = argOrUndefined(ctx, argc, argv, 0);
    // §23.1.3.24 步骤 2-3：先 LengthOfArrayLike，再 IsCallable。
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    if (Value* err = requireCallable(ctx, cb, fromEnd ? "reduceRight" : "reduce")) {
        return err;
    }

    double step = 0.0;
    Value* accumulator = nullptr;
    if (argc > 1) {
        accumulator = argv[1];
    } else {
        bool found = false;
        for (; step < len; step += 1.0) {
            double k = fromEnd ? len - 1.0 - step : step;
            Value* key = indexKeyFromDouble(ctx, k);
            bool present = false;
            if (Value* err = hasElement(ctx, obj, key, present)) return err;
            if (!present) continue;
            accumulator = ctx->getProperty(obj, key);
            if (detail::isErrorValue(accumulator)) return accumulator;
            found = true;
            step += 1.0;
            break;
        }
        if (!found) {
            return detail::typeError(ctx, "Reduce of empty array with no initial value");
        }
    }

    for (; step < len; step += 1.0) {
        double k = fromEnd ? len - 1.0 - step : step;
        Value* key = indexKeyFromDouble(ctx, k);
        bool present = false;
        if (Value* err = hasElement(ctx, obj, key, present)) return err;
        if (!present) continue;
        Value* v = ctx->getProperty(obj, key);
        if (detail::isErrorValue(v)) return v;
        Value* index = ctx->createEphemeralNumber(k);
        PinGuard indexPin(index);
        Value* callArgs[4] = {accumulator, v, index, obj};
        accumulator = ctx->call(cb, ctx->createUndefined(), 4, callArgs);
        if (detail::isErrorValue(accumulator)) return accumulator;
    }
    return accumulator;
}

Value* arrayReduce(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    return arrayReduceImpl(ctx, self, argc, argv, false);
}
Value* arrayReduceRight(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    return arrayReduceImpl(ctx, self, argc, argv, true);
}

// SameValueZero（§7.2.11）：=== 且 NaN 等于 NaN。
bool sameValueZero(IContext* ctx, Value* a, Value* b) {
    (void)ctx;
    if (a->type()->kind() == TypeKind::Number && b->type()->kind() == TypeKind::Number) {
        double x = static_cast<NumberData*>(a->data())->value;
        double y = static_cast<NumberData*>(b->data())->value;
        if (std::isnan(x) && std::isnan(y)) return true;
    }
    return detail::strictEquals(a, b);
}

Value* arrayIncludes(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "includes");
    if (detail::isErrorValue(obj)) return obj;
    // 完整 ToLength（2^53-1）：fromIndex 可达 2^53-2，截断会漏掉近上限索引。
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    if (len == 0.0) return ctx->createBoolean(false);
    Value* err = nullptr;
    double raw = argc > 1 ? toIntegerOrInfinity(ctx, argv[1], err) : 0.0;
    if (err != nullptr) return err;
    if (raw >= len) return ctx->createBoolean(false);
    double from = clampIndexDouble(raw, len);
    Value* target = argOrUndefined(ctx, argc, argv, 0);
    for (double k = from; k < len; k += 1.0) {
        Value* v = ctx->getProperty(obj, indexKeyFromDouble(ctx, k));
        if (detail::isErrorValue(v)) return v;
        if (sameValueZero(ctx, v, target)) return ctx->createBoolean(true);
    }
    return ctx->createBoolean(false);
}

Value* arrayLastIndexOf(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "lastIndexOf");
    if (detail::isErrorValue(obj)) return obj;
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    if (len == 0.0) return ctx->createNumber(-1.0);
    Value* err = nullptr;
    double raw = argc > 1 ? toIntegerOrInfinity(ctx, argv[1], err) : len - 1.0;
    if (err != nullptr) return err;
    double from = raw >= 0.0 ? std::min(raw, len - 1.0) : len + raw;
    if (from < 0.0) return ctx->createNumber(-1.0);
    Value* target = argc > 0 ? argv[0] : ctx->createUndefined();
    for (double k = from; k >= 0.0; k -= 1.0) {
        Value* key = indexKeyFromDouble(ctx, k);
        bool present = false;
        if (Value* e = hasElement(ctx, obj, key, present)) return e;
        if (!present) continue;
        Value* v = ctx->getProperty(obj, key);
        if (detail::isErrorValue(v)) return v;
        if (detail::strictEquals(v, target)) return ctx->createNumber(k);
    }
    return ctx->createNumber(-1.0);
}

// concat(...items)：展开数组/@@isConcatSpreadable，保留空洞。
Value* arrayConcat(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "concat");
    if (detail::isErrorValue(obj)) return obj;
    Value* result = arraySpeciesCreate(ctx, obj, 0);
    if (detail::isErrorValue(result)) return result;
    uint32_t n = 0;

    auto appendSpreadable = [&](Value* item) -> Value* {
        double lenD = 0.0;
        if (Value* err = lengthOfArrayLikeFull(ctx, item, lenD)) return err;
        if (static_cast<double>(n) + lenD > 9007199254740991.0) {
            return detail::typeError(ctx, "Invalid array length");
        }
        uint32_t len = lenD > static_cast<double>(kArrayMaxLength)
                           ? kArrayMaxLength
                           : static_cast<uint32_t>(lenD);
        for (uint32_t k = 0; k < len; ++k) {
            Value* key = indexKey(ctx, k);
            bool present = false;
            if (Value* err = hasElement(ctx, item, key, present)) return err;
            if (!present) {
                ++n;
                continue;
            }
            Value* v = ctx->getProperty(item, key);
            if (detail::isErrorValue(v)) return v;
            // v 是匿名读取结果：随后 indexKey 分配可能触发 GC，须先钉住。
            PinGuard pinV(v);
            if (Value* err = createData(ctx, result, indexKey(ctx, n), v)) return err;
            ++n;
        }
        return nullptr;
    };

    // IsConcatSpreadable（§23.1.3.1.1）：非对象恒 false；对象先读
    // @@isConcatSpreadable，非 undefined 时以 ToBoolean 为准，否则回退 IsArray。
    auto appendOne = [&](Value* item) -> Value* {
        bool spreadable = false;
        if (detail::isObjectKind(item->type()->kind())) {
            Value* flag = ctx->getProperty(
                item, ctx->getWellKnownSymbol(WellKnownSymbol::IsConcatSpreadable));
            if (detail::isErrorValue(flag)) return flag;
            if (flag->type()->kind() != TypeKind::Undefined) {
                spreadable = detail::toBoolean(flag);
            } else {
                spreadable = isArrayValue(item);
            }
        }
        if (spreadable) return appendSpreadable(item);
        if (Value* err = createData(ctx, result, indexKey(ctx, n), item)) return err;
        ++n;
        return nullptr;
    };

    if (Value* err = appendOne(obj)) return err;
    for (size_t i = 0; i < argc; ++i) {
        if (Value* err = appendOne(argv[i])) return err;
    }
    Value* r = ctx->setProperty(result, "length", ctx->createNumber(static_cast<double>(n)));
    return detail::isErrorValue(r) ? r : result;
}

// splice(start, deleteCount, ...items)（ES2024 §23.1.3.29）
// 长度与索引按 ToLength 的 2^53-1 上限处理：数组类对象可超过 2^32-1，
// 只有实际创建数组时（ArrayCreate）才检查 2^32-1 并抛 RangeError。
Value* arraySplice(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "splice");
    if (detail::isErrorValue(obj)) return obj;
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    Value* err = nullptr;
    double rawStart = argc > 0 ? toIntegerOrInfinity(ctx, argv[0], err) : 0.0;
    if (err != nullptr) return err;
    double start = 0.0;
    if (rawStart < 0.0) {
        start = len + rawStart;
        if (start < 0.0) start = 0.0;
    } else {
        start = rawStart < len ? rawStart : len;
    }

    double deleteCount = 0.0;
    if (argc == 1) {
        deleteCount = len - start;
    } else if (argc >= 2) {
        double rawDelete = toIntegerOrInfinity(ctx, argv[1], err);
        if (err != nullptr) return err;
        if (rawDelete <= 0.0) {
            deleteCount = 0.0;
        } else if (rawDelete >= len - start) {
            deleteCount = len - start;
        } else {
            deleteCount = rawDelete;
        }
    }
    double itemCount = argc > 2 ? static_cast<double>(argc - 2) : 0.0;

    // §23.1.3.29 step 8：新长度超过整数上限抛 TypeError。
    if (len + itemCount - deleteCount > 9007199254740991.0) {
        return detail::typeError(ctx, "Invalid array length");
    }

    Value* removed = arraySpeciesCreate(ctx, obj, deleteCount);
    if (detail::isErrorValue(removed)) return removed;
    for (double k = 0.0; k < deleteCount; k += 1.0) {
        Value* key = indexKeyFromDouble(ctx, start + k);
        bool present = false;
        if (Value* e = hasElement(ctx, obj, key, present)) return e;
        if (!present) continue;
        Value* v = ctx->getProperty(obj, key);
        if (detail::isErrorValue(v)) return v;
        if (Value* e = createData(ctx, removed, indexKeyFromDouble(ctx, k), v)) {
            return e;
        }
    }
    Value* r = ctx->setProperty(removed, "length", ctx->createNumber(deleteCount));
    if (detail::isErrorValue(r)) return r;

    if (itemCount < deleteCount) {
        for (double k = start; k < len - deleteCount; k += 1.0) {
            Value* from = indexKeyFromDouble(ctx, k + deleteCount);
            Value* to = indexKeyFromDouble(ctx, k + itemCount);
            bool present = false;
            if (Value* e = hasElement(ctx, obj, from, present)) return e;
            if (present) {
                Value* v = ctx->getProperty(obj, from);
                if (detail::isErrorValue(v)) return v;
                if (Value* e = createData(ctx, obj, to, v)) return e;
            } else {
                if (Value* e = deletePropertyOrThrow(ctx, obj, to)) return e;
            }
        }
        for (double k = len; k > len - deleteCount + itemCount; k -= 1.0) {
            if (Value* e = deletePropertyOrThrow(ctx, obj, indexKeyFromDouble(ctx, k - 1.0))) {
                return e;
            }
        }
    } else if (itemCount > deleteCount) {
        for (double k = len - deleteCount; k > start; k -= 1.0) {
            Value* from = indexKeyFromDouble(ctx, k + deleteCount - 1.0);
            Value* to = indexKeyFromDouble(ctx, k + itemCount - 1.0);
            bool present = false;
            if (Value* e = hasElement(ctx, obj, from, present)) return e;
            if (present) {
                Value* v = ctx->getProperty(obj, from);
                if (detail::isErrorValue(v)) return v;
                if (Value* e = createData(ctx, obj, to, v)) return e;
            } else {
                if (Value* e = deletePropertyOrThrow(ctx, obj, to)) return e;
            }
        }
    }
    for (double i = 0.0; i < itemCount; i += 1.0) {
        if (Value* e = createData(ctx, obj, indexKeyFromDouble(ctx, start + i),
                                  argv[2 + static_cast<size_t>(i)])) {
            return e;
        }
    }
    double newLen = len - deleteCount + itemCount;
    r = ctx->setProperty(obj, "length", ctx->createNumber(newLen));
    return detail::isErrorValue(r) ? r : removed;
}

// reverse()：原地反转，保留空洞（ES2024 §23.1.3.24）
Value* arrayReverse(IContext* ctx, Value* self, size_t /*argc*/, Value* /*argv*/[]) {
    Value* obj = toObject(ctx, self, "reverse");
    if (detail::isErrorValue(obj)) return obj;
    // 完整 ToLength（2^53-1）：截断到 2^32-1 会漏掉近上限索引并造成超长循环。
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    const double middle = std::floor(len / 2.0);
    for (double lower = 0.0; lower < middle; lower += 1.0) {
        double upper = len - lower - 1.0;
        Value* lowerKey = indexKeyFromDouble(ctx, lower);
        PinGuard pinLowerKey(lowerKey);
        Value* upperKey = indexKeyFromDouble(ctx, upper);
        PinGuard pinUpperKey(upperKey);
        // §23.1.3.24 步骤 7：lower 的 Has/Get 完成后再查 upper 的 Has/Get。
        // getter 可在两次查询之间改变长度或删除元素，顺序可观测。
        bool lowerPresent = false;
        bool upperPresent = false;
        if (Value* e = hasElement(ctx, obj, lowerKey, lowerPresent)) return e;
        Value* lowerValue = nullptr;
        Value* upperValue = nullptr;
        PinGuard pinLowerValue;
        PinGuard pinUpperValue;
        if (lowerPresent) {
            lowerValue = ctx->getProperty(obj, lowerKey);
            if (detail::isErrorValue(lowerValue)) return lowerValue;
            pinLowerValue.reset(lowerValue);
        }
        if (Value* e = hasElement(ctx, obj, upperKey, upperPresent)) return e;
        if (upperPresent) {
            upperValue = ctx->getProperty(obj, upperKey);
            if (detail::isErrorValue(upperValue)) return upperValue;
            pinUpperValue.reset(upperValue);
        }
        // §23.1.3.24 步骤 7：写回走 Set（可触发 setter/代理 set trap）。
        // 仅当对侧存在时才写/删；两侧都缺失时不做任何操作。
        if (upperPresent) {
            Value* r = ctx->setProperty(obj, lowerKey, upperValue);
            if (detail::isErrorValue(r)) return r;
        } else if (lowerPresent) {
            if (Value* e = deletePropertyOrThrow(ctx, obj, lowerKey)) return e;
        }
        if (lowerPresent) {
            Value* r = ctx->setProperty(obj, upperKey, lowerValue);
            if (detail::isErrorValue(r)) return r;
        } else if (upperPresent) {
            if (Value* e = deletePropertyOrThrow(ctx, obj, upperKey)) return e;
        }
    }
    return obj;
}

// UTF-16 码元序列（默认 sort 比较单位）。
void appendUtf16(uint32_t cp, std::vector<uint16_t>& out) {
    if (cp <= 0xFFFF) {
        out.push_back(static_cast<uint16_t>(cp));
        return;
    }
    uint32_t v = cp - 0x10000;
    out.push_back(static_cast<uint16_t>(0xD800 + (v >> 10)));
    out.push_back(static_cast<uint16_t>(0xDC00 + (v & 0x3FF)));
}

std::vector<uint16_t> toUtf16(std::string_view s) {
    std::vector<uint16_t> out;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = i;
        uint32_t cp = 0;
        if (!unicode::decodeCodePoint(s, j, cp)) {
            out.push_back(static_cast<uint16_t>(static_cast<unsigned char>(s[i])));
            ++i;
            continue;
        }
        appendUtf16(cp, out);
        i = j;
    }
    return out;
}

// SortCompare（ES2024 §23.1.3.30.1）：true 表示 x 排在 y 之前。
// 出错时写入 failure（保持非 nullptr）并返回 false。
bool sortCompare(IContext* ctx, Value* comparator, Value* x, Value* y,
                 Value*& failure) {
    bool xUndef = x->type()->kind() == TypeKind::Undefined;
    bool yUndef = y->type()->kind() == TypeKind::Undefined;
    if (xUndef || yUndef) {
        if (xUndef && yUndef) return false;
        return !xUndef;  // 非 undefined 排在 undefined 前
    }
    if (comparator != nullptr) {
        Value* args[2] = {x, y};
        Value* r = ctx->call(comparator, ctx->createUndefined(), 2, args);
        if (detail::isErrorValue(r)) {
            failure = r;
            return false;
        }
        PinGuard pinR(r);
        Value* n = detail::toNumberValue(ctx, r);
        if (detail::isErrorValue(n)) {
            failure = n;
            return false;
        }
        double d = static_cast<NumberData*>(n->data())->value;
        if (std::isnan(d) || d == 0.0) return false;
        return d < 0.0;
    }
    Value* xs = detail::toStringValue(ctx, x);
    if (detail::isErrorValue(xs)) {
        failure = xs;
        return false;
    }
    PinGuard pinXs(xs);
    Value* ys = detail::toStringValue(ctx, y);
    if (detail::isErrorValue(ys)) {
        failure = ys;
        return false;
    }
    return toUtf16(detail::valueToString(xs)) <
           toUtf16(detail::valueToString(ys));
}

// sort(comparefn)（ES2024 §23.1.3.30）：undefined 恒排末尾，空洞保持末尾。
Value* arraySort(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "sort");
    if (detail::isErrorValue(obj)) return obj;
    // obj 匿名：读取元素、排序比较与写回都会分配。
    PinGuard pinObj(obj);
    Value* comparator = nullptr;
    if (argc > 0 && argv[0]->type()->kind() != TypeKind::Undefined) {
        if (!detail::isCallable(argv[0])) {
            return detail::typeError(ctx, "The comparison function must be callable");
        }
        comparator = argv[0];
    }
    uint32_t len = 0;
    if (Value* err = lengthOfArrayLike(ctx, obj, len)) return err;

    std::vector<Value*> values;
    values.reserve(len);
    // 元素来自匿名 getProperty：后续取元素、比较器调用都会分配，须全程钉住。
    std::vector<PinGuard> valuePins(len);
    for (uint32_t k = 0; k < len; ++k) {
        Value* key = indexKey(ctx, k);
        bool present = false;
        if (Value* err = hasElement(ctx, obj, key, present)) return err;
        if (!present) continue;
        Value* v = ctx->getProperty(obj, key);
        if (detail::isErrorValue(v)) return v;
        valuePins[values.size()].reset(v);
        values.push_back(v);
    }

    bool failed = false;
    Value* failure = nullptr;
    auto compare = [&](Value* x, Value* y) -> bool {
        if (failed) return false;
        bool less = sortCompare(ctx, comparator, x, y, failure);
        if (failure != nullptr) failed = true;
        return less;
    };
    std::stable_sort(values.begin(), values.end(), compare);
    if (failed) return failure;

    // §23.1.3.30 步骤 6：写回走 Set（触发访问器/原型 setter），而非
    // CreateDataProperty——后者在索引已是不可配置访问器时会直接失败。
    uint32_t k = 0;
    for (Value* v : values) {
        Value* key = indexKey(ctx, k);
        PinGuard pinKey(key);
        Value* r = ctx->setProperty(obj, key, v);
        if (detail::isErrorValue(r)) return r;
        ++k;
    }
    for (; k < len; ++k) {
        if (Value* err = deletePropertyOrThrow(ctx, obj, indexKey(ctx, k))) return err;
    }
    return obj;
}

// —— change-array-by-copy（ES2024 §23.1.3.33-.39）——
// 均先缓存 LengthOfArrayLike，再 ArrayCreate(len)（>2^32-1 抛 RangeError）。

// toReversed()：逐索引 Get（空洞读作 undefined），全部写成自有属性。
Value* arrayToReversed(IContext* ctx, Value* self, size_t /*argc*/,
                       Value* /*argv*/[]) {
    Value* obj = toObject(ctx, self, "toReversed");
    if (detail::isErrorValue(obj)) return obj;
    PinGuard pinObj(obj);
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    Value* result = arrayCreateLength(ctx, len);
    if (detail::isErrorValue(result)) return result;
    PinGuard pinResult(result);

    for (double k = 0.0; k < len; k += 1.0) {
        Value* fromKey = indexKeyFromDouble(ctx, len - 1.0 - k);
        PinGuard pinFromKey(fromKey);
        Value* value = ctx->getProperty(obj, fromKey);
        if (detail::isErrorValue(value)) return value;
        PinGuard pinValue(value);
        Value* toKey = indexKeyFromDouble(ctx, k);
        PinGuard pinToKey(toKey);
        if (Value* err = createData(ctx, result, toKey, value)) return err;
    }
    return result;
}

// toSorted(comparefn)：逐索引 Get（空洞读作 undefined），排序后全部写成自有属性。
Value* arrayToSorted(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* comparator = nullptr;
    if (argc > 0 && argv[0]->type()->kind() != TypeKind::Undefined) {
        if (!detail::isCallable(argv[0])) {
            return detail::typeError(ctx, "The comparison function must be callable");
        }
        comparator = argv[0];
    }
    Value* obj = toObject(ctx, self, "toSorted");
    if (detail::isErrorValue(obj)) return obj;
    PinGuard pinObj(obj);
    double lenD = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, lenD)) return err;
    Value* result = arrayCreateLength(ctx, lenD);
    if (detail::isErrorValue(result)) return result;
    PinGuard pinResult(result);

    const size_t len = static_cast<size_t>(lenD);
    std::vector<Value*> values;
    values.reserve(len);
    std::vector<PinGuard> valuePins(len);
    for (size_t k = 0; k < len; ++k) {
        Value* key = indexKey(ctx, static_cast<uint32_t>(k));
        PinGuard pinKey(key);
        Value* value = ctx->getProperty(obj, key);
        if (detail::isErrorValue(value)) return value;
        valuePins[values.size()].reset(value);
        values.push_back(value);
    }

    bool failed = false;
    Value* failure = nullptr;
    auto compare = [&](Value* x, Value* y) -> bool {
        if (failed) return false;
        bool less = sortCompare(ctx, comparator, x, y, failure);
        if (failure != nullptr) failed = true;
        return less;
    };
    std::stable_sort(values.begin(), values.end(), compare);
    if (failed) return failure;

    for (size_t k = 0; k < len; ++k) {
        Value* key = indexKey(ctx, static_cast<uint32_t>(k));
        PinGuard pinKey(key);
        if (Value* err = createData(ctx, result, key, values[k])) return err;
    }
    return result;
}

// toSpliced(start, deleteCount, ...items)：逐索引 Get，空洞读作 undefined。
Value* arrayToSpliced(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "toSpliced");
    if (detail::isErrorValue(obj)) return obj;
    PinGuard pinObj(obj);
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;

    Value* err = nullptr;
    double relativeStart = 0.0;
    if (argc > 0) {
        relativeStart = toIntegerOrInfinity(ctx, argv[0], err);
        if (err != nullptr) return err;
    }
    const double actualStart = clampIndexDouble(relativeStart, len);
    const double insertCount = argc > 2 ? static_cast<double>(argc - 2) : 0.0;

    double actualDeleteCount = 0.0;
    if (argc == 0) {
        actualDeleteCount = 0.0;
    } else if (argc == 1) {
        actualDeleteCount = len - actualStart;
    } else {
        const double dc = toIntegerOrInfinity(ctx, argv[1], err);
        if (err != nullptr) return err;
        const double remaining = len - actualStart;
        actualDeleteCount = dc < 0.0 ? 0.0 : (dc > remaining ? remaining : dc);
    }

    constexpr double kMaxSafeInteger = 9007199254740991.0;
    const double newLen = len + insertCount - actualDeleteCount;
    if (newLen > kMaxSafeInteger) {
        return detail::typeError(ctx, "Array length exceeds 2^53 - 1");
    }
    Value* result = arrayCreateLength(ctx, newLen);
    if (detail::isErrorValue(result)) return result;
    PinGuard pinResult(result);

    double i = 0.0;
    for (; i < actualStart; i += 1.0) {
        Value* fromKey = indexKeyFromDouble(ctx, i);
        PinGuard pinFromKey(fromKey);
        Value* value = ctx->getProperty(obj, fromKey);
        if (detail::isErrorValue(value)) return value;
        PinGuard pinValue(value);
        Value* toKey = indexKeyFromDouble(ctx, i);
        PinGuard pinToKey(toKey);
        if (Value* e = createData(ctx, result, toKey, value)) return e;
    }
    for (size_t j = 2; j < argc; ++j) {
        Value* toKey = indexKeyFromDouble(ctx, i);
        PinGuard pinToKey(toKey);
        if (Value* e = createData(ctx, result, toKey, argv[j])) return e;
        i += 1.0;
    }
    double from = actualStart + actualDeleteCount;
    for (; i < newLen; i += 1.0, from += 1.0) {
        Value* fromKey = indexKeyFromDouble(ctx, from);
        PinGuard pinFromKey(fromKey);
        Value* value = ctx->getProperty(obj, fromKey);
        if (detail::isErrorValue(value)) return value;
        PinGuard pinValue(value);
        Value* toKey = indexKeyFromDouble(ctx, i);
        PinGuard pinToKey(toKey);
        if (Value* e = createData(ctx, result, toKey, value)) return e;
    }
    return result;
}

// with(index, value)：替换位置不读取原值。
Value* arrayWith(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "with");
    if (detail::isErrorValue(obj)) return obj;
    PinGuard pinObj(obj);
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;

    Value* err = nullptr;
    const double relativeIndex =
        argc > 0 ? toIntegerOrInfinity(ctx, argv[0], err) : 0.0;
    if (err != nullptr) return err;
    const double actualIndex =
        relativeIndex >= 0.0 ? relativeIndex : len + relativeIndex;
    if (actualIndex >= len || actualIndex < 0.0) {
        return detail::rangeError(ctx, "Invalid index");
    }
    Value* value = argc > 1 ? argv[1] : ctx->createUndefined();

    Value* result = arrayCreateLength(ctx, len);
    if (detail::isErrorValue(result)) return result;
    PinGuard pinResult(result);
    for (double k = 0.0; k < len; k += 1.0) {
        Value* key = indexKeyFromDouble(ctx, k);
        PinGuard pinKey(key);
        Value* fromValue = value;
        PinGuard pinFrom;
        if (k != actualIndex) {
            fromValue = ctx->getProperty(obj, key);
            if (detail::isErrorValue(fromValue)) return fromValue;
            pinFrom.reset(fromValue);
        }
        if (Value* e = createData(ctx, result, key, fromValue)) return e;
    }
    return result;
}

// flat(depth) / flatMap(callback)（ES2024 §23.1.3.11 / §23.1.3.12）
Value* flattenInto(IContext* ctx, Value* target, uint32_t& targetIndex, Value* source,
                   uint32_t sourceLen, double depth, uint32_t start) {
    for (uint32_t k = start; k < sourceLen; ++k) {
        Value* key = indexKey(ctx, k);
        bool present = false;
        if (Value* err = hasElement(ctx, source, key, present)) return err;
        if (!present) continue;
        Value* value = ctx->getProperty(source, key);
        if (detail::isErrorValue(value)) return value;
        // value 匿名：lengthOfArrayLike/createData 都会分配。
        PinGuard pinValue(value);
        if (depth > 0.0 && isArrayValue(value)) {
            uint32_t innerLen = 0;
            if (Value* err = lengthOfArrayLike(ctx, value, innerLen)) return err;
            if (Value* err = flattenInto(ctx, target, targetIndex, value, innerLen,
                                         depth - 1.0, 0)) {
                return err;
            }
        } else {
            if (Value* err = createData(ctx, target, indexKey(ctx, targetIndex), value)) {
                return err;
            }
            ++targetIndex;
        }
    }
    return nullptr;
}

Value* arrayFlat(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "flat");
    if (detail::isErrorValue(obj)) return obj;
    uint32_t len = 0;
    if (Value* err = lengthOfArrayLike(ctx, obj, len)) return err;
    double depth = 1.0;
    // 规范：仅当 depth 不是 undefined 时才转换（§23.1.3.11 步骤 3）。
    if (argc > 0 && argv[0]->type()->kind() != TypeKind::Undefined) {
        Value* err = nullptr;
        depth = toIntegerOrInfinity(ctx, argv[0], err);
        if (err != nullptr) return err;
        if (depth < 0.0) depth = 0.0;
    }
    Value* result = arraySpeciesCreate(ctx, obj, 0);
    if (detail::isErrorValue(result)) return result;
    // result 匿名：flattenInto 内 getProperty/createData 都会分配。
    PinGuard pinResult(result);
    uint32_t targetIndex = 0;
    if (Value* err = flattenInto(ctx, result, targetIndex, obj, len, depth, 0)) return err;
    return result;
}

Value* arrayFlatMap(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "flatMap");
    if (detail::isErrorValue(obj)) return obj;
    Value* cb = argOrUndefined(ctx, argc, argv, 0);
    if (Value* err = requireCallable(ctx, cb, "flatMap")) return err;
    Value* thisArg = argOrUndefined(ctx, argc, argv, 1);
    uint32_t len = 0;
    if (Value* err = lengthOfArrayLike(ctx, obj, len)) return err;
    Value* result = arraySpeciesCreate(ctx, obj, 0);
    if (detail::isErrorValue(result)) return result;
    // result 匿名：循环内 call/flattenInto/createData 都会分配。
    PinGuard pinResult(result);
    uint32_t targetIndex = 0;
    for (uint32_t k = 0; k < len; ++k) {
        Value* key = indexKey(ctx, k);
        bool present = false;
        if (Value* err = hasElement(ctx, obj, key, present)) return err;
        if (!present) continue;
        Value* v = ctx->getProperty(obj, key);
        if (detail::isErrorValue(v)) return v;
        // v 匿名：创建 index 与调用回调之间可能触发 GC。
        PinGuard pinV(v);
        Value* index = ctx->createEphemeralNumber(static_cast<double>(k));
        PinGuard indexPin(index);
        Value* callArgs[3] = {v, index, obj};
        Value* mapped = ctx->call(cb, thisArg, 3, callArgs);
        if (detail::isErrorValue(mapped)) return mapped;
        PinGuard pinMapped(mapped);
        if (isArrayValue(mapped)) {
            uint32_t innerLen = 0;
            if (Value* err = lengthOfArrayLike(ctx, mapped, innerLen)) return err;
            if (Value* err = flattenInto(ctx, result, targetIndex, mapped, innerLen, 0.0,
                                         0)) {
                return err;
            }
        } else {
            if (Value* err = createData(ctx, result, indexKey(ctx, targetIndex), mapped)) {
                return err;
            }
            ++targetIndex;
        }
    }
    return result;
}

Value* arrayAt(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "at");
    if (detail::isErrorValue(obj)) return obj;
    // 完整 ToLength（2^53-1）：负索引可达 2^53-2，截断会漏掉近上限索引。
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    Value* err = nullptr;
    double raw = argc > 0 ? toIntegerOrInfinity(ctx, argv[0], err) : 0.0;
    if (err != nullptr) return err;
    double idx = raw >= 0.0 ? raw : len + raw;
    if (idx < 0.0 || idx >= len) return ctx->createUndefined();
    return ctx->getProperty(obj, indexKeyFromDouble(ctx, idx));
}

Value* arrayFill(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "fill");
    if (detail::isErrorValue(obj)) return obj;
    // 完整 ToLength（2^53-1）：start/end 可达 2^53-2，截断会漏掉近上限索引。
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    Value* value = argOrUndefined(ctx, argc, argv, 0);
    Value* err = nullptr;
    double rawStart = argc > 1 ? toIntegerOrInfinity(ctx, argv[1], err) : 0.0;
    if (err != nullptr) return err;
    double start = clampIndexDouble(rawStart, len);
    double end = len;
    // §23.1.3.6 步骤 7：end 为 undefined 时取 len，而非 ToIntegerOrInfinity(undefined)=0。
    if (argc > 2 && argv[2]->type()->kind() != TypeKind::Undefined) {
        double rawEnd = toIntegerOrInfinity(ctx, argv[2], err);
        if (err != nullptr) return err;
        end = clampIndexDouble(rawEnd, len);
    }
    for (double k = start; k < end; k += 1.0) {
        // §23.1.3.6 步骤 11：Set(O, Pk, value, true)，须触发原型/访问器 setter。
        Value* key = indexKeyFromDouble(ctx, k);
        PinGuard pinKey(key);
        Value* r = ctx->setProperty(obj, key, value);
        if (detail::isErrorValue(r)) return r;
    }
    return obj;
}

Value* arrayCopyWithin(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* obj = toObject(ctx, self, "copyWithin");
    if (detail::isErrorValue(obj)) return obj;
    // 完整 ToLength（2^53-1）：target/start/end 可达 2^53-2，截断会漏掉近上限索引。
    double len = 0.0;
    if (Value* err = lengthOfArrayLikeFull(ctx, obj, len)) return err;
    Value* err = nullptr;
    double rawTarget = argc > 0 ? toIntegerOrInfinity(ctx, argv[0], err) : 0.0;
    if (err != nullptr) return err;
    double to = clampIndexDouble(rawTarget, len);
    double rawStart = argc > 1 ? toIntegerOrInfinity(ctx, argv[1], err) : 0.0;
    if (err != nullptr) return err;
    double from = clampIndexDouble(rawStart, len);
    double final = len;
    // §23.1.3.9 步骤 9：end 为 undefined 时取 len。
    if (argc > 2 && argv[2]->type()->kind() != TypeKind::Undefined) {
        double rawEnd = toIntegerOrInfinity(ctx, argv[2], err);
        if (err != nullptr) return err;
        final = clampIndexDouble(rawEnd, len);
    }
    if (final <= from) return obj;
    double count = std::min(final - from, len - to);
    if (count == 0.0) return obj;
    int direction = 1;
    if (from < to && to < from + count) {
        direction = -1;
        from = from + count - 1.0;
        to = to + count - 1.0;
    }
    for (double i = 0.0; i < count; i += 1.0) {
        Value* fromKey = indexKeyFromDouble(ctx, from);
        PinGuard pinFromKey(fromKey);
        Value* toKey = indexKeyFromDouble(ctx, to);
        PinGuard pinToKey(toKey);
        bool present = false;
        if (Value* e = hasElement(ctx, obj, fromKey, present)) return e;
        if (present) {
            Value* v = ctx->getProperty(obj, fromKey);
            if (detail::isErrorValue(v)) return v;
            PinGuard pinV(v);
            // §23.1.3.9 步骤 12：Set(O, toKey, fromValue, true)。
            Value* r = ctx->setProperty(obj, toKey, v);
            if (detail::isErrorValue(r)) return r;
        } else {
            if (Value* e = deletePropertyOrThrow(ctx, obj, toKey)) return e;
        }
        if (direction == 1) {
            ++from;
            ++to;
        } else {
            --from;
            --to;
        }
    }
    return obj;
}

Value* arrayKeys(IContext* ctx, Value* self, size_t /*argc*/, Value* /*argv*/[]) {
    Value* obj = toObject(ctx, self, "keys");
    if (detail::isErrorValue(obj)) return obj;
    return ctx->createArrayIterator(obj, ArrayIterationKind::Key);
}

Value* arrayValues(IContext* ctx, Value* self, size_t /*argc*/, Value* /*argv*/[]) {
    Value* obj = toObject(ctx, self, "values");
    if (detail::isErrorValue(obj)) return obj;
    return ctx->createArrayIterator(obj, ArrayIterationKind::Value);
}

Value* arrayEntries(IContext* ctx, Value* self, size_t /*argc*/, Value* /*argv*/[]) {
    Value* obj = toObject(ctx, self, "entries");
    if (detail::isErrorValue(obj)) return obj;
    return ctx->createArrayIterator(obj, ArrayIterationKind::KeyAndValue);
}

// Array.from(items, mapfn, thisArg)（ES2024 §23.1.2.1）
Value* arrayFrom(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* items = argOrUndefined(ctx, argc, argv, 0);
    Value* mapfn = argOrUndefined(ctx, argc, argv, 1);
    bool mapping = mapfn->type()->kind() != TypeKind::Undefined;
    if (mapping && !detail::isCallable(mapfn)) {
        return detail::typeError(ctx, "Array.from map function is not callable");
    }
    Value* thisArg = argOrUndefined(ctx, argc, argv, 2);

    Value* arrayCtor = ctx->global()->lookup("Array");
    bool useDefault = !detail::isConstructor(self) || arrayCtor == nullptr ||
                      self->data() == arrayCtor->data();

    Value* iteratorMethod =
        ctx->getProperty(items, ctx->getWellKnownSymbol(WellKnownSymbol::Iterator));
    if (detail::isErrorValue(iteratorMethod)) return iteratorMethod;

    if (iteratorMethod->type()->kind() != TypeKind::Undefined &&
        iteratorMethod->type()->kind() != TypeKind::Null) {
        // 迭代器分支：Construct(C) 先于 GetIterator（§23.1.2.1），随后逐项
        // 惰性迭代（mapfn 抛错/定义属性失败都要 IteratorClose）。
        Value* result = useDefault ? ctx->createArray()
                                   : ctx->construct(self, 0, nullptr);
        if (detail::isErrorValue(result)) return result;
        PinGuard pinResult(result);
        Value* iterator = detail::getIterator(ctx, items);
        if (detail::isErrorValue(iterator)) return iterator;
        PinGuard pinIterator(iterator);
        uint32_t k = 0;
        for (;;) {
            Value* nextResult = detail::iteratorNext(ctx, iterator);
            if (detail::isErrorValue(nextResult)) {
                return detail::iteratorClose(ctx, iterator, nextResult);
            }
            Value* doneErr = nullptr;
            bool done = detail::iteratorComplete(ctx, nextResult, doneErr);
            if (doneErr != nullptr) {
                return detail::iteratorClose(ctx, iterator, doneErr);
            }
            if (done) break;
            Value* value = detail::iteratorValue(ctx, nextResult);
            if (detail::isErrorValue(value)) {
                return detail::iteratorClose(ctx, iterator, value);
            }
            PinGuard pinValue(value);
            if (mapping) {
                Value* callArgs[2] = {
                    value, ctx->createNumber(static_cast<double>(k))};
                value = ctx->call(mapfn, thisArg, 2, callArgs);
                if (detail::isErrorValue(value)) {
                    return detail::iteratorClose(ctx, iterator, value);
                }
            }
            if (Value* err = createData(ctx, result, indexKey(ctx, k), value)) {
                return detail::iteratorClose(ctx, iterator, err);
            }
            ++k;
        }
        Value* lenRes = ctx->setProperty(
            result, "length", ctx->createNumber(static_cast<double>(k)));
        if (detail::isErrorValue(lenRes)) return lenRes;
        return result;
    }

    Value* arrayLike = toObject(ctx, items, "from");
    if (detail::isErrorValue(arrayLike)) return arrayLike;
    PinGuard pinArrayLike(arrayLike);
    uint32_t len = 0;
    if (Value* err = lengthOfArrayLike(ctx, arrayLike, len)) return err;
    Value* lenValue = ctx->createNumber(static_cast<double>(len));
    Value* result = useDefault ? ctx->createArray()
                               : ctx->construct(self, 1, &lenValue);
    if (detail::isErrorValue(result)) return result;
    PinGuard pinResult(result);
    for (uint32_t k = 0; k < len; ++k) {
        Value* value = ctx->getProperty(arrayLike, indexKey(ctx, k));
        if (detail::isErrorValue(value)) return value;
        PinGuard pinValue(value);
        if (mapping) {
            Value* callArgs[2] = {value, ctx->createNumber(static_cast<double>(k))};
            value = ctx->call(mapfn, thisArg, 2, callArgs);
            if (detail::isErrorValue(value)) return value;
        }
        if (Value* err = createData(ctx, result, indexKey(ctx, k), value)) return err;
    }
    Value* lenRes = ctx->setProperty(result, "length",
                                     ctx->createNumber(static_cast<double>(len)));
    if (detail::isErrorValue(lenRes)) return lenRes;
    return result;
}

// Array.fromAsync(items, mapfn, thisArg)（ES2025 §23.1.2.2）
//
// 规范把该函数定义为 async function：返回 Promise，且每个元素（含同步迭代器
// 的值与 mapfn 结果）都要 Await。这里用 native async 阶段机实现：
//   0 启动；1 等到 next()；2 等到 mapped（迭代器）；3 等到 mapped（array-like）；
//   5 等到 AsyncIteratorClose 的 return() 结果后重抛原始错误。
Value* awaitStage(IContext* ctx, uint64_t stage, Value* value) {
    return ctx->createInterrupt(InterruptKind::Await, stage, value);
}

double localNumber(IContext* ctx, const char* name) {
    Value* v = loadNativeLocal(ctx, name);
    if (v == nullptr || v->type()->kind() != TypeKind::Number) return 0.0;
    return static_cast<NumberData*>(v->data())->value;
}

// 迭代器路径的异常收尾：AsyncIteratorClose 后重抛原始错误（throw completion
// 优先于 return()/Await 的错误，§7.4.7 步骤 3）。
Value* closeIteratorAndReject(IContext* ctx, Value* error) {
    Value* iterator = loadNativeLocal(ctx, "__iterator");
    storeNativeLocal(ctx, "__pendingError", error);
    if (iterator == nullptr) return error;
    Value* closeResult = nullptr;
    Value* closeErr = detail::asyncIteratorClose(ctx, iterator, closeResult);
    if (closeErr != nullptr) return error;
    return awaitStage(ctx, 5, closeResult);
}

Value* processIteratorNext(IContext* ctx, Value* nextResult);
Value* iteratorStoreAndContinue(IContext* ctx, Value* value);

// 迭代器路径的“存值 + 取下一项”。异步迭代器在无 mapfn 时不 Await 值，
// 故该路径可直接调用（不经过 stage 2）。
Value* iteratorStoreAndContinue(IContext* ctx, Value* value) {
    Value* result = loadNativeLocal(ctx, "__result");
    const double k = localNumber(ctx, "__k");
    if (Value* err = createData(ctx, result, indexKeyFromDouble(ctx, k), value)) {
        return closeIteratorAndReject(ctx, err);
    }
    storeNativeLocal(ctx, "__k", ctx->createNumber(k + 1.0));

    Value* iterator = loadNativeLocal(ctx, "__iterator");
    Value* nextResult = detail::iteratorNext(ctx, iterator);
    if (detail::isErrorValue(nextResult)) {
        return closeIteratorAndReject(ctx, nextResult);
    }
    if (localNumber(ctx, "__async") != 0.0) {
        return awaitStage(ctx, 1, nextResult);
    }
    return processIteratorNext(ctx, nextResult);
}

// 处理一次 next() 结果（同步路径直接调用；异步路径在 Await 恢复后调用）。
Value* processIteratorNext(IContext* ctx, Value* nextResult) {
    Value* doneErr = nullptr;
    const bool done = detail::iteratorComplete(ctx, nextResult, doneErr);
    if (doneErr != nullptr) return closeIteratorAndReject(ctx, doneErr);

    Value* result = loadNativeLocal(ctx, "__result");
    const double k = localNumber(ctx, "__k");
    if (done) {
        Value* lenRes =
            ctx->setProperty(result, "length", ctx->createNumber(k));
        return detail::isErrorValue(lenRes) ? lenRes : result;
    }

    Value* value = detail::iteratorValue(ctx, nextResult);
    if (detail::isErrorValue(value)) {
        return closeIteratorAndReject(ctx, value);
    }
    PinGuard pinValue(value);
    const bool mapping = localNumber(ctx, "__mapping") != 0.0;
    if (mapping) {
        Value* mapfn = loadNativeLocal(ctx, "__mapfn");
        Value* thisArg = loadNativeLocal(ctx, "__thisArg");
        Value* callArgs[2] = {value, ctx->createNumber(k)};
        value = ctx->call(mapfn, thisArg, 2, callArgs);
        if (detail::isErrorValue(value)) {
            return closeIteratorAndReject(ctx, value);
        }
    }
    // 同步迭代器无 mapfn 时也要 Await 每个值；异步迭代器无 mapfn 时直接使用。
    if (mapping || localNumber(ctx, "__async") == 0.0) {
        PinGuard pinMapped(value);
        return awaitStage(ctx, 2, value);
    }
    return iteratorStoreAndContinue(ctx, value);
}

Value* arrayFromAsyncAfterNext(IContext* ctx, CoroutineData* co) {
    Value* sent = co->sentValue;
    if (detail::isErrorValue(sent)) return closeIteratorAndReject(ctx, sent);
    return processIteratorNext(ctx, sent);
}

Value* arrayFromAsyncAfterMappedIterator(IContext* ctx, CoroutineData* co) {
    Value* sent = co->sentValue;
    if (detail::isErrorValue(sent)) return closeIteratorAndReject(ctx, sent);
    return iteratorStoreAndContinue(ctx, sent);
}

Value* arrayLikeGetAndAwait(IContext* ctx, double k);
Value* arrayLikeStoreAndContinue(IContext* ctx, Value* value);

Value* arrayLikeStoreAndContinue(IContext* ctx, Value* value) {
    Value* result = loadNativeLocal(ctx, "__result");
    double k = localNumber(ctx, "__k");
    if (Value* err = createData(ctx, result, indexKeyFromDouble(ctx, k), value)) {
        return err;
    }
    k += 1.0;
    storeNativeLocal(ctx, "__k", ctx->createNumber(k));

    const double len = localNumber(ctx, "__len");
    if (k < len) return arrayLikeGetAndAwait(ctx, k);

    Value* lenRes =
        ctx->setProperty(result, "length", ctx->createNumber(len));
    return detail::isErrorValue(lenRes) ? lenRes : result;
}

Value* arrayLikeGetAndAwait(IContext* ctx, double k) {
    Value* arrayLike = loadNativeLocal(ctx, "__arrayLike");
    Value* value = ctx->getProperty(arrayLike, indexKeyFromDouble(ctx, k));
    if (detail::isErrorValue(value)) return value;
    // array-like 的元素先 Await，再交给 mapfn。
    return awaitStage(ctx, 3, value);
}

Value* arrayFromAsyncAfterItemAwait(IContext* ctx, CoroutineData* co) {
    Value* sent = co->sentValue;
    if (detail::isErrorValue(sent)) return sent;
    if (localNumber(ctx, "__mapping") == 0.0) {
        return arrayLikeStoreAndContinue(ctx, sent);
    }
    Value* mapfn = loadNativeLocal(ctx, "__mapfn");
    Value* thisArg = loadNativeLocal(ctx, "__thisArg");
    const double k = localNumber(ctx, "__k");
    Value* callArgs[2] = {sent, ctx->createNumber(k)};
    Value* mapped = ctx->call(mapfn, thisArg, 2, callArgs);
    if (detail::isErrorValue(mapped)) return mapped;
    return awaitStage(ctx, 4, mapped);
}

Value* arrayFromAsyncAfterMappedArrayLike(IContext* ctx, CoroutineData* co) {
    Value* sent = co->sentValue;
    if (detail::isErrorValue(sent)) return sent;
    return arrayLikeStoreAndContinue(ctx, sent);
}

Value* arrayFromAsyncStart(IContext* ctx, Value* self, size_t argc,
                           Value* argv[]) {
    Value* items = argOrUndefined(ctx, argc, argv, 0);
    Value* mapfn = argOrUndefined(ctx, argc, argv, 1);
    const bool mapping = mapfn->type()->kind() != TypeKind::Undefined;
    if (mapping && !detail::isCallable(mapfn)) {
        return detail::typeError(
            ctx, "Array.fromAsync map function is not callable");
    }
    Value* thisArg = argOrUndefined(ctx, argc, argv, 2);
    storeNativeLocal(ctx, "__mapping", ctx->createNumber(mapping ? 1.0 : 0.0));
    storeNativeLocal(ctx, "__mapfn", mapfn);
    storeNativeLocal(ctx, "__thisArg", thisArg);
    storeNativeLocal(ctx, "__k", ctx->createNumber(0.0));

    const bool useDefault = !detail::isConstructor(self);

    Value* asyncMethod = ctx->getProperty(
        items, ctx->getWellKnownSymbol(WellKnownSymbol::AsyncIterator));
    if (detail::isErrorValue(asyncMethod)) return asyncMethod;
    const bool async = asyncMethod->type()->kind() != TypeKind::Undefined &&
                       asyncMethod->type()->kind() != TypeKind::Null;

    Value* iterator = nullptr;
    if (async) {
        if (!detail::isCallable(asyncMethod)) {
            return detail::typeError(ctx,
                                     "Symbol.asyncIterator is not a function");
        }
        iterator = ctx->call(asyncMethod, items, 0, nullptr);
        if (detail::isErrorValue(iterator)) return iterator;
        if (!detail::isObjectKind(iterator->type()->kind())) {
            return detail::typeError(ctx, "iterator result is not an object");
        }
    } else {
        Value* syncMethod = ctx->getProperty(
            items, ctx->getWellKnownSymbol(WellKnownSymbol::Iterator));
        if (detail::isErrorValue(syncMethod)) return syncMethod;
        if (syncMethod->type()->kind() != TypeKind::Undefined &&
            syncMethod->type()->kind() != TypeKind::Null) {
            if (!detail::isCallable(syncMethod)) {
                return detail::typeError(
                    ctx, "Symbol.iterator is not a function");
            }
            iterator = ctx->call(syncMethod, items, 0, nullptr);
            if (detail::isErrorValue(iterator)) return iterator;
            if (!detail::isObjectKind(iterator->type()->kind())) {
                return detail::typeError(ctx,
                                         "iterator result is not an object");
            }
        }
    }

    if (iterator != nullptr) {
        Value* result =
            useDefault ? ctx->createArray() : ctx->construct(self, 0, nullptr);
        if (detail::isErrorValue(result)) return result;
        storeNativeLocal(ctx, "__result", result);
        storeNativeLocal(ctx, "__iterator", iterator);
        storeNativeLocal(ctx, "__async",
                         ctx->createNumber(async ? 1.0 : 0.0));
        Value* nextResult = detail::iteratorNext(ctx, iterator);
        if (detail::isErrorValue(nextResult)) {
            return closeIteratorAndReject(ctx, nextResult);
        }
        if (async) return awaitStage(ctx, 1, nextResult);
        return processIteratorNext(ctx, nextResult);
    }

    Value* arrayLike = toObject(ctx, items, "fromAsync");
    if (detail::isErrorValue(arrayLike)) return arrayLike;
    storeNativeLocal(ctx, "__arrayLike", arrayLike);

    // ToLength（§7.1.20）：上限 2^53-1；ArrayCreate 再对 > 2^32-1 抛 RangeError。
    Value* lenV = ctx->getProperty(arrayLike, "length");
    if (detail::isErrorValue(lenV)) return lenV;
    Value* nv = detail::toNumberValue(ctx, lenV);
    if (detail::isErrorValue(nv)) return nv;
    const double rawLen = static_cast<NumberData*>(nv->data())->value;
    constexpr double kMaxSafeInteger = 9007199254740991.0;
    double len = 0.0;
    if (!std::isnan(rawLen) && rawLen > 0.0) {
        len = rawLen > kMaxSafeInteger ? kMaxSafeInteger : std::floor(rawLen);
    }
    Value* lenValue = ctx->createNumber(len);
    Value* result = useDefault ? arrayCreateLength(ctx, len)
                               : ctx->construct(self, 1, &lenValue);
    if (detail::isErrorValue(result)) return result;
    storeNativeLocal(ctx, "__result", result);
    storeNativeLocal(ctx, "__len", ctx->createNumber(len));
    if (len == 0.0) {
        Value* lenRes =
            ctx->setProperty(result, "length", ctx->createNumber(0.0));
        return detail::isErrorValue(lenRes) ? lenRes : result;
    }
    return arrayLikeGetAndAwait(ctx, 0.0);
}

Value* arrayFromAsync(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    CoroutineData* co = asCoroutine(ctx->getCurrentCoroutine());
    switch (co->resumePoint) {
        case 0:
            return arrayFromAsyncStart(ctx, self, argc, argv);
        case 1:
            return arrayFromAsyncAfterNext(ctx, co);
        case 2:
            return arrayFromAsyncAfterMappedIterator(ctx, co);
        case 3:
            return arrayFromAsyncAfterItemAwait(ctx, co);
        case 4:
            return arrayFromAsyncAfterMappedArrayLike(ctx, co);
        case 5:
            return loadNativeLocal(ctx, "__pendingError");
        default:
            return ctx->createUndefined();
    }
}

// Array.of(...items)（ES2024 §23.1.2.3）
Value* arrayOf(IContext* ctx, Value* self, size_t argc, Value* argv[]) {
    Value* arrayCtor = ctx->global()->lookup("Array");
    // IsConstructor(C) 为真时 Construct(C, «len»)，否则 ArrayCreate(len)。
    Value* lenValue = ctx->createNumber(static_cast<double>(argc));
    Value* result = (!detail::isConstructor(self) || arrayCtor == nullptr ||
                     self->data() == arrayCtor->data())
                        ? ctx->createArray()
                        : ctx->construct(self, 1, &lenValue);
    if (detail::isErrorValue(result)) return result;
    PinGuard pinResult(result);
    for (size_t i = 0; i < argc; ++i) {
        if (Value* err = createData(ctx, result,
                                    indexKey(ctx, static_cast<uint32_t>(i)), argv[i])) {
            return err;
        }
    }
    Value* lenRes = ctx->setProperty(result, "length",
                                     ctx->createNumber(static_cast<double>(argc)));
    if (detail::isErrorValue(lenRes)) return lenRes;
    return result;
}

Value* arraySpeciesGetter(IContext* /*ctx*/, Value* self, size_t /*argc*/,
                          Value* /*argv*/[]) {
    return self;
}

// 把值定义为 global object 属性（全局环境记录的对象记录）。
void bindGlobal(IContext* ctx, std::string_view name, Value* v) {
    ctx->defineGlobal(name, v, true, false, true);
}

// 定义 prototype 方法（writable/不可枚举/可配置，与 ES 一致）
bool defineMethod(IContext* ctx, Value* target, const char* name, NativeFn fn,
                  size_t minArgc, bool strict = false, int lengthOverride = -1,
                  bool asyncNative = false) {
    // 内建方法：不可构造、无自有 prototype。
    FunctionCreateOptions opts;
    opts.constructible = false;
    opts.hasPrototypeProperty = false;
    opts.asyncNative = asyncNative;
    Value* f = ctx->createNativeFunction(fn, minArgc, {}, opts);
    if (f == ctx->oomValue()) return false;
    ctx->setFunctionName(f, name);
    // 规范以 Throw=true 调用 [[Set]]/[[Delete]] 的方法需局部严格。
    if (strict) ctx->setFunctionStrict(f);
    if (lengthOverride >= 0) {
        Value* len = ctx->createNumber(static_cast<double>(lengthOverride));
        if (len == ctx->oomValue()) return false;
        if (ctx->defineProperty(f, "length", len, false, false, true)->type()->kind() ==
            TypeKind::Exception) {
            return false;
        }
    }
    return ctx->defineProperty(target, name, f, true, false, true)->type()->kind() !=
           TypeKind::Exception;
}

}  // namespace

bool registerArrayBuiltins(IContext* ctx) {
    // —— 1. Array.prototype（自身是数组，原型 = Object.prototype）——
    // 此时 arrayPrototype_ 尚未赋值，createArray 不会自动挂链。
    Value* arrayProto = ctx->createArray();
    if (arrayProto == ctx->oomValue()) return false;
    if (ctx->setPrototype(arrayProto, ctx->objectPrototype())->type()->kind() ==
        TypeKind::Exception) {
        return false;
    }

    // 原型就绪：后续 createArray 自动挂链
    ctx->setArrayPrototype(arrayProto);

    // —— 2. Array 构造函数 ——
    Value* arrayFn = ctx->createNativeFunction(arrayCtor, 0);
    if (arrayFn == ctx->oomValue()) return false;
    ctx->setFunctionName(arrayFn, "Array");
    // Array 构造函数的 length 是 1（§23.1.2.4）。createNativeFunction 的
    // minArgc 同时充当 length 且 Array() 允许零参，故此处单独重定义 length。
    if (ctx->defineProperty(arrayFn, "length", ctx->createNumber(1), false, false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    // Array.prototype 属性指向 arrayProto（不可写/不可枚举/不可配置，ES2024 §23.1.2.5）
    if (ctx->defineProperty(arrayFn, "prototype", arrayProto, false, false, false)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }
    // arrayProto.constructor = Array
    if (ctx->defineProperty(arrayProto, "constructor", arrayFn, true, false, true)
            ->type()->kind() == TypeKind::Exception) {
        return false;
    }

    // —— 3. Array 静态方法 ——
    if (!defineMethod(ctx, arrayFn, "isArray", arrayIsArray, 1)) return false;
    if (!defineMethod(ctx, arrayFn, "from", arrayFrom, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayFn, "fromAsync", arrayFromAsync, 0,
                      /*strict=*/true, 1, /*asyncNative=*/true)) {
        return false;
    }
    if (!defineMethod(ctx, arrayFn, "of", arrayOf, 0, false, 0)) return false;
    // Array[@@species]：getter 返回 this（§23.1.2.5）。
    {
        Value* getter = ctx->createNativeFunction(arraySpeciesGetter, 0);
        if (getter == ctx->oomValue()) return false;
        ctx->setFunctionName(getter, "get [Symbol.species]");
        if (ctx->defineAccessor(arrayFn,
                                ctx->getWellKnownSymbol(WellKnownSymbol::Species),
                                getter, nullptr, false, true)
                ->type()->kind() == TypeKind::Exception) {
            return false;
        }
    }

    // —— 4. Array.prototype 方法 ——
    if (!defineMethod(ctx, arrayProto, "push", arrayPush, 0, /*strict=*/true, 1))
        return false;
    if (!defineMethod(ctx, arrayProto, "pop", arrayPop, 0, /*strict=*/true)) return false;
    if (!defineMethod(ctx, arrayProto, "shift", arrayShift, 0, /*strict=*/true))
        return false;
    if (!defineMethod(ctx, arrayProto, "unshift", arrayUnshift, 0, /*strict=*/true, 1))
        return false;
    if (!defineMethod(ctx, arrayProto, "toLocaleString", arrayToLocaleString, 0))
        return false;
    if (!defineMethod(ctx, arrayProto, "join", arrayJoin, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "toString", arrayToStringFn, 0)) return false;
    if (!defineMethod(ctx, arrayProto, "slice", arraySlice, 0, /*strict=*/true, 2))
        return false;
    if (!defineMethod(ctx, arrayProto, "indexOf", arrayIndexOf, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "lastIndexOf", arrayLastIndexOf, 0, false, 1))
        return false;
    if (!defineMethod(ctx, arrayProto, "includes", arrayIncludes, 0, false, 1)) return false;

    // 迭代/变换。
    if (!defineMethod(ctx, arrayProto, "forEach", arrayForEach, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "map", arrayMap, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "filter", arrayFilter, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "some", arraySome, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "every", arrayEvery, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "reduce", arrayReduce, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "reduceRight", arrayReduceRight, 0, false, 1))
        return false;
    if (!defineMethod(ctx, arrayProto, "find", arrayFind, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "findIndex", arrayFindIndex, 0, false, 1))
        return false;
    if (!defineMethod(ctx, arrayProto, "findLast", arrayFindLast, 0, false, 1))
        return false;
    if (!defineMethod(ctx, arrayProto, "findLastIndex", arrayFindLastIndex, 0, false, 1))
        return false;
    if (!defineMethod(ctx, arrayProto, "flatMap", arrayFlatMap, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "flat", arrayFlat, 0, false, 0)) return false;

    // 原地变换/拼接。
    if (!defineMethod(ctx, arrayProto, "concat", arrayConcat, 0, false, 1)) return false;
    if (!defineMethod(ctx, arrayProto, "splice", arraySplice, 0, /*strict=*/true, 2))
        return false;
    if (!defineMethod(ctx, arrayProto, "reverse", arrayReverse, 0, /*strict=*/true, 0))
        return false;
    if (!defineMethod(ctx, arrayProto, "sort", arraySort, 0, /*strict=*/true, 1))
        return false;
    if (!defineMethod(ctx, arrayProto, "fill", arrayFill, 0, /*strict=*/true, 1))
        return false;
    if (!defineMethod(ctx, arrayProto, "copyWithin", arrayCopyWithin, 0,
                      /*strict=*/true, 2)) {
        return false;
    }
    if (!defineMethod(ctx, arrayProto, "at", arrayAt, 0, false, 1)) return false;

    // change-array-by-copy：返回新数组，不修改原数组。
    if (!defineMethod(ctx, arrayProto, "toReversed", arrayToReversed, 0, false, 0))
        return false;
    if (!defineMethod(ctx, arrayProto, "toSorted", arrayToSorted, 0, false, 1))
        return false;
    if (!defineMethod(ctx, arrayProto, "toSpliced", arrayToSpliced, 0, false, 2))
        return false;
    if (!defineMethod(ctx, arrayProto, "with", arrayWith, 0, false, 2)) return false;

    // 迭代器。
    if (!defineMethod(ctx, arrayProto, "keys", arrayKeys, 0, false, 0)) return false;
    if (!defineMethod(ctx, arrayProto, "values", arrayValues, 0, false, 0)) return false;
    if (!defineMethod(ctx, arrayProto, "entries", arrayEntries, 0, false, 0)) return false;
    {
        Value* valuesFn = ctx->getProperty(arrayProto, "values");
        if (detail::isErrorValue(valuesFn)) return false;
        if (ctx->defineProperty(arrayProto,
                                ctx->getWellKnownSymbol(WellKnownSymbol::Iterator),
                                valuesFn, true, false, true)
                ->type()->kind() == TypeKind::Exception) {
            return false;
        }
    }

    // Array.prototype[@@unscopables]（§23.1.3.40）：with 语句排除这些名字。
    {
        Value* unscopables = ctx->createObject();
        if (unscopables == ctx->oomValue()) return false;
        static const char* const names[] = {
            "at",       "copyWithin", "entries",  "fill",     "find",
            "findIndex", "findLast",  "findLastIndex", "flat", "flatMap",
            "includes", "keys",       "toReversed", "toSorted", "toSpliced",
            "values",
        };
        for (const char* name : names) {
            Value* key = ctx->createString(name);
            if (detail::isErrorValue(key)) return false;
            if (ctx->defineProperty(unscopables, key, ctx->createBoolean(true), true,
                                    true, true)
                    ->type()->kind() == TypeKind::Exception) {
                return false;
            }
        }
        if (ctx->setPrototype(unscopables, ctx->createNull())->type()->kind() ==
            TypeKind::Exception) {
            return false;
        }
        if (ctx->defineProperty(
                arrayProto, ctx->getWellKnownSymbol(WellKnownSymbol::Unscopables),
                unscopables, false, false, true)
                ->type()->kind() == TypeKind::Exception) {
            return false;
        }
    }

    // —— 5. 注册到 global ——
    bindGlobal(ctx, "Array", arrayFn);
    return true;
}

}  // namespace neo::core
