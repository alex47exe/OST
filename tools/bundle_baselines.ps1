#Requires -Version 5.1
<#
.SYNOPSIS
    Bundles the newest published pattern / IPC metadata into a product folder.

.DESCRIPTION
    Copies the newest <Count> TOMLs per component out of the configured source
    roots into <Out>\opensteamtool\<channel>\<component>\.

    Source order is explicit: entries are merged in the order given, the first
    source that has a given build wins, and selection is by the commit that
    added each file (git log --diff-filter=A), not by directory order. Point it
    at this repository's branches, the maintained fork and the original tracker
    to widen the baseline set.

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

.PARAMETER PatternSources
    Ordered roots for the pattern channel. Each entry is either an existing
    directory that contains steamclient/ and steamui/, or a repo spec
    owner/repo[@ref][:subdir] that is cloned on demand (full history, no blobs -
    the add-commit time is what orders the bundle). For this repository and the
    maintained fork the ref is the branch pattern/ipc; for the original tracker
    it is main plus the :pattern / :ipc subdirectory. Earlier entries win when a
    build exists in several sources.

.PARAMETER IpcSources
    Ordered roots for the ipc channel (steamclient/ only), same rules.

.PARAMETER PatternRepo
    Legacy single-source switch for the pattern channel; prepended to PatternSources.

.PARAMETER IpcRepo
    Legacy single-source switch for the ipc channel; prepended to IpcSources.

.PARAMETER Out
    Product folder (for example build\Release). Files land under Out\opensteamtool.

.PARAMETER Count
    Builds to bundle per component. Default 8, the same cap the loader applies.

.PARAMETER CloneDir
    Where owner/repo entries are cloned. Reused across runs; missing checkouts
    are cloned, existing ones are fast-forwarded when possible.
#>
[CmdletBinding()]
param(
    # Ordered source roots for the pattern channel and the ipc channel. A source
    # root is any directory that contains <component>/ (steamclient, steamui);
    # for this repository and the maintained fork that is the root of the
    # pattern/ipc branch checkout, for the original tracker it is <checkout>/pattern
    # and <checkout>/ipc. Earlier entries win when the same build exists twice.
    [string[]] $PatternSources = @(),
    [string[]] $IpcSources = @(),
    # Legacy single-source switches; prepended to the lists above.
    [string] $PatternRepo = '',
    [string] $IpcRepo = '',
    [Parameter(Mandatory = $true)] [string] $Out,
    [ValidateRange(1, 64)] [int] $Count = 8,
    # Where owner/repo entries are cloned; reused across runs.
    [string] $CloneDir = (Join-Path $env:TEMP 'ost-baseline-checkouts')
)

$ErrorActionPreference = 'Stop'

if ($PatternRepo) { $PatternSources = @($PatternRepo) + $PatternSources }
if ($IpcRepo) { $IpcSources = @($IpcRepo) + $IpcSources }
# `pwsh -File` passes "-Sources a,b" as one token, so accept comma-joined lists.
$PatternSources = @($PatternSources | ForEach-Object { $_ -split ',' } |
    ForEach-Object { $_.Trim() } | Where-Object { $_ })
$IpcSources = @($IpcSources | ForEach-Object { $_ -split ',' } |
    ForEach-Object { $_.Trim() } | Where-Object { $_ })
if (-not $PatternSources) { $PatternSources = @('metadata/pattern') }
if (-not $IpcSources) { $IpcSources = @('metadata/ipc') }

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
    <#
        Maps one source entry to a local directory:
          - an existing directory is used as is (repo root, or already a channel dir);
          - "owner/repo[@ref][:subdir]" is cloned (blob-less, single branch, full
            history for the add-time ordering) and the subdirectory is returned.
        Returns $null when the entry cannot be resolved; the caller warns.
    #>
    param([string] $Path, [string] $CloneRoot)

    if ([string]::IsNullOrWhiteSpace($Path)) { return $null }
    if (Test-Path -LiteralPath $Path -PathType Container) {
        return (Resolve-Path -LiteralPath $Path).ProviderPath.TrimEnd('\')
    }

    $spec = $Path.Trim()
    if ($spec -notmatch '^(?<repo>[A-Za-z0-9_.\-]+/[A-Za-z0-9_.\-]+)(@(?<ref>[^:]+))?(:(?<sub>.+))?$') {
        Write-Warning "'$Path' is neither an existing directory nor owner/repo[@ref][:subdir]"
        return $null
    }
    $repo = $matches['repo']
    $ref = if ($matches['ref']) { $matches['ref'] } else { 'main' }
    $sub = $matches['sub']

    if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
        Write-Warning "cannot fetch $repo@$ref`: git is not available"
        return $null
    }

    $safeRepo = ($repo -replace '[/\\]', '__') -replace '[^A-Za-z0-9_.\-]', '_'
    $safeRef = $ref -replace '[^A-Za-z0-9_.\-]', '_'
    $checkout = Join-Path $CloneRoot ("$safeRepo@$safeRef")

    if (-not (Test-Path -LiteralPath $checkout -PathType Container)) {
        New-Item -ItemType Directory -Path $CloneRoot -Force | Out-Null
        Write-Verbose "cloning https://github.com/$repo.git ($ref)"
        $previous = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            & git clone --quiet --filter=blob:none --single-branch --branch $ref `
                "https://github.com/$repo.git" $checkout 2>&1 | Out-Null
            if ($LASTEXITCODE -ne 0) {
                Write-Warning "could not clone $repo@$ref (exit $LASTEXITCODE)"
                Remove-Item -LiteralPath $checkout -Recurse -Force -ErrorAction SilentlyContinue
                return $null
            }
        } catch {
            Write-Warning "could not clone ${repo}@${ref}: $_"
            return $null
        } finally {
            $ErrorActionPreference = $previous
        }
    } else {
        # Best effort refresh; a stale checkout only narrows the bundle.
        $previous = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try { & git -C $checkout pull --ff-only --quiet 2>&1 | Out-Null } catch { }
        $ErrorActionPreference = $previous
    }

    if ($sub) {
        $subPath = Join-Path $checkout $sub
        if (-not (Test-Path -LiteralPath $subPath -PathType Container)) {
            Write-Warning "$repo@$ref has no directory '$sub'"
            return $null
        }
        return (Resolve-Path -LiteralPath $subPath).ProviderPath.TrimEnd('\')
    }
    return (Resolve-Path -LiteralPath $checkout).ProviderPath.TrimEnd('\')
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

$patternRoots = @($PatternSources | ForEach-Object { Resolve-RepoRoot -Path $_ -CloneRoot $CloneDir } | Where-Object { $_ })
$ipcRoots = @($IpcSources | ForEach-Object { Resolve-RepoRoot -Path $_ -CloneRoot $CloneDir } | Where-Object { $_ })
if ($patternRoots.Count -eq 0) {
    Write-Warning "no pattern metadata source found: $($PatternSources -join ', ')"
}
if ($ipcRoots.Count -eq 0) {
    Write-Warning "no ipc metadata source found: $($IpcSources -join ', ')"
}

$targets = @(
    @{ Channel = 'pattern'; Component = 'steamclient'; Roots = $patternRoots },
    @{ Channel = 'pattern'; Component = 'steamui'; Roots = $patternRoots },
    @{ Channel = 'ipc'; Component = 'steamclient'; Roots = $ipcRoots }
)

$bundled = 0
foreach ($target in $targets) {
    $seen = @{}                  # file name -> candidate; the first source that has it wins
    $contributors = 0

    foreach ($root in $target.Roots) {
        $sourceDir = Join-Path $root $target.Component
        if (-not (Test-Path -LiteralPath $sourceDir -PathType Container)) {
            Write-Verbose "$($target.Channel)/$($target.Component): no folder in $root"
            continue
        }

        $hasGit = Test-GitHistory $root
        $headStamp = [int64]0
        $fromSource = 0

        foreach ($file in @(Get-ChildItem -LiteralPath $sourceDir -File -Filter '*.toml')) {
            if ($file.Name -notmatch '^[0-9a-fA-F]{64}\.toml$') { continue }
            if ($seen.ContainsKey($file.Name)) { continue }

            $stamp = [int64]0
            if ($hasGit) {
                # Repo-relative with forward slashes: never derive it by trimming
                # the absolute path, Windows may hand out 8.3 short forms.
                $stamp = Get-AddTimestamp -RepoRoot $root `
                                          -RelativePath ($target.Component + '/' + $file.Name)
                if ($stamp -le 0) {
                    if ($headStamp -le 0) { $headStamp = Get-HeadTimestamp -RepoRoot $root }
                    $stamp = $headStamp
                }
            }
            $seen[$file.Name] = [pscustomobject]@{
                File   = $file
                Stamp  = [int64]$stamp
                Source = $root
                Git    = $hasGit
            }
            $fromSource++
        }

        if ($fromSource -gt 0) {
            $contributors++
            Write-Verbose "$($target.Channel)/$($target.Component): $fromSource new file(s) from $root"
        }
    }

    $targetDir = Join-Path (Join-Path (Join-Path $outRoot 'opensteamtool') $target.Channel) $target.Component
    if (Test-Path -LiteralPath $targetDir) {
        Remove-Item -LiteralPath $targetDir -Recurse -Force
    }
    New-Item -ItemType Directory -Path $targetDir -Force | Out-Null

    if ($seen.Count -eq 0) {
        Write-Warning "$($target.Channel)/$($target.Component): no metadata files in any source"
        continue
    }

    $ordered = @($seen.Values | Sort-Object -Property @{ Expression = 'Stamp'; Descending = $true },
                                                 @{ Expression = { $_.File.Name }; Descending = $true })
    $selected = @($ordered | Select-Object -First $Count)

    $noHistory = @($selected | Where-Object { $_.Git -and $_.Stamp -le 0 })
    if ($noHistory.Count -gt 0) {
        $repos = @($noHistory | ForEach-Object { $_.Source } | Sort-Object -Unique) -join ', '
        Write-Warning ("$($target.Channel)/$($target.Component): no git history in $repos; " +
            'file order (and the loader''s "previous build" pick) is arbitrary for those files')
    }
    $withoutGit = @($selected | Where-Object { -not $_.Git })
    if ($withoutGit.Count -gt 0) {
        Write-Warning ("$($target.Channel)/$($target.Component): " + $withoutGit.Count +
            ' file(s) come from a source without git history; they sort last')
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
    Write-Host ("{0}/{1}: bundled {2} of {3} known build(s) from {4} source(s), {5} .. {6}" -f
        $target.Channel, $target.Component, $selected.Count, $seen.Count, $contributors,
        (Format-Stamp $newest.Stamp), (Format-Stamp $oldest.Stamp))
}

if ($bundled -eq 0) {
    Write-Warning 'no metadata baselines were bundled; the payload will fall back to its built-in list'
} else {
    Write-Host "opensteamtool baselines: $bundled file(s) under $outRoot\opensteamtool"
}
