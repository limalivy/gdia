param(
    [Parameter(Mandatory)]
    [string]$PackagePath
)

$ErrorActionPreference = 'Stop'
if ($env:GITHUB_EVENT_NAME -ne 'push' -or $env:GITHUB_REF -cne 'refs/heads/main' -or
    $env:GITHUB_REPOSITORY -notmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$' -or
    $env:GITHUB_SHA -notmatch '^[0-9a-f]{40}$' -or -not $env:GH_TOKEN) {
    throw '发布脚本需要 main 的 GitHub Actions push 事件和发布令牌'
}

$gdiaVersion = & (Join-Path $PSScriptRoot 'check-game-version.ps1')
$gdiaBaseTag = "v$gdiaVersion"
$gdiaPackage = Get-Item -LiteralPath $PackagePath
if ($gdiaPackage.PSIsContainer -or $gdiaPackage.Name -cne "GDIA-$gdiaBaseTag.zip") {
    throw "发布输入必须为 GDIA-$gdiaBaseTag.zip"
}

$gdiaRepo = $env:GITHUB_REPOSITORY
$gdiaCommit = $env:GITHUB_SHA
$gdiaTagPattern = [regex]::new('^' + [regex]::Escape($gdiaBaseTag) + '(?:-bugfix\.([1-9][0-9]*))?$')
$gdiaTagJson = gh api --paginate --slurp "repos/$gdiaRepo/tags?per_page=100"
if ($LASTEXITCODE -ne 0) { throw '无法读取 GitHub 标签' }
$gdiaReleaseJson = gh api --paginate --slurp "repos/$gdiaRepo/releases?per_page=100"
if ($LASTEXITCODE -ne 0) { throw '无法读取 GitHub Releases' }

$gdiaTags = @{}
foreach ($gdiaPage in ($gdiaTagJson | ConvertFrom-Json -NoEnumerate)) {
    foreach ($gdiaItem in $gdiaPage) {
        if ($gdiaTagPattern.IsMatch($gdiaItem.name)) { $gdiaTags[$gdiaItem.name] = $gdiaItem.commit.sha }
    }
}
$gdiaReleases = @{}
foreach ($gdiaPage in ($gdiaReleaseJson | ConvertFrom-Json -NoEnumerate)) {
    foreach ($gdiaItem in $gdiaPage) {
        if ($gdiaTagPattern.IsMatch($gdiaItem.tag_name)) { $gdiaReleases[$gdiaItem.tag_name] = $gdiaItem }
    }
}

# 标签先指向本次提交。上传或发布中断时，重跑可以继续使用同一个编号。
$gdiaTag = $null
$gdiaLastRevision = -1L
foreach ($gdiaExistingTag in (@($gdiaTags.Keys) + @($gdiaReleases.Keys) | Sort-Object -Unique)) {
    $gdiaSuffix = $gdiaTagPattern.Match($gdiaExistingTag).Groups[1]
    $gdiaRevision = [long]$gdiaSuffix.Value
    $gdiaLastRevision = [Math]::Max($gdiaLastRevision, $gdiaRevision)
    if ($gdiaTags[$gdiaExistingTag] -eq $gdiaCommit) {
        if ($gdiaTag) { throw "提交 $gdiaCommit 存在多个发布标签" }
        $gdiaTag = $gdiaExistingTag
    }
}
if (-not $gdiaTag) {
    $gdiaTag = $gdiaBaseTag
    if ($gdiaLastRevision -ge 0) { $gdiaTag += "-bugfix.$($gdiaLastRevision + 1)" }
    gh api --method POST --silent "repos/$gdiaRepo/git/refs" -f "ref=refs/tags/$gdiaTag" -f "sha=$gdiaCommit"
    if ($LASTEXITCODE -ne 0) { throw "无法创建发布标签 $gdiaTag" }
}

$gdiaAssetName = "GDIA-$gdiaTag.zip"
$gdiaRelease = $gdiaReleases[$gdiaTag]
if ($gdiaRelease -and -not $gdiaRelease.draft) {
    $gdiaAsset = $gdiaRelease.assets | Where-Object { $_.name -ceq $gdiaAssetName -and $_.state -eq 'uploaded' }
    if (-not $gdiaAsset) { throw "已发布的 $gdiaTag 缺少 $gdiaAssetName" }
    Write-Output "提交 $gdiaCommit 已发布为 $gdiaTag"
    return
}

$gdiaAssetPath = Join-Path $gdiaPackage.DirectoryName $gdiaAssetName
if ($gdiaAssetName -cne $gdiaPackage.Name) {
    Copy-Item -LiteralPath $gdiaPackage.FullName -Destination $gdiaAssetPath -Force
}

if ($gdiaRelease) {
    gh release upload $gdiaTag $gdiaAssetPath --clobber --repo $gdiaRepo
    if ($LASTEXITCODE -ne 0) { throw "无法上传草稿的发布附件 $gdiaAssetName" }
    gh release edit $gdiaTag --draft=false --repo $gdiaRepo
} else {
    $gdiaNotes = "适配 Grim Dawn v$gdiaVersion（Steam x64）。`n`n构建提交 $gdiaCommit"
    gh release create $gdiaTag $gdiaAssetPath --verify-tag --repo $gdiaRepo --title "GDIA $gdiaTag" --notes $gdiaNotes
}
if ($LASTEXITCODE -ne 0) { throw "无法发布 $gdiaTag" }
