param([string]$Filter='*',[ValidatePattern('^moved-[0-9a-f]{8}$')][string]$Moved,[ValidatePattern('^show-[0-9a-f]{12}$')][string]$Fixture)
$ErrorActionPreference='Stop'
$studio=Split-Path -Parent $PSScriptRoot
$repo=Split-Path -Parent $studio
if($Fixture){ $repo=Join-Path $studio "validation\$Fixture" }
$probe=Join-Path $studio 'out\bin\Release\StudioSync.exe'
$root=Join-Path $studio 'Portable\Roundtable 2'
if($Moved) {
    $root=Join-Path $studio "validation\$Moved\Roundtable 2"
    if ((Get-FileHash -LiteralPath "$root\Roundtable2.exe").Hash -ne (Get-FileHash -LiteralPath "$studio\Portable\Roundtable 2\Roundtable2.exe").Hash) {throw 'Relocated executable differs from the portable package'}
}
$count=0
$unresolved=0
$env:QT_QPA_PLATFORM='offscreen'
foreach($folder in (Get-ChildItem "$repo\projects" -Directory -Filter $Filter)) {
    $source=Join-Path $folder.FullName ($folder.Name+'.rtp')
    if(!(Test-Path -LiteralPath $source -PathType Leaf)) {continue}
    $count++
    $sha=(Get-FileHash -LiteralPath $source).Hash
    $options='--audit-media',$root,$source
    if($Moved){$options+='--publish'}
    Write-Output $folder.Name
    & $probe @options | Where-Object {$_ -match '^(Media files|Unresolved|Verified local)'}
    $status=$LASTEXITCODE
    if((Get-FileHash -LiteralPath $source).Hash -ne $sha) {throw 'Original changed'}
    if($status -eq 2) {$unresolved++}
    elseif($status -ne 0){throw "Collection failed ($status)"}
}
if(!$count){throw 'No projects selected'}
if($unresolved){throw "Unresolved references in $unresolved project(s)"}
Write-Output "Verified $count project(s)"
