# 游戏内自动化冒烟测试（无需 CU 工具）：
#   启动/附着游戏 → 等注入 → 断言日志关键节点 → 按 F8/ESC → 断言面板开合与暂停 → 截图
#
# 用法：
#   .\tools\e2e_smoke.ps1                 # 没在跑就启动，跑完保持游戏运行
#   .\tools\e2e_smoke.ps1 -NoLaunch       # 只测已经在跑的游戏
#   .\tools\e2e_smoke.ps1 -TimeoutSec 180
#
# 前提：已通过 install_proxy.ps1 安装；角色已进入世界（脚本会等“世界已加载”，主菜单会 SKIP）。
param(
    [switch]$NoLaunch,
    [int]$TimeoutSec = 120,
    [string]$Shot = "$env:TEMP\gdib-e2e.png"
)

$ErrorActionPreference = 'Stop'
$log = Join-Path $env:TEMP 'gdib.log'
$fail = 0

function Info($m) { Write-Host "[e2e] $m" }
function Fail($m) { Write-Host "[e2e] FAIL: $m" -ForegroundColor Red; $script:fail++ }
function Ok($m)   { Write-Host "[e2e] ok: $m" -ForegroundColor Green }

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class E2E {
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
}
'@

function SendKey([byte]$vk) {
    [E2E]::keybd_event($vk, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 80
    [E2E]::keybd_event($vk, 0, 2, [UIntPtr]::Zero)
}

function ReadLog {
    if (-not (Test-Path $log)) { return '' }
    return (Get-Content $log -Raw -ErrorAction SilentlyContinue)
}

function WaitLog([string]$pattern, [int]$seconds) {
    $deadline = (Get-Date).AddSeconds($seconds)
    while ((Get-Date) -lt $deadline) {
        if ((ReadLog) -match $pattern) { return $true }
        Start-Sleep -Milliseconds 300
    }
    return $false
}

function CountLog([string]$pattern) {
    return ([regex]::Matches((ReadLog), $pattern)).Count
}

# 等“新增”一条匹配（避免命中上一次运行留下的日志）
function WaitLogNew([string]$pattern, [int]$seconds) {
    $before = CountLog $pattern
    $deadline = (Get-Date).AddSeconds($seconds)
    while ((Get-Date) -lt $deadline) {
        if ((CountLog $pattern) -gt $before) { return $true }
        Start-Sleep -Milliseconds 300
    }
    return $false
}

# ---------- 1) 游戏进程 ----------
$proc = Get-Process 'Grim Dawn' -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $proc) {
    if ($NoLaunch) { Fail '游戏没在运行（-NoLaunch）'; exit 1 }
    Info '启动 Grim Dawn（Steam）'
    Start-Process 'steam://rungameid/219990'
    $deadline = (Get-Date).AddSeconds(90)
    while ((Get-Date) -lt $deadline) {
        $proc = Get-Process 'Grim Dawn' -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($proc) { break }
        Start-Sleep -Milliseconds 500
    }
    if (-not $proc) { Fail '90 秒内进程没起来'; exit 1 }
}
if ($proc.Path -notmatch '[\\/]x64[\\/]Grim Dawn\.exe$') {
    Fail '请从 Steam 启动 Windows 64 位的 Grim Dawn，再运行冒烟测试。'
    exit 1
}
Info "游戏进程 pid=$($proc.Id)"

# ---------- 2) 注入与符号 ----------
foreach ($marker in @('预检通过', '钩子安装完成', 'OVERLAY ready')) {
    if (WaitLog $marker $TimeoutSec) { Ok $marker } else { Fail "等不到「$marker」" }
}
$text = ReadLog
if ($text -match '预检失败|FATAL') { Fail '日志出现预检失败/FATAL' }

# ---------- 3) 线程模型 ----------
if ($text -match 'THREAD Present=(\d+) Update=(\d+)') {
    $p = $Matches[1]; $u = $Matches[2]
    if ($p -eq $u) { Ok "Present 与 Update 同线程（$p）" }
    else { Info "Present=$p 与 Update=$u 不同线程（输入需要改为队列，见 DESIGN.md）" }
} else {
    Fail '没有 THREAD 行'
}

# ---------- 4) 世界 ----------
if (-not (WaitLog '世界已加载' $TimeoutSec)) {
    Info '角色不在世界中（主菜单/选人）→ 跳过面板开合测试'
    Write-Host "[e2e] 结果：$([int]$fail) 项失败（面板测试 SKIP）"
    exit ([int]($fail -gt 0))
}
Ok '世界已加载'

# ---------- 5) F8 开面板 + 暂停 ----------
[void][E2E]::SetForegroundWindow($proc.MainWindowHandle)
Start-Sleep -Milliseconds 400
if ([E2E]::GetForegroundWindow() -ne $proc.MainWindowHandle) {
    Fail '游戏窗口不是前台（F8 会发给别的窗口）'
}
SendKey 0x77   # F8
if (WaitLogNew '面板打开 → 已暂停游戏时间' 8) { Ok 'F8 打开面板并暂停游戏' } else { Fail 'F8 后面板没有打开/暂停' }

if (WaitLog 'THREAD Present' 1) {
    & (Join-Path $PSScriptRoot 'shot.ps1') $Shot | Write-Host
}

# ---------- 6) ESC 收起 + 恢复 ----------
SendKey 0x1B   # ESC
if (WaitLogNew '面板关闭 → 恢复游戏时间' 8) { Ok 'ESC 收起面板并恢复游戏' } else { Fail 'ESC 后面板没有收起/恢复' }

$proc = Get-Process -Id $proc.Id -ErrorAction SilentlyContinue
if ($proc -and $proc.Responding) { Ok '进程存活且响应' } else { Fail '进程不响应' }

Write-Host "[e2e] 结果：$([int]$fail) 项失败；截图 $Shot"
exit ([int]($fail -gt 0))
