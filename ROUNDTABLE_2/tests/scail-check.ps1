param([switch]$Render,[switch]$H3)
if($Render -and $H3){throw 'The synthetic renderer uses SCAIL only.'}
$ErrorActionPreference='Stop'
$studio=Split-Path -Parent $PSScriptRoot
$pack=Join-Path $studio 'Portable\Roundtable 2\runtimes\ComfyUI_windows_portable'
$engine='scail'
$launcher="$pack\run_nvidia_gpu.bat"
$interpreter="$pack\python_embeded\python.exe"
if($H3) {
    $engine='h3'
    $pack=Join-Path $studio 'Portable\Roundtable 2\runtimes\MiniMaxH3'
    $launcher="$pack\run_h3.bat"
    $interpreter="$pack\python\Scripts\python.exe"
    $env:AIOHTTP_NOSENDFILE='1'
}
$run=Join-Path $studio "validation\$engine-$([guid]::NewGuid().ToString('N'))"
[void][IO.Directory]::CreateDirectory($run)
$env:HF_HUB_OFFLINE='1'
$env:TRANSFORMERS_OFFLINE='1'
$env:HF_HOME=Join-Path $run 'models'
$env:PYTHONUNBUFFERED='1'
$env:PATH="$env:SystemRoot\System32;$env:SystemRoot"
$checker=[Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback,0)
$checker.Start()
$port=$checker.LocalEndpoint.Port
$checker.Stop()
$line=Get-Content -LiteralPath $launcher | Where-Object {$_ -match 'main.py'} | Select-Object -First 1
$argsText=($line.Substring($line.IndexOf(' -s ')+1)).Replace('--port 8188',"--port $port")
foreach ($sub in 'input','output','user','temp') {
    [void][IO.Directory]::CreateDirectory("$run\$sub")
}
$argsText += " --input-directory `"$run\input`" --output-directory `"$run\output`" --user-directory `"$run\user`" --temp-directory `"$run\temp`""
Write-Output "Checking runtime on loopback port $port in $run"
$p=Start-Process -FilePath $interpreter -ArgumentList $argsText -WorkingDirectory $pack -WindowStyle Hidden -PassThru -RedirectStandardOutput "$run\out.log" -RedirectStandardError "$run\err.log"
try {
    $deadline=(Get-Date).AddMinutes(10)
    $info=$null
    while((Get-Date) -lt $deadline -and !$p.HasExited) {
        try {
            $info=Invoke-RestMethod -Uri "http://127.0.0.1:$port/object_info" -TimeoutSec 10
            if($info) {break}
        } catch {}
        Start-Sleep -Seconds 2
    }
    if(!$info -or $p.HasExited) {
        Get-Content "$run\err.log" -Tail 12
        throw 'The packaged server did not start.'
    }
    $workflow=Join-Path $studio 'Portable\Roundtable 2\assets\comfy\SCAIL 2 FINAL V10.json'
    if(!(Test-Path -LiteralPath $workflow)) {throw 'SCAIL template is missing.'}
    $nodes=(Get-Content -LiteralPath $workflow -Raw -Encoding UTF8 | ConvertFrom-Json).nodes
    $needed=$nodes.type | Where-Object {$_ -ne 'MarkdownNote'} | Sort-Object -Unique
    $minimum=6
    if($H3){
        $workflow=Join-Path $studio 'Portable\Roundtable 2\assets\comfy\H3 SWAP simple.api.json'
        $graph=Get-Content -LiteralPath $workflow -Raw -Encoding UTF8 | ConvertFrom-Json
        $needed=@($graph.PSObject.Properties | ForEach-Object {$_.Value.class_type} | Where-Object {$_} | Sort-Object -Unique)
        if($needed.Count -lt 50){throw 'Incomplete H3 workflow'}
        $needed+=@('RoundtableStash','RoundtableUnstash')
        $needed=@($needed|Sort-Object -Unique)
        $minimum=8
    }
    if(Select-String -LiteralPath "$run\err.log" -Pattern 'An error occurred while retrieving information|IMPORT FAILED' -Quiet) {
        throw 'A custom node failed during startup or inventory'
    }
    $missing=@($needed | Where-Object {!$info.PSObject.Properties[$_]})
    foreach($name in 'birefnet.py','BiRefNet_config.py','config.json','model.safetensors') {
        $base=Get-Item -LiteralPath "$pack\ComfyUI\bundled\BiRefNet\$name"
        if(!$base.Length -or ($base.Attributes -band [IO.FileAttributes]::ReparsePoint)) {throw "Missing standalone file $name"}
    }
    $report=$info | ConvertTo-Json -Compress -Depth 35
    $models=Get-ChildItem "$pack\ComfyUI\models" -File -Recurse | Where-Object {$_.Extension -in '.pth','.safetensors'}
    $absent=@($models | Where-Object {!$report.Contains($_.Name)})
    Write-Output "$($needed.Count) workflow node types, $($models.Count) ComfyUI models and a local BiRefNet base."
    if($missing.Count) {Write-Output "Missing node registrations $missing"}
    if($absent.Count) {Write-Output "Models absent from node selectors $($absent.Name -join ', ')"}
    if($missing.Count -or $models.Count -lt $minimum -or $absent.Count) {throw 'Check the local node and model configuration.'}
    Write-Output "$engine workflow nodes and models available."
    if($Render) {
        $homeDir="$studio\Portable\Roundtable 2"
        $probe="$studio\out\bin\Release\StudioRender.exe"
        $timer=[Diagnostics.Stopwatch]::StartNew()
        $env:TEMP="$run\temp"
        $env:TMP=$env:TEMP
        & $probe $homeDir $run $port | Tee-Object -FilePath "$run\runner.log"
        if($LASTEXITCODE) {
            Get-Content "$run\err.log" -Tail 18
            throw "Render failed with $LASTEXITCODE"
        }
        $file=((Select-String -LiteralPath "$run\runner.log" -Pattern "^OUTPUT=" | Select-Object -Last 1).Line).Substring(7)
        $meta=& "$homeDir\ffprobe.exe" -v error -show_streams -of json $file | ConvertFrom-Json
        $video=$meta.streams | Where-Object codec_type -eq video | Select-Object -First 1
        $sound=$meta.streams | Where-Object codec_type -eq audio | Select-Object -First 1
        if(!$sound -or $video.codec_name -ne 'prores' -or $video.pix_fmt -notmatch 'yuva' -or
            $video.width -ne 1280 -or $video.height -ne 704 -or [int]$video.nb_frames -lt 16) {
            $meta.streams | Select-Object codec_name,pix_fmt,width,height,nb_frames,r_frame_rate
            throw "Unexpected shot streams"
        }
        & "$homeDir\ffmpeg.exe" -nostdin -v error -xerror -i $file -map 0:v -map 0:a -f null -
        if($LASTEXITCODE) {throw "Shot decode failed"}
        Write-Output "Rendered and decoded $($video.nb_frames) frames with $($video.pix_fmt) and $($sound.codec_name) audio in $($timer.Elapsed.TotalSeconds) seconds"
    }
} finally {
    if(!$p.HasExited) { $p.Kill(); $p.WaitForExit(12000) | Out-Null }
    $p.Dispose()
}
