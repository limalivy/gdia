# GDIB 装备存储格式（2 GSV + 4 WAL / GSV2）

核心思想：**稳定字段与描述分家**、**本地与云端单一真相源彻底隔离**、**双槽主档 + 双写 WAL（2 GSV + 4 WAL）**。主存档采用双端锚定紧凑装备帧（GSV2），增量采用 Ping-Pong 轮写预写日志（WAL v2）；多机 Steam 云冲突完全交由 Steam 客户端官方启动弹窗统一裁决，盒内不再维护本机云镜像、滚动历史归档或冲突合并界面。完整架构与故障状态机见 [极简双槽存储架构设计方案](store-v3-design.md)。

| 文件 | 内容 | 写入时机 | 损坏后果 |
|---|---|---|---|
| `vault_1.gsv` / `vault_2.gsv`（本地 `%LOCALAPPDATA%\GDIB\` 或 Steam `gdib/`） | 对称双槽装备本体主存档（GSV2，仅含还原必需 + IAGD 全字段） | 首次建库、满阈值/取空单文件原子切代、一次性旧档升级、IAGD 直写导入 | 对槽前代 + 前代 WAL 核对 `baseContentHash` 自动无损重建；空基线主档凭 WAL 自动重建 |
| `vault_1a.wal` / `vault_1b.wal`、`vault_2a.wal` / `vault_2b.wal` | 每代独立的双槽 Ping-Pong 预写日志（WAL v2，`GDIAWH02`/`GDIAWR02`） | 入库、取回、删除在 `a`/`b` 槽严格交替写全量增量；切代后自然废弃旧代 WAL | 单槽损坏/0 字节静默回退另一完好槽；双槽同损按最长合法连续前缀恢复并弹非阻塞 `[W114]`，保持可写 |
| `items.desc.db`（本地 `%LOCALAPPDATA%\GDIB\` 或 `%LOCALAPPDATA%\GDIB\steam\<SteamID>\`） | 名称/属性文本/图标名（SQLite schema v2，纯本机派生可重建） | 捕获时增量写一条；「刷新缓存」或索引修复全量异步重建 | 空库/缺行，刷新或一键修复即重建，绝不影响装备本体 |
| 旧版 `items.gsv`（升级后 128 B 占位标记） | 一次性升级完成后写入的 `formatVer=3, flags=0x5550` 升级占位头 | 仅现役单槽 GSV2 老用户首次自动升级成功落盘 6 槽后写入 | 拦截其他设备未更新的旧版 GDIB 误写分叉（`[E204]`）；新版识别到该标记且新主档未到时提示等待同步（`[E301]`） |

装备描述（名称、属性行）会随游戏补丁、汉化包变化，所以**永远不写进 `vault_*.gsv`**；刷新缓存只重写 `items.desc.db`，装备本体一个字节都不动。

取回队列仅保存在当前进程内存，点击「取回」不修改任何存档文件；只有在共享仓库真实接收装备后才向当前活跃 WAL 的对槽写入移除记录。进程退出或重启后，未交付的排队请求自动取消，不再使用或读取任何旧版 `return.pending` 文件。

库存设计上限为 50 万件。主档与 WAL 各自沿用 100 MiB 的单文件读取上限。新增前按紧凑编码后的合并体积判断，接近上限时扣除已删除的帧；超限时拒绝新增，仍可删除已有装备以释放主档空间。

---

## 1. `vault_*.gsv`（GSV2）

采用对称双槽 `vault_1.gsv`（Set 0）与 `vault_2.gsv`（Set 1），不绑定代数奇偶性，按 `generation` 大小决定活跃主档，每次切代单文件原子写向对槽 `1 - activeSet`。

```text
+-------------------------------------------------------------------------+
| [Section 1] File Header (Primary Anchor)                         64 B   |
+-------------------------------------------------------------------------+
| [Section 2] Self-Synchronizing Item Frame Stream          Variable Size |
|   Item Frame #0 [FrameHdr 16B | CompactPayload | PayCrc 4B]             |
|   Item Frame #1 ...（按 itemId 升序紧密排列，零空槽）                     |
+-------------------------------------------------------------------------+
| [Section 3] File Footer (Mirror Anchor)                          64 B   |
+-------------------------------------------------------------------------+
```

### 1.1 双端锚点（Header 与 Footer 共享同一 64 字节自然对齐结构）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | u8[8] | `magic` | Header: `{0x89,'G','D','S','V',0x00,0x0D,0x0A}`；Footer: `{0x89,'G','D','E','N','D',0x0D,0x0A}` |
| 8 | u16 | `formatVer` | 当前 `2`；`3` + `flags=0x5550` 且全零内容保留为旧 `items.gsv` 升级占位标记；其余 `> 2` 立即触发 `[E204]` 高版本拦截 |
| 10 | u16 | `flags` | 正常主档与空占位为 `0`；旧 `items.gsv` 升级占位标记为 `0x5550` |
| 12 | u32 | `nextId` | 下一个待分配装备 ID（纳入 `crc32` 保护，加载时与活跃最大 ID 与 WAL 历史 ID 取上界） |
| 16 | u64 | `vaultId` | 建库时生成的高熵 64 位随机库 ID（占位文件为 `0`） |
| 24 | u64 | `generation` | 单调递增切代代数（空占位为 `0`，有效主档 `>= 1`，每次切代 `+1`） |
| 32 | u64 | `snapshotId` | 每次新快照生成的独立 64 位随机 ID（占位文件为 `0`） |
| 40 | u64 | `contentHash` | 独立 64 位逻辑内容摘要（按 `itemId` 升序对 `itemId + payLen + rawPayload` 计算，不含帧尾 CRC） |
| 48 | u64 | `streamBytes` | Section 2 记录流精确字节数 |
| 56 | u32 | `itemCount` | 预期有效装备总件数 |
| 60 | u32 | `crc32` | 对 `[0,60)` 的 CRC32 |

### 1.2 装备帧（16 字节帧头 + 变长载荷 + 4 字节帧尾）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | u8[4] | `sync` | `{0x89, 'G', 'I', 0x0A}` |
| 4 | u8 | `frameVer` | 当前 `1` |
| 5 | u8 | `frameFlags` | 帧级标志，当前 `0` |
| 6 | u16 | `payLen` | 紧凑载荷字节数，合法区间 `[8, 4096]` |
| 8 | u32 | `itemId` | 装备唯一单调 ID（`1 .. 0xFFFFFFFE`） |
| 12 | u32 | `hdrCrc` | 对 `[0,12)` 的 CRC32 |
| 16 | … | `payload` | Compact Payload，见 1.3 |
| `16+payLen` | u32 | `payCrc` | 覆盖 `frame[0 .. 16+payLen)`（含帧头与完整载荷）的 CRC32 |

### 1.3 Compact Payload（全 27 项字段无损保真 + 未知 TLV 透传）

- **结构**：`fieldMask (u32 LEB128, 1..5 B)` → 必选高频区（`seed` 定长 4 B、`timeMs` u64 LEB128、`baseRecord` CompactStr）→ 稀疏可选区（按 `fieldMask` 位序仅写出非零/非空字段）→ 可选扩展 TLV（当 `bit 31 = 1`）。
- **`fieldMask` 位分配**：
  - `bit 0..6`：`prefixRecord`、`suffixRecord`、`cloudId`、`modifierRecord`、`relicBonus`、`rawFlags`（完整 32 位 varint，`bit0=hardcore`）、`ascendant1`。
  - `bit 7..13`：`seedRerolls`、`relicSeed`（定长 4 B）、`materiaRecord`、`var1`、`transmuteRecord`、`stackSize`（默认 `1`，仅 `!= 1` 时写出，无损支持 `0` 及任意 `u32`）、`affixRerolls`。
  - `bit 14..22`：`enchantmentRecord`、`enchantmentSeed`（定长 4 B）、`enchantmentLevel`、`ascendant2`、`materiaCombines`、`prefixRarity`、`mod`、`reserved0`、`reserved1`。
  - `bit 23..30`：保留必须为 `0`。
  - `bit 31`：`hasExtension`（尾部 `[tag: varint][len: varint][bytes]` 扩展序列，未知 tag 原样透传不丢弃）。
- **`CompactStr`**：
  - 常规路径：`[ctrl: u8][bodyLen: u8][bodyBytes]`。`ctrl bit7` 表示末尾自动补 `.dbr`，`bit6..0`（`0x00..0x41`）查 66 项只读静态目录前缀表（`0x00` 原样 UTF-8 兜底，还原后上限 255 B）。
  - 地面拾取 GUID 压缩：`ctrl == 0x7F` 表示标准大写 `pickup:{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}`，紧跟 16 字节原始 GUID 二进制（100% 无损还原）。

### 1.4 严格校验、无损自愈与高版本保护

- **严格整文件校验（`parseGsv2Strict`）**：双端锚点魔数、版本、CRC32 与全部元数据一致、`bytes.size() == 128 + streamBytes`、逐帧校验无重复 ID、`itemCount` 与 `contentHash` 精确吻合且 `nextId >= maxItemId + 1`；`generation == 0 && itemCount == 0 && streamBytes == 0` 识别为合法占位槽。
- **自动自愈闭环**：
  1. 新库未切代前若 `vault_1.gsv` 损毁，凭同代空基线 WAL（`baseItemCount == 0 && baseContentHash == emptyHash`）自动重建 128 B 空主档，并汇入 Step 4 衔接可能已存在的下一代。
  2. 活跃主档损毁或半同步未到、但对槽前代主档与前代 WAL 完好且合并摘要精确匹配当代相邻 WAL 的 `baseContentHash` / `baseItemCount` 时，自动无损重建并写回对槽（永不原地覆写唯一有效主档）。
  3. 仅在不可单步自愈的半同步（`[E301]`）、双主档全损（`[E308]`）、旧档升级失败（`[E701]`）或物理读写/锁失败（`[E206]`/`[E207]`/`[E208]`/`[E212]`）时进入只读，并在面板提供一键脱困动作（`RetryReload` / `ForceContinueOldBase` / `ResetEmptyVault`）。
- **未来更高版本（v3+）前向拦截**：全量扫描 6 槽（及旧键升级探测）中的任意高版本主档或 WAL，立即进入只读 `[E204]` 保护现场并提示更新 GDIB。

---

## 2. `items.desc.db`（SQLite schema v2）

纯缓存与查询索引，删了不影响装备本体。使用 `SQLITE_THREADSAFE=1` 编译，支持渲染线程只读查询与后台线程异步落盘并行。

```sql
CREATE TABLE meta(k TEXT PRIMARY KEY, v TEXT);          -- schema="2" / stats_ver="2" / data_stamp / vault_id
CREATE TABLE item_desc(
  id          INTEGER PRIMARY KEY,  -- 对应 vault_*.gsv 的 id
  hardcore    INTEGER NOT NULL,     -- 0=普通, 1=专家
  level_req   INTEGER NOT NULL,
  rarity_idx  INTEGER NOT NULL,     -- 稀有度筛选索引
  rarity_cls  INTEGER NOT NULL,     -- 名称行类别
  type_label  TEXT NOT NULL,        -- 中文化装备类型标签
  flags       INTEGER NOT NULL,     -- 位标志（镶嵌、飞升等）
  name        TEXT NOT NULL,        -- 显示名（含 ^X 颜色码）
  name_lines  INTEGER NOT NULL,
  bitmap      TEXT NOT NULL,        -- 离线 ARZ bitmap 字段，按需查图标用
  search_text TEXT NOT NULL,        -- 预归一化小写全文检索字段
  content_key BLOB                  -- 装备紧凑载荷的 128 位身份摘要
);
CREATE TABLE item_stats(
  id         INTEGER PRIMARY KEY,
  stats_blob BLOB NOT NULL          -- 预解析属性行紧凑二进制，供自定义标量函数 gdib_stat_match 查询
);
CREATE TABLE item_detail(
  id         INTEGER PRIMARY KEY,
  lines_blob BLOB NOT NULL          -- 完整显示文本行，选中/对比时按需读取
);
```

复合索引：`idx_desc_hc_lv_id(hardcore, level_req DESC, id DESC)`、`idx_desc_hc_type(hardcore, type_label, level_req DESC, id DESC)`、`idx_desc_hc_rar(hardcore, rarity_idx, level_req DESC, id DESC)`、`idx_desc_hc_name(hardcore, name, id)`。

- **多版本/多机自动适配**：`meta.vault_id` 与逐件 128 位 `content_key` 确保无论本地切库还是 Steam 冲突弹窗切换任意版本，`descFill()` 均可自动复用匹配项、剔除孤儿项、按主档重建变化项骨架并提示刷新缓存。
- **增量写与删除**：捕获一件时本体与描述同步写入；取回/删除时按 ID 删除三张表对应行；完整载入时按有效装备表 O(1) 清理孤儿 ID，空闲页达阈值自动 `VACUUM`。
- **分帧重建与后台异步落盘**：点「刷新缓存」或「修复检索索引」时由后台线程写入 `items.desc.db.tmp` 并原子替换，完成后释放常驻内存属性行。

图标为渲染线程按规范化贴图路径去重的按需懒加载 LRU 纹理池（上限 512 张），全部通过本体、资料片及当前活跃 Mod 的 ARC + ARZ 离线加载。

---

## 3. 旧版存档一次性升级

- **现役单槽 GDIB v2（`items.gsv` + `items.wal`）自动升级**：仅当同模式下 6 个新槽全部缺失（或首次写 `vault_1.gsv` 中断留残片且其余 5 槽缺失）时执行一次。若旧 `items.gsv` 缺失，仍补查一次 `items.wal`（高版本进 `[E204]`，有效正代旧日志进 `[E301]` 等待旧主档就位再重试，避免半同步期间误建新库屏蔽旧库）。若旧 `items.gsv` 存在，先校验其状态（若已是 `v3/0x5550` 升级标记则进入 `[E301]` 情形 A 等待同步；若为其他高版本则 `[E204]`；若损坏或为远古 v1 `GDIASV01` 则保留原文件不动并报 `[E701]` 提供跳过新建空库按钮）。快乐路径重放完整匹配的旧 `items.wal`（允许旧日志任意位置包含合法 `OP_CHECKPOINT` 帧），先写 `vault_1.gsv (gen=2)` 作为提交点，再尽力补齐 `vault_2.gsv (gen=1)` 与 4 个空占位，全部写完后向旧 `items.gsv` 写入 128 B 升级占位头拦停旧版 GDIB。
- **远古遗留目录与文件**：不再读取、迁移或校验旧版 GDIA 目录（`%LOCALAPPDATA%\GDIA\`、`gdia/items.gsv`）、本机旧云镜像（`steam\<id>\items.gsv` / `history\`）及 `migration.meta` / `migration.receipt`。

---

## 4. 不变式（改格式时必须守住）

1. `vault_*.gsv` 里**不允许**出现名称、属性文本、图标；它们只在 `items.desc.db`。
2. 任何一次「刷新缓存」都不应写入 `vault_*.gsv` 或 `vault_*.wal`。
3. 装备帧内 `hdrCrc` 与 `payCrc` 先算后写，每次写入永远落向非活跃槽位（WAL 写对槽 `1 - activeWalSlot`，切代写对槽 `1 - activeSet`），绝不原地修改当前唯一活跃槽；严禁对整文件做流式压缩或动态字典。
4. 新版本字段通过 `fieldMask` 或 `bit 31` 扩展 TLV 演进，所有既有装备属性字段（含 `rawFlags`、`reserved0/1` 与未知 TLV）必须无损透传；检测到高于当前支持版本的主档或 WAL 时必须触发 `[E204]` 禁止覆写。
5. 任何一次「入库」「取回」返回成功后，变更必须已落盘（本地同目录 `.tmp` + `FlushFileBuffers` + `MoveFileExW` 替换确认 / Steam `FileWrite` 确认）；写失败时遵循“绝不污染目标槽、绝不翻槽、绝不改内存、绝不锁只读”原则。
6. `nextId` 只允许增大，必须综合主档 `nextId` 与匹配 WAL 历史所有增删 ID 上界，不允许复用已分配 ID；`nextId` 耗尽时仅拒新增，仍允许取回和删除。
7. 严禁因存在正代新 WAL（`baseGeneration >= 1`）时回退重跑旧 `items.gsv` 升级；严禁在 `[E301]` 情形 A（仅同步到 `v3` 升级标记或仅见旧 `items.wal` 缺旧主档）提供重置或强开按钮；所有破坏性恢复动作在落盘前必须校验动作归属并复核底层关键槽未发生变化。

---

## 5. 本地与 Steam 单一真相源隔离

- **完全同构、零分支**：本地模式（`LocalFsBackend`）与 Steam 模式（`SteamRemoteBackend`）共享同一套 2 GSV + 4 WAL 核心引擎（`VaultEngine`），业务与 UI 层零感知。
- 游戏内关闭云存档（`GetCloudStorage() == false`）→ 只直接读写本地磁盘 `%LOCALAPPDATA%\GDIB\vault_*.{gsv,wal}`，零 Steam API 调用。
- 游戏内开启云存档（`GetCloudStorage() == true`）→ 只通过 `ISteamRemoteStorage` 读写 `gdib/vault_*.{gsv,wal}`，本机 `%LOCALAPPDATA%\GDIB\steam\<SteamID>\` 下**仅放** `items.desc.db` 与 `library.lock`，不再保存任何 `.gsv`/`.wal` 镜像或 `history\`。
- 当游戏内开启云存档而 Steam 客户端关闭云同步时，仍通过 `ISteamRemoteStorage` 正常读写本机 Steam 目录（经阶段 0 实机验证），仅在面板展示非阻塞提示 `[W113]`；未连接 Steam 时只读提示 `[E205]`。
- 本地与云端彻底隔离，不执行跨模式自动搬迁；在主菜单切换游戏内云存档开关时自动热切换对应装备库。

---

## 6. `vault_*.wal`（预写日志 v2）

> 新引擎仅写出 `OP_ADD(1)` 与 `OP_REMOVE(2)`，彻底废弃三步 `OP_CHECKPOINT(3)` 协议；解析器仅在一次性读取旧版 `items.wal` 升级时兼容合法 `OP_CHECKPOINT` 帧。

### 6.1 文件头（64 字节）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | char[8] | `magic` | ASCII `GDIAWH02` |
| 8 | u32 | `version` | 当前 `2`（`> 2` 触发 `[E204]` 高版本拦截） |
| 12 | u32 | `headerCrc` | 覆盖全部 64 字节（计算时本字段置 0） |
| 16 | u64 | `baseVaultId` | 绑定的 GSV2 主档 `vaultId`（空占位为 `0`） |
| 24 | u64 | `baseGeneration` | 绑定的 GSV2 主档 `generation`（空占位为 `0`） |
| 32 | u64 | `baseSnapshotId` | 绑定的 GSV2 主档 `snapshotId`（空占位为 `0`） |
| 40 | u64 | `baseContentHash` | 绑定的 GSV2 主档 `contentHash` |
| 48 | u32 | `baseItemCount` | 对应主档装备件数 |
| 52 | u32 | `baseNextId` | 对应主档 `nextId` |
| 56 | 8B | `reserved` | 全 `0`（IAGD 导入包为 `IAGDIMP1`） |

### 6.2 变长记录帧（28 字节帧头 + 载荷）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | char[8] | `sync` | ASCII `GDIAWR02` |
| 8 | u32 | `seq` | 帧序号，从 `1` 严格连续递增 |
| 12 | u8 | `op` | `1`=入库（`OP_ADD`）、`2`=取回/删除（`OP_REMOVE`） |
| 13 | u8 | `flags` | 保留 `0` |
| 14 | u16 | `payloadLen` | 载荷字节数（`0..4096`） |
| 16 | u32 | `itemId` | 装备 ID |
| 20 | u32 | `headerCrc` | 对 `[0,20)` 的 CRC32 |
| 24 | u32 | `payloadCrc` | 对载荷 `[28, 28+payloadLen)` 的 CRC32 |
| 28 | … | `payload` | `OP_ADD` 复用 Compact Payload；`OP_REMOVE` 为 0 字节 |

### 6.3 Ping-Pong 轮写、连续前缀恢复与单文件切代

- **延迟首提交**：全新空库写入第一件装备前零写入；首件入库时严格按“先写 `vault_1.gsv` 空主档 + 4 槽占位，最后写含第 1 帧的 `vault_1a.wal`”顺序落盘。
- **稳态轮写**：每次增删将完整增量写入当前代的对槽 `1 - activeWalSlot`，成功后翻槽；写失败绝不翻槽、不改内存、不锁只读。
- **连续前缀解析（`parseWalV2Prefix`）**：从偏移 64 起按 `seq = 1, 2, ...` 严格顺序逐帧校验，遇截断或 CRC 失败立刻停止，保留合法前缀 `1..k`。单槽损坏或 0 字节时静默采用另一完好槽；同代双槽均损坏时取较长前缀并弹非阻塞 `[W114]`，保持可写，后续写入自然覆写对槽修复。
- **单文件原子切代**：满 **500 条**（软阈值）标记待切代，关仓且空闲时执行；满 **600 条**（硬阈值）或库存归零时立即尝试切代（切代失败绝不改判已落盘的本次存取）。切代仅向对槽 `1 - activeSet` 单次写入新一代主档，成功后内存先接管新主表再清空增量，无需向磁盘/Steam 写空 WAL。

---

## 7. IAGD 待导入文件

Helper 在 `%LOCALAPPDATA%\GDIB\import` 内写临时文件，刷盘后改名为 `iagd.wal`。GDIB 每次启动检查一次，统一按后端的 `importTag` 原子认领为 `iagd.local.wal` 或 `iagd.<SteamID>.wal`。

- 复用 WAL v2 的 64 字节头（偏移 56 为 `IAGDIMP1`）与连续 `OP_ADD` 帧（`seq = itemId = 1..总件数`），整批严格校验与 `0x49414744` 32 字节指纹多集合去重抵扣。
- **直接单文件原子提交**：已有库直接原子写向对槽 GSV（无需经过 WAL 二次合并）；全新空库首次导入按“先写含全量导入装备的 `vault_1.gsv (gen=2)`，再尽力补齐 `vault_2.gsv (gen=1)` 与 4 个空占位，绝不写旧键升级标记”的顺序提交，导入后天然 0 条 WAL，成功后自动删除已认领导入包。
