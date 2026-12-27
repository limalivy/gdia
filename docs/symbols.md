# 游戏更新后：符号定位与 ABI 维护手册

> 适用对象：给 GDIB（原名 GDIA）做版本验证与适配的维护者（或 agent）。
> 目标：游戏更新后，用一条命令核对全部 25 个导出符号、主虚表槽位与公共交换结构偏移；若小热修 ABI 未变可直接继续运行，若大版本签名或结构变更则快速修复。

---

## 0. 架构概览（Vault-Only 极简零偏移版）

GDIB 仅依赖 **25 个公开导出符号**（17 `Game.dll` + 6 `Engine.dll` + 2 `user32.dll`）与 **7 个 MinHook 目标**，**零游戏内部成员偏移、零栈命令对象 ABI、零硬编码 RVA**。

- [game-version.json](../game-version.json)：记录参考基线版本与模块元数据（仅供发布打包命名与校验参考，运行期**不再**按 PE 大小/时间戳强阻断）。
- `src/game/abi/version_spec.h`：仅保留 `kItemVtableProbeMax = 200` 与 4 个能力位（`CapCoreVault`、`CapDisplayText`、`CapObjectLifecycle`、`CapGroundPickup`）。
- `src/game/abi/msvc_abi.h`：`ItemReplicaInfo`（`0x190`）、`GameTextLineW`（`64 B`）、`GuardedReplica`（128 B 尾部哨兵）与 MSVC 字符串/向量安全读写封装。
- `src/game/symbols.cpp`：集中登记全部 25 项 `kSymbols`（`rva` 恒为 `0`），并在初始化阶段从 `ItemEquipment` 主虚表 O(1) 求取 `GetUIDisplayText` 槽位。
- 运行期三层安全防线：`preflight()` 必需导出与节区校验 → `GuardedReplica` / `GameTextLineW` 读写校验 → 进世界一次性活体自检（盐袋 + 前缀 + 附魔）；任一层异常自动切入只读保护（`abiReadOnlyLock()`）并弹出游戏内红色警告与 Windows 托盘气泡。

---

## 1. 游戏更新后一键体检（推荐入口）

游戏刚更新完，运行一条命令即可核对全部符号、主虚表与反汇编级结构不变量：

```powershell
.\tools\verify-game-abi.ps1 -RequireGame
# 若游戏不在默认 Steam 目录：
.\tools\verify-game-abi.ps1 -RequireGame -GameDir "D:\SteamLibrary\steamapps\common\Grim Dawn"
```

脚本会自动完成：
1. **离线契约校验**：校验 `game-version.json` 与 `version_spec.h`；用 Windows `dbghelp.dll` 解码 `kSymbols` 全部 23 个游戏/引擎 MSVC 修饰名，逐参数核对 `src/game/api.h` 的寄存器类别/位宽（含隐式 `this` 与按值返回 `sret`）、返回值类型、数据导出标记及 `rva == 0`；校验 DXGI `Present1` 4 参数与 `winmm.dll` 180 项唯一转发导出。
2. **实机导出表核对**：打印当前 `Game.dll` / `Engine.dll` 的大小、PE 时间戳与 Steam `buildid`（信息提示，不做 PE 强阻断）；校验全部 23 个游戏/引擎导出与 `steam_api64.dll` 11 项扁平导出 + 3 项版本化工厂前缀（`SteamAPI_SteamRemoteStorage_v*` / `SteamUser_v*` / `SteamUtils_v*`）；缺失任意导出时自动列出候选替换项。
3. **主虚表与反汇编级 ABI 不变量校验**（需 Python `capstone`）：
   - 以 `??_7ItemEquipment@GAME@@6BObject@1@@` 为锚点自动发现并校验全部 `Item` 族主虚表（当前 71 个类）的 `GetUIDisplayText` 与 `GetItemReplicaInfo` 唯一命中及跨类槽位一致，且确认无子类覆写 `GetItemReplicaInfo`。
   - 反汇编 `Item::GetItemReplicaInfo` 尾调用的 `ItemReplicaInfo::operator=`，验证最高字段偏移为 `0x188`（`sizeof == 0x190`）。
   - 反汇编 `ItemReplicaInfo::WriteProperties`，逐一核对全部 18 个持久字段的精确偏移，拦截结构体中间插字段或重排。
   - 反汇编 `Item::GetUIGameDescription` 调用的 `vector<GameTextLine>::push_back`，核对 `GameTextLine` 步长 `0x40`（64 B）与核心字段 `+0x08/+0x28/+0x30`。
   - 反汇编 `CharPickUpConfigCmd::Execute`，核对其经 `Player` 主虚表派发调用 `Player::GiveItemToCharacter`（2 钩子地面拾取链路）。

---

## 2. 完整符号清单（25 项）与 7 个 MinHook

全部 25 项符号登记在 `src/game/symbols.cpp` 的 `kSymbols` 中（`rva` 恒为 `0`），按 `required` 分为 **13 项必需**与 **12 项可选**（其中全部 6 项 `Engine.dll` 符号均为可选）：

### 2.1 必需符号（13 项：11 `Game.dll` + 2 `user32.dll`）

| # | 模块 | 符号 | 作用 | 钩子 |
|---|---|---|---|---|
| 1 | `Game.dll` | `?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z` | 读取装备结构化副本 | — |
| 2 | `Game.dll` | `?CreateItem@Item@GAME@@SAPEAV12@AEBUItemReplicaInfo@2@@Z` | 从副本重建物品 | — |
| 3 | `Game.dll` | `?GetPlayerTransfer@GameEngine@GAME@@QEAAAEAV?$vector@PEAVInventorySack@GAME@@@mem@@XZ` | 获取共享仓库页数组 | — |
| 4 | `Game.dll` | `?IsTransferOpen@GameEngine@GAME@@QEBA_NXZ` | 判断共享仓库是否打开 | — |
| 5 | `Game.dll` | `?FindNextPosition@InventorySack@GAME@@IEBA_NPEBVItem@2@AEAVRect@2@_N@Z` | 查找倒数第二页空位 | — |
| 6 | `Game.dll` | `?GetMainPlayer@GameEngine@GAME@@QEBAPEAVPlayer@2@XZ` | 判断角色是否在世界内 | — |
| 7 | `Game.dll` | `?IsHardcore@Player@GAME@@QEBA_NXZ` | 区分普通 / 专家（HC）模式 | — |
| 8 | `Game.dll` | `?IsSoulbound@Item@GAME@@QEBA?B_NXZ` | 运行时灵魂绑定检查（入库门禁） | — |
| 9 | `Game.dll` | `?AddItem@InventorySack@GAME@@QEAA_NAEBVVec2@2@PEAVItem@2@_N@Z` | 按坐标放入仓库（捕获钩子 + 回填原函数） | **必需 Hook #1** |
| 10 | `Game.dll` | `?AddItem@InventorySack@GAME@@QEAA_NPEAVItem@2@_N1@Z` | 拖放放入仓库（捕获钩子） | **必需 Hook #2** |
| 11 | `Game.dll` | `?Update@GameEngine@GAME@@QEAAXH@Z` | 游戏主线程每帧调度点 | **必需 Hook #3** |
| 12 | `user32.dll` | `PeekMessageA` | 面板打开时拦截消息队列输入 | 可选 Hook #4 |
| 13 | `user32.dll` | `GetAsyncKeyState` | 面板打开时拦截游戏轮询按键 | 可选 Hook #5 |

### 2.2 可选符号（12 项：6 `Game.dll` + 6 `Engine.dll`，按能力位独立降级）

| 能力位 | 模块 | 符号 | 作用 | 缺失后果 |
|---|---|---|---|---|
| 基础只读 | `Game.dll` | `?GetItemLevel@Item@GAME@@QEBAIXZ` | 读取物品需求等级 | 等级填 `0` |
| 基础只读 | `Game.dll` | `?GetCloudStorage@GameEngine@GAME@@QEBA_NXZ` | 读取游戏内云存档开关 | 未知模式只读保护 |
| `CapDisplayText` | `Game.dll` | `??_7ItemEquipment@GAME@@6BObject@1@@`（`data=true`） | `ItemEquipment` 主虚表锚点 | 跳过显示文本生成（保留基础存取） |
| `CapDisplayText` | `Game.dll` | `?GetUIDisplayText@ItemEquipment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z` | 虚表求槽锚点，动态分派各物品子类 | 同上 |
| `CapObjectLifecycle` | `Engine.dll` | `?Get@?$Singleton@VObjectManager@GAME@@@GAME@@SAPEAVObjectManager@2@XZ` | 获取引擎对象管理器单例 | 禁造临时物品（刷新/自检降级） |
| `CapObjectLifecycle` | `Engine.dll` | `?DestroyObjectEx@ObjectManager@GAME@@QEAAXPEAVObject@2@PEBDH@Z` | 将未交付临时物品交还延迟销毁队列 | 同上 |
| Mod 身份 | `Engine.dll` | `?gEngine@GAME@@3PEAVEngine@1@EA`（`data=true`） | 全局 `Engine*` 指针 | 无法读取 Mod / 单人状态 |
| Mod 身份 | `Engine.dll` | `?GetGameInfo@Engine@GAME@@QEAAPEAVGameInfo@2@XZ` | 获取当前 `GameInfo*` | 同上 |
| Mod 身份 | `Engine.dll` | `?GetModName@GameInfo@GAME@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ` | 读取活跃 Mod 名称（隔离与资源热载） | 拒收新捕获防跨 Mod 污染 |
| `CapGroundPickup` | `Engine.dll` | `?GetIsSinglePlayer@GameInfo@GAME@@QEBA_NXZ` | 确认单人会话（联机自动走原版拾取） | 停用地面拾取直存 |
| `CapGroundPickup` | `Game.dll` | `?Execute@CharPickUpConfigCmd@GAME@@UEAAXXZ` | **原子 Hook #6**：标记地面拾取作用域 | 整组回滚，停用地面拾取 |
| `CapGroundPickup` | `Game.dll` | `?GiveItemToCharacter@Player@GAME@@UEAAXPEAVItem@2@_N1@Z` | **原子 Hook #7**：进包前拦截直存 | 同上 |

> **已彻底移除的历史耦合**：所有图鉴/过滤符号与 27 项内部偏移、`PauseGameTime`/`UnpauseGameTime`/`IsGameTimePaused` 及音频暂停、`RemoveInventoryItemConfigCmd` 栈命令 ABI、`World::RemoveEntity`/`ControllerPlayer::GiveItemToPlayer`、`GetBitmapName` 虚表探测、`RenderTexture` 256 B 盲扫、`InventorySack::GetInventory` 红黑树遍历、`kKnownModules` PE 大小/时间戳强阻断。

---

## 3. 符号失效时的定位步骤

当 `verify-game-abi.ps1 -RequireGame` 报符号缺失或偏移变化时：

1. **查看候选替换**：检查器已自动按 `方法名@类名` 给出新 DLL 中的候选修饰名与解码原型。
2. **导出新表并对比**（需要进一步排查时）：
   ```powershell
   python tools\dump_exports.py "<GD>\x64\Game.dll"   > research\game_exports_new.txt
   python tools\dump_exports.py "<GD>\x64\Engine.dll" > research\engine_exports_new.txt
   Select-String -Path research\game_exports_new.txt -Pattern '@InventorySack@GAME@@' | ForEach-Object { $_.Line }
   ```
3. **核对 x64 MSVC ABI 与反汇编语义**：
   - 普通/虚成员函数：`RCX = this`，显式参数从 `RDX` 起；静态/自由函数无 `this`。
   - **按值返回非平凡类/结构（`?AV` / `?AU`）**：`RCX = this`，**`RDX` 为隐式 `sret` 输出指针**，显式参数从 `R8` 起。
   - **数据导出（`@@3...EA`）**：`GetProcAddress` 返回的是变量地址（如 `Engine**`），`SymDef::data` 必须为 `true`。
   - **MSVC `std::basic_string` SSO**：按 `cap < 16`（宽串 `cap < 8`）判断内联或堆指针，严禁按 `size` 判断。
   - **`Item` 主虚表**：多继承主虚表为 `??_7<Cls>@GAME@@6BObject@1@@`（不是 `??_7<Cls>@GAME@@6B@`）；严禁用空桩方法做虚表锚点（防 MSVC `/OPT:ICF` 合并碰撞）。
   - **切勿靠参数类型猜语义**：用 `python research\annotate.py "<GD>\x64\Game.dll" <起RVA> <止RVA>` 反汇编核对每个布尔/整型参数的真实含义及 `ItemReplicaInfo::WriteProperties` / `InitializeItem` 字段布局。
4. **更新与双重验收**：
   - 修改 `src/game/symbols.cpp`、`src/game/api.h`、`src/game/abi/msvc_abi.h`（如需更新参考基线，同步更新 `game-version.json` 与 `README.md` 版本号）。
   - 运行 `.\tools\check-game-version.ps1`、`.\tools\verify-game-abi.ps1 -RequireGame` 与 `.\build.ps1 -Test`。
   - 退出游戏后运行 `.\tools\install_proxy.ps1`，启动游戏进世界，核对 `%TEMP%\gdib.log` 依次出现：`预检通过` → `符号解析完成` → `钩子安装完成` → `OVERLAY ready` → `TOAST 注入成功提示` → `SELFTEST 通过`。

---

## 4. 命令速查

```powershell
# 一键 ABI / 符号 / 主虚表 / 反汇编体检（游戏更新后优先运行）
.\tools\verify-game-abi.ps1 -RequireGame

# 离线 ABI 契约校验（无游戏环境 / CI）
.\tools\verify-game-abi.ps1 -Offline

# 核对 game-version.json 参考基线
.\tools\check-game-version.ps1

# 导出新版本符号表
python tools\dump_exports.py "<GD>\x64\Game.dll"   > research\game_exports_new.txt
python tools\dump_exports.py "<GD>\x64\Engine.dll" > research\engine_exports_new.txt

# 编译、全量离线测试、安装、启动与查看日志
.\build.ps1 -Test
.\tools\install_proxy.ps1
Start-Process 'steam://rungameid/219990'
Get-Content "$env:TEMP\gdib.log" -Tail 40
```
