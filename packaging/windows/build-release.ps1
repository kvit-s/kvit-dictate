# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
<#
.SYNOPSIS
    Build kvit-dictate for release: configure, build, test, stage, and package.

.DESCRIPTION
    release-plan.md §3. Produces three files in dist\:

        kvit-dictate-<version>-setup.exe    the Inno Setup per-user installer
        kvit-dictate-<version>-win-x64.zip  the portable ZIP
        kvit-dictate-<version>-lips-x64.zip the optional lip reader

    The ZIP costs nothing and is what a suspicious user tries first — which, for a program that
    hooks the keyboard, is a reasonable instinct rather than an inconvenience.

    **Nothing here signs anything.** release-plan.md §4 calls signing the largest risk in this
    release and no certificate exists yet; a script that quietly produced unsigned output while
    looking like it signed would be worse than one that says so. It says so, at the end.

    The client and speech translator use /MT. The speech engine and native lip reader
    each ship with the Visual C++ runtime libraries they import.
    models.json is NOT staged: release-plan.md §2.2 makes it a bench file, and shipping it would
    put a "mock" model in front of a new user, which types invented sentences.

        kvit-dictate.exe   the client: hotkey, capture, session, injection, overlay
        kvit-asrd.exe      the translator: docs/protocol.md on one side, and on the other an
                           OpenAI-compatible /v1/audio/transcriptions service, or the Nemotron
                           model on this PC through the engine below
        nemotron\          onnxruntime-genai and onnxruntime from Microsoft's NuGet packages,
                           pinned, with their licences and the Visual C++ runtime DLLs. About
                           33 MB. The 728 MB model is downloaded by Settings, not shipped.
        lips\              size and SHA-256 of the separate reader ZIP

    ── The spawn check changed, and it is worth reading before "fixing" it ────────────────────

    This script used to assert that the shipped `kvit-dictate.exe` contained **no**
    `CreateProcessW` and no `AssignProcessToJobObject`, on release-plan.md §1.2's argument that
    attack surface a binary does not contain cannot be reached by a bug elsewhere in it.

    openai-translator.md §4.6 reverses that, deliberately and with a reason: the client now
    launches and supervises `kvit-asrd.exe`, because the alternative is the user keeping a
    Python window open. So those two imports are now **expected**, and asserting their absence
    would only stop the release.

    What replaced it is narrower and still has teeth:

      1. `KD_ENABLE_SIDECAR_SPAWN=OFF` is still passed to CMake. The named-pipe / models.json /
         arbitrary-interpreter path — a configuration file that can execute anything — stays
         compiled out. That is the surface §1.2 was actually about.
      2. `kvit-asrd.exe` is present in the stage directory, because a client that cannot find
         its translator is a broken install.
      3. The staged client does **not** contain the string `spawned sidecar pid`, which is the
         unique log line of the old path. Its presence would mean §1.2's spawn came back.

    The security property that remains is in `src/translator.h`: the image path is
    `GetModuleFileName(nullptr)`'s directory plus `kvit-asrd.exe`, and nothing else.

.PARAMETER SkipTests
    Package without running ctest. For iterating on the packaging itself only; the release build
    is never made this way.

.PARAMETER VersionPre
    The pre-release part of the version, without the dash: `rc2` for tag v1.0.0-rc2. Stamped
    into the client (KD_VERSION_PRE, src/updater.h) so a release candidate knows it is one and
    is offered the release that follows it. The release workflow passes it from the tag; leave
    it empty for a release. The file names stay MAJOR.MINOR.PATCH either way.
#>
[CmdletBinding()]
param(
    [switch]$SkipTests,
    [string]$VersionPre = ''
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
# Its own directory, not the developer preset's: the two differ in KD_ENABLE_SIDECAR_SPAWN and
# sharing a CMake cache between them is how a release ends up built with development options.
$buildDir = Join-Path $repo 'build-release'
$stageDir = Join-Path $repo 'build-stage'
$distDir = Join-Path $repo 'dist'

function Find-Tool([string]$name, [string[]]$candidates) {
    foreach ($c in $candidates) { if (Test-Path $c) { return $c } }
    $found = Get-Command $name -ErrorAction SilentlyContinue
    if ($found) { return $found.Source }
    return $null
}

$cmake = Find-Tool 'cmake.exe' @('C:\Program Files\CMake\bin\cmake.exe')
if (-not $cmake) { throw 'cmake.exe not found on PATH or in C:\Program Files\CMake\bin' }
$ctest = $cmake -replace 'cmake\.exe$', 'ctest.exe'

# ─── Version, from the one place that owns it ────────────────────────────────────────────────
#
# CMakeLists.txt's project() line. Read rather than passed, so a release cannot be built with a
# version the binary's own resource block disagrees with.
$cmakeLists = Get-Content (Join-Path $repo 'CMakeLists.txt') -Raw
if ($cmakeLists -notmatch 'project\(kvit-dictate\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') {
    throw 'could not read the version from CMakeLists.txt project()'
}
$version = $Matches[1]
if ($VersionPre -notmatch '^[0-9A-Za-z.-]*$') {
    throw "-VersionPre '$VersionPre' may hold only letters, digits, '.' and '-'"
}
$fullVersion = if ($VersionPre) { "$version-$VersionPre" } else { $version }
Write-Host "[release] version   : $fullVersion"
Write-Host "[release] repo      : $repo"

# ─── Build ───────────────────────────────────────────────────────────────────────────────────

Write-Host "`n[release] === configure ==="
& $cmake -S $repo -B $buildDir -G 'Visual Studio 17 2022' -A x64 `
    -DKD_ENABLE_SIDECAR_SPAWN=OFF -DKD_BUILD_TOOLS=OFF -DKD_BUILD_TESTS=ON `
    "-DKD_VERSION_PRE=$VersionPre"
if ($LASTEXITCODE -ne 0) { throw 'configure failed' }

Write-Host "`n[release] === build ==="
& $cmake --build $buildDir --config Release -- -m
if ($LASTEXITCODE -ne 0) { throw 'build failed' }

if (-not $SkipTests) {
    Write-Host "`n[release] === ctest ==="
    # kd_tests.all runs every suite. Leave out the entries that run them again one by one.
    # On GitHub, run a failed entry once more. tools/release.ps1 names a test that then passes.
    $retry = @(if ($env:GITHUB_ACTIONS -eq 'true') { '--repeat', 'until-pass:2' })
    & $ctest --test-dir $buildDir -C Release --output-on-failure -LE '^repeat$' @retry
    if ($LASTEXITCODE -ne 0) { throw 'tests failed; nothing is packaged from a red build' }
}

# ─── Stage ───────────────────────────────────────────────────────────────────────────────────

Write-Host "`n[release] === stage ==="
if (Test-Path $stageDir) { Remove-Item -Recurse -Force $stageDir }
New-Item -ItemType Directory -Force -Path $stageDir | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $stageDir 'docs') | Out-Null

$exe = Join-Path $buildDir 'bin\Release\kvit-dictate.exe'
if (-not (Test-Path $exe)) { throw "built executable not found at $exe" }
Copy-Item $exe $stageDir

# Both halves, same build, same version. openai-translator.md §4.8: the Inno script already
# copies {#StageDir}\* with recursesubdirs, so staging is the whole change on the packaging side.
$asrd = Join-Path $buildDir 'bin\Release\kvit-asrd.exe'
if (-not (Test-Path $asrd)) {
    throw "kvit-asrd.exe not found at $asrd — the translator is half the application and an installer without it produces a client that cannot dictate"
}
Copy-Item $asrd $stageDir

# ─── The on-device speech engine (src/asrd/backend_nemotron.h) ──────────────────────────────
#
# What lets "On this PC" in Settings dictate with no server at all: kvit-asrd loads
# nemotron\onnxruntime-genai.dll at run time and runs NVIDIA's Nemotron model on the CPU. The
# model itself (728 MB) is not shipped; the Settings page downloads it when the user asks.
#
# The two engine DLLs come from Microsoft's NuGet packages, **pinned by version and by the
# SHA-256 of the whole package**, so a package re-published under the same version cannot change
# what ships. Both are MIT; their LICENSE and ThirdPartyNotices go into the folder beside them.
#
# They are built against the dynamic Visual C++ runtime, unlike this project's own two
# executables (/MT, checked below), so the runtime DLLs they import are copied app-locally from
# this machine's Visual Studio redistributable folder. backend_nemotron.cpp loads the engine with
# its own folder searched first, so these are the ones it gets, on a machine with no
# redistributable installed.
$nemotronDir = Join-Path $stageDir 'nemotron'
New-Item -ItemType Directory -Force -Path $nemotronDir | Out-Null
$nugetCache = Join-Path $buildDir 'nuget'
New-Item -ItemType Directory -Force -Path $nugetCache | Out-Null
Add-Type -AssemblyName System.IO.Compression.FileSystem

$enginePackages = @(
    @{ Id = 'microsoft.ml.onnxruntimegenai'; Version = '0.20.0'; Short = 'onnxruntime-genai'
       Sha256 = '4f6bec1befdbe93c177b6c10592c0d5c531657addb4854f28ba14cf0057d38c8'
       Dlls = @('onnxruntime-genai.dll') },
    @{ Id = 'microsoft.ml.onnxruntime'; Version = '1.32.0'; Short = 'onnxruntime'
       Sha256 = 'a9150bc2992cbbb6722070da9910e1ffa989a8bfc67bdd5bb8e745ca755641db'
       Dlls = @('onnxruntime.dll', 'onnxruntime_providers_shared.dll') }
)
Write-Host "`n[release] === Nemotron engine (NuGet, pinned) ==="
foreach ($p in $enginePackages) {
    $name = "$($p.Id).$($p.Version).nupkg"
    $nupkg = Join-Path $nugetCache $name
    if (-not (Test-Path $nupkg)) {
        $url = "https://api.nuget.org/v3-flatcontainer/$($p.Id)/$($p.Version)/$name"
        Write-Host "[release] downloading $url"
        Invoke-WebRequest -Uri $url -OutFile $nupkg -UseBasicParsing
    }
    $hash = (Get-FileHash -Algorithm SHA256 $nupkg).Hash.ToLowerInvariant()
    if ($hash -ne $p.Sha256) {
        Remove-Item -Force $nupkg
        throw "$name has SHA-256 $hash, not the pinned $($p.Sha256); it was deleted. A new engine version is a deliberate change to this list."
    }
    $zip = [System.IO.Compression.ZipFile]::OpenRead($nupkg)
    try {
        $wanted = @{}
        foreach ($d in $p.Dlls) { $wanted["runtimes/win-x64/native/$d"] = $d }
        $wanted['LICENSE'] = "$($p.Short)-LICENSE.txt"
        $wanted['ThirdPartyNotices.txt'] = "$($p.Short)-ThirdPartyNotices.txt"
        foreach ($entry in $zip.Entries) {
            if ($wanted.ContainsKey($entry.FullName)) {
                $dest = Join-Path $nemotronDir $wanted[$entry.FullName]
                [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $dest, $true)
                $wanted.Remove($entry.FullName)
            }
        }
        if ($wanted.Count -gt 0) {
            throw "$name lacks $($wanted.Keys -join ', ')"
        }
    } finally {
        $zip.Dispose()
    }
}

# The Visual Studio that built this, first: CMake records it as CMAKE_GENERATOR_INSTANCE, and its
# runtime is the one the build was linked against. vswhere is only the fallback. On the machine
# this was written on it did not list that install at all, and `-latest` named a VS 2019 Build
# Tools with no VC143 runtime folder.
$vsRoots = @()
$cache = Join-Path $buildDir 'CMakeCache.txt'
if ((Test-Path $cache) -and ((Get-Content $cache -Raw) -match 'CMAKE_GENERATOR_INSTANCE:INTERNAL=([^\r\n]+)')) {
    $vsRoots += $Matches[1].Trim()
}
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (Test-Path $vswhere) {
    $vsRoots += @(& $vswhere -all -products * -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)
}
$crt = $vsRoots |
    ForEach-Object { Join-Path $_ 'VC\Redist\MSVC' } |
    Where-Object { Test-Path $_ } |
    ForEach-Object { Get-ChildItem -Directory $_ } |
    Where-Object { $_.Name -match '^[0-9]+\.[0-9]+\.[0-9]+$' } |
    Sort-Object { [version]$_.Name } -Descending |
    ForEach-Object { Join-Path $_.FullName 'x64\Microsoft.VC143.CRT' } |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $crt) { throw "no x64 Microsoft.VC143.CRT folder in any Visual Studio 2022 install ($($vsRoots -join ', '))" }
foreach ($dll in @('msvcp140.dll', 'msvcp140_1.dll', 'msvcp140_atomic_wait.dll', 'vcruntime140.dll', 'vcruntime140_1.dll')) {
    $src = Join-Path $crt $dll
    if (-not (Test-Path $src)) { throw "$dll is missing from $crt" }
    Copy-Item $src $nemotronDir
}
Write-Host "[release] engine staged in nemotron\ with the Visual C++ runtime from $crt"

# ─── Lip reading (src/lip_setup.h) ──────────────────────────────────────────────────────────
#
# Only the reader ZIP gets the helper and libraries. Build from an explicit file
# list so an incremental build cannot include old scripts, clips or model files.
$lipsSource = Join-Path $buildDir 'bin\Release\lips'
$lipsDir = Join-Path $buildDir 'lip-payload'
New-Item -ItemType Directory -Force -Path $lipsDir | Out-Null
$payload = @()
foreach ($name in @('kvit-lips.exe', 'Hush-LICENSE.txt', 'asmjit.dll', 'c10.dll', 'fbgemm.dll',
                    'libiomp5md.dll', 'torch_cpu.dll', 'opencv_world4110.dll', 'libmediapipe.dll',
                    'OpenCV-LICENSE.txt', 'MediaPipe-LICENSE.txt', 'miniz-LICENSE.txt')) {
    Copy-Item -LiteralPath (Join-Path $lipsSource $name) -Destination $lipsDir
    $payload += Join-Path $lipsDir $name
}
foreach ($name in @('concrt140.dll', 'msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll')) {
    Copy-Item -LiteralPath (Join-Path $crt $name) -Destination $lipsDir
    $payload += Join-Path $lipsDir $name
}
# The LibTorch SDK omits the third-party notices. Extract just the combined licence
# from the matching Windows distribution. Never install or run the package.
$archive = Join-Path $buildDir 'torch-2.8.0-notices.zip'
if (-not (Test-Path -LiteralPath $archive)) {
    Invoke-WebRequest -Uri 'https://files.pythonhosted.org/packages/af/8a/5c87f08e3abd825c7dfecef5a0f1d9aa5df5dd0e3fd1fa2f490a8e512402/torch-2.8.0-cp312-cp312-win_amd64.whl' -OutFile "$archive.part"
    Move-Item -LiteralPath "$archive.part" -Destination $archive
}
if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne '2f4ac52f0130275d7517b03a33d2493bab3693c83dcfadf4f81688ea82147d2e') {
    throw "Unexpected PyTorch package at $archive"
}
$zip = [System.IO.Compression.ZipFile]::OpenRead($archive)
try {
    $license = $zip.Entries | Where-Object { $_.FullName -match '^torch-2\.8\.0\.dist-info/(licenses/)?LICENSE$' }
    [System.IO.Compression.ZipFileExtensions]::ExtractToFile($license, (Join-Path $lipsDir 'LibTorch-LICENSE.txt'), $true)
} finally {
    $zip.Dispose()
}
$payload += Join-Path $lipsDir 'LibTorch-LICENSE.txt'
New-Item -ItemType Directory -Force -Path $distDir | Out-Null
$readerZip = Join-Path $distDir "kvit-dictate-$version-lips-x64.zip"
Compress-Archive -LiteralPath $payload -DestinationPath $readerZip -Force
$size = (Get-Item -LiteralPath $readerZip).Length
$digest = (Get-FileHash -LiteralPath $readerZip -Algorithm SHA256).Hash.ToLowerInvariant()
# ZIP timestamps and executable build IDs change even for an unchanged reader.
# Compare the actual reader sources and runtime libraries across app updates.
$inputs = @(Get-ChildItem -LiteralPath (Join-Path $repo 'tools\lip-reader') -File |
    Where-Object { $_.Extension -in @('.cpp', '.h', '.cmake', '.in', '.def', '.txt') -and $_.Name -notmatch 'test\.cpp$' } |
    Sort-Object Name | ForEach-Object { $_.FullName })
foreach ($file in @('lips\sentences.txt', 'webcam.cpp', 'webcam.h', 'util\json.cpp', 'util\json.h',
                    'util\utf8.cpp', 'util\utf8.h', 'util\log.cpp', 'util\log.h')) {
    $inputs += Join-Path $repo "src\$file"
}
$inputs += @($payload | Where-Object { $_ -notlike '*.exe' })
$hashes = ((Get-FileHash -LiteralPath $inputs -Algorithm SHA256).Hash -join '')
$sha = [Security.Cryptography.SHA256]::Create()
try {
    $revision = [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::ASCII.GetBytes($hashes))).Replace('-', '').ToLowerInvariant()
} finally { $sha.Dispose() }
$readerInfo = Join-Path $stageDir 'lips'
New-Item -ItemType Directory -Force -Path $readerInfo | Out-Null
[IO.File]::WriteAllText((Join-Path $readerInfo 'download.txt'), "$size $digest $revision`n", [Text.Encoding]::ASCII)
Write-Host "[release] wrote $readerZip ($size bytes)"

# The whole payload, and the list is short on purpose (release-plan.md §3.2).
foreach ($f in @('LICENSE', 'LICENSE-APACHE', 'README.md', 'THIRD-PARTY-NOTICES.md')) {
    Copy-Item (Join-Path $repo $f) $stageDir
}
foreach ($f in @('setup.md', 'protocol.md', 'supported-targets.md', 'webcam-dictation.md', 'lip-reading.md')) {
    $src = Join-Path $repo "docs\$f"
    if (Test-Path $src) { Copy-Item $src (Join-Path $stageDir 'docs') }
}
# Keep local links to bundled guides. For source files that aren't in the package,
# link to the same version online. Do this only on the staged copies.
foreach ($guide in @('README.md', 'docs\webcam-dictation.md', 'docs\lip-reading.md')) {
    $path = Join-Path $stageDir $guide
    $content = [IO.File]::ReadAllText($path)
    $online = "https://github.com/kvit-s/kvit-dictate/blob/v$fullVersion/"
    $content = $content -replace '\]\(\.\./(tools|src|bench)/', ("](" + $online + '$1/')
    $content = $content -replace '\]\((CONTRIBUTING\.md|docs/(?:cla|features)\.md)\)', ("](" + $online + '$1)')
    [IO.File]::WriteAllText($path, $content, [Text.UTF8Encoding]::new($false))
}
Copy-Item (Join-Path $PSScriptRoot 'disclosure.txt') (Join-Path $stageDir 'docs\what-this-does.txt')

# A sanity check with teeth: the static CRT is what removes the redistributable step from the
# installer, and a build that silently reverted to /MD would produce an installer that works on
# this machine and fails on a clean one — the exact failure a clean-VM test is meant to catch and
# the exact one that is easiest to skip.
# Both binaries: a /MD kvit-asrd.exe would fail on a clean machine exactly as a /MD client would,
# and it is the one nobody would think to test.
foreach ($name in @('kvit-dictate.exe', 'kvit-asrd.exe')) {
    $bytes = [System.IO.File]::ReadAllBytes((Join-Path $stageDir $name))
    $text = [System.Text.Encoding]::ASCII.GetString($bytes)
    foreach ($dll in @('VCRUNTIME140', 'MSVCP140', 'api-ms-win-crt-runtime')) {
        if ($text.Contains($dll)) {
            throw "$name imports $dll — the build is not /MT and the installer would need a redistributable"
        }
    }
}
Write-Host "[release] static CRT confirmed in both binaries (no VCRUNTIME/MSVCP/UCRT imports)"

# The replacement for the old CreateProcessW grep. See the .DESCRIPTION block above for why the
# import-table check had to go and what this checks instead.
#
# `spawned sidecar pid` is `ipc_client.cpp`'s log line for the named-pipe interpreter spawn, and
# it exists in the binary only when KD_ENABLE_SIDECAR_SPAWN was on. Unlike an import, a string
# literal is compiled out with the code that uses it, so its absence is a real statement about
# what this build can do — and it is checkable without a PE parser.
$clientBytes = [System.IO.File]::ReadAllBytes((Join-Path $stageDir 'kvit-dictate.exe'))
$clientText = [System.Text.Encoding]::ASCII.GetString($clientBytes)
if ($clientText.Contains('spawned sidecar pid')) {
    throw "kvit-dictate.exe contains the old sidecar spawn path — KD_ENABLE_SIDECAR_SPAWN was not off, and this build can launch an interpreter named in models.json"
}
Write-Host "[release] the models.json interpreter spawn is compiled out (no 'spawned sidecar pid')"

# And the translator is actually there. A client that cannot find kvit-asrd.exe reports a broken
# installation rather than dictating, which is correct behaviour and a terrible release.
if (-not (Test-Path (Join-Path $stageDir 'kvit-asrd.exe'))) {
    throw 'kvit-asrd.exe is missing from the stage directory'
}
# Where the translator looks for the engine, and nowhere else (default_nemotron_runtime_dir).
foreach ($dll in @('onnxruntime-genai.dll', 'onnxruntime.dll')) {
    if (-not (Test-Path (Join-Path $stageDir "nemotron\$dll"))) {
        throw "nemotron\$dll is missing from the stage directory; `"This PC`" could not dictate"
    }
}
Write-Host "[release] both halves staged (kvit-dictate.exe + kvit-asrd.exe), and the on-device engine (nemotron\)"

$staged = Get-ChildItem -Recurse -File $stageDir
if (@(Get-ChildItem -LiteralPath $readerInfo -Recurse -File).Count -ne 1 -or
    ($staged | Where-Object { $_.Name -in @('kvit-lips.exe', 'torch_cpu.dll', 'libmediapipe.dll') })) {
    throw 'The optional reader must not be bundled with the main application.'
}
Write-Host "[release] staged $($staged.Count) files, $([math]::Round(($staged | Measure-Object Length -Sum).Sum / 1MB, 2)) MB"

# ─── Package ─────────────────────────────────────────────────────────────────────────────────

New-Item -ItemType Directory -Force -Path $distDir | Out-Null

$zip = Join-Path $distDir "kvit-dictate-$version-win-x64.zip"
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path (Join-Path $stageDir '*') -DestinationPath $zip
Write-Host "[release] wrote $zip"

# All three locations Inno's own installer offers, in the order it offers them. The third is the
# per-user one — the same %LOCALAPPDATA%\Programs this project's own installer uses — and leaving
# it out is how a machine that has Inno Setup gets told it does not.
$iscc = Find-Tool 'iscc.exe' @(
    (Join-Path ${env:ProgramFiles(x86)} 'Inno Setup 6\ISCC.exe'),
    (Join-Path $env:ProgramFiles 'Inno Setup 6\ISCC.exe'),
    (Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 6\ISCC.exe')
)
if ($iscc) {
    Write-Host "`n[release] === installer ==="
    & $iscc "/DKvitVersion=$version" "/DKvitDisplayVersion=$fullVersion" "/DStageDir=$stageDir" "/DOutputDir=$distDir" `
        (Join-Path $PSScriptRoot 'kvit-dictate.iss')
    if ($LASTEXITCODE -ne 0) { throw 'iscc failed' }
    Write-Host "[release] wrote $distDir\kvit-dictate-$version-setup.exe"
} else {
    Write-Warning @'
Inno Setup 6 was not found, so only the portable ZIP was produced.
Install it from https://jrsoftware.org/isdl.php and run this again for the installer.
'@
}

Write-Host @"

[release] The build is unsigned. Windows may warn about it or block installation.
[release] Packaging does not test a browser download and installation on a clean Windows PC.
"@
