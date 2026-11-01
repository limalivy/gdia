# 编译 GDIA.dll（x64，MinGW-w64）
#   .\build.ps1
param(
    [string]$Compiler = 'C:\ProgramData\mingw64\mingw64\bin\g++.exe',
    [string]$Gcc      = 'C:\ProgramData\mingw64\mingw64\bin\gcc.exe'
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$build = Join-Path $root 'build'
$objDir = Join-Path $root '.build\obj'
New-Item -ItemType Directory -Force -Path $build, $objDir | Out-Null

# ---------- 1) MinHook（C 源码用 gcc 单独编译）
$mhRoot = Join-Path $root '.build\minhook-1.3.3'
if (-not (Test-Path $mhRoot)) { throw "缺少 MinHook 源码：$mhRoot" }
$mhObjs = @()
foreach ($f in 'src/hook.c', 'src/trampoline.c', 'src/buffer.c', 'src/hde/hde32.c', 'src/hde/hde64.c') {
    $o = Join-Path $objDir ((Split-Path $f -Leaf) -replace '\.c$', '.o')
    if (-not (Test-Path $o) -or (Get-Item (Join-Path $mhRoot $f)).LastWriteTime -gt (Get-Item $o).LastWriteTime) {
        Push-Location $mhRoot
        & $Gcc -c -O2 -DNDEBUG -Iinclude -Isrc $f -o $o
        Pop-Location
        if ($LASTEXITCODE -ne 0) { throw "MinHook 编译失败: $f" }
    }
    $mhObjs += $o
}

# ---------- 2) 我们自己的源码 + ImGui
$imgui = Join-Path $root 'third_party\imgui'
$imguiBackends = Join-Path $imgui 'backends'
$sqliteDir = Join-Path $root 'third_party\sqlite'

# SQLite（C 源码，单独用 gcc 编）：只用来存可重建的装备描述缓存
$sqliteObj = Join-Path $objDir 'sqlite3.o'
if (-not (Test-Path $sqliteObj) -or (Get-Item (Join-Path $sqliteDir 'sqlite3.c')).LastWriteTime -gt (Get-Item $sqliteObj).LastWriteTime) {
    & $Gcc -c -O2 -DNDEBUG -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_DEPRECATED `
        -DSQLITE_DQS=0 -DSQLITE_DEFAULT_MEMSTATUS=0 -I$sqliteDir `
        (Join-Path $sqliteDir 'sqlite3.c') -o $sqliteObj
    if ($LASTEXITCODE -ne 0) { throw "SQLite 编译失败" }
}

$sources = @(
    (Join-Path $root 'src\dllmain.cpp'),
    (Join-Path $root 'src\gdia.cpp'),
    (Join-Path $root 'src\overlay.cpp'),
    (Join-Path $root 'src\store.cpp'),
    (Join-Path $root 'src\icons.cpp'),
    (Join-Path $root 'src\arc.cpp'),
    (Join-Path $root 'src\arz.cpp'),
    (Join-Path $imgui 'imgui.cpp'),
    (Join-Path $imgui 'imgui_draw.cpp'),
    (Join-Path $imgui 'imgui_tables.cpp'),
    (Join-Path $imgui 'imgui_widgets.cpp'),
    (Join-Path $imguiBackends 'imgui_impl_dx11.cpp'),
    (Join-Path $imguiBackends 'imgui_impl_win32.cpp')
)

$flags = @(
    '-std=c++17', '-O2', '-DNDEBUG', '-Wall', '-Wno-unused-parameter',
    "-I$imgui", "-I$imguiBackends", "-I$root\.build\minhook-1.3.3\include", "-I$root\src", "-I$sqliteDir"
)

Write-Host "== 编译 GDIA.dll =="
& $Compiler @flags -shared -static -static-libgcc -static-libstdc++ `
    -o (Join-Path $build 'GDIA.dll') @sources @mhObjs $sqliteObj `
    -ld3d11 -ldxgi -ld3dcompiler -lole32 -loleaut32 -luuid -lgdi32 -luser32 -ldwmapi -limm32
if ($LASTEXITCODE -ne 0) { throw "GDIA.dll 编译失败" }

$dll = Get-Item (Join-Path $build 'GDIA.dll')
Write-Host ("GDIA.dll  {0:N0} bytes  {1}" -f $dll.Length, $dll.LastWriteTime)

# ---------- 3) winmm 代理（Steam 启动游戏时由加载器带入，负责加载 GDIA.dll）
# -Wno-attributes：Windows 头里 timeGetTime 等被声明成 dllimport，我们这里要重新定义并导出，
# 编译器会提示「previous dllimport ignored」，是预期行为（导出表已用 objdump 核对过）。
Write-Host "== 编译 winmm 代理 =="
& $Compiler @flags '-Wno-attributes' -shared -static -static-libgcc -static-libstdc++ `
    -o (Join-Path $build 'winmm.dll') (Join-Path $root 'src\proxy\winmm_proxy.cpp')
if ($LASTEXITCODE -ne 0) { throw "winmm.dll 编译失败" }

$proxy = Get-Item (Join-Path $build 'winmm.dll')
Write-Host ("winmm.dll {0:N0} bytes  {1}" -f $proxy.Length, $proxy.LastWriteTime)