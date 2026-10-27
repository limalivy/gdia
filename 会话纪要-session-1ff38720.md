# 会话纪要 · session-1ff38720（Grim Dawn 逆向 → iagd 分析）

> 本文件是对原会话 `session-1ff38720-e073-47e5-a29f-e04da6638cf8` 的重建交接。
> 原会话共 **12 轮 / 213 步**，2026-10-23 08:52 开始，2026-10-24 22:46:57 正常结束（最后一轮已落 `turn/end`）。
> 原始存储：`C:\Users\lm071\.dsh\sessions\--C-Users-lm071-Documents-deepseek-harness-default-workspace--\session-1ff38720-...\session.v4.jsonl.zstd`
> 解码后的完整时间线：`_restore/session-1ff38720.jsonl`（逐条事件）、`_restore/turns.md`（逐轮问答原文）、`_restore/session-1ff38720-digest.md`（含工具调用与输出）。
> 原会话的 workspace 桶是 `default-workspace`，中途把工作目录切到了 `G:\workspace\aigdn`，所以成果都在本目录。

---

## 一、逐轮纪要

### Turn 1–4 · 存档保存机制的逆向（2026-10-23）
**问**：Grim Dawn 存档保存时机有没有统一 hook 点，用来感知存档被修改？
**答**：有，而且是两层。目标版本 v1.3.0.8 (x64, Steam build 25813250)。

- 业务层：`Engine.dll!SaveManager`
  - `bool DirectWrite(std::string const& name, void const* data, uint32 size, bool atomic, bool cloud, bool commit)` —— 同步
  - `void AddJob(std::string const& name, void const* data, uint32 size, bool cloud, bool commit)` —— 异步投工作线程
  - 入参直接带**完整路径 + 数据指针 + 长度**，这正是感知点；导出修饰名完整，`GetProcAddress` 即可，不用特征码
  - x64 RVA：`DirectWrite 0x105320`、`AddJob 0x1050E0`；三个 bool 语义经反汇编确认（atomic→`.tmp/.bak` 原子写；cloud→Steamworks；commit→`_commit`/fsync）
- 落盘层：内部函数 `0x281BA0`（唯一产生 `.bak` 的地方）：写 `name.tmp` → `fwrite` → 可选 `_commit` → 删旧 `.bak`、旧文件转 `.bak` → `rename(.tmp → name)`。要确认"真写完"就 hook 它。
- 覆盖：`player.gdc`（exe → DirectWrite/AddJob，推断）；`transfer/formulas/transmutes/reagents/potions.gst` 等 Game.dll 6 个 `Save*` → DirectWrite；`quests.gdd`/`conversations.gdd`（`0x3FC1B0`/`0x3FC800`）→ AddJob；`map.fow` → AddJob；`map.dat`/`levels_*.map` 走 `IOStreamWrite`，无 `.bak`。
- 时机：**不是定时存盘**，是脏标记 + 最长 60s 去抖：`UpdateSelf: if (player+0x4B28) { player+0x4B2C -= dt; if (<=0) Player::AutoSave(); }`；`AutoSave` 门控后 `world->vtable[0x188]()` 并重置 60000ms；`ForceSave` 置 `+0x4B28=1, +0x4B2C=1` → 下一帧立刻存；共享仓库/图纸/幻化是操作即存。
- 三个坑：① `SaveManager::SetEnabled(false)`（字节 `this+0x69`）会让两个入口直接返回（启动/读档期就关着）；② 本机是云存档，最新数据在 `Steam\userdata\<id>\219990\remote\save\`，`Documents\My Games\Grim Dawn\save` 是旧的；③ 异步 + 原子替换，`AddJob` 数据会被拷走，要快照必须当场 memcpy。
- 产出：`GD存档逆向报告.md`、`hook_save.js`（Frida，打印 QUEUE/SYNC/COMMIT + 路径/大小/cloud/atomic）。

### Turn 5 · 存档协议里有没有"格子"上限？
**答**：协议里没有"格子"字段，也没有物品数量上限；硬上限在运行时。

- `PlayerInventoryCtrl::WriteProperties`（Game.dll `0x3F1DF0`）写的是：`int32 numSacks` + `selectedSack/focusedSack`，每页 `{uint8 flag, int32 itemCount, {ItemReplicaInfo replica(0x190), int32 gridX, int32 gridY}(0x198)}` —— **存的是坐标，不是槽位**。
- 每页网格尺寸**不在存档里**：`AddSack` 用 `gGameEngine+0x40A0/+0x40A8` 的像素尺寸 ÷ 32px 存进 `sack+0x14/+0x18`。
- 页数上限硬编码，且读档静默截断：角色背包 **6 页**（`0x3EED70` 开头 `cmp edi,0x6`）；共享仓库 4/5/6/10（`AddTransferSack 0x2DF2B0` → `GetMaximumSacks()`）；私人仓库 4/5/6/8（`Player::AddSack 0x3D8E40`）。
- 更糟：`ReadProperties` 仍按文件里的 `numSacks` 遍历并按索引取 sack，`AddSack` 拒绝后数组长度不匹配 → 越界读 → 大概率崩。**改协议加页直接不可行。**
- 可被协议绕过的只有网格几何：`InventorySack::AddItem(Vec2 const&, Item*, bool)`（`0x31FED0`）取贴图宽高→夹到至少一格→直接 `map.insert`，**不比 gridW/H、不查重叠**。所以越界/重叠坐标读档照收。
- 但游戏内限制还在：`GetConflicts 0x3222A0`/`IsConflict 0x322040`/`FindNextPosition 0x321D60`/`IsSpaceForItem 0x322550` 让越界物品**放不回去**；`GetItemUnderPoint 0x3221E0` 让网格外物品看不见；凭空造装备要 `ItemReplicaInfo` 自洽；联机有 `AddInventoryItemConfigCmd` 服务器校验。
- 结论：改存档能"多带"但拿不出来；想多几页必须改运行时（`SetDims 0x31FEA0` / `sack+0x14/+0x18`），而 UI 面板尺寸是另一套配置（`UICharWindowInventorySack0DimsX/Y`）。

### Turn 6 · 想让仓库存更多装备
按收益/风险排序三条：

1. **加页数（推荐）**：hook `GameEngine::GetMaximumSacks`（`0x2DF420`）返回 12 → 循环调 `AddTransferSack`（`0x2DF2B0`）补足页对象 → 页签变 12 → 动一下仓库触发 `SaveTransferStash` 落盘并被持久化。
   ⚠️ **返回值必须等于实际页对象数**：`GetTransferSack(int)`（`0x2DF2A0`）是裸 `vector[i]` 无边界检查，上限给大了会越界读崩溃。私人仓库同理：`Player::GetMaximumSacks 0x3D8FC0` + `Player::AddSack 0x3D8E40`。
2. **放大每页网格（收益有限）**：背包页数据驱动，改 `records/game/gameengine.dbr` 的 `UICharWindowInventorySack0/1DimsX/Y`（AssetManager/DBREditor），但属于 mod、存档进 `save/<mod名>`；仓库页无 dbr 字段，只能 hook `SetDims`，很可能只是多出看不见的格子，需实测。
3. **不碰进程**：多开小号当仓库，或用 GD Stash 类工具导出。
坑：补丁必须常驻（原版读扩容档会截断丢物品）；云存档会把 `transfer.gst` 扩散出去；加页必须在打开仓库窗口之前完成。
产出：`hook_stash.js`（上限改 12、自动补页、打印 `SetDims` 像素尺寸，`DIMS_SCALE` 可试放大）。

### Turn 7 · iagd（marius00/iagd）是怎么做的
**不碰存档文件**：注入 C++ DLL（Detours），钩住"往仓库格子放物品"的函数，物品被"截胡"进外部数据库；取回时 IA 写 CSV 到队列目录，DLL 在游戏里 `CreateItem` 再放进仓库。

- 结构：`IAGrim (C# WinForms + CefSharp/React + SQLite)` → 注入 `ItemAssistantHook.dll`；hook `InventorySack::AddItem`（截胡）、`GameEngine::Update`（回塞）、`SetTransferOpen`/`GetPrivateStash`/`GameInfo`；命名管道 `OnDemandSeedInfo`；`WM_COPYDATA` → `GDIAWindowClass`；磁盘队列 `itemqueue\ingoing\*.csv`、`itemqueue\outgoing\<sc|hc>\<mod>\*.csv`。
- 六个关键实现：① 找函数靠 MSVC 修饰名（`GetProcAddress`），不靠 RVA；② 截胡入库：`HandleItem` 判断"收货页"→`GetItemReplicaInfo`→过滤可堆叠/组件/任务物品→调游戏自己的 `GetUIDisplayText` 拿真实属性文本→写 CSV→**返回 1 让游戏以为放成功**；③ 塞回：500ms 轮询发现 CSV，`GameEngine::Update` 钩子每 30 帧一次、且必须仓库开着时 `CreateItem`+`FindNextPosition`+`AddItem`，成功后 `MoveFile` 到 `deleted\`，失败退回 `ingoing`；④ 状态感知（`SetTransferOpen`、`GetPrivateStash`、`GameInfo` 构造拿硬核标志，`GetMainPlayer()!=null` 兜底，注释承认 `IsGameLoading/IsGameWaiting` 都只是读 `GameEngine+0x36d10`）；⑤ 真属性两条路（在线直接调虚函数；离线走命名管道造物品再调）；⑥ C# 端 WinForms+CefSharp+NHibernate/SQLite 单线程 `ThreadExecuter`，`StashFileMonitor` 盯 `transfer.gs?` 时间戳。
- 与我们的逆向对得上：`GetPlayerTransfer` 就是 `GameEngine+0x36D78` 那个 `vector<InventorySack*>`；钩的 `AddItem` 就是我分析过的 `0x31FED0`；`GrimTypes.h` 里 `static_assert(sizeof(ItemReplicaInfo)==0x190)` 与"0x190 副本 + 2 int 坐标 = 0x198"完全吻合。
- 最大启示：它只 hook `Game.dll`/`Engine.dll`，从不碰 `Grim Dawn.exe`（存档序列化和 UI 在 Steam DRM 加密的 exe 里，而这些 API 都以修饰名导出）。

### Turn 8 · 为什么 iagd 要随游戏更新
**它的"稳定"只是不依赖 RVA，不代表不依赖内部结构。** 三类硬耦合：

1. **符号名**：完整修饰名编码签名，加默认参数/改 `const`/挪类/内联都会变 → `GetProcAddress` 返回 NULL。仓库里有活证据（`ShowCinematicText` 新旧两套签名注释）。
2. **结构体布局（最危险）**：`ItemReplicaInfo` 由 DLL 自己定义、游戏按自己的布局写，`static_assert(sizeof==0x190)`；注释直白写着零售 FOA v1.3 比 playtest 多了两个 dword，`GetItemReplicaInfo()` 会写穿栈。
3. **数据格式与内容**：`transfer.gs?`/`player.gdc`/`database.arz` 解析器按版本写；迁移类名 `AddAsterkarnFieldsToPlayerItem.cs` 即证据；新机制逐版本补枚举。
不需要跟改的：RVA、`Grim Dawn.exe`、虚表索引（`VTableDispatch` 用导出的 vftable + 函数地址**反推**槽位）。
补丁日三种崩法：加载即崩（布局漂移）、静默失效（`Failed to hook X`）、Unknown Item/属性错。防御：`GetProcAddressOrLogToFile` 记账、缺导出 abort 注入、单实例 mutex、`static_assert`、CrashReporter。

### Turn 9 · 怎么让它少随更新
先分清绑定的是**符号 / 布局 / 格式**三类，解耦手段不同：

- 策略 A（留在进程内，把"崩"降级为"降级"）：① 符号解析多级回退（精确名 → 前缀 `?AddItem@InventorySack@GAME@@` → 解析导出表按(类,方法,调用约定)模糊匹配 → 特征码 → 配置覆盖）；② **结构体不再按值定义**（`alignas(64) unsigned char buf[0x400]` + 扫描 32 字节对齐的 `std::string` 槽：`cap@+0x18`、`ptr@+0`、`size@+0x10`，探不通就走降级绝不崩）；③ 偏移/枚举放进按 build 号的 JSON（可热更）；④ 启动自检 + `__try/__except` + 失败自动 dump；⑤ 用"轮询 + 导出访问器"（`GetInventory`/`GetItemUnderPoint`/`RemoveItem`/`DestroyObjectEx`）替代 `AddItem` detour。
- 策略 B（脱离进程）：GD Stash 式离线存档编辑器——只依赖文件格式，容忍度高，但没实时性。
- 策略 C（推荐形态）：进程内只做"事件 + 身份"（仓库开/关、物品 id、页签、难度），数据全从存档文件来。
- 改造优先级：结构体大缓冲+探测+SEH（小成本消灭最大一类崩溃）> 导出名多级回退 > 偏移/枚举 JSON 热更 > 轮询替代 detour > arz/存档容错解析。

### Turn 10 · 全屏时怎么操作 IA
黑屏根因是**独占全屏**（DXGI flip，Alt+Tab 触发设备丢失重建，GD+某些驱动重建失败）。

1. **首选**：游戏 Options → Video → **Fullscreen Windowed**（exe 里有 `tagFullscreen/tagWindowed/tagFullscreenWindowed`）。配置在 `Documents\My Games\Grim Dawn\Settings\options.txt` 的 `screenMode`（当前 `0`，推测 `0=Fullscreen/1=Windowed/2=Fullscreen Windowed`，建议游戏内改一次再核对）。
   关键细节：IA 回塞物品是在 `GameEngine::Update` 钩子里消费（每 30 帧）、且要求**仓库开着**；若失焦暂停世界，`Update` 不推进 → 流程应是"打开仓库 → IA 点转移 → 把焦点切回游戏"。
2. 无边框工具：Borderless Gaming / Lossless Scaling / Magpie。
3. 坚持独占全屏就修黑屏：关 MPO（`HKLM\SOFTWARE\Microsoft\Windows\Dwm` → `OverlayTestMode=5`）、切"全屏优化"、分辨率/刷新率与桌面一致并关 G-Sync/VRR、更新驱动。
4. 不切窗口操作 IA：双屏；或 AutoHotkey 置顶热键（`^!i` → `WinActivate` + `WinSetAlwaysOnTop`）。
小贴士：窗口跑到屏外可用 `IAGrim.exe --safe-mode` 重置；不建议为"能操作"去做 overlay。

### Turn 11 · 能不能让 iagd 画在游戏里
可以。GD 是纯 D3D11（日志 `Renderer Initialized: direct3d11`），`Engine.dll` 导出 `?Render@Engine@GAME@@QEAAXXZ`、`?PresentSurface@...@QEAAXXZ`，`Direct3D11.dll` 导出 `Direct3DDevice11::PresentSurface/GetDevice/LockContext/UnlockContext/GetBackBufferFormat`。

- **路线 1**（1~2 天，几乎不写渲染）：无边框 + 置顶透明窗口（`WS_EX_LAYERED|WS_EX_TRANSPARENT|WS_EX_NOACTIVATE` + `SetWindowPos(HWND_TOPMOST)`）。独占全屏下无效。
- **路线 2**（真正画进游戏）：D3D11 overlay + ImGui。抓 swapchain（dummy device/swapchain 偷 vtable：`vtbl[8]=Present`、`vtbl[13]=ResizeBuffers`、`vtbl[22]=Present1`；或 hook `D3D11CreateDevice`/`CreateSwapChain`）。要点：状态保存/恢复彻底（RT/视口/光栅/混合/深度/着色器/输入布局）；`ResizeBuffers` 先释放 RTV；Present 在渲染线程，UI 数据要加锁/双缓冲；处理 `DXGI_ERROR_DEVICE_REMOVED`；中文字体加载 `msyh.ttc` + `GetGlyphRangesChineseFull()`；**IME 是最大坑**（推荐用隐藏 Win32 EDIT 子窗口承接 IME 把文本喂给 ImGui，或只做英文/拼音搜索）；输入接管要子类化 `WndProc`，独占全屏还要处理 `ClipCursor`。数据链路复用 IA 现有命名管道 + `WM_COPYDATA`，加消息类型即可。
- **路线 3**：CefSharp OSR 把整个 IA 界面贴进游戏——完整但昂贵（多一个 Chromium 进程、1080p 每帧约 8MB 纹理上传、焦点/分辨率细节多）。
- 建议：只想边玩边点 → 路线 1；想热键搜装备 → 路线 2 极简版（搜索框+结果列表+热键转移，别碰 IME，约 2~3k 行）；必须**默认关闭 + 热键开关 + 出错自动禁用**。

### Turn 12 · 工作区切到 `G:\workspace\aigdn`
已 `cd` 到 `G:\workspace\aigdn`，成果全部复制过去并补 `README.md` 索引；旧目录 `C:\Users\lm071\Documents\deepseek-harness\default-workspace\gdrev` 保留未删。
**当时留下的坑**：会话沙箱根目录在启动时绑定为 default-workspace，改 cwd 不改变沙箱，所以每次写 aigdn 都要走一次 `danger-full-access` 审批；建议新建会话时直接把 workspace 指向 `G:\workspace\aigdn`。→ **本会话即是照此新建的，坑已消除。**

---

## 二、当前工作区产出（`G:\workspace\aigdn`）

| 文件 | 内容 |
|---|---|
| `GD存档逆向报告.md` | 11 节逆向报告：调用链、地址表、保存时机、Hook 方案、坑 |
| `hook_save.js` | Frida：hook `SaveManager::DirectWrite`/`AddJob`/原子写，感知存档写入 |
| `hook_stash.js` | Frida：仓库加页（`GetMaximumSacks`+`AddTransferSack`）、`SetDims` 观测/放大 |
| `pe.py` `strings.py` `annotate.py` `callers.py` `direct.py` `summary.py` `sigs.py` `symtab.py` | PE 分析工具（需 objdump） |
| `engine_exports.txt` / `game_exports.txt` | 导出符号表（Engine 6.2k / Game 25k） |
| `engine_str.json` / `game_str.json` | 字符串 + 交叉引用索引 |
| `wp.txt` / `rp.txt` / `sp.txt` | `PlayerInventoryCtrl` 写属性/读属性/`StreamProperties` 反汇编片段 |
| `README.md` | 目录索引 + 版本基线（v1.3.0.8 x64, build 25813250） |

## 三、原会话里悬空的三次提议（都还没做）

原会话每轮末尾都问过"要不要我写骨架"，用户没接，直接问了下一个问题：

1. 把 iagd 的"CSV 队列 + `AddItem` 截胡"思路套到仓库扩容/物品管理上，写个**最小可跑骨架**。
2. 按"多级符号解析 + 布局探测器"写一段 **C++ 骨架**，可直接套到现有 hook 上（对应 Turn 9 策略 A）。
3. 按 Turn 11 路线 2 极简版写 **swapchain hook + ImGui 面板 + 命名管道取数据** 的骨架。

## 四、可以接着做的事

- 落地任一个骨架（上面三条），或先把 `hook_save.js`/`hook_stash.js` 在本机实测（需要游戏在跑、Frida 环境）。
- 把报告里的地址表整理成"按 build 号"的 JSON 配置（Turn 9 的 ③），顺便做导出名的多级回退解析器。
- 若想彻底摆脱补丁耦合：按 Turn 9 策略 C，把 `transfer.gst`/`player.gdc` 的读写做成独立库。
