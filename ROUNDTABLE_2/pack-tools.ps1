param([string]$Runtime311="$env:USERPROFILE\miniconda3")
# Materialize the existing personal Windows workers. Only copy program files,
# packages and model weights. Never copy voice samples, jobs or environment files.
$ErrorActionPreference='Stop'
$repo=Split-Path -Parent $PSScriptRoot
$dest=Join-Path $PSScriptRoot 'Portable\Roundtable 2'
$offline=Join-Path $dest 'runtimes\corridorkey'
$voice=Join-Path $dest '.voice-runtime'
. "$PSScriptRoot\worker-runtime.ps1"
$ck='runtimes\corridorkey'
$base312="$repo\$ck\python\cpython-3.12.15-windows-x86_64-none"
if(!(Test-Path "$Runtime311\python311.dll") -or !(Test-Path "$base312\python312.dll")) {throw 'Missing local Python runtime'}
if([IO.DriveInfo]::new([IO.Path]::GetPathRoot($dest)).AvailableFreeSpace -lt 65GB) {throw 'Allow 65 GB of temporary free space for the worker pack.'}
foreach($family in 'omnivoice-src','fish-speech') {
    $module=if($family -eq 'fish-speech'){'fish_speech'}else{'omnivoice'}
    $src="$repo\.voice-runtime\$family"
    $target="$voice\$family"
    Copy-WorkerFiles "$src\$module" "$target\$module"
    foreach($name in 'LICENSE','pyproject.toml','README.md','.project-root') {
        if(Test-Path -LiteralPath "$src\$name") { Copy-Item -LiteralPath "$src\$name" -Destination $target }
    }
    Install-LocalPython $Runtime311 '311' "$src\.venv" "$target\.venv" '..\..'
    if($module -eq 'omnivoice') {
        Copy-WorkerFiles "$repo\.voice-runtime\models\omnivoice" "$voice\models\omnivoice"
    } else {
        Copy-WorkerFiles "$src\checkpoints\s2-pro" "$target\checkpoints\s2-pro"
        Copy-Item -LiteralPath "$src\checkpoints\s2-pro\codec.pth" -Destination "$target\checkpoints\s2-pro"
    }
}
Copy-WorkerFiles "$repo\third_party\corridorkey" "$dest\third_party\corridorkey"
Copy-WorkerFiles "$repo\tools\corridorkey" "$dest\tools\corridorkey"
Copy-WorkerFiles "$repo\$ck\models" "$offline\models"
Install-LocalPython $base312 '312' "$repo\$ck\venv" "$offline\venv" '..\..\..\..\third_party\corridorkey'
Copy-Item -LiteralPath "$repo\$ck\installed.txt" -Destination $offline
& python "$PSScriptRoot\prepare-workers.py"
if($LASTEXITCODE){throw 'Worker preparation failed'}
Write-Output 'Personal tools staged.'
exit 0
