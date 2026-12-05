# GDIA 架构与运行机制

面向维护者。玩家操作见 [README](README.md)，构建、验证与必须遵守的约束见 [AGENTS](AGENTS.md)。

## 运行结构

GDIA 由 x64 `winmm.dll` 代理和 `GDIA.dll` 组成。代理随 Grim Dawn 进程载入。主 DLL 等待进程启动满 15 秒，再核对游戏模块指纹、必需导出和地址属性。模块预检失败时停止功能初始化。交换链槽位归属由渲染模块另行检查。版本更新按 [符号维护手册](docs/symbols.md) 验证。[Steam 载入设计与实测](docs/steam-auto-inject.md)

| 层 | 职责 | 主要入口 |
| --- | --- | --- |
| `app` | 组合初始化、共享状态、游戏线程每帧调度 | `main.cpp`、`frame.cpp`、`state.cpp` |
| `game` | 原生函数表、内存布局、版本预检和游戏调用 | `api.h`、`replica.h`、`symbols.cpp`、`bridge.cpp`、`hooks.cpp` |
| `core` | 库存、取回队列、筛选与排序、会话判断和存储端口 | `library.cpp`、`panel_model.cpp`、`session.cpp`、`store_port.h` |
| `platform` | 装备文件、SQLite 描述、Steam Cloud、资源和图标 | `store.cpp`、`steam_cloud.cpp`、`arc.cpp`、`arz.cpp`、`icons.cpp` |
| `ui` | 交换链绘制、ImGui 界面、输入与启动提示 | `present.cpp`、`panel.cpp`、`input.cpp`、`ime.cpp`、`toast.cpp` |
| `proxy` | 加载主 DLL 并转发系统 `winmm` 导出 | `winmm_proxy.cpp`、`winmm_exports.inc` |

### 线程与数据归属

- `GameEngine::Update` 提供游戏线程调度点。游戏线程读取当前角色与共享仓库状态，处理回填、缓存重建和拾取恢复。地面拾取只在经过验证的同一游戏线程上转存。
- `core::lib` 管理装备记录、取回队列和数据版本。版本变化时按需发布只读快照，避免面板每帧深拷贝。列表缓存随数据版本和筛选条件失效。
- DXGI 渲染线程从快照绘制界面。面板提交取回或刷新请求，游戏线程在合适时机处理。贴图复制、上传和释放在渲染线程进行，图标任务从游戏线程登记。
- `core/` 只引用标准类型和存储端口。保持游戏 ABI、Windows、D3D11 和 ImGui 头在各自的集成层内。

## 装备转移

### 共享仓库入库

`InventorySack::AddItem` 的两个重载会检查目的页是否为共享仓库的最后一页。只有可装备且通过两项灵魂绑定检查的物品才进入捕获流程。装备类型按游戏类信息判定，涵盖装备类和可装备遗物。暂不可写、角色模式未知或写入失败时，调用原版流程，让物品留在游戏里。

数据来自 `Item::GetItemReplicaInfo`。装备本体成功入库后，补写描述与图标缓存。存档加载按已有字段读取，入库资格检查放在捕获入口。

### 地面拾取入库

开关每次启动默认关闭。开启后，`CharPickUpConfigCmd::Execute` 标记原版拾取调用范围，`World::RemoveEntity` 记录从世界移除的物品，`ControllerPlayer::GiveItemToPlayer` 记录同一个对象 ID 的交付结果。流程还核对单人会话、当前角色以及角色确实持有该装备。

移除原件前写入 `pickup.pending` 恢复副本。用已经适配的原版移除命令移除并确认结果，再提交装备库。正式写入受阻时保留副本并重试。重启后如仍待核对，根据 `cloudId` 关联可能已写入的条目，由玩家确认原件归属。角色存档和装备库由各自的流程保存。[拾取恢复副本](docs/store-format.md#6-地面拾取恢复副本)

### 取回装备

1. 面板将请求排队并标成「已取回」，防止重复点按。
2. 共享仓库打开后，游戏线程重新检查角色模式和目标页。严格只使用倒数第二页（只有一页时用该页）；该页空间不足时暂停回填并提示清理空间，不向前顺延，也不回填收货末页。
3. 使用 `CreateItem` 重建副本，经 `FindNextPosition` 和原版 `AddItem` 回填。回填过程中用 `g_inserting` 抑制再次捕获。
4. 游戏确认回填后，清除正式库中的对应槽位及其描述、图标。Steam 模式先写 `return.pending`，若装备已交给游戏但清块提交失败，只重试清块。

普通与专家模式按 `Player::IsHardcore()` 划分。捕获时写入模式，面板按当前模式显示，取回前再次核对。

## 游戏对象生命周期

`ItemReplicaInfo` 是跨 ABI 的游戏结构，内部包含 MSVC `std::string`。字符串对象占 32 字节，超过内联容量的记录路径通过堆指针持有。持久化只复制有效字段，取回时构建兼容字符串。结构大小与字段偏移由 `replica.h` 的 `static_assert` 校验。历史字段布局参考 iagd 的 `GrimTypes.h`。[Grim Dawn Item Assistant](https://github.com/marius00/iagd)

重建物品时将游戏运行时对象 ID 置为 0，单件装备的 `stackSize` 置为 1。早期直接保存含指针的副本，或者把旧 object ID 填回原版工厂，均曾导致跨会话取回故障。

**遵循「谁托管、谁回收」原则处理 `CreateItem` 临时对象。** `Item::CreateItem` 底层经 `Engine.dll` 的 `ObjectManager::CreateObjectFromFile` 创建并登记对象；游戏内部（仓库清空、交易销毁、属性对比、物品析构）均通过 `Engine.dll` 公开导出的 `ObjectManager::DestroyObjectEx(om, obj, nullptr, 0)` 将对象移出活动表、触发 `OnDestroy` 并排入待销毁队列，再由引擎在 `Engine::Update` 的 `ObjectManager::DestroyPendingObjects` 中完成真正析构与子对象级联清理。

GDIA 仅对**自己创建且从未交付给游戏世界或仓库**的临时物品（刷新缓存、冲突抢救、拾取恢复、图标探测、取回放弃对象）通过统一 RAII 句柄调用 `ObjectManager::DestroyObjectEx` 交还引擎回收；批量刷新期间在帧预算内按需调用 `DestroyPendingObjects` 控制待销毁队列峰值。所有 `ObjectManager` 导出按 `required=false` 登记，缺失时自动降级。严禁通过内部虚表直接调用析构，原版拾取移除命令仍由其自身负责对象生命周期。

`Game.dll`、`Engine.dll` 与 `GDIA.dll` 共享动态 UCRT 堆（`api-ms-win-crt-heap-l1-1-0.dll`）。游戏写入的 `mem::vector<GameTextLine>` 与 `MsvcString` 均遵循 MSVC `_Allocate<16>` / `_Deallocate<16>` 布局（`< 4096 B` 直接 `free`，`>= 4096 B` 按 `[ptr - 8]` 校验 32 字节对齐后释放原始指针），由 `replica.h` 中的匹配释放函数统一回收。

## 文字、图标与存档

- **显示文本**。捕获和刷新从物品虚表调用游戏的 `GetUIDisplayText`，由游戏按当前语言生成名称、属性和词缀。虚表槽位通过匹配导出实现查找。详情区逐段处理 `^X` 颜色码以及 `^n`、`^-` 等状态，列表按稀有度着色。中文字体使用完整字形范围以覆盖物品名中的生僻字。
- **属性筛选**。关键词按空格切分并要求全匹配。数值筛选在包含属性名的同一行生效。原行有数值区间时按区间相交判定。固定装备保持可见，取消固定后重新参与匹配。
- **游戏图标**。可用时复制游戏贴图。离线路径从基础及资料片的 ARZ 数据库读取 `bitmap`，再从 ARC 资源包提取 `.tex`。ARC 条目会用 LZ4 解压，贴图由 DDS 头确定格式。资料片从游戏根目录的 `gdx<数字>` 动态发现，较高编号可覆盖基础资源。记录路径与贴图名分别查询。
- **镶嵌物图标**。按 `materiaRecord` 查 `relicBitmap`，缺失时查 `shardBitmap`，单独缓存在 `.ovl`。装备底图缓存为 `.icon`。取回时按装备 ID 清理两者，渲染队列会补查已移除的物品。
- **存档与缓存**。`items.gsv` 保存可恢复的装备块，`items.desc.db` 保存可重建的 SQLite 描述。空槽复用与压缩保留装备字段和 ID。主库完整时清理孤儿缓存，写入受阻时按后端规则保留上次已接受的状态。文件布局、阈值和同步流程见 [存储格式](docs/store-format.md)。

## 会话、输入和暂停

- 面板在角色已经进入世界、共享仓库关闭且状态允许切换时响应 F8。世界状态来自游戏的当前角色与仓库查询。进入和离开世界使用连续 30 帧确认，暂停目标状态需稳定 600 ms。
- 面板使用引擎暂停与恢复接口，音频接口可用时一并处理。记录暂停归属，关闭时只恢复由 GDIA 接管的暂停。
- 面板打开时，窗口过程和消息队列负责 ImGui 输入与 Esc。游戏还轮询 `GetAsyncKeyState`，所以面板覆盖区的鼠标按键及面板打开时的 Esc 需要在轮询路径处理。游戏保留原生光标。
- 游戏可能在场景切换后重新设置窗口过程。队列处理会补 `TranslateMessage`，文本输入路径妥善处理 ANSI/DBCS 字符并提交给 ImGui，避免把汉字直接截成单字节。

### 中文输入法

独占全屏时，系统候选窗口可能触发黑屏或退出全屏。面板以 IMM32 管理组合串和候选，自绘候选列表：

1. 在 `WM_IME_SETCONTEXT` 清除系统组合窗和候选窗的显示标志，处理 `WM_IME_STARTCOMPOSITION`。
2. 读取 `GCS_COMPSTR`、`GCS_RESULTSTR` 和 `ImmGetCandidateListW`，提交文本并显示候选。
3. 面板收起时取消残留组合并清空状态。

早期移动或隐藏系统 IME 窗口的方案曾造成系统级死锁。TSF 路线曾完成上下文和锁初始化，但输入法未调用预期的文本存储接口。维护时沿用 IMM32 通道。

## D3D11 渲染安全

角色加载、改变分辨率和全屏切换都可能更换交换链后缓冲。只依据 RTV 是否为空会继续使用旧缓冲，早期实测曾导致持续花屏。保持这些检查：

1. 用 `GetBuffer(0)` 核对后缓冲身份，发生变化时更新 RTV。
2. `ResizeBuffers` 调用原版前释放 RTV 和后缓冲引用。
3. 通过 `GetDeviceRemovedReason()`、`Present` 和 `Present1` 检测设备丢失或重置。触发后停用本次进程的 GDIA 绘制。
4. 保留进程启动满 15 秒的初始化延迟，避免与游戏渲染器和 Steam overlay 同时初始化。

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
