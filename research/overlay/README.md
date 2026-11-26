# GDOverlay —— D3D11 + ImGui 游戏内绘制 demo

把 ImGui 画进 D3D11 游戏的画面里，屏幕上固定位置显示一段文字。**目前只做“能显示”这一件事**：不拦输入、不做交互、不支持卸载。

已经在测试宿主（`testhost.exe`，一个纯 D3D11 清屏窗口）上验证通过：

![demo](shots/shot-230207.png)

---

## 快速使用

```powershell
cd G:\workspace\aigdn\gdia\research\overlay

# 1) 启动游戏（Steam 里正常启动 Grim Dawn），进到主菜单或游戏里都行
# 2) 注入
.\run.ps1
```

屏幕左上角出现半透明小面板，上面这段绿字就是 overlay 画出来的：

```
GD Overlay 演示：已经画进游戏里了
ImGui 1.90.9 / D3D11 / 60 FPS / frame N
pid xxxx
```

**想先不启动游戏验证一遍**（会弹一个 800×600 的深色窗口）：

```powershell
.\run.ps1 -TestHost -Snapshot     # 注入 + 截图 + 数亮像素
.\run.ps1 -TestHost               # 只注入
```

`-Snapshot` 会把窗口截图存到 `shots\`，并报告"亮像素"数量和包围盒——用来判断文字是否真的画上去了（测试宿主背景是深色，文字是浅色）。

日志在 `%TEMP%\gdoverlay.log`，注入后 `run.ps1` 会自动回显最后 25 行。

---

## 目录

```
overlay/
├─ src/overlay.cpp        overlay 本体（vtable hook + ImGui 初始化 + 每帧绘制）
├─ src/testhost.cpp       测试宿主：最小 D3D11 窗口，只清屏 + Present
├─ build.ps1              用 MinGW-w64 编译 DLL 和 testhost
├─ run.ps1                注入（远程线程 LoadLibraryW）+ 可选截图验证
├─ build/GDOverlay.dll    编译产物（x64）
├─ third_party/imgui/     ImGui 1.90.9（只用到 core + imgui_impl_dx11）
└─ shots/                 验证截图
```

依赖：MinGW-w64 g++（`C:\ProgramData\mingw64\mingw64\bin\g++.exe`，可用 `build.ps1 -Compiler` 换）、Windows SDK 自带的 `d3d11.dll` / `d3dcompiler_47.dll`。**DLL 是静态链接的**，除系统 DLL 外没有额外依赖。

---

## 原理（三步）

1. **拿 vtable**：起一个隐藏窗口 + 假的 `ID3D11Device`/`IDXGISwapChain`，读出 dxgi 里 swapchain 的 vtable 指针。
2. **改 vtable**：把 `vtable[8]`(Present)、`[13]`(ResizeBuffers)、`[22]`(Present1) 改写成自己的函数。改的是 **dxgi.dll 里那张共享的 vtable 内存**，所以游戏进程里已经创建好的 swapchain 会立刻走到我们的钩子，不需要能提前拦住它创建设备。
3. **在 Present 里画**：第一次 Present 时用**这个 swapchain 自己的 device** 初始化 ImGui（不用猜游戏的 device），建后缓冲 RTV，画完文字再把控制权交还原始 `Present`。ImGui 的 DX11 后端自己会备份/恢复渲染状态（渲染目标、视口、光栅器、混合、深度模板、着色器、输入布局等）。

`ResizeBuffers` 必须一起钩：切分辨率/切全屏时得先释放 RTV，否则 resize 会失败（黑屏或白屏）。

关键点：**不依赖游戏的任何 RVA / 导出名**，只用 dxgi 的 COM 接口布局。这是它和 iagd 那类 hook 最大的区别——游戏怎么更新都影响不到它。

---

## 如果游戏里没显示，按这个顺序查

1. 看 `%TEMP%\gdoverlay.log`：
   - 文件不存在 → DLL 根本没被加载（注入失败，检查是不是 x64 进程、杀软是否拦截）。
   - 有 `hooks installed` 但没有 `first Present -> init` → 钩子没被调用，几乎肯定是**游戏没走 `IDXGISwapChain::Present`**（比如用了别的 swapchain 创建路径，见下一条）。
   - 有 `ImGui ready` 但屏幕没变化 → 后缓冲画完又被游戏覆盖，或游戏另有一套呈现路径。
2. 游戏是不是 DX11：GD 明确是（`Renderer Initialized: direct3d11`）。
3. 万一是别的 swapchain 类（vtable 不同），日志里 `dummy swapchain ... vtable ...` 这个地址可以拿来和游戏里的对比；需要时再补 `IDXGIFactory2::CreateSwapChainForHwnd` 那条创建路径。
4. 独占全屏 / 全屏窗口化都支持；但如果切分辨率后画面变白，说明 `ResizeBuffers` 钩子有问题（本项目已处理，改动后注意回归）。

## 已知限制（都是有意为之，不是 bug）

- **无输入**：没挂 Win32 消息循环，鼠标键盘不生效。要做可交互面板时再接 `imgui_impl_win32` + `WndProc` 子类化。
- **不能卸载**：vtable 改了就回不去；不想要就重启游戏（DLL 不会常驻，重开进程即彻底消失）。
- **只管 swapchain 呈现**：D3D12/Vulkan/OpenGL 游戏、或自己组合送到别处的渲染，这套不适用。
- 文字是 20px 固定大小，4K 下会偏小——`LoadFont()` 里的字号可改。

## 注入方式与风险

`run.ps1` 用标准远程线程注入（`OpenProcess` + `VirtualAllocEx` + `CreateRemoteThread(LoadLibraryW)`）。对 Steam DRM 包装的 exe 而言，**注入运行中的进程**不触碰磁盘文件和 DRM 校验，风险远低于改 exe；但反作弊/反注入严格的游戏可能拦截。GD 没有这类保护，实测正常。

出问题就重启游戏；本项目不写注册表、不装服务、不留后台进程。
