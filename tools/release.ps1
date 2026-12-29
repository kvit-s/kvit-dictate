# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

# Run from the project commands or with pwsh -File tools/release.ps1 patch [-DryRun].
# Only GitHub Actions builds, tests and publishes the Windows files.
#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory, Position = 0)]
    [ValidateSet('preview', 'patch', 'minor')]
    [string]$Kind,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$repo = 'kvit-s/kvit-dictate'

function Invoke-ReleaseGit {
    $result = & git @args
    if ($LASTEXITCODE) { throw "git $($args[0]) failed." }
    $result
}

function Invoke-ReleaseHub {
    $result = & gh @args --repo $repo
    if ($LASTEXITCODE) { throw "gh $($args[0]) $($args[1]) failed. Check GitHub CLI access to $repo." }
    $result | ConvertFrom-Json
}

function Find-ReleaseRun($tag, $sha) {
    $runs = Invoke-ReleaseHub run list --workflow release.yml --event push --commit $sha `
        --json 'headBranch,databaseId,status,conclusion,url'
    $runs | Where-Object { $_ -and $_.headBranch -ceq $tag } | Select-Object -First 1
}

function Watch-Release($tag, $sha) {
    # A tag can be visible before Actions lists its run.
    for ($i = 0; $i -lt 30; $i++) {
        $run = Find-ReleaseRun $tag $sha
        if ($run) { break }
        Start-Sleep -Seconds 4
    }
    if (!$run) { throw "$tag is on GitHub. Check https://github.com/$repo/actions/workflows/release.yml for the run." }
    Write-Host "GitHub Actions for $tag  $($run.url)"
    & gh run watch $run.databaseId --repo $repo --interval 15 --compact --exit-status
    if ($LASTEXITCODE) { throw "Check $($run.url) for the result. The tag is already on GitHub." }

    $release = Invoke-ReleaseHub release view $tag --json 'url,assets,isDraft,isPrerelease'
    if ($release.isDraft -or $release.isPrerelease) { throw "$tag is not a public stable release." }
    $version = $tag.Substring(1)
    foreach ($file in "kvit-dictate-$version-setup.exe", "kvit-dictate-$version-win-x64.zip", 'SHA256SUMS.txt') {
        if ($release.assets.name -cnotcontains $file) { throw "$file is missing from $($release.url)" }
    }
    Write-Host "Published $tag  $($release.url)"
}

function Assert-VersionCommit($main, $head, $subject, $marker, $updated) {
    # Check the exact change before pushing, including when resuming a failed push.
    if ((Invoke-ReleaseGit log -1 --format=%P $head) -ne $main -or
        (Invoke-ReleaseGit log -1 --format=%s $head) -cne $subject -or
        ((Invoke-ReleaseGit diff --name-only $main $head) -join ',') -cne 'CMakeLists.txt') {
        throw 'Local main differs from GitHub. Sync main first, then run the release again.'
    }
    $diff = Invoke-ReleaseGit diff --no-ext-diff --unified=0 $main $head '--' CMakeLists.txt
    $changes = $diff | Where-Object { $_ -cmatch '^[-+]' } | Select-Object -Skip 2
    if (($changes -join "`n") -cne "-$marker`n+$updated") {
        throw 'The release commit must change only the version in CMakeLists.txt.'
    }
}

function Get-ReleaseVersions {
    $origin = @(Invoke-ReleaseGit remote get-url --push --all origin)
    if ($origin.Count -ne 1 -or $origin[0] -notmatch '^(git@github\.com:|https://github\.com/|ssh://git@github\.com/)kvit-s/kvit-dictate(\.git)?$') {
        throw "Expected a single push destination for $repo on GitHub."
    }
    $refs = [Collections.Generic.Dictionary[string,string]]::new()
    foreach ($line in (Invoke-ReleaseGit ls-remote $origin[0] refs/heads/main 'refs/tags/v*')) {
        $sha, $ref = $line -split "\s+", 2
        $refs[$ref] = $sha
    }
    $main = $refs['refs/heads/main']
    $versions = foreach ($ref in $refs.Keys) {
        if ($ref -cmatch '^refs/tags/v(\d+\.\d+\.\d+)$') { [version]$Matches[1] }
    }
    $base = $versions | Sort-Object -Descending | Select-Object -First 1
    if (!$main -or !$base) { throw 'Could not read main and the stable version tags from GitHub.' }
    [pscustomobject]@{
        Main = $main
        Base = $base
        PreviousSha = $refs["refs/tags/v$base^{}"] ?? $refs["refs/tags/v$base"]
        Patch = "$($base.Major).$($base.Minor).$($base.Build + 1)"
        Minor = "$($base.Major).$($base.Minor + 1).0"
    }
}

function Format-ReleaseChange([string]$entry) {
    $sha, $title = $entry -split "`t", 2
    if ($sha -cnotmatch '^[0-9a-f]{40}$') { throw 'Invalid commit in the release comparison.' }
    if (!$title -or $title -match '^kvit-agent\(') {
        # Automatic commit titles describe the session, not the changed files.
        $paths = @(& git show --format= --name-only $sha '--' 2>$null)
        if ($LASTEXITCODE -or !$paths.Count) {
            $paths = @(& gh api "repos/$repo/commits/$sha" --jq '.files[].filename')
            if ($LASTEXITCODE) { throw "Could not list the files in $sha." }
        }
        $title = ($paths | Select-Object -First 5) -join ', '
        if ($paths.Count -gt 5) { $title += " and $($paths.Count - 5) more files" }
        if (!$title) { $title = 'No files changed' }
    }
    "  - $title ($($sha.Substring(0, 7)))"
}

function Show-ReleasePreview {
    $versions = Get-ReleaseVersions
    $published = (Invoke-ReleaseHub release view --json tagName).tagName
    if ($published -cnotmatch '^v\d+\.\d+\.\d+$') { throw 'Expected a stable release on GitHub.' }
    Write-Output "Published           $published"
    if ($published -ne "v$($versions.Base)") {
        Write-Output "GitHub also has tag v$($versions.Base). Check its build before starting another release."
    }
    Write-Output "Release patch       v$($versions.Patch)"
    Write-Output "Release minor       v$($versions.Minor)"

    # A tag may be absent locally or point to a separate version commit.
    # Compare the exact main commit we read alongside the tags.
    $range = "$published...$($versions.Main)"
    $entries = @(& gh api --paginate "repos/$repo/compare/${range}?per_page=100" `
        --jq '.commits[] | [.sha, (.commit.message | split("\n")[0])] | @tsv')
    if ($LASTEXITCODE) { throw "Could not compare GitHub main with $published." }
    if ($entries.Count) {
        Write-Output "`nChanges on GitHub main since $published"
        foreach ($entry in $entries) { Format-ReleaseChange $entry }
        Write-Output "https://github.com/$repo/compare/$range"
    } else {
        Write-Output "`nGitHub main has no new commits since $published."
    }

    $local = Invoke-ReleaseGit rev-parse refs/heads/main
    if ($local -ne $versions.Main) {
        $pending = @(& git log --reverse '--format=%H%09%s' "$($versions.Main)..$local" '--' 2>$null)
        if (!$LASTEXITCODE -and $pending.Count) {
            Write-Output "`nLocal changes to push before releasing"
            foreach ($entry in $pending) { Format-ReleaseChange $entry }
        } else {
            Write-Output 'Local main differs from GitHub. Sync main before publishing.'
        }
    }
}

function Start-DictateRelease {
    if ((Invoke-ReleaseGit rev-parse --abbrev-ref HEAD) -cne 'main') {
        throw 'Run a release from Home on main.'
    }
    $dirty = Invoke-ReleaseGit status --porcelain
    if ($dirty -and !$DryRun) { throw 'Save the pending changes on main before releasing.' }
    $head = Invoke-ReleaseGit rev-parse HEAD
    $versions = Get-ReleaseVersions
    $main = $versions.Main
    $base = $versions.Base
    $previous = "v$base"
    $previousSha = $versions.PreviousSha
    $latest = (Invoke-ReleaseHub release view --json tagName).tagName
    if ($head -eq $previousSha) {
        if ($latest -eq $previous) { Write-Host "$previous is published. Nothing has changed since then." }
        elseif ($DryRun) { Write-Host "$previous is already tagged. The command would follow its GitHub run." }
        else { Watch-Release $previous $head }
        return
    }
    if ($latest -ne $previous) {
        $prior = Find-ReleaseRun $previous $previousSha
        if (!$prior -or $prior.conclusion -notin 'failure','cancelled','timed_out') {
            throw "$previous is tagged but not published. Check https://github.com/$repo/actions before releasing again."
        }
    }

    $next = $versions.$Kind
    $tag = "v$next"
    $subject = "Release Kvit Dictate $tag"
    $file = Join-Path $PWD 'CMakeLists.txt'
    $original = [IO.File]::ReadAllText($file)
    $marker = "project(kvit-dictate VERSION $base LANGUAGES CXX RC)"
    $updated = "project(kvit-dictate VERSION $next LANGUAGES CXX RC)"
    Write-Host "$previous -> $tag  ($Kind)"

    if ($head -ne $main) {
        Assert-VersionCommit $main $head $subject $marker $updated
        Write-Host "Resuming the push for $tag."
    } elseif (!$original.Contains($marker)) {
        throw "Expected version $base in CMakeLists.txt. Check the project version before releasing."
    }
    if ($DryRun) {
        if ($dirty) { Write-Warning 'A release will require a clean working tree.' }
        Write-Host "Dry run. GitHub Actions would build and publish $tag. Nothing was changed."
        return
    }

    if ($head -eq $main) {
        if ((Invoke-ReleaseGit rev-parse --abbrev-ref HEAD) -cne 'main' -or
            (Invoke-ReleaseGit rev-parse HEAD) -ne $head -or
            (Invoke-ReleaseGit status --porcelain) -or [IO.File]::ReadAllText($file) -cne $original) {
            throw 'The working tree changed during the release check. Run the command again.'
        }
        $contents = $original.Replace($marker, $updated)
        [IO.File]::WriteAllText($file, $contents)
        try {
            Invoke-ReleaseGit commit --only -m $subject '--' CMakeLists.txt
        } catch {
            if ((Invoke-ReleaseGit rev-parse HEAD) -eq $head -and [IO.File]::ReadAllText($file) -ceq $contents) {
                [IO.File]::WriteAllText($file, $original)
            }
            throw
        }
        $head = Invoke-ReleaseGit rev-parse HEAD
        Assert-VersionCommit $main $head $subject $marker $updated
    }
    # Both refs advance together, or neither does. Never replace an existing tag.
    try {
        Invoke-ReleaseGit push --atomic --no-follow-tags origin "${head}:refs/heads/main" "${head}:refs/tags/$tag"
    } catch {
        throw "Could not confirm the push of $tag. Run Release $Kind again to resume. $_"
    }
    Watch-Release $tag $head
}

# Both publishing commands write the same version line. Keep simultaneous clicks from
# editing it together, even before Git takes its own lock.
$lock = [Threading.Mutex]::new($false, 'kvit-dictate-release')
Push-Location (Join-Path $PSScriptRoot '..')
try {
    if ($Kind -eq 'preview') {
        Show-ReleasePreview
        return
    }
    try { $acquired = $lock.WaitOne(0) }
    catch [Threading.AbandonedMutexException] { $acquired = $true }
    if (!$acquired) { throw 'A Kvit Dictate release command is already running.' }
    try { Start-DictateRelease }
    finally { $lock.ReleaseMutex() }
} finally {
    Pop-Location
    $lock.Dispose()
}
