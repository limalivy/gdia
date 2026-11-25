# aigdn 工作区

本目录收存本会话（Grim Dawn 逆向）的全部产出，后续新成果也写在这里。

## 分析报告
- `GD存档逆向报告.md` —— 存档写入机制、统一 hook 点、保存时机、仓库/背包容量与扩容方案（共 11 节）
- `会话纪要-session-1ff38720.md` —— 前一会话 12 轮对话的重建纪要（逐轮结论、三次悬空提议、可接着做的事）

## 可直接跑的脚本
- `hook_save.js` —— Frida：hook `SaveManager::DirectWrite` / `AddJob` / 原子写，感知存档写入
- `hook_stash.js` —— Frida：仓库加页（`GetMaximumSacks` + `AddTransferSack`）、`SetDims` 尺寸观测/放大
- `overlay/` —— D3D11 + ImGui 游戏内绘制 demo（x64 DLL + 注入脚本），`overlay\run.ps1` 可把文字画进游戏画面
- `gdia/` —— **装备助手**：hook `InventorySack::AddItem`，把放进共享仓库最后一页的装备收进本地库（字段化 replica 文件），D3D11+ImGui 面板点「取回」塞回仓库；免管理员注入，捕获/持久化/回填均已实机验证。造出来的游戏对象只创建、**不主动析构**（原因与内存代价见 `gdia/README.md`），这条也是 `AGENTS.md` 的红线

## 分析工具（Python，需 objdump）
- `pe.py` / `strings.py` / `annotate.py` / `callers.py` / `direct.py` / `summary.py` / `sigs.py` / `symtab.py`

## 数据
- `engine_exports.txt`、`game_exports.txt` —— 导出符号表（Engine 6.2k / Game 25k）
- `engine_str.json`、`game_str.json` —— 字符串 + 交叉引用索引
- `wp.txt` / `rp.txt` / `sp.txt` —— `PlayerInventoryCtrl` 写属性/读属性/StreamProperties 的反汇编片段

## 会话存档
- `_restore/` —— 前一会话 `session-1ff38720` 的解码产物：`turns.md`（逐轮问答原文）、`session-1ff38720.jsonl`（完整事件流）、`*-digest.md`（含工具调用）、`decode.js`（DSH 会话 zstd 多帧解码器）

## 目标版本
分析资料基于 Grim Dawn v1.3.0.8 (x64)，Steam build 25813250；**当前产品（`gdia/`）已适配 v1.3.1.2 x64（Steam build 26655545）**，版本指纹与维护流程见 `AGENTS.md` 和 `gdia/docs/symbols.md`。游戏更新后 RVA 会漂移，优先用导出修饰名或特征码重定位。
