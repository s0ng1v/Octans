<#
.SYNOPSIS
    将 AtomGit 仓库的「最新版本」(release_status=latest) 标记切换到指定 tag。

.DESCRIPTION
    AtomGit 的 release_status 不会随发布时间自动滚动，首个 Release 会永久占用 latest 徽标。
    本脚本读取目标 tag 与当前占用 latest 的 tag，保留两者原有名称和描述，
    再把 latest 搬到目标 tag 上，最后回读校验。

.PARAMETER Tag
    要设为最新版本的 tag，例如 v2.1.1。

.PARAMETER Owner
    仓库所属空间，默认 gcw_dkdsv0bD。

.PARAMETER Repo
    仓库名，默认 Octans。

.PARAMETER DryRun
    只打印将要执行的操作，不实际修改。

.EXAMPLE
    $env:ATOMGIT_TOKEN = "<token>"
    pwsh ./scripts/atomgit-set-latest.ps1 -Tag v2.1.1
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Tag,

    [string]$Owner = "gcw_dkdsv0bD",
    [string]$Repo = "Octans",
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"

$token = $env:ATOMGIT_TOKEN
if (-not $token -and -not $DryRun) {
    throw "缺少环境变量 ATOMGIT_TOKEN。请在 AtomGit 账号设置中生成访问令牌（需仓库读写权限）后重试。"
}

$apiBase = "https://api.atomgit.com/api/v5/repos/$Owner/$Repo"

function Get-Release([string]$name) {
    $url = "$apiBase/releases/tags/$name"
    try {
        return Invoke-RestMethod -Uri $url -Method Get -Headers @{ "Accept" = "application/json" }
    } catch {
        throw "获取 Release '$name' 失败：$($_.Exception.Message)"
    }
}

function Get-AllReleases {
    $all = @()
    $page = 1
    while ($true) {
        $url = "$apiBase/releases?per_page=100&page=$page"
        $batch = Invoke-RestMethod -Uri $url -Method Get -Headers @{ "Accept" = "application/json" }
        if (-not $batch) { break }
        $all += $batch
        if ($batch.Count -lt 100) { break }
        $page++
    }
    return $all
}

function Set-ReleaseStatus([string]$name, [string]$status, [string]$body, [string]$releaseName) {
    $url = "$apiBase/releases/${name}?access_token=$token"
    $payload = @{
        name           = $releaseName
        body           = $body
        release_status = $status
    } | ConvertTo-Json -Depth 5

    $bytes = [System.Text.Encoding]::UTF8.GetBytes($payload)
    Invoke-RestMethod -Uri $url -Method Patch `
        -Headers @{ "Content-Type" = "application/json; charset=utf-8"; "Accept" = "application/json" } `
        -Body $bytes | Out-Null
}

Write-Host "仓库: $Owner/$Repo"
Write-Host "目标 tag: $Tag"

$target = Get-Release $Tag
if ($target.release_status -eq "latest") {
    Write-Host "目标 tag '$Tag' 已经是 latest，无需修改。"
    return
}

$all = Get-AllReleases
$currentLatest = $all | Where-Object { $_.release_status -eq "latest" } | Select-Object -First 1

if ($currentLatest) {
    Write-Host "当前占用 latest 的 tag: $($currentLatest.tag_name)"
} else {
    Write-Host "当前没有 tag 占用 latest。"
}

if ($DryRun) {
    if ($currentLatest) {
        Write-Host "[DryRun] 将清除 $($currentLatest.tag_name) 的 latest 标记，并把 $Tag 设为 latest。"
    } else {
        Write-Host "[DryRun] 将把 $Tag 设为 latest。"
    }
    return
}

if ($currentLatest -and $currentLatest.tag_name -ne $Tag) {
    $old = Get-Release $currentLatest.tag_name
    Write-Host "清除 $($old.tag_name) 的 latest 标记..."
    Set-ReleaseStatus -name $old.tag_name -status "" -body $old.body -releaseName $old.name
}

Write-Host "设置 $Tag 为 latest..."
Set-ReleaseStatus -name $Tag -status "latest" -body $target.body -releaseName $target.name

$verifyTarget = Get-Release $Tag
if ($verifyTarget.release_status -ne "latest") {
    throw "校验失败：$Tag 的 release_status 仍为 '$($verifyTarget.release_status)'。"
}

$remaining = Get-AllReleases | Where-Object { $_.release_status -eq "latest" }
if ($remaining.Count -gt 1) {
    throw "校验失败：仍有多个 Release 标记为 latest：$($remaining.tag_name -join ', ')。"
}

Write-Host "完成：$Tag 已设为 latest，其余 Release 无 latest 标记。" -ForegroundColor Green
Write-Host "请刷新 https://atomgit.com/$Owner/$Repo/releases 确认徽标位置。"
