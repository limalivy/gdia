# 游戏更新后：符号定位与维护手册

> 适用对象：给 GDIB（原名 GDIA）做版本适配的人（或 agent）。
> 目标：游戏更新后，用最少步骤把 `preflight()` 需要的符号和版本指纹补齐；补不齐就让 GDIB 老实不启用。

---

## 0. 为什么需要这份文档

GDIB 优先用 **Game.dll / Engine.dll 的导出修饰名**（MSVC mangled name）定位接口。[game-version.json](../game-version.json) 记录当前适配版本，`src/game/abi/version_spec.h` 是版本指纹（`kKnownModules`）、结构体/偏移常量（`GameLayout`）、枚举映射（`GameEnumBridge`）与能力位图（`Capability`）的单一事实源（SSOT），`src/game/symbols.cpp` 集中登记 96 个 `kSymbols` 导出并在初始化阶段对 `ItemEquipment` 主虚表做 O(1) 槽位定位。
但有两件事会随更新变：

1. **文件变了** → 我们记录的版本指纹（文件大小 + PE 链接时间戳）对不上；
2. **签名变了** → 修饰名跟着变，`GetProcAddress` 就找不到。

`preflight()` 会在装钩子前核对指纹、必需导出和地址属性。检查失败时，已载入的主 DLL 会停止功能初始化。
所以更新后的维护工作 = 让预检重新通过 = 更新指纹 + 更新符号表。

---

## 1. 版本适配要更新的文件

- `game-version.json` 记录游戏显示版本、x64 架构、Steam 构建号和两个模块的文件大小与 PE 时间戳。
- `src/game/abi/version_spec.h` 同步更新 `kKnownModules`、紧邻的版本注释，以及（如布局发生变化）`GameLayout` / `GameEnumBridge`。
- `src/game/symbols.cpp` 按实际导出变化更新 `kSymbols`（所有业务代码已隔离在 `src/game/ports/` 之后，无需改业务编排层）。
- `README.md` 同步更新安装章节的兼容版本。

```cpp
// src/game/abi/version_spec.h
// 已适配版本：1.3.1.2（x64，Steam build 27562863）
inline constexpr KnownModule kKnownModules[] = {
    {"Game.dll", 11393536ULL, 0x6B289AE8u},
    {"Engine.dll", 4486656ULL, 0x6B289A69u},
};

// src/game/symbols.cpp
// 一张表：预检（preflight）、解析（resolveSymbols）、能力位计算与装钩子（installHooks）都用它
const SymDef kSymbols[] = {
    {"Game.dll", "?Update@GameEngine@GAME@@QEAAXH@Z", 0, true, (void**)&api().update},
    ...
};
```

- `kKnownModules`：文件名、字节数、PE `TimeDateStamp`。`x64` 目录中的 `Game.dll` 和 `Engine.dll` 各登记一条指纹。
- `kSymbols`：`{模块, 修饰名, 回退 RVA, 是否必需, 解析结果写到哪个指针, 是否数据导出}`；`required=false` 的缺失按 `Capability` 独立降级、不阻止注入。
  加符号只改这一行——预检、解析、能力位计算与 `verify-game-abi.py` 会自动覆盖，不要再在别处抄名字串。
  **`rva` 一律写 `0`**（离线单测 `tests/game_abi_test.cpp` 与 `tools/verify-game-abi.ps1` 会强制拦截任何非零硬编码 RVA，防止过时地址引发崩溃）。
- **架构门禁**：`build.ps1` 自动校验 `src/game/bridge.cpp`、`src/game/filter_runtime.cpp`、`src/app/frame.cpp` 不得绕过 `src/game/ports/` 直接访问 `game::api()` 或出现硬编码偏移。

`./tools/check-game-version.ps1` 比对版本文件与 C++ 预检常量和版本注释；`./tools/verify-game-abi.ps1` 一步核对全部符号签名、实机 DLL 导出表、缺失符号候选替代、物品子类虚表覆盖以及核心结构体二进制偏移。GitHub Actions 在编译前执行版本校验，并在 `-Test` 中执行离线 ABI 契约校验。游戏原始 DLL 保留在本机，只提交适配代码和版本记录。

---

## 1.5 游戏更新后一键体检（推荐入口）

游戏刚更新完，直接运行一条命令就能找出全部失效 API、版本指纹差异、新增物品子类以及结构体偏移变化：

```powershell
.\tools\verify-game-abi.ps1 -RequireGame
# 若游戏不在默认 Steam 目录：
.\tools\verify-game-abi.ps1 -RequireGame -GameDir "D:\SteamLibrary\steamapps\common\Grim Dawn"
```

脚本会自动完成：
1. **离线契约校验**：解码 `kSymbols` 全部 MSVC 修饰名并与 `src/game/api.h` 逐条核对参数个数（含隐式 `this` 与按值返回 `sret`）、返回值大类、数据导出标记、DXGI `Present1` 4 参数和 `winmm.dll` 180 转发导出。
2. **指纹与导出表核对**：检查 `Game.dll`、`Engine.dll`、`steam_api64.dll` 全部导出存在性与节区属性；任意符号失效时自动按 `方法名@类名` 或 `SteamAPI_<接口>_v*` 列出新版本候选替换导出。
3. **主虚表锚点与二进制偏移校验**：以 `??_7ItemEquipment@GAME@@6BObject@1@@` 为锚点自动发现并校验全部 `Item` 族主虚表（当前 71 个类）的 `RTTI=0`、`GetBitmapName=134`、`GetUIDisplayText=139`、`GetItemReplicaInfo=178` 一致性与无 ICF 碰撞；读取 `src/game/abi/version_spec.h` 全部 27 项 `GameLayout` 常量并通过 Capstone 反汇编校验：`ItemReplicaInfo` 最高偏移（`0x188` / `sizeof 0x190`）、`RemoveInventoryItemConfigCmd` 分配尺寸（`0x18`）、`LocalizationManager::GetLocalizationPath` 隐式 `sret`、`RTTI_ClassInfo::parent`（`+0x10`）、L1 样式覆写偏移（4 品质字段 + 双特效槽，确认已消除 `+0xB88` 写入）、4 组属性累加器栈尺寸、`ItemEquipment::ContributeRacialBonusDamage` + `HasRelic`/`HasEnchantment`、宠物门控与飞升宠物偏移（`0x13A0`/`0x1568->0x5B8`）、`Engine.dll!Actor::Detach`、12 个 `AttributePak`/`CombatAttribute` 虚槽及 `CharAttributeVal::AddToAccumulator` 1-based level 守卫。

---

### Steam 测试服与正式服同版本时的核对方法

`develop_test` 针对 Steam `playtest` 构建 **27562863**。`Engine::GetVersion` 返回 `v1.3.1.2 (x64)`，与正式服构建 26655545 一致。测试服的 `Game.dll` 增加了 10,240 字节，`Engine.dll` 长度未变，两个模块的 PE 时间戳都变了。安装时同时核对构建号和两个模块指纹，禁止混用。

以下以正式服代码登记的接口为基线。测试服仍提供 GDIB 使用的 75 个 Game 导出、21 个 Engine 导出和 14 个 Steam 云存档入口。即使修饰名仍在，更新时也要确认调用方和数据含义。

| 链路 | 构建 27562863 的核对依据 |
| --- | --- |
| 共享仓库 | `GetPlayerTransfer` 返回页指针向量的引用。`GetTransferSack` 从同一向量按 8 字节取页。两种 `AddItemToTransfer` 仍分别调用按坐标和按物品指针的 `InventorySack::AddItem`。自动寻位时原版向 `FindNextPosition` 传入 `checkReserved=false`。 |
| 副本与取回 | `ItemReplicaInfo` 大小仍为 `0x190`。`WriteProperties` 写出 10 个字符串和 8 个整数。`InitializeItem` 调用 `AddRelic` 时使用完成度和镶嵌种子，调用 `AddEnchantment` 时依次使用等级和附魔种子。`AddAscendantBonus` 使用第一条飞升记录和物品种子，副本保留两条飞升记录。 |
| 重掷与旧档 | 从 `GetItemReplicaInfo` 推导副本起点，再分别核对 `GetAffixRerolls` 和 `GetSeedRerolls`。原生词缀计数位于 `+0x17C`，对应旧档 `seedRerolls`。原生种子计数位于 `+0x180`，对应旧档 `affixRerolls`。这两个历史名称与原生含义相反，入库和重建必须对称。 |
| 图标和文本 | 71 个物品类主虚表的贴图名、显示文本和副本槽位分别为 134、139、178。`GameTextLine` 构造函数在 `+8` 初始化宽串，在 `+0x28`、`+0x30`、`+0x38` 写入处理标志、图标和缩放。`GetItemTextClass` 默认返回 3。 |
| 过滤与宠物 | 品质、双特效槽和四组属性累加器沿用现有布局。`CreateItemPetBonus` 在调用 `AttributePak::Merge` 前，从两个宠物加成对象分别取 `+0x28`。双稀有和特绿双稀有的掉落分类仍为 16、17。 |
| 图鉴 | GDX3 的部分 `modifiedSkillName` 以 `/database/records/` 开头，查索引时须与 `records/` 对齐。中文缺词仅补在本体及资料片的英文回退层，保留 Mod、官方中文和社区包覆盖顺序。 |

`-RequireGame` 会读取 `Engine::GetVersion` 引用的字符串，并把 `WriteProperties` 的字段顺序、传参方式及两个重掷 getter 与 `msvc_abi.h` 内的偏移断言比对。用 `./build.ps1 -Test -CodexGameDir <游戏目录>` 额外核对本机 ARZ 和 ARC 的图鉴数据及中英文覆盖。仓库交付、拾取和画面效果仍需在游戏中验证。

## 2. 第一步：取新版本的指纹

从游戏界面或发行方公告确认游戏版本。Steam 构建号从游戏所在库的 `steamapps/appmanifest_219990.acf` 读取 `buildid`。以下命令在本机读取 x64 DLL，将第一行改成实际安装路径。

```powershell
$gdiaGameX64 = 'C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\x64'
foreach ($gdiaModule in 'Game.dll', 'Engine.dll') {
    $gdiaPath = Join-Path $gdiaGameX64 $gdiaModule
    $gdiaReader = [IO.BinaryReader]::new([IO.File]::OpenRead($gdiaPath))
    try {
        if ($gdiaReader.ReadUInt16() -ne 0x5A4D) { throw "$gdiaPath 缺少 MZ 文件头" }
        $gdiaReader.BaseStream.Position = 0x3C
        $gdiaReader.BaseStream.Position = $gdiaReader.ReadUInt32()
        if ($gdiaReader.ReadUInt32() -ne 0x4550 -or $gdiaReader.ReadUInt16() -ne 0x8664) {
            throw "$gdiaPath 不是 x64 PE 模块"
        }
        $gdiaReader.BaseStream.Position += 2 # 跳过 COFF NumberOfSections
        $gdiaStamp = $gdiaReader.ReadUInt32()
        '{0} size={1} peTimestamp=0x{2:X8}' -f $gdiaModule, $gdiaReader.BaseStream.Length, $gdiaStamp
    } finally {
        $gdiaReader.Dispose()
    }
}
```

把读取到的字节数和 PE `TimeDateStamp` 同步填进版本文件与 `kKnownModules`。

---

## 3. 第二步：导出新版本的符号表

```powershell
python tools\dump_exports.py "<GD>\x64\Game.dll"   > research\game_exports_new.txt
python tools\dump_exports.py "<GD>\x64\Engine.dll" > research\engine_exports_new.txt
```

输出格式和仓库里的 `research/game_exports.txt` 一样：`<rva 8 位十六进制> <修饰名>`。

把上一版留着的表改名前先备份（`research/game_exports_<旧版本>.txt`），然后只比**名字**：

```powershell
$old = Get-Content research\game_exports_1311.txt | ForEach-Object { ($_ -split ' ',2)[1] }
$new = Get-Content research\game_exports_new.txt  | ForEach-Object { ($_ -split ' ',2)[1] }
Compare-Object $old $new | Where-Object SideIndicator -eq '<=' | Select-Object -First 50   # 旧有新无
```

`<=` 就是"这一版消失的名字"——其中命中 `kSymbols` 的就是要处理的。

---

## 4. 第三步：按类名找回候选

同名方法一般还在，只是**签名变了**（参数/const/返回值）。按"类名 + 方法名"搜新表：

```powershell
Select-String -Path research\game_exports_new.txt -Pattern 'Update@GameEngine@GAME'  | ForEach-Object { $_.Line }
Select-String -Path research\game_exports_new.txt -Pattern '@InventorySack@GAME@@'   | ForEach-Object { $_.Line }
```

修饰名怎么读（够用版）：

| 片段 | 含义 |
|---|---|
| `?方法@类@GAME@@` | 方法名 / 类名 / 命名空间 |
| 紧跟的 `Q…` / `U…` / `S…` | 普通成员 / 虚函数 / 静态成员 |
| 第 4 个字母 `A` / `B` | 非 const / const |
| `X` `H` `I` `_N` | 返回 void / 参数 int / 参数 unsigned / bool |
| `PEAV` `AEBV` `AEAV` `?AV` | 指针 / const 引用 / 引用 / 按值返回 |
| `?$vector@…@mem@@` | 容器类型（`mem` 是分配器名） |

例：`?Update@GameEngine@GAME@@QEAAXH@Z` = `GameEngine::Update(int)`，返回 void，非 const，普通成员。

- 如果找到的候选**参数不同**（比如多了个 `_N`），那就是签名真的变了，按新名字更新；
- 如果候选**完全找不到**，见第 7 节。

---

## 5. 第四步：改代码并验证

1. 按第 1 节更新版本记录与代码，运行 `./tools/check-game-version.ps1`。
2. 退出游戏，运行 `./build.ps1 -Test`。
3. `.\tools\install_proxy.ps1`；
4. `Start-Process 'steam://rungameid/219990'`，等约 15 秒；
5. 看 `%TEMP%\gdib.log`（代理载入日志在 `%TEMP%\gdib_proxy.log`）：

```
预检通过：版本指纹匹配，必需符号齐全，可选缺失 N
符号解析完成
钩子安装完成
OVERLAY ready
TOAST 注入成功提示
OVERLAY 已绘制 600 帧        ← 之后应持续增长
```

6. 功能自测：
   - 进世界 → `F8` 面板出现；
   - 共享仓库最后一页放一件装备，关闭仓库后确认面板计数加一；
   - 点「取回」并关闭面板，打开共享仓库核对装备。只有一页时在该页确认，有多页时严格在倒数第二页检查（满页时应暂停提示、不向前顺延，清理后自动继续）；
   - 面板打开时世界暂停、关闭后恢复；
   - 面板底部 IMM32 输入法状态栏与自绘候选词（含翻页）正常，全屏与窗口模式下均可输入中文。

预检失败会写明是哪一项，例如：

```
预检失败：缺符号 Game.dll!?GetItemLevel@Item@GAME@@QEBAIXZ
预检失败 1 项（可选缺失 5）→ 不装钩子、不建 overlay，游戏不受影响
```

---

## 6. 符号清单与能力分层

全部 98 个符号（96 个游戏/引擎导出 + 2 个 `user32.dll` 输入入口）登记于 `src/game/symbols.cpp`（`rva=0`），按 `src/game/abi/version_spec.h` 的 `Capability` 位图独立启用/降级；以下为必需导出与主要可选能力摘要：

### 必需导出（18 项：13 `Game.dll` + 3 `Engine.dll` + 2 `user32.dll`）

| # | 符号 | 作用 | 缺失后果 |
|---|---|---|---|
| 1 | `?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z` | 把物品读成字段化副本 | 无法入库 |
| 2 | `?CreateItem@Item@GAME@@SAPEAV12@AEBUItemReplicaInfo@2@@Z` | 从副本重建物品 | 无法取回 |
| 3 | `?GetPlayerTransfer@GameEngine@GAME@@QEAAAEAV?$vector@PEAVInventorySack@GAME@@@mem@@XZ` | 拿共享仓库页数组 | 整个仓库逻辑失效 |
| 4 | `?IsTransferOpen@GameEngine@GAME@@QEBA_NXZ` | 仓库是否打开（面板与回填门槛） | 面板可能和玩家抢仓库 |
| 5 | `?FindNextPosition@InventorySack@GAME@@IEBA_NPEBVItem@2@AEAVRect@2@_N@Z` | 找空位（含满页 200ms 有界轮询恢复） | 取回失败 |
| 6 | `?GetMainPlayer@GameEngine@GAME@@QEBAPEAVPlayer@2@XZ` | 世界是否加载 / 生成文本需要角色 | 世界判定失效 |
| 7 | `?IsHardcore@Player@GAME@@QEBA_NXZ` | 当前角色是否专家（HC） | 无法区分普通/专家，不入库 |
| 8 | `?GetItemLevel@Item@GAME@@QEBAIXZ` | 物品等级 | 等级筛选/显示 |
| 9 | `??_7ItemEquipment@GAME@@6BObject@1@@`（数据导出） | `ItemEquipment` 主虚表锚点（初始化 O(1) 定位 `GetUIDisplayText` 与 `GetBitmapName` 槽位） | 无法分派显示文本/贴图名 |
| 10 | `?GetUIDisplayText@ItemEquipment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z` | `GetUIDisplayText` 主虚表求槽锚点 | 无法生成本地化属性文本 |
| 11 | `?AddItem@InventorySack@GAME@@QEAA_NAEBVVec2@2@PEAVItem@2@_N@Z` | **捕获钩子**（按格放） | 收不到装备 |
| 12 | `?AddItem@InventorySack@GAME@@QEAA_NPEAVItem@2@_N1@Z` | **捕获钩子**（按指针放） | 收不到装备 |
| 13 | `?Update@GameEngine@GAME@@QEAAXH@Z` | **每帧状态机钩子** | 面板/输入/暂停全失效 |
| 14 | `Engine.dll` `?PauseGameTime@GAME@@YAXXZ` | 面板打开时暂停世界 | 面板开着世界照跑 |
| 15 | `Engine.dll` `?UnpauseGameTime@GAME@@YAXXZ` | 拦截外部恢复 | 可能被游戏恢复 |
| 16 | `Engine.dll` `?IsGameTimePaused@GAME@@YA_NXZ` | 判断是否已暂停 | 暂停状态判断 |
| 17–18 | `user32.dll` `PeekMessageA`、`GetAsyncKeyState` | 消息队列与按键轮询（统一经 `overlay::InputGate` 裁决） | 面板输入不可用 |

### 可选导出与按能力位独立降级

| 能力位 | 代表导出 | 作用 | 缺失后果 |
|---|---|---|---|
| `CapDisplayText` / `CapBitmapName` | `ItemEquipment::GetUIDisplayText`、`ItemEquipment::GetBitmapName` | 配合主虚表锚点 O(1) 动态分派所有物品子类 | 分别降级为离线 ARZ/ARC 兜底 |
| `CapObjectLifecycle` | `Engine.dll` `ObjectManager::*` | 将未交付游戏世界的 `CreateItem` 临时物品交还引擎延迟销毁队列 | 停止批量刷新，避免泄漏 |
| `CapPauseAudio` | `Engine.dll` `SoundManager::{Update,Pause,UnPause}` | 面板打开时暂停音频 | 仍暂停世界，音频不停 |
| `CapLiveLanguage` | `Engine.dll` `LocalizationManager::*` | 实时读取游戏运行期语言与汉化包路径 | 回退到 `options.txt` |
| `CapGroundPickup` | 地面拾取命令、世界移除、角色交付与原版移除命令（14 项） | 单人地面拾取自动入库 | 停用地面拾取转存 |
| `CapFilterL0` | `PassLootFilter`、`ToggleLootBeam`、`AppendDetailMapData`、`PlayDropSound`、`OnPickup`、`GetItemClassification(bool)` 等 | **零内存写入**核心过滤（显示/隐藏/静音/隐藏原版光柱与地图标记） | 停用装备过滤 |
| `CapFilterStatsFunc` | 4 组累加器、`Shield` getter、`ContributeRacialBonusDamage`、`HasRelic`、`HasEnchantment` + 离线 ARZ | 函数级精准属性（含 Mod 种族伤害与 ARZ `+全技能`） | 对应条件退化为 `Unavailable`（保护不被 `Hide` 误杀） |
| `CapFilterStatsLayout` | `HasPetBonus` + `HasAscendantBonus` 双布尔门控 + 宠物正例/防御/转换读取 | 宠物与防御上限/转换属性读取 | 仅影响宠物/转换/上限类精准条件 |
| `CapFilterVisualOverride` | `Engine.dll!Actor::Detach` + `version_spec.h` L1 品质写与双特效槽 | **L1 版本守卫**自定义光柱/小地图换色（已完全移除 `+0xB88` 写） | 换色样式退化为 `Keep`，L0 隐藏/显示/静音不受影响 |
| 基础可选 | `GameEngine::GetCloudStorage`、`GameInfo::GetModName`、`ItemEquipment`/`ItemArtifact`/`WeaponArmor_Shield` RTTI、`IsSoulbound*` | 云存档状态、活跃 Mod 识别与资源热载、装备入库准入 | 对应功能按安全默认值降级 |

> **已彻底淘汰的旧接口与高危路径**：`InventorySack::GetInventory`（红黑树遍历）、`SetTransferOpen`（仅日志钩子）、`GraphicsTexture::GetTexture` / `GetIsReadyToUse` / `Item*::GetBitmap` 与 256B `RenderTexture` COM 盲扫、`AddItemAndReturnPoint`、`SetCraftingDisplay`、`Item::GetDropClassification`、`Item+0xB88` 持久位写入、45 项运行期虚表探测字符串数组。

完整清单见 `src/game/symbols.cpp`（`kSymbols`）与 `src/game/abi/version_spec.h`。其中 `gEngine`、`vtableDefenseCap`、`vtableItemEquipment` 3 项为数据导出（`data=true`），按可读数据页校验。

---

## 7. 连候选都找不到怎么办

按优先级：

1. **确认是不是改成了内联/私有**：看同类名附近有没有语义相近的新名字（参数列表可能被合并）。
2. **反汇编定位**（`research/` 中的分析脚本，都基于同目录的 `pe.py`）：
   - `python research\annotate.py <dll> <起RVA> <止RVA>` —— 反汇编这一段并标注字符串/导出/IAT 引用，例如 `python research\annotate.py "<GD>\x64\Game.dll" 2d54b0 2d5560`；
   - `python research\callers.py <dll> <IAT RVA>` —— 列出所有经该 IAT 项发起的调用点（追"谁调了某个 API"）；
   - `python research\strings.py <dll> [out.json]` —— 重新生成字符串 + 交叉引用索引；
   - 在 `research/` 中运行 `python sigs.py` —— 用脚本内预设的旧版本目标算特征码，在版本之间对齐函数；
   - `research/game_exports.txt`、`research/game_str.json` 是 **1.3.0.8** 时期的对照物，可用来比对"同一个类在旧版长什么样"。
3. **抄旧 RVA 是最后手段，而且只能当线索**：`kSymbols` 里的 `rva` 字段是历史遗留，跨版本一定错，仅用于在 IDA/objdump 里跳过去对照，**不要**指望它能在新版本里调通（导出名取到了就不会用 RVA）。
4. **判断这个功能值不值得保**：
   - 影响"收装备/取回"的，必须找到，否则 GDIB 没有意义；
   - 只影响显示/音频的，直接改成 `required=false`，让它降级。

---

## 7.5 如何快速找出正确 API 并安全调用（实操速查）

当需要新增游戏交互能力，或某个既有接口在版本更新后失效时，按以下 5 步闭环定位与验证，避免凭猜测写签名导致静默坏数据或崩溃：

### 第一步：找入口符号（先导出表，再交叉引用）

1. **优先按类名/关键词扫导出表**：Grim Dawn 的 `Game.dll`（2.5 万+ 导出）和 `Engine.dll`（6 千+ 导出）几乎导出所有核心类方法。用 `python tools\dump_exports.py "<GD>\x64\Game.dll"` 导出后按 `@ClassName@GAME@@` 或语义词（如 `Stash`、`Transfer`、`Inventory`、`Replica`、`Pickup`、`Remove`）过滤。
2. **用字符串定位未知类**：若不知道类名，用 `python research\strings.py "<GD>\x64\Game.dll"` 搜索界面标签（如 `tagTransmuted`）、DBR 字段名（如 `itemClassification`）或日志串（如 `"Destroying object"`），顺着引用函数反汇编找到所属类和调用链。
3. **追调用方 / 被调方**：用 `python research\annotate.py "<GD>\x64\Game.dll" <起RVA> <止RVA>` 反汇编目标函数（自动标注导出名、IAT 和字符串），或用 `python research\callers.py` 找谁在调用某个 `Engine.dll` API。

### 第二步：解码修饰名并核对 x64 MSVC ABI

先用 Windows `dbghelp.dll`（或 `verify-game-abi.py`）把修饰名解码成完整 C++ 原型，再严格按 Windows x64 MSVC ABI 映射成 C 函数指针：

| 情况 | 修饰名特征 | 寄存器分配（Windows x64） | 常见陷阱 |
|---|---|---|---|
| 普通 / 虚成员函数 | `QEAA` / `QEBA` / `UEAA` / `UEBA` / `IEBA` | `RCX = this`，显式参数从 `RDX`, `R8`, `R9`, 栈 依次排列 | 漏写 `this` 或把成员函数误当自由函数 |
| 静态成员 / 自由函数 | `SA...` / `YA...` | 无 `this`，第 1 显式参数在 `RCX` | 多写了一个 `void* self` |
| **按值返回非平凡类/结构** | 返回类型段含 `?AV` / `?AU`（如 `AddItemAndReturnPoint` 返回 `?AVVec2@2@`） | `RCX = this`，**`RDX = 隐式 sret 输出指针`**，第 1 显式参数顺移到 **`R8`**，`RAX` 返回输出指针 | **最易崩溃**：按表面参数写成 `(this, arg1)` 会把垃圾寄存器当指针解引用 |
| 构造函数 / 析构函数 | `??0` / `??1` | 构造返回 `this`（`RAX`）；析构返回 `void` | 栈上构造前必须从原版 `new` 调用点反汇编确认对象真实字节数（如 `RemoveInventoryItemConfigCmd` = `0x18`） |
| 数据导出（全局指针） | 含 `@@3...EA`（如 `?gEngine@GAME@@3PEAVEngine@1@EA`） | `GetProcAddress` 返回的是**变量地址**（即 `Engine**`），需解引用一次 | 误当成函数指针，或在预检里按可执行页检查失败（`SymDef::data` 必须设为 `true`） |
| COM / DXGI 虚表钩子 | 无修饰名，按接口定义槽位 | 严格对照 SDK 头文件（如 `<dxgi1_2.h>`）核对全部参数 | 漏参（如 `Present1` 漏掉 `UINT PresentFlags`）会让后续指针参数错位 |

### 第三步：反汇编核对每个参数的真实语义与结构体布局

**仅靠参数类型（如两个 `bool` 或多个 `unsigned int`）绝不能猜语义**，必须反汇编前 30–80 条指令确认：

1. **逐个核对寄存器去向**：确认 `DL`/`R8B`/`R9B` 控制的是哪个分支（例如 `InventorySack::AddItem(Vec2 const&, Item*, bool)` 中 `R9B == 0` 才会调用 `Item::PlayDropSound`，从而确认它是 `skipSound`；`FindNextPosition` 第 4 个 `bool` 为 `true` 会检查预约矩形导致幽灵占位，必须传 `false`）。
2. **核对虚函数是否被子类覆写**：扫导出表和主虚表（多继承对象如 `Item` 的 `+0x000` 主虚表符号是 `??_7<Cls>@GAME@@6BObject@1@@`，不是次基类 `??_7<Cls>@GAME@@6B@`）。有子类覆写时必须通过对象动态探测主虚表槽位调用，不能直接调用基类导出地址。
3. **核对跨模块容器与结构体布局**：
   - `std::basic_string`（MSVC 32 字节 SSO）：**必须按 `cap < 16`（`wstring` 按 `cap < 8`）判断内联或堆指针，严禁按 `size` 判断**；释放时 `< 4096B` 走 `free`，`>= 4096B` 走 32 字节对齐反查 `[ptr - 8]`；统一使用 `src/game/abi/msvc_abi.h` 的严格版 `tryReadMsvcString` / `tryWriteMsvcString` / `tryBuildItemReplica`。
   - 复杂结构体（如 `ItemReplicaInfo` `0x190`）：对照 `operator=`、`WriteProperties`、`InitializeItem` 反汇编核对总尺寸与每一个参与初始化的字段（例如 `var1` 供 `AddRelic`、`enchantmentLevel` 供 `AddEnchantment`）。
   - `mem::vector<T>` 容器：统一用 `MsvcVectorView<T>::valid(maxCount, outCount)` 核对边界与元素对齐，不再在业务层手动遍历原生红黑树（`std::map`）。

### 第四步：安全封装与生命周期约束

- 新符号统一登记到 `src/game/symbols.cpp` 的 `kSymbols`（`rva` 写 `0`，非核心能力标 `required = false` 并映射到 `src/game/abi/version_spec.h` 的 `Capability` 位图），函数指针集中在 `src/game/api.h`，布局常量集中在 `version_spec.h::GameLayout`，外部交互一律封装在 `src/game/ports/`（业务层 `bridge.cpp` / `filter_runtime.cpp` / `app/frame.cpp` 禁止直接访问 `game::api()` 或偏移常量）。
- `Item::CreateItem` 产出的未交付临时对象必须通过 `game::ports::ManagedItem`（`ObjectManager::DestroyObjectEx`）交还引擎延迟销毁队列，禁止直接释放内存或调内部析构。
- Hook 内保持最短路径，不写复杂业务；涉及重入时用 `thread_local` 或显式状态标志防护。

### 第五步：写回归测试并双重验收

1. 在 `tests/game_abi_test.cpp` 中补充 `static_assert` 布局/签名断言与离线替身测试。
2. 在 `tools/verify-game-abi.py` 中补充新结构体偏移或虚表不变量检查。
3. 运行 `.\tools\verify-game-abi.ps1 -RequireGame` 与 `.\build.ps1 -Test`，全部通过后再做实机游戏日志与功能验证。

---

## 8. 常见坑

- **同一个方法有多个重载**：`InventorySack::AddItem` 有两个（`Vec2` 和指针），两个都要勾，漏一个会漏收。
- **`const` 会进名字**：`QEAA` 和 `QEBA` 是两个名字，别看错。
- **主虚表初始化 O(1) 槽位定位**：`GetBitmapName` 与 `GetUIDisplayText` 已不再维护 45 项子类导出列表；初始化时在 `ItemEquipment` 主虚表（`??_7ItemEquipment@GAME@@6BObject@1@@`）前 `kItemVtableProbeMax`（200）槽中唯一查找 `ItemEquipment::GetBitmapName` 与 `ItemEquipment::GetUIDisplayText` 的槽号（拒绝 ICF 多槽碰撞），运行期直接通过传入物品自身主虚表按槽号分派，`verify-game-abi.py` 自动扫全 `Game.dll` 验证 71 个 `Item` 族主虚表槽位一致。
- **装备右下角的镶嵌物小图不是 `GetUIBitmapOverlay`**：GDIB 用副本里的 `materiaRecord` 离线查 ARZ（含活跃 Mod `.arz`）的 `relicBitmap`/`shardBitmap`，再从 ARC（含活跃 Mod `.arc`）加载，不需要任何额外游戏渲染/纹理符号。
- **飞升（Ascendant）装备仍是 `ItemEquipment`**：`ascendant1/ascendant2` 是 replica 字段，图标/文本走 `ItemEquipment` 主虚表槽位，`+全技能` 走离线 ARZ 聚合，种族伤害走 `ContributeRacialBonusDamage`。
- **文本类别也要实测，不能只校验导出符号**：1.3.1.2 实际生成的普通到传奇名称类为 `3..7`（旧映射为 `2..6`），`GetItemTextClass` 的默认返回值也是 `3`。旧映射会把传奇名称漏掉，显示成 `d211_ring` 这样的记录文件名，并使稀有度筛选和颜色错位。更新时同时检查 `core/text.cpp`、`core/query.cpp`、`ui/panel.cpp`；启动加载会优先使用缓存的游戏名称行，校正旧版已存下的错误名称。
- **新增资料片与活跃 Mod 目录会被自动扫描**：游戏根下的 `gdx<数字>` 由 `platform::expansionDirs()` 发现；当前活跃 Mod 名经 `GameInfo::GetModName` 实时获取并传入 `arz::openAll` / `arc::openAll` 自动热重载，无需硬编码 Mod 列表。
- **按值返回非平凡类/结构会占用 `RDX` 作为隐式 `sret`**：如 `LocalizationManager::GetLocalizationPath` 返回 `std::string`，真实 x64 调用约定是 `(RCX=locMgr, RDX=outStdString*)`，少写输出指针参数会导致立即崩溃。
- **MSVC `std::string`/`std::wstring` SSO 必须看 `cap` 而非 `size`**：长串被重新赋短串后 `cap` 仍 `>= 16`（宽串 `>= 8`），`buf` 里存的是堆指针而非字符，按 `size` 判断会把指针字节当文字读出。所有跨模块读写统一通过 `src/game/abi/msvc_abi.h` 的严格版 `tryReadMsvcString` / `tryWriteMsvcString` / `tryBuildItemReplica`（失败即拒绝，杜绝静默丢词缀）。
- **`Item` 多继承有两个虚表符号**：对象首地址 `+0x000` 是主虚表 `??_7<Cls>@GAME@@6BObject@1@@`，而不是次基类虚表 `??_7<Cls>@GAME@@6B@`，反汇编查虚表槽位时别看错符号。
- **严禁把基类空桩用于虚表锚定（MSVC `/OPT:ICF` 陷阱）**：`Item::GetBitmapName`（空 `ret`）在 `Game.dll` 中与 1,574 个函数合并；初始化求槽只以非平凡的 `ItemEquipment::GetBitmapName` / `ItemEquipment::GetUIDisplayText` 为锚点，且 `findUniqueSlotInVtable()` 要求目标地址在同张虚表中仅出现 1 次。
- **`buildReplica` 不要只照抄旧工具字段**：更新版本时对照 `ItemEquipment::InitializeItem` 与 `ItemReplicaInfo::WriteProperties`，确保像 `var1`（镶嵌物完成度）和 `enchantmentLevel` 这类参与重建的字段不被遗漏。
- **COM / DXGI 钩子必须按 SDK 头文件核对完整参数**：如 `IDXGISwapChain1::Present1` 是 4 参数 `(This, SyncInterval, PresentFlags, pPresentParameters)`，漏掉 `PresentFlags` 会让后续指针参数错位。
- **不要保留硬编码回退 RVA**：`kSymbols` 中 `rva` 一律为 `0`（已由 `tests/game_abi_test.cpp` 与 `tools/verify-game-abi.ps1` 强制校验）；历史 RVA 跨版本一定过时，跳进去必崩。
- **指纹对不上时不要绕**：直接改 `kKnownModules` 是**声明"这一版适配过"**，前提是你真的把符号和功能都验过。
- **改了 `Game.dll`/`Engine.dll` 里任何东西都会变指纹**（包括 Steam 校验后重新下载）。

---

## 9. 命令速查

```powershell
# 版本指纹
#   （见第 2 节）

# 一键 ABI / 符号 / 实机 DLL 体检（游戏更新后优先运行）
.\tools\verify-game-abi.ps1 -RequireGame

# 仅离线 ABI 契约校验（无游戏环境 / CI）
.\tools\verify-game-abi.ps1 -Offline

# 导出符号表
python tools\dump_exports.py "<GD>\x64\Game.dll"   > research\game_exports_new.txt
python tools\dump_exports.py "<GD>\x64\Engine.dll" > research\engine_exports_new.txt

# 按类/方法搜
Select-String -Path research\game_exports_new.txt -Pattern '@InventorySack@GAME@@' | ForEach-Object { $_.Line }

# 新旧对比（只列消失的）
$old = Get-Content research\game_exports_old.txt | % { ($_ -split ' ',2)[1] }
$new = Get-Content research\game_exports_new.txt | % { ($_ -split ' ',2)[1] }
Compare-Object $old $new | ? SideIndicator -eq '<='

# 构建 / 安装 / 启动 / 看日志
.\tools\check-game-version.ps1
.\build.ps1 -Test
.\tools\install_proxy.ps1
Start-Process 'steam://rungameid/219990'
Get-Content "$env:TEMP\gdib.log" -Tail 30
```
