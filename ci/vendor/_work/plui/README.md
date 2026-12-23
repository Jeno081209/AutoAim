# plui —— 原生模组的统一按钮 / 触控 / 反馈层

> 面向 Minecraft 基岩版 Android（arm64-v8a）preloader 原生模组。
> 目标：**同类功能的 mod 同时安装也不再互相打架**，并且**每个 mod 单独运行时行为完全一致**。
> 本目录同时是给其他开发者抄的模板：`examples/demo-buttons/` 可直接编译安装。

## 1. 它解决什么问题

改造前，三条线各写一套：

| | 战斗辅助 2.41.0 | 碰撞箱测试 0.6.5 | BetterZoom 2.5.7（参考） |
|---|---|---|---|
| 多指 | 有 pointerId 表（0..9） | 只认 `ACTION_DOWN`，单指 | 有 pointerId 表 + 游戏 motion-event 摘指 |
| 消费策略 | 命中即消费 | 命中即消费 | **从不消费**，靠钩子把按钮手指从游戏输入里摘掉 |
| 滑动 | 累计位移 → 只对结果吸附 | 累计位移 | 累计位移 → 只对结果吸附（同一思路） |
| 震动 | 按下 / 跨档 | 按下 | 按下 / 跨档，预置波形可选 |
| 绘制 | 自绘 overlay | 自绘 overlay | 自绘 overlay |
| 图标 | 启动器 PNG 路径 | 内嵌 RGBA | PNG/WEBP/SVG（SVG 走启动器 lunasvg） |
| 设置持久化 | 自己写 cfg | 无 | 自己写 config.json |

结果是同一种手势在三个 mod 里手感不同、边界行为不同，冲突时也很难判断是谁的问题。
`plui` 把上面每一项收敛成一份实现 + 一份规范。

## 2. 依赖与构建

- 头文件：`include/plui/*.hpp`；源码：`src/*.cpp`（**静态编进各 mod**，不额外装 .so，单独运行零依赖）。
- 需要 preloader SDK 头（`pl/…`）与 NDK sysroot，与现有 mod 的构建方式一致。
- 不引入第三方库：图标解码走 Android `BitmapFactory`，SVG 走启动器自带的 lunasvg 桥。

最小接入（见 `examples/demo-buttons/src/main.cpp`）：

```cpp
plui::Options opt;
opt.vm     = context.javaVm();
opt.modId  = context.id();                  // 必须等于生命周期 id
opt.sink   = &myLogSink;                    // 可选
plui::init(opt);

pl::modmenu::ModuleBuilder builder(plui::makeId("hud"), "我的按钮");
builder.modId(plui::modId()).defaultEnabled(true);
plui::config::bind(builder, settings, store, &applySetting);
plui::attachOverlay(plui::makeId("hud"), builder.registerModule());

auto &btn = plui::addButton("aim", plui::anchor(0.93f, 0.42f, 120.0f));
btn.setIcon(plui::makeId("icon.aim"));
btn.onTap([]{ /* ... */ });
```

每 tick 调 `plui::tick()`（必须在游戏线程；示例用 NormalTick 钩子驱动）。

## 3. 目录

```
include/plui/   Types Log Haptics Draw Widget Touch Kit Conflict Icon Config
src/            对应实现
examples/       demo-buttons（可编译的完整示例，同时是模板）
tests/          离线单元测试（编成 aarch64 可执行文件，直接在设备上跑，不需要游戏）
docs/           01 按钮与触控规范 / 02 冲突处理规范 / 03 迁移指南
```

## 4. 已做的离线验证

```bash
bash tests/build.sh        # 编译并运行：PASS: 54 checks, 0 failures
bash examples/demo-buttons/build.sh --package
```

测试覆盖：吸附与档位、阈值提示、上下限、连续模式、NaN 几何丢弃与指令上限、绘制节流/hide、
点击与拖动互斥、slop、单控件单持有者、双指各按各按钮、CANCEL 复位、隐藏不可点。

## 5. 设置项约定

启动器的 Mod Menu **只显示与回调，不保存值**（实测）。所以：

1. 设置项在 `std::vector<plui::config::Setting>` 里**声明一次**；
2. `plui::config::bind(builder, settings, store, apply)` 负责：注册条目 + 改动写盘 + 调 `apply`；
3. `apply` 是**唯一落地入口**，启动时用 `plui::config::replay(...)` 回放一遍；
4. 文件名 `<mod>/<name>.cfg`，`key=value` 每行一条，读到脏值别崩（`getInt` 有默认值）。

## 6. 许可与免责

仅供学习与个人使用；不修改游戏数值、不伪造服务端状态。
