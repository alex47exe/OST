#Requires -Version 5.1
<#
.SYNOPSIS
    Bundles the newest published pattern / IPC metadata into a product folder.

.DESCRIPTION
    Copies the newest <Count> TOMLs per component out of the `pattern` and `ipc`
    metadata branch checkouts into <Out>\opensteamtool\<channel>\<component>\.

    That is exactly the layout RemoteToml::ReadOtherCached() scans, so the
    payload finds the files as ordinary cache entries without any code change:
    a fresh install (or one whose cache only holds the current build) starts
    deriving from real recent Steam builds instead of relying on the built-in
    baseline list alone.

    Order matters twice:
      * selection - the newest builds are taken by the commit that added each
        file (git log --diff-filter=A), not by directory listing order;
      * timestamps - the loader sorts baselines by file time and treats the
        newest one as "the previous build" when predicting RVAs, so every
        copied file gets its add-time as LastWriteTime.

    The target folders are cleared first, so re-running the packaging step is
    idempotent and stale files from an earlier run cannot linger.

.PARAMETER PatternRepo
    Checkout of the `pattern` metadata branch (steamclient/ and steamui/).

.PARAMETER IpcRepo
    Checkout of the `ipc` metadata branch (steamclient/).

.PARAMETER Out
    Product folder (for example build\Release). Files land under Out\opensteamtool.

.PARAMETER Count
    Builds to bundle per component. Default 8, the same cap the loader applies.
#>
[CmdletBinding()]
param(
    [string] $PatternRepo = 'metadata/pattern',
    [string] $IpcRepo = 'metadata/ipc',
    [Parameter(Mandatory = $true)] [string] $Out,
    [ValidateRange(1, 64)] [int] $Count = 8
)

$ErrorActionPreference = 'Stop'

function Invoke-Git {
    <#
        Runs one git command and returns its first non-empty output line, or
        $null on failure. Native stderr must not become a terminating error
        under Windows PowerShell 5.1, hence the local preference change.
    #>
    param([string] $RepoRoot, [string[]] $Arguments)

    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $output = & git -C $RepoRoot @Arguments 2>&1
        if ($LASTEXITCODE -ne 0) { return $null }
        return (@($output) | ForEach-Object { "$_".Trim() } |
                Where-Object { $_ -ne '' } | Select-Object -First 1)
    } catch {
        return $null
    } finally {
        $ErrorActionPreference = $previous
    }
}

function Test-GitHistory {
    param([string] $RepoRoot)
    if ([string]::IsNullOrEmpty($RepoRoot)) { return $false }
    return ($null -ne (Invoke-Git -RepoRoot $RepoRoot -Arguments @('rev-parse', '--verify', 'HEAD')))
}

function Get-AddTimestamp {
    <#
        Commit time of the commit that added <RelativePath> (repo-relative, with
        forward slashes). Returns 0 when the checkout has no history for it,
        e.g. a shallow clone.
    #>
    param([string] $RepoRoot, [string] $RelativePath)

    $stamp = Invoke-Git -RepoRoot $RepoRoot -Arguments @(
        'log', '-1', '--diff-filter=A', '--format=%ct', '--', $RelativePath)
    if ($stamp -and ($stamp -match '^\d+$')) { return [int64]$stamp }
    return [int64]0
}

function Get-HeadTimestamp {
    param([string] $RepoRoot)
    $stamp = Invoke-Git -RepoRoot $RepoRoot -Arguments @('log', '-1', '--format=%ct')
    if ($stamp -and ($stamp -match '^\d+$')) { return [int64]$stamp }
    return [int64]0
}

function Resolve-RepoRoot {
    param([string] $Path)
    if ([string]::IsNullOrWhiteSpace($Path)) { return $null }
    if (-not (Test-Path -LiteralPath $Path -PathType Container)) { return $null }
    return (Resolve-Path -LiteralPath $Path).ProviderPath.TrimEnd('\')
}

function Format-Stamp {
    param([int64] $Stamp)
    if ($Stamp -le 0) { return 'unknown' }
    return [DateTimeOffset]::FromUnixTimeSeconds($Stamp).ToLocalTime().ToString('yyyy-MM-dd')
}

$outRoot = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)
if (-not (Test-Path -LiteralPath $outRoot)) {
    New-Item -ItemType Directory -Path $outRoot -Force | Out-Null
}

$patternRoot = Resolve-RepoRoot $PatternRepo
$ipcRoot = Resolve-RepoRoot $IpcRepo
if (-not $patternRoot) { Write-Warning "pattern metadata checkout not found: $PatternRepo" }
if (-not $ipcRoot) { Write-Warning "ipc metadata checkout not found: $IpcRepo" }

$targets = @(
    @{ Channel = 'pattern'; Component = 'steamclient'; Repo = $patternRoot; Git = (Test-GitHistory $patternRoot) },
    @{ Channel = 'pattern'; Component = 'steamui'; Repo = $patternRoot; Git = (Test-GitHistory $patternRoot) },
    @{ Channel = 'ipc'; Component = 'steamclient'; Repo = $ipcRoot; Git = (Test-GitHistory $ipcRoot) }
)

$bundled = 0
foreach ($target in $targets) {
    if (-not $target.Repo) { continue }

    $sourceDir = Join-Path $target.Repo $target.Component
    if (-not (Test-Path -LiteralPath $sourceDir -PathType Container)) {
        Write-Warning "$($target.Channel)/$($target.Component): no source folder in $($target.Repo)"
        continue
    }

    $files = @(Get-ChildItem -LiteralPath $sourceDir -File -Filter '*.toml' |
        Where-Object { $_.Name -match '^[0-9a-fA-F]{64}\.toml$' })

    $targetDir = Join-Path (Join-Path (Join-Path $outRoot 'opensteamtool') $target.Channel) $target.Component
    if (Test-Path -LiteralPath $targetDir) {
        Remove-Item -LiteralPath $targetDir -Recurse -Force
    }
    New-Item -ItemType Directory -Path $targetDir -Force | Out-Null

    if ($files.Count -eq 0) {
        Write-Warning "$($target.Channel)/$($target.Component): no metadata files in $sourceDir"
        continue
    }

    $headStamp = [int64]0
    $entries = foreach ($file in $files) {
        $stamp = [int64]0
        if ($target.Git) {
            # Repo-relative with forward slashes: never derive it by trimming the
            # absolute path, because Windows may hand out 8.3 short forms.
            $stamp = Get-AddTimestamp -RepoRoot $target.Repo `
                                      -RelativePath ($target.Component + '/' + $file.Name)
        }
        if ($stamp -le 0 -and $target.Git) {
            if ($headStamp -le 0) { $headStamp = Get-HeadTimestamp -RepoRoot $target.Repo }
            $stamp = $headStamp
        }
        [pscustomobject]@{ File = $file; Stamp = [int64]$stamp }
    }

    $ordered = @($entries | Sort-Object -Property @{ Expression = 'Stamp'; Descending = $true },
                                                @{ Expression = { $_.File.Name }; Descending = $true })
    $selected = @($ordered | Select-Object -First $Count)

    if (@($selected | Where-Object { $_.Stamp -le 0 }).Count -gt 0) {
        Write-Warning ("$($target.Channel)/$($target.Component): no git history in $($target.Repo); " +
            'file order (and the loader''s "previous build" pick) is arbitrary')
    }

    foreach ($entry in $selected) {
        $destination = Join-Path $targetDir $entry.File.Name
        Copy-Item -LiteralPath $entry.File.FullName -Destination $destination -Force
        if ($entry.Stamp -gt 0) {
            (Get-Item -LiteralPath $destination).LastWriteTimeUtc =
                [DateTimeOffset]::FromUnixTimeSeconds($entry.Stamp).UtcDateTime
        }
        $bundled++
    }

    $newest = $selected[0]
    $oldest = $selected[$selected.Count - 1]
    Write-Host ("{0}/{1}: bundled {2} of {3} build(s), {4} .. {5}" -f
        $target.Channel, $target.Component, $selected.Count, $files.Count,
        (Format-Stamp $newest.Stamp), (Format-Stamp $oldest.Stamp))
}

if ($bundled -eq 0) {
    Write-Warning 'no metadata baselines were bundled; the payload will fall back to its built-in list'
} else {
    Write-Host "opensteamtool baselines: $bundled file(s) under $outRoot\opensteamtool"
}
