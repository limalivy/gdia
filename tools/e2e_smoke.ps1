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
    $proc.Refresh()
    if ($proc.HasExited -or $proc.MainWindowHandle -eq 0 -or
        [E2E]::GetForegroundWindow() -ne $proc.MainWindowHandle) {
        throw '游戏窗口不在前台，终止发送按键'
    }
    [E2E]::keybd_event($vk, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 80
    [E2E]::keybd_event($vk, 0, 2, [UIntPtr]::Zero)
}

function Test-WorldLoaded([string]$Text) {
    $states = [regex]::Matches($Text, '世界已(?:加载|退出) → 面板')
    return $states.Count -gt 0 -and $states[-1].Value.StartsWith('世界已加载')
}

function ReadLog {
    if ($proc.HasExited) { throw '游戏进程已退出' }
    if (-not (Test-Path -LiteralPath $log)) { return '' }
    if ((Get-Item -LiteralPath $log).LastWriteTimeUtc -lt $proc.StartTime.ToUniversalTime()) { return '' }
    $content = [string](Get-Content -LiteralPath $log -Raw -Encoding utf8)
    if (-not $content.Contains("=== GDIB 载入 pid=$($proc.Id) ===")) { return '' }
    return $content
}

function WaitLog([string]$pattern, [int]$seconds) {
    $deadline = (Get-Date).AddSeconds($seconds)
    while ((Get-Date) -lt $deadline) {
        $current = ReadLog
        if ($pattern -eq '世界已加载') {
            if (Test-WorldLoaded $current) { return $true }
        } elseif ($current -match $pattern) { return $true }
        Start-Sleep -Milliseconds 300
    }
    return $false
}

function CountLog([string]$pattern) {
    return ([regex]::Matches((ReadLog), $pattern)).Count
}

# 等“新增”一条匹配（避免命中上一次运行留下的日志）
function Invoke-CheckedKey([byte]$Key, [string]$Pattern, [int]$Seconds) {
    $baseline = ReadLog
    if (-not (Test-WorldLoaded $baseline)) { throw '已离开世界，跳过按键' }
    $before = [regex]::Matches($baseline, $pattern).Count
    SendKey $Key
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
foreach ($marker in @('预检通过', '符号解析完成', '钩子安装完成', 'OVERLAY ready')) {
    if (WaitLog $marker $TimeoutSec) { Ok $marker } else { Fail "等不到「$marker」" }
}
$text = ReadLog
if ($text -match '预检失败|FATAL') { Fail '日志出现预检失败/FATAL' }

# ---------- 3) 线程模型 ----------
if ($text -match 'THREAD Present=(\d+) Update=(\d+) Window=(\d+)') {
    $p = $Matches[1]; $u = $Matches[2]
    if ($p -eq $u -and $p -eq $Matches[3]) { Ok "窗口、呈现与更新同线程（$p）" }
    else { Fail '未通过线程模型检查' }
} else {
    Fail '没有 THREAD 行'
}

if ($fail) { exit 1 }
# ---------- 4) 世界 ----------
if (-not (WaitLog '世界已加载' $TimeoutSec)) {
    Info '角色不在世界中（主菜单/选人）→ 跳过面板开合测试'
    Write-Host "[e2e] 结果：$([int]$fail) 项失败（面板测试 SKIP）"
    exit 2   # 世界尚未载入，交互验证未执行
}
Ok '世界已加载'

# ---------- 5) F8 开面板 + 暂停 ----------
[void][E2E]::SetForegroundWindow($proc.MainWindowHandle)
Start-Sleep -Milliseconds 400
if (-not (Invoke-CheckedKey 0x77 '面板打开 → 已暂停游戏时间' 8)) {
    Fail 'F8 后没有新增暂停记录，终止后续按键'
    exit 1
}
Ok 'F8 打开面板并暂停游戏'

if ([E2E]::GetForegroundWindow() -eq $proc.MainWindowHandle) {
    & (Join-Path $PSScriptRoot 'shot.ps1') $Shot | Write-Host
}

# ---------- 6) ESC 收起 + 恢复 ----------
if (Invoke-CheckedKey 0x1B '面板关闭 → 恢复游戏时间' 8) {
    Ok 'ESC 收起面板并恢复游戏'
} else { Fail 'ESC 后面板没有收起/恢复' }

$proc = Get-Process -Id $proc.Id -ErrorAction SilentlyContinue
if ($proc -and $proc.Responding) { Ok '进程存活且响应' } else { Fail '进程不响应' }

Write-Host "[e2e] 结果：$([int]$fail) 项失败；截图 $Shot"
exit ([int]($fail -gt 0))
