# Contributing to kvit-dictate

Before contributing code, read the [contributor agreement](docs/cla.md).
For installation and configuration, see the [Windows instructions](README.md)
and [setup guide](docs/setup.md).

The Windows app runs without elevation and never revises text it has already
inserted into another app. If the recognizer falls behind, the app reports
the problem instead of silently dropping audio. See the
[speech protocol](docs/protocol.md) for how the programs communicate.

---

## Licensing of contributions

The tree is split, deliberately:

| Path | Licence | Why |
|---|---|---|
| `src/`, `tests/`, `tools/` — the Windows client | **MPL-2.0** (`LICENSE`) | File-level copyleft. Modifications to these files come back; the files can still be combined into a larger work. |
| `docs/protocol.md`, `server/`, `bench/` — the protocol and the reference server | **Apache-2.0** (`LICENSE-APACHE`) | A protocol spec wants to spread without anyone reading a licence first, and the point of the network binding is to get other people writing servers. |

Copyleft where the value is, permissive where the adoption is.

Every source file carries its side's header. `tools/apply-license-headers.sh` adds them and
`tools/apply-license-headers.sh --check` verifies the tree; the check is expected to pass on
every commit.

### The contributor agreement, and why there is one

**By submitting a contribution you agree to the terms in `docs/cla.md`.** In short: you certify
the work is yours to give, and you grant the project's author a licence broad enough to
relicense your contribution — including under a proprietary licence — alongside the outbound
open-source licence above. Your contribution also stays available to everyone else under that
outbound licence; nothing here takes rights away from users.

This is more paperwork than a typo fix deserves and we know it. The honest reason it exists:
the option of a paid closed build later exists only while one party holds all the copyright, and
it ends quietly at the first merged pull request from somebody else. Retroactive relicensing is
a negotiation with everyone who ever contributed; agreeing up front is a checkbox. We would
rather state the trade plainly than discover it later.

If you do not want to agree, say so in the pull request. A bug report describing the fix is
always welcome and needs no agreement at all.

---

## Building

Requirements: Windows 10 1809+ or 11 (x64), Visual Studio 2022 with the C++ workload, and
CMake 3.24+. Keep the client and speech translator independent of third-party C++ libraries.
The [lip reader](tools/lip-reader/README.md) builds as a separate executable, always in
Release mode. Its first build needs network access to download the pinned native dependencies.
CTest includes its tests. The Windows build and the installed app do not need Python.

```
win-build.bat Release          :: configure, build, run ctest
win-build.bat Debug clean      :: wipe the binary directory first
```

The reference server needs CPython 3.12 or newer. Its `mock` backend uses
only the standard library.

## Testing

Run both suites before merging. The Windows client and Python server share
the protocol examples in `tests/fixtures/` so a change must work on both sides.
The full Python suite needs pytest for the [stability tests](server/tests/test_stability_fixtures.py).
The command below uses uv to provide pytest separately from the server's
runtime dependencies. After a Release build, run both commands from the project root.

```powershell
ctest --test-dir build-windows-msvc-release -C Release --output-on-failure
uv run --no-project --with pytest --python 3.12 --directory server python -m pytest -q -rs tests
```

If you already have pytest in a Python 3.12 or newer environment, you can
run `python -m pytest -q -rs tests` from `server/`. See section 7 of the
[server guide](server/README.md) for the mock and Silero tests.

### Windows clipboard

The [clipboard tests](tests/test_injector.cpp) use the Windows clipboard,
including when `win-build.bat` runs them. Save anything important elsewhere
first. Start with an empty clipboard or a short piece of plain text and
avoid copying anything during the run.

If a test fails at `scope.ok()`, it couldn't back up the clipboard before
trying to paste. Another program may have it open. The backup also fails
if the clipboard contains an unsupported format such as a bitmap or exceeds
the 4 MiB limit. After checking the clipboard, rerun just that suite.

```powershell
ctest --test-dir build-windows-msvc-release -C Release -R '^kd_tests[.]injector$' --output-on-failure
```

### Optional speech and text tests

Set these environment variables in the shell where you run the tests.
If a prerequisite is missing, the affected tests print a note and can still
count as passed. Use verbose output to see which cases ran.

| Test | Prerequisites |
|---|---|
| [Local English model](tests/test_asrd_nemotron.cpp) | Set `KD_NEMOTRON_RUNTIME` to the `nemotron` folder beside the installed or extracted app. Download the speech model in Settings. Set `KD_NEMOTRON_MODEL` only if the model is in a different folder. |
| Speech streaming | In addition to the runtime and model, set `KD_NEMOTRON_WAV` to a WAV file containing at least two seconds of speech in 16 kHz mono, 16-bit signed PCM. These tests run locally. |
| [Speech service](tests/test_asrd_session.cpp) | Set `KD_ASRD_SERVICE` to the [service base address](docs/setup.md#optional-speech-service). Set `KD_ASRD_MODEL` and `KD_ASRD_API_KEY` if needed. The test sends a generated tone and silence. The [startup test](tests/test_translator.cpp) also needs `kvit-asrd.exe` beside `kd_tests.exe`. |
| [Text cleanup](tests/test_normalizer.cpp) | Set `KD_NORMALIZER_URL` to the full cleanup URL, including the path. The test sends a fixed sample sentence. |

Use trusted test services. Providers may charge for requests. To run the
four relevant suites once each, use this PowerShell command.

```powershell
ctest --test-dir build-windows-msvc-release -C Release -R '^kd_tests[.](asrd_nemotron|asrd_session|translator|normalizer)$' -V
```

## Windows releases

To build a ZIP and installer locally, install Inno Setup and run
`packaging\windows\build-release.ps1` in PowerShell. The script builds the
programs, runs the tests, downloads and verifies the speech engine dependencies
and checks the files before packaging them.

Use PowerShell 7, Git and the GitHub CLI with write access to the repository.
Run `pwsh -NoProfile -File tools/release.ps1 preview` from the project folder
to see the next patch and minor versions without publishing. The preview lists
commits on GitHub's `main` since the latest published release and links to the
full comparison. It lists local commits awaiting a push separately. If there
are uncommitted files in your checkout, the preview shows the branch and each
file's status. Commit or set aside those changes on `main` before releasing.

Start on a clean `main`. Both commands below publish **all local commits on
`main`**, including any you haven't pushed to GitHub. Check the preview first.
If Git can't verify that local `main` includes every commit on GitHub's `main`,
the command stops before changing the version. Sync `main` and try again.

Before a release, update `packaging/windows/release-notes.md`, which becomes the
text of the GitHub release page. The heading `## Changes in 1.0.2` and any links
to tagged files must use the version you are about to release. Otherwise the
command stops before changing anything. The preview shows which version the
notes are ready for. GitHub makes the same check when you push a version tag
yourself, except for pre-releases such as `v1.1.0-rc1`.

| Command | Example starting at 1.0.1 |
|---|---|
| `pwsh -NoProfile -File tools/release.ps1 patch` | 1.0.2 |
| `pwsh -NoProfile -File tools/release.ps1 minor` | 1.1.0 |

Add `-DryRun` to preview the version without changing anything. The script reads
the highest stable tag on GitHub, updates only the version in `CMakeLists.txt`
and pushes the local commits and the version commit. GitHub Actions then builds,
tests and packages the app. When that passes, the command pushes the tag. The
tag starts a second, short run, which publishes the installer, portable ZIP, lip
reader ZIP and checksums from the first. The command follows both runs and
checks that all four files appeared on the release.

If the push or the connection to GitHub is interrupted, run the same command
again. It continues from the step that was interrupted.

When a test fails on GitHub, the build runs that test program once more. If it
passes the second time, the release continues, and the command names the test and
shows its output so that you can fix it. Local builds stop at the first failure.

If the build fails, no tag is created and the version stays available. The command
shows the failed tests with their output, or the compiler errors. Commit a fix and
run the same command again, or run it without a new commit to build the same one
again.

Run `pwsh -NoProfile -File tests/release.ps1` to test the script with simulated
Git and GitHub responses.

## What gets merged

* A change that makes a failure louder rather than rarer.
* A change that comes with the test that would have caught the bug.
* Documentation that corrects something this repository currently claims and gets wrong. The
  house style is to record the correction next to the mistake rather than quietly deleting it.

## What does not

* A third-party C++ dependency (see above).
* Anything that lets the client revise text it has already committed into the user's document.
* Anything that drops audio to relieve backpressure. Overload is fatal and loud by design;
  `docs/protocol.md` §9 explains why the alternative produces mysteriously bad transcription.
* A silent fallback where a loud failure belongs. If the app cannot do the thing, it says so.

## Reporting a security issue

Please report security issues privately using the contact address on
[kvit.app](https://kvit.app/). Include what you found and how to reproduce it.
Do not open a public issue.
