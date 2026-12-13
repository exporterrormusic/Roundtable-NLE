param([switch]$ReferenceEngine)
# Create a side-by-side local test installation. Never mirror or purge user data.
$ErrorActionPreference='Stop'
$repo=Split-Path -Parent $PSScriptRoot
$build=Join-Path $PSScriptRoot 'out\bin\Release'
$dest=Join-Path $PSScriptRoot 'Portable\Roundtable 2'
$exe=if ($ReferenceEngine) {'StudioCheck.exe'} else {'Roundtable2.exe'}
if (!(Test-Path -LiteralPath "$build\$exe")) {throw "Build $exe first"}
& powershell -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\stage.ps1" -Destination $dest
if ($LASTEXITCODE) {exit $LASTEXITCODE}
& powershell -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\show-assets.ps1" -Destination $dest
if ($LASTEXITCODE) {exit $LASTEXITCODE}
if (Test-Path -LiteralPath "$build\assets\OriginalLayouts.ini") {
    if (!(Test-Path -LiteralPath "$dest\assets\OriginalLayouts.ini")) {
        Copy-Item -LiteralPath "$build\assets\OriginalLayouts.ini" -Destination "$dest\assets"
    }
}
Copy-Item -Path "$build\shaders\*.spv" -Destination "$dest\shaders"
Copy-Item -Path "$build\cu*.dll" -Destination $dest
foreach($name in 'dxcompiler.dll','dxil.dll','opengl32sw.dll') {
    if (Test-Path "$repo\third_party\qt\6.8.3\msvc2022_64\bin\$name") {
        Copy-Item -LiteralPath "$repo\third_party\qt\6.8.3\msvc2022_64\bin\$name" -Destination $dest
    }
}
foreach($match in 'msvcp*.dll','vcruntime*.dll','concrt*.dll') {
    if(Test-Path "$build\$match") {Copy-Item -Path "$build\$match" -Destination $dest}
}
[void][IO.Directory]::CreateDirectory("$dest\runtimes")
Copy-Item -LiteralPath "$build\$exe" -Destination "$dest\Roundtable2.exe"
$origin=if ($ReferenceEngine) {'Reference Release libraries'} else {'Studio source build'}
Set-Content -LiteralPath "$dest\Build.txt" -Encoding UTF8 -Value @(
    "Roundtable 2 development build",
    $origin,
    "Run Roundtable2.exe in this folder. Use File > Open Working Copy for existing projects.",
    "The project file is copied. Original media remains linked.",
    "The optional local SCAIL runtime is discovered in runtimes\ComfyUI_windows_portable.",
    "See Window > Workspaces > Original Roundtable for imported Timeline layouts."
)
foreach ($file in 'platforms\qwindows.dll','Qt6Widgets.dll','models\ggml-small.bin','shaders\composite.comp.spv','ffmpeg.exe','assets\character_metadata.json') {
    if (!(Test-Path -LiteralPath "$dest\$file")) {throw "Missing $file"}
}
# The fresh-copy utility lives alongside the editor, outside its clone source.
Copy-Item -LiteralPath "$PSScriptRoot\copy-editor.ps1" -Destination "$PSScriptRoot\Portable"
Get-Content -LiteralPath "$PSScriptRoot\copy-editor.cmd" -Encoding UTF8 | Set-Content -LiteralPath "$PSScriptRoot\Portable\Copy Roundtable 2.cmd" -Encoding Ascii
$guide=Get-Content -LiteralPath "$PSScriptRoot\EDITOR.md" -Encoding UTF8 -Raw
$start=$guide.IndexOf("## Your Timeline layout")
$end=$guide.IndexOf("## Building and verification")
if ($start -ge 0 -and $end -gt $start) {
    $guide.Substring($start,$end-$start).Trim() | Set-Content -LiteralPath "$dest\Getting started.txt" -Encoding UTF8
}
# Launch from an unrelated current directory. Explicit capture mode uses temporary settings.
$env:ROUNDTABLE_LOG_LEVEL='info'
$env:ROUNDTABLE_ROOT=$repo
$env:PATH="$env:SystemRoot\System32;$env:SystemRoot"
$path=Join-Path $PSScriptRoot 'Portable\check.bin'
$result=Start-Process -FilePath "$dest\Roundtable2.exe" -ArgumentList '--capture-workspace',('"' + $path + '"'),'--check-gpu' -WorkingDirectory $PSScriptRoot -WindowStyle Hidden -Wait -PassThru
if($result.ExitCode -ne 0) {throw "Packaged GPU launch failed with $($result.ExitCode)"}
if(!(Select-String -Path "$dest\logs\perf_log.txt" -Pattern 'Roundtable 2 workspace check passed' -Quiet)) {throw "No workspace result"}
Write-Output "$dest\Roundtable2.exe passed the packaged GPU launch test."
