param([Parameter(Mandatory)][ValidatePattern('^moved-[0-9a-f]{8}$')][string]$Moved,[string]$Filter="*")
$ErrorActionPreference='Stop'
$studio=Split-Path -Parent $PSScriptRoot
$root=Join-Path $studio "validation\$Moved\Roundtable 2"
$probe=Join-Path $root 'ffprobe.exe'
$decoder=Join-Path $studio 'out\bin\Release\StudioSync.exe'
$run=Join-Path $studio "validation\collected-frames-$([guid]::NewGuid().ToString('N'))"
[void][IO.Directory]::CreateDirectory($run)
$env:QT_QPA_PLATFORM='offscreen'
$checked=0
$skipped=0
$failed=0
Write-Output $run
foreach($file in (Get-ChildItem -LiteralPath "$root\projects" -Recurse -File -Filter $Filter)) {
    if($file.Extension -notin '.mp4','.mov','.mkv','.webm') {continue}
    $data=& $probe -v error -select_streams v:0 -show_entries stream=start_time,nb_frames,avg_frame_rate,r_frame_rate -of json $file.FullName
    if($LASTEXITCODE) {throw "Cannot inspect $($file.Name)"}
    $v=($data | ConvertFrom-Json).streams[0]
    # The current comparator requests picture 119 and assumes a constant frame period.
    $frames=[long]$v.nb_frames
    if($v -and !$frames) {
        # Matroska often omits nb_frames. Decode only a bounded prefix.
        $raw=& $probe -v error -select_streams v:0 -read_intervals '%+#160' -count_frames -show_entries stream=nb_read_frames -of json $file.FullName
        if($LASTEXITCODE) {throw "Cannot count frames for $($file.Name)"}
        $frames=[long]($raw | ConvertFrom-Json).streams[0].nb_read_frames
    }
    if(!$v -or $frames -lt 120 -or $v.avg_frame_rate -ne $v.r_frame_rate) {
        Write-Output "No suitable frame count or rate for $($file.Name)"
        $skipped++
        continue
    }
    $checked++
    $out="$run\$checked.txt"
    $p=Start-Process -FilePath $decoder -ArgumentList '--check-frames',('"'+$file.FullName+'"') -WindowStyle Hidden -WorkingDirectory $run -RedirectStandardOutput $out -RedirectStandardError "$run\$checked.err" -PassThru -Wait
    $ok=($p.ExitCode -eq 0 -and (Select-String -LiteralPath $out -SimpleMatch 'Frame comparisons 30, errors 0' -Quiet))
    if(!$ok) {$failed++}
    Write-Output "$checked $($file.Name) start $($v.start_time) passed $ok"
}
Write-Output "$checked videos tested, $skipped skipped, $failed failures"
if(!$checked -or $failed){exit 1}
