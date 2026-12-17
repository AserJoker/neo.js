// PerfProbe.cpp - 性能探针实现（slot 注册 / 累加 / JSON dump）
//
// 纳秒时钟经 infra::monotonicNowNs()（实现在 SteadyClock.cpp），保持 chrono 收口。
// 关闭 NEO_PERF_PROBE 时本文件仍编译，但没有任何 slot 注册，dump 为空。
//
// 关联 ADR: 010（接口-实现-工厂）、027（FFI 收口）

#include "infra/PerfProbe.h"

#include "infra/IClock.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace neo::infra {

namespace {

// 环境变量读取收口：MSVC 下 getenv 被 -Werror 判为不安全，用 _dupenv_s。
std::string readEnv(const char* name) {
#if defined(_WIN32)
    char* value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, name) == 0 && value != nullptr) {
        std::string result(value);
        std::free(value);
        return result;
    }
    return {};
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
#endif
}

FILE* openOutput(const std::string& path) {
#if defined(_WIN32)
    FILE* file = nullptr;
    if (fopen_s(&file, path.c_str(), "w") != 0) return nullptr;
    return file;
#else
    return std::fopen(path.c_str(), "w");
#endif
}

std::mutex& registryMutex() {
    static std::mutex mutex;
    return mutex;
}

std::vector<PerfSlot*>& registry() {
    static std::vector<PerfSlot*> slots;
    return slots;
}

bool& atexitRegistered() {
    static bool registered = false;
    return registered;
}

void perfDumpAtExit() {
    if (!readEnv("NEO_PERF_OUT").empty()) perfDump();
}

}  // namespace

void registerPerfSlot(PerfSlot* slot) {
    if (slot == nullptr) return;
    std::lock_guard<std::mutex> lock(registryMutex());
    registry().push_back(slot);
    if (!atexitRegistered()) {
        atexitRegistered() = true;
        std::atexit(perfDumpAtExit);
    }
}

void perfCount(PerfSlot* slot, uint64_t n) {
    if (slot != nullptr) {
        slot->count.fetch_add(n, std::memory_order_relaxed);
    }
}

void perfGauge(PerfSlot* slot, uint64_t value) {
    if (slot != nullptr) {
        slot->gauge.store(value, std::memory_order_relaxed);
    }
}

PerfScope::PerfScope(PerfSlot* slot)
    : slot_(slot), startNs_(slot != nullptr ? monotonicNowNs() : 0) {}

PerfScope::~PerfScope() {
    if (slot_ == nullptr) return;
    const uint64_t elapsed = monotonicNowNs() - startNs_;
    slot_->ns.fetch_add(elapsed, std::memory_order_relaxed);
    slot_->calls.fetch_add(1, std::memory_order_relaxed);
}

bool perfRead(const char* name, PerfSnapshot& out) {
    if (name == nullptr) return false;
    std::lock_guard<std::mutex> lock(registryMutex());
    for (const PerfSlot* slot : registry()) {
        if (std::string_view(slot->name) != name) continue;
        out.calls = slot->calls.load(std::memory_order_relaxed);
        out.ns = slot->ns.load(std::memory_order_relaxed);
        out.count = slot->count.load(std::memory_order_relaxed);
        out.gauge = slot->gauge.load(std::memory_order_relaxed);
        return true;
    }
    return false;
}

void perfReset() {
    std::lock_guard<std::mutex> lock(registryMutex());
    for (PerfSlot* slot : registry()) {
        slot->calls.store(0, std::memory_order_relaxed);
        slot->ns.store(0, std::memory_order_relaxed);
        slot->count.store(0, std::memory_order_relaxed);
        slot->gauge.store(0, std::memory_order_relaxed);
    }
}

void perfDump() {
    std::vector<PerfSlot*> slots;
    {
        std::lock_guard<std::mutex> lock(registryMutex());
        slots = registry();
    }
    std::sort(slots.begin(), slots.end(), [](const PerfSlot* a, const PerfSlot* b) {
        return a->ns.load(std::memory_order_relaxed) >
               b->ns.load(std::memory_order_relaxed);
    });

    const std::string out = readEnv("NEO_PERF_OUT");
    FILE* file = !out.empty() ? openOutput(out) : stderr;
    if (file == nullptr) file = stderr;

    for (const PerfSlot* slot : slots) {
        std::fprintf(
            file,
            "{\"name\":\"%s\",\"calls\":%llu,\"ns\":%llu,\"count\":%llu,"
            "\"gauge\":%llu}\n",
            slot->name,
            static_cast<unsigned long long>(
                slot->calls.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                slot->ns.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                slot->count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                slot->gauge.load(std::memory_order_relaxed)));
    }
    if (file != stderr) std::fclose(file);
}

}  // namespace neo::infra
