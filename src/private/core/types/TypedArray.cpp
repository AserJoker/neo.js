// TypedArray.cpp - TypedArray 索引元素读写与生命周期
//
// 元素按宿主小端序存储（x86/ARM 一致）。数值转换遵循 §7.1.7/§7.1.8：
// 整数类型按 2^N 取模，Uint8Clamped 采用 round-half-to-even 后钳位。

#include "core/BigIntOps.h"
#include "core/ErrorKind.h"
#include "core/IContext.h"
#include "core/IGCEngine.h"
#include "core/Value.h"
#include "core/types/Array.h"  // parseArrayIndex
#include "core/types/ArrayBuffer.h"
#include "core/types/BigInt.h"
#include "core/types/Boolean.h"
#include "core/types/Number.h"
#include "core/types/String.h"
#include "core/types/TypeBehavior.h"
#include "core/types/TypedArray.h"

#include <cmath>
#include <cstring>

namespace neo::core {

namespace {

// CanonicalNumericIndexString（ES2024 §7.1.19）：字符串是规范数字索引串时
// 返回 true 并写回数值；"-0" 单独处理（ToString(-0) 为 "0"，不相等）。
bool canonicalNumericIndex(IContext* ctx, const std::string& name, double& out) {
    if (name == "-0") {
        out = -0.0;
        return true;
    }
    Value* str = ctx->createString(name);
    if (str == ctx->oomValue()) return false;
    Value* num = detail::toNumberValue(ctx, str);
    if (detail::isErrorValue(num)) return false;
    const double n = detail::numberValue(num);
    if (detail::numberToString(n) != name) return false;
    out = n;
    return true;
}

// IsValidIntegerIndex（§10.4.5.2）：分离缓冲区、非整数、-0、负值、越界均无效。
bool isValidIntegerIndex(TypedArrayData* d, double numeric) {
    ArrayBufferData* buffer = asArrayBuffer(d->buffer);
    if (buffer == nullptr || buffer->detached) return false;
    if (!std::isfinite(numeric) || std::trunc(numeric) != numeric) return false;
    if (std::signbit(numeric)) return false;  // -0
    return numeric >= 0.0 && numeric < static_cast<double>(d->length);
}

uint64_t readRaw(const uint8_t* bytes, size_t index, size_t size) {
    uint64_t value = 0;
    for (size_t i = 0; i < size; ++i) {
        value |= static_cast<uint64_t>(bytes[index + i]) << (8 * i);
    }
    return value;
}

void writeRaw(uint8_t* bytes, size_t index, size_t size, uint64_t value) {
    for (size_t i = 0; i < size; ++i) {
        bytes[index + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xFFu);
    }
}

// ToBigInt（ES2024 §7.1.13）：BigInt typed array 元素写入前的转换。
Value* toBigIntForElement(IContext* ctx, Value* value,
                          neo::bigint::BigInt& out) {
    switch (value->type()->kind()) {
        case TypeKind::BigInt:
            out = detail::bigIntValue(value);
            return nullptr;
        case TypeKind::Boolean:
            out = neo::bigint::BigInt(static_cast<int64_t>(
                static_cast<BooleanData*>(value->data())->value ? 1 : 0));
            return nullptr;
        case TypeKind::String: {
            neo::bigint::BigInt parsed;
            if (!detail::stringToBigInt(
                    static_cast<StringData*>(value->data())->value, parsed)) {
                return ctx->createErrorException(
                    ErrorKind::SyntaxError,
                    "Cannot convert the string to a BigInt");
            }
            out = parsed;
            return nullptr;
        }
        case TypeKind::Number:
            return detail::typeError(ctx,
                                     "Cannot convert a Number value to a BigInt");
        case TypeKind::Symbol:
            return detail::typeError(ctx,
                                     "Cannot convert a Symbol value to a BigInt");
        case TypeKind::Undefined:
        case TypeKind::Null:
            return detail::typeError(
                ctx, "Cannot convert undefined or null to a BigInt");
        default: {
            Value* prim =
                detail::toPrimitive(ctx, value, detail::PreferredType::Number);
            if (detail::isErrorValue(prim)) return prim;
            return toBigIntForElement(ctx, prim, out);
        }
    }
}

}  // namespace

size_t typedArrayElementSize(TypedArrayKind kind) {
    switch (kind) {
        case TypedArrayKind::Int8:
        case TypedArrayKind::Uint8:
        case TypedArrayKind::Uint8Clamped: return 1;
        case TypedArrayKind::Int16:
        case TypedArrayKind::Uint16: return 2;
        case TypedArrayKind::Int32:
        case TypedArrayKind::Uint32:
        case TypedArrayKind::Float32: return 4;
        case TypedArrayKind::Float64:
        case TypedArrayKind::BigInt64:
        case TypedArrayKind::BigUint64: return 8;
    }
    return 1;
}

bool typedArrayIsBigInt(TypedArrayKind kind) {
    return kind == TypedArrayKind::BigInt64 || kind == TypedArrayKind::BigUint64;
}

TypedArrayData* asTypedArray(Value* v) {
    if (v == nullptr || v->type()->kind() != TypeKind::TypedArray) return nullptr;
    return static_cast<TypedArrayData*>(v->data());
}

Value* typedArrayRawToValue(IContext* ctx, TypedArrayKind kind, uint64_t raw) {
    switch (kind) {
        case TypedArrayKind::Int8:
            return ctx->createNumber(static_cast<double>(static_cast<int8_t>(raw)));
        case TypedArrayKind::Uint8:
        case TypedArrayKind::Uint8Clamped:
            return ctx->createNumber(static_cast<double>(static_cast<uint8_t>(raw)));
        case TypedArrayKind::Int16:
            return ctx->createNumber(static_cast<double>(static_cast<int16_t>(raw)));
        case TypedArrayKind::Uint16:
            return ctx->createNumber(static_cast<double>(static_cast<uint16_t>(raw)));
        case TypedArrayKind::Int32:
            return ctx->createNumber(static_cast<double>(static_cast<int32_t>(raw)));
        case TypedArrayKind::Uint32:
            return ctx->createNumber(static_cast<double>(static_cast<uint32_t>(raw)));
        case TypedArrayKind::Float32: {
            const uint32_t bits = static_cast<uint32_t>(raw);
            float f = 0.0f;
            std::memcpy(&f, &bits, sizeof f);
            return ctx->createNumber(static_cast<double>(f));
        }
        case TypedArrayKind::Float64: {
            double value = 0.0;
            std::memcpy(&value, &raw, sizeof value);
            return ctx->createNumber(value);
        }
        case TypedArrayKind::BigInt64:
            return ctx->createBigInt(
                neo::bigint::BigInt(static_cast<int64_t>(raw)));
        case TypedArrayKind::BigUint64:
            return ctx->createBigInt(neo::bigint::BigInt(raw));
    }
    return ctx->createUndefined();
}

Value* typedArrayValueToRaw(IContext* ctx, TypedArrayKind kind, Value* value,
                            uint64_t& raw) {
    raw = 0;
    if (typedArrayIsBigInt(kind)) {
        neo::bigint::BigInt big;
        if (Value* err = toBigIntForElement(ctx, value, big)) return err;
        raw = big.toUint64();
        return nullptr;
    }

    Value* nv = detail::toNumberValue(ctx, value);
    if (detail::isErrorValue(nv)) return nv;
    const double n = detail::numberValue(nv);
    switch (kind) {
        case TypedArrayKind::Int8:
        case TypedArrayKind::Uint8: {
            const int64_t i =
                std::isfinite(n) ? static_cast<int64_t>(std::trunc(n)) : 0;
            raw = static_cast<uint64_t>(i) & 0xFFu;
            break;
        }
        case TypedArrayKind::Uint8Clamped: {
            double clamped = 0.0;
            if (std::isnan(n) || n <= 0.0) {
                clamped = 0.0;
            } else if (n >= 255.0) {
                clamped = 255.0;
            } else {
                clamped = std::nearbyint(n);
            }
            raw = static_cast<uint64_t>(clamped);
            break;
        }
        case TypedArrayKind::Int16:
        case TypedArrayKind::Uint16: {
            const int64_t i =
                std::isfinite(n) ? static_cast<int64_t>(std::trunc(n)) : 0;
            raw = static_cast<uint64_t>(i) & 0xFFFFu;
            break;
        }
        case TypedArrayKind::Int32:
        case TypedArrayKind::Uint32: {
            const int64_t i =
                std::isfinite(n) ? static_cast<int64_t>(std::trunc(n)) : 0;
            raw = static_cast<uint64_t>(i) & 0xFFFFFFFFu;
            break;
        }
        case TypedArrayKind::Float32: {
            const float f = static_cast<float>(n);
            uint32_t bits = 0;
            std::memcpy(&bits, &f, sizeof bits);
            raw = bits;
            break;
        }
        case TypedArrayKind::Float64: {
            std::memcpy(&raw, &n, sizeof raw);
            break;
        }
        default: break;
    }
    return nullptr;
}

Value* typedArrayConvertElement(IContext* ctx, TypedArrayKind kind, Value* value) {
    if (typedArrayIsBigInt(kind)) {
        neo::bigint::BigInt big;
        if (Value* err = toBigIntForElement(ctx, value, big)) return err;
        return ctx->createBigInt(big);
    }
    return detail::toNumberValue(ctx, value);
}

Value* typedArrayReadElement(IContext* ctx, TypedArrayData* d, size_t index) {
    ArrayBufferData* buffer = asArrayBuffer(d->buffer);
    if (buffer == nullptr || buffer->detached || index >= d->length) {
        return ctx->createUndefined();
    }
    const size_t size = typedArrayElementSize(d->kind);
    const size_t pos = d->byteOffset + index * size;
    return typedArrayRawToValue(ctx, d->kind, readRaw(buffer->data(), pos, size));
}

Value* typedArrayWriteElement(IContext* ctx, TypedArrayData* d, size_t index,
                              Value* value) {
    ArrayBufferData* buffer = asArrayBuffer(d->buffer);
    if (buffer == nullptr || buffer->detached || index >= d->length) return nullptr;
    uint64_t raw = 0;
    if (Value* err = typedArrayValueToRaw(ctx, d->kind, value, raw)) return err;
    // ToNumber/ToBigInt 可触发用户 valueOf 分离底层缓冲区；分离后写入
    // 成为 no-op（§9.4.5.11 步骤 6-7 的 IsDetachedBuffer 检查）。
    if (buffer->detached) return nullptr;
    const size_t size = typedArrayElementSize(d->kind);
    const size_t pos = d->byteOffset + index * size;
    writeRaw(buffer->data(), pos, size, raw);
    return nullptr;
}

// —— TypedArrayType 索引元素 ——

// TypedArray 实例没有自有 "length"：它是 %TypedArray%.prototype 上的访问器
// （ES2024 §23.2.3.18）。索引长度只用于遍历元素，不作为自有属性输出，
// 否则 Object.seal/freeze 会遍历到一个无法 define 的虚拟键。
bool TypedArrayType::hasIndexedLength(Value* /*self*/) const { return false; }

uint32_t TypedArrayType::indexedLength(Value* self) const {
    TypedArrayData* d = asTypedArray(self);
    if (d == nullptr) return 0;
    ArrayBufferData* buffer = asArrayBuffer(d->buffer);
    if (buffer == nullptr || buffer->detached) return 0;
    return static_cast<uint32_t>(d->length);
}

Value* TypedArrayType::indexedElement(IContext* ctx, Value* self,
                                      uint32_t index) const {
    TypedArrayData* d = asTypedArray(self);
    if (d == nullptr || index >= d->length) return nullptr;
    ArrayBufferData* buffer = asArrayBuffer(d->buffer);
    if (buffer == nullptr || buffer->detached) return nullptr;
    return typedArrayReadElement(ctx, d, index);
}

bool TypedArrayType::indexedWritable(Value* /*self*/) const { return true; }
bool TypedArrayType::indexedConfigurable(Value* /*self*/) const { return true; }
bool TypedArrayType::indexedLengthWritable(Value* /*self*/) const { return false; }

Value* TypedArrayType::getOwnProperty(IContext* ctx, Value* self,
                                      const PropertyKey& key, bool& exists,
                                      Property& out) const {
    exists = false;
    TypedArrayData* d = asTypedArray(self);
    if (d != nullptr && !key.isSymbol) {
        double numeric = 0;
        if (canonicalNumericIndex(ctx, key.name, numeric)) {
            // 分离缓冲区或无效索引：按规范返回 undefined，不回退到普通属性。
            if (!isValidIntegerIndex(d, numeric)) return nullptr;
            Value* v = typedArrayReadElement(ctx, d, static_cast<size_t>(numeric));
            if (v == nullptr) return nullptr;
            out = Property{v, true, true, true, nullptr, nullptr};
            exists = true;
            return nullptr;
        }
    }
    return IType::getOwnProperty(ctx, self, key, exists, out);
}

Value* TypedArrayType::getProperty(IContext* ctx, Value* self, Value* key) {
    // VM 的 get_prop 走 getProperty（不经 getWithReceiver）；规范数字索引串
    // 须在此直接落到元素，否则会沿原型链读到同名属性（§10.4.5.4）。
    TypedArrayData* d = asTypedArray(self);
    if (d != nullptr) {
        PropertyKey pk;
        if (Value* err = toPropertyKey(ctx, key, pk)) return err;
        if (!pk.isSymbol) {
            double numeric = 0;
            if (canonicalNumericIndex(ctx, pk.name, numeric)) {
                if (!isValidIntegerIndex(d, numeric)) return ctx->createUndefined();
                return typedArrayReadElement(ctx, d, static_cast<size_t>(numeric));
            }
        }
    }
    return ObjectType::getProperty(ctx, self, key);
}

Value* TypedArrayType::getWithReceiver(IContext* ctx, Value* self,
                                       const PropertyKey& key, Value* receiver) {
    TypedArrayData* d = asTypedArray(self);
    if (d != nullptr && !key.isSymbol) {
        double numeric = 0;
        if (canonicalNumericIndex(ctx, key.name, numeric)) {
            // 规范数字索引串直接在元素上取值，不查原型链（§10.4.5.4）。
            if (!isValidIntegerIndex(d, numeric)) return ctx->createUndefined();
            Value* v = typedArrayReadElement(ctx, d, static_cast<size_t>(numeric));
            return v != nullptr ? v : ctx->createUndefined();
        }
    }
    return IType::getWithReceiver(ctx, self, key, receiver);
}

Value* TypedArrayType::hasProperty(IContext* ctx, Value* self, Value* key) {
    TypedArrayData* d = asTypedArray(self);
    if (d != nullptr) {
        PropertyKey pk;
        if (Value* err = toPropertyKey(ctx, key, pk)) return err;
        if (!pk.isSymbol) {
            double numeric = 0;
            if (canonicalNumericIndex(ctx, pk.name, numeric)) {
                // 有效整数索引才是自有属性，且不查原型链（§10.4.5.3）。
                return ctx->createBoolean(isValidIntegerIndex(d, numeric));
            }
        }
    }
    return ObjectType::hasProperty(ctx, self, key);
}

Value* TypedArrayType::deleteProperty(IContext* ctx, Value* self, Value* key) {
    TypedArrayData* d = asTypedArray(self);
    if (d != nullptr) {
        PropertyKey pk;
        if (Value* err = toPropertyKey(ctx, key, pk)) return err;
        if (!pk.isSymbol) {
            double numeric = 0;
            if (canonicalNumericIndex(ctx, pk.name, numeric)) {
                // 有效索引不可删除；无效索引视为已不存在（§10.4.5.6）。
                return ctx->createBoolean(!isValidIntegerIndex(d, numeric));
            }
        }
    }
    return ObjectType::deleteProperty(ctx, self, key);
}

Value* TypedArrayType::setProperty(IContext* ctx, Value* self, Value* key,
                                   Value* value) {
    PropertyKey pk;
    if (Value* err = toPropertyKey(ctx, key, pk)) return err;
    Value* r = setWithReceiver(ctx, self, pk, value, self);
    if (detail::isErrorValue(r)) return r;
    if (!detail::toBoolean(r)) {
        if (!ctx->hasFlag("strict")) return value;
        std::string name = pk.isSymbol ? detail::valueToString(key) : pk.name;
        return detail::typeError(ctx, "Cannot set property '" + name + "'");
    }
    return value;
}

Value* TypedArrayType::setWithReceiver(IContext* ctx, Value* self,
                                       const PropertyKey& key, Value* value,
                                       Value* receiver) {
    // key.value 可能是匿名键：canonicalNumericIndex 会分配，须先钉住。
    PinGuard pinKey(key.value);
    TypedArrayData* d = asTypedArray(self);
    if (d != nullptr && !key.isSymbol) {
        double numeric = 0;
        if (canonicalNumericIndex(ctx, key.name, numeric)) {
            // 整数索引 exotic [[Set]]（§10.4.5.5）：
            //   - receiver 是 O 本身：IntegerIndexedElementSet 先做 ToNumber/
            //     ToBigInt（即使索引无效也会触发转换副作用），有效才写元素；
            //   - receiver 不是 O：无效索引静默成功（不转换），有效索引回退
            //     OrdinarySet，由 receiver 决定是否创建属性。
            const bool valid = isValidIntegerIndex(d, numeric);
            // SameValue(O, Receiver)：VM 的 load 会为同一对象产生多个 Value
            // 快照，指针不同但 data 相同，故按 data 身份比较。
            const bool sameReceiver =
                receiver == self ||
                (receiver != nullptr &&
                 detail::isObjectKind(receiver->type()->kind()) &&
                 receiver->data() == self->data());
            if (!sameReceiver) {
                if (!valid) return ctx->createBoolean(true);
            } else {
                uint64_t raw = 0;
                if (Value* err = typedArrayValueToRaw(ctx, d->kind, value, raw)) {
                    return err;
                }
                if (!valid) return ctx->createBoolean(true);
                ArrayBufferData* buffer = asArrayBuffer(d->buffer);
                if (buffer == nullptr || buffer->detached) {
                    return ctx->createBoolean(true);
                }
                const size_t size = typedArrayElementSize(d->kind);
                const size_t pos = d->byteOffset + static_cast<size_t>(numeric) * size;
                writeRaw(buffer->data(), pos, size, raw);
                return ctx->createBoolean(true);
            }
        }
    }
    return IType::setWithReceiver(ctx, self, key, value, receiver);
}

Value* TypedArrayType::defineProperty(IContext* ctx, Value* self, Value* key,
                                      Value* value, bool writable, bool enumerable,
                                      bool configurable) {
    TypedArrayData* d = asTypedArray(self);
    if (d != nullptr) {
        PropertyKey pk;
        if (Value* err = toPropertyKey(ctx, key, pk)) return err;
        if (!pk.isSymbol) {
            double numeric = 0;
            if (canonicalNumericIndex(ctx, pk.name, numeric)) {
                if (!isValidIntegerIndex(d, numeric)) return ctx->createBoolean(false);
                // 元素属性恒为 {writable:true, enumerable:true, configurable:true}，
                // 完整描述符收紧任一特性即失败（§10.4.5.5）。
                if (!writable || !enumerable || !configurable) {
                    return ctx->createBoolean(false);
                }
                if (Value* err = typedArrayWriteElement(
                        ctx, d, static_cast<size_t>(numeric), value)) {
                    return err;
                }
                return ctx->createBoolean(true);
            }
            // "length" 不是规范数字索引串：走 OrdinaryDefineOwnProperty。原型上的
            // length 访问器可被自有数据属性遮蔽（§10.4.5.1 步骤 5）。
        }
    }
    return ObjectType::defineProperty(ctx, self, key, value, writable, enumerable,
                                      configurable);
}

Value* TypedArrayType::definePropertyFromDescriptor(IContext* ctx, Value* self,
                                                    const PropertyKey& key,
                                                    const PropertyDescriptor& desc) {
    TypedArrayData* d = asTypedArray(self);
    if (d != nullptr && !key.isSymbol) {
        double numeric = 0;
        if (canonicalNumericIndex(ctx, key.name, numeric)) {
            // 直接按部分描述符判定，不先读 [[GetOwnProperty]]：分离缓冲区时
            // 前者返回 false、后者返回 undefined，合并会误判。
            if (!isValidIntegerIndex(d, numeric)) return ctx->createBoolean(false);
            if (desc.hasGetter || desc.hasSetter) return ctx->createBoolean(false);
            if (desc.hasConfigurable && !desc.configurable) {
                return ctx->createBoolean(false);
            }
            if (desc.hasEnumerable && !desc.enumerable) {
                return ctx->createBoolean(false);
            }
            if (desc.hasWritable && !desc.writable) {
                return ctx->createBoolean(false);
            }
            if (desc.hasValue) {
                if (Value* err = typedArrayWriteElement(
                        ctx, d, static_cast<size_t>(numeric), desc.value)) {
                    return err;
                }
            }
            return ctx->createBoolean(true);
        }
    }
    return IType::definePropertyFromDescriptor(ctx, self, key, desc);
}

// —— 生命周期 ——

void TypedArrayData::enumerateChildren(IGCVisitor* visitor) {
    ObjectData::enumerateChildren(visitor);
    if (buffer != nullptr) visitor->visit(buffer);
}

IData* TypedArrayData::clone(neo::infra::IAllocator* /*alloc*/) const {
    auto* self = const_cast<TypedArrayData*>(this);
    self->refInc();
    return self;
}

}  // namespace neo::core
