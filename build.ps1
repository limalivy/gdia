# 编译 GDIB.dll 与 d3dcompiler_43.dll（x64，MinGW-w64）
#   .\build.ps1                             # 默认 Release（无 debug trace，仅保留关键日志）
#   .\build.ps1 -Test                       # Release 编译并运行全部离线测试
#   .\build.ps1 -Configuration Debug        # Debug 构建（启用完整 DBG/TRACE/PERF 日志）
#   .\build.ps1 -Test -Rebuild
param(
    [string]$Compiler = 'C:\ProgramData\mingw64\mingw64\bin\g++.exe',
    [string]$Gcc      = 'C:\ProgramData\mingw64\mingw64\bin\gcc.exe',
    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release',
    [switch]$Test,    # 额外编译并运行离线测试
    [switch]$Sandbox, # 额外编译脱离游戏宿主的独立 UI 沙盒（build/gdib_ui_sandbox.exe）
    [switch]$Rebuild  # 忽略增量编译缓存，强制全量重编
)

$ErrorActionPreference = 'Stop'
$isDebug = ($Configuration -eq 'Debug')
$root = $PSScriptRoot
$build = Join-Path $root 'build'
$objDir = Join-Path $root (".build\obj\" + $Configuration.ToLowerInvariant())
New-Item -ItemType Directory -Force -Path $build, $objDir | Out-Null

$jobs = [Math]::Min(16, [Math]::Max(6, [Environment]::ProcessorCount))

# ---------- 1) MinHook（C 源码用 gcc 单独编译）
$mhRoot = Join-Path $root '.build\minhook-1.3.3'
if (-not (Test-Path $mhRoot)) { throw "缺少 MinHook 源码：$mhRoot" }
$mhObjs = @()
foreach ($f in 'src/hook.c', 'src/trampoline.c', 'src/buffer.c', 'src/hde/hde32.c', 'src/hde/hde64.c') {
    $o = Join-Path $objDir ((Split-Path $f -Leaf) -replace '\.c$', '.o')
    if ($Rebuild -or -not (Test-Path $o) -or (Get-Item (Join-Path $mhRoot $f)).LastWriteTimeUtc -gt (Get-Item $o).LastWriteTimeUtc) {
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
if ($Rebuild -or -not (Test-Path $sqliteObj) -or (Get-Item (Join-Path $sqliteDir 'sqlite3.c')).LastWriteTimeUtc -gt (Get-Item $sqliteObj).LastWriteTimeUtc) {
    & $Gcc -c -O2 -DNDEBUG -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_DEPRECATED `
        -DSQLITE_DQS=0 -DSQLITE_DEFAULT_MEMSTATUS=0 -I$sqliteDir `
        (Join-Path $sqliteDir 'sqlite3.c') -o $sqliteObj
    if ($LASTEXITCODE -ne 0) { throw "SQLite 编译失败" }
}

function Get-SourcePaths([string[]]$Names) {
    foreach ($name in $Names) { Join-Path $root "src\$name.cpp" }
}

$memoryQuery = Join-Path $root 'tools\memory_query.cpp'
$searchSources = @(Get-SourcePaths 'core\text','core\query','core\pinyin','core\pinyin_data')
$coreSources = $searchSources + @(Get-SourcePaths 'core\panel_model','core\compare','core\library','core\loot_filter','core\session','core\runtime_state','core\store_messages')
$portSources = @(Get-SourcePaths 'game\ports\object_lifecycle','game\ports\world_port','game\ports\stash_port',
    'game\ports\item_port','game\ports\abi_guard','game\ports\abi_self_test')
$resourceSources = @(Get-SourcePaths 'platform\arz','platform\arc','platform\paths')
$vaultSources = @(Get-SourcePaths 'platform\item_codec','platform\store_codec','platform\store_vault',
    'platform\store_legacy','platform\store_import')
$indexSources = @(Get-SourcePaths 'platform\index\index_db','platform\index\index_query',
    'platform\index\index_write','platform\index\index_rebuild')
$storeSources = $vaultSources + $indexSources + (Get-SourcePaths 'platform\store_backend')
$panelNonImguiSources = @(Get-SourcePaths 'app\panel_reader','ui\panel_query')
$panelImguiSources = @(Get-SourcePaths 'ui\panel','ui\panel_banners','ui\panel_filters','ui\panel_widgets','ui\panel_popups','ui\panel_comparison','ui\toast')
$panelSources = $panelNonImguiSources + $panelImguiSources
$bizFiles = @(Get-SourcePaths 'game\world_resources','game\vault_session','game\item_transfer','game\desc_refresh','game\loot_filter_service','app\frame')
$gameSources = $portSources + $bizFiles + @(Get-SourcePaths 'app\live_panel_host','game\hooks','game\symbols',
    'ui\present','ui\ime','ui\input','ui\dinput_hook','platform\icons','platform\arz','platform\arc')
$imguiSources = @(
    (Join-Path $imgui 'imgui.cpp'),
    (Join-Path $imgui 'imgui_draw.cpp'),
    (Join-Path $imgui 'imgui_tables.cpp'),
    (Join-Path $imgui 'imgui_widgets.cpp'),
    (Join-Path $imguiBackends 'imgui_impl_dx11.cpp')
)
# 仅直接依赖 ImGui 的源码在 ui-test 中需启用 -DIMGUI_ENABLE_TEST_ENGINE；其余 27 个非 ImGui 源码直接复用 gdib 对象
$uiImguiSources = $panelImguiSources + $imguiSources
$uiSharedNonImguiSources = $panelNonImguiSources + $coreSources + $storeSources +
    @(Get-SourcePaths 'platform\log','platform\paths','platform\user_prefs','platform\steam_cloud')
$uiCommonSources = $uiSharedNonImguiSources + $uiImguiSources
$win32Backend = Join-Path $imguiBackends 'imgui_impl_win32.cpp'
$sources = $uiCommonSources + $gameSources + @((Join-Path $root 'src\app\main.cpp'), $win32Backend)

$gitCommit = 'unknown'
try {
    $sha = (& git -C $root rev-parse --short HEAD 2>$null | Out-String).Trim()
    if ($LASTEXITCODE -eq 0 -and $sha -match '^[0-9a-fA-F]{7,40}$') {
        $gitCommit = $sha
    }
} catch {
    $gitCommit = 'unknown'
}

$commonFlags = @(
    '-std=c++17', '-Wall', '-Wno-unused-parameter',
    "-DGDIB_GIT_COMMIT_RAW=$gitCommit",
    "-DGDIB_DEBUG_TRACE=$(if ($isDebug) { 1 } else { 0 })",
    "-I$imgui", "-I$imguiBackends", "-I$root\.build\minhook-1.3.3\include", "-I$root\src", "-I$sqliteDir"
)
if ($isDebug) {
    $commonFlags += '-g'
} else {
    $commonFlags += '-DNDEBUG'
}
$flags = $commonFlags + @('-O2')
$testCompileFlags = @('-O1')

# ---------- 架构门禁（单次读盘缓存全部 src/ 文件，零重复磁盘 IO）
$allSrcFiles = @(Get-ChildItem (Join-Path $root 'src') -File -Include *.cpp, *.h -Recurse)
$srcRawCache = @{}
$srcCodeCache = @{}
foreach ($f in $allSrcFiles) {
    $key = $f.FullName.ToLowerInvariant()
    $lines = [IO.File]::ReadAllLines($f.FullName)
    $srcRawCache[$key] = $lines
    $codeLines = [string[]]::new($lines.Length)
    for ($i = 0; $i -lt $lines.Length; $i++) {
        $codeLines[$i] = $lines[$i] -replace '//.*$', ''
    }
    $srcCodeCache[$key] = $codeLines
}

function Find-CachedMatches([string[]]$Paths, [string]$Pattern, [bool]$StripComments = $false) {
    $hits = [System.Collections.Generic.List[string]]::new()
    $rx = [regex]::new($Pattern, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
    foreach ($p in $Paths) {
        $key = $p.ToLowerInvariant()
        $raw = $srcRawCache[$key]
        if ($null -eq $raw) {
            $raw = [IO.File]::ReadAllLines($p)
        }
        $scan = if ($StripComments -and $null -ne $srcCodeCache[$key]) { $srcCodeCache[$key] } else { $raw }
        for ($i = 0; $i -lt $scan.Length; $i++) {
            $line = if ($StripComments -and $null -eq $srcCodeCache[$key]) { $scan[$i] -replace '//.*$', '' } else { $scan[$i] }
            if ($rx.IsMatch($line)) {
                $hits.Add("${p}:$($i + 1) $($raw[$i].Trim())")
            }
        }
    }
    return $hits
}

$corePrefix = (Join-Path $root 'src\core\').ToLowerInvariant()
$gamePrefix = (Join-Path $root 'src\game\').ToLowerInvariant()
$portPrefix = (Join-Path $root 'src\game\ports\').ToLowerInvariant()
$uiPrefix = (Join-Path $root 'src\ui\').ToLowerInvariant()
$platformPrefix = (Join-Path $root 'src\platform\').ToLowerInvariant()

$coreFilePaths = @($allSrcFiles | Where-Object { $_.FullName.ToLowerInvariant().StartsWith($corePrefix) } | ForEach-Object { $_.FullName })
$gameFilePaths = @($allSrcFiles | Where-Object { $_.FullName.ToLowerInvariant().StartsWith($gamePrefix) } | ForEach-Object { $_.FullName })
$portFilePaths = @($allSrcFiles | Where-Object { $_.FullName.ToLowerInvariant().StartsWith($portPrefix) } | ForEach-Object { $_.FullName })
$uiFilePaths = @($allSrcFiles | Where-Object { $_.FullName.ToLowerInvariant().StartsWith($uiPrefix) } | ForEach-Object { $_.FullName })
$platformFilePaths = @($allSrcFiles | Where-Object { $_.FullName.ToLowerInvariant().StartsWith($platformPrefix) } | ForEach-Object { $_.FullName })

$leak = Find-CachedMatches $coreFilePaths '#\s*include\s*[<"](windows|d3d11|dxgi|imgui|sqlite3|MinHook|platform/|ui/|game/|app/)'
if ($leak.Count -gt 0) {
    $leak | ForEach-Object { Write-Host "core 越层：$_" }
    throw 'core 层禁止依赖平台/UI/游戏头'
}
$abiLeak = Find-CachedMatches $bizFiles 'game::api\(\)|kOff[A-Z]|MsvcSackMap|findSRV|game/(?:abi/msvc_abi|symbols|api)\.h|MsvcGameTextVector'
if ($abiLeak.Count -gt 0) {
    $abiLeak | ForEach-Object { Write-Host "业务层越界访问底层 ABI：$_" }
    throw '业务编排层（game/* 与 frame.cpp）禁止直调 game::api() 或定义裸偏移'
}
if ((Find-CachedMatches $gameFilePaths '#\s*include\s*"(ui|app)/').Count -gt 0 -or
    (Find-CachedMatches $portFilePaths '#\s*include\s*"app/').Count -gt 0 -or
    (Find-CachedMatches $indexSources 'store_internal\.h|g_vault\b').Count -gt 0) {
    throw '游戏逻辑禁止依赖 UI/app，游戏接口禁止依赖 app，检索库禁止读取主档内部状态'
}
$storeDecouplePaths = $coreFilePaths + $uiFilePaths + $bizFiles + $vaultSources + $indexSources
$storeLeak = Find-CachedMatches $storeDecouplePaths 'storeUsesSteam|steam_cloud::|ISteamRemoteStorage|g_steamMode|\bisSteam\s*\('
if ($storeLeak.Count -gt 0) {
    $storeLeak | ForEach-Object { Write-Host "存储分层越界（禁止感知本地/Steam 分支）：$_" }
    throw 'core/ui/game业务层/store_vault 禁止感知本地或 Steam 存储后端'
}

# 提示编号集中登记，文案留在各展示模块。
$codeRx = [regex]::new('\b[EW]\d{3}\b')
$errorCodesPath = (Join-Path $root 'src\core\error_codes.h').ToLowerInvariant()
$registeredSet = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
foreach ($line in $srcRawCache[$errorCodesPath]) {
    foreach ($m in $codeRx.Matches($line)) { [void]$registeredSet.Add($m.Value) }
}
$unregisteredSet = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
foreach ($f in $allSrcFiles) {
    foreach ($line in $srcRawCache[$f.FullName.ToLowerInvariant()]) {
        foreach ($m in $codeRx.Matches($line)) {
            if (-not $registeredSet.Contains($m.Value)) { [void]$unregisteredSet.Add($m.Value) }
        }
    }
}
if ($unregisteredSet.Count -gt 0) {
    $unregSorted = @($unregisteredSet | Sort-Object)
    throw "请在 core/error_codes.h 登记新增提示编号 $unregSorted"
}

function Assert-SrcAllowList {
    param(
        [string]$Pattern,
        [string[]]$AllowedRelativePaths,
        [string]$ErrorTitle
    )
    $allowedSet = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($rel in $AllowedRelativePaths) { [void]$allowedSet.Add((Join-Path $root $rel)) }
    $rx = [regex]::new($Pattern, [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
    $hits = [System.Collections.Generic.List[string]]::new()
    foreach ($f in $allSrcFiles) {
        if ($allowedSet.Contains($f.FullName)) { continue }
        $key = $f.FullName.ToLowerInvariant()
        $raw = $srcRawCache[$key]
        $code = $srcCodeCache[$key]
        for ($i = 0; $i -lt $code.Length; $i++) {
            if ($rx.IsMatch($code[$i])) {
                $hits.Add("$($f.FullName):$($i + 1) $($raw[$i].Trim())")
            }
        }
    }
    if ($hits.Count -gt 0) {
        $hits | ForEach-Object { Write-Host "${ErrorTitle}：$_" }
        throw $ErrorTitle
    }
}

Assert-SrcAllowList -Pattern '#\s*include\s*"platform/store_control\.h"' -ErrorTitle '仅 store_vault.cpp 与 vault_session.cpp 允许包含 platform/store_control.h' -AllowedRelativePaths @('src\platform\store_vault.cpp', 'src\game\vault_session.cpp')

Assert-SrcAllowList -Pattern '#\s*include\s*"platform/store_internal\.h"' -ErrorTitle '业务与界面层禁止包含 platform/store_internal.h' -AllowedRelativePaths @('src\platform\store_codec.cpp', 'src\platform\store_backend.cpp',
                            'src\platform\store_vault.cpp', 'src\platform\store_legacy.cpp', 'src\platform\store_import.cpp')

Assert-SrcAllowList -Pattern '\b(storeOpenAndLoad|storeOpen|storeInit|storeLoadAll|storeStatus|storeDismissNotice|storeRunRecovery|storeWritable|storeVaultId|storePath|storeCanRemove|storeNeedsCheckpoint|storeCheckpointIfNeeded|storeShutdown)\s*\(' -ErrorTitle '仅 vault_session.cpp 允许调用底层存储控制函数' -AllowedRelativePaths @('src\platform\store_control.h', 'src\platform\store_vault.cpp', 'src\game\vault_session.cpp')

Assert-SrcAllowList -Pattern '\b(storeAppend|storeRemove|descFill|descUpsert|descDelete)\s*\(' -ErrorTitle '仅 core/library.cpp 与平台存储实现允许调用单条增删与描述增量接口' -AllowedRelativePaths @('src\core\store_port.h', 'src\core\library.cpp',
                            'src\platform\store_vault.cpp', 'src\platform\index\index_write.cpp')

Assert-SrcAllowList -Pattern '\blib::(init|add|remove|markReturned|replaceAll)\s*\(' -ErrorTitle '仅 vault_session.cpp 允许直接修改库存（lib::add/remove/markReturned/replaceAll）' -AllowedRelativePaths @('src\game\vault_session.cpp')

Assert-SrcAllowList -Pattern '\b(descSetTypeResolver|descRebuild|descRebuildStartAsync|descRebuildPoll)\s*\(' -ErrorTitle '仅 world_resources / desc_refresh 与检索库允许调用描述解析器注册与全量重建接口' -AllowedRelativePaths @('src\core\store_port.h', 'src\platform\index\index_db.cpp', 'src\platform\index\index_rebuild.cpp',
                            'src\game\world_resources.cpp', 'src\game\desc_refresh.cpp')

Assert-SrcAllowList -Pattern '#\s*include\s*"platform/(arz|arc)\.h"' -ErrorTitle 'UI 层与无关业务层禁止直接包含 platform/arz.h 或 platform/arc.h' -AllowedRelativePaths @('src\platform\arz.cpp', 'src\platform\arc.cpp', 'src\platform\icons.cpp',
                            'src\game\world_resources.cpp',
                            'src\game\ports\abi_self_test.cpp', 'src\game\ports\item_port.cpp')

$vsSelfLeak = Find-CachedMatches @((Join-Path $root 'src\game\vault_session.cpp')) '#\s*include\s*"game/(item_transfer|desc_refresh|loot_filter_service|bridge)\.h"'
if ($vsSelfLeak.Count -gt 0) {
    $vsSelfLeak | ForEach-Object { Write-Host "vault_session 反向引入兄弟业务模块：$_" }
    throw 'vault_session.cpp 禁止反向依赖 item_transfer / desc_refresh / loot_filter_service'
}

Assert-SrcAllowList -Pattern '\b(GetPrivateProfile|WritePrivateProfile)[A-Za-z]*\s*\(' -ErrorTitle '仅 platform/user_prefs.cpp 允许直接读写 panel.ini（Win32 INI API）' -AllowedRelativePaths @('src\platform\user_prefs.cpp')

$platLeak = Find-CachedMatches $platformFilePaths '#\s*include\s*"gdia\.h"'
if ($platLeak.Count -gt 0) {
    $platLeak | ForEach-Object { Write-Host "platform 层反向引入顶层头：$_" }
    throw 'src/platform/ 禁止反向引入顶层 gdia.h'
}

$portLeak = Find-CachedMatches $portFilePaths '#\s*include\s*"gdia\.h"'
if ($portLeak.Count -gt 0) {
    $portLeak | ForEach-Object { Write-Host "game/ports 层反向引入顶层头：$_" }
    throw 'src/game/ports/ 禁止反向引入顶层 gdia.h'
}

Assert-SrcAllowList -Pattern '\bvolatile\s+long\b' -ErrorTitle '禁止使用 volatile long 作为跨线程标志（统一改用 std::atomic）' -AllowedRelativePaths @()

$gdiaExternLeak = Find-CachedMatches @((Join-Path $root 'src\gdia.h')) '^\s*extern\s+'
if ($gdiaExternLeak.Count -gt 0) {
    $gdiaExternLeak | ForEach-Object { Write-Host "gdia.h 出现裸 extern 全局：$_" }
    throw 'src/gdia.h 禁止新增裸 extern 全局变量（统一收口至 core/runtime_state.h）'
}

$uiInternalExternLeak = Find-CachedMatches @((Join-Path $root 'src\ui\internal.h')) '^\s*extern\s+'
if ($uiInternalExternLeak.Count -gt 0) {
    $uiInternalExternLeak | ForEach-Object { Write-Host "ui/internal.h 出现裸 extern 全局：$_" }
    throw 'src/ui/internal.h 禁止裸 extern 全局变量（统一改用访问器）'
}

# ---------- 面板宿主解耦门禁（确保 panel* 可脱离游戏宿主、零 Win32/D3D11/game/platform 耦合）
$panelQueryFiles = @(
    (Join-Path $root 'src\ui\panel_host.h'),
    (Join-Path $root 'src\ui\panel_query.h'),
    (Join-Path $root 'src\ui\panel_query.cpp')
)
$pqImguiLeak = Find-CachedMatches $panelQueryFiles '#\s*include\s*[<"]imgui'
if ($pqImguiLeak.Count -gt 0) {
    $pqImguiLeak | ForEach-Object { Write-Host "面板宿主/查询层越界引入 ImGui：$_" }
    throw 'panel_host.h 与 panel_query.{h,cpp} 禁止依赖 ImGui'
}

$panelDecoupledPaths = @($uiFilePaths | Where-Object { [IO.Path]::GetFileName($_) -like 'panel*' })
$panelHostLeak = Find-CachedMatches $panelDecoupledPaths '#\s*include\s*[<"](windows|d3d11|dxgi|gdia\.h|game/|platform/|app/|core/store_port|ui/ime\.h|ui/input_gate\.h)'
if ($panelHostLeak.Count -gt 0) {
    $panelHostLeak | ForEach-Object { Write-Host "面板层反向依赖宿主/平台/游戏头：$_" }
    throw 'panel*.{h,cpp} 必须通过 IPanelHost 解耦，禁止引入 Win32/D3D11/gdia/game/platform/app 头'
}
$panelApiLeak = Find-CachedMatches $panelDecoupledPaths '\b(GetTickCount64|Imm[A-Z][A-Za-z0-9_]*|descQueryIds|descListTypes|descFetchRows|descLoadLines|descInterruptQuery|descCloseQueryConn|lib::)\b'
if ($panelApiLeak.Count -gt 0) {
    $panelApiLeak | ForEach-Object { Write-Host "面板层绕过 IPanelHost 直调底层 API：$_" }
    throw 'panel*.{h,cpp} 禁止绕过 IPanelHost 直接调用 Win32/IMM/SQLite/lib 接口'
}

$uiAppHostLeak = Find-CachedMatches $uiFilePaths '#\s*include\s*"app/'
if ($uiAppHostLeak.Count -gt 0) {
    $uiAppHostLeak | ForEach-Object { Write-Host "ui 层反向依赖 app/：$_" }
    throw 'src/ui/ 禁止反向包含 app/*（避免 ui <-> app 环依赖）'
}

# ---------- 3) 统一增量并行编译引擎（GCC -MMD -MF 精确头文件依赖 + 参数指纹）
function Get-ObjectPath([string]$File, [string]$Flavor = 'gdib') {
    $name = [IO.Path]::GetRelativePath($root, $File) -replace '[\\/]', '_'
    return Join-Path $objDir "$Flavor-$name.o"
}

function Get-Objects([string[]]$Files, [string]$Flavor = 'gdib') {
    foreach ($file in $Files) { Get-ObjectPath $file $Flavor }
}

function Build-CompileBatch([hashtable[]]$Tasks) {
    # 去重同一 (Flavor, File)，防止重复编译同一目标
    $seen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
    $uniqueTasks = [System.Collections.Generic.List[hashtable]]::new()
    foreach ($t in $Tasks) {
        $objPath = Get-ObjectPath $t.File $t.Flavor
        if ($seen.Add($objPath)) {
            $t.ObjectPath = $objPath
            $uniqueTasks.Add($t)
        }
    }

    $results = $uniqueTasks | ForEach-Object -ThrottleLimit $jobs -Parallel {
        $task = $_
        $src = $task.File
        $target = $task.ObjectPath
        $depFile = [IO.Path]::ChangeExtension($target, '.d')
        $sigFile = [IO.Path]::ChangeExtension($target, '.flags')
        $compileFlags = @($using:commonFlags) + @($task.ExtraFlags)
        $sig = "$using:Compiler`n" + ($compileFlags -join "`n")

        $upToDate = $false
        if (-not $using:Rebuild -and
            [IO.File]::Exists($target) -and
            [IO.File]::Exists($depFile) -and
            [IO.File]::Exists($sigFile)) {
            if ([IO.File]::ReadAllText($sigFile) -eq $sig) {
                $objTime = [IO.File]::GetLastWriteTimeUtc($target)
                if ([IO.File]::GetLastWriteTimeUtc($src) -le $objTime) {
                    $depText = [IO.File]::ReadAllText($depFile)
                    $colonIdx = $depText.IndexOf('.o:')
                    if ($colonIdx -ge 0) {
                        $body = $depText.Substring($colonIdx + 3)
                        $body = $body -replace '\\\r?\n', ' '
                        $body = $body -replace '\\ ', ([string][char]1)
                        $deps = $body -split '\s+'
                        $allFresh = $true
                        foreach ($rawDep in $deps) {
                            if ([string]::IsNullOrWhiteSpace($rawDep)) { continue }
                            $depPath = $rawDep.Replace([char]1, ' ')
                            if (-not [IO.Path]::IsPathRooted($depPath)) {
                                $depPath = Join-Path $using:root $depPath
                            }
                            if (-not [IO.File]::Exists($depPath) -or
                                [IO.File]::GetLastWriteTimeUtc($depPath) -gt $objTime) {
                                $allFresh = $false
                                break
                            }
                        }
                        if ($allFresh) { $upToDate = $true }
                    }
                }
            }
        }

        if ($upToDate) {
            return [PSCustomObject]@{ Ok = $true; Rebuilt = $false; File = $src; Output = '' }
        }

        $outLines = & $using:Compiler @compileFlags -MMD -MF $depFile -c $src -o $target 2>&1
        $code = $LASTEXITCODE
        if ($code -eq 0) {
            [IO.File]::WriteAllText($sigFile, $sig)
            return [PSCustomObject]@{ Ok = $true; Rebuilt = $true; File = $src; Output = ($outLines -join "`n") }
        }
        Remove-Item -LiteralPath $target, $sigFile -Force -ErrorAction SilentlyContinue
        return [PSCustomObject]@{ Ok = $false; Rebuilt = $true; File = $src; Output = ($outLines -join "`n") }
    }

    $failed = @($results | Where-Object { -not $_.Ok })
    foreach ($r in $results) {
        if (-not [string]::IsNullOrWhiteSpace($r.Output)) { Write-Host $r.Output }
    }
    if ($failed.Count -gt 0) {
        throw "编译失败：$($failed[0].File)"
    }
    $rebuiltCount = @($results | Where-Object { $_.Rebuilt }).Count
    $cachedCount = $results.Count - $rebuiltCount
    Write-Host ("编译汇总：重编 {0} / 缓存命中 {1}（并发度 {2}）" -f $rebuiltCount, $cachedCount, $jobs)
}

function Invoke-LinkBatch([hashtable[]]$Tasks) {
    $results = $Tasks | ForEach-Object -ThrottleLimit $jobs -Parallel {
        $task = $_
        $outPath = $task.Output
        $sigFile = Join-Path $using:objDir ("link-" + [IO.Path]::GetFileName($outPath) + ".flags")
        $sig = "$using:Compiler`n" + ($task.Args -join "`n")

        $upToDate = $false
        if (-not $using:Rebuild -and [IO.File]::Exists($outPath) -and [IO.File]::Exists($sigFile)) {
            if ([IO.File]::ReadAllText($sigFile) -eq $sig) {
                $outTime = [IO.File]::GetLastWriteTimeUtc($outPath)
                $allFresh = $true
                foreach ($inFile in $task.Inputs) {
                    if (-not [IO.File]::Exists($inFile) -or
                        [IO.File]::GetLastWriteTimeUtc($inFile) -gt $outTime) {
                        $allFresh = $false
                        break
                    }
                }
                if ($allFresh) { $upToDate = $true }
            }
        }

        if ($upToDate) {
            return [PSCustomObject]@{ Ok = $true; Relinked = $false; Name = $task.Name; Output = '' }
        }

        $outLines = & $using:Compiler @($task.Args) 2>&1
        $code = $LASTEXITCODE
        if ($code -eq 0) {
            [IO.File]::WriteAllText($sigFile, $sig)
            return [PSCustomObject]@{ Ok = $true; Relinked = $true; Name = $task.Name; Output = ($outLines -join "`n") }
        }
        Remove-Item -LiteralPath $sigFile -Force -ErrorAction SilentlyContinue
        return [PSCustomObject]@{ Ok = $false; Relinked = $true; Name = $task.Name; Output = ($outLines -join "`n") }
    }

    $failed = @($results | Where-Object { -not $_.Ok })
    foreach ($r in $results) {
        if (-not [string]::IsNullOrWhiteSpace($r.Output)) { Write-Host $r.Output }
    }
    if ($failed.Count -gt 0) {
        throw "$($failed[0].Name) 链接失败"
    }
}

# ---------- 4) 一次性收集所有需编译目标并并行编译
$compileTasks = [System.Collections.Generic.List[hashtable]]::new()
foreach ($f in $sources) {
    $compileTasks.Add(@{ File = $f; Flavor = 'gdib'; ExtraFlags = @('-O2') })
}
$proxySrc = Join-Path $root 'src\proxy\d3dcompiler_43_proxy.cpp'
$compileTasks.Add(@{ File = $proxySrc; Flavor = 'proxy'; ExtraFlags = @('-O2', '-masm=intel', '-Wno-attributes') })

$testCppFiles = @(
    $memoryQuery,
    (Join-Path $root 'tests\main.cpp'),
    (Join-Path $root 'tests\game_abi_test.cpp'),
    (Join-Path $root 'tests\steam_store.cpp'),
    (Join-Path $root 'tests\sqlite_query_test.cpp'),
    (Join-Path $root 'tests\item_transfer_test.cpp'),
    (Join-Path $root 'tests\p1_regression.cpp'),
    (Join-Path $root 'tests\p1_storage.cpp')
)
$uiSimTestSrc = Join-Path $root 'tests\ui_sim_test.cpp'
$sandboxSrc = Join-Path $root 'tools\ui_sandbox.cpp'

if ($Test) {
    foreach ($f in $testCppFiles) {
        $compileTasks.Add(@{ File = $f; Flavor = 'test'; ExtraFlags = $testCompileFlags })
    }
    foreach ($f in ($uiImguiSources + @($uiSimTestSrc))) {
        $compileTasks.Add(@{ File = $f; Flavor = 'ui-test'; ExtraFlags = @('-DIMGUI_ENABLE_TEST_ENGINE', '-O1') })
    }
}
if ($Sandbox) {
    $compileTasks.Add(@{ File = $memoryQuery; Flavor = 'test'; ExtraFlags = $testCompileFlags })
    $compileTasks.Add(@{ File = $sandboxSrc; Flavor = 'sandbox'; ExtraFlags = @('-O2') })
}

Write-Host "== 编译目标文件 (config=$Configuration, commit=$gitCommit) =="
Build-CompileBatch $compileTasks.ToArray()

# ---------- 5) 并行链接全部产出的 DLL 与测试/沙盒可执行文件
$dllPath = Join-Path $build 'GDIB.dll'
$proxyPath = Join-Path $build 'd3dcompiler_43.dll'
$dllObjects = @(Get-Objects $sources 'gdib')
$proxyObj = Get-ObjectPath $proxySrc 'proxy'

$linkTasks = [System.Collections.Generic.List[hashtable]]::new()
$linkTasks.Add(@{
    Name   = 'GDIB.dll'
    Output = $dllPath
    Inputs = @($dllObjects + $mhObjs + @($sqliteObj))
    Args   = @($flags + @('-shared', '-static', '-static-libgcc', '-static-libstdc++', '-o', $dllPath) +
               $dllObjects + $mhObjs + @($sqliteObj,
               '-ld3d11', '-ldxgi', '-ld3dcompiler', '-lole32', '-loleaut32', '-luuid',
               '-lgdi32', '-luser32', '-ldwmapi', '-limm32', '-lshell32'))
})
$linkTasks.Add(@{
    Name   = 'd3dcompiler_43.dll'
    Output = $proxyPath
    Inputs = @($proxyObj)
    Args   = @($flags + @('-shared', '-static', '-static-libgcc', '-static-libstdc++', '-o', $proxyPath, $proxyObj))
})

$testExe = Join-Path $build 'gdib_tests.exe'
$abiTestExe = Join-Path $build 'gdib_game_abi_tests.exe'
$steamTestExe = Join-Path $build 'gdib_steam_store_tests.exe'
$sqlTestExe = Join-Path $build 'gdib_sqlite_query_tests.exe'
$transferExe = Join-Path $build 'gdib_item_transfer_tests.exe'
$integrationExe = Join-Path $build 'gdib_p1_tests.exe'
$uiSimExe = Join-Path $build 'gdib_ui_sim_tests.exe'
$sandboxExe = Join-Path $build 'gdib_ui_sandbox.exe'

$memoryQueryObj = Get-ObjectPath $memoryQuery 'test'

if ($Test) {
    $coreTestObjs = @((Get-ObjectPath (Join-Path $root 'tests\main.cpp') 'test'), $memoryQueryObj) + @(Get-Objects $coreSources 'gdib')
    $linkTasks.Add(@{
        Name   = 'core 单测'
        Output = $testExe
        Inputs = $coreTestObjs
        Args   = @($commonFlags + @('-O1', '-static', '-static-libgcc', '-static-libstdc++', '-o', $testExe) + $coreTestObjs)
    })

    $abiTestObjs = @((Get-ObjectPath (Join-Path $root 'tests\game_abi_test.cpp') 'test')) +
        @(Get-Objects ($portSources + $resourceSources + (Get-SourcePaths 'game\symbols','core\runtime_state','core\text')) 'gdib')
    $linkTasks.Add(@{
        Name   = '游戏 ABI 离线测试'
        Output = $abiTestExe
        Inputs = $abiTestObjs
        Args   = @($commonFlags + @('-O1', '-static', '-static-libgcc', '-static-libstdc++', '-o', $abiTestExe) + $abiTestObjs + @('-lshell32'))
    })

    $steamTestObjs = @((Get-ObjectPath (Join-Path $root 'tests\steam_store.cpp') 'test')) +
        @(Get-Objects ($storeSources + $searchSources + (Get-SourcePaths 'core\store_messages')) 'gdib') + @($sqliteObj)
    $linkTasks.Add(@{
        Name   = '双槽存储测试'
        Output = $steamTestExe
        Inputs = $steamTestObjs
        Args   = @($commonFlags + @('-O1', '-static', '-static-libgcc', '-static-libstdc++', '-o', $steamTestExe) + $steamTestObjs)
    })

    $sqlTestObjs = @($memoryQueryObj, (Get-ObjectPath (Join-Path $root 'tests\sqlite_query_test.cpp') 'test')) +
        @(Get-Objects ($storeSources + $searchSources + (Get-SourcePaths 'core\panel_model')) 'gdib') + @($sqliteObj)
    $linkTasks.Add(@{
        Name   = 'SQLite 查询测试'
        Output = $sqlTestExe
        Inputs = $sqlTestObjs
        Args   = @($commonFlags + @('-O1', '-static', '-static-libgcc', '-static-libstdc++', '-o', $sqlTestExe) + $sqlTestObjs + @('-lpsapi'))
    })

    $transferObjs = @((Get-ObjectPath (Join-Path $root 'tests\item_transfer_test.cpp') 'test')) +
        @(Get-Objects (Get-SourcePaths 'game\item_transfer','core\library','core\text','core\runtime_state') 'gdib')
    $linkTasks.Add(@{
        Name   = '装备流转测试'
        Output = $transferExe
        Inputs = $transferObjs
        Args   = @($commonFlags + @('-O1', '-static', '-static-libgcc', '-static-libstdc++', '-o', $transferExe) + $transferObjs)
    })

    # 跳过 DLL 入口及集成测试中直接 #include 编译的实现
    $included = @('src\app\main.cpp', 'src\game\hooks.cpp', 'src\ui\present.cpp') |
        ForEach-Object { Join-Path $root $_ }
    $integrationObjs = @(Get-Objects ($sources | Where-Object { $_ -notin $included }) 'gdib') +
        @((Get-ObjectPath (Join-Path $root 'tests\p1_regression.cpp') 'test'),
          (Get-ObjectPath (Join-Path $root 'tests\p1_storage.cpp') 'test')) + $mhObjs + @($sqliteObj)
    $linkTasks.Add(@{
        Name   = '集成测试'
        Output = $integrationExe
        Inputs = $integrationObjs
        Args   = @($commonFlags + @('-O1', '-static', '-static-libgcc', '-static-libstdc++', '-o', $integrationExe) +
                   $integrationObjs + @('-ld3d11', '-ldxgi', '-ld3dcompiler', '-lole32', '-loleaut32', '-luuid',
                   '-lgdi32', '-luser32', '-ldwmapi', '-limm32', '-lshell32'))
    })

    # ui_sim_tests 仅对 ImGui 相关 13 个目标使用 ui-test 对象，其余 28 个直接复用 gdib/test 对象
    $uiSimObjs = @(Get-Objects ($uiImguiSources + @($uiSimTestSrc)) 'ui-test') +
        @(Get-Objects $uiSharedNonImguiSources 'gdib') + @($memoryQueryObj, $sqliteObj)
    $linkTasks.Add(@{
        Name   = 'UI 模拟测试'
        Output = $uiSimExe
        Inputs = $uiSimObjs
        Args   = @($commonFlags + @('-DIMGUI_ENABLE_TEST_ENGINE', '-O1', '-static', '-static-libgcc', '-static-libstdc++',
                   '-o', $uiSimExe) + $uiSimObjs + @('-ld3d11', '-ldxgi', '-ld3dcompiler', '-lole32', '-luuid',
                   '-lgdi32', '-luser32', '-lshell32'))
    })
}

if ($Sandbox) {
    $sandboxObjs = @($memoryQueryObj, (Get-ObjectPath $sandboxSrc 'sandbox')) +
        @(Get-Objects ($uiCommonSources + @($win32Backend)) 'gdib') + @($sqliteObj)
    $linkTasks.Add(@{
        Name   = '独立 UI 沙盒'
        Output = $sandboxExe
        Inputs = $sandboxObjs
        Args   = @($flags + @('-static', '-static-libgcc', '-static-libstdc++', '-o', $sandboxExe) +
                   $sandboxObjs + @('-ld3d11', '-ldxgi', '-ld3dcompiler', '-lole32', '-luuid',
                   '-lgdi32', '-luser32', '-ldwmapi', '-lshell32'))
    })
}

Invoke-LinkBatch $linkTasks.ToArray()

$dll = Get-Item $dllPath
Write-Host ("GDIB.dll  {0:N0} bytes  {1}  [{2}]" -f $dll.Length, $dll.LastWriteTime, $Configuration)
if (-not $isDebug) {
    $dllAscii = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($dllPath))
    foreach ($forbidden in @(
        'DBG FRAME', 'DBG RENDER', 'DBG UI ', 'DBG SQL ', 'DBG ICON ',
        'DBG FILTER ', 'DBG XFER ', 'DBG SELFTEST',
        'TRACE [', 'PERF STARTUP [', 'PERF CAPTURE ', 'PERF STORE ',
        'PERF DESC ', 'PERF REFRESH ', 'PERF UI ', 'PERF INSERT '
    )) {
        if ($dllAscii.Contains($forbidden)) {
            throw "Release 产物 GDIB.dll 意外包含调试/跟踪日志标记：$forbidden"
        }
    }
}
$proxy = Get-Item $proxyPath
Write-Host ("d3dcompiler_43.dll {0:N0} bytes  {1}" -f $proxy.Length, $proxy.LastWriteTime)
if ($Sandbox) {
    $sb = Get-Item $sandboxExe
    Write-Host ("gdib_ui_sandbox.exe {0:N0} bytes  {1}" -f $sb.Length, $sb.LastWriteTime)
}

# ---------- 6) 并行执行全部 10 项离线测试套件（独立临时目录、零交叉干扰、按固定顺序输出）
if ($Test) {
    $suites = @(
        @{ Order = 0; Title = 'core 单测'; FailMsg = '单测未通过'; Kind = 'exe'; Exe = $testExe; TempPrefix = '' },
        @{ Order = 1; Title = '游戏 ABI / Hook / 符号表离线测试'; FailMsg = '游戏 ABI 离线测试未通过'; Kind = 'exe'; Exe = $abiTestExe; TempPrefix = '' },
        @{ Order = 2; Title = '符号修饰名与 api.h 签名契约校验（离线）'; FailMsg = '符号签名契约校验未通过'; Kind = 'pwsh'; Script = (Join-Path $root 'tools\verify-game-abi.ps1'); Args = @('-Offline') },
        @{ Order = 3; Title = 'ABI 检查器反例与回归测试'; FailMsg = 'ABI 检查器反例测试未通过'; Kind = 'python'; Args = @((Join-Path $root 'tests\test_verify_game_abi.py')) },
        @{ Order = 4; Title = '离线维护工具和冒烟脚本回归'; FailMsg = '维护工具回归未通过'; Kind = 'python'; Args = @('-B', '-X', 'utf8', (Join-Path $root 'tests\test_p2_tools.py')) },
        @{ Order = 5; Title = '双槽存储引擎离线测试（2 GSV + 4 WAL / 内存+本地+Steam 等价 / 故障注入与升级）'; FailMsg = '双槽存储离线测试未通过'; Kind = 'exe'; Exe = $steamTestExe; TempPrefix = 'gdib-steam-test-' },
        @{ Order = 6; Title = 'SQLite 查询等价性与异步落盘离线测试'; FailMsg = 'SQLite 查询等价性测试未通过'; Kind = 'exe'; Exe = $sqlTestExe; TempPrefix = 'gdib-sql-test-' },
        @{ Order = 7; Title = '独立装备流转测试（内存存档、模拟游戏，无钩子和绘制）'; FailMsg = '装备流转测试未通过'; Kind = 'exe'; Exe = $transferExe; TempPrefix = '' },
        @{ Order = 8; Title = '存档、取回、地面拾取、ImGui 和渲染状态回归'; FailMsg = '集成测试未通过'; Kind = 'exe'; Exe = $integrationExe; TempPrefix = 'gdib-integration-' },
        @{ Order = 9; Title = '脱离游戏宿主的 UI 模拟自动化测试（10 条用户旅程 + 安全存档副本闭环 + WARP 渲染）'; FailMsg = 'UI 模拟测试未通过'; Kind = 'exe'; Exe = $uiSimExe; TempPrefix = 'gdib-ui-sim-' }
    )

    $testSw = [System.Diagnostics.Stopwatch]::StartNew()
    $suiteResults = $suites | ForEach-Object -ThrottleLimit $jobs -Parallel {
        $s = $_
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        $tempDir = $null
        $lines = @()
        $code = 0
        try {
            if ($s.Kind -eq 'exe') {
                if ($s.TempPrefix) {
                    $tempDir = [System.IO.Directory]::CreateTempSubdirectory($s.TempPrefix)
                    $lines = & $s.Exe $tempDir.FullName 2>&1
                } else {
                    $lines = & $s.Exe 2>&1
                }
                $code = $LASTEXITCODE
            } elseif ($s.Kind -eq 'pwsh') {
                $lines = & pwsh -NoProfile -File $s.Script @($s.Args) 2>&1
                $code = $LASTEXITCODE
            } elseif ($s.Kind -eq 'python') {
                $lines = & python @($s.Args) 2>&1
                $code = $LASTEXITCODE
            }
        } finally {
            if ($null -ne $tempDir) {
                $parent = [IO.Path]::TrimEndingDirectorySeparator($tempDir.Parent.FullName)
                $sysTemp = [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetTempPath())
                if ($parent -eq $sysTemp -and $tempDir.Name.StartsWith($s.TempPrefix)) {
                    Remove-Item -LiteralPath $tempDir.FullName -Recurse -Force -ErrorAction SilentlyContinue
                }
            }
        }
        $sw.Stop()
        [PSCustomObject]@{
            Order   = $s.Order
            Title   = $s.Title
            FailMsg = $s.FailMsg
            Code    = $code
            Seconds = [math]::Round($sw.Elapsed.TotalSeconds, 2)
            Output  = ($lines -join "`n")
        }
    }
    $testSw.Stop()

    $ordered = $suiteResults | Sort-Object Order
    foreach ($r in $ordered) {
        Write-Host ("== {0} ({1:F2}s) ==" -f $r.Title, $r.Seconds)
        if (-not [string]::IsNullOrWhiteSpace($r.Output)) { Write-Host $r.Output }
    }
    $failedSuites = @($ordered | Where-Object { $_.Code -ne 0 })
    if ($failedSuites.Count -gt 0) {
        $names = ($failedSuites | ForEach-Object { $_.Title }) -join '、'
        throw "离线测试未通过（$names）：$($failedSuites[0].FailMsg)"
    }
    Write-Host ("全部 10 项离线测试并行通过（墙钟 {0:F2}s）" -f $testSw.Elapsed.TotalSeconds)
}
