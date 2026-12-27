# 项目根目录与迁移说明

> 本文记录仓库目录结构迁移时的实测快照（仓库根目录名保留 `gdia/`）。产品现已由 GDIA 升级为 **GDIB** 并演进为聚焦装备仓库的 Vault-Only 架构（`src/game/ports/` 仅保留 3 个边界门面、`tools/` 精简为 15 个活跃维护脚本），现行部署、架构与存档路径以 [README](../README.md)、[DESIGN](../DESIGN.md) 和 [AGENTS](../AGENTS.md) 为准。

项目根目录与 Git 根目录统一为仓库根目录：

```text
<repo-root>/   （即 gdia/）
```

外层工作目录中仅保留该仓库目录。

## 目录用途

```text
gdia/
├─ .git/                 原 Git 历史与分支
├─ AGENTS.md             项目 Agent 约定
├─ README.md             产品说明与使用入口
├─ DESIGN.md             架构与分层设计
├─ build.ps1 / run.ps1    构建 / 手动注入
├─ src/                  产品源码
├─ tests/                离线测试
├─ tools/                安装、诊断、迁移与维护工具
├─ docs/                 维护与设计文档
│  └─ images/            README 使用的正式项目截图
├─ third_party/          产品依赖
├─ research/             逆向工具、报告、旧导出与示例
│  ├─ pe.py 等           相互依赖的 Python 分析工具
│  ├─ overlay/           早期 D3D11 示例
│  └─ legacy-placeholders/gdia/  原嵌套目录中的两个空文件
├─ build/ / .build/      本地构建产物、依赖和迁移验证记录（忽略）
├─ shots/                本地截图（忽略）
└─ _restore/             会话恢复、游戏存档与 GDIA 备份（忽略）
```

## 路径变化

| 原位置 | 新位置 |
|---|---|
| `aigdn/.git/`、`aigdn/AGENTS.md` | `gdia/.git/`、`gdia/AGENTS.md` |
| `aigdn/gdia/src/` 等产品目录 | 物理位置不变，Git 相对路径变成 `src/` 等 |
| `aigdn/README.md` | `gdia/research/README.md` |
| `aigdn/*.py`、旧导出和逆向报告 | `gdia/research/` |
| `aigdn/overlay/` | `gdia/research/overlay/` |
| `aigdn/_restore/` | `gdia/_restore/` |
| `aigdn/gdia/gdia/` | `gdia/research/legacy-placeholders/gdia/` |

游戏安装目录和 `%LOCALAPPDATA%\GDIA` 不属于这次目录迁移；现有装备库仍使用原安装位置。本地备份整体移动，备份中的存档、装备库和校验清单保持原样。历史日志可能记载迁移前的绝对路径，查找时按上表换算。

## 从新根目录使用

```powershell
cd <repo-root>
.\build.ps1 -Test
.\tools\install_proxy.ps1 -Status
python tools\dump_exports.py "C:\Program Files (x86)\Steam\steamapps\common\Grim Dawn\x64\Game.dll"
```

`tools/dump_exports.py` 根据自身位置加载 `research/pe.py`，不依赖外层工作区。研究脚本仍可在 `research/` 中直接调用。

## 迁移与校验记录

迁移前在本地 `.build/layout-migration-<timestamp>/` 保留了完整 Git bundle、原索引、配置副本和逐文件 SHA-256 清单。移动后、修正引用前已核验全部 1930 个项目文件，内容完全一致；原分支 `refactor/arch-layers` 保留，Git 对象完整性检查通过。

`tracked-map.json` 记录原受控路径到新路径的映射，`moves.jsonl` 记录实际移动，`files-before.csv` 记录文件哈希。两个历史空文件也保留在归档中。迁移后仅更新目录说明、脚本导入路径与文档中的路径引用。

目录移动本身不创建提交；重新打开本项目后，可在 Git 差异中检查这些路径调整。

## 迁移后验证

- 从新根目录运行 `build.ps1 -Test`：两个 DLL 构建成功，77 项 core 测试通过。
- 6 个 PowerShell 入口、11 个 Python 入口语法检查通过。
- 从项目外部调用导出工具：Game.dll 导出 25116 项，Engine.dll 导出 6286 项；新构建 winmm.dll 仍完整导出 180 项。
- 安装状态查询正常；迁移未覆盖游戏目录或已安装的 GDIA.dll，未操作实际游戏存档。
- 1480 个本地备份文件哈希与迁移前一致；产品 C++ 仅调整了注释中的文档路径，运行逻辑与离线测试源码保持一致。
- Git 根目录、分支与历史核验通过；兼容设计稿一并保留在 `docs/compatibility-design.md`。提交由用户另行授权，目录迁移不自动创建提交。

本次验证针对目录、构建和工具路径；未重复执行游戏内装备入库、取回操作。
