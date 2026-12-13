param([string]$Destination = (Join-Path $PSScriptRoot 'out\bin\Release'))
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$dest = [IO.Path]::GetFullPath($Destination)
if (!$dest.StartsWith("$PSScriptRoot\",[StringComparison]::OrdinalIgnoreCase)) {throw 'Use a separate Roundtable 2 staging directory'}
function Copy-RoundtableTree([string]$Source,[string]$Target,[switch]$Seed) {
    if (!(Test-Path -LiteralPath $Source -PathType Container)) {throw "Missing $Source"}
    $extra = @()
    # Never overwrite a changed preset, local model or project during an update.
    if ($Seed) { $extra += '/XC','/XN','/XO' }
    & robocopy $Source $Target /E /XJ /R:1 /W:1 /NFL /NDL /NJH /NJS /NP @extra
    if ($LASTEXITCODE -ge 8) { throw "Copy failed for $Source" }
}
foreach ($d in 'assets','projects','settings','shaders','data','logs','models','src\core\ai') {
    [void][IO.Directory]::CreateDirectory((Join-Path $dest $d))
}
foreach ($d in 'characters','png_characters','backgrounds','NikkeBKG','presets','fonts','models','lib') {
    Copy-RoundtableTree "$repo\assets\$d" "$dest\assets\$d" -Seed
}
foreach ($name in 'character_metadata.json','default_layout.bin','nikke_backgrounds.json') {
    if (!(Test-Path "$dest\assets\$name")) { Copy-Item -LiteralPath "$repo\assets\$name" -Destination "$dest\assets" }
}
# The episodes use relative paths for the local studio backdrops and host footage.
# Only copy live video assets, not .orig backups or generated conversion caches.
[void][IO.Directory]::CreateDirectory("$dest\assets\videos")
Get-ChildItem -LiteralPath "$repo\assets\videos" -File | Where-Object {$_.Extension -in '.mp4','.mov','.mkv','.webm'} | ForEach-Object {
    $target = Join-Path "$dest\assets\videos" $_.Name
    if (!(Test-Path -LiteralPath $target)) {
        Copy-Item -LiteralPath $_.FullName -Destination $target
    }
}
Copy-RoundtableTree "$repo\models" "$dest\models" -Seed
Copy-Item "$repo\src\core\ai\*.py" -Destination "$dest\src\core\ai"
Copy-Item "$repo\icon.png","$repo\qt.conf","$repo\LICENSE.txt","$repo\NOTICES.md" -Destination $dest
$qt = "$repo\third_party\qt\6.8.3\msvc2022_64"
foreach ($module in 'Core','Gui','Widgets','Network','Svg','Test') {
    Copy-Item "$qt\bin\Qt6$module.dll" -Destination $dest
}
foreach ($plugin in 'platforms','imageformats','styles','tls','iconengines','networkinformation') {
    [void][IO.Directory]::CreateDirectory("$dest\$plugin")
    Get-ChildItem "$qt\plugins\$plugin\*.dll" | Where-Object {$_.Name -notmatch 'd\.dll$'} | Copy-Item -Destination "$dest\$plugin"
}
# Probing an earlier render can hold these DLLs open. Leave exact matches
# alone. A changed binary must still copy successfully or fail staging.
Get-ChildItem -LiteralPath "$repo\third_party\ffmpeg\bin" -File | Where-Object {
    $_.Extension -eq '.dll' -or $_.Name -in 'ffmpeg.exe','ffprobe.exe'
} | ForEach-Object {
    $target = Join-Path $dest $_.Name
    if (!(Test-Path -LiteralPath $target -PathType Leaf) -or
        (Get-FileHash -LiteralPath $target).Hash -ne (Get-FileHash -LiteralPath $_.FullName).Hash) {
        Copy-Item -LiteralPath $_.FullName -Destination $target
    }
}
if (Test-Path "$PSScriptRoot\out\shaders\*.spv") {
    Copy-Item "$PSScriptRoot\out\shaders\*.spv" -Destination "$dest\shaders"
}
Write-Output "Staged $dest"
exit 0
