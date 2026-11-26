# 安装 / 卸载 winmm 代理：让 Steam 启动 Grim Dawn 时自动注入 GDIA
#
#   .\tools\install_proxy.ps1            # 安装（写 x64\winmm.dll + %LOCALAPPDATA%\GDIA\GDIA.dll）
#   .\tools\install_proxy.ps1 -Status    # 查看当前状态
#   .\tools\install_proxy.ps1 -Uninstall # 卸载（只删这两个文件，物品数据不动）
param(
    [switch]$Uninstall,
    [switch]$Status,
    [string]$GameDir
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

function Get-SteamRoots {
    $roots = @()
    $p = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
    if ($p) { $roots += ($p -replace '/', '\') }
    foreach ($r in @($roots)) {
        $vdf = Join-Path $r 'steamapps\libraryfolders.vdf'
        if (-not (Test-Path $vdf)) { continue }
        foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) {
            $roots += ($m.Groups[1].Value -replace '\\\\', '\')
        }
    }
    $roots | Select-Object -Unique
}

function Find-GameDir {
    foreach ($r in Get-SteamRoots) {
        $acf = Join-Path $r 'steamapps\appmanifest_219990.acf'
        if (-not (Test-Path $acf)) { continue }
        if ((Get-Content $acf -Raw) -match '"installdir"\s+"([^"]+)"') {
            $d = Join-Path $r ('steamapps\common\' + $Matches[1])
            if (Test-Path $d) { return $d }
        }
    }
    return $null
}

if (-not $GameDir) {
    $GameDir = Find-GameDir
    if (-not $GameDir) { throw '没找到 Grim Dawn 安装目录（可用 -GameDir 手动指定）' }
}

$proxyDst = Join-Path $GameDir 'x64\winmm.dll'
$dllDst = Join-Path $env:LOCALAPPDATA 'GDIA\GDIA.dll'
$proxySrc = Join-Path $root 'build\winmm.dll'
$dllSrc = Join-Path $root 'build\GDIA.dll'

function Show-Status {
    "游戏目录   : $GameDir"
    "代理文件   : $proxyDst  -> " + $(if (Test-Path $proxyDst) { "已安装 $((Get-Item $proxyDst).Length) 字节" } else { '未安装' })
    "GDIA.dll   : $dllDst  -> " + $(if (Test-Path $dllDst) { "已安装 $((Get-Item $dllDst).Length) 字节" } else { '未安装' })
    foreach ($log in @((Join-Path $env:TEMP 'gdia_proxy.log'), (Join-Path $env:TEMP 'gdia.log'))) {
        if (Test-Path $log) {
            "---- $log（末 5 行）----"
            Get-Content $log -Tail 5
        }
    }
}

if ($Status) { Show-Status; return }

if (Get-Process -Name 'grim dawn' -ErrorAction SilentlyContinue) {
    throw '游戏正在运行：先退出游戏（代理文件和 GDIA.dll 都被占用）'
}

if ($Uninstall) {
    Remove-Item $proxyDst -Force -ErrorAction SilentlyContinue
    Remove-Item $dllDst -Force -ErrorAction SilentlyContinue
    '已卸载：删除了 x64\winmm.dll 和 %LOCALAPPDATA%\GDIA\GDIA.dll（物品数据保留）'
    return
}

if (-not (Test-Path $proxySrc)) { throw "找不到 $proxySrc，先跑 .\build.ps1" }
if (-not (Test-Path $dllSrc)) { throw "找不到 $dllSrc，先跑 .\build.ps1" }

New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dllDst) | Out-Null
Copy-Item $proxySrc $proxyDst -Force
Copy-Item $dllSrc $dllDst -Force

Show-Status
''
'安装完成：下次从 Steam 点「开始游戏」就会自动注入（启动后应出现「GDIA 注入成功」提示）。'
