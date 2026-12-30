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
        origin = 'git@github.com:kvit-s/kvit-dictate.git'; files = @()
        tagged = $false; commits = 0; pushes = 0; watches = 0; fail = ''
        next = '1.9.10'; parent = 'source'; polls = 0; changes = @()
        ancestry = 0
    }
    [IO.File]::WriteAllText($file, "# Example`r`n$fixtureLine`r`n")
}

# These functions shadow the two executables only inside this test script.
function git {
    $global:LASTEXITCODE = 0
    switch ($args[0]) {
        'rev-parse' {
            if ($args[1] -eq '--abbrev-ref') { $state.branch }
            elseif ($args[1] -eq 'release^') { $state.parent }
            else { $state.head }
        }
        'merge-base' {
            Assert-ReleaseTest (($args -join ' ') -ceq "merge-base --is-ancestor $($state.remote) $($state.head)") 'Wrong ancestry check'
            $global:LASTEXITCODE = $state.ancestry
        }
        'remote' { $state.origin }
        '-c' {
            Assert-ReleaseTest (($args -join ' ') -ceq '-c core.quotePath=false status --porcelain --untracked-files=all') 'Wrong file listing'
            $state.files
        }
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
            if ($state.fail -eq 'commit') { $global:LASTEXITCODE = 1 }
            else { $state.parent = $state.head; $state.head = 'release' }
        }
        'log' {
            if ($args[1] -eq '--reverse') {
                Assert-ReleaseTest (($args -join ' ') -ceq 'log --reverse --format=%H%x09%s source..local --') 'Wrong local log range or tab separator'
                if ($state.fail -eq 'dirty') { $state.files = @(' M README.md') }
                "$('c' * 40)`tImprove microphone selection"
                "$('d' * 40)`tFix settings"
            } elseif ($args[2] -eq '--format=%P') {
                if ($state.fail -eq 'merge') { "$($state.parent) second" } else { $state.parent }
            } elseif ($args[3] -eq 'release') { "Release Kvit Dictate v$($state.next)" }
            else { 'Fix settings' }
        }
        'show' { 'src/settings.cpp'; 'tests/test_settings.cpp' }
        'diff' {
            Assert-ReleaseTest ($args -contains $state.parent -and $args -contains 'release') 'Wrong version comparison'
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
            if ($state.fail -ne 'reader') { $names += "kvit-dictate-$($state.next)-lips-x64.zip" }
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

function Invoke-TestRelease {
    $stderr = [Console]::Error
    $errors = [IO.StringWriter]::new()
    try {
        [Console]::SetError($errors)
        & $scriptPath @args
        if ($LASTEXITCODE) {
            $message = $errors.ToString().Trim()
            Assert-ReleaseTest ($LASTEXITCODE -eq 1 -and $message -cmatch '^Release stopped\. [^\r\n\x1b]+$') `
                "Expected a plain error message for $args (exit $LASTEXITCODE). Got '$message'."
            throw $message
        }
    } finally {
        [Console]::SetError($stderr)
        $errors.Dispose()
    }
}

function Assert-ReleaseFailure($message, $kind = 'patch') {
    try { Invoke-TestRelease $kind }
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
    $before = [IO.File]::ReadAllText($file)
    $preview = Invoke-TestRelease preview
    Assert-ReleaseTest ($preview[-1] -match 'no new commits' -and $preview[0] -match 'v1\.9\.9$' -and
        $preview[1] -match 'Release patch\s+v1\.9\.10$' -and $preview[2] -match 'Release minor\s+v1\.10\.0$') 'Incorrect preview'
    $state.files = @(' M README.md', 'R  old.txt -> new.txt', 'MM src/settings.cpp', '?? docs/new files/café.md', 'UU notes.txt')
    foreach ($mode in 'preview', 'patch') {
        $output = (Invoke-TestRelease $mode -DryRun) -join "`n"
        Assert-ReleaseTest ($output.Contains('Uncommitted files on main') -and $output.Contains('Commit or set aside') -and
            $output.Contains('README.md (unstaged)') -and $output.Contains('old.txt -> new.txt (staged)') -and
            $output.Contains('src/settings.cpp (staged and unstaged)') -and $output.Contains('docs/new files/café.md (untracked)') -and
            $output.Contains('notes.txt (conflict)')) "Incorrect files in $mode"
    }
    $state.branch = 'work'; $state.files = @(' M README.md')
    $state.changes = @("$('a' * 40)`tImprove lip reading", "$('b' * 40)`tkvit-agent(session=example,turn=1)")
    $state.head = 'local'; $state.tagged = $true
    $output = (Invoke-TestRelease preview) -join "`n"
    Assert-ReleaseTest ($output -match 'tag v1\.9\.10' -and $output -match 'Improve lip reading' -and
        $output -notmatch 'kvit-agent' -and $output -match 'src/settings.cpp, tests/test_settings.cpp' -and
        $output -match 'github.com/kvit-s/kvit-dictate/compare/v1.9.9...source' -and
        $output -match 'Local commits to publish with the release\n  - Improve microphone selection' -and
        $output -match 'Fix settings' -and $output -match 'Uncommitted files on work' -and
        $output -notmatch 'Uncommitted files on main') 'Wrong changes in preview'
    $state.fail = 'compare'
    $null = Assert-ReleaseFailure 'Could not compare' preview
    Assert-ReleaseTest (!$state.commits -and !$state.pushes -and !$state.watches -and
        [IO.File]::ReadAllText($file) -ceq $before) 'Preview changed files or started a release'
    foreach ($kind in 'patch', 'minor') {
        Reset-ReleaseTest
        if ($kind -eq 'minor') { $state.next = '1.10.0' }
        Invoke-TestRelease $kind -DryRun
        Assert-ReleaseTest (!$state.commits -and !$state.pushes -and !$state.watches) 'Dry run changed the repository'
        Invoke-TestRelease $kind
        Invoke-TestRelease $kind
        Assert-ReleaseTest ($state.commits -eq 1 -and $state.pushes -eq 1 -and $state.watches -eq 1) 'Duplicate release'

        Reset-ReleaseTest
        if ($kind -eq 'minor') { $state.next = '1.10.0' }
        $state.head = 'local'
        $output = (Invoke-TestRelease $kind -DryRun) -join "`n"
        Assert-ReleaseTest ($output -match 'Improve microphone selection' -and $output -match 'Fix settings' -and
            !$state.commits -and !$state.pushes -and !$state.watches -and
            [IO.File]::ReadAllText($file) -ceq $before) 'Dry run with local commits'
        $state.fail = 'push'
        Assert-ReleaseFailure 'resume' $kind
        $state.fail = 'dirty'
        Assert-ReleaseFailure 'changed during the release check' $kind
        Assert-ReleaseTest ($state.pushes -eq 1) 'Pushed after a change during retry'
        $state.files = @()
        $state.fail = ''
        Invoke-TestRelease $kind
        Assert-ReleaseTest ($state.parent -eq 'local' -and $state.commits -eq 1 -and $state.pushes -eq 2 -and
            $state.watches -eq 1) 'Retry with local commits bumped twice or lost changes'
    }
    Reset-ReleaseTest
    $state.tagged = $true; $state.head = 'release'; $state.remote = 'release'
    Invoke-TestRelease patch
    Assert-ReleaseTest (!$state.commits -and !$state.pushes -and $state.watches -eq 1) 'Existing run was not followed'
    Reset-ReleaseTest
    $state.tagged = $true; $state.polls = 1
    Assert-ReleaseFailure 'tagged but not published'
    Assert-ReleaseTest (!$state.commits -and !$state.pushes) 'Overlapping releases'
    Reset-ReleaseTest
    $state.fail = 'push'
    Assert-ReleaseFailure 'resume'
    $state.fail = ''
    Invoke-TestRelease patch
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
    $state.fail = 'reader'
    Assert-ReleaseFailure 'lips-x64.zip'
    Assert-ReleaseTest ($state.pushes -eq 1 -and $state.watches -eq 2) 'Retry of tagged build pushed or watched again'
    Reset-ReleaseTest
    $state.branch = 'work'
    Assert-ReleaseFailure 'from main'
    $state.branch = 'main'; $state.files = @('?? docs/example.txt')
    Assert-ReleaseFailure 'pending changes'
    $state.files = @(); $state.head = 'local'
    foreach ($status in 1, 128) {
        $state.ancestry = $status
        $preview = (Invoke-TestRelease preview) -join "`n"
        Assert-ReleaseTest ($preview -match 'Sync main' -and $preview -notmatch 'Local commits') 'Unsafe preview'
        Assert-ReleaseFailure 'Sync main'
    }
    $state.ancestry = 0; $state.head = 'release'; $state.parent = 'local'; $state.fail = 'merge'
    Assert-ReleaseFailure 'single release commit'
    $state.fail = 'edited'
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
