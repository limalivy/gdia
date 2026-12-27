# GDIB（原 GDIA）逆向资料

本目录收存 Grim Dawn 逆向工具与历史资料。项目与 Git 根目录为上一级仓库根目录（目录名保留 `gdia`）；产品入口见 [README.md](../README.md)，Agent 约定见 [AGENTS.md](../AGENTS.md)。分析脚本之间的相对布局保持不变，可在本目录中运行。

## 分析报告

- `GD存档逆向报告.md` —— 存档写入机制、统一 hook 点、保存时机、仓库/背包容量与扩容方案（共 11 节）
- `早期逆向调研纪要.md` —— 早期 Grim Dawn 逆向与 iagd 调研的 12 轮结论归档（逐轮结论与后续方向）

## 可直接跑的脚本

- `hook_save.js` —— Frida：hook `SaveManager::DirectWrite` / `AddJob` / 原子写，感知存档写入
- `hook_stash.js` —— Frida：仓库加页（`GetMaximumSacks` + `AddTransferSack`）、`SetDims` 尺寸观测/放大
- `overlay/` —— D3D11 + ImGui 游戏内绘制 demo（x64 DLL + 注入脚本），`overlay\run.ps1` 可把文字画进游戏画面
- 上一级目录是 GDIB 产品源码和维护文档。游戏物品对象的创建与释放约束见[游戏对象生命周期](../DESIGN.md#游戏对象生命周期)。
- `legacy-placeholders/gdia/` —— 原嵌套目录中的两个历史空文件，仅作归档，不参与构建

## 分析工具（Python，需 objdump）

- `pe.py` / `strings.py` / `annotate.py` / `callers.py` / `direct.py` / `summary.py` / `sigs.py` / `symtab.py`

## 数据

- `engine_exports.txt`、`game_exports.txt` —— 导出符号表（Engine 6.2k / Game 25k）
- `engine_str.json`、`game_str.json` —— 字符串 + 交叉引用索引
- `wp.txt` / `rp.txt` / `sp.txt` —— `PlayerInventoryCtrl` 写属性/读属性/StreamProperties 的反汇编片段

## 会话存档

- `../_restore/` —— 会话恢复记录、游戏存档与 GDIA 数据备份，以及历史调试产物；本地保留，不纳入 Git

## 目标版本

分析资料基于 Grim Dawn v1.3.0.8 (x64)，Steam build 25813250；**当前产品参考基线记录在 [game-version.json](../game-version.json)（v1.3.1.2 x64，Steam build 26655545）**，现行版本已移除 PE 大小/时间戳强阻断，依靠导出修饰名、主虚表初始化求槽与进世界活体自检跨小版本运行，维护流程见 [AGENTS.md](../AGENTS.md) 和 [symbols.md](../docs/symbols.md)。游戏更新后 RVA 会漂移，优先用导出修饰名定位。
