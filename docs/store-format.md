# GDIA 装备存储格式（v1）

替换原来的「每件一个 `.gdi` 文件」。核心思想：**稳定字段与描述分家**。

| 文件 | 内容 | 写入时机 | 损坏后果 |
|---|---|---|---|
| `%LOCALAPPDATA%\GDIA\items.gsv` | 装备本体主存档（只含还原必需 + iagd 字段） | WAL 合并 / 压缩 | 按块隔离，最多丢一件 |
| `%LOCALAPPDATA%\GDIA\items.wal` | 装备增量预写日志（变长帧 + 双重 CRC） | 入库、取回、删除；满阈值后合并清空 | 按帧隔离，最多丢损坏单条 |
| `%LOCALAPPDATA%\GDIA\items.desc.db` | 名称/属性文本/图标名（SQLite） | 捕获时增量写一条；「刷新缓存」全量重建 | 空库/缺行，刷新即重建 |

装备描述（名称、属性行）会随游戏补丁、汉化包变化，所以**永远不写进 `items.gsv`**；刷新缓存只重写 `items.desc.db`，装备本体一个字节都不动。

列表的 `[已取回]` 标记仅保存在内存，不加入这两个文件。点击后立即标记并禁用按钮，完成回填后移除记录；未完成的装备重启后恢复为可取回。

---

## 1. `items.gsv`

### 1.1 文件头（64 字节）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | char[8] | `magic` | ASCII `GDIASV01` |
| 8 | u32 | `version` | 当前 `1` |
| 12 | u32 | `blockSize` | `2048`（写在头里，将来升版本可换大小） |
| 16 | u32 | `slotCount` | 槽位总数（含空闲），压缩时减少 |
| 20 | u32 | `headerCrc` | 对 `[0,20)` 的 CRC32 |
| 24 | u64 | `createTimeMs` | Unix 毫秒 |
| 32 | u32 | `nextId` | id 计数器提示，每次入库写入。不在 `headerCrc` 覆盖内：读到 `0` 或落后于现存最大 id 时按 `max(提示, 最大 id+1)` 兜底 |
| 36 | 28B | `reserved` | 全 0 |

### 1.2 槽位块（固定 2048 字节）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | u32 | `state` | `0`=空闲 `1`=占用（其它值视为损坏） |
| 4 | u32 | `len` | payload 有效长度，必须 ≤ 2036 |
| 8 | u32 | `crc32` | 对整块 2048 字节计算，计算时本字段按 0 处理 |
| 12 | … | `payload` | 见 1.3，剩余字节必须为 0 |

**块是自描述的**：只要 `state==1 && crc32 通过 && len 合法` 就读，不需要任何全局计数。所以写坏一个块只会丢那一件。头只有 64 字节，入库时为了写 `nextId` 要改一次，但真正的写热点仍然只有那一个块。

### 1.3 payload（顺序、变长）

| 类型 | 字段 | 说明 |
|---|---|---|
| u32 | `id` | 单调递增、不复用（图标文件按它命名） |
| u32 | `flags` | bit0 = hardcore，其余保留 |
| u32 | `seed` | |
| u32 | `seedRerolls` | iagd `RerollsUsed` |
| u32 | `affixRerolls` | iagd `AffixRerollsUsed` |
| u32 | `relicSeed` | |
| u32 | `enchantmentSeed` | |
| u32 | `enchantmentLevel` | |
| u32 | `var1` | iagd `UNKNOWN` |
| u32 | `stackSize` | iagd `StackCount` |
| u32 | `materiaCombines` | iagd 同名字段（本版本恒 0） |
| u32 | `prefixRarity` | iagd 同名字段（本版本恒 0） |
| u64 | `timeMs` | 入库时间（Unix 毫秒） |
| u32 | `reserved0` | 0 |
| u32 | `reserved1` | 0 |
| str | `baseRecord` | |
| str | `prefixRecord` | |
| str | `suffixRecord` | |
| str | `modifierRecord` | |
| str | `materiaRecord` | |
| str | `relicBonus` | iagd `RelicCompletionBonusRecord` |
| str | `enchantmentRecord` | |
| str | `transmuteRecord` | |
| str | `ascendant1` | iagd `AscendantAffixNameRecord` |
| str | `ascendant2` | iagd `AscendantAffix2hNameRecord` |
| str | `mod` | 当前 mod 名（未接，先空串） |
| str | `cloudId` | 地面拾取操作标识（`pickup:{GUID}`），其他来源通常为空串 |

`str = u8 len + UTF-8 字节`，`len ≤ 128`。典型一件 ≈ 250 B，块内空余 1.7 KB 就是冗余；最坏（12 个字段全 128 B）≈ 1.6 KB，仍放得下。

### 1.4 读写规则

- **加载**：校验头 → 一次读完 `slotCount × 2048` 字节 → 逐块校验，空闲槽进 free-list。`crc` 不过 / `len` 越界 / payload 解析失败 → 丢弃该件并计数，该槽一并回收，其它件照常。
- **入库**：优先复用空闲槽（内存 free-list），没有就在文件尾追加一块；写整块 2048 字节 → 写头（更新 `nextId`）→ `FlushFileBuffers`。块先、头后：中途断电不会让头指向一个不存在的块。
- **取回**：把该块改写为 `state=0`、`len=0` 并重算 CRC，槽位回收，然后 `FlushFileBuffers`。
- **压缩**：加载和取回后，空库缩回 64 字节。其余库在空槽至少 16 个且不少于有效槽时回收空间。只搬移原始装备块，保留装备 ID、顺序和 `nextId`。本地文件先刷盘临时副本，再持锁原子替换。Steam 确认压缩快照后更新本机备份。压缩失败时原库的空槽仍可复用。自动压缩后的快照上限为 100 MiB。
- **清块失败**：`storeRemove` 返回 `false` 时不删内存记录、不删图标文件（保持与磁盘一致），面板继续显示这件并打告警日志——宁可让用户看见重复，也不能静默删掉再让它重启后「复活」。
- **id**：跨重启单调。`nextId` 存在文件头里，加载时取 `max(头里的值, 现存最大 id + 1)`；删掉最高号再重启也不复用（图标文件按 id 命名，复用会串图）。
- **落盘**：入库和取回之后都 `FlushFileBuffers`（实测 0.08 ms/次）。不刷的话最后一次写只躺在系统缓存里，断电就丢——丢一次「取回」的后果是游戏里一件 + 库里一件的**重复**。

---

## 2. `items.desc.db`（SQLite）

纯缓存，删了不影响装备本体。

```sql
CREATE TABLE meta(k TEXT PRIMARY KEY, v TEXT);          -- schema / data_stamp / built_at
CREATE TABLE item_desc(
  id        INTEGER PRIMARY KEY,   -- 对应 items.gsv 的 id
  name      TEXT,                  -- 显示名（含 ^X 颜色码）
  rarity    INTEGER,
  level_req INTEGER,
  bitmap    TEXT                   -- GetBitmapName，取图标用
);
CREATE TABLE item_line(
  item_id INTEGER, ord INTEGER, cls INTEGER, text TEXT,
  PRIMARY KEY(item_id, ord)
);
```

- **增量写**：捕获一件时，`items.gsv` 写块与 `items.desc.db` 的 `item_desc`/`item_line` 行在同一次捕获里一起落盘（同时更新 `meta.data_stamp`）。否则重启后新装备没有名称/属性，而指纹不变、面板也不会提示刷新。
- **删除**：取回时按 ID 删除描述行。如果删除受阻，补清后再写入新描述。主库完整载入时会清理孤儿行。空闲页至少 16 页且占到一半时自动执行 SQLite 压缩。
- **重建**：写 `items.desc.db.tmp`（`journal_mode=OFF, synchronous=OFF`，单事务批量插入）→ 关闭 → `MoveFileEx(..., MOVEFILE_REPLACE_EXISTING)` 原子替换。
- **加载**：只读打开，两条 SELECT 一次性读进内存；任何 SQL 错误都视为「缓存不可用」→ 空描述，其它功能照常。
- **过期判定**：`meta.data_stamp` 与当前游戏数据指纹不一致（或缺库）→ 面板显示「游戏数据已更新」，提示刷新缓存。

图标缓存按装备 ID 清理。主库完整载入时会清理孤儿图标。删除受阻时暂停写入新的磁盘图标，后续入库或取回时重试。

---

## 3. 迁移

一次性脚本，不在程序里做：

```powershell
python tools\migrate_gdi.py            # 读 items\*.gdi v4 → 写 items.gsv + items.desc.db
python tools\migrate_gdi.py --dry-run  # 只统计，不写文件
```

脚本完成后旧目录 `items\` 原样保留，确认新库能正常用再手动删。

---

## 4. 不变式（改格式时必须守住）

1. `items.gsv` 里**不允许**出现名称、属性文本、图标；它们只在 `items.desc.db`。
2. 任何一次「刷新缓存」都不应写入 `items.gsv`。
3. 块内的 CRC 覆盖整块（含 state/len），写块时先算后写，绝不原地改半个块。
4. 新版本只允许在 payload 尾部追加字段，并把 `version` 加一；老版本读到 `len` 就停。
5. 任何一次「入库」「取回」返回成功后，`items.gsv` 必须已经落盘（`FlushFileBuffers`）：块写完刷一次，不能只靠系统写回缓存。
6. `nextId` 只允许增大，不允许从文件里读回一个更小的值去复用 id。

## 5. Steam Cloud

- 游戏内关闭 Cloud Saving 时，GDIA 使用原来的本地库。游戏内和 Steam 客户端都开启云存档时，GDIA 用原版 AppID 219990 的 Steamworks 接口读写主装备库 `gdia/items.gsv` 与增量预写日志 `gdia/items.wal`。
- Steam 在游戏启动前同步并处理版本冲突。GDIA 读取 Steam 选中的主库与 WAL，并校验 WAL 文件头绑定的主库 CRC。首次没有云文件时，可以导入旧本地库一次，原文件保留。首次导入会在本机记下归属账号。
- 云模式的备份与派生缓存按 Steam 账号放在 `%LOCALAPPDATA%\GDIA\steam\<账号ID>`。备份仅用于恢复。Steam 返回的主库或 WAL 与本机备份不同时，旧描述和图标缓存会失效，可在游戏内点「刷新缓存」重建描述。
- `STEAM WAL …已提交` / `WAL 合并完成` 表示 Steam API 已接收变更。合并提交主库与清空 WAL 时使用 `BeginFileWriteBatch` / `EndFileWriteBatch`（缺失时自动降级）。
- 如果取回已交给游戏而 Steam 写入失败，当前会话只重试清块。重启后若 Steam 选中的快照仍含同一条未确认记录，GDIA 暂停装备操作，请根据日志和原版共享仓库确认该装备的归属。Steam 主库缺失、损坏，或主库与 WAL 分叉无匹配检查点时保留本机备份并暂停写入。

## 6. 地面拾取恢复副本

`pickup.pending` 放在当前装备库的本机目录。它保存一个带 CRC 的装备块，在移除游戏内原件之前写入。正式装备块写入后清理副本。如果启动时仍有副本，GDIA 会通过 `cloudId` 检查正式库是否已有对应条目，并等待玩家核对原角色上的装备。

## 7. `items.wal`（预写日志）

本地模式与 Steam 模式共用同一套变长帧 WAL 格式，主存档 `items.gsv` 格式保持不变。

### 7.1 文件头（64 字节）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | char[8] | `magic` | ASCII `GDIAWH01` |
| 8 | u32 | `version` | 当前 `1` |
| 12 | u32 | `headerCrc` | 覆盖全部 64 字节（计算时本字段按 0 处理） |
| 16 | u64 | `baseCreateTimeMs` | 绑定的 `items.gsv` 头中 `createTimeMs` |
| 24 | u32 | `baseCrc32` | 绑定的 `items.gsv` 整库 CRC32 |
| 28 | u32 | `baseSlotCount` | 对应主库槽位数 |
| 32 | u32 | `baseNextId` | 对应主库 `nextId` |
| 36 | 28B | `reserved` | 全 0 |

### 7.2 变长记录帧（28 字节帧头 + 载荷）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | char[8] | `sync` | ASCII `GDIAWR01`（坏帧头后重同步扫描标记） |
| 8 | u32 | `seq` | 帧序号，从 `1` 递增 |
| 12 | u8 | `op` | `1`=入库（`OP_ADD`）、`2`=取回/删除（`OP_REMOVE`）、`3`=合并准备标记（`OP_CHECKPOINT`） |
| 13 | u8 | `flags` | 保留 `0` |
| 14 | u16 | `payloadLen` | 载荷字节数（`0..2036`） |
| 16 | u32 | `itemId` | 装备 ID（`OP_CHECKPOINT` 为 `0`） |
| 20 | u32 | `headerCrc` | 对 `[0,20)` 的 CRC32 |
| 24 | u32 | `payloadCrc` | 对载荷 `[28, 28+payloadLen)` 的 CRC32 |
| 28 | … | `payload` | `OP_ADD` 复用 1.3 payload；`OP_REMOVE` 为 0 字节；`OP_CHECKPOINT` 为 4 字节 `targetMainCrc` |

### 7.3 容错与合并规则

- **单条损坏隔离**：载荷损坏时按已验证的 `payloadLen` 精确跳过该条；帧头损坏时向后扫描下一个合法 `GDIAWR01` 帧头重新对齐，只丢失损坏记录。发现损坏时保留 `items.wal.corrupt` 诊断副本并在载入后自动合并自愈。
- **自动合并时机**：WAL 累计满 **1000 条**（软阈值）时标记待合并，在游戏主线程共享仓库关闭且空闲时自动合并回 `items.gsv`（不新增游戏钩子或游戏 API 调用）；若未关仓持续写入至 **1200 条**（硬阈值）或库存归零，则立即强制合并。
- **三步合并协议**：写 `OP_CHECKPOINT(targetMainCrc)` → 提交合并后的 `items.gsv`（顺带完成空槽压缩）→ 将 `items.wal` 重置为绑定新主库 CRC 的 64 字节空头。若在主库提交后、清 WAL 前中断，重启检测到 `targetMainCrc == mainCrc` 直接重置旧 WAL，无重复或复活风险。
- **主库与 WAL 冲突恢复**：若因多端云同步冲突或手工替换单文件导致主库与 WAL 不匹配（且无匹配 `OP_CHECKPOINT`），启动时只读载入主库并保护本机备份不覆写，由面板顶部「处理存档冲突」提供两种一键恢复方式（执行前自动留存 `*.conflict` 本机备份）：① **抢救 WAL 新增装备并恢复使用**（自动按本体指纹去重主库已有同件、忽略针对主库的删除记录，合并后重置 WAL）；② **仅保留主存档，放弃冲突 WAL**（直接重置空 WAL 恢复可写）。
