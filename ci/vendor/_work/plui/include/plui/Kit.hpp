// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Kit.hpp —— 统一入口：一次 init，控件/触摸/绘制/震动全部就位
//
// 最小用法（战斗辅助这类 mod）：
//
//   plui::Options opt;
//   opt.vm = context.javaVm();
//   opt.modId = context.id();
//   opt.modRoot = context.modRootPath().string();
//   opt.sink = myLogSink;                       // 可选，不设则走 logcat
//   plui::init(opt);
//   plui::registerOverlay("hud", "悬浮按钮");    // moduleId 自动变成 "<modId>.hud"
//   auto &btn = plui::addButton("aim", plui::anchor(0.93f, 0.42f, 120));
//   btn.setIcon("my.icon");
//   btn.onTap([]{ ... });
//   plui::setScene([](plui::draw::Frame &f){ /* 需要额外绘制时才有 */ });
//   // tick 里：plui::tick();
//   // 触摸：pl::input::registerTouchCallback 由 kit 自己注册，无需重复注册
//
// 单独运行时（只有这一个 mod）行为完全一致：kit 不依赖任何其他 mod 存在。
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <jni.h>
#include <pl/Input.hpp>

#include "plui/Draw.hpp"
#include "plui/Log.hpp"
#include "plui/Touch.hpp"
#include "plui/Widget.hpp"

namespace plui {

struct Options {
    JavaVM *vm{nullptr};
    std::string modId;      // 必须等于启动器的生命周期 id（manifest 的 name / 目录名）
    std::string modRoot;    // mod 根目录（资源、配置）
    LogSink sink{nullptr};  // 可选：接到宿主 mod 自己的日志文件
    bool haptics{true};
    // 优先用"摘指桥"让游戏看不见按钮手指（多指转视角不受影响）；
    // 该构建没有这个桥时自动退回"消费 DOWN"策略。
    bool stripFinger{true};
};

bool init(const Options &options);
void shutdown();
[[nodiscard]] bool active();
[[nodiscard]] const std::string &modId();

// 模块 id 命名空间化："<modId>.<name>"，并截断到启动器允许的长度。
std::string makeId(std::string_view name);

// 注册一个 overlay 模块。返回是否成功；失败会写明原因（重复 id / modId 不匹配等）。
// 成功后所有绘制都提交到这个 moduleId。
bool registerOverlay(std::string_view name, std::string_view displayName,
                     bool defaultEnabled = true, bool hideInHudEditor = false);

// 宿主自己用 ModuleBuilder 注册模块（能带设置项）后，把 overlay 绘制面绑到该 moduleId。
// registeredOk = registerModule() 的返回值；false 时 kit 会记一条明确日志。
bool attachOverlay(std::string_view moduleId, bool registeredOk);

using SceneFn = std::function<void(draw::Frame &)>;
void setScene(SceneFn fn);

// 强制下一次 tick 重新提交（内容没变也提交）
void invalidate();

// 每 tick 调一次：更新屏幕尺寸 → 生成场景 → 提交（自带节流）
void tick();

// 触摸入口。kit 在 init() 时已把 pl::input::registerTouchCallback 指向这里；
// 宿主不要重复注册，否则同一事件会被处理两次。
bool onTouch(const pl::input::TouchEvent &event);

Button &addButton(std::string_view id, Rect rect, Style style = {});
StepSlider &addSlider(std::string_view id, StepSlider::Spec spec);
Button *findButton(std::string_view id);
StepSlider *findSlider(std::string_view id);
TouchRouter &router();

// 千分比定位：nx/ny ∈ [0,1]，sizePx 为按钮边长；返回屏幕像素矩形。
Rect anchor(float nx, float ny, float sizePx);

struct Status {
    bool initialized{false};
    bool moduleRegistered{false};
    int screenW{0};
    int screenH{0};
    uint64_t submitted{0};
    uint64_t skipped{0};
    int buttons{0};
};
Status status();

} // namespace plui
