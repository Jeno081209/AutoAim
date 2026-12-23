# 偏移与 ABI 证据（26.60）

本文件记录代码里每一个"魔法数字"的来源，便于复验与换版本。

环境：`<WS>` = `/data/data/ai.antigem/files/home/.dsh/workspaces/incoming`
目标库：`<WS>/lib/26.60/libminecraftpe.so`，342,231,392 B，sha256 `4e7f97ec…`
版本串：库内唯一 `1.26.60.04`（`grep -a` 全库扫描，仅 1 处）。

---

## 1. 六个签名（全部 UNIQUE）

来源：`reference/World-Analysis-main/compatibility/dot60-bindings.json`。
本机复验：`python3 tools/sigscan.py --so ../../lib/26.60/libminecraftpe.so --sigs tools/patterns-dot60.json`
（110 条全表都扫过；本 mod 只用其中 6 条。）

| 签名 | rva（本机实测） | 用途 |
|---|---|---|
| `VersionString` | `0xfaff884` | 仅日志/门禁 |
| `ClientInstanceUpdate` | `0x9b7b278` | 钩子：拿 ClientInstance |
| `ClientInstanceGetLocalPlayer` | `0x9b7f610` | ClientInstance → 自己 |
| `GameModeAttack` | `0x1009cba4` | 钩子：攻击入口 |
| `ActorFetchNearbyActorsSorted` | `0xfdb3228` | 取附近实体 |
| `ActorIsPlayer` | `0xfd8e120` | 区分玩家/生物 |

**交叉核对**：这 6 个 rva 与绑定表记录的 rva **逐条相同**，说明本机 26.60 库与
World-Analysis 的 dot60 目标构建是同一份代码（文件 sha 不同，代码一致）。
构建门禁就是拿这 6 条做等值比较：任一条不等 → 一个钩子都不装。

## 2. `GameModeAttack` 的 ABI（反汇编实证）

`llvm-objdump -d --start-address=0x1009cba4`：

```
1009cba4: FF 43 07 D1   sub  sp, sp, #0x1d0
...
1009cbc4: aa0003f3      mov  x19, x0      ; x0 = GameMode*
1009cbc8: aa0303f4      mov  x20, x3      ; x3 = 指针（调用方传的是 3 个 float）
1009cbcc: ...           ldr  x8, [x24, #0x28]
1009cbd4: aa0103f6      mov  x22, x1      ; x1 = Actor* target
1009cbd0: 2a0203f5      mov  w21, w2      ; w2 = int
```

→ 签名 `bool(void* gameMode, void* target, int a2, void* a3)`。

**唯一直接 BL 调用点**：`0xce2c894`（用 `tools/blscan` 全 .text 扫描得到；
`SurvivalModeAttack 0x100a11c8` 有 0 个直接 BL，说明它只走虚调用）。
调用点附近 `x3` 指向 `sp+0xc` 的三个 float，即第 4 参是 `Vec3` 类的东西。
玩家侧走的是虚函数派发，所以签名匹配到函数体后，虚调用一样会落进来。

## 3. 附近实体枚举 ABI（反汇编实证）

`0xfdb3228` 头部：

```
fdb324c: aa0803f3   mov  x19, x8        ; x8 = 返回结构指针（sret，24 字节）
fdb3250: 2a0203f5   mov  w21, w2        ; w2 = int filter
fdb3258: aa0003f4   mov  x20, x0        ; x0 = Actor* self
fdb3268: 2d400821   ldp  s1, s2, [x1]   ; x1 = Vec3* extent（3 个 float）
fdb326c: bd400824   ldr  s4, [x1, #8]
fdb3264: f9411808   ldr  x8, [x0, #0x230]   ; 位置组件指针
fdb3278: 2d400d00   ldp  s0, s3, [x8]       ; pos.x, pos.y
fdb3288: 1e213800   fsub s0, s0, s1         ; pos - extent
...
fdb327c: a9007e7f   stp  xzr, xzr, [x19]    ; 先把返回值清零
```

→ 元素布局沿用 skill/`SweepAttack` 的实证：`{void* actor; float distance; float pad;}`
（16 字节），返回 `{begin, end, cap}`。

## 4. Actor 偏移（两条独立证据）

| 字段 | 26.52 | 26.60 | 证据 |
|---|---|---|---|
| 位置组件指针 | 0x210 | **0x230** | 引擎自己在 `ActorFetchNearbyActorsSorted` 里用它构造 AABB（见 §3）；26.52 同函数读 `0x210`，正好 +0x20 |
| 旋转组件指针 | 0x218 | **0x238** | ① `dot60-layouts.json` changed_constants：`mActorRotationComponent 0x218 → 0x238`；② 本机 getter 普查：`0xfd869b0: ldr x0,[x0,#0x238]; ret` 与 `0xfdaf960: ldr x8,[x0,#0x238]; ldr s0,[x8,#4]`，对应 26.52 的 `0xf564388(0x218)` |

`Vec2` 顺序（x = pitch，y = yaw）：`0xfdaf960` 只提供 +4 的 float getter（yaw 是最常读的标量），
且 `SweepAttack` 的成品代码用 `rotation.y` 当 yaw。两条独立线索一致。

## 5. 运行时自证

`writeRotation()` 写入前先读现值的合理性检查：`|pitch| ≤ 90.5`、`|yaw| ≤ 720`，
否则判定"偏移不对"直接放弃写入并记一条 `[rot] suspicious component value`。
这把"偏移错"从"写坏内存"降级为"不生效"。

## 6. 复验命令

```bash
cd <WS>/_work/autoaim
python3 tools/gen_signatures.py                 # 重新生成签名头
python3 tools/sigscan.py --so ../../lib/26.60/libminecraftpe.so \
        --sigs tools/patterns-dot60.json         # 110 条矩阵（可选）
./tools/blscan ../../lib/26.60/libminecraftpe.so 0x136869b0 0x1009cba4 0x100a11c8
```

---

## 7. 26.70 适配（2026-12-19，2.57.0）

目标库：`lib/26.70/libminecraftpe.so`（343,574,896 B，sha256 `4058988b…7c26`）。26.70 剥了
RTTI 类名字符串（`5Level`/`5Actor`/`11LocalPlayer` 等 0 命中），以下结论来自本机反汇编 + 签名扫描，
并与 `_work/terminus-2670-ref/src/runtime/CombatTargets2670.hpp` 交叉核对。

### 7.1 签名

| 签名 | 26.70 rva | 结论 |
|---|---|---|
| `GameModeAttack` | `0xf99c554` | 旧模式唯一命中 |
| `ActorFetchNearbyActorsSorted` | `0xf58f9fc` | 旧模式唯一命中 |
| `ActorIsPlayer` | `0xf56a78c` | 旧模式唯一命中 |
| `NormalTick` | `0xa4d327c` | 旧模式唯一命中 |
| `LocalPlayerApplyTurnDelta` | `0xa4d4ba0` | 旧模式/旧深锚点 MISSING；`kApplyTurnDelta2670Pattern` 唯一（唯一命中点 `0xa4d4ba0`） |
| `BlockSourceIsSolidBlockingBlock` | `0xfca1bf8` | 旧模式 MISSING；`kSolidBlocking2670Pattern` 唯一（槽 `0x1c0` thunk） |

- `LocalPlayerApplyTurnDelta` 深锚点生成：
  `python3 tools/mksig_from_rva.py --so ../../lib/26.70/libminecraftpe.so --rva 0xa4d4bc4 --len 28`
  → 前 36 字节通配 + 28 字节固定；26.62/26.66 上 0 命中（26.70 读 `[x0,#0xcc0]`，旧构建 `0xca8`）。
- `BlockSourceIsSolidBlockingBlock`：
  `python3 tools/mksig_from_rva.py --so ../../lib/26.70/libminecraftpe.so --rva 0xfca1bf8 --len 24`
  → `ldr x9,[x0]; ... ldr x4,[x9,#0x1c0]; ... br x4`（26.66 槽 `0x1b8`）。
- 26.70 vtable：GameMode `0x13e1eca0`（槽 0 `0xf99bf20`）/ SurvivalMode `0x13e1edd0`（槽 0 `0xf9a6c10`）；
  两地址点 `[ap-8]=0`，反汇编中析构/构造路径把对象 vptr 写成这两个地址点。

### 7.2 布局

| 项 | 26.60–26.66 | 26.70 | 证据 |
|---|---|---|---|
| Actor AABB | `0x230` | `0x238` | `0xf58fa38: ldr x8,[x0,#0x238]; ldp s0,s3,[x8]...` |
| Actor rotation | `0x238` | `0x240` | `0xfd875e4→0xf563b7c: ldr x0,[x0,#0x240]`（26.70 笔记映射） |
| Actor categories | `0x220` | `0x228` | `0xf576d54: ldr/str w8,[x0,#0x228]` |
| Player+GameMode | `0xA08` | `0xA20` | `0xfc18e60: ldr x0,[x0,#0xa20]; ret` |
| Actor+Dimension | `0x1E0` | `0x1E0` | 未变（26.70 运行时探针亦见） |
| Dimension+BlockSource | `0xD0` | `0xD0` | 未变 |
| GameMode+Player | `0x8` | `0x8` | 未变 |

### 7.3 RTTI 剥离后的替代

- `rttiName()` 在 26.70 上取不到类名（只有诊断用途，显示 `?`）。
- 非生物过滤：由 `isNonLivingEntity(rttiName(actor))` 改为分类位 `0x2`（Mob）：非玩家且
  `(category & 0x2) == 0` 排除；读不到按活物 fail-open。
- 敌对过滤：仍用分类位 `0x4`（Monster）；读不到不排除。

### 7.4 复验命令

```bash
cd <WS>
python3 _work/sigaudit/verify.py autoaim lib/26.62/libminecraftpe.so lib/26.66/libminecraftpe.so lib/26.70/libminecraftpe.so
cd _work/autoaim-dev && bash build.sh --package
```
