param([string]$Destination=(Join-Path $PSScriptRoot 'Portable\Roundtable 2'))
$ErrorActionPreference='Stop'
$root=Split-Path -Parent $PSScriptRoot
$from=Join-Path $root 'dev_defaults\comfy'
$target=[IO.Path]::GetFullPath((Join-Path $Destination 'assets\comfy'))
if (!$target.StartsWith("$PSScriptRoot\",[StringComparison]::OrdinalIgnoreCase)) {throw 'Use a separate Roundtable 2 folder.'}
if(!(Test-Path "$from\comfy_defaults.json")) {Write-Output 'Local show presets unavailable.';exit 0}
$defaults=Get-Content -LiteralPath "$from\comfy_defaults.json" -Raw -Encoding UTF8 | ConvertFrom-Json
[void][IO.Directory]::CreateDirectory($target)
foreach($name in 'SCAIL 2 FINAL V10.json','H3 SWAP simple.api.json','Export-Wide.png','Export-Close.png','timeline-white.png','gacha-timeline-template.json','gacha-timeline-template.rtp') {
    if(!(Test-Path -LiteralPath "$target\$name")) {Copy-Item -LiteralPath "$from\$name" -Destination $target}
}
$background='bkg loop.mp4'
if(Test-Path -LiteralPath $defaults.background -PathType Leaf) {
    if (!(Test-Path -LiteralPath "$target\$background")) {Copy-Item -LiteralPath $defaults.background -Destination "$target\$background"}
    $defaults.background=$background
} else { $defaults.background='' }
# The launcher is discovered locally at runtime. Never retain private
# drive paths from the reference editor's development configuration.
$defaults.PSObject.Properties.Remove('_comment')
$defaults.PSObject.Properties.Remove('launcher')
$defaults.PSObject.Properties.Remove('h3Launcher')
if(!(Test-Path -LiteralPath "$target\comfy_defaults.json")) {
    $data=$defaults | ConvertTo-Json -Depth 6
    [IO.File]::WriteAllText("$target\comfy_defaults.json",$data,[Text.UTF8Encoding]::new($false))
}
Write-Output "Staged local show templates and references in $target"
