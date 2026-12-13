param([switch]$Studio)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$bin = if ($Studio) { "$root\ROUNDTABLE_2\out\bin\Release" } else { "$root\build\bin\Release" }
$suites = @("timeline","timeline_edit","project_format","audio","audiofx","audio_mix_stream","audio_sync_match","playback_scheduler","transport","export_plan","export","comfy_workflow")
$label = if ($Studio) { "studio" } else { "reference" }
$dest = Join-Path $PSScriptRoot "..\validation\$label-$([guid]::NewGuid().ToString('N'))"
[void][IO.Directory]::CreateDirectory($dest)
$env:TEMP = [IO.Path]::GetFullPath($dest)
$env:TMP = $env:TEMP
$failed = @()
Push-Location -LiteralPath $dest
try {
    foreach ($suite in $suites) {
        $exe = "$bin\test_$suite.exe"
        if (!(Test-Path -LiteralPath $exe)) { $failed += $suite; continue }
        $result = Start-Process -FilePath $exe -ArgumentList '--gtest_color=no',"--gtest_output=json:$suite.json" -WorkingDirectory $env:TEMP -WindowStyle Hidden -RedirectStandardOutput "$env:TEMP\$suite.log" -RedirectStandardError "$env:TEMP\$suite.err" -PassThru -Wait
        if ($result.ExitCode) { $failed += $suite }
        Get-Content "$suite.log" -Tail 4 | Select-String 'PASSED|FAILED|SKIPPED'
    }
    $reports = Get-ChildItem -Filter '*.json' | Where-Object {$_.BaseName -in $suites}
    $summary = foreach ($file in $reports) {
        $r = Get-Content -Raw $file | ConvertFrom-Json
        [PSCustomObject]@{Suite=$file.BaseName; Tests=$r.tests;Failures=$r.failures;Disabled=$r.disabled;Skipped=@($r.testsuites.testsuite | Where-Object {$_.result -eq "SKIPPED"}).Count}
    }
    if (@($reports).Count -ne $suites.Count) {throw 'Incomplete test reports'}
    $summary | Format-Table
    $summary | Export-Csv 'summary.csv' -NoTypeInformation
} finally { Pop-Location }
Write-Output $dest
if ($failed) {throw "Failures in $failed"}
