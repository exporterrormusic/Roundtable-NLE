param([switch]$Full,[string]$Episode,[ValidatePattern("^moved-[0-9a-f]{8}$")][string]$Existing,[ValidatePattern('^show-[0-9a-f]{12}$')][string]$Fixture)
# Create a real fresh install without disturbing the editor's local settings.
$ErrorActionPreference='Stop'
$studio=Split-Path -Parent $PSScriptRoot
$stage=Join-Path $studio ("validation\moved-"+[guid]::NewGuid().ToString('N').Substring(0,8))
$drive=[IO.DriveInfo]::new([IO.Path]::GetPathRoot($stage))
$minimum=if($Full) {165GB} else {16GB}
if($Fixture){
    if($Episode){throw 'Select either an episode or a test show.'}
    $Episode='*'
    if(!(Test-Path -LiteralPath "$studio\validation\$Fixture\projects")) {throw 'Test show not found'}
}
if($Episode){$minimum+=8GB}
if($drive.AvailableFreeSpace -lt $minimum){throw 'Insufficient space for a separate test installation'}
if ($Existing) {
    $stage=Join-Path $studio "validation\$Existing"
    $existingRoot=Join-Path $stage 'Roundtable 2'
    if((Get-FileHash -LiteralPath "$existingRoot\Roundtable2.exe").Hash -ne (Get-FileHash -LiteralPath "$studio\Portable\Roundtable 2\Roundtable2.exe").Hash){throw 'Unverified test installation'}
    if(Get-ChildItem -LiteralPath "$existingRoot\projects" -Force){throw 'Expected a fresh test installation'}
} else {
[void][IO.Directory]::CreateDirectory($stage)
$copyArgs=@()
if(!$Full){$copyArgs+='-EditorOnly'}
& powershell -NoProfile -ExecutionPolicy Bypass -File "$studio\Portable\copy-editor.ps1" -Parent $stage @copyArgs
if($LASTEXITCODE) {throw 'Fresh copy failed'}
}
$app="$stage\Roundtable 2"
if(!$Full -and ((Test-Path "$app\.voice-runtime") -or (Test-Path "$app\runtimes\ComfyUI_windows_portable"))) {throw 'Unexpected runtime'}
$env:ROUNDTABLE_LOG_LEVEL='info'
$env:ROUNDTABLE_ROOT="$studio\Portable\Roundtable 2"
$env:PATH="$env:SystemRoot\System32;$env:SystemRoot"
$run=Start-Process -FilePath "$app\Roundtable2.exe" -ArgumentList '--capture-workspace',('"' + $stage + '\check.bin"'),'--check-gpu' -WorkingDirectory $studio -WindowStyle Hidden -PassThru -Wait
if($run.ExitCode -or !(Test-Path "$stage\check.bin") -or !(Select-String -LiteralPath "$app\logs\perf_log.txt" -Pattern 'Roundtable 2 workspace check passed' -Quiet)) {
    throw "Relocated editor failed with $($run.ExitCode)"
}
Write-Output "Verified fresh installation at $app"
if($Episode) {
    # Only use a directory freshly created by this run. Recheck the published
    # manifest before loading a new working copy under the relocated editor.
    $id=Split-Path -Leaf $stage
    $shell="$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"
    $fixtureArgs=@()
    if($Fixture){$fixtureArgs=@('-Fixture',$Fixture)}
    & $shell -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\media-audit.ps1" -Moved $id -Filter $Episode @fixtureArgs
    if($LASTEXITCODE) {throw 'Media collection failed'}
    $files=0
    foreach($folder in (Get-ChildItem -LiteralPath "$app\projects" -Directory)) {
        $manifest=Join-Path $folder.FullName 'Collected media.json'
        if(!(Test-Path -LiteralPath $manifest)) {continue}
        $media=Get-Content -LiteralPath $manifest -Encoding UTF8 -Raw | ConvertFrom-Json
        if($media.unresolved.Count) {throw 'Unresolved source in media manifest'}
        foreach($item in $media.files) {
            $path=Join-Path $folder.FullName $item.file
            if((Get-FileHash -LiteralPath $path).Hash -ne $item.sha256) {throw "Invalid copy of $($item.file)"}
            $files++
        }
    }
    if(!$files){throw 'No media copied'}
    Write-Output "Verified $files collected media hashes"
    $wholeArgs=@()
    if($Fixture){$wholeArgs=@('-Whole')}
    & $shell -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\delivery.ps1" -Moved $id @wholeArgs
    if($LASTEXITCODE) {throw 'Relocated episode export failed'}
}
exit 0
