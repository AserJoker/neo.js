// Array.cpp - ArrayType 行为方法 + ArrayData 元素容器实现
//
// 索引元素按 idx -> Property 存储（见 Array.h）：正确性优先，不做稠密优化。
// 命名属性/符号属性/原型链全部委托 ObjectType（ArrayData 继承 ObjectData）。
//
// 关联 ADR: 015（data 持子 value）、018（对象模型 §6）、019（赋值语义 §2）

#include "core/IContext.h"
#include "core/IGCEngine.h"
#include "core/Value.h"
#include "core/types/Array.h"
#include "core/types/PrimitiveWrapper.h"
#include "core/types/TypeBehavior.h"
#include "infra/PerfProbe.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>

namespace neo::core {

NEO_PERF_SLOT(array_get_index);
NEO_PERF_SLOT(array_set_index);
NEO_PERF_SLOT(array_sparse_migrate);

namespace {

// 键是否 symbol（symbol 走 symbols 容器，不做 ToPropertyKey）
inline bool isSymbolKeyValue(Value* key) {
    return key->type()->kind() == TypeKind::Symbol;
}

// 创建 "Invalid array length" 异常
Value* invalidLength(IContext* ctx) {
    return detail::rangeError(ctx, "Invalid array length");
}

// 数字键 → 数组索引（不经 ToPropertyKey 字符串化）。
// 仅接受 [0, 2^32-2] 内的整数；-0 视为 0。
bool arrayIndexFromNumber(Value* key, uint32_t& index) {
    if (key->type()->kind() != TypeKind::Number) return false;
    const double n = detail::numberValue(key);
    if (!(n >= 0.0) || n > 4294967294.0) return false;
    if (std::trunc(n) != n) return false;
    index = static_cast<uint32_t>(n);
    return true;
}

// [[Set]] 失败：sloppy 静默返回 RHS，严格抛 TypeError（与 ObjectType::setProperty 一致）。
Value* setIndexFailed(IContext* ctx, Value* key, Value* value) {
    if (!ctx->hasFlag("strict")) return value;
    return detail::typeError(
        ctx, "Cannot set property '" + detail::valueToString(key) + "'");
}

}  // namespace

// —— 索引键解析 ——

bool parseArrayIndex(const std::string& key, uint32_t& out) {
    if (key.empty()) return false;
    // 无前导零（"0" 本身除外）
    if (key.size() > 1 && key[0] == '0') return false;
    uint64_t value = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<uint64_t>(c - '0');
        if (value >= kArrayMaxLength) return false;  // 索引须 < 2^32-1
    }
    out = static_cast<uint32_t>(value);
    return true;
}

// —— ArrayData ——

const Property* ArrayData::findElement(uint32_t index) const {
    if (sparse_) {
        auto it = sparseMap_.find(index);
        return it == sparseMap_.end() ? nullptr : &it->second;
    }
    if (index >= dense_.size()) return nullptr;
    const Property& p = dense_[index];
    return isHole(p) ? nullptr : &p;
}

Property* ArrayData::findElementMutable(uint32_t index) {
    if (sparse_) {
        auto it = sparseMap_.find(index);
        return it == sparseMap_.end() ? nullptr : &it->second;
    }
    if (index >= dense_.size()) return nullptr;
    Property& p = dense_[index];
    return isHole(p) ? nullptr : &p;
}

void ArrayData::migrateToSparse() {
    if (sparse_) return;
    NEO_PERF_COUNT(array_sparse_migrate);
    sparseMap_.reserve(presentCount_ * 2 + 8);
    for (uint32_t i = 0; i < dense_.size(); ++i) {
        if (!isHole(dense_[i])) sparseMap_.emplace(i, dense_[i]);
    }
    dense_.clear();
    dense_.shrink_to_fit();
    sparse_ = true;
}

void ArrayData::putElement(uint32_t index, const Property& prop) {
    if (!sparse_) {
        // 一次性迁移：索引越界，或稠密度过低（大量空洞）。
        if (index >= kArrayDenseLimit ||
            (dense_.size() > 1024 && (presentCount_ + 1) * 4 < dense_.size())) {
            migrateToSparse();
        }
    }
    if (sparse_) {
        auto it = sparseMap_.find(index);
        if (it == sparseMap_.end()) {
            sparseMap_.emplace(index, prop);
            ++presentCount_;
        } else {
            it->second = prop;
        }
        return;
    }
    if (index >= dense_.size()) dense_.resize(index + 1);
    Property& slot = dense_[index];
    if (isHole(slot)) ++presentCount_;
    slot = prop;
}

bool ArrayData::eraseElement(uint32_t index) {
    if (sparse_) {
        auto it = sparseMap_.find(index);
        if (it == sparseMap_.end()) return false;
        sparseMap_.erase(it);
        --presentCount_;
        return true;
    }
    if (index >= dense_.size()) return false;
    Property& slot = dense_[index];
    if (isHole(slot)) return false;
    slot = Property{};
    --presentCount_;
    return true;
}

void ArrayData::collectElementIndices(std::vector<uint32_t>& out) const {
    if (sparse_) {
        out.reserve(out.size() + sparseMap_.size());
        for (const auto& entry : sparseMap_) out.push_back(entry.first);
    } else {
        out.reserve(out.size() + presentCount_);
        for (uint32_t i = 0; i < dense_.size(); ++i) {
            if (!isHole(dense_[i])) out.push_back(i);
        }
    }
}

Value* ArrayData::elementAt(uint32_t index) const {
    const Property* p = findElement(index);
    if (p == nullptr || isAccessorDescriptor(*p)) return nullptr;
    return p->value;
}

bool ArrayData::hasElement(uint32_t index) const {
    return findElement(index) != nullptr;
}

void ArrayData::setElement(uint32_t index, Value* value) {
    putElement(index, Property{value, true, true, true, nullptr, nullptr});
    if (index + 1 > length_) length_ = index + 1;
}

bool ArrayData::removeElement(uint32_t index) {
    return eraseElement(index);
}

void ArrayData::setLength(uint32_t n) {
    if (sparse_) {
        for (auto it = sparseMap_.begin(); it != sparseMap_.end();) {
            if (it->first >= n) {
                it = sparseMap_.erase(it);
                --presentCount_;
            } else {
                ++it;
            }
        }
    } else if (n < dense_.size()) {
        for (uint32_t i = n; i < dense_.size(); ++i) {
            if (!isHole(dense_[i])) --presentCount_;
        }
        dense_.resize(n);
    }
    length_ = n;
}

void ArrayData::enumerateChildren(IGCVisitor* visitor) {
    // 继承的对象字段：prototype + 命名属性 + 符号属性 + 私有槽
    ObjectData::enumerateChildren(visitor);
    // 索引属性：value/getter/setter 全部保活。
    auto visit = [visitor](const Property& prop) {
        if (prop.value != nullptr) visitor->visit(prop.value);
        if (prop.getter != nullptr) visitor->visit(prop.getter);
        if (prop.setter != nullptr) visitor->visit(prop.setter);
    };
    if (sparse_) {
        for (const auto& entry : sparseMap_) visit(entry.second);
    } else {
        for (const Property& prop : dense_) {
            if (!isHole(prop)) visit(prop);
        }
    }
}

IData* ArrayData::clone(neo::infra::IAllocator* alloc) const {
    // 数组是引用语义（ADR-019 §2）：clone 不复制容器，ref++ 后返回 this。
    return ObjectData::clone(alloc);
}

std::string arrayToString(const ArrayData* d) {
    std::string result;
    for (uint32_t i = 0; i < d->length(); ++i) {
        if (i > 0) result += ',';
        Value* v = d->elementAt(i);
        if (v == nullptr) continue;  // 空洞 → 空串
        TypeKind k = v->type()->kind();
        if (k == TypeKind::Undefined || k == TypeKind::Null) continue;
        result += detail::valueToString(v);
    }
    return result;
}

// —— ArrayType 行为方法 ——

// 数组运算走 ToPrimitive（ES2024 §13.15.3 / §13.15.4）：
// 注：属性键统一经 ToPropertyKey（见 resolveKey），对象键可触发用户 valueOf/toString。
// Array.prototype.toString → join(",")，故 + 为字符串拼接、算术按 join 结果转数字。

Value* ArrayType::add(IContext* ctx, Value* a, Value* b) {
    if (Value* p = detail::passthrough(a, b)) return p;
    return detail::addValues(ctx, a, b);
}

Value* ArrayType::sub(IContext* ctx, Value* a, Value* b) {
    if (Value* p = detail::passthrough(a, b)) return p;
    return detail::numericOp(ctx, '-', a, b);
}

Value* ArrayType::mul(IContext* ctx, Value* a, Value* b) {
    if (Value* p = detail::passthrough(a, b)) return p;
    return detail::numericOp(ctx, '*', a, b);
}

Value* ArrayType::div(IContext* ctx, Value* a, Value* b) {
    if (Value* p = detail::passthrough(a, b)) return p;
    return detail::numericOp(ctx, '/', a, b);
}

Value* ArrayType::toString(IContext* ctx, Value* self) {
    // ToString(array) = ToPrimitive(STRING) → join(",")（ES2024 §7.1.14）
    return detail::toStringValue(ctx, self);
}

Value* ArrayType::call(IContext* ctx, Value* self, Value* /*thisArg*/,
                       size_t /*argc*/, Value* /*argv*/[]) {
    return detail::notAFunction(ctx, self);
}

Value* ArrayType::construct(IContext* ctx, Value* self, size_t /*argc*/, Value* /*argv*/[]) {
    return detail::notAConstructor(ctx, self);
}

// —— 索引型 exotic 能力（供对象模型枚举/自有属性判定复用）——

uint32_t ArrayType::indexedLength(Value* self) const {
    return static_cast<ArrayData*>(self->data())->length();
}

bool ArrayType::indexedLengthWritable(Value* self) const {
    return static_cast<ArrayData*>(self->data())->lengthWritable;
}

Value* ArrayType::indexedElement(IContext* /*ctx*/, Value* self,
                                 uint32_t index) const {
    return static_cast<ArrayData*>(self->data())->elementAt(index);
}

// 索引自有属性 / length：Array 自己维护；其余走普通对象算法。
Value* ArrayType::getOwnProperty(IContext* ctx, Value* self, const PropertyKey& key,
                                 bool& exists, Property& out) const {
    exists = false;
    auto* d = static_cast<ArrayData*>(self->data());
    if (!key.isSymbol) {
        if (key.name == "length") {
            Value* len = ctx->createNumber(static_cast<double>(d->length_));
            if (len == ctx->oomValue()) return len;
            out = Property{len, d->lengthWritable, false, false, nullptr, nullptr};
            exists = true;
            return nullptr;
        }
        uint32_t index = 0;
        if (parseArrayIndex(key.name, index)) {
            NEO_PERF_COUNT(array_get_index);
            if (const Property* p = d->findElement(index)) {
                out = *p;
                exists = true;
            }
            return nullptr;
        }
    }
    return getObjectType()->getOwnProperty(ctx, self, key, exists, out);
}

Value* ArrayType::ownKeys(IContext* ctx, Value* self, std::vector<Value*>& out,
                          std::vector<std::unique_ptr<PinGuard>>* pins) const {
    auto* d = static_cast<ArrayData*>(self->data());
    // 键是匿名 Value：逐键 pin 到调用方容器，保证跨后续 createString 存活。
    auto keep = [&](Value* k) {
        out.push_back(k);
        if (pins != nullptr) pins->push_back(std::make_unique<PinGuard>(k));
    };
    std::vector<uint32_t> indices;
    d->collectElementIndices(indices);
    std::sort(indices.begin(), indices.end());
    for (uint32_t index : indices) {
        Value* k = ctx->createString(std::to_string(index));
        if (k == ctx->oomValue()) return k;
        keep(k);
    }
    Value* lenKey = ctx->createString("length");
    if (lenKey == ctx->oomValue()) return lenKey;
    keep(lenKey);
    for (const std::string& name : d->order) {
        uint32_t index = 0;
        if (parseArrayIndex(name, index)) continue;
        if (d->properties.find(name) == d->properties.end()) continue;
        Value* k = ctx->createString(name);
        if (k == ctx->oomValue()) return k;
        keep(k);
    }
    for (const void* ident : d->symbolOrder) {
        auto it = d->symbols.find(ident);
        if (it == d->symbols.end()) continue;
        keep(it->second.key);
    }
    return nullptr;
}

Value* ArrayType::getProperty(IContext* ctx, Value* self, Value* key) {
    return getObjectType()->getProperty(ctx, self, key);
}

Value* ArrayType::setProperty(IContext* ctx, Value* self, Value* key, Value* value) {
    // 数字索引快路径：跳过 ToPropertyKey 与 ordinarySet 的原型链递归。
    // 仅处理「自有可写数据元素」与「原型链无同名属性时新建元素」；
    // 访问器、不可写、继承属性、Proxy 原语一律回退通用路径。
    uint32_t index = 0;
    if (arrayIndexFromNumber(key, index)) {
        PinGuard pinValue(value);
        auto* d = static_cast<ArrayData*>(self->data());
        Property* existing = d->findElementMutable(index);
        if (existing != nullptr) {
            if (isAccessorDescriptor(*existing)) {
                return getObjectType()->setProperty(ctx, self, key, value);
            }
            if (!existing->writable) return setIndexFailed(ctx, key, value);
            Value* stored = ctx->copyForStorage(value);
            if (stored == ctx->oomValue()) return stored;
            existing->value = stored;
            return value;
        }

        // 无自有元素：原型链若有同名属性（含访问器）则回退通用路径。
        PropertyKey pk;
        pk.name = std::to_string(index);
        Value* proto = getPrototype(ctx, self);
        if (detail::isErrorValue(proto)) return proto;
        bool inherited = false;
        while (proto != nullptr && detail::isObjectKind(proto->type()->kind())) {
            if (proto->type()->kind() == TypeKind::Proxy ||
                proto->type()->kind() == TypeKind::TypedArray) {
                // Proxy 的 trap 可能提供任意索引；TypedArray 对规范数字索引串
                // 有自定义 [[Set]]（无效索引静默成功、不创建属性），其
                // getOwnProperty 返回不存在不代表可以跳过它。
                inherited = true;
                break;
            }
            Property desc;
            bool exists = false;
            if (Value* err = proto->type()->getOwnProperty(ctx, proto, pk, exists,
                                                           desc)) {
                return err;
            }
            if (exists) {
                inherited = true;
                break;
            }
            Value* next = proto->type()->getPrototype(ctx, proto);
            if (detail::isErrorValue(next)) return next;
            proto = next;
        }
        if (inherited) return getObjectType()->setProperty(ctx, self, key, value);

        if (!d->extensible) return setIndexFailed(ctx, key, value);
        if (index >= d->length_ && !d->lengthWritable) {
            return setIndexFailed(ctx, key, value);
        }
        Value* stored = ctx->copyForStorage(value);
        if (stored == ctx->oomValue()) return stored;
        d->putElement(index, Property{stored, true, true, true, nullptr, nullptr});
        if (index + 1 > d->length_) d->length_ = index + 1;
        return value;
    }
    return getObjectType()->setProperty(ctx, self, key, value);
}

Value* ArrayType::hasProperty(IContext* ctx, Value* self, Value* key) {
    return getObjectType()->hasProperty(ctx, self, key);
}

Value* ArrayType::deleteProperty(IContext* ctx, Value* self, Value* key) {
    std::string k;
    if (!isSymbolKeyValue(key)) {
        if (Value* err = detail::propertyKeyString(ctx, key, k)) return err;
        if (k == "length") return ctx->createBoolean(false);
        uint32_t index = 0;
        if (parseArrayIndex(k, index)) {
            auto* d = static_cast<ArrayData*>(self->data());
            const Property* p = d->findElement(index);
            if (p == nullptr) return ctx->createBoolean(true);
            if (!p->configurable) return ctx->createBoolean(false);
            d->eraseElement(index);
            return ctx->createBoolean(true);
        }
    }
    return getObjectType()->deleteProperty(ctx, self, key);
}

// ArraySetLength（ES2024 §10.4.2.4）：缩短时逐个删除索引，
// 遇到不可配置属性则失败并把 length 设为该索引 + 1。
Value* ArrayType::defineProperty(IContext* ctx, Value* self, Value* key,
                                 Value* value, bool writable, bool enumerable,
                                 bool configurable) {
    auto* d = static_cast<ArrayData*>(self->data());
    std::string k;
    if (!isSymbolKeyValue(key)) {
        if (Value* err = detail::propertyKeyString(ctx, key, k)) return err;
        if (k == "length") {
            // ArraySetLength 步骤 3-5：先 ToUint32(value)、再 ToNumber(value)，
            // 两者不一致即 RangeError——都发生在描述符校验之前（§10.4.2.4）。
            Value* uv = detail::toNumberValue(ctx, value);
            if (detail::isErrorValue(uv)) return uv;
            double un = detail::numberValue(uv);
            uint32_t newLen = 0;
            if (!std::isnan(un) && !std::isinf(un) && un != 0.0) {
                double mod = std::fmod(std::trunc(un), 4294967296.0);
                if (mod < 0.0) mod += 4294967296.0;
                newLen = static_cast<uint32_t>(mod);
            }
            Value* nv = detail::toNumberValue(ctx, value);
            if (detail::isErrorValue(nv)) return nv;
            double num = detail::numberValue(nv);
            if (static_cast<double>(newLen) != num) return invalidLength(ctx);
            if (enumerable || configurable) return ctx->createBoolean(false);
            const bool wasWritable = d->lengthWritable;
            if (writable && !wasWritable) return ctx->createBoolean(false);
            if (!wasWritable && newLen != d->length_) {
                return ctx->createBoolean(false);
            }
            if (newLen < d->length_) {
                // 删除 ≥ newLen 的可配置索引；不可配置索引阻断截断。
                uint32_t blocked = 0;
                bool hasBlocked = false;
                std::vector<uint32_t> indices;
                d->collectElementIndices(indices);
                for (uint32_t index : indices) {
                    if (index < newLen) continue;
                    const Property* p = d->findElement(index);
                    if (p == nullptr) continue;
                    if (!p->configurable) {
                        if (!hasBlocked || index > blocked) {
                            blocked = index;
                            hasBlocked = true;
                        }
                    } else {
                        d->eraseElement(index);
                    }
                }
                if (hasBlocked) {
                    d->length_ = blocked + 1;
                    d->lengthWritable = writable;
                    return ctx->createBoolean(false);
                }
            }
            d->length_ = newLen;
            d->lengthWritable = writable;
            return ctx->createBoolean(true);
        }
        uint32_t index = 0;
        if (parseArrayIndex(k, index)) {
            NEO_PERF_COUNT(array_set_index);
            // 泛型描述符（只含 enumerable/configurable）在新建索引上应得到
            // value=undefined 的数据属性，而不是空洞（§10.4.2.1）。
            Value* elementValue = value != nullptr ? value : ctx->createUndefined();
            if (elementValue == ctx->oomValue()) return elementValue;
            // scope→data 跨域：元素值必须是 data-owned 副本（ADR-065 §4）。
            Value* storedValue = ctx->copyForStorage(elementValue);
            if (storedValue == ctx->oomValue()) return storedValue;
            Property desc{storedValue, writable, enumerable, configurable, nullptr,
                          nullptr};
            Property* existing = d->findElementMutable(index);
            if (existing != nullptr) {
                if (!isCompatiblePropertyDescriptor(*existing, desc)) {
                    return ctx->createBoolean(false);
                }
                *existing = desc;
            } else {
                if (!d->extensible) return ctx->createBoolean(false);
                // 超出当前长度且 length 不可写：无法隐式扩展长度（§10.4.2.1）。
                if (index >= d->length_ && !d->lengthWritable) {
                    return ctx->createBoolean(false);
                }
                d->putElement(index, desc);
            }
            if (index + 1 > d->length_) d->length_ = index + 1;
            return ctx->createBoolean(true);
        }
    }
    return getObjectType()->defineProperty(ctx, self, key, value, writable, enumerable,
                                           configurable);
}

Value* ArrayType::defineAccessor(IContext* ctx, Value* self, Value* key, Value* getter,
                                 Value* setter, bool enumerable, bool configurable) {
    auto* d = static_cast<ArrayData*>(self->data());
    std::string k;
    if (!isSymbolKeyValue(key)) {
        if (Value* err = detail::propertyKeyString(ctx, key, k)) return err;
        if (k == "length") return ctx->createBoolean(false);
        uint32_t index = 0;
        if (parseArrayIndex(k, index)) {
            // scope→data 跨域：访问器函数必须是 data-owned 副本（ADR-065 §4）。
            PinGuard pinGetter;
            PinGuard pinSetter;
            Value* g = getter != nullptr ? ctx->copyForStorage(getter) : nullptr;
            if (g == ctx->oomValue()) return g;
            pinGetter.reset(g);
            Value* s = setter != nullptr ? ctx->copyForStorage(setter) : nullptr;
            if (s == ctx->oomValue()) return s;
            pinSetter.reset(s);
            Property desc{nullptr, false, enumerable, configurable, g, s, true};
            Property* existing = d->findElementMutable(index);
            if (existing != nullptr) {
                if (!isCompatiblePropertyDescriptor(*existing, desc)) {
                    return ctx->createBoolean(false);
                }
                *existing = desc;
            } else {
                if (!d->extensible) return ctx->createBoolean(false);
                if (index >= d->length_ && !d->lengthWritable) {
                    return ctx->createBoolean(false);
                }
                d->putElement(index, desc);
            }
            if (index + 1 > d->length_) d->length_ = index + 1;
            return ctx->createBoolean(true);
        }
    }
    return getObjectType()->defineAccessor(ctx, self, key, getter, setter, enumerable,
                                           configurable);
}

Value* ArrayType::getPrototype(IContext* ctx, Value* self) {
    return getObjectType()->getPrototype(ctx, self);
}

Value* ArrayType::setPrototype(IContext* ctx, Value* self, Value* proto) {
    return getObjectType()->setPrototype(ctx, self, proto);
}

}  // namespace neo::core
