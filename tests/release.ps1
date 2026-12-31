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
$notes = Join-Path $temp 'packaging/windows/release-notes.md'
$scriptPath = Join-Path $temp 'tools/release.ps1'
$fixtureLine = 'project(kvit-dictate VERSION 1.9.9 LANGUAGES CXX RC)'

function Assert-ReleaseTest($ok, $message) {
    if (!$ok) { throw $message }
}

function Set-TestVersion($version) {
    $state.next = $version
    [IO.File]::WriteAllText($notes, "## Changes in $version`n`n[Guide](https://github.com/kvit-s/kvit-dictate/blob/v$version/docs/x.md)`n")
}

function Reset-ReleaseTest {
    $script:state = @{
        branch = 'main'; head = 'source'; remote = 'source'; latest = 'v1.9.9'
        origin = 'git@github.com:kvit-s/kvit-dictate.git'; files = @()
        tagged = $false; commits = 0; pushes = 0; watches = 0; fail = ''
        next = '1.9.10'; parent = 'source'; polls = 0; changes = @()
        ancestry = 0; log = @('100% tests passed, 0 tests failed out of 2'); builds = @(); tag = 'release'; from = '1.9.9'; prior = ''
    }
    [IO.File]::WriteAllText($file, "# Example`r`n$fixtureLine`r`n")
    Set-TestVersion $state.next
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
                "$($state.tag)`trefs/tags/v$($state.next)^{}"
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
                $last = $state.head -eq 'release' ? $state.parent : $state.head
                Assert-ReleaseTest (($args -join ' ') -ceq "log --reverse --format=%H%x09%s $($state.remote)..$last --") 'Wrong local log range or tab separator'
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
                "-$($fixtureLine.Replace('1.9.9', $state.from))"; "+$($fixtureLine.Replace('1.9.9', $state.next))"
                if ($state.fail -eq 'edited') { '+unrelated change' }
            }
        }
        'push' {
            $target = $args[-1]
            Assert-ReleaseTest (($args -join ' ') -ceq "push --no-follow-tags origin $target") 'Unexpected push'
            if ($target -ceq "$($state.head):refs/heads/main") {
                $state.pushes++
                if ($state.fail -eq 'push') { $global:LASTEXITCODE = 1 } else { $state.remote = $state.head }
            } else {
                Assert-ReleaseTest ($target -ceq "$($state.head):refs/tags/v$($state.next)") 'Unexpected push target'
                Assert-ReleaseTest ($state.builds.Count -and $state.builds[0].conclusion -eq 'success' -and
                    $state.builds[0].sha -eq $state.head) 'Tagged a commit that has not passed'
                if ($state.fail -eq 'tag') { $global:LASTEXITCODE = 1 }
                else { $state.tagged = $true; $state.tag = $state.head }
            }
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
        'workflow run' {
            Assert-ReleaseTest (($args -join ' ') -ceq 'workflow run release.yml --ref main --repo kvit-s/kvit-dictate' -and
                $state.remote -eq $state.head) 'Wrong build request'
            if ($state.fail -eq 'dispatch') { $global:LASTEXITCODE = 1; return }
            $state.builds = @(@{ databaseId = 100 + $state.builds.Count; status = 'queued'; conclusion = ''
                url = 'https://example.org/build'; sha = $state.head }) + $state.builds
        }
        'run view' {
            $failed = $args -contains '--log-failed'
            if ($failed -or $args -contains '--log') {
                $id = $args[2]
                $run = $state.builds | Where-Object { $_.databaseId -eq $id }
                Assert-ReleaseTest (!$run -or $failed -eq ($run.conclusion -eq 'failure')) 'Wrong log for the result'
                if ($state.fail -in 'nolog', 'passnolog') { $global:LASTEXITCODE = 1; return }
                # The run of the tag publishes files that are already tested.
                if (!$run) { return "release`tPublish the release`t2026-01-02T03:04:05.0000000Z published" }
                return $state.log | ForEach-Object { "release`tBuild, test and package`t2026-01-02T03:04:05.0000000Z $_" }
            }
            $id = $args[2]
            $build = $state.builds | Where-Object { $_.databaseId -eq $id }
            $run = $build ?? @{ status = 'completed'; conclusion = 'failure' }
            @{ status = $run.status; conclusion = $run.conclusion; jobs = @(@{ steps = @(
                @{ name = 'Tool versions'; conclusion = 'success' }
                @{ name = 'Build, test and package'; conclusion = $run.conclusion }
                @{ name = 'Publish the release'; conclusion = 'skipped' }) }) } | ConvertTo-Json -Depth 5
        }
        'run list' {
            if ($args -contains 'workflow_dispatch') {
                $sha = $args[[array]::IndexOf($args, '--commit') + 1]
                return (ConvertTo-Json @($state.builds | Where-Object { $_.sha -eq $sha }))
            }
            $state.polls++
            if ($state.polls -eq 1) { return '[]' }
            "[{`"headBranch`":`"v$($state.next)`",`"databaseId`":42,`"url`":`"https://example.org/run`",`"conclusion`":`"$($state.prior)`"}]"
        }
        'run watch' {
            $id = $args[2]
            $build = $state.builds | Where-Object { $_.databaseId -eq $id }
            Assert-ReleaseTest (($build -or $args[2] -eq 42) -and $args -contains '--exit-status') 'Wrong workflow'
            if ($build) {
                if ($state.fail -eq 'offline') { $build.status = 'in_progress'; $global:LASTEXITCODE = 1; return }
                $build.status = 'completed'
                $build.conclusion = if ($state.fail -in 'build', 'nolog') { 'failure' } else { 'success' }
                if ($build.conclusion -eq 'failure') { $global:LASTEXITCODE = 1 }
                return
            }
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
    New-Item -ItemType Directory -Path (Join-Path $temp 'tools'), (Split-Path $notes) -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $root 'tools/release.ps1') -Destination $scriptPath
    Copy-Item -LiteralPath (Join-Path $root 'tools/release-notes.ps1') -Destination (Split-Path $scriptPath)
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
        if ($kind -eq 'minor') { Set-TestVersion '1.10.0' }
        Invoke-TestRelease $kind -DryRun
        Assert-ReleaseTest (!$state.commits -and !$state.pushes -and !$state.watches) 'Dry run changed the repository'
        Invoke-TestRelease $kind
        Invoke-TestRelease $kind
        Assert-ReleaseTest ($state.commits -eq 1 -and $state.pushes -eq 1 -and $state.watches -eq 1) 'Duplicate release'

        Reset-ReleaseTest
        if ($kind -eq 'minor') { Set-TestVersion '1.10.0' }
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
    # A failed build leaves no tag. Another click builds the same commit again.
    Reset-ReleaseTest
    $state.fail = 'build'
    Assert-ReleaseFailure "did not pass on GitHub. It stopped at 'Build, test and package'. No tag was created"
    Assert-ReleaseFailure 'retry the same commit'
    Assert-ReleaseTest (!$state.tagged -and $state.commits -eq 1 -and $state.pushes -eq 1 -and
        $state.builds.Count -eq 2) 'Failed build was tagged or not retried'
    # A fix committed on top keeps the version that is already in CMakeLists.txt.
    $state.head = 'fix'; $state.fail = ''
    Invoke-TestRelease patch
    Assert-ReleaseTest ($state.tag -eq 'fix' -and $state.commits -eq 1 -and $state.pushes -eq 2 -and
        $state.latest -eq 'v1.9.10') 'Fix after a failed build took another version'
    # Outdated notes stop a release before it changes anything. The preview only reports them.
    Reset-ReleaseTest
    $preview = (Invoke-TestRelease preview) -join "`n"
    Assert-ReleaseTest ($preview -match 'Release notes +ready for v1\.9\.10') 'Preview missed the notes'
    Assert-ReleaseFailure 'describes 1.9.10, not 1.10.0. Update the notes for v1.10.0' minor
    [IO.File]::WriteAllText($notes, [IO.File]::ReadAllText($notes).Replace('Changes in 1.9.10', 'Changes in 1.9.9'))
    Assert-ReleaseFailure 'describes 1.9.9, not 1.9.10'
    $preview = (Invoke-TestRelease preview) -join "`n"
    Assert-ReleaseTest ($preview -match 'describes 1\.9\.9, not 1\.9\.10\. Update them') 'Preview did not report old notes'
    $output = (Invoke-TestRelease patch -DryRun 6>&1) -join "`n"
    Assert-ReleaseTest ($output -match 'describes 1\.9\.9' -and $output -match 'Dry run') 'Dry run did not report old notes'
    [IO.File]::WriteAllText($notes, "## Changes in 1.9.10`n`n[Guide](https://github.com/kvit-s/kvit-dictate/blob/v1.9.9/docs/x.md)`n")
    Assert-ReleaseFailure 'links to files from v1.9.9'
    [IO.File]::WriteAllText($notes, "## Windows installation`n")
    Assert-ReleaseFailure "no '## Changes in 1.9.10' heading"
    Assert-ReleaseTest (!$state.commits -and !$state.pushes -and !$state.builds) 'Outdated notes did not stop the release'
    # Name each failed test once, with its output. Leave out entries that contain other tests.
    Reset-ReleaseTest
    $state.fail = 'build'
    $state.log = @(
        ' 1/3 Test  #1: kd_tests.all ............***Failed   43.65 sec'
        '[ RUN      ] ipc.connects'
        '  note: skipped'
        '[       OK ] ipc.connects (3 ms, 2 checks)'
        '[ RUN      ] overlay.can_be_hidden'
        '[     FAIL ] overlay.can_be_hidden'
        '  D:\a\tests\test_overlay.cpp:661: visible(o)'
        '[ RUN      ] settings.loads'
        '[       OK ] settings.loads (1 ms, 9 checks)'
        ''
        '744 test(s), 39716 check(s), 1 failed, 43628 ms'
        'failed:'
        '  overlay.can_be_hidden'
        '      Start  2: kd_tests.lip_reader'
        ' 2/3 Test  #2: kd_tests.lip_reader ......***Failed    6.50 sec'
        'Internal ctest changing into directory: D:/a/lip-reader'
        '    Start 3: lip_reader.helper'
        '3/4 Test #3: lip_reader.helper ..........***Failed    4.97 sec'
        "`e[31;1mThe helper stopped early.`e[0m"
        '    Start 4: lip_reader.reader'
        '4/4 Test #4: lip_reader.reader ..........   Passed    0.40 sec'
        ' 3/3 Test  #3: kd_tests.overlay .........***Failed    0.01 sec'
        '[     FAIL ] overlay.can_be_hidden'
        '  D:\a\tests\test_overlay.cpp:661: visible(o)')
    $output = (Assert-ReleaseFailure 'Failed tests: overlay.can_be_hidden, lip_reader.helper. No tag' 6>&1) -join "`n"
    Assert-ReleaseTest ($output -match 'Failed test  lip_reader\.helper\n  The helper stopped early\.' -and
        ([regex]::Matches($output, 'test_overlay\.cpp:661')).Count -eq 1 -and $output -notmatch 'note:|settings') 'Wrong test output'
    # After a crash or a timeout, name the test that was running.
    $state.log = @(
        '1/2 Test #1: kd_tests.all .....................***Exception: SegFault  9.10 sec'
        '[ RUN      ] ipc.connects'
        '[       OK ] ipc.connects (3 ms, 2 checks)'
        '[ RUN      ] overlay.can_be_hidden'
        '      Start  2: kd_tests.lip_reader')
    $output = (Assert-ReleaseFailure 'Failed tests: overlay.can_be_hidden. No tag' 6>&1) -join "`n"
    Assert-ReleaseTest ($output -match 'stopped during this test \(Exception: SegFault\)') 'Crash was not explained'
    $state.log = @('x.cpp(3,1): error C2065: undeclared identifier', '##[error]Process completed with exit code 1.')
    $output = (Assert-ReleaseFailure "'Build, test and package'. No tag" 6>&1) -join "`n"
    Assert-ReleaseTest ($output -match 'Errors\n  x\.cpp\(3,1\): error C2065') 'Compiler error is missing'
    $state.fail = 'nolog'
    Assert-ReleaseFailure "'Build, test and package'. No tag"
    # A test that passes on the second try doesn't stop the release. Name it at the end.
    $retried = @(
        '    Start 1: kd_tests.all'
        '1/2 Test #1: kd_tests.all .....................***Failed   43.65 sec'
        '[ RUN      ] overlay.can_be_hidden'
        '[     FAIL ] overlay.can_be_hidden'
        '  D:\a\tests\test_overlay.cpp:661: visible(o)'
        ''
        '744 test(s), 39716 check(s), 1 failed, 43628 ms'
        '    Start 1: kd_tests.all'
        '    Test #1: kd_tests.all .....................   Passed   43.10 sec'
        '    Start 2: kd_tests.lip_reader')
    $reader = @(
        '2/2 Test #2: kd_tests.lip_reader ..............***Failed    6.50 sec'
        'Internal ctest changing into directory: D:/a/lip-reader'
        '    Start 3: lip_reader.helper'
        '3/4 Test #3: lip_reader.helper ..........***Failed    4.97 sec'
        'The helper stopped early.'
        '    Start 4: lip_reader.reader'
        '4/4 Test #4: lip_reader.reader ..........   Passed    0.40 sec'
        ''
        '75% tests passed, 1 tests failed out of 4'
        '    Start 2: kd_tests.lip_reader')
    Reset-ReleaseTest
    $state.log = $retried + $reader + '    Test #2: kd_tests.lip_reader ..............   Passed    6.10 sec' + '100% tests passed, 0 tests failed out of 2'
    $output = @(Invoke-TestRelease patch 6>&1) -join "`n"
    Assert-ReleaseTest ($state.latest -eq 'v1.9.10' -and
        $output -match 'Failed once, then passed  overlay\.can_be_hidden\n +D:\\a\\tests\\test_overlay\.cpp:661' -and
        $output -match 'v1\.9\.10 is published.*\nTests to fix, which passed only on the second try: overlay\.can_be_hidden, lip_reader\.helper\. See https://example\.org/build$' -and
        $output -notmatch 'Failed test ') 'Retried tests stopped the release or were not named'
    # Don't blame such a test when another one, or a later step, stops the build.
    Reset-ReleaseTest
    $state.fail = 'build'
    $state.log = $retried + $reader + ($reader[0] -replace '^2/2', '   ') + $reader[1..8]
    $output = (Assert-ReleaseFailure 'Failed tests: lip_reader.helper. No tag' 6>&1) -join "`n"
    Assert-ReleaseTest ($output -match 'Failed once, then passed  overlay\.can_be_hidden' -and
        ([regex]::Matches($output, 'The helper stopped early')).Count -eq 1) 'Wrong output after a failed second try'
    $state.log = $retried + '     | the installer was not produced'
    $output = (Assert-ReleaseFailure "'Build, test and package'. No tag" 6>&1) -join "`n"
    Assert-ReleaseTest ($output -match 'Errors\n  the installer was not produced') 'A retried test hid the real error'
    # A crash in both tries is described once.
    $crash = @('[ RUN      ] overlay.can_be_hidden', '    Start 1: kd_tests.all')
    $state.log = @('1/2 Test #1: kd_tests.all ...***Exception: SegFault  9.10 sec') + $crash + '    Test #1: kd_tests.all ...***Exception: SegFault  9.20 sec' + $crash
    $output = (Assert-ReleaseFailure 'Failed tests: overlay.can_be_hidden. No tag' 6>&1) -join "`n"
    Assert-ReleaseTest (([regex]::Matches($output, 'stopped during this test')).Count -eq 1) 'Crash was described twice'
    # A passed build still counts when its log can't be read.
    Reset-ReleaseTest
    $state.fail = 'passnolog'
    $output = @(Invoke-TestRelease patch 6>&1) -join "`n"
    Assert-ReleaseTest ($state.latest -eq 'v1.9.10' -and $output -match 'Could not read the log') 'A missing log stopped the release'
    # Switch from the failed patch to a minor version.
    Reset-ReleaseTest
    $state.fail = 'build'
    Assert-ReleaseFailure 'did not pass'
    $state.head = 'fix'; $state.fail = ''; Set-TestVersion '1.10.0'; $state.from = '1.9.10'
    Invoke-TestRelease minor
    Assert-ReleaseTest ([IO.File]::ReadAllText($file) -cmatch 'VERSION 1\.10\.0 ') 'Minor version was not written after a failed patch'
    # Interrupted commands pick up the same build and never start a duplicate.
    foreach ($fail in 'offline', 'tag') {
        Reset-ReleaseTest
        $state.fail = $fail
        Assert-ReleaseFailure ($fail -eq 'tag' ? 'tag could not be pushed' : 'Lost contact')
        Assert-ReleaseTest (!$state.tagged) 'Tagged after an interruption'
        $state.fail = ''
        Invoke-TestRelease patch
        Assert-ReleaseTest ($state.tagged -and $state.builds.Count -eq 1 -and $state.commits -eq 1 -and
            $state.pushes -eq 1) 'Resuming repeated a step'
    }
    Reset-ReleaseTest
    $state.fail = 'dispatch'
    Assert-ReleaseFailure 'Could not start the GitHub build'
    $state.fail = ''
    Invoke-TestRelease patch
    Assert-ReleaseTest ($state.tagged -and $state.commits -eq 1) 'Build request was not retried'
    # The preview names a tag that failed and says when a fix is still missing.
    Reset-ReleaseTest
    $state.tagged = $true; $state.tag = 'source'; $state.polls = 1; $state.prior = 'failure'
    $output = (Invoke-TestRelease preview) -join "`n"
    Assert-ReleaseTest ($output -match 'v1\.9\.10 is tagged, but its GitHub run failed' -and
        $output -match 'Commit a fix on main') 'Preview did not explain the failed tag'
    Reset-ReleaseTest
    $state.fail = 'ci'
    Assert-ReleaseFailure 'is tagged, but its GitHub run failed'
    Assert-ReleaseFailure 'Commit the fix on main'
    $state.fail = 'assets'
    Assert-ReleaseFailure 'SHA256SUMS.txt'
    $state.fail = 'reader'
    Assert-ReleaseFailure 'lips-x64.zip'
    Assert-ReleaseTest ($state.pushes -eq 1 -and $state.watches -eq 3) 'Retry of tagged build pushed or watched again'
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
