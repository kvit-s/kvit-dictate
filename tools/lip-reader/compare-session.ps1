# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
# Replay the held-out clips of a completed Dictate session. The expected text
# stays in this process. Only the clip paths go to the reader.
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Session,
    [string] $Model = "$env:LOCALAPPDATA\kvit-dictate\lips\model\flare-large.pt",
    [string] $Reader = "$PSScriptRoot\..\..\build-lip-reader\Release\kd_lip_reader.exe"
)

$ErrorActionPreference = 'Stop'
$report = Get-Content -LiteralPath (Join-Path $Session 'results.json') -Raw -Encoding UTF8 | ConvertFrom-Json
$rows = @($report.sentences)
if ($rows.Count -ne 20) { throw 'Expected the 20 test sentences in a completed session.' }
$clips = foreach ($row in $rows) {
    Join-Path $Session ('take-{0:D2}.npz' -f [int]$row.number)
}
$differences = 0
foreach ($phase in 'before', 'after') {
    $options = @()
    if ($phase -eq 'after') {
        $options = @('--personal', (Join-Path $Session 'personal.pt'))
    }
    $lines = @(& $Reader @options $Model @clips)
    if ($LASTEXITCODE -ne 0 -or $lines.Count -ne $rows.Count) {
        throw "Could not read all clips for the $phase comparison."
    }
    $equalCount = 0
    for ($i = 0; $i -lt $rows.Count; ++$i) {
        if ($lines[$i] -ceq $rows[$i].$phase) {
            ++$equalCount
        } else {
            ++$differences
            Write-Warning "Clip $($rows[$i].number) differs $phase training."
        }
    }
    Write-Output "$equalCount of $($rows.Count) transcripts match the saved results $phase training."
}
if ($differences) { throw "$differences transcripts differ from the saved results." }
