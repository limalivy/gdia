# 安装 / 卸载 d3dcompiler_43 代理：让 Steam 启动 Grim Dawn 时自动注入 GDIB（恐怖黎明装备盒子）
#
#   .\tools\install_proxy.ps1            # 安装（先部署 %LOCALAPPDATA%\GDIB\GDIB.dll，再写 x64\d3dcompiler_43.dll，并清理旧版自家 winmm/psapi）
#   .\tools\install_proxy.ps1 -Status    # 查看当前状态
#   .\tools\install_proxy.ps1 -Uninstall # 卸载（核验代理归属后移除 x64\d3dcompiler_43.dll 和 GDIB.dll，物品数据不动）
[CmdletBinding()]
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

function Get-ProxyOwner([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return '未安装' }
    $raw = [IO.File]::ReadAllBytes($Path)
    $ascii = [Text.Encoding]::ASCII.GetString($raw)
    if ($ascii.Contains('GDIB_D3DCOMPILER43_PROXY_V1')) { return 'GDIB' }
    if ($ascii.Contains('GDIB_PSAPI_PROXY_V1')) { return '旧版 GDIB(psapi)' }
    if ($ascii.Contains('GDIB_WINMM_PROXY_V1')) { return '旧版 GDIB(winmm)' }
    # D02：旧版 GDIA 代理无显式签名，必须同时命中多项强特征（含宽串日志名与代理诊断文案），
    # 单一字符串（如第三方插件仅提及 GDIA.dll）严禁判为自家旧版，避免误删第三方文件。
    $utf16 = [Text.Encoding]::Unicode.GetString($raw)
    $hasGdiaLog = $ascii.Contains('gdia_proxy.log') -or $utf16.Contains('gdia_proxy.log')
    $hasGdiaEnv = $ascii.Contains('GDIA_DLL') -or $utf16.Contains('GDIA_DLL')
    $hasGdiaMsg = $ascii.Contains('[proxy] GDIA.dll not found') -or $ascii.Contains('[proxy] LoadLibrary')
    if ($hasGdiaLog -and $hasGdiaEnv -and $hasGdiaMsg) { return '旧版 GDIA' }
    if ($hasGdiaLog -or $ascii.Contains('GDIA.dll') -or $utf16.Contains('GDIA.dll')) {
        return '未知/第三方（疑似提及旧版 GDIA）'
    }
    return '未知/第三方'
}

if (-not $GameDir) {
    $GameDir = Find-GameDir
    if (-not $GameDir) { throw '没找到 Grim Dawn 安装目录（可用 -GameDir 手动指定）' }
}

$proxyDst = Join-Path $GameDir 'x64\d3dcompiler_43.dll'
$legacyProxies = @(
    (Join-Path $GameDir 'x64\winmm.dll'),
    (Join-Path $GameDir 'x64\psapi.dll')
)
$dllDst = Join-Path $env:LOCALAPPDATA 'GDIB\GDIB.dll'
$legacyDll = Join-Path $env:LOCALAPPDATA 'GDIA\GDIA.dll'
$proxySrc = Join-Path $root 'build\d3dcompiler_43.dll'
$dllSrc = Join-Path $root 'build\GDIB.dll'

function Show-Status {
    $owner = Get-ProxyOwner $proxyDst
    "游戏目录   : $GameDir"
    "代理文件   : $proxyDst  -> " + $(if (Test-Path $proxyDst) { "已安装 $((Get-Item $proxyDst).Length) 字节（归属：$owner）" } else { '未安装' })
    "GDIB.dll   : $dllDst  -> " + $(if (Test-Path $dllDst) { "已安装 $((Get-Item $dllDst).Length) 字节" } else { '未安装' })
    foreach ($lp in $legacyProxies) {
        if (Test-Path $lp) {
            $lpOwner = Get-ProxyOwner $lp
            if ($lpOwner -in @('旧版 GDIB(winmm)', '旧版 GDIB(psapi)', '旧版 GDIA')) {
                "旧版代理   : $lp（归属：$lpOwner，重新安装时将自动清理）"
            }
        }
    }
    if (Test-Path $legacyDll) {
        "旧版残留   : $legacyDll（可手动删除该旧 DLL；%LOCALAPPDATA%\GDIA 存档目录会自动只读迁移，请勿误删）"
    }
    foreach ($log in @((Join-Path $env:TEMP 'gdib_proxy.log'), (Join-Path $env:TEMP 'gdib.log'))) {
        if (Test-Path $log) {
            "---- $log（末 5 行）----"
            Get-Content $log -Tail 5
        }
    }
}

if ($Status) { Show-Status; return }

if (Get-Process -Name 'grim dawn' -ErrorAction SilentlyContinue) {
    throw '游戏正在运行：先退出游戏（代理文件和 GDIB.dll 都被占用）'
}

if ($Uninstall) {
    $owner = Get-ProxyOwner $proxyDst
    if (Test-Path $proxyDst) {
        if ($owner -eq 'GDIB') {
            Remove-Item -LiteralPath $proxyDst -ErrorAction Stop
        } else {
            Write-Warning "跳过删除 $proxyDst（当前归属：$owner，非 GDIB 代理）"
        }
    }
    foreach ($lp in $legacyProxies) {
        if (Test-Path $lp) {
            $lpOwner = Get-ProxyOwner $lp
            if ($lpOwner -in @('旧版 GDIB(winmm)', '旧版 GDIB(psapi)')) {
                Remove-Item -LiteralPath $lp -ErrorAction Stop
            }
        }
    }
    if (Test-Path -LiteralPath $dllDst -PathType Leaf) { Remove-Item -LiteralPath $dllDst -ErrorAction Stop }
    '已卸载 GDIB，装备数据保留。'
    return
}

if (-not (Test-Path $proxySrc)) { throw "找不到 $proxySrc，先跑 .\build.ps1" }
if (-not (Test-Path $dllSrc)) { throw "找不到 $dllSrc，先跑 .\build.ps1" }
if (-not (Test-Path -LiteralPath (Join-Path $GameDir 'x64\Grim Dawn.exe') -PathType Leaf)) {
    throw '缺少 x64 启动程序，请核对游戏目录'
}
$existingOwner = Get-ProxyOwner $proxyDst
if ($existingOwner -notin @('未安装', 'GDIB')) {
    throw "x64 已安装非 GDIB 或第三方代理（归属：$existingOwner），安装已停止"
}

# 先部署并校验 GDIB.dll，再更新 x64\d3dcompiler_43.dll；写入失败时恢复上一套组合
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dllDst) | Out-Null
$dllBackup = if (Test-Path $dllDst) { "$dllDst.prev.tmp" } else { $null }
$proxyBackup = if (Test-Path $proxyDst) { "$proxyDst.prev.tmp" } else { $null }
$srcDllHash = (Get-FileHash -LiteralPath $dllSrc -Algorithm SHA256).Hash
$srcProxyHash = (Get-FileHash -LiteralPath $proxySrc -Algorithm SHA256).Hash
$dllTouched = $false
$proxyTouched = $false

try {
    if ($dllBackup) { Copy-Item -LiteralPath $dllDst -Destination $dllBackup -Force }
    if ($proxyBackup) { Copy-Item -LiteralPath $proxyDst -Destination $proxyBackup -Force }

    $dllTouched = $true
    Copy-Item -LiteralPath $dllSrc -Destination $dllDst -Force
    if ((Get-FileHash -LiteralPath $dllDst -Algorithm SHA256).Hash -ne $srcDllHash) {
        throw 'GDIB.dll 写入校验失败'
    }

    $proxyTouched = $true
    Copy-Item -LiteralPath $proxySrc -Destination $proxyDst -Force
    if ((Get-FileHash -LiteralPath $proxyDst -Algorithm SHA256).Hash -ne $srcProxyHash) {
        throw 'd3dcompiler_43.dll 写入校验失败'
    }

    if ($dllBackup) { Remove-Item -LiteralPath $dllBackup -Force -ErrorAction SilentlyContinue }
    if ($proxyBackup) { Remove-Item -LiteralPath $proxyBackup -Force -ErrorAction SilentlyContinue }
} catch {
    if ($proxyTouched) {
        try {
            if ($proxyBackup) { Move-Item -LiteralPath $proxyBackup -Destination $proxyDst -Force }
            elseif (Test-Path -LiteralPath $proxyDst -PathType Leaf) { Remove-Item -LiteralPath $proxyDst -Force }
        } catch {
            Write-Warning "回滚 d3dcompiler_43.dll 失败：$($_.Exception.Message)"
        }
    }
    if ($dllTouched) {
        try {
            if ($dllBackup) { Move-Item -LiteralPath $dllBackup -Destination $dllDst -Force }
            elseif (Test-Path -LiteralPath $dllDst -PathType Leaf) { Remove-Item -LiteralPath $dllDst -Force }
        } catch {
            Write-Warning "回滚 GDIB.dll 失败：$($_.Exception.Message)"
        }
    }
    throw
}

# 自动清理旧版自家 winmm.dll / psapi.dll（按目标文件名严格匹配归属，保留所有第三方或归属不确定的文件）
$cleanupWarnings = @()
foreach ($lp in $legacyProxies) {
    if (Test-Path -LiteralPath $lp -PathType Leaf) {
        $lpOwner = Get-ProxyOwner $lp
        $lpName = [IO.Path]::GetFileName($lp).ToLowerInvariant()
        $shouldRemove = ($lpName -eq 'winmm.dll' -and $lpOwner -in @('旧版 GDIB(winmm)', '旧版 GDIA')) -or
                        ($lpName -eq 'psapi.dll' -and $lpOwner -eq '旧版 GDIB(psapi)')
        if ($shouldRemove) {
            try {
                Remove-Item -LiteralPath $lp -ErrorAction Stop
                "已自动清理旧版自家代理：$lp（归属：$lpOwner）"
            } catch {
                $cleanupWarnings += "清理旧版代理 $lp 失败：$($_.Exception.Message)"
            }
        } elseif ($lpOwner -like '*疑似提及旧版 GDIA*') {
            Write-Warning "保留 $lp（归属：$lpOwner，未满足多项强特征，未自动删除）"
        }
    }
}

Show-Status
''
if ($cleanupWarnings.Count -gt 0) {
    foreach ($w in $cleanupWarnings) { Write-Warning $w }
    '安装已部分完成：新版 d3dcompiler_43.dll 与 GDIB.dll 已部署成功，但旧版代理清理失败，请手动删除上述旧文件后启动游戏。'
} else {
    '安装完成：下次从 Steam 点「开始游戏」就会自动注入（启动后应出现「盒子注入成功」提示）。'
}
if (Test-Path $legacyDll) {
    '提示：检测到旧版 %LOCALAPPDATA%\GDIA\GDIA.dll。首次运行 GDIB 迁移完成后可自行删除该旧 DLL。'
}
