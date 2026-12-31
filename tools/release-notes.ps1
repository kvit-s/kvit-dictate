# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

# Check that the release notes are for this version. Print the problem, or nothing if they are.
# tools/release.ps1 and .github/workflows/release.yml both use this.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Version)

# The heading and the guide links contain the version. GitHub shows this file as written.
$file = 'packaging/windows/release-notes.md'
$notes = [IO.File]::ReadAllText((Join-Path $PSScriptRoot '..' $file))
$heading = if ($notes -cmatch '(?m)^## Changes in (\d+\.\d+\.\d+)\s*$') { $Matches[1] }
if (!$heading) { return "$file has no '## Changes in $Version' heading." }
if ($heading -cne $Version) { return "$file describes $heading, not $Version." }
foreach ($link in [regex]::Matches($notes, 'kvit-dictate/(?:blob|tree)/v(\d+\.\d+\.\d+)/')) {
    $linked = $link.Groups[1].Value
    if ($linked -cne $Version) { return "$file links to files from v$linked, not v$Version." }
}
