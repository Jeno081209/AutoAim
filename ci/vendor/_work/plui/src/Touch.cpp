// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#include "plui/Touch.hpp"

#include <chrono>
#include <cmath>
#include <mutex>

#include <jni.h>

#include "plui/Haptics.hpp"
#include "plui/Log.hpp"

namespace plui {
namespace {

long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// Android MotionEvent action 常量
constexpr int kActionDown = 0;
constexpr int kActionUp = 1;
constexpr int kActionMove = 2;
constexpr int kActionCancel = 3;
constexpr int kActionPointerDown = 5;
constexpr int kActionPointerUp = 6;

// ---------------------------------------------------------------------------
// 屏幕尺寸状态
// ---------------------------------------------------------------------------
JavaVM *g_vm = nullptr;
std::mutex g_screenMu;
int g_w = 0;
int g_h = 0;
int g_observedW = 0;
int g_observedH = 0;
long long g_nextQueryMs = 0;

} // namespace

void screen::setJavaVm(JavaVM *vm) { g_vm = vm; }

namespace screen {

bool query(int &width, int &height) {
    std::lock_guard lock(g_screenMu);
    if (g_w > 0 && g_h > 0) {
        width = g_w;
        height = g_h;
        return true;
    }
    const long long now = nowMs();
    if (now < g_nextQueryMs) return false;
    g_nextQueryMs = now + 1000;

    if (!g_vm) return false;
    JNIEnv *env = nullptr;
    bool attached = false;
    const jint st = g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    if (st == JNI_EDETACHED) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return false;
        attached = true;
    } else if (st != JNI_OK) {
        return false;
    }

    bool ok = false;
    jobject res = nullptr;
    jclass resCls = env->FindClass("android/content/res/Resources");
    if (resCls) {
        jmethodID getSystem = env->GetStaticMethodID(resCls, "getSystem",
                                                    "()Landroid/content/res/Resources;");
        if (getSystem) res = env->CallStaticObjectMethod(resCls, getSystem);
        if (res) {
            jmethodID getDm = env->GetMethodID(resCls, "getDisplayMetrics",
                                               "()Landroid/util/DisplayMetrics;");
            jobject dm = getDm ? env->CallObjectMethod(res, getDm) : nullptr;
            if (dm) {
                jclass dmCls = env->GetObjectClass(dm);
                jfieldID wF = env->GetFieldID(dmCls, "widthPixels", "I");
                jfieldID hF = env->GetFieldID(dmCls, "heightPixels", "I");
                if (wF && hF) {
                    g_w = env->GetIntField(dm, wF);
                    g_h = env->GetIntField(dm, hF);
                    ok = g_w > 0 && g_h > 0;
                }
                env->DeleteLocalRef(dmCls);
                env->DeleteLocalRef(dm);
            }
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (res) env->DeleteLocalRef(res);
    if (resCls) env->DeleteLocalRef(resCls);
    if (attached) g_vm->DetachCurrentThread();

    if (ok) {
        width = g_w;
        height = g_h;
        return true;
    }
    // 兜底：用触摸观测到的最大坐标估计（+1px）
    if (g_observedW > 0 && g_observedH > 0) {
        g_w = g_observedW;
        g_h = g_observedH;
        width = g_w;
        height = g_h;
        logf('W', "[screen] JNI size unavailable, using touch-observed %dx%d", g_w, g_h);
        return true;
    }
    return false;
}

void invalidate() {
    std::lock_guard lock(g_screenMu);
    g_w = 0;
    g_h = 0;
    g_nextQueryMs = 0;
}

int width() {
    int w = 0, h = 0;
    query(w, h);
    return g_w;
}

int height() {
    int w = 0, h = 0;
    query(w, h);
    return g_h;
}

void noteTouch(float x, float y) {
    std::lock_guard lock(g_screenMu);
    const int ix = static_cast<int>(std::ceil(x));
    const int iy = static_cast<int>(std::ceil(y));
    if (ix > g_observedW) g_observedW = ix;
    if (iy > g_observedH) g_observedH = iy;
}

} // namespace screen

// ---------------------------------------------------------------------------
void TouchRouter::add(Button *button) {
    if (!button) return;
    for (auto *b : m_widgets) {
        if (b == button) return;
    }
    m_widgets.push_back(button);
}

void TouchRouter::remove(Button *button) {
    for (auto it = m_widgets.begin(); it != m_widgets.end(); ++it) {
        if (*it == button) {
            m_widgets.erase(it);
            return;
        }
    }
}

Button *TouchRouter::hitTest(float x, float y) const {
    // 后加入的在上层
    for (auto it = m_widgets.rbegin(); it != m_widgets.rend(); ++it) {
        if ((*it)->hitTest(x, y)) return *it;
    }
    return nullptr;
}

TouchRouter::Slot *TouchRouter::slotFor(int pointerId) {
    if (pointerId < 0 || pointerId >= kMaxPointers) return nullptr;
    return &m_slots[static_cast<size_t>(pointerId)];
}


bool TouchRouter::onTouch(const pl::input::TouchEvent &event) {
    screen::noteTouch(event.x, event.y);

    Slot *slot = slotFor(event.pointerId);
    if (!slot) {
        ++m_stats.ignored;
        return false;
    }

    switch (event.action) {
        case kActionDown:
        case kActionPointerDown: {
            // 上一轮如果漏了 UP（Activity 暂停等），当作新手势处理
            if (slot->active && slot->widget) {
                slot->widget->setPressed(false);
                slot->widget->setDragging(false);
            }
            *slot = Slot{};
            Button *hit = hitTest(event.x, event.y);
            if (!hit || !hit->enabled()) return false;
            // 同一个控件同一时刻只被一根手指按住；第二根手指落在上面直接放行，
            // 避免"双指同按一个按钮"被算成两次点击。
            for (int i = 0; i < kMaxPointers; ++i) {
                if (i == event.pointerId) continue;
                if (m_slots[static_cast<size_t>(i)].active &&
                    m_slots[static_cast<size_t>(i)].widget == hit) {
                    ++m_stats.ignored;
                    return false;
                }
            }
            slot->active = true;
            slot->widget = hit;
            slot->downX = slot->lastX = event.x;
            slot->downY = slot->lastY = event.y;
            slot->downMs = nowMs();
            slot->dragging = false;
            hit->setPressed(true);
            if (event.pointerId >= 0 && event.pointerId < 32) {
                m_stripMask.fetch_or(1u << static_cast<unsigned>(event.pointerId),
                                     std::memory_order_relaxed);
            }
            ++m_stats.downs;
            haptics::press();
            return m_consume;
        }
        case kActionMove: {
            if (!slot->active || !slot->widget) return false;
            const float total = std::hypot(event.x - slot->downX, event.y - slot->downY);
            if (!slot->dragging && total > m_slopPx) {
                slot->dragging = true;
                slot->widget->setDragging(true);
                slot->widget->handleDragStart();
            }
            const float dx = event.x - slot->lastX;
            const float dy = event.y - slot->lastY;
            slot->lastX = event.x;
            slot->lastY = event.y;
            // 拖动一律交给控件处理；MOVE 不消费，保证另一根手指能转视角
            if (slot->dragging) slot->widget->handleDrag(dx, dy);
            return false;
        }
        case kActionUp:
        case kActionPointerUp: {
            if (!slot->active || !slot->widget) return false;
            Button *w = slot->widget;
            const bool dragged = slot->dragging;
            const long long elapsed = nowMs() - slot->downMs;
            w->setPressed(false);
            w->setDragging(false);
            if (event.pointerId >= 0 && event.pointerId < 32) {
                m_stripMask.fetch_and(~(1u << static_cast<unsigned>(event.pointerId)),
                                      std::memory_order_relaxed);
            }
            if (dragged) {
                ++m_stats.drags;
                w->handleDragEnd(true);
            } else if (elapsed <= m_tapTimeoutMs) {
                ++m_stats.taps;
                w->handleTap();
                w->handleDragEnd(false);
            } else {
                w->handleDragEnd(false);
            }
            *slot = Slot{};
            return m_consume;
        }
        case kActionCancel: {
            if (event.pointerId >= 0 && event.pointerId < 32) {
                m_stripMask.fetch_and(~(1u << static_cast<unsigned>(event.pointerId)),
                                      std::memory_order_relaxed);
            }
            if (slot->active && slot->widget) {
                slot->widget->setPressed(false);
                slot->widget->setDragging(false);
                slot->widget->handleDragCancel();
            }
            *slot = Slot{};
            return false;
        }
        default:
            ++m_stats.ignored;
            return false;
    }
}

void TouchRouter::cancelAll() {
    m_stripMask.store(0, std::memory_order_relaxed);
    for (auto &slot : m_slots) {
        if (slot.active && slot.widget) {
            slot.widget->setPressed(false);
            slot.widget->setDragging(false);
            slot.widget->handleDragCancel();
        }
        slot = Slot{};
    }
}

} // namespace plui
