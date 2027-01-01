# GDIB 存档业务入口梳理与收敛方案

> 本文档面向维护者，基于 2 GSV + 4 WAL 双槽存储（见 [极简双槽存储架构设计方案](store-v3-design.md)）落地后的源码现状，梳理全仓所有操作存档的业务链路与调用方式，评估进一步收敛的必要性，并定稿一套轻量、低风险的收敛方案。本文档不改变底层存档文件格式。

## 1. 背景与原则

完成 2 GSV + 4 WAL 改造后，底层存储已经拆成 4 个分工清楚的文件（`store_codec.cpp` 负责编解码、`store_backend.cpp` 负责本地磁盘与 Steam 接口适配、`store_vault.cpp` 负责双槽状态机、`store_desc.cpp` 负责 SQLite 描述缓存），本地和云端已经彻底解耦。

但近期代码审查暴露出的几个典型问题——重试后只读旧库没刷到界面、恢复成功后漏更新缓存指纹、界面线程直接读存储层字符串引发并发风险——都不是底层双槽引擎的问题，而是**中间业务层从多个入口直接操作存储、各自重复写收尾代码，且头文件没有拦住越界调用**导致的。

本次收敛遵循三个简单原则：

1. **只收口真正容易改漏、容易越界的地方**：不做为了“架构好看”的多层封装，也不硬凑代码行数。
2. **保留已经做得好的边界**：保持 `core/` 不依赖 Windows / SQLite / 游戏接口，保持底层 4 个存储文件与现有取回队列、查询线程不动。
3. **边界靠编译前检查守住**：谁能调什么写进 `build.ps1` 的检查脚本，以后谁误写直接编译报错，不靠人肉记忆。

---

## 2. 全仓存档调用现状盘点

### 2.1 当前依赖关系

```mermaid
flowchart TD
    GDIA["src/gdia.h (全仓公共头)"]
    WPORT["src/game/ports/world_port.h (游戏世界门面)"]
    PANEL["src/ui/panel.cpp (渲染线程 + 查询线程)"]
    BRIDGE["src/game/bridge.cpp (1,830 行 · 游戏线程)"]
    LIB["src/core/library.cpp (内存库存 + 取回队列)"]
    PORT["src/core/store_port.h (基础读写 + 描述查询)"]
    CTRL["src/platform/store_control.h (13 个控制函数 + 状态类型)"]
    SINT["src/platform/store_internal.h (存储内部头)"]
    VAULT["src/platform/store_vault.cpp (双槽引擎)"]
    DESC["src/platform/store_desc.cpp (SQLite 描述库)"]

    GDIA -->|只为状态类型，却带出全部控制函数| CTRL
    WPORT -->|只为云开关枚举，却带出全部控制函数| CTRL
    PANEL -->|读取界面状态| GDIA
    PANEL -->|直接引入控制头| CTRL
    PANEL -->|直调 6 个 desc*，含渲染线程直接关连接| PORT
    BRIDGE -->|直调 11 个控制函数| CTRL
    BRIDGE -->|直调 descRebuild* / storePath| PORT
    BRIDGE -->|库存读写与队列| LIB
    LIB -->|5 个基础读写 + descFill/Upsert/Delete| PORT
    SINT -->|间接带出控制头| CTRL
    VAULT -.->|反向引入，仅取 50 万上限常量| LIB
    VAULT --> SINT
    DESC --> PORT
```

### 2.2 全量存档业务清单

除 `src/platform/store_*` 自身外，全仓触及装备本体或描述缓存的业务共有 **8 条写/控制链路**（全部运行在游戏线程）和 **2 类查询链路**（运行在渲染/查询线程）：

| 编号 | 业务场景 | 当前入口 | 所在线程 | 当前直接调用的存储/库存接口 | 同步维护的状态 |
|---|---|---|---|---|---|
| B1 | 启动开库 | [initStore](../src/game/bridge.cpp#L252) | 游戏线程 | `storeOpen` → `descSetTypeResolver` → `lib::init`（内调 `storeInit` + `storeLoadAll` + `descFill`）→ `storePath` | 云模式状态、数据指纹、界面恢复状态、初始化完成标记 |
| B2 | 主菜单云模式热切换 | [processCloudModeSync](../src/game/bridge.cpp#L449) | 游戏线程 | `storeWritable`、`storeNeedsCheckpoint`、`storeCheckpointIfNeeded`、`storeShutdown` → 再调 `initStore` | 清空待取回队列、放弃旧库未完成补删、切换提示 |
| B3 | 面板一键恢复 / 关闭提示 | [processStoreRecovery](../src/game/bridge.cpp#L779) | 游戏线程 | `storeDismissNotice`、`storeRunRecovery` → `lib::replaceAll`（内调 `descFill`） | 放弃未完成补删、数据指纹、界面恢复状态、恢复提示 |
| B4 | 共享仓库 / 地面拾取入库 | [tryCapture](../src/game/bridge.cpp#L1774)、[tryCaptureGroundPickup](../src/game/bridge.cpp#L727)、[saveCapturedRecord](../src/game/bridge.cpp#L671) | 游戏线程 | `storeWritable`、`lib::isFull`、`lib::add`（内调 `storeAppend` + `descUpsert`）、`storePath` | 空库首件对齐数据指纹、已入库计数 |
| B5 | 共享仓库取回回填与补删 | [processInserts](../src/game/bridge.cpp#L923) | 游戏线程 | `storeWritable`、`storeVaultId`、`storeCanRemove`、`lib::markReturned`、`lib::remove`（内调 `storeRemove` + `descDelete`） | 内存短时补删待办 `[E505]`、已取回计数 |
| B6 | 面板直接删除 | [processDelete](../src/game/bridge.cpp#L750) | 游戏线程 | `storeWritable`、`lib::read`、`lib::remove`（内调 `storeRemove` + `descDelete`） | 删除代次与内容签名核对、删除失败状态 |
| B7 | 空闲定期切代 | [processStoreCheckpoint](../src/game/bridge.cpp#L850) | 游戏线程 | `storeNeedsCheckpoint`、`storeWritable`、`storeCheckpointIfNeeded` | 5 秒重试退避、刷新界面状态 |
| B8 | 刷新缓存与一键修复索引 | [startRefresh](../src/game/bridge.cpp#L1390)、[stepRefresh](../src/game/bridge.cpp#L1437)、[processDescRepair](../src/game/bridge.cpp#L1702) | 游戏线程 + 后台写盘线程 | `lib::snapshot`、`descRebuildStartAsync`、`descRebuildPoll`、`descRebuild`、`lib::clearAllLines`、`lib::clearDescIndexFailed` | 数据指纹、修复状态与失败计数 |
| Q1 | 列表筛选、分页、详情读取 | [panel.cpp](../src/ui/panel.cpp#L663-L1146) | 查询线程 / 渲染线程 | `descListTypes`、`descQueryIds`、`descInterruptQuery`、`descFetchRows`、`descLoadLines`、`lib::snapshot`、`lib::read` | 面板本地过滤与分页缓存 |
| Q2 | 查询失败后点击「重试连接」 | [panel.cpp](../src/ui/panel.cpp#L2033-L2037) | 渲染线程 | 直接调用 `descCloseQueryConn()` | 清除查询失败标志 |

> 其余模块（`src/app/main.cpp`、`src/app/frame.cpp`、`src/game/hooks.cpp`、`src/game/ports/*`、`src/ui/present.cpp`）都没有直接调用存储写入逻辑。

---

## 3. 现状暴露出的 5 个真实维护痛点

1. **开库、切库、恢复三条路径各自拼装收尾逻辑，且藏着全局开关变量**
   - 启动（`initStore`）、恢复（`processStoreRecovery`）、主菜单切云模式（`processCloudModeSync`）三处各自串着写：载入数据 → 刷进内存库存 → 更新缓存指纹 → 刷新界面状态 → 清理旧补删任务。之前漏刷只读旧库列表、恢复后漏保存数据指纹导致 2 秒后误报缓存过期，都是因为这三条路径各写各的。
   - 此外，因为 `storeOpen()` 在 `bridge.cpp` 里调、而 `storeInit()`/`storeLoadAll()` 在 `lib::init()` 里调，[store_vault.cpp](../src/platform/store_vault.cpp#L1692-L1747) 不得不塞了 `g_openedViaStoreOpen` 和 `g_checkImportOnLoad` 两个全局开关变量暗中传状态，导致 `storeInit(dir)` 在游戏里会忽略参数变成空壳，在测试里却会新建无锁本地库，很容易踩坑。

2. **控制头文件随公共头到处扩散，界面层也能碰到改档函数**
   - [gdia.h](../src/gdia.h#L15) 和 [world_port.h](../src/game/ports/world_port.h#L7) 实际只用到几个状态类型和枚举，却把整个 `platform/store_control.h` 都带进了 `panel.cpp`、`frame.cpp`、`hooks.cpp`、`stash_port.cpp` 等近十个文件；[store_internal.h](../src/platform/store_internal.h#L17) 也把控制头间接带给了其他平台存储文件。
   - 更关键的是，[panel.cpp](../src/ui/panel.cpp#L24-L26) 还能直接看到 `storeRemove` 和 `lib::remove`，未来一旦有人顺手在界面代码里调了删除，就会跳过角色模式、内容签名和只读保护校验。

3. **`bridge.cpp` 职责偏重，6 处写操作各自重复写检查条件**
   - `bridge.cpp` 目前有 1,830 行，既管游戏仓库页、地面拾取、装备过滤、临时装备重建，又管所有存档开关、恢复、补删、切代和提示文案。6 处改动存档的代码各自重复核对是否已初始化、云开关是否变动、是否可写、是否正在等补删、是否处于版本保护只读等条件，一改规则就要满文件找。

4. **切库与恢复没有等后台索引修复收尾，存在新旧库状态串写风险**
   - 每帧顺序是先轮询索引修复，再检查切库和恢复（[frame.cpp](../src/app/frame.cpp#L84-L88)）。当前 [processCloudModeSync](../src/game/bridge.cpp#L483) 和 [processStoreRecovery](../src/game/bridge.cpp#L780) 只等了属性刷新（`refreshBusy()`），没有等独立的本地索引修复（`descRepairStatus() == Running`）。
   - 如果旧库 A 的索引修复刚好在切库前一瞬间写盘成功，同帧切到库 B 后，下一帧收到 A 的成功结果，就会把 A 的缓存指纹写进 B 的会话状态，还会把 B 的索引失败计数误清掉（不会写坏 B 的装备文件，但会让内存状态错乱）。

5. **两处界面线程的小隐患**
   - **提示文字指针可能在同一帧里失效**：[panel.cpp](../src/ui/panel.cpp#L1872) 在一帧开头调用 `storeIssue()` 拿到一个指向内部缓冲区的 `const char*` 指针；随后画工具栏和设置弹窗时，[L1383](../src/ui/panel.cpp#L1383) 和 [L1420](../src/ui/panel.cpp#L1420) 又在同一线程调了一次 `storeIssue()` 改写这个缓冲区；最后 [L1988](../src/ui/panel.cpp#L1988) 再拿开头保存的旧指针显示文字。一旦内容变长触发内存重新分配，旧指针就会指向失效内存。同时跨线程读写的 `g_dataChanged` 也还不是标准的原子或快照字段。
   - **点击「重试连接」可能在渲染线程里等锁**：[panel.cpp](../src/ui/panel.cpp#L2034) 直接在渲染线程调 `descCloseQueryConn()`，会同步等待文件锁和查询线程锁。

---

## 4. 轻量收敛方案

**结论：值得做一次轻量的结构收敛。** 不动底层双槽引擎、不引入复杂框架，核心只做四件事：**拆清头文件、抽出唯一存档会话模块、统一开库与发布契约、用编译前门禁把关**。

### 4.1 收敛后的目标依赖图

```mermaid
flowchart TD
    TYPES["src/core/store_types.h (纯状态与枚举，无函数)"]
    GDIA["src/gdia.h"]
    WPORT["src/game/ports/world_port.h"]
    PANEL["src/ui/panel.cpp (读状态副本 + 只读查询)"]
    BRIDGE["src/game/bridge.cpp (专注游戏仓库、拾取、过滤、重建)"]
    SESSION["src/game/vault_session.{h,cpp} (唯一存档业务入口)"]
    LIB["src/core/library.cpp (内存库存 + 取回队列)"]
    PORT["src/core/store_port.h"]
    CTRL["src/platform/store_control.h (仅 vault_session 与 store_vault 引入)"]
    PLATFORM["src/platform/store_{codec,backend,vault,desc}.cpp"]

    GDIA --> TYPES
    WPORT --> TYPES
    PANEL --> GDIA
    PANEL -->|只读查询（查询线程负责重连）| PORT
    BRIDGE -->|调用少数协作函数| SESSION
    BRIDGE -->|读快照与队列| LIB
    SESSION -->|唯一业务调用者| CTRL
    SESSION --> LIB
    SESSION --> PORT
    LIB --> PORT
    CTRL --> TYPES
    PLATFORM --> TYPES
    PLATFORM --> PORT
    PLATFORM -.->|仅 store_vault.cpp 显式引入| CTRL
```

### 4.2 拆分纯类型头 `src/core/store_types.h`

- 把 `GameCloudState`、`StoreRecoveryAction`、`StoreRecoveryResult`、`StoreStatus` 从 `platform/store_control.h` 抽到 `src/core/store_types.h`（纯数据结构，零函数、零平台头）。
- `src/gdia.h`、`src/game/ports/world_port.h`、`src/platform/store_internal.h` 全部改引 `core/store_types.h`；`src/ui/panel.cpp` 删除对 `platform/store_control.h` 的引入。
- 只有 `src/platform/store_vault.cpp`（实现方）与 `src/game/vault_session.cpp`（唯一业务调用方）显式包含 `platform/store_control.h`（测试文件按需显式包含）。
- 顺手把 50 万件上限常量 `kMaxItems` 放到 `core/item.h`（`core/library.h` 保留别名兼容），删掉 `store_vault.cpp` 对 `core/library.h` 的反向引入。

### 4.3 合并正式开库接口，彻底退出旧开库链路

为彻底删掉 `g_openedViaStoreOpen` 和 `g_checkImportOnLoad` 这两个隐藏全局开关，**不能只删判断留着旧接口**（否则残留的 `storeInit(cacheDir)` 会把已选好的 Steam 后端悄悄替换成本地无锁后端，把 Steam 缓存目录当成装备库来写；而 `src/core/library.cpp` 里的 `lib::init` 仍调用 `storeInit` / `storeLoadAll`，如果只删平台实现还会导致正式 DLL 链接失败，留着 `lib::init` 又会多出一条绕过会话直接重开库的口子）。

做法很干脆：

1. **删除生产端旧开库链路**：直接移除 `core/library.{h,cpp}` 中的 `lib::init` 与 `InitResult`，以及 `core/store_port.h` 中的 `storeInit` / `storeLoadAll`（把 `storePath` 挪到 `store_control.h` 统一受门禁保护）。装入内存库存只保留唯一入口 `lib::replaceAll`。
2. **正式开库一步到位**：在 `store_control.h` 中将开库与首载合为单一函数 `storeOpenAndLoad(root, cloudState, outItems)`，内部依次完成装配后端、获取库锁、首载 6 槽与首次 IAGD 导入检查；恢复重试（`RetryReload`）照常保留原有导入语义。**若首次开库或切库时没拿到后端（例如被另一进程锁住报 `[E206]`/`[E207]`），立刻清空当前描述库路径**，防止随后发布空列表时在没有持锁的情况下误建或覆盖别的实例正在用的 `items.desc.db`（等解锁后重试成功再绑定实际缓存路径）。是否开库成功与是否可写一律以 `storeStatus()` 为准，不靠目录或列表是否为空反推。
3. **测试一并同步迁移**：
   - `tests/main.cpp`（8 处 `lib::init`）：在测试文件内用一个 3 行小助手直接调 `lib::replaceAll(副本, stamp)`，继续保留内存假磁盘用于验证重启恢复；
   - `tests/steam_store.cpp`（18 处 `storeOpen`，含 `E207` 锁占用用例）、`tests/p1_regression.cpp`（11 处）、`tests/p1_storage.cpp`（1 处）：一并改走 `storeOpenAndLoad` 或统一测试开库助手，并同步替换依赖旧 `InitResult` 的断言，同时继续保留 Steam 缓存目录零装备镜像的校验；
   - `tests/sqlite_query_test.cpp`（3 处）：仅在平台内部为离线 SQLite 查询测试保留显式的本地无锁目录打开函数。

### 4.4 建立唯一存档业务入口 `src/game/vault_session.{h,cpp}`

把 `bridge.cpp` 里管理存档生命周期、写前核对、恢复、补删、定期切代、数据指纹和界面状态快照的代码整体搬进 `src/game/vault_session.cpp`。

#### 1) 尽量做减法：复用现有公开函数，明确开库分工

- **复用现有公开入口**：面板和每帧调度已经有的公开函数（[gdia.h](../src/gdia.h#L31) 的 `storeInitialized`、`storeRecoveryUiState`、`requestStoreRecovery`、`dismissStoreNotice`、`storeModeLabel`、`storeSwitchNotice`、`dismissStoreSwitchNotice`、`dataChanged`，以及 [bridge.h](../src/game/bridge.h#L20) 的 `processCloudModeSync`、`processStoreRecovery`、`processStoreCheckpoint`、`pollDataStamp`）**直接由 `vault_session.cpp` 实现**，不再额外包一层同名转发函数。
- **明确 `initStore` 与 `openVault` 的分工**：保留 [gdia.h](../src/gdia.h#L31) 的 `initStore(cloudState)` 作为启动和主菜单热切换复用的唯一总入口（仍在 `bridge.cpp` 中负责准备 ARZ/图标资源、注册类型解析器 `descSetTypeResolver`、读取拾取和过滤偏好，随后调用 `vault::openVault(...)` 完成开库与快照发布），避免启动和热切两处各写一遍资源准备。
- **保留一个刷新资格判断**：面板在渲染线程调用现有的 `canRefreshCache()`（[panel.cpp](../src/ui/panel.cpp#L1979)），直接复用它即可，不再另起一个仅游戏线程的重复函数。
- **不做 `g_pendingItem` 反向回调**：当前生产代码取回满仓时已经靠 `ManagedItem` 当帧自动回收对象，`g_pendingItem` 在生产路径中永远为空（只在旧 R02 测试里手工赋过值），留给 `bridge.cpp` 自行整理即可，无需反向调用。

`src/game/vault_session.h` 只需给 `bridge.cpp` 暴露一小组聚焦的内部协作函数：

```cpp
namespace gdia::vault {

// ---- 开库与入库（仅游戏线程）
void openVault(const std::string& root, GameCloudState cloudState, const std::string& activeMod);
void shutdownForSwitch();                                       // 主菜单热切换前尽力切代并关闭旧后端
bool canDeposit(void* engine, bool refreshBusy);               // 前置快速过滤（拾取钩子先核对主线程再调此项）
bool depositItem(void* engine, bool refreshBusy, ItemRecord& r,
                 const char* source, const std::string& activeMod); // 内部自行再做全套写前校验

// ---- 取回三态预检、提交与补删（仅游戏线程）
enum class WithdrawCheck : uint8_t {
    Ready,      // 可写且装备仍在库中，允许把重建好的装备放进游戏共享仓库
    Pause,      // 当前只读、云开关变动或正在等补删：保留队首，立刻停止本批
    StaleItem,  // 当前库可写，但这条记录已不在库中：丢弃队首，继续下一件
};
WithdrawCheck checkWithdraw(void* engine, uint32_t id, uint64_t* vaultIdOut = nullptr);
// 仅在游戏 AddItem 成功后调用：先标成已取回再写盘移除。
// 返回 true = 已移除，可继续下一件；返回 false = 已进入内存补删 [E505]，必须立刻停止本批，绝不重调 AddItem。
bool commitWithdraw(uint32_t id, uint64_t vaultId, uint64_t contentSig);
bool retryPendingRemoval(void* engine, bool refreshBusy);      // 关仓后也会继续重试，核对模式/库 ID/内容签名
bool hasPendingRemoval();

// ---- 直接删除与描述指纹协同（仅游戏线程）
enum class DeleteResult : uint8_t { Ok, PreconditionFailed, WriteFailed };
DeleteResult deleteItem(void* engine, uint32_t id, uint64_t expectedGen, uint64_t expectedSig, int playerMode);
// 由属性刷新 / 索引修复各自算好目标指纹后通知；同时更新当前指纹与已保存指纹，避免下次入库沿用旧指纹
void setDataStampsAfterDescRebuild(const std::string& currentStamp, const std::string& savedStamp,
                                   bool hasCurrentModItems);
std::string activeStorePath();                                  // 仅用于打日志

}  // namespace gdia::vault
```

> **关于热切库与未完成补删的取舍**：保持现有行为——在主菜单切换云存档模式时，如果旧库还有一条未写盘成功的内存补删，直接放弃它（切回旧库时那一件可能会再次出现，符合项目允许极端情况下少量复制的取舍）。不把补删做成阻塞切库的条件（否则模式变化会让补删拒绝执行，双方互相死等），也不为此重新引入磁盘待删文件。

#### 2) 唯一内部发布通道 `publishSnapshot` 的 4 种明确约定

所有整库加载与恢复结果统一走 `vault_session.cpp` 内部的 `publishSnapshot(...)`（复用 `lib::replaceAll` 一次完成排序、填充描述、清空取回队列与推进库存代次），按场景明确行为：

| 场景 | 库存列表、数据指纹与界面状态怎么处理 |
|---|---|
| **首次开库 / 主菜单切换到另一库** | 总是发布目标库结果。即便目标库被占用打不开，也要清空描述库路径、把列表更新为空并显示目标库的只读原因（既不残留上一库的装备，也不在无锁状态下触碰目标目录的描述库）；“是否初始化完成”与“当前是否可写”分开判断。 |
| **同库恢复返回 `Failed`** | 保留原来的库存列表、代次与数据指纹不动，只结束本次处理中状态并展示失败原因。 |
| **恢复返回 `LoadedReadOnly`**（例如重试转入 `[E301]` 情形 B） | 发布读到的旧库快照与指纹，保持只读状态与恢复按钮，不弹“已恢复正常”提示，保留可能附带的说明。 |
| **恢复返回 `RecoveredWritable` 或 `CancelledReloadedWritable`** | 完整发布一次（哪怕是合法空库也要发布），同步保存最新指纹并清掉只读提示；文案区分“已恢复正常”与“检测到文件已更新，已取消覆盖并自动重载”。 |

同时遵守两条状态同步纪律：
- 普通的界面状态刷新（如补删状态变化、关闭弱提示）不得把正在排队执行的恢复请求标记 `pending` 意外清掉，只有恢复执行结束才清 `pending`。
- 拿 UI 互斥锁时只做内存拷贝，绝不在锁内读磁盘、调 Steam 接口或查 SQLite。

### 4.5 顺手收口两处线程与时序隐患

1. **切库与恢复等待本地索引修复结束**
   - 保持 [frame.cpp](../src/app/frame.cpp#L84-L88) 现有的每帧推进顺序（先推进索引修复，再查切库与恢复）。在 `processCloudModeSync` 和 `processStoreRecovery` 里，与 `refreshBusy()` 并列增加一条判断：若 `descRepairStatus() == DescRepairStatus::Running`，直接保留请求、留到下一帧再执行（**先检查是否忙碌，再取走恢复请求**，不会吞掉玩家点击，也不影响普通入库取回）。
   - 属性刷新与索引修复各自根据自身结果决定目标指纹再调 `setDataStampsAfterDescRebuild(...)`：属性刷新只要有部分装备生成失败，就继续保留“待刷新”提示，不会因为 SQLite 复用了旧缓存而被误判成全部最新；刷新成功时同时更新当前指纹与已保存指纹。

2. **界面按值拿完整状态快照（保留运行期不兼容只读原因）+ 查询线程放锁后再重连**
   - 在 `StoreRecoveryUiState` 里新增 `std::string issueText`（并把 `g_dataChanged` 改成 `std::atomic<bool>` 或一并放进快照）。
   - **保留运行期实时不兼容保护提示**：游戏接口不兼容只读保护（如进世界自检或结构校验触发的 `[E108]`）是在开库之后由游戏侧随时触发的，期间存档本身状态没有变化。因此 `storeRecoveryUiState()` 在复制完存档状态并释放互斥锁后，仍需优先检查一次 `game::ports::abiReadOnlyLock()`，如果已触发就用对应错误码覆写这份副本的 `issueText`。面板每帧开头只取一次副本，用 `!ui.issueText.empty()` 判断是否禁用操作并直接绘制，彻底消除旧指针同帧被改写失效的问题（游戏线程真正执行写入时仍照常独立核对）。
   - 面板点击「重试连接」时，保留 `g_hasLastFilter = false` 触发新一轮查询提交，并在 `g_qWorker.mu` 下置位一个 `reqResetConn = true` 标志；查询线程被唤醒后，在锁内取走并清零该标志，**释放锁之后**再调用 `descCloseQueryConn()` 然后执行查询——这样点击重连与取结果都不会卡住渲染线程（分页和详情点查仍按原有各自小锁工作）。

### 4.6 在 `build.ps1` 补齐按调用者分层的编译前门禁

沿用 `build.ps1` 现有的文本静态检查方式，直接按“谁允许调用什么”写清规则（暂不拆分 `store_port.h` 与 `library.h`，避免大面积改头文件）：

| 受限入口 | 允许的生产调用者 | 其他位置一律编译报错 |
|---|---|---|
| `#include "platform/store_control.h"` | 仅 `src/platform/store_vault.cpp`、`src/game/vault_session.cpp` | `core/`、`ui/`、`app/`、`bridge.cpp`、`hooks.cpp`、`ports/` 及其他平台文件 |
| `#include "platform/store_internal.h"` | 仅 `src/platform/store_*.cpp` | 所有业务与界面文件 |
| `store_control.h` 全部控制函数（开库、加载、恢复、切代、状态、可写、路径、库 ID、提示、关闭等） | 业务层仅 `src/game/vault_session.cpp`（平台内仅实现文件） | 其他一切生产文件 |
| `storeAppend` / `storeRemove`、`descFill` / `descUpsert` / `descDelete` | 平台以外仅 `src/core/library.cpp` | `ui/`、`app/`、`bridge.cpp`、`vault_session.cpp` 等 |
| `lib::add` / `lib::remove` / `lib::markReturned` / `lib::replaceAll` | 业务层仅 `src/game/vault_session.cpp` | `ui/`、`app/`、`bridge.cpp` 等 |
| `descSetTypeResolver`、`descRebuild*` | 仅初始化、刷新与修复所在文件（`bridge.cpp`）及平台实现 | `ui/`、`app/`、`core/` 等 |
| 只读查询（`descQueryIds` 等）与快照读取（`lib::snapshot` / `lib::read`） | 面板与查询线程可直接使用；重连的 `descCloseQueryConn` 仅在查询线程放锁后执行 | 注：查询线程与按钮同在 `panel.cpp`，文件级门禁无法区分线程，该项由重连回归测试验证，无需为此拆文件 |

同时把新增的 `src/game/vault_session.cpp` 一并纳入 `build.ps1` 现有的两条门禁：**禁止直调 `game::api()` / 硬编码偏移**，以及**禁止感知本地或 Steam 后端分支**。

---

## 5. 明确不做的事（防止过度设计）

| 明确不做 | 原因 |
|---|---|
| 不把面板的 5 个只读 SQLite 查询（`descListTypes` / `descQueryIds` / `descFetchRows` / `descLoadLines` / `descInterruptQuery`）再套一层转发 | 它们本来就是运行在查询/渲染线程的纯只读查询端口，套一层透传函数只增代码量、无实际收益。 |
| 不把 `store_port.h` 或 `library.h` 强行拆成读写两套头文件 | 用 `build.ps1` 编译前门禁即可把住越界调用，无需为拆分头文件多改动几十处引用。 |
| 不把 `core/library.cpp` 合并进 `store_vault.cpp` 或 `vault_session.cpp` | 保持 `core/` 零 Windows 与 SQLite 依赖，才能保住现有 324 项极速核心单测。 |
| 不把 `panel.ini`（界面布局、地面拾取、装备过滤、全屏防切出）并入 `vault_session` | 它们是纯本机界面偏好，和本地/Steam 双槽装备库生命周期完全无关。 |
| 不引入通用泛型仓储、命令总线或跨进程补删持久化文件 | GDIB 是单进程工具，直白的 `gdia::vault` 模块就是最低维护成本的形态。 |

---

## 6. 改动范围、实施节奏与验收清单

### 6.1 涉及文件清单

| 文件 | 变更内容 |
|---|---|
| `src/core/store_types.h`（新增） | 承载 `GameCloudState` / `StoreRecoveryAction` / `StoreRecoveryResult` / `StoreStatus` |
| `src/core/item.h`、`src/core/library.{h,cpp}`、`src/core/store_port.h` | 将 `kMaxItems` 移入 `item.h`（`library.h` 保留别名）；移除生产端 `lib::init`、`InitResult` 与 `storeInit` / `storeLoadAll`，将 `storePath` 迁至 `store_control.h` |
| `src/platform/store_control.h`、`store_internal.h`、`store_vault.cpp` | 改引 `store_types.h`；提供 `storeOpenAndLoad`（打开失败时清空描述库路径），移除两个隐藏全局开关；仅给 SQLite 测试留显式无锁入口 |
| `src/game/ports/world_port.h`、`src/gdia.h` | 改引 `core/store_types.h`；`StoreRecoveryUiState` 纳入 `issueText` 副本 |
| `src/game/vault_session.{h,cpp}`（新增） | 承接全部存档开关、切库、恢复、写入门禁、取回提交/补删、定期切代与数据指纹协同 |
| `src/game/bridge.cpp` | 保留 `initStore` 资源准备与 `canRefreshCache`；移除分散的存储控制与状态代码，改调 `vault::*`；切库与恢复等待索引修复收尾 |
| `src/ui/panel.cpp` | 移除 `store_control.h` 引入；整帧复用一份 UI 状态副本；「重试连接」改由查询线程放锁后重连 |
| `build.ps1` | 纳入 `vault_session.cpp` 编译（集成测试按同方式排除重复编译），补全调用者允许表门禁 |
| `tests/main.cpp`、`tests/steam_store.cpp`、`tests/p1_regression.cpp`、`tests/p1_storage.cpp`、`tests/sqlite_query_test.cpp` | 同步迁走旧开库调用（含 `main.cpp` 8 处与 `steam_store.cpp` 18 处），更新 `[E108]` UI 副本断言，并补齐下文验收用例 |

### 6.2 两步实施节奏

1. **先稳住当前 2 GSV + 4 WAL 基线**：先完成现有双槽存储的实机测试并提交一个干净基线，避免把“新存储功能”和“代码结构收敛”混在同一个大提交里。
2. **再单独推进收敛**：先做结构迁移（拆类型头、合一开库、`vault_session` 收口、补齐门禁），再把索引修复时序和 UI 副本/异步重连这两处小改进验证清楚，最后跑全量 `.\build.ps1 -Test` 与一次实机冒烟。

### 6.3 落地后的核心验收清单

| 验收项 | 预期结果 |
|---|---|
| **编译前门禁反例** | 在面板或 `bridge.cpp` 中试写 `storeRemove`、`lib::remove` 或包含 `store_control.h`/`store_internal.h` 均被 `build.ps1` 拦截；合法的只读查询、排队、会话写入正常通过 |
| **开库、模式切换与锁失败保护** | 生产源码不再声明或调用旧 `lib::init` / `storeInit` / `storeLoadAll`；本地模式零 Steam 调用；开云且 Steam 关同步时只写 Steam 接口、缓存目录零装备文件；**目标库被锁（`[E206]`/`[E207]`）切过去后显示空列表且不创建、不改写目标目录里的 `items.desc.db`**，释放锁重试正常加载；IAGD 首载与重试沿用现有行为 |
| **恢复流程** | 保留 `E207 → 重试进入 E301 只读展示旧库 → 以旧档继续恢复可写` 回归；补充验证：同库恢复失败保留原列表与代次、确认前好档到达时取消覆盖只发布一次并正确提示 |
| **存取、取回与删除** | 满仓或游戏拒收不修改装备本体；模拟交付后写盘移除失败，确认立即停止本批、关仓可补删、切库或换号不误删；过期删除请求仍精确返回 `[E512]` |
| **索引修复、动态不兼容提示与界面线程** | 旧库 A 刚完成修复同帧切到库 B，B 的指纹和索引失败计数不被 A 覆盖；运行期触发 `[E108]` 不兼容保护时，UI 状态副本的 `issueText` 立即带出 `[E108]` 且正常状态为空串允许操作；面板同一帧多次读提示不产生指针失效；连续点击「重试连接」并改筛选条件时，查询线程放锁后重连、以最新条件查询且不丢失重连请求 |
| **全量自动化回归** | 仓库根目录执行 `.\build.ps1 -Test` 全部通过（core、ABI、双槽存储、SQLite、集成与 WARP 渲染回归） |
