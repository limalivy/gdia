# Steam 自动载入的设计与实测记录

当前采用方案 A，现已升级为由 x64 `d3dcompiler_43.dll` 代理（DirectX SDK 2010 年 6 月冻结的 17 项导出，不在内核 `\KnownDlls` 中，避开 DPYes 的 `winmm.dll` 与画面插件冲突）载入 GDIB（`%LOCALAPPDATA%\GDIB\GDIB.dll`，日志 `%TEMP%\gdib_proxy.log` 与 `%TEMP%\gdib.log`）。安装与卸载见[玩家指南](../README.md#安装)，实现约束见[代理工作指南](../AGENTS.md#运行安全约束)。

第 0 至 9 节为 2026 年 10 月的评审记录，文末为当时的实施实测快照（正文保留历史原名 GDIA 与旧路径）。现行实现及启动故障依据见文末[实施记录](#实施记录2026-10-29本机实测)。

---

## 0. 现状与问题

今天：`run.ps1` → `OpenProcess` / `VirtualAllocEx` / `WriteProcessMemory` / `CreateRemoteThread(LoadLibraryW)`，把 `build\GDIA.dll` 塞进已运行的游戏。

对普通用户不可用的原因：要先启动游戏、要会跑 PowerShell（还可能被执行策略拦）、DLL 路径写死在源码目录、没有任何失败提示。

---

## 1. 实测到的 Steam 启动链

### 1.1 Steam 直接创建游戏 exe，没有中间 launcher

```
[2026-10-29 09:21:50] Game process added : AppID 219990
  "C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\x64\grim dawn.exe", ProcID 5540
```
（`Steam\logs\console_log.txt`；同一时刻 `gameprocess_log.txt` 记 `adding PID 5540 as a tracked process`）

- `appmanifest_219990.acf`：`LauncherPath = steam.exe`、`installdir = Grim Dawn`。
- `x64\Grim Dawn.exe` 是 PE32+，根目录的 `Grim Dawn.exe` 是 PE32（32 位版）。Steam 有两个启动项，用户选的就是 x64 那条。
- 之后 Steam 一直按 PID 跟踪进程（`Game process updated/removed`），overlay 也是以 DLL 形式进到游戏进程里的。

**含义**：Steam 侧没有「先跑一个启动器」的钩子可用；进程一创建，游戏 exe 就是第一现场。

### 1.2 「启动选项」不是注入点

- 每个 app 的启动选项存在 `Steam\userdata\<id>\config\localconfig.vdf` 的 `LaunchOptions` 字符串里。
- Windows 客户端把它**原样拼到命令行尾部**，客户端不会做 shell 解释。
- `%command%` 那种「包装成任意命令」的展开属于 Linux/Proton 启动路径（Valve 的 Linux 客户端问题单里明确是 Linux 侧行为），Windows 没有。

**结论**：想靠启动选项写一个 injector 命令，这条路不存在。

### 1.3 进程的 DLL 依赖（objdump 实测）

| 模块 | 关键导入 |
|---|---|
| `x64\Grim Dawn.exe` | StatReport / CrashReport / **WINMM** / lua51 / Engine / Game / MSVCP140 / WS2_32 / WININET … |
| `x64\Direct3D11.dll`（游戏自带的 D3D 包装层） | **d3d11.dll / dxgi.dll** / D3DCOMPILER_43.dll |
| `x64\steam_api64.dll` | 只有 kernel32 / advapi32 / shell32（steamclient64 是运行时才从 Steam 目录加载） |

exe 从 `WINMM.dll` 只要 3 个函数：`timeGetTime`、`timeBeginPeriod`、`timeEndPeriod`。

### 1.4 两个决定可行性的现场前提（都当场验证过）

1. **`winmm.dll` 不在 KnownDLLs**（查 `HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\KnownDLLs`，里面有 kernel32/user32/ws2_32 等，没有 winmm）。→ 放在 exe 同目录的 `winmm.dll` 会被加载器优先选中（应用目录优先），不需要任何权限。
2. **`...\Grim Dawn\x64\` 在 Medium 完整性下可写**（实测建/删临时文件成功；Steam 装游戏时给 `steamapps` 授了 Users 修改权）。→ 放文件不用管理员。

---

## 2. 候选方案

### A. 游戏目录代理 DLL（winmm.dll）——推荐

```
t0  Steam CreateProcess("...\Grim Dawn\x64\grim dawn.exe")
t1  加载器解析 exe 导入表 → 在 exe 同目录命中我们的 x64\winmm.dll
t2  winmm.dll!DllMain(PROCESS_ATTACH)
      ├ 转发 3 个导出到 C:\Windows\System32\winmm.dll
      └ CreateThread → 等 Game.dll / Engine.dll 就绪
                     → LoadLibraryW("%LOCALAPPDATA%\GDIA\GDIA.dll")
t3  GDIA worker：符号解析 → MinHook → 拿 swapchain vtable → patch Present/ResizeBuffers
t4  exe 入口 → 游戏初始化 → 第一帧 → 钩子/面板全部就位
```

**优点**
- 不需要 `CreateRemoteThread` / `WriteProcessMemory`，没有任何「注入 API」——对杀软是最无害的形态。
- 注入时机最早、最确定，不依赖「等进程出现/等初始化」的启发式。
- 无常驻进程、无开机自启项、无服务、无驱动。
- Steam 更新免疫；游戏更新免疫（winmm 不在游戏清单里，更新不会动它）。
- 即使 Steam 以管理员身份运行也照样生效（DLL 在游戏进程内，权限跟着游戏走）。
- **失败安全**：文件被删/被隔离 → 游戏照常加载系统 winmm 正常启动，只是没有面板。

**缺点 / 风险**
- 要往游戏目录放 1 个文件（卸载 = 删掉）。
- `winmm.dll` 代理是杀软「DLL 劫持」启发式的经典样本，可能被 Defender 误报/静默隔离（后果是「面板没出来」，不会崩游戏）。
- 只覆盖 x64 版；用户若选 32 位启动项则无效果（32 位要另做一份 x86 代理）。
- Steam「验证游戏文件完整性」只核对清单内文件，多出来的文件通常保留；保险起见安装器要给「修复」入口。

**工作量**：约 1.5–2 人日（代理 ~100 行 + 早期注入时序加固 + 安装/卸载工具）。

### B. 用户级常驻守护进程（watcher）

`gdia_watch.exe` 自启（`HKCU\...\Run` 或启动文件夹，均不需要管理员），每 ~200 ms 扫一次进程表，命中 `grim dawn.exe`（x64）就用今天 `run.ps1` 的同一套 API 注入。

**优点**：完全不动游戏目录；对 Steam/游戏更新都免疫；顺带保留「对已运行的游戏手动注入」的能力（开发期很好用）。

**缺点**：多一个常驻进程；`CreateRemoteThread` + `WriteProcessMemory` 是杀软行为监控的重点；Steam 若以管理员运行则注入失败；注入时机比 A 晚（对功能没影响，钩子本来就能后装）。

**工作量**：约 1 人日（注入逻辑从 run.ps1 搬成 C++）。

### C. 自建启动器

`GDIA.exe` → `steam://rungameid/219990` → 等进程出现 → 注入。**优点**：最简单、最可控、不碰任何东西。**缺点**：用户必须从我们的快捷方式进游戏；从 Steam 里点「开始游戏」不会生效；`steam://` 拉起 Steam 有数秒延迟。

**工作量**：约 0.5 人日。

### D. 注入 `steam.exe` 并挂钩 `CreateProcessW`

在 Steam 进程里挂进程创建，游戏还没跑起来就先注入。**技术上可行**（同用户、同完整性），但要长期驻留 Steam、每次 Steam 自更新/重启都可能掉，还和 Steam 自己的 overlay/CEF 抢地盘，排障成本高。**不推荐**。

### E. 系统级注入：`AppInit_DLLs` / `IFEO` / 兼容性 shim

全部要管理员（HKLM），`AppInit_DLLs` 默认还关着，`HKCU\...\AppCompatFlags\Layers` 只能设已知兼容性标志、挂不了任意 DLL。**排除**。

### F. 改 Steam：`appinfo.vdf` / 劫持 `gameoverlayrenderer64.dll`

本机 `appinfo.vdf` 头是 `29 44 56 07`（v29，加密），改了会被 Steam 覆盖；劫持 overlay 要写 `C:\Program Files (x86)\Steam`（需管理员）、随 Steam 更新失效，还容易和反篡改/VAC 话题沾边。**排除**。

---

## 3. 对比

| 维度 | A 代理 DLL | B 常驻 watcher | C 启动器 | D 注入 Steam | E/F 系统级 |
|---|---|---|---|---|---|
| 介入时机 | 进程加载导入时（最早） | 进程创建后 ~0.2–1 s | 用户点快捷方式后 | 进程创建前 | 各异 |
| 需要管理员 | 否 | 否 | 否 | 否 | **是** |
| 改游戏目录 | 1 个文件 | 不改 | 不改 | 不改 | 改系统/改 Steam |
| 常驻进程 | 无 | 有 | 无 | 有（在 Steam 里） | 无 |
| 抗 Steam 更新 | 是 | 是 | 是 | **否** | 是 |
| 抗游戏更新 | 是 | 是 | 是 | 是 | 是 |
| 杀软风险 | 低（无注入 API，但代理名敏感） | **高**（远程线程） | 高 | 高 | 高 |
| 用户操作 | 装一次，之后点 Steam | 装一次，之后点 Steam | 每次用它启动 | 装一次 | 装一次+重启 |
| 工作量 | 1.5–2 天 | 1 天 | 0.5 天 | 2–3 天且脆弱 | 排除 |

---

## 4. 推荐

**A 为默认发行方式，B 作为备选**（安装器先探测目录可写性：不可写 / 用户明确不想动游戏目录 → 引导用 B）。C 只当开发调试。`run.ps1` 降级为开发者工具。

理由：

1. 最接近「普通用户零操作」：装一次，以后从 Steam 点 Play 就生效。
2. 注入最早、时序最确定，不用靠轮询猜进程状态。
3. 没有注入 API，杀软误报面最小——这对给国内玩家分发很关键。
4. 失败安全：最坏结果是「没有面板」，不会黑屏、不会崩游戏、不会卡启动。
5. 对现有代码零冲突：DLL 入口不变，只是「谁把 DLL 带进进程」换了。

---

## 5. A 的实现清单（批准后才动）

1. **代理工程** `src/proxy/winmm_proxy.cpp`（x64）：
   - 3 个导出 + `DllMain`；用 `.def` 固定导出名；`DisableThreadLibraryCalls`。
   - 转发：`LoadLibraryW(L"C:\\Windows\\System32\\winmm.dll")` + `GetProcAddress`，**不复制系统 DLL**（避免分发微软二进制）。
   - 真 winmm 加载失败时退化为 `GetTickCount64` / 空实现——保证游戏不崩。
2. **GDIA 路径解析顺序**：`%LOCALAPPDATA%\GDIA\GDIA.dll` → 代理同目录 `GDIA.dll` → `HKCU\Software\GDIA\Path`。都找不到就静默退出（只写日志）。
3. **早期注入加固（本次唯一真正的新技术风险）**：
   - DllMain 里不做事，`CreateThread` 后先轮询 `GetModuleHandleA("Game.dll")` `&& GetModuleHandleA("Engine.dll")`（最多 30 s）。
   - `overlay::install()` 现在的做法是「自建假设备取 vtable」。进程启动就建 D3D 设备＝把 GPU 初始化提前，**必须实测**。
   - 首选改成：早期先 `MinHook` 挂 `d3d11.dll!D3D11CreateDeviceAndSwapChain`，等游戏自己建 swapchain 后再 patch vtable；若游戏走 DXGI 工厂路径，退回「等 `Direct3D11.dll` 加载后再建假设备」。
   - 纪律：`Game.dll` 的 DllMain 跑完前绝不调用它的导出函数（现在也只 patch 代码，符合）。
4. **安装/卸载工具** `gdia_setup.exe`：读 `libraryfolders.vdf` + `appmanifest_219990.acf` 定位所有 GD 副本 → 写 `x64\winmm.dll` → 自检（拉起一次，日志出现「OVERLAY 钩子就绪」）→ 支持卸载/修复。
5. **版本策略**：winmm 代理冻结（就 3 个导出，不随功能变）；`GDIA.dll` 单独更新；日志里打 GDIA 版本 + 代理路径，方便排障。
6. 不覆盖 32 位 exe（要的话另加 x86 代理，工作量 +~30%）。

## 6. B 的实现清单

1. `gdia_watch.exe`：单实例互斥、无窗口（可选托盘）、自启开关（`HKCU\...\Run` 最省事）、`CreateToolhelp32Snapshot` 轮询 200 ms、注入逻辑从 `run.ps1` 搬成 C++。
2. 进程一出现就注入（远端 `LoadLibrary` 会在加载器锁上自然排队），再加「等 Game/Engine」重试。
3. 失败只写日志 + 托盘气泡，不弹模态框。
4. 保留 `--attach` 参数供开发期手动注入。

---

## 7. 风险与对策

| 风险 | 后果 | 对策 |
|---|---|---|
| Defender 把 winmm 代理判为 DLL 劫持 | 文件被隔离，面板不出现（游戏正常） | 代理里不做可疑行为（不写内存、不联网）；给 SHA256；必要时提误报；兜底引导 B |
| Win11 Smart App Control 拦未签名二进制 | 装不上 | 文档说明 / 后续签名 |
| Steam 校验或更新覆盖文件 | 面板不出现 | 安装器提供「修复」；概率低（winmm 不在清单） |
| 游戏更新改导入表 | 代理转发失效 | 转发是动态解析，多/少函数都不崩 |
| 多库 / 多份副本 | 只装了一份 | 安装器遍历所有库 |
| Steam 以管理员运行 | B 注入失败 | A 不受影响；B 弹提示 |
| 玩家用 32 位启动项 | 无 GDIA | 明确写在文档 |

---

## 8. 需要你拍板

1. 发行形态：只做 A / 只做 B / **A 默认 + B 备选**？
2. 能否接受往 `...\Grim Dawn\x64\` 放一个 `winmm.dll`（卸载即删、不改任何游戏本体文件）？
3. `GDIA.dll` 放 `%LOCALAPPDATA%\GDIA\`（游戏目录只留 1 个文件，好更新）还是跟代理同目录（玩家更好理解）？
4. 要不要顺手覆盖 32 位启动项？

## 9. 批准后的实施顺序

| 步骤 | 内容 | 验收标准 |
|---|---|---|
| 1 | 代理原型，手工放文件 | 从 Steam 启动，`%TEMP%\gdia.log` 出现「GDIA 载入 pid=…」+「OVERLAY 钩子就绪」，F8 面板可用 |
| 2 | 早期注入时序加固 | 连续 10 次 Steam 启动 100% 注入；无黑屏/崩溃；标题界面不显示面板，进世界后 F8 正常 |
| 3 | 安装/卸载工具 | 干净环境一键装；卸载后完全恢复原状 |
| 4 | README + 回滚说明 | 回滚 = 删 `x64\winmm.dll` + `%LOCALAPPDATA%\GDIA\GDIA.dll`，现有流程不受影响 |

全部改动走新分支，`main` 保持可用；`run.ps1` 保留。

---

## 实施记录（2026-10-29，本机实测）

### 做了什么

- src/proxy/winmm_proxy.cpp + src/proxy/winmm_exports.inc：x64 winmm.dll 代理，导出全部 180 个函数，转发到 System32\winmm.dll，DllMain 起线程加载 %LOCALAPPDATA%\GDIA\GDIA.dll。
- `build.ps1` 同时产出 `build/winmm.dll`。
- `tools/install_proxy.ps1` 定位 Steam 游戏目录，安装 `x64\winmm.dll` 和 `%LOCALAPPDATA%\GDIA\GDIA.dll`。支持 `-Status` 与 `-Uninstall`。
- overlay.cpp：首帧在游戏 swapchain 上画「GDIA 注入成功」提示（6 秒淡出），不建窗口、NoInputs、不切全屏。
- dllmain.cpp：早期注入时等进程启动满 15 秒再初始化。

### 两个必须记住的坑

1. **必须导出全部 180 个 winmm 函数。**
   只导出游戏用到的 3 个计时函数时，Steam 注入的 steamclient64.dll 解析不到 waveOutGetDevCapsW，弹「无法定位程序输入点」，游戏退出、Steam 反复重试启动。
2. **不能在进程启动头几秒初始化 overlay。**
   代理是进程启动瞬间把 GDIA 带进来的；此时建 D3D 假设备/改 vtable 会和在初始化的渲染器、Steam overlay 抢，游戏在首帧前后崩掉（无 WER、进程卡死）。
   实测：2.5 秒初始化→崩；12–15 秒初始化→稳定。现在固定等进程启动满 15 秒。

### 验证

连续多次从 Steam 启动：%TEMP%\gdia.log 依次出现
早期注入：进程启动 ~1000 ms，等到 15 秒 → 符号解析完成 → 钩子安装完成 → OVERLAY ready → FRAME 首帧已渲染 → TOAST 注入成功提示，
随后 OVERLAY 已绘制 600/1200 帧，进程保持响应。

### 未覆盖

- 32 位启动项（Grim Dawn.exe）不加载 x64 代理，无面板。
- 该轮启动验证采用窗口模式（`exclusive=0`）。当前全屏输入与渲染机制见[架构说明](../DESIGN.md#会话与输入)。

### 早期版本检查实测（2026-10-30，历史记录）

代理只负责把 `GDIA.dll` 带进进程；真正动手前先过一遍 `preflight()`，任意一项失败就不装钩子、不建 overlay：

- `Game.dll` / `Engine.dll` 的**文件大小 + PE 链接时间戳**必须匹配已适配版本；
- 13 个 `Game.dll` 必需导出 + 3 个 `Engine.dll` 必需导出逐个校验；可选符号（图标运行时路径）缺失只降级；
- 每个解析出来的地址必须在该模块的可执行页里、首字节不是 `0xCC` / `0x00`；
- `user32!PeekMessageA` / `GetAsyncKeyState` 必须可用；
- `IDXGISwapChain` vtable 槽位必须位于已加载非自身模块的 `MEM_IMAGE` 可读可执行页（`AllocationBase == module`、首字节非 `0xCC`/`0x00`）才允许经原子 CAS 链式挂钩：指向 `dxgi.dll` 时直接挂钩；被 ReShade（`d3d11.dll`/`dxgi.dll`）、DXVK、Special K 或第三方叠加层改写虚表槽位时（注：Windows x64 下 Steam 叠加层通常对 `dxgi.dll` 做内联挂钩，若改写槽位亦可同链路处理），原槽位保存为跳板、GDIB 排在前面，并由 `thread_local` 主链嵌套守卫防止 COM 包装层 `Present1`↔`Present` 互调导致同帧重复绘制，同时透传内层主链设备丢失状态且不受外层辅助链干扰。

实测：把 `Game.dll` 的期望时间戳改错一位后，日志输出"预检失败……游戏不受影响"，游戏正常启动、无面板、无钩子。

> [!NOTE]
> **现行版本演进说明**：
> 1. 代理 DLL 已从 `winmm.dll`（180 导出）迁移为 `d3dcompiler_43.dll`（17 导出，由 `Direct3D11.dll` 静态导入，采用 x64 纯汇编尾跳桩转发含 11 参 `D3DCompile` 在内的全部导出），与 DPYes（`winmm.dll`）、ReShade（`dxgi.dll`/`d3d11.dll`）及常见 ASI Loader 完全错开。注：选择代理目标时必须核对 Windows 内核 `\KnownDlls` 对象目录而非仅看注册表——`psapi.dll` 等会作为传递依赖进入内核 `\KnownDlls`，无法从应用目录加载。
> 2. 已移除按 PE 文件大小与时间戳的强阻断以及 `Engine.dll` 必需导出限制，改为「11 项必需游戏导出与节区校验 + 14 项可选符号按功能降级 + `GuardedReplica` 128 B 尾部哨兵 + 进世界一次性活体自检」三层防护。窗口消息钩子 `PeekMessageA` 由界面模块按需启用。启动失败时回滚，运行异常时切换为只读并提示。详见[运行期 ABI 自保护与进世界活体自检](../DESIGN.md#运行期-abi-自保护与进世界活体自检)与[符号维护手册](symbols.md)。
