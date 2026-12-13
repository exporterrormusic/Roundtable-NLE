param([string]$Filter='*',[int]$Start=45,[ValidateRange(1,86400)][int]$Seconds=3,[ValidatePattern('^moved-[0-9a-f]{8}$')][string]$Moved,[switch]$Whole,[switch]$BuildTree,[switch]$Queue,[ValidatePattern('^show-[a-f0-9]{12}$')][string]$Fixture)
$ErrorActionPreference='Stop'
if ($Whole) {
    if ($PSBoundParameters.ContainsKey('Seconds') -or $PSBoundParameters.ContainsKey('Start')) {
        throw 'Use -Whole without -Start or -Seconds'
    }
    $Start=0
}
$studio=Split-Path -Parent $PSScriptRoot
$repo=Split-Path -Parent $studio
$program=if($BuildTree) {"$studio\out\bin\Release\Roundtable2.exe"} else {"$studio\Portable\Roundtable 2\Roundtable2.exe"}
$homeDir="$studio\Portable\Roundtable 2"
if ($Moved) {
    if ($BuildTree) {throw 'Choose either a relocated package or the build tree'}
    $homeDir=Join-Path $studio "validation\$Moved\Roundtable 2"
    $repo=$homeDir
    $program=Join-Path $homeDir 'Roundtable2.exe'
    if ((Get-FileHash -LiteralPath $program).Hash -ne (Get-FileHash -LiteralPath "$studio\Portable\Roundtable 2\Roundtable2.exe").Hash) {throw 'Relocated executable differs from the portable package'}
}
if ($Fixture) {
    if ($Moved) {throw 'Use a fixture or a relocated copy separately'}
    $repo=Join-Path $studio "validation\$Fixture"
}
$run=Join-Path $studio "validation\delivery-$([guid]::NewGuid().ToString('N'))"
[void][IO.Directory]::CreateDirectory($run)
$env:ROUNDTABLE_LOG_LEVEL='info'
$env:PATH="$env:SystemRoot\System32;$env:SystemRoot"
$failed=0
$count=0
Write-Output $run
foreach ($folder in (Get-ChildItem "$repo\projects" -Directory -Filter $Filter)) {
    $source=Join-Path $folder.FullName ($folder.Name + '.rtp')
    if(!(Test-Path -LiteralPath $source -PathType Leaf)) {continue}
    $count++
    $sha=(Get-FileHash -LiteralPath $source).Hash
    $file=Join-Path $run "$count.mp4"
    $report="$run\$count.log"
    $options='--capture-workspace',('"' + $run + '\' + $count + '.bin"'),'--check-gpu','--check-episode',('"' + $source + '"'),'--check-delivery',('"' + $file + '"'),$Start
    if($Whole) {$options += '--check-whole'}
    elseif($Seconds -ne 3) {$options += '--check-seconds',$Seconds}
    if($Queue) {$options += '--check-queue'}
    $p=Start-Process -FilePath $program -ArgumentList $options -WorkingDirectory $run -WindowStyle Hidden -PassThru -Wait
    if ((Get-FileHash -LiteralPath $source).Hash -ne $sha) {throw 'Original changed'}
    Copy-Item -LiteralPath "$(Split-Path -Parent $program)\logs\perf_log.txt" -Destination $report
    if($p.ExitCode -ne 0 -or !(Test-Path -LiteralPath $file) -or
        !(Select-String -LiteralPath $report -Pattern 'Delivery result true' -Quiet)) {
        Write-Output "$($folder.Name) failed with exit $($p.ExitCode)"
        (Select-String -LiteralPath $report -Pattern 'Delivery|\[error\]|\[critical\]'|Select-Object -Last 7).Line
        $failed++
        continue
    }
    $expectedSeconds=[double]$Seconds
    $expectedFrames=30*$Seconds
    if($Whole) {
        $message=Select-String -LiteralPath $report -Pattern 'Whole delivery expected ticks (\d+)'|Select-Object -First 1
        if(!$message){throw 'Missing timeline duration'}
        $ticks=[long]$message.Matches[0].Groups[1].Value
        $expectedSeconds=$ticks/48000.0
        $expectedFrames=[math]::Ceiling($ticks/1600.0)
    }
    $meta=& "$homeDir\ffprobe.exe" -v error -show_streams -of json $file | ConvertFrom-Json
    $v=$meta.streams | Where-Object codec_type -eq video | Select-Object -First 1
    $a=$meta.streams | Where-Object codec_type -eq audio | Select-Object -First 1
    if(!$a -or $v.width -ne 1920 -or $v.height -ne 1080 -or [int]$v.nb_frames -ne $expectedFrames -or
       [math]::Abs([double]$a.duration-$expectedSeconds) -gt 0.06 -or [math]::Abs([double]$v.duration-$expectedSeconds) -gt 0.04) {
        $meta.streams | Select-Object codec_name,width,height,nb_frames,duration
        $failed++
        continue
    }
    & "$homeDir\ffmpeg.exe" -v error -xerror -nostdin -i $file -map 0:v -vf 'scale=160:90' -f framemd5 "$run\$count.frames" -map 0:a -ac 1 -ar 48000 -f s16le "$run\$count.pcm"
    if($LASTEXITCODE) {throw "Decode failed"}
    $seen=[Collections.Generic.HashSet[string]]::new()
    $frameCount=0
    foreach ($line in [IO.File]::ReadLines("$run\$count.frames")) {
        if ($line.StartsWith('#')) {continue}
        [void]$seen.Add(($line -split ',')[-1].Trim())
        $frameCount++
    }
    $unique=$seen.Count
    $nonzero=0
    $samples=New-Object byte[] 96000
    $stream=[IO.File]::OpenRead("$run\$count.pcm")
    try {
        while (($size=$stream.Read($samples,0,$samples.Length)) -gt 0) {
            for($k=0;$k+1 -lt $size;$k+=192) {
                if([math]::Abs([int][BitConverter]::ToInt16($samples,$k)) -gt 128){$nonzero++}
            }
        }
    } finally { $stream.Dispose() }
    Write-Output "$($folder.Name) $($v.codec_name) $($a.codec_name) $frameCount frames, $unique distinct, $nonzero non-silent probes"
    if($frameCount -ne $expectedFrames -or $unique -lt 2 -or $nonzero -lt 2) {$failed++}
}
Write-Output "$count episodes, $failed delivery failures"
if(!$count -or $failed) {exit 1}
