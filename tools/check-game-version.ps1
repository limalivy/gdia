# 核对参考版本文件 game-version.json 的基本合法性。成功时输出游戏版本号。
# 注：Vault-Only 分支已移除预检 PE 文件大小 / 时间戳强阻断（kKnownModules），
# 跨小版本由导出修饰名 + ItemEquipment 主虚表锚点 + GuardedReplica 运行期哨兵保障。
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
    throw 'game-version.json 必须包含 Game.dll 和 Engine.dll 的参考指纹'
}
foreach ($gdiaName in $gdiaModules) {
    $gdiaModule = $gdiaVersion.modules[$gdiaName]
    if ($gdiaModule -isnot [System.Collections.IDictionary] -or $gdiaModule.Count -ne 2 -or
        [string]$gdiaModule.size -notmatch '^[1-9][0-9]*$' -or
        $gdiaModule.peTimestamp -notmatch '^0x[0-9A-Fa-f]{8}$') {
        throw "game-version.json 的模块参考指纹无效 $gdiaName"
    }
}

$gdiaVersion.gameVersion
