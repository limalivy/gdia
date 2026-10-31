# GDIA 装备存储格式（v1）

替换原来的「每件一个 `.gdi` 文件」。核心思想：**稳定字段与描述分家**。

| 文件 | 内容 | 写入时机 | 损坏后果 |
|---|---|---|---|
| `%LOCALAPPDATA%\GDIA\items.gsv` | 装备本体（只含还原必需 + iagd 字段） | 入库、取回 | 按块隔离，最多丢一件 |
| `%LOCALAPPDATA%\GDIA\items.desc.db` | 名称/属性文本/图标名（SQLite） | 只在「刷新缓存」 | 空库，刷新即重建 |

装备描述（名称、属性行）会随游戏补丁、汉化包变化，所以**永远不写进 `items.gsv`**；刷新缓存只重写 `items.desc.db`，装备本体一个字节都不动。

---

## 1. `items.gsv`

### 1.1 文件头（64 字节，只在创建时写）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | char[8] | `magic` | ASCII `GDIASV01` |
| 8 | u32 | `version` | 当前 `1` |
| 12 | u32 | `blockSize` | `2048`（写在头里，将来升版本可换大小） |
| 16 | u32 | `slotCount` | 槽位总数（含空闲） |
| 20 | u32 | `headerCrc` | 对 `[0,20)` 的 CRC32 |
| 24 | u64 | `createTimeMs` | Unix 毫秒 |
| 32 | 32B | `reserved` | 全 0 |

### 1.2 槽位块（固定 2048 字节）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | u32 | `state` | `0`=空闲 `1`=占用（其它值视为损坏） |
| 4 | u32 | `len` | payload 有效长度，必须 ≤ 2036 |
| 8 | u32 | `crc32` | 对整块 2048 字节计算，计算时本字段按 0 处理 |
| 12 | … | `payload` | 见 1.3，剩余字节必须为 0 |

**块是自描述的**：只要 `state==1 && crc32 通过 && len 合法` 就读，不需要任何全局计数。所以写坏一个块只会丢那一件，文件头也不需要在每次入库时改写（没有全局写热点）。

### 1.3 payload（顺序、变长）

| 类型 | 字段 | 说明 |
|---|---|---|
| u32 | `id` | 单调递增、不复用（图标文件按它命名） |
| u32 | `flags` | bit0 = hardcore，bit1 = cloudSynced，其余保留 |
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
| str | `cloudId` | 云同步 id（未接，先空串） |

`str = u8 len + UTF-8 字节`，`len ≤ 128`。典型一件 ≈ 250 B，块内空余 1.7 KB 就是冗余；最坏（12 个字段全 128 B）≈ 1.6 KB，仍放得下。

### 1.4 读写规则

- **加载**：校验头 → 一次读完 `slotCount × 2048` 字节 → 逐块校验。`crc` 不过 / `len` 越界 / payload 解析失败 → 丢弃该件并计数，其它件照常。
- **入库**：优先复用空闲槽（内存 free-list），没有就在文件尾追加一块；写整块 2048 字节。
- **取回**：把该块改写为 `state=0`、`len=0` 并重算 CRC，槽位回收。
- **id**：由文件内部单调分配，删除不回收 id，避免图标文件串号。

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

- **重建**：写 `items.desc.db.tmp`（`journal_mode=OFF, synchronous=OFF`，单事务批量插入）→ 关闭 → `MoveFileEx(..., MOVEFILE_REPLACE_EXISTING)` 原子替换。
- **加载**：只读打开，两条 SELECT 一次性读进内存；任何 SQL 错误都视为「缓存不可用」→ 空描述，其它功能照常。
- **过期判定**：`meta.data_stamp` 与当前游戏数据指纹不一致（或缺库）→ 面板显示「游戏数据已更新」，提示刷新缓存。

---

## 3. 迁移

一次性脚本，不在程序里做：

```powershell
python gdia\tools\migrate_gdi.py            # 读 items\*.gdi v4 → 写 items.gsv + items.desc.db
python gdia\tools\migrate_gdi.py --dry-run  # 只统计，不写文件
```

脚本完成后旧目录 `items\` 原样保留，确认新库能正常用再手动删。

---

## 4. 不变式（改格式时必须守住）

1. `items.gsv` 里**不允许**出现名称、属性文本、图标；它们只在 `items.desc.db`。
2. 任何一次「刷新缓存」都不应写入 `items.gsv`。
3. 块内的 CRC 覆盖整块（含 state/len），写块时先算后写，绝不原地改半个块。
4. 新版本只允许在 payload 尾部追加字段，并把 `version` 加一；老版本读到 `len` 就停。
