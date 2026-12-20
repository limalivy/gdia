# GDIB 架构与运行机制

面向维护者（产品已由 GDIA 升级为 GDIB，源码内部 C++ 命名空间仍保留 `gdia`）。玩家操作见 [README](README.md)，构建、验证与必须遵守的约束见 [AGENTS](AGENTS.md)。

## 运行结构

GDIB 由 x64 `winmm.dll` 代理和 `GDIB.dll` 组成。代理随 Grim Dawn 进程载入。主 DLL 等待进程启动满 15 秒，再核对游戏模块指纹、必需导出和地址属性。模块预检失败时停止功能初始化。交换链槽位归属由渲染模块另行检查。版本更新按 [符号维护手册](docs/symbols.md) 验证。[Steam 载入设计与实测](docs/steam-auto-inject.md)

| 层 | 职责 | 主要入口 |
| --- | --- | --- |
| `app` | 组合初始化、共享状态、游戏线程每帧调度 | `main.cpp`、`frame.cpp`、`state.cpp` |
| `game/abi` | 版本指纹、偏移常量（SSOT）、枚举映射、能力位与 MSVC ABI 结构体 | `abi/version_spec.h`、`abi/msvc_abi.h` |
| `game/ports` | 按业务能力划分的游戏边界门面（生命周期/世界/仓库/拾取/属性/外观） | `ports/object_lifecycle.cpp`、`world_port.cpp`、`stash_port.cpp`、`pickup_port.cpp`、`item_stats_port.cpp`、`loot_visual_port.cpp` |
| `game` | 符号表、钩子接线、仓库编排与装备过滤运行时（不直接接触 `game::api()` 或偏移） | `api.h`、`symbols.cpp`、`hooks.cpp`、`bridge.cpp`、`filter_runtime.cpp` |
| `core` | 库存、不可变快照、取回队列、筛选/过滤核心、会话判断和存储端口 | `library.cpp`、`panel_model.cpp`、`filter_model.cpp`、`session.cpp`、`store_port.h` |
| `platform` | GSV2/WAL v2 主档、SQLite schema v2、Steam Cloud RAII、UTF-8 编码、Mod 感知 ARC/ARZ 与纯 ARC LRU 图标 | `store.cpp`、`steam_cloud.cpp`、`win_utf8.h`、`arc.cpp`、`arz.cpp`、`icons.cpp` |
| `ui` | 交换链绘制、ImGui 面板、统一输入门控、IMM32 候选栏与提示 | `present.cpp`、`panel.cpp`、`input.cpp`、`input_gate.h`、`ime.cpp`、`toast.cpp` |
| `proxy` | 加载主 DLL 并转发系统 `winmm` 导出（180 项） | `winmm_proxy.cpp`、`winmm_exports.inc` |

### 线程与数据归属

- `GameEngine::Update` 提供游戏线程调度点。游戏线程读取当前角色与共享仓库状态，处理回填、删除、分帧缓存重建和拾取恢复。地面拾取只在经过验证的同一游戏线程上转存。
- `core::lib` 管理装备记录、500,000 件全库上限（`kMaxItems`）、取回队列和数据版本。快照采用 `shared_ptr<const ItemList>`（元素为不可变 `shared_ptr<const ItemRecord>`）配合 `store.cpp` 的紧凑载荷池，变更只替换受影响条目并浅拷贝指针数组，避免面板每帧深拷贝。
- DXGI 渲染线程从快照和 SQLite `items.desc.db` schema v2 只读连接（`SQLITE_THREADSAFE=1`）驱动筛选、排序与按需详情展示；后台线程异步完成描述库落盘，落盘完成后释放常驻内存中的属性行以降低内存占用。面板提交取回、删除或分帧刷新请求，游戏线程按帧预算处理。
- 图标系统按规范化贴图路径去重，在渲染线程按需懒加载并维护 512 张上限的 GPU 纹理 LRU 池；淘汰的旧 SRV 延迟至下一帧 `pump()` 释放，启动阶段零全库预加载。图标全部通过本体/资料片/活跃 Mod 的 ARC + ARZ 离线加载（检测到 Mod 切换时自动热重载），不再扫描 `RenderTexture` COM 指针或从 D3D11 Staging 纹理回读落盘。
- `core/` 只引用标准类型和存储端口，且 `bridge.cpp`/`filter_runtime.cpp`/`app/frame.cpp` 只能通过 `src/game/ports/` 访问游戏接口（两项均由 `build.ps1` 编译前门禁校验）。保持游戏 ABI、Windows、D3D11、SQLite 和 ImGui 头在各自的集成层内。

## 装备转移

### 共享仓库入库

`InventorySack::AddItem` 的两个重载会检查目的页是否为共享仓库的最后一页。只有可装备、通过两项灵魂绑定检查且全库总数未达 500,000 件上限的物品才进入捕获流程。装备类型按游戏类信息判定，涵盖装备类和可装备遗物。暂不可写、达到上限、角色模式未知或写入失败时，调用原版流程让物品留在游戏里；达到上限时同步弹出游戏内红色提醒。

数据来自 `Item::GetItemReplicaInfo`。装备本体成功入库后，补写描述缓存；图标在面板展示时按贴图路径按需懒加载。存档加载按已有字段读取，入库资格检查放在捕获入口。

### 地面拾取入库

开关保存在本机 `%LOCALAPPDATA%\GDIB\panel.ini` 的 `[Pickup]` 节中。初始化装备库时读取，只有 `Enabled=1` 表示开启，首次使用、缺失或无效时均关闭。切换立即生效并保存，写入失败时保留本次选择并在设置中提示。开关独立于面板布局和过滤方案，本机同一 Windows 用户的角色、本地库和 Steam 云库共用这个设置。

开启后，`CharPickUpConfigCmd::Execute` 标记原版拾取调用范围，`World::RemoveEntity` 记录从世界移除的物品，`ControllerPlayer::GiveItemToPlayer` 记录同一个对象 ID 的交付结果。流程还核对单人会话、当前角色、未达全库上限以及角色确实持有该装备。

移除原件前写入 `pickup.pending` 恢复副本。用已经适配的原版移除命令移除并确认结果，再提交装备库。正式写入受阻时保留副本并重试。重启后如仍待核对，根据 `cloudId` 关联可能已写入的条目，由玩家确认原件归属。角色存档和装备库由各自的流程保存。[拾取恢复副本](docs/store-format.md#6-地面拾取恢复副本)

### 取回与删除装备

1. 面板将取回请求排队并标成「已取回」，防止重复点按；详情栏亦提供带确认与防抖的「删除」操作，直接从正式库与描述缓存移除记录。
2. 共享仓库打开后，游戏线程重新检查角色模式、活跃 Mod 与目标页。严格只使用倒数第二页（只有一页时用该页）；该页空间不足时暂停回填并按本次开仓会话 / 队首 ID / 待取回数量去重弹出一次性提醒，不向前顺延，也不回填收货末页；期间以 200ms 有界间隔复检 `FindNextPosition`，玩家整理该页空出格位后立即自动恢复（已移除红黑树遍历）。
3. 使用 `CreateItem` 经严格 `tryBuildItemReplica` 与回读一致性校验重建副本，经 `FindNextPosition` 后调用原版 `AddItem` 回填（同时通过 `ScopedSuppressDropSoundFilter` 屏蔽掉落过滤对回填音效的干扰），单帧最多连续回填 8 件。回填过程中用 `g_inserting` 抑制再次捕获；共享仓库关闭、退出世界或切换角色时立即清理任何未投递的临时对象。
4. 本地与 Steam 模式均在调用 `AddItem` 前写入本机 `return.pending`。游戏拒收时清理凭据。游戏确认接收后，移除正式库中的对应记录与描述缓存。若移除提交失败，只重试清账，重启后由面板核对归属。

普通与专家模式按 `Player::IsHardcore()` 划分。捕获时写入模式，面板按当前模式显示，取回前再次核对。

## 游戏对象生命周期

`ItemReplicaInfo` 是跨 ABI 的游戏结构，内部包含 MSVC `std::string`。字符串对象占 32 字节，超过内联容量的记录路径通过堆指针持有。持久化只复制有效字段，取回时经 `src/game/abi/msvc_abi.h`（由 `replica.h` 兼容转发）的严格版 `tryBuildItemReplica` 构建兼容字符串并做回读校验。结构大小与字段偏移由 `msvc_abi.h` 的 `static_assert` 与 `tools/verify-game-abi.py` 双重校验。历史字段布局参考 iagd 的 `GrimTypes.h`。[Grim Dawn Item Assistant](https://github.com/marius00/iagd)

重建物品时将游戏运行时对象 ID 置为 0，单件装备的 `stackSize` 置为 1。旧记录的数量大于 1 时保留库存并禁用取回。无法识别当前 Mod 时拒绝新捕获，取回请求留在队列等待重试。早期直接保存含指针的副本，或者把旧 object ID 填回原版工厂，均曾导致跨会话取回故障。

**遵循「谁托管、谁回收」原则处理 `CreateItem` 临时对象。** `Item::CreateItem` 底层经 `Engine.dll` 的 `ObjectManager::CreateObjectFromFile` 创建并登记对象；游戏内部（仓库清空、交易销毁、属性对比、物品析构）均通过 `Engine.dll` 公开导出的 `ObjectManager::DestroyObjectEx(om, obj, nullptr, 0)` 将对象移出活动表、触发 `OnDestroy` 并排入待销毁队列，再由引擎在 `Engine::Update` 的 `ObjectManager::DestroyPendingObjects` 中完成真正析构与子对象级联清理。

GDIB 仅对**自己创建且从未交付给游戏世界或仓库**的临时物品（刷新缓存、冲突抢救、拾取恢复、过滤库存样本计算、取回放弃对象）通过统一 RAII 句柄 `game::ports::ManagedItem` 调用 `ObjectManager::DestroyObjectEx` 交还引擎回收；批量刷新期间在帧预算内按需调用 `DestroyPendingObjects` 控制待销毁队列峰值。所有 `ObjectManager` 导出按 `required=false` 登记并受 `CapObjectLifecycle` 守卫，缺失时自动降级。严禁通过内部虚表直接调用析构，原版拾取移除命令仍由其自身负责对象生命周期。

`Game.dll`、`Engine.dll` 与 `GDIB.dll` 共享动态 UCRT 堆（`api-ms-win-crt-heap-l1-1-0.dll`）。游戏写入的 `mem::vector<GameTextLine>` 与 `MsvcString` 均遵循 MSVC `_Allocate<16>` / `_Deallocate<16>` 布局（`< 4096 B` 直接 `free`，`>= 4096 B` 按 `[ptr - 8]` 校验 32 字节对齐后释放原始指针），由 `src/game/abi/msvc_abi.h` 中的匹配释放函数统一回收。

## 文字、图标与存档

- **显示文本与字体**。捕获和分帧刷新从物品虚表调用游戏的 `GetUIDisplayText`，由游戏按当前语言生成名称、属性和词缀。虚表槽位通过匹配导出实现查找。详情区逐段处理 `^X` 颜色码以及 `^n`、`^-` 等状态，列表按稀有度着色。面板使用原生 **30px**（1.5× 缩放）微软雅黑（`msyh.ttc`，完整中文字形范围）并合并 `seguisym.ttf` 符号范围（`0x2070..0x2BFF`），配合 `OversampleH=1, OversampleV=1, PixelSnapH=true` 将全中文图集稳定控制在 `4096×4096`，界面控件按 `ScaleAllSizes(1.5f)` 同步缩放。
- **属性筛选**。关键词按空格切分并要求全匹配。数值筛选在包含属性名的同一行生效；原行有数值区间时按区间相交判定。面板筛选与排序优先通过 SQLite `items.desc.db` schema v2 只读连接及自定义标量函数 `gdib_stat_match` 执行，与核心层 `core/query.cpp` 保持等价。固定装备保持可见，取消固定后重新参与匹配。
- **游戏图标与镶嵌物小图**。主图标和镶嵌物小图共用渲染线程的 **512 张有界 LRU 纹理池**，以规范化贴图路径为键去重。离线路径从基础、资料片及当前活跃 Mod（`GameInfo::GetModName`）的 ARZ 数据库读取 `bitmap`（镶嵌物按 `materiaRecord` 查 `relicBitmap`，缺失时查 `shardBitmap`），再从对应 ARC 资源包按需单张提取并 LZ4 解压 `.tex`（由 DDS 头确定格式），附带内存路径映射缓存与负缓存。资料片从游戏根目录的 `gdx<数字>` 动态发现，活跃 Mod 资源随 Mod 切换热重载，已彻底退休 GPU Staging 回读与 `icons/custom/*.icon` 磁盘缓存。
- **装备过滤 L0/L1 分层安全**。核心过滤 L0（显示/隐藏/静音/通过原版 `ToggleLootBeam(false)` 与 `AppendDetailMapData` 隐藏外观）完全**零内存写入**；L1 自定义光柱/小地图换色受 `CapFilterVisualOverride` 能力位与版本指纹守卫，旧值读取全部走导出 getter、光柱清理解绑走具名 `Engine.dll!Actor::Detach`、严禁写入 `Item+0xB88`；当某项属性不可读取或库存极值样本不完整时，通过 `FilterDecision::unresolved` 自动退回原版显示，杜绝被 `Hide` 规则/兜底误杀。
- **本地图鉴（Codex）与实时语言同步**。通过 `Engine.dll!LocalizationManager`（`CapLiveLanguage`，缺失时回退 `options.txt`）实时获取游戏语言与本地化资源路径，后台增量或全量构建 `codex.db`，为装备过滤提供纯 DBR 跨语言词缀属性索引、套装列表和同族档位展开。
- **存档与缓存**。`items.gsv`（GSV2）与 `items.wal`（WAL v2）保存可恢复的装备本体；`items.desc.db`（SQLite schema v2）保存可重建的描述、筛选索引与压缩详情。主库完整时按有效装备集合清理孤儿描述，写入受阻时按后端规则保留上次已接受的状态，并支持游戏内冲突对比裁决与 `history\` 滚动历史恢复。文件布局、品牌迁移隔离、阈值和同步流程见 [存储格式](docs/store-format.md)。

## 会话、输入和暂停

- 游戏窗口在前台、角色已进入世界、共享仓库关闭且状态允许切换时响应 F8。后台只更新按键状态，按住 F8 切回游戏需松开再按。进入和离开世界使用连续 30 帧确认，暂停目标状态需稳定 600 ms。
- 面板使用引擎暂停与恢复接口，音频接口可用时一并处理。记录暂停归属，关闭时只恢复由 GDIB 接管的暂停。
- 面板打开时，窗口过程与 `PeekMessageA` / `GetAsyncKeyState` 统一经 `ui/input_gate.h`（`overlay::InputGate`）裁决 ImGui 输入拦截、ESC 吞吐与按键状态。游戏保留原生光标。
- 游戏可能在场景切换后重新设置窗口过程。队列处理会补 `TranslateMessage`，文本输入路径妥善处理 ANSI/DBCS 字符并提交给 ImGui，避免把汉字直接截成单字节。

### 中文输入法

独占全屏时，系统候选窗口可能触发黑屏或退出全屏。面板以 IMM32 管理组合串和候选，并在面板底部统一自绘输入法状态栏与候选词列表（独占全屏与窗口模式一致）：

1. 在 `WM_IME_SETCONTEXT` 清除系统组合窗和候选窗的显示标志，处理 `WM_IME_STARTCOMPOSITION`。
2. 读取 `GCS_COMPSTR`、`GCS_RESULTSTR` 和 `ImmGetCandidateListW`（按 `dwPageStart`/`dwPageSize` 正确支持候选词翻页），提交文本并在面板底部动态渲染候选栏。
3. 面板收起或失焦时取消残留组合并清空候选、组合计时与未完成字节。结果串提交后短时按字符核对回显，新的按键结束抑制。

早期移动或隐藏系统 IME 窗口的方案曾造成系统级死锁。TSF 路线曾完成上下文和锁初始化，但输入法未调用预期的文本存储接口。维护时沿用 IMM32 通道。

## D3D11 渲染安全

角色加载、改变分辨率和全屏切换都可能更换交换链后缓冲。只依据 RTV 是否为空会继续使用旧缓冲，早期实测曾导致持续花屏。保持这些检查：

1. `ensureTarget` 用 `GetBuffer(0)` 核对后缓冲身份。视图创建成功后才保留缓冲与 RTV。初始化失败时释放引用并回滚 ImGui，运行中失败时解除输入和暂停，后续有效帧重试。
2. 先装 `ResizeBuffers`，再装 `Present` 和可选的 `Present1`。改变尺寸前释放 RTV 和后缓冲引用。输入与渲染资源就绪且首个非探测帧成功呈现后才开放共享仓库和地面拾取的新捕获。失效时继续处理已发生的交付和恢复。
3. 通过 `GetDeviceRemovedReason()`、`Present` 和 `Present1` 检测设备丢失或重置。触发后停用本次进程的 GDIB 绘制。
4. 保留进程启动满 15 秒的初始化延迟，避免与游戏渲染器和 Steam overlay 同时初始化。
5. 校验窗口、Update 和 Present 线程一致后再初始化覆盖层。ImGui 后端负责保存和还原视口，外层保存全部颜色输出槽和深度目标，绘制后恢复绑定并释放额外引用。

[早期 D3D11 测试宿主](research/overlay/README.md) 展示窗口缩放和交换链重建，实机回归应覆盖进出世界、切分辨率和全屏切换。

## 维护资料

| 任务 | 入口 |
| --- | --- |
| 搭建开发环境并复用本机工具 | [开发环境搭建指南](docs/development-setup.md) |
| 查构建、安装与验证命令 | [代理工作指南](AGENTS.md) |
| 核对游戏更新后的指纹和导出 | [符号维护手册](docs/symbols.md) |
| 检查装备持久化、压缩和恢复 | [装备存储格式](docs/store-format.md) |
| 追溯代理启动预案及旧版故障 | [Steam 自动载入记录](docs/steam-auto-inject.md) |
| 查历史基准与逆向证据 | [性能报告](docs/stress-report.md)、[研究索引](research/README.md) |
