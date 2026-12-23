# 战斗辅助（Combat Assist）源码 v2.61.2

Minecraft 基岩版 Android（arm64-v8a）preload-native 模组。

- 先读：`文档/交接文档-战斗辅助.md`（架构、偏移证据、踩过的坑、版本适配流程）
- 构建：`bash build.sh`（需在本工作区 `_work/` 下，依赖 `.tools/env.sh` 与 preloader stub）
- 打包：`bash build.sh --package`
- 发布说明：`文档/发布说明-战斗辅助.md`

注意：`src/Signatures.hpp` 由 `tools/gen_signatures.py` 生成，**不要手改**。

## 2.61.2（2026-12-20）

- **撤回 2.61.1 的压行方案**（压成 534 行影响可读性）：恢复可读源码并做源码级优化，
  `AutoAim.cpp` 3399 → 3141 行（删死代码/冗余诊断/重复注释，统一配置回调与 JNI 环境处理）。
- `build.sh`：`-Oz` + `-flto`；新增 `src/libcxx_demangle_stub.cpp`（hidden 空 `__cxa_demangle`，
  避免 libc++abi 反编译器被拉入）；保留完整 libc++abi/libunwind。
- `libautoaim.so` 336,696 → **147,032 B**（-56.3%）；`.levipack` 214,363 → **155,161 B**。
  功能与 2.61.0/2.61.1 相同（26.70 适配 / 平滑自由瞄准 / 落点与 CPS 随机化 / 受击冷却 /
  范围打击 / 悬浮按钮），cfg 键名与日志前缀未改。未上机验证。

## 2.61.1（已撤回）

- 曾把源码压成 534 行并出包；因影响代码可读性，按使用者要求撤回；以 2.61.2 为准。

## 2.61.0（2026-12-20）

- **受击冷却检查**（开关 `hurtCheck`，默认开）：原版实体受击后 `hurtTime` 被写 10、每 tick 减 1；
  `>0` 期间目标处于受击无敌窗口，攻击不造成伤害却会扣耐久。现在：
  - 自动攻击 / 范围打击：`collectCandidates(..., skipHurt=true)` 直接跳过 `hurtTime>0` 的目标
    （不调用原函数、不扣耐久）；瞄准跟随不受影响（仍可跟着目标，保持吸附不中断）。
  - 手动攻击：`attackDetour` 发现本次 target `hurtTime>0` 时直接跳过原函数并返回 false
    （不产生注定无效的攻击/不扣耐久）。
  - 偏移来自游戏库本身（不是 autoaim-ka 的 0x194）：26.60/62/66/70 四库逐库按机器码核对
    均为 `Actor+0x1b4`；26.70 受伤写 10 @`0xa4d5538`、每 tick 递减 @`0xf2aa6a8`、
    伤害分支 `cmp w8,#1` @`0xf2abf58`。证据见 `文档/交接文档-战斗辅助.md` §14。

## 2.60.0（2026-12-20）

- **攻击落点随机化**（参照 `_work/autoaim-ka/src/ka/Ka.cpp` 的 hit jitter 算法，仅参考算法；
  autoaim-ka 本身未适配 26.70，本 mod 仍用自身 26.70 的 `readAabb`/布局，不引用其旧偏移）：
  - 开关 `hitJitter`（默认开）、幅度 `hitJitterPct`（0–80%，默认 50%，含义为相对 AABB 半边长度；
    50% 与 autoaim-ka 的 `halfExtent * U(-0.5,0.5)` 同分布）。
  - 落点 = 目标 AABB 中心 + 各轴半边长 × pct × U(-1,1)，保证在碰撞箱内；读不到 AABB 时不抖动。
  - 覆盖自动攻击、范围打击每个目标、手动攻击（复制引擎传入的 `a3` Vec3 到本地后抖动再回传，
    不改写调用方缓冲区）。
- **CPS/攻击间隔随机化**：开关 `cpsRandom`（默认开）、波动幅度 `cpsVariancePct`（0–50%，默认 20%）。
  每次自动攻击实际出手后，下一次允许时间 = now + `interval × (1 + v% × U(-1,1))`（1–2000ms）；
  关掉则沿用固定 `interval`。
- 新随机源：`std::mt19937` 线程局部 + 时间/pid 种子；不新增任何签名/偏移。
- 目的：降低固定落点与固定节拍特征；**不保证绕过任何具体服务器检测**。

## 2.59.1（2026-12-20）

- **修近身打不到**：2.59.0 的 `freeAimMarginDeg` 在目标过近时把"角点落在相机平面后方 /
  角投影 >85°"当成"准星在箱内"返回余量 0，导致完全不再吸附；自动攻击因此过不了 10° 门槛而打不出。
  现在这两种情况以及"眼睛已在目标箱体内"一律返回不门控的大余量（按正常比例把准星转向中心）。
- **自动攻击不受自由瞄准门控**：`slot.autoArmed` 时跳过 `freeAimInBox` 的角余量限速，
  保证准星进箱边后仍继续对齐到中心 10° 内，出手不被自由瞄准拦住。
- 手动吸附开启自由瞄准时，箱外接近仍走 2.59.0 的软减速曲线；准星真正命中箱体才停。

## 2.59.0（2026-12-20）

- **平滑自由瞄准（融合 1 软衰减 + 2 惯性尾巴 + 4 速度连续）**：
  - 新增 `AimSlot` 速度状态 `velPitch/velYaw`（度/秒）与 `lastDriveMs`，注入角速度过一阶低通
    （`kDriveTauMs=10ms`）；帧路径与 50ms `normalTick` 路径共用 `computeDriveStep`，按真实 dt 衰减。
  - 箱外按角余量限速：`rate <= kDriveBrakePerSec(30) * marginDeg`，越接近箱边越慢，箱边自然为 0；
    余量由 `freeAimMarginDeg` 用 8 角点 yaw/pitch 极值算保守角矩形 + `viewHitsBox` 精确命中兜底。
  - 进箱后目标速度为 0、速度平滑衰减（不再逐帧硬截断），出箱后再平滑恢复；保留「箱内自由瞄准」
    语义（箱内不主动把准星拉向中心）。
  - 切目标 / 无目标 / 关模块 / `clearAim` / `disable` / `unload` 时清零速度状态。
  - 日志新增 `[turn-drive] margin=… err=… v=… d=…`（前 12 次）。
- 默认参数沿用 2.58.0（间隔 200ms、距离 6.5、范围打击开、半径 6.5、最多 32、手动也范围）。
- 未做真机运行验证。

## 2.58.0（2026-12-20）

- **默认设置调整**：攻击间隔默认 200ms；攻击距离默认 `6.5` 格；「范围打击」默认开；
  范围半径默认 `6.5` 格；最多目标默认 `32`；「手动攻击也范围打击」默认开。
  菜单 `cfgDef` 与全局初值同步更新（`g_autoAttackIntervalMs` / `g_autoAttackRange` /
  `g_sweep` / `g_sweepRadius` / `g_sweepMax` / `g_sweepManual`）。
- 已有 `autoaim.cfg` 里保存过的同名键仍优先于默认值（用户改过的设置不会被覆盖）。
- 只改默认值，签名/布局/档案未动；三库审计与构建包见交付说明。

## 2.57.0（2026-12-19）

- **适配 1.26.70**：`kBuildProfiles` 新增 `1.26.70` 档案。`GameModeAttack`（0xf99c554）、
  `ActorFetchNearbyActorsSorted`（0xf58f9fc）、`ActorIsPlayer`（0xf56a78c）、`NormalTick`
  （0xa4d327c）沿用旧模式唯一命中；`LocalPlayerApplyTurnDelta` 旧模式 MISSING，改用 26.70
  深锚点（0xa4d4ba0，`[x0,#0xcc0]`）；`BlockSourceIsSolidBlockingBlock` 旧模式 MISSING，
  改用槽 0x1c0 thunk（0xfca1bf8）的 26.70 模式。对不上任何档案的构建仍拒绝装载。
- **按构建布局**：`BuildLayout` 随档案选择。26.70：Actor AABB `0x238`、rotation `0x240`、
  categories `0x228`、Player+GameMode `0xA20`；其余（Actor+0x1E0→Dimension+0xD0→BlockSource、
  GameMode+0x8）不变。26.60/26.62/26.66 继续用原来的 `kLayoutLegacy`，旧档案数值未改。
- **RTTI 剥离兜底**：26.70 类名字符串被剥离，`rttiName` 只能用于诊断（显示 `?`）；非生物过滤
  改用引擎类别位（`0x2` = Mob；读不到按活物 fail-open）。`playerIsSurvivalMode` 的 26.70
  vtable 档案记地址点（GameMode 0x13e1eca0 / SurvivalMode 0x13e1edd0），现有 `got==want ||
  got+0x10==want` 同时兼容旧构建。
- **校验**：`build.sh` 编译前对 26.66 / 26.62 / 26.70 跑 `sigaudit/verify.py`，三库通过；
  26.70 两条走 FALLBACK（`kApplyTurnDelta2670Pattern`、`kSolidBlocking2670Pattern`）。
- **真机状态**：尚未上机运行验证；只做了静态反汇编证据、签名唯一性审计、构建与产物核对。

## 2.53.0（2026-11-21）

- **适配 1.26.66**：`kBuildProfiles` 新增 `1.26.66` 档案（六条核心签名 rva + GameMode/SurvivalMode
  vtable，全部来自对 `lib/26.66` 的静态扫描）。没匹配档案时仍拒绝装载，不会带病运行。
- **悬浮按钮状态持久化**：吸附按钮切 `alwaysAim`、攻击按钮切 `module:AutoAimAttack`、
  按住拖出来的攻击间隔 `interval`，以前只改内存，重进游戏就回到旧值；现在都写 `autoaim.cfg`。
- `autoaim.cfg` 改原子写；`playerIsSurvivalMode` 同时接受 vtable 头与首槽两种口径（±0x10）。
- `build.sh` 编译前对 `lib/26.66` + `lib/26.62` 跑 `sigaudit/verify.py`（含四条深锚点回退模式）。
- `2.53.2`：新增键盘快捷键（`pl::input::registerKeyCallback`，与悬浮按钮走同一个 toggle）。
- `2.54.2`：录制流程加 Toast 反馈（进入录制提示"关掉菜单再按键"，录完提示"已记录 <键码>"），
  录制成功即自动停录并保存。菜单开着时按键会被界面吃掉，必须**关掉菜单**再按。
  Toast 文案走 `i18n::trs`，跟随启动器/系统语言（中文/英文）。
- `2.55.0`：快捷键按模块拆分——主模块（瞄准）里有「始终吸附快捷键控制」+「录制始终吸附
  快捷键」，攻击模块里有「自动攻击快捷键控制」+「录制自动攻击快捷键」；录制项用
  `dependsOn` 挂在各自开关下面，开关关掉时菜单折叠、按键也不再响应。
- `2.54.4`：录制入口从 Toggle 改成 **Button**。反编译启动器 `ModConfigView` 确认：
  `ConfigType::Button` 点击时固定发 `onConfigChanged(key, "true")`，不保存状态——
  所以点一下即进入录制，不存在"录完开关还开着"。
- `2.54.1`：快捷键**录制模式**。启动器的 Keybind 控件录不到音量键（实测），改用
  原始按键回调：菜单里打开「录制自动攻击快捷键(打开后按键)」→ 按一下要绑的键 → 记录并
  写 cfg；「录制始终吸附快捷键」同理。默认仍是音量上(24)/音量下(25)。录制开关用完写回
  `false`，但启动器菜单里那一格要重开菜单才会刷新。

## 2.55.0（2026-11-21）

- **菜单开关与快捷键归一**：`autoAttackActive()` 只看模块开关 `g_autoAttack`；
  快捷键/悬浮按钮翻转它之后立即 `setModuleEnabled()`，让启动器保存并刷新菜单状态；
  `onToggle` 也把 `autoAttackArmed` 镜像成同值（兼容旧 cfg）。
  这样「开关能控制状态」：开关 ON = 出手，OFF = 停；快捷键只是替你去拨这个开关。

## 2.55.1（2026-11-21）

- 「自动攻击快捷键控制」「始终吸附快捷键控制」关掉后，对应键**完全不响应、也不消费**
  （音量键恢复系统职责），并打一条 `[key] N ignored (… control=off)` 便于确认。
- 注意：此前设备上装的 2.55.0 是另一会话 18:22 构建（sha `17ce9c78…`），与本包不同；
  本次交付包 sha 以 `SHA256SUMS.txt` 为准。

## 2.56.0（2026-11-21）

- 按使用者要求**回退 2.55.0 的单一状态**：恢复「菜单开关 ∧ 布防位」两处都为真才出手。
  悬浮按钮/快捷键只切布防位（并尽量 `setModuleEnabled` 同步启动器），
  菜单 `onToggle` 只维护总开关。代价：布防位被快捷键关掉后，菜单开关打开也不会出手，
  需要再按一次快捷键布防——这是使用者明确要的语义。
- 2.55.1 的「快捷键控制」门控（关掉后按键不响应、不消费、打 ignored 日志）保留。

## 2.56.1（2026-11-21）

- 修「两个功能绑同一个键只生效一个」：原 handler 匹配到攻击键就 `return true`，
  吸附分支永远到不了。新增共用键分支：按键按下沿同时切换两个功能（各受自己的
  `…HotkeyEnabled` 门控），松键复位两个 held 标志；日志 `[key] N -> shared: attack=… aim=…`。

## GitHub 云端构建

`Build and Release` 工作流使用 Android NDK r28c 在 GitHub Actions 上编译并打包；推送 `v*` tag 时自动创建 Release（`.levipack` + 源码 zip + SHA256SUMS）。
`ci/vendor/` 固定了构建所需的 preloader/plui SDK；`build.sh` 的本地工作区 `.tools` 布局由 `ci/prepare.sh` 在云端还原。
