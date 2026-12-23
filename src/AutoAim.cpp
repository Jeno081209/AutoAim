// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// AutoAim —— 攻击时自动瞄准最近的实体（MC Bedrock 1.26.60 ~ 1.26.70 / arm64-v8a）
//
// 目标选择（使用者的规则）：
//   1. 优先吸"最近攻击过的生物"，只要它还在攻击范围内；
//   2. 否则吸范围内最近的生物；
//   3. 都不满足时，退回引擎本次攻击的目标（它按定义就在攻击范围内）。
// 过滤：玩家/生物开关、排除掉落物等非活物（RTTI 类型名）、可选的遮挡检测。
//
// 生效方式：钩 LocalPlayerApplyTurnDelta（引擎自己的相机转向输入管线），
// 把"当前朝向 → 目标"的修正量叠进 delta。实测 delta=(pitch,yaw)、单位为度、pitch 轴反向。
// 绝不自己跨线程调引擎函数（那是 v0.8.0 崩溃的原因）。

#include "AutoAim.hpp"

#include <pladdr.hpp>
#include "Language.hpp"
#include "Offsets.hpp"
#include "Signatures.hpp"

#include "plui/Motion.hpp"

#include <pl/Input.hpp>
#include <pl/Logger.hpp>
#include <pl/ModMenu.hpp>
#include <pl/memory/Hook.hpp>
#include <pl/memory/Signature.hpp>

#include <android/log.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <jni.h>

#include <algorithm>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace autoaim {
namespace {

constexpr const char *kTag = "AutoAim";
// 按钮单独挂在一个模块下：启动器（Do-A-Barrel-Roll 就是这么做的）通过
// pl::modmenu::setModuleEnabled(模块, false) 来让该模块的按钮从 HUD 消失。
// 这样断开按钮显隐就不会连带把设置项一起关掉。
constexpr const char *kHudModuleId = "AutoAimHud";
constexpr const char *kAttackModuleId = "AutoAimAttack";
constexpr const char *kAttackHudModuleId = "AutoAimAttackHud";
constexpr const char *kGameLib = "libminecraftpe.so";

constexpr float kEyeHeight = 1.62f;
constexpr float kTargetCenterHeight = 0.5f;   // 找不到碰撞箱时的兜底（取矮一些，小生物也打得到）
constexpr int kSettleDelayMs = 5000;
constexpr long long kRefreshIntervalMs = 100;
constexpr float kMaxRange = 32.0f;
constexpr float kDefaultTurnSpeed = 12.0f;   // 每次调用最多转多少度
constexpr float kDefaultSmoothing = 100.0f;  // 0=生硬跟随；100 = 旧版"最柔"的手感
constexpr int kMaxCandidates = 64;

void refreshHudButton();   // 只在游戏线程调用（tick 里统一提交）
// 其它线程（触摸回调、配置回调、加载）不直接提交绘制命令 —— 只置脏，
// 由 normalTick 在游戏线程统一提交。避免跨线程调用启动器的 submitDrawCommands
// 导致其内部结构被并发改写（这类问题的表现就是 libc_malloc 里的堆损坏）。
std::atomic<bool> g_hudDirty{true};
inline void markHudDirty() { g_hudDirty.store(true, std::memory_order_relaxed); }

struct Vec3 { float x, y, z; };
struct Vec2 { float x, y; };
struct BlockPos { int x, y, z; };

struct DistanceSortedActor { void *actor; float distance; float pad; };
struct ActorVec { DistanceSortedActor *begin; DistanceSortedActor *end; DistanceSortedActor *cap; };

using AttackFn = bool (*)(void *gameMode, void *target, int a2, void *a3);
using ApplyTurnDeltaFn = void (*)(void *self, void *delta);
using FetchNearbyFn = ActorVec (*)(void *actor, Vec3 *extent, int filter);
using IsPlayerFn = bool (*)(void *actor);
using IsSolidBlockingBlockFn = bool (*)(void *blockSource, BlockPos *pos);
using NormalTickFn = void (*)(void *actor);

// 按构建选择的对象布局（同一份 .so 支持 26.60/26.62/26.66/26.70）。
// 26.70 的证据：lib/26.70 反汇编 + _work/terminus-2670-ref/src/runtime/CombatTargets2670.hpp。
//   Actor AABB       0x230 -> 0x238（FetchNearby 0xf58fa38: ldr x8,[x0,#0x238]）
//   Actor rotation   0x238 -> 0x240
//   Actor categories 0x220 -> 0x228（getter/setter 0xf576d54: ldr/str w,[x0,#0x228]）
//   Player+GameMode  0xA08 -> 0xA20（getter 0xfc18e60: ldr x0,[x0,#0xa20]; ret）
//   未变：Actor+0x1E0 -> Dimension+0xD0 -> BlockSource；GameMode+0x8 -> Player。
struct BuildLayout {
    std::size_t actorAabbComponent;
    std::size_t actorRotationComponent;
    std::size_t actorCategories;
    std::size_t actorDimension;
    std::size_t dimensionBlockSource;
    std::size_t gameModePlayer;   // GameMode + 0x8
    std::size_t playerGameMode;   // Player + 0xA08 / 0xA20
    // Actor 受击冷却倒计时（int，tick）：被伤害时写 10，每 tick 减 1 到 0。
    // 26.60/26.62/26.66/26.70 四库各自按机器码核对，唯一命中序列：
    //   ldr w8,[x19,#0x1b4]; subs w8,w8,#1; b.mi skip; str w8,[x19,#0x1b4]
    // 地址：26.60 0xfa8302c / 26.62 0xfa83718 / 26.66 0xfa83c60 / 26.70 0xf2aa6a8；
    // 受伤写 10：26.60 0xaf606e0 / 26.62 0xaf60a20 / 26.66 0xaf60d90 / 26.70 0xa4d5534。
    // 26.70 伤害分支 0xf2abf58 也是 `ldr w8,[x20,#0x1b4]; cmp w8,#0x1; b.lt`（>=1 进冷却分支）。
    std::size_t actorHurtTime;
    bool rttiClassNames;          // 26.70 起类名字符串被剥离，功能判断不能靠 rttiName
};

constexpr BuildLayout kLayoutLegacy{
    offsets::kActorAabbComponent, offsets::kActorRotationComponent,
    offsets::kActorCategories, offsets::kActorDimension,
    offsets::kDimensionBlockSource, offsets::kGameModePlayer, 0xa08, 0x1b4, true};
constexpr BuildLayout kLayout2670{0x238, 0x240, 0x228, 0x1e0, 0xd0, 0x8, 0xa20, 0x1b4, false};

const BuildLayout &layout();

std::atomic<bool> g_enabled{true};
std::atomic<float> g_range{16.0f};
std::atomic<bool> g_targetPlayers{false};
std::atomic<bool> g_targetMobs{true};
std::atomic<bool> g_visibleOnly{true};   // true = 只吸"没被方块挡住"的生物（默认开）
// 准星落在目标碰撞箱内时不再把镜头拉向箱体中心（"箱内自由瞄准"）。
// 使用者 2026-11-14 提出的需求：吸附到位后允许准星在箱体内随意转动，离开箱体才重新吸附。
std::atomic<bool> g_freeAimInBox{true};
// 实体分类筛选（2026-11-14 需求）：
std::atomic<bool> g_hostileOnly{false};        // true = 只吸带"敌对"分类位的生物
std::atomic<bool> g_skipUnattackable{true};    // true = 跳过非生存模式的玩家（创造/旁观/冒险）
std::atomic<float> g_turnSpeed{kDefaultTurnSpeed};
std::atomic<float> g_smoothing{kDefaultSmoothing};   // 0=立刻到位，越大越柔（上限 200）
std::atomic<bool> g_aimOnAttack{true};               // 攻击时是否也吸附
// 菜单/按钮注册是否已经完成。注册过程中回调会同步进来，
// 这时候再回调 preloader 的菜单 API 会重入并破坏其内部状态（v2.0.0 启动崩溃的教训）。
std::atomic<bool> g_menuReady{false};
// "隐藏悬浮按钮"：只影响按钮本身，绝不动"始终保持吸附"的功能状态。

// 自绘悬浮按钮（参考 BetterZoom：模块 draw commands + 引擎导出的触摸桥）
JavaVM *g_javaVm = nullptr;
int g_hudWidth = 0;
int g_hudHeight = 0;
struct HudRect { float x = 0, y = 0, w = 0, h = 0; };
struct HudButton {
    const char *imageId;
    const char *fileName;
    std::atomic<int> x;
    std::atomic<int> y;
    std::atomic<int> size;
    std::atomic<int> opacity;
    std::atomic<bool> hidden;
    bool iconReady = false;
    HudRect rect{};
};

// 0 = 吸附开关，1 = 自动攻击开关
HudButton g_buttons[2] = {
    {"autoaim.aim", "icon.png", {930}, {420}, {120}, {80}, {false}},
    {"autoaim.attack", "attack_icon.png", {800}, {420}, {120}, {80}, {false}},
};

// 多点触控：按 pointerId 跟踪"这根手指是不是按在按钮上"
constexpr float kTapSlop = 24.0f;
constexpr long long kTapTimeoutMs = 800;
struct PointerSlot {
    bool tracked = false;
    bool moved = false;
    int button = -1;
    float downX = 0;
    float downY = 0;
    float lastX = 0;
    long long downMs = 0;
};
PointerSlot g_pointers[10];

// 按下反馈：按位记录当前被按住的按钮（bit0=瞄准按钮, bit1=攻击按钮）
std::atomic<int> g_pressedMask{0};
// 只有"拖动超过阈值"时才显示间隔数值面板
std::atomic<bool> g_adjustVisible{false};
std::atomic<long long> g_pressedAtMs{0};

// 按住"攻击"按钮左右滑动 -> 调整攻击间隔；调整期间在按钮旁显示数值
std::atomic<bool> g_adjustingInterval{false};
std::atomic<int> g_adjustPointerId{-1};
constexpr float kIntervalMsPerPixel = 4.0f;

// 吸附（按步长对齐）与震动
// 照 BetterZoom 2.5.7 的设置语义：
//   detents（吸附）、Detent Strength (%)（0=连续, 100=完全吸附, 默认 45）、
//   hapticStepPercent（步长，这里用毫秒表达）、slideHaptics（震动开关）
std::atomic<bool> g_hudEnabled{true};         // "吸附按钮"模块是否启用
std::atomic<bool> g_attackHudEnabled{true};   // "攻击按钮"模块是否启用
// 与 BetterZoom 2.5.7 的 ZoomSettings 对齐：
//   snapZoom / hapticStepPercent(10) /
// 我们的"倍率"域换成毫秒域，所以步长使用 detentStepMs（默认 100ms，按需求定）。
std::atomic<bool> g_snapZoom{true};
std::atomic<int> g_detentStepMs{100};
std::atomic<bool> g_slideHaptics{true};
std::atomic<bool> g_pressHaptics{true};   // 按下按钮时的震动反馈（两个按钮都适用）
std::atomic<int> g_hapticEffect{3};
std::atomic<int> g_hapticAmplitude{110};
std::atomic<int> g_hapticDurationMs{16};
long long g_lastPulseMs = 0;
float g_adjustValueF = 200.0f;

std::atomic<int> g_holdMs{400};                      // 攻击后保持吸附多少毫秒

std::atomic<bool> g_alwaysAim{false};     // 悬浮按钮控制：始终保持吸附

AttackFn g_attackOriginal = nullptr;
void *g_attackTarget = nullptr;
ApplyTurnDeltaFn g_applyTurnDeltaOriginal = nullptr;
void *g_applyTurnDeltaTarget = nullptr;
FetchNearbyFn g_fetchNearby = nullptr;
IsPlayerFn g_isPlayer = nullptr;
// 引擎自己的"取 BlockSource"辅助函数（内部会先锁 Actor+0x1e8 的弱引用再读 +0x1e0）。
// 我们不再自己拼那条链 —— 那正是脏值的来源。
// 引擎每次调用 IsSolidBlockingBlock 时，第一个参数就是它自己认可的 BlockSource。
// 我们把它缓存下来用于视线判定 —— 指针来源 100% 来自引擎现场，不再自己拼链。
IsSolidBlockingBlockFn g_isSolidBlockingBlock = nullptr;
NormalTickFn g_normalTickOriginal = nullptr;
void *g_normalTickTarget = nullptr;

// 引擎自己调用 applyTurnDelta 时传进来的那个 self —— 它是"真正的 LocalPlayer"。
// 我们只在这个指针上做主动驱动，避免在别的对象上乱调引擎函数（v0.8.0 崩溃的根）。
std::atomic<void *> g_engineLocalPlayer{nullptr};

// ---- 自动攻击（独立模块）----
std::atomic<bool> g_autoAttack{false};
// 悬浮按钮的"布防"状态（2026-11-21）。菜单里的模块开关是总开关，按钮控制布防，
// 两者都为真才真的挥击。原因：启动器不保存我们的运行态，重开 modmenu 时会按它自己的
// 开关状态回放 onToggle(1)；如果按钮直接改模块开关，就会被这次回放重新打开。
std::atomic<bool> g_autoAttackArmed{true};
// 快捷键：原始按键回调路径（音量键只有这条路能拿到），键码可"录制"。
// 默认 24=音量上（自动攻击）/25=音量下（始终吸附）。
std::atomic<int> g_keyAttackCode{24};
std::atomic<int> g_keyAimCode{25};
// 0=不在录制，1=录制自动攻击键，2=录制始终吸附键
std::atomic<int> g_captureAction{0};
// 快捷键控制总开关（分模块）：关掉后对应模块的录制项折叠、按键也不生效。
std::atomic<bool> g_hotkeyAimEnabled{true};
std::atomic<bool> g_hotkeyAttackEnabled{true};
std::atomic<bool> g_keyAttackHeld{false}, g_keyAimHeld{false};
inline bool autoAttackActive() {
    // 两处都为真才出手（使用者 2026-11-21 明确要求）：
    // 菜单开关 = 总开关；布防位 = 悬浮按钮/快捷键的开关。任一为假都不攻击。
    return g_autoAttack.load(std::memory_order_relaxed) &&
           g_autoAttackArmed.load(std::memory_order_relaxed);
}
std::atomic<int> g_autoAttackIntervalMs{200};
std::atomic<float> g_autoAttackRange{6.5f};
std::atomic<int> g_autoAttackCount{0};
// 用于区分"引擎自己调用的攻击"与"我们合成出来的攻击"：合成调用期间置位
std::atomic<bool> g_inSyntheticAttack{false};
// 攻击后静默窗口：在这段时间内不注入吸附（0 = 窗口已过）
std::atomic<bool> g_postAttackBlock{false};        // 默认关
std::atomic<int> g_postAttackBlockMs{200};         // 默认 200ms（范围 200..10000）
std::atomic<long long> g_aimBlockUntilMs{0};
// 范围打击（多点连续打击）：对主目标之外、半径内的目标各调一次引擎攻击。
// 依据：2026-11-16 使用者实测"攻击没有角度限制"（宽松环境下服务端不按朝向丢弃）。
std::atomic<bool> g_sweep{true};           // 默认开（2026-12-20）
std::atomic<float> g_sweepRadius{6.5f};    // 1..8 格
std::atomic<int> g_sweepMax{32};           // 1..64 个目标
std::atomic<bool> g_sweepManual{true};     // 手动攻击也触发范围打击（默认开）
// 攻击随机化（2.60.0，参照 _work/autoaim-ka/src/ka/Ka.cpp 的 hit jitter 与随机 CPS）：
// 目的是降低"固定落点 + 固定节拍 + 完美中心"的机器特征，不保证不被具体服务器检测。
std::atomic<bool> g_hitJitter{true};          // 攻击落点随机化（默认开）
std::atomic<float> g_hitJitterPct{50.0f};     // 相对半边长度的抖动半径百分比（0..80）
std::atomic<bool> g_cpsRandom{true};          // CPS/攻击间隔随机化（默认开）
std::atomic<float> g_cpsVariancePct{20.0f};   // 间隔波动幅度百分比（0..50）
// 受击冷却检查（2.60.1）：原版实体受击后 hurtTime=10 每 tick 减 1；>0 期间不再出手，
// 避免在无敌窗口内浪费耐久（自动攻击/范围打击跳过该目标，手动攻击直接取消本次调用）。
std::atomic<bool> g_hurtCheck{true};
// 从真实攻击里学到的 GameMode*（引擎自己传进来的那个，不猜）
std::atomic<void *> g_gameMode{nullptr};
std::atomic<std::uintptr_t> g_moduleBase{0};

std::atomic<void *> g_lastAttacked{nullptr};
std::atomic<long long> g_lastAttackedMs{0};

std::atomic<bool> g_installed{false};
std::atomic<bool> g_watchStop{false};
std::mutex g_installMutex;
pthread_t g_watchThread{};
std::atomic<bool> g_watchRunning{false};

std::string g_logPath;

std::atomic<int> g_attackCount{0};
std::atomic<int> g_selfFailCount{0};
std::atomic<int> g_turnCalls{0};

long long nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

float wrapDeg(float v) {
    while (v > 180.0f) v -= 360.0f;
    while (v <= -180.0f) v += 360.0f;
    return v;
}

namespace {
std::mutex g_logMutex;
FILE *g_logFile = nullptr;
}

// ---------------------------------------------------------------------------
// 设置持久化（2026-11-14 使用者反馈：重进游戏设置全被重置）
//
// 启动器的 Mod Menu 只负责"显示 + 回调"，**不保存**任何值（实测：重开后既不回放
// onConfigChanged，也没有任何文件记录我们的模块 id）。所以持久化必须模组自己做：
//   · 值变了就整份重写 <mod root>/autoaim.cfg（key=value）；
//   · 启动时先读，把存档值当作菜单项的默认值（defaultValue），这样界面显示也是对的；
//   · 再把存档值回放一遍到各个 onConfigChanged（静默，不刷日志），让全局变量生效。
// 模块开关存成 module:<moduleId>=1/0，用 defaultEnabled 恢复。
// ---------------------------------------------------------------------------
void logLine(char level, const char *fmt, ...);   // 定义在后面
void clearAim();                                  // 定义在后面
std::string g_cfgPath;
std::map<std::string, std::string> g_cfg;
bool g_cfgQuiet = false;

std::string cfgDef(std::string_view key, std::string_view def) {
    const auto it = g_cfg.find(std::string(key));
    return it != g_cfg.end() ? it->second : std::string(def);
}
bool cfgOn(std::string_view moduleId, bool def) {
    const auto it = g_cfg.find("module:" + std::string(moduleId));
    if (it == g_cfg.end()) return def;
    return it->second == "1" || it->second == "true";
}
void cfgStore() {
    if (g_cfgPath.empty()) return;
    // 临时文件 + rename：进程在写盘途中被杀也不会留下半截 cfg（2026-11-21 规范化）。
    const std::string tmp = g_cfgPath + ".tmp";
    FILE *f = fopen(tmp.c_str(), "w");
    if (!f) return;
    for (const auto &kv : g_cfg) fprintf(f, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
    fclose(f);
    ::rename(tmp.c_str(), g_cfgPath.c_str());
}
void cfgSet(std::string_view key, std::string_view value) {
    if (g_cfgQuiet) return;   // 回放期间不要重写文件
    g_cfg[std::string(key)] = std::string(value);
    cfgStore();
}
void cfgLoad() {
    if (g_cfgPath.empty()) return;
    FILE *f = fopen(g_cfgPath.c_str(), "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        const auto eq = s.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        g_cfg[s.substr(0, eq)] = s.substr(eq + 1);
    }
    fclose(f);
    logLine('I', "[cfg] loaded %zu entries from %s", g_cfg.size(), g_cfgPath.c_str());
}
// 所有配置键的落地（唯一一份）。菜单回调与启动回放都走这里，避免两套逻辑漂移。
bool applyOne(std::string_view key, std::string_view value) {
    const std::string k(key);
    const std::string v(value);
    const bool flag = (v == "true" || v == "1");
    const float num = std::strtof(v.c_str(), nullptr);
    auto readInt = [&num](int lo, int hi, int fallback) {
        if (!(num >= static_cast<float>(lo) && num <= static_cast<float>(hi))) return fallback;
        return static_cast<int>(num + 0.5f);
    };

    // 主模块
    if (k == "enabled") { g_enabled.store(flag); markHudDirty(); }
    else if (k == "range") { if (num >= 1.0f && num <= kMaxRange) g_range.store(num); }
    else if (k == "turnSpeed") { if (num >= 1.0f && num <= 60.0f) g_turnSpeed.store(num); }
    else if (k == "smoothing") { if (num >= 0.0f && num <= 200.0f) g_smoothing.store(num); }
    else if (k == "mobs") { g_targetMobs.store(flag); }
    else if (k == "players") { g_targetPlayers.store(flag); }
    else if (k == "alwaysAim") { g_alwaysAim.store(flag); if (!flag) clearAim(); markHudDirty(); }
    else if (k == "visibleOnly") { g_visibleOnly.store(flag); }
    else if (k == "freeAimInBox") { g_freeAimInBox.store(flag); }
    else if (k == "hostileOnly") { g_hostileOnly.store(flag); }
    else if (k == "skipUnattackable") { g_skipUnattackable.store(flag); }
    else if (k == "aimOnAttack") { g_aimOnAttack.store(flag); }
    else if (k == "holdMs") { if (num >= 0.0f && num <= 3000.0f) g_holdMs.store(static_cast<int>(num + 0.5f)); }
    else if (k == "postAttackBlock") { g_postAttackBlock.store(flag); }
    else if (k == "postAttackBlockMs") { if (num >= 200.0f && num <= 10000.0f) g_postAttackBlockMs.store(static_cast<int>(num + 0.5f)); }
    else if (k == "sweep") { g_sweep.store(flag); }
    else if (k == "sweepRadius") { if (num >= 1.0f && num <= 8.0f) g_sweepRadius.store(num); }
    else if (k == "sweepMax") { if (num >= 1.0f && num <= 64.0f) g_sweepMax.store(static_cast<int>(num + 0.5f)); }
    else if (k == "sweepManual") { g_sweepManual.store(flag); }
    // 自动攻击模块
    else if (k == "interval") { if (num >= 1.0f && num <= 2000.0f) g_autoAttackIntervalMs.store(static_cast<int>(num + 0.5f)); }
    else if (k == "attackRange") { if (num >= 2.0f && num <= 16.0f) g_autoAttackRange.store(num); }
    else if (k == "hitJitter") { g_hitJitter.store(flag); }
    else if (k == "hitJitterPct") { if (num >= 0.0f && num <= 80.0f) g_hitJitterPct.store(num); }
    else if (k == "cpsRandom") { g_cpsRandom.store(flag); }
    else if (k == "cpsVariancePct") { if (num >= 0.0f && num <= 50.0f) g_cpsVariancePct.store(num); }
    else if (k == "hurtCheck") { g_hurtCheck.store(flag); }
    // 吸附按钮模块
    else if (k == "hideButton") { g_buttons[0].hidden.store(flag); markHudDirty(); }
    else if (k == "buttonX") { g_buttons[0].x.store(readInt(0, 1000, 930)); markHudDirty(); }
    else if (k == "buttonY") { g_buttons[0].y.store(readInt(0, 1000, 420)); markHudDirty(); }
    else if (k == "buttonSize") { g_buttons[0].size.store(readInt(85, 300, 120)); markHudDirty(); }
    else if (k == "buttonOpacity") { g_buttons[0].opacity.store(readInt(10, 100, 80)); markHudDirty(); }
    else if (k == "pressHaptics") { g_pressHaptics.store(flag); markHudDirty(); }
    // 攻击按钮模块
    else if (k == "hide") { g_buttons[1].hidden.store(flag); markHudDirty(); }
    else if (k == "x") { g_buttons[1].x.store(readInt(0, 1000, 800)); markHudDirty(); }
    else if (k == "y") { g_buttons[1].y.store(readInt(0, 1000, 420)); markHudDirty(); }
    else if (k == "size") { g_buttons[1].size.store(readInt(85, 300, 120)); markHudDirty(); }
    else if (k == "opacity") { g_buttons[1].opacity.store(readInt(10, 100, 80)); markHudDirty(); }
    else if (k == "slideHaptics") { g_slideHaptics.store(flag); }
    else if (k == "hapticEffect") { g_hapticEffect.store(readInt(0, 7, 3)); }
    else if (k == "hapticAmplitude") { g_hapticAmplitude.store(readInt(1, 255, 110)); }
    else if (k == "hapticDurationMs") { g_hapticDurationMs.store(readInt(1, 500, 16)); }
    else if (k == "snapZoom") { g_snapZoom.store(flag); }
    else if (k == "detentStepMs") { g_detentStepMs.store(readInt(10, 500, 100)); }
    // 模块开关
    else if (k == "module:AutoAim") { g_enabled.store(flag); markHudDirty(); }
    else if (k == "module:AutoAimAttack") { g_autoAttack.store(flag); }
    else if (k == "autoAttackArmed") { g_autoAttackArmed.store(flag); }
    else if (k == "aimHotkeyEnabled") { g_hotkeyAimEnabled.store(flag); }
    else if (k == "attackHotkeyEnabled") { g_hotkeyAttackEnabled.store(flag); }
    else if (k == "keyAttackCode") { g_keyAttackCode.store(readInt(0, 300, 24)); }
    else if (k == "keyAimCode") { g_keyAimCode.store(readInt(0, 300, 25)); }
    else if (k == "module:AutoAimHud") { g_hudEnabled.store(flag); markHudDirty(); }
    else if (k == "module:AutoAimAttackHud") { g_attackHudEnabled.store(flag); markHudDirty(); }
    else { return false; }
    return true;
}

void cfgReplay() {
    if (g_cfg.empty()) return;
    g_cfgQuiet = true;
    size_t applied = 0;
    for (const auto &kv : g_cfg) {
        if (applyOne(kv.first, kv.second)) ++applied;
    }
    g_cfgQuiet = false;
    logLine('I', "[cfg] replayed %zu/%zu entries", applied, g_cfg.size());
}
void closeLogFile() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile) {
        fflush(g_logFile);
        fclose(g_logFile);
        g_logFile = nullptr;
    }
}

void logLine(char level, const char *fmt, ...) {
    if (level == 'I' && g_cfgQuiet) return;   // 回放期间的 I 级日志太吵
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    const int prio = (level == 'E') ? ANDROID_LOG_ERROR
                    : (level == 'W') ? ANDROID_LOG_WARN
                                     : ANDROID_LOG_INFO;
    __android_log_print(prio, kTag, "%s", buf);

    if (g_logPath.empty()) return;
    // 缓存文件句柄：之前每行 fopen/fclose，瞄准期间每秒几十次，白白制造堆 churn。
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_logFile) g_logFile = fopen(g_logPath.c_str(), "a");
    if (g_logFile) fprintf(g_logFile, "[%c] %s\n", level, buf);
}

// AABB{min.xyz, max.xyz} —— 从 Actor+0x230 的 AABBShapeComponent 直接读出。
struct ActorAabb {
    float minX, minY, minZ;
    float maxX, maxY, maxZ;
};

template <typename T>
T *componentPtr(void *actor, std::size_t offset) {
    if (!actor) return nullptr;
    return *reinterpret_cast<T **>(reinterpret_cast<std::uintptr_t>(actor) + offset);
}

bool readPosition(void *actor, Vec3 &out) {
    // 权威来源：AABBShapeComponent（Actor+0x230，起始即 AABB{min,max}）。
    // 依据：26.62 FetchNearby 就是这样读的；实测该箱与真实身高完全一致
    // （Warden h=2.90、蠹虫 h=0.30、玩家 [66.00,67.80]）。
    if (const auto *box = componentPtr<ActorAabb>(actor, layout().actorAabbComponent)) {
        const float h = box->maxY - box->minY;
        if (std::isfinite(box->minY) && std::isfinite(box->maxY) &&
            std::isfinite(box->minX) && std::isfinite(box->maxX) &&
            std::isfinite(box->minZ) && std::isfinite(box->maxZ) &&
            h > 0.05f && h < 6.0f &&
            box->maxX > box->minX && box->maxZ > box->minZ) {
            out.x = (box->minX + box->maxX) * 0.5f;
            out.y = box->minY;   // 脚底
            out.z = (box->minZ + box->maxZ) * 0.5f;
            return true;
        }
    }
    // 没有 AABB 就拿不到可信位置。
    // 注意：0x228 的 vec3 对玩家是"眼位"（脚底+1.62），不能当位置用 ——
    // 这正是 v2.26 把瞄准整体压低 1.62 格的根因，故不再作为兜底。
    return false;
}

bool looksLikeHeapPointer(const void *p);   // 定义在后，前面要用

const char *rttiName(void *obj) {
    if (!obj) return nullptr;
    void *vtable = *reinterpret_cast<void **>(obj);
    if (!vtable) return nullptr;
    void *typeInfo = *reinterpret_cast<void **>(reinterpret_cast<char *>(vtable) - sizeof(void *));
    if (!typeInfo) return nullptr;
    if (!looksLikeHeapPointer(typeInfo)) return nullptr;
    const char *name = *reinterpret_cast<const char **>(
        reinterpret_cast<char *>(typeInfo) + sizeof(void *));
    // 名字应在模块/常量映射里；不在就当作未知，绝不把野指针交给 %s
    // 2026-11-19：改走共享判据 pladdr（maps），不再用固定上界——模块基址可能落在 0x6E…
    if (!pladdr::readable(name, 4)) return nullptr;
    if (!name) return nullptr;
    if (!((name[0] >= '1' && name[0] <= '9') || name[0] == 'N')) return nullptr;
    int length = 0;
    while (length < 96 && name[length] != '\0') {
        const unsigned char c = static_cast<unsigned char>(name[length]);
        if (c < 0x20 || c > 0x7e) return nullptr;
        ++length;
    }
    if (length < 2 || length >= 96) return nullptr;
    return name;
}

bool isNonLivingEntity(const char *name) {
    if (!name) return false;
    static const char *kBlocked[] = {
        "ItemActor", "ItemEntity", "Item", "Arrow", "Snowball", "Fireball",
        "Throwable", "Projectile", "ExperienceOrb", "ExpOrb", "FallingBlock",
        "BlockActor", "Painting", "Leash", "FishingHook", "Boat", "Minecart",
        "AreaEffectCloud", "FireworksRocket", "LightningBolt",
    };
    for (const char *blocked : kBlocked) {
        if (std::strstr(name, blocked) != nullptr) return true;
    }
    return false;
}

// 遮挡检测：眼位 -> 目标整个碰撞箱（中心 + 8 角），任一视线干净即可见。
// BlockSource 按 Actor+0x1E0 → Dimension+0xD0 直接取（BedrockTools World.hpp），
// 每个指针都过 looksLikeHeapPointer；取不到时一律按"可见"（fail-open）。
// 不再钩任何引擎函数 —— 常驻钩 IsSolidBlockingBlock 曾导致堆损坏（A/B 测试证实）。
// 构建档案：同一份 .so 支持多个游戏构建。
// 判据不是"版本号字符串"，而是签名解析出来的 rva 是否与档案逐条相同（rva 是构建的指纹）。
// 26.60 的 rva 来自我们的实测；26.62 的 rva 来自对 lib/26.62 的签名扫描。
struct BuildEntry { sig::Id id; std::uintptr_t rva; };
struct BuildProfile {
    const char *name;
    bool occlusionSupported;   // 该构建上是否验证过 BlockSource 链路
    std::uintptr_t gameModeVtable;     // RTTI "GameMode" 解出来的 vtable rva（0=未知）
    std::uintptr_t survivalModeVtable; // RTTI "SurvivalMode" 的 vtable rva；玩家可攻击性判定用
    BuildEntry entries[12];
    BuildLayout layout;

    constexpr std::uintptr_t rvaOf(sig::Id id) const {
        for (const auto &entry : entries) {
            if (entry.id == id) return entry.rva;
        }
        return 0;
    }
    constexpr bool has(sig::Id id) const { return rvaOf(id) != 0; }
};

constexpr BuildProfile kBuildProfiles[] = {
    // Minecraft 1.26.60.04
    {"1.26.60.04", true, 0x13d227d0, 0x13d22900, {
        {sig::Id::VersionString, 0xfaff884},
        {sig::Id::GameModeAttack, 0x1009cba4},
        {sig::Id::ActorFetchNearbyActorsSorted, 0xfdb3228},
        {sig::Id::ActorIsPlayer, 0xfd8e120},
        {sig::Id::LocalPlayerApplyTurnDelta, 0xaf5fd50},
        {sig::Id::BlockSourceIsSolidBlockingBlock, 0x1037352c},
        {sig::Id::NormalTick, 0xaf5e460},
    }, kLayoutLegacy},
    // Minecraft 1.26.62.01
    // 遮挡的 BlockSource 现在只有一个来源：钩住 BlockSourceIsSolidBlockingBlock 时
    // 引擎传进来的第一个参数（缓存复用）。不再自己解析 Dimension/虚表槽，
    // 那条路在 26.62 上先后导致过跳数据段、脏值崩溃与跳野地址。
    {"1.26.62.01", true, 0x13d22e28, 0x13d22f58, {
        {sig::Id::VersionString, 0},          // 该构建上 VersionString 模式失配，仅日志用
        {sig::Id::GameModeAttack, 0x1009d290},
        {sig::Id::ActorFetchNearbyActorsSorted, 0xfdb3914},
        {sig::Id::ActorIsPlayer, 0xfd8e80c},
        {sig::Id::LocalPlayerApplyTurnDelta, 0xaf60090},
        {sig::Id::BlockSourceIsSolidBlockingBlock, 0x10373c18},
        {sig::Id::NormalTick, 0xaf5e7a0},
    }, kLayoutLegacy},
    // Minecraft 1.26.66（2026-11-21 从 lib/26.66 静态扫描；六条签名均唯一命中）
    // vtable 值沿用与前两个档案相同的口径：RTTI `8GameMode`/`12SurvivalMode`
    // → typeinfo → .rela.dyn RELATIVE 重定位 → 取"首个虚函数槽"(vptr+0x10)。
    {"1.26.66", true, 0x13d23360, 0x13d23490, {
        {sig::Id::VersionString, 0},          // 该构建上 VersionString 模式失配，仅日志用
        {sig::Id::GameModeAttack, 0x1009d7d8},
        {sig::Id::ActorFetchNearbyActorsSorted, 0xfdb3e5c},
        {sig::Id::ActorIsPlayer, 0xfd8ed54},
        {sig::Id::LocalPlayerApplyTurnDelta, 0xaf60400},
        {sig::Id::BlockSourceIsSolidBlockingBlock, 0x10374160},
        {sig::Id::NormalTick, 0xaf5eb10},
    }, kLayoutLegacy},
    // Minecraft 1.26.70（2026-12-19 由 lib/26.70 复核；RTTI 类名被剥离）
    // 签名：核心 4 条 + NormalTick 沿用旧模式唯一命中；ApplyTurnDelta 旧模式 MISSING，改用
    // 26.70 深锚点（0xa4d4ba0 读 [x0,#0xcc0]）；IsSolidBlockingBlock 是槽 0x1c0 的 thunk（0xfca1bf8）。
    // vtable：GameMode 0x13e1eca0 / SurvivalMode 0x13e1edd0（[ap-8]=0 已剥离；槽 0 分别
    {"1.26.70", true, 0x13e1eca0, 0x13e1edd0, {
        {sig::Id::VersionString, 0},          // 该构建上 VersionString 模式失配，仅日志用
        {sig::Id::GameModeAttack, 0xf99c554},
        {sig::Id::ActorFetchNearbyActorsSorted, 0xf58f9fc},
        {sig::Id::ActorIsPlayer, 0xf56a78c},
        {sig::Id::LocalPlayerApplyTurnDelta, 0xa4d4ba0},
        {sig::Id::BlockSourceIsSolidBlockingBlock, 0xfca1bf8},
        {sig::Id::NormalTick, 0xa4d327c},
    }, kLayout2670},
};

const BuildProfile *g_profile = nullptr;
const BuildLayout &layout() { return g_profile ? g_profile->layout : kLayoutLegacy; }

// 只用位模式判断，不碰内存、不读 /proc（上次读 maps 的实现把有效指针也误杀了）：
// 引擎堆指针实测形如 0xb4000071xxxxxxxx；而错误调用返回的脏值高位 tag 是 0x40/0x80。
// 两次崩溃的 x0 分别是 0x4080000000000001 与 0x80000000000001，都会被这条规则拒绝。
// 调用前先验函数指针：它一旦被写成非模块区间的值，blr 就会跳飞
// （2026-11-14 02:12 的 BUS_ADRALN / pc=0x699dd000000073 就是这么来的）。
// 校验不过就停用遮挡（按可见处理），绝不赌那一跳。
bool callIsSolid(void *blockSource, BlockPos *pos) {
    auto fn = g_isSolidBlockingBlock;
    if (!fn) return false;
    // 注意：这里的函数指针是**带高位 tag** 的（实测 0xb4000071xxxxxxxx）。
    // 之前直接拿原值和 0x7000000000..0x8000000000 比较，于是把合法指针判成野指针、
    // 把遮挡整体停用（表现为"隔着墙也吸附"）。必须先剥掉 tag 再判断，
    // 并且用去 tag 的规范地址调用。
    const uintptr_t raw = reinterpret_cast<uintptr_t>(fn);
    const uintptr_t addr = raw & 0x00FFFFFFFFFFFFFFULL;
    if (!pladdr::readable(reinterpret_cast<const void *>(addr), 4)) {
        static std::atomic<int> warned{0};
        if (warned.fetch_add(1) < 3) {
            logLine('E', "[los] bad IsSolidBlockingBlock pointer %p - occlusion disabled",
                    reinterpret_cast<void *>(raw));
        }
        g_isSolidBlockingBlock = nullptr;
        return false;
    }
    auto canonical = reinterpret_cast<IsSolidBlockingBlockFn>(addr);
    return canonical(blockSource, pos);
}

bool looksLikeHeapPointer(const void *p) {
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    if (v == 0) return false;
    const uintptr_t tag = v >> 56;
    if (tag != 0x00 && tag != 0xb4 && tag != 0xb5) return false;
    const uintptr_t addr = v & 0x00FFFFFFFFFFFFFFULL;
    if ((addr & 0x7ULL) != 0) return false;
    return pladdr::readable(p, 8);   // maps 判定（pladdr），不再用固定窗口
}

bool readAabb(void *actor, ActorAabb &out) {
    if (!looksLikeHeapPointer(actor)) return false;
    const auto *box = componentPtr<ActorAabb>(actor, layout().actorAabbComponent);
    if (!box) return false;
    const ActorAabb b = *box;
    const float h = b.maxY - b.minY;
    if (!(std::isfinite(b.minX) && std::isfinite(b.minY) && std::isfinite(b.minZ) &&
          std::isfinite(b.maxX) && std::isfinite(b.maxY) && std::isfinite(b.maxZ))) {
        return false;
    }
    if (!(h > 0.05f && h < 6.0f && b.maxX > b.minX && b.maxZ > b.minZ)) return false;
    out = b;
    return true;
}

// ---- 攻击随机化（2.60.0，参照 autoaim-ka 的 hit jitter / 随机 CPS）----
std::uint32_t randomSeed32() {
    static const std::uint32_t seed = [] {
        const auto t = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::uint64_t x = t ^ (static_cast<std::uint64_t>(getpid()) << 32) ^
                          0x9e3779b97f4a7c15ULL;
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        const auto v = static_cast<std::uint32_t>(x);
        return v ? v : 0x9e3779b9u;
    }();
    return seed;
}

float randUnit() {
    static thread_local std::mt19937 rng(randomSeed32());
    static thread_local std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
    return dist(rng);
}

// CPS 随机化：下一次攻击间隔 = 基准间隔 × (1 + variance% × U(-1,1))，夹在 1..2000ms。
int randomizedIntervalMs(int baseMs) {
    const float pct =
        std::clamp(g_cpsVariancePct.load(std::memory_order_relaxed), 0.0f, 50.0f) * 0.01f;
    const float factor = 1.0f + pct * randUnit();
    const int v = static_cast<int>(std::lround(static_cast<float>(baseMs) * factor));
    return std::clamp(v, 1, 2000);
}

// 攻击落点随机化：在目标 AABB 中心 ± 半边长 × pct 内均匀取一点。
// pct=50 与 autoaim-ka 的 halfExtent * U(-0.5,0.5) 同分布（结果保证在碰撞箱内）。
// 读不到目标 AABB 时不改落点（宁可无抖动也不打到箱外）。
bool applyHitJitter(void *target, Vec3 &point) {
    if (!g_hitJitter.load(std::memory_order_relaxed) || !target) return false;
    ActorAabb box{};
    if (!readAabb(target, box)) return false;
    const float pct =
        std::clamp(g_hitJitterPct.load(std::memory_order_relaxed), 0.0f, 80.0f) * 0.01f;
    if (!(pct > 0.0f)) return false;
    const float cx = (box.minX + box.maxX) * 0.5f;
    const float cy = (box.minY + box.maxY) * 0.5f;
    const float cz = (box.minZ + box.maxZ) * 0.5f;
    const float hx = (box.maxX - box.minX) * 0.5f;
    const float hy = (box.maxY - box.minY) * 0.5f;
    const float hz = (box.maxZ - box.minZ) * 0.5f;
    point.x = cx + hx * pct * randUnit();
    point.y = cy + hy * pct * randUnit();
    point.z = cz + hz * pct * randUnit();
    return true;
}

// 受击冷却：读 Actor + layout().actorHurtTime（26.60-26.70 均 0x1b4，逐库机器码已核）。
// 读不到按 false（fail-open：不因读失败把攻击全拦掉）。
bool readHurtTime(void *actor, int &hurt) {
    if (!actor) return false;
    const std::uintptr_t addr =
        (reinterpret_cast<std::uintptr_t>(actor) & 0x00FFFFFFFFFFFFFFULL) +
        layout().actorHurtTime;
    if (!pladdr::readable(reinterpret_cast<const void *>(addr), sizeof(int))) return false;
    hurt = *reinterpret_cast<const int *>(addr);
    return true;
}

// >0 = 目标处于受击冷却（受击无敌窗口）；检查关闭或读不到时返回 false（允许攻击）。
bool targetInHurtCooldown(void *actor) {
    if (!g_hurtCheck.load(std::memory_order_relaxed)) return false;
    int hurt = 0;
    if (!readHurtTime(actor, hurt)) return false;
    return hurt > 0;
}

// 一条视线：眼位 -> 目标点，途中是否有实心方块。
// 采样按距离自适应（约每 0.4 格一点，4..40 点），遇到实心立即中断；
// 两端各留 2% 不查，避免把自身所在方块/目标所在方块算进来。
bool rayClear(void *blockSource, const Vec3 &eye, const Vec3 &target) {
    const float dx = target.x - eye.x;
    const float dy = target.y - eye.y;
    const float dz = target.z - eye.z;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!(dist > 0.01f)) return true;

    int steps = static_cast<int>(dist / 0.4f) + 2;
    steps = std::clamp(steps, 4, 40);
    for (int i = 1; i < steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        if (t < 0.02f || t > 0.98f) continue;
        const Vec3 p{eye.x + dx * t, eye.y + dy * t, eye.z + dz * t};
        BlockPos pos{static_cast<int>(std::floor(p.x)),
                     static_cast<int>(std::floor(p.y)),
                     static_cast<int>(std::floor(p.z))};
        if (callIsSolid(blockSource, &pos)) return false;
    }
    return true;
}

// 取 BlockSource：Actor+0x1E0 = Dimension*，Dimension+0xD0 = BlockSource*。
// 依据：BedrockTools sdk/offsets/World.hpp（Actor::mDimension = 0x1E0、
// Dimension::mBlockSource = 208/0xD0）。不再钩任何引擎函数。
void *blockSourceFor(void *actor) {
    if (!looksLikeHeapPointer(actor)) return nullptr;
    void *dimension = *reinterpret_cast<void **>(
        reinterpret_cast<std::uintptr_t>(actor) + layout().actorDimension);
    if (!looksLikeHeapPointer(dimension)) return nullptr;
    void *blockSource = *reinterpret_cast<void **>(
        reinterpret_cast<std::uintptr_t>(dimension) + layout().dimensionBlockSource);
    if (!looksLikeHeapPointer(blockSource)) return nullptr;
    return blockSource;
}

// 整箱可见性：眼位到"碰撞箱上任意一点"是否有一条干净视线。
// 先试中心；中心被挡再试 8 个角（向内收 15%）。任一干净即可见。
// 这就是"眼位与整个碰撞箱之间是否有方块"，不依赖任何可调阈值。
bool boxVisible(void *self, void *actor, const Vec3 &selfFeet) {
    if (!g_profile || !g_profile->occlusionSupported) return true;
    if (!g_isSolidBlockingBlock) return true;

    void *blockSource = blockSourceFor(self);
    if (!blockSource) return true;

    const Vec3 eye{selfFeet.x, selfFeet.y + kEyeHeight, selfFeet.z};

    ActorAabb box{};
    if (!readAabb(actor, box)) {
        Vec3 pos{};
        if (!readPosition(actor, pos)) return true;
        return rayClear(blockSource, eye, Vec3{pos.x, pos.y + 0.5f, pos.z});
    }

    const float cx = (box.minX + box.maxX) * 0.5f;
    const float cy = (box.minY + box.maxY) * 0.5f;
    const float cz = (box.minZ + box.maxZ) * 0.5f;

    if (rayClear(blockSource, eye, Vec3{cx, cy, cz})) return true;

    const float mx = (box.maxX - box.minX) * 0.15f;
    const float my = (box.maxY - box.minY) * 0.15f;
    const float mz = (box.maxZ - box.minZ) * 0.15f;
    const float xs[2] = {box.minX + mx, box.maxX - mx};
    const float ys[2] = {box.minY + my, box.maxY - my};
    const float zs[2] = {box.minZ + mz, box.maxZ - mz};
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 2; ++j) {
            for (int k = 0; k < 2; ++k) {
                if (rayClear(blockSource, eye, Vec3{xs[i], ys[j], zs[k]})) return true;
            }
        }
    }
    return false;
}

void *selfFromGameMode(void *gameMode) {
    if (!gameMode) return nullptr;
    void *candidate = *reinterpret_cast<void **>(
        reinterpret_cast<std::uintptr_t>(gameMode) + layout().gameModePlayer);
    if (!candidate) return nullptr;
    if (g_isPlayer && !g_isPlayer(candidate)) return nullptr;
    return candidate;
}

// 取"目标身体中心"的高度。
// 依据（不再靠扫描猜测）：Actor+0x230 是 AABBShapeComponent，其起始就是
// AABB{min.xyz, max.xyz} 六个 float —— 26.62 FetchNearby 正是这样读的
// （ldr x8,[x0,#0x230]; ldp s0,s3,[x8]; ldp s5,s6,[x8,#8]; ldp s7,s6,[x8,#0x10]），
// 与 BedrockTools 的 mAABBShapeComponent=8 / AABBShapeComponent::mAABB=0 一致。
float targetCenterY(void *actor, const Vec3 &pos) {
    if (actor) {
        const auto *box = componentPtr<ActorAabb>(actor, layout().actorAabbComponent);
        if (box) {
            const ActorAabb &b = *box;
            const float h = b.maxY - b.minY;
            if (std::isfinite(b.minY) && std::isfinite(b.maxY) &&
                std::isfinite(b.minX) && std::isfinite(b.maxX) &&
                std::isfinite(b.minZ) && std::isfinite(b.maxZ) &&
                h > 0.05f && h < 6.0f &&
                b.maxX > b.minX && b.maxZ > b.minZ) {
                return std::clamp((b.minY + b.maxY) * 0.5f, b.minY, b.maxY);
            }
        }
    }
    return pos.y + kTargetCenterHeight;
}

// Actor 的分类位掩码（布局的 actorCategories：26.60-66 = 0x220，26.70 = 0x228）。
// 位含义来自 2026-11-14 真机标定（同一场景内比对）：
//   Warden cat=0x00080006 / Squid 0x00080002 / Salmon 0x00080032 / 玩家(自己) 0x00000003
//   → 0x2 = Mob、0x1 = Player、0x10|0x20 = 水生/动物、**0x4 = 敌对(Monster)**，只有 Warden 带它。
bool readActorCategory(void *actor, std::uint32_t &out) {
    if (!actor) return false;
    const std::uintptr_t addr =
        (reinterpret_cast<std::uintptr_t>(actor) & 0x00FFFFFFFFFFFFFFULL) +
        layout().actorCategories;
    if (!pladdr::readable(reinterpret_cast<const void *>(addr), sizeof(out))) return false;
    out = *reinterpret_cast<const std::uint32_t *>(addr);
    return true;
}

constexpr std::uint32_t kCategoryMob = 0x2;
constexpr std::uint32_t kCategoryMonster = 0x4;

// 26.70 剥了 RTTI 类名，功能上不能再靠 isNonLivingEntity(rttiName(actor))；改用引擎分类位
// bit1(Mob)=0x2（_work/terminus-2670-ref 的 categoryAllowed 同口径）。读不到按活物放行（fail-open）。
bool actorIsLiving(void *actor, bool isPlayer) {
    if (!layout().rttiClassNames) {
        if (isPlayer) return true;
        std::uint32_t cat = 0;
        if (!readActorCategory(actor, cat)) return true;
        return (cat & kCategoryMob) != 0;
    }
    return !isNonLivingEntity(rttiName(actor));
}

// 玩家的 GameMode 是不是"生存模式"实例。
// 依据（2026-11-14 真机 [self] 探针）：同一次会话里切换模式后，玩家 +0xA08 指向的 GameMode
// 的 vtable 从基类 0x13d22e28 变成 SurvivalMode 0x13d22f58。创造/旁观/冒险用的是基类实例。
// 读不到、指针对不上（tag 位/区间）一律 fail-open 当作"可攻击"，绝不误过滤。
bool playerIsSurvivalMode(void *actor) {
    if (!actor || !g_profile || !g_profile->survivalModeVtable) return true;
    void *gm = *reinterpret_cast<void **>(static_cast<unsigned char *>(actor) +
                                          layout().playerGameMode);
    if (!gm) return true;
    const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(gm) & 0x00FFFFFFFFFFFFFFULL;
    if (!pladdr::readable(reinterpret_cast<const void *>(addr), 8)) return true;
    void *vt = *reinterpret_cast<void **>(gm);
    if (!vt) return true;
    const std::uintptr_t base = g_moduleBase.load(std::memory_order_relaxed);
    if (!base) return true;
    // 26.62/26.66 档案记的是"首个虚函数槽"（vptr+0x10，RTTI 推导口径）；26.70 剥 RTTI 后
    // 档案改记地址点（即对象 vptr）。两种口径都接受，避免换构建后因 ±0x10 判错把生存模式玩家误过滤。
    const std::uintptr_t got = reinterpret_cast<std::uintptr_t>(vt) - base;
    const std::uintptr_t want = g_profile->survivalModeVtable;
    return got == want || got + 0x10 == want;
}

bool isUsableTarget(void *actor, void *self) {
    if (!actor || actor == self) return false;
    const bool isPlayer = g_isPlayer ? g_isPlayer(actor) : false;
    if (isPlayer && !g_targetPlayers.load(std::memory_order_relaxed)) return false;
    if (!isPlayer && !g_targetMobs.load(std::memory_order_relaxed)) return false;
    if (!actorIsLiving(actor, isPlayer)) return false;

    if (isPlayer) {
        if (g_skipUnattackable.load(std::memory_order_relaxed) && !playerIsSurvivalMode(actor)) {
            static std::atomic<int> skipLogged{0};
            if (skipLogged.fetch_add(1) < 8) {
                logLine('I', "[filt] skip player %p (not survival mode)", actor);
            }
            return false;
        }
    } else if (g_hostileOnly.load(std::memory_order_relaxed)) {
        std::uint32_t cat = 0;
        if (readActorCategory(actor, cat) && (cat & kCategoryMonster) == 0) {
            static std::atomic<int> skipLogged{0};
            if (skipLogged.fetch_add(1) < 8) {
                logLine('I', "[filt] skip %s cat=0x%08x (not hostile)",
                        rttiName(actor) ? rttiName(actor) : "?", cat);
            }
            return false;
        }
    }
    return true;
}

struct Candidate { void *actor; Vec3 pos; };

int collectCandidates(void *self, float range, Candidate *out, int maxCount,
                      bool skipHurt = false) {
    if (!self || !g_fetchNearby) return 0;

    Vec3 extent{range, range, range};
    ActorVec vec = g_fetchNearby(self, &extent, 1);

    // 注意：不要释放 vec.begin。2026-11-14 02:07 的崩溃
    // (SIGSEGV pc=0x5e0 [anon:libc_malloc], fault 0x1b8) 是堆破坏的典型形态，
    // 而当时唯一的堆操作就是我们"用引擎 _ZdlPv 释放返回数组"。
    // 经验证据表明该数组并非由 operator new 单独分配，释放会破坏堆。

    if (!vec.begin || !vec.end || vec.end < vec.begin) return 0;

    Vec3 selfPos{};
    if (!readPosition(self, selfPos)) return 0;

    const auto count = static_cast<std::size_t>(vec.end - vec.begin);
    if (count > 256) return 0;

    const bool checkVisible = g_visibleOnly.load(std::memory_order_relaxed);

    int n = 0;
    for (std::size_t i = 0; i < count && n < maxCount; ++i) {
        void *actor = vec.begin[i].actor;
        if (!isUsableTarget(actor, self)) continue;
        // 受击冷却：自动攻击/范围打击选目标时跳过无敌窗口内的实体，不出手就不耗耐久。
        // 注意：瞄准跟随（alwaysAim 的 chooseTarget / findActorPosition）不传 skipHurt，
        // 否则刚打中目标就会被从吸附目标里踢掉、保持吸附提前中断。
        if (skipHurt && targetInHurtCooldown(actor)) {
            static std::atomic<int> hurtSkipLogged{0};
            if (hurtSkipLogged.fetch_add(1) < 8) {
                int hurt = 0;
                readHurtTime(actor, hurt);
                logLine('I', "[hurt] skip %p hurt=%d (cooldown, attack skipped)", actor, hurt);
            }
            continue;
        }

        Vec3 pos{};
        if (!readPosition(actor, pos)) continue;

        const float dx = pos.x - selfPos.x;
        const float dy = pos.y - selfPos.y;
        const float dz = pos.z - selfPos.z;
        if (dx * dx + dy * dy + dz * dz > range * range) continue;

        if (checkVisible && !boxVisible(self, actor, selfPos)) continue;

        out[n++] = Candidate{actor, pos};
    }
    return n;
}

// 在"当前候选"里按指针找某一只并取它的最新位置（不做解引用，安全）。
bool findActorPosition(void *self, float range, void *wanted, Vec3 &outPos) {
    if (!wanted) return false;
    Candidate cands[kMaxCandidates];
    const int n = collectCandidates(self, range, cands, kMaxCandidates);
    for (int i = 0; i < n; ++i) {
        if (cands[i].actor == wanted) {
            outPos = cands[i].pos;
            return true;
        }
    }
    return false;
}

// 目标选择：最近攻击过的优先，否则最近。
void *chooseTarget(void *self, float range, Vec3 &outPos, bool &usedLast,
                   bool skipHurt = false) {
    usedLast = false;
    Candidate cands[kMaxCandidates];
    const int n = collectCandidates(self, range, cands, kMaxCandidates, skipHurt);
    void *last = g_lastAttacked.load(std::memory_order_relaxed);

    if (last) {
        for (int i = 0; i < n; ++i) {
            if (cands[i].actor == last) {
                outPos = cands[i].pos;
                usedLast = true;
                return last;
            }
        }
    }
    if (n == 0) return nullptr;

    Vec3 selfPos{};
    if (!readPosition(self, selfPos)) return nullptr;

    int best = 0;
    float bestDist = 0.0f;
    bool haveBest = false;
    for (int i = 0; i < n; ++i) {
        const float dx = cands[i].pos.x - selfPos.x;
        const float dy = cands[i].pos.y - selfPos.y;
        const float dz = cands[i].pos.z - selfPos.z;
        const float dist = dx * dx + dy * dy + dz * dz;
        if (!haveBest || dist < bestDist) { best = i; bestDist = dist; haveBest = true; }
    }
    outPos = cands[best].pos;
    return cands[best].actor;
}

bool computeAimToPoint(void *self, const Vec3 &targetPos, Vec2 &out) {
    Vec3 selfPos{};
    if (!readPosition(self, selfPos)) return false;

    const float dx = targetPos.x - selfPos.x;
    const float dz = targetPos.z - selfPos.z;
    const float dy = targetPos.y - (selfPos.y + kEyeHeight);
    const float horizontal = std::sqrt(dx * dx + dz * dz);

    constexpr float kRadToDeg = 57.29577951308232f;
    float yaw = wrapDeg(std::atan2(-dx, dz) * kRadToDeg);
    float pitch = -std::atan2(dy, horizontal) * kRadToDeg;
    if (!std::isfinite(yaw) || !std::isfinite(pitch)) return false;
    if (pitch > 89.9f) pitch = 89.9f;
    if (pitch < -89.9f) pitch = -89.9f;

    out.x = pitch;
    out.y = yaw;
    return true;
}

// ---------------------------------------------------------------------------
struct AimSlot {
    std::atomic<void *> self{nullptr};
    std::atomic<float> pointX{0};
    std::atomic<float> pointY{0};
    std::atomic<float> pointZ{0};
    std::atomic<long long> untilMs{0};
    std::atomic<long long> refreshedMs{0};
    std::atomic<long long> armedAtMs{0};
    std::atomic<bool> hasPoint{false};
    std::atomic<bool> autoArmed{false};       // true = 这个槽位由"自动攻击"武装
    std::atomic<void *> holdActor{nullptr};   // 攻击窗口内要跟住的那一只
    // 目标 AABB 的缓存（"箱内自由瞄准"用）。只在"指针来自新鲜候选列表"时刷新，
    // 不给旧指针解引用的机会。
    std::atomic<bool> hasBox{false};
    std::atomic<float> boxMinX{0}, boxMinY{0}, boxMinZ{0};
    std::atomic<float> boxMaxX{0}, boxMaxY{0}, boxMaxZ{0};
    // 平滑自由瞄准控制器状态（2.59.0）：
    //   vel* = 注入角速度（度/秒），一阶低通 → 速度连续 + 进箱后自然减速/惯性尾巴；
    //   lastDriveMs = 上次更新时刻，按真实 dt 衰减（帧路径与 50ms tick 路径同一时间常数）。
    std::atomic<float> velPitch{0}, velYaw{0};
    std::atomic<long long> lastDriveMs{0};
};
AimSlot g_aimSlots[2];

void resetDrive(AimSlot &slot) {
    slot.velPitch.store(0, std::memory_order_relaxed);
    slot.velYaw.store(0, std::memory_order_relaxed);
    slot.lastDriveMs.store(0, std::memory_order_relaxed);
}

// 把目标的碰撞箱抄进 slot。actor 必须是"新鲜候选列表里的指针"（调用方负责）。
void storeBox(AimSlot &slot, void *actor) {
    ActorAabb box{};
    if (actor && readAabb(actor, box)) {
        slot.boxMinX.store(box.minX, std::memory_order_relaxed);
        slot.boxMinY.store(box.minY, std::memory_order_relaxed);
        slot.boxMinZ.store(box.minZ, std::memory_order_relaxed);
        slot.boxMaxX.store(box.maxX, std::memory_order_relaxed);
        slot.boxMaxY.store(box.maxY, std::memory_order_relaxed);
        slot.boxMaxZ.store(box.maxZ, std::memory_order_relaxed);
        slot.hasBox.store(true, std::memory_order_relaxed);
    } else {
        slot.hasBox.store(false, std::memory_order_relaxed);
    }
}

// 准星（眼位 + 当前朝向）与目标碰撞箱求交，slab 法。
// 命中 = 准星在箱体范围内；此时"箱内自由瞄准"生效，这一帧不注入任何转向修正。
// 朝向反解与 computeAimToPoint 严格互逆：yaw = atan2(-dx, dz)，pitch = -atan2(dy, 水平)。
bool viewHitsBox(void *self, const Vec2 *rot, const AimSlot &slot) {
    if (!slot.hasBox.load(std::memory_order_relaxed)) return false;
    Vec3 feet{};
    if (!readPosition(self, feet)) return false;
    constexpr float kDegToRad = 0.017453292519943295f;
    const float pr = rot->x * kDegToRad;
    const float yr = rot->y * kDegToRad;
    const float cp = std::cos(pr);
    const float origin[3] = {feet.x, feet.y + kEyeHeight, feet.z};
    const float dir[3] = {-std::sin(yr) * cp, -std::sin(pr), std::cos(yr) * cp};
    const float lo[3] = {slot.boxMinX.load(std::memory_order_relaxed),
                         slot.boxMinY.load(std::memory_order_relaxed),
                         slot.boxMinZ.load(std::memory_order_relaxed)};
    const float hi[3] = {slot.boxMaxX.load(std::memory_order_relaxed),
                         slot.boxMaxY.load(std::memory_order_relaxed),
                         slot.boxMaxZ.load(std::memory_order_relaxed)};
    float tmin = -1e30f;
    float tmax = 1e30f;
    for (int a = 0; a < 3; ++a) {
        if (std::fabs(dir[a]) < 1e-6f) {
            if (origin[a] < lo[a] || origin[a] > hi[a]) return false;
            continue;
        }
        float t1 = (lo[a] - origin[a]) / dir[a];
        float t2 = (hi[a] - origin[a]) / dir[a];
        if (t1 > t2) std::swap(t1, t2);
        if (t1 > tmin) tmin = t1;
        if (t2 < tmax) tmax = t2;
        if (tmin > tmax) return false;
    }
    return tmax >= 0.0f;
}

// 26.59.0 平滑自由瞄准参数。
// 1) 软衰减：准星在箱外时按"离箱体的角余量"限制目标角速度（越近越慢，到箱边自然为 0）；
// 2) 惯性尾巴 + 4) 速度连续：注入角速度过一阶低通（时间常数 tau），进箱后目标速度归零、
//    速度平滑衰减，不再逐帧硬截断；用真实 dt 更新，帧路径与 50ms tick 路径手感一致。
// tau 取 10ms：配合 margin 线性限速，60fps 下从 30° 外接近 5.7° 半宽靶箱时进箱过冲 ≈0.05°
// （纯数值仿真），最后 ~80ms 速度从 ~200°/s 平滑降到 0；30fps 下过冲 ≈0.4°，仍不穿透小靶箱。
constexpr float kDriveTauMs = 10.0f;          // 速度低通时间常数（毫秒）
constexpr float kDriveBrakePerSec = 30.0f;    // 箱外余量(度) → 目标角速度上限(度/秒)
constexpr float kDriveNominalFps = 60.0f;     // 旧代码"每帧一步"的标称帧率

// 准星到目标碰撞箱角余量（度）：
//   · 准星确实落在箱体上（viewHitsBox 命中）→ 0（自由瞄准生效，停止注入）；
//   · 读不到箱体 / 眼睛已在箱体内 / 目标过近导致角投影超过 85° 或角点在相机平面后方
//     → 1e9（"不门控"：此时不能靠角余量判断，仍按正常比例瞄准中心，保证近身也打得到）；
//   · 其余按 8 角点 yaw/pitch 极值构成的保守角矩形的"箱外距离"（度）返回。
float freeAimMarginDeg(void *self, const Vec2 *rot, const AimSlot &slot) {
    if (!slot.hasBox.load(std::memory_order_relaxed)) return 1.0e9f;
    Vec3 feet{};
    if (!readPosition(self, feet)) return 1.0e9f;
    const float ex = feet.x, ey = feet.y + kEyeHeight, ez = feet.z;
    const float x0 = slot.boxMinX.load(std::memory_order_relaxed);
    const float y0 = slot.boxMinY.load(std::memory_order_relaxed);
    const float z0 = slot.boxMinZ.load(std::memory_order_relaxed);
    const float x1 = slot.boxMaxX.load(std::memory_order_relaxed);
    const float y1 = slot.boxMaxY.load(std::memory_order_relaxed);
    const float z1 = slot.boxMaxZ.load(std::memory_order_relaxed);
    // 眼睛已在目标箱体内：任意射线都算命中，不能据此停止吸附（近身/贴身时必须仍把准星
    // 转向中心，自动攻击才过得了 10° 门槛）。直接视为"不门控"。
    if (ex >= x0 && ex <= x1 && ey >= y0 && ey <= y1 && ez >= z0 && ez <= z1) {
        return 1.0e9f;
    }
    if (viewHitsBox(self, rot, slot)) return 0.0f;
    const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, cz = (z0 + z1) * 0.5f;
    const float cdx = cx - ex, cdy = cy - ey, cdz = cz - ez;
    if (!(std::isfinite(cdx) && std::isfinite(cdy) && std::isfinite(cdz))) return 1.0e9f;
    constexpr float kRadToDeg = 57.29577951308232f;
    const float yawC = std::atan2(-cdx, cdz) * kRadToDeg;
    const float pitchC = -std::atan2(cdy, std::sqrt(cdx * cdx + cdz * cdz)) * kRadToDeg;
    float halfYaw = 0.0f, halfPitch = 0.0f;
    for (int i = 0; i < 8; ++i) {
        const float px = (i & 1) ? x1 : x0;
        const float py = (i & 2) ? y1 : y0;
        const float pz = (i & 4) ? z1 : z0;
        const float vx = px - ex, vy = py - ey, vz = pz - ez;
        // 角点在相机平面后方/与眼位重合：投影无法可靠度量，不门控（继续正常瞄准）。
        if (vx * cdx + vy * cdy + vz * cdz <= 0.0f) return 1.0e9f;
        const float yawI = std::atan2(-vx, vz) * kRadToDeg;
        const float pitchI =
            -std::atan2(vy, std::sqrt(vx * vx + vz * vz)) * kRadToDeg;
        halfYaw = std::max(halfYaw, std::fabs(wrapDeg(yawI - yawC)));
        halfPitch = std::max(halfPitch, std::fabs(wrapDeg(pitchI - pitchC)));
    }
    if (halfYaw > 85.0f || halfPitch > 85.0f) return 1.0e9f;
    const float curYaw = std::fabs(wrapDeg(rot->y - yawC));
    const float curPitch = std::fabs(wrapDeg(rot->x - pitchC));
    const float outYaw = std::max(0.0f, curYaw - halfYaw);
    const float outPitch = std::max(0.0f, curPitch - halfPitch);
    return std::sqrt(outYaw * outYaw + outPitch * outPitch);
}

// 统一的平滑驱动：输入当前误差，更新槽位速度状态，输出本帧应注入的 delta 角度。
// 返回 false = 不注入（误差已收敛且速度衰减完毕）。
bool computeDriveStep(AimSlot &slot, void *self, const Vec2 *rot, float errP, float errY,
                      long long now, float &outPitch, float &outYaw) {
    const float smoothing = g_smoothing.load(std::memory_order_relaxed);
    float gain = 1.0f / (1.0f + smoothing / 40.0f);
    if (gain < 0.05f) gain = 0.05f;
    if (gain > 1.0f) gain = 1.0f;
    const float maxStep = g_turnSpeed.load(std::memory_order_relaxed);

    // 与原逻辑同一套比例+限速，换算成"度/秒"目标速度（标称 60fps 下与旧每帧一步一致）。
    const bool converged = std::fabs(errP) < 0.3f && std::fabs(errY) < 0.3f;
    float baseP = converged ? 0.0f : -errP * gain;
    float baseY = converged ? 0.0f : errY * gain;
    baseP = std::clamp(baseP, -maxStep, maxStep);
    baseY = std::clamp(baseY, -maxStep, maxStep);
    float rateP = baseP * kDriveNominalFps;
    float rateY = baseY * kDriveNominalFps;

    float margin = 1.0e9f;
    // 自动攻击武装的槽位不做"箱内自由瞄准"门控：自动攻击要求镜头对准中心误差 ≤10°，
    // 若准星刚进箱就停住（尤其近身时箱体角宽很大），会永远达不到 10° 门槛而不出手。
    if (g_freeAimInBox.load(std::memory_order_relaxed) &&
        !slot.autoArmed.load(std::memory_order_relaxed)) {
        margin = freeAimMarginDeg(self, rot, slot);
        if (margin <= 0.0f) {
            rateP = 0.0f;
            rateY = 0.0f;
        } else if (margin < 1.0e8f) {
            const float mag = std::sqrt(rateP * rateP + rateY * rateY);
            const float cap = kDriveBrakePerSec * margin;
            if (mag > cap && mag > 1.0e-4f) {
                const float k = cap / mag;
                rateP *= k;
                rateY *= k;
            }
        }
    }

    const long long last = slot.lastDriveMs.load(std::memory_order_relaxed);
    float dtMs;
    if (last == 0 || now - last > 250 || now < last) {
        resetDrive(slot);
        dtMs = 1000.0f / kDriveNominalFps;
    } else {
        dtMs = std::clamp(static_cast<float>(now - last), 4.0f, 50.0f);
    }
    slot.lastDriveMs.store(now, std::memory_order_relaxed);

    const float alpha = 1.0f - std::exp(-dtMs / kDriveTauMs);
    float vP = slot.velPitch.load(std::memory_order_relaxed);
    float vY = slot.velYaw.load(std::memory_order_relaxed);
    vP += (rateP - vP) * alpha;
    vY += (rateY - vY) * alpha;
    slot.velPitch.store(vP, std::memory_order_relaxed);
    slot.velYaw.store(vY, std::memory_order_relaxed);

    const float dtSec = dtMs / 1000.0f;
    const float dP = std::clamp(vP * dtSec, -maxStep, maxStep);
    const float dY = std::clamp(vY * dtSec, -maxStep, maxStep);
    if (rateP == 0.0f && rateY == 0.0f &&
        std::fabs(dP) < 5.0e-4f && std::fabs(dY) < 5.0e-4f) {
        slot.velPitch.store(0.0f, std::memory_order_relaxed);
        slot.velYaw.store(0.0f, std::memory_order_relaxed);
        return false;
    }

    static std::atomic<int> driveLogged{0};
    if (driveLogged.fetch_add(1) < 12) {
        logLine('I', "[turn-drive] margin=%.2f err=(%.1f,%.1f) v=(%.1f,%.1f) d=(%.2f,%.2f)",
                margin, errP, errY, vP, vY, dP, dY);
    }
    outPitch = dP;
    outYaw = dY;
    return true;
}

void armSlot(AimSlot &slot, void *self, void *actor, const Vec3 &point, long long until,
             bool fromAuto = false) {
    if (slot.holdActor.load(std::memory_order_relaxed) != actor) resetDrive(slot);
    slot.pointX.store(point.x, std::memory_order_relaxed);
    slot.pointY.store(point.y, std::memory_order_relaxed);
    slot.pointZ.store(point.z, std::memory_order_relaxed);
    slot.untilMs.store(until, std::memory_order_relaxed);
    slot.refreshedMs.store(nowMs(), std::memory_order_relaxed);
    slot.armedAtMs.store(nowMs(), std::memory_order_relaxed);
    slot.holdActor.store(actor, std::memory_order_relaxed);
    slot.self.store(self, std::memory_order_relaxed);
    slot.hasPoint.store(true, std::memory_order_relaxed);
    slot.autoArmed.store(fromAuto, std::memory_order_relaxed);
    storeBox(slot, actor);
}

AimSlot &slotFor(void *self) {
    for (auto &slot : g_aimSlots) {
        if (slot.self.load(std::memory_order_relaxed) == self) return slot;
    }
    AimSlot *victim = &g_aimSlots[0];
    for (auto &slot : g_aimSlots) {
        if (slot.self.load(std::memory_order_relaxed) == nullptr) return slot;
        if (slot.untilMs.load(std::memory_order_relaxed) <
            victim->untilMs.load(std::memory_order_relaxed)) {
            victim = &slot;
        }
    }
    return *victim;
}

void injectForSlot(AimSlot &slot, void *self, void *deltaPtr, long long now, bool always) {
    // 始终吸附模式：定期重新挑目标（跑在游戏线程，可以安全调引擎）
    if (always && now - slot.refreshedMs.load(std::memory_order_relaxed) > kRefreshIntervalMs) {
        Vec3 refreshed{};
        bool usedLast = false;
        void *refreshedActor = chooseTarget(self, g_range.load(std::memory_order_relaxed),
                                            refreshed, usedLast);
        if (refreshedActor) {
            const Vec3 point{refreshed.x, targetCenterY(refreshedActor, refreshed), refreshed.z};
            armSlot(slot, self, refreshedActor, point,
                    now + g_holdMs.load(std::memory_order_relaxed));
        } else {
            // 附近已经没有可吸的生物：立刻作废这个瞄准点。
            // 否则（例如打开物品栏期间不再刷新）会拿着"开栏那一刻的旧坐标"继续转镜头，
            // 表现为关栏后吸到怪物早已离开的位置。
            slot.hasPoint.store(false, std::memory_order_relaxed);
            slot.untilMs.store(0, std::memory_order_relaxed);
            slot.refreshedMs.store(now, std::memory_order_relaxed);
            resetDrive(slot);
            return;
        }
    }

    if (!slot.hasPoint.load(std::memory_order_relaxed)) return;
    if (always &&
        now - slot.refreshedMs.load(std::memory_order_relaxed) > kRefreshIntervalMs * 5) {
        return;  // 太久没刷新（比如界面暂停期间），不要拿旧坐标去转
    }

    // 攻击保持窗口：不是"吸一个固定坐标"，而是跟住这次攻击的那一只。
    // 只通过"新鲜候选列表里的指针匹配"取位置，绝不对旧指针解引用。
    if (!always && now - slot.refreshedMs.load(std::memory_order_relaxed) > kRefreshIntervalMs) {
        void *holdActor = slot.holdActor.load(std::memory_order_relaxed);
        Vec3 latest{};
        if (holdActor &&
            findActorPosition(self, g_range.load(std::memory_order_relaxed), holdActor, latest)) {
            slot.pointX.store(latest.x, std::memory_order_relaxed);
            slot.pointY.store(targetCenterY(holdActor, latest), std::memory_order_relaxed);
            slot.pointZ.store(latest.z, std::memory_order_relaxed);
            slot.refreshedMs.store(now, std::memory_order_relaxed);
            storeBox(slot, holdActor);
        } else if (holdActor) {
            // 它已经不在范围内 / 不可见 / 死了：停止吸附，镜头交还给玩家
            slot.hasPoint.store(false, std::memory_order_relaxed);
            slot.untilMs.store(0, std::memory_order_relaxed);
            slot.refreshedMs.store(now, std::memory_order_relaxed);
            resetDrive(slot);
            return;
        }
    }

    auto *rot = componentPtr<Vec2>(self, layout().actorRotationComponent);
    if (!rot) return;
    const Vec3 point{slot.pointX.load(std::memory_order_relaxed),
                     slot.pointY.load(std::memory_order_relaxed),
                     slot.pointZ.load(std::memory_order_relaxed)};
    Vec2 aim{};
    if (!computeAimToPoint(self, point, aim)) return;
    if (!std::isfinite(rot->x) || !std::isfinite(rot->y)) return;

    const float errP = wrapDeg(aim.x - rot->x);
    const float errY = wrapDeg(aim.y - rot->y);
    // 平滑自由瞄准：距离箱边越近目标速度越低，到箱边自然为 0；速度过一阶低通，
    // 进箱后平滑减速（不再硬截断），移出箱体后再平滑恢复。
    // 实测标定：Δpitch = -errP，Δyaw = +errY（见 computeDriveStep）。
    float d0 = 0.0f, d1 = 0.0f;
    if (!computeDriveStep(slot, self, rot, errP, errY, now, d0, d1)) return;

    auto *d = reinterpret_cast<float *>(deltaPtr);
    d[0] += d0;
    d[1] += d1;

    // 保持时长完全由"攻击后保持吸附(毫秒)"决定，这里不再自动续期。
    // 想让平滑转身走完，就把那个滑块调大（默认 400ms 足够转 ~180°）。
}

// 立即停止所有吸附（关闭"始终吸附"时必须马上生效，不能等原来的保持时长走完）
void clearAim() {
    for (auto &slot : g_aimSlots) {
        slot.hasPoint.store(false, std::memory_order_relaxed);
        slot.autoArmed.store(false, std::memory_order_relaxed);
        slot.untilMs.store(0, std::memory_order_relaxed);
        slot.refreshedMs.store(0, std::memory_order_relaxed);
        resetDrive(slot);
    }
}

void applyTurnDeltaDetour(void *self, void *deltaPtr) {
    g_turnCalls.fetch_add(1, std::memory_order_relaxed);
    if (self) g_engineLocalPlayer.store(self, std::memory_order_relaxed);

    if (deltaPtr && self &&
        nowMs() >= g_aimBlockUntilMs.load(std::memory_order_relaxed)) {
        const long long now = nowMs();
        // 模块关着 = 手动攻击/始终吸附都停；但"自动攻击武装"的槽位仍要生效，
        // 否则关掉瞄准辅助就等于把自动攻击一起关掉了（2026-11-16 反馈）。
        const bool moduleOn = g_enabled.load(std::memory_order_relaxed);
        const bool always = moduleOn && g_alwaysAim.load(std::memory_order_relaxed);

        static std::atomic<bool> wasAlways{false};
        if (wasAlways.exchange(always, std::memory_order_relaxed) && !always) {
            clearAim();   // 刚关掉"始终吸附"：不要再残留任何瞄准
            logLine('I', "[always] off -> cleared aim slots");
        }

        AimSlot *slotPtr = nullptr;
        for (auto &candidate : g_aimSlots) {
            if (candidate.self.load(std::memory_order_relaxed) == self) {
                slotPtr = &candidate;
                break;
            }
        }
        // "始终吸附"模式下，即使还没攻击过也要建槽位
        if (!slotPtr && always) {
            slotPtr = &slotFor(self);
            slotPtr->untilMs.store(0, std::memory_order_relaxed);
            slotPtr->refreshedMs.store(0, std::memory_order_relaxed);
            slotPtr->self.store(self, std::memory_order_relaxed);
        }
        if (slotPtr) {
            const bool autoArmed = slotPtr->autoArmed.load(std::memory_order_relaxed);
            const bool active = always || now < slotPtr->untilMs.load(std::memory_order_relaxed);
            if (active && (moduleOn || autoArmed)) {
                injectForSlot(*slotPtr, self, deltaPtr, now, always);
            }
        }
    }
    if (g_applyTurnDeltaOriginal) g_applyTurnDeltaOriginal(self, deltaPtr);
}

// 游戏线程的每 tick 回调：界面打开时 applyTurnDelta 不再被引擎调用，
// 靠这里主动驱动一次转向，让"开物品栏时也持续吸附"成为可能。
// 只在"始终吸附"打开时启用，并且限流到每 50ms 最多一次。
//
// 2026-11-14：原先这里有一个 vtRuntime(rva) 辅助函数，只服务于"实例 vtable 必须等于
// 基类 GameMode vtable"这条（错误的）同侧判据。该判据已删除（见 autoAttackTick 里的说明），
// 函数随之删除，不留死代码。

// ---------------------------------------------------------------------------
// 自动攻击
//
// 走的是"引擎自己那条攻击路径"：用真正被引擎传进来的 GameMode*，对**真实存在、
// 在近战距离内、且镜头已经基本对准**的目标调用 GameMode::attack。
// 这样客户端会按正常流程发出攻击包，服务器看到的是"玩家在朝向内的合法距离上攻击"，
// 而不是凭空造成伤害 —— 这也是"服务器能认可"的前提。
// 是否被具体服务器的反作弊接受，取决于对方策略；本功能不承诺绕过任何检测。
int sweepAround(void *self, void *gameMode, void *primary, AttackFn original);

void autoAttackTick() {
    if (!autoAttackActive()) return;
    // 「攻击时也吸附」只管"要不要转镜头"：
    //   开 → 先把镜头转过去，再出手；
    //   关 → 不碰镜头，只按**当前朝向**判断能否打中（对准了照常出手）。
    // 注意：这里不要求瞄准辅助总开关，自动攻击是独立模块。
    const bool snapEnabled = g_aimOnAttack.load(std::memory_order_relaxed);
    if (!snapEnabled) {
        static std::atomic<int> noSnapLogged{0};
        if (noSnapLogged.fetch_add(1) < 3) {
            logLine('I', "[auto] 'aim on attack' OFF -> attacking without snapping "
                         "(angle not enforced)");
        }
    }

    AttackFn original = g_attackOriginal;
    const long long now = nowMs();
    static std::atomic<long long> lastSearch{0};
    const bool searchDue = now - lastSearch.load(std::memory_order_relaxed) > 500;
    if (searchDue) lastSearch.store(now, std::memory_order_relaxed);

    // self 由 applyTurnDelta 提供（引擎亲自传进来的 LocalPlayer）
    void *self = g_engineLocalPlayer.load(std::memory_order_relaxed);

    // 关键：GameMode 必须与 self 同侧。
    //
    // 2026-11-14 真机日志（本次 bug 的定位证据）：
    //   手动攻击 = 两次调用：客户端 tid=3420 caller=0x100a37fc（gm 的 Player 就是客户端 LocalPlayer），
    //   服务端 tid=5099 caller=0xfef16f0（gm 的 Player 是服务端玩家、Level 也是服务端 Level）。
    //   而旧版自动攻击实际打出去的 gm，Player 是**服务端**玩家、Level 也是服务端 Level。
    //
    // 原因：这里原先要求"实例 vtable == 基类 GameMode 的 vtable(0x13d22e28)"。
    //   生存模式的实例是 SurvivalMode（vtable 0x13d22f58），与基类不同 → 判定必然失败
    //   → 回落到 g_gameMode（上一次引擎调用缓存下来的、恰好是服务端那份）
    //   → 从客户端线程拿服务端的 GameMode 调 attack → 什么都没发生。
    //   创造模式用的就是基类 GameMode，判定通过 → 只有创造能用。与使用者报告完全一致。
    //
    // 正确的同侧判据：GameMode+0x8（offsets::kGameModePlayer）必须就是这个 self。
    //   证据：GameModeAttack 序言 `ldr x0,[x0,#8]` 后直接当 Actor 用（Offsets.hpp 已有）。
    void *gameMode = nullptr;
    if (self) {
        void *candidate = *reinterpret_cast<void **>(static_cast<unsigned char *>(self) +
                                                     layout().playerGameMode);
        void *candPlayer =
            candidate
                ? *reinterpret_cast<void **>(static_cast<unsigned char *>(candidate) + 0x8)
                : nullptr;
        if (candidate && candPlayer == self) {
            gameMode = candidate;
        }
    }
    if (!gameMode) {
        // 同侧判定失败时的退路：用引擎上一次调用传进来的 GameMode。
        // 这条路径只有在 self+0xA08 不是"自己的" GameMode 时才走，出现即说明
        // 结构或偏移变化了 —— 记一条 W，别让它静默降级。
        gameMode = g_gameMode.load(std::memory_order_relaxed);
        if (gameMode) {
            static std::atomic<int> warned{0};
            if (warned.fetch_add(1) < 3) {
                logLine('W', "[pick] same-side check failed, fallback to cached gameMode=%p",
                        gameMode);
            }
        }
    }
    if (!original || !self || !gameMode) return;

    static std::atomic<long long> lastAttackMs{0};
    static std::atomic<long long> nextAttackMs{0};
    // 节拍门：每次实际出手后按"基准间隔 ± cps 波动"排下一次；随机化关时就是固定间隔。
    if (now < nextAttackMs.load(std::memory_order_relaxed)) return;

    Vec3 targetPos{};
    bool usedLast = false;
    void *target = chooseTarget(self, g_range.load(std::memory_order_relaxed), targetPos,
                                usedLast, /*skipHurt=*/true);

    if (!target) return;

    // 距离：只打近战够得着的
    Vec3 selfPos{};
    if (!readPosition(self, selfPos)) return;
    const float dx = targetPos.x - selfPos.x;
    const float dy = targetPos.y - selfPos.y;
    const float dz = targetPos.z - selfPos.z;
    const float reach = g_autoAttackRange.load(std::memory_order_relaxed);
    if (dx * dx + dy * dy + dz * dz > reach * reach) return;

    // 攻击后的静默窗口：这期间转不了镜头，也就不出手
    if (nowMs() < g_aimBlockUntilMs.load(std::memory_order_relaxed)) return;

    // 自动攻击是独立模块：吸附只受「瞄准辅助」总开关约束。
    // 「攻击时也吸附」只控制**手动攻击**的吸附，不影响自动攻击 —— 否则关掉它
    // 自动攻击就彻底失效（2026-11-16 反馈的语义问题）。

    // 朝向：先走吸附通道把镜头转过去，转到位才打。
    // 依据：服务器按玩家朝向校验命中；不打方向就攻击 = 有挥击声、无伤害。
    const Vec3 point{targetPos.x, targetCenterY(target, targetPos), targetPos.z};
    if (snapEnabled) {
        AimSlot &slot = slotFor(self);
        const long long hold = std::max<long long>(
            400, g_holdMs.load(std::memory_order_relaxed));
        armSlot(slot, self, target, point, now + hold, /*fromAuto=*/true);
    }

    auto *rot = componentPtr<Vec2>(self, layout().actorRotationComponent);
    Vec2 aim{};
    if (!rot || !computeAimToPoint(self, point, aim)) return;
    if (!std::isfinite(rot->x) || !std::isfinite(rot->y)) return;
    const float errP = wrapDeg(aim.x - rot->x);
    const float errY = wrapDeg(aim.y - rot->y);
    if (snapEnabled && (std::fabs(errY) > 10.0f || std::fabs(errP) > 10.0f)) {
        // 吸附开着：还没转到位就不出手，等吸附把镜头带过去。
        // 吸附关着：不对准也照挥（使用者的明确要求）——服务端大概率判不中，
        // 属于"明知打不中也出拳"的语义。
        return;
    }

    const long long sinceLast = now - lastAttackMs.load(std::memory_order_relaxed);
    lastAttackMs.store(now, std::memory_order_relaxed);
    const int baseInterval = g_autoAttackIntervalMs.load(std::memory_order_relaxed);
    const int nextDelay = g_cpsRandom.load(std::memory_order_relaxed)
                              ? randomizedIntervalMs(baseInterval)
                              : baseInterval;
    nextAttackMs.store(now + nextDelay, std::memory_order_relaxed);
    // 依据：引擎调用点填 x3 的向量来自目标自身的坐标字段（26.62 0xfd8d5d4：
    //   ldr x19,[x0,#0x228] / ldr x0,[x0,#0x230] / ldr s8,[x19] / ldr s2,[x19,#8]），
    // 也就是"目标的位置"，没有额外的高度偏移。之前我自己加了中心高度，属于无据推测，撤掉。
    Vec3 hitPoint{targetPos.x, targetPos.y, targetPos.z};
    // 落点随机化：在目标 AABB 内取随机点（关掉时保持原落点）。
    applyHitJitter(target, hitPoint);
    // 依据：vtable slot16 的 thunk（引擎真实攻击的入口）是
    //   mov x3,x2 ; mov w2,#1 ; b body
    // 即虚表路径的 a2 恒为 1；直接调用点用 0。这里用 1，与玩家真实攻击一致。
    const int a2 = 1;
    g_inSyntheticAttack.store(true, std::memory_order_relaxed);
    const bool ok = original(gameMode, target, a2, &hitPoint);
    g_inSyntheticAttack.store(false, std::memory_order_relaxed);
    if (ok) {
        const int swept = sweepAround(self, gameMode, target, original);
        static std::atomic<int> sweepLogCount{0};
        if (swept > 0 && sweepLogCount.fetch_add(1) < 10) {
            logLine('I', "[sweep] auto +%d target(s)", swept);
        }
    }
    const int n = g_autoAttackCount.fetch_add(1) + 1;
    if (n <= 10 || (n % 100) == 0) {
        logLine('I', "[auto] attack #%d target=%p type=%s ok=%d a2=%d gm=%p self=%p dist=%.2f err=(%.1f,%.1f) sinceLast=%lldms next=%dms jitter=(%.2f,%.2f,%.2f)",
                n, target, rttiName(target) ? rttiName(target) : "?", ok ? 1 : 0, a2,
                gameMode, self, std::sqrt(dx * dx + dy * dy + dz * dz), errP, errY,
                sinceLast, nextDelay, hitPoint.x, hitPoint.y, hitPoint.z);
    }
}

void normalTickDetour(void *actor) {
    if (g_normalTickOriginal) g_normalTickOriginal(actor);

    // 绘制提交统一在这里（游戏线程）：
    //   ① 脏标记（按下/拖动/配置变更置脏）→ 立即重提交
    //   ② 每 2 秒兜底重提交一次（启动器某些界面切换后会清掉 HUD 命令）
    {
        static std::atomic<long long> lastHudRefresh{0};
        const long long now = nowMs();
        const bool dirty = g_hudDirty.exchange(false, std::memory_order_relaxed);
        const bool periodic = now - lastHudRefresh.load(std::memory_order_relaxed) > 2000;
        if (dirty || periodic) {
            lastHudRefresh.store(now, std::memory_order_relaxed);
            refreshHudButton();
        }
    }

    // 自动攻击：与"始终吸附"无关，独立生效
    autoAttackTick();

    if (!g_enabled.load(std::memory_order_relaxed) ||
        !g_alwaysAim.load(std::memory_order_relaxed) || !g_applyTurnDeltaOriginal) {
        return;
    }
    void *self = g_engineLocalPlayer.load(std::memory_order_relaxed);
    if (!self) return;

    static std::atomic<long long> lastApply{0};
    const long long now = nowMs();
    if (now - lastApply.load(std::memory_order_relaxed) < 50) return;
    lastApply.store(now, std::memory_order_relaxed);

    AimSlot *slotPtr = nullptr;
    for (auto &candidate : g_aimSlots) {
        if (candidate.self.load(std::memory_order_relaxed) == self) {
            slotPtr = &candidate;
            break;
        }
    }
    if (!slotPtr) return;
    if (!slotPtr->hasPoint.load(std::memory_order_relaxed)) return;

    auto *rot = componentPtr<Vec2>(self, layout().actorRotationComponent);
    if (!rot) return;
    const Vec3 point{slotPtr->pointX.load(std::memory_order_relaxed),
                     slotPtr->pointY.load(std::memory_order_relaxed),
                     slotPtr->pointZ.load(std::memory_order_relaxed)};
    Vec2 aim{};
    if (!computeAimToPoint(self, point, aim)) return;
    if (!std::isfinite(rot->x) || !std::isfinite(rot->y)) return;

    const float errP = wrapDeg(aim.x - rot->x);
    const float errY = wrapDeg(aim.y - rot->y);
    // 与帧路径同一个平滑控制器（速度按真实 dt 衰减，50ms tick 与 60fps 帧一致）。
    float d0 = 0.0f, d1 = 0.0f;
    if (!computeDriveStep(*slotPtr, self, rot, errP, errY, now, d0, d1)) return;

    float delta[2] = {d0, d1};
    g_applyTurnDeltaOriginal(self, delta);
}

// 范围打击：主目标之外，半径内的其它目标各调一次引擎攻击。
// 这些调用与"玩家真实攻击"走同一个函数、同样的 a2=1，不是伪造伤害；
// 能不能结算由服务端决定（宽松环境结算，严格环境丢弃）。
int sweepAround(void *self, void *gameMode, void *primary, AttackFn original) {
    if (!g_sweep.load(std::memory_order_relaxed) || !self || !gameMode || !original) return 0;
    const float radius = g_sweepRadius.load(std::memory_order_relaxed);
    const int maxTargets = g_sweepMax.load(std::memory_order_relaxed);
    if (radius <= 0.0f || maxTargets <= 0) return 0;

    Candidate cands[kMaxCandidates];
    const int n = collectCandidates(self, radius, cands, kMaxCandidates, /*skipHurt=*/true);
    int done = 0;
    for (int i = 0; i < n && done < maxTargets; ++i) {
        void *actor = cands[i].actor;
        if (!actor || actor == self || actor == primary) continue;
        Vec3 hit{cands[i].pos.x, cands[i].pos.y, cands[i].pos.z};
        applyHitJitter(actor, hit);
        g_inSyntheticAttack.store(true, std::memory_order_relaxed);
        const bool ok = original(gameMode, actor, 1, &hit);
        g_inSyntheticAttack.store(false, std::memory_order_relaxed);
        if (ok) ++done;
    }
    return done;
}

bool attackDetour(void *gameMode, void *target, int a2, void *a3) {
    AttackFn original = g_attackOriginal;
    if (!original) return false;

    // 受击冷却检查：手动攻击的目标还在受击无敌窗口（hurtTime > 0）时直接取消本次调用，
    // 不调原函数 → 不扣耐久、不产生一次注定无效的攻击。自动/范围打击在选目标时已按
    // skipHurt 过滤（collectCandidates），不会走到这里。
    if (g_enabled.load(std::memory_order_relaxed) &&
        !g_inSyntheticAttack.load(std::memory_order_relaxed) &&
        targetInHurtCooldown(target)) {
        static std::atomic<int> manualHurtLogged{0};
        if (manualHurtLogged.fetch_add(1) < 8) {
            int hurt = 0;
            readHurtTime(target, hurt);
            logLine('I', "[hurt] manual attack skipped target=%p hurt=%d (cooldown)", target, hurt);
        }
        return false;
    }

    // "攻击后 n 毫秒内不吸附"：只对手动（引擎发起的）攻击计时。
    // 自动攻击的合成调用直接走 original，不经过这里 —— 否则它会把自己锁死。
    if (!g_inSyntheticAttack.load(std::memory_order_relaxed) &&
        g_postAttackBlock.load(std::memory_order_relaxed)) {
        g_aimBlockUntilMs.store(
            nowMs() + g_postAttackBlockMs.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
    }
    if (!g_enabled.load(std::memory_order_relaxed)) return original(gameMode, target, a2, a3);

    const int index = g_attackCount.fetch_add(1) + 1;
    const bool verbose = index <= 20 || (index % 200) == 0;

    if (gameMode) g_gameMode.store(gameMode, std::memory_order_relaxed);
    void *self = selfFromGameMode(gameMode);
    {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 40) {
            logLine('I', "[attack] synthetic=%d gm=%p self=%p target=%p a2=%d",
                    g_inSyntheticAttack.load(std::memory_order_relaxed) ? 1 : 0,
                    gameMode, self, target, a2);
        }
    }

    if (!self) {
        if (g_selfFailCount.fetch_add(1) < 3) {
            logLine('W', "[self] gameMode=%p has no usable player at +0x%zx",
                    gameMode, layout().gameModePlayer);
        }
        return original(gameMode, target, a2, a3);
    }

    const float range = g_range.load(std::memory_order_relaxed);
    Vec3 chosen{};
    bool usedLast = false;
    void *actor = chooseTarget(self, range, chosen, usedLast);

    // 兜底：附近没挑到活物，但引擎这次确实打到了活物 —— 它按定义在攻击范围内
    bool usedFallback = false;
    const bool fallbackIsPlayer = (target && g_isPlayer) ? g_isPlayer(target) : false;
    if (!actor && target && target != self && actorIsLiving(target, fallbackIsPlayer) &&
        readPosition(target, chosen)) {
        // 兜底也要过遮挡检查，否则"过滤掉被挡的候选 → 退回引擎目标"等于把过滤白做了
        bool visible = true;
        if (g_visibleOnly.load(std::memory_order_relaxed)) {
            Vec3 selfPos{};
            if (readPosition(self, selfPos)) {
                visible = boxVisible(self, actor, selfPos);
            }
        }
        if (visible) {
            actor = target;
            usedFallback = true;
        }
    }

    if (verbose) {
        logLine('I', "[attack #%d] self=%p target=%p chosen=%p lastPriority=%d fallback=%d "
                     "visibleOnly=%d range=%.1f",
                index, self, target, actor, usedLast ? 1 : 0, usedFallback ? 1 : 0,
                g_visibleOnly.load(std::memory_order_relaxed) ? 1 : 0, range);
    }

    if (actor) {
        const Vec3 point{chosen.x, targetCenterY(actor, chosen), chosen.z};
        if (g_postAttackBlock.load(std::memory_order_relaxed)) {
            // "攻击后暂停吸附"：这一次攻击不武装吸附，并清掉已有槽位。
            // 否则窗口结束后残余的 hold 时间会继续把镜头拉回去 —— 表现为
            // "明明只开了暂停，还是有吸附、而且恢复那一下不平滑"。
            clearAim();
        } else if (g_aimOnAttack.load(std::memory_order_relaxed)) {
            armSlot(slotFor(self), self, actor, point,
                    nowMs() + g_holdMs.load(std::memory_order_relaxed));
        }
        g_lastAttacked.store(actor, std::memory_order_relaxed);
        g_lastAttackedMs.store(nowMs(), std::memory_order_relaxed);
        if (verbose) {
            Vec2 aim{};
            if (computeAimToPoint(self, point, aim)) {
                logLine('I', "[aim] self=%p chosen=%p type=%s wanted=(%.1f,%.1f)",
                        self, actor, rttiName(actor) ? rttiName(actor) : "?", aim.x, aim.y);
            }
        }
    }

    // 手动攻击同样随机化落点：读引擎传入的 a3（Vec3*），复制到本地再传回原函数，
    // 不直接改写调用方缓冲区；读不到/关掉随机化时原样透传。
    void *primaryPoint = a3;
    Vec3 jitteredPoint{};
    if (target && a3 && pladdr::readable(a3, sizeof(Vec3))) {
        std::memcpy(&jitteredPoint, a3, sizeof(jitteredPoint));
        if (applyHitJitter(target, jitteredPoint)) primaryPoint = &jitteredPoint;
    }
    const bool primary = original(gameMode, target, a2, primaryPoint);
    if (primary && g_sweepManual.load(std::memory_order_relaxed)) {
        const int swept = sweepAround(self, gameMode, target, original);
        if (swept > 0 && verbose) {
            logLine('I', "[sweep] manual +%d target(s)", swept);
        }
    }
    return primary;
}

// ---------------------------------------------------------------------------
bool libraryMapped() {
    void *handle = dlopen(kGameLib, RTLD_NOW | RTLD_NOLOAD);
    if (!handle) return false;
    dlclose(handle);
    return true;
}

struct Resolved {
    std::uintptr_t addr[sig::Count]{};
    bool ok[sig::Count]{};
};

constexpr sig::Id kRequired[] = {
    sig::Id::GameModeAttack,
    sig::Id::ActorFetchNearbyActorsSorted,
    sig::Id::ActorIsPlayer,
    sig::Id::LocalPlayerApplyTurnDelta,
};

bool isRequired(sig::Id id) {
    for (sig::Id required : kRequired) if (required == id) return true;
    return false;
}

void logResolved(const Resolved &r) {
    for (std::size_t i = 0; i < sig::Count; ++i) {
        const auto &def = sig::kDefinitions[i];
        logLine(r.ok[i] ? 'I' : 'W', "[sig] %-32s %s (expected rva %s)%s",
                def.name, r.ok[i] ? "resolved" : "MISSING", def.rvaText,
                isRequired(def.id) ? "" : " [optional]");
    }
}

// 选档案：核心四条必须逐条对上 rva。只允许唯一命中，否则拒绝装载。
const BuildProfile *selectProfile(const Resolved &r, std::uintptr_t base) {
    constexpr sig::Id kCore[] = {sig::Id::GameModeAttack,
                                 sig::Id::ActorFetchNearbyActorsSorted,
                                 sig::Id::ActorIsPlayer,
                                 sig::Id::LocalPlayerApplyTurnDelta};
    for (const auto &profile : kBuildProfiles) {
        bool ok = true;
        for (sig::Id id : kCore) {
            if (!r.ok[id] || profile.rvaOf(id) == 0 ||
                (r.addr[id] - base) != profile.rvaOf(id)) {
                ok = false;
                break;
            }
        }
        if (ok) return &profile;
    }
    return nullptr;
}

bool buildGate(Resolved &r) {
    if (!r.ok[sig::Id::GameModeAttack]) {
        logLine('E', "[gate] GameModeAttack unresolved");
        return false;
    }
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void *>(r.addr[sig::Id::GameModeAttack]), &info) ||
        !info.dli_fbase) {
        logLine('E', "[gate] dladdr failed");
        return false;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(info.dli_fbase);

    g_profile = selectProfile(r, base);
    if (!g_profile) {
        logLine('E', "[gate] no build profile matched (core rvas differ) - refusing to install");
        for (std::size_t i = 0; i < sig::Count; ++i) {
            if (!r.ok[i]) continue;
            const auto rva = r.addr[i] - base;
            logLine('E', "[gate]   %-32s rva=0x%zx", sig::kDefinitions[i].name,
                    static_cast<std::size_t>(rva));
        }
        return false;
    }

    // 非核心签名：只有 rva 与该构建档案一致才用
    for (std::size_t i = 0; i < sig::Count; ++i) {
        if (!r.ok[i]) continue;
        const auto id = sig::kDefinitions[i].id;
        const std::uintptr_t expected = g_profile->rvaOf(id);
        if (expected == 0) {
            logLine('W', "[gate] %s not verified on %s - will not be used",
                    sig::kDefinitions[i].name, g_profile->name);
            r.ok[i] = false;
            r.addr[i] = 0;
        } else if ((r.addr[i] - base) != expected) {
            logLine('E', "[gate] %s rva mismatch on %s - disabled",
                    sig::kDefinitions[i].name, g_profile->name);
            r.ok[i] = false;
            r.addr[i] = 0;
        }
    }
    g_moduleBase.store(base, std::memory_order_relaxed);
    logLine('I', "[gate] build=%s (occlusion=%s) base=0x%zx", g_profile->name,
            g_profile->occlusionSupported ? "supported" : "unsupported",
            static_cast<std::size_t>(base));
    return true;
}

// NormalTick 的"深锚点"：前 36 字节全部通配，只锚定函数体中后段。
// 为什么需要它：2026-11-15 实测，AutoTotem 先装时会 inline hook 同一个
// LocalPlayer::normalTick（rva 0xaf5e7a0），把函数头几个字节改写成跳转；
// 生成器给出的头部锚定模式随即失配 —— 自动攻击/悬浮按钮/始终吸附三项全哑，
// 而日志还打 hooks ready。深锚点不受函数头改写影响，作为回退。
// 已验证：26.60 → 0xaf5e460、26.62 → 0xaf5e7a0，两个构建都唯一命中。
constexpr const char *kNormalTickDeepPattern =
    "? ? ? FC ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? A9 ? ? ? 91 ? ? ? D1 "
    "54 D0 3B D5 F3 03 00 AA ? ? ? F9 ? ? ? F8 ? ? ? 39";

// 与 BedrockTools 等"会钩同一批引擎函数"的 mod 共存用：其它 mod 先装时会改写函数头，
// 上面那些头部锚定的生成签名随即失配。下面三条是**与函数头无关**的深锚点，
// 已验证 26.60 / 26.62 两个构建都唯一命中，且 rva 与各自档案一致。
// （GameModeAttack 前 32 字节、另两条前 36 字节改为通配）
constexpr const char *kGameModeAttackDeepPattern =
    "? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? "
    "F3 03 00 AA F4 03 03 AA 08 17 40 F9 F5 03 02 2A";
constexpr const char *kFetchNearbyDeepPattern =
    "? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? "
    "F3 03 08 AA F5 03 02 2A 68 17 40 F9";
constexpr const char *kApplyTurnDeltaDeepPattern =
    "? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? "
    "F4 03 01 AA C8 16 40 F9 A8 83 1E F8 00 54 46 F9 08 00 40 F9 09 F9 42 F9 "
    "E8 83 00 91";

// 26.70 专用深锚点：旧模式在 26.70 上尾部 ldr→mov / 字段 imm 0xca8→0xcc0 而 MISSING，
// 且 BetterZoom 等 mod 会先 inline hook 同一个 applyTurnDelta，所以同样前 36 字节通配。
// 生成：python3 tools/mksig_from_rva.py --so ../../lib/26.70/libminecraftpe.so --rva 0xa4d4bc4 --len 28
// 验证：26.70 唯一命中 0xa4d4ba0；26.62/26.66 上 0 命中（0xcc0 vs 0xca8）。
constexpr const char *kApplyTurnDelta2670Pattern =
    "? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? ? "
    "F4 03 01 AA C8 16 40 F9 A8 83 1E F8 00 60 46 F9 08 00 40 F9 09 99 42 F9 "
    "E8 83 00 91";

// 26.70 的 BlockSourceIsSolidBlockingBlock 是虚表 thunk，槽位 0x1b8→0x1c0（旧模式 MISSING）。
// 生成：python3 tools/mksig_from_rva.py --so ../../lib/26.70/libminecraftpe.so --rva 0xfca1bf8 --len 24
constexpr const char *kSolidBlocking2670Pattern =
    "09 00 40 F9 23 08 40 B9 28 08 40 29 24 E1 40 F9 E1 03 08 2A 80 00 1F D6";

void installNow() {
    std::lock_guard<std::mutex> lock(g_installMutex);
    if (g_installed.load(std::memory_order_acquire)) return;

    Resolved r;
    int resolved = 0;
    for (std::size_t i = 0; i < sig::Count; ++i) {
        const auto &def = sig::kDefinitions[i];
        r.addr[i] = pl::memory::resolveSignature(def.pattern, kGameLib);
        r.ok[i] = r.addr[i] != 0;
        if (r.ok[i]) ++resolved;
    }
    // 深锚点回退：被别的 mod（例如 BedrockTools）改写过函数头时，头部锚定模式必然失配。
    // 顺序与"谁最可能被别的 mod 钩"一致：NormalTick > GameModeAttack > TurnDelta > FetchNearby。
    auto deepFallback = [&](sig::Id id, const char *pattern) -> bool {
        if (r.ok[id]) return false;
        const std::uintptr_t deep = pl::memory::resolveSignature(pattern, kGameLib);
        if (!deep) return false;
        r.addr[id] = deep;
        r.ok[id] = true;
        ++resolved;
        logLine('I', "[sig] %s resolved via deep anchor (head patched by another mod)",
                sig::kDefinitions[static_cast<std::size_t>(id)].name);
        return true;
    };
    deepFallback(sig::Id::NormalTick, kNormalTickDeepPattern);
    deepFallback(sig::Id::GameModeAttack, kGameModeAttackDeepPattern);
    deepFallback(sig::Id::ActorFetchNearbyActorsSorted, kFetchNearbyDeepPattern);
    deepFallback(sig::Id::LocalPlayerApplyTurnDelta, kApplyTurnDeltaDeepPattern);
    // 26.70 专用回退：旧模式/旧深锚点在 26.70 上都 MISSING（见上方生成命令）。
    if (!r.ok[sig::Id::LocalPlayerApplyTurnDelta]) {
        const std::uintptr_t alt =
            pl::memory::resolveSignature(kApplyTurnDelta2670Pattern, kGameLib);
        if (alt) {
            r.addr[sig::Id::LocalPlayerApplyTurnDelta] = alt;
            r.ok[sig::Id::LocalPlayerApplyTurnDelta] = true;
            ++resolved;
            logLine('I', "[sig] LocalPlayerApplyTurnDelta resolved via 26.70 deep pattern");
        }
    }
    if (!r.ok[sig::Id::BlockSourceIsSolidBlockingBlock]) {
        const std::uintptr_t alt =
            pl::memory::resolveSignature(kSolidBlocking2670Pattern, kGameLib);
        if (alt) {
            r.addr[sig::Id::BlockSourceIsSolidBlockingBlock] = alt;
            r.ok[sig::Id::BlockSourceIsSolidBlockingBlock] = true;
            ++resolved;
            logLine('I', "[sig] BlockSourceIsSolidBlockingBlock resolved via 26.70 pattern");
        }
    }
    logLine('I', "[install] signatures %d/%zu", resolved, static_cast<std::size_t>(sig::Count));
    logResolved(r);

    if (!buildGate(r)) {
        logLine('E', "[install] refused: build not supported, no hooks installed");
        g_installed.store(true, std::memory_order_release);
        return;
    }

    g_fetchNearby = reinterpret_cast<FetchNearbyFn>(r.addr[sig::Id::ActorFetchNearbyActorsSorted]);
    g_isPlayer = reinterpret_cast<IsPlayerFn>(r.addr[sig::Id::ActorIsPlayer]);
    g_isSolidBlockingBlock = reinterpret_cast<IsSolidBlockingBlockFn>(
        r.addr[sig::Id::BlockSourceIsSolidBlockingBlock]);

        // 不再钩 IsSolidBlockingBlock（全进程高频调用的 thunk，常驻钩子会导致堆损坏，
    // A/B 隔离测试已证实）。BlockSource 改为按 Dimension::mBlockSource 直接取。
    g_attackTarget = reinterpret_cast<void *>(r.addr[sig::Id::GameModeAttack]);
    int rc = pl::memory::hook(g_attackTarget, reinterpret_cast<void *>(&attackDetour),
                              reinterpret_cast<void **>(&g_attackOriginal));
    logLine(rc == 0 ? 'I' : 'E', "[hook] GameModeAttack rc=%d", rc);

    g_applyTurnDeltaTarget = reinterpret_cast<void *>(r.addr[sig::Id::LocalPlayerApplyTurnDelta]);
    rc = pl::memory::hook(g_applyTurnDeltaTarget, reinterpret_cast<void *>(&applyTurnDeltaDetour),
                          reinterpret_cast<void **>(&g_applyTurnDeltaOriginal));
    logLine(rc == 0 ? 'I' : 'E', "[hook] LocalPlayerApplyTurnDelta rc=%d", rc);

    if (r.ok[sig::Id::NormalTick]) {
        g_normalTickTarget = reinterpret_cast<void *>(r.addr[sig::Id::NormalTick]);
        rc = pl::memory::hook(g_normalTickTarget, reinterpret_cast<void *>(&normalTickDetour),
                              reinterpret_cast<void **>(&g_normalTickOriginal));
        logLine(rc == 0 ? 'I' : 'E', "[hook] NormalTick rc=%d", rc);
    }

    const bool coreReady =
        g_attackOriginal && g_applyTurnDeltaOriginal && g_fetchNearby && g_isPlayer;
    const bool tickReady = r.ok[sig::Id::NormalTick] && g_normalTickOriginal;
    logLine(coreReady && tickReady ? 'I' : (coreReady ? 'W' : 'E'),
            "[install] done, hooks %s (occlusion=%s, tick=%s%s)",
            coreReady ? "ready" : "INCOMPLETE",
            g_isSolidBlockingBlock ? "available" : "unavailable",
            tickReady ? "on" : "OFF",
            tickReady ? "" : " -> auto attack / HUD buttons / always-aim disabled");
    g_installed.store(true, std::memory_order_release);
}

void *watchThreadMain(void *) {
    if (libraryMapped()) {
        logLine('I', "[watch] %s already mapped", kGameLib);
    } else {
        bool found = false;
        for (int i = 0; i < 12000 && !g_watchStop.load(); ++i) {
            if (libraryMapped()) {
                logLine('I', "[watch] %s mapped after %d probes", kGameLib, i);
                found = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(i < 6000 ? 1 : 50));
        }
        if (!found) {
            logLine('E', "[watch] timeout waiting for %s; AutoAim inactive", kGameLib);
            g_watchRunning.store(false);
            return nullptr;
        }
    }

    for (int waited = 0; waited < kSettleDelayMs && !g_watchStop.load(); waited += 100) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (g_watchStop.load()) { g_watchRunning.store(false); return nullptr; }

    installNow();
    g_watchRunning.store(false);
    return nullptr;
}

void startWatcher() {
    if (g_watchRunning.exchange(true)) return;
    if (pthread_create(&g_watchThread, nullptr, &watchThreadMain, nullptr) != 0) {
        g_watchRunning.store(false);
        logLine('E', "[watch] pthread_create failed");
        return;
    }
    pthread_detach(g_watchThread);
}

// ---------------------------------------------------------------------------
// 自绘悬浮按钮（照 BetterZoom 的做法：模块 draw commands 负责画，引擎导出的
// GameActivityMotionEvent_fromJava 负责触摸）。好处是"隐藏"完全由我们控制，
// 不再依赖启动器按钮列表的同步时机。
struct JniEnvScope {
    JNIEnv *env = nullptr;
    bool attached = false;
    JniEnvScope() {
        if (!g_javaVm) return;
        const jint st = g_javaVm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
        if (st == JNI_EDETACHED) {
            if (g_javaVm->AttachCurrentThread(&env, nullptr) != JNI_OK) { env = nullptr; return; }
            attached = true;
        } else if (st != JNI_OK) {
            env = nullptr;
        }
    }
    ~JniEnvScope() {
        if (!env) return;
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (attached) g_javaVm->DetachCurrentThread();
    }
};

jobject currentApp(JNIEnv *env) {
    jclass at = env->FindClass("android/app/ActivityThread");
    if (!at) return nullptr;
    jmethodID cur = env->GetStaticMethodID(at, "currentApplication",
                                           "()Landroid/app/Application;");
    jobject app = cur ? env->CallStaticObjectMethod(at, cur) : nullptr;
    env->DeleteLocalRef(at);
    return app;
}

bool queryScreenSize(int &w, int &h) {
    JniEnvScope j;
    JNIEnv *env = j.env;
    if (!env) return false;
    bool ok = false;
    do {
        jobject app = currentApp(env);
        if (!app) break;
        jclass appCls = env->GetObjectClass(app);
        jmethodID getRes = env->GetMethodID(appCls, "getResources",
                                            "()Landroid/content/res/Resources;");
        jobject res = getRes ? env->CallObjectMethod(app, getRes) : nullptr;
        if (res) {
            jclass resCls = env->GetObjectClass(res);
            jmethodID getDm = env->GetMethodID(resCls, "getDisplayMetrics",
                                               "()Landroid/util/DisplayMetrics;");
            jobject dm = getDm ? env->CallObjectMethod(res, getDm) : nullptr;
            if (dm) {
                jclass dmCls = env->GetObjectClass(dm);
                jfieldID wf = env->GetFieldID(dmCls, "widthPixels", "I");
                jfieldID hf = env->GetFieldID(dmCls, "heightPixels", "I");
                if (wf && hf) {
                    w = env->GetIntField(dm, wf);
                    h = env->GetIntField(dm, hf);
                    ok = (w > 0 && h > 0);
                }
                env->DeleteLocalRef(dmCls);
                env->DeleteLocalRef(dm);
            }
            env->DeleteLocalRef(resCls);
            env->DeleteLocalRef(res);
        }
        env->DeleteLocalRef(appCls);
        env->DeleteLocalRef(app);
    } while (false);
    return ok;
}

// 用矩形画七段数码管数字（mod 里没有可用字体文件，文字命令未必渲染）
// 照 BetterZoom src/Feedback.cpp 的模型：
//   0..2 = 自定义（轻/中/重 -> 10/25/55ms，amplitude 生效）
//   3..7 = OEM 预置波形 Tick/Click/Thud/Pop/HeavyClick（忽略时长与振幅）
// 洪泛保护：预置 25ms、自定义 15ms 最小间隔；任何失败都静默降级。
// Android Toast：录制成功/进入录制时给玩家一个可见反馈（JNI，失败静默）。
// 由按键回调线程或菜单线程调用；两者都有 Looper，Toast.show() 可用。
void showToast(const char *msg) {
    if (!msg) return;
    JniEnvScope j;
    JNIEnv *env = j.env;
    if (!env) return;
    if (env->PushLocalFrame(16) == 0) {
        jobject app = currentApp(env);
        jclass toast = env->FindClass("android/widget/Toast");
        jmethodID make = toast ? env->GetStaticMethodID(
                                     toast, "makeText",
                                     "(Landroid/content/Context;Ljava/lang/CharSequence;I)"
                                     "Landroid/widget/Toast;")
                               : nullptr;
        if (app && make) {
            jstring js = env->NewStringUTF(msg);
            jobject t = env->CallStaticObjectMethod(toast, make, app, js, 0);
            if (t) {
                jmethodID show = env->GetMethodID(toast, "show", "()V");
                if (show) env->CallVoidMethod(t, show);
            }
        }
        env->PopLocalFrame(nullptr);
    }
}

void fireHaptic(int effectRaw, int durationOverrideMs) {
    const int effect = std::clamp(effectRaw, 0, 7);
    const bool predefined = effect >= 3;
    const long long now = nowMs();
    if (now - g_lastPulseMs < (predefined ? 25 : 15)) return;

    int duration = predefined ? 0
                              : (durationOverrideMs > 0
                                     ? durationOverrideMs
                                     : (effect == 0 ? 10 : (effect == 1 ? 25 : 55)));
    if (!predefined) {
        duration = std::clamp(duration, 1, 500);
    }
    const int amplitude = std::clamp(g_hapticAmplitude.load(std::memory_order_relaxed), 1, 255);
    // 3..7 -> Android VibrationEffect 的预置常量（Tick=2, Click=0, Thud=3, Pop=4, HeavyClick=5）
    static const int kPredefinedMap[5] = {2, 0, 3, 4, 5};
    const int predefinedId = predefined ? kPredefinedMap[effect - 3] : -1;

    JniEnvScope j;
    JNIEnv *env = j.env;
    if (!env) return;

    do {
        jobject app = currentApp(env);
        if (!app) break;
        jclass ctxCls = env->GetObjectClass(app);
        jmethodID getService = env->GetMethodID(ctxCls, "getSystemService",
                                                "(Ljava/lang/String;)Ljava/lang/Object;");
        jstring svc = env->NewStringUTF("vibrator");
        jobject vibrator = (getService && svc) ? env->CallObjectMethod(app, getService, svc)
                                               : nullptr;
        if (vibrator) {
            jclass vibCls = env->GetObjectClass(vibrator);
            jclass effectCls = env->FindClass("android/os/VibrationEffect");
            jobject effectObject = nullptr;
            if (effectCls && predefinedId >= 0) {
                jmethodID createPredefined = env->GetStaticMethodID(
                    effectCls, "createPredefined", "(I)Landroid/os/VibrationEffect;");
                if (createPredefined) {
                    effectObject = env->CallStaticObjectMethod(effectCls, createPredefined,
                                                               (jint)predefinedId);
                }
            } else if (effectCls) {
                jmethodID createOneShot = env->GetStaticMethodID(
                    effectCls, "createOneShot", "(JI)Landroid/os/VibrationEffect;");
                if (createOneShot) {
                    effectObject = env->CallStaticObjectMethod(
                        effectCls, createOneShot, (jlong)duration, (jint)amplitude);
                }
            }

            bool fired = false;
            if (effectObject) {
                jmethodID vibrateEffect = env->GetMethodID(
                    vibCls, "vibrate", "(Landroid/os/VibrationEffect;)V");
                if (vibrateEffect) {
                    env->CallVoidMethod(vibrator, vibrateEffect, effectObject);
                    fired = true;
                }
                env->DeleteLocalRef(effectObject);
            }
            if (!fired) {   // 退化：旧接口
                jmethodID vibrateLong = env->GetMethodID(vibCls, "vibrate", "(J)V");
                if (vibrateLong) env->CallVoidMethod(vibrator, vibrateLong, (jlong)18);
            }
            if (effectCls) env->DeleteLocalRef(effectCls);
            env->DeleteLocalRef(vibCls);
            env->DeleteLocalRef(vibrator);
        }
        if (svc) env->DeleteLocalRef(svc);
        env->DeleteLocalRef(ctxCls);
        env->DeleteLocalRef(app);
    } while (false);
    g_lastPulseMs = now;
}

// 滑动跨档时的震动
void vibrateStep() {
    if (!g_slideHaptics.load(std::memory_order_relaxed)) return;
    fireHaptic(g_hapticEffect.load(std::memory_order_relaxed), 0);
}

// 按下按钮时的震动（短促，效果跟随"震动效果"设置）
void vibratePress() {
    if (!g_pressHaptics.load(std::memory_order_relaxed)) return;
    fireHaptic(g_hapticEffect.load(std::memory_order_relaxed), 10);
}

void appendDigits(std::vector<pl::modmenu::DrawCommand> &cmds, int value, float x, float y,
                  float w, float h, uint32_t color) {
    using pl::modmenu::DrawCommand;
    using pl::modmenu::DrawCommandType;

    static const unsigned char kDigits[10] = {
        0b0111111, 0b0000110, 0b1011011, 0b1001111, 0b1100110,
        0b1101101, 0b1111101, 0b0000111, 0b1111111, 0b1101111,
    };
    // 段位：a顶 b右上 c右下 d底 e左下 f左上 g中
    const float t = std::max(2.0f, w * 0.18f);
    const float vHalf = (h - 3 * t) * 0.5f;

    auto seg = [&](float sx, float sy, float sw, float sh) {
        DrawCommand c = {};
        c.type = DrawCommandType::RectFilled;
        c.x = sx; c.y = sy; c.w = sw; c.h = sh;
        c.color = color;
        cmds.push_back(c);
    };

    char buf[8];
    std::snprintf(buf, sizeof(buf), "%d", value);
    float cursor = x;
    for (const char *p = buf; *p; ++p) {
        if (*p < '0' || *p > '9') continue;
        const unsigned char bits = kDigits[*p - '0'];
        if (bits & 0x01) seg(cursor + t, y, w - 2 * t, t);                      // a
        if (bits & 0x02) seg(cursor + w - t, y + t, t, vHalf);                  // b
        if (bits & 0x04) seg(cursor + w - t, y + t + vHalf + t, t, vHalf);      // c
        if (bits & 0x08) seg(cursor + t, y + h - t, w - 2 * t, t);              // d
        if (bits & 0x10) seg(cursor, y + t + vHalf + t, t, vHalf);              // e
        if (bits & 0x20) seg(cursor, y + t, t, vHalf);                          // f
        if (bits & 0x40) seg(cursor + t, y + h * 0.5f - t * 0.5f, w - 2 * t, t); // g
        cursor += w + t * 1.5f;
    }
}

void refreshHudButton() {
    using namespace pl::modmenu;

    std::vector<DrawCommand> cmds;
    cmds.reserve(16);
    // 自愈：按下状态超过 3 秒还在（漏了 UP/CANCEL）就强制复位
    if (g_pressedMask.load(std::memory_order_relaxed) != 0) {
        const long long held = nowMs() - g_pressedAtMs.load(std::memory_order_relaxed);
        if (held > 3000) g_pressedMask.store(0, std::memory_order_relaxed);
    }
    const bool enabled = g_enabled.load(std::memory_order_relaxed);
    if (!enabled) {
        for (auto &b : g_buttons) b.rect = HudRect{};
        pl::modmenu::submitDrawCommands(kHudModuleId, cmds);
        return;
    }
    if (g_hudWidth <= 0 || g_hudHeight <= 0) {
        if (!queryScreenSize(g_hudWidth, g_hudHeight)) {
            g_hudWidth = 1080;
            g_hudHeight = 2400;
        }
    }

    const bool moduleOn[2] = {g_hudEnabled.load(std::memory_order_relaxed),
                              g_attackHudEnabled.load(std::memory_order_relaxed)};
    for (int bi = 0; bi < 2; ++bi) {
        auto &b = g_buttons[bi];
        if (b.hidden.load(std::memory_order_relaxed) || !moduleOn[bi]) {
            b.rect = HudRect{};
            continue;
        }
        const float size = static_cast<float>(std::clamp(b.size.load(), 85, 300));
        const int px = std::clamp(b.x.load(), 0, 1000);
        const int py = std::clamp(b.y.load(), 0, 1000);
        const float cx = static_cast<float>(g_hudWidth) * px / 1000.0f;
        const float cy = static_cast<float>(g_hudHeight) * py / 1000.0f;
        const float x = cx - size * 0.5f;
        const float y = cy - size * 0.5f;
        b.rect = HudRect{x, y, size, size};

        const bool on = (&b == &g_buttons[0])
                            ? g_alwaysAim.load(std::memory_order_relaxed)
                            : autoAttackActive();
        const bool pressed = (g_pressedMask.load(std::memory_order_relaxed) & (1 << bi)) != 0;
        const uint32_t alpha =
            static_cast<uint32_t>(std::clamp(b.opacity.load(), 10, 100) * 255 / 100);

        DrawCommand bg = {};
        bg.type = DrawCommandType::RectFilled;
        bg.x = x; bg.y = y; bg.w = size; bg.h = size;
        bg.x3 = size * 0.24f;
        bg.color = (alpha << 24) | (on ? 0x002E7D32u : 0x00303030u);
        if (pressed) {
            // 外圈：比按钮大一圈的高亮圆角矩形（按下反馈）
            DrawCommand ring = {};
            ring.type = DrawCommandType::RectFilled;
            const float grow = size * 0.10f;
            ring.x = x - grow; ring.y = y - grow;
            ring.w = size + grow * 2.0f; ring.h = size + grow * 2.0f;
            ring.x3 = size * 0.28f;
            ring.color = (alpha << 24) | (on ? 0x00A5D6A7u : 0x00BDBDBDu);
            cmds.push_back(ring);
            // 按下时底板提亮
            bg.color = (alpha << 24) | (on ? 0x004CAF50u : 0x00505050u);
        }
        cmds.push_back(bg);

        const float inset = size * (pressed ? 0.12f : 0.16f);   // 按下时图标略放大
        if (b.iconReady) {
            DrawCommand img = {};
            img.type = DrawCommandType::Image;
            img.x = x + inset; img.y = y + inset;
            img.w = size - inset * 2.0f; img.h = size - inset * 2.0f;
            img.color = on ? 0xFFFFFFFFu : 0xB0FFFFFFu;
            img.imageId = b.imageId;
            cmds.push_back(img);
        } else {
            DrawCommand dot = {};
            dot.type = DrawCommandType::RectFilled;
            dot.x = x + size * 0.28f; dot.y = y + size * 0.28f;
            dot.w = size * 0.44f; dot.h = size * 0.44f;
            dot.color = on ? 0xFFFFFFFFu : 0xFF9E9E9Eu;
            cmds.push_back(dot);
        }
    }
    if (g_adjustVisible.load(std::memory_order_relaxed)) {
        const HudRect r = g_buttons[1].rect;
        if (r.w > 0) {
            const int value = g_autoAttackIntervalMs.load(std::memory_order_relaxed);
            const float digitH = r.h * 0.30f;
            const float digitW = digitH * 0.62f;
            const float panelH = digitH * 1.7f;
            const float panelW = digitW * 6.5f;
            const float px = std::max(4.0f, r.x - panelW - 12.0f);
            const float py = r.y + (r.h - panelH) * 0.5f;

            DrawCommand panel = {};
            panel.type = DrawCommandType::RectFilled;
            panel.x = px; panel.y = py; panel.w = panelW; panel.h = panelH;
            panel.x3 = panelH * 0.25f;
            panel.color = 0xD0101010u;
            cmds.push_back(panel);

            appendDigits(cmds, value, px + panelW * 0.10f, py + panelH * 0.22f,
                         digitW, digitH, 0xFFFFFFFFu);
        }
    }
    pl::modmenu::submitDrawCommands(kHudModuleId, cmds);
}

// 单一入口：悬浮按钮与键盘快捷键都走这里（2026-11-21 加 F6/F7）。
void toggleAlwaysAim() {
    const bool now = !g_alwaysAim.load(std::memory_order_relaxed);
    g_alwaysAim.store(now, std::memory_order_relaxed);
    if (!now) clearAim();
    cfgSet("alwaysAim", now ? "1" : "0");
    markHudDirty();
    logLine('I', "[hud] aim -> alwaysAim=%d", now ? 1 : 0);
}

void toggleAutoAttackArmed() {
    // 悬浮按钮/快捷键只切"布防"；菜单开关是另一份总开关，两者 AND（使用者要求）。
    // 顺手 setModuleEnabled 只是让启动器尽量跟着变，最终仍以两份状态同时为真才生效。
    const bool now = !g_autoAttackArmed.load(std::memory_order_relaxed);
    g_autoAttackArmed.store(now, std::memory_order_relaxed);
    if (g_menuReady.load(std::memory_order_acquire)) {
        pl::modmenu::setModuleEnabled(kAttackModuleId, now);
    }
    cfgSet("autoAttackArmed", now ? "1" : "0");
    markHudDirty();
    logLine('I', "[hud] attack -> armed=%d effective=%d", now ? 1 : 0,
            autoAttackActive() ? 1 : 0);
}

void triggerHudButton(int index) {
    if (index == 0) toggleAlwaysAim();
    else if (index == 1) toggleAutoAttackArmed();
}

// ---- 键盘快捷键（进程级回调，与按钮是否隐藏无关）----
// F6 = 自动攻击布防开关，F7 = 始终吸附开关。按下沿触发，长按不重复翻转；
// 返回 false：不消费按键，游戏自己该怎么用还怎么用。

// 进程级按键回调：录制态吞掉按键并记录；否则按配置的键码切换。
// 返回 true = 消费（避免音量键同时调音量）。
bool onKeyEvent(const pl::input::KeyEvent &e) {
    const int capture = g_captureAction.load(std::memory_order_relaxed);
    if (capture != 0) {
        if (!e.isKeyDown) return true;
        if (e.keyCode <= 0) return true;
        char toastBuf[96];
        if (capture == 1) {
            g_keyAttackCode.store(e.keyCode, std::memory_order_relaxed);
            cfgSet("keyAttackCode", std::to_string(e.keyCode));
            logLine('I', "[key] recorded %d -> auto attack", e.keyCode);
            const std::string fmt =
                i18n::trs("已记录 %d：自动攻击快捷键", "Recorded %d: auto-attack hotkey");
            std::snprintf(toastBuf, sizeof(toastBuf), fmt.c_str(), e.keyCode);
        } else {
            g_keyAimCode.store(e.keyCode, std::memory_order_relaxed);
            cfgSet("keyAimCode", std::to_string(e.keyCode));
            logLine('I', "[key] recorded %d -> always aim", e.keyCode);
            const std::string fmt =
                i18n::trs("已记录 %d：始终吸附快捷键", "Recorded %d: always-aim hotkey");
            std::snprintf(toastBuf, sizeof(toastBuf), fmt.c_str(), e.keyCode);
        }
        g_captureAction.store(0, std::memory_order_relaxed);   // 自动停录
        // 用完自动把"录制"开关写回关，下次打开菜单显示才对（写 cfg，不改 UI）
        showToast(toastBuf);   // 录完弹提示（提示里带键码，便于确认）
        return true;
    }
    // 总开关关闭时，对应快捷键完全不响应，也不消费按键（音量键恢复原有职责）。
    const bool attackGate = g_hotkeyAttackEnabled.load(std::memory_order_relaxed);
    const bool aimGate = g_hotkeyAimEnabled.load(std::memory_order_relaxed);
    if (!attackGate) g_keyAttackHeld.store(false);
    if (!aimGate) g_keyAimHeld.store(false);
    const int attackCode = g_keyAttackCode.load(std::memory_order_relaxed);
    const int aimCode = g_keyAimCode.load(std::memory_order_relaxed);
    // 两个功能绑到同一个键：都要响应（之前先匹配到攻击就 return，吸附永远收不到）。
    const bool sharedKey = attackCode > 0 && attackCode == aimCode;
    if (sharedKey && e.keyCode == attackCode && (attackGate || aimGate)) {
        if (!e.isKeyDown) {
            g_keyAttackHeld.store(false);
            g_keyAimHeld.store(false);
            return true;
        }
        if (!g_keyAttackHeld.exchange(true)) {
            if (attackGate) toggleAutoAttackArmed();
            if (aimGate) toggleAlwaysAim();
            logLine('I', "[key] %d -> shared: attack armed=%d aim=%d", e.keyCode,
                    g_autoAttackArmed.load(std::memory_order_relaxed) ? 1 : 0,
                    g_alwaysAim.load(std::memory_order_relaxed) ? 1 : 0);
        }
        return true;
    }
    if (!attackGate && attackCode > 0 && e.keyCode == attackCode) {
        static std::atomic<int> ignored{0};
        if (e.isKeyDown && ignored.fetch_add(1, std::memory_order_relaxed) < 5) {
            logLine('I', "[key] %d ignored (attack hotkey control=off)", e.keyCode);
        }
        return false;
    }
    if (!aimGate && aimCode > 0 && e.keyCode == aimCode) {
        static std::atomic<int> ignored{0};
        if (e.isKeyDown && ignored.fetch_add(1, std::memory_order_relaxed) < 5) {
            logLine('I', "[key] %d ignored (aim hotkey control=off)", e.keyCode);
        }
        return false;
    }
    if (g_hotkeyAttackEnabled.load(std::memory_order_relaxed) && attackCode > 0 &&
        e.keyCode == attackCode) {
        if (!e.isKeyDown) { g_keyAttackHeld.store(false); return true; }
        if (!g_keyAttackHeld.exchange(true)) {
            toggleAutoAttackArmed();
            logLine('I', "[key] %d -> attack armed=%d", e.keyCode,
                    g_autoAttackArmed.load(std::memory_order_relaxed) ? 1 : 0);
        }
        return true;
    }
    if (g_hotkeyAimEnabled.load(std::memory_order_relaxed) && aimCode > 0 &&
        e.keyCode == aimCode) {
        if (!e.isKeyDown) { g_keyAimHeld.store(false); return true; }
        if (!g_keyAimHeld.exchange(true)) {
            toggleAlwaysAim();
            logLine('I', "[key] %d -> alwaysAim=%d", e.keyCode,
                    g_alwaysAim.load(std::memory_order_relaxed) ? 1 : 0);
        }
        return true;
    }
    return false;
}

std::atomic<uint32_t> g_stripMask{0};
bool g_stripActive = false;

bool onTouchEvent(const pl::input::TouchEvent &event) {
    if (!g_enabled.load(std::memory_order_relaxed)) return false;
    if (event.pointerId < 0 || event.pointerId >= 10) return false;

    auto hitIndex = [](float x, float y) {
        for (int i = 0; i < 2; ++i) {
            if (g_buttons[i].hidden.load(std::memory_order_relaxed)) continue;
            if (i == 0 && !g_hudEnabled.load(std::memory_order_relaxed)) continue;
            if (i == 1 && !g_attackHudEnabled.load(std::memory_order_relaxed)) continue;
            const HudRect r = g_buttons[i].rect;
            if (r.w <= 0) continue;
            if (x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h) return i;
        }
        return -1;
    };

    PointerSlot &p = g_pointers[event.pointerId];
    switch (event.action) {
        case 0:   // ACTION_DOWN
        case 5: { // ACTION_POINTER_DOWN
            const int idx = hitIndex(event.x, event.y);
            if (idx < 0) return false;
            p.tracked = true;
            p.button = idx;
            p.downX = event.x;
            p.downY = event.y;
            p.lastX = event.x;
            p.downMs = nowMs();
            p.moved = false;
            if (event.pointerId >= 0 && event.pointerId < 32) {
                g_stripMask.fetch_or(1u << static_cast<unsigned>(event.pointerId));
            }
            g_pressedMask.fetch_or(1 << idx, std::memory_order_relaxed);
            g_pressedAtMs.store(nowMs(), std::memory_order_relaxed);
            vibratePress();
            markHudDirty();
            if (idx == 1) {   // 攻击按钮：按住即可左右滑动调间隔
                g_adjustValueF = static_cast<float>(
                    g_autoAttackIntervalMs.load(std::memory_order_relaxed));
                g_adjustPointerId.store(event.pointerId, std::memory_order_relaxed);
                g_adjustingInterval.store(true, std::memory_order_relaxed);
                g_adjustVisible.store(false, std::memory_order_relaxed);   // 按下先不显示
                markHudDirty();
            }
            // 摘指桥生效时不消费：桥会把这只手从游戏输入里摘掉，指针表保持连续
            return !g_stripActive;
        }
        case 2: {  // ACTION_MOVE
            if (!p.tracked) return false;
            // 拖动判定：超过 slop 就记成"拖动"，抬手时不再算点击（BetterZoom 同款）
            if (std::fabs(event.x - p.downX) > kTapSlop ||
                std::fabs(event.y - p.downY) > kTapSlop) {
                if (!p.moved &&
                    g_adjustingInterval.load(std::memory_order_relaxed) &&
                    g_adjustPointerId.load(std::memory_order_relaxed) == event.pointerId) {
                    g_adjustVisible.store(true, std::memory_order_relaxed);   // 越过阈值才显示
                }
                p.moved = true;
            }
            // 增量式调整（BetterZoom 的滑动机制：按每次 MOVE 的位移累加，而不是
            // 用相对按下点的绝对偏移，方向来回变化时更跟手）
            if (g_adjustingInterval.load(std::memory_order_relaxed) &&
                g_adjustPointerId.load(std::memory_order_relaxed) == event.pointerId) {
                const float delta = event.x - p.lastX;
                p.lastX = event.x;
                // 连续累积（BetterZoom 2.5.4：先累加手指位移，只对"结果"做吸附）
                g_adjustValueF = std::clamp(g_adjustValueF + delta * kIntervalMsPerPixel,
                                            1.0f, 2000.0f);

                const int previous = g_autoAttackIntervalMs.load(std::memory_order_relaxed);
                const int step = std::clamp(g_detentStepMs.load(), 10, 500);
                float applied = g_adjustValueF;
                int detentIndex = 0;
                if (g_snapZoom.load(std::memory_order_relaxed)) {
                    // 严格分档：显示值永远是 step 的整数倍（100ms 一级）
                    const int snapped =
                        static_cast<int>(std::lround(g_adjustValueF / step)) * step;
                    applied = static_cast<float>(std::clamp(snapped, step, 2000));
                    detentIndex = static_cast<int>(std::lround(applied / step));
                }
                const int value = static_cast<int>(applied + 0.5f);
                if (value != previous) {
                    g_autoAttackIntervalMs.store(value, std::memory_order_relaxed);
                    // 震动跟随"档位"而不是显示值（BetterZoom 2.5.6 的做法）：
                    // 软吸附时每个触摸事件都变值，但只在跨档时震一次
                    static int lastDetentIndex = -1;
                    const bool crossed = detentIndex != lastDetentIndex;
                    lastDetentIndex = detentIndex;
                    if (!g_snapZoom.load(std::memory_order_relaxed) || crossed) {
                        vibrateStep();
                    }
                    markHudDirty();
                }
            }
            return false;   // MOVE 一律不吞，交还给游戏（BetterZoom 的做法）
        }
        case 1:   // ACTION_UP
        case 6: { // ACTION_POINTER_UP
            if (!p.tracked) return false;
            const int idx = p.button;
            const bool moved = p.moved;
            const bool isTap = idx >= 0 && !moved && (nowMs() - p.downMs) <= kTapTimeoutMs;
            if (event.pointerId >= 0 && event.pointerId < 32) {
                g_stripMask.fetch_and(~(1u << static_cast<unsigned>(event.pointerId)));
            }
            p.tracked = false;
            p.moved = false;
            p.button = -1;

            if (g_adjustingInterval.load(std::memory_order_relaxed) &&
                g_adjustPointerId.load(std::memory_order_relaxed) == event.pointerId) {
                g_adjustingInterval.store(false, std::memory_order_relaxed);
                g_adjustVisible.store(false, std::memory_order_relaxed);
                g_adjustPointerId.store(-1, std::memory_order_relaxed);
                cfgSet("interval", std::to_string(g_autoAttackIntervalMs.load(std::memory_order_relaxed)));
                markHudDirty();
                logLine('I', "[hud] interval adjust done -> %dms (moved=%d)",
                        g_autoAttackIntervalMs.load(std::memory_order_relaxed),
                        moved ? 1 : 0);
            }
            if (idx >= 0) {
                g_pressedMask.fetch_and(~(1 << idx), std::memory_order_relaxed);
                markHudDirty();
            }
            if (isTap) triggerHudButton(idx);
            return !g_stripActive;
        }
        case 3: {  // ACTION_CANCEL
            if (g_adjustPointerId.load(std::memory_order_relaxed) == event.pointerId) {
                g_adjustingInterval.store(false, std::memory_order_relaxed);
                g_adjustVisible.store(false, std::memory_order_relaxed);
                g_adjustPointerId.store(-1, std::memory_order_relaxed);
                markHudDirty();
            }
            if (p.button >= 0) {
                g_pressedMask.fetch_and(~(1 << p.button), std::memory_order_relaxed);
                markHudDirty();
            }
            p.tracked = false;
            p.moved = false;
            p.button = -1;
            return false;
        }
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// 图标：BitmapFactory 解码 mod 目录里的 png，注册成 HUD 图像
bool loadButtonIcon(HudButton &button, const std::string &path) {
    JniEnvScope j;
    JNIEnv *env = j.env;
    if (!env) return false;

    bool ok = false;
    do {
        jclass factory = env->FindClass("android/graphics/BitmapFactory");
        if (!factory) break;
        jmethodID decodeFile = env->GetStaticMethodID(
            factory, "decodeFile", "(Ljava/lang/String;)Landroid/graphics/Bitmap;");
        if (!decodeFile) { env->DeleteLocalRef(factory); break; }
        jstring jpath = env->NewStringUTF(path.c_str());
        jobject bitmap = env->CallStaticObjectMethod(factory, decodeFile, jpath);
        if (!bitmap) {
            if (jpath) env->DeleteLocalRef(jpath);
            env->DeleteLocalRef(factory);
            break;
        }
        jclass bmpCls = env->GetObjectClass(bitmap);
        jmethodID getW = env->GetMethodID(bmpCls, "getWidth", "()I");
        jmethodID getH = env->GetMethodID(bmpCls, "getHeight", "()I");
        jmethodID getPixels = env->GetMethodID(bmpCls, "getPixels", "([IIIIIII)V");
        if (getW && getH && getPixels) {
            const int w = env->CallIntMethod(bitmap, getW);
            const int h = env->CallIntMethod(bitmap, getH);
            if (w > 0 && h > 0 && w * h <= 1024 * 1024) {
                jintArray arr = env->NewIntArray(w * h);
                if (arr) {
                    env->CallVoidMethod(bitmap, getPixels, arr, 0, w, 0, 0, w, h);
                    const jint *px = env->GetIntArrayElements(arr, nullptr);
                    if (px) {
                        std::vector<unsigned char> rgba(static_cast<size_t>(w) * h * 4);
                        for (int i = 0; i < w * h; ++i) {
                            const uint32_t v = static_cast<uint32_t>(px[i]);
                            rgba[static_cast<size_t>(i) * 4 + 0] = (v >> 16) & 0xFF;
                            rgba[static_cast<size_t>(i) * 4 + 1] = (v >> 8) & 0xFF;
                            rgba[static_cast<size_t>(i) * 4 + 2] = v & 0xFF;
                            rgba[static_cast<size_t>(i) * 4 + 3] = (v >> 24) & 0xFF;
                        }
                        env->ReleaseIntArrayElements(arr, const_cast<jint *>(px), JNI_ABORT);
                        ok = pl::modmenu::registerImage(button.imageId, rgba, w, h);
                        button.iconReady = ok;
                    }
                    env->DeleteLocalRef(arr);
                }
            }
        }
        env->DeleteLocalRef(bmpCls);
        env->DeleteLocalRef(bitmap);
        if (jpath) env->DeleteLocalRef(jpath);
        env->DeleteLocalRef(factory);
    } while (false);

    logLine(ok ? 'I' : 'W', "[hud] icon %s register=%d (%s)", button.imageId, ok ? 1 : 0,
            path.c_str());
    return ok;
}

void registerMenu(const std::string &modId) {
    using namespace pl::modmenu;

    ModuleBuilder builder("AutoAim", i18n::trs("瞄准辅助", "Aim Assist"));
    builder.modId(modId)
        .description(i18n::trs(
                "攻击时把视线平滑地对准最近的生物：优先最近攻击过的目标，不在范围内则退回最近生物；"
                "可按方块遮挡过滤、可设置保持时长、可开启始终吸附。",
                "Smoothly aims at the nearest mob on attack: prefers the last attacked target, "
                "falls back to the nearest mob; optional occlusion filter, hold duration and always-aim."))
        .defaultEnabled(cfgOn("AutoAim", true))
        .hideInHudEditor(true)
        .config("enabled", i18n::trs("启用", "Enabled"), ConfigType::Toggle, cfgDef("enabled", "true"))
        .config("range", i18n::trs("搜索半径(格)", "Search radius (blocks)"), ConfigType::SliderFloat, cfgDef("range", "16.0"), "1.0", "32.0")
        .config("turnSpeed", i18n::trs("最大转向速度(度/帧)", "Max turn speed (deg/frame)"), ConfigType::SliderFloat, cfgDef("turnSpeed", "12.0"), "1.0", "60.0")
        .config("smoothing", i18n::trs("转向平滑度", "Turn smoothing"), ConfigType::SliderFloat, cfgDef("smoothing", "100.0"), "0.0", "200.0")
        .config("mobs", i18n::trs("瞄准生物", "Target mobs"), ConfigType::Toggle, cfgDef("mobs", "true"))
        .config("players", i18n::trs("瞄准玩家", "Target players"), ConfigType::Toggle, cfgDef("players", "false"))
        .config("alwaysAim", i18n::trs("始终保持吸附", "Always aim"), ConfigType::Toggle, cfgDef("alwaysAim", "false"))
        .config("visibleOnly", i18n::trs("只吸附可见生物(不被方块遮挡)", "Only visible targets (not blocked)"), ConfigType::Toggle, cfgDef("visibleOnly", "true"))
        .config("freeAimInBox", i18n::trs("准星在碰撞箱内时自由瞄准(不拉回中心)",
                                          "Free aim inside the hitbox (no pull to center)"),
                ConfigType::Toggle, cfgDef("freeAimInBox", "true"))
        .config("hostileOnly", i18n::trs("只吸附敌对生物(按引擎分类)",
                                         "Hostile mobs only (engine category)"),
                ConfigType::Toggle, cfgDef("hostileOnly", "false"))
        .config("skipUnattackable", i18n::trs("跳过不可攻击玩家(创造/旁观)",
                                              "Skip unattackable players (creative/spectator)"),
                ConfigType::Toggle, cfgDef("skipUnattackable", "true"))
        .config("aimOnAttack", i18n::trs("攻击时也吸附", "Aim on attack"), ConfigType::Toggle, cfgDef("aimOnAttack", "true"))
        // depends_on = 组头 Toggle 的 key（照 SweepAttack 的用法）：
        // 关掉"攻击时也吸附"后，启动器会把这一项收起来。
        .config("holdMs", i18n::trs("攻击后保持吸附(毫秒)", "Hold aim after attack (ms)"),
                ConfigType::SliderFloat, cfgDef("holdMs", "400.0"), "0.0", "3000.0", "aimOnAttack")
        .config("postAttackBlock", i18n::trs("攻击后暂停吸附", "Pause aim after attack"),
                ConfigType::Toggle, cfgDef("postAttackBlock", "false"))
        .config("postAttackBlockMs", i18n::trs("暂停时长(毫秒)", "Pause duration (ms)"),
                ConfigType::SliderFloat, cfgDef("postAttackBlockMs", "200.0"), "200.0", "10000.0",
                "postAttackBlock")
        // 快捷键（本模块=始终吸附）：开关在上、录制项在下，关掉开关时启动器会折叠录制项。
        .config("aimHotkeyEnabled", i18n::trs("始终吸附快捷键控制", "Always-aim hotkey control"),
                ConfigType::Toggle, cfgDef("aimHotkeyEnabled", "true"))
        .config("recordAimKey", i18n::trs("录制始终吸附快捷键(点此，再关菜单按键)",
                                          "Record always-aim hotkey (tap, then press key in game)"),
                ConfigType::Button, "", {}, {}, "aimHotkeyEnabled")
        .onToggle([](std::string_view moduleId, bool enabled) {
            cfgSet(std::string("module:") + std::string(moduleId), enabled ? "1" : "0");
            g_enabled.store(enabled, std::memory_order_relaxed);
            logLine('I', "[menu] enabled=%d", enabled ? 1 : 0);
        })
        .onConfigChanged([modIdCopy = modId](std::string_view, std::string_view key,
                                             std::string_view value) {
            cfgSet(key, value);
            const std::string k(key);
            const bool flag = (value == "true" || value == "1");
            if (k == "aimHotkeyEnabled") {
                g_hotkeyAimEnabled.store(flag);
                if (!flag && g_captureAction.load() == 2) g_captureAction.store(0);
                logLine('I', "[key] aim hotkey control=%d", flag ? 1 : 0);
            } else if (k == "recordAimKey") {
                if (!g_hotkeyAimEnabled.load()) {
                    showToast(i18n::trs("先打开「快捷键控制」开关", "Enable the hotkey control first").c_str());
                } else {
                    g_captureAction.store(2);
                    logLine('I', "[key] recording always-aim key...");
                    showToast(i18n::trs("请关掉菜单，按一下要绑定的键",
                                        "Close the menu, then press the key to bind").c_str());
                }
            } else {
                applyOne(key, value);
            }
            logLine('I', "[menu] %s=%s", k.c_str(), std::string(value).c_str());
        })
        .onKeybind([](std::string_view, std::string_view, bool) {});

    const bool moduleOk = builder.registerModule();
    logLine(moduleOk ? 'I' : 'W', "[menu] registerModule=%d", moduleOk ? 1 : 0);
    logLine('I', "[selfcheck] base=0x%zx end=0x%zx probe=%d",
            (std::size_t)pladdr::base(), (std::size_t)pladdr::end(),
            pladdr::readable(reinterpret_cast<const void *>(pladdr::base() + 0x10), 4) ? 1 : 0);

    // ---- 独立模块：自动攻击 ----
    {
        ModuleBuilder attack(i18n::trs("AutoAimAttack", "AutoAimAttack"),
                             i18n::trs("自动攻击", "Auto Attack"));
        attack.modId(modId)
            .description(i18n::trs(
                    "自动对最近的目标挥击：走引擎自己的攻击路径，只在目标处于近战距离且镜头已对准时出手。",
                    "Automatically swings at the nearest target through the engine's own attack path, "
                    "only when it is in melee reach and the view is already aimed at it."))
            .defaultEnabled(cfgOn("AutoAimAttack", false))
            .hideInHudEditor(true)
            .config("interval", i18n::trs("攻击间隔(毫秒)", "Attack interval (ms)"),
                    ConfigType::SliderFloat, cfgDef("interval", "200.0"), "1.0", "2000.0")
            .config("attackRange", i18n::trs("攻击距离(格)", "Attack range (blocks)"),
                    ConfigType::SliderFloat, cfgDef("attackRange", "6.5"), "2.0", "16.0")
            .config("sweep", i18n::trs("范围打击", "Multi-target sweep"),
                    ConfigType::Toggle, cfgDef("sweep", "true"))
            .config("sweepRadius", i18n::trs("范围半径(格)", "Sweep radius (blocks)"),
                    ConfigType::SliderFloat, cfgDef("sweepRadius", "6.5"), "1.0", "8.0", "sweep")
            .config("sweepMax", i18n::trs("最多目标数", "Max targets"),
                    ConfigType::SliderFloat, cfgDef("sweepMax", "32.0"), "1.0", "64.0", "sweep")
            .config("sweepManual", i18n::trs("手动攻击也范围打击", "Sweep on manual attacks too"),
                    ConfigType::Toggle, cfgDef("sweepManual", "true"), {}, {}, "sweep")
            .config("hitJitter", i18n::trs("攻击落点随机化", "Randomize hit point"),
                    ConfigType::Toggle, cfgDef("hitJitter", "true"))
            .config("hitJitterPct", i18n::trs("落点抖动幅度(%)", "Hit jitter radius (%)"),
                    ConfigType::SliderFloat, cfgDef("hitJitterPct", "50.0"), "0.0", "80.0",
                    "hitJitter")
            .config("cpsRandom", i18n::trs("CPS随机化", "Randomize CPS"),
                    ConfigType::Toggle, cfgDef("cpsRandom", "true"))
            .config("cpsVariancePct", i18n::trs("CPS波动幅度(%)", "CPS variance (%)"),
                    ConfigType::SliderFloat, cfgDef("cpsVariancePct", "20.0"), "0.0", "50.0",
                    "cpsRandom")
            .config("hurtCheck", i18n::trs("受击冷却检查(跳过无敌目标)", "Hurt cooldown check (skip invulnerable targets)"),
                    ConfigType::Toggle, cfgDef("hurtCheck", "true"))
            // 快捷键（本模块=自动攻击）：开关在上、录制项在下。
            .config("attackHotkeyEnabled", i18n::trs("自动攻击快捷键控制", "Auto-attack hotkey control"),
                    ConfigType::Toggle, cfgDef("attackHotkeyEnabled", "true"))
            .config("recordAttackKey", i18n::trs("录制自动攻击快捷键(点此，再关菜单按键)",
                                                 "Record auto-attack hotkey (tap, then press key in game)"),
                    ConfigType::Button, "", {}, {}, "attackHotkeyEnabled")
            .onToggle([](std::string_view moduleId, bool enabled) {
                cfgSet(std::string("module:") + std::string(moduleId), enabled ? "1" : "0");
                g_autoAttack.store(enabled, std::memory_order_relaxed);
                markHudDirty();
                logLine('I', "[auto] module=%d (armed=%d)", enabled ? 1 : 0,
                        g_autoAttackArmed.load(std::memory_order_relaxed) ? 1 : 0);
            })
            .onConfigChanged([](std::string_view, std::string_view key, std::string_view value) {
                cfgSet(key, value);
                const std::string k(key);
                const bool flag = (value == "true" || value == "1");
                if (k == "attackHotkeyEnabled") {
                    g_hotkeyAttackEnabled.store(flag);
                    if (!flag && g_captureAction.load() == 1) g_captureAction.store(0);
                    logLine('I', "[key] attack hotkey control=%d", flag ? 1 : 0);
                } else if (k == "recordAttackKey") {
                    if (!g_hotkeyAttackEnabled.load()) {
                        showToast(i18n::trs("先打开「快捷键控制」开关", "Enable the hotkey control first").c_str());
                    } else {
                        g_captureAction.store(1);
                        logLine('I', "[key] recording auto-attack key...");
                        showToast(i18n::trs("请关掉菜单，按一下要绑定的键",
                                            "Close the menu, then press the key to bind").c_str());
                    }
                } else {
                    applyOne(key, value);
                }
                logLine('I', "[auto] %s=%s", k.c_str(), std::string(value).c_str());
            });
        const bool ok = attack.registerModule();
        logLine(ok ? 'I' : 'W', "[auto] registerModule=%d", ok ? 1 : 0);
    }

    // 悬浮按钮的宿主模块（无配置项，只用来控制按钮显隐）
    {
        ModuleBuilder hud(kHudModuleId, i18n::trs("吸附按钮", "Aim Button"));
        hud.modId(modId)
            .description(i18n::trs("控制\"始终吸附\"悬浮按钮的显隐。", "Owns the Always-Aim HUD button."))
            .defaultEnabled(cfgOn(kHudModuleId, true))
            .hideInHudEditor(true)
            // 按钮显隐完全由这个模块的启用状态决定（启动器自己记住状态）。
            // onToggle 可能同步发生在注册过程中，这里只记日志、不回调 preloader。
            .config("hideButton", i18n::trs("隐藏悬浮按钮", "Hide the HUD button"),
                    ConfigType::Toggle, cfgDef("hideButton", "false"))
            .config("buttonX", i18n::trs("按钮水平位置(0-1000)", "Button X (0-1000)"),
                    ConfigType::SliderFloat, cfgDef("buttonX", "930.0"), "0.0", "1000.0")
            .config("buttonY", i18n::trs("按钮垂直位置(0-1000)", "Button Y (0-1000)"),
                    ConfigType::SliderFloat, cfgDef("buttonY", "420.0"), "0.0", "1000.0")
            .config("buttonSize", i18n::trs("按钮大小(像素)", "Button size (px)"),
                    ConfigType::SliderFloat, cfgDef("buttonSize", "120.0"), "85.0", "300.0")
            .config("buttonOpacity", i18n::trs("按钮不透明度", "Button opacity"),
                    ConfigType::SliderFloat, cfgDef("buttonOpacity", "80.0"), "10.0", "100.0")
            .config("pressHaptics", i18n::trs("按下震动（两个按钮）", "Press vibration (both buttons)"),
                    ConfigType::Toggle, cfgDef("pressHaptics", "true"))
            .onToggle([](std::string_view moduleId, bool enabled) {
                cfgSet(std::string("module:") + std::string(moduleId), enabled ? "1" : "0");
                g_hudEnabled.store(enabled, std::memory_order_relaxed);
                markHudDirty();
                logLine('I', "[button] hudModule toggled=%d", enabled ? 1 : 0);
            })
            .onConfigChanged([](std::string_view, std::string_view key, std::string_view value) {
                cfgSet(key, value);
                if (applyOne(key, value)) {
                    logLine('I', "[button] %s=%s", std::string(key).c_str(),
                            std::string(value).c_str());
                }
            });
        const bool hudOk = hud.registerModule();
        logLine(hudOk ? 'I' : 'W', "[button] hud module register=%d", hudOk ? 1 : 0);
    }

    // ---- 独立模块：攻击按钮（位置/大小/透明度 + 吸附 + 震动）----
    {
        ModuleBuilder atkHud(kAttackHudModuleId,
                             i18n::trs("攻击按钮", "Attack Button"));
        atkHud.modId(modId)
            .description(i18n::trs(
                    "自动攻击的悬浮按钮：位置/大小/透明度，以及滑动调整间隔时的吸附与震动。",
                    "The auto-attack HUD button: position/size/opacity, plus detents and haptics "
                    "while sliding to adjust the attack interval."))
            .defaultEnabled(cfgOn(kAttackHudModuleId, true))
            .hideInHudEditor(true)
            .config("hide", i18n::trs("隐藏按钮", "Hide button"),
                    ConfigType::Toggle, cfgDef("hide", "false"))
            .config("x", i18n::trs("水平位置(0-1000)", "X (0-1000)"),
                    ConfigType::SliderFloat, cfgDef("x", "800.0"), "0.0", "1000.0")
            .config("y", i18n::trs("垂直位置(0-1000)", "Y (0-1000)"),
                    ConfigType::SliderFloat, cfgDef("y", "420.0"), "0.0", "1000.0")
            .config("size", i18n::trs("大小(像素)", "Size (px)"),
                    ConfigType::SliderFloat, cfgDef("size", "120.0"), "85.0", "300.0")
            .config("opacity", i18n::trs("不透明度", "Opacity"),
                    ConfigType::SliderFloat, cfgDef("opacity", "80.0"), "10.0", "100.0")
            // ---- 吸附与震动：键名/默认值/范围照 BetterZoom 2.5.7 ----
            .config("slideHaptics", i18n::trs("滑动震动", "Slide Vibration"),
                    ConfigType::Toggle, cfgDef("slideHaptics", "true"))
            .config("hapticEffect", i18n::trs("震动效果", "Vibration Feel"),
                    ConfigType::Radio, cfgDef("hapticEffect", "3"),
                    i18n::trs("轻,中,重,Tick,Click,Thud,Pop,重击",
                              "Light,Medium,Heavy,Tick,Click,Thud,Pop,Heavy Click"),
                    "", "slideHaptics")
            .config("hapticAmplitude", i18n::trs("震动振幅（仅轻/中/重生效）",
                                                 "Vibration Amplitude (Light/Medium/Heavy only)"),
                    ConfigType::SliderInt, cfgDef("hapticAmplitude", "110"), "1", "255", "slideHaptics")
            .config("hapticDurationMs", i18n::trs("震动时长（毫秒）", "Vibration duration (ms)"),
                    ConfigType::SliderInt, cfgDef("hapticDurationMs", "16"), "1", "500", "slideHaptics")
            .config("snapZoom", i18n::trs("吸附（按步长分档）", "Detents (snap to the step)"),
                    ConfigType::Toggle, cfgDef("snapZoom", "true"), "", "", "slideHaptics")
            .config("detentStepMs", i18n::trs("吸附步进（毫秒）", "Detent step (ms)"),
                    ConfigType::SliderInt, cfgDef("detentStepMs", "100"), "10", "500", "snapZoom")
            .onConfigChanged([](std::string_view, std::string_view key, std::string_view value) {
                cfgSet(key, value);
                if (applyOne(key, value)) {
                    logLine('I', "[attackHud] %s=%s", std::string(key).c_str(),
                            std::string(value).c_str());
                }
            })
            .onToggle([](std::string_view moduleId, bool enabled) {
                cfgSet(std::string("module:") + std::string(moduleId), enabled ? "1" : "0");
                g_attackHudEnabled.store(enabled, std::memory_order_relaxed);
                markHudDirty();
                logLine('I', "[attackHud] module=%d", enabled ? 1 : 0);
            });
        const bool atkOk = atkHud.registerModule();
        logLine(atkOk ? 'I' : 'W', "[attackHud] registerModule=%d", atkOk ? 1 : 0);
    }

    // 自绘悬浮按钮：初次绘制
    markHudDirty();

    // 注册全部完成后：把存档值回放到全局变量（界面默认值已经在 cfgDef/cfgOn 里生效）
    cfgReplay();

    // 注册全部完成后再放开回调重入
    g_menuReady.store(true, std::memory_order_release);
}

} // namespace

AutoAim &AutoAim::instance() {
    static AutoAim mod;
    return mod;
}

bool AutoAim::load(pl::mod::ModContext &context) {
    const std::string root = context.modRootPath().string();
    g_logPath = root + "/autoaim.log";
    g_cfgPath = root + "/autoaim.cfg";
    cfgLoad();
    if (FILE *f = fopen(g_logPath.c_str(), "w")) {
        fprintf(f, "AutoAim log opened\n");
        fclose(f);
    }

    g_javaVm = context.javaVm();
    i18n::detect(context.javaVm());
    logLine('I', "load: lang=%s id=%s name=%s version=%s root=%s",
            i18n::chinese() ? "zh" : "en",
            context.id().c_str(), context.name().c_str(),
            context.info().version.c_str(), root.c_str());

    registerMenu(context.id());

    // 触摸：SDK 的进程级回调（没有 unregister 接口，lambda 不捕获任何局部变量）
    pl::input::registerTouchCallback([](const pl::input::TouchEvent &event) {
        return onTouchEvent(event);
    });
    pl::input::registerKeyCallback([](const pl::input::KeyEvent &event) {
        return onKeyEvent(event);
    });

    // 摘指桥：把按钮手指从游戏输入里摘掉（游戏库是 RTLD_LOCAL 加载的，
    // dlsym(RTLD_DEFAULT) 取不到，plui::motion 内部会用 dlopen(RTLD_NOLOAD) 再查一次）。
    g_stripActive = plui::motion::install(&g_stripMask);
    logLine('I', "[touch] strip bridge %s (consume=%d) calls=%llu",
            g_stripActive ? "active" : "unavailable", g_stripActive ? 0 : 1,
            static_cast<unsigned long long>(plui::motion::stats().calls));

    // 图标：用 mod 自己的 icon.png
    loadButtonIcon(g_buttons[0], (context.modRootPath() / "icon.png").string());
    loadButtonIcon(g_buttons[1], (context.modRootPath() / "attack_icon.png").string());
    markHudDirty();
    return true;
}

bool AutoAim::enable(pl::mod::ModContext &) {
    logLine('I', "enable: start watcher (target %s)", kGameLib);
    g_watchStop.store(false);
    g_enabled.store(true);
    startWatcher();
    return true;
}

bool AutoAim::disable(pl::mod::ModContext &) {
    logLine('I', "disable: stop watcher");
    clearAim();
    g_watchStop.store(true);
    g_enabled.store(false);
    return true;
}

bool AutoAim::unload(pl::mod::ModContext &) {
    logLine('I', "unload");
    clearAim();
    closeLogFile();
    g_watchStop.store(true);
    g_enabled.store(false);
    if (g_attackTarget) {
        pl::memory::unhook(g_attackTarget, reinterpret_cast<void *>(&attackDetour));
        g_attackOriginal = nullptr;
        g_attackTarget = nullptr;
    }
    if (g_normalTickTarget) {
        pl::memory::unhook(g_normalTickTarget, reinterpret_cast<void *>(&normalTickDetour));
        g_normalTickOriginal = nullptr;
        g_normalTickTarget = nullptr;
    }
    if (g_applyTurnDeltaTarget) {
        pl::memory::unhook(g_applyTurnDeltaTarget, reinterpret_cast<void *>(&applyTurnDeltaDetour));
        g_applyTurnDeltaOriginal = nullptr;
        g_applyTurnDeltaTarget = nullptr;
    }
    g_installed.store(false);
    return true;
}

} // namespace autoaim
