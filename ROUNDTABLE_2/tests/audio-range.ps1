param([switch]$Studio)
$ErrorActionPreference='Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$work = Join-Path $root "ROUNDTABLE_2\validation\audio-$([guid]::NewGuid().ToString('N'))"
[void][IO.Directory]::CreateDirectory($work)
$env:TEMP = $work
$env:TMP = $work
$env:ROUNDTABLE_EXPORT_PROFILE_SECONDS='10'
$failed=0
$checked=0
$exe=if ($Studio) { "$root\ROUNDTABLE_2\out\bin\Release\test_export.exe" } else { "$root\build\bin\Release\test_export.exe" }
Get-ChildItem -LiteralPath "$root\projects" -Directory | ForEach-Object {
    $source = Join-Path $_.FullName ($_.Name + '.rtp')
    if (Test-Path -LiteralPath $source) {
        $env:ROUNDTABLE_EXPORT_PROFILE_PROJECT = Join-Path $work ($_.Name + '.rtp')
        Copy-Item -LiteralPath $source -Destination $env:ROUNDTABLE_EXPORT_PROFILE_PROJECT
        $log=Join-Path $work ($_.Name + '.log')
        $result = Start-Process -FilePath $exe -ArgumentList '--gtest_filter=ExportProject.OptionalProjectAudioRange' -WorkingDirectory $root -WindowStyle Hidden -RedirectStandardOutput $log -RedirectStandardError "$log.err" -PassThru -Wait
        $checked++
        if ($result.ExitCode -or !(Select-String -Path $log -Pattern 'EXPORT_AUDIO_PROFILE' -Quiet)) { $failed++ }
        Write-Output $_.Name
        Get-Content $log | Select-String 'EXPORT_AUDIO_PROFILE|FAILED'
    }
}
if(!$checked) {throw 'No episodes found'}
exit $failed
