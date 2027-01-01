# GDIB 开发环境搭建

目标是在 Windows x64 上构建 `build/GDIB.dll` 和 `build/d3dcompiler_43.dll`，并通过核心规则、游戏接口、存档、检索、装备流转和界面的离线测试。用当前仓库的 [AGENTS.md](../AGENTS.md) 确认本机约定，从包含 `build.ps1`、`src/` 和 `third_party/` 的仓库根目录运行命令。

## 交给大模型执行

在工具可访问 GDIB 源码（仓库目录 `gdia`）和 Windows 主机的会话中，可以直接发送下面这段话。

> 请阅读 GDIB 仓库的 AGENTS.md 和 docs/development-setup.md，在当前主机搭建开发环境。先实际检查已有的 PowerShell 7、x64 MinGW-w64 和 MinHook 1.3.3，优先复用通过检查的工具和缓存。缺什么就按文档补什么，优先使用仓库 .build 下的便携方案。达到离线构建和测试通过后，报告所用工具路径及版本、复用和补齐的项目、产物位置和测试结果。如果遇到阻塞，说明失败的命令及原因。

按「探测 → 选择已验证的工具 → 补缺 → 构建与测试」执行。已经具备完整环境时，直接进入构建。开发环境验收只需要源码和编译工具。游戏安装、运行时 DLL 部署以及实机操作使用 [AGENTS 的实机流程](../AGENTS.md#验证)。

## 先检查已有工具

| 项目 | 复用条件 |
| --- | --- |
| PowerShell | 已有 Windows 版 `pwsh.exe`，`PSEdition` 为 `Core`，主版本至少为 7 |
| MinGW-w64 | 同一发行版的 `g++.exe` 和 `gcc.exe`，目标都是 `x86_64-w64-mingw32`，能够通过本项目构建与测试。已验证 GCC 15.2 |
| MinHook | 已有可信的 v1.3.3 源码或对应源码压缩包，布局符合下节 |
| ImGui 和 SQLite | 随仓库提供，使用 `third_party/imgui/` 与 `third_party/sqlite/` |
| Git 和 Python | Git 用于取得、检查和维护源码。Python 3 用于离线 ABI 契约校验（`verify-game-abi.py` 与反例回归）、分析与迁移工具；实机 ABI 反汇编校验（`ItemReplicaInfo` 副本字段与主虚表槽位核对）需可选安装 `capstone` |

先采用用户或本机约定中已指定的路径。再检查当前会话的工具和 `PATH` 中的可执行文件。从当前 PowerShell 会话运行以下探测。

```powershell
$PSVersionTable | Select-Object PSVersion, PSEdition
[Runtime.InteropServices.RuntimeInformation]::OSArchitecture
Get-Command -Name 'pwsh.exe', 'g++.exe', 'gcc.exe' -CommandType Application -All -ErrorAction SilentlyContinue |
    Select-Object Name, Source
```

工具未出现在 `PATH` 时，检查已知安装目录和工作区便携工具。常见候选包括下面这些目录，按实际位置选择。

- PowerShell 7 的安装目录，例如 `C:\Program Files\PowerShell\7\`，以及已有的便携版或宿主工具目录。
- [build.ps1](../build.ps1) 当前默认使用的 `C:\ProgramData\mingw64\mingw64\bin\`、项目已有的 `.build/tools/`、MSYS2 的 `ucrt64/bin` 或 `mingw64/bin` 子目录。

实际执行候选工具确认其可运行。优先用同一 `bin` 目录的 `gcc.exe` 和 `g++.exe`。如果发现多个版本，用绝对路径传给构建脚本，避免混用。`i686-w64-mingw32` 是 32 位目标，`x86_64-pc-msys` 是 MSYS 目标，当前构建选用原生 Windows 的 `x86_64-w64-mingw32`。

## 只补齐缺失项

可将下载包放在 `.build/downloads/`，便携工具放在 `.build/tools/`。复用来源和版本已知的本地压缩包。发布方提供 SHA-256 时，先用 `Get-FileHash -Algorithm SHA256` 核对。解压到新目录，使用可执行文件的完整路径即可。

- **缺少 PowerShell 7**。从微软提供的下载入口选择受支持的 Windows x64 ZIP，解压后运行其中的 `pwsh.exe -NoLogo -NoProfile`，再确认版本和 `PSEdition`。下载或解压可用宿主已有工具完成，仓库的 `.ps1` 脚本都由 PowerShell 7 执行。[Microsoft PowerShell ZIP 安装说明](https://learn.microsoft.com/en-us/powershell/scripting/install/install-powershell-on-windows#install-the-zip-package)
- **缺少合适的 MinGW-w64**。可选 WinLibs 的 GCC 15.2.0、Win64、POSIX、SEH、UCRT ZIP。发布资产名为 `winlibs-x86_64-posix-seh-gcc-15.2.0-mingw-w64ucrt-13.0.0-r2.zip`。解压后确认 `mingw64/bin` 中的两种编译器能运行，按下节传入实际路径。[WinLibs 发布包与校验值](https://github.com/brechtsanders/winlibs_mingw/releases/expanded_assets/15.2.0posix-13.0.0-ucrt-r2)
- **缺少 MinHook 源码**。优先复用已有的 v1.3.3 源码或解压同版源码包。需要下载时选择 v1.3.3 发布页的 **Source code (zip)**。将源码根目录放在 `.build/minhook-1.3.3/`，确认 `include/MinHook.h`、`src/hook.c`、`src/trampoline.c`、`src/buffer.c` 及 `src/hde/` 都直接位于该目录下的对应位置。已有不完整的缓存可以先移到 `.build/` 内的备份目录，再放入完整源码。[MinHook v1.3.3](https://github.com/TsudaKageyu/minhook/releases/tag/v1.3.3)

使用官方 ZIP 或本机已有工具，可以在普通用户权限下完成以上步骤。保留已有工具、其他项目的缓存和用户配置。发现缺少仓库内自带的 ImGui 或 SQLite 时，先检查当前源码是否完整。

## 构建与验收

下面的示例使用 `PATH` 中已经选定的 `g++.exe`。使用其他路径时，将第一行的 `$gdiaBin` 改为实际的 `bin` 目录。确认两个编译器可执行、目标正确且版本一致后，运行项目构建。

```powershell
$gdiaBin = Split-Path -Parent (Get-Command 'g++.exe' -CommandType Application -ErrorAction Stop).Source
$gdiaCompiler = (Resolve-Path -LiteralPath (Join-Path $gdiaBin 'g++.exe') -ErrorAction Stop).Path
$gdiaGcc = (Resolve-Path -LiteralPath (Join-Path $gdiaBin 'gcc.exe') -ErrorAction Stop).Path
$gdiaVersions = foreach ($gdiaTool in $gdiaCompiler, $gdiaGcc) {
    $gdiaTarget = & $gdiaTool -dumpmachine
    if ($LASTEXITCODE -ne 0 -or $gdiaTarget -ne 'x86_64-w64-mingw32') {
        throw "工具链目标不符 $gdiaTool"
    }
    $gdiaVersion = & $gdiaTool -dumpfullversion
    if ($LASTEXITCODE -ne 0 -or -not $gdiaVersion) { throw "无法获取版本 $gdiaTool" }
    $gdiaVersion
}
if ($gdiaVersions[0] -ne $gdiaVersions[1]) { throw '请使用同一套 GCC 的 C 和 C++ 编译器' }
.\build.ps1 -Test -Compiler $gdiaCompiler -Gcc $gdiaGcc
```

验收时确认生成了 `build/GDIB.dll` 与 `build/d3dcompiler_43.dll`，命令退出码为 0。构建脚本把中间文件保存在 `.build/obj/` 中。

- 编译前会检查模块依赖、存档和设置的写入入口、提示编号登记。源码按功能列在 [build.ps1](../build.ps1) 中，正式 DLL、测试和沙盒共用这些分组。
- `-Test` 会运行核心规则、游戏接口与钩子回滚、维护工具、双槽存储及旧档升级、SQLite 与内存查询对照、后台重建、独立装备流转、综合回归和界面模拟测试。测试用模拟 Steam 和临时目录，无需启动游戏。
- 同时需要桌面沙盒时，运行 `.\build.ps1 -Test -Sandbox`。各类功能对应的代码和用例见 [新功能应该放在哪里](../DESIGN.md#新功能应该放在哪里)。

| 遇到的情况 | 处理方法 |
| --- | --- |
| 找不到 `g++.exe` 或 `gcc.exe` | 检查所选 `bin` 目录，向构建脚本同时传入 `-Compiler` 和 `-Gcc`。 |
| 报缺少 MinHook | 检查是否解压了源码包，以及是否多套了一层目录。参照脚本列出的源码文件检查完整性。 |
| 更换工具链后对象文件或链接失败 | 脚本按源码时间戳复用 `.build/obj/`。确认是不同工具链的旧对象后，把这个目录移到 `.build/` 内的唯一备份路径，再重建。保留已验证的依赖目录。 |
| 下载受限或命令执行失败 | 保留已发现的可用工具，报告缺失项、失败命令和错误。根据错误检查架构、目录布局或执行权限。 |

## 自动构建与发布

[GitHub Actions](../.github/workflows/build.yml) 在推送到 `main` / `develop` / `codex/**`、提交指向 `main` 的 PR 或手动 `workflow_dispatch` 时，在 Windows Runner 上完整拉取历史标签（`fetch-depth: 0`），核对参考版本文件 `game-version.json` 的结构合法性，随后编译、运行完整离线测试、打包并上传 `gdib-package` 构建产物；其中**仅推送到 `main` 时**自动发布 ZIP 到 GitHub Releases。打包使用固定清单，包含 `GDIB.dll`、`d3dcompiler_43.dll`、`README.md`、`game-version.json`、面板与盒子助手截图及许可证文件（`LICENSE` 与 `licenses/{ImGui,MinHook,iagd}.txt`）。

每个游戏版本的首次发布使用 `v1.3.1.2` 这样的标签，ZIP 名为 `GDIB-v1.3.1.2.zip`。同一游戏版本下一次发布依次追加 `-bugfix.1`、`-bugfix.2`，由 Actions 根据该游戏版本已有的标签和 Release 分配。发布任务按分支排队执行。同一次提交重跑时沿用它的标签，并可继续完成中断的发布。

本地验证版本和 ZIP 时，从已通过构建测试的工作区运行以下命令。

```powershell
.\tools\check-game-version.ps1
.\tools\package.ps1
```

本地 ZIP 位于 `build/`。发布时 Actions 会为后续修复包追加正确的后缀。
