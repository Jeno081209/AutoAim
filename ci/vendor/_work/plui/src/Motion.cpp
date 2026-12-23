// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#include "plui/Motion.hpp"

#include <dlfcn.h>

#include <cstring>

#include <pl/memory/Hook.hpp>

#include "plui/Log.hpp"

namespace plui::motion {
namespace {

// 26.62 实测（反汇编 GameActivityMotionEvent_fromJava 得到，与 BetterZoom 的常量一致）
constexpr uint32_t kCountOffset = 0x38;
constexpr uint32_t kSlotBase = 0x3c;
constexpr uint32_t kSlotStride = 0xd0;
constexpr uint32_t kMaxPointers = 8;  // 引擎侧上限；超出视为异常数据，不动

using FromJavaFn = void (*)(void *env, void *motionEvent, void *outEvent, int32_t arg4,
                            int32_t arg5);

FromJavaFn g_original = nullptr;
std::atomic<uint32_t> *g_mask = nullptr;
std::atomic<bool> g_installed{false};
std::atomic<uint64_t> g_calls{0};
std::atomic<uint64_t> g_stripped{0};
std::atomic<uint32_t> g_lastCount{0};
std::atomic<uint32_t> g_target{0};
int32_t g_lastIds[8] = {-1, -1, -1, -1, -1, -1, -1, -1};

void stripPointers(void *outEvent) {
    if (!outEvent || !g_mask) return;
    const uint32_t mask = g_mask->load(std::memory_order_relaxed);
    if (mask == 0) return;

    auto *base = static_cast<uint8_t *>(outEvent);
    uint32_t count = *reinterpret_cast<uint32_t *>(base + kCountOffset);
    g_lastCount.store(count, std::memory_order_relaxed);
    for (uint32_t i = 0; i < count && i < kMaxPointers; ++i) {
        g_lastIds[i] = *reinterpret_cast<int32_t *>(base + kSlotBase + static_cast<size_t>(i) * kSlotStride);
    }
    if (count == 0 || count > kMaxPointers) return;

    for (uint32_t i = 0; i < count;) {
        uint8_t *slot = base + kSlotBase + static_cast<size_t>(i) * kSlotStride;
        const int32_t id = *reinterpret_cast<int32_t *>(slot);
        if (id >= 0 && id < 32 && (mask & (1u << static_cast<unsigned>(id)))) {
            const uint32_t remaining = count - i - 1;
            if (remaining > 0) {
                std::memmove(slot, slot + kSlotStride, remaining * kSlotStride);
            }
            --count;
            *reinterpret_cast<uint32_t *>(base + kCountOffset) = count;
            g_stripped.fetch_add(1, std::memory_order_relaxed);
        } else {
            ++i;
        }
    }
}

void detour(void *env, void *motionEvent, void *outEvent, int32_t arg4, int32_t arg5) {
    g_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_original) g_original(env, motionEvent, outEvent, arg4, arg5);
    stripPointers(outEvent);
}

} // namespace

bool install(std::atomic<uint32_t> *mask) {
    if (g_installed.load(std::memory_order_relaxed)) return true;
    g_mask = mask;

    // 先走进程全局符号表；启动器可能是 RTLD_LOCAL 加载游戏库，这时要拿已加载句柄再查
    void *target = dlsym(RTLD_DEFAULT, "GameActivityMotionEvent_fromJava");
    if (!target) {
        void *handle = dlopen("libminecraftpe.so", RTLD_NOW | RTLD_NOLOAD);
        if (handle) {
            target = dlsym(handle, "GameActivityMotionEvent_fromJava");
            dlclose(handle);
        }
    }
    if (!target) {
        logf('W', "[motion] GameActivityMotionEvent_fromJava not exported; "
                  "falling back to consume-on-press");
        return false;
    }
    const int rc = pl::memory::hook(target, reinterpret_cast<void *>(&detour),
                                    reinterpret_cast<void **>(&g_original),
                                    pl::memory::HookPriority::Normal);
    if (rc != 0 || !g_original) {
        logf('W', "[motion] hook failed rc=%d; falling back to consume-on-press", rc);
        g_original = nullptr;
        return false;
    }
    g_installed.store(true, std::memory_order_relaxed);
    g_target.store(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(target)), std::memory_order_relaxed);
    logf('I', "[motion] finger-strip bridge installed at %p (count@0x38, slots@0x3c+0xd0)",
         target);
    return true;
}

Stats stats() {
    Stats s{};
    s.calls = g_calls.load(std::memory_order_relaxed);
    s.stripped = g_stripped.load(std::memory_order_relaxed);
    s.lastCount = g_lastCount.load(std::memory_order_relaxed);
    s.targetAddress = g_target.load(std::memory_order_relaxed);
    for (int i = 0; i < 8; ++i) s.lastIds[i] = g_lastIds[i];
    return s;
}

bool installed() { return g_installed.load(std::memory_order_relaxed); }

void shutdown() {
    // 不卸载钩子：解开 inline hook 需要恢复原字节，而游戏可能仍在调用它。
    // 只清掉 mask，让钩子变成纯 pass-through。
    if (g_mask) g_mask->store(0, std::memory_order_relaxed);
    g_mask = nullptr;
    g_installed.store(false, std::memory_order_relaxed);
}

} // namespace plui::motion
