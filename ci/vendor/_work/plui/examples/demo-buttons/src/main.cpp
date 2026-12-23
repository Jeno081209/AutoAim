// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// 示例模组 v0.2：plui kit 的完整用法（同时是给其他开发者抄的模板）
//
// 演示：
//   * 自己用 ModuleBuilder 注册模块（带设置项），再用 attachOverlay 把绘制面绑上去
//   * 设置项：一份声明（Setting）→ 一处落地（apply）→ 一处持久化（Store）
//   * 图标：从 mod 目录的 PNG 解码后 registerImage（也有 registerSvgFile / registerRgba）
//   * 两个按钮：点击开关（带进度）、按住横滑调档（吸附 + 跨档震动 + 越阈值才显示数值）
//   * 深锚点优先的签名解析 + 装钩子前的模块校验
#include <pl/Mod.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "plui/Config.hpp"
#include "plui/Conflict.hpp"
#include "plui/Icon.hpp"
#include "plui/Kit.hpp"

namespace {

using TickFn = void (*)(void *);

TickFn g_originalTick = nullptr;
std::string g_root;
std::string g_logPath;
std::atomic<bool> g_aimOn{false};
std::atomic<bool> g_hapticsOn{true};
plui::Button *g_aimButton = nullptr;
plui::Button *g_attackButton = nullptr;
plui::StepSlider *g_interval = nullptr;
plui::config::Store *g_store = nullptr;

long long nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void logSink(char level, const char *message) {
    if (g_logPath.empty()) return;
    if (FILE *f = fopen(g_logPath.c_str(), "a")) {
        fprintf(f, "[%c] %s\n", level, message);
        fclose(f);
    }
}

// 深锚点（跨 mod 改写函数头也能命中）在前，头部锚点在后
constexpr const char *kNormalTickAnchors[] = {
    "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D1 "
    "54 D0 3B D5 F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? 39",
    "E8 0F 19 FC FD 7B 01 A9 FC 6F 02 A9 FA 67 03 A9 F8 5F 04 A9 F6 57 05 A9 F4 4F 06 A9 "
    "FD 43 00 91 FF C3 09 D1 54 D0 3B D5 F3 03 00 AA 88 16 40 F9",
};

void tickDetour(void *actor) {
    if (g_originalTick) g_originalTick(actor);
    static long long last = 0;
    const long long now = nowMs();
    if (now - last < 16) return;
    last = now;
    plui::tick();
}

void applySetting(std::string_view key, std::string_view value) {
    if (key == "interval" && g_interval) {
        g_interval->setValue(static_cast<float>(std::atoi(std::string(value).c_str())));
    } else if (key == "snap" && g_interval) {
        g_interval->setSnap(value != "0");
    } else if (key == "haptics") {
        g_hapticsOn = (value != "0");
    }
    plui::invalidate();
}

class DemoMod {
public:
    static DemoMod &instance() {
        static DemoMod mod;
        return mod;
    }

    bool load(pl::mod::ModContext &context) {
        g_root = context.modRootPath().string();
        g_logPath = g_root + "/pluidemo.log";
        return true;
    }

    bool enable(pl::mod::ModContext &context) {
        plui::Options options;
        options.vm = context.javaVm();
        options.modId = context.id();
        options.modRoot = g_root;
        options.sink = &logSink;
        plui::init(options);

        // ---- 设置项：声明一次，落地一处，持久化一处 ----
        static plui::config::Store store(g_root + "/pluidemo.cfg");
        store.load();
        g_store = &store;
        const std::vector<plui::config::Setting> settings = {
            {"interval", "攻击间隔(毫秒)", pl::modmenu::ConfigType::SliderInt, "600", "1", "2000", {}},
            {"snap", "按档吸附", pl::modmenu::ConfigType::Toggle, "1", {}, {}, {}},
            {"haptics", "按下震动", pl::modmenu::ConfigType::Toggle, "1", {}, {}, {}},
        };

        // ---- 模块注册：自己建 builder，带上设置项 ----
        const std::string moduleId = plui::makeId("hud");
        pl::modmenu::ModuleBuilder builder(moduleId, "示例按钮");
        builder.modId(plui::modId())
            .description("plui 示例：点击开关 + 按住横滑调档")
            .defaultEnabled(true);
        plui::config::bind(builder, settings, store, &applySetting);
        const bool registered = builder.registerModule();
        plui::attachOverlay(moduleId, registered);

        // ---- 控件 ----
        g_aimButton = &plui::addButton("aim", plui::anchor(0.93f, 0.42f, 120.0f));
        g_aimButton->onTap([] {
            g_aimOn = !g_aimOn.load();
            plui::invalidate();
        });
        g_aimButton->setIcon(plui::makeId("icon.aim"));

        g_attackButton = &plui::addButton("attack", plui::anchor(0.80f, 0.42f, 120.0f));
        g_attackButton->setIcon(plui::makeId("icon.attack"));

        plui::StepSlider::Spec spec;
        spec.minValue = 1.0f;
        spec.maxValue = 2000.0f;
        spec.step = 100.0f;
        spec.pixelsPerUnit = 4.0f;
        spec.snap = true;
        spec.slopPx = 24.0f;
        spec.stepEffect = plui::HapticEffect::Tick;
        g_interval = &plui::addSlider("interval", spec);

        // 先按已保存的设置回放一次
        plui::config::replay(settings, store, &applySetting);

        plui::Button *attack = g_attackButton;
        plui::StepSlider *slider = g_interval;
        attack->onDragStart([slider] { slider->begin(); });
        attack->onDrag([slider](float dx, float) {
            slider->dragBy(dx);
            if (g_store && slider->labelVisible()) {
                g_store->setInt("interval", static_cast<int>(slider->value()));
            }
        });
        attack->onDragEnd([slider](bool) {
            slider->end();
            if (g_store) g_store->flush();
        });

        // ---- 图标：优先 PNG 文件，失败只记日志（不阻塞功能）----
        const std::string png = g_root + "/icon.png";
        const bool aimIcon = plui::icon::registerFile(plui::makeId("icon.aim"), png);
        const bool attackIcon = plui::icon::registerFile(plui::makeId("icon.attack"), png);
        plui::logf(aimIcon && attackIcon ? 'I' : 'W', "[demo] icons aim=%d attack=%d %s", aimIcon,
                   attackIcon, plui::icon::lastError().c_str());

        // ---- 场景：拖动中越过阈值时在按钮上方显示数值 ----
        plui::setScene([](plui::draw::Frame &frame) {
            if (g_aimButton) g_aimButton->setProgress(g_aimOn ? 1.0f : 0.0f, false);
            if (!g_interval || !g_interval->labelVisible()) return;
            const plui::Rect panel = plui::anchor(0.80f, 0.30f, 190.0f);
            frame.roundedRect(panel, 14.0f, plui::Color::rgb(0x10, 0x10, 0x18, 0xE0));
            frame.outline(panel, 2.0f, plui::Color::rgb(0xFF, 0xC0, 0x30, 0xC0));
            frame.sevenSeg(static_cast<int>(g_interval->value()), panel.x + 46.0f,
                           panel.y + 32.0f, 56.0f, plui::Color::rgb(0xFF, 0xC0, 0x30));
        });

        // ---- 签名 + 钩子：深锚点优先，装之前校验目标在游戏模块内 ----
        const std::uintptr_t target = plui::conflict::resolveFirst(
            "NormalTick", std::span<const char *const>(kNormalTickAnchors), "libminecraftpe.so");
        if (target) {
            plui::conflict::installHook(reinterpret_cast<void *>(target),
                                        reinterpret_cast<void *>(&tickDetour),
                                        reinterpret_cast<void **>(&g_originalTick),
                                        plui::conflict::kPriorityNormal, "NormalTick");
        } else {
            plui::logf('E', "[demo] NormalTick unresolved; HUD will not update");
        }

        const plui::Status st = plui::status();
        plui::logf('I', "[demo] ready module=%d screen=%dx%d buttons=%d haptics=%d",
                   st.moduleRegistered ? 1 : 0, st.screenW, st.screenH, st.buttons,
                   g_hapticsOn ? 1 : 0);
        return true;
    }

    bool disable(pl::mod::ModContext &) {
        if (g_store) g_store->flush();
        plui::shutdown();
        return true;
    }

    bool unload(pl::mod::ModContext &) { return true; }
};

} // namespace

PL_REGISTER_MOD(DemoMod, DemoMod::instance())
