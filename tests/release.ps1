# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

# pwsh -NoProfile -File tests/release.ps1
# Run a copy of the command with simulated Git and GitHub responses.
#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$temp = Join-Path $root "build-release-test-$([guid]::NewGuid())"
$file = Join-Path $temp 'CMakeLists.txt'
$scriptPath = Join-Path $temp 'tools/release.ps1'
$fixtureLine = 'project(kvit-dictate VERSION 1.9.9 LANGUAGES CXX RC)'

function Assert-ReleaseTest($ok, $message) {
    if (!$ok) { throw $message }
}

function Reset-ReleaseTest {
    $script:state = @{
        branch = 'main'; head = 'source'; remote = 'source'; latest = 'v1.9.9'
        origin = 'git@github.com:kvit-s/kvit-dictate.git'; dirty = $false
        tagged = $false; commits = 0; pushes = 0; watches = 0; fail = ''
        next = '1.9.10'; parent = 'source'; polls = 0; changes = @()
    }
    [IO.File]::WriteAllText($file, "# Example`r`n$fixtureLine`r`n")
}

# These functions shadow the two executables only inside this test script.
function git {
    $global:LASTEXITCODE = 0
    switch ($args[0]) {
        'rev-parse' { if ($args[1] -eq '--abbrev-ref') { $state.branch } else { $state.head } }
        'remote' { $state.origin }
        'status' { if ($state.dirty) { ' M README.md' } }
        'ls-remote' {
            "$($state.remote)`trefs/heads/main"
            "older`trefs/tags/v1.9.8"
            "old`trefs/tags/v1.9.9"
            "preview`trefs/tags/v2.0.0-rc1"
            if ($state.tagged) {
                "object`trefs/tags/v$($state.next)"
                "release`trefs/tags/v$($state.next)^{}"
            }
        }
        'commit' {
            Assert-ReleaseTest (($args -join ' ') -ceq "commit --only -m Release Kvit Dictate v$($state.next) -- CMakeLists.txt") 'Unexpected commit'
            Assert-ReleaseTest ([IO.File]::ReadAllText($file) -ceq "# Example`r`n$($fixtureLine.Replace('1.9.9', $state.next))`r`n") 'Wrong version or line endings'
            $state.commits++
            if ($state.fail -eq 'commit') { $global:LASTEXITCODE = 1 } else { $state.head = 'release' }
        }
        'log' {
            if ($args[1] -eq '--reverse') { "$('c' * 40)`tImprove microphone selection" }
            elseif ($args[2] -eq '--format=%P') { $state.parent }
            else { "Release Kvit Dictate v$($state.next)" }
        }
        'show' { 'src/settings.cpp'; 'tests/test_settings.cpp' }
        'diff' {
            if ($args[1] -eq '--name-only') { 'CMakeLists.txt' }
            else {
                '--- a/CMakeLists.txt'; '+++ b/CMakeLists.txt'; '@@ -2 +2 @@'
                "-$fixtureLine"; "+$($fixtureLine.Replace('1.9.9', $state.next))"
                if ($state.fail -eq 'edited') { '+unrelated change' }
            }
        }
        'push' {
            Assert-ReleaseTest (($args -join ' ') -ceq "push --atomic --no-follow-tags origin release:refs/heads/main release:refs/tags/v$($state.next)") 'Unexpected push'
            $state.pushes++
            if ($state.fail -eq 'push') { $global:LASTEXITCODE = 1 }
            else { $state.remote = 'release'; $state.tagged = $true }
        }
        default { throw "Unexpected git call $args" }
    }
}

function gh {
    $global:LASTEXITCODE = 0
    foreach ($argument in $args) {
        Assert-ReleaseTest ($argument -isnot [array]) 'GitHub CLI expects one string for the list of JSON fields'
    }
    switch ("$($args[0]) $($args[1])") {
        'api --paginate' {
            Assert-ReleaseTest ($args[2] -ceq 'repos/kvit-s/kvit-dictate/compare/v1.9.9...source?per_page=100') 'Wrong comparison'
            if ($state.fail -eq 'compare') { $global:LASTEXITCODE = 1 } else { $state.changes }
        }
        'release view' {
            if ($args -contains 'tagName') { return (@{ tagName = $state.latest } | ConvertTo-Json) }
            $names = @("kvit-dictate-$($state.next)-setup.exe", "kvit-dictate-$($state.next)-win-x64.zip")
            if ($state.fail -ne 'assets') { $names += 'SHA256SUMS.txt' }
            @{ url = 'https://example.org/release'; isDraft = $false; isPrerelease = $false
               assets = @($names | ForEach-Object { @{ name = $_ } }) } | ConvertTo-Json
        }
        'run list' {
            $state.polls++
            if ($state.polls -eq 1) { return '[]' }
            "[{`"headBranch`":`"v$($state.next)`",`"databaseId`":42,`"url`":`"https://example.org/run`",`"conclusion`":`"`"}]"
        }
        'run watch' {
            Assert-ReleaseTest ($args[2] -eq 42 -and $args -contains '--exit-status') 'Wrong workflow'
            $state.watches++
            if ($state.fail -eq 'ci') { $global:LASTEXITCODE = 1 } else { $state.latest = "v$($state.next)" }
        }
        default { throw "Unexpected gh call $args" }
    }
}
function Start-Sleep { }

function Assert-ReleaseFailure($message) {
    try { & $scriptPath patch }
    catch { if ($_.Exception.Message -notlike "*$message*") { throw }; return }
    throw "Expected the command to stop with '$message'"
}

$originalPath = $env:PATH
try {
    # If a mock is missing, fail instead of launching a real command.
    $env:PATH = ''
    New-Item -ItemType Directory -Path (Join-Path $temp 'tools') -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $root 'tools/release.ps1') -Destination $scriptPath
    Reset-ReleaseTest
    $state.branch = 'work'; $state.dirty = $true
    $before = [IO.File]::ReadAllText($file)
    $preview = & $scriptPath preview
    Assert-ReleaseTest ($preview[-1] -match 'no new commits' -and $preview[0] -match 'v1\.9\.9$' -and
        $preview[1] -match 'Release patch\s+v1\.9\.10$' -and $preview[2] -match 'Release minor\s+v1\.10\.0$') 'Incorrect preview'
    $state.changes = @("$('a' * 40)`tImprove lip reading", "$('b' * 40)`tkvit-agent(session=example,turn=1)")
    $state.head = 'local'; $state.tagged = $true
    $output = (& $scriptPath preview) -join "`n"
    Assert-ReleaseTest ($output -match 'tag v1\.9\.10' -and $output -match 'Improve lip reading' -and
        $output -notmatch 'kvit-agent' -and $output -match 'src/settings.cpp, tests/test_settings.cpp' -and
        $output -match 'github.com/kvit-s/kvit-dictate/compare/v1.9.9...source' -and
        $output -match 'Local changes to push before releasing\n  - Improve microphone selection') 'Wrong changes in preview'
    $state.fail = 'compare'
    try { $null = & $scriptPath preview; throw 'Comparison error went unnoticed' }
    catch { if ($_.Exception.Message -notmatch 'Could not compare') { throw } }
    Assert-ReleaseTest (!$state.commits -and !$state.pushes -and !$state.watches -and
        [IO.File]::ReadAllText($file) -ceq $before) 'Preview changed files or started a release'
    foreach ($kind in 'patch', 'minor') {
        Reset-ReleaseTest
        if ($kind -eq 'minor') { $state.next = '1.10.0' }
        & $scriptPath $kind -DryRun
        Assert-ReleaseTest (!$state.commits -and !$state.pushes -and !$state.watches) 'Dry run changed the repository'
        & $scriptPath $kind
        & $scriptPath $kind
        Assert-ReleaseTest ($state.commits -eq 1 -and $state.pushes -eq 1 -and $state.watches -eq 1) 'Duplicate release'
    }
    Reset-ReleaseTest
    $state.tagged = $true; $state.head = 'release'; $state.remote = 'release'
    & $scriptPath patch
    Assert-ReleaseTest (!$state.commits -and !$state.pushes -and $state.watches -eq 1) 'Existing run was not followed'
    Reset-ReleaseTest
    $state.tagged = $true; $state.polls = 1
    Assert-ReleaseFailure 'tagged but not published'
    Assert-ReleaseTest (!$state.commits -and !$state.pushes) 'Overlapping releases'
    Reset-ReleaseTest
    $state.fail = 'push'
    Assert-ReleaseFailure 'resume'
    $state.fail = ''
    & $scriptPath patch
    Assert-ReleaseTest ($state.commits -eq 1 -and $state.pushes -eq 2 -and $state.watches -eq 1) 'Retry bumped twice'
    Reset-ReleaseTest
    $state.fail = 'commit'
    Assert-ReleaseFailure 'commit failed'
    Assert-ReleaseTest ([IO.File]::ReadAllText($file).Contains($fixtureLine) -and !$state.pushes) 'Failed commit changed the version'
    Reset-ReleaseTest
    $state.fail = 'ci'
    Assert-ReleaseFailure 'already on GitHub'
    $state.fail = 'assets'
    Assert-ReleaseFailure 'SHA256SUMS.txt'
    Assert-ReleaseTest ($state.pushes -eq 1 -and $state.watches -eq 2) 'Retry of tagged build pushed again'
    Reset-ReleaseTest
    $state.branch = 'work'
    Assert-ReleaseFailure 'from Home'
    $state.branch = 'main'; $state.dirty = $true
    Assert-ReleaseFailure 'pending changes'
    $state.dirty = $false; $state.head = 'unpublished'; $state.parent = 'other'
    Assert-ReleaseFailure 'Sync main'
    $state.parent = 'source'; $state.fail = 'edited'
    Assert-ReleaseFailure 'only the version'
    $state.origin = 'https://example.org/unrelated.git'
    Assert-ReleaseFailure 'push destination'
    Assert-ReleaseTest (!$state.commits -and !$state.pushes) 'A precondition failed but a release started'
    Write-Host 'Release command tests passed.'
} finally {
    $env:PATH = $originalPath
    if (Test-Path -LiteralPath $temp) {
        $path = (Resolve-Path -LiteralPath $temp).Path
        if ((Split-Path $path) -eq $root -and (Split-Path $path -Leaf) -match '^build-release-test-[0-9a-f-]{36}$') {
            Remove-Item -Recurse -LiteralPath $path -Force
        }
    }
}
