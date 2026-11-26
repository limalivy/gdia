# 编译 overlay 与测试宿主（MinGW-w64 x64）
#   .\build.ps1
param(
    [string]$Compiler = 'C:\ProgramData\mingw64\mingw64\bin\g++.exe'
)

$ErrorActionPreference = 'Stop'
if (-not (Test-Path $Compiler)) { throw "找不到编译器: $Compiler" }

$root = $PSScriptRoot
$buildDir = Join-Path $root 'build'
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

$imgui = Join-Path $root 'third_party\imgui'
$imguiBackends = Join-Path $imgui 'backends'

$common = @(
    '-std=c++17', '-O2', '-DNDEBUG', '-Wall', '-Wno-unused-parameter',
    "-I$imgui", "-I$imguiBackends"
)

$dllSources = @(
    (Join-Path $root 'src\overlay.cpp'),
    (Join-Path $imgui 'imgui.cpp'),
    (Join-Path $imgui 'imgui_draw.cpp'),
    (Join-Path $imgui 'imgui_tables.cpp'),
    (Join-Path $imgui 'imgui_widgets.cpp'),
    (Join-Path $imguiBackends 'imgui_impl_dx11.cpp')
)

Write-Host "== 编译 GDOverlay.dll =="
& $Compiler @common -shared -static -static-libgcc -static-libstdc++ `
    -o (Join-Path $buildDir 'GDOverlay.dll') @dllSources `
    -ld3d11 -ldxgi -ld3dcompiler -lole32 -luuid -lgdi32 -luser32
if ($LASTEXITCODE -ne 0) { throw "GDOverlay.dll 编译失败" }

Write-Host "== 编译 testhost.exe =="
& $Compiler @common -o (Join-Path $buildDir 'testhost.exe') (Join-Path $root 'src\testhost.cpp') `
    -ld3d11 -ldxgi -lole32 -luuid -lgdi32 -luser32
if ($LASTEXITCODE -ne 0) { throw "testhost.exe 编译失败" }

Get-ChildItem $buildDir -File | Where-Object { $_.Extension -in '.dll', '.exe' } | ForEach-Object {
    Write-Host ("{0,-16} {1,10:N0} bytes" -f $_.Name, $_.Length)
}
Write-Host "OK"
