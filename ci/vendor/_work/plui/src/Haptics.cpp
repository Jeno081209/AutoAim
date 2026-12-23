// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#include "plui/Haptics.hpp"

#include <android/log.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace plui::haptics {
namespace {

constexpr const char *kTag = "plui/haptics";
constexpr long long kMinPulseGapMs = 16;  // ~60 次/秒上限

long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

JavaVM *g_vm = nullptr;
std::mutex g_mu;

jobject g_vibrator = nullptr;      // 全局引用
jclass g_veClass = nullptr;        // android.os.VibrationEffect 全局引用
jmethodID g_createOneShot = nullptr;
jmethodID g_createPredefined = nullptr;
jmethodID g_vibrateEffect = nullptr;
jmethodID g_vibrateLegacy = nullptr;

bool g_broken = false;
long long g_nextRetryMs = 0;
std::atomic<long long> g_lastPulseMs{0};
std::atomic<bool> g_ready{false};

struct ScopedEnv {
    JNIEnv *env = nullptr;
    bool attached = false;

    ScopedEnv() {
        if (!g_vm) return;
        void *e = nullptr;
        const jint st = g_vm->GetEnv(&e, JNI_VERSION_1_6);
        if (st == JNI_OK) {
            env = static_cast<JNIEnv *>(e);
            return;
        }
        if (st == JNI_EDETACHED) {
            JNIEnv *ne = nullptr;
            if (g_vm->AttachCurrentThread(&ne, nullptr) == JNI_OK) {
                env = ne;
                attached = true;
            }
        }
    }
    ~ScopedEnv() {
        if (attached && g_vm) g_vm->DetachCurrentThread();
    }
    ScopedEnv(const ScopedEnv &) = delete;
    ScopedEnv &operator=(const ScopedEnv &) = delete;

    [[nodiscard]] bool ok() const { return env != nullptr; }
};

// 通过 ActivityThread.mActivities 取当前 Activity（游戏自己的 Context，不需要外部传入）。
// 返回**局部引用**：调用方必须在 PushLocalFrame 作用域内使用。
jobject findActivity(JNIEnv *env) {
    jobject found = nullptr;
    jclass atCls = env->FindClass("android/app/ActivityThread");
    if (!atCls) return nullptr;
    jmethodID current = env->GetStaticMethodID(
        atCls, "currentActivityThread", "()Landroid/app/ActivityThread;");
    jobject at = current ? env->CallStaticObjectMethod(atCls, current) : nullptr;
    if (at) {
        jfieldID mapF = env->GetFieldID(atCls, "mActivities", "Landroid/util/ArrayMap;");
        jobject map = mapF ? env->GetObjectField(at, mapF) : nullptr;
        if (map) {
            jclass mapCls = env->GetObjectClass(map);
            jmethodID sizeM = env->GetMethodID(mapCls, "size", "()I");
            jmethodID valueAt = env->GetMethodID(mapCls, "valueAt", "(I)Ljava/lang/Object;");
            if (sizeM && valueAt) {
                const jint n = env->CallIntMethod(map, sizeM);
                for (jint i = n - 1; i >= 0 && !found; --i) {
                    jobject record = env->CallObjectMethod(map, valueAt, i);
                    if (!record) continue;
                    jclass recCls = env->GetObjectClass(record);
                    jfieldID actF = env->GetFieldID(recCls, "activity", "Landroid/app/Activity;");
                    if (actF) {
                        jobject act = env->GetObjectField(record, actF);
                        if (act) found = act;
                    }
                    env->DeleteLocalRef(recCls);
                    env->DeleteLocalRef(record);
                }
            }
            env->DeleteLocalRef(mapCls);
            env->DeleteLocalRef(map);
        }
        env->DeleteLocalRef(at);
    }
    env->DeleteLocalRef(atCls);
    return found;
}

// 持锁调用；返回是否可用。
bool buildLocked(JNIEnv *env) {
    if (env->PushLocalFrame(24) != 0) return false;
    bool ok = false;
    jobject activity = findActivity(env);
    if (activity) {
        jclass actCls = env->GetObjectClass(activity);
        jmethodID getService = env->GetMethodID(
            actCls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
        if (getService) {
            jstring name = env->NewStringUTF("vibrator");
            jobject service = env->CallObjectMethod(activity, getService, name);
            if (service) {
                g_vibrator = env->NewGlobalRef(service);
            }
            env->DeleteLocalRef(name);
        }
        env->DeleteLocalRef(actCls);
        env->DeleteLocalRef(activity);
    }
    if (g_vibrator) {
        jclass vibCls = env->GetObjectClass(g_vibrator);
        g_vibrateEffect = env->GetMethodID(vibCls, "vibrate", "(Landroid/os/VibrationEffect;)V");
        g_vibrateLegacy = env->GetMethodID(vibCls, "vibrate", "(J)V");
        env->DeleteLocalRef(vibCls);

        jclass veCls = env->FindClass("android/os/VibrationEffect");
        if (veCls) {
            g_veClass = static_cast<jclass>(env->NewGlobalRef(veCls));
            g_createOneShot = env->GetStaticMethodID(
                veCls, "createOneShot", "(JI)Landroid/os/VibrationEffect;");
            g_createPredefined = env->GetStaticMethodID(
                veCls, "createPredefined", "(I)Landroid/os/VibrationEffect;");
            env->DeleteLocalRef(veCls);
        }
        ok = g_vibrateLegacy != nullptr || g_vibrateEffect != nullptr;
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->PopLocalFrame(nullptr);
    return ok;
}

void releaseLocked() {
    if (g_vibrator) {
        ScopedEnv e;
        if (e.ok()) e.env->DeleteGlobalRef(g_vibrator);
        g_vibrator = nullptr;
    }
    if (g_veClass) {
        ScopedEnv e;
        if (e.ok()) e.env->DeleteGlobalRef(g_veClass);
        g_veClass = nullptr;
    }
    g_vibrateEffect = nullptr;
    g_vibrateLegacy = nullptr;
    g_createOneShot = nullptr;
    g_createPredefined = nullptr;
    g_ready.store(false, std::memory_order_relaxed);
}

} // namespace

void init(JavaVM *vm) {
    std::lock_guard lock(g_mu);
    g_vm = vm;
    g_broken = false;
    g_nextRetryMs = 0;
}

bool prepare() {
    std::lock_guard lock(g_mu);
    if (g_ready.load(std::memory_order_relaxed)) return true;
    if (g_broken || !g_vm) return false;
    const long long now = nowMs();
    if (now < g_nextRetryMs) return false;

    ScopedEnv e;
    if (!e.ok()) {
        g_nextRetryMs = now + 2000;
        return false;
    }
    if (buildLocked(e.env)) {
        g_ready.store(true, std::memory_order_relaxed);
        __android_log_print(ANDROID_LOG_INFO, kTag, "vibrator ready");
        return true;
    }
    // 第一次失败通常是 Activity 还没起来；连续 15 秒都失败就认定不可用。
    static int attempts = 0;
    if (++attempts > 8) {
        g_broken = true;
        __android_log_print(ANDROID_LOG_WARN, kTag, "vibrator unavailable, disabled");
        return false;
    }
    g_nextRetryMs = now + 2000;
    return false;
}

bool available() {
    if (g_ready.load(std::memory_order_relaxed)) return true;
    return prepare();
}

void pulse(const Pulse &p) {
    if (p.effect == HapticEffect::Off) return;
    if (!prepare()) return;

    const long long now = nowMs();
    const long long last = g_lastPulseMs.load(std::memory_order_relaxed);
    if (now - last < kMinPulseGapMs) return;
    g_lastPulseMs.store(now, std::memory_order_relaxed);

    std::lock_guard lock(g_mu);
    if (!g_vibrator) return;
    ScopedEnv e;
    if (!e.ok()) return;
    JNIEnv *env = e.env;

    const bool wantPredefined =
        static_cast<int>(p.effect) >= 0 && g_veClass && g_createPredefined && g_vibrateEffect;
    if (wantPredefined) {
        jobject effect = env->CallStaticObjectMethod(
            g_veClass, g_createPredefined, static_cast<jint>(p.effect));
        if (effect) {
            env->CallVoidMethod(g_vibrator, g_vibrateEffect, effect);
            env->DeleteLocalRef(effect);
        }
    } else if (g_veClass && g_createOneShot && g_vibrateEffect) {
        const jint amplitude = static_cast<jint>(std::clamp(p.amplitude, 1, 255));
        const jlong duration = static_cast<jlong>(std::clamp(p.durationMs, 1, 500));
        jobject effect = env->CallStaticObjectMethod(
            g_veClass, g_createOneShot, duration, amplitude);
        if (effect) {
            env->CallVoidMethod(g_vibrator, g_vibrateEffect, effect);
            env->DeleteLocalRef(effect);
        }
    } else if (g_vibrateLegacy) {
        env->CallVoidMethod(g_vibrator, g_vibrateLegacy,
                            static_cast<jlong>(std::clamp(p.durationMs, 1, 500)));
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        g_broken = true;  // 权限被拒/OEM 限制：不再重试，静默降级
    }
}

void press() {
    Pulse p;
    p.effect = HapticEffect::OneShot;
    p.amplitude = 90;
    p.durationMs = 10;
    pulse(p);
}

void step() {
    Pulse p;
    p.effect = HapticEffect::Tick;
    pulse(p);
}

void deny() {
    Pulse p;
    p.effect = HapticEffect::DoubleClick;
    pulse(p);
}

void release() {}

void shutdown() {
    std::lock_guard lock(g_mu);
    releaseLocked();
    g_vm = nullptr;
    g_broken = true;
}

} // namespace plui::haptics
