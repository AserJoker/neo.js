// MessageValue.h - 跨线程消息的结构化值
//
// MessageValue 是与 Context/GC 无关的纯 C++ 值树/图，可在任意线程构造与销毁。
// postMessage 时把 JS Value 深拷贝成 MessageValue，接收方再还原成自己的 Value；
// 两边不共享任何 Value*/data。
//
// 支持：undefined / null / boolean / number / string / array / 普通对象 /
// Date / Map / Set / RegExp / ArrayBuffer / SharedArrayBuffer / DataView /
// TypedArray，以及循环引用与共享引用（对象图用 id + Reference 表示）。
// SharedArrayBuffer 不复制内存：消息持有一个共享块引用。
//
// 不支持：函数、symbol、bigint、Proxy、WeakMap/WeakSet、Error 等，抛
// DataCloneError。transfer list / MessagePort 转移在后续阶段实现。
//
// Hole 只出现在数组元素位置，用于保留稀疏数组的空洞（还原时跳过该索引）。
//
// 关联 ADR: 010（接口-实现-工厂）、028（infra）

#ifndef NEO_WORKER_MESSAGEVALUE_H
#define NEO_WORKER_MESSAGEVALUE_H

#include "core/SharedBuffer.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace neo::worker {

class MessagePortEndpoint;

enum class MessageValueKind : uint8_t {
    Undefined,
    Null,
    Boolean,
    Number,
    String,
    Array,
    Object,
    Hole,  // 仅用于数组元素位置
    Date,
    Map,
    Set,
    RegExp,
    ArrayBuffer,
    SharedArrayBuffer,  // 共享块：克隆只增引用，不复制内存
    DataView,
    TypedArray,
    Error,        // Error 对象（name/message/stack/cause）
    MessagePort,  // 转移的 MessagePort 端点
    Reference,    // 指向同一消息中 id 为 ref 的已克隆对象（循环/共享引用）
};

struct MessageValue {
    // 默认构造/析构在类外定义：递归容器（vector<MessageValue>）的
    // noexcept/析构若在类内隐式实例化，libstdc++ 会因类型尚未完整而报错。
    MessageValue();
    ~MessageValue();

    MessageValueKind kind = MessageValueKind::Undefined;
    // 对象图节点 id（仅对象类节点非 0）。Reference 用 ref 指向目标 id。
    uint32_t id = 0;
    uint32_t ref = 0;

    bool boolean = false;
    double number = 0.0;
    std::string string;   // String 值 / RegExp source / Error name
    std::string string2;  // RegExp flags / Error message
    std::string stack;    // Error stack（空串表示未定义）

    std::vector<MessageValue> array;                              // Array
    std::vector<std::pair<std::string, MessageValue>> object;     // Object
    std::vector<std::pair<MessageValue, MessageValue>> entries;   // Map
    std::vector<MessageValue> items;                              // Set
    std::vector<uint8_t> bytes;                                   // ArrayBuffer
    std::vector<MessageValue> cause;                              // Error cause（0/1）

    // DataView / TypedArray：buffer 恰好含一个 ArrayBuffer 节点。
    std::vector<MessageValue> buffer;
    size_t byteOffset = 0;
    size_t byteLength = 0;    // DataView
    size_t length = 0;        // TypedArray 元素个数
    uint8_t typedArrayKind = 0;

    // MessagePort 转移端点（与 Context 无关的共享句柄）。
    std::shared_ptr<MessagePortEndpoint> port;

    // SharedArrayBuffer 的共享块；消息在队列中期间持有引用，还原后交给包装对象。
    std::shared_ptr<core::SharedBufferBlock> shared;

    // 定义放在类外：类内定义会在 MessageValue 尚不完整时实例化
    // std::vector<MessageValue> 的析构，libstdc++ 下报 incomplete type。
    static MessageValue undefined();
    static MessageValue null();
    static MessageValue booleanValue(bool b);
    static MessageValue numberValue(double n);
    static MessageValue stringValue(std::string s);
    static MessageValue arrayValue(std::vector<MessageValue> elems);
    static MessageValue objectValue(
        std::vector<std::pair<std::string, MessageValue>> props);
    static MessageValue hole();
    static MessageValue reference(uint32_t id);
};

inline MessageValue MessageValue::undefined() { return MessageValue{}; }
inline MessageValue MessageValue::null() {
    MessageValue v;
    v.kind = MessageValueKind::Null;
    return v;
}
inline MessageValue MessageValue::booleanValue(bool b) {
    MessageValue v;
    v.kind = MessageValueKind::Boolean;
    v.boolean = b;
    return v;
}
inline MessageValue MessageValue::numberValue(double n) {
    MessageValue v;
    v.kind = MessageValueKind::Number;
    v.number = n;
    return v;
}
inline MessageValue MessageValue::stringValue(std::string s) {
    MessageValue v;
    v.kind = MessageValueKind::String;
    v.string = std::move(s);
    return v;
}
inline MessageValue MessageValue::arrayValue(std::vector<MessageValue> elems) {
    MessageValue v;
    v.kind = MessageValueKind::Array;
    v.array = std::move(elems);
    return v;
}
inline MessageValue MessageValue::objectValue(
    std::vector<std::pair<std::string, MessageValue>> props) {
    MessageValue v;
    v.kind = MessageValueKind::Object;
    v.object = std::move(props);
    return v;
}
inline MessageValue MessageValue::hole() {
    MessageValue v;
    v.kind = MessageValueKind::Hole;
    return v;
}
inline MessageValue MessageValue::reference(uint32_t id) {
    MessageValue v;
    v.kind = MessageValueKind::Reference;
    v.ref = id;
    return v;
}

}  // namespace neo::worker

#endif  // NEO_WORKER_MESSAGEVALUE_H
