# 使用构建产物生成可直接解压安装的 ZIP。成功时输出 ZIP 的绝对路径。
param([switch]$OverlayDiagnostics)
$ErrorActionPreference = 'Stop'
$gdiaRoot = Split-Path -Parent $PSScriptRoot
$gdiaVersion = & (Join-Path $PSScriptRoot 'check-game-version.ps1')
$gdiaBuild = if ($OverlayDiagnostics) { 'build/overlay-diag' } else { 'build' }
$gdiaSuffix = if ($OverlayDiagnostics) { '-overlay-diag.1' } else { '' }
$gdiaPackage = Join-Path $gdiaRoot "$gdiaBuild/GDIB-v$gdiaVersion$gdiaSuffix.zip"
$gdiaFiles = [ordered]@{
    'GDIB.dll'                   = "$gdiaBuild/GDIB.dll"
    'd3dcompiler_43.dll'         = "$gdiaBuild/d3dcompiler_43.dll"
    'README.md'                  = 'README.md'
    'game-version.json'          = 'game-version.json'
    'docs/images/gdia-panel.png' = 'docs/images/gdia-panel.png'
    'docs/images/gdib-helper.png' = 'docs/images/gdib-helper.png'
    'LICENSE'                    = 'LICENSE'
    'licenses/ImGui.txt'         = 'third_party/imgui/LICENSE.txt'
    'licenses/MinHook.txt'       = '.build/minhook-1.3.3/LICENSE.txt'
    'licenses/iagd.txt'          = 'third_party/iagd-LICENSE.txt'
}

foreach ($gdiaSource in $gdiaFiles.Values) {
    if (-not (Test-Path -LiteralPath (Join-Path $gdiaRoot $gdiaSource) -PathType Leaf)) {
        throw "缺少打包文件 $gdiaSource"
    }
}

$gdiaTemporary = "$gdiaPackage.$([guid]::NewGuid()).tmp"
try {
    $gdiaZip = [IO.Compression.ZipFile]::Open($gdiaTemporary, 'Create')
    try {
        foreach ($gdiaEntry in $gdiaFiles.Keys) {
            $gdiaSource = Join-Path $gdiaRoot $gdiaFiles[$gdiaEntry]
            [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($gdiaZip, $gdiaSource, $gdiaEntry, 'Optimal')
        }
    } finally {
        $gdiaZip.Dispose()
    }
    [IO.File]::Move($gdiaTemporary, $gdiaPackage, $true)
} finally {
    [IO.File]::Delete($gdiaTemporary)
}

$gdiaPackage
