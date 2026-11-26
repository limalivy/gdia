# Grim Dawn 存档写入机制 & Hook 点分析

- 分析对象：`C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn`（v1.3.0.8 x64，Steam build 25813250）
- 主要文件：`x64\Engine.dll`（引擎/文件层）、`x64\Game.dll`（游戏逻辑，25k 导出符号）、`x64\Grim Dawn.exe`（应用层，**Steam DRM 加密**）
- 结论基于静态反汇编 + 磁盘上实际存档文件形态交叉验证

---

## 一、结论先说

**有统一落盘点，而且有两层：**

1. **业务层统一入口（推荐 hook）**：`Engine.dll!SaveManager`
   - 同步写：`SaveManager::DirectWrite(name, data, size, atomic, cloud, commit)`
   - 异步写：`SaveManager::AddJob(name, data, size, cloud, commit)` → 后台线程 → `job->Execute()` → 原子写 / 云写

   所有"存档类"文件（player.gdc、transfer.gst、formulas.gst、transmutes.gst、reagents.gst、quests.gdd、conversations.gdd、map.fow、生存分数……）都从这两个函数出去，**入参直接带完整路径、数据指针、长度**，这就是你要的"感知存档被修改"的点。

2. **物理落盘统一函数（想确认"真的写完了"再 hook 这个）**：`Engine.dll` 内部函数 `0x281BA0`
   - 写 `<name>.tmp` → `fwrite` → 可选 `_commit`（fsync）→ 删旧 `.bak`、把旧文件轮转成 `.bak` → `rename(.tmp → name)`
   - 只要磁盘上出现了 `xxx.bak`，就一定经过它。`player.gdc.bak`、`map.fow.bak`、`transfer.gst.bak` 全部对得上。

**时机不是"定时存盘"，而是"脏标记 + 最长 60 秒去抖 + 关键事件立即存"**：
`Player::UpdateSelf` 每帧递减 `Player+0x4B2C` 计时器，归零才调 `Player::AutoSave()`；而 `Player::ForceSave()` 把计时器设为 1ms，下一帧立刻写。全游戏有几十处把 `Player+0x4B28` 置 1 的"打脏"点。

---

## 二、三条写盘路径（总览）

```
                        ┌──────────────────────────────────────────────┐
 Game.dll 的 Save*  ───▶│  Engine.dll  SaveManager                      │
 (transfer/formulas/    │                                              │
  transmutes/reagents/  │  AddJob(name,data,size,cloud,commit)         │──┐ 异步入队
  potions/survival/     │      │                                       │  │
  quests/conversations) │      ├─ 工作线程 DoWork → job->Execute()      │  │
                        │      │      ├─ 0x105700: 本地原子写          │  │
 Grim Dawn.exe (DRM) ──▶│      │      └─ 0x105730: 云写(Steamworks)    │  │
 (player.gdc 等)        │      │                                       │  │
                        │  DirectWrite(...,atomic,cloud,commit)        │──┤ 同步写
                        │      ├─ cloud=1 → Steamworks 云写            │  │
                        │      ├─ atomic=1 → 0x281BA0 原子写           │  │
                        │      └─ else     → fopen("wb")+fwrite        │  │
                        └──────────────────────────────────────────────┘  │
                                                                          ▼
                                                     ┌─────────────────────────────┐
                                                     │ 0x281BA0: .tmp → .bak → 替换 │
                                                     └─────────────────────────────┘

 例外（不走 SaveManager）：
   Engine.dll  IOStreamWrite::Shutdown  → fopen("wb")+fwrite（无 .tmp/.bak）
   Game.dll    GameEngine::SaveQuestStatesToFile(path) → fopen("wb")（手工导出用）
   Engine      Region/Level 存档（levels_*.map 里的世界状态，BinaryWriter→fwrite）
```

---

## 三、统一入口细节

### 3.1 `SaveManager::DirectWrite`（同步，x64 RVA `0x105320`）

```cpp
bool SaveManager::DirectWrite(std::string const& name, void const* data,
                              unsigned int size, bool atomic, bool cloud, bool commit);
// Win64: rcx=this, rdx=&name, r8=data, r9d=size, [rsp+0x28]=atomic, [rsp+0x30]=cloud, [rsp+0x38]=commit
```

反汇编逻辑（`0x180105320`）：

1. `if (this->[0x69] == 0) return true;` —— 全局开关，`SaveManager::SetEnabled(bool)` 就是写这个字节；**启动/读档期间 exe 会把它关掉，此时所有保存被静默丢弃**（`SetEnabled` 的调用点只在加密的 exe 里）。
2. `if (cloud) { Steamworks 云写; return true; }`
3. `if (atomic) { 0x281BA0(name, data, size, commit); return true; }`
4. 否则 `fopen(name,"wb")` + `fwrite` + 可选 `_commit` + `fclose`（**无 .tmp/.bak**）。

调用方（Game.dll，静态可数）：`SaveTransferStash`、`SaveTransmutes`、`SaveFormulas`、`SaveReagents`、`SavePotionUnlocks`、`SaveSurvivalScore`。全部传 `atomic=1`，`cloud=[GameEngine+0x375EA]`，`commit=Engine::GetAtomicCommit()`。

### 3.2 `SaveManager::AddJob`（异步，x64 RVA `0x1050E0`）

```cpp
void SaveManager::AddJob(std::string const& name, void const* data,
                         unsigned int size, bool cloud, bool commit);
// Win64: rcx=this, rdx=&name, r8=data, r9d=size, [rsp+0x28]=cloud, [rsp+0x30]=commit
```

- 拷贝数据到堆上的 job 对象，塞进队列，`SetEvent` 唤醒工作线程；
- 如果开了日志：`"SaveManager:: Added job, %u bytes at t=%u"`（`Engine.dll` RVA `0x3130B8`）；
- 工作线程 `SaveManager::DoWork` 写完打日志：`"SaveManager:: Wrote file '%s' to disk (time in queue = %ums)"`（RVA `0x312FF0`）/ `"Failed to write file '%s' to disk"`；
- job 的 Execute：
  - 本地：`0x105700` → `0x281BA0`（原子写）
  - 云：`0x105730` → 单例 vtable `+0x10`（Steamworks 云写）

调用方（Game.dll）：仅 2 处——`0x3FC1B0`（写 `quests.gdd`，按难度循环）与 `0x3FC800`（写 `conversations.gdd`）；再加 Engine 的 `FOWManager::Write`（`map.fow`）。其余异步保存来自 `Grim Dawn.exe`。

### 3.3 原子写 `0x281BA0`（本地真正落盘，x64 RVA `0x281BA0`）

```
(.tmp/.bak 字符串只在这里被引用：0x1803488E0 / 0x1803488D8)
name.tmp = name + ".tmp"
name.bak = name + ".bak"
if (存在 name 且是文件) { remove(name.bak); rename(name → name.bak); }
f = fopen(name.tmp, "wb"); fwrite(data); fflush; if (commit) _commit(fileno(f)); fclose;
rename(name.tmp → name);
```

含义：**写入过程中目标文件不存在，只有 `.tmp`；替换完成后旧内容变成 `.bak`**。监听文件系统时会看到 `.tmp` 出现 → 消失 → 主文件替换。

### 3.4 云存档

- 开关就是 `[GameEngine+0x375EA]`（选项 `cloudSaving`）。
- 云写走 `Engine.dll+0x41C890` 这个单例（Steamworks 包装器）的虚函数；Game.dll 里能看到 `Steamworks::CloudFileExists` / `CloudCopy` 的导入。
- 本机 `log.html` 里有 `6563771/1000000000 bytes of cloud storage used` —— **当前是云存档模式**，所以 `Documents\My Games\Grim Dawn\save` 可能不是最新的，最新的是：
  `C:\Program Files (x86)\Steam\userdata\<steamid>\219990\remote\save\`

---

## 四、谁在写什么（静态证据表）

| 文件（含 .bak 的走原子写） | 写入入口 | 证据 |
|---|---|---|
| `player.gdc` + `.bak` | `Grim Dawn.exe` → `SaveManager::DirectWrite/AddJob`（atomic）**（推断）** | exe 内含 `player.gdc`/`save\main\` 字面量，并导入 `DirectWrite`/`AddJob`/`GetFullSaveFolder`；`.bak` 只可能由 `0x281BA0` 产生（exe 内有写权限的只有 `IOStreamWrite`，而它不产生 `.bak`）→ 只可能是 SaveManager 的原子写路径。运行 hook 第一次存盘即可证实 |
| `quests.gdd` + `.bak` | `Game.dll 0x3FC1B0` → `AddJob` | 调用点 `0x3FC2E6`，路径由 `0x3FB750` 拼 `<角色目录>\<难度>\quests.gdd` |
| `conversations.gdd` + `.bak` | `Game.dll 0x3FC800` → `AddJob` | 调用点 `0x3FCD5B`，路径由 `0x3FB800` 拼 |
| `map.fow` + `.bak` | `Player::SaveFOW` → `FOWManager::Write(path,cloud)` → `AddJob` | `0x1803E5774` 引用 `"map.fow"`；`FOWManager::Write` 内 `0x18008D3EC` 调 `AddJob` |
| `transfer.gst/.gsh`（及 c/d/b 变体） | `GameEngine::SaveTransferStash` → `DirectWrite` | `DirectWrite` 调用点 `0x2D9A4D` |
| `formulas.gst/.gsh` | `GameEngine::SaveFormulas` → `DirectWrite` | `0x2D9CB2` |
| `transmutes.gst` | `GameEngine::SaveTransmutes` → `DirectWrite` | `0x2D9B70` |
| `reagents.gst` | `GameEngine::SaveReagents` → `DirectWrite` | `0x2D9DF4` |
| `potions.gst`（药水解锁） | `GameEngine::SavePotionUnlocks` → `DirectWrite` | `0x2DAA77`；基名 `"potions"` |
| 生存模式分数 | `GameEngine::SaveSurvivalScore` → `DirectWrite` | `0x2F87B3` |
| `playmenu.cpn` | `GetSharedSavePath(2)` | 字符串 `0x693E50`；写入者未定位（很可能在 exe） |
| `leaderboard.brd` | `GetSharedSavePath(3)` | 字符串 `0x693E40` |
| `map.dat`（无 .bak） | 很可能 `Grim Dawn.exe` → `IOStreamWrite`（fopen 直写） | exe 含 `map.dat` 字面量；磁盘上无 `map.dat.bak` |
| `levels_*.map\...` 世界状态 | Engine 的 Region/Level 保存（BinaryWriter→fwrite） | Engine 日志串 `Saved level state %s, %u bytes` |

> 共享文件（transfer/formulas/…）的扩展名由模式决定：`g/c/b/d` 四组 × `t/h`（hardcore 用 `h`），例如 `transfer.gst`/`transfer.gsh`/`transfer.dst`。基名 `transfer`、`formulas`、`transmutes`、`reagents`、`potions` 是明文常量。

---

## 五、保存时机（关键）

### 5.1 角色存档：脏标记 + 60 秒去抖

```
Player::UpdateSelf:                                    // Game.dll 0x3D2558
    if (player->[0x4B28]) {                            // 计时器激活
        player->[0x4B2C] -= delta_ms;
        if (player->[0x4B2C] <= 0) Player::AutoSave();  // 0x3E2820
    }

Player::AutoSave:                                      // 0x3E2820
    if (gEngine->[0x292]) return;                      // 门控（含义未逐个确认）
    if (!player->[0x26B1]) return;
    if (!player->[0x4FD8]) return;
    if (!gGameEngine->[0x36D70]) return;
    if (!gGameEngine->[0x35]) return;
    world = gGameEngine->[0x19B0]; if (!world) return;
    world->vtable[0x188]();                             // ★ 真正的存档虚函数（实现在 DRM 的 exe 里）
    player->[0x4B2C] = 60000;                          // 下次最快 60s
    player->[0x4B28] = 0;

Player::ForceSave:                                     // 0x3D6030
    player->[0x4B28] = 1;
    player->[0x4B2C] = 1;                              // 下一帧立即保存
```

- `Player+0x4B28` 被几十处"打脏"（例：`AddTeleportUID`、`RenamePlayer`、`Use@OneShot_Dye`、`ResetPlayerDeaths`…），只置 1 不重置计时器 → **最多 60 秒后落盘**。
- `Player::ForceSave()` 在 Game.dll 内没有直接调用点，只能来自 `Grim Dawn.exe`（UI / 退出流程）→ 立即落盘。具体哪些事件触发它静态看不到（exe 加密），但运行时 hook `ForceSave` 就能列出来。

### 5.2 共享文件：操作即保存（无去抖）

| 触发 | 落点 |
|---|---|
| 从共享仓库取/放物品 | `SaveTransferStash`（`TakeItemFromStashes` / `DepositTransferReagents`） |
| 学会图纸 | `SaveFormulas`（`AddItemToFormulas`） |
| 使用幻化 | `SaveTransmutes`（`Use@ItemTransmuterSet`、`AddItemToInventory`） |
| 解锁药水 | `SavePotionUnlocks` |
| 退出到主菜单 / 切难度 | `GameEngine::SaveGame`（`0x2D9930`，虚转发到同一个 `vtable+0x188`） |
| 离开区域 / 退出 / 迷雾变化 | `Player::SaveFOW` → `FOWManager::Write` → `AddJob` |
| 进程退出前 | `SaveManager::WaitForCompletion()`（exe 调用） |

---

## 六、Hook 方案

### 方案 A（推荐）：hook `AddJob` + `DirectWrite`

一次性覆盖所有存档类文件、本地与云、同步与异步，且能拿到**路径 + 内存数据 + 长度**。

```cpp
// Engine.dll 基址 + RVA（x64 v1.3.0.8）
//   DirectWrite RVA 0x105320   AddJob RVA 0x1050E0
using DirectWrite_t = bool (*)(void*, const std::string*, const void*, uint32_t, bool, bool, bool);
using AddJob_t     = void (*)(void*, const std::string*, const void*, uint32_t, bool, bool);

bool Hook_DirectWrite(void* self, const std::string* name, const void* data,
                      uint32_t size, bool atomic, bool cloud, bool commit) {
    Log(L"[SAVE][sync ] %s  size=%u cloud=%d atomic=%d commit=%d",
        name->c_str(), size, cloud, atomic, commit);
    // 需要数据快照就在这里 memcpy
    return g_origDirectWrite(self, name, data, size, atomic, cloud, commit);
}

void Hook_AddJob(void* self, const std::string* name, const void* data,
                 uint32_t size, bool cloud, bool commit) {
    Log(L"[SAVE][async] %s  size=%u cloud=%d", name->c_str(), size, cloud);
    g_origAddJob(self, name, data, size, cloud, commit);   // 内部会拷贝数据
}
```

线程模型：`DirectWrite` 在调用者线程；`AddJob` 立即返回，真正写盘在 `SaveManager` 工作线程（job Execute）。所以 **`AddJob` 里拿到的 `data` 指针必须在返回前拷走**（job 自己会拷贝一份）。

### 方案 B：确认"已落盘"

想区分"请求保存"和"已写完"，再 hook 内部原子写 `0x281BA0`（x64 RVA）：

```cpp
using AtomicWrite_t = bool (*)(const std::string* name, const void* data, uint32_t size, bool commit);
// 返回 true 即：.tmp 已写、旧文件已转 .bak、rename 完成
```

云模式则 hook `0x105730`（云写 job 的 Execute），或直接 hook `steam_api64.dll` 的 `ISteamRemoteStorage::FileWrite`。

### 方案 C：连 `map.dat` / `levels_*.map` 也要覆盖

- `IOStreamWrite::Shutdown`（x64 RVA `0x0EE100`）：`fopen("wb")+fwrite`，路径是对象 `+0x28` 的 `std::string`；
- 或直接 IAT hook `Engine.dll` 的 `fopen`/`fwrite`（`api-ms-win-crt-stdio-l1-1-0`）。代价是噪音大、需要过滤路径。

### 方案 D：不注入进程

监听两个目录即可（云模式必须两个都监听）：

```
%USERPROFILE%\Documents\My Games\Grim Dawn\save\
C:\Program Files (x86)\Steam\userdata\<steamid>\219990\remote\save\
```

只关心"文件变了"够用，但拿不到数据、看不到 `.tmp` 中间态之前的时机，且云同步延迟会导致时间戳不可靠。

### 定位方式（游戏会更新，别硬编码）

用函数头字节做特征匹配（x64 v1.3.0.8）：

```
DirectWrite : 40 57 48 83 EC 50 48 C7 44 24 20 FE FF FF FF 48 89 5C 24 68
AddJob      : 40 56 57 41 54 41 56 48 83 EC 38 80 79 69 00 4D 8B E0 41 8B F1
AtomicWrite : 48 8B C4 41 56 48 81 EC 90 00 00 00 48 C7 40 88 FE FF FF FF
```

更稳的做法：用导出符号 —— `Engine.dll` 导出了完整的修饰名，直接
`GetProcAddress(hEngine, "?DirectWrite@SaveManager@GAME@@QEAA_NAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@PEBXI_N22@Z")`
即可拿到地址（RVA `0x105320`），**不需要特征码**。`AddJob`、`FOWManager::Write`、`SaveManager::SetEnabled` 等同样可导出查找。

### 验证清单（5 分钟）

1. 进游戏，随便走到一个传送点激活（会 `AddTeleportUID` 打脏），等 ≤60s 或直接退出到主菜单；
2. 观察 hook 输出里是否出现 `player.gdc` 的 `QUEUE`/`SYNC`，随后出现 `COMMIT`；
3. 到存档目录看 `player.gdc.bak` 的时间戳是否刚更新（云模式看 `Steam\userdata\...\219990\remote\save\main\_<角色>\`）；
4. 再试试：打开共享仓库拖一个物品（应立即出现 `transfer.gst`）、学一张图纸（`formulas.gst`）、使用幻化（`transmutes.gst`）—— 这三个能立刻验证"统一入口"的覆盖面。

---

## 七、符号 / 地址表（同版本）

### x64（实际运行的是这个；`Grim Dawn.exe` 为 64 位）

| 符号 | 模块 | RVA |
|---|---|---|
| `SaveManager::DirectWrite` | Engine.dll | `0x105320` |
| `SaveManager::AddJob` | Engine.dll | `0x1050E0` |
| `SaveManager::DirectRead` | Engine.dll | `0x1054C0` |
| `SaveManager::SetEnabled` | Engine.dll | `0x1050D0` |
| `SaveManager::WaitForCompletion` | Engine.dll | `0x1052D0` |
| 原子写（内部） | Engine.dll | `0x281BA0` |
| 本地写 job Execute | Engine.dll | `0x105700` |
| 云写 job Execute | Engine.dll | `0x105730` |
| `FOWManager::Write` | Engine.dll | `0x08CE10` |
| `IOStreamWrite::Shutdown` | Engine.dll | `0x0EE100` |
| `IOAtomicWrite::Shutdown` | Engine.dll | `0x0EC970` |
| `GameEngine::SaveGame` | Game.dll | `0x2D9930` |
| `GameEngine::AutoSave` | Game.dll | `0x2E2FE0` |
| `GameEngine::SaveTransferStash` | Game.dll | `0x2D9960` |
| `GameEngine::SaveTransmutes` | Game.dll | `0x2D9A80` |
| `GameEngine::SaveFormulas` | Game.dll | `0x2D9BA0` |
| `GameEngine::SaveReagents` | Game.dll | `0x2D9D00` |
| `GameEngine::SavePotionUnlocks` | Game.dll | `0x2DA990` |
| `GameEngine::SaveSurvivalScore` | Game.dll | `0x2F81C0` |
| `GameEngine::GetFullSaveFolder` | Game.dll | `0x2E3440` |
| `Player::ForceSave` | Game.dll | `0x3D6030` |
| `Player::AutoSave` | Game.dll | `0x3E2820` |
| `Player::SaveFOW` | Game.dll | `0x3E5710` |
| `Player::SaveNewFormatData` | Game.dll | `0x3DBA00` |
| `Player::SaveQuestStatesToFile` | Game.dll | `0x3E3A20` |
| 存档定时器字段 | Player | `+0x4B28`（激活）、`+0x4B2C`（毫秒） |

### x86（32 位版，备查）

`DirectWrite 0x0E83A0` / `AddJob 0x0E81E0` / `FOWManager::Write 0x07F290` / `IOStreamWrite::Shutdown 0x0D4C00` /
`GameEngine::SaveGame 0x26EE00` / `Player::ForceSave 0x32E940` / `Player::AutoSave 0x336840`。

---

## 八、坑

1. **`SaveManager` 可被整体关闭**（`SetEnabled(false)`，字节 `this+0x69`）。此时 `AddJob`/`DirectWrite` 直接返回，**不会有任何写盘**。启动/读档阶段会关，hook 时别误判"这局没保存"。
2. **云存档优先**。本机就是云模式，`Documents\My Games\Grim Dawn\save` 是旧的；最新数据在 `Steam\userdata\...\219990\remote\save`。看"存档有没有变"必须看对的目录。
3. **异步有延迟**。`AddJob` 入队到真正写盘之间有排队时间（日志会打印 `time in queue`），且写盘在工作线程。
4. **原子替换**。写的过程中目标文件不存在（只有 `.tmp`）；写完旧版本变 `.bak`。文件大小/时间戳会在 `rename` 那一刻跳变。
5. **`Grim Dawn.exe` 有 Steam DRM**（`.text` 熵 7.999，入口在 `.bind` 段）。角色存档的最终序列化代码在 exe 里，静态看不到；但它的导入表（`DirectWrite`/`AddJob`/`GetFullSaveFolder`/`IOStreamWrite`）和字符串（`player.gdc`、`save\main\`、`save\user\`、`map.dat`）已经足够定位行为。不要尝试静态 patch exe。
6. **版本漂移**。Steam 自动更新后 RVA 会变；用导出名或特征码，别写死。
7. **只读感知风险低**：hook 里不要修改 `data`、不要伪造返回值（`DirectWrite` 返回 bool 会被调用方检查），否则可能损坏存档。

---

## 九、证据附录

- `Engine.dll` 字符串：
  - `".tmp"` @ `0x3488E0`、`".bak"` @ `0x3488D8` —— 仅被 `0x281BE5`、`0x281DA5` 引用（即原子写/原子读）
  - `"SaveManager:: Wrote file '%s' to disk (time in queue = %ums)"` @ `0x312FF0`
  - `"SaveManager:: Failed to write file '%s' to disk"` @ `0x313030`
  - `"SaveManager:: Added job, %u bytes at t=%u"` @ `0x3130B8`
- `Game.dll` 字符串：`"save\\"`、`"transfer"`、`"formulas"`、`"transmutes"`、`"reagents"`、`"potions"`、`"playmenu.cpn"`、`"leaderboard.brd"`、`"map.fow"`、`"quests.gdd"`、`"conversations.gdd"`、`".gst/.gsh/.cst/.csh/.bst/.bsh/.dst/.dsh"`
- `Grim Dawn.exe` 字符串：`"player.gdc"`、`"/player.gdc"`、`"@/player.gdc"`、`"save\main\"`、`"save\user\"`、`"map.dat"`、`"Failed to get save game for player '%s'"`、`"CharacterList::CreatePlayers"`
- 磁盘交叉验证：`player.gdc.bak`、`map.fow.bak`、`quests.gdd.bak`、`conversations.gdd.bak`、`transfer.gst.bak`、`transmutes.gst.bak` 均存在；`map.dat` 无 `.bak` —— 与两条写路径完全吻合。

---

## 十、附录：背包 / 仓库容量与存档协议（装备"格子"上限）

### 10.1 存档里到底存了什么

`PlayerInventoryCtrl::WriteProperties(CheckedWriter&)`（Game.dll `0x3F1DF0`）→ `CheckWriter` 二进制：

```
int32  numSacks                  // 背包页数
int32  currentlySelectedSackNumber
int32  currentlyFocusedSackNumber
for (i = 0 .. numSacks-1) {
    uint8  flag                  // sack->[0x8]
    int32  itemCount
    for (j = 0 .. itemCount-1) {
        ItemReplicaInfo replica; // 0x190 字节，由 item->vtable[0x590](&replica) 填充
        int32  gridX;            // 网格列（-1 = 未放置）
        int32  gridY;            // 网格行
    }                            // 单条记录共 0x198 字节
}
```

读档 `PlayerInventoryCtrl::ReadProperties(CheckedReader&, uint version)`（`0x3F11F0`）：
- 按文件里的 `numSacks` 调 `AddSack()` 补页；
- 每件物品按 `gridX/gridY` 乘格子像素 → `InventorySack::AddItem(pos, item, true)`（`0x31FED0`）。

**协议里没有"格子尺寸"字段**。一页的网格是建页时算出来的：
`gridW = (int)(dims.x / cellW)`、`gridH = (int)(dims.y / cellH)`（`AddSack` 内 `0x3EEDDE`~`0x3EEE0C`），
`dims` 取自 `gGameEngine+0x40A0`（第 1 页）或 `+0x40A8`（其余页）的 `Vec2`，`cellW/cellH` 是 `sack+0xC/+0x10`，
结果写进 `sack+0x14`（宽）/`sack+0x18`（高）。

### 10.2 真正的"页数"上限（运行时硬编码）

| 容器 | 上限 | 证据 |
|---|---|---|
| 角色背包 | **6 页** | `PlayerInventoryCtrl::AddSack` `0x3EED70` 开头 `cmp edi,0x6 / jae` → 返回 false |
| 共享仓库 | **4 / 5 / 6 / 10 页**（随资料片） | `GameEngine::AddTransferSack` `0x2DF2B0` → `GetMaximumSacks()` `0x2DF420` |
| 私人仓库（角色） | **4 / 5 / 6 / 8 页** | `Player::AddSack` `0x3D8E40` → `Player::GetMaximumSacks()` `0x3D8FC0` |

读档路径：
- `Player::LoadNewFormatData(CheckedReader&)` `0x3D9480` → `Player::RestoreNumberOfSacks` `0x3D8F20` → `AddSack()`（多出的页被丢弃）
- `GameEngine::ReadPlayerTransfer(CheckedReader&)` `0x2DD0F0` → `RestoreNumberOfTransferSacks` `0x2DF380` → `AddTransferSack()`

注意 `ReadProperties` 的外层循环仍然以**文件里的 numSacks** 为次数、按索引访问 sack 数组；`AddSack` 失败后数组长度不匹配 → 越界读，大概率崩溃。

### 10.3 物品放置：读档不校验边界

`InventorySack::AddItem(Vec2 const& posPx, Item*, bool)` `0x31FED0`：
- 取 item 贴图宽高，最小夹到一格（`sack+0xC/+0x10`）；
- 组一个 `{itemId, x, y, w, h}`；
- 直接 `map.insert` 进 `sack+0x20` 的 `map<uint, Rect>`。

**全程没有和 `gridW/gridH` 比较**。所以存档里把物品坐标写到网格外、或让多件物品重叠，读档会照单全收并保留。

### 10.4 游戏内仍然存在的限制

| 限制 | 位置 | 影响 |
|---|---|---|
| 页数上限 6 / 4~10 | `AddSack` / `AddTransferSack` | 注入第 7 页无效，且可能崩 |
| 网格尺寸固定 | `AddSack` 用引擎 Vec2 计算 | 改存档改不了"一页多大" |
| 拖放合法性 | `InventorySack::GetConflicts` `0x3222A0`、`IsConflict` `0x322040`、`FindNextPosition` `0x321D60`、`IsSpaceForItem` `0x322550` | 越界/重叠物品拿起后放不回原位 |
| 命中测试按 rect | `GetItemUnderPoint` `0x3221E0`、`GetRectUnderPoint` `0x3224A0` | 网格外物品不可见/点不到 |
| 物品重建 | 按 objectId 从 `ObjectManager` 取，`ItemReplicaInfo`（0x190 字节）需自洽 | 伪造装备要写完整副本数据 |
| 多人校验 | `AddInventoryItemConfigCmd` / `RemoveInventoryItemConfigCmd` | 联机时服务器校验 |

### 10.5 结论

- **可以**用 hook 改存档协议塞进"超额"装备（重叠、越界、超出网格面积）——协议层不拦，读档也不校验。
- **不可以**靠改存档加背包/仓库页（`AddSack` 硬上限），也改不了每页格子大小（不在存档里）。
- 塞进去的装备在游戏内基本"不可交互"：看不见（网格外）、或叠在一格里只有最上面一件能点到；但外部工具读存档仍能读到。
- 想要"真正更大的可用空间"，正确做法是运行时改 `sack+0x14/+0x18`（`InventorySack::SetDims` `0x31FEA0`）或引擎的 `Vec2`（`gGameEngine+0x40A0/A8`），而不是改存档——但 UI 面板尺寸是另一套配置，改大了可能只多出不可见区域。

---

## 十一、让仓库/背包存更多：可行方案

### 方案 1（推荐）：加"页数"——协议层本来就支持

共享仓库的页数只受两个东西约束：`GameEngine::AddTransferSack` 里的 `count >= GetMaximumSacks()`，
和 `GetMaximumSacks`（`0x2DF420`）按 `IsExpansion1/2/3Loaded` 返回 4/5/6/10。
存档 `transfer.gst` 里的 `numSacks` 是通用的，读档走 `RestoreNumberOfTransferSacks` → `AddTransferSack`，
所以**只要每次启动都让 `GetMaximumSacks` 返回更大值，页数就能被存档持久化**。

```
1) hook GameEngine::GetMaximumSacks (0x2DF420) → 返回 N（比如 12）
2) 循环调用 GameEngine::AddTransferSack (0x2DF2B0) N - 当前页数 次
3) 打开仓库 → 页签 12 个；随便动一下仓库触发 SaveTransferStash 落盘
```

⚠️ 必须保证 **GetMaximumSacks 的返回值 == 实际页对象数量**：
`GameEngine::GetTransferSack(int)`（`0x2DF2A0`）是裸的 `vector[i]`，**没有边界检查**，
上限大于实际页数时 UI 遍历页签会越界读 → 崩。

私人仓库同理：`Player::GetMaximumSacks`（`0x3D8FC0`，4/5/6/8）+ `Player::AddSack`（`0x3D8E40`）。

### 方案 2：放大每页网格（有限收益）

- 背包页：`AddSack` 用 `gGameEngine+0x40A0/A8` 的像素尺寸 ÷ 32px 得到 `sack+0x14/+0x18`；
  这两个 Vec2 来自 **`records/game/gameengine.dbr` 的 `UICharWindowInventorySack0/1DimsX/Y`**（`GameEngine::LoadFromDatabase` 里读），
  所以背包格子大小是**数据驱动**的，改库即可（走 mod，存档在 `save/<mod名>`）。
- 仓库页：`AddTransferSack` / `Player::AddSack` 都不设尺寸，`InventorySack` 构造只把格子像素设成 `32.0f`（`0x42000000`）；
  网格尺寸由 **exe 的 UI 代码调用 `InventorySack::SetDims(int pxW, int pxH, bool)`（`0x31FEA0`）** 时决定。
  要放大就 hook `SetDims` 改入参，但面板尺寸是 UI 自己的布局值，**可能只多出"看不见的格子"**，需要实测。

### 方案 3：不折腾进程

- 多建小号当仓库（每个角色有独立私人仓库 4~8 页 + 背包 6 页）。
- GD Stash 之类外部工具把装备导出到外部数据库。

### 风险清单

1. 补丁必须每次启动都挂：原版客户端读你的 `transfer.gst` 会按自己的上限截断页数，多出的页里的物品会丢，甚至崩。
2. 云存档会把扩容后的 `transfer.gst` 同步出去，另一台/队友没补丁就出事。
3. 加页要在打开仓库窗口之前完成（UI 按 `GetMaximumSacks` 建页签，按实际 vector 取内容）。
4. 放大网格后，老存档里正常坐标的物品不受影响；但新位置的物品一旦在没有补丁的客户端加载，会出现在网格外/被裁掉。
