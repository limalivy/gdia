# 核对版本文件和 DLL 预检常量。成功时输出游戏版本号。
$ErrorActionPreference = 'Stop'
$gdiaRoot = Split-Path -Parent $PSScriptRoot
$gdiaVersionFile = Join-Path $gdiaRoot 'game-version.json'
$gdiaVersion = Get-Content -Raw -LiteralPath $gdiaVersionFile | ConvertFrom-Json -AsHashtable

if ($gdiaVersion.gameVersion -isnot [string] -or
    $gdiaVersion.gameVersion -notmatch '^[0-9]+(\.[0-9]+){1,3}$' -or
    $gdiaVersion.architecture -cne 'x64' -or
    [string]$gdiaVersion.steamBuildId -notmatch '^[1-9][0-9]*$') {
    throw 'game-version.json 的游戏版本、架构或 Steam 构建号不合法'
}

$gdiaModules = @('Game.dll', 'Engine.dll')
if ($gdiaVersion.modules -isnot [System.Collections.IDictionary] -or
    $gdiaVersion.modules.Count -ne $gdiaModules.Count) {
    throw 'game-version.json 必须包含 Game.dll 和 Engine.dll 的指纹'
}
$gdiaExpected = @{}
foreach ($gdiaName in $gdiaModules) {
    $gdiaModule = $gdiaVersion.modules[$gdiaName]
    if ($gdiaModule -isnot [System.Collections.IDictionary] -or $gdiaModule.Count -ne 2 -or
        [string]$gdiaModule.size -notmatch '^[1-9][0-9]*$' -or
        $gdiaModule.peTimestamp -notmatch '^0x[0-9A-Fa-f]{8}$') {
        throw "game-version.json 的模块指纹无效 $gdiaName"
    }
    $gdiaKey = '{0}:{1}:{2}' -f $gdiaName, $gdiaModule.size, $gdiaModule.peTimestamp
    $gdiaExpected[$gdiaKey] = $true
}

$gdiaVersionSpec = Get-Content -Raw -LiteralPath (Join-Path $gdiaRoot 'src/game/abi/version_spec.h')
$gdiaBlock = [regex]::Match($gdiaVersionSpec, '(?m)^(?:inline\s+constexpr|const)\s+KnownModule\s+kKnownModules\[\]\s*=\s*\{(?<rows>[\s\S]*?)^\};')
$gdiaVersionComment = '// 已适配版本：{0}（{1}，Steam build {2}）' -f $gdiaVersion.gameVersion,
    $gdiaVersion.architecture, $gdiaVersion.steamBuildId
if (-not $gdiaBlock.Success -or
    -not $gdiaVersionSpec.Substring(0, $gdiaBlock.Index).TrimEnd().EndsWith($gdiaVersionComment, [StringComparison]::Ordinal)) {
    throw 'src/game/abi/version_spec.h 的预检版本注释与 game-version.json 不一致'
}

$gdiaRows = @($gdiaBlock.Groups['rows'].Value -split '\r?\n' | Where-Object { $_.Trim() })
$gdiaSeen = @{}
foreach ($gdiaRow in $gdiaRows) {
    $gdiaFields = [regex]::Match($gdiaRow, '^\s*\{"(?<name>[^"]+)",\s*(?<size>[0-9]+)ULL,\s*(?<stamp>0x[0-9A-Fa-f]{8})u?\},\s*(?://.*)?$')
    if (-not $gdiaFields.Success) { throw "无法校验 kKnownModules 行 $gdiaRow" }
    $gdiaName = $gdiaFields.Groups['name'].Value
    $gdiaKey = '{0}:{1}:{2}' -f $gdiaName, $gdiaFields.Groups['size'].Value, $gdiaFields.Groups['stamp'].Value
    if ($gdiaName -cnotin $gdiaModules -or -not $gdiaExpected.ContainsKey($gdiaKey) -or $gdiaSeen.ContainsKey($gdiaKey)) {
        throw "$gdiaName 的 C++ 预检指纹与 game-version.json 不一致"
    }
    $gdiaSeen[$gdiaKey] = $true
}
if ($gdiaSeen.Count -ne $gdiaExpected.Count) { throw 'kKnownModules 缺少模块指纹' }

$gdiaVersion.gameVersion
