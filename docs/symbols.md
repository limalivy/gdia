# 游戏更新后：符号定位与维护手册

> 适用对象：给 GDIB（原名 GDIA）做版本适配的人（或 agent）。
> 目标：游戏更新后，用最少步骤把 `preflight()` 需要的符号和版本指纹补齐；补不齐就让 GDIB 老实不启用。

---

## 0. 为什么需要这份文档

GDIB 优先用 **Game.dll / Engine.dll 的导出修饰名**（MSVC mangled name）定位接口。[game-version.json](../game-version.json) 记录当前适配版本，`src/game/symbols.cpp` 的 `kKnownModules` 和 `kSymbols` 用于运行时预检。
但有两件事会随更新变：

1. **文件变了** → 我们记录的版本指纹（文件大小 + PE 链接时间戳）对不上；
2. **签名变了** → 修饰名跟着变，`GetProcAddress` 就找不到。

`preflight()` 会在装钩子前核对指纹、必需导出和地址属性。检查失败时，已载入的主 DLL 会停止功能初始化。
所以更新后的维护工作 = 让预检重新通过 = 更新指纹 + 更新符号表。

---

## 1. 版本适配要更新的文件

- `game-version.json` 记录游戏显示版本、x64 架构、Steam 构建号和两个模块的文件大小与 PE 时间戳。
- `src/game/symbols.cpp` 同步更新 `kKnownModules` 和紧邻它的版本注释。按实际导出变化更新 `kSymbols`。
- `README.md` 同步更新安装章节的兼容版本。

```cpp
// 已适配版本：1.3.1.2（x64，Steam build 26655545）
const KnownModule kKnownModules[] = {
    {"Game.dll", 11383296ULL, 0x6AF774A6},
    {"Engine.dll", 4486656ULL, 0x6AF7742E},
};

// 一张表：预检（preflight）、解析（resolveSymbols）、装钩子（installHooks）都用它
const SymDef kSymbols[] = {
    {"Game.dll", "?Update@GameEngine@GAME@@QEAAXH@Z", 0x2D54B0, true, (void**)&p_update},
    ...
};
```

- `kKnownModules`：文件名、字节数、PE `TimeDateStamp`
- `kSymbols`：`{模块, 修饰名, 回退 RVA, 是否必需, 解析结果写到哪个指针}`；`required=false` 的缺失只降级、不阻止注入。
  加符号只改这一行——预检和解析会自动覆盖，不要再在别处抄名字串。
  `rva` 只在导出名缺失时兜底，跨版本一定错，仅用于对照；不想要兜底就写 `0`。

`./tools/check-game-version.ps1` 比对版本文件与 C++ 预检常量和版本注释。GitHub Actions 在编译前执行同一校验。游戏原始 DLL 保留在本机，只提交适配代码和版本记录。

---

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

## 6. 符号清单

### 必需导出

| # | 符号 | 作用 | 缺失后果 |
|---|---|---|---|
| 1 | `?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z` | 把物品读成字段化副本 | 无法入库 |
| 2 | `?CreateItem@Item@GAME@@SAPEAV12@AEBUItemReplicaInfo@2@@Z` | 从副本重建物品 | 无法取回 |
| 3 | `?AddItemAndReturnPoint@InventorySack@GAME@@QEAA?AVVec2@2@PEAVItem@2@@Z` | 把物品放进指定仓库格 | 取回失败 |
| 4 | `?GetPlayerTransfer@GameEngine@GAME@@QEAAAEAV?$vector@PEAVInventorySack@GAME@@@mem@@XZ` | 拿共享仓库页数组 | 整个仓库逻辑失效 |
| 5 | `?GetItemLevel@Item@GAME@@QEBAIXZ` | 物品等级 | 等级筛选/显示 |
| 6 | `?IsTransferOpen@GameEngine@GAME@@QEBA_NXZ` | 仓库是否打开（面板门槛） | 面板可能和玩家抢仓库 |
| 7 | `?FindNextPosition@InventorySack@GAME@@IEBA_NPEBVItem@2@AEAVRect@2@_N@Z` | 找空位 | 取回失败 |
| 8 | `?GetMainPlayer@GameEngine@GAME@@QEBAPEAVPlayer@2@XZ` | 世界是否加载 / 生成文本需要角色 | 世界判定失效 |
| 9 | `user32.dll` 的 `PeekMessageA` 与 `GetAsyncKeyState` | 消息队列与按键轮询 | 面板输入不可用 |
| 10 | `?AddItem@InventorySack@GAME@@QEAA_NAEBVVec2@2@PEAVItem@2@_N@Z` | **捕获钩子**（按格放） | 收不到装备 |
| 11 | `?AddItem@InventorySack@GAME@@QEAA_NPEAVItem@2@_N1@Z` | **捕获钩子**（按指针放） | 收不到装备 |
| 12 | `?Update@GameEngine@GAME@@QEAAXH@Z` | **每帧状态机钩子** | 面板/输入/暂停全失效 |
| 13 | `?SetTransferOpen@GameEngine@GAME@@QEAAX_N@Z` | 仅日志 | 无（可考虑删） |
| 14 | `Engine.dll` `?PauseGameTime@GAME@@YAXXZ` | 面板打开时暂停世界 | 面板开着世界照跑 |
| 15 | `Engine.dll` `?UnpauseGameTime@GAME@@YAXXZ` | 拦截外部恢复 | 可能被游戏恢复 |
| 16 | `Engine.dll` `?IsGameTimePaused@GAME@@YA_NXZ` | 判断是否已暂停 | 暂停状态判断 |
| 17 | `?IsHardcore@Player@GAME@@QEBA_NXZ` | 当前角色是否专家（HC） | 无法区分普通/专家，不入库（防止两种仓库串味） |

### 可选导出与降级

| 符号 | 作用 | 缺失后果 |
|---|---|---|
| `InventorySack::GetInventory` | 读取目标仓库页布局指纹，用于防幽灵占位与满页去重提示 | 降级跳过布局指纹校验 |
| `Item::GetBitmapName`、`GetBitmap` 及其各类实现 | 运行时图标路径 | 走离线 ARZ/ARC 图标 |
| `Engine.dll` 中 `GraphicsTexture::GetTexture`、`GetIsReadyToUse` | 从游戏纹理复制图标 | 走离线 ARZ/ARC 图标 |
| `Engine.dll` 中 `Singleton<ObjectManager>::Get`、`ObjectManager::DestroyObjectEx`、`DestroyPendingObjects`、`GetNumDeletedObjects` | 将未交付游戏世界的 `CreateItem` 临时物品交还引擎延迟销毁队列 | 自动降级，不调用引擎托管销毁 |
| `Engine.dll` `?Update@SoundManager@…`、`?Pause@SoundManager@…`、`?UnPause@SoundManager@…` | 面板打开时暂停音频 | 仍会暂停世界，只是音频不停 |
| `GameEngine::GetCloudStorage` | 读取游戏云存档设置 | 采用本地装备库 |
| `ItemEquipment`、`ItemArtifact` 类信息，`IsSoulbound`、`IsSoulboundInDBR` | 识别可存入的未绑定装备 | 入库保持关闭 |
| 地面拾取命令、世界移除、角色交付和原版移除命令相关导出 | 验证并转存单人游戏中的地面拾取 | 停用地面拾取转存 |

地面拾取接口的完整清单见 `kSymbols` 和 `groundPickupSymbolsReady()`。其中 `gEngine` 是数据导出，按可读数据页校验。新增接口时依赖导出名，新版本的地址必须重新核实。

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

## 8. 常见坑

- **同一个方法有多个重载**：`InventorySack::AddItem` 有两个（`Vec2` 和指针），两个都要勾，漏一个会漏收。
- **`const` 会进名字**：`QEAA` 和 `QEBA` 是两个名字，别看错。
- **按类导出的虚函数是一组**：`GetBitmap` / `GetBitmapName` / `GetUIDisplayText` 每个 Item 子类一份（`kBitmapExports` / `kBitmapNameExports` / `kDisplayTextExports`）。新增资料片如果加了物品子类，需要在列表里补——但**不要**改 vtable 槽位号：代码是按"导出实现地址"在运行时匹配槽位的，写死槽位必错。
- **装备右下角的镶嵌物小图不是 `GetUIBitmapOverlay`**：那块图是 `ItemEquipment::GetRelic()`（对象 `+0x1558`）返回的 `ItemRelic` 自己的 `GetBitmap()`，完整时取 `relicBitmap`、碎片时取 `shardBitmap`。`GetUIBitmapOverlay`/`GetRelicOverlayBitmap` 加载的是 `itemOverlayBitmap` / `itemOverlayBitmapPartial`（默认 `PartialRelicOverlay.tex`）状态标记，不是镶嵌物美术。GDIB 用副本里的 `materiaRecord` 离线查 ARZ 的 `relicBitmap`，不需要新增符号。
- **飞升（Ascendant）装备仍是 `ItemEquipment`**：`ascendant1/ascendant2` 只是 replica 字段，图标/文本走现有的 `ItemEquipment` 实现，不需要新符号；真正新增物品子类时再按上一条补列表。
- **文本类别也要实测，不能只校验导出符号**：1.3.1.2 实际生成的普通到传奇名称类为 `3..7`（旧映射为 `2..6`），`GetItemTextClass` 的默认返回值也是 `3`。旧映射会把传奇名称漏掉，显示成 `d211_ring` 这样的记录文件名，并使稀有度筛选和颜色错位。更新时同时检查 `core/text.cpp`、`core/query.cpp`、`ui/panel.cpp`；启动加载会优先使用缓存的游戏名称行，校正旧版已存下的错误名称。
- **新增资料片目录会被自动扫描**：游戏根下的 `gdx<数字>`（如以后的 `gdx4`）由 `platform::expansionDirs()` 发现，ARC/ARZ 加载和数据指纹都走它，不用改代码；只有新增 Item 子类才需要补导出列表。
- **不要新增硬编码 RVA**：预检只认导出名；写了 RVA 也不会被使用，还会误导后来人。
- **指纹对不上时不要绕**：直接改 `kKnownModules` 是**声明"这一版适配过"**，前提是你真的把符号和功能都验过。
- **改了 `Game.dll`/`Engine.dll` 里任何东西都会变指纹**（包括 Steam 校验后重新下载）。

---

## 9. 命令速查

```powershell
# 版本指纹
#   （见第 2 节）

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
