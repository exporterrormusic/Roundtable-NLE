param([switch]$BuildTree,[string]$Filter='*',[switch]$SourceBuild)
if($BuildTree -and $SourceBuild) { throw 'Choose a single build to test.' }
$ErrorActionPreference='Stop'
$studio=Split-Path -Parent $PSScriptRoot
$repo=Split-Path -Parent $studio
$homeDir=if ($BuildTree -or $SourceBuild) {"$studio\out\bin\Release"} else {"$studio\Portable\Roundtable 2"}
$program=if ($BuildTree) {"$homeDir\StudioCheck.exe"} else {"$homeDir\Roundtable2.exe"}
$checks=Join-Path $studio "validation\open-$([guid]::NewGuid().ToString('N'))"
[void][IO.Directory]::CreateDirectory($checks)
$env:ROUNDTABLE_LOG_LEVEL='info'
$env:ROUNDTABLE_ROOT=$repo
$env:PATH="$env:SystemRoot\System32;$env:SystemRoot"
$failed=0
$count=0
foreach ($folder in (Get-ChildItem "$repo\projects" -Directory -Filter $Filter)) {
    $source=Join-Path $folder.FullName ($folder.Name + '.rtp')
    if(!(Test-Path -LiteralPath $source -PathType Leaf)) {continue}
    $count++
    $sha=(Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash
    $report=Join-Path $checks ($folder.Name + '.log')
    $workspace=Join-Path $checks ($folder.Name + '.bin')
    $result=Start-Process -FilePath $program -ArgumentList '--capture-workspace',('"' + $workspace + '"'),'--check-gpu','--check-episode',('"' + $source + '"') -WorkingDirectory $checks -WindowStyle Hidden -PassThru -Wait
    if ((Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash -ne $sha) { throw 'Episode changed during test' }
    Copy-Item -LiteralPath "$homeDir\logs\perf_log.txt" -Destination $report
    $issues=@(Select-String -Path $report -Pattern '\[error\]|\[critical\]')
    Write-Output "$($folder.Name) exit $($result.ExitCode), $($issues.Count) errors"
    (Select-String -Path $report -Pattern 'Working copy open|Workspace [0-9].*dispatch|workspace check passed').Line
    if($issues) {$issues.Line | Select-Object -First 3}
    if($result.ExitCode -ne 0 -or $issues -or !(Select-String -Path $report -Pattern 'Working copy open' -Quiet)) {$failed++}
}
Write-Output "$count episodes, $failed failures. Logs saved in $checks"
if(!$count -or $failed) {exit 1}
