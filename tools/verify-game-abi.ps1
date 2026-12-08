# 核对 GDIB 全部游戏本地符号、Hook 签名、结构体 ABI 契约；
# 本机装有 Grim Dawn 时自动对比实机 x64 DLL（Game.dll / Engine.dll / steam_api64.dll），
# 游戏更新后可一键定位失效 API 与新版本候选替换符号。
param(
    [string]$GameDir = '',
    [switch]$Offline,
    [switch]$RequireGame
)

$ErrorActionPreference = 'Stop'
if ($Offline -and $RequireGame) {
    Write-Error '参数冲突：-Offline 与 -RequireGame 互斥，禁止同时指定'
    exit 2
}

$root = Split-Path -Parent $PSScriptRoot
$script = Join-Path $PSScriptRoot 'verify-game-abi.py'

$py = Get-Command python -ErrorAction SilentlyContinue
if (-not $py) { throw '未找到 python，无法运行 verify-game-abi.py' }

$pyArgs = @($script, '--repo', $root)
if ($GameDir) { $pyArgs += @('--game-dir', $GameDir) }
if ($Offline) { $pyArgs += '--offline' }
if ($RequireGame) { $pyArgs += '--require-game' }

& $py.Source @pyArgs
exit $LASTEXITCODE
