// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#include "plui/Kit.hpp"

#include <algorithm>
#include <memory>
#include <vector>

#include <pl/ModMenu.hpp>

#include "plui/Haptics.hpp"
#include "plui/Icon.hpp"
#include "plui/Motion.hpp"

namespace plui {
namespace {

Options g_options;
bool g_active = false;
bool g_touchRegistered = false;
bool g_moduleRegistered = false;
std::string g_overlayId;
std::unique_ptr<draw::Surface> g_surface;
draw::Frame g_frame;
TouchRouter g_router;
std::vector<std::unique_ptr<Button>> g_buttons;
std::vector<std::unique_ptr<StepSlider>> g_sliders;
SceneFn g_scene;
int g_screenW = 0;
int g_screenH = 0;

constexpr size_t kMaxModuleIdLength = 160;  // 启动器对 module_id 长度有校验

} // namespace

bool init(const Options &options) {
    if (g_active) return true;
    g_options = options;
    if (options.sink) setLogSink(options.sink);
    if (options.haptics && options.vm) haptics::init(options.vm);
    icon::init(options.vm);
    screen::setJavaVm(options.vm);

    if (!g_touchRegistered) {
        // 启动器把回调追加进自己的列表（不是替换），多个 mod 各自注册互不影响；
        // 但返回值是按位或汇总的，所以只有真正命中控件时才返回 true。
        pl::input::registerTouchCallback([](const pl::input::TouchEvent &e) {
            return onTouch(e);
        });
        g_touchRegistered = true;
    }

    // 触摸隔离策略：优先"摘指桥"（不消费、指针表保持连续），
    // 没有这个桥才退回"消费 DOWN"（会有"先按按钮后无法转视角"的已知缺陷）。
    if (options.stripFinger && motion::install(g_router.stripMask())) {
        g_router.setConsume(false);
        logf('I', "[kit] strip bridge active -> touch events are not consumed");
    } else {
        g_router.setConsume(true);
        logf('W', "[kit] strip bridge unavailable -> consuming button presses "
                  "(known limitation: look may stop after pressing a button first)");
    }

    int w = 0, h = 0;
    if (screen::query(w, h)) {
        g_screenW = w;
        g_screenH = h;
    }
    g_active = true;
    logf('I', "[kit] init mod='%s' screen=%dx%d haptics=%d", options.modId.c_str(), g_screenW,
         g_screenH, options.haptics ? 1 : 0);
    return true;
}

void shutdown() {
    g_router.cancelAll();
    motion::shutdown();
    haptics::shutdown();
    if (g_surface) g_surface->hide();
    g_buttons.clear();
    g_sliders.clear();
    g_scene = nullptr;
    g_surface.reset();
    g_overlayId.clear();
    g_moduleRegistered = false;
    g_active = false;
}

bool active() { return g_active; }

const std::string &modId() { return g_options.modId; }

std::string makeId(std::string_view name) {
    std::string id = g_options.modId;
    if (!id.empty()) id.push_back('.');
    id.append(name);
    if (id.size() > kMaxModuleIdLength) id.resize(kMaxModuleIdLength);
    return id;
}

bool registerOverlay(std::string_view name, std::string_view displayName, bool defaultEnabled,
                     bool hideInHudEditor) {
    const std::string id = makeId(name);
    pl::modmenu::ModuleBuilder builder(id, std::string(displayName));
    builder.modId(g_options.modId)
        .description("plui overlay")
        .defaultEnabled(defaultEnabled)
        .hideInHudEditor(hideInHudEditor);

    const bool ok = builder.registerModule();
    attachOverlay(id, ok);
    if (ok) {
        logf('I', "[kit] overlay module '%s' registered", id.c_str());
    } else {
        // 最常见原因：moduleId 已被别的 mod 占用，或 modId 与生命周期 id 不一致。
        logf('E', "[kit] overlay module '%s' REJECTED (duplicate id or modId mismatch); "
                  "overlay will not draw",
             id.c_str());
    }
    return ok;
}

bool attachOverlay(std::string_view moduleId, bool registeredOk) {
    g_overlayId.assign(moduleId);
    g_surface = std::make_unique<draw::Surface>(g_overlayId);
    g_surface->markRegistered(registeredOk);
    g_surface->invalidate();
    g_moduleRegistered = registeredOk;
    if (!registeredOk) {
        logf('E', "[kit] overlay module '%s' was rejected by the launcher; overlay will not draw",
             g_overlayId.c_str());
    }
    return registeredOk;
}

void setScene(SceneFn fn) {
    g_scene = std::move(fn);
    invalidate();
}

void invalidate() {
    if (g_surface) g_surface->invalidate();
}

void tick() {
    if (!g_active) return;

    if (g_screenW <= 0 || g_screenH <= 0) {
        int w = 0, h = 0;
        if (screen::query(w, h)) {
            g_screenW = w;
            g_screenH = h;
        }
    }

    if (!g_surface) return;
    g_frame.clear();
    if (g_scene) g_scene(g_frame);
    for (auto &button : g_buttons) button->draw(g_frame);
    g_surface->submit(g_frame);
}

bool onTouch(const pl::input::TouchEvent &event) {
    if (!g_active) return false;
    return g_router.onTouch(event);
}

Button &addButton(std::string_view id, Rect rect, Style style) {
    auto button = std::make_unique<Button>(makeId(id), rect, style);
    Button &ref = *button;
    g_buttons.push_back(std::move(button));
    g_router.add(&ref);
    invalidate();
    return ref;
}

StepSlider &addSlider(std::string_view id, StepSlider::Spec spec) {
    (void)id;
    auto slider = std::make_unique<StepSlider>(spec);
    StepSlider &ref = *slider;
    g_sliders.push_back(std::move(slider));
    return ref;
}

Button *findButton(std::string_view id) {
    const std::string key = makeId(id);
    for (auto &button : g_buttons) {
        if (button->id() == key) return button.get();
    }
    return nullptr;
}

StepSlider *findSlider(std::string_view id) {
    (void)id;
    return g_sliders.empty() ? nullptr : g_sliders.back().get();
}

TouchRouter &router() { return g_router; }

Rect anchor(float nx, float ny, float sizePx) {
    if (g_screenW <= 0 || g_screenH <= 0) {
        int w = 0, h = 0;
        if (screen::query(w, h)) {
            g_screenW = w;
            g_screenH = h;
        }
    }
    if (g_screenW <= 0 || g_screenH <= 0) return Rect{};
    const float cx = std::clamp(nx, 0.0f, 1.0f) * static_cast<float>(g_screenW);
    const float cy = std::clamp(ny, 0.0f, 1.0f) * static_cast<float>(g_screenH);
    return Rect{cx - sizePx * 0.5f, cy - sizePx * 0.5f, sizePx, sizePx};
}

Status status() {
    Status s;
    s.initialized = g_active;
    s.moduleRegistered = g_moduleRegistered;
    s.screenW = g_screenW;
    s.screenH = g_screenH;
    s.buttons = static_cast<int>(g_buttons.size());
    if (g_surface) {
        s.submitted = g_surface->stats().submitted;
        s.skipped = g_surface->stats().skipped;
    }
    return s;
}

} // namespace plui
