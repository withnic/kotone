<#
Release kotone by bumping version files, committing, creating a tag, and pushing.

  pwsh ./release.ps1 patch              # v1.2.0 -> v1.2.1
  pwsh ./release.ps1 minor              # v1.2.0 -> v1.3.0
  pwsh ./release.ps1 major              # v1.2.0 -> v2.0.0
  pwsh ./release.ps1 minor -DryRun      # show the version and commits, change nothing
  pwsh ./release.ps1 patch -SkipCiCheck # skip GitHub Actions CI status check

Run it on main, in sync with origin/main, after CI has passed. Pushing the tag
triggers .github/workflows/ci-release.yml, which builds and publishes the GitHub
Release right away.

Messages are in English because Windows PowerShell 5.1 reads BOM-less UTF-8
scripts as ANSI.
#>
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [ValidateSet('patch', 'minor', 'major')]
    [string]$Part,

    [switch]$DryRun,
    [switch]$SkipCiCheck
)

$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot

$Utf8NoBom = New-Object System.Text.UTF8Encoding($false)

function Invoke-Checked([string]$File, [string[]]$Arguments) {
    & $File @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$File $($Arguments -join ' ') failed (exit $LASTEXITCODE)"
    }
}

function Get-GitOutput([string[]]$Arguments) {
    $output = & git @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "git $($Arguments -join ' ') failed (exit $LASTEXITCODE)"
    }
    return $output
}

function Get-LatestTag {
    $latest = $null
    foreach ($tag in (Get-GitOutput @('tag', '--list', 'v*'))) {
        if ($tag -match '^v(\d+\.\d+\.\d+)$') {
            $version = [version]$Matches[1]
            if ($null -eq $latest -or $version -gt $latest) {
                $latest = $version
            }
        }
    }
    return $latest
}

function Assert-ReadyToRelease {
    if (Get-GitOutput @('status', '--porcelain')) {
        throw 'The working tree has uncommitted changes. Commit or stash them first.'
    }
    if ([string](Get-GitOutput @('rev-parse', '--abbrev-ref', 'HEAD')) -ne 'main') {
        throw 'Run release on main.'
    }
    Invoke-Checked git @('fetch', '--quiet', '--tags', 'origin', 'main')
    $head = [string](Get-GitOutput @('rev-parse', 'HEAD'))
    if ($head -ne [string](Get-GitOutput @('rev-parse', 'origin/main'))) {
        throw 'Local main differs from origin/main. Pull or push main first.'
    }
    return $head
}

function Assert-CiPassed([string]$Commit) {
    if (-not (Get-Command gh -ErrorAction SilentlyContinue)) {
        throw 'The GitHub CLI (gh) is needed to check CI. Install it and run gh auth login (or pass -SkipCiCheck).'
    }
    $json = & gh run list --workflow ci-release.yml --branch main --commit $Commit --limit 1 --json 'status,conclusion'
    if ($LASTEXITCODE -ne 0) {
        throw "gh run list failed (exit $LASTEXITCODE)"
    }
    # Assign first: Windows PowerShell 5.1 does not unroll a piped JSON array.
    $runs = ($json -join "`n") | ConvertFrom-Json
    $run = @($runs)[0]
    if ($null -eq $run) {
        throw "No CI run found for $Commit on main. Wait for it to start, then try again."
    }
    if ($run.status -ne 'completed') {
        throw "CI is still running for $Commit (status: $($run.status)). Wait for it to finish, then try again."
    }
    if ($run.conclusion -ne 'success') {
        throw "CI did not pass for $Commit (conclusion: $($run.conclusion))."
    }
}

function Replace-Once([string]$RelPath, [string]$Pattern, [string]$Replacement) {
    $fullPath = Join-Path $PSScriptRoot $RelPath
    $content = [System.IO.File]::ReadAllText($fullPath, $Utf8NoBom)
    $regex = New-Object System.Text.RegularExpressions.Regex($Pattern)
    $matches = $regex.Matches($content)
    if ($matches.Count -ne 1) {
        throw "Expected exactly 1 match for '$Pattern' in $RelPath, found $($matches.Count)."
    }
    $updated = $regex.Replace($content, $Replacement, 1) -replace "`r`n", "`n"
    [System.IO.File]::WriteAllText($fullPath, $updated, $Utf8NoBom)
}

$head = Assert-ReadyToRelease
$latest = Get-LatestTag
if ($null -eq $latest) {
    throw 'No v<major>.<minor>.<patch> tag found. Create the first one by hand.'
}
$next = switch ($Part) {
    'patch' { '{0}.{1}.{2}' -f $latest.Major, $latest.Minor, ($latest.Build + 1) }
    'minor' { '{0}.{1}.0' -f $latest.Major, ($latest.Minor + 1) }
    'major' { '{0}.0.0' -f ($latest.Major + 1) }
}
$tag = "v$next"
if (Get-GitOutput @('ls-remote', '--tags', 'origin', "refs/tags/$tag")) {
    throw "Tag $tag already exists on origin."
}
$commits = @(Get-GitOutput @('log', '--oneline', '--no-merges', "v$latest..HEAD"))
if ($commits.Count -eq 0) {
    throw "No commits since v$latest. Nothing to release."
}
if (-not $SkipCiCheck) {
    Assert-CiPassed $head
}

$ciNote = if ($SkipCiCheck) { 'CI check skipped' } else { 'CI passed' }
Write-Host "v$latest -> $tag at $($head.Substring(0, 7)) ($ciNote)"
Write-Host "Commits since v${latest}:"
$commits | ForEach-Object { Write-Host "  $_" }

if ($DryRun) {
    Write-Host 'Dry run: nothing was changed.'
    return
}

$versionFiles = @(
    'CMakeLists.txt',
    'plugin/src/obs/plugin_main.cpp',
    'profiler/kotone_profiler/__init__.py',
    'profiler/pyproject.toml'
)

Replace-Once 'CMakeLists.txt' '(\bVERSION\s+)\d+\.\d+\.\d+' "`${1}$next"
Replace-Once 'plugin/src/obs/plugin_main.cpp' '(\(version\s+)\d+\.\d+\.\d+(\))' "`${1}$next`${2}"
Replace-Once 'profiler/kotone_profiler/__init__.py' '(__version__\s*=\s*")\d+\.\d+\.\d+(")' "`${1}$next`${2}"
Replace-Once 'profiler/pyproject.toml' '(\nversion\s*=\s*")\d+\.\d+\.\d+(")' "`${1}$next`${2}"

Invoke-Checked git (@('add') + $versionFiles)
Invoke-Checked git @('commit', '-m', "chore: bump version to $next")
Invoke-Checked git @('tag', '-a', $tag, '-m', "Release $tag")

try {
    Invoke-Checked git @('push', 'origin', 'main', '--follow-tags')
}
catch {
    & git tag -d $tag | Out-Null
    Write-Host "Removed local tag $tag after push failure. The bump commit remains on local main; inspect git status/log before retrying."
    throw
}

Write-Host "Pushed main and tag $tag. The CI & Release workflow will build and publish the GitHub Release."
Write-Host 'Follow it with: gh run list --workflow ci-release.yml --limit 1'
