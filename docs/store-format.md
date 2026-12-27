# GDIB 装备存储格式（v2 / GSV2）

核心思想：**稳定字段与描述分家**，主存档采用**双端锚定 + 自同步紧凑装备帧**（替代旧版 2048 B 定长槽），配合 **WAL v2** 预写日志实现高抗损与低磁盘占用。品牌升级为 GDIB（恐怖黎明装备盒子）后，正式存储迁移至独立目录与独立 Steam 云键，使冻结的旧版 `GDIA.dll` 无法直接覆写正式存档。

| 文件 | 内容 | 写入时机 | 损坏后果 |
|---|---|---|---|
| `%LOCALAPPDATA%\GDIB\items.gsv`（云端 `gdib/items.gsv`） | 装备本体主存档（GSV2，仅含还原必需 + iagd 全字段） | WAL 合并 / 旧档自动迁移 / 抢救确认 | 按帧自同步隔离，单帧损坏最多丢一件 |
| `%LOCALAPPDATA%\GDIB\items.wal`（云端 `gdib/items.wal`） | 装备增量预写日志（WAL v2，协议常量保留 `GDIAWH02`/`GDIAWR02`） | 入库、取回、删除；满阈值后合并清空 | 按帧隔离，最多丢损坏单条 |
| `%LOCALAPPDATA%\GDIB\items.desc.db` | 名称/属性文本/图标名（SQLite） | 捕获时增量写一条；「刷新缓存」全量重建 | 空库/缺行，刷新即重建 |
| 云端 `gdib/migration.meta` & 本机 `migration.receipt` | 128 B 迁移凭据（含账号、源强摘要、目标身份与阶段） | GDIA → GDIB 迁移时写入 | 崩溃重启后复用同一目标身份并幂等补锁 |
| 云端 `gdia/items.gsv`（128 B `GDIBTOMB`） | 旧云键禁写墓碑（GSV2 头 + 永久保留版本 `0xFFFE` + 偏移 16 `GDIBTOMB`） | 目标新库回读验证并归档原件后写入 | 冷启动旧版 GDIA（v1/开发版）全部拒写暂停 |

装备描述（名称、属性行）会随游戏补丁、汉化包变化，所以**永远不写进 `items.gsv`**；刷新缓存只重写 `items.desc.db`，装备本体一个字节都不动。

取回队列仅保存在内存。尚未交付的排队请求会在重启后取消。本地与 Steam 模式均在交付前将 `return.pending` 写入当前库的本机目录，若交付结果未能确认，重启后暂停写入，等待玩家核对。

库存设计上限为 50 万件。主档与 WAL 各自沿用 100 MiB 的单文件读取上限。新增前按紧凑编码后的合并体积判断，接近上限时扣除已删除的帧。普通库存无需逐件扫描。超限时拒绝新增，仍可删除已有装备以释放主档空间。

---

## 1. `items.gsv`（GSV2）

同路径 `items.gsv` 通过文件头/尾魔数与版本号区分 v1 / v2 / 未来版本（v3+）。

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
| 8 | u16 | `formatVer` | 当前 `2`；`0xFFFE` 永久保留给 `GDIBTOMB` 已迁移墓碑；其余 `> 2` 立即触发高版本拦截提示升级 GDIB |
| 10 | u16 | `flags` | 保留 `0` |
| 12 | u32 | `nextId` | 下一个待分配装备 ID（纳入 `crc32` 保护，加载时仍与活跃最大 ID 与 WAL 历史 ID 取上界） |
| 16 | u64 | `vaultId` | 建库时生成的高熵 64 位随机库 ID |
| 24 | u64 | `generation` | 单调递增合并代数（空库初始 `1`，每次合并 `+1`） |
| 32 | u64 | `snapshotId` | 每次新快照生成的独立 64 位随机 ID（同一次提交失败重试沿用原目标 ID） |
| 40 | u64 | `contentHash` | 独立 64 位逻辑内容摘要（按 `itemId` 升序对 `itemId + payLen + rawPayload` 计算，不含帧尾 CRC，免疫 CRC32 余数恒等性） |
| 48 | u64 | `streamBytes` | Section 2 记录流精确字节数 |
| 56 | u32 | `itemCount` | 预期有效装备总件数 |
| 60 | u32 | `crc32` | 对 `[0,60)` 的 CRC32 |

### 1.2 自同步隔离装备帧（16 字节帧头 + 变长载荷 + 4 字节帧尾）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | u8[4] | `sync` | `{0x89, 'G', 'I', 0x0A}`（自同步起始魔数） |
| 4 | u8 | `frameVer` | 当前 `1` |
| 5 | u8 | `frameFlags` | 帧级标志，当前 `0` |
| 6 | u16 | `payLen` | 紧凑载荷字节数，合法区间 `[8, 4096]` |
| 8 | u32 | `itemId` | 装备唯一单调 ID（`1 .. 0xFFFFFFFE`） |
| 12 | u32 | `hdrCrc` | 对 `[0,12)` 的 CRC32 |
| 16 | … | `payload` | Compact Payload，见 1.3 |
| `16+payLen` | u32 | `payCrc` | 覆盖 `frame[0 .. 16+payLen)`（含帧头与完整载荷）的 CRC32；兼作取回确认指纹 |

### 1.3 Compact Payload（全 27 项字段无损保真 + 未知 TLV 透传）

- **结构**：`fieldMask (u32 LEB128, 1..5 B)` → 必选高频区（`seed` 定长 4 B、`timeMs` u64 LEB128、`baseRecord` CompactStr）→ 稀疏可选区（按 `fieldMask` 位序仅写出非零/非空字段）→ 可选扩展 TLV（当 `bit 31 = 1`）。
- **`fieldMask` 位分配**（按 27,487 件真实装备存档字段频率排序）：
  - `bit 0..6`（高频低 7 位，绝大多数装备掩码仅占 1 B）：`prefixRecord`、`suffixRecord`、`cloudId`、`modifierRecord`、`relicBonus`、`rawFlags`（完整 32 位 varint，`bit0=hardcore`）、`ascendant1`。
  - `bit 7..13`：`seedRerolls`、`relicSeed`（定长 4 B）、`materiaRecord`、`var1`、`transmuteRecord`、`stackSize`（默认 `1`，仅 `!= 1` 时写出，无损支持 `0` 及任意 `u32`）、`affixRerolls`。
  - `bit 14..22`：`enchantmentRecord`、`enchantmentSeed`（定长 4 B）、`enchantmentLevel`、`ascendant2`、`materiaCombines`、`prefixRarity`、`mod`、`reserved0`、`reserved1`。
  - `bit 23..30`：保留必须为 `0`。
  - `bit 31`：`hasExtension`（尾部 `[tag: varint][len: varint][bytes]` 扩展序列，未知 tag 原样透传不丢弃）。
- **`CompactStr`**：
  - 常规路径：`[ctrl: u8][bodyLen: u8][bodyBytes]`。`ctrl bit7` 表示末尾自动补 `.dbr`，`bit6..0`（`0x00..0x41`）查基于真实存档定稿的 66 项只读静态目录前缀表（覆盖武器/防具/饰品/词缀/铁匠/圣物奖励/升级/觉醒/升华/秘境等目录，`0x00` 原样 UTF-8 兜底，无跨记录依赖，还原后上限 255 B）。
  - 地面拾取 GUID 压缩：`ctrl == 0x7F` 表示标准大写 `pickup:{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}`，后直接紧跟 16 字节原始 GUID 二进制（单条从 40 B 缩至 17 B，100% 无损还原；非标准格式自动走常规路径兜底）。

### 1.4 容错隔离、三档恢复与版本兼容规则

- **单件损坏隔离与错位重同步**：
  - 帧头 `hdrCrc` 通过但 `payCrc`/解码失败时，先探测预期下一帧边界是否合法：若合法则直接跳过该 1 帧；若不合法（载荷内部发生字节删减错位）则回退从载荷起点重同步扫描，绝不跨过下一件完好装备。
  - 帧头损坏时从 `pos + 1` 启动重同步扫描，必须通过魔数 + `hdrCrc` + `payCrc` + 载荷精确耗尽解码四重联锁才认定下一帧。
- **三档恢复策略（严格早于备份覆写与缓存清理）**：
  1. **单端头/尾损坏但流完整**（另一端可信且 `streamBytes`/`itemCount`/`contentHash` 全部吻合）：自动重建损坏端并提交（0 丢件）。
  2. **云主档缺帧但本机有同一 `(vaultId, generation, snapshotId)` 健康备份**：优先从本机健康备份还原完整主档并自愈写回（0 丢件）。
  3. **缺帧无法补齐、头尾矛盾、或双端均坏无法验证历史 `nextId` 上界**：进入**只读抢救态**，保留原主档、WAL 与健康备份不覆写，面板通过统一冲突裁决展示抢救结果，用户确认后先将损坏原件滚动归档至 `history\`，再发布新一代主档。
- **v1 自动单向升级（不可退回 v1）**：
  - 首次启动检测到 v1（`GDIASV01`, `version=1`）时，若无未解决 v1 WAL 冲突与未确认 `return.pending`，自动留存本机 `.v1.bak` 备份并通过三步原子协议一次性升级写出 GSV2 主档 + 空 WAL v2。
  - 代码中不存在写回 v1 主档的路径，升级后永久保持 v2。
- **未来更高版本（v3+）前向拦截**：
  - 启动优先检查主档头/尾及 WAL 头的版本号（含 `GDSV` 家族 `formatVer > 2`、`GDIASV03+`、`GDIAWH03+`、`GDIBWH03+`）。一旦检测到更新版本，立即暂停装备操作并在面板提示用户升级 GDIB，**绝不判定为无效存档覆写或建空库**。

---

## 2. `items.desc.db`（SQLite schema v2）

纯缓存与查询索引，删了不影响装备本体。使用 `SQLITE_THREADSAFE=1` 编译，支持渲染线程只读查询与后台线程异步落盘并行。

```sql
CREATE TABLE meta(k TEXT PRIMARY KEY, v TEXT);          -- schema="2" / data_stamp / built_at
CREATE TABLE item_desc(
  id          INTEGER PRIMARY KEY,  -- 对应 items.gsv 的 id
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

- **schema v1 → v2 无缝升级**：打开旧版 `schema = 1` 描述库时自动触发迁移重建，不触碰 `items.gsv`。
- **同号装备校验**　读取及部分刷新时核对装备载荷摘要。编号相同而内容变化时，只替换该件的描述、详情和检索字段。缺少 `content_key` 列的旧 v2 库首次使用时按主档重建可查询骨架，需在游戏中刷新缓存以恢复完整属性。
- **增量写**：捕获一件时，本体与描述在同一次捕获里一起落盘（同时更新 `meta.data_stamp`）。
- **删除与清理**：取回/删除时按 ID 删除三张表的对应行。主库完整载入时先在 C++ 侧按有效装备集合 O(1) 筛出孤儿 ID（无孤儿时零写事务）；空闲页至少 16 页且占一半时自动 `VACUUM`。
- **分帧重建与后台异步落盘**：点「刷新缓存」时游戏线程按帧预算分帧生成显示文本，完成后由后台线程写入 `items.desc.db.tmp` → 关闭 → `MoveFileEx(..., MOVEFILE_REPLACE_EXISTING)` 原子替换，随后释放常驻内存中的属性行以降低内存占用。
- **查询与容错**：渲染线程维护独立只读连接并注册 `gdib_stat_match` 标量函数执行筛选、排序和按需详情读取；任何 SQL 错误按空描述处理，刷新即重建。

图标改为渲染线程按规范化贴图路径去重的按需懒加载 LRU 纹理池（上限 512 张），全部通过本体、资料片及当前活跃 Mod（经 `GameInfo::GetModName` 识别）的 ARC + ARZ 离线加载，不再按装备 ID 生成 `.icon`/`.ovl` 磁盘文件，亦不再通过 D3D11 Staging 纹理回读落盘。

---

## 3. 迁移

- **旧 `.gdi` 导出**　运行 `python tools\migrate_gdi.py --dry-run` 预检，去掉 `--dry-run` 后只向全新临时目录导出旧版 v1 主档与描述缓存。脚本打印结果路径。坏记录、重复编号或 `--force` 请求会中止导出。请保留原始文件，勿将导出结果覆盖到现有库或与现有 WAL 混用。
- **v1 `items.gsv` → v2 GSV2**：首次启动 GDIB 自动单向完成，无需手工工具。
- **旧版 GDIA → GDIB 品牌升级迁移**：首次启动 GDIB 自动只读迁移 `%LOCALAPPDATA%\GDIA\` 或旧云键 `gdia/items.gsv` 到独立新目录与 `gdib/` 云键，留存原始 `.v1.bak` 备份与 `migration.receipt`/`gdib/migration.meta` 凭据，并向 `gdia/items.gsv` 写入 128 B `GDIBTOMB` 保护墓碑；旧版目录若残留历史上已废弃的 `pickup.pending`，绝不自动合入也不复制到 GDIB 目录（旧原件保持只读不动）；切勿手工将旧版 GDIA 目录下的 `steam\` 或 `items.gsv` 复制到 GDIB 目录。

---

## 4. 不变式（改格式时必须守住）

1. `items.gsv` 里**不允许**出现名称、属性文本、图标；它们只在 `items.desc.db`。
2. 任何一次「刷新缓存」都不应写入 `items.gsv`。
3. 装备帧内 `hdrCrc` 与 `payCrc` 先算后写，绝不原地修改主存档半个帧；且严禁对整文件做流式压缩或文件头动态字典。
4. 新版本字段通过 `fieldMask` 或 `bit 31` 扩展 TLV 演进，所有既有装备属性字段（含 `rawFlags`、`reserved0/1` 与未知 TLV）必须无损透传；检测到高于当前支持版本的主档或 WAL 时必须提示升级工具，禁止覆写。
5. 任何一次「入库」「取回」返回成功后，变更必须已落盘（本地 `FlushFileBuffers` / Steam `FileWrite` 确认）。
6. `nextId` 只允许增大，必须综合可信主档 `nextId` 与匹配 WAL 历史所有增删 ID 上界，不允许复用已分配 ID。
7. 局部损坏未补齐或双端锚点失信时禁止静默覆写原主档与健康备份，必须只读抢救待用户确认。

---

## 5. Steam Cloud

- 游戏内关闭 Cloud Saving 时，GDIB 使用本地库（`%LOCALAPPDATA%\GDIB\items.gsv` 与 `items.wal`）。游戏内和 Steam 客户端都开启云存档时，GDIB 读写独立云键 `gdib/items.gsv`、`gdib/items.wal`（及迁移凭据 `gdib/migration.meta`）；旧键 `gdia/items.gsv` 仅用于首次升级只读迁移与写入 128 B `GDIBTOMB` 保护墓碑。
- 云模式的本机备份与派生缓存按 Steam 账号放在 `%LOCALAPPDATA%\GDIB\steam\<账号ID>`。
- 备份更新与派生缓存清理严格晚于高版本检查、损坏抢救判定与 WAL 分叉检测。
- 合并提交主库与清空 WAL 时通过 `steam_cloud::WriteBatchGuard` RAII 封装调用 `BeginFileWriteBatch` / `EndFileWriteBatch`（接口缺失或 `Begin` 失败时安全降级，杜绝失配调用）。
- 本地或 Steam 模式下，装备交付游戏后若日志提交失败，当前会话只重试移除原库中同一件装备。重启后若命中未确认的 `return.pending`，暂停写入等待核对原共享仓库。

---

## 6. `items.wal`（预写日志 v2）

> 历史上用于 3 钩子地面拾取的 `pickup.pending` 已随「2 钩子进包前直存」彻底退役（地面拾取直接落盘到正式 WAL，不再写中间文件）；GSV2 载荷编码仍保留 `0x7F` / `pickup:` 压缩格式以无损兼容旧库存记录。

本地模式与 Steam 模式共用同一套变长帧 WAL v2 格式。

### 6.1 文件头（64 字节）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | char[8] | `magic` | ASCII `GDIAWH02` |
| 8 | u32 | `version` | 当前 `2`（`> 2` 触发高版本拦截） |
| 12 | u32 | `headerCrc` | 覆盖全部 64 字节（计算时本字段置 0） |
| 16 | u64 | `baseVaultId` | 绑定的 GSV2 主档 `vaultId` |
| 24 | u64 | `baseGeneration` | 绑定的 GSV2 主档 `generation` |
| 32 | u64 | `baseSnapshotId` | 绑定的 GSV2 主档 `snapshotId` |
| 40 | u64 | `baseContentHash` | 绑定的 GSV2 主档 `contentHash` |
| 48 | u32 | `baseItemCount` | 对应主档装备件数 |
| 52 | u32 | `baseNextId` | 对应主档 `nextId` |
| 56 | 8B | `reserved` | 全 0 |

### 6.2 变长记录帧（28 字节帧头 + 载荷）

| 偏移 | 类型 | 字段 | 说明 |
|---:|---|---|---|
| 0 | char[8] | `sync` | ASCII `GDIAWR02`（重同步扫描标记） |
| 8 | u32 | `seq` | 帧序号，从 `1` 递增 |
| 12 | u8 | `op` | `1`=入库（`OP_ADD`）、`2`=取回/删除（`OP_REMOVE`）、`3`=合并准备标记（`OP_CHECKPOINT`） |
| 13 | u8 | `flags` | 保留 `0` |
| 14 | u16 | `payloadLen` | 载荷字节数（`0..4096`） |
| 16 | u32 | `itemId` | 装备 ID（`OP_CHECKPOINT` 为 `0`） |
| 20 | u32 | `headerCrc` | 对 `[0,20)` 的 CRC32 |
| 24 | u32 | `payloadCrc` | 对载荷 `[28, 28+payloadLen)` 的 CRC32 |
| 28 | … | `payload` | `OP_ADD` 复用 Compact Payload；`OP_REMOVE` 为 0 字节；`OP_CHECKPOINT` 为 24 字节 `(targetGeneration, targetSnapshotId, targetContentHash)` |

### 6.3 容错、合并与同基线分叉检测

- **单条损坏隔离**　载荷损坏时按边界探测跳过或重同步。帧头损坏时扫描下一个合法 `GDIAWR02` 帧头重新对齐，留存 `items.wal.corrupt`。序号为零、重复、倒退、整条缺失造成的断档、无法辨认操作码的截断残片或非空主档下的未知帧头损坏会触发只读抢救，防止已取回装备复活。兼容旧版单条最大序号的耗尽状态。
- **自动合并时机**。WAL 累计满 **500 条**（软阈值）标记待合并，共享仓库关闭且空闲时自动合并回 `items.gsv`。持续写入至 **600 条**（硬阈值）或库存归零时，在没有待确认取回的情况下立即尝试合并。启动时重放 WAL 或整批导入 IAGD 后，达到软阈值就尝试合并。
- **升级与批量导入**。阈值只控制合并时机。旧 WAL 即使超过 600 条，也按原有校验规则完整重放，包括删除记录和历史 ID。旧日志需要合并但提交失败时保留日志并暂缓导入。IAGD 导入按整批校验、去重和提交，超过 600 件也无需拆包。正式 WAL 提交成功后若合并失败，下次启动从正式 WAL 恢复。
- **三步合并协议**：写 `OP_CHECKPOINT(targetGeneration, targetSnapshotId, targetContentHash)` → 提交新 `items.gsv` → 重置绑定新快照的 64 字节空 `items.wal`。同一次提交失败重试沿用原 `targetSnapshotId`。
- **Steam 冲突对齐与滚动历史归档**：Steam 交付的主档与 WAL 均完整自洽（无损坏、无跨代半同步、无未决取回）时，默认对齐用户在 Steam 冲突弹窗中的选择直接采用该版本；覆写本机镜像前先将旧镜像原子归档到 `<storeDir>\history\`（滚动保留最近 10 份并回读校验），并在游戏内面板提示可随时对比或切回。若检测到云端 WAL 缺失但本机有未合并日志、旧主档配更新代数日志（含 64 B 空头）、主档缺失或文件损坏，则锁定只读并在游戏内弹出对比裁决面板。
- **历史完整性**　新归档的 `meta.txt` 记录主档和日志的长度及 CRC32，写入后回读核对。旧归档按 `wal_count` 核对业务帧数。元数据不可用、预期日志缺失或检查不符时禁止正常采用或合并，原始备份仍可保留核查。
- **`return.pending` v2**：除 `id` 与 `slotCrc` 外额外记录 `vaultId`、`generation`、`snapshotId`、`hardcore`、`timeMs` 与 `baseRecord`（向后兼容旧 8 字节格式）。切换分支导致快照不匹配时不静默删除，交由游戏内面板核对结案。 已确认移除且 WAL 已保存后，若凭据清理失败，本次会话只允许重试清理。

## 7. IAGD 待导入文件

Helper 在 `%LOCALAPPDATA%\GDIB\import` 内写临时文件，刷盘后无覆盖地改名为 `iagd.wal`。GDIB 每次启动只检查一次，按游戏云开关和 Steam 账号原子改名为 `iagd.local.wal` 或 `iagd.<账号ID>.wal`。只有相应模式的可写库可以接收。游戏开云但 Steam 关闭导致临时使用本地库时，也不向本地导入。

- 复用 WAL v2 的 64 字节头及 CRC32。偏移 16–47 和 52–55 置零，偏移 48 填入包内总件数，偏移 56 写入 ASCII `IAGDIMP1`。此头无法匹配正式主库。只接受连续编号的 `OP_ADD`，包内 `seq = itemId = 1..总件数`。逐帧校验完整长度、两处 CRC、装备载荷与来源标记。不得有损坏帧或多余字节，禁止抢救性重放。
- 每件装备的 TLV 标签为 `0x49414744`，长度 36 字节，前 32 字节保存来源 SHA-256，末 4 字节保存 IAGD 原始未知字段。正式主库和 WAL 重放后的存量按指纹计数，逐件抵扣，兼容此前助手直接迁入的装备。
- 通过存档保护、在途操作、50 万件容量、ID、序号、主档和 WAL 大小检查后，由 GDIB 重新编号并整批提交。保留正式 WAL 前缀，本地原子替换，Steam 通过现有云接口一次提交整批新增，按原协议更新备份和合并。导入包自身始终留在本机，绝不作为正式 WAL 上传。
- 提交成功或全部重复后清理任务。如果提交后、清理前中断，下次启动按现存数量再抵扣。主动重新提交会补回已取回或删除的装备。
