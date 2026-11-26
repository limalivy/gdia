# AGENTS.md

本仓库 = Grim Dawn 逆向资料 + 可用产品 **GDIA**（游戏内装备助手）。
本文件是给编码代理的"README for agents"：构建、验证、约定、红线。产品说明与使用方法见 `README.md`，逆向资料索引见 `research/README.md`。

项目根目录与 Git 根目录均为 **`G:\workspace\aigdn\gdia`**。在 Codex 中直接打开这个目录；所有下述命令均从该目录执行。

## 项目概览

- 目标游戏：Grim Dawn **v1.3.1.2 x64**（Steam AppID 219990，build 26655545），x64 版 exe 在 `<GD>\x64\grim dawn.exe`
- 产品源码 `src/`：x64 DLL，hook `InventorySack::AddItem` 把放进共享仓库的装备收进本地库，D3D11+ImGui 自绘面板点「取回」塞回仓库；`winmm.dll` 代理实现 Steam 启动自动注入
- `research/`：分析资料（导出表、字符串索引、反汇编片段、存档逆向报告、Frida 脚本），含旧 overlay 示例

## 环境

- Windows 10/11 x64；MinGW-w64 g++ 15.2（默认 `C:\ProgramData\mingw64\mingw64\bin`）；Python 3
- 游戏默认装于 `C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn`（`steamapps` 用户可写）
- **不需要管理员权限**；不要引入需要提权/装服务/装驱动的方案

## 构建

```powershell
.\build.ps1          # 产出 build\GDIA.dll + build\winmm.dll
.\build.ps1 -Test    # 额外编译并运行 core 层离线单测（不需要游戏）
```

- 用 **pwsh 7** 跑脚本（Windows PowerShell 5.1 会把无 BOM 的 UTF-8 中文脚本读坏）
- 游戏运行时锁住 `%LOCALAPPDATA%\GDIA\GDIA.dll`：先退游戏再编译/安装
- 分层约定见 `DESIGN.md`「八、代码分层」：`core/` 禁止 include 平台/UI 头，`build.ps1` 会拦

## 安装 / 卸载（自动注入，推荐）

```powershell
.\tools\install_proxy.ps1            # 写 x64\winmm.dll + %LOCALAPPDATA%\GDIA\GDIA.dll
.\tools\install_proxy.ps1 -Status    # 状态 + 日志尾部
.\tools\install_proxy.ps1 -Uninstall # 只删这两个文件，物品数据保留
```

手工注入（开发/调试）：先启动游戏并进角色，再 `.\run.ps1`。

## 验证（改完必须做）

1. `Start-Process 'steam://rungameid/219990'`，等约 15 秒（早期注入有 15 秒稳定期）
2. `%TEMP%\gdia.log` 依次出现：`预检通过` → `符号解析完成` → `钩子安装完成` → `OVERLAY ready` → `TOAST 注入成功提示`
3. 进程存活且 `Responding=True`，日志里 `OVERLAY 已绘制 600 帧` 持续增长
4. 进世界后 `F8` 面板可用；共享仓库最后一页放装备 → 面板计数 +1；「取回」能写回
5. 失败先看 `%TEMP%\gdia_proxy.log`（代理是否加载），再看 `gdia.log`（预检失败原因会写明期望值/实际值）

## 代码约定

- 注释、日志、提交信息用**中文**，与现有文件风格一致
- 日志一律走 `gdia::logf`（带时间戳、自动 flush），不要 `printf`/`OutputDebugString`
- C++17，MinGW 构建，不依赖异常/RTTI；新逻辑优先小函数、就地实现，不加抽象层
- 符号解析：**导出修饰名优先**；不要新增硬编码 RVA。新符号只往 `kSymbols` 表里加一行（预检/解析共用这张表），确实没有导出名的把 `required` 设 false 并做降级
- 改动保持外科手术式：不重构无关代码、不顺手清理既有死代码（发现就在回复里点出来）

## 红线（踩过的坑，别退回去）

- **不加管理员权限**；不装服务/驱动；**不改 Steam 文件**（`appinfo.vdf`、overlay DLL 都不碰）
- **全屏输入法**：只走 IMM32 + 自绘 UI。禁止移动/隐藏输入法窗口（会导致系统级死锁，详见 `README.md`）；TSF 方案已验证死路，不要重试
- **不要在进程启动头几秒初始化 overlay**：必须等进程启动满 15 秒，否则游戏首帧前后崩/卡死
- **winmm 代理必须导出全部 180 个函数**：少一个会让 `steamclient64.dll` 加载失败，游戏直接退出
- **光标**：不画 ImGui 软光标、不调 `SetCursor`，全程用游戏自己的光标
- **不主动析构游戏对象**：`Item::CreateItem` 造出来的 `Item*` 只创建、不释放。游戏没有导出单件销毁接口，唯一可行的是虚表第 0 槽的 scalar deleting destructor（未公开的内部 ABI）；释放方式与分配器不匹配或对象被游戏内部登记过，代价就是崩溃/存档损坏，远大于内存（每件约 5.7KB）。详见 `README.md`
- D3D 安全规则见 `README.md`「⚠️ D3D 安全规则（踩过大坑，别退回去）」

## 版本闸门与游戏更新

- 已适配版本指纹：`Game.dll` 11383296 / `0x6AF774A6`；`Engine.dll` 4486656 / `0x6AF7742E`（文件大小 + PE 链接时间戳）
- 注入前 `preflight()` 校验：版本指纹、必需导出符号、地址可执行性、`user32` 输入导出、swapchain vtable 归属；**任何一项不过就完全不注入**（不装钩子、不建 overlay），游戏照常玩
- 游戏更新后怎么找符号、改哪些常量：**`docs/symbols.md`（必读）**

## 仓库结构

```
AGENTS.md                 本文件
README.md                 产品说明、踩坑记录、限制
DESIGN.md                 架构设计与代码分层
build.ps1 / run.ps1       构建入口 / 手动注入入口
docs/symbols.md           游戏更新后：符号定位与维护手册
docs/store-format.md      装备存储格式（items.gsv + items.desc.db）
docs/steam-auto-inject.md  Steam 自动注入方案与实测记录
docs/project-layout.md    新项目根目录、迁移说明与验证方式
src/                      产品源码（core/ game/ ui/ platform/ app/ proxy/ + gdia.h）
tests/                    core 层离线单测（build.ps1 -Test）
tools/                    安装脚本、诊断脚本、dump_exports.py、migrate_gdi.py
third_party/              ImGui / MinHook / SQLite 依赖
build/ / .build/          构建产物 / 本地构建依赖与临时验证记录（忽略）
research/                 逆向工具、旧导出与报告、overlay 示例、历史空文件归档
_restore/                 本地会话恢复、游戏存档与 GDIA 数据备份（忽略）
```

## 分支与提交

- 在功能分支上做，保持 `main` 可用；一个功能一个分支
- 提交信息：中文一句话概括（例：`光标：去掉 ImGui 软光标，也不改系统光标`）
- 提交前必须：能编译 + 按「验证」跑通；无法本地验证的项要在回复里说明
