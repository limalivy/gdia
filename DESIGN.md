# GDIA 设计方案（Grim Dawn 装备助手 · 无管理员权限）

> 目标：借鉴 iagd 的思路，在本进程内完成「把装备从游戏里收走 → 存到外部 → 再取回游戏」，
> 界面用 **D3D11 + ImGui 自绘**，**不需要管理员权限**（已实测：GD/Steam/本会话都是 Medium 完整性级别，注入免提权）。

---

## 一、为什么这条路成立

iagd 的两个核心动作，在 `Game.dll` 里都是**导出符号**（不是 RVA 猜测）。本机 `research/game_exports.txt` 已核实：

| 动作 | 修饰名（导出） | RVA |
|---|---|---|
| 物品被放进格子（拦截点） | `?AddItem@InventorySack@GAME@@QEAA_NAEBVVec2@2@PEAVItem@2@_N@Z` | `0x31FED0` |
| 取出物品副本数据 | `?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z` | `0x3244D0` |
| 用副本数据造物品 | `?CreateItem@Item@GAME@@SAPEAV12@AEBUItemReplicaInfo@2@@Z` | `0x324120` |
| 放进仓库并找位置 | `?AddItemAndReturnPoint@InventorySack@GAME@@QEAA?AVVec2@2@PEAVItem@2@@Z` | `0x3215B0` |
| 共享仓库页数组 | `?GetPlayerTransfer@GameEngine@GAME@@QEAAAEAV?$vector@PEAVInventorySack@GAME@@@mem@@XZ` | `0x2DF480` |
| 取第 i 页 | `?GetTransferSack@GameEngine@GAME@@QEAAPEAVInventorySack@2@H@Z` | `0x2DF2A0` |
| 仓库页上限 | `?GetMaximumSacks@GameEngine@GAME@@QEBAHXZ` | `0x2DF420` |
| 每帧主循环（拿 GameEngine* + 游戏线程回调） | `?Update@GameEngine@GAME@@QEAAXH@Z` | `0x2D54B0` |
| 物品等级 | `?GetItemLevel@Item@GAME@@QEBAIXZ` | `0x2633C0` |
| 枚举页内物品 | `?GetInventory@InventorySack@GAME@@QEAAAEAV?$map@IVRect@GAME@@@mem@@XZ` | `0x8EF90` |

**⚠️ 实测修正（P1 踩到的坑）**：`ItemReplicaInfo` **不是**自包含 POD。
它里面有 10 个 `std::string`（MSVC 布局，32 字节/个：16 字节内联缓冲 + size + capacity），
`records/items/...` 这类长路径**全部走堆指针**——第一次按"整块 0x400 存盘"抓下来的文件里
只有指针，跨会话回填必然崩。
所以正确做法是**按字段序列化**：把这 10 个串单独读出来（`size<=15` 读内联缓冲，否则读 `ptr`），
回填时用自己 `malloc` 的 MSVC 兼容串重建结构体。字段表来自 iagd 的 `GrimTypes.h`，
布局已用 20 条 `static_assert(offsetof(...))` 逐项校验通过（MinGW 与 MSVC 布局一致，`sizeof==0x190`）。

调用约定：全部是 x64 `__fastcall`（RCX/RDX/R8/R9），成员函数 RCX=`this`。
`GetPlayerTransfer` 返回的是 `vector<InventorySack*>` 的引用（MSVC 布局 = 3 指针），按 `{begin,end,cap}` 读 size 即可。

## 二、架构

```
┌─────────────────────────── Grim Dawn.exe (x64, 普通权限) ───────────────────────────┐
│                                                                                     │
│  Game.dll: InventorySack::AddItem ──┐                                               │
│                                     │ ① inline hook（MinHook）                      │
│  Game.dll: GameEngine::Update ──────┼──── ② 每帧回调（游戏主线程，拿 GameEngine*）   │
│                                     ▼                                               │
│                         GDIA.dll  ┌──────────────────┐                              │
│                                   │  capture 队列     │→ ③ $LOCALAPPDATA\GDIA\items │
│                                   │  insert 队列      │← ④ 面板点击「取回」          │
│                                   └──────────────────┘                              │
│  dxgi: IDXGISwapChain::Present ─── ⑤ 渲染线程：ImGui 面板（D3D11 自绘）              │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

**四个线程角色**

| 线程 | 干什么 | 注意 |
|---|---|---|
| 游戏主线程 | `AddItem` 钩子、`Update` 钩子、真正的 `CreateItem`/`AddItem` 调用 | 绝不在这里做耗时操作 |
| 渲染线程 | `Present` 钩子里画 ImGui | 只读快照，不碰游戏对象 |
| UI 线程 | 不存在（面板就在渲染线程画） | — |
| 任意 | 文件写盘（单件 <1KB，直接写） | 加锁保护索引 |

**数据流**

1. 玩家把物品拖进 **共享仓库最后一页**（"收货页"）→ `AddItem` 被钩住；
2. 判定 `this == GetTransferSack(last)` → `GetItemReplicaInfo` 拷出 0x400 缓冲 → 写 `items\<id>.bin` + `index.jsonl` → **返回 true**（游戏以为放好了，物品实际消失）；
3. 面板显示已收集物品（帧层：`snapshot()` 拿拷贝）；
4. 点「取回」→ 请求入队；
5. `Update` 钩子里（游戏线程）消费请求：`Item::CreateItem(replica)` → 从**倒数第二页起**找第一个有空位的仓库页 → `AddItem` → 标记已取回；
6. `g_inserting` 标志防止 5 里的 AddItem 又被 2 拦截（否则物品原地复活进存储）；回填不放最后一页，否则下次打开该页时游戏重新 `AddItem` 也会被 2 钩到。

## 三、存储格式

```
%LOCALAPPDATA%\GDIA\
  items\<id>.gdi         字段化 replica：magic/version + 数值字段 + 10 个长度前缀字符串
  gdia.log               运行日志（同 %TEMP%\gdia.log）
```

名称怎么来：`baseRecord` 的尾段（例如 `.../swords/d001_sword.dbr` → `d001_sword`），
**不调用游戏的 `GetItemTextTag`**（跨 ABI 传 MSVC 的 `std::string` 返回值风险高）。

## 四、关键实现决策

1. **inline hook 用 MinHook**（v1.3.3，MIT，MinGW 可编译，已实测 hook/disable 正常），不自造 trampoline。
2. **`GameEngine*` 从 `Update` 钩子拿**，不猜全局变量地址——顺便得到"每帧游戏线程回调"。
3. **`ItemReplicaInfo` 按字段处理**：10 个 `std::string` 手写 MSVC 布局（`MsvcString{union{char[16];char*};size;cap;}`），
   捕获时读串、回填时 `malloc` 重建。原始 0x190 blob 只作为函数入参/出参使用，绝不直接存盘。
4. **失败全部降级不崩**：`CreateItem` 返回空、拿不到 sack、找不到记录 → 记日志、跳过，绝不崩游戏。
5. **输入先做最简**：面板只显示 + `F8` 显隐（`GetAsyncKeyState` 轮询），不碰 WndProc。
   等 P2 再加鼠标点击（`SetWindowLongPtr` 子类化 + `imgui_impl_win32`），并只在 `io.WantCaptureMouse` 时吞消息。
6. **不写游戏目录**：所有数据在 `%LOCALAPPDATA%`，游戏文件零改动 → 免管理员、可随时删。

## 五、里程碑

| 阶段 | 内容 | 验证方式 |
|---|---|---|
| P0 | 符号解析 + 三个钩子 + 日志 | 游戏内放物品 → 日志出现 `capture id=…` |
| P1 | replica 落盘 + 面板计数 | `items\` 出现 `.bin`，面板显示"N 件" |
| P2 | 面板列表 + 鼠标交互 | 点「取回」不崩、请求入队 |
| P3 | 回填到仓库 | 仓库里真的出现那件装备 |
| P4 | 联调 + 文档 | 连续进出 10 件物品不崩、关掉游戏无残留 |

## 六、踩坑记录（实机）

| 现象 | 根因 | 处理 |
|---|---|---|
| 第一次捕获 `name=unknown`，文件里只有指针 | `ItemReplicaInfo` 含 10 个 MSVC `std::string`，长串走堆指针，整块存盘不可用 | 改为字段级序列化 + 回填时 `malloc` 重建 MSVC 串 |
| 点「取回」后游戏**挂起**（`AppHangTransient`），日志停在 `请求取回`，没有 `INSERT ok` | 卡死在 `Item::CreateItem`。与 iagd 对比发现三处偏差：① 我们把捕获到的真实 objectId（164382）塞回 `replica.id`，而 iagd 从不设置该字段（保持 0）；② `stackSize` 应为 1；③ 除序列化字段外的 `var1/velocity/owner/unknownDropData` 应为 0 | 完全对齐 iagd 的 `Deserialize`：`id=0`、`stackSize=1`、只填 10 个串 + seed/relicSeed/enchantmentSeed/seedRerolls/affixRerolls；插入改为 `CreateItem → FindNextPosition(…,true) → AddItem(Vec2)`，并在每步之间打 `[1/4]..[4/4]` 断点日志 |
| 回填时机 | iagd 只在**共享仓库打开时**回填（hook `GameEngine::SetTransferOpen`） | 本实现同样 hook 了 `SetTransferOpen`，未打开时请求排队等待 |
| 失去焦点不刷新 | GD 在窗口失焦时停止渲染与主循环（CPU 0） | 测试时必须让游戏窗口在前台 |

## 七、风险清单

| 风险 | 影响 | 对策 |
|---|---|---|
| `AddItem` 内部有我们不能跳过的副作用（音效/成就/任务） | 物品消失但任务不推进 | 先只拦共享仓库"收货页"，任务物品放置路径一般不走这里；后续加 record 前缀过滤 |
| `CreateItem` 需要额外上下文（GameEngine 已初始化） | 取回失败 | 只在 `g_engine != nullptr` 且仓库页有效时执行 |
| 直接调用函数时 ABI 不匹配（尤其返回小结构体） | 崩溃 | `AddItemAndReturnPoint` 的返回值**忽略**（不读 XMM/RAX），栈由调用方清理，安全 |
| 与 iagd/DPYes 同时注入 | 互相打补丁 | 文档注明只跑一个 |
| 反作弊/DRM | — | GD 无；仍只在单人模式用 |

## 七、已验证前提

- 注入免提权：`OpenProcess(VM_WRITE|CREATE_THREAD)` 成功，全程无 UAC（PID 8992，Medium）。
- D3D11 自绘：`overlay/` 的 demo 已在 testhost 上跑通，中文字体正常。
- MinHook：MinGW 编译 + 运行时 hook/disable 验证通过。
- 符号：上表 10 个全部在 `research/game_exports.txt` 里，`GetProcAddress` 可直接取址（无需特征码）。

## 八、代码分层（2026-11 重构）

```
src/
├─ core/       纯函数与数据：item / text / query / panel_model / session / library / store_port
│              禁止 include windows.h / d3d11.h / imgui.h（build.ps1 有门禁）
├─ game/       api.h（函数指针表）、replica.h（ItemReplicaInfo 布局）、symbols（符号表+预检）
│              bridge.cpp（捕获/取回/刷新/图标/查询）、hooks.cpp（钩子、暂停音频、安装）
├─ app/        main.cpp（组合根）、state.cpp（两侧共享的运行时标志）
├─ ui/         present（dxgi 钩子/设备丢失）、panel（纯绘制）、ime（IMM32）、input（窗口过程/队列输入）、toast
└─ platform/   log / paths / store / icons / arc / arz
```

依赖只能向下：`ui → core`、`game → core`、`platform → core`；`app` 是唯一允许同时 include 四层的地方。

配套改动：

- **库存单一 owner**：`core::lib` 持有装备集合、版本号、只读快照、取回队列；原 `g_records/g_pending/g_mutex` 已删除。
- **本体与描述一起写**：捕获一件时 `items.gsv` 与 `items.desc.db` 同时落盘（之前 desc 只在「刷新缓存」写，重启后新装备没有名称/属性）。
- **游戏函数单一入口**：`game::api()` 替换了原来 23 个 `p_*` 全局，`kSymbols` 直接往表里填。
- **钩子只做最短路径**：`hooks.cpp` 判定后转交 `bridge.cpp`（`tryCapture` / `processInserts` …），自己不再写业务。
- **会话状态机**：可见性/暂停/F8/ESC 由 `core/session::step()` 纯函数决定，`overlay` 只把按键和世界状态喂进去。
- **离线单测**：`build.ps1 -Test` 跑 `tests/main.cpp`（core 纯函数 + 会话状态机 + MSVC 字符串往返），不需要游戏。
- **线程模型观测**：日志新增 `THREAD Present=… Update=…`，用实机一局就能确认两者是否同线程。

剩余（未完成）：`gdia.h` 仍是跨层声明的汇总（面板侧全局标志属历史包袱）；`app/frame` 里仍直接调 `game/bridge` 的用例函数，后续要改成“命令 + 队列”的形态，视图只上报动作。
