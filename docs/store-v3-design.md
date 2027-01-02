# GDIB 极简双槽存储架构设计方案（2 GSV + 4 WAL）

> **状态**：已实施（阶段 0 Steam 关同步实机探针已验证通过，采用 `[W113]` 非阻塞提示方案；后续架构重构已将原 `bridge.cpp` 拆为 5 个业务模块、将原 `store_desc.cpp` 拆为 `src/platform/index/`，现行存储格式与分层结构以 [store-format.md](store-format.md) 与 [DESIGN.md](../DESIGN.md) 为准）  
> **目标**：以“单一真相源 + 双槽主档 + 双写 WAL”彻底重构存档子系统，消灭盒子内部的 Steam 冲突裁决、本机云镜像与历史归档复杂度，让多机冲突完全交由 Steam 启动弹窗无感处理。

---

## 1. 背景与设计目标

现有存储实现原位于 `src/platform/store.cpp`（近 9,000 行），曾同时维护“Steam 云端 + `%LOCALAPPDATA%\GDIB\steam\<SteamID>\` 本机镜像 + 10 份 `history\` 滚动备份 + 盒内 A/B 差异对比与合并弹窗 + 旧版 GDIA 迁移与墓碑重锁”，单文件原地覆写又迫使引入三步 `OP_CHECKPOINT` 协议与损坏帧只读抢救。

本次重构确立以下 **7 条硬性设计原则**：

1. **单一真相源（Single Source of Truth）**：
   - 游戏内开启云存档（`GameEngine::GetCloudStorage() == true`）→ **只通过 `ISteamRemoteStorage` 接口读写**，不再在 `%LOCALAPPDATA%\GDIB\steam\<SteamID>\` 保存 `.gsv/.wal` 镜像副本。
   - 游戏内关闭云存档（`GameEngine::GetCloudStorage() == false`）→ **只通过本地磁盘直接读写** `%LOCALAPPDATA%\GDIB\`，不调用任何 Steam 接口。
2. **本地与云彻底隔离且 100% 同构（框架级解耦，业务上层无感知）**：
   - 关闭/开启云存档直接切换两套独立装备库，**不再执行跨模式（本地 ↔ 云端）自动搬迁或双库认领**；
   - 无论落地磁盘还是落地 Steam，**上层 2 GSV + 4 WAL 状态机、加载自愈、切代、老档升级、IAGD 导入、重置恢复全部走同一套代码，零 `if (steam)` 特判**；
   - 业务与 UI 层（`core/`、`bridge.cpp`、`panel.cpp`）**不感知底层是本地磁盘还是 Steam 云**，仅在初始化与主菜单开关变化时把游戏云开关交给存储工厂装配，其余全链路只面对统一的存储门面。
3. **冲突完全交由 Steam 侧处理**：彻底放弃“Steam 冲突弹窗手滑选错后的盒内反悔备份 / 历史回滚 / 合并独有新增”。Steam 冲突是 App（219990）级整体二选一，用户选择后角色存档（`player.gdc`）、共享仓库（`transfer.gst`）与 GDIB 装备库同向切换。
4. **2 GSV + 4 WAL 写时复制与静默自愈**：主档双槽切代（单文件原子提交）、每代独立双 WAL 轮写，单次写盘崩溃、截断、活跃 GSV 主档损坏、乃至极罕见的双 WAL 同损均可**自动降级自愈、保持可写**（允许在极端双故障下丢失少量未合并变动，优先保障盒子可用）。
5. **只读拦截最小化 + 明确脱困闭环**：进入 2 GSV + 4 WAL 后**尽量不触发只读拦截**；仅在物理不可读写、高版本保护或极端全毁场景才进入只读，且**每一条只读提示都必须给出明确可执行的下一步操作，并尽可能在面板内提供一键脱困按钮**，绝不让普通玩家卡死在“只读死胡同”。
6. **最小维护成本升级与彻底去债**：仅保留 ~60–80 行无状态“快乐路径一次性升级器”承接现役 GDIB v2 正常老用户；**彻底删除**旧冲突裁决、历史归档、本机镜像、v1 升级、GDIA 迁移与墓碑守护全部代码（允许极端坏档老用户丢失未合并的旧 WAL，不为其背负长期代码债）。
7. **消除本地/云差异分支，降低维护成本**：统一两端的失败处理、重置策略、升级策略与导入流程（取消本地专属 `.corrupt` 改名、本地专属 `.pre_v3.bak` 拷贝等分叉逻辑），确保修一次 Bug、写一套单测即可同时覆盖本地与云端。

---

## 2. 落地前必做的前置实机验证

> [!IMPORTANT]
> 本方案规定“游戏内开启云存档时，不管 Steam 客户端是否开启云同步开关，均直接通过 `ISteamRemoteStorage` 读写”。该策略依赖 Steam 客户端在关闭云同步时对 `FileWrite` 的真实行为，**必须在写正式代码前实机验证一次**。

### 验证实验（阶段 0 独立探针，1 分钟）

为避免被原 `store.cpp` 中“Steam 关云时回退本地库 / 禁止取回”的旧分支干扰结论，阶段 0 采用**独立探针键**直接测试 Steam 原生接口：

1. 在 Steam 客户端右键「Grim Dawn」→「属性」→「通用」→ **关闭 Steam 云同步**（同时保持恐怖黎明游戏内「开启云存档」勾选）。
2. 在启动日志中打印 `IsCloudEnabledForAccount`、`IsCloudEnabledForApp` 以及 `GetQuota` 剩余空间（以便把“Steam 关同步拒写”与“磁盘/配额不足”区分开），然后直接调 `ISteamRemoteStorage` 原生接口对独立测试键 `gdib/cloud_probe.bin` 执行：**写入内容 A → 读取核对 → 重启游戏再次读取核对 → 覆写内容 B → 再次重启游戏读取核对**（完成后删掉探针键）。
3. 阶段 3 新引擎接入后，再在 Steam 关同步状态下通过盒子界面实测完整的 **存入 → 重启 → 取出 → 再次重启**，并从日志确认实际落盘的是 Steam 后端的 `gdib/vault_*` 键。

### 根据实测结果的分支策略

| 实测结果 | 后续策略 |
|---|---|
| **`FileWrite` 返回 `true` 且重启读取/覆写闭环均正常**（写入本机 `Steam\userdata\<SteamID>\219990\remote\gdib\`，仅暂不上传云端） | **完全按主方案执行**：允许正常存取，并同步清理旧代码里针对“Steam 关云”的全部拦截（包括 `store.cpp` 原先回退本地/只读镜像的分支、`storeCanRemove()` 的 `steam_cloud::enabled()` 取回门禁以及 `bridge.cpp` 的 `[W110]` 提示）；仅在面板状态栏显示非阻塞弱提示 `[W113]`“Steam 云同步已关闭，当前仅保存在本机 Steam 目录”。后续用户重新打开 Steam 云同步时，由 Steam 自动同步或弹出官方冲突窗口。 |
| **`FileWrite` 返回 `false`（且已排除配额与磁盘错误）**（Steam 客户端原生拒绝写入） | 保留“只走 Steam 接口、绝不回退共享本地库”的原则，但在写入或启动时给出单一只读提示 `[E220]`：“游戏开启了云存档，但 Steam 未开启云同步导致无法写入，请在 Steam 开启云同步或在游戏内关闭云存档”。 |

> 无论结果如何，若玩家未通过 Steam 启动游戏（`steam_api64.dll` / `ISteamRemoteStorage` 不可用）且游戏内开了云存档，仍以 `[E205]` 只读阻断提示。

---

## 3. 分层解耦架构、存储路由与统一后端接口

### 3.1 四层解耦架构（业务上层零感知）

把“落在本地磁盘还是落在 Steam 接口”的差异**彻底下沉并封死在最底层的两个后端实现与装配工厂里**，使中间的 2 GSV + 4 WAL 核心引擎和上层的业务/UI 做到真正的后端无关：

```mermaid
flowchart TD
    UI["业务与 UI 层 (core / bridge / panel: 仅消费 StoreStatus 与统一存取接口)"]
    FACADE["统一存储门面 (store_port.h + store_control.h)"]
    ENGINE["通用双槽引擎 VaultEngine (store_vault.cpp: 100% 后端无关, 统一 2 GSV + 4 WAL 全流程)"]
    IFACE["抽象存储后端 IVaultBackend + BackendMeta (readKey / writeKey / batch / meta)"]
    LOCAL["LocalFsBackend (游戏关闭云存档: 直写本地磁盘 GDIB 目录, 零 Steam 调用)"]
    STEAM["SteamRemoteBackend (游戏开启云存档: 只走 ISteamRemoteStorage, 零本机镜像)"]

    UI --> FACADE --> ENGINE --> IFACE
    IFACE --> LOCAL
    IFACE --> STEAM
```

**上层无感知边界契约（彻底解耦清单）**：
- **唯一的模式感知点**：`app/frame.cpp` 与 `bridge.cpp` 在启动及主菜单检测到游戏内 `GetCloudStorage()` 开关变化时，将其作为普通配置参数传给工厂 `storeOpen(root, cloudState)`（像切存档槽一样做一次 `storeShutdown()` → `initStore(cur)` 热切换）。
- **除此之外，上层零分支**：
  - 删除 `storeUsesSteam()`、`storeCanRemove(id, &steamCloudDisabled)`、`[W110]` 以及 `bridge.cpp` / `panel.cpp` 里全部针对本地或 Steam 的文案拼装与逻辑分支；
  - `panel.cpp` 状态栏直接显示 `status.modeLabel` 与可选 `status.notice`；顶部只读横幅直接显示 `status.blockReason` 并按 `status.primaryAction` / `status.secondaryAction` 渲染按钮——**UI 代码里不再出现任何 Steam 或冲突专用逻辑**；
  - `storeCanRemove(uint32_t id)` 回归纯单返回值（`storeWritable() && liveContains(id)`）；
  - `VaultEngine` 内部禁止出现 `isSteam()` 或 `if (g_steamMode)` 分支，所有本地与云端处理（6 槽读写、自愈、老档升级、重置空库、IAGD 导入）**走完全相同的代码路径**。

### 3.2 模式路由矩阵（仅存在于后端装配工厂 `createVaultBackend`）

| 游戏内 `GetCloudStorage()` | Steam 接口状态 | 装配出的后端 | 装备存档真实落点（统一 6 槽） | 派生缓存与进程锁目录（仅本机） |
|---|---|---|---|---|
| `Unknown` | 任意 | 无（工厂直接返回只读 `[E202]`） | — | — |
| `Disabled` | **不检测、不调用 Steam** | `LocalFsBackend` | 本地磁盘 `%LOCALAPPDATA%\GDIB\vault_*.{gsv,wal}` | `%LOCALAPPDATA%\GDIB\` |
| `Enabled` | 不可用（未连 Steam） | 无（工厂直接返回只读 `[E205]`） | — | — |
| `Enabled` | 可用（无论 Steam 云开关） | `SteamRemoteBackend` | Steam 接口键 `gdib/vault_*.{gsv,wal}` | `%LOCALAPPDATA%\GDIB\steam\<SteamID>\` |

- 两个后端都在各自的本机缓存目录中统一获取 `library.lock`（防同机双开），由工厂在装配后端时统一完成，失败分别产出 `[E207]`（本地）或 `[E206]`（Steam）。
- `%LOCALAPPDATA%\GDIB\steam\<SteamID>\` 下**只放** `items.desc.db`（SQLite 描述缓存，纯派生可重建）和 `library.lock`，**不再保存任何 `.gsv`、`.wal` 或 `history\`**。
- 描述缓存 `items.desc.db` 已内置 `meta.vault_id` 与逐件 128 位 `content_key` 校验：无论本地切换还是 Steam 冲突弹窗切换任意版本，启动时 `descFill()` 自动复用匹配项、剔除孤儿项、为变化项重建骨架并提示刷新缓存，**无需任何后端专用逻辑**。

### 3.3 统一后端接口（`IVaultBackend`）与上层只读状态（`StoreStatus`）

底层后端仅提供 4 个读写原语和一份只读元数据 `BackendMeta`，**不暴露 `isSteam()`**：

```cpp
enum class ReadStatus : uint8_t { Ok, Missing, IoError };

struct BackendMeta {
    const char* displayName;   // "本地库" 或 "Steam 云库"
    std::string cacheDir;      // 本机派生目录（items.desc.db + library.lock）
    std::string importTag;     // "local" 或 "<SteamID>"（供 IAGD 导入包定向认领）
    const char* readErrMsg;    // [E208] 本地读取失败文案 / [E212] Steam 读取失败文案
    const char* halfSyncHint;  // [E301] 存档不完整/半同步提示文案
    const char* syncNotice;    // 可选非阻塞弱提示（如 [W113]，本地恒为 nullptr）
};

struct IVaultBackend {
    virtual ~IVaultBackend() = default;
    virtual const BackendMeta& meta() const = 0;
    virtual ReadStatus readKey(const char* key, std::vector<uint8_t>& out) = 0;
    virtual bool writeKey(const char* key, const std::vector<uint8_t>& bytes) = 0;
    virtual bool beginBatch() { return true; }
    virtual bool endBatch() { return true; }
};
```

向上层业务与 UI 暴露单一、自洽的状态快照 `StoreStatus`（替代原先分散的 `storeUsesSteam()`、`storeWritable()`、`storeBlockReason()`、`storeUnsupportedVersion()` 等多个散落查询）：

```cpp
enum class StoreRecoveryAction : uint8_t {
    None = 0,
    RetryReload,          // 重新打开并加载当前装备库（无需重启游戏）
    ForceContinueOldBase, // 放弃未同步改动，以当前完好旧主档推进至 maxGen+1 继续（仅 [E301] 情形 B）
    ResetEmptyVault,      // 立即落盘含有效 gen=1 空主档的 6 槽空库并恢复可写（[E308] / [E701]）
};

struct StoreStatus {
    bool writable = false;
    const char* modeLabel = "";                  // 如 "本地库" / "Steam 云库" / "未知模式"
    std::string blockReason;                     // 非空 = 当前只读原因（含唯一 [E###] 编号与明确处置步骤）
    std::string notice;                          // 非空 = 非阻塞弱提示（如 [W113] / [W114]，可关闭）
    StoreRecoveryAction primaryAction = StoreRecoveryAction::None;
    StoreRecoveryAction secondaryAction = StoreRecoveryAction::None;
    const char* secondaryConfirmText = nullptr;  // 破坏性次级操作的二次确认提示文案
};
```

两个后端的底层实现差异仅封装在 `store_backend.cpp`（合计约 150 行）：
- **`LocalFsBackend`（落地本地磁盘，零 Steam 依赖）**：
  - 键名直接映射到 `%LOCALAPPDATA%\GDIB\<key>`（如 `vault_1.gsv`、`vault_1a.wal`）。
  - `readKey`：文件不存在返回 `Missing`；文件存在且为 **0 字节**返回 `Ok`（空字节数组，交由上层按单个损坏槽静默回退）；存在且大小在 `(0, 100 MiB]` 内读取全文；权限/占用/超限返回 `IoError`。
  - `writeKey`：**临时文件写盘后原子替换目标非活跃槽位**（先写同目录 `<key>.tmp` → `WriteFile` → `FlushFileBuffers` → `CloseHandle` → `MoveFileExW(MOVEFILE_REPLACE_EXISTING)`，若 `ERROR_ACCESS_DENIED` 自动清除只读属性重试一次，任一步失败均删除 `.tmp` 并返回 `false`）。
    - **为何本地保留同目录 `.tmp` + `MoveFileExW`？** 以替换成功作为提交点，可同时防止两类异常：① 写完正式槽字节后 `FlushFileBuffers` 才返回失败导致“内存保留旧状态、重启却加载出新文件/更高代主档”；② 全新空库首次写 `vault_1.gsv` 中途失败留下残片把新用户挡进 `[E308]`。临时文件不参与选代、不增加常驻槽；即使偶发被杀软占用导致 `MoveFileExW` 失败，Ping-Pong 架构也只退回本次单笔写入，原活跃槽完好且绝不锁只读。
  - `beginBatch / endBatch`：默认空操作返回 `true`。
- **`SteamRemoteBackend`（只走 Steam 接口，零本机镜像）**：
  - 键名自动加前缀 `"gdib/"`（例如 `"gdib/vault_1.gsv"`）。
  - `readKey`：`FileExists == false` 返回 `Missing`；存在且大小为 **0 字节**时同样返回 `Ok`（空字节数组，避免单个 0 字节 WAL 误把整库锁死成 `[E212]`）；大小在 `(0, 100 MiB]` 内调 `FileRead`，读失败或超限返回 `IoError`。
  - `writeKey`：调用 `ISteamRemoteStorage::FileWrite`（上限 100 MiB）；可选记录 `ISteamRemoteStorage::GetQuota` 剩余配额便于排障。
  - `beginBatch / endBatch`：复用 `BeginFileWriteBatch / EndFileWriteBatch`（给 Steam 客户端的同步分组提示，不依赖其做事务回滚；仅首次 6 槽建库与一次性旧档升级时使用）。

---

## 4. 2 GSV + 4 WAL 存储结构与文件布局

### 4.1 六槽位定义

两套槽位完全对称，**不绑定代数的奇偶性**——文件名决定所属槽位，`generation` 大小决定新旧，WAL 文件头中的 4 元组决定绑定关系；每次切代固定写向对槽（`1 - activeSet`）。

```mermaid
flowchart LR
    subgraph Set0["Slot 0 (A 套)"]
        G0["vault_1.gsv (主档)"]
        W0A["vault_1a.wal (轮写槽 A)"]
        W0B["vault_1b.wal (轮写槽 B)"]
        G0 --- W0A
        G0 --- W0B
    end

    subgraph Set1["Slot 1 (B 套)"]
        G1["vault_2.gsv (主档)"]
        W1A["vault_2a.wal (轮写槽 A)"]
        W1B["vault_2b.wal (轮写槽 B)"]
        G1 --- W1A
        G1 --- W1B
    end

    Set0 -->|"满 500/600 条: 单文件原子写 vault_2.gsv"| Set1
    Set1 -->|"满 500/600 条: 单文件原子写 vault_1.gsv"| Set0
```

| 槽位 | 逻辑键名 | Steam 云键 | 本地路径 | 职责 |
|---|---|---|---|---|
| Set 0 主档 | `vault_1.gsv` | `gdib/vault_1.gsv` | `%LOCALAPPDATA%\GDIB\vault_1.gsv` | A 套主快照 |
| Set 0 WAL-A | `vault_1a.wal` | `gdib/vault_1a.wal` | `%LOCALAPPDATA%\GDIB\vault_1a.wal` | Set 0 轮写 WAL 槽 A |
| Set 0 WAL-B | `vault_1b.wal` | `gdib/vault_1b.wal` | `%LOCALAPPDATA%\GDIB\vault_1b.wal` | Set 0 轮写 WAL 槽 B |
| Set 1 主档 | `vault_2.gsv` | `gdib/vault_2.gsv` | `%LOCALAPPDATA%\GDIB\vault_2.gsv` | B 套主快照（新库初始 `gen = 0` 占位） |
| Set 1 WAL-A | `vault_2a.wal` | `gdib/vault_2a.wal` | `%LOCALAPPDATA%\GDIB\vault_2a.wal` | Set 1 轮写 WAL 槽 A |
| Set 1 WAL-B | `vault_2b.wal` | `gdib/vault_2b.wal` | `%LOCALAPPDATA%\GDIB\vault_2b.wal` | Set 1 轮写 WAL 槽 B |

### 4.2 为什么选择 2 GSV + 4 WAL（而非 3 WAL）？

1. **完全物理隔离**：Set 0 与 Set 1 零共享文件。切到 Set 1（`gen = N+1`）后，整个世代（通常在满 500–600 条时切代；600 条为立即尝试切代的阈值，若切代因空间/配额暂时失败，仍允许继续写入并延后重试）绝不触碰 Set 0 的 3 个文件。
2. **隐藏红利——主档损坏/半同步无损自愈**：在常规切代与老档升级场景下，只要前代文件完好且能合并出目标基线（大批量 IAGD 直接切代除外），`vault_2.gsv (gen=N+1)` 数学上完全等于 `merge(vault_1.gsv (gen=N), latest(vault_1a.wal, vault_1b.wal))`。即便活跃的 `vault_2.gsv` 发生磁盘损坏或 Steam 半同步未传到，只要 `vault_2a/2b.wal` 存在，即可用 Set 0 合并结果核对 `wal.baseContentHash` 与 `wal.baseItemCount`，吻合即 **100% 无损重建 `vault_2.gsv` 并重放 Set 1 的增量 WAL**，用户全程无感。
3. **存储配额极低**：恐怖黎明 Steam Cloud 配额为 **953.67 MiB / 10,000 文件**。4 个 WAL 满载合计仅约 250 KB（0.025%）；双 GSV 在 5,000 件下约 1 MB、50,000 件下约 10 MB、500,000 极限库下约 96 MB（~10% 配额）。退出游戏时 Steam 仅上传改动过的文件（日常 ≤ 2 个小 WAL，切代时仅 1 个 GSV），带宽与现有方案持平。

### 4.3 二进制编码：100% 复用既有 GSV2 / WAL v2

- **`vault_*.gsv`**：沿用 [store-format.md](store-format.md#1-vault_gsvgsv2) 定义的 GSV2（`formatVer = 2`）：64 B Header + 自同步紧凑装备帧流 + 64 B Footer，27 项字段 + 未知 TLV 100% 无损。
- **`vault_*.wal`**：沿用 [store-format.md](store-format.md#6-vault_wal预写日志-v2) 定义的 WAL v2（`GDIAWH02` / `GDIAWR02`，`version = 2`），64 B 头自带 `(baseVaultId, baseGeneration, baseSnapshotId, baseContentHash, baseItemCount, baseNextId)`。
  - **简化**：新引擎**只写 `OP_ADD(1)` 与 `OP_REMOVE(2)`**，彻底废弃 `OP_CHECKPOINT(3)`。
  - **零破坏**：`CompactPayloadTable`、编码解码器与 Helper 的 `iagd.wal`（`IAGDIMP1`）完全兼容，无需改动。
- **空占位约定**：首次建库时向闲置槽位写入合法的最小占位文件（128 B `generation = 0` 空 GSV2、64 B `baseGeneration = 0` 空 WAL v2），使 Steam `remotecache.vdf` 从第一天起完整追踪全部 6 个键，杜绝跨机冲突选“下载云端”时残留本机孤儿槽位文件。

---

## 5. 核心状态机与算法规范

### 5.1 严格主档解析与连续前缀 WAL 解析（零猜帧、最大化可用性）

取消现有方案中复杂的损坏帧重同步扫描、孤儿删除推断与部分抢救，改用简洁确定的解析策略：

- **`parseGsv2Strict(bytes)`**（主档严格整文件校验）：
  1. 长度 `>= 128` 字节；Header 与 Footer 的魔数、`formatVer == 2`、CRC32 均通过且全部元数据字段完全一致；
  2. `bytes.size() == 64 + streamBytes + 64`；
  3. 当 `generation == 0` 且 `itemCount == 0` 且 `streamBytes == 0` 时，标记为 `Placeholder`；
  4. 当 `generation >= 1` 时，逐帧严格校验 `sync`、`frameVer == 1`、`hdrCrc`、`payCrc`、载荷解码精确耗尽；总件数等于 `itemCount`，`computeContentHashTable()` 等于 `contentHash`，`nextId >= maxItemId + 1`。任一项不符即判为 `Invalid`。
- **`parseWalV2Prefix(bytes)`**（顺序校验 + 连续合法前缀提取，单遍循环、不跳帧不猜测）：
  1. 长度 `>= 64` 字节；`WalHeaderV2` 魔数 `GDIAWH02`、`version == 2`、`headerCrc` 通过（否则 `headerValid = false`）；
  2. 当 `baseGeneration == 0` 且长度等于 64 时，标记为 `Placeholder`；
  3. 当 `baseGeneration >= 1` 时，从偏移 64 严格顺序逐帧校验（`seq == 1, 2, ...`、`op` 仅为 `OP_ADD`/`OP_REMOVE`、`headerCrc`、`payloadCrc` 与载荷解码均通过）：
     - 若精确到达 `bytes.size()` → 标记 `complete = true`（首选）；
     - 若在某帧遇到截断或 CRC 失败 → **立刻停止**（绝不跳过坏帧往后扫），保留已通过校验的连续前缀 `1..k`，标记 `complete = false`（仅在同代两槽均不完整时作为降级兜底）。

### 5.2 启动加载流程（`loadVault`）

```mermaid
flowchart TD
    S0["Step 0: 读全部 6 个键"] --> C0{"存在 IoError?"}
    C0 -- 是 --> E_IO["只读 E208 / E212 + 重试加载按钮"]
    C0 -- 否 --> S1["Step 1: 全量扫描高版本"]
    S1 --> C1{"任一文件 ver > 2?"}
    C1 -- 是 --> E_VER["只读 E204 (请升级盒子)"]
    C1 -- 否 --> C2{"6 键全部 Missing?"}
    C2 -- 是 --> UPG["Step 2: 探测同模式旧 items.gsv"]
    UPG -->|"存在旧档"| DO_UPG["执行一次性快乐路径升级"]
    UPG -->|"无旧档"| NEW_EMPTY["初始化全新空库 (延迟首提交)"]
    C2 -- 否 --> S3["Step 3: 解析 2 GSV + 4 WAL"]
    S3 --> C3{"存在有效 GSV (gen >= 1)?"}
    C3 -- 否 --> C3E{"存在真实空基线 WAL (baseGen>=1 且 baseItemCount==0)?"}
    C3E -- 是 --> REBUILD_EMPTY["自动重建 128B 空 GSV (0 丢件自愈)"]
    C3E -- 否 --> C3P{"无任何真实正代 WAL, 仅剩占位或损坏 vault_1.gsv?"}
    C3P -- 是 --> CHK_OLD["检查同模式旧 items.gsv (v3 标记→E301 A / 仅损 vault_1 且旧 v2 完好→续跑升级)"]
    C3P -- 否 --> E_BOTH["只读 E308 + 重试加载 / 重置为空库按钮"]
    CHK_OLD -->|"非上述情形"| E_BOTH
    C3 -- 是 --> PICK_GSV["选 generation 更大的有效 GSV 为 activeSet"]
    REBUILD_EMPTY --> C4
    PICK_GSV --> C4{"任一有效头 WAL 满足 baseGen > activeGsv.gen?"}
    C4 -- 是 --> HEAL["Step 4: 若为对槽相邻代 (gen+1), 用 activeSet GSV+WAL 尝试重建对槽 GSV"]
    HEAL --> C4H{"重建 contentHash == newerWal.baseContentHash?"}
    C4H -- 是 --> WRITE_HEAL["写回修复对槽 GSV, activeSet 切至对槽"]
    C4H -- 否 --> E_SYNC["只读 E301 (建议等同步) + 重试 / 仍以旧存档继续按钮"]
    C4 -- 否 --> S5["Step 5: 按统一规则选出 activeSet 的最佳 WAL (绝不因 WAL 损坏锁只读)"]
    WRITE_HEAL --> S5
    S5 --> REPLAY["重放选定 WAL (若有双 WAL 均损则弹非阻塞 W114) → 直接可写"]
```

关键细节核对：
- **Step 3.5（无有效主档时的兜底判断：空基线自愈、半同步旧标记识别与首次升级断点续跑）**：
  - **空基线自愈**：全新库在存满 500 件之前，`vault_1.gsv` 是 128 B 空主档（`itemCount = 0`），`vault_2.gsv` 是 `gen = 0` 占位。若此时两份主档都不可用，状态机先在 4 份 WAL 中寻找**非占位**（`baseGeneration >= 1`）且 `baseItemCount == 0 && baseContentHash == kEmptyContentHash` 的 WAL：一旦找到，直接按该 WAL 头中的 `(baseVaultId, baseGeneration, baseSnapshotId, baseNextId)` 重建 128 B 空主档并写回对应槽，然后**继续汇入 Step 4**（这样即便该库后来已经切到了第 2 代、且两份主档都损坏，Step 4 也能接着把第 2 代主档一起无损重建出来）。
  - **旧键协同检查（防止半同步误进 `[E308]` 或把已使用的新库回滚成旧档）**：若既无有效新主档、也无空基线 WAL：
    1. **只要存在任意一份头有效且 `baseGeneration >= 1` 的正式新 WAL**，就证明新库早已被真实使用过——绝不能再按旧 `items.gsv` 重跑升级（否则会覆盖这段时间的全部存取），直接保留现场并走 `[E308]`（重试加载 / 重置空库）。
    2. **若两份主档缺失且其余仅存在 0 个或多个 `gen = 0` 空占位**（常见于另一台电脑刚升级完、Steam 先同步到了旧键 `v3` 标记和几个小占位文件，但主档尚未传到）→ 与 Step 2 共用旧键检查：若旧 `items.gsv` 命中约定的 `v3` 升级标记，直接进入 **`[E301]` 情形 A**（仅等待 Steam 同步与重试，**不提供重置空库按钮**）；否则走 `[E308]`。
    3. **仅当形态严格符合“首次升级写 `vault_1.gsv` 中断”**（即仅有损坏的 `vault_1.gsv`、其余 5 键全部 `Missing`，且同模式旧 `items.gsv` 仍是完好的旧版 v2 主档）→ 才自动重跑一次升级覆盖未写完的残片，避免误报 `[E308]`。
- **Step 4（活跃 GSV 跨代无损自愈，永不原地覆写唯一有效主档）**：
  - 扫描全部 4 个 WAL，检查是否存在头有效且 `baseVaultId == activeGsv.vaultId && baseGeneration > activeGsv.generation` 的 WAL：
  - **仅当该更新代 WAL 位于对槽（`targetSet = 1 - activeSet`）且恰好是相邻下一代（`baseGeneration == activeGsv.generation + 1`）** 时，尝试自动重建：
    - 用 `activeGsv` + 其绑定且按统一规则选出的最佳 WAL（无绑定记录时即 `activeGsv` 本身，覆盖老档升级后两主档内容相同的场景）计算 `mergedHash` 与 `mergedCount`。
    - 若 `mergedHash == newerWal.baseContentHash && mergedCount == newerWal.baseItemCount`：按 `newerWal` 头里的 `baseSnapshotId` 与 `baseNextId` 构造完整目标 GSV，写回**对槽 `targetSet`**（绝不触碰当前唯一可读主档所在的 `activeSet`！）；写回成功即切至 `targetSet` 进入 Step 5（**0 丢件、0 弹窗**）；若写回 I/O 失败则报 `[E208]`/`[E212]` 并提供「重试加载」按钮。
  - 若不吻合，或更新代 WAL 出现在同槽 / 跨越了多代（无法安全单步重建）：属不可自愈的 Steam 半同步，记录 `g_maxObservedWalBaseGen`，进入只读 `[E301]`（提示先退出等待 Steam 同步，同时提供次级逃生按钮，见 5.5 节）。
- **Step 5（统一 WAL 选取规则——Step 4 与 Step 5 共用，彻底消灭 `[E321]` 只读拦截）**：
  1. 只看 `activeSet` 中头有效且严格匹配 `(baseVaultId, baseGeneration, baseSnapshotId, baseContentHash)` 的 WAL 槽：若存在完整文件（`complete == true`），取 `maxSeq` 最大者；否则取合法连续前缀 `1..k` 更长者。
  2. 如果两槽都没有任何可用绑定记录（例如刚切代、刚升级时两槽仍是旧代/占位，或切代后第 1 步写 WAL 就崩溃、或两槽空/缺失），直接以主档 + 0 条日志启动，在内存中初始化新的 64 B 空 WAL 头，下一笔写 A 槽（`g_activeWalSlot = 1`）。正常的旧代或占位槽**不报任何提示**；只有当两槽的头都绑定当前主档且正文均损坏/截断时，才弹出非阻塞提示 `[W114]`。
  3. 当加载结果采用的是截断前缀 `1..k`（`complete == false` 且 `k > 0`）时，必须同步把 `g_activeWalSlot` 设为该前缀所在槽、`g_walSeq = k`、`g_walRecordCount = k`、内存 `g_walBytes` 截断为前 `k` 帧的有效字节，并弹出非阻塞提示 `[W114]`（“检测到最近改动记录异常，已自动恢复到最近完整状态，可能丢失少量近期变动，可直接继续使用”）。**无需在启动时立刻强制切代**——直接复用正常 Ping-Pong 写入（下一笔必然写向另一槽，不会污染刚恢复的前缀）与 500/600 阈值切代，启动更快且少一条特殊分支。
- **运行期写盘失败绝不锁只读**：稳态入库/取回/切代若遇瞬时磁盘满、Steam 配额满或杀毒占用导致 `writeKey` 返回 `false`，遵循“失败绝不翻槽”铁律并保持内存不变，仅弹本次操作失败提示（如 `[E502]`），**绝不将整个盒子置为只读**，用户清理空间或解除占用后可立即重试。
- **重放后阈值检查**：若加载重放的 WAL 条数 `>= 500`（软阈值），置 `g_walNeedsCheckpoint = true`；若 `>= 600`（硬阈值），立即尝试 `checkpointVault(true)`。

### 5.3 正常写入流程（`storeAppend` / `storeRemove`）

1. **前置门禁**：`storeWritable()` 为真；新增（`storeAppend`）时额外校验 `g_nextId < UINT32_MAX`、50 万件上限与合并后体积 `<= 100 MiB`（编号耗尽时仍允许取回和删除 `storeRemove`）；WAL 追加后体积 `<= 100 MiB`；若 `g_walSeq == UINT32_MAX` 则先强制 `checkpointVault(true)`。
2. **首次延迟建库（`!g_vaultCommitted`）**：
   - 全新空库在用户存入第一件装备前**不向 Steam/磁盘写任何文件**（防止新电脑装好盒子未同步完就写出空库制造假冲突）。
   - 第一件装备入库时，在一次 `WriteBatchGuard` 内严格按**“先建空壳，最后写业务”**的顺序落盘，确保绝不会出现“首件已经写入 WAL，但后续占位失败导致向游戏报错、进而复制装备”的情况：
     1. 先写 `vault_1.gsv`（128 B 空主档，`gen = 1, nextId = 1`）；
     2. 再写 4 个最小空占位（`vault_1b.wal`、`vault_2.gsv`、`vault_2a.wal`、`vault_2b.wal`，均为 `gen / baseGen = 0`）；
     3. **最后写 `vault_1a.wal`**（64 B 绑定 `vault_1.gsv` 头 + 第 1 帧 `OP_ADD(seq=1, id=1)`）。
   - 前两步任一失败立即中止返回失败（此时尚未写入任何装备数据，安全无副作用）；**只要第 3 步 `vault_1a.wal` 写入成功即视为首件入库成功**，置 `g_vaultCommitted = true, g_activeSet = 0, g_activeWalSlot = 0`，并**共用下方稳态成功分支更新内存状态**（同步 `g_walBytes` 为含第 1 帧的完整字节、`g_walSeq = 1`、`g_walRecordCount = 1`、`g_nextId` 与 `g_walItems`），确保第 2 笔写入 `vault_1b.wal` 时完整包含第 1 笔与第 2 笔。
3. **稳态 Ping-Pong 写入**：
   - 目标槽：`nextSlot = 1 - g_activeWalSlot`。
   - 构造 `candidate = g_walBytes + encodeWalRecord(seq = g_walSeq + 1, op, itemId, payload)`。
   - 调用 `backend.writeKey(walKey(g_activeSet, nextSlot), candidate)`。
   - **铁律（失败绝不翻槽）**：若返回 `false`，直接返回失败，**不翻转 `g_activeWalSlot`，不改 `g_walBytes` 和内存库存**。下次重试仍写同一个 `nextSlot`，确保 `g_activeWalSlot` 上已落盘的完好副本永不被污染。
   - 返回 `true` 后：**本次入库/取回已经确认成功**——立即翻转 `g_activeWalSlot = nextSlot`，更新 `g_walBytes / g_walSeq / g_walRecordCount / g_nextId / g_walItems / g_walRemoved`。
   - 阈值触发：
     - `g_walRecordCount >= 500` → 置 `g_walNeedsCheckpoint = true`（关共享仓库且空闲时自动切代）；
     - `g_walRecordCount >= 600` 或 `liveIsEmpty()` → 顺手尝试执行 `checkpointVault(true)`；**即便此次切代失败，也只保留 `g_walNeedsCheckpoint = true` 留待后续重试，绝不得把已经落盘成功的本次入库/取回改判为失败**。

### 5.4 单文件原子 Checkpoint（`checkpointVault`）

1. 合并内存 `g_mainPayloads + g_walItems - g_walRemoved` 生成 `nextPayloads`。
2. `targetSet = 1 - g_activeSet`，`targetGen = g_generation + 1`，`targetSnap = generateRandom64()`。
3. 编码 `nextMainBytes = buildGsv2SnapshotFromTable(nextPayloads, g_nextId, g_vaultId, targetGen, targetSnap)`；超 100 MiB 则中止并返回失败。
4. **仅调用一次 `backend.writeKey(gsvKey(targetSet), nextMainBytes)`**：
   - 失败：原 `activeSet` 与其 WAL 丝毫未动，内存状态保持不变，记录日志返回 `false`，等待后续重试。
   - 成功：在内存中**先接管新主表，再清空增量**，原子切换至 `targetSet`：
     - 替换主表与元数据：`g_mainPayloads = std::move(nextPayloads)`、`g_mainItemCount = g_mainPayloads.size()`、`g_mainBaseNextId = g_nextId`、`g_activeSet = targetSet`、`g_generation = targetGen`、`g_snapshotId = targetSnap`、`g_contentHash = targetHash`；
     - 清空增量并重置内存 WAL：`g_walItems.clear()`、`g_walRemoved.clear()`、`g_walSeq = 0`、`g_walRecordCount = 0`、`g_walNeedsCheckpoint = false`、`g_activeWalSlot = 1`、`g_walBytes = makeEmptyWalV2Bytes(g_vaultId, g_generation, g_snapshotId, g_contentHash, g_mainItemCount, g_mainBaseNextId)`。
   - **无需向磁盘/Steam 写入空 WAL**：`vault_<target>a/b.wal` 里残留的 2 代前旧 WAL 因 `baseGeneration == targetGen - 2 < targetGen` 会被自动忽略，直到新世代第 1 件操作时自然覆写；旧 `activeSet` 的 3 个文件完整冻结留作本世代的自愈后备。

### 5.5 只读拦截最小化与面板一键脱困机制

进入 2 GSV + 4 WAL 后，**所有单点损坏与同代双 WAL 损坏均自动降级自愈，不再触发只读**。对极少数无法自动绕过的物理/环境/双毁场景，由 3.3 节定义的统一 `StoreStatus` 与 **3 个极简内联恢复动作（总计约 60 行代码，彻底替代旧版 1,200+ 行冲突/历史 UI）** 驱动面板展示，**本地与云端走完全相同的恢复逻辑**：

> 面板交互极简：仅读取 `StoreStatus`，在顶部红色只读横幅下方按 `primaryAction` / `secondaryAction` 渲染 **0~2 个清晰按钮**（破坏性操作直接弹窗展示 `secondaryConfirmText`），UI 层不感知具体错误码含义，也不感知当前是本地库还是 Steam 云库。

| 触发态 | 是否仍只读 | 明确的用户提示与下一步处置路径 | 面板内按钮（本地与云完全一致） |
|---|---|---|---|
| **单 WAL 损 / 切代崩 / 活跃 GSV 损 / 新库未切代主档损** | **否（无感自愈）** | 全程自动无损/有界恢复，用户无感 | 无 |
| **同代双 WAL 均损**（`[W114]`） | **否（降级可写）** | 自动按较长合法前缀恢复并保持可写，通过 `StoreStatus.notice` 展示非阻塞提示“可能丢失少量近期变动” | 「知道了」关闭 |
| **运行期单次写盘失败**（磁盘满/配额满/占用） | **否（不锁只读）** | 失败不翻槽，仅提示本次存取失败与清理空间/解除占用后重试 | 无 |
| **`[E301]` 不可自愈的存档不完整/半同步**（含两种细分情形，提示语取自 `BackendMeta.halfSyncHint`） | 是（防覆盖更新进度） | **情形 A（旧键已变成 `v3` 升级标记，但新主档尚未同步到位）**：只提示等待文件/Steam 同步完成，**不提供强开或重置按钮**。<br>**情形 B（本机已有完好旧主档，但存在无法重建的更新代 WAL）**：① **主推**：退出游戏等待同步完成后重开；② **次级逃生舱**（仅多次重开仍同步不到时使用）：可点击下方按钮以当前旧存档继续（二次确认明确提醒可能丢失未同步的近期变动或整批 IAGD 导入） | 情形 A：**「重试加载」**（`RetryReload`）；<br>情形 B：**「重试加载」** + **「放弃未同步改动，以当前旧存档继续」**（二次确认 → `ForceContinueOldBase`：以 `maxGen+1` 写对槽 GSV，立即可写） |
| **`[E308]` 双 GSV 主档同时损坏** | 是（防静默清零全库） | ① 先排查同步或磁盘占用后点击重试；② 确认无法恢复时可重置空库重新开始使用 | **「重试加载」**（`RetryReload`）+ **「重置为空仓库并继续」**（二次确认 → `ResetEmptyVault`：本地与云端统一直接写入有效 `gen=1` 空主档 + 其余 5 槽占位，立即可写） |
| **`[E701]` 一次性老档升级失败**（确认旧 `items.gsv` 为坏 v2 或远古 v1） | 是（保护旧文件不覆写） | 说明原旧版 `items.gsv` 损坏或格式过旧（已原样保留）；若不打算保留旧档，可直接新建空库继续使用 | **「跳过旧档，新建空仓库继续使用」**（二次确认 → `ResetEmptyVault`：写入有效 `gen=1` 空主档 + 其余 5 槽占位且**不碰旧 `items.gsv`**，立即可写且后续不再触发升级） |
| **`[E206]`/`[E207]` 锁占用、`[E208]`/`[E212]` 底层读失败** | 是（资源被占用/不可读） | 明确提示关闭重复启动的游戏或杀毒/网盘同步占用，或等待 Steam 就绪后点击重试（无需重启游戏） | **「重试加载」**（`RetryReload`） |
| **`[E204]` 存档版本高于当前盒子** | 是（必保防毁新版档） | 明确提示：“请退出游戏并更新 GDIB 至最新版本即可恢复正常使用（原存档已保护）。” | 无 |
| **`[E205]` 开云但未连 Steam** | 是（无 Steam 接口） | 给出二选一清晰路径：① 退出游戏并从 Steam 客户端启动；② 退回主菜单 → 游戏选项 → 关闭「云存档」（自动切换本地库立即可用） | 无 |
| **`[E220]` Steam 关云致写入被拒**（仅实测不可写时启用） | 是（接口拒绝写入） | 给出二选一清晰路径：① 退出游戏在 Steam 属性开启「Steam 云」；② 退回主菜单 → 游戏选项 → 关闭「云存档」（自动切换本地库立即可用） | 无 |
| **`[E201]`/`[E202]`/`[E203]` 系统目录或游戏云开关不可读** | 是（环境/ABI 异常） | 明确提示重启游戏 / 返回主菜单重试 / 检查系统环境变量或更新 GDIB | 无 |

> **关键闭环校验**：`ResetEmptyVault` 必须**立即落盘 1 份有效的 `gen = 1` 空主档（`vault_1.gsv`，0 件）+ 1 份 `gen = 0` 占位主档（`vault_2.gsv`）+ 4 份 `baseGen = 0` 空 WAL**（不走延迟首提交，且不能全部写成 `gen = 0` 占位），确保用户即便未存入装备就退出，下次重启也能直接命中 Step 3 正常加载干净空库，**绝不会反复弹出 `[E308]` 或 `[E701]`**。

### 5.6 故障与边界场景穷举矩阵

| # | 异常/边界场景 | 状态机处理结果 | 是否丢件 / 是否只读 |
|---|---|---|---|
| 1 | 普通入库/取回写 WAL 时崩溃或断电 | 新槽损坏，启动自动选中另一完好 WAL 槽 | 最多丢正在写的那 1 次操作；**不只读、零弹窗** |
| 2 | 稳态写 WAL / 切代时磁盘满/配额满/被占用返回 `false` | 失败不翻槽、不改内存，提示本次操作失败（切代失败不改判已落盘的 WAL 存取），清理空间后可直接再试 | 0 丢件；**不锁只读** |
| 3 | Checkpoint 写 `vault_2.gsv` 中途崩溃 | `vault_2.gsv` 校验失败，启动自动加载完好的 `vault_1.gsv + 最新 wal1a/1b` | **0 丢件；不只读、零弹窗** |
| 4 | Checkpoint 刚写完 `vault_2.gsv` 就崩溃 | `vault_2.gsv` 完整且 `gen` 更大，启动自动加载 `vault_2.gsv` | **0 丢件；不只读、零弹窗** |
| 5 | 切代后第 1 次写 `vault_2a.wal` 崩溃 | `vault_2a.wal` 损坏、`vault_2b.wal` 为旧代，启动自动加载 `vault_2.gsv`（0 条 WAL） | 最多丢那 1 次操作；**不只读、零弹窗** |
| 6 | 新库 1–499 件未切代前 `vault_1.gsv` 损坏 | Step 3.5 凭 `wal1a/1b` 的 `baseItemCount==0` 自动重建 128 B `vault_1.gsv`，并接回 Step 4 衔接可能已存在的下一代 | **0 丢件；不只读、零弹窗** |
| 7 | 活跃 `vault_2.gsv` 损坏（已切代或刚升级） | Step 4 用前代 `vault_1.gsv + WAL` 重建并校验 `wal2.baseContentHash`，写回对槽再重放 `wal2` | **0 丢件；不只读、零弹窗** |
| 8 | Steam 半同步：只到了 `wal2`，未到 `vault_2.gsv`，但旧套已在 | 同场景 7，自动无损重建 `vault_2.gsv` | **0 丢件；不只读、零弹窗** |
| 9 | 活跃代两槽 WAL 同时截断/损坏（双故障） | Step 5 取较长合法连续前缀 `1..k`（或回退主档），同步槽位与截断后字节，弹非阻塞 `[W114]`，后续自然覆写修复 | 仅丢损坏点后少量变动；**不只读，直接可继续用** |
| 10 | Steam 极端半同步：仅收到旧键 `v3` 升级标记，或存在无法重建的更新代 WAL | `[E301]` 优先指引退出等待 Steam 同步 + 「重试加载」；仅当本机已有完好旧主档时额外提供次级逃生按钮**「放弃未同步改动，以当前旧存档继续」**（强推 `maxGen+1`） | 等待 0 丢件；强开可能丢他机未同步改动或整批导入，**绝不永久卡死** |
| 11 | 多电脑离线产生真冲突 | Steam 启动游戏前弹官方二选一弹窗，整体切换当前账号目录；GDIB 启动直接加载 | **不只读、盒子内零冲突弹窗**，通常与游戏角色/仓库同向切换（注：Steam 未承诺跨文件原子事务） |
| 12 | 另一台电脑运行更新版 GDIB（`formatVer > 2`） | Step 1 扫描全部 6 键（及升级探测时扫描旧键）触发 `[E204]`，明确指引退出更新 GDIB | 0 覆盖风险；指引唯一清晰 |
| 13 | 两个 GSV 同时损坏且无空基线 WAL（极端双故障） | 若旧 `items.gsv` 为未升级完的完好 v2 则自动续跑升级；否则只读 `[E308]` 保护现场，提供**「重试加载」**与**「重置为空仓库并继续」**一键脱困 | 绝不卡死用户 |

---

## 6. 现有存档升级方案评估与最终选型

### 6.1 存量用户形态盘点

当前已发布的 GDIB 老用户存档形态只有两类正式目录：
- **云模式**：`gdib/items.gsv`（GSV2）+ `gdib/items.wal`（WAL v2，0–600 条未合并记录）
- **本地模式**：`%LOCALAPPDATA%\GDIB\items.gsv`（GSV2）+ `%LOCALAPPDATA%\GDIB\items.wal`（WAL v2）
- （以及极少数远古遗留：旧版 GDIA `gdia/items.gsv`、`%LOCALAPPDATA%\GDIA\`、v1 `GDIASV01` 格式、本机 `steam\<id>\items.gsv` 镜像和 `history\`。）

### 6.2 三套升级方案对比

| 方案 | 实现维护成本 | 正常 GDIB 老用户丢件率 | 极端坏档/旧 WAL 异常表现 | 多机旧版 GDIB 保护 |
|---|---|---|---|---|
| **方案 A（推荐）：60–80 行快乐路径一次性升级器** | **极低**（~70 行独立纯函数，100% 复用新引擎自带的严格解析器，零 UI、零状态位，未来可整块删除） | **0%（99.9% 老用户 0 丢件无感自动升级）** | 旧 WAL 坏/不匹配时直接丢弃旧 WAL 仅迁主档；旧主档坏/v1 时不覆写并报 `[E701]` | 写 128 B `formatVer=3` 占位头到旧 `items.gsv`，旧版自动拦停提示升级 |
| 方案 B：仅迁旧 `items.gsv`，完全不读旧 `items.wal` | ~35 行 | **高（几乎所有老用户都会丢最近几十~几百件未合并装备）** | 同上 | 同上 |
| 方案 C：完全不迁移（靠外部命令行工具） | 0 行 | 普通玩家直接看到空库，体验断层 | — | 容易引发旧版误写 |

**结论：选用方案 A**。相比方案 B 只多调用十几行已有的 `parseWalV2Prefix()`，就能把普通老用户的丢件率从“几乎人人丢件”降到 **0%**，同时实现“**100% 移除所有现有异常处理/抢救/v1/GDIA 代码**”的目标。

### 6.3 方案 A 精确执行流程（`tryUpgradeLegacySingleGsv`）

触发条件：**仅当当前后端下新 6 槽全部 `Missing`**（或 Step 3.5 确认仅有损坏的 `vault_1.gsv`、其余 5 键全缺且旧 `items.gsv` 仍是完好 v2）时调用一次；一旦第一份有效新主档落盘，后续启动均走正常 6 槽流程，永不再触发升级：

1. 通过当前 `backend.readKey("items.gsv")` 探测同模式旧主档（**绝不跨本地/云，绝不碰 `gdia/` 目录与云键**）：
   - 若 `Missing` → 补查一次同后端 `backend.readKey("items.wal")`：若也 `Missing`（或仅为 0 字节/非有效正代残档）才判为全新用户返回 `NoLegacy`；若读错报 `[E208]`/`[E212]` 重试；若为高版本报 `[E204]`；若存在有效正代旧 WAL 则判为旧主档尚未到达，进入 `[E301]` 仅等待同步与「重试加载」，禁止新建空库或自动导入导致整库不可见。
   - 若 `IoError` → 返回只读错误 `[E208]`/`[E212]`（提供「重试加载」按钮）。
2. **先识别升级标记与高版本**，把“新档未同步到”、“未来新版存档”与“旧档损坏”清楚分开：
   - **先认我们约定的 128 B 升级占位头**（`formatVer == 3`、`flags == 0x5550`、Header/Footer CRC 均通过、`itemCount == 0`、`streamBytes == 0`、`vaultId == 0`、`generation == 0`）→ 说明另一台电脑早已完成升级，只是新主档尚未同步到本机！直接进入 `[E301]`（情形 A：仅提示等待 Steam 同步完成 + 「重试加载」，**严禁提供新建空库按钮**，防止在云端新键上覆写空库）。
   - **其余所有高于 v2 的版本**（任何未命中上述升级标记的 `formatVer > 2`，含未来的真实 v3 主档，或旧 `items.wal` 为 `version > 2`）→ 沿用现有高版本检查进入 `[E204]`（请升级盒子），绝不误判进 `[E701]`。
   - 否则用新引擎自带的 **`parseGsv2Strict(oldMain)`** 解析旧 `items.gsv`：若解析失败（损坏、0 字节、或未升级的远古 v1 `GDIASV01`），**保持原旧文件原封不动**，返回只读拦截 `[E701]`，并在面板提供 **「跳过旧档，新建空仓库继续使用」** 按钮（见 5.5 节）。**不保留任何 v1 解码或损坏帧抢救代码。**
3. 读取同模式旧日志 `backend.readKey("items.wal")`：
   - **若返回 `IoError`**（例如杀毒软件短暂占用或 Steam 瞬时读失败）→ 返回只读错误 `[E208]`/`[E212]` 并提供「重试加载」按钮，避免因短暂占用就永久放弃整份完好的旧日志。
   - **若读到内容（非空）**：先做高版本检查（`version > 2` → `[E204]`），再用新引擎自带的 **`parseWalV2Prefix(oldWal)`** 解析；**仅在读旧日志时允许任意位置出现合法 `OP_CHECKPOINT` 帧**（照常校验帧头/CRC 与递增序号 `seq`，但不改变库存，以兼容旧版切代失败重试后在日志中间留下检查点并继续存取的真实存档）。
   - **快乐路径**：若旧 WAL 完整（`complete == true`），且 `(baseVaultId, baseGeneration, baseSnapshotId, baseContentHash)` 完全匹配 `oldMain` → 正常重放全部 `OP_ADD / OP_REMOVE`，合并进目标装备集合并更新 `nextId`（**0 丢件**）。
   - **容忍降级路径**：若旧 WAL 确实 `Missing`、0 字节、损坏、截断或基线不匹配 → **记录一条日志告警后直接忽略旧 WAL**，仅按完好的 `oldMain` 升级（允许丢失这部分异常旧日志，零冲突/抢救代码）。
4. **按“先提交主档，再补齐冗余”的顺序写出新 6 槽**（在一次 `WriteBatchGuard` 内执行）：
   1. **第一步（真正提交点）**：先写入 **`vault_1.gsv`（`gen = 2`）**，包含完整合并后的装备集合、原 `vaultId` 与合并后的 `nextId`。只要这一步写失败，立即中止且不碰旧 `items.gsv`，下次启动会自动续跑升级；**只要这一步成功，升级即已落袋，后续即便中途中断，重启也能直接从 `vault_1.gsv` 正常打开新库（0 丢件）**。
   2. **第二步（尽力补齐双主档冗余与空占位）**：继续写入 `vault_2.gsv`（`gen = 1`，同内容作为前代后备，使升级后第一秒即具备主档自愈能力）以及 4 个 64 B `baseGeneration = 0` 空 WAL 占位；若这一步偶发失败，仅记日志告警，不影响已成功的 `vault_1.gsv` 正常使用（剩余占位会在后续存取和切代中自然补齐）。
5. **写入旧键升级占位头（防旧版 GDIB 误写，本地与云完全一致）**：
   - 仅当第 4 步中 6 槽全部写完后，通过 `backend.writeKey("items.gsv", ...)` 尽力向旧键写入约定的 128 B 升级占位头（`formatVer = 3`, `flags = 0x5550`, `itemCount = 0`, `streamBytes = 0`, `vaultId = 0`, `generation = 0`，Header + Footer 完整 CRC）；**若此步写旧键失败，仅记日志告警，绝不阻塞或锁死已成功建立的新装备库**。
   - 现有旧版 GDIB 的 `detectUnsupportedMainVersion()` 会立刻识别 `ver = 3 > 2`，在另一台未更新电脑（或本机降级运行旧版 DLL）上弹出“当前盒子版本过旧，无法读取新版存档（v3），请升级盒子 [E204]”，**彻底阻止旧版写分叉**。
   - 本地与云端走同一条 `IVaultBackend` 路径，**不做本地专属的额外拷贝或特判**。
6. **对历史上其他残留文件的策略（全都不读、不写、不管）**：
   - 旧版 GDIA 目录 `%LOCALAPPDATA%\GDIA\`、云端 `gdia/items.gsv`、`gdib/migration.meta`、`migration.receipt`、本机 `%LOCALAPPDATA%\GDIB\steam\<id>\items.gsv` / `items.wal` / `history\`：**新代码完全无视，零读取、零检查、零 UI**。

---

## 7. IAGD 批量导入（`iagd.wal`）适配

IAGD 导入包格式（`%LOCALAPPDATA%\GDIB\import\iagd.wal`，`IAGDIMP1`）保持 **100% 兼容**，并彻底消除本地/云判断分叉：
- 启动加载完成后检查一次 `import\iagd.wal`，直接按 `backend.meta().importTag` 原子认领为 `iagd.<importTag>.wal`（本地为 `iagd.local.wal`，Steam 为 `iagd.<SteamID>.wal`），提示语直接拼 `backend.meta().displayName`。
- 去掉原 `g_legacyGuard.active` / `g_layoutVerified` / `steam_cloud::enabled()`（若前置验证 `FileWrite` 在关云时可用）与 `cloud != g_steamMode` 等冗余拦截条件，仅检查 `storeWritable()`。
- **直接原子切代提交**：
  - 按 `0x49414744` TLV 指纹去重抵扣后，无论导入 10 件还是 50,000 件：
    - **已有库**：直接通过 `checkpointVault` **单文件原子写入对槽 GSV**；
    - **全新空库首次导入**：复用与老档升级相同的**“先写主档、再补冗余”**顺序（先写含全量导入装备的 `vault_1.gsv`，成功即算导入提交，再尽力补写 `vault_2.gsv` 冗余备份与 4 个空占位；**绝不写旧键升级标记**）。若写 `vault_1.gsv` 前失败，不清理 `iagd.<mode>.wal`，下次重启自动重试；若 `vault_1.gsv` 已成功但后续中断，重启直接正常加载新库且依靠既有指纹去重幂等清理导入包，绝不会因为先写了占位文件而卡在 `[E308]`！
  - 好处：不再受 WAL 100 MiB / 600 条阈值二次合并拖累，导入后天然干净 0 条 WAL。
  - **边界说明**：因大批量导入绕过 WAL 直接切代，若导入后紧接着又发生了 Steam 极端半同步（只传到了导入后的新 WAL、没传到含导入装备的新主档），前代文件里没有这批导入记录，无法通过 Step 4 自动重建，需等待 Steam 同步完成（若强行在 `[E301]` 点击以旧存档继续，会丢失这批未同步的导入，二次确认文案中已明确提示）。

---

## 8. 代码删减范围与错误码瘦身清单

### 8.1 预计代码删减规模

| 文件 | 移除内容 | 保留/改造内容 | 预计净减行数 |
|---|---|---|---|
| [src/platform/store_codec.cpp](../src/platform/store_codec.cpp)、[store_backend.cpp](../src/platform/store_backend.cpp)、[store_vault.cpp](../src/platform/store_vault.cpp)、`store_desc.cpp`（现已拆至 `src/platform/index/`）、[store_internal.h](../src/platform/store_internal.h)（取代原 `store.cpp`） | 本机云镜像双写、冲突抢救（883 行）、v1 解码与升级（470 行）、GDIA 迁移与墓碑重锁（914 行）、旧 `openSteamStore` / `loadStoreRecords` / `storeResolveConflict` / `history` 以及遍布全文件的 `if (g_steamMode)` 分叉（~2,200 行） | 保留 GSV2 载荷与帧编解码（`store_codec.cpp`）、SQLite schema v2 描述缓存（现已拆至 `src/platform/index/`）；新增极薄后端适配与工厂（`store_backend.cpp`）+ 100% 后端无关的 2 GSV/4 WAL 引擎、升级器与 IAGD 导入（`store_vault.cpp`） | **净减约 3,600 行**（8,961 → 5,348 行，拆为 5 个职责正交文件） |
| [src/platform/store_control.h](../src/platform/store_control.h) | `StoreConflict*`、`StoreHistoryEntry`、`StoreResolveMeta`、`LegacyGuard*`、`storeUsesSteam()`、`storeBlockReason()`、`storeUnsupportedVersion()`、`storeCanRemove` 的 `steamCloudDisabledOut` 参数 | 精简至 ~35 行后端无关门面（`storeOpen`、`storeStatus`、`storeRunRecovery`、`storeCanRemove(id)`、`storeCheckpoint*` 等） | **约 -125 行** |
| [src/gdia.h](../src/gdia.h) | `StoreUnifiedConflictUiState`、`StoreLegacyGuardView` 及 4 个请求函数 | 仅保留 `initStore`、`storeStatusSnapshot`、`requestStoreRecovery` 等后端无关接口 | **约 -45 行** |
| 原 `src/game/bridge.cpp`（现已拆为 `world_resources` / `vault_session` / `item_transfer` / `desc_refresh` / `loot_filter_service`） & [src/app/frame.cpp](../src/app/frame.cpp) | `processStoreConflictResolution`、冲突/历史/墓碑同步、所有 `storeUsesSteam()` 分支与 `[W110]` 取回门禁 | 仅在启动和主菜单开关变更时把 `GameCloudState` 传给 `storeOpen()`；其余全通过 `StoreStatus` 与 `storeRunRecovery` 统一驱动 | **约 -280 行** |
| [src/ui/panel.cpp](../src/ui/panel.cpp) | `drawUnifiedStoreConflict`、历史对比弹窗、`drawStoreLegacyGuard` 及全部 Steam/冲突专用文案 | 仅按 `StoreStatus` 渲染模式标签、非阻塞提示条、只读横幅与 0~2 个通用恢复按钮，对底层零感知 | **约 -370 行** |
| [src/platform/steam_cloud.cpp](../src/platform/steam_cloud.cpp) | 移除 `gdia/` 墓碑键常量与 `writeFile` 中的 `enabled()` 写阻断（视前置实验结果） | 保留版本化工厂查找、读写（0 字节返回 `Ok(空)`）、批写、可选新增 `getQuota`，仅供 `SteamRemoteBackend` 调用 | 持平 |
| [tests/steam_store.cpp](../tests/steam_store.cpp)、[build.ps1](../build.ps1) | 删除旧冲突/镜像/v1 交叉回归与已移除的 `tools/test_v1_interop.ps1` | 新增内存后端 `MemoryBackend` 跑全量状态机与故障注入，并用同一套用例验证 `LocalFsBackend` 与 mock `SteamRemoteBackend` 100% 等价 | **净减约 4,000+ 行测试债** |

> 拆分后的 4 个平台存储文件职责完全正交：`store_codec.cpp`（纯数据编解码）、`store_backend.cpp`（唯一触碰 Win32 文件与 `steam_cloud` 的 ~150 行适配层）、`store_vault.cpp`（100% 后端无关的 2 GSV + 4 WAL 核心引擎）、`store_desc.cpp`（SQLite 描述缓存），彻底告别 9,000 行巨型单文件。

### 8.2 精简后的存储错误码清单（1-to-1 唯一编号）

原 `E302–E307`、`E309–E343`、`E702–E735` 全部随旧冲突/历史/GDIA 迁移与双 WAL 只读逻辑一并退场；保留的存储层问题码仅剩以下明确可定位的集合：

| 编号 | 触发场景 | 用户动作 |
|---|---|---|
| `[E201]` | 无法读取系统 `LOCALAPPDATA` 目录 | 检查系统环境变量或退出异常沙盒环境后重启游戏 |
| `[E202]` / `[E203]` | 启动或运行期无法读取游戏云存档开关 | 返回主菜单重试或重启游戏；游戏大更新后若持续出现请更新 GDIB |
| `[E204]` | 任一槽位检测到高于当前支持版本的存档（`formatVer > 2`） | 退出游戏并更新 GDIB 至最新版本（原存档已保护） |
| `[E205]` | 游戏内开启云存档但未连接 Steam（`steam_api64.dll` 不可用） | 二选一：① 退出并通过 Steam 启动；② 回主菜单在游戏选项关闭「云存档」自动切回本地库 |
| `[E206]` / `[E207]` | Steam 缓存目录 / 本地目录 `library.lock` 被占用 | 关闭重复启动的游戏或解除软件占用后，点面板 **「重试加载」**（无需重启） |
| `[E208]` / `[E212]` | 读取本地 / Steam 存档文件发生底层 I/O 错误 | 关闭占用程序或等待 Steam 就绪后，点面板 **「重试加载」**（或重启 Steam） |
| `[E218]` / `[E219]` | Steam / 本地通用只读兜底提示 | 检查磁盘/Steam 状态后点 **「重试加载」** 或重启游戏 |
| `[E220]` | （仅当实机验证 Steam 关云时 `FileWrite` 返回 `false` 启用）Steam 未开云同步导致无法写入 | 二选一：① 退出在 Steam 属性开启「Steam 云」；② 回主菜单关闭游戏「云存档」切回本地库 |
| `[E301]` | ① 仅同步到旧键 `v3` 升级标记而新 6 槽未到；② 存在无法用前代重建的更新代 WAL（Steam 半同步） | ① 退出等待 Steam 同步完成或点 **「重试加载」**（禁重置/强开）；② 推荐先等同步，多次重开仍无果时可点 **「放弃未同步改动，以当前旧存档继续」**（推进 `maxGen+1` 立即可写） |
| `[E308]` | `vault_1.gsv` 与 `vault_2.gsv` 双主档同时损坏且无法自愈 | ① 排查同步/占用后点 **「重试加载」**；② 确认无法恢复时点 **「重置为空仓库并继续」**（立即可写） |
| `[E701]` | 首次自动升级时旧版 `items.gsv` 损坏或为远古 v1 格式 | 原文件已保留；若放弃旧档，点面板 **「跳过旧档，新建空仓库继续使用」**（不覆写旧文件、立即可写） |
| `[E601]–[E614]` | IAGD 导入包校验与写入错误（保持不变） | 按提示核查 `import\iagd.wal` |
| `[W113]` | （非阻塞弱提示，仅当实机验证 Steam 关云可写时启用）Steam 客户端云同步已关闭，当前仅保存在本机 Steam 目录；重新开启后需等 Steam 显示同步完成再换电脑 | 提示用户知晓，不影响正常存取 |
| `[W114]` | （非阻塞警告）检测到活跃代双 WAL 同时异常，已自动按最长合法连续前缀/主档恢复并保持可写 | 提示用户可能丢失少量近期变动，可直接继续使用 |
| `[W115]` | 破坏性恢复动作（重置空仓库 / 以旧存档继续）执行前复核发现底层存档文件已发生变化 | 自动取消覆盖并重新加载最新状态，防止过期确认弹窗覆写刚恢复或刚同步到位的好档 |

---

## 9. 分阶段实施与测试验收计划

### 实施步骤

1. **阶段 0（前置实机探针实验）**：用独立测试键 `gdib/cloud_probe.bin` 直接调 `ISteamRemoteStorage`（并打印 `IsCloudEnabledForAccount/App` 与 `GetQuota`），实测“游戏开云 + Steam 关云”下的写入、重启读取、覆写与再次重启读取闭环，避免被现有 `store.cpp` 路由与取回门禁干扰，定稿 `[E220]` vs `[W113]` 分支。
2. **阶段 1（新存储核心 + 离线测试）**：实现 `IVaultBackend`（`LocalFsBackend` / `SteamRemoteBackend` / `MemoryBackend`）+ 100% 后端无关的 `VaultEngine`（2 GSV + 4 WAL 状态机 + 60 行快乐路径升级器 + IAGD 直写适配），在全新离线测试套件中打满全部状态转移、故障注入与两端等价验收。
3. **阶段 2（接入上层并清债）**：瘦身 `store_control.h`、`gdia.h`、`bridge.cpp`、`frame.cpp`、`panel.cpp`，删除冲突裁决/历史归档/墓碑守护全部死代码与旧 `test_v1_interop.ps1`；同步更新 [store-format.md](store-format.md) 与 [AGENTS.md](../AGENTS.md)。
4. **阶段 3（全量回归 + 实机验证）**：通过 `pwsh -NoProfile -File .\build.ps1 -Test` 全量离线回归，随后由你实机测试：老存档无感升级、单机存取与跨 500 切代、双开关组合、主菜单本地↔云热切换、以及 Steam 客户端触发官方云冲突弹窗二选一。

### 必测离线自动化用例矩阵

| 类别 | 关键测试点 |
|---|---|
| **基础读写与 Ping-Pong** | 延迟首提交（空库 0 写入，第 1 件严格“先空壳后业务 WAL”写全 6 槽——验证前 5 个文件任一失败时重启不残留首件，避免地面拾取复制装备）；连续写入在 `a/b` 槽严格交替；单槽写失败**不翻槽**且下次重试仍写失败槽、原完好槽 100% 完好；满 600 条或取空后切代失败时不得把已成功的本次存取改判为失败 |
| **单文件原子切代与常规加载** | 满 500（软）/ 600（硬）/ 清空库存触发切代；**同一会话内不重启连续切两代（0→500→1000 件），验证内存主表 `g_mainPayloads` 正确接管，重启后全部 1,000 件 ID 与内容 100% 完整**；切代仅写 1 个对槽 GSV（无槽位奇偶依赖）；刚切代或刚升级两槽均为旧代/占位时正常加载且零提示；写新 GSV 中途崩溃/截断重启无感回退旧套；刚写完新 GSV 崩溃重启无感加载新套；连续 4 个世代轮转（`gen 1→2→3→4`）旧代残留 WAL 被安全忽略；`nextId` 耗尽时仅拒新增、仍允许取回和删除 |
| **单坏自愈与双坏降级/脱困** | 活跃 WAL 单槽截断/**0 字节**/位翻转 → `readKey` 将 0 字节返回 `Ok(空)` 而非 `IoError`，静默回退另一完好槽；切代后第 1 步写 WAL 崩溃 → 静默回退新 GSV；**新库未切代前 `vault_1.gsv` 损坏 → 凭非占位 `baseItemCount==0` WAL 无损重建，且若已切代到第 2 代能继续汇入 Step 4 重建第 2 代**；**活跃 GSV 整文件毁坏/缺失但对槽前代与当代相邻 WAL 均在 → 校验 `baseContentHash` 自动无损重建并写回对槽（验证同槽跳代绝不原地覆写唯一有效主档）**；**同代双 WAL 同时截断/损坏 → 按最长合法前缀自动恢复保持可写并产出 `[W114]`，同步来源槽与截断后字节，不强制切代、下一笔写入另一槽**；不可重建的更新代 WAL → `[E301]` 且执行 `ForceContinueOldBase` 推至 `maxGen+1` 立刻可写；双 GSV 全坏 → `[E308]` 且执行 `ResetEmptyVault` 立即落盘含有效 `gen=1` 空主档的 6 槽恢复可写（本地与云行为完全一致）；锁/读失败 → `RetryReload` 解除占用后无需重启立刻恢复；任一文件 `ver > 2` → `[E204]` |
| **Steam 冲突与彻底隔离** | 模拟 Steam 冲突整体替换全部 6 键（切到更低 `gen` 或不同 `vaultId`）→ 启动无感加载、零弹窗、`items.desc.db` 按 `content_key` 自动重建；本地与云彻底隔离（关闭云存档只落磁盘、绝不调用 Steam 接口；有本地库时首次开云不自动搬迁，主菜单热切换互不干扰） |
| **旧版快乐路径升级** | 老 `items.gsv` + 完好匹配 `items.wal`（覆盖**单尾部检查点、中间多检查点、检查点后继续存取**三种真实日志）→ 0 丢件先写 `vault_1.gsv (gen=2)` 再补 `vault_2.gsv (gen=1)` 与 4 占位，且旧 `items.gsv` 写入约定的 `formatVer=3, flags=0x5550` 占位头（写旧键或冗余槽失败也不阻塞新库）；**升级中断写完 1–5 个文件（含 `vault_1.gsv` 已成功与未成功两种断点）重启恢复均正常且不误报 `[E308]`**；**跨机仅同步到旧键 `v3` 升级标记（无论新 6 槽全缺还是只到了 1–4 个 `gen=0` 空占位）→ 均命中 `[E301]` 情形 A 仅等待同步，绝不误入 `[E308]`/`[E701]` 也不提供重置空库**；**旧键仍为完好 v2 但新槽已存在正代 WAL（仅唯一新主档丢失）→ 绝不重跑升级覆盖新 WAL**；老 `items.wal` 遇 `IoError` → 报 `[E208]`/`[E212]` 重试而不丢弃旧日志；非约定的真实 `v3+` 旧主档 → 报 `[E204]` 而不入 `[E701]`；老 `items.gsv` + 损坏/不匹配 `items.wal` → 忽略旧 WAL 正常升级主档；老 `items.gsv` 损坏或 v1 → 保护旧文件不动并报 `[E701]`，执行 `ResetEmptyVault` 落盘有效 `gen=1` 空主档且不覆写旧文件、下次重启不再报 `[E701]` |
| **框架解耦与两端等价** | 以内存假后端 `MemoryBackend` 跑全量状态机与故障注入，再用**同一套参数化用例**分别驱动 `LocalFsBackend`（真实磁盘）与 mock `SteamRemoteBackend`，验证本地与云端 100% 行为一致；校验 `LocalFsBackend` 全程零 Steam API 调用；架构边界门禁确保 `src/core/`、`src/ui/`、`src/game/bridge.cpp` 与 `store_vault.cpp` 不存在 `storeUsesSteam` 或本地/云分支 |
| **IAGD 与压力测试** | IAGD 批量导入（含重复指纹抵扣、> 600 件直接原子写对槽 GSV，通过 `meta().importTag` 统一处理）；**全新空库首次批量导入先写 `vault_1.gsv` 再补冗余，验证在写入第 1–5 个文件任一断点中断时均不会卡死在 `[E308]`，且批次提交失败时不发布新增、重启可重试**；50 万件内存与切代耗时回归 |
