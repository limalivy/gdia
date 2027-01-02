# GDIB 架构与运行机制

产品已由 GDIA 升级为 GDIB，源码沿用 `gdia` 命名空间。项目围绕装备仓库和轻量地面过滤组织。游戏接口集中登记 25 项游戏及引擎导出，最多启用 6 个游戏钩子。窗口消息和 DirectInput 由界面模块处理。玩家操作见 [README](README.md)，开发与验证约定见 [AGENTS](AGENTS.md)。

## 运行结构

GDIB 由 x64 `d3dcompiler_43.dll` 代理和 `GDIB.dll` 组成。代理随 Grim Dawn 加载 `Direct3D11.dll` 时由静态导入载入（不在 Windows 内核 `\KnownDlls` 中，且与 DPYes 的 `winmm.dll`、ReShade 的 `dxgi.dll`/`d3d11.dll` 等常见插件完全错开）。主 DLL 等待进程启动满 15 秒，再执行 `preflight()` 核对必需导出与节区属性（不再按 PE 大小/时间戳强阻断）；预检、符号解析或必需钩子失败时立即回滚停用并通过 Windows 托盘气泡通知用户。交换链槽位归属由渲染模块另行检查。版本校验与符号维护见 [符号维护手册](docs/symbols.md)，代理启动细节见 [Steam 载入设计与实测](docs/steam-auto-inject.md)。

| 层 | 职责 | 主要入口 |
| --- | --- | --- |
| `app` | 启动与回滚、每帧调用顺序、实机面板操作、实机和沙盒副本共用的读取 | `main.cpp`、`frame.cpp`、`live_panel_host.cpp`、`panel_reader.cpp` |
| `game/abi` | 描述游戏交给 GDIB 的对象布局、调用约定和可用能力 | `version_spec.h`、`msvc_abi.h` |
| `game/ports` | 读取角色、物品、仓库，交付或回收临时物品，执行进世界自检并记录首个只读原因 | `world_port.cpp`、`item_port.cpp`、`stash_port.cpp`、`object_lifecycle.cpp`、`abi_self_test.cpp`、`abi_guard.cpp` |
| `game` | 接收游戏事件，决定何时切换资源、操作装备库、存取装备、刷新属性或过滤地面装备 | `symbols.cpp`、`hooks.cpp`、`world_resources.cpp`、`vault_session.cpp`、`item_transfer.cpp`、`desc_refresh.cpp`、`loot_filter_service.cpp` |
| `core` | 管理库存、快照、运行态与提示文案，定义搜索、分组、对比、偏好与地面过滤规则。只读查询与写入分开声明 | `library.cpp`、`runtime_state.cpp`、`store_messages.cpp`、`notify.h`、`query_types.h`、`query_port.h`、`store_port.h`、`panel_model.cpp`、`compare.cpp`、`loot_filter.cpp`、`error_codes.h` |
| `platform` | 本地与 Steam 文件读写、双槽存档、单件装备编码、旧档迁移与导入、本机设置和游戏资源 | `store_backend.cpp`、`store_vault.cpp`、`store_codec.cpp`、`item_codec.cpp`、`store_legacy.cpp`、`store_import.cpp`、`user_prefs.cpp`、`paths.cpp`、`arz.cpp`、`arc.cpp`、`icons.cpp` |
| `platform/index` | 管理本机 SQLite 检索库。Schema 常量、连接、查询、写入和后台重建各有一个入口 | `index_schema.h`、`index_db.cpp`、`index_query.cpp`、`index_write.cpp`、`index_rebuild.cpp` |
| `ui` | 面板布局、筛选、提示、弹窗、同款对比、绘制、键鼠和中文输入 | `panel_host.h`、`panel_view_state.h`、`panel_query.cpp`、`panel_filters.cpp`、`panel_banners.cpp`、`panel_widgets.cpp`、`panel_popups.cpp`、`panel_comparison.cpp`、`panel.cpp`、`present.cpp`、`input_gate.h`、`ime.cpp` |
| `proxy` | 加载主 DLL 并尾跳转发系统 `d3dcompiler_43` 全部 17 项导出 | `d3dcompiler_43_proxy.cpp`、`d3dcompiler_43_exports.inc` |

### 新功能应该放在哪里

下表中的源码路径从 `src/` 起算，测试文件均在 `tests/` 中。新增编译文件时，在 [build.ps1](build.ps1) 对应的功能分组登记一次。

| 需求 | 先改哪里 | 怎样验证 |
| --- | --- | --- |
| 给已有字段增加筛选条件 | 在 `core/query_types.h` 加条件并更新比较逻辑，在 `ui/panel_filters.cpp` 放控件。在 `platform/index/index_query.cpp` 和测试用的 `tools/memory_query.cpp` 实现相同的筛选 | `sqlite_query_test.cpp` 对照结果和顺序，`ui_sim_test.cpp` 检查宽窄屏 |
| 改同款分组、属性对比或搜索规则 | 分别改 `core/panel_model.cpp`、`core/compare.cpp`、`core/query.cpp` | `main.cpp`，涉及查询再跑等价测试 |
| 改装备详情或增加取回按钮 | 改 `ui/panel_popups.cpp` 或 `ui/panel_widgets.cpp`，复用面板已有的取回请求 | `ui_sim_test.cpp` 核对显示和发出的装备编号 |
| 新增一种入库来源 | 在 `game/item_transfer.cpp` 决定接收或退回。需要新的游戏读法时才扩充 `game/ports/`，沿用 `vault_session` 保存 | `item_transfer_test.cpp` 模拟接收、拒收、满页和只读，`p1_regression.cpp` 验证实际调用顺序 |
| 改本地或云端文件操作、导入或迁移 | 文件操作改 `platform/store_backend.cpp`，导入改 `store_import.cpp`，旧档升级改 `store_legacy.cpp`。保持本地和 Steam 共用一套存档规则 | `steam_store.cpp` 用同一批数据验证两端结果与中断恢复 |
| 改刷新、修复或存档提示 | 任务顺序看 `app/frame.cpp` 和 `game/desc_refresh.cpp`。编号登记在 `core/error_codes.h`，提示文字改 `core/store_messages.cpp`，横幅布局改 `ui/panel_banners.cpp` | `p1_regression.cpp` 检查任务互斥和切库，`ui_sim_test.cpp` 检查提示及按钮 |
| 增加设置开关 | 交互选项放 `core/user_prefs.h`，地面过滤规则放 `core/loot_filter.h`。本机读写改 `platform/user_prefs.cpp`，控件改 `ui/panel_popups.cpp`，按组提交 | `main.cpp` 验证规则，`p1_regression.cpp` 重新读取设置 |
| 改按键、输入法或鼠标拦截 | 共用判断在 `ui/input_gate.h`，Windows 消息、DirectInput 和中文候选分别看 `ui/input.cpp`、`ui/dinput_hook.cpp`、`ui/ime.cpp` | `p1_regression.cpp` 验证输入，进游戏检查窗口与全屏 |
| 游戏更新后装备结构变化 | 先看 [符号维护手册](docs/symbols.md)，核对 `game/abi/`、`game/api.h`、`game/symbols.cpp` 与 `game/ports/item_port.cpp` 的双向转换 | `game_abi_test.cpp` 和 `tools/verify-game-abi.ps1 -RequireGame`，进世界核对自检结果 |

### 模块如何配合

- **面板读取**。面板通过 `IPanelHost::reader()` 读取库存与检索结果。实机和沙盒副本共用 [panel_reader](src/app/panel_reader.cpp)，写入权限由各自的宿主管理。同步测试和后台查询共用同一个执行过程。纯模拟场景使用内存查询。
- **装备存取**。游戏钩子把事件交给 `item_transfer`。读装备和校验资格由 `item_port` 一次完成。取回时 `stash_port` 调用游戏原有的交付函数。是否允许写入由 `vault_session` 决定，库存通过 `store_port.h` 请求增删。
- **主档与检索库**。主档保存装备本体。开库和恢复后，主档将库编号、缓存路径和库存是否完整交给检索库。检索库用快照重建，库存变化时放弃过期结果，关闭时等写入结束。检索模块无需读取主档的内部变量。两边共用 [单件装备编码](src/platform/item_codec.cpp)。
- **任务优先级与切库**。核心操作严格遵循 **存装备（P0）> 取装备（P1）> 找装备（P2）> 缓存刷新/索引修复等辅助功能（P3）**。刷新属性和修复索引共用一次后台写入流程，但遇 P0 存装备、P1 取回/删除/存档恢复/云切换时立即中止让路（低优先级指纹轮询与后台空闲切代才避让维护任务）。换入新库存时清除上一个库的刷新、修复和删除提示；仅核心 ABI 结构异常触发的只读保护会保留到退出游戏。

### 线程与数据归属

- **真实线程模型**：《恐怖黎明》的窗口消息、`GameEngine::Update` 与 DXGI `Present` **同在游戏主线程**（`initGraphics` 启动时即强校验 `window == present == update` 三者线程一致）。GDIB 额外仅使用 3 个独立后台线程：① `DllMain` 拉起的启动初始化线程（完成预检、符号与钩子安装后退出）；② `ui/panel_query.cpp` 的 SQLite 异步列表查询工作线程；③ `platform/index/index_rebuild.cpp` 的 SQLite 后台全量重建落盘线程（按需启动）。
- `GameEngine::Update` 提供主线程游戏逻辑调度点。每帧读取当前角色、模式与共享仓库状态，按需同步活跃 Mod 资源、触发进世界活体自检，并推进取回回填、删除、分帧缓存重建、云模式热切换、存档恢复动作与定期切代。
- `gdia::lib` 管理装备记录、500,000 件全库上限（`kMaxItems`）、取回队列和数据版本。快照采用 `shared_ptr<const ItemList>`（元素为不可变 `shared_ptr<const ItemRecord>`）配合 `store_codec.cpp` / `store_vault.cpp` 的紧凑载荷池，变更只替换受影响条目并浅拷贝指针数组，避免面板每帧深拷贝。
- DXGI `Present` 阶段（同在主线程）消费只读快照与点查结果驱动面板绘制，列表筛选/排序由后台查询线程通过 SQLite `items.desc.db` schema v2 只读连接（`SQLITE_THREADSAFE=1`）执行；后台重建线程异步完成描述库落盘，落盘完成后释放常驻内存中的属性行以降低内存占用。面板提交取回、删除或分帧刷新请求，主线程按帧预算处理。
- 图标系统按规范化贴图路径去重，在主线程 `Present` 阶段按需懒加载并维护 512 张上限的 GPU 纹理 LRU 池；淘汰的旧 SRV 延迟至下一帧 `pump()` 释放，启动阶段零全库预加载。图标全部通过本体/资料片/活跃 Mod 的 ARC + ARZ 离线加载（检测到 Mod 切换时自动热重载），不再扫描 `RenderTexture` COM 指针或从 D3D11 Staging 纹理回读落盘。
- `core/` 只引用标准类型和存储端口；`src/game/*.cpp` 与 `app/frame.cpp` 只能通过 `src/game/ports/` 访问游戏接口；`src/ui/panel*.{h,cpp}` 只通过 `IPanelHost` 访问宿主能力且与 Win32/D3D11/游戏/平台彻底解耦（均由 `build.ps1` 编译前门禁校验）。保持游戏 ABI、Windows、D3D11、SQLite 和 ImGui 头在各自的集成层内。

## 装备转移

### 共享仓库入库

`InventorySack::AddItem` 的两个重载会检查目的页是否为共享仓库的最后一页。只有满足以下全部条件的物品才进入捕获流程：
- 未触发运行期 ABI 只读熔断（`abiReadOnlyLock() == false`）；
- `Item::IsSoulbound` 返回 `false`，且离线 ARZ `soulbound` 标志为 `false`；
- 离线 ARZ `Class` 属于可装备类别（护甲、饰品、武器、盾副手、遗物，`arz::isEquipmentClass`）；
- 非堆叠物品（`stackSize <= 1`）且全库总数未达 500,000 件上限。

暂不可写、达到上限、角色模式/Mod 未知或写入失败时，调用原版流程让物品留在游戏里；达到上限时同步弹出游戏内红色提醒。数据来自 `Item::GetItemReplicaInfo`，成功入库后将拦截下来的原物品交还 `ObjectManager::DestroyObjectEx` 延迟销毁，避免内存泄漏；描述在同次捕获中增量落盘，图标在面板展示时按贴图路径按需懒加载。

### 地面拾取直存（2 钩子进包前拦截）

开关保存在本机 `%LOCALAPPDATA%\GDIB\panel.ini` 的 `[Pickup]` 节中。初始化装备库时读取，只有 `Enabled=1` 表示开启，首次使用、缺失或无效时均关闭。切换立即生效并保存，本机同一 Windows 用户的角色、本地库和 Steam 云库共用该开关（不随 Steam 云同步）。

开启后，使用仅 **2 个原子 MinHook** 在进背包前直接拦截：
1. `CharPickUpConfigCmd::Execute`：仅在单人游戏（`GameInfo::GetIsSinglePlayer`）、游戏主线程、角色在世界内、未处于只读/刷新态时，在 `thread_local GroundPickupScope` 标记本次拾取作用域。
2. `Player::GiveItemToCharacter`：原版命令在执行完 `Item::OnPickup` 和 `World::RemoveEntity` 后调用该函数把物品塞进角色背包。若当前处于作用域且物品通过准入与上限检查，GDIB 直接读取副本并同步落盘到正式库；写入成功则直接返回（跳过进背包）并记录 `capturedItem`，待 `CharPickUpConfigCmd::Execute` 彻底返回后再调用 `ObjectManager::DestroyObjectEx` 延迟销毁（防止命令尾段写回对象产生 UAF）。

这套机制**不触碰角色背包与装备槽、无需 `pickup.pending` 临时文件、无需构造任何栈命令对象**，且即使角色背包已满也能直接收进盒子；写入失败时直接透传原版 `GiveItemToCharacter`，装备照常进背包。多人联机时 `GetIsSinglePlayer()` 返回 `false`，自动完整走原版网络拾取流程，杜绝联机对象不同步、竞态复制或误收队友掉落。

### 取回与删除装备

1. 面板将取回请求放入纯内存队列并标成「待入仓」，此时不修改任何本地或云存档文件，并支持在列表顶部一键取消排队；详情栏提供带二次确认的「删除」操作，直接从正式库与描述缓存移除记录。
2. 共享仓库打开后，游戏线程重新检查角色模式、活跃 Mod、只读状态与目标页。严格只使用倒数第二页（只有一页时用该页）；该页空间不足时暂停回填并按本次开仓会话 / 队首 ID / 待取回数量去重弹出一次性提醒，不向前顺延，也不回填收货末页；期间以 200ms 有界间隔复检 `FindNextPosition`，玩家整理出空位后立即自动恢复。
3. 使用 `Item::CreateItem` 经严格 `tryBuildItemReplica` 与 `verifyReconstructedItem` 回读一致性校验重建副本，经 `FindNextPosition` 与纯只读前置校验（确认当前库可写且装备仍在库中）后调用原版 `AddItem` 回填，单帧最多连续回填 8 件（300ms 内连续音效去重）。回填过程中抑制再次捕获；共享仓库关闭、退出世界或切换角色时立即回收任何未投递的临时对象。
4. 只有在 `AddItem` 返回成功（装备已真实进入共享仓库）后，才修改 GDIB 存档与描述缓存移除对应记录。不再使用也不读取任何磁盘 `return.pending` 文件，取回队列仅限当前进程内存，进程退出或重启后未交付的排队自动取消；若 `AddItem` 成功后移除写盘瞬时失败，仅在当前进程内短时重试移除并暂止后续写入。

普通与专家模式按 `Player::IsHardcore()` 划分。捕获时写入模式，面板按当前模式显示，取回前再次核对。

## 运行期 ABI 自保护与进世界活体自检

由于已移除按 PE 文件大小/时间戳的强阻断，GDIB 通过三层防护确保小热修自动兼容、大版本结构漂移绝不静默写坏存档：

1. **启动预检与能力分层**。`preflight()` 核对 `Game.dll` 的 11 项必需导出。其余 7 项 `Game.dll` 和 7 项 `Engine.dll` 导出按功能选用。必需钩子或覆盖层安装失败时，启动模块回滚游戏钩子并通过托盘提醒。Steam 接口按 `SteamAPI_SteamRemoteStorage_v*`、`SteamUser_v*` 和 `SteamUtils_v*` 前缀查找。
2. **结构读写哨兵**：
   - `readItemReplica()` 使用 `GuardedReplica`（尾部 128 B 哨兵）接收 `GetItemReplicaInfo` 写回，配合 `VirtualQuery` 内存范围校验的 `tryReadMsvcString`；一旦哨兵被覆写或任一字符串指针/容量异常，立即锁存 `replicaLayoutMismatch()`。
   - `fillDisplayText()` 对 `mem::vector<GameTextLineW>` 逐行校验指针范围与 `MsvcWString` 布局；发现异常立即锁存 `displayTextLayoutMismatch()`。
3. **进世界一次性活体自检（Canary Self-Test）**：首次进入角色世界（或切换活跃 Mod）后，由 `runStartupSelfTest()` 使用 ARZ 中的固定样本（优先原版出生盐袋 `records/items/gearaccessories/necklaces/a00_necklace.dbr` + 合法前缀 + 适用项链的灵魂绑定附魔，Mod 缺失时自动动态回退）创建两组托管临时物品：
   - **探针 A（裸装盐袋）**：校验 `CreateItem` → `readItemReplica`（128 B 哨兵 + 字符串布局）→ `IsSoulbound == false` → 双色涂抹写足迹校验（感知扩容/缩容/尾对齐空洞变化）→ `GetUIDisplayText` 步长自动探测与文本非空。
   - **探针 B（带前缀与附魔）**：校验 `CreateItem` → `verifyReconstructedItem` 全字段回读 → `IsSoulbound == true` → 联合约束步长探测且 `GetUIDisplayText` 结果不同于探针 A（排除 `operator=` 自拷贝误放行，语义验证 `prefixRecord` / `enchantmentRecord` 偏移）。
   - 两个探针均由 `ManagedItem` 托管并立刻交还 `ObjectManager::DestroyObjectEx`，零存档污染、零对象泄漏。

运行时发现核心布局异常或核心自检失败（`ItemReplicaInfo` 哨兵/字符串/足迹异常、绑定/语义偏移漂移 `E131`）时，`abi_guard` 保留首次错误编号并锁存只读保护、通知应用；而展示文本异常（`DisplayText` 布局/步长异常 `E108`–`E110`/`E122`/`E123`/`E127`–`E130`）仅触发局部展示降级（面板顶部黄色非阻塞提示），绝不阻塞存/取装备。缺失可选 `ObjectManager` 符号时，取回路径通过 `createItemForWithdraw` 仍可正常工作，不触发全局 `E133` 只读锁。核心只读模式下玩家仍可浏览和搜索，入库、拾取直存、取回、删除和属性刷新会暂停；所有无法入库的场景均遵循**不丢装备底线**，直接交回游戏原流程让装备留在共享仓库或照常进入背包。游戏内红色提示到期前，普通通知不会将其覆盖。

## 游戏对象生命周期

`ItemReplicaInfo` 是跨 ABI 的游戏结构（`0x190` 字节），内部包含 10 个 MSVC `std::string`（32 B SSO）。持久化只保存有效字段，取回时经 `src/game/abi/msvc_abi.h` 的严格版 `tryBuildItemReplica` 构建兼容字符串并做回读校验。结构大小与字段偏移由 `msvc_abi.h` 的 `static_assert` 与 `tools/verify-game-abi.py`（反汇编校验 `operator=` 与 `WriteProperties` 全部 18 个持久字段）双重验证。历史字段布局参考 iagd 的 `GrimTypes.h`。[Grim Dawn Item Assistant](https://github.com/marius00/iagd)

重建物品时将游戏运行时对象 ID 置为 0，单件装备的 `stackSize` 置为 1。旧记录的数量大于 1 时保留库存并禁用取回。无法识别当前 Mod 时拒绝新捕获，取回请求留在队列等待重试。

**遵循「谁托管、谁回收」原则处理 `CreateItem` 临时对象。** `Item::CreateItem` 底层经 `Engine.dll` 的 `ObjectManager::CreateObjectFromFile` 创建并登记对象；GDIB 仅对**自己创建且从未交付给游戏世界或仓库**的临时物品（刷新缓存、活体自检、取回放弃对象，以及被进包前拦截的地面拾取物品）通过 `game::ports::ManagedItem` / `recycleObject()` 调用 `ObjectManager::DestroyObjectEx(om, obj, nullptr, 0)` 交还引擎延迟销毁队列，由游戏引擎在每帧 `Engine::Update` 中自动完成真正析构与级联清理。`ObjectManager` 导出按 `required=false` 登记并受 `CapObjectLifecycle` 守卫，缺失时禁止批量造物防止泄漏。严禁通过内部虚表直接调用析构。

`Game.dll`、`Engine.dll` 与 `GDIB.dll` 共享动态 UCRT 堆（`api-ms-win-crt-heap-l1-1-0.dll`）。游戏写入的 `mem::vector<GameTextLineW>` 与 `MsvcString` 均遵循 MSVC `_Allocate<16>` / `_Deallocate<16>` 布局（`< 4096 B` 直接 `free`，`>= 4096 B` 按 `[ptr - 8]` 校验 32 字节对齐后释放原始指针），由 `src/game/abi/msvc_abi.h` 中的匹配释放函数统一回收。

## 文字、图标与存档

- **显示文本与字体**。捕获、分帧刷新与活体自检从物品主虚表槽位调用游戏的 `GetUIDisplayText`，由游戏按当前语言生成名称、属性和词缀。槽位在初始化阶段通过 `ItemEquipment` 主虚表锚点 O(1) 唯一求得（拒绝 ICF 碰撞）。详情区逐段处理 `^X` 颜色码以及 `^n`、`^-` 等状态，列表按稀有度着色。面板使用原生 **30px**（1.5× 缩放）微软雅黑（`msyh.ttc`，完整中文字形范围）并合并 `seguisym.ttf` 符号范围（`0x2070..0x2BFF`），配合 `OversampleH=1, OversampleV=1, PixelSnapH=true` 将全中文图集稳定控制在 `4096×4096`，界面控件按 `ScaleAllSizes(1.5f)` 同步缩放。
- **属性与拼音筛选**。关键词按空格切分并要求全匹配，支持中文全拼/首字母匹配（`core/pinyin.cpp`）。数值筛选在包含属性名的同一行生效；原行有数值区间时按区间相交判定。面板筛选与排序通过 SQLite `items.desc.db` schema v2 只读连接及自定义标量函数 `gdib_stat_match` / `gdib_pinyin_match` 执行，用 `tools/memory_query.cpp` 对照验证筛选结果与排序。固定装备保持可见，取消固定后重新参与匹配。
- **游戏图标与镶嵌物小图**。主图标和镶嵌物小图共用渲染线程的 **512 张有界 LRU 纹理池**，以规范化贴图路径为键去重。离线路径从基础、资料片及当前活跃 Mod（`GameInfo::GetModName`）的 ARZ 数据库读取 `bitmap`（镶嵌物按 `materiaRecord` 查 `relicBitmap`，缺失时查 `shardBitmap`），再从对应 ARC 资源包按需单张提取并 LZ4 解压 `.tex`（由 DDS 头确定格式），附带内存路径映射缓存与负缓存。资料片从游戏根目录的 `gdx<数字>` 动态发现，活跃 Mod 资源随 Mod 切换热重载，已彻底移除磁盘 `.icon`/`.ovl` 文件与 D3D11 Staging 回读。
- **存档与缓存**。采用 2 GSV + 4 WAL 极简双槽架构（`vault_1.gsv` / `vault_2.gsv` 与 `vault_1a/1b/2a/2b.wal`）保存装备本体，本地磁盘（`LocalFsBackend`）与 Steam Remote Storage（`SteamRemoteBackend`）共享同一套后端无关核心引擎（`store_vault.cpp`）且彻底隔离，日常多机云冲突交由 Steam 官方弹窗统一处理；`items.desc.db`（SQLite schema v2）作为纯本机可重建缓存保存描述、筛选索引与详情，干净载入时自动清理孤儿行。当 SQLite 缓存缺失、被锁或损坏（`E401`–`E403`/`E416`/`E418`）时，`PanelQueryStore` 自动切换只读内存快照应急浏览与取回，保证 P1/P2 不受缓存故障阻塞；设置弹窗常驻「强制重建索引」入口，重建与重置时一并清理 `-wal`/`-shm`/`-journal` 伴生文件、零复用重写新库并触发 ARZ/ARC/图标缓存重载。文件布局、阈值、升级与异常恢复见 [存储格式](docs/store-format.md) 与 [双槽存储设计方案](docs/store-v3-design.md)。

## 会话与输入

- 游戏窗口在前台、角色已进入世界且共享仓库关闭时响应 F8（P3 缓存刷新期间不再阻止 F8/ESC 开关面板与浏览取回）。后台只更新按键状态，按住 F8 切回游戏需松开再按。进入和离开世界使用连续 30 帧防抖确认。
- **不暂停游戏世界时间**：GDIB 不直接读写游戏的 `transfer.gst` 存档文件，共享仓库打开时面板自动收起互斥，因此已移除 `PauseGameTime` / `UnpauseGameTime` / `IsGameTimePaused` 及音频暂停逻辑，彻底规避联机暂停与异常卡暂停风险。
- 面板打开时，窗口过程、`PeekMessageA` 与系统 **`dinput8.dll` COM 虚表（`IDirectInputDevice8A::GetDeviceState` / `GetDeviceData`，零游戏符号依赖）** 统一经 `ui/input_gate.h` 与 `ui/dinput_filter.h` 裁决 ImGui 输入拦截、ESC 逐层消费（IME 组合 → 弹窗 → 主面板）与键鼠事件过滤：始终先调用原函数排空 DirectInput 驱动缓冲，再按面板区域/弹窗/键盘焦点清除状态并保持按下/抬起对称性，避免关面板后积压回放或拖入松手卡移动。游戏保留原生光标。
- 游戏可能在场景切换后重新设置窗口过程。队列处理会补 `TranslateMessage`，文本输入路径妥善处理 ANSI/DBCS 字符并提交给 ImGui，避免把汉字直接截成单字节。

### 中文输入法

独占全屏时，系统候选窗口可能触发黑屏或退出全屏。面板以 IMM32 管理组合串和候选，并在面板底部统一自绘输入法状态栏与候选词列表（独占全屏与窗口模式一致）：

1. 在 `WM_IME_SETCONTEXT` 清除系统组合窗和候选窗的显示标志，处理 `WM_IME_STARTCOMPOSITION`。
2. 读取 `GCS_COMPSTR`、`GCS_RESULTSTR` 和 `ImmGetCandidateListW`（按 `dwPageStart`/`dwPageSize` 正确支持候选词翻页），提交文本并在面板底部动态渲染候选栏。
3. 面板收起或失焦时取消残留组合并清空候选、组合计时与未完成字节。结果串提交后短时按字符核对回显，新的按键结束抑制。
4. **独占全屏面板外防切出保护**（`panel.ini` `[IME] SuppressInExclusiveFullscreen`，默认开，齿轮设置可开关）：仅当游戏处于独占全屏（`exclusive=1`）、已进入角色世界且盒子面板关闭时，调用标准 IMM32 `ImmAssociateContext(hwnd, nullptr)` 暂挂窗口输入法上下文并清除 `WM_IME_SETCONTEXT` 系统 UI 标志，防止战斗按键触发中文候选窗把游戏顶出全屏；按 F8 打开面板、切回窗口/无边框、退回主菜单或覆盖层停用时立即恢复原 `HIMC`。

早期移动或隐藏系统 IME 窗口的方案曾造成系统级死锁。TSF 路线曾完成上下文和锁初始化，但输入法未调用预期的文本存储接口。维护时沿用 IMM32 通道。

## D3D11 渲染安全

角色加载、改变分辨率和全屏切换都可能更换交换链后缓冲。只依据 RTV 是否为空会继续使用旧缓冲，早期实测曾导致持续花屏。保持这些检查：

1. `ensureTarget` 用 `GetBuffer(0)` 核对后缓冲身份。视图创建成功后才保留缓冲与 RTV。初始化失败时释放引用并回滚 ImGui，运行中失败时解除输入拦截，后续有效帧重试。
2. 先装 `ResizeBuffers`，再装 `Present` 和可选的 `Present1`。改变尺寸前释放 RTV 和后缓冲引用。捕获就绪门控 `captureReady()` 在开库完成后开启，运行期分辨率切换、Present 失败、看门狗释放或设备丢失只收起/停用覆盖层与输入门控，绝不中断 P0 共享仓库入库。
3. 通过 `GetDeviceRemovedReason()`、`Present` 和 `Present1` 检测设备丢失或重置。触发后停用本次进程的 GDIB 绘制并释放输入门控。
4. 保留进程启动满 15 秒的初始化延迟，避免与游戏渲染器和 Steam overlay 同时初始化。
5. 校验窗口、Update 和 Present 线程一致后再初始化覆盖层。ImGui 后端负责保存和还原视口，外层保存全部颜色输出槽和深度目标，绘制后恢复绑定并释放额外引用。当已绑定主链 `Present` 被外部驱动/帧生成切到非主线程，或在前台未最小化状态下持续无有效 `Present` 回调（`>= 30` 帧 `Update` 且 `>= 2 秒`，切后台暂停不计时）时，看门狗与输入侧无锁租约自动 Fail-Open 静默释放全部键鼠/ESC/DirectInput 拦截与独占全屏 IME 暂挂，防止幽灵面板锁死游戏操作。
6. 交换链 vtable 槽位校验要求目标落在已加载非自身模块的 `MEM_IMAGE` 可读可执行页（`AllocationBase == module` 且首字节非 `0xCC`/`0x00`），写入采用 `InterlockedCompareExchangePointer` CAS 循环并在重试时重验归属；`hkPresent`/`hkPresent1` 按已绑定主链使用 `thread_local` 嵌套状态守卫，既避免 ReShade、DXVK、Special K 等第三方 COM 包装层内部 `Present1`↔`Present` 互调导致同帧双绘，也保证辅助链在外层时不阻塞主链绘制且主链内层设备丢失不会被外层成功返回值掩盖（Steam 叠加层在 x64 下通常走 `dxgi.dll` 内联挂钩，若改写虚表槽位亦可按同链路兼容；链式挂钩假定第三方覆盖层模块在交换链生命周期内保持驻留）。

[早期 D3D11 测试宿主](research/overlay/README.md) 展示窗口缩放和交换链重建，实机回归应覆盖进出世界、切分辨率和全屏切换。

## 维护资料

| 任务 | 入口 |
| --- | --- |
| 搭建开发环境并复用本机工具 | [开发环境搭建指南](docs/development-setup.md) |
| 查构建、安装与验证命令 | [代理工作指南](AGENTS.md) |
| 核对游戏更新后的符号与 ABI | [符号维护手册](docs/symbols.md) |
| 检查装备持久化、压缩和恢复 | [装备存储格式](docs/store-format.md) |
| 追溯代理启动预案及旧版故障 | [Steam 自动载入记录](docs/steam-auto-inject.md) |
| 查历史基准与逆向证据 | [性能报告](docs/stress-report.md)、[研究索引](research/README.md) |
