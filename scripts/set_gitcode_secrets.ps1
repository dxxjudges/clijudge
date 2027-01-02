#Requires -Version 5.1
<#
.SYNOPSIS
    用 GitHub CLI（gh）把 GitCode 同步用的 SSH 私钥与 known_hosts 上传到仓库 Secrets。

.DESCRIPTION
    依次执行：
      1. 校验 gh 已安装并已登录（gh auth status）
      2. 读取 SSH 私钥（自动把 CRLF 归一为 LF），上传为 Secret（默认名 GITCODE_SSH_KEY）
      3. 读取 known_hosts 文件（未指定时用 ssh-keyscan gitcode.com 现取），
         上传为 Secret（默认名 GITCODE_KNOWN_HOSTS）
      4. 回显 gh secret list，便于确认

    上传后的这两个 Secret 由 .github/workflows/sync-to-gitcode.yml 使用，
    用于把 GitHub 仓库同步（push）到 gitcode.com:dxxjudges/<repo>。

.PARAMETER Repo
    目标仓库，形如 dxxjudges/clijudge，可一次给多个：
        -Repo dxxjudges/clijudge,dxxjudges/clijudgepp
    省略时取当前目录所在仓库（gh repo view）。

.PARAMETER KeyPath
    SSH 私钥文件路径（OpenSSH 格式，需与 GitCode 侧部署公钥配对）。
    默认：$HOME\.ssh\gitcode_deploy

.PARAMETER KnownHostsPath
    known_hosts 文件路径（内容为 gitcode.com 的 host key 行）。
    省略时自动执行：ssh-keyscan -t rsa,ecdsa,ed25519 gitcode.com

.PARAMETER KeySecretName
    SSH 私钥写入的 Secret 名，默认 GITCODE_SSH_KEY。

.PARAMETER KnownHostsSecretName
    known_hosts 写入的 Secret 名，默认 GITCODE_KNOWN_HOSTS。

.PARAMETER DryRun
    只做校验与预览（不打印私钥内容），不真正上传。

.PARAMETER Help
    显示本帮助。

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\set_gitcode_secrets.ps1 -Help

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\set_gitcode_secrets.ps1 `
        -Repo dxxjudges/clijudge,dxxjudges/clijudgepp `
        -KeyPath $HOME\.ssh\gitcode_deploy `
        -KnownHostsPath .\known_hosts

.EXAMPLE
    # 已生成好的私钥放在默认位置、known_hosts 由 ssh-keyscan 现取
    powershell -ExecutionPolicy Bypass -File scripts\set_gitcode_secrets.ps1 -Repo dxxjudges/clijudge
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [string[]]$Repo,

    [string]$KeyPath = (Join-Path $HOME '.ssh\gitcode_deploy'),

    [string]$KnownHostsPath,

    [string]$KeySecretName = 'GITCODE_SSH_KEY',

    [string]$KnownHostsSecretName = 'GITCODE_KNOWN_HOSTS',

    [switch]$DryRun,

    [switch]$Help
)

$ErrorActionPreference = 'Stop'

function Show-Usage {
    Write-Host ''
    Write-Host 'GitCode 同步密钥上传脚本（基于 GitHub CLI）' -ForegroundColor Cyan
    Write-Host ''
    Write-Host '用法：'
    Write-Host '  powershell -ExecutionPolicy Bypass -File scripts\set_gitcode_secrets.ps1 [参数]'
    Write-Host ''
    Write-Host '必填：'
    Write-Host '  -KeyPath <路径>            SSH 私钥文件（默认 $HOME\.ssh\gitcode_deploy）'
    Write-Host ''
    Write-Host '常用参数：'
    Write-Host '  -Repo <owner/name[,..]>   目标仓库，省略则取当前目录所在仓库'
    Write-Host '  -KnownHostsPath <路径>    known_hosts 文件，省略则 ssh-keyscan gitcode.com'
    Write-Host '  -KeySecretName <名称>     私钥 Secret 名（默认 GITCODE_SSH_KEY）'
    Write-Host '  -KnownHostsSecretName <名称>  known_hosts Secret 名（默认 GITCODE_KNOWN_HOSTS）'
    Write-Host '  -DryRun                   只预览不上传'
    Write-Host '  -Help                     显示本帮助'
    Write-Host ''
    Write-Host '示例：'
    Write-Host '  # 两个仓库一次性配置（私钥 + 自动抓取 known_hosts）'
    Write-Host '  ... -Repo dxxjudges/clijudge,dxxjudges/clijudgepp -KeyPath $HOME\.ssh\gitcode_deploy'
    Write-Host ''
    Write-Host '  # 私钥与 known_hosts 都从文件读取'
    Write-Host '  ... -Repo dxxjudges/clijudge -KeyPath .\gitcode_deploy -KnownHostsPath .\known_hosts'
    Write-Host ''
    Write-Host '前置条件：'
    Write-Host '  1. 已安装 GitHub CLI（gh）并执行过 gh auth login'
    Write-Host '  2. 私钥对应的公钥已作为「部署公钥」配置到 GitCode 仓库，且具备写权限'
    Write-Host ''
}

function Get-SecretValueFromFile {
    param([string]$Path, [string]$Label)
    if (-not (Test-Path -LiteralPath $Path)) {
        throw "$Label 文件不存在：$Path"
    }
    $text = [IO.File]::ReadAllText((Resolve-Path -LiteralPath $Path))
    $text = $text.Replace("`r`n", "`n").Replace("`r", "`n").TrimEnd("`n")
    if ([string]::IsNullOrWhiteSpace($text)) {
        throw "$Label 文件内容为空：$Path"
    }
    return $text
}

function Set-RepoSecret {
    param([string]$TargetRepo, [string]$Name, [string]$Value)

    Write-Host "  → 上传 Secret $Name 到 $TargetRepo ..." -NoNewline
    $tempFile = Join-Path ([IO.Path]::GetTempPath()) ("ghsecret_" + [Guid]::NewGuid().ToString('N') + ".txt")
    try {
        [IO.File]::WriteAllText($tempFile, $Value + "`n", (New-Object System.Text.UTF8Encoding($false)))
        $output = Get-Content -LiteralPath $tempFile -Raw | gh secret set $Name --repo $TargetRepo 2>&1
        if ($LASTEXITCODE -ne 0) {
            Write-Host ' 失败' -ForegroundColor Red
            throw "gh secret set $Name --repo $TargetRepo 失败：$output"
        }
        Write-Host ' 完成' -ForegroundColor Green
    } finally {
        if (Test-Path -LiteralPath $tempFile) { Remove-Item -LiteralPath $tempFile -Force }
    }
}

if ($Help -or ($PSBoundParameters.Count -eq 0 -and -not $Repo)) {
    Show-Usage
    exit 0
}

# ── 0. 环境检查 ─────────────────────────────────────────────
if (-not (Get-Command gh -ErrorAction SilentlyContinue)) {
    throw '未找到 gh 命令。请先安装 GitHub CLI：https://cli.github.com/ 并执行 gh auth login'
}

gh auth status *> $null
if ($LASTEXITCODE -ne 0) {
    throw 'gh 尚未登录。请先执行：gh auth login'
}

# ── 1. 目标仓库 ─────────────────────────────────────────────
$targets = @()
if ($Repo) {
    foreach ($item in $Repo) {
        foreach ($piece in ($item -split ',')) {
            $p = $piece.Trim()
            if ($p) { $targets += $p }
        }
    }
} else {
    $detected = (gh repo view --json nameWithOwner -q .nameWithOwner 2>$null)
    if ($LASTEXITCODE -ne 0 -or [string]::IsNullOrWhiteSpace($detected)) {
        throw '当前目录不是 GitHub 仓库，请用 -Repo owner/name 指定目标仓库'
    }
    $targets += $detected.Trim()
}
foreach ($t in $targets) {
    if ($t -notmatch '^[^/\s]+/[^/\s]+$') {
        throw "仓库格式错误：$t（应为 owner/name）"
    }
}

# ── 2. 读取密钥材料 ─────────────────────────────────────────
$keyValue = Get-SecretValueFromFile -Path $KeyPath -Label 'SSH 私钥'
if ($keyValue -notmatch 'PRIVATE KEY') {
    throw "文件不像是 OpenSSH 私钥（未找到 PRIVATE KEY 标记）：$KeyPath"
}

$knownHostsValue = $null
if ($KnownHostsPath) {
    $knownHostsValue = Get-SecretValueFromFile -Path $KnownHostsPath -Label 'known_hosts'
} else {
    if (-not (Get-Command ssh-keyscan -ErrorAction SilentlyContinue)) {
        throw '未找到 ssh-keyscan，请用 -KnownHostsPath 指定 known_hosts 文件'
    }
    Write-Host '未指定 -KnownHostsPath，正在用 ssh-keyscan 抓取 gitcode.com 主机公钥 ...'
    $scanned = ssh-keyscan -t rsa,ecdsa,ed25519 gitcode.com 2>$null
    $knownHostsValue = ($scanned | Where-Object { $_ -and $_ -notmatch '^\s*#' }) -join "`n"
    if ([string]::IsNullOrWhiteSpace($knownHostsValue)) {
        throw 'ssh-keyscan 未取到 gitcode.com 主机公钥，请改用 -KnownHostsPath 指定 known_hosts 文件'
    }
}

# ── 3. 摘要预览 ─────────────────────────────────────────────
$knownHostsSource = if ($KnownHostsPath) { $KnownHostsPath } else { 'ssh-keyscan gitcode.com（现取）' }
$knownHostsLines = ($knownHostsValue -split "`n").Count

Write-Host ''
Write-Host '即将写入以下 Secret：' -ForegroundColor Cyan
Write-Host "  仓库            : $($targets -join ', ')"
Write-Host "  私钥文件        : $KeyPath（$($keyValue.Length) 字符）"
Write-Host "  私钥 Secret 名  : $KeySecretName"
Write-Host "  known_hosts     : $knownHostsSource（$knownHostsLines 行）"
Write-Host "  known_hosts 名  : $KnownHostsSecretName"
Write-Host ''

if ($DryRun) {
    Write-Host '-DryRun：仅预览，未上传任何 Secret。' -ForegroundColor Yellow
    exit 0
}

# ── 4. 上传 ─────────────────────────────────────────────────
foreach ($t in $targets) {
    Write-Host "仓库 $t" -ForegroundColor Cyan
    Set-RepoSecret -TargetRepo $t -Name $KeySecretName -Value $keyValue
    Set-RepoSecret -TargetRepo $t -Name $KnownHostsSecretName -Value $knownHostsValue
    Write-Host '  当前 Secrets：'
    gh secret list --repo $t | ForEach-Object { Write-Host "    $_" }
    Write-Host ''
}

Write-Host '完成。' -ForegroundColor Green
Write-Host ''
Write-Host '后续：'
Write-Host '  1. GitCode 仓库需配置与私钥配对的「部署公钥」（写权限），地址形如 git@gitcode.com:dxxjudges/<repo>.git'
Write-Host '  2. 同步工作流：.github/workflows/sync-to-gitcode.yml（GitHub CI 成功后自动触发，也可 workflow_dispatch）'
Write-Host '  3. GitCode 侧发布流水线：.gitcode/workflows/release.yml（仅 v* 标签触发）'
