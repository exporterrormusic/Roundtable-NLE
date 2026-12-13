# Exercise the real hidden Qt dock widgets at common Windows UI scales.
$ErrorActionPreference='Stop'
$studio=Split-Path -Parent $PSScriptRoot
$folder=Join-Path $studio 'out\bin\Release'
$run=Join-Path $studio "validation\docks-$([guid]::NewGuid().ToString('N'))"
[void][IO.Directory]::CreateDirectory($run)
$env:QT_SCALE_FACTOR_ROUNDING_POLICY='PassThrough'
$env:QT_QPA_PLATFORM='windows'
$failed=0
Write-Output $run
foreach ($scale in '1','1.25','1.5','1.75','2') {
    $env:QT_SCALE_FACTOR=$scale
    $result=Start-Process -FilePath "$folder\StudioDocks.exe" -WorkingDirectory $run -WindowStyle Hidden -Wait -PassThru
    if($result.ExitCode -ne 0){
        Write-Output "Dock failure at $scale ($($result.ExitCode))"
        $failed++
    } else {Write-Output "Dock tests passed at $scale"}
}
if($failed){exit 1}
