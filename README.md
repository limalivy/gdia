# GDIA —— Grim Dawn 装备助手（注入 + D3D11 自绘，无需管理员权限）

借鉴 [iagd](https://github.com/marius00/iagd) 的思路，但不依赖外部客户端：
**注入一个 DLL 到游戏进程**，用 inline hook 截住"物品被放进共享仓库"的动作，
把装备序列化成文件存到本地；面板用 **ImGui 直接画在游戏画面里**，点一下就能把装备塞回仓库。

```
把装备拖进共享仓库最后一页  →  物品从游戏消失、存进 %LOCALAPPDATA%\GDIA
面板列出已存装备            →  点「取回」  →  物品回到仓库
```

**全程不需要管理员权限**（已实测：GD/Steam/本会话都是 Medium 完整性级别，注入无 UAC）。

![面板实机截图](shots/final-000450.png)

*上图为实机画面：中文面板叠在游戏上，`已取回 1 件` 就是下面那次跨会话取回的结果。*

---

## 项目目录

直接打开 **`G:\workspace\aigdn\gdia`** 作为项目；Git 仓库、`AGENTS.md` 和构建入口均位于该目录。

| 目录 / 文件 | 用途 |
|---|---|
| `src/`、`tests/`、`tools/` | 产品源码、离线测试、维护工具 |
| `build.ps1`、`run.ps1` | 构建、手动注入入口 |
| `docs/`、`DESIGN.md` | 格式与维护文档、架构设计 |
| `third_party/` | 产品依赖 |
| `research/` | 原工作区的逆向工具、报告、导出表和旧 overlay 示例 |
| `_restore/` | 本地游戏存档与 GDIA 备份、会话与调试记录 |

迁移说明见 [项目结构](docs/project-layout.md)，逆向资料索引见 [research/README.md](research/README.md)。

## 当前状态（全部为本机实测）

| 能力 | 状态 | 证据 |
|---|---|---|
| 符号解析（修饰名，无特征码） | ✅ | `symbols ok: replica=… create=… addAtPoint=… transfer=…` |
| inline hook（MinHook） | ✅ | `MH_EnableHook AddItem=0 AddItemDrop=0 Update=0 SetTransferOpen=0` |
| 捕获放进仓库的物品 | ✅ | `CAPTURE id=1 … base=records/items/gearweapons/melee2h/a12_sword2h001.dbr` |
| replica 字段级落盘 | ✅ | `items.gsv` 一块 2048 B（1200 件 2.34 MB，格式见 `docs/store-format.md`）；启动自检 `[自检] items.gsv 追加/读回/删除：一致=1 删除=1` |
| 面板渲染（D3D11 + 中文） | ✅ | `OVERLAY ready（中文 字体）`，见 `shots/panel-233728.png` |
| 鼠标交互（WndProc 子类化） | ✅ | `OVERLAY 输入已接管 hwnd=…` |
| 物品放回仓库 | ✅ | `INSERT[1/4]…[4/4] AddItem -> 1` → `INSERT ok` |
| **跨会话持久化** | ✅ | 进程 A 00:02:02 捕获落盘 → 进程 B 00:04:20 `已载入 1 件` → `[自检] 写=1 读=1 一致=1` → `INSERT ok id=1` |
| **名称/属性文字（跟随游戏语言）** | ✅ | `display-text: vtable 槽位 = 139` → `生成 41 行`：`带电· 崇高的 弯刀 ·鲜血` / `69-113 物理伤害` / `需要玩家等级：90` |
| **图标（读游戏资源包）** | ✅ | `ARC 已打开 …Items.arc（6894 个条目）` → `ARC 取图 gearweapons/swords1h/bitmaps/a11_sword001.tex -> 32x96 fmt=87 srv=…`，面板显示真实剑图标 |
| **搜索 / 过滤** | ✅ | 搜索框输入 `a12` → `匹配 1 / 2`，列表与详情同步切换 |
| 免管理员 | ✅ | 注入成功且无 UAC 提示 |

## 名称/文字为什么不用维护语言表

我们**不解析、不翻译任何文本**。捕获时调用游戏自己的虚函数
`GetUIDisplayText(character, &vector<GameTextLine>, true)`，游戏按当前语言生成：
名称行（含稀有度配色标记 `^y`）、伤害类型、需求等级、词缀数值全在里面。

- 槽位**不硬编码**：拿活着的物品对象去它自己的 vtable 里，匹配 19 个 `GetUIDisplayText`
  导出实现之一的地址 —— 游戏改版只要导出名还在就继续工作；
- 文本里内嵌的 `^X` 颜色标记在显示前被剥掉，整行颜色由 `textClass`（稀有度）决定；
- 文本在**捕获时**生成并存盘（v3 格式），所以之后换语言不会追溯改旧条目。

## 图标：直接读游戏的资源包（和 iagd 一样）

`Item::GetBitmap()` 走不通（菜单下 `CreateItem` 造出的物品记录未绑定，`GetBitmap`/`GetBitmapName` 都是空），
于是改成 **自己解析游戏的 `.arc` 资源包**，这也正是 iagd 的做法（`Parser/Arc/` 那套）：

```
resources\Items.arc   485MB / 6894 个条目
  header 28B(7×int) → 文件块表(12B×rec_num) → 名字表 → TOC(44B×num_files)
  TOC{offset,len_comp,len_decomp,num_parts,index}，数据块 6823/6894 是 LZ4 block 压缩
  ↓ LZ4 block 解压
  .tex = 12 字节 GD 头 + "DDSR" + 124 字节标准 DDS 头 + 像素
  ↓ 识别 DXGI 格式（B8G8R8A8 / DXT1 / DXT3 / DXT5）
  D3D11 纹理 → ImGui::Image（按原始长宽比缩放，图标多为 32×64 / 32×96）
```

**贴图名从哪来（关键）**：`GetBitmapName` / `GetBitmap` 都是**按类覆盖的虚函数**，
不能直接调 `Item` 基类那份（对装备返回空）；要拿活对象的 vtable 槽位调用。
槽位由 `game/symbols.cpp` 用各类导出实现的地址在运行时匹配（`bitmapNameSlot` / `bitmapSlot`），
游戏更新后只要导出名还在就继续工作。运行中确实拿不到的（例如菜单下刚 `CreateItem`、还没绑定资源的物品），
再退回下面的离线 ARZ 方案。按路径猜也不行（`a12_sword001.dbr` 在包里根本没有 `a12` 贴图）。

所以改成解析 **`database.arz` 及其资料片库**，直接读每条 DBR 记录的 `bitmap` 字段：

```
database\database.arz          base
gdx<数字>\database\*.arz       资料片库（gdx1/gdx2/gdx3…，目录动态扫描，不写死）
  ARZ v3 头 24B → 记录表(u32名字索引 + 变长类型串 + offset/compSize/uncompSize + 8B)
  → 字符串表 → 记录体 LZ4 解压
  → 字段组流 {short type, short numEntries, u32 字段名, values[]}，type 2 = 字符串
  → 找到 name=="bitmap" 的值
```

实测三件都拿到了正确的名字：

| record | bitmap 字段 | 实际所在包 | 尺寸 |
|---|---|---|---|
| `a12_sword001.dbr` | `items/gearweapons/swords1h/bitmaps/a12_sword001.tex` | gdx1\resources\Items.arc | 32×96 |
| `b001f_sword.dbr` | `items/gearweapons/swords1h/bitmaps/b001_sword.tex` | resources\Items.arc | 32×96 |
| `a12_axe2h001.dbr` | `items/gearweapons/melee2h/bitmaps/a12_axe2h001.tex` | gdx1\resources\Items.arc | 64×96 |

注意贴图名以 `items/` 开头，而 `.arc` 内的名字没有这个前缀，解析时会自动剥离；
**基础和资料片的资源包都要扫**（DLC 覆盖基础包）；资料片按游戏根下 `gdx<数字>` 目录动态发现、
编号升序加载，以后新增 `gdx4` 不用改代码。本机当前三个资料片共 13254 个条目、82744 条 DBR 记录。

这套离线兜底覆盖所有库存物品（包括运行中没抓到贴图的），注入后第一帧就能补图；
运行中捕获的物品优先用游戏自己的贴图，离线再按 `baseRecord` 的 `bitmap` 字段兜底。

**镶嵌物小图**（装备右下角那块）不在物品贴图里，游戏是单独画的：
装备对象通过 `ItemEquipment::GetRelic()` 拿到镶嵌物 `ItemRelic`，
`ItemRelic::GetBitmap()` 在完整时返回 `relicBitmap`、碎片时返回 `shardBitmap`。
GDIA 的副本里已经存了 `materiaRecord`，所以离线按它查 ARZ 的 `relicBitmap`
（没有就 `shardBitmap`），从 Items.arc 解出后单独存一份 `icons\<id>.ovl`，
面板画在图标右下角（约格子 30%，与游戏截图实测的 64px 格子约 19px 一致）。
注意 `GetUIBitmapOverlay` **不是**这块图：它加载的是 `itemOverlayBitmap` /
`itemOverlayBitmapPartial`（默认 `PartialRelicOverlay.tex`）状态标记。

图标解出后会存一份 `icons\<id>.icon`（格式+宽高+像素），下次启动直接读文件，不再解包。
镶嵌物小图同理存 `icons\<id>.ovl`；取回时两个文件一起删。
没有图标时面板画一个稀有度色方块占位。

## 搜索 / 过滤

对齐 iagd 的查找体验：

- **搜索框**：同时匹配「游戏生成的显示名」「基础/前缀/后缀 record 路径」「每一行属性文本」
  —— 所以既能搜 `a12`、`sword`，也能搜 `闪电`、`灵巧`（属性行里的词）；
- **类型过滤**：全部 / 武器 / 护甲饰品 / 其他（按 record 路径判断，不依赖额外数据）；
- **匹配计数** + **清除**按钮；选中项在过滤后仍保持，不匹配时自动回退到最后一件。


## 快速使用

```powershell
cd G:\workspace\aigdn\gdia
.\build.ps1          # 需要 MinGW-w64 g++（路径可用 -Compiler 覆盖）
.\build.ps1 -Test    # 额外编译并运行 core 层离线单测（不需要游戏）
# 先启动 Grim Dawn 并进入角色，然后：
.\run.ps1
```

游戏里：

1. 打开**共享仓库**，切到**最后一页**（这就是"收货页"）；
2. 把要收起来的装备拖进去 —— 物品会从游戏里消失，面板计数 +1；
3. 在详情中点「取回」，列表立即显示 `[已取回]` 并禁用取回按钮；关闭面板并打开共享仓库后，物品回填到**倒数第二页起**（只有一页时就是这一页）；
4. `F8` 显示/隐藏面板。

在单人游戏的 `F8` 面板勾选「捡起装备时自动存入 GDIA」，可转存角色从地面成功拾取的装备。每次启动默认关闭。灵魂绑定装备和非装备物品按原版方式拾取。仓库取出、玩家交易和背包放不下的物品也按原版方式处理。手动收货同样保留共享仓库里的灵魂绑定装备和非装备物品。

地面转存先在本机写入装备恢复副本。如果上次转存中断，面板会提示「核对上次拾取」。根据 `gdia.log` 中的装备信息确认原件是否还在角色身上，再选择确认或撤销入库。

回填完成后，装备直接从列表中移除；尚未完成时一直保留 `[已取回]`，不能再次点击。仓库满时先整理空间，系统会继续回填；重启游戏后，未完成回填的装备恢复为可取回。固定装备的 `[已固定]` 始终放在最前面，长名称悬停可查看完整文本。

### 自动化冒烟（注入 + 面板开合 + 暂停）

```powershell
.\tools\e2e_smoke.ps1              # 没在跑就启动游戏，跑完保持运行
.\tools\e2e_smoke.ps1 -NoLaunch    # 只测已经在跑的游戏
```

断言链：`预检通过` → `钩子安装完成` → `OVERLAY ready` → `THREAD Present=… Update=…` → `世界已加载` → F8 打开并暂停 → ESC 收起并恢复 → 进程仍响应；失败时退出码非 0。主菜单/选人界面会跳过面板部分。

> ⚠️ **GD 在窗口失去焦点时会停止渲染和主循环**（CPU 直接掉到 0，`Present`/`Update` 都不再被调用）。
> 测试时一定先点一下游戏窗口让它在前台，否则面板不刷新、也不会有任何逻辑动作。

## Steam 启动自动注入（winmm 代理，免脚本）

在 `x64\` 放一个代理 `winmm.dll`：Steam 一启动游戏，Windows 加载器按「应用目录优先」把它带进进程，它再把 `%LOCALAPPDATA%\GDIA\GDIA.dll` 载入。之后从 Steam 点「开始游戏」即可，不用再跑脚本。

```powershell
.\tools\install_proxy.ps1            # 安装（写 x64\winmm.dll + %LOCALAPPDATA%\GDIA\GDIA.dll）
.\tools\install_proxy.ps1 -Status    # 看状态和日志
.\tools\install_proxy.ps1 -Uninstall # 卸载（只删这两个文件，物品数据保留）
```

启动后的时序（`%TEMP%\gdia.log` 可见）：

1. 进程启动 → `winmm.dll` 代理加载 → 载入 `GDIA.dll`；
2. **等进程启动满 15 秒**（见下）→ 解析符号 → 装钩子 → 建 overlay；
3. 第一帧在游戏自己的 swapchain 上画「GDIA 注入成功」提示（不建窗口、不抢焦点、不吃输入），6 秒后淡出；
4. 进游戏后按 `F8` 开面板。

### 为什么必须导出全部 180 个 winmm 函数

Steam 会往游戏进程里注入 `steamclient64.dll` / `gameoverlayrenderer64.dll`，它们**也按应用目录优先解析自己的 winmm 导入**。只导出游戏用到的 3 个计时函数时，`steamclient64.dll` 会因为「无法定位程序输入点 waveOutGetDevCapsW」加载失败，游戏随即退出（Steam 还会不停重试启动）。

所以 `src/proxy/winmm_exports.inc` 是**从 `System32\winmm.dll` 的导出表生成**的 180 个转发器，一个都不能少。转发是"首次调用时才去真 winmm 取地址"；真 winmm 加载失败只会让对应函数返回 0，不会拖垮游戏。

### 为什么初始化要等 15 秒

代理是在进程启动瞬间把 GDIA 带进来的，那会儿游戏还在初始化（Steam overlay 也在注入）。这个阶段建 D3D 假设备、改 swapchain vtable 会和它抢——实测游戏会在首帧前后崩，进程卡死、崩溃上报都弹不出来。等进程启动满 15 秒再初始化，就等价于"手动注入到已经跑起来的游戏"，实测连续启动稳定。

注意：15 秒是从**进程启动**算，不是从点「开始游戏」算。

### 版本闸门：预检不过就不启用

真正装钩子之前（进程启动 15 秒后）先做一次预检，任何一项不通过就**不装钩子、不建 overlay**，游戏照常玩：

1. **版本指纹**：`Game.dll` / `Engine.dll` 的文件大小 + PE 链接时间戳必须和已适配版本一致；
2. **必需符号**：`Game.dll` 的 13 个导出 + `Engine.dll` 的 3 个导出逐个 `GetProcAddress`，缺一个就放弃；
3. **地址自检**：地址必须落在对应模块、在可执行页、首字节不是 `0xCC`/`0x00`（防止指到填充或错位）；
4. **输入层**：`user32!PeekMessageA` / `GetAsyncKeyState` 能解析且地址合法；
5. **swapchain vtable**：槽位必须指向 `dxgi.dll` 才改。

游戏更新后：改 `game/symbols.cpp` 里的 `kKnownModules`（文件大小/PE 时间戳）和 `kSymbols`（符号表：模块/修饰名/回退 RVA/必需性/落点都在一行），重编译安装即可。预检失败时 `%TEMP%\gdia.log` 会写清楚是哪一项、期望值和实际值，例如：

```
预检失败：Game.dll 不是已适配版本（size 11385856，期望 11385856；stamp 0x6AC7F64B，期望 0x6AC7F64C）
预检失败 1 项（可选缺失 5）→ 不装钩子、不建 overlay，游戏不受影响
```

注意：`GDIA.dll` 仍会被代理 `LoadLibrary` 进来（代理本身不知道游戏版本），但预检不过时它什么都不做、直接退出初始化。

### 注意事项

- 只覆盖 **x64** 启动项（`x64\grim dawn.exe`）；Steam 里选 32 位版不会有面板。
- 代理是**新增文件**，不在 Steam 清单里，更新/校验都不会动它；想还原就删 `x64\winmm.dll`。
- 代理日志：`%TEMP%\gdia_proxy.log`（记录哪个进程、何时、加载了哪个 `GDIA.dll`）。

## 目录

```
gdia/
├─ DESIGN.md              设计文档：符号表、架构、分层、线程模型、踩坑记录、风险
├─ docs/steam-auto-inject.md  Steam 启动自动注入的方案与实测记录
├─ src/core/              纯函数与数据（item / text / query / panel_model / session / library）
├─ src/game/              游戏适配（api / replica / symbols / bridge / hooks）
├─ src/ui/                dxgi Present 钩子与输入法（overlay）+ ImGui 面板（panel）
├─ src/platform/          文件与资源（log / paths / store / icons / arc / arz）
├─ src/app/               入口与共享运行时状态（main / state）
├─ src/proxy/             winmm 代理（Steam 启动自动注入）+ 180 个导出转发
├─ src/gdia.h             共享声明（跨层接口 + 面板侧全局状态）
├─ tests/                 core 层离线单测（build.ps1 -Test）
├─ build.ps1              编译（MinGW + MinHook + ImGui，产出 GDIA.dll 和 winmm.dll）
├─ run.ps1                免提权注入（CreateRemoteThread + LoadLibraryW）
├─ tools/install_proxy.ps1  安装/卸载 winmm 代理
├─ third_party/imgui/     ImGui 1.90.9（core + dx11 + win32 后端）
└─ .build/minhook-1.3.3/  MinHook 1.3.3（MIT）
```

## 数据

```
%LOCALAPPDATA%\GDIA\
├─ items.gsv         装备本体：64 B 头 + N × 2048 B 定长块，每块独立 CRC32（格式见 docs/store-format.md）
├─ items.desc.db     描述缓存（SQLite）：名称/属性文本/level/bitmap，随便删，刷新缓存即重建
├─ icons\<id>.icon   图标：格式/宽高/行距 + 原始像素（来自游戏自己的纹理）
├─ icons\<id>.ovl    镶嵌物小图（右下角），格式同 .icon
├─ autotest.txt      存在时启用自动测试（忽略"仓库打开"门槛、自动取回第一件）
├─ icon_probe.txt    存在时用 CreateItem 造临时物品，验证 GetBitmap→SRV 真实路径
├─ refresh_test.txt  存在时进世界 6 秒后自动触发一次「刷新缓存」
├─ store_test.txt    存在时启动自检 items.gsv 的追加/读回/删除
└─ 日志：%TEMP%\gdia.log
```

> 旧版每件一个的 `items\<id>.gdi` 已弃用；用 `python tools\migrate_gdi.py` 一次性迁移，确认新库可用后再手动删目录。

### ⚠️ D3D 安全规则（踩过大坑，别退回去）

游戏加载角色 / 切分辨率 / 进出全屏时会**重建交换链**。早期版本只在 `g_rtv == nullptr` 时重建 RTV，
交换链换成新对象时它不为空 → 每帧往一块已销毁的后缓冲上画 → **GPU 状态被写坏，整屏花屏并扩散到桌面**
（必须 `Win+Ctrl+Shift+B` 重置显卡驱动才能恢复）。现在的四道保险：

1. 每帧比对 `swapchain->GetBuffer(0)` 的纹理指针，变了立刻重建 RTV；
2. 每帧查 `GetDeviceRemovedReason()`，设备一丢就 `g_disabled = true` **永久停手**；
3. 检查 `Present`/`Present1` 返回值，`DXGI_ERROR_DEVICE_REMOVED/RESET` 同样永久停手；
4. `ResizeBuffers` 钩子里把 RTV 和后缓冲引用一起释放。

`overlay/src/testhost.cpp` 能稳定复现这条路径（拉伸窗口 = 销毁并重建交换链），改动渲染代码后请先在那里回归。

`ItemReplicaInfo`（0x190）里含 10 个 MSVC `std::string`，`records/...` 长路径走堆指针，
**所以不能整块 memcpy 存盘**。本项目按字段序列化，回填时用自己 `malloc` 的 MSVC 兼容串重建；
结构体布局用 20 条 `static_assert(offsetof(...))` 编译期校验（与 GD 1.3.0.8 一致）。

## 用到的游戏 API（全部是 `Game.dll` 的导出修饰名）

| 用途 | 符号 |
|---|---|
| 拦截物品入仓 | `?AddItem@InventorySack@GAME@@QEAA_NAEBVVec2@2@PEAVItem@2@_N@Z` / `…_NPEAVItem@2@_N1@Z` |
| 取副本 | `?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z` |
| 造物品 | `?CreateItem@Item@GAME@@SAPEAV12@AEBUItemReplicaInfo@2@@Z` |
| 找空位 / 放入 | `?FindNextPosition@…` / `?AddItem@…@AEBVVec2@2@…` |
| 仓库页 | `?GetPlayerTransfer@GameEngine@…`（`vector<InventorySack*>`） |
| 状态 | `?Update@GameEngine@…`、`?SetTransferOpen@GameEngine@…`、`?GetMainPlayer@GameEngine@…` |

### 造出来的 `Item*` 只创建、不析构

`?CreateItem@Item@GAME@@…` 是静态工厂，把 replica 反序列化成一个**无归属**的物品对象（不挂在任何容器里，游戏不感知）。
它被两处用到：「取回」（随后 `FindNextPosition` + `AddItem` 送进共享仓库，那才是正式入档）和「刷新缓存」（只为拿一份新文本）。

**造出来的对象一律不释放**，理由：

- 游戏**没有导出单件销毁接口**，能用的只有虚表第 0 槽的 MSVC scalar deleting destructor —— 未公开的内部 ABI；
- 即便分配/释放恰好对称，也无法确认对象内部是否被游戏登记过（释放后留悬空引用 = 崩溃）；
- 崩一次就可能带坏存档，代价远大于这点内存。

**代价**（来自 `Game.dll` 反汇编：`0x180324120` 里按模板分两条路，先 `mov ecx, 0x1650` / `0xC68` 再调 `operator new`）：

| 部分 | 单件 | 1000 件 |
|---|---|---|
| `ItemEquipment`（装备用，`0x1650`） | 5,712 B | 5.6 MB |
| 对象内部的记录路径字符串（长路径走堆） | ≈ 200 B | 0.2 MB |
| 合计 | **≈ 5.9 KB** | **≈ 5.8 MB** |

刷一次 1200 件的库约 **6.9 MB**，只活在本进程里，退出游戏全部归还。
另外 `GetUIDisplayText` 填的那个 `vector<GameTextLine>` 也是我们持有、无法安全释放的（每次调用约 2.4 KB），按同一原则保留。

> 历史记录：曾实现过"虚表析构"版本，实机 3 轮共 3600 次 create + destroy 无异常；但"没崩"不等于安全，已按红线撤掉。

## 面板打开时暂停游戏世界（最终方案）

**问题的本质**：GD 的输入分布在很多地方（自己的 `DirectInput.dll` 走 `GetCursorPos`/`GetKeyState`，
`Game.dll` 走 `GetAsyncKeyState`，`Widget.dll`/`Engine.dll` 走 `PeekMessageA`），
逐个拦截既繁琐又容易漏（我们前后补了 5 个钩子仍会有边角情况）。

**最终做法**：面板打开时直接调用引擎自己的暂停接口，把世界冻结——和玩家按 ESC 打开菜单是同一个机制：

```cpp
Engine.dll
  ?PauseGameTime@GAME@@YAXXZ        // 暂停游戏时间
  ?UnpauseGameTime@GAME@@YAXXZ      // 恢复
  ?IsGameTimePaused@GAME@@YA_NXZ    // 查状态
```

- **默认静默**：注入后不弹面板，只有玩家按 `F8` 才打开（进入世界才允许，见下）；
- 面板打开 → `PauseGameTime()` **+ `SoundManager::Pause()`**：角色不动、世界停止推进、
  **音频同步暂停**、**不会触发自动存档**（避免存档数据冲突）；
- 面板打开期间 `UnpauseGameTime` / `SoundManager::UnPause` 都被 hook 拦下（切出切回、菜单等路径都恢复不了），
  同时每帧检查 `IsGameTimePaused()`，万一被恢复就立刻重新暂停；
- 面板关闭（`F8` 或点 X）→ `UnpauseGameTime()`；
- 如果游戏自己已经暂停（玩家按了 ESC 菜单），我们**只记录不接管**，关闭面板时也不会误恢复；
- **ESC 的行为**：面板打开时按 `ESC` = **收起面板**，而且这个 ESC 不会被游戏看到（不弹游戏菜单）；
  面板关闭时 `ESC` 完全交还给游戏（正常弹菜单）。实现上在 `PeekMessageA` 队列层和窗口过程、
  以及 `GetAsyncKeyState` 三处按"面板是否可见"分别拦截/放行。
- **硬约束：只有角色真正进入世界后，面板才可用**。主菜单 / 选人界面面板永远不会出现（`F8` 也不响应），
  退出世界时面板自动收起、暂停自动解除；
- **防抖**：世界状态要连续 30 帧（约 0.5s）才判定为"已进入"，暂停目标状态要稳定 600ms 才执行——
  否则加载过程中 `GetMainPlayer` 短暂非空会导致"加载到一半被暂停"，把加载卡死（实测过）。

实测：

```
[23:21:46] 面板关闭 → 恢复游戏时间
[23:21:52] 面板打开 → 已暂停游戏时间（角色停止、不会自动存档）
画面差分：面板关闭 1327（世界在动）/ 面板打开 0（完全冻结）
```

鼠标拦截仍然保留作为第二层（指针落在面板上时才屏蔽），但真正解决问题的是暂停。

> **钩子清理（review 后）**：早期为了拦鼠标试了 `GetCursorPos` / `GetKeyState` / `GetKeyboardState`，
> 现在已验证**不再需要**，全部移除：
> - `GetCursorPos` 最后只是 `return o_getCursorPos(pt)` 的空转（冻结光标的逻辑早已删掉，它会搞乱朝向）；
> - `GetKeyState` / `GetKeyboardState` 是 **23:00** 加的，加完后角色**仍然会移动**；真正修好的是 **23:20** 加的
>   `PauseGameTime` —— 说明这两个钩子从未成为关键路径。
>
> 保留的两个**有明确职责**：
> - `GetAsyncKeyState`：面板开着时把 **ESC** 返回 0（游戏 exe 与 Game.dll 都导入它，走轮询路径）；
> - `PeekMessageA`：队列层截 **ESC** 消息（Engine.dll 的消息泵），顺带吞面板上的鼠标消息。
>
> 这两个是"面板开着按 ESC → 收面板且不弹游戏菜单"的唯一实现路径，缺任一条都可能弹菜单。
> 另外暂停有 600ms 防抖，面板刚打开的空窗期里鼠标拦截仍在兜底。

## 文本颜色与字体（词缀颜色对齐游戏）

GD 的物品文本内嵌 `^X` 颜色码，例如 `^y士兵· ^l萨拉查的王者之剑 ^g·天神愤怒`：

| 码 | 含义 | 码 | 含义 |
|---|---|---|---|
| `^y` | 魔法词缀（黄） | `^g` | 稀有词缀（绿） |
| `^w` | 普通文字（白） | `^l` | 装备本名（浅蓝） |
| `^E` | 物理伤害（土黄） | `^C` | 闪电伤害（青） |
| `^F` | 活力伤害（暗红） | `^T` | 虚化伤害（紫蓝） |
| `^M` | 流血伤害（品红） | `^H` | 随机范围（灰） |
| `^S/^W` | 每秒攻击（银/白） | `^Y/^Z` | 需求（黄） |

实现要点：

- **大小写表示明暗**（大写更亮），`^n` 复位、`^-` 恢复上一段颜色（游戏里成对出现，如 `^E物理伤害^-`）；
- 详情区按码**逐段上色**（`drawGameText`），列表仍用稀有度单色（避免一行多色导致选中态看不清）；
- **字体必须用 `GetGlyphRangesChineseFull()`**：原来用 `ChineseSimplifiedCommon()`（约 2500 常用字），
  `幽`/`缚`/`·` 这类字缺字形会被 ImGui 画成 `?`——那不是颜色标志，是缺字，换完整范围即可。

## 查找功能（对齐 iagd 的可落地子集）

面板默认**铺满客户区**（面板打开时游戏已暂停，可放心全屏操作）。过滤维度对齐 iagd 的
`ItemSearchRequest` 中我们数据能支撑的部分：

| iagd 字段 | 我们的实现 |
|---|---|
| `Wildcard` | 关键词**空格分词，全部命中**（名称 / 词缀 / 记录路径 / 每一行属性文本） |
| `Rarity` | 普通/魔法/稀有/史诗/传奇 多选（取自名称行 `textClass`，全选=不过滤） |
| `Slot[]` | 类型下拉，**从 `baseRecord` 路径动态生成**（`swords1h`/`melee2h`/`chest`…），无维护表 |
| `Min/MaxLevel` | 等级区间 |
| `StatValueFilters` | 「属性含 X 且数值 ≥ N」：对该属性行的**首个整数**生效（语言无关，`196-599 物理伤害` → 196） |
| 排序 | 等级↓ / 名称 / 最近入库 |

未做（数据里没有）：宠物加成、授予技能、职业、套装、镶嵌孔 —— 这些需要解析 DBR 字段，属独立工作量。

**输入路径的两个坑（已修）**：
1. 游戏会在世界切换时把窗口过程换回去，所以键盘也从 `PeekMessageA` 队列钩子喂给 ImGui，而不是靠窗口过程；
2. 游戏窗口是 **ANSI 窗口类**，ImGui 后端对 `WM_CHAR` 会走 `char ch = (char)wParam` 把汉字截断成单字节（ASCII 正常、中文变 `?`）。
   所以 `WM_CHAR` 不再交给后端，直接 `io.AddInputCharacterUTF16()`；另外游戏的消息泵不做 `TranslateMessage`，
   面板可见时由我们补一次，`WM_IME_CHAR` 也一并转发（输入法路径）。

## 仓库打开时不允许开面板（避免和玩家抢数据）

每帧用游戏自己的权威查询刷新状态（不靠钩子记状态，钩子会被高频重复调用干扰）：

```cpp
g_stashOpen = GameEngine::IsTransferOpen();   // 只代表**共享仓库**窗口
```

| 条件 | 面板行为 |
|---|---|
| 角色在世界中 + 共享仓库关闭 | `F8` 可开 |
| 共享仓库打开 | `F8` 被忽略（日志 `F8 被忽略：共享仓库打开中`）；若面板正开着而仓库被打开，面板强制收起 + 解除暂停 |
| 个人仓库打开 | **不拦**（它在角色存档里，不在我们读写的 `transfer.gst` 中） |
| 主菜单 / 选人 | 不可用 |

### 并发模型（靠互斥状态机，不靠锁）

| 操作 | 线程 | 前置条件 |
|---|---|---|
| 捕获物品（`AddItem` 钩子） | 游戏主线程 | 玩家把物品丢进共享仓库最后一页 |
| 取回写入（`CreateItem` + `AddItem`） | 游戏主线程（`GameEngine::Update` 内） | **共享仓库打开中** |
| 面板读列表 | 渲染线程 | 只读快照，`std::mutex` 保护 |

面板要求"共享仓库关闭"、写入要求"共享仓库打开"——**两者天然互斥**，玩家的仓库操作和我们的写盘不会同时发生。
因此「取回」在内部排队处理：面板里点取回 → 名称前显示 `[已取回]` 并禁用按钮；关掉面板、在游戏里打开共享仓库 → 自动写入（日志 `INSERT[1/4]…[4/4]`），装备放在**倒数第二页起**第一个有空位的仓库页（只有一页时就是这一页），成功后移除列表条目。

### 普通模式 / 专家模式（HC）隔离

游戏里普通和专家的共享仓库是两个文件（`transfer.gst` / `transfer.gsh`），库存也必须分开：

- 入库（`CAPTURE`）时用 `Player::IsHardcore()` 记下这件属于哪个模式；拿不到角色就不入库（日志写明原因）。
- 面板只显示当前角色的模式，计数也只算当前模式；取回时再核一次，跨模式直接丢弃（日志 `INSERT 丢弃 …`）。
- 启动日志 `库存模式：普通 x 件 / 专家 y 件`，手动验证时先看这一行。

## 面板不吞游戏鼠标（第一层，补充）

面板打开时，指针停在面板上点击按钮**不能**让角色跑动/放技能。游戏（GD）没有用 raw input，
而是**轮询 `GetAsyncKeyState`** 读鼠标按键，所以光在窗口过程里吞消息不够。两道一起封：

1. **窗口过程**：只要指针在面板矩形内，`WM_MOUSEFIRST..WM_MOUSELAST`（含滚轮）一律不转发给游戏的窗口过程，
   只喂给 ImGui；矩形每帧从 `ImGui::GetWindowPos/Size` 取（客户区坐标）。
2. **轮询屏蔽**：inline hook `user32!GetAsyncKeyState`，当"指针在面板上"时把
   `VK_LBUTTON/RBUTTON/MBUTTON/XBUTTON1/2` 一律返回 0，游戏那边看到的就是"没按键"。
   键盘不受影响（`F8` 显隐面板照常）。

日志可验证：

```
已挂钩 GetAsyncKeyState（面板挡住时屏蔽鼠标按键）
鼠标进入面板区域 → 游戏鼠标按键屏蔽
鼠标离开面板区域 → 游戏鼠标按键恢复
```

## 限制与注意

- **收货页固定是共享仓库最后一页**，回填从**倒数第二页起**往前找空位（iagd 同策略）。放在最后一页会在下次打开该页时被游戏重新 `AddItem` 钩到，表现为「取回后装备又回到列表」。**只有一页**（没买额外页）时，唯一这页就是打开仓库时选中的页，直接放这一页即可，不会触发重新捕获（日志 `INSERT 回填：共享仓库只有 1 页…`）。
- **不筛选物品**：任务物品、组件、药水也会被收走（iagd 有白/黑名单）。测试时别乱丢。
- 显示名是 record 路径的尾段 + 词缀尾段（如 `a12_sword2h001 +ao011c_acid_09`），**不是游戏内的本地化名称**；
  要显示中文名得解析 `database.arz` 里的 tag，还没做。
- 单进程单实例；不要和 iagd / DPYes 同时注入同一进程（会互相打补丁）。
- 注入行为可能被 Windows Defender 误报（和所有注入工具一样）；真被拦就给 `build` 加排除项。
- 崩溃兜底：所有游戏调用都有断点日志（`INSERT[1/4]…[4/4]`），卡在哪一步日志里能直接看出来。

## 排错

| 现象 | 先看哪里 |
|---|---|
| 面板不出现 | `%TEMP%\gdia.log` 有没有 `OVERLAY ready`；没有就是没渲染（窗口失焦/最小化） |
| 丢物品没被收走 | 日志有没有 `CAPTURE`；没有就确认丢的是**共享仓库最后一页**（不是背包、不是私人仓库） |
| 点取回没反应 | 日志有没有 `请求取回` / `INSERT 等待：共享仓库还没打开`；打开共享仓库后才允许回填 |
| 取回说没地方放 | `INSERT 暂停：共享仓库唯一一页放不下` → 先在仓库里腾一格；多页时看 `page=x/y` |
| 专家/普通库存混了 | 启动看 `库存模式：普通…/专家…`；捕获看 `CAPTURE … mode=…` |
| 游戏卡死 | 日志停在哪一步；`[1/4]` = CreateItem 之前，`[2/4]` 之后 = FindNextPosition |

## 全屏下的中文输入（IMM32 自绘 UI）

**问题**：真独占全屏（Exclusive Fullscreen）下，输入法的候选窗口是系统顶层窗口，
Windows 无法把它合成到独占表面上，会强行把游戏切回窗口模式（黑屏/掉全屏）。
这是 Windows 与输入法框架的已知兼容问题，游戏本身也一样，官方未修复。

**最终方案**（照 [SDL3 `src/video/windows/SDL_windowskeyboard.c`](https://github.com/libsdl-org/SDL/blob/main/src/video/windows/SDL_windowskeyboard.c) 的成熟做法）：
用 IMM32 的**正规通道**告诉系统"UI 我自己画"，而不是去挪动/隐藏系统窗口：

```cpp
// ① 不显示系统的组合窗与候选窗
if (msg == WM_IME_SETCONTEXT)
    lParam &= ~(ISC_SHOWUICOMPOSITIONWINDOW | ISC_SHOWUIALLCANDIDATEWINDOW);
// ② 清标志后 Windows 仍可能弹组合对话框，所以还要拦
if (msg == WM_IME_STARTCOMPOSITION) return 1;
// ③ 自己读文本：GCS_COMPSTR=组合串，GCS_RESULTSTR=提交文本
// ④ 候选用 ImmGetCandidateListW 读，画在面板底部
```

面板底部显示 `输入中：<组合串>` + 候选列表（选中项高亮），选字后文本进入搜索框。
**仅在真独占全屏生效**，窗口模式下保持系统原生输入法体验。

**踩过的坑（都已回退，勿重试）**：

| 尝试 | 结果 |
|---|---|
| `ImmSetCompositionWindow`/`ImmSetCandidateWindow` 把候选框挪出屏幕 + `ShowWindow` 隐藏 IME 窗口 | **系统级死锁**（黑屏、任务管理器都出不来，只能重启）——在消息泵里做跨进程同步窗口操作 |
| TSF（`ITfThreadMgr` + `ITextStoreACP` + `ITfUIElementSink`） | 装配、`AssociateFocus`、锁、选择区（含 `TS_DEFAULT_SELECTION`）全部正常（`OnLockGranted=S_OK`），但输入法**始终不调用 `GetText`/`SetText`** —— 它不通过应用提供的文本存储工作，该路线不成立 |

面板收起时会 `ImmNotifyIME(NI_COMPOSITIONSTR, CPS_CANCEL)` 取消残留组合并清空状态，
不会在下次打开时显示旧候选。
