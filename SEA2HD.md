# 大航海时代 2 高清 Mod（Sea2HD）

本文是本项目的**唯一权威文档**，取代原先散落在 `docs/notes/` 与 `dosbox-staging-src/docs/notes/` 的 16 份笔记，以及本文件的历史版本。

- **代码事实以源码为准**：文中所有行为描述都标注了 `文件:行号`。行号对应撰写时的 `sea2_hd.cpp`（14576 行）、`sea2_hd.h`（81 行）、`sea2_glyph_map.h`（701 行）。
- **旧笔记中的过期结论已就地更正**，不再保留"计划稿"与"实况"两套说法。被证伪的假设集中记在 [§14 设计约束与踩坑](#14-设计约束与踩坑记录)，以免重犯。
- 面向玩家的极简说明另有 `高清版说明文档.txt`（部署根目录），本文面向开发者。
- **仓库内的 `dosbox-staging-src/SEA2HD.md` 是指向本文件的硬链接**（部署根 `SEA2HD.md` 仍是同一份内容，两个路径随便改哪个都生效）。若某次 `git pull` / `checkout` / 编辑器"另存"之后两份内容不再同步（硬链接被替换成一个全新文件而断开），在部署根执行下面这条命令即可重建，然后提交：

```powershell
New-Item -ItemType HardLink -Path dosbox-staging-src\SEA2HD.md -Target SEA2HD.md -Force
```

---

## 目录

1. [项目定位与当前状态](#1-项目定位与当前状态)
2. [仓库与目录布局](#2-仓库与目录布局)
3. [运行方式与配置](#3-运行方式与配置)
4. [每帧渲染管线](#4-每帧渲染管线)
5. [素材契约](#5-素材契约)
6. [字体与文字层](#6-字体与文字层)
7. [立绘层（KAO64）](#7-立绘层kao64)
8. [场景识别与场景底图](#8-场景识别与场景底图)
9. [对话框遮挡模型](#9-对话框遮挡模型窗口覆盖矩形层级指针)
10. [GRAPH 窗口、计算器、YESNO、船只](#10-graph-窗口计算器yesno船只)
11. [已搁置与死代码](#11-已搁置与死代码)
12. [素材生产工具链](#12-素材生产工具链)
13. [诊断与取证](#13-诊断与取证)
14. [设计约束与踩坑记录](#14-设计约束与踩坑记录)
15. [已知限制与后续方向](#15-已知限制与后续方向)
16. [历史时间线](#16-历史时间线)

---

## 1. 项目定位与当前状态

### 1.1 做法

不修改游戏本体，也不新增渲染模块。做法是：

1. 在**模拟器的 VGA 帧缓冲**里识别游戏正在画的低清画面（整屏底图、立绘框、文字格、面板矩形）；
2. 用离线生成的 4 倍高清素材（PNG）**覆盖**这些画面；
3. 其余像素原样保留，保证游戏逻辑、坐标、判定完全不变。

因此本 mod 是"帧缓冲后置处理器"，不是游戏的替代品，也不是通用重采样器。

### 1.2 屏幕几何

| 量 | 值 | 位置 |
| --- | --- | --- |
| 源 VGA 画面 | 640 × 480 | `VgaWidth` / `VgaHeight`，`sea2_hd.cpp:48-49` |
| 内容区 | 640 × 400，整体下移 40 行 | `ContentYOffset`，`sea2_hd.cpp:50` |
| 缩放倍数 | 4 | `HdScale`，`sea2_hd.cpp:47`；`render.cpp:41` `Sea2HdScale = 4` |
| 输出画布 | 2560 × 1920 | 4 × 640 × 4 × 480 |
| 输出行跨度 | `640 * 4 * 4 = 10240` 字节 | 合成入口的强制校验，`sea2_hd.cpp:13453-13463` |

游戏把 640×400 的内容画在 640×480 缓冲的下方 400 行，顶部 40 行留作它用。所有坐标换算都要带这个偏移，例如立绘框原点 `source + (y + ContentYOffset) * stride + x`（`kao_box_origin`，`sea2_hd.cpp:1852-1856`）。

### 1.3 当前已落地 / 未落地

**已落地并默认可见**

- 4 倍最近邻底图放大（所有 HD 图层的回退底）。
- 主菜单 / 新游戏 / 港口 / 海上 / 建筑内等场景的整屏底图（见 §8）。
- 对话框 64×80 立绘（KAO64），含淡入淡出亮度跟随、指针遮挡保护、窗口覆盖让位（见 §7）。
- 全界面文字：1.PAT 5401 槽 + 2.PAT 7650 槽的简体化字形，含半宽/全角/网点底/被覆盖态（见 §6）。
- ASCII 数字与半角字符（见 §6.5）。
- 港口计算器等 GRAPH 面板（见 §10.1）。
- 「是/否」确认框（见 §10.3）。
- 鼠标指针：识别、暂存、最后贴回（见 §9.4）。
- 简繁转换（见 §6.4）。
- 船只 512×384 高清贴图：25 张已就位（2026-12-09 补齐），见 §5.4。

**已搁置 / 已移除（勿当作现状）**

- 港口地图（PORTMAP）整条 HD 管线：编译进二进制但永不被调用。见 §11.1。
- 主菜单整屏匹配：已移除，主菜单 HD 只靠文字层。见 §11.4。
- `sea2_hd_sprite_dump` 配置键：只存在于 conf 文件，代码零引用。见 §11.2。
- KAO48 立绘：只有入口签名识别与诊断打印，没有 HD 绘制管线。见 §11.3。

### 1.4 上游基线

基于 **DOSBox Staging 0.83** 的 fork。改动集中在：

- 新增：`src/misc/sea2_hd.cpp`、`src/misc/sea2_hd.h`、`src/misc/sea2_glyph_map.h`
- 挂载点：`src/gui/render/render.cpp`、`src/cpu/core_normal.cpp`、`src/dos/dos.cpp`、`src/dos/dos_execute.cpp`、`src/hardware/video/vga_memory.cpp`、`src/ints/bios_keyboard.cpp`、`src/ints/int10_modes.cpp`
- 构建：`src/misc/CMakeLists.txt:19`、`src/misc/meson.build:27`

---

## 2. 仓库与目录布局

部署根目录是 `d:\OldGames\Sea2HD\`，源码仓库是它下面的 `dosbox-staging-src\`。两者职责不同，**不要混用**：

```
d:\OldGames\Sea2HD\                 ← 部署根（运行时的相对路径基准）
├─ 大航海时代2(高清).bat             ← 玩家入口脚本
├─ sea2-hd.conf                     ← 主配置（快速启动版）
├─ sea2-hd-*.conf / sea2-*.conf     ← 各场景取证配置，见 §3.3
├─ 高清版说明文档.txt                ← 面向玩家的极简说明
├─ assets\
│  ├─ hd\                           ← 高清素材（sea2_hd_path 指向这里）
│  └─ original\                     ← 从游戏数据导出的低清参考图
├─ sea2\                            ← 游戏本体数据（MAIN.EXE、1.PAT、2.PAT、*.LZW …）
├─ dosbox-staging\                  ← 已编译的模拟器二进制（dosbox.exe + DLL）
├─ dosbox-staging-src\              ← 源码仓库（git）
│  ├─ SEA2HD.md                     ← 本文
│  ├─ README.md                     ← 上游 DOSBox Staging 说明，与本项目无关
│  ├─ src\misc\sea2_hd.*            ← mod 主体
│  ├─ sea2hd\tools\                 ← 素材生产脚本（Python）
│  ├─ sea2hd\runtime\               ← 配置与启动脚本的仓库内副本
│  ├─ sea2hd\tests\                 ← 测试脚本
│  └─ docs\                        ← 上游文档目录（原本项目的笔记已全部并入本文，目录已清空）
├─ tools\                           ← 图集生成脚本（PowerShell）
├─ refs\                            ← 参考图 ref_001..009 + manifest.json
├─ extracted-2026-11-16\            ← 一次性取证导出，非运行依赖
├─ build-sea2\                      ← CMake 构建目录
├─ vcpkg\                           ← 依赖
└─ *.txt / *.log                    ← 诊断转储（scene_blit_log、scene_vga_sites、frame_base_probe 等）
```

要点：

- **`sea2_hd_path = assets/hd` 是相对部署根的路径**，不是相对源码仓库。`assets_original_root` 由它派生：取 `assets_root` 的父目录再拼 `original`（`sea2_hd.cpp:6956-6957`），所以 `assets/hd` 与 `assets/original` 必须始终成对存在。
- `dosbox-staging-src\README.md` 是上游文件，**不要**往里加本项目内容。
- `sea2hd\runtime\` 下的 conf 与 bat 是仓库内副本，与部署根的同名文件内容一致（bat 完全相同；conf 差在 `sea2_hd_scene_gate` 与 autoexec，见 §3.3）。改配置时要意识到有两份。
- 根目录的 `*.txt` / `*.log` 是排查产物，不是文档，可随时删除重生成。

---

## 3. 运行方式与配置

### 3.1 启动

```bat
大航海时代2(高清).bat
```

脚本做三件事（`大航海时代2(高清).bat`）：

1. `cd /d "%~dp0"`，把相对路径基准钉在部署根；
2. 用 PowerShell 量出主屏工作区，按 4:3 算出窗口尺寸与位置（顶端贴工作区顶、底端贴任务栏底），避免固定 1280×960 在 150% DPI 缩放下超出屏幕；
3. `start "" "%~dp0dosbox-staging\dosbox.exe" --conf "%~dp0sea2-hd.conf" --nolocalconf --set window_size=… --set window_position=…`

`--nolocalconf` 保证不会被同目录的 `dosbox.conf` 干扰。

### 3.2 配置项

只有 5 个键是代码真正读取的，全部在 `[render]` 段注册（`render.cpp:1669-1693`），运行时更新回调在 `render.cpp:2932-2943`：

| 键 | 类型 | 默认 | 作用 | 读取处 |
| --- | --- | --- | --- | --- |
| `sea2_hd` | string | `off` | `on` = 正常合成；`trace` = 合成 + 全量追踪日志 | `sea2_hd.cpp:6921` `SEA2_HD_SetMode`，合法值校验 `6923`、`6947` |
| `sea2_hd_path` | string | `../assets/hd` | 高清素材根；`original` 根由它派生 | `sea2_hd.cpp:1117`、`1120`，换路径时 `6956-6961` 重派生并 `reset_assets` |
| `sea2_hd_frame_dump` | int | `0` | >0 时每 N 帧把合成结果写成 PNG 到当前目录 `sea2_frames/`，上限 4000 张 | `sea2_hd.cpp:7017` `SEA2_HD_SetFrameDump`，落盘 `7039-7058`，`FrameDumpMax` `5627` |
| `sea2_hd_scene_gate` | bool | `false` | 场景门控：识别期只匹配不绘制，判定完成后按场景绘制 | `sea2_hd.cpp:7027` `SEA2_HD_SetSceneGate`，闸门 `1084`、`1090`、`1100` |
| `sea2_auto_enter` | bool | `true` | 密码画面自动注入回车（配合吞键） | `sea2_hd.cpp:6885` `SEA2_HD_SetAutoEnter`，`6909`、`12388`；注入点 `dos_execute.cpp:499` |

另有三个**内部开关**，不走配置文件，由代码在 trace 模式下置位（`sea2_hd.h:11-17`、`sea2_hd.h:71`）：

- `sea2_hd_trace_loadseg` —— 只追踪指定被模拟程序的段地址（`core_normal.cpp:138-139`）
- `sea2_hd_string_trace` —— 字符串操作追踪（`core_normal.cpp:153`）
- `sea2_hd_glyph_watch` —— 字模观察窗口 `(start, end)`（`core_normal.cpp:195-197`）
- `sea2_hd_vga_write_trace` —— VGA 平面写追踪，供 SceneProbe 诊断（`vga_memory.cpp:291`）

**已死的键**：`sea2_hd_sprite_dump`。它出现在 `sea2-hd-ships.conf` 与 `sea2-hd-sprite.conf` 里，但对整个 `src\` 树的大小写敏感检索**零引用**，代码已不再读取。见 §11.2。

### 3.3 配置文件清单

部署根 8 份，全部共用同一套硬件/显示参数（`output=texturenb`、`aspect=auto`、`shader=sharp`、`integer_scaling=off`、`viewport=fit`、`image_adjustments=off`、`memsize=16`、`core=normal`、`cpu_cycles=10500`、`cpu_throttle=off`、`xms/ems/umb=on`），差别只在 HD 开关与 autoexec：

| 文件 | `sea2_hd` | `sea2_hd_scene_gate` | `sea2_hd_frame_dump` | autoexec |
| --- | --- | --- | --- | --- |
| `sea2-hd.conf` | `on` | `on` | — | `mount c sea2` → `fmdrv` → `main`（`play` 被注释） |
| `sea2-hd-runtime.conf` | `on` | 未设 | — | `mount c sea2` → `play`（完整开场） |
| `sea2-hd-ships.conf` | `on` | 未设 | `0` | `fmdrv` → `main` |
| `sea2-hd-sprite.conf` | `on` | 未设 | `60` | `fmdrv` → `main` |
| `sea2-hd-trace.conf` | `trace` | 未设 | `30` | `fmdrv` → `main` |
| `sea2-hd-dump.conf` | `on` | 未设 | `90` | `play` |
| `sea2-trace.conf` | `trace` | 未设 | 未设 | `play` |
| `sea2-debug.conf` | **无任何 sea2 键** | — | — | `play`（原生对照配置） |

`sea2-hd.conf` 的 autoexec 用 `fmdrv` + `main` 跳过 `OPEN.EXE` 的开场字幕；想恢复完整开场动画，删掉那两行、取消 `play` 的注释即可（`sea2-hd.conf:53-57`）。

`sea2-debug.conf` 不含任何 `sea2_hd` 键，等价于原生配置，用来做 A/B 对照。

---

## 4. 每帧渲染管线

### 4.1 接入点

模拟器只在两个条件下调用合成：`SEA2_HD_IsActive()`（`render.cpp:48`）与 `SEA2_HD_NeedsFrame()`（`render.cpp:263`）。每帧推进由 `SEA2_HD_AdvanceFrame()`（`render.cpp:256`）驱动，唯一绘制入口是 `SEA2_HD_Composite()`（`render.cpp:416`，定义 `sea2_hd.cpp:13446`）。

输出侧：`use_sea2_hd()` 要求源宽必须是 640（`render.cpp:46-48`），否则整条 HD 路径不启用；`sea2_hd_line_handler`（`render.cpp:173`）负责把 4 倍放大的行写进输出缓冲；`render_reset`（`render.cpp:472-501`）负责清理。

### 4.2 层级模型

权威定义在 `sea2_hd.cpp:11702-11706` 的注释里，从下到上：

1. **整屏底图**（FRAMES / NEWGAME / SCENES / SHIP）
2. **对话、菜单、窗口、立绘**（含窗口像素还原与文字）
3. **是否选择框**
4. **鼠标指针永远最后**

### 4.3 实际执行顺序

`SEA2_HD_Composite` 内的调用次序（`sea2_hd.cpp:13446-14576`）：

| # | 步骤 | 函数 / 行号 |
| --- | --- | --- |
| 0 | 守卫：`IsActive()`；目标 stride 必须等于 `VgaWidth*4*HdScale` | `13450`、`13453-13463` |
| 1 | **4 倍最近邻底图放大**，把游戏原始 640×480 铺满 HD 画布，作为所有图层的回退底 | `13466-13480` |
| 2 | **屏幕淡入淡出检测**：32×24 亮度网格 + 8 帧历史，同通道 ≥35% 格子同向漂移 → `screen_fading = true` | 常量 `1013-1016`，判定 `13490-13524` |
| 3 | **窗口跟踪 + 层级占位规划** | `window_update`（`13529`，定义 `13239`）、`plan_layer_claims`（`13531`，定义 `12122`） |
| 4 | **第 1 层 场景底图**：清遮罩、恢复指针暂存，再分派到 frame / newgame / port / sea / interior，最后画船 | `13534-13547`，`draw_scene_pictures`（定义 `12163`） |
| 5 | ~~港口地图 HD~~ | `13551-13564` **整段被注释掉**，见 §11.1 |
| 6 | **第 2 层 KAO64 立绘 / 对话框**：先统计场景立绘框完整性，再遍历 `draw_commands` 判定、取素材、淡入调制、指针保护、逐像素 alpha 混合（跳过被窗口覆盖格）、登记 `mark_hd_art` | `13566-13846` |
| 7 | **第 2 层窗口还原**：把窗口真正重画过的格子退回游戏原像素，保证窗口压住低层 HD | `window_restore_pixels`（`13851-13854`，定义 `13350`） |
| 8 | **第 3 层 GRAPH 窗口 / 计算器**：仅 Port 场景且非探测阶段 | `draw_graph_pictures`（`13859-13863`，定义 `11548`） |
| 9 | **文字**：简化字形在立绘之后绘制，逐格 `draw_text_cell` | 调用点 `14131`，定义 `4306` |
| 10 | **ASCII 数字** | `draw_ascii_digit`，调用点 `14498`，定义 `4702` |
| 11 | **是否选择框** | `draw_yesno_picture`（`14533`，定义 `11954`） |
| 12 | **指针**，永远最后 | `draw_pointer_overlay`（`14567`，定义 `9635`） |

第 8 步的次序有明确理由，注释在 `13856-13858`：**计算器必须画在第 2 层窗口与立绘之后、是否选择框之前**。早于窗口画会被窗口盖掉，晚于 YESNO 画会盖住确认框。

### 4.4 场景切换时的状态清理

- `drop_scene_text_state`（`sea2_hd.cpp:12461`）：清空文字格、ASCII 格与 GRAPH 素材，**但不清窗口注册表**——窗口跨场景仍然有效。
- `drop_scene_commands`（`sea2_hd.cpp:1364`）：立绘命令随场景切换丢弃。
- `frame_rebuild` 计数器：触发 `drop_scene_commands` 并把 `composite_count` 归零。
- `scene_reentry_active`（`14536`）/ `scene_reentry_start_frame`（`14540`）+ `SceneReentrySettleFrames = 30`：场景重入后的静默期，避免用上一场景的残影判定。

---

## 5. 素材契约

### 5.1 两个根目录

| 变量 | 默认 | 用途 |
| --- | --- | --- |
| `assets_root` | `../assets/hd`（`sea2_hd.cpp:1117`） | 高清素材 |
| `assets_original_root` | `assets_root` 父目录 + `original`（`sea2_hd.cpp:1120`、`6956-6957`） | 低清参考图 |

`resolve_asset`（`sea2_hd.cpp:1122`）的策略是**先查 hd，找不到再回退 original**。这意味着：一张图只要放在 `original/` 下就能被"找到"，但 HD 管线通常还要求尺寸恰好是 4 倍，尺寸不对会直接报错跳过，而不是静默放大。

### 5.2 场景图目录表

`SceneFolders[]`（`sea2_hd.cpp:9088`，规格 `SceneFolderSpec` 定义 `9076-9086`，字段 `name / folder / hd_folder / x / y / width / height / masked / recognize_only / low_optional`）：

| 目录 | 内容 | 位置与尺寸 | 备注 |
| --- | --- | --- | --- |
| `SCENES` | `graph-0NN` 室内小画 | 贴 `(104, 56)`，136×112 | hd 与 original 各 16 张（`graph-006..021`），一一对应 |
| `FRAMES` | `port.png`、`sea.png` | 240×120 贴 `(200, 40)`；224×160 贴 `(208, 200)` | `low_optional = true`：**`original/FRAMES` 是空目录**，参考图从 hd 自举 |
| `NEWGAME` | `graph-003` | 272×160 贴 `(184, 180)` | hd 与 original 各 1 张 |

`FRAMES` 类要求 HD 图**带 alpha**，匹配后逐像素保留源 alpha（注释在 `sea2_hd.cpp:9271-9279`）。

预载入口 `preload_scene_pictures`（`sea2_hd.cpp:9100`）按目录表逐个加载 original 参考图，HD 图取同名 4 倍 PNG。

### 5.3 立绘目录

`get_kao64_asset`（`sea2_hd.cpp:1670`）只构造一种路径：

```
KAO/portraits/%03u.png      // u = entry，0..255
```

尺寸必须恰好 **256×320**（64×80 的 4 倍），否则记为 `Missing` 并告警（`1707-1716`）。缺失会被记住，**不会每帧重试磁盘 I/O**（`1681-1683`）。

> **注意**：`assets/hd/KAO/` 下还有 `items/`（43 张，`213.png` 起）与 `discoveries/`（85 张，`128.png` 起）两个目录，但引擎**从不加载它们**——路径是硬编码的 `KAO/portraits/`。这两个目录目前是死重，要么并入 `portraits/`，要么删掉。
>
> `hd/KAO/portraits/` 有 129 个文件，比 original 多的那个是 `webp2png.bat`；预载扫描按"文件名长度必须为 7"过滤（`sea2_hd.cpp:1755`），所以它被自然跳过，无害但建议清理。

预载入口 `preload_kao64_assets`（`sea2_hd.cpp:1746`）在**游戏启动时**遍历 `original/KAO/portraits` 逐个解码。理由写在 `1741-1745`：延迟到首次使用时解码，会把磁盘读和 PNG 解码压进第一次显示立绘的那一帧，在选人画面造成可见的卡顿；提前解码则让那一帧完全不受影响。

### 5.4 船只

- 参考图：`original/SHIPS/*.png`，必须 **128×96**（`sea2_hd.cpp:11092-11093`，`ShipPictureWidth/Height`）。
- 高清照：`hd/SHIPS/<完全同名>.png`，必须 **512×384**（128×4 × 96×4），否则 `LOG_WARNING` 并跳过（`11087-11095`）。
- 槽位只有两个实测过的：`(136, 88)` 船只信息面板、`(120, 200)` 造船厂购船面板（`ShipSlots`，`sea2_hd.cpp:11003-11006`）。
- 匹配阈值：`ShipPictureTolerance = 12`、`MinMatchPercent = 85`（`sea2_hd.cpp:10992`、`10995`）。
- 只在 Sea 场景绘制（`draw_ship_pictures`，`sea2_hd.cpp:11180`）。

> **素材现状（2026-12-09）**：`original/SHIPS/` 是 `graph-028-128x96.png` … `graph-052-128x96.png` 共 25 张；`hd/SHIPS/` 现已有**同名** 25 张，尺寸 **512×384、RGBA、alpha 全 255**（不挖空 —— 船图整块就是船画，含海面背景，整矩形覆盖即预期效果）。14× 原始母版（1792×1344 RGB）备份在 `refs/ship-hd-source-14x/`。注意：alpha 全 255 意味着整块矩形无条件覆盖游戏原像素，若将来船图与面板数值区重叠，需改为带掩码的 RGBA。

### 5.5 GRAPH 面板

`preload_graph_arts`（`sea2_hd.cpp:11401`）扫描 `original/GRAPH` 下全部 `.png`：

- 跳过 `yesno` 前缀（`11430`）——YESNO 走单独通道，见 §10.3；
- 跳过全屏尺寸（`11447`）——整屏底图走 §5.2 的目录表；
- HD 对应 `hd/GRAPH/<同名>.png` 必须是 4 倍尺寸（`11458-11461`）。

当前 `original/GRAPH` 有 22 张，`hd/GRAPH` 只有 `graph-001-136x152.png`（计算器）与两张 yesno，所以**只有计算器一张可用**。

匹配阈值：`GraphMatchTolerance = 8`、`GraphMatchMinPercent = 60`（`sea2_hd.cpp:11370`、`11373`）。

### 5.6 字体素材

| 文件 | 位置 | 说明 |
| --- | --- | --- |
| `simplified_atlas.png` | `assets/hd/` | 4096 × 5208，**离线烘焙**的简体字形图集，64 列 × 93 行 = 5952 槽 |
| `font2_atlas.png` | `assets/hd/`，经 `resolve_asset`（`sea2_hd.cpp:3049`） | 4096 × 6720，64 列 × 120 行 = 7680 槽，装 2.PAT 的 7650 个字 |
| `2.PAT` | 三个候选路径，`sea2_hd.cpp:2989-2993` | `assets_root/../.. /sea2/2.PAT` → `assets_root/2.PAT` → `./2.PAT` |
| `1.PAT` | **不直接读磁盘** | 游戏运行时经 `SEA2_HD_TraceDosRead`（`sea2_hd.cpp:5960`）读盘时顺带索引字模 |

图集几何见 §6.1。

### 5.7 没有 manifest

`manifest.json` 只存在于 `refs/` 目录，`sea2_hd.cpp` 中**零匹配**——引擎不读任何清单文件。所有素材发现都是"扫目录 + 名字匹配 + 尺寸校验"。

---

## 6. 字体与文字层

### 6.1 两套字模文件与图集布局

游戏用两个 PAT 文件存字模，格式相同：**16×14 点阵、28 字节/字**（14 行 × 2 字节，行内 16 位）。

| 文件 | 大小 | 槽数 | 内容 |
| --- | --- | --- | --- |
| `1.PAT` | 173112 | 6086 槽（0..6085），其中前 5401 槽是汉字 | 常用字（Big5 一级）+ 符号 + ASCII |
| `2.PAT` | 217600（425 扇区 × 18） | 7650 槽 | Big5 二级字 |

`173112 = 6086 × 28 + 8 × 338`，文件恰好容纳整数个槽，末尾无残余字节。

图集瓦片尺寸：`GlyphTileWidth = 16 × 4 = 64`、`GlyphTileHeight = 14 × 4 = 56`（`sea2_hd.cpp:401-402`），每行 `GlyphAtlasColumns = 64` 个瓦片（`400`）。

槽位分配（`sea2_hd.cpp:400-443`）：

```
0        .. 5400   1.PAT 汉字（FirstRecord = 0x0840 = 2112？见下）
             ↑ RecordCount = 5401
5411     .. 5439   扩展字（ExtraGlyphFirstAtlasTile = 5411）
5440     .. 5488   符号（SymbolFirstAtlasTile = 5440，SymbolRecordCount = 408）
5848     .. 5942   ASCII 可打印 95 个（AsciiFirstAtlasTile = 5440 + 408，AsciiPrintableCount = 95）
                   → TotalAtlasTiles = 5943
6016     .. 13665  Font2（Font2FirstAtlasTile = ceil(5943/64)*64 = 6016，
                     Font2RecordCount = 7650，Font2RecordBase = 0x8000）
                   → AllAtlasTiles = 13666
```

`simplified_atlas.png` 是 5952 槽（≥ 5943），只烘焙第一段；**Font2 的瓦片在加载时由位图现造**（`build_font2_tiles`，`sea2_hd.cpp:3111`），不走那张 PNG 的槽位——`font2_atlas.png` 是独立文件。

字模瓦片索引函数 `glyph_atlas_tile`（`sea2_hd.cpp:635`）；空白字模判定 `is_blank_glyph_bitmap`（`3272`）；墨点上限 `MaxGlyphInkPixels = 150`（`374`）。

### 6.2 文字格识别

文字不是"OCR"，而是**在帧缓冲里找出游戏刚画的 16×14 字模格，再用图集里的 4 倍瓦片覆盖**。

关键常量（`sea2_hd.cpp:314-324`）：

| 常量 | 值 | 含义 |
| --- | --- | --- |
| `TextGlyphWidth` / `TextGlyphHeight` | 16 / 14 | 单字点阵尺寸 |
| `TextGlyphBytes` | 28 | 单字字节数 |
| `StagingGlyphOffset` | `0xf812` | 字模暂存区偏移 |
| `MaxTextCells` | 1200 | 一帧最多登记的文字格 |
| `TextCellMissLimit` | 3 | 连续失配多少次后丢弃该格 |

函数链：

- `register_text_cell`（`3349`）——登记候选格
- `identify_text_cell`（`3435`）——主识别
- `identify_text_cell_partly_covered`（`3547`）——被窗口/指针部分遮挡时
- `identify_text_cell_stipple`（`3733`）——网点抖动底（`stipple_display_gray`，`3852`）
- `identify_text_cell_while_covered`（`3876`）——覆盖期间维持
- `text_cell_matches_colors`（`4003`）——颜色一致性校验
- `text_cell_clean_rows`（`4275`）——行级清洗
- `next_text_cell` / `prev_text_cell`（`4174` / `4203`）——遍历
- `draw_text_cell`（`4306`）——落笔

**词级修补表** `TextWordPatches`（`sea2_hd.cpp:4164`）+ `patched_text_record`（`4229`）：某些字在特定词里字形不同，用表驱动修补，不是硬编码分支。

#### 指针藏格重贴的行证据半径（2026-12-22）

ca75812（是/否框修复）引入"指针藏格重贴"机制：整格被指针盖死的格没有像素可核对，识别失败走豁免分支标记 `pointer_hidden`（misses 不累加、`verified` 保持）；绘制阶段若同行还有邻居这一帧被识别出来（行证据 `line_alive`），说明这一行仍画在当前画面上，该格照记下的字形整格重贴高清，指针像素随后贴回；找不到活着的邻居就不画——宁可回低清，也不把旧画面的字带到新画面上。行证据半径 `LineEvidenceRadius` 当时按"整屏宽度"保守取 400。

**Bug**：码头建筑内点击一级菜单（出/航/補/給/船/5862，x=496/528，y=120/144/168，字距 32）后二级菜单出现，游戏把一级菜单格内容整格改写。点击后鼠标不动，`pointer_reaches`（格矩形 + 24px 外扩）对六格为真 → 豁免分支标记 `pointer_hidden`，misses 永不累加、`verified` 恒真；二级菜单列 x=240（一/二/三/四/五/六，F1272-F1274 注册）与一级菜单行同高（y=120/144/168），dx=256/288 被 400 的半径借作行证据 → 已被改写的一级菜单旧字每帧重贴，鼠标不动就一直残留；移开鼠标后 `pointer_reaches` 失效、misses 累加到 3 → `verified=false` → 停画，残留消失。

**trace 证据**（`sea2_window_events.txt` F1264-F1295）：F1266 六格尚经干净行兜底认出（`PART ok=1 rows=16128/15/3840`），F1267 起 `rows=0`（14 行全部打脏，指针描边细、内部透明，正常压字不会整格打脏），F1270 起每帧 `PART fail=17`；`PARTFOREIGN` 直方图显示格内出现 36-39 个橙像素（`00f3a261`，二级菜单墨色）与 17-80 个黑像素——内容被确定性替换，非指针遮挡。残留期 y∈{120,144,168} 上全会话只有两族格：一级菜单（496/528）与二级菜单列（240），无其他邻居。

**修复**：`LineEvidenceRadius` 400→160。判据：文字逐行整行书写，一行被改写时它自己的邻居会一起消失，此时同一 y 上远距离"活着"的格只可能是别的界面恰好同高的文字，不是"这一行还在屏幕上"的证据。半径必须盖住真实字距：字距 ~80（主菜单）时指针精灵加边距够不到邻格，最近活邻居 dx=80；字距 32（码头菜单）时指针至多盖住相邻两格，被盖格的最近活邻居 dx≤64；连续两格被盖且邻格又被窗口遮的极端情形为两倍字距（~160）。取 160 恰好排除复现的 dx=256/288，且对 ca75812/b97f184 的合法场景（最近邻居 ≤1 倍字距）留有两倍裕量。ca75812 之前 `!seen_this_frame` 直接停画、并无行证据机制，400 从不是实测需求，只是保守放宽。

### 6.3 ASCII 与数字

半角字符走独立通道，因为它们的尺寸（8×16）与汉字（16×14）不同，且数字频繁变化、被指针压住的概率最高。

- `register_ascii_cell`（`3384`）、`ascii_from_bitmap`（`595`）、`ascii_mask`（`614`）
- `identify_ascii_cell`（`4375`）、`identify_ascii_cell_partly_covered`（`4580`）、`identify_ascii_cell_while_covered`（`4969`）
- `ascii_cell_visible_matches`（`5128`）、`ascii_cell_open_counts`（`4851`）
- `ascii_cell_under_pointer`（`4881`）、`restore_ascii_pointer_pixels`（`4900`）、`restore_ascii_covered_pixels`（`4789`）
- `draw_ascii_digit`（`4702`）
- 面板数字扫描：`scan_panel_digits`（`7118`），区域表 `PanelScanRegions`（`7098`）

#### 数字属于窗口，不属于"被窗口遮挡"（2026-12-14）

同一扇窗口里的汉字从不因为面板重画而掉回低清，数字曾经会。根因是数字通道比文字多了一层"窗口遮挡"判定，而它只比 `order`，分不清**"我画在窗口里"**和**"窗口压在我上面"**：列表面板被重画（移动光标、刷新）后把 `order` 刷新到更晚，整块日期列就被判成"被盖住"，`identify_ascii_cell` 弃权全部像素 → `colors_valid = false` → 数字停画。

现在两条通道的判断层一致：

- 文字：遮挡只认登记遮挡矩形（`identify_text_cell_partly_covered` 的 `rect_abstained`），像素仍与记住的字形吻合就 `verified`，不查窗口表。
- 数字：`ascii_window_occluded()` 只把"跨在格子边界上、比这一格画得更晚"的窗口算作遮挡；**完整包住这一格的窗口是它的承载面板**，面板重画刷新 `order` 也不会遮住自己的内容。识别（`identify_ascii_cell` 的 `occluded`）与绘制阶段的 `keep` 掩码都走这一个判据。

另一条相关规则：`!seen_this_frame` 不再直接停画。静止画面（读档列表、港口面板）画完一遍后游戏不再重绘，旧逻辑"没被指针盖住就判失效"会让数字在零点几秒后全部掉回 4 倍原像素；现在先用 `ascii_cell_visible_matches` 核对像素是否仍是这个数字，再决定画不画。

#### 指针压在数字格上时，像素不符不停画（2026-12-21）

现象：建筑内（以及"其他"场景）鼠标悬停在右侧面板数字上时，数字掉回低清；港口大地图（Port）没有此问题。根因：箭头由 DOS 鼠标驱动（XOR，背景色 ^0x0f）或游戏自绘写进帧缓冲，压在数字格上的像素干扰 `ascii_cell_visible_matches` 的逐像素判定，把吻合度压到阈值以下 → `reason=4` 停画 → HD 瓦片撤下、游戏低清数字重贴。`reason=4` 路径原先不豁免 `covered` 格，与循环一的原则（"指针下失败说明不了什么：缺的是被藏住，不是消失了"）和 `reason=5` 的指针豁免不一致。

现在 `reason=4` 只在 `!covered` 时置位：指针压着格时照常画高清（判定函数仍照常调用，保留高亮行墨/纸互换的副作用）。箭头最终由 `draw_pointer_overlay` 以最高层贴回（§9.4），HD 瓦片盖住它也不会丢；换屏时未 `_seen` 的格 `colors_valid=false`，`reason=3` 仍照常触发。trace 证据：`sea2_window_events.txt` 仅有的两条 `reason=4` 事件均 `covered=1`（F7922 scene=Other、F8553 building=1）。

排查用探针：`ASCIISKIP`（`reason=1` 整格异物 / `2` 未重画 / `3` 颜色未验证 / `4` 可见像素不符 / `5` 露出的笔画或纸色不足 / `8` 无干净行）与 `ASCIICNT`（每 30 帧登记数与认出数），均受 `sea2_trace_on` 门控、每帧限流。

#### 建筑内数字悬停"高清+原图叠加"：首轮误判撤销与根因修复（2026-12-22）

拖尾排除环（§9.3）与 `reason=4` 豁免落地后，仍留有一条待裁决的描述：建筑内悬停右侧面板数字，"高清数字一直都在，鼠标位置又叠加了数字原图"。最大嫌疑是框画层把数字像素误登记进指针表——`draw_frame_picture` 内 `pointer_over_picture && pointer.inside_draw && !map_belongs` 命中即 `note_pointer_pixel`，随后最高层 `draw_pointer_overlay` 把登记像素按 4×4 块贴回，盖在高清数字上就是"原图叠加"。

**首轮取证（`ASCIIPTR`）裁决后被撤销**。探针对"被指针压住且本帧仍绘制"的数字格逐像素按颜色分类（strict/close/hard、fg/fp、fin/fout、clean、ponly），采集 26414 行 trace、1460 条覆盖格事件（F375-F934，scene=3 building=1，11 个数字格），裁决"框内异色像素全部是箭头本体（`ponly=1`）、无数字原图被登记贴回的实证"，用户复验"通过"后部署正式构建。**该裁决被撤销：用户复验症状仍在。** 错在探针只按颜色给源像素分类，没有度量登记/贴回管线本身：被误登记的恰是数字自身的墨/纸色像素（strict 类，探针把它们当"干净"放行），而叠加发生在合成末尾的 `draw_pointer_overlay`，不在探针视野内。

**第二轮取证（`OVLP`/`OVLPK`，临时，定稿即删）**。`OVLP` 按数字格记录 reg=格内被登记像素数（满格 128）、keep=格内异色像素数，另带 cov/ovl/spr/hot/xr/vis；`OVLPK` 逐像素记录 fx/fy（屏幕坐标）、dx/dy（相对指针偏移）、c（颜色）、reg（是否被登记）。取证会话 trace 38222 行、`OVLP` 669 条：

- reg>0 的 300 条**全部 cov=1**（指针框压着格），reg 2..96；cov=0 的 175 条全部 reg=0——登记只在指针框压住数字格时发生；
- 触发格全部落在右侧面板数字上（x=568..592、y=96..224，数字 '0'-'8'），最频 584,160 / 576,224 / 576,160 / 584,224 / 592,160；
- `OVLPK` 被登记（reg=1）的 1980 个像素只有两种颜色：f3e3d2（纸）×1384、000000（墨）×596——**登记进去的是数字自身的墨/纸色**，不是箭头形状的异色；
- F833 格（584,224）'0'、ptr=(583,266)：reg=96/128，其中 keep=46 才是真箭头像素，其余约 50 个是普通数字像素，被 4× 贴回盖在 HD 数字上；邻格（576,224）reg=10、keep=0，10 个全是误登记；
- 669 条全部 spr==ptr、hot=0,0、xr=1、vis=0（DOS 驱动光标本帧不可见、箭头由游戏自绘），排除驱动矩形恢复为直接来源。

**根因**。`sea2_hd.cpp:11362-11364` 的登记判据是"指针方框内、颜色已不是该位置参考颜色类的本色"——注释假设"只留下箭头本体"，但这不成立：底图参考图是静态面板美术，数字是游戏叠画在面板上的动态文字，其墨/纸色像素同样过不了 `map_belongs` 归属判定，一并被登记。数字循环本已把格内该显示的内容全部贴回（keep 异色像素经 `restore_ascii_covered_pixels`、箭头本体异色像素经 `restore_ascii_pointer_pixels` anywhere=true），合成末尾 `draw_pointer_overlay` 再把全部登记像素按 4× 盖到 HD 瓦片上——数字自身的原像素压在 HD 笔画上，就是光标旁那圈原图碎片。跳过绘制的格（reason 1/3/4/5/8）没有 HD 瓦片，登记像素贴回到同一片源像素上，肉眼不可见——症状只在画定的 HD 格上出现。

**修复**（`sea2_hd.cpp:18337-18347`）。整格画定后撤掉该格矩形内的登记：`clear_pointer_notes(cell.x, cell.y + ContentYOffset, AsciiGlyphWidth, AsciiGlyphHeight)`——与整块美术落地时 `clear_pointer_notes` 的同一套做法（GRAPH 层 `12647`、是/否框 `13135`）。此时格内该显示的内容已全部落进合成缓冲：HD 笔画、keep 异色像素（箭头）按 4× 原样贴回、指针还原，格内登记只剩"把源像素再盖一遍 HD"这一个作用，冗余且有害。箭头不会丢：格内异色像素已由数字循环贴回，格外的箭头登记不受影响、仍由指针层贴回最上层。坐标空间与掩码一致：`cell.y + ContentYOffset` 正是 `note_pointer_pixel`/`draw_pointer_overlay` 索引的屏幕空间（640×480）。次序也安全：建筑内 `frame_used_direct_paste` 为假、驱动精灵路径在 `visible=false` 时不运行，面板路径是唯一到达数字格的登记来源；驱动掩码路径（`18369-18382`）与直贴整框路径（`update_game_pointer`，`18368`）都在数字循环之后运行，且登记的是箭头本体。用户实机复验：原图碎片消失，HD 数字清晰，悬停数字时箭头仍可见。`OVLP`/`OVLPK` 探针随即移除。

### 6.4 简繁转换

`sea2_glyph_map.h`（701 行）是**繁体 → 简体**的映射表：

- `FirstRecord = 0x0840`
- `RecordCount = 5401`
- 表项 `Entry { traditional, simplified }`

查询接口 `SEA2_HD_GlyphTraditional`（`sea2_hd.cpp:6811`）、`SEA2_HD_GlyphSimplified`（`6823`）。

**启动自检**：`SEA2_HD_VerifyGlyphMap`（`sea2_hd.cpp:6835`）在程序启动时被调用一次（调用点 `12402`），校验映射表的完整性与一致性。表坏了会立刻报出来，而不是等到画面上出现错字。

映射数据的源头是 `sea2hd/tools/sea2_font2_map.csv`（273 KB）。

### 6.5 绘制次序上的一个硬约束

**简化字形必须在立绘之后绘制**（注释在 `sea2_hd.cpp:13865`）。原因是对话框立绘覆盖区域大，文字若先画会被立绘盖掉；而立绘的遮挡判定依赖"这一格有没有文字"，次序反了会互相干扰。

---

## 7. 立绘层（KAO64）

### 7.1 识别与登记

立绘由游戏的 blitter 画出，本 mod 在 CPU 侧截获调用：

- 入口签名：`Kao64Entry = 0x7cdd`、`Kao48Entry = 0x7d4c`（`sea2_hd.cpp:42-43`），32 字节签名 `SignatureSize = 32`（`44`），两套签名数组在文件头部。
- 签名匹配 `signature_matches`（`1615`）、入口点匹配 `main_entrypoints_match`（`1630-1635`）。
- 追踪 `SEA2_HD_TraceKaoEntry`（`12418`，打印 `12424-12429`），调用点 `core_normal.cpp:142`。
- 登记 `record_kao64_command`（`sea2_hd.cpp:1787`）。

`record_kao64_command` 的坐标换算（`1789-1800`）：

- **`AX` 是 VGA 的字节 x 坐标**，所以像素 x = `AX * 8`；
- y 直接取 `DX`；
- 拒绝条件：原始 blitter 要求整张 64×80 图能放进 640×400 内容区，即 `AX > VgaWidth/8 - Kao64Width/8` 或 `DX > VgaHeight - ContentYOffset - Kao64Height`（`1791-1795`）。

命令表 `draw_commands` 上限 `MaxDrawCommands = 32`（`sea2_hd.cpp:54`）。同位置同 entry 重复 blit 只置脏不重建（`1811-1814`）——重建会让"擦除窗口的那一帧"有机会成为参考图。同位置不同 entry 则替换（`SWAP`，`1815-1817`）。

### 7.2 锁存：用"相邻相等模式"当指纹

立绘框什么时候算"里面是一幅完整立绘"？答案不是比颜色，而是比**结构**（`sea2_hd.cpp:60-76` 的注释）：

> 一个框被当作"这像素等于它右边/下边的邻居"来比较。同样的画面永远产生同样的模式，而不同的图、被清空的框、被重画的背景会立刻打破它。这让逐帧校验变得安全。

- `KaoRelationBits = KaoRightPairs + KaoDownPairs`，即 `(64-1)×80 + 64×(80-1)`（`sea2_hd.cpp:62-64`）
- `compare_relation_bits`（`1869`）、`build_relation_bits`（`2213`）、`count_relation_differences`（`2200`）、`count_relation_structure`（`2237`）
- `KaoMinRelationStructure = 1%`（`67`）——纯背景框结构太少，绝不能当参考
- `KaoRelationTolerance = 10%`（`71`）——眨眼或小幅肖像动画只动几十个像素；新图、清空、换场景会远超这个数
- `KaoLockStableFrames = 3`（`76`）——必须连续 3 帧画面重复才取参考，半画的肖像、指针、正在弹出的对话框都不会被冻结

### 7.3 淡入淡出：只允许"更密"的模式替换参考

游戏自己会渐亮渐暗地画屏幕，所以框可能在淡入中途被锁存。变暗会把相邻颜色压成相等，**完成的画面总是最"密"的模式**：淡入只会增加细节，而清空的框、被覆盖的框、菜单重画都会更稀疏或无关（注释 `sea2_hd.cpp:88-95`）。

- `accumulate_fit`（`1920`）、`solve_fit`（`1940`）——逐通道（B/G/R）拟合 `current = gain * stored + offset`
- `KaoFitInlierTolerance = KaoForeignPixelTolerance * 3 = 108`、`KaoMinFitInlierRatio = 20`（`sea2_hd.cpp:110-111`）——亮度只在"已经与拟合一致"的像素上拟合。框里的窗口或对话框不属于这次拟合，否则会把它拖偏，让一大片完好的脸变成假的"外来像素"
- `KaoMaxReferenceUpdates = 250`（`86`）——参考图最多被刷新这么多次
- `KaoStaleReferenceTolerance = 2%`、`KaoMaxRelocks = 8`（`155-156`）——只有模式仍几乎等于已存参考的框才允许取新参考

另有**即时预览**通道（`sea2_hd.cpp:80-83`）：游戏画进窗口的肖像是在创建框的那一次 blit 里就画完的，所以等模式重复只会让低清脸多显示一会儿。 plainly 装着成品肖像的框会被立刻画出，参考图仍由锁存规则从真正重复的画面里取。阈值 `KaoDialogPreviewMinStructure = 10%`（`83`）。

### 7.4 外来像素：窗口、标签、指针

- `pixel_deviation`（`1968`）、`mark_foreign_pixels`（`1989`）
- `KaoForeignPixelTolerance = 36`（`100`）——亮度归一化后逐像素比较的容差
- `KaoPointerStoredTolerance = 24`（`104`）——指针盖在立绘上时，与锁存像素差这么多就是箭头本体。立绘是逐帧不变的静态画面，只有指针会改写它，所以门槛接近"只要有差别"
- `KaoMaxForeignPixels = 40`（`114`）——只有"除了这张图什么都没有"的框才允许刷新已存像素

### 7.5 覆盖形态：块状 vs 散乱

对话框、标签、窗口是**成块**画的，所以不属于自己的像素会在行内形成长连续段；而不同的画面会把失配**散遍**整个框（注释 `sea2_hd.cpp:118-121`）。

- `KaoOverlayRunRatio = 70`（`122`）、`overlay_like` 标志
- `KaoMinOverlayMatchingPixels = 25%`、`KaoMinCleanMatchingPixels = 90%`、`KaoMinFittedMatchingPixels = 70%`（`124-128`）
- `mark_panel_pixels`（`2259`）、`mark_flat_panel_pixels`（`2321`）、`mark_changed_pixels`（`2385`）

**平面面板探测**（`sea2_hd.cpp:130-149`）：窗口、对话框和它的"是/否"按钮都是比立绘框宽得多的平板，纸面会**越过框的左右边缘**延续出去，而肖像自身的颜色绝不会。纸面有时与底下画面颜色几乎相同，此时像素检验分辨不出，画面恰好会在这些地方被画到面板上。所以凡是这样越界的同色连续段，整段交还给游戏。

- `KaoPanelProbe = 32`、`KaoPanelReach = 16`（`147-148`）

"是/否"确认框小得多，装得进立绘框内，上面的检验看不到它。它同样是平板：长长一段单一颜色，画在有纹理的图上面。肖像自身的平坦区域在已存像素里总是同色，所以**不需要知道游戏把框放在哪**就能区分——框跟随指针移动，但移动距离事先未知（注释 `sea2_hd.cpp:137-144`）。

- `KaoFlatPanelRun = 8`（`149`）、`KaoFlatPanelMinArea = 64`（`150`）

### 7.6 通用判定 vs 选人画面专用判定

- `dialog_box_shows_portrait`（`sea2_hd.cpp:2538`）——通用规则，用于对话框
- `scene_box_shows_portrait`（`2836`）——选人画面专用：六个固定框
- `is_scene_portrait_box`（`273`）、`rect_is_portrait_frame`（`289`）
- `ScenePortraitBoxes` 六框表（`sea2_hd.cpp:256-265`）
- `KaoSceneIntactTolerance = 50%`（`242`）、`KaoSceneMinIntactBoxes = 4`（`243`）、`KaoSceneRetireFrames = 90`（`254`）

合成时的分派在 `sea2_hd.cpp:13741-13746`：`is_scene_portrait_box ? scene_box_shows_portrait : dialog_box_shows_portrait`。

### 7.7 选人画面的指针抑制

`record_kao64_command`（`sea2_hd.cpp:1824-1842`）：选人画面是唯一一个把肖像逐张画进六个固定框的画面。指针会在那一刻被从游戏自己的帧缓冲里取走——**在任何框被比较之前**——这正是用键盘进入该画面时看到的样子。驱动在鼠标移动后立刻把指针还回来。

实现：当 `!scene_cursor_suppressed` 且最新命令是立绘框，且框数 ≥ `KaoSceneMinIntactBoxes`（4）时，置 `scene_cursor_suppressed = true` 并调用 `MOUSEDOS_SuppressCursorUntilMove()`，打印 `HIDE pointerscene boxes=%d frame=%u`。

### 7.8 混合写入

`blend_channel`（`sea2_hd.cpp:2974`）做逐像素 alpha 混合；写入时**跳过被窗口覆盖的格**（`13793-13843`），完成后 `mark_hd_art` 登记（`13844-13846`）。淡入淡出期间对素材做亮度调制（`13757-13770`），指针像素由 `PointerGuard` 保护（`13777-13791`）。

---

## 8. 场景识别与场景底图

### 8.1 场景枚举

`Sea2Scene`（`sea2_hd.cpp:1030-1039`）：`None` / `Main` / `Sea` / `Port` / `Town` / `Battle` / `Unknown`。名字字符串由 `scene_name`（`1064`）给出。

### 8.2 识别方式：纯文字驱动

`classify_scene`（`sea2_hd.cpp:12273`）**只看屏幕上有没有特定文字**，不做像素匹配。注释明确："Main 完全由文字识别驱动"（`12288`）。

- `screen_text_contains`（`11200`）——在已识别的文字格里找词
- `main_menu_text_matches`（`11239`）——主菜单判定
- `date_year_visible`（`12237`）——年份可见性，区域限制 `DateTopMaxY = 40`、`DateLeftMaxX = 200`、`DateRightMinX = 440`（`sea2_hd.cpp:12233-12235`）

这条设计有个直接后果：**主菜单没有整屏高清参考图**，所以主菜单的 HD 只有文字层，没有底图（`draw_scene_pictures` 注释 `12175-12179`、`12210`）。见 §11.4。

### 8.3 探测状态机与门控

| 常量 | 值 | 位置 |
| --- | --- | --- |
| `SceneProbeConfirmFrames` | 2 | `sea2_hd.cpp:1057` |
| `SceneProbeTimeoutFrames` | 240 | `1058` |
| `SceneSwitchCooldown` | 30 | `1062` |
| `SceneProbeX/Y/W/H` | 104, 56, 136, 112 | `5410-5413`（与 `SCENES` 目录表的贴图位置一致） |

探测阶段常量群在 `sea2_hd.cpp:1042-1062`。三个闸门：

- `scene_gate_detect_phase`（`1084`）——识别期只做匹配、不绘制
- `scene_gate_allows_ship_pictures`（`1090`）
- `scene_gate_allows_panel_scan`（`1100`）

`sea2_hd_scene_gate = on` 时生效（默认 `off`，见 §3.2）。

辅助状态：`drop_scene_commands`（`1364`）、`drop_scene_text_state`（`12461`）、`screen_is_fully_black`（`12489`）、`window_covers_scene_probe`（`11289`）、`scene_cursor_suppressed`（`1115`，探测阶段抑制指针）。

### 8.4 底图绘制分派

`draw_scene_pictures`（`sea2_hd.cpp:12163`）内部按场景分派：

| 函数 | 行号 | 适用 |
| --- | --- | --- |
| `draw_frame_picture` | `9774` | 非 Port 场景且无菜单文字 |
| `draw_newgame_picture` | `11254` | Main 场景 |
| `draw_port_picture` | `11265` | Sea 场景 |
| `draw_sea_picture` | `11276` | Sea 场景 |
| `draw_scene_interior_pictures` | `11303` | 建筑内 |
| `draw_ship_pictures` | `11180` | 仅 Sea |

单张图的匹配由 `draw_scene_picture`（`9287`）完成，它**按颜色类别做淡入匹配**；调色板由 `build_scene_palette`（`9037`）构建，PNG 解码走 `load_picture_png_rgba`（`9002`）/ SDL_image。

商店类图片匹配阈值：`ShopPictureTolerance = 12`、`MinExplainedPercent = 70`、`MinClassAgreePercent = 75`（`sea2_hd.cpp:8754`、`8763`、`8764`）。

---

## 9. 对话框遮挡模型（窗口、覆盖矩形、层级、指针）

这是整个 mod 里最容易出错的部分，因为它必须同时满足：**HD 图要盖住低清画面**，但**游戏后画的窗口/对话框/指针不能被盖住**。

### 9.1 三套互相独立的机制

| 机制 | 目的 | 主要常量 |
| --- | --- | --- |
| **覆盖矩形**（cover rects） | 记录"游戏在哪些矩形上画了东西"，HD 图层在这些地方让位 | `MaxCoverRects = 24`、`CoverMinPixels = 512` |
| **窗口注册表**（windows） | 识别成块的面板，做像素级还原 | `MaxWindows = 16`、`WindowProfile.lost_frames`（默认 3）、`WindowMaxScreenPercent = 60` |
| **层级占位**（layer claims） | 给同帧内的多层 HD 素材排先后 | `MaxLayerClaims = 8` |

### 9.2 覆盖矩形

- `cover_rect_sample_point`（`sea2_hd.cpp:748`）、`record_cover_rect`（`757`）、`verify_cover_rects`（`806`）
- `MaxCoverRects = 24`（`730`）、`CoverMinPixels = 512`（`733`）
- `MaxCoverRects` 相关的环形缓冲 `cover_ring_size = 256`、`cover_rect_min_area = 512`
- `ascii_cell_cover_mask`（`869`）——ASCII 格用覆盖矩形做遮罩

### 9.3 窗口注册表

窗口阈值**按场景分档**集中放在 `WindowProfile`（`sea2_hd.cpp:5550-5694`，2026-12-16 重构）：

- `window_profile_default()`：港口普通画面、航海、新游戏、赌博等通用场景，沿用原有严格门槛。
- `window_profile_building()`：建筑内场景，针对小菜单放宽尺寸/样式扫描门槛，同时用更硬的纸色+边框证据防误登记。
- `window_profile_active()`：按 `scene_in_building` 返回当前 profile。**识别函数里不得再散落 `scene_in_building` 阈值分支**；新增场景阈值请在此函数按 `sea2_scene` 分流并新增一套 profile。

| 常量 / 字段 | 值 / 位置 | 说明 |
| --- | --- | --- |
| `WindowFillRunBytes` | 6 | 横边连续写入字节门槛（跨场景共用） |
| `WindowMaxScreenPercent` | 60 | 单窗口最大屏幕面积占比（跨场景共用） |
| `WindowMaxAspectRatio` | 5 | 窗口双向宽高比上限（跨场景共用） |
| `MaxWindows` | 16 | 窗口注册表容量 |
| `WindowProfile.min_width / min_height` | 64 / 48 | 窗口最小宽高 |
| `WindowProfile.min_area` | 默认 160×80；建筑 64×48 | 通用面积门；建筑内另由 `allow_small_area` 与小面板强化证据共同把关 |
| `WindowProfile.lost_frames` | 3 | 连续核验失败多少帧后删除窗口 |
| `WindowProfile.paper_min_percent / ring_min_percent / ring_strong_percent / ring_side_min_percent` | 默认与建筑均 45 / 50 / 50 / 25 | 纸色与被遮挡边框证据门槛 |
| `WindowProfile.candidate_age / candidate_stable_frames / accum_still_batches` | 默认 4 / 2 / 4；建筑 1 / 1 / 1 | 候选确认时序 |
| `WindowProfile.style_min_span / style_min_paper_percent / style_ink_gap / style_max_ink_gap` | 默认 96 / 45 / 28 / 28；建筑 48 / 30 / 28 / 44 | 样式扫描纸面分段参数；建筑内允许跨更长文字间隙，但 `style_break_on_frame_gap=true` 禁止跨棕色边框拼接 |
| `WindowProfile.style_min_block_width / style_narrow_block_border_margin` | 默认 96 / 0；建筑 48 / 9 | 建筑内窄纸面块识别后向四周扩 9px 包住多色雕刻外框（实测边框厚 6–10px） |
| `WindowProfile.small_area_paper_min_percent / small_area_ring_min_percent / small_area_side_min_percent` | 默认启用时 50 / 50 / 25 | 建筑内放宽面积门后对小矩形的额外硬证据 |
| `WindowProfile.reject_left_wide_x_max / reject_left_wide_min_width` | 建筑 96 / 384；默认关闭 | 建筑内拒绝从主画面左缘开始的大片横向重绘 |
| `WindowProfile.shape_iou_min_percent / shape_iou_wide_extra` | 85 / +7 | 形状核验阈值（宽 >260 时加严） |

`WindowRingStrongPercent = 50` 与 `WindowMaxScreenPercent = 60` 的取舍核心是（原注释已并入 profile 定义）：

> 屏幕环只统计**强变化**。阈值 70 太低，海上白天画面本身就在动，整片海面会被登记成窗口；但也不能提到 85 —— 一次真正的窗口重画大约只改动环的一半像素，提太高窗口就再也建不起来。50 是"海面永远到不了、真窗口稳稳超过"的位置。

> `WindowMaxScreenPercent = 60` 的原因：海上场景的屏幕环几乎全在动，一个真窗口只占环的一小半，所以窗口能正常注册；但"整片海"也满足"超过一半像素在变"，于是被当成一个巨窗口登记，把 HD 底图整片盖掉。上限按面积卡住这种退化。

#### 建筑内小菜单识别与分场景 Profile（2026-12-16）

**问题**：码头内景是 `SCENES/graph-009`，其主菜单框实测约 `(487,144)-(561,240)`、尺寸约 **75×97**，位于右侧面板上但离屏幕边缘很远。它长期没登记成窗口：

- `WindowMinAreaPx = 160×80 = 12800` 的面积门把 75×97 挡住；
- 样式扫描要求纸面段跨度 ≥96px，菜单内侧纸面只有约 57px，无法成块；
- 刚进码头时能正常显示，是因为 `FRAMEDIFF` 用 8px 格子凑出临时膨胀候选 `480,144 104x128` 刚好过面积门；该临时窗口丢失后静态画面无法重新生成合格候选，港口框体 HD 层（`FRAMES/port.png` 右侧信息面板烘焙标签）就透进菜单；
- 日志里的 `487,176 152x57`、`484,240 155x94`、`478,144 161x190` 等大候选实际是右侧港口信息面板，不是菜单本身；贴屏幕右缘规则与此问题无关，**不要**为此放宽 `x + width >= source_width - 2`。

**修复**：
- 引入 `WindowProfile` 后，建筑内启用 `window_profile_building()`：面积门降到 64×48 并由 `allow_small_area` 放行，但小矩形必须同时满足纸色 ≥50%、边框 ≥50%、最弱边 ≥25%；
- 样式扫描建筑内允许窄纸面（最小段长 48、纸色占比 30%）、文字间隙放宽到 44px 且禁止跨 `style_frame_like` 棕色边框拼接；识别出的窄块（宽 <96）向四周扩 8px 恢复外圈粗框；
- 写追踪、样式扫描、帧差、形状核验、存活核验、候选时序全部只读当前 profile，不再各自写 `scene_in_building ? ...`；
- **撤掉 `graph-012` 特例**：此前 `draw_scene_pictures()` 在 `scene_picture_art->name == "graph-012"` 时整体跳过 `draw_port_picture()`，那是对事务所内景（不是码头；旧注释写错成"码头/港务人员"）延迟穿透的历史绕行，会连带丢掉整个框体高清层。现在恢复无条件绘制，事务所与码头都靠窗口登记回盖菜单区域。

**留档提醒**：若后续场景（航海、新游戏、赌博、事务所特殊菜单等）需要独立阈值，在 `window_profile_active()` 增加新 profile 并在文档此表登记默认值/覆盖值，不要直接修改 `window_profile_default()` 后放任其他场景共用新值。

#### 码头菜单形状识别收敛与二层误识别修复（2026-12-17）

2026-12-16 放开门槛后，码头主菜单仍间歇性穿透/误识别，逐轮日志（`sea2_window_events.txt` 的 `STYLEBLK / FLATBLK / EXPAND / WINPASS / WINRETRY / REGISTER / VERIFY`）与截图逐像素实测把问题收敛到四点，最终方案完全基于**形状**、不依赖绝对颜色：

1. **外框定位改为“边框带”直接搜索**（`expand_candidate_along_border_sides()`）
   - 早期靠左右竖边逐行扩展再吸附行/列：边框外是港口面板纹理时竖边判据一路越界（实测扩到 `141..245`，真框 `144..241`）；选中高亮条或光标重绘又会提前打断扩展，把窗口缩成半块（`480,168 80x72`、`480,147 80x93`），顶部黑底行失去覆盖。
   - 现直接在候选上下/左右一定范围内搜索“实心条纹带”：连续 2–14 行（列），每条线满足主色占整条 ≥65%、相邻同色 ≥50%、主色非纸色，且带内至少出现 2 种不同主色。真雕刻边框是黑/橙/青等多色实心条纹；选中高亮条是 16 行以上同色黑底（长度和颜色数都不满足），面板底纹、正文、抖动行也达不到主色/同色比例。最上/最下、最左/最右满足条件的带即窗口外缘；输入宽度放宽到 108 以兼容偏宽样式块（如 `475,176 78x57`）。实测码头主菜单从各式 `in` 稳定收敛为 `480,144 80x96`。
   - 样式扫描的横向拼接与纵向接续统一按“边框断开 + 双向宽度重叠 ≥70%”规则，窄菜单不再被右侧整屏假纸面块吞并。

2. **边框闭合校验增加“多色实心条纹带”要求**（`window_border_shape_ok()`）
   - 只看结构化像素占比时，进入二层界面后游戏频繁重画右侧面板，`FRAMEDIFF 480,200 152x144`、两个 `FLATBLK` 合并出的 `477,101 157x237`（整块右侧面板）等假候选都因面板内容“很花”而通过结构密度 ≥75% 被登记，叠加在真菜单上造成穿透/闪烁。
   - 现在四条边除结构密度外，每条边带内必须至少有 2 条线满足上述实心条纹特征，且这些线的主色至少 2 种不同颜色；面板碎片、文字围出的空白块、面板重绘矩形凑不出四边多色实心条纹带，统一 `REJECT border`。该检查同时覆盖写追踪、帧差、扁平纸面与样式扫描入口。

3. **选中反色高亮条与纸面抖动空洞区分**（`window_restore_pixels()`）
   - 菜单纸面为抖动填充，游戏没重写的纸面像素与参考旧底图相同，原逻辑把 `dialog_pixel && same_reference` 像素统一补成窗口纸色，以免旧繁体字被抄回。选中项是黑底反色条，其黑底像素若恰好与参考旧标签的黑色笔画相同也会命中该分支，被替换成纸色，在“出航”黑底上挖出旧标签形状的浅色残影。
   - 现按当前行、当前窗口实测区的主色判断：只有**行主色是纸色**（占比 ≥40% 且 `style_paper_like`）才执行纸面补色；高亮条行主色为黑色，保留 source 原色。统计按 `(y, x 范围)` 缓存，每行只算一次。
   - 存活核验对建筑内带雕刻边框的窗口按形状检查（`VERIFY keep-shape`），不比对边框颜色，避免调色板/动画变化导致几秒后误删。

4. **插桩开销**
   - `sea2_trace_event()` 由逐行 `fflush` 改为每 64 行批量刷盘；`EXPAND`、`REJECT border by=style/flat` 只在几何变化时记录，避免建筑内每帧几十条日志拖慢帧率。仍需完整日志时保留 exe 同目录 `sea2_trace_on` 文件，不需要时删除即可关闭插桩。

`rect_is_overlay` / `RECTKEEP` 那一步**被撤回了**（`5251`）：它曾经用 50 像素的位移阈值把小矩形当"浮在窗口上的东西"保留，但海上场景每帧有大量像素在动，几十个位移就能造出一个矩形，于是它把海面判成浮层、把 HD 海面压回低清像素。撤回后改用"位移超过 64 像素才算窗口边缘"（`WindowBorderShift`）来区分。

#### 指针拖尾把右侧高清面板拖回低清（2026-12-21）

**问题**：港口建筑内（码头内景 `SCENES/graph-009`），鼠标悬停右侧高清面板时，面板沿指针扫过的路径回退 4 倍原像素；码头上不进入建筑时不发生。且回退会持续：鼠标停下后，回退块直到下一次画面写入才消失。

**机制链**（静态坐实）：

1. 建筑内的指针不是游戏画的，是 DOS 鼠标驱动模拟画的：鼠标每移动一次，`draw_cursor()`（`mouseif_dos_driver.cpp:759`）先在旧 16×16 位置逐像素 `restore_cursor_background_gfx()` 恢复背景（624 行），再 `INT10_PutPixel` 在新位置画箭头（877 行）。
2. `INT10_PutPixel` 的 M_EGA / M_VGA 分支（`int10_put_pixel.cpp:163` / `178`）走 `mem_writeb(0xa0000+off)` → `VGA_UnchainedEGA_Handler::writeHandler` → `SEA2_HD_NoteVgaWrite` 钩子（`vga_memory.cpp:291`，HD 启用即常开），这些指针写入和窗口写入一样落进 `vga_write_accum`。
3. 鼠标持续移动时每批都有新字节，`grew` 恒真、`still` 恒 0，accum 滞留至 `WindowAccumMaxBatches = 16` 批；鼠标停下后 `vga_write_dirty = false`，accum **冻结在拖尾上**（`still` 只在 dirty 块内递增），直到下一次写入才 flush——这就是"回退持续存在"的来历。
4. 建筑内的 force_low 写入扫描（`window_restore_pixels`，`sea2_hd.cpp:16911-16956`）把 x≥440 的写入格全部标记低清回退 → 扫过的路径成片掉回 4 倍原图。码头场景走 `restore_whole_frame` 分支，不发生此问题。

**修复**：指针排除升级为与 accum 生命周期对齐的**指针拖尾排除环**（`sea2_hd.cpp:5809-5819`）：

- 每次把写入批并进累积图（`window_update`，`16405-16417`）时，记下当刻指针位置（`MOUSEDOS_GetCursorPosition`）进 `pointer_trail_ring`（容量 = `WindowAccumMaxBatches`，循环覆盖）；
- 环与 accum 同生命周期：flush（`16430-16431`）、换场景（`13586-13587`）、模式重置（`7506-7507`）时同清；
- force_low 扫描排除环内所有位置的指针框（36×40，`PointerBoxSlack` / `PointerBoxWidth` / `PointerBoxHeight`）并集，另核对一次当前驱动位置，覆盖上次合并之后鼠标又移动过的情况（`16926-16950`）。

首版"当前帧 ∪ 上一帧"排除只覆盖 2 帧位置，拖尾可积 16 批，覆盖不足，被环取代。指针本体不受影响：最终显示由 `draw_pointer_overlay` 统一贴回（§9.4）。

#### 候选接受的三条形状约束（2026-12-16）

背景：选人画面左下角的地图装饰边框被误登记成窗口 `48,218 280x50`（`WINPASS … paper=21 ring=70 weak=37 by=+ring`）。地图边框纹理自带一圈"像边框"的环，纸色却很低，于是靠环证据混过了接受条件；`280x50` 这个宽高比 5.6 的宽扁形状也通过了形状核验。它一直 `VERIFY keep`（矩形内有真实的地图纸色），要点几次头像才失配消失。

| 约束 | 常量 | 作用 |
| --- | --- | --- |
| 双向宽高比 ≤ 5 | `WindowMaxAspectRatio = 5` | 宽扁长条（地平线、装饰边框）与窄高竖条（卷轴纹、分隔线）一律 `REJECT aspect`。现有窗口最极端的形状是 192x48（4.0）与 104x128（1.23） |
| 只靠环证据时纸色 ≥ 30% | `WindowRingOnlyPaperMinPercent = 30` | `strong_ring` 放行必须同时满足纸色门槛；`paper=21` 这类候选不再够格。同样的约束施加到 `FRAMEDIFF` 候选合并处 |
| 宽扁矩形形状门槛 85% | `WindowProfile.shape_iou_min_percent + shape_iou_wide_extra`（85 + 7） | `width > 260` 时 `iou` 门槛从 78 提到 85，避免装饰纹理凑出形状分 |


窗口管线函数：

- `window_color_at`（`12511`）、`window_border_point`（`12521` / `12553`）、`window_paper_color`（`12562`）、`window_ring_stats`（`12628`）
- `window_merge_candidate`（`12689`）、`window_extract_write_rects`（`12753`）
- `window_register`（`12950`）、`window_finalize_candidate`（`13023`）
- `window_covered_by_newer`（`13098`）、`sea2_hd_window_covers`（`13120`）
- `window_verify`（`13128`）、`window_update`（`13239`）、`window_restore_pixels`（`13350`）
- `window_set_hash`（`8925`）

`sea2_hd_window_covers` 在文件前半段被声明为前向声明（`sea2_hd.cpp:33-34`），因为数字识别部分要先问"这个像素是不是被更晚画出来的有效窗口盖住了"。

**还原语义**：`window_restore_pixels` 把窗口真正重画过的格子退回游戏原像素（`13851-13854` 调用），保证窗口压住低层 HD。这是"HD 让位"的执行点。

### 9.3.1 窗口存活核验：三条防"永生"规则（2026-12-14）

`window_verify` 每帧用登记时存下的 32 个边框采样点核对，连续 `WindowLostFrames = 3` 帧失败才删除。这个"3 帧容忍"给了动画和指针余地，但一旦某条记录永远凑不满 3 帧，它就会永生：`window_mask` 一直否决该区域的 `frame_map_keep`，`window_restore_pixels` 又每帧把"与参考不同"的像素写回 4 倍原像素（本场景屏幕是参考图的调色板置换，几乎全不相等），于是底图上出现**偶发、且一旦出现就不消失的低清矩形**。

修复前有两条永生路径：

- **纸色还在就跳过边框核验**：矩形内只要有 ≥20% 像素落在纸色容差内（`paper_like`，每通道差之和 ≤12），就直接清零 `lost_frames`。关框后露出的地图大片米黄与纸色相近，这条会被底图触发。
- **keep-hidden 无上限**：能核对的边框采样点少于 `WindowProfile.min_exposed_samples`（默认 8）时无条件保留，`hidden_frames` 一直累加。

现在：

- **纸色不再单独续命**：`paper_lost` 只置标志（纸色 <1%），丢失计数统一累加一次；边框核验始终执行，`mismatched * 100 > exposed * 门槛` 即累计丢失帧，纸色再多也不豁免。
- **小面板（192×48 事件提问框、144×56 是/否框）门槛收紧**：内容静态、开着时边框签名恒等于登记值（实测失配 0），存活条件改为"边框不符 ≤ `WindowProfile.small_panel_border_mismatch_percent`（40%）**且** 纸面仍 ≥20%"，否则 3 帧内删除（日志 `VERIFY drop border … limit=40`）。
- **keep-hidden 加上限**：小面板连续被压住超过 `WindowSmallPanelHiddenFrames = 180` 帧即删除（日志 `VERIFY drop hidden`）。

相关阈值与函数：`WindowProfile.small_panel_paper_min_percent = 55`、`WindowProfile.small_panel_border_mismatch_percent = 40`、`WindowSmallPanelHiddenFrames = 180`、`window_small_panel_size()`（与 `WindowSmallPanelSizes` 共用同一张白名单）。

### 9.3.2 建筑内菜单收起残影与退出建筑转场低清闪烁（2026-12-27）

现象与根因：建筑内菜单（码头菜单）收起后，游戏在原矩形留下暗色残像素、脏矩形优化不再重画亮底图；第 2 层 `window_restore_pixels` 按"src≠参考→写回"忠实复刻残影，露出区就是暗的低清残像。另有两个叠加情形：

- **退出建筑转场期**：内景 miss 计数期间游戏正整屏重画菜单露出的底图，这批像素与自举参考短暂失配，第 1 层 `draw_frame_picture` 会把这一格当覆盖物保持低清。保高清掩码只拦第 2 层写回、拦不住第 1 层不画。
- **会话框收起**：游戏把港口整屏批量写回，旧窗口尚在、`vga_write_accum` 覆盖右面板，force_low 的 marker 1 让 `forced` 跳过 `same_reference` / `map_keep`；只有 `frame_hd_art` 能在强制写回之后保住第 1 层画好的高清面板标签（数值格 belongs 不成立，仍按原流程走数字管线）。

对策（全部限定在窗口管线内）：

| 机制 | 常量 / 字段 | 行为 |
| --- | --- | --- |
| 保高清掩码 | `Sea2MenuKeepMaskFrames = 30`、`MaxKeepMasks = 32`、`KeepMaskRect` | 建筑内菜单 drop（或形状核验首个失败帧）后把原矩形外扩 `WindowOcclusionMargin` 登记；生效期间第 2 层对掩码内非 forced 像素跳过写回，保留第 1 层高清。只在 `scene_in_building` 登记；黑屏换场景（`drop_scene_text_state` / `SEA2_HD_ClearProgram` / `SEA2_HD_SetMode`）整体丢弃。已有未到期掩码完整覆盖本矩形时只刷新到期时间，列表满先回收已到期项 |
| 形状失败排除 | `WindowRect::shape_failed` | 四边雕刻纹形状核验首个失败帧即置位，窗口被排除出 force_low：颜色核验还在"救回"的宽限帧里不再无条件写回低清像素。形状核验通过即清除（误报时下一帧自愈）；drop 时登记掩码兜底并刷新到期 |
| 转场盖章 | `scene_exit_hd_force_frame` | 内景 miss 计数期间（含触发翻转的那一帧）盖为当前帧号；第 1 层在掩码矩形内无条件视同窗口直接画高清，盖过失配窗口。透明格仍先行跳过，指针登记与底图记账不受影响 |
| 框体 hd_art 登记 | `frame_hd_art` | 港口整屏框体（`sea2_scene == Port`）登记 `frame_map_keep` 时并行登记 `frame_hd_art`：整屏恢复模式下第 2 层忽略 `frame_map_keep`，面板重绘像素会被写回低清盖掉第 1 层高清。hd_art 判定线对强制区像素同样生效（条件已排除注册窗口与对话框纸面，菜单不受影响） |

诊断（临时取证，定案后回收，见 §15.2）：第 1 层把"跳过、保持游戏低清"的像素按 16×16 块聚合（`LOWRES` / `LOWRESB`，每块同时记 in_window / belongs 命中数），belongs 失败样本另存 `BELFAIL`；建筑期 dirty 帧由 `PANELDIAG` 输出面板矩形内 fall 的掩码内/外分布；`INTDIAG` 在建筑内 dirty 帧输出退出状态（miss / 探矩形覆盖 / 盖章年龄 / 锁定 / 掩码数 / 翻转）。第 2 层输出写回块分布与 src/ref 抽样（`REST` / `RESTB` / `RESTPIX`），`RESTD` 输出恢复包围盒与真正写回低清的像素数。`frame_writes_seen` 是 `window_update` 并进累积图并清 dirty 之前的帧级快照，供诊断门控识别"转场重画帧"——绘制/恢复阶段到达时 `vga_write_dirty` 恒为 false。

### 9.4 指针

指针由游戏或 DOS 鼠标驱动画进帧缓冲，本 mod 不接管鼠标驱动，只做"识别 → 保留 → 最后贴回"。谁画的分场景：直贴场景（航海，`frame_used_direct_paste`）游戏隐藏 DOS 光标、自己画箭头，mod 按驱动位置用 `update_game_pointer` 差分整框贴回；其余场景（含建筑内）由 DOS 鼠标驱动画，mod 按 16×16 驱动掩码用 `note_pointer_pixel` 登记箭头本体（`sea2_hd.cpp:18336-18364`）。驱动的指针写入同样会落进 `vga_write_accum`，建筑内如何把它从窗口写入扫描里排除见 §9.3 的指针拖尾修复。

常量（`sea2_hd.cpp:387-398`）：

| 常量 | 值 |
| --- | --- |
| `PointerBoxSlack` | 6 |
| `PointerBoxWidth` / `PointerBoxHeight` | 36 / 40 |
| `PointerDrawSlack` | 2 |
| `PointerDrawWidth` / `PointerDrawHeight` | 20 / 20 |
| `PointerDrawTolerance` | 120 |

探测常量 `PtrProbe*` 在 `sea2_hd.cpp:9673-9675`。

函数：

- `pointer_overlay_mask`（`9597`）、`note_pointer_pixel`（`9604`）、`clear_pointer_notes`（`9619`）
- `update_game_pointer`（`9694`）
- `restore_pointer_pixels`（`4079`）——把指针像素从文字格/立绘里救回来
- `pointer_over_text_cell`（`3414`）
- `inside_pointer_box`（`4368` / `4829`）
- `ascii_cell_under_pointer`（`4881`）、`restore_ascii_pointer_pixels`（`4900`）
- `draw_pointer_overlay`（`9635`）——合成第 12 步，永远最后

立绘侧的指针保护是 `PointerGuard`（`sea2_hd.cpp:13777-13791`），配合 `KaoPointerStoredTolerance = 24`（见 §7.4）：指针经过一张脸时，**不再把整个框切回低清图**，只有箭头本体那几十个像素让位。

### 9.5 层级占位

- `mark_hd_art`（`sea2_hd.cpp:8872`）、`clear_layer_claims`（`8900`）、`add_layer_claim`（`8905`）
- `plan_layer_claims`（`12122`）——每帧第 3 步调用
- `MaxLayerClaims = 8`（`8896`）
- `graph_covered_by_window`（`11532`）——GRAPH 层查窗口遮挡

### 9.6 新游戏角色资料框（选人画面专用通路）

选人画面（§7.6 的六固定头像画面）里点击头像会展开一个资料框。它**不是**普通窗口：框体用横向带状擦除开合，写追踪 / 样式扫描会把动画的每个中间态都当成一扇新窗口；一旦登记，`window_restore_pixels` 会把整片区域退回 4 倍原始像素，展开中、展开后、关闭后都会残留错误窗口。所以这块区域整块交给专用通路，通用窗口识别直接放弃：

- `REJECT profile`（`sea2_hd.cpp:13223`）：候选中心落在 `inside_profile_outer_rect`（`1453`，即常量矩形 `240,72-608,312`）内就拒绝登记。生效条件是 `portrait_scene_active || profile_dialog_paper_on_screen || paint_frame 24 帧内`（关闭时纸面先掉到阈值以下，靠 `paint_frame` 兜一段）。

**矩形不取样式扫描的结果**。样式扫描只认"成片 + 亮度足够"，地图上的平涂色块全部命中，实测会给出 `88,79 526x225`（其实是世界地图），而真实框体是：

| 部位 | 位置 |
| --- | --- |
| 外框（常量） | `240,72 - 608,312` |
| 纸面（含文字后仍成片的部分） | 约 `247,79 - 607,304` |
| 左 / 上 / 下描边 | 纸面外 7 像素（`240..246` / `72..78` / `305..311`） |
| 右侧卷轴装饰 | 到 `615` |

所以矩形改由 `draw_frame_picture` 里的**纸面扫描**逐帧给出（`sea2_hd.cpp:10475-10525`）：

- 判据：行内同色连续 ≥ 8 像素 + `is_overlay_color(color)` + 与 `art.low` 参考底图不同。前两条排除地图色块，第三条排除"底图本来就长这样"的像素；
- 采样格数 ≥ 300 → `profile_dialog_paper_on_screen`，同时刷新 `profile_paper_left/top/right/bottom` 与 `profile_dialog_paint_frame`；纸面消失后粘 6 帧，收起动画的尾帧不会露底图。这个粘滞矩形此后**只**服务恢复范围与装饰外框保护，不再用来否决底图记账；
- 扫描同时把每一行的纸带范围写进**逐格纸面掩码** `profile_paper_mask`（行内合格格数 ≥ 12 才标，扫描步长 2 所以两行都标）；标记时**只填真正达标的连续段**，不再从本行第一段纸面整行填到最右一段（2026-12-16 修复，见下）；
- 结果夹在常量附近（左/上 `-12`、右 `+16`、下 `+12`），检歪也扩不成一大片。

三个范围固定嵌套，**取消外框保护的范围必须小于恢复范围**，否则边界那一圈会一条忽明忽暗的竖条：

| 常量 | 值 | 用途 |
| --- | --- | --- |
| `ProfilePaperGuard` | 2 | 纸面本身：否决"这格还是底图"的记账，防止底图高清穿透纸面 |
| `ProfileDialogSkipGuard` | 8 | `inside_profile_dialog`：取消六头像装饰外框保护的范围（按实际外框约 7px 取 8） |
| `ProfileDialogRestoreGuard` | 16 | 恢复范围：包住描边、阴影、右侧卷轴装饰（到 615） |

外框抑制 8px 落在恢复 16px 之内，被压成 4× 的像素全部会被恢复逻辑接管，边界外侧仍是受保护的高清外框。**不要再把 `ProfileDialogSkipGuard` 加到 16 以上**：2026-12-15 修复的"点击头像后右下角窄原图条"就是 18 > 16 造成的——资料框展开时纸面还没扫到最右头像（x=512，外框左缘约 504），18px 矩形先到并把外框提前压成低清，16～18 那圈又不在恢复范围内。

> 已解决（2026-12-16）：点击头像后、资料框展开期间出现的那条"位置固定、横向很长、纸面扫过来才消失"的低清横带，根因是纸面掩码**整行填充**——同一行里纸带被立绘或地图断开时，`std::fill(row_x0, row_x1)` 把断口里的地图也标成了纸面；这些格子因 `in_profile_dialog` 为真不登记 `frame_map_keep`，恢复范围又不含它们，于是直接保留游戏 4× 原像素。修复为按段标记（保留"行累计 ≥ 12 格"的行级门槛，只填 `row_segments` 里的达标段）。此前尝试的"动画期间把恢复外扩 16 改 8"建立在错误假设上，已撤销。

**恢复范围跟随当前纸面**（`window_restore_pixels` 里资料框那一段）：开合动画期间纸面比常量矩形小，把整块矩形都并进来会把还没被纸面盖住的底图提前退回原像素（实测展开中左边一大片地图先变低清）。所以只按本帧纸面 + `ProfileDialogRestoreGuard` 恢复。

**候选掩码不再否决底图记账**：`draw_frame_picture` 里把已登记窗口的 `window_mask` 与未登记候选的 `candidate_mask` 分开（`sea2_hd.cpp:9820` 起）。候选只是"这里写了一块"的猜测（指针轨迹、开合动画都会生成），只有真正登记成窗口的矩形才否决 `frame_map_keep`（`10692`）；纸面掩码覆盖的格子仍然否决，否则高清会从纸面里透出来。

**否决底图记账用逐格纸面掩码，不用任何矩形**（`profile_paper_mask`，`sea2_hd.cpp:1415` 定义、`10520` 附近填写、`10720` 判读）。开合动画是一帧画 / 擦一条横带，任何"纸面矩形"（本帧矩形或粘滞矩形）都只是这批纸带的包围盒，会把"底图已经露出来、却夹在两条纸带之间"的格子也算成纸面。被算成纸面的格子不许登记 `frame_map_keep`，第 2 层恢复时就被写回 4 倍原像素——表现正是展开时中间一块在纸带到达前先变低清、关闭时最后几条纸带的包围盒迟迟不散、中间残留零点几秒低清（2026-12-12 实测：关闭后 `restore` 计数仍为 16431 → 4213 → 0，包围盒一过期立刻归零）。掩码只覆盖本帧真正被纸带盖住的格子，纸带一离开那一格立刻恢复记账；每帧只在资料框那 240 行上清空，不做整屏填充。

`drop_scene_commands`（`14710` 附近）在离开选人画面时把纸面矩形、`paint_frame` 一起清掉。

---

## 10. GRAPH 窗口、计算器、YESNO、船只

### 10.1 GRAPH 面板与计算器

`draw_graph_pictures`（`sea2_hd.cpp:11548`），只在 **Port 场景且非探测阶段**绘制（`13859-13863`）。

匹配链：

- `reset_graph_arts`（`11395`）
- `graph_pixel_close`（`11474`）——单像素颜色距离
- `graph_anchor_hits`（`11489`）——锚点命中数
- `graph_match_percent`（`11510`）——总匹配率
- 阈值 `GraphMatchTolerance = 8`、`GraphMatchMinPercent = 60`（`11370`、`11373`）

**次序约束**（注释 `13856-13858`）：计算器必须画在第 2 层窗口与立绘之后、是否选择框之前。早于窗口会被盖掉，晚于 YESNO 会盖住确认框。

当前只有一张可用：`graph-001-136x152.png`（计算器），见 §5.5。

### 10.2 为什么 GRAPH 走"矩形级"而不是"逐格颜色比较"

历史结论，保留以免重犯：

> 整屏底图曾经对每一格都做颜色比较，结果把游戏画在底图上的计算器、窗口、文字一起盖掉了。现在整屏底图只做一次匹配，**具体盖哪里交给绘制次序 + 矩形级判定**：`window_update` 维护窗口注册表，`rect_is_overlay` / `rect_keep_min_pixels` 决定哪些矩形保留游戏原像素，`record_frame_base` 记录底图基准。

相关常量（`sea2_hd.cpp:10409` 附近）：`rect_keep_min_pixels = 64`、`max_overlay_rects = 24`、`overlay_ring_size = 512`、`cover_rect_min_area = 512`、`cover_ring_size = 256`。

基准帧机制：`FRAMEBASE = 14`、`RECTKEEP = 15`（操作码），`frame_base_order`、`frame_base_known`、`drop_frame_base`（`14049`）、`record_frame_base`（`14059`）、`hash_panel_region`（`14074`）、`build_frame_base`（`14093`）、`rebuild_frame_base`（`14113`）。

GRAPH 识别的常量与设计意图（`sea2_hd.cpp:11359-11388`）：

| 常量 | 值 | 含义 |
| --- | --- | --- |
| `GraphMatchTolerance` | 8 | 单通道允许偏差 |
| `GraphMatchMinPercent` | 60 | 整图逐像素一致率下限，**只作辅助** |
| `GraphAnchorMin` | 10 | 16 个锚点至少命中几个 |
| `GraphSearchStep` | 1 | 落点可能不在偶数列上 |
| `GraphSearchInterval` | 4 | 未命中时每 4 次绘制调用搜一次（`graph_search_tick` 节流） |
| `GraphLogInterval` | 60 | 诊断日志节流间隔 |

识别分两步：先用上一次命中的位置原地核对，对不上才全屏搜索（先比 16 个锚点快速排除，再逐像素确认）。**整图一致率不能当硬门槛** —— 计算器的显示区是玩家实时输入的数字，必然与参考图不同（实测一致率仅约 74%），真正的判据是锚点命中。超过约半屏的图（640×400）归 FRAMES 处理，不走 GRAPH。没有高清图时仍然识别并打 `GRAPHMATCH` 日志，只是不绘制，同时把低清矩形 4× 最近邻写回、从面板高清手里收回该块。

### 10.3 YESNO 确认框

- `reset_yesno_art`（`sea2_hd.cpp:11748`）
- `yesno_pink_present`（`11839`）、`yesno_match_by_pink`（`11858`）——**用特征粉色定位**，不靠位置
- `draw_yesno_picture`（`11954`）
- `YesNoPink = 0x00d261a2`（`11728`）、`YesNoMatchPercent = 70`（`11731`）
- 固定文件名：`yesno-yes-144x56.png` / `yesno-no-144x56.png`，original 与 hd 的 GRAPH 目录各一份（`11773-11777`、`11819-11822`）
- 预载 `preload_yesno_art`（`11766`）

它是合成第 11 步，在计算器之后、指针之前。

**它是覆盖物，不是窗口（2026-12-14 修复"开框周边一圈掉高清 / 关框残留低清框"）**

框的高清素材 576×224 是重绘画面、alpha 全 255，整块盖住 144×56 的游戏矩形；但写追踪会把它（经 `YESNOSNAP` 校正）登记成真窗口，于是两个症状各自成立：

- **开框时周边一圈掉高清**：框自己的 8 种颜色同时落进很多参考颜色类，被 `overlay_color` 判成"覆盖物色"；框外同色、长游程的底图元素（头像装饰外框、面板横线）跟着在 `belongs()` 里被判掉，保持 4 倍原像素。头像外框的豁免因为"颜色是覆盖物色"而失效。
- **关框后残留低清框**：矩形记录在关框后仍被 `window_verify` 保留，`window_restore_pixels` 每帧把盒区写回 4 倍原像素；同时盒区内的 `frame_map_keep` 被窗口掩码否决。

现在的做法：

- 检测器命中时把像素级矩形写进共享状态 `sea2_yesno_rect_*`（`sea2_hd.cpp` 文件头，约 62–120 行），配 `sea2_yesno_rect_known()` / `sea2_yesno_rect_close_to()` / `sea2_yesno_ring_pixel()`；失败后保留 3 帧，供第 1 层（先于检测器运行）与关框清理使用。
- **盒区不进窗口体系**：`draw_frame_picture` 的窗口掩码、`window_restore_pixels` 的恢复包围盒、写入累积格子都跳过该矩形；检测器不再确认时 `window_verify` 直接删除对应窗口记录（日志 `YESNOPRUNE`），不再等纸色/边框核验。
- **盒外 6px 环带用关系位判定**：不再用颜色统计，而是比较本帧像素与参考图在"是否等于右邻 / 下邻"上是否一致（与 `§7.2` 立绘指纹同一思路），一致即判为底图并登记 `frame_map_keep`，防止第 2 层再把高清写回（2026-12-21 补资料框外框固定矩形排除，见下）。
- **`belongs()` 顺序修正**：`color == reference`（逐像素等于参考）提到颜色类信任检查之前。逐像素没变的底图格不该因为全局统计被丢掉。

**环带关系位判据误放行资料框 → 外框固定矩形排除（2026-12-21 修复"是/否框周边一圈穿透"）**

现象：newgame 点头像后，是/否框出现在资料框下缘外或压在资料框纸面上时，框周边出现一圈高清像素穿透，与写回低清的像素混成斑点。

根因（静态分析 + 关系位量化 + 实机 trace 闭合）：

1. 环带救底图分支与注册路径的护栏不对称——注册路径有 `!in_profile_dialog` 排除，环带分支没有；
2. `base_relation_matches` 只比"等于右邻 / 等于下邻"两个关系位，均匀色覆盖物（资料框纸面、装饰外框 run=354）关系位恒为 (true, true)；
3. 参考底图同关系位像素过半（实测全图 53.5%、环带邻域 56%~65%），环带压在资料框上的覆盖物像素因此过半被误判成"底图"放行；
4. 放行像素第 1 层画高清底图并写 `frame_map_keep`；第 2 层 newgame 场景 `force_low` 为空、`same_reference` 不成立，但 map_keep 分支把高清原样保留 → 穿透上屏。

修复（方案 A）：`ring_base` 增加 `!inside_profile_outer_frame(sx, sy)`——资料框外框固定矩形（`ProfileDialogLeft/Right/Top/Bottom` 向外钳 12/16px，覆盖装饰外框 240..615 / 64..318）。该矩形不依赖本帧纸面扫描状态，开合动画期间同样成立。环带压在资料框上的像素不再放行，`frame_map_keep` 不再误置，第 2 层照常写回低清；压在资料框外底图/纸面上的像素仍由关系位放行，2026-12-14 的"开框一圈掉高清"修复不回退。方案 B（游程复合判据）会复活"开框一圈掉高清"、方案 C（交回第 2 层逐像素判定）改动面过大，均否决。

定位用的临时取证探针同批清理：`sea2_probe_in_band()` / `sea2_probe_box_*` 全局组、`RINGCROW` / `RINGSKIP` 日志及 `draw_yesno_picture()` 里的矩形同步代码已删除；`sea2_trace_event` 通用埋点（`sea2_trace_on` 门控）保留。

### 10.4 船只

见 §5.4（素材契约）与 §8.4（只在 Sea 场景绘制）。函数：`preload_ship_arts`（`11052`）、`draw_ship_at_slot`（`11107`）、`draw_ship_pictures`（`11180`）、`load_ship_png_rgba`（`11019`，读成 `0xAARRGGBB` 以支持带 alpha 的高清图）。

---

## 11. 已搁置与死代码

这一节的存在是为了**防止文档或代码注释把停用的东西描述成现状**。

### 11.1 港口地图（PORTMAP）HD —— 整条管线已搁置

状态：**代码编译进二进制，但永不被调用。**

- 预载调用被注释，说明"港口地图 HD 方案已搁置"（`sea2_hd.cpp:12405-12406`）
- 绘制调用同样被注释（`13551-13564`）
- `PortMapRetryFrames = 0`（`1237`）即"不再重试"
- 相关函数仍在文件里：`locate_port_map`（`7361`）、`update_port_map`（`7899`）、`draw_port_map`（`8403`）、`load_port_map`（`8606`）等，`7101-8692` 区间约 20 个函数
- 已停用的 PortMap 常量群在 `sea2_hd.cpp:1142-1158`
- 素材现状：`assets/original/PORTMAP/` 有 101 张，`assets/hd/PORTMAP/` 只有 1 张

**为什么搁置**：港口地图不是一张静态贴图，而是 **1536×1536 的整图在一个固定 384×384 的窗口里滚动**，游戏每帧用 PORTCHIP 的 16×16 图块现拼可见部分。要高清化必须同时做到四件事：

1. 预先重建整张地图（96×96 格，每格算颜色哈希 + 关系哈希）；
2. 每帧搜索滚动偏移（颜色哈希失配时退到关系哈希）；
3. 每帧从窗口反推"地图色 → 屏幕色"映射（游戏会按昼夜、淡入淡出改写 16 色调色板）；
4. 合成时逐像素校验，任何一处对不上就把该像素交回游戏。

判定链路太长（颜色哈希保位 → 亮度缩放 → 关系哈希保位 → 面板遮挡 → 渐变保位 → 全图搜索），任何一环失误都会表现为"地图闪一下变回低清"或"画面错位"。调参成本极高，收益只有背景图变清晰，因此把精力转到文字、数字、面板这类高频可见的地方。

**如何恢复**：取消两处注释共 3 行调用即可，函数本体、常量、状态、素材加载逻辑全部保留 —— `preload_port_maps();`（约 `12406`）与 `update_port_map(...)` / `draw_port_map(...)` 所在的 `if (source_width == VgaWidth && source_height == VgaHeight)` 整段（约 `13551-13564`）。恢复后先跑港口界面，确认 `sea2-hd-diag.log` 里没有连续的 `PORTMISSLOST` / `PORTMISS`，再复查建筑、读档、昼夜切换。

**搁置前遗留、恢复时需一并处理**：① 是/否确认框（雕刻纹边框）与鼠标指针同时压住数字时，数字偶发退回低清；② `panel_label_*` 状态与场景切换的清理时机相关，若出现旧画面文字残留，先检查 `screen_is_fully_black()` 是否在该场景命中。

> 代码注释 `sea2_hd.cpp:13558` 原本指向 `docs/notes/koukai2-port-map-hd-shelved.md`，该笔记已删除，注释改指本文。

### 11.2 `sea2_hd_sprite_dump` 配置键 —— 已死

只出现在 `sea2-hd-ships.conf` 与 `sea2-hd-sprite.conf` 里，对整个 `src\` 树的大小写敏感检索**零引用**。代码已不再读取该键。

后果：`sea2-hd-sprite.conf` 与 `sea2-hd-ships.conf` 的实际差别只剩 `sea2_hd_frame_dump`（60 vs 0）。要么删掉这个键，要么在代码里恢复它。

### 11.3 KAO48 立绘 —— 只有识别，没有绘制

`Kao48Entry = 0x7d4c`（`sea2_hd.cpp:43`）的签名会被 `main_entrypoints_match`（`1630-1635`）识别，`SEA2_HD_TraceKaoEntry`（`12418`）会打印（`12424-12429`），但**没有 48× 立绘的 HD 绘制管线**。

`sea2hd/tools/kao48_repaint.py`（14 KB）是离线重绘脚本，**未接入运行时**。

### 11.4 主菜单整屏匹配 —— 已移除

`draw_scene_pictures` 注释明确"主菜单没有整屏高清参考图"（`sea2_hd.cpp:12175-12179`、`12210`）；`classify_scene` 注释"Main 完全由文字识别驱动"（`12288`）。

所以主菜单的 HD 效果 = 4 倍底图放大 + 简体文字层，**没有整屏插画**。这是素材缺失，不是代码缺陷。

### 11.5 追踪与诊断子系统 —— 默认关闭

全部 `SEA2_HD_Trace*` 只在 `mode == "trace"`（`sea2_hd.cpp:6947`）或对应 watch 变量置位时工作；`DumpFrame` 只在 `frame_dump > 0` 时写盘（`7039-7047`）。

### 11.6 `assets/hd/KAO/items/` 与 `assets/hd/KAO/discoveries/` —— 引擎不加载

见 §5.3。路径硬编码为 `KAO/portraits/`，这两个目录共 128 张图目前是死重。

---

## 12. 素材生产工具链

### 12.1 Python 工具（`dosbox-staging-src/sea2hd/tools/`）

| 文件 | 大小 | 用途 |
| --- | --- | --- |
| `koei_assets.py` | 40 KB | **核心**：从游戏数据（`.LZW` / `.PAT` / `.DAT`）导出低清参考图与高清素材 |
| `koei_assets_extra.py` | 21 KB | 补充导出（2.PAT、PORTCHIP 符号等） |
| `font2_atlas_build.py` | 5 KB | 构建 `font2_atlas.png`（2.PAT 的 7650 字图集） |
| `sea2_font2_map.csv` | 273 KB | 繁简映射数据，`sea2_glyph_map.h` 的源头 |
| `kao48_repaint.py` | 14 KB | KAO48 离线重绘（**未接入运行时**，见 §11.3） |
| `portmap_export.py` | 2.8 KB | 港口地图导出（**随 PORTMAP 搁置**，见 §11.1） |
| `port_symbols.py` | 13 KB | 港口符号处理 |
| `port_symbols_apply.py` | 7 KB | 符号应用 |
| `port_tile_compare.py` | 16 KB | 瓦片比对 |
| `portchip_cluster_check.py` | 9.8 KB | PORTCHIP 聚类检查 |
| `portchip_contact_sheet.py` | 7.4 KB | PORTCHIP 拼版 |
| `portchip_material_swap_test.py` | 9.7 KB | PORTCHIP 材质替换测试 |

### 12.2 PowerShell 工具（部署根 `tools/`）

| 文件 | 用途 |
| --- | --- |
| `export_all.ps1` | 一键导出 |
| `generate-ascii-atlas.ps1` | ASCII 图集 |
| `generate-simplified-atlas.ps1` | `simplified_atlas.png`（简体字形图集） |
| `generate-portchip-atlas.ps1` | PORTCHIP 图集 |
| `generate-texture-atlas.ps1` | 纹理图集 |

### 12.3 测试（`dosbox-staging-src/sea2hd/tests/`）

- `test_koei_assets_hd.py`（11 KB）——素材导出测试
- `text-hover-test.ps1`（7 KB）——文字悬停测试

### 12.4 参考图（部署根 `refs/`）

`ref_001.png` … `ref_009.png` + `manifest.json`。这是**人工收集的对照参考**，引擎不读（见 §5.7）。

### 12.5 解包与高清素材的实际生产流程

源游戏数据在 `sea2\`（`MAIN.EXE`、`1.PAT`、`2.PAT`、`KAO.LZW`、`GRAPH.DAT`、`PORTMAP.LZW`、`PORTCHIP.LZW`、`FMDRV.COM` 等）。Python 固定用 `C:\Users\SLY\AppData\Local\Programs\Python\Python310\python.exe`。

**解包命令**

- 无损解包：`tools\koei_assets_extra.py --output D:/OldGames/Sea2HD/extracted-2026-11-16`（14 个 LZW 共 659 条 + 10 个 DAT 容器共 158 块，产物落在 `extracted-2026-11-08\`，956 文件 / 约 5.6 MB）
- 逐类出图：`tools\koei_graphics.py <类别>`，类别为 graph / graph2 / endgrp / events / opgraph / ships / figureheads / tilesets / worldmap / dueling / char / portmaps / original-en，共 1304 张 PNG 落到 `assets/original/`，每类带 `manifest.json`（含源文件 sha256）

**归档格式**：LS10 与 LS11 共用 16 字节头 + 偏移 16..272 的 256 字节字典，只有 FAT 结束标记不同（LS11 是 12 字节全零条目，LS10 只有 4 字节零）；LS10 条目数公式 `n = (first_offset - 276) / 12`。LS11 用于 DATA1 / KAO / PORTCHIP / PORTMAP / WORLDMAP；LS10 用于 CHAR / IAE1 / IAP1-6 / OPGRAFH。DAT 容器：首 4 字节大端 = 偏移表长度，按相邻差切块。

**图形解码要点**：GRAPH 命令流头 20 字节（宽高 LE u16 ×2 + 8 个 u16 填充表）；命令 ≥ `0x80` 为复制（count = (cmd & 0x0F) + 1，bit6=1 表示从上方行复制），< `0x80` 为填充（mode = cmd & 0x78，0x38 后跟 2 字节大端字面值）。**解码器必须严格按行循环** —— 命令可以越过行尾被下一行覆盖；`tools/koei_graphics.py` 的行循环版正确，`tools/_diag_lib.py` 的平铺版对 GRAPH.000 出错。

**调色板**：中文版 `MAIN.EXE` 的 MZ 头是 20992 字节（英文版 22016），因此改用 48 字节签名定位：night / dawn / day / dusk / fog = `0x477FC` / `0x4782C` / `0x4785C` / `0x4788C` / `0x478BC`，sepia = `0x47A50`，info = `0x47A80`。值为 B,R,G 三字节、值域 0-15，转 8 位按 `v * 17`。

**位布局**：世界地图 `WORLDMAP.LZW` 是 3 段各 11520×17280（1080×720 tile），拼成 34560×17280，再过 `DATA1.010` 的 512 字节 8 邻域 LUT（DESERT = 0x59，24 行带 climateOffset）；船首像在 `TRANSIT.DAT` 偏移 0x1980 起，每 8 像素一组、4 平面各 1 字节、plane0 = MSB；决斗精灵色号 1 = 透明，元数据 `[u8,u8,columns,rows,BE32 start]`；CHAR 每帧 32×32 = 640 字节（第 7 条 24 帧）；PORTMAP 101 条各 9216 字节 = 96×96 瓦片索引；PORTCHIP 14 条**交替** 30720 字节 / 4 字节，atlas a 取 entry `a*2`。

**高清素材生成约定**：内景与界面框统一"两文件约定" `<name>_lowres.png` + `<name>_hd.png`。开工包由 `tools/hd_frame_prep.py` 生成，实测命令：

```
--frame sea2_frames/f_07260.png --name port --center 96,0,384,392
--frame sea2_frames/f_02600.png --name sea   --center 96,8,384,384
```

产出 lowres / seed / `hd_base` / guide / manifest。

**字形图集**：`gen_glyph_atlas.py` 用 **SimHei 50px** 渲染简体（宋体在 64×56 下笔画发虚），`gen_glyph_map.py` 生成 C++ 表头，两者都读 `record_map4.tsv`。港口地图导出 `dosbox-staging-src\sea2hd\tools\portmap_export.py <港号>` → `docs/materials/port{P}_native.png`（1536×1536）+ `_x4.png`（6144×6144，**NEAREST**），100 港合计约 61 MB。

### 12.6 构建方式

MSVC 环境：VS BuildTools + `Enter-VsDevShell x64`，且 **`$env:CL='/utf-8'` 必须设置**，否则 GBK 注释会触发 C2001 / C3447。后期改用部署根的 `build_sea2.cmd`（手工 MSVC 14.50 + Win SDK 10.0.26100.0 环境）后执行 `cmake --build build-sea2`，产物拷回 `dosbox-staging\`。若沿用临时构建副本（`%TEMP%\sea2-dosbox-src\build\release`），改完源码必须手动 `Copy-Item` 同步。

---

## 13. 诊断与取证

### 13.1 三种运行模式

| 模式 | 配置 | 得到什么 |
| --- | --- | --- |
| 正常 | `sea2_hd = on` | 只有 `LOG_MSG` / `LOG_WARNING` |
| 追踪 | `sea2_hd = trace` | 合成 + 全量追踪日志（blit 序列、字模、字符串、VGA 写） |
| 帧转储 | `sea2_hd_frame_dump = N` | 每 N 帧把合成结果写成 PNG 到 `sea2_frames/`，上限 4000 张 |

### 13.2 追踪 API 一览

全部声明在 `sea2_hd.h`，定义在 `sea2_hd.cpp`，调用点在上游文件：

| 函数 | 定义 | 调用点 |
| --- | --- | --- |
| `SEA2_HD_TraceKaoEntry` | `12418` | `core_normal.cpp:142` |
| `SEA2_HD_TraceBlitterEntry` | `6219` | `core_normal.cpp:146` |
| `SEA2_HD_NotifyGlyphRecord` | `6166` | `core_normal.cpp:150` |
| `SEA2_HD_TraceInt21Ring` | `6134` | `core_normal.cpp:171` |
| `SEA2_HD_ProfileIp` | `6476` | `core_normal.cpp:177` |
| `SEA2_HD_TraceEntry` | `6501` | `core_normal.cpp:188` |
| `SEA2_HD_ScanFont` | `5871` | `core_normal.cpp:193` |
| `SEA2_HD_DumpStringTrace` | `6522` | `core_normal.cpp:192`、`sea2_hd.cpp:7012`（`AdvanceFrame` 内） |
| `SEA2_HD_TraceGlyphSite` | `5731` | `core_normal.cpp:197` |
| `SEA2_HD_TraceBlit` | `5807` | `core_normal.cpp:212` |
| `SEA2_HD_TraceStringOp` | `5751` | `core_normal.cpp:230` |
| `SEA2_HD_TraceDosCall` | `6449` | `dos.cpp:476` |
| `SEA2_HD_TraceDosOpen` | `5917` | `dos.cpp:1041` |
| `SEA2_HD_TraceDosRead` | `5960` | `dos.cpp:1067-1075`（游戏读 1.PAT 时喂字模索引） |
| `SEA2_HD_NotifyProgramExecuted` | `12385` | `dos_execute.cpp:499` |
| `SEA2_HD_ClearProgram` | `12356` | `dos_execute.cpp:109` |
| `SEA2_HD_NotifyProgramTerminated` | `12410` | `dos_execute.cpp:120` |
| `SEA2_HD_NoteVgaWrite` | `5541` | `vga_memory.cpp:292` |
| `SEA2_HD_TraceInt16` | `6421` | `bios_keyboard.cpp:533` |
| `SEA2_HD_TrySkipPasswordKey` | `6907` | `bios_keyboard.cpp:541`（密码画面吞键） |
| `SEA2_HD_NotifyVideoMode` | `6892` | `int10_modes.cpp:1187` |

生命周期 API：`SEA2_HD_SetMode`（`6921`，调用点 `render.cpp:2889` 启动、`2933` 配置回调）、`SEA2_HD_SetSceneGate`（`7027`，`render.cpp:2892`/`2940`）、`SEA2_HD_SetFrameDump`（`7017`，`2891`/`2937`）、`SEA2_HD_SetAutoEnter`（`6885`，`2893`/`2943`）。

查询 API：`SEA2_HD_IsActive`（`6970`）、`SEA2_HD_NeedsFrame`（`6975`）、`SEA2_HD_AdvanceFrame`（`7002`）、`SEA2_HD_Composite`（`13446`）、`SEA2_HD_DumpFrame`（`7039`）。

字模自检：`SEA2_HD_GlyphTraditional`（`6811`）、`SEA2_HD_GlyphSimplified`（`6823`）、`SEA2_HD_VerifyGlyphMap`（`6835`，启动自检一次，调用点 `12402`）。

### 13.3 内部日志器

- `diag`（`sea2_hd.cpp:1323`）——主诊断打印，受 trace 模式控制。常见标签：`REJECT`、`SWAP`、`ADD`、`HIDE pointerscene`、`ASSETMISS`、`ASSETDIM`
- `blit_seq` 系列（`5629` / `5651` / `5665`）
- `dump_scene_vga_sites`（`5385`）、`dump_scene_stack`（`5446`）
- `scene_frame_reset` / `scene_frame_flush`（`5483` / `5492`）、`scene_blit_log`（`6188`）
- 港口诊断：`diag_port_cells`（`7426`）、`dump_port_window`（`7568`）
- 帧基准探测：`frame_base_probe`（`14069` 附近）

### 13.4 部署根的诊断转储文件

根目录的 `*.txt` / `*.log` 是这些日志器的产物，**不是文档**，可随时删除重生成：

- `scene_blit_log.txt`（35 KB）、`scene_blit_log2.txt`（20 KB）
- `scene_vga_sites.txt`（243 KB）、`scene_vga_sites2.txt`（347 KB）
- `scene_vga_sites3.txt`、`scene_stack.log`
- `frame_base_probe.txt`、`frame_base_probe2.txt`
- `frame_dump_*.txt`（多个，几十 KB 到 350 KB）
- `koukai2-launch.log`、`koukai2-launch-error.log`

### 13.5 排查方法论

从历史笔记提炼出的、仍然有效的做法：

1. **先分类，再定位**。画面异常先分清是"底图层"、"立绘层"、"文字层"还是"窗口层"的问题，四层的判定机制完全不同（§4.2）。
2. **不要凭猜改阈值**。本项目反复出现"改一个阈值修好 A 又弄坏 B"的情况，根因是该阈值同时被两条路径读取。改之前先 grep 它的所有读取点。
3. **用 `frame_dump` 看合成结果，用 `trace` 看判定过程**。前者告诉你"画错了什么"，后者告诉你"为什么这么判"。两者配合才能定位。
4. **场景切换是高频故障点**。很多 bug 只在"从 A 场景进 B 场景"时出现，因为状态清理（§4.4）不彻底。复现时务必走完整路径，不要只在单一场景里测。
5. **对照 `sea2-debug.conf`**。它不含任何 sea2 键，是原生配置。同一个操作在原生配置下正常、在 HD 配置下异常，问题一定在 mod 里。

## 14. 设计约束与踩坑记录

这一节记录的是**不可回退的决定**和**已经付出代价才知道的事**。修改相关代码前请先读完。

### 14.1 铁律：只比形状，绝不用绝对颜色做匹配

所有图像匹配一律只比形状/结构（相邻像素是否相等、点阵分布、轮廓），**绝不使用绝对 RGB 作为匹配门限**。原因：

- 真机调色板与素材解码调色板存在系统性偏移（同一张选人画面背景实测蓝通道差约 32）；
- 淡入淡出、昼夜变体、调色板轮换会**全局改写**颜色。

颜色只在**识别完成之后**用于逐像素还原，不作为识别条件。整屏底图的亮度也固定取素材自身颜色，不做逐通道 gain/offset 调制。

推论（都已落地）：

- 整屏底图与人物属性面板识别用**调色板颜色分组匹配**，不用 RGB 逐像素比较，因此 HD 能在第一个可见淡入帧就替换。
- 曾试过用 `art.high` 合成 `art.low` 当港口参考图 —— **不可行**：HD 美术与 16 色调色板颜色空间非线性对应，`belongs()` 守卫的逐像素匹配会失效，重新引入建筑面板悬空横线。
- 淡入增益绘制若每帧全量遍历颜色映射表并逐像素 `std::lround` 会严重卡顿，必须复用第一遍扫描的累加结果 + 预生成查表。

### 14.2 层级：高覆盖低，不许反向否决

绘制顺序固定为：**第 1 层整屏底图 → 第 2 层对话框/菜单/窗口/立绘 → 第 3 层是/否框 → 第 4 层鼠标指针**（指针永远最后，且在所有界面都置顶）。

正确次序：第 1 层底图/美术 → 第 2 层立绘 → 第 2 层窗口覆盖 → 第 3 层计算器 → 文字 → 指针。

已踩的坑：

- `window_restore_pixels()` 里曾用第 1 层写入的 `hd_art_mask` 去否决第 2 层窗口覆盖，导致高清地图穿透属性面板。**该否决逻辑已移除**，窗口覆盖对已绘制的下层内容一律无条件生效。
- 但反过来，窗口还原又**必须跳过**"本帧已被高清美术占用的像素"（立绘/内景用逐像素掩码标记），否则会把整块擦回 4× 原始像素 —— 立绘与建筑内景失效就是这个原因。两个方向的要求不矛盾：窗口只擦游戏自己画的像素，不擦 HD 画的像素。
- 曾尝试用"驱动光标掩码 + 逐格颜色差让位"实现指针在高清面板上可见，会干扰对话框叠加与恢复，导致对话框被底层高清面板穿透。**已废弃**，必须用独立指针叠加层。
- 逐格守卫与熔断机制、整屏底图逐通道 RGB 亮度拟合，都已被完全移除，不再作为遮挡兜底。

### 14.3 指针：独立层，且默认要处理所有遮挡

**指针检测/绘制必须完全独立于其它图层的叠加逻辑，任何界面都置顶**；不得用逐格让位的方式影响其它元素的遮挡与还原。

已确认的坑：

- 采样框 36×40 远大于实际箭头精灵（只有细描边 + 实心尾部）。把框内全部像素当指针会误丢露出的字形像素，造成"被指针右/下边缘压住"的格子假性退回低清。绘制必须用独立的 20×20 框，指针像素登记色差门限 24 → **120**。
- 指针/箭头压住字符或数字格时，指针自身精灵像素必须从颜色投票与匹配校验中排除，否则会画出残影格子。
- **所有文字路径默认都要处理指针遮挡**，不需要每次提醒：指针悬停不得让 HD 替换失效，指针像素排除在校验之外，绘制完成后还原。
- 被指针压住的笔画，只有"既不匹配该格笔画色、也不匹配背景色"的像素才排除；外部遮挡证据只统计指针框**之外**的外来像素。
- 上层整块美术（计算器、GRAPH）绘制前必须清除该区域内下层面板登记的指针像素，否则计算器上出现指针残影。
- 方向箭头压住数字/% 格时，先把箭头精灵像素从形状识别中排除，HD 绘制完成后再还原箭头像素。
- **图像识别鼠标位置**的方案有精度低、依赖参考图、覆盖不全等固有缺陷，**已明确否决**。指针状态应优先直接读 DOS 鼠标驱动内部状态。

### 14.4 对话框遮挡：颜色比例法一律不可用

对话框边框是橙+黑+青的雕刻纹条带，含大量与文字笔画同色的黑像素。任何基于**颜色比例**的判据（笔画占比、字格内笔画外漏、零误差像素）都会被污染并导致文字穿透对话框。**对话框遮挡场景禁用颜色比例法**，只用几何/次序。

具体结论：

- 判断文字格是否被对话框遮挡，只统计指针框之外的外来笔画像素。
- 遮挡跳过阈值不得放宽到三分之二（会在右侧信息列表面板重新出现鬼影）。
- `identify_ascii_cell()` 里"笔画必须过半匹配"的门限已移除，只保留最少 4 像素笔画匹配。
- 数字格背景色投票会被对话框实色污染，必须排除更高次序遮挡矩形内的像素。
- 数字格绘制条件：可见笔画像素 **与** 指针可开口区域里的背景像素都 ≥ 2，否则跳过并清理图块。
- `colour_only()` 对"整格被面板背景色填满"的格子必须返回 false；面板数字扫描前要用已知面板墨色校验候选笔画色。
- 干净行判据只豁免指针框内像素；行上出现对话框像素即该行不合格。**逐行干净行路径**：≥3 个整行满足"字形内=笔画色、字形外=纸色"时，即使部分被覆盖也继续画 HD。曾把对话框像素误标 `keep` 导致 `rows=FFFF` 却不触发停画，已修正。
- 对话框上下边框行接续条件过严会漏掉圆角/双线/投影行，已放宽为"宽度差 ≤2 字节且重叠 ≥50%"并取行并集。
- `CoverMinPixels = 512` 会把所有 8×16 对话框 blit 块过滤掉，使覆盖矩形恒为空 —— 不要恢复这个大阈值。
- 上层对话框出现/消失要精确检测：被压住的下层内容停止绘制，对话框消失后自动还原。
- `sea2_hd_window_covers(x, y, cell.order)` 为真时该像素标记 keep/不绘制，窗口消失后立即恢复 HD。数字格遮挡必须包含这种窗口级几何判定。

### 14.5 窗口注册：用显式写入批次号，不用 blit 次序

窗口遮挡判定**不能用 blit order 相等**：游戏有时把整屏框体与侧边菜单放在同一批次绘制，会被误判为已覆盖，出现菜单掩码 0%、底层高清穿透。已改为**显式写入批次号**（每批自增）。

其它窗口相关结论：

- 窗口登记与边框签名校验必须跳过指针覆盖的采样点（标记无效采样点），否则指针停在对话框上会污染签名、窗口被误删、底层穿透。
- 窗口识别/遮挡记账要迁到 `vga_memory.cpp` 的 VGA 页处理写入钩子 —— 游戏的大块填充绕过 blitter 钩子直接写帧缓冲。
- 窗口阈值现状（2026-12-16 起）：按场景集中到 `WindowProfile`（`sea2_hd.cpp:5550-5694`），默认档 `window_profile_default()` 保留原值（最小 64×48、面积 160×80、纸色 45%、边框 50%、lost_frames=3、候选 4/2/4 帧等），建筑档 `window_profile_building()` 单独放宽小菜单门槛；跨场景共用常量剩 `WindowFillRunBytes = 6`、`WindowMaxScreenPercent = 60`、`WindowMaxAspectRatio = 5`、`MaxWindows = 16`。详见 §9.3。
- `rect_is_overlay` / `RECTKEEP` 那一步已被撤销（`sea2_hd.cpp:5251`、`5254-5273` 有完整说明），原因是海上场景每帧移动大量像素。
- 人物属性面板是尺寸可变、只有边框样式固定的第 2 层整块界面，**不能**用固定尺寸参考图匹配管线。正确处理是：正常绘制第 1 层底图，再用第 2 层属性框覆盖上去，而不是靠遮挡判定去阻止底图绘制。靠"放宽登记门槛 / 累积写入 / 尺寸稳定判定"适配它的方案**全部已否决**（属性面板是 16 像素碎片段写入，卡在 48 像素行长门槛上）。
- 仅靠窗口的 batch/order 时序无法区分游戏内主菜单、普通对话框、建筑内菜单框 —— 三者共享同一 `WindowRect` 且纸色一致。主界面层级要"几何范围 + 文字内容识别"联合判定，次序：普通对话框/建筑菜单/面板 < 主菜单 < 是否确认框 < 指针。

### 14.6 文字与字模

- **1.PAT 与 2.PAT 同构但内容完全不同**：都是 16×14 点阵、28 字节/字、7650/5401 槽位，索引公式同为 `offset = (record // 18) * 512 + (record % 18) * 28`。2.PAT 的槽位号 n 对应第 n+1 个 Big5 二级字（范围 `0xC941`–`0xF9D4`），图集从 `Font2FirstAtlasTile` 开始，字形由**同黑 50px 渲染**生成，不是 4× 放大。查找优先级：先 2.PAT 位图索引，再 1.PAT 路径。
- 旧文档"2.PAT 不是中文字库"的结论**是错的**，源自把 217600 字节误读成 6800 个 32 字节 16×16 块的巧合。
- 2.PAT 的字表**不需要**从可执行文件里抽取，公式已由目视 + IoU 匹配全量验证，7650 槽位无漂移。
- **游戏内数字不走汉字那条 16×14 blitter 路径**：它来自 VGA BIOS 8×8 点阵扩成 8×16 的另一条 blitter 路径，所以给汉字扩 1.PAT 记录的做法对数字无效。
- 港口交易界面右侧面板的"100%"不是 1.PAT 记录 165。
- 港口界面左侧面板文字（声望/现金/金块）也不走标准 2×14 汉字路径，与 % 号是同一类特殊渲染路径。
- **主界面左右面板的繁体美术字绝对不做平滑/放大**，直接输出游戏原始像素。相关的面板标签识别、重采样、逐像素写回逻辑已全部删除，不要再加回来。港口面板标签保留原繁体字形（4 倍平滑放大方案已废弃）。
- 不可用（点线/虚线）菜单项在 HD 里画成**灰色**文字，不覆盖原来的点线。
- 港口地图上的地面点线花纹曾被过松阈值（笔画 55% / 空白 60%）误判为文字造成残留，`identify_text_cell_while_covered` 已收紧到笔画 75% / 空白 35%。

### 14.7 场景切换与状态生命周期

- **当前实现**：换场景时 `drop_scene_text_state()` 把 `ascii_cells` **整体清空**，同时作废 `cover_rect_count` / `blit_order` / `window_rect_count`，新场景从零重识别。
- 早期为了缓解"进建筑后 HD 恢复慢"（建筑面板数字比港口晚 18 帧才画出来），曾改为"保留数字格记录、只失效颜色记忆"。该做法后来被 2026-11-21 的 GRAPH 管线绘制次序判定取代，**不要再回退到保留方案**：保留记录会从存档界面错误延续到建筑内景，表现为"鼠标移到某处附近就冒出残留字"，且需要额外的逐帧归属校验才能压住。
- 每次改动都要**限定在目标画面内**，绝不能把记忆里的文字格画到别的页面。汇报完成前必须在港口地图 / 世界地图 / 主菜单三处复验。
- 遮挡矩形的 blitter Y 坐标必须加 `ContentYOffset`（40）。
- 场景识别必须在每次黑屏转亮之后运行，复用现有四条结构匹配管线的命中结果，不增加每帧新开销，结果只读。触发条件用现成黑屏分支的亮度稳定性判据，不用固定帧数。每次场景切换只识别一次，失败/超时归为"Other"，不改变 HD 绘制行为。
- 场景识别从黑屏后第 1 帧开始；判为非 Other 需要连续 2 帧一致且匹配率 ≥70%；超时 240 帧 → "Other"。
- `frame_dirty` 必须在合成循环里保留，用于触发一帧额外合成。

### 14.8 整屏底图的具体护栏

- 颜色类信任分母 = 本帧实际可见像素数，不是参考图总像素数。
- 颜色冲突检查：同一个真机颜色被 3+ 个类当作次色 → 判定为覆盖物，从所有映射中排除。
- 每个颜色类保留最近 6 个调色板颜色的环形缓冲，本帧出现其中任一个就保持该类可信。
- 覆盖物与细节用**行内连续长度**区分：≥8px 同色连续段 = 实覆盖物 → 停画；更短的散点 = 地图细节 → 正常绘制。全局"多类共享即覆盖物"会把地图正常散点误判成覆盖物，出现大量小白点。
- 颜色类槽位用直方图统计而非扫描顺序占位，避免覆盖物抢占槽位把真正主导色挤掉。
- 3×3 屏幕区域均匀同色而低清参考图有纹理 → 视为被对话框/面板覆盖，不画 HD。
- 新游戏场景 6 个头像的装饰外框，即使当前颜色不匹配参考类（按下/选中态）也要保持 HD；只保留以下护栏：被真实窗口或资料框覆盖、面板纸色、头像不在画面上。"头像内部被改画则整圈放弃"的规则**已移除**（会导致按下/选中态外框回退低清）。
- 上面这条必须同时由第2层 `window_restore_pixels` 执行：悬停头像时游戏重画外框，写追踪的累积包围盒会罩住整张头像，而 NEWGAME 参考底图的六个头像框是黑的，按"与底图不同"逐像素还原会把头像本体和装饰框一起退回 4× 原像素。现在该函数对六固定头像的"本体 + 装饰外框"保留高清，本体内部只还原真正被指针/对话框画过的格子。
- 装饰外框的 HD 只在**未被真实窗口覆盖**时保留：资料框打开后，落在 `inside_profile_dialog()` 或本帧真实窗口掩码内的外框像素必须让位给游戏低清，否则高清外框会穿透对话框。悬停/选中本身仍按场景规则保留外框高清。
- `inside_profile_dialog()` 的外扩量（`ProfileDialogSkipGuard = 8`）必须**小于** `window_restore_pixels` 的资料框恢复外扩量（`ProfileDialogRestoreGuard = 16`）。若抑制范围更大，资料框展开时外框会先被压成 4× 原像素、又落在恢复范围之外，表现为最右头像左侧的一条窄原图（2026-12-15 修复）。
- 该函数只保护**本帧真的画上高清**的立绘：`DrawCommand::painted_last` 在合成循环开头统一清零，`shown` 成立且素材存在后才置位。所有 KAO64 立绘（不只六固定框，也包括资料框头像）的本体都按 `covered == 0` 逐像素保留高清；指针、文字、后画窗口覆盖的像素不保护。这样资料框头像不会被窗口包围盒改回 4×，也不会在没有作画时保留旧高清而穿透窗口。
- 新游戏场景只由六格场景状态判定，不用整屏匹配（共享背景的加载画面会误判）。
- 整屏高清底图分场景函数：`draw_newgame_picture` / `draw_port_picture` / `draw_sea_picture` / `draw_scene_interior_pictures`，**不共用入口**。
- 所有 HD 管线统一用淡入增益绘制，硬门限 `screen_luma < ref_luma*92` 已移除。
- 场景门控默认开启，识别期内只做匹配不绘制。
- `assets/hd/FRAMES/sea.png` 必须严格遵循 port.png 的掩码规范：静态装饰边框 alpha=255；中央动态窗口、左右面板数值区、状态条、仪表内部、日期牌、船名横幅 alpha=0。**不要把随时间变化的数值烘进 HD 底图。**
- 海上场景复用港口那套运行时引导；FRAMES 标 `low_optional = true`（`assets/original/FRAMES/` 目前为空，靠 HD 目录自举）。海上引导校验同港口：无有效窗口、非内景、连续 8 帧校验和一致、调色板颜色数 ≥14；引导完成后跳过文字/数字格区域。
- 航海场景直贴路径跳过了原本依赖 `art.low` 的指针像素登记，使 `pointer_overlay_mask` 恒为 0、指针在高清底图内完全不可见。修复方式是新增懒参考图（`ScenePictureArt` 里的 `direct_reference` 缓冲）：指针框内与参考色差 >120 的格子登记为指针候选，框外每帧刷新参考色。**不得复用**原登记路径。
- 建筑内景的遮挡判定要排除覆盖探测区的面板；只有连续 3 帧确实无法识别才算离开建筑。
- 战斗场景**已搁置**，优先级让位给主界面（标题/主菜单的新游戏/继续/设定）。
- 主菜单检测不再用 MAINMENU 参考图，直接检测"開始新航海"文字格。
- `SHOP` 目录支持已移除，内景统一到 `SCENES`。百分比管线代码已完全删除。
- 港口主界面 HD 用 `FRAMES/port.png`，在港口与建筑场景都生效。

### 14.9 已被证伪的假设（不要重试）

| 假设/方案 | 结论 |
| --- | --- |
| 图像识别鼠标位置 | 否决：精度低、依赖参考图、覆盖不全 |
| 放宽窗口登记门槛 / 累积写入 / 尺寸稳定判定，适配人物属性面板 | 否决：无法解决展开收起时的低清残留 |
| 用 `art.high` 合成 `art.low` 当港口参考图 | 否决：颜色空间非线性对应，`belongs()` 失效 |
| 让指针压住的点线格从记忆颜色自绘（含 `screen_ink` / `stipple_phase` 变体） | 已回退：把记忆格画到了不属于它的画面，港口地图残留 |
| 2.PAT 不是中文字库 | 错误结论，见 §14.6 |
| 对话框遮挡用颜色比例法 | 禁用，见 §14.4 |
| 遮挡跳过阈值放宽到 2/3 | 禁止，右侧信息列表会鬼影 |
| 面板繁体美术字平滑放大 / 双线性重采样 / 逐像素写回 | 已全部废弃 |
| 逐格守卫与熔断、整屏底图 RGB 亮度拟合 | 已完全移除 |
| `rect_is_overlay` / `RECTKEEP` 步骤 | 已撤销 |
| 港口地图整体高清化 | 已搁置，见 §11.1 |
| 建筑内景用 RGB 逐像素 ≥85% 匹配 | 废弃：约 85% 亮度才触发，会先露一帧低清；改用调色板颜色分组 |
| 用样式扫描的"纸面矩形"当资料框矩形 | 否决：样式扫描只认"成片 + 亮度足够"，地图平涂色块全部命中，实测给出 `88,79 526x225`，把对话框左侧 150 像素的地图整条钉成 4 倍低清。资料框矩形必须由"同色连续 ≥8 + 覆盖物纸色 + 与参考底图不同"的纸面扫描给出，见 §9.6 |
| 资料框恢复范围取整个常量矩形 | 否决：开合动画期间纸面远小于矩形，还没被纸面盖住的底图会提前退回原像素；恢复范围要跟随当前纸面 |
| 用"本帧纸面矩形"或"粘滞纸面矩形"否决底图记账 | 否决：开合动画是逐条横带，矩形是纸带的包围盒，会把夹在纸带之间、已经露出底图的格子当成纸面，导致展开时中间一块提前变低清、关闭后延迟零点几秒才恢复。否决必须逐格（`profile_paper_mask`），矩形只能用于恢复范围与装饰外框保护 |
| 候选窗口和已登记窗口共用一张掩码 | 否决：候选矩形会连带否决"这格仍是底图"的记账，未登记的动画中间态、指针轨迹都会在恢复阶段被整块退回低清；两者必须分开，见 §9.6 |
| 给是/否框的 claim 外扩 6px（依赖上一帧匹配位置） | 只让环圈"延迟出现"，没消除：环带的失败点在 `belongs()` 的颜色统计，不在 claim 范围 |
| 用是/否素材的 7 种颜色在框外环带做精确匹配 | 更严重：框与底图共用同一套调色板（奶油、橙、红都与底图 UI 同色），把框附近正常底图一起判成框；已撤销。环带必须用与调色板无关的判据（见 §10.3） |
| 关闭后的窗口记录靠"纸色占比"续命 / keep-hidden 无限保留 | 否决：地图米黄与纸色相近，会让记录永生，`window_restore_pixels` 每帧把该矩形写回 4 倍原像素（偶发且永不消失的低清矩形）；见 §9.3.1 |

### 14.10 性能与调试纪律

- 舰船图匹配若每帧对每个船种做全量 128×96 像素比较会有性能瓶颈，必须加指纹或抽样预门控，单帧 <1ms 才能上线。
- 重度诊断日志 + 每帧截图导出会带来明显卡顿，问题定位完成后**必须关闭全部诊断输出与调试截图**。
- 所有废弃诊断、调试日志、临时配置项、诊断启动脚本和日志产物，验证完成后都要**彻底删除**。
- 开发与测试期间不要反复无必要地重启游戏，浪费时间且无助于定位问题。
- 文档里的路径一律用当前项目根路径，不要写历史路径（如 `D:\OldGames\大航海时代2\hd\`）。

### 14.11 素材采集的现实约束

- 游戏内舰船图这类整块美术不走 blitter 文字路径，无法靠 blit 来源识别，必须用像素内容匹配。
- 舰船资源不在任何可直接读取的资源文件（CHAR / KAO / PORTCHIP / 各类 DAT）里，运行时解包缓冲区也无法直接提取，**无法批量自动生成全部船种素材**，只能逐个手动采集低清参考图。
- 船只命名规范：`ship-XX_lowres.png` / `ship-XX_hd.png`（不是 `_low`）；低清 128×96 原生，高清 512×384；低清必须与运行时像素完全一致；文字/数字格背景用原调色板平涂，文字不烘进 HD；alpha：中央动态窗口与文字格 = 0，装饰边框 = 255；匹配失败时整图回退，不做局部绘制，日志限流。同一对素材会自动命中船只信息面板与造船厂界面两处。
- 建筑内景的绘制代码位于动态加载的 02CE 段，不走通用 blitter 入口，使用逐字节平面 VRAM 写入，**无法用固定 CS:IP 签名定位**。内景素材整体解包进 4AE4 段缓冲区，DS:SI 缓冲区偏移可作为稳定识别键。
- 新游戏选人背景复用 FRAMES 整屏加载方式，新增 NEWGAME 场景目录；HD 尺寸必须是 4× 的 2560×1600；`text_yield = false` 以保留运行时角色名的 HD 字形。

---

## 15. 已知限制与后续方向

### 15.1 素材缺口（当前最容易见效的方向）

| 缺口 | 现状 | 影响 |
| --- | --- | --- |
| 主菜单 / 标题画面整屏插画 | 无参考图 | 主菜单只有 4× 放大 + 简体文字层，无插画 |
| `assets/original/FRAMES/` 为空 | 靠 `low_optional = true` 从 hd 目录自举 | 能跑，但丢失了低清基线的对照能力 |
| 战斗场景 | 已搁置 | 战斗画面仍是低清 |
| 港口地图 | 已搁置 | 港口背景仍是低清 |

> 船只素材缺口已于 2026-12-09 补齐：`hd/SHIPS/` 25 张同名 512×384 RGBA（alpha=255），母版备份在 `refs/ship-hd-source-14x/`。见 §5.4。

### 15.2 代码侧待清理

- `sea2_hd_sprite_dump` 配置键零引用（§11.2）：删键或恢复实现。
- `assets/hd/KAO/items/`（43）与 `assets/hd/KAO/discoveries/`（85）共 128 张图引擎永不加载（§11.6）。
- `sea2hd/tools/kao48_repaint.py` 未接入运行时（§11.3）。
- PORTMAP 约 20 个函数 + 常量群编译进二进制但永不执行（§11.1）。
- 部署根有大量 `.bak` 文件与诊断 `.txt` / `.log` 转储（§13.4），按 §14.10 的纪律应清掉。
- `ASCIISKIP` / `ASCIICNT` 探针（§6.3，`ascii_skip_trace`）是定位读档界面数字掉低清时加的临时取证，问题已修复；与窗口识别埋点一并保留，清理时同批处理。
- `LOWRES` / `LOWRESB` / `BELFAIL` / `PANELDIAG` / `INTDIAG` / `REST` / `RESTB` / `RESTPIX` / `RESTD` 与 `frame_writes_seen` 快照（§9.3.2）是定位建筑内菜单收起残影、退出建筑转场闪烁时加的临时取证，问题定案后同批回收。

### 15.3 未修完的已知缺陷

- 是/否框雕刻纹边框 + 指针同时压住数字时，数字偶发退回低清（§11.1 遗留）。
- 船只 HD 图层没有独立绘制顺序：船只信息面板或造船厂界面打开对话框时，会出现面板花纹透进对话框的穿透问题。根因是游戏大块填充不走 `paging.h` 钩子、直接写 VGA 帧缓冲，需要把记账逻辑迁到 `vga_memory.cpp`。
- 港口与建筑场景的 HD 替换时机不同（港口在场景黑屏后立即画，建筑晚 18 帧）—— 这是游戏自身的 blit 时机，HD 侧无法修改，不是缺陷。

### 15.4 尚未解决的取证问题

| # | 问题 | 状态 |
| --- | --- | --- |
| 1 | 中文版 5 条重编码记录（GRAPH 0/2/3/62、ENDGRP 58）解不开 | `MAIN.EXE` 存在第三套解码路径；下一步用 Ghidra 反汇编读调用点（`0x61b8` 标准 / `0x61cc` 变体 / 未知第三包装）。暂用 `original-en` 英文替代图 |
| 2 | GRAPH 调色板 `UW2_DOSBOX_PALETTE` 中文版一致性未验证；EVENT 调色板 6 张待逐张核对；`DATA1` 其余 15 条（23040 / 4320 / 12288 / 28406 / 32117 字节等）用途未明 | 待查 |
| 3 | 字形：6 个段边界各 ±1 条不确定；1.PAT 记录 6085 用途未定；记录 0–683 未映射；「知力→知证」缺 `look=3508` 日志证据 | 定稿脚本与数据在 `%TEMP%\sea2_exp\`（`record_map4.tsv`、`finalize_map.py`、`cross.py`、`gen_glyph_map.py`、`gen_glyph_atlas.py`），**临时目录，需长期保留则移出** |
| 4 | 数字与半角 ASCII 未 HD 化（2.PAT 不含半角字形） | 见 §6.3 |
| 5 | KAO48（48×48）、PORTCHIP、港口侧栏固定标签未实现 | **不得对外宣称已支持**；内景剩记录 13、16 两张（P0） |
| 6 | PORTMAP 真实 256 色调色板未定位（预览是灰度索引）；`OPGRAPH.LZW` FAT 后 29659 字节性质未定 | 随 PORTMAP 搁置 |
| 7 | 港号 ≥ `0x14` 对照表缺失；存档摘要 byte13 含义未定 | 见 §16.1 |
| 8 | GRAPH 管线目前只给 graph-001 配了高清图；同一落点两张尺寸接近的图如何区分未实测 | 见 §10.1 |
| 9 | 2026-11-17 交接文档里的诊断装置清理清单（`paging.h` 写钩子、`sea2_hd_write_trace`、`_dump-blit-events.bat` 等）是否已全部移除 | 待核一遍 |

### 15.5 字形定稿方法（备查）

- 记录号并非严格线性：684–2095 偏移 d=0；2096–2519 d=+1；2520–4396 d=0；4397–4784 d=−1；4785–5312 d=0；5313–5499 d=−1；5500–5582 d=0；5583–5729 d=−1；5730–6084 d=0。公式 `big5_char = big5_level1[(record - 684) + d(record)]`
- 定稿三步：① simsun/msjh 14–18px 小字号渲染 + 9 向 ±1px 平移取最大 IoU → `score3_S.npy`（5401×5 float32）；② DP 分段（转移惩罚 λ=1/2/4/8/16 结果一致）；③ 21 条居中滑窗过零点定界（`cross.py`）
- 旧表 `record_map3.tsv` → 新表 `record_map4.tsv` 修正 **723 条**（722 改 + 1 新增），即"请/诸"错字的来源
- 简繁转换用 `zhconv` 转 zh-cn，须经可渲染性校验（simsun 52px `textbbox > 0`）否则回退繁体
- `sea2_glyph_map.h` 105969 字节，`FirstRecord = 684`、`RecordCount = 5401`

---

## 16. 历史时间线

按笔记文件名与内容整理。所有笔记已并入本文并删除，下表保留脉络以便追溯。

| 日期 | 事件 | 归宿 |
| --- | --- | --- |
| 2026-11-06 | 字形分析定稿。当日把原计划（320×200、1280×800、多文件 `hd_*.cpp`）校正为 **640×480 单文件 `src/misc/sea2_hd.cpp`**；方案 A（坐标缓存）被否 → 采用**方案 B（每帧重识别）** | §4、§6 |
| 2026-11-08 | 补充解包（`koukai2-extra-assets-2026-11-08`）；2.PAT 推翻"16×16 / 32 字节"旧结论 | §5、§6.1、§12.5 |
| 2026-11-09 | 存档港口定位验证完成（`koukai2-save-port-locating`） | §16.1 |
| 2026-11-11 | 项目从 `D:\OldGames\大航海时代2\hd\` 迁移到 `D:\OldGames\Sea2HD\`，`hd\runtime-game` 改名 `sea2` | §2 |
| 2026-11-13 | **PORTMAP HD 停用**，只注释掉 3 处调用 | §11.1 |
| 2026-11-14 / 15 | ASCII 高清生效；11-15 修复数字穿透（四项：`open_counts ≥2`、删 `colour_only`、笔画色须匹配面板墨色、`frame_rebuild` 标志） | §6.3、§14.4 |
| 2026-11-16 | 解包 1304 张（`koukai2-graphics-extraction-2026-11-16`）；HD 替换方案定稿（`koukai2-hd-replacement-plan-2026-11-16`）。当日决策：界面框文字区 alpha=0 挖空交给字形管线、全屏图直接 4×、**P1 界面框优先**；落地 `SceneFolders` / `draw_frame_picture()` | §5、§8 |
| 2026-11-17 | 对话框遮挡诊断交接（`koukai2-dialog-occlusion-diagnosis-handoff-2026-11-17`）+ 方案（`koukai2-dialog-occlusion-plan-2026-11-16`），写痕迹钩子一度是悬案 | §9、§14.4 |
| 2026-11-21 | GRAPH 管线与遮挡判定改造（`koukai2-graph-pipeline-2026-11-21`，仅存于 `dosbox-staging-src`） | §10.1、§10.2 |
| 之后 | 逐格遮挡 → 几何次序遮挡、窗口注册表、显式批次号、指针独立层、场景门控与分场景绘制相继落地 | §8、§9 |
| 之后 | 面板标签放大、百分比管线、逐格守卫熔断、RGB 亮度拟合陆续废弃或移除 | §14.9 |
| 2026-12-08 | **文档归并**：16 份笔记全部并入本文，笔记目录清空，`sea2_hd.cpp:13558` 的注释改指本文 | 本文 |
| 2026-12-09 | 修复选人画面悬停头像掉高清：`window_restore_pixels` 在写追踪累积包围盒内按“与底图不同”整块还原，而 NEWGAME 参考图的六个头像框是黑的，导致头像本体与装饰框一起退回 4× 原像素。现对场景头像的“本体 + 装饰外框”逐像素保留高清，只还原真正被指针/对话框画过的像素 | §14.8 |
| 2026-12-12 | 修复选人画面资料框开合：窗口形状匹配改块级掩码 IoU；候选掩码与已登记窗口分离（候选不再否决底图记账）；资料框矩形改由纸面扫描逐帧给出（样式扫描会把地图平涂块当成纸面）；纸面 2px / 恢复 16px / 取消装饰外框保护 18px 三层固定嵌套，恢复范围跟随当前纸面，消除展开中底图提前变低清、展开后左右竖条闪烁、左侧多余低清块 | §9.6 |
| 2026-12-12 | 资料框否决底图记账改用逐格纸面掩码 `profile_paper_mask`：包围盒会把夹在两条纸带之间、已经露出底图的格子也算成纸面，表现为展开时中间一块提前变低清、关闭后残留零点几秒；粘滞矩形此后只服务恢复范围与装饰外框保护 | §9.6 |
| 2026-12-14 | 修复资料框头像穿透与低清：`window_restore_pixels` 的立绘保护改为只认本帧 `painted_last`（每帧清零、实际绘制后置位），并把保护范围从六固定框扩到所有 KAO64 立绘本体（`covered == 0`）；六固定框装饰外框在资料框 / 真实窗口覆盖处不再保留高清，消除外框穿透对话框、对话框头像被恢复成 4× 的两个问题 | §14.8 |
| 2026-12-15 | 修复点击头像后、资料框展开前右下角出现的窄原图条：`ProfileDialogSkipGuard` 由 18 改为 8。18px 的"取消外框保护"矩形大于 16px 的恢复范围，资料框展开时纸面还没扫到最右头像，外框先被压成 4× 且落在恢复范围之外。现抑制范围 8px 完整落在恢复 16px 内 | §9.6、§14.8 |
| 2026-12-15 | 撤销"资料框中部低清条 = 软件指针写入累积块"的修复（`SEA2_HD_SetCursorPainting`、选人画面小累积块过滤）并还原部署。实机复验无效，定位错误。`ProfileDialogSkipGuard = 8` 保留；中部窄条根因待重新定位 | §9.6 |
| 2026-12-16 | 定位并修复资料框展开期间的低清横带（此前悬置的"中部窄条"）：纸面掩码整行填充把同一行里被立绘/地图断开的断口也标成纸面，这些格子因 `in_profile_dialog` 为真不登记 `frame_map_keep`、恢复范围又不含它们，位置固定地保留 4× 原像素；改为按段标记，只填 `row_segments` 里的达标段（保留行累计 ≥12 格门槛） | §9.6 |
| 2026-12-16 | 修复码头主菜单（`graph-009` 内景，菜单框约 75×97）穿透并引入分场景 `WindowProfile`：建筑档放宽小窗口面积门与样式扫描窄纸面识别（辅以更硬的纸色/边框证据、窄块外扩 9px 包边框），默认档数值不变；所有识别函数统一读取当前 profile，不再散落 `scene_in_building` 阈值分支。同时撤掉事务所 `graph-012` 整体跳过 `draw_port_picture()` 的特例 | §9.3 |
| 2026-12-17 | 码头菜单形状识别收敛：外框定位改为直接搜索多色实心条纹“边框带”（不再依赖左右竖边扩展，解决高亮条/光标重绘下窗口被截短）；`window_border_shape_ok()` 四边增加多色实心条纹带校验，拒绝二层界面中右侧面板重绘产生的 `477,101 157x237`、`480,200 152x144` 等假窗口；`window_restore_pixels()` 纸面补色按行主色判断，只对纸色主色行补洞，修复选中反色黑底行残影/穿透；`sea2_trace_event()` 批量刷盘并节流重复几何日志，缓解建筑内卡顿 | §9.3 |
| 2026-12-21 | 修复是/否框压资料框时周边一圈高清穿透：环带救底图的关系位判据对资料框纸面/装饰外框等均匀色覆盖物恒为 (true, true)，参考底图同关系位像素过半，覆盖物像素被过半误放行并经 `frame_map_keep` 保留高清；`ring_base` 增加资料框外框固定矩形排除（`inside_profile_outer_frame`），并清理 `RINGCROW`/`RINGSKIP` 临时探针 | §10.3 |
| 2026-12-21 | 修复港口建筑内鼠标悬停时右侧高清面板沿扫过路径回退低清：建筑内指针由 DOS 鼠标驱动绘制（`draw_cursor()` 旧位置恢复背景 + `INT10_PutPixel` 新位置画箭头），写入落进 `vga_write_accum`；鼠标持续移动时 accum 滞留至 16 批，停下后冻结在拖尾上，force_low 扫描把扫过路径全部标记回退。现加入与 accum 生命周期对齐的指针拖尾排除环（每批合并记录指针位置，flush / 换场景 / 模式重置同清，force_low 扫描排除环内指针框并集），取代覆盖不足的"当前 ∪ 上一帧"排除；同步修正 §9.4 指针绘制方表述 | §9.3、§9.4 |
| 2026-12-21 | 修复建筑内鼠标悬停右侧面板数字时回退低清：DOS 驱动（或游戏自绘）画进帧缓冲的箭头压在数字格上，干扰 `ascii_cell_visible_matches` 逐像素判定把吻合度压到阈值以下 → `reason=4` 停画。现 `reason=4` 只在 `!covered` 时置位（与循环一"指针下失败说明不了什么"、`reason=5` 指针豁免一致）；判定仍照常调用保留高亮行墨/纸互换副作用；箭头由 `draw_pointer_overlay` 最高层贴回不会丢 | §6.3 |
| 2026-12-22 | 撤销 `ASCIIPTR` 对建筑内数字悬停"高清+原图叠加"的取证裁决：26414 行 trace、1460 条覆盖格事件（F375-F934，11 个数字格）曾裁决框内异色像素全部为箭头本体，但探针只按颜色分类源像素，把数字自身的墨/纸色像素（strict 类）当"干净"放行，没有度量登记/贴回管线本身；用户实机复验症状仍在，定位错误。`reason=4` 豁免评估后保留（症状真实、与 reason=5/循环一原则一致、不触发时零副作用） | §6.3 |
| 2026-12-22 | 修复建筑内数字悬停时 HD 数字上叠加原图像素：`OVLP`/`OVLPK` 取证（669 条格事件，reg>0 的 300 条全部 cov=1；被登记像素只有数字的墨/纸色 f3e3d2/000000）证实面板路径 `map_belongs` 判据把数字自身像素误登记为"箭头本体"，合成末尾 `draw_pointer_overlay` 再按 4× 盖回 HD 数字上；整格画定后 `clear_pointer_notes` 撤销该格矩形内登记（与 GRAPH 层 `12647` / 是/否框 `13135` 同一套做法）。OVLP/OVLPK 临时探针移除，部署正式构建；用户实机复验通过 | §6.3 |
| 2026-12-22 | 修复码头建筑内开二级菜单后一级菜单文字残留（鼠标不动一直残留、移开才消失）：一级菜单格被二级菜单整格改写（trace：F1267 起 `rows=0`、`PART fail=17`，`PARTFOREIGN` 见二级菜单墨色像素），点击后鼠标未动、`pointer_reaches` 对六格为真 → 豁免标记 `pointer_hidden`（misses 不累加、`verified` 恒真）；二级菜单列 x=240 与一级菜单行同高，dx=256/288 被 `LineEvidenceRadius=400` 借作行证据，把旧字每帧重贴。现半径收紧为 160（指针至多盖相邻一两格，最近活邻居 ≤2 倍字距；ca75812 合法场景最近邻居 ≤1 倍字距，裕量两倍），跨界面同高格不再被当证据 | §6.2 |
| 2026-12-27 | 修复建筑内菜单收起后暗色残影与退出建筑转场低清闪烁：形状核验（四边雕刻纹）首个失败帧即置 `shape_failed` 并排除出 force_low、立刻登记保高清掩码（30 帧、第 2 层掩码内非 forced 跳过写回、换场景整体丢弃）；内景 miss 期间盖 `scene_exit_hd_force_frame` 转场章，第 1 层掩码区无条件画高清盖过失配窗口；港口整屏框体登记 `frame_map_keep` 时并行登记 `frame_hd_art`，保住强制写回后的高清面板标签；加 LOWRES/BELFAIL/PANELDIAG/INTDIAG/REST*/RESTD 临时诊断 | §9.3.2、§15.2 |

### 16.1 存档结构（`sea2\KOUKAI2.DAT`）

摘要表在 `0x00`–`0x96`（1 字节头 + 10 × 15 字节槽摘要），槽起点 `0x97 + 0x8074 * (k-1)`，总长 328991 精确闭合。**港号 = 槽起点 + 0x0A**（早期误记为 `0x94` / `+0x0D`，但绝对地址不变）。摘要 byte12 与槽内字段全等，日期是 11 字节 ASCII `DD/ MM/YYYY`（月 3 位右对齐）。人物表起点 `0x6A9` = 槽起点 + `0x612`。

港号表：`0x00` 里斯本 … `0x13` 加夫萨，`0xFF` = 跟随主角（来源：韩国博客"대항해시대2 인물 에디트 방법"）；≥ `0x14` 的对照尚未取得。PORTMAP 索引与港号一对一，第 101 条（索引 100）是遗留。配准证据：同一 atlas 组内主背景瓦片号一致（atlas0→63、1→40、2→38、3→41）。

### 16.2 上游基线

Mod 建立在 DOSBox Staging 0.83 之上。构建入口有两套，改 `src/misc/` 下的文件时要同时确认：

- CMake：`dosbox-staging-src/src/misc/CMakeLists.txt:19`
- Meson：`dosbox-staging-src/src/misc/meson.build:27`

`dosbox-staging-src/README.md` 是上游文档，与本项目无关。
