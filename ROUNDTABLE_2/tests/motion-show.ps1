param([Parameter(Mandatory)][ValidatePattern('^scail-[a-f0-9]{32}$')][string]$Calibration,[switch]$Installed)
$ErrorActionPreference='Stop'
$studio=Split-Path -Parent $PSScriptRoot
$sample=Join-Path $studio "validation\$Calibration"
$label="show-$([guid]::NewGuid().ToString('N').Substring(0,12))"
$run=Join-Path $studio "validation\$label"
$folder=Join-Path $run 'projects\Show'
$exe=Join-Path $studio 'out\bin\Release\StudioSync.exe'
if((Get-Item $exe).LastWriteTime -lt (Get-Item "$PSScriptRoot\MotionRoundTrip.h").LastWriteTime){throw 'Build StudioSync first'}
if(Test-Path -LiteralPath $run){throw 'Fixture already exists'}
[void][IO.Directory]::CreateDirectory($folder)
Copy-Item -LiteralPath "$sample\motion.mp4" -Destination "$folder\Performance.mp4"
Copy-Item -LiteralPath "$sample\motion_s153_16fps.mov" -Destination "$folder\Approved.mov"
$env:PATH="$env:SystemRoot\System32;$env:SystemRoot"
Write-Output $run
$p=Start-Process -FilePath $exe -ArgumentList '--motion-show',('"'+$folder+'"') -WorkingDirectory $run -WindowStyle Hidden -RedirectStandardOutput "$run\motion.log" -RedirectStandardError "$run\motion.err" -Wait -PassThru
Get-Content "$run\motion.log" -Tail 5
if($p.ExitCode -or !(Test-Path -LiteralPath "$folder\Show.rtp")) {
    Get-Content "$run\motion.err" -Tail 9
    throw "Motion workflow failed with code $($p.ExitCode)"
}
& "$PSScriptRoot\delivery.ps1" -Fixture $label -BuildTree:(-not $Installed) -Whole -Queue
if($LASTEXITCODE){exit $LASTEXITCODE}
