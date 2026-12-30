# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
# Use the same pipe format as LipHelper. No webcam or lip reading model needed.
param([string]$Helper, [string]$Face)
$ErrorActionPreference = 'Stop'

function Send-CommandPacket($Command) {
    $bytes = [Text.Encoding]::UTF8.GetBytes(($Command | ConvertTo-Json -Compress))
    $writer.Write([int]$bytes.Length)
    $writer.Write([byte][char]'J')
    $writer.Write($bytes)
}

function Send-BlankFrames([int]$First, [int]$Count) {
    $pixels = [byte[]]::new(160 * 120 * 4)
    for ($i = $First; $i -lt $First + $Count; ++$i) {
        $writer.Write([int](20 + $pixels.Length))
        $writer.Write([byte][char]'V')
        $writer.Write([double]($i / 25.0))
        $writer.Write([int]160)
        $writer.Write([int]120)
        $writer.Write([int]640)
        $writer.Write($pixels)
    }
}

$folder = Join-Path ([IO.Path]::GetTempPath()) ('dictate-test-' + [guid]::NewGuid())
$proc = [Diagnostics.Process]::new()
$proc.StartInfo.FileName = $Helper
$proc.StartInfo.Arguments = 'serve'
$proc.StartInfo.UseShellExecute = $false
$proc.StartInfo.CreateNoWindow = $true
$proc.StartInfo.RedirectStandardInput = $true
$proc.StartInfo.RedirectStandardOutput = $true
try {
    # On a UTF-8 console, as on GitHub Actions, Windows PowerShell writes a byte order mark
    # to the helper before the first command. The helper reads it as a packet length.
    if ([Console]::InputEncoding.GetPreamble().Length) {
        [Console]::InputEncoding = [Text.UTF8Encoding]::new($false)
    }
    if (!$proc.Start()) { throw 'Could not start the helper.' }
    $response = $proc.StandardOutput.ReadToEndAsync()
    $writer = [IO.BinaryWriter]::new($proc.StandardInput.BaseStream)
    try {
        Send-CommandPacket @{do='load'; face=$Face}
        Send-CommandPacket @{do='open'; folder=$folder; mode='Mouth silently'}
        Send-CommandPacket @{do='take'; line=0}
        Send-BlankFrames 0 5
        Send-CommandPacket @{do='discard'}
        Send-CommandPacket @{do='take'; line=0}
        Send-BlankFrames 5 30
        Send-CommandPacket @{do='keep'}
        Send-BlankFrames 35 10
        Send-CommandPacket @{do='halt'}
        $writer.Close()
    } catch [IO.IOException] {
        throw "The helper stopped early. $($response.Result)"
    }
    if (!$proc.WaitForExit(15000)) { throw 'Timed out waiting for the helper.' }
    $events = @($response.Result.Split([char]10) | Where-Object { $_.Trim() } | ForEach-Object { $_ | ConvertFrom-Json })
    if ($proc.ExitCode -ne 0) { throw "Helper failed. $($events[-1].text)" }
    $actions = @($events | Where-Object { $_.event -ne 'view' })
    if (($actions.event -join ',') -ne 'ready,session,again,again,halted') { throw 'Wrong event order.' }
    if ($actions[1].lines.Count -ne 80 -or $actions[1].line -ne 0) { throw 'Bad initial prompt.' }
    if ($actions[2].reason -or $actions[3].reason -notmatch 'face') { throw 'Discard or lost face misreported.' }
    if (!($events | Where-Object { $_.event -eq 'view' -and !$_.face -and $_.fps -gt 24 })) {
        throw 'Missing frame rate or incorrect face detection.'
    }
    if (Get-ChildItem -LiteralPath $folder -Filter '*.npz') { throw 'Saved an invalid take.' }
} finally {
    if ($proc.Id -and !$proc.HasExited) { $proc.Kill() }
    $proc.Dispose()
    if (Test-Path -LiteralPath $folder) {
        Remove-Item -LiteralPath (Join-Path $folder 'plan.json') -ErrorAction SilentlyContinue
        [IO.Directory]::Delete($folder)
    }
}
