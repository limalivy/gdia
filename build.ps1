# 编译 GDIB.dll 与 d3dcompiler_43.dll（x64，MinGW-w64）
#   .\build.ps1
param(
    [string]$Compiler = 'C:\ProgramData\mingw64\mingw64\bin\g++.exe',
    [string]$Gcc      = 'C:\ProgramData\mingw64\mingw64\bin\gcc.exe',
    [switch]$Test,    # 额外编译并运行离线测试
    [switch]$Sandbox  # 额外编译脱离游戏宿主的独立 UI 沙盒（build/gdib_ui_sandbox.exe）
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
$storeSources = @(
    (Join-Path $root 'src\platform\store_codec.cpp'),
    (Join-Path $root 'src\platform\store_backend.cpp'),
    (Join-Path $root 'src\platform\store_vault.cpp'),
    (Join-Path $root 'src\platform\store_desc.cpp')
)
$sources = @(
    (Join-Path $root 'src\app\main.cpp'),
    (Join-Path $root 'src\app\live_panel_host.cpp'),
    (Join-Path $root 'src\game\world_resources.cpp'),
    (Join-Path $root 'src\game\vault_session.cpp'),
    (Join-Path $root 'src\game\item_transfer.cpp'),
    (Join-Path $root 'src\game\desc_refresh.cpp'),
    (Join-Path $root 'src\game\loot_filter_service.cpp'),
    (Join-Path $root 'src\game\hooks.cpp'),
    (Join-Path $root 'src\app\state.cpp'),
    (Join-Path $root 'src\app\frame.cpp'),
    (Join-Path $root 'src\ui\present.cpp'),
    (Join-Path $root 'src\ui\panel.cpp'),
    (Join-Path $root 'src\ui\panel_query.cpp'),
    (Join-Path $root 'src\ui\panel_popups.cpp'),
    (Join-Path $root 'src\ui\ime.cpp'),
    (Join-Path $root 'src\ui\input.cpp'),
    (Join-Path $root 'src\ui\dinput_hook.cpp'),
    (Join-Path $root 'src\ui\toast.cpp'),
    (Join-Path $root 'src\platform\log.cpp'),
    (Join-Path $root 'src\platform\paths.cpp'),
    (Join-Path $root 'src\platform\user_prefs.cpp'),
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
) + $storeSources + $pinyinSources + @($compareSource) + $portSources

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
    (Join-Path $root 'src\game\world_resources.cpp'),
    (Join-Path $root 'src\game\vault_session.cpp'),
    (Join-Path $root 'src\game\item_transfer.cpp'),
    (Join-Path $root 'src\game\desc_refresh.cpp'),
    (Join-Path $root 'src\game\loot_filter_service.cpp'),
    (Join-Path $root 'src\app\frame.cpp')
)
$abiLeak = $bizFiles | Select-String -Pattern 'game::api\(\)|kOff[A-Z]|MsvcSackMap|findSRV'
if ($abiLeak) {
    $abiLeak | ForEach-Object { Write-Host "业务层越界访问底层 ABI：$($_.Path):$($_.LineNumber) $($_.Line.Trim())" }
    throw '业务编排层（game/* 与 frame.cpp）禁止直调 game::api() 或定义裸偏移'
}
$storeDecoupleFiles = @($coreFiles) +
    @(Get-ChildItem (Join-Path $root 'src\ui') -File -Include *.cpp, *.h -Recurse) +
    $bizFiles +
    @((Join-Path $root 'src\platform\store_vault.cpp'))
$storeLeak = $storeDecoupleFiles | Select-String -Pattern 'storeUsesSteam|steam_cloud::|ISteamRemoteStorage|g_steamMode|\bisSteam\s*\('
if ($storeLeak) {
    $storeLeak | ForEach-Object { Write-Host "存储分层越界（禁止感知本地/Steam 分支）：$($_.Path):$($_.LineNumber) $($_.Line.Trim())" }
    throw 'core/ui/game业务层/store_vault 禁止感知本地或 Steam 存储后端'
}

# ---------- 存档单入口门禁（按调用者允许表阻止绕过 vault_session / library 直改存档）
$allSrcFiles = @(Get-ChildItem (Join-Path $root 'src') -File -Include *.cpp, *.h -Recurse)
function Assert-SrcAllowList {
    param(
        [string]$Pattern,
        [string[]]$AllowedRelativePaths,
        [string]$ErrorTitle
    )
    $allowedFull = @($AllowedRelativePaths | ForEach-Object { (Join-Path $root $_).ToLowerInvariant() })
    $hits = @()
    foreach ($f in $allSrcFiles) {
        if ($allowedFull -contains $f.FullName.ToLowerInvariant()) { continue }
        $lines = Get-Content -LiteralPath $f.FullName
        for ($i = 0; $i -lt $lines.Count; $i++) {
            $code = $lines[$i] -replace '//.*$', ''
            if ($code -match $Pattern) {
                $hits += "$($f.FullName):$($i + 1) $($lines[$i].Trim())"
            }
        }
    }
    if ($hits.Count -gt 0) {
        $hits | ForEach-Object { Write-Host "${ErrorTitle}：$_" }
        throw $ErrorTitle
    }
}

Assert-SrcAllowList -Pattern '#\s*include\s*"platform/store_control\.h"' `
    -AllowedRelativePaths @('src\platform\store_vault.cpp', 'src\game\vault_session.cpp') `
    -ErrorTitle '仅 store_vault.cpp 与 vault_session.cpp 允许包含 platform/store_control.h'

Assert-SrcAllowList -Pattern '#\s*include\s*"platform/store_internal\.h"' `
    -AllowedRelativePaths @('src\platform\store_codec.cpp', 'src\platform\store_backend.cpp',
                            'src\platform\store_vault.cpp', 'src\platform\store_desc.cpp') `
    -ErrorTitle '业务与界面层禁止包含 platform/store_internal.h'

Assert-SrcAllowList -Pattern '\b(storeOpenAndLoad|storeOpen|storeInit|storeLoadAll|storeStatus|storeDismissNotice|storeRunRecovery|storeWritable|storeVaultId|storePath|storeImportMessage|storeCanRemove|storeNeedsCheckpoint|storeCheckpointIfNeeded|storeShutdown)\s*\(' `
    -AllowedRelativePaths @('src\platform\store_control.h', 'src\platform\store_vault.cpp', 'src\game\vault_session.cpp') `
    -ErrorTitle '仅 vault_session.cpp 允许调用底层存储控制函数'

Assert-SrcAllowList -Pattern '\b(storeAppend|storeRemove|descFill|descUpsert|descDelete)\s*\(' `
    -AllowedRelativePaths @('src\core\store_port.h', 'src\core\library.cpp',
                            'src\platform\store_vault.cpp', 'src\platform\store_desc.cpp') `
    -ErrorTitle '仅 core/library.cpp 与平台存储实现允许调用单条增删与描述增量接口'

Assert-SrcAllowList -Pattern '\blib::(init|add|remove|markReturned|replaceAll)\s*\(' `
    -AllowedRelativePaths @('src\game\vault_session.cpp') `
    -ErrorTitle '仅 vault_session.cpp 允许直接修改库存（lib::add/remove/markReturned/replaceAll）'

Assert-SrcAllowList -Pattern '\b(descSetTypeResolver|descRebuild|descRebuildStartAsync|descRebuildPoll)\s*\(' `
    -AllowedRelativePaths @('src\core\store_port.h', 'src\platform\store_desc.cpp',
                            'src\game\world_resources.cpp', 'src\game\desc_refresh.cpp') `
    -ErrorTitle '仅 world_resources / desc_refresh 与 store_desc 允许调用描述解析器注册与全量重建接口'

Assert-SrcAllowList -Pattern '#\s*include\s*"platform/(arz|arc)\.h"' `
    -AllowedRelativePaths @('src\platform\arz.cpp', 'src\platform\arc.cpp', 'src\platform\icons.cpp',
                            'src\game\world_resources.cpp',
                            'src\game\ports\stash_port.h', 'src\game\ports\stash_port.cpp') `
    -ErrorTitle 'UI 层与无关业务层禁止直接包含 platform/arz.h 或 platform/arc.h'

$vsSelfLeak = Select-String -LiteralPath (Join-Path $root 'src\game\vault_session.cpp') `
    -Pattern '#\s*include\s*"game/(item_transfer|desc_refresh|loot_filter_service|bridge)\.h"'
if ($vsSelfLeak) {
    $vsSelfLeak | ForEach-Object { Write-Host "vault_session 反向引入兄弟业务模块：$($_.LineNumber) $($_.Line.Trim())" }
    throw 'vault_session.cpp 禁止反向依赖 item_transfer / desc_refresh / loot_filter_service'
}

Assert-SrcAllowList -Pattern '\b(GetPrivateProfile|WritePrivateProfile)[A-Za-z]*\s*\(' `
    -AllowedRelativePaths @('src\platform\user_prefs.cpp') `
    -ErrorTitle '仅 platform/user_prefs.cpp 允许直接读写 panel.ini（Win32 INI API）'

$platformFiles = @(Get-ChildItem (Join-Path $root 'src\platform') -File -Include *.cpp, *.h -Recurse)
$platLeak = $platformFiles | Select-String -Pattern '#\s*include\s*"gdia\.h"'
if ($platLeak) {
    $platLeak | ForEach-Object { Write-Host "platform 层反向引入顶层头：$($_.Path):$($_.LineNumber) $($_.Line.Trim())" }
    throw 'src/platform/ 禁止反向引入顶层 gdia.h'
}

$portFiles = @(Get-ChildItem (Join-Path $root 'src\game\ports') -File -Include *.cpp, *.h -Recurse)
$portLeak = $portFiles | Select-String -Pattern '#\s*include\s*"gdia\.h"'
if ($portLeak) {
    $portLeak | ForEach-Object { Write-Host "game/ports 层反向引入顶层头：$($_.Path):$($_.LineNumber) $($_.Line.Trim())" }
    throw 'src/game/ports/ 禁止反向引入顶层 gdia.h'
}

Assert-SrcAllowList -Pattern '\bvolatile\s+long\b' `
    -AllowedRelativePaths @() `
    -ErrorTitle '禁止使用 volatile long 作为跨线程标志（统一改用 std::atomic）'

$gdiaExternLeak = Select-String -LiteralPath (Join-Path $root 'src\gdia.h') -Pattern '^\s*extern\s+'
if ($gdiaExternLeak) {
    $gdiaExternLeak | ForEach-Object { Write-Host "gdia.h 出现裸 extern 全局：$($_.LineNumber) $($_.Line.Trim())" }
    throw 'src/gdia.h 禁止新增裸 extern 全局变量（统一收口至 app/runtime_state.h）'
}

$uiInternalExternLeak = Select-String -LiteralPath (Join-Path $root 'src\ui\internal.h') -Pattern '^\s*extern\s+'
if ($uiInternalExternLeak) {
    $uiInternalExternLeak | ForEach-Object { Write-Host "ui/internal.h 出现裸 extern 全局：$($_.LineNumber) $($_.Line.Trim())" }
    throw 'src/ui/internal.h 禁止裸 extern 全局变量（统一改用访问器）'
}

# ---------- 面板宿主解耦门禁（确保 panel* 可脱离游戏宿主、零 Win32/D3D11/game/platform 耦合）
$panelQueryFiles = @(
    (Join-Path $root 'src\ui\panel_host.h'),
    (Join-Path $root 'src\ui\panel_query.h'),
    (Join-Path $root 'src\ui\panel_query.cpp')
)
$pqImguiLeak = $panelQueryFiles | Select-String -Pattern '#\s*include\s*[<"]imgui'
if ($pqImguiLeak) {
    $pqImguiLeak | ForEach-Object { Write-Host "面板宿主/查询层越界引入 ImGui：$($_.Path):$($_.LineNumber) $($_.Line.Trim())" }
    throw 'panel_host.h 与 panel_query.{h,cpp} 禁止依赖 ImGui'
}

$panelDecoupledFiles = $panelQueryFiles + @(
    (Join-Path $root 'src\ui\panel_widgets.h'),
    (Join-Path $root 'src\ui\panel_popups.h'),
    (Join-Path $root 'src\ui\panel_popups.cpp'),
    (Join-Path $root 'src\ui\panel.h'),
    (Join-Path $root 'src\ui\panel.cpp')
)
$panelHostLeak = $panelDecoupledFiles | Select-String -Pattern '#\s*include\s*[<"](windows|d3d11|dxgi|gdia\.h|game/|platform/|app/|ui/ime\.h|ui/input_gate\.h)'
if ($panelHostLeak) {
    $panelHostLeak | ForEach-Object { Write-Host "面板层反向依赖宿主/平台/游戏头：$($_.Path):$($_.LineNumber) $($_.Line.Trim())" }
    throw 'panel*.{h,cpp} 必须通过 IPanelHost 解耦，禁止引入 Win32/D3D11/gdia/game/platform/app 头'
}
$panelApiLeak = $panelDecoupledFiles | Select-String -Pattern '\b(GetTickCount64|Imm[A-Z][A-Za-z0-9_]*|descQueryIds|descListTypes|descFetchRows|descLoadLines|descInterruptQuery|descCloseQueryConn|lib::)\b'
if ($panelApiLeak) {
    $panelApiLeak | ForEach-Object { Write-Host "面板层绕过 IPanelHost 直调底层 API：$($_.Path):$($_.LineNumber) $($_.Line.Trim())" }
    throw 'panel*.{h,cpp} 禁止绕过 IPanelHost 直接调用 Win32/IMM/SQLite/lib 接口'
}

$uiFiles = @(Get-ChildItem (Join-Path $root 'src\ui') -File -Include *.cpp, *.h -Recurse)
$uiAppHostLeak = $uiFiles | Select-String -Pattern '#\s*include\s*"app/live_panel_host\.h"'
if ($uiAppHostLeak) {
    $uiAppHostLeak | ForEach-Object { Write-Host "ui 层反向依赖 app/live_panel_host.h：$($_.Path):$($_.LineNumber) $($_.Line.Trim())" }
    throw 'src/ui/ 禁止反向包含 app/live_panel_host.h（避免 ui <-> app 环依赖）'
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
$uiCommonSources = @(
    (Join-Path $root 'src\ui\panel.cpp'),
    (Join-Path $root 'src\ui\panel_query.cpp'),
    (Join-Path $root 'src\ui\panel_popups.cpp'),
    (Join-Path $root 'src\ui\toast.cpp'),
    (Join-Path $root 'src\core\text.cpp'),
    (Join-Path $root 'src\core\query.cpp'),
    (Join-Path $root 'src\core\panel_model.cpp'),
    (Join-Path $root 'src\core\library.cpp'),
    (Join-Path $root 'src\core\loot_filter.cpp'),
    (Join-Path $root 'src\platform\log.cpp'),
    (Join-Path $root 'src\platform\paths.cpp'),
    (Join-Path $root 'src\platform\user_prefs.cpp'),
    (Join-Path $root 'src\platform\steam_cloud.cpp'),
    (Join-Path $imgui 'imgui.cpp'),
    (Join-Path $imgui 'imgui_draw.cpp'),
    (Join-Path $imgui 'imgui_tables.cpp'),
    (Join-Path $imgui 'imgui_widgets.cpp'),
    (Join-Path $imguiBackends 'imgui_impl_dx11.cpp')
) + $storeSources + $pinyinSources + @($compareSource)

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

    Write-Host "== 运行双槽存储引擎离线测试（2 GSV + 4 WAL / 内存+本地+Steam 等价 / 故障注入与升级） =="
    $steamTestExe = Join-Path $build 'gdib_steam_store_tests.exe'
    $steamTestSources = @(
        (Join-Path $root 'tests\steam_store.cpp'),
        (Join-Path $root 'src\core\text.cpp'),
        (Join-Path $root 'src\core\query.cpp')
    ) + $storeSources + $pinyinSources
    & $Compiler @flags -static -static-libgcc -static-libstdc++ -o $steamTestExe @steamTestSources $sqliteObj
    if ($LASTEXITCODE -ne 0) { throw "双槽存储测试编译失败" }
    $testWork = Join-Path $env:TEMP ("gdib-build-test-" + $PID)
    New-Item -ItemType Directory -Force -Path $testWork | Out-Null
    try {
        & $steamTestExe $testWork
        if ($LASTEXITCODE -ne 0) { throw "双槽存储离线测试未通过" }
    } finally {
        Remove-Item -LiteralPath $testWork -Recurse -Force -ErrorAction SilentlyContinue
    }

    Write-Host "== 运行 SQLite 查询等价性与异步落盘离线测试 =="
    $sqlTestExe = Join-Path $build 'gdib_sqlite_query_tests.exe'
    $sqlTestSources = @(
        (Join-Path $root 'tests\sqlite_query_test.cpp'),
        (Join-Path $root 'src\core\text.cpp'),
        (Join-Path $root 'src\core\query.cpp'),
        (Join-Path $root 'src\core\panel_model.cpp')
    ) + $storeSources + $pinyinSources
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

    # 集成测试可访问四个业务/界面实现文件的内部状态，仅编入测试进程。排除 DLL 入口和重复的翻译单元。
    Write-Host "== 运行存档、取回、地面拾取、ImGui 和渲染状态回归 =="
    $included = @('src\app\main.cpp', 'src\game\world_resources.cpp', 'src\game\vault_session.cpp',
                  'src\game\item_transfer.cpp', 'src\game\desc_refresh.cpp', 'src\game\loot_filter_service.cpp',
                  'src\game\hooks.cpp', 'src\ui\present.cpp') | ForEach-Object { Join-Path $root $_ }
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

    Write-Host "== 运行脱离游戏宿主的 UI 模拟自动化测试（10 条用户旅程 + 安全存档副本闭环 + WARP 渲染） =="
    $uiSimSources = @((Join-Path $root 'tests\ui_sim_test.cpp')) + $uiCommonSources
    $uiSimExe = Join-Path $build 'gdib_ui_sim_tests.exe'
    & $Compiler @flags -DIMGUI_ENABLE_TEST_ENGINE -O1 -static -static-libgcc -static-libstdc++ `
        -o $uiSimExe @uiSimSources $sqliteObj `
        -ld3d11 -ldxgi -ld3dcompiler -lole32 -luuid -lgdi32 -luser32 -lshell32
    if ($LASTEXITCODE -ne 0) { throw 'UI 模拟测试编译失败' }
    $uiWork = [System.IO.Directory]::CreateTempSubdirectory('gdib-ui-sim-')
    try {
        & $uiSimExe $uiWork.FullName
        if ($LASTEXITCODE -ne 0) { throw 'UI 模拟测试未通过' }
    } finally {
        if ($uiWork.Parent.FullName -eq [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetTempPath()) -and
            $uiWork.Name.StartsWith('gdib-ui-sim-')) {
            Remove-Item -LiteralPath $uiWork.FullName -Recurse -Force
        }
    }
}

if ($Sandbox) {
    Write-Host "== 编译独立 UI 沙盒（build/gdib_ui_sandbox.exe） =="
    $sandboxSources = @((Join-Path $root 'tools\ui_sandbox.cpp'),
                        (Join-Path $imguiBackends 'imgui_impl_win32.cpp')) + $uiCommonSources
    $sandboxExe = Join-Path $build 'gdib_ui_sandbox.exe'
    & $Compiler @flags -O2 -static -static-libgcc -static-libstdc++ `
        -o $sandboxExe @sandboxSources $sqliteObj `
        -ld3d11 -ldxgi -ld3dcompiler -lole32 -luuid -lgdi32 -luser32 -ldwmapi -lshell32
    if ($LASTEXITCODE -ne 0) { throw '独立 UI 沙盒编译失败' }
    $sb = Get-Item $sandboxExe
    Write-Host ("gdib_ui_sandbox.exe {0:N0} bytes  {1}" -f $sb.Length, $sb.LastWriteTime)
}
