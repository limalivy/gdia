# 编译 GDIB.dll 与 d3dcompiler_43.dll（x64，MinGW-w64）
#   .\build.ps1
param(
    [string]$Compiler = 'C:\ProgramData\mingw64\mingw64\bin\g++.exe',
    [string]$Gcc      = 'C:\ProgramData\mingw64\mingw64\bin\gcc.exe',
    [switch]$Test     # 额外编译并运行离线测试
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

# SQLite（C 源码，单独用 gcc 编）：只用来存可重建的装备描述与查询索引（开启 THREADSAFE=1 支持后台异步落盘与只读查询）
$sqliteObj = Join-Path $objDir 'sqlite3_ts1.o'
if (-not (Test-Path $sqliteObj) -or (Get-Item (Join-Path $sqliteDir 'sqlite3.c')).LastWriteTime -gt (Get-Item $sqliteObj).LastWriteTime) {
    & $Gcc -c -O2 -DNDEBUG -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_DEPRECATED `
        -DSQLITE_DQS=0 -DSQLITE_DEFAULT_MEMSTATUS=0 -I$sqliteDir `
        (Join-Path $sqliteDir 'sqlite3.c') -o $sqliteObj
    if ($LASTEXITCODE -ne 0) { throw "SQLite 编译失败" }
}

$pinyinSources = @((Join-Path $root 'src\core\pinyin.cpp'), (Join-Path $root 'src\core\pinyin_data.cpp'))
$compareSource = Join-Path $root 'src\core\compare.cpp'
$portSources = @(
    (Join-Path $root 'src\game\ports\object_lifecycle.cpp'),
    (Join-Path $root 'src\game\ports\world_port.cpp'),
    (Join-Path $root 'src\game\ports\stash_port.cpp')
)
$sources = @(
    (Join-Path $root 'src\app\main.cpp'),
    (Join-Path $root 'src\game\bridge.cpp'),
    (Join-Path $root 'src\game\hooks.cpp'),
    (Join-Path $root 'src\app\state.cpp'),
    (Join-Path $root 'src\app\frame.cpp'),
    (Join-Path $root 'src\ui\present.cpp'),
    (Join-Path $root 'src\ui\panel.cpp'),
    (Join-Path $root 'src\ui\ime.cpp'),
    (Join-Path $root 'src\ui\input.cpp'),
    (Join-Path $root 'src\ui\toast.cpp'),
    (Join-Path $root 'src\platform\log.cpp'),
    (Join-Path $root 'src\platform\paths.cpp'),
    (Join-Path $root 'src\platform\store.cpp'),
    (Join-Path $root 'src\platform\steam_cloud.cpp'),
    (Join-Path $root 'src\platform\icons.cpp'),
    (Join-Path $root 'src\core\text.cpp'),
    (Join-Path $root 'src\core\query.cpp'),
    (Join-Path $root 'src\core\panel_model.cpp'),
    (Join-Path $root 'src\core\library.cpp'),
    (Join-Path $root 'src\core\loot_filter.cpp'),
    (Join-Path $root 'src\core\session.cpp'),
    (Join-Path $root 'src\game\symbols.cpp'),
    (Join-Path $root 'src\platform\arc.cpp'),
    (Join-Path $root 'src\platform\arz.cpp'),
    (Join-Path $imgui 'imgui.cpp'),
    (Join-Path $imgui 'imgui_draw.cpp'),
    (Join-Path $imgui 'imgui_tables.cpp'),
    (Join-Path $imgui 'imgui_widgets.cpp'),
    (Join-Path $imguiBackends 'imgui_impl_dx11.cpp'),
    (Join-Path $imguiBackends 'imgui_impl_win32.cpp')
) + $pinyinSources + @($compareSource) + $portSources

$gitCommit = 'unknown'
try {
    $sha = (& git -C $root rev-parse --short HEAD 2>$null | Out-String).Trim()
    if ($LASTEXITCODE -eq 0 -and $sha -match '^[0-9a-fA-F]{7,40}$') {
        $gitCommit = $sha
    }
} catch {
    $gitCommit = 'unknown'
}

$flags = @(
    '-std=c++17', '-O2', '-DNDEBUG', '-Wall', '-Wno-unused-parameter',
    "-DGDIB_GIT_COMMIT_RAW=$gitCommit",
    "-I$imgui", "-I$imguiBackends", "-I$root\.build\minhook-1.3.3\include", "-I$root\src", "-I$sqliteDir"
)

# ---------- 架构门禁：core 层必须与平台/UI 无关；业务编排层不得直触底层偏移或 game::api()
$coreFiles = @(Get-ChildItem (Join-Path $root 'src\core') -File -Include *.cpp, *.h -Recurse)
$leak = $coreFiles | Select-String -Pattern '#\s*include\s*[<"](windows|d3d11|dxgi|imgui|sqlite3|MinHook)'
if ($leak) {
    $leak | ForEach-Object { Write-Host "core 越层：$($_.Path):$($_.LineNumber) $($_.Line.Trim())" }
    throw 'core 层禁止依赖平台/UI/游戏头'
}
$bizFiles = @(
    (Join-Path $root 'src\game\bridge.cpp'),
    (Join-Path $root 'src\app\frame.cpp')
)
$abiLeak = $bizFiles | Select-String -Pattern 'game::api\(\)|kOff[A-Z]|MsvcSackMap|findSRV'
if ($abiLeak) {
    $abiLeak | ForEach-Object { Write-Host "业务层越界访问底层 ABI：$($_.Path):$($_.LineNumber) $($_.Line.Trim())" }
    throw '业务编排层（bridge/frame）禁止直调 game::api() 或定义裸偏移'
}

Write-Host "== 编译 GDIB.dll (commit=$gitCommit) =="
& $Compiler @flags -shared -static -static-libgcc -static-libstdc++ `
    -o (Join-Path $build 'GDIB.dll') @sources @mhObjs $sqliteObj `
    -ld3d11 -ldxgi -ld3dcompiler -lole32 -loleaut32 -luuid -lgdi32 -luser32 -ldwmapi -limm32 -lshell32
if ($LASTEXITCODE -ne 0) { throw "GDIB.dll 编译失败" }

$dll = Get-Item (Join-Path $build 'GDIB.dll')
Write-Host ("GDIB.dll  {0:N0} bytes  {1}" -f $dll.Length, $dll.LastWriteTime)

# ---------- 3) d3dcompiler_43 代理（Steam 启动游戏加载 Direct3D11.dll 时带入，负责加载 GDIB.dll）
Write-Host "== 编译 d3dcompiler_43 代理 =="
& $Compiler @flags '-masm=intel' '-Wno-attributes' -shared -static -static-libgcc -static-libstdc++ `
    -o (Join-Path $build 'd3dcompiler_43.dll') (Join-Path $root 'src\proxy\d3dcompiler_43_proxy.cpp')
if ($LASTEXITCODE -ne 0) { throw "d3dcompiler_43.dll 编译失败" }

$proxy = Get-Item (Join-Path $build 'd3dcompiler_43.dll')
Write-Host ("d3dcompiler_43.dll {0:N0} bytes  {1}" -f $proxy.Length, $proxy.LastWriteTime)

# ---------- 4) core 层离线单测（不需要游戏）
if ($Test) {
    Write-Host "== 运行 core 单测 =="
    $testExe = Join-Path $build 'gdib_tests.exe'
    & $Compiler @flags -static -static-libgcc -static-libstdc++ `
        -o $testExe (Join-Path $root 'tests\main.cpp') `
        (Join-Path $root 'src\core\text.cpp') (Join-Path $root 'src\core\query.cpp') `
        (Join-Path $root 'src\core\panel_model.cpp') (Join-Path $root 'src\core\session.cpp') `
        (Join-Path $root 'src\core\library.cpp') (Join-Path $root 'src\core\loot_filter.cpp') @pinyinSources $compareSource
    if ($LASTEXITCODE -ne 0) { throw "单测编译失败" }
    & $testExe
    if ($LASTEXITCODE -ne 0) { throw "单测未通过" }

    Write-Host "== 运行游戏 ABI / Hook / 符号表离线测试 =="
    $abiTestExe = Join-Path $build 'gdib_game_abi_tests.exe'
    & $Compiler @flags -static -static-libgcc -static-libstdc++ `
        -o $abiTestExe (Join-Path $root 'tests\game_abi_test.cpp') `
        (Join-Path $root 'src\game\symbols.cpp') `
        (Join-Path $root 'src\game\ports\object_lifecycle.cpp') `
        (Join-Path $root 'src\game\ports\stash_port.cpp') `
        (Join-Path $root 'src\game\ports\world_port.cpp') `
        (Join-Path $root 'src\app\state.cpp') `
        (Join-Path $root 'src\platform\arz.cpp') `
        (Join-Path $root 'src\platform\arc.cpp') `
        (Join-Path $root 'src\platform\paths.cpp') `
        (Join-Path $root 'src\core\text.cpp') -lshell32
    if ($LASTEXITCODE -ne 0) { throw "游戏 ABI 离线测试编译失败" }
    & $abiTestExe
    if ($LASTEXITCODE -ne 0) { throw "游戏 ABI 离线测试未通过" }

    Write-Host "== 运行符号修饰名与 api.h 签名契约校验（离线） =="
    & (Join-Path $root 'tools\verify-game-abi.ps1') -Offline
    if ($LASTEXITCODE -ne 0) { throw "符号签名契约校验未通过" }

    Write-Host "== 运行 ABI 检查器反例与回归测试 =="
    & python (Join-Path $root 'tests\test_verify_game_abi.py')
    if ($LASTEXITCODE -ne 0) { throw "ABI 检查器反例测试未通过" }

    Write-Host "== 运行离线维护工具和冒烟脚本回归 =="
    & python -B -X utf8 (Join-Path $root 'tests\test_p2_tools.py')
    if ($LASTEXITCODE -ne 0) { throw '维护工具回归未通过' }

    Write-Host "== 运行 Steam 装备库离线测试（基础 + 边界 + GDIA→GDIB 迁移） =="
    $steamTestExe = Join-Path $build 'gdib_steam_store_tests.exe'
    $steamTestSources = @(
        (Join-Path $root 'tests\steam_store.cpp'),
        (Join-Path $root 'src\platform\store.cpp'),
        (Join-Path $root 'src\core\text.cpp'),
        (Join-Path $root 'src\core\query.cpp')
    ) + $pinyinSources
    & $Compiler @flags -static -static-libgcc -static-libstdc++ -o $steamTestExe @steamTestSources $sqliteObj
    if ($LASTEXITCODE -ne 0) { throw "Steam 装备库测试编译失败" }
    $testWork = Join-Path $env:TEMP ("gdib-build-test-" + $PID)
    New-Item -ItemType Directory -Force -Path $testWork | Out-Null
    try {
        & $steamTestExe $testWork
        if ($LASTEXITCODE -ne 0) { throw "Steam 装备库基础测试未通过" }
        & $steamTestExe $testWork --edge
        if ($LASTEXITCODE -ne 0) { throw "Steam 装备库边界测试未通过" }
    } finally {
        Remove-Item -LiteralPath $testWork -Recurse -Force -ErrorAction SilentlyContinue
    }

    Write-Host "== 运行 SQLite 查询等价性与异步落盘离线测试 =="
    $sqlTestExe = Join-Path $build 'gdib_sqlite_query_tests.exe'
    $sqlTestSources = @(
        (Join-Path $root 'tests\sqlite_query_test.cpp'),
        (Join-Path $root 'src\platform\store.cpp'),
        (Join-Path $root 'src\core\text.cpp'),
        (Join-Path $root 'src\core\query.cpp'),
        (Join-Path $root 'src\core\panel_model.cpp')
    ) + $pinyinSources
    & $Compiler @flags -static -static-libgcc -static-libstdc++ -o $sqlTestExe @sqlTestSources $sqliteObj -lpsapi
    if ($LASTEXITCODE -ne 0) { throw "SQLite 查询测试编译失败" }
    $sqlWork = Join-Path $env:TEMP ("gdib-sql-test-" + $PID)
    New-Item -ItemType Directory -Force -Path $sqlWork | Out-Null
    try {
        & $sqlTestExe $sqlWork
        if ($LASTEXITCODE -ne 0) { throw "SQLite 查询等价性测试未通过" }
    } finally {
        Remove-Item -LiteralPath $sqlWork -Recurse -Force -ErrorAction SilentlyContinue
    }

    $v1Baseline = $null
    foreach ($cand in @('v1.3.1.2-bugfix.3', 'v1.3.1.2-bugfix.2', 'origin/main', 'v1.3.1.2')) {
        $sha = (& git -C $root rev-parse --verify "$cand^{commit}" 2>$null)
        if ($LASTEXITCODE -ne 0 -or -not $sha) { continue }
        $scHdr = (& git -C $root show "${sha}:src/platform/steam_cloud.h" 2>$null | Out-String)
        if ($LASTEXITCODE -eq 0 -and $scHdr -match 'bool\s+read\s*\(\s*std::vector<uint8_t>&') {
            $v1Baseline = $cand
            break
        }
    }
    if ($v1Baseline) {
        $objdump = Join-Path (Split-Path -Parent $Compiler) 'objdump.exe'
        & (Join-Path $root 'tools\test_v1_interop.ps1') -Compiler $Compiler -Objdump $objdump -BaselineRef $v1Baseline
        if ($LASTEXITCODE -ne 0) { throw "真实线上 v1 交叉迁移测试未通过" }
    }

    # 集成测试可访问五个实现文件的内部状态，仅编入测试进程。排除 DLL 入口和重复的翻译单元。
    Write-Host "== 运行存档、取回、地面拾取、ImGui 和渲染状态回归 =="
    $included = @('src\app\main.cpp', 'src\game\bridge.cpp', 'src\ui\panel.cpp',
                  'src\game\hooks.cpp', 'src\ui\present.cpp', 'src\platform\store.cpp') | ForEach-Object { Join-Path $root $_ }
    $integrationSources = @($sources | Where-Object { $_ -notin $included }) +
        @((Join-Path $root 'tests\p1_regression.cpp'), (Join-Path $root 'tests\p1_storage.cpp'))
    $integrationExe = Join-Path $build 'gdib_p1_tests.exe'
    & $Compiler @flags -O1 -static -static-libgcc -static-libstdc++ `
        -o $integrationExe @integrationSources @mhObjs $sqliteObj `
        -ld3d11 -ldxgi -ld3dcompiler -lole32 -loleaut32 -luuid -lgdi32 -luser32 -ldwmapi -limm32 -lshell32
    if ($LASTEXITCODE -ne 0) { throw '集成测试编译失败' }
    $work = [System.IO.Directory]::CreateTempSubdirectory('gdib-integration-')
    try {
        & $integrationExe $work.FullName
        if ($LASTEXITCODE -ne 0) { throw '集成测试未通过' }
    } finally {
        if ($work.Parent.FullName -eq [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetTempPath()) -and
            $work.Name.StartsWith('gdib-integration-')) {
            Remove-Item -LiteralPath $work.FullName -Recurse -Force
        }
    }
}
