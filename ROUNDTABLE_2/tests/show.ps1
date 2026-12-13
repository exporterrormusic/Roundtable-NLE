param([switch]$Installed,[switch]$Queue)
$ErrorActionPreference='Stop'
$studio=Split-Path -Parent $PSScriptRoot
$label="show-$([guid]::NewGuid().ToString('N').Substring(0,12))"
$run=Join-Path $studio "validation\$label"
[void][IO.Directory]::CreateDirectory($run)
$folder=Join-Path $run 'projects\Show'
$exe=Join-Path $studio 'out\bin\Release\StudioSpeech.exe'
if((Get-Item $exe).LastWriteTime -lt (Get-Item "$PSScriptRoot\ShowRoundTrip.h").LastWriteTime){throw 'Rebuild StudioSpeech first'}
$env:PATH="$env:SystemRoot\System32;$env:SystemRoot"
Write-Output $run
$p=Start-Process -FilePath $exe -ArgumentList '--show',('"'+$folder+'"') -WorkingDirectory $run -WindowStyle Hidden -RedirectStandardOutput "$run\speech.log" -RedirectStandardError "$run\speech.err" -Wait -PassThru
Get-Content "$run\speech.log" -Tail 6
if($p.ExitCode -or !(Test-Path -LiteralPath "$folder\Show.rtp")) {
    Get-Content "$run\speech.err" -Tail 10
    throw "Show workflow failed with code $($p.ExitCode)"
}
& "$PSScriptRoot\delivery.ps1" -Fixture $label -BuildTree:(-not $Installed) -Whole -Queue:$Queue
if($LASTEXITCODE){exit $LASTEXITCODE}
