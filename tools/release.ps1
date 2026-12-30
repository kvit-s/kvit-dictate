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
$syncMessage = 'Cannot confirm that local main includes GitHub main. Sync main with GitHub before releasing.'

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
    Confirm-ReleaseFiles $tag
}

function Confirm-ReleaseFiles($tag) {
    $release = Invoke-ReleaseHub release view $tag --json 'url,assets,isDraft,isPrerelease'
    if ($release.isDraft -or $release.isPrerelease) { throw "$tag is not a public stable release." }
    $version = $tag.Substring(1)
    $names = @($release.assets | ForEach-Object { $_.name })
    foreach ($file in "kvit-dictate-$version-setup.exe", "kvit-dictate-$version-win-x64.zip",
            "kvit-dictate-$version-lips-x64.zip", 'SHA256SUMS.txt') {
        if ($names -cnotcontains $file) { throw "$file is missing from $($release.url)" }
    }
    Write-Host "$tag is published. $($release.url)"
}

function Test-ReleaseHistory($main, $local) {
    if ($main -eq $local) { return $true }
    # Use the live GitHub commit. A stale origin/main can't establish a fast-forward.
    & git merge-base --is-ancestor $main $local 2>$null
    $LASTEXITCODE -eq 0
}

function Assert-VersionCommit($parent, $head, $subject, $marker, $updated) {
    # Check the exact change before pushing, including when resuming a failed push.
    if ((Invoke-ReleaseGit log -1 --format=%P $head) -ne $parent -or
        (Invoke-ReleaseGit log -1 --format=%s $head) -cne $subject -or
        ((Invoke-ReleaseGit diff --name-only $parent $head) -join ',') -cne 'CMakeLists.txt') {
        throw 'Expected a single release commit changing only CMakeLists.txt.'
    }
    $diff = Invoke-ReleaseGit diff --no-ext-diff --unified=0 $parent $head '--' CMakeLists.txt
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
        $paths = @(& git show --first-parent --format= --name-only $sha '--' 2>$null)
        if ($LASTEXITCODE) {
            $paths = @(& gh api "repos/$repo/commits/$sha" --jq '.files[].filename')
            if ($LASTEXITCODE) { throw "Could not list the files in $sha." }
        }
        $title = ($paths | Select-Object -First 5) -join ', '
        if ($paths.Count -gt 5) { $title += " and $($paths.Count - 5) more files" }
        if (!$title) { $title = 'No files changed' }
    }
    "  - $title ($($sha.Substring(0, 7)))"
}

function Show-LocalReleaseChanges($main, $local) {
    if ($main -eq $local) { return }
    Write-Output "`nLocal commits to publish with the release"
    foreach ($entry in (Invoke-ReleaseGit log --reverse '--format=%H%x09%s' "$main..$local" '--')) {
        Format-ReleaseChange $entry
    }
}

function Get-UncommittedFiles {
    # Show individual files in new folders and keep non-ASCII paths readable.
    Invoke-ReleaseGit -c core.quotePath=false status --porcelain --untracked-files=all
}

function Show-UncommittedFiles($files) {
    if (!$files) { return }
    $branch = Invoke-ReleaseGit rev-parse --abbrev-ref HEAD
    Write-Output "`nUncommitted files on $branch"
    if ($branch -ceq 'main') { Write-Output 'Commit or set aside these changes before releasing.' }
    else { Write-Output 'These files are in the current checkout. Releases run from main.' }

    foreach ($entry in $files) {
        # Git reports the staged change first and the unstaged change second.
        $code = $entry.Substring(0, 2)
        $label = if ($code -eq '??') { 'untracked' }
            elseif ($code -match 'U|AA|DD') { 'conflict' }
            elseif ($code[0] -eq ' ') { 'unstaged' }
            elseif ($code[1] -eq ' ') { 'staged' }
            else { 'staged and unstaged' }
        Write-Output "  - $($entry.Substring(3)) ($label)"
    }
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
    if (Test-ReleaseHistory $versions.Main $local) { Show-LocalReleaseChanges $versions.Main $local }
    else { Write-Output $syncMessage }
    Show-UncommittedFiles (Get-UncommittedFiles)
}

function Start-DictateRelease {
    if ((Invoke-ReleaseGit rev-parse --abbrev-ref HEAD) -cne 'main') {
        throw 'Run the release from main.'
    }
    $dirty = Get-UncommittedFiles
    if ($dirty -and !$DryRun) { throw 'Commit or set aside the pending changes on main. Preview release lists the files.' }
    $head = Invoke-ReleaseGit rev-parse HEAD
    $versions = Get-ReleaseVersions
    $main = $versions.Main
    if (!(Test-ReleaseHistory $main $head)) { throw $syncMessage }
    $base = $versions.Base
    $previous = "v$base"
    $previousSha = $versions.PreviousSha
    $latest = (Invoke-ReleaseHub release view --json tagName).tagName
    if ($head -eq $previousSha) {
        if ($latest -eq $previous) { Confirm-ReleaseFiles $previous }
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

    # A failed atomic push leaves the version commit on top of the local changes.
    # Validate just that commit against its parent, even when GitHub is further behind.
    $source = $head
    $resume = $head -ne $main -and (Invoke-ReleaseGit log -1 --format=%s $head) -ceq $subject
    if ($resume) {
        $source = Invoke-ReleaseGit rev-parse "$head^"
        Assert-VersionCommit $source $head $subject $marker $updated
        Write-Host "Resuming the push for $tag."
    } elseif (!$original.Contains($marker)) {
        throw "Expected version $base in CMakeLists.txt. Check the project version before releasing."
    }
    Show-LocalReleaseChanges $main $source
    if ($DryRun) {
        Show-UncommittedFiles $dirty
        Write-Host "Dry run. GitHub Actions would build and publish $tag. Nothing was changed."
        return
    }

    if ((Invoke-ReleaseGit rev-parse --abbrev-ref HEAD) -cne 'main' -or
        (Invoke-ReleaseGit rev-parse HEAD) -ne $head -or
        (Get-UncommittedFiles) -or [IO.File]::ReadAllText($file) -cne $original) {
        throw 'The working tree changed during the release check. Run the command again.'
    }
    if (!$resume) {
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
        Assert-VersionCommit $source $head $subject $marker $updated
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
        exit 0
    }
    try { $acquired = $lock.WaitOne(0) }
    catch [Threading.AbandonedMutexException] { $acquired = $true }
    if (!$acquired) { throw 'A Kvit Dictate release command is already running.' }
    try { Start-DictateRelease }
    finally { $lock.ReleaseMutex() }
} catch {
    # The command panel displays PowerShell's colour escapes and stack trace literally.
    [Console]::Error.WriteLine("Release stopped. $($_.Exception.Message)")
    exit 1
} finally {
    Pop-Location
    $lock.Dispose()
}
