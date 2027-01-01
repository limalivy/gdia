# GDIB 代理工作指南

> 产品已由 GDIA 升级为 **GDIB（Grim Dawn Item Box）**，仓库目录与历史命名空间仍保留 `gdia`。当前分支为 **Vault-Only 极简低耦合架构**（仅保留装备仓库核心能力与设置内轻量地面装备过滤开关，已移除图鉴、重型过滤独立页与世界时间暂停）。

## 工作入口

- 所有构建和维护命令从当前仓库的 Git 根目录执行，用 `git rev-parse --show-toplevel` 确认。
- 读写源代码前，确认 Git 根目录并检查根目录下的 `LOCAL_AGENTS.md`、`AGENTS.local.md` 和明确指定的本机约定。存在时完整读取。按上层指令加载编码与 PowerShell 技能。
- 参考基线版本与 x64 模块元数据记录在 [game-version.json](game-version.json)（仅供发布命名与离线基线校验，运行期不再按 PE 大小/时间戳强阻断）。用户安装和操作入口见 [README](README.md)。

## 代码导航

| 位置 | 职责 |
| --- | --- |
| `src/app/` | 初始化、运行态总线（`runtime_state.h` / `state.cpp`）、通知通道（`notify.h`）、实机面板宿主（`live_panel_host`）、实机与沙盒副本共用的读取（`panel_reader`）、存档和缓存提示（`store_messages`）、异步托盘告警与游戏线程每帧调度（`frame.cpp`） |
| `src/game/` | 游戏 ABI 单一事实源（`abi/version_spec.h`、`abi/msvc_abi.h`）、游戏接口（`ports/{object_lifecycle,world_port,stash_port,item_port,abi_guard,abi_self_test}`）、25 项符号解析、6 个游戏钩子，以及按职责拆分的业务模块（`world_resources`、`vault_session`、`item_transfer`、`desc_refresh`、`loot_filter_service`） |
| `src/core/` | 库存、不可变只读快照、拼音与属性筛选、属性对比、会话状态、地面过滤纯判定、纯存储状态类型（`store_types.h`）、纯本机偏好结构（`user_prefs.h`）、提示编号（`error_codes.h`）、只读查询（`query_types.h` / `query_port.h`）和写入接口（`store_port.h`） |
| `src/platform/` | 2 GSV + 4 WAL 极简双槽存储（`store_codec` / `store_backend` / `store_vault`）、单件编码（`item_codec`）、旧档升级与导入（`store_legacy` / `store_import`）、SQLite schema v2（`index/`）、统一本机偏好（`user_prefs.{h,cpp}`）、Steam Cloud（版本化接口自动扫描）、日志、游戏资源（ARZ/ARC）和按需 LRU 图标 |
| `src/ui/` | D3D11 交换链渲染（`present.cpp`）、宿主解耦面板层（`panel_host.h` / `panel_query` / `panel_filters` / `panel_banners` / `panel_widgets.cpp` / `panel_popups` / `panel`）、Win32/DirectInput 8 输入（`input.cpp` / `dinput_hook.cpp` / `input_gate.h`）、IMM32 底部候选栏与悬浮提示 |
| `src/proxy/` | x64 `d3dcompiler_43.dll` 代理及 17 项导出尾跳转发 |
| `tests/`、`tools/` | 离线测试、安装、ABI 校验、冒烟与迁移工具 |
| `research/` | 历史导出表、逆向资料和早期渲染示例 |

## 构建与安装

接到环境搭建请求时，按[开发环境搭建指南](docs/development-setup.md)实际执行。先探测并复用已有的 PowerShell 7、原生 x64 MinGW-w64 和 MinHook 1.3.3，只补齐缺失项。用离线构建和测试验收，汇报工具路径与版本、复用项和补齐项。

先退出游戏，再编译或替换 DLL。构建产物为 `build/GDIB.dll` 与 `build/d3dcompiler_43.dll`。编译器的默认路径在 `C:\ProgramData\mingw64\mingw64\bin`，其他安装位置用 `-Compiler` 和 `-Gcc` 指定。

```powershell
.\build.ps1
.\build.ps1 -Test
.\build.ps1 -Sandbox
.\tools\install_proxy.ps1
.\tools\install_proxy.ps1 -Status
```

- `-Test` 运行编译前架构边界门禁（含 `core/`、`ui/panel*` 宿主解耦与零 Win32/D3D11/ImGui 查询隔离、业务层零 `game::api()` 与零存储后端感知、存档单入口、INI 单入口、`gdia.h`/`ui/internal.h` 零裸 `extern`、零 `volatile long` 校验）、核心层单测、游戏 ABI/Hook/符号表与进世界活体自检离线测试（`tests/game_abi_test.cpp`、`tools/verify-game-abi.ps1 -Offline` 与 `tests/test_verify_game_abi.py` 反例回归）、维护工具回归（`tests/test_p2_tools.py`）、2 GSV + 4 WAL 双槽存储离线测试、SQLite schema v2 查询等价性与后台异步落盘测试、独立装备流转测试（`tests/item_transfer_test.cpp`）、P1 存档/取回/地面拾取/ImGui/WARP 渲染回归，以及脱离游戏宿主的 UI 模拟自动化测试（`tests/ui_sim_test.cpp`，含 10 条用户旅程、只读存档副本闭环守卫与 WARP 渲染冒烟，绝不修改真实用户存档）。
- `-Sandbox` 额外编译独立桌面 UI 沙盒 `build/gdib_ui_sandbox.exe`，支持脱离游戏切换模拟场景或通过 `--copy-save <dir>` / `--copy-local` 只读复制存档到 `%TEMP%` 隔离副本进行交互调试（严禁原位打开真实存档目录）。
- GitHub Actions 在 `main`、`develop`、`codex/**` 推送、指向 `main` 的 PR 及手动触发时校验参考版本、编译、运行完整离线测试并打包上传 `gdib-package` 产物；其中仅推送到 `main` 时自动发布到 GitHub Releases。发布命名与本地打包见 [开发环境搭建指南](docs/development-setup.md#自动构建与发布)。
- 安装脚本写入游戏的 `x64\d3dcompiler_43.dll` 与 `%LOCALAPPDATA%\GDIB\GDIB.dll`（若存在旧版自家 `x64\winmm.dll` / `x64\psapi.dll` 会自动清理，绝不改动第三方插件文件）。找不到 Steam 游戏目录时传入 `-GameDir`。
- `install_proxy.ps1 -Uninstall` 在核验代理归属后移除 GDIB 的两个 DLL，保留装备数据。
- 已启动游戏并进入角色时，可用 `.\run.ps1` 手工调试。使用同一套 GDIB 载入路径，避免重复载入或与旧版 GDIA.dll 同进程混装。

## 验证

1. 涉及运行代码时，运行 `.\build.ps1 -Test`。新增或改动游戏原生接口 / Hook 时，同时运行 `.\tools\verify-game-abi.ps1 -RequireGame` 核对导出、x64 ABI 签名、全物品族主虚表槽位和公共交换结构反汇编不变量。
2. 允许实机测试时，用 `Start-Process 'steam://rungameid/219990'` 启动游戏，进程启动满 15 秒后检查日志。预期为 `预检通过` → `符号解析完成` → `钩子安装完成` → `OVERLAY ready` → `TOAST 注入成功提示`；进入角色世界后预期出现 `SELFTEST 通过`。确认进程响应，且前台运行时渲染帧数持续增加。
3. 进入世界后验证 F8/ESC（面板打开时不暂停游戏世界时间）、全屏与窗口切换、面板底部 IMM32 中文输入候选与翻页、共享仓库末页入库、严格倒数第二页取回回填（含满页暂停/恢复）以及直接删除。涉及地面拾取时验证默认关闭、单人满背包也能进包前直存（无 `pickup.pending`）、50 万上限拦截、灵魂绑定与非装备拒收，以及多人联机自动退回原版拾取。涉及存储时使用临时库覆盖写入失败、重复操作和重启恢复。
4. 冒烟脚本为 `.\tools\e2e_smoke.ps1`。可附加 `-NoLaunch` 复用运行中的游戏。游戏需要在前台，面板交互需要进入角色世界。遵照用户指定的手动验证方式。
5. 仅改文档时，校验命令、相对链接、标题锚点和图片路径。汇报实际完成的验证和待验证项。

日志在 `%TEMP%\gdib_proxy.log`（代理和 DLL 载入）与 `%TEMP%\gdib.log`（预检、活体自检、面板和装备存取）。优先检查精确的预期值、实际值和失败操作。

## 变更约定

- 使用 C++17，避免对异常和 C++ RTTI 的依赖。注释、日志、提交信息用中文。产品日志统一走 `gdia::logf`。
- 优先使用已有的小函数和类型，保持改动范围与任务一致。发现无关死代码时在结果中说明，留待单独处理。
- `core/` 只依赖可移植类型和存储端口，禁止平台及 UI 头文件。公共 ABI 常量与能力位集中在 `src/game/abi/version_spec.h`（零内部成员偏移），跨 ABI 结构集中在 `src/game/abi/msvc_abi.h`，游戏 API 集中在 `game::api()`，符号在 `kSymbols` 登记，外部交互封装在 `src/game/ports/`，业务由 `src/game/{world_resources,vault_session,item_transfer,desc_refresh,loot_filter_service}.cpp` 与 `app/frame.cpp` 分工编排（严禁绕过 `ports/` 直接访问 `game::api()` 或硬编码偏移）。面板层 `src/ui/panel*.{h,cpp}` 只通过 `IPanelHost` 访问宿主能力，严禁引入 Win32/D3D11/`gdia.h`/`game/*`/`platform/*`/`app/*`。
- 优先使用导出修饰名，禁止任何非零硬编码回退 RVA（`kSymbols` 的 `rva` 必须为 `0`）。无导出名且可选的功能须按 `required=false` 降级。新增或修改游戏接口/Hook 前须核对 MSVC x64 ABI：按值返回非平凡类/结构时 `RDX` 为隐式 `sret` 输出指针、显式参数从 `R8` 起；MSVC `std::basic_string` SSO 必须按 `cap < 16` / `cap < 8` 判定而非 `size`；多继承 `Item` 主虚表为 `??_7<Cls>@GAME@@6BObject@1@@`；重建副本须对照 `ItemEquipment::InitializeItem` 与 `WriteProperties`。适配新版本前完整阅读 [符号维护手册](docs/symbols.md)。
- 每次适配新游戏大版本，先运行 `.\tools\verify-game-abi.ps1 -RequireGame` 一键扫描失效符号（含候选替代）、全部 `Item` 族主虚表槽位与 `ItemReplicaInfo`/`GameTextLine`/地面拾取 2 钩子链路；需要更新参考基线时同步更新 `game-version.json` 和 `README.md` 的已验证版本号，并运行 `.\tools\check-game-version.ps1` 与 `.\tools\verify-game-abi.ps1 -RequireGame` 双重核对。游戏原始 DLL 只在本机读取，禁止提交或上传到仓库、CI 和发布包。
- 装备类型和灵魂绑定检查只用于入库（结合 `Item::IsSoulbound` 与离线 ARZ `Class`/`soulbound`，零内部偏移）。既有库存按记录读取。装备数据与描述、图标缓存分开维护。写盘、压缩和恢复须遵循 [存储不变式](docs/store-format.md#4-不变式改格式时必须守住)。
- 一个功能一个分支，保持 `main` 可用。用户要求提交时在当前功能分支提交，用一句中文概述变更。
- 所有代码审查文档统一存放在仓库根目录的 `review/`，目录不存在时先创建。审查笔记、报告及配套验证记录均为开发过程中的本地中间产物，禁止暂存或提交。
- 禁止在仓库源码、文档、测试、脚本或提交信息中写入本机用户名、个人绝对路径、真实 SteamID、个人邮箱或玩家真实存档样本；测试数据一律使用明显的合成占位值。

## 运行安全约束

- 保持普通用户权限。禁止引入服务、驱动或系统级注入，禁止修改 Steam 配置、清单、overlay DLL。
- 游戏进程启动满 **15 秒**再初始化 overlay。x64 `d3dcompiler_43.dll` 必须完整转发 **17** 个导出（使用 x64 尾跳桩完整保留含 11 参 `D3DCompile` 在内的全部栈参数；注意勿换用 `psapi.dll`/`dxgi.dll` 等位于内核 `\KnownDlls` 的 DLL）。
- 预检、符号解析或必需钩子安装失败时立即回滚停用并通过 Windows 托盘气泡提醒用户（不抢焦点、不切全屏）。运行期采用三层自保护：启动 `preflight()` 校验必需导出与节区属性 → `GuardedReplica`（128 B 尾部哨兵）与 `GameTextLineW` 严格内存范围校验 → 进世界一次性活体自检（出生盐袋 + 前缀 + 附魔）；任一层检测到不兼容立即锁存统一只读保护（`abiReadOnlyLock()`）并弹出游戏内红色提示与托盘气泡。安装渲染钩子时另查交换链槽位归属。
- 保留后缓冲身份检查、`ResizeBuffers` 清理和设备丢失后停用逻辑。切分辨率和全屏切换的边界见 [D3D11 渲染安全](DESIGN.md#d3d11-渲染安全)。
- 中文输入只走 **IMM32 + 面板底部自绘候选与状态栏**（全屏与窗口模式一致，支持翻页）。禁止移动或隐藏系统输入法窗口，禁止重新采用已失败的 TSF 路线。使用游戏自己的光标，禁止 ImGui 软光标和 `SetCursor`。
- 游戏对象生命周期遵循**谁托管、谁回收**：`Item::CreateItem` 创建的临时物品由 `Engine.dll` 的 `ObjectManager` 托管，仅允许对未交付给游戏世界/仓库的临时物品调用导出的 `ObjectManager::DestroyObjectEx` 交还引擎延迟销毁队列，严禁通过内部虚表直接调用析构或手工释放对象内存。详见 [游戏对象生命周期](DESIGN.md#游戏对象生命周期)。

## 按任务查阅

- [运行机制、线程、输入与渲染](DESIGN.md)
- [Steam 载入设计与实测](docs/steam-auto-inject.md)
- [装备存储格式与中断恢复](docs/store-format.md)
- [极简双槽存储架构设计方案（2 GSV + 4 WAL）](docs/store-v3-design.md)
- [目录迁移记录](docs/project-layout.md)
- [历史性能测试](docs/stress-report.md)
- [兼容性设计草案](docs/compatibility-design.md)
- [逆向资料索引](research/README.md)
