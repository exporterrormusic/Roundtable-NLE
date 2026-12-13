param([Parameter(Mandatory=$true)][string]$Source,[string]$Runtime311="$env:USERPROFILE\miniconda3")
$ErrorActionPreference='Stop'
$dest=Join-Path $PSScriptRoot 'Portable\Roundtable 2'
. "$PSScriptRoot\worker-runtime.ps1"
$pack="$dest\runtimes\H3-staging"
$root="$pack\ComfyUI"
$scail="$dest\runtimes\ComfyUI_windows_portable\ComfyUI"
if(Test-Path -LiteralPath "$dest\runtimes\MiniMaxH3"){throw 'Existing H3 installation preserved'}
if([IO.DriveInfo]::new([IO.Path]::GetPathRoot($pack)).AvailableFreeSpace -lt 85GB) {throw 'Insufficient space to stage H3'}
if(!(Test-Path -LiteralPath "$Source\main.py") -or !(Test-Path -LiteralPath "$scail\bundled\BiRefNet\model.safetensors")){throw 'Requires the existing H3 source and local SCAIL pack'}
[void][IO.Directory]::CreateDirectory($root)
foreach($file in 'alembic.ini','comfyui_version.py','cuda_malloc.py','execution.py','folder_paths.py','hook_breaker_ac10a0.py','latent_preview.py','LICENSE','main.py','nodes.py','node_helpers.py','protocol.py','requirements.txt','server.py','pyproject.toml') {
    Copy-Item -LiteralPath "$Source\$file" -Destination $root
}
foreach($dir in 'alembic_db','api_server','app','blueprints','comfy','comfy_api','comfy_config','comfy_execution','comfy_extras','middleware','utils') {
    Copy-WorkerFiles "$Source\$dir" "$root\$dir"
}
foreach($name in 'ComfyUI-Fantastic-MiniMaxH3-PromptBuilder','comfyui-h3-oneclick-swap','ComfyUI-MiniMaxH3-Contex-Loop','ComfyUI-MiniMaxH3Mod','ComfyUI-KJNodes','ComfyUI-VideoHelperSuite','ComfyUI-INT8-Fast','roundtable_batch') {
    Copy-WorkerFiles "$Source\custom_nodes\$name" "$root\custom_nodes\$name"
}
$node=Join-Path $root 'custom_nodes\roundtable_batch\__init__.py'
$code=[IO.File]::ReadAllText($node)
$scailOnly='RoundtableReference, RoundtablePrepare, RoundtableGenerate, RoundtableLoadFrames, '
if(!$code.Contains($scailOnly)){throw 'Review H3 batch node registrations'}
# The SCAIL-specific preparation schema references GAP, which is not part of
# the H3 server. Keep H3 stash, unstash, cutout and alpha repair nodes.
[IO.File]::WriteAllText($node,$code.Replace($scailOnly,''),[Text.UTF8Encoding]::new($false))
Copy-WorkerFiles "$scail\custom_nodes\ComfyUI-JNK-Tiny-Nodes" "$root\custom_nodes\ComfyUI-JNK-Tiny-Nodes"
Copy-WorkerFiles "$scail\bundled\BiRefNet" "$root\bundled\BiRefNet"
$models=@('checkpoints\sam3.1_multiplex_fp16.safetensors','diffusion_models\minimax_h3_ref2va_pruned_int8_convrot.safetensors','loras\minimax_h3_DMAD_4step_full_lora_avg_rank_39_bf16.safetensors','text_encoders\qwen3vl_32b_minimax_h3_nvfp4_awq.safetensors','text_encoders\qwen3vl_8b_int8_convrot.safetensors','vae\minimax_h3_audio_vae_fp32.safetensors','vae\minimax_h3_video_vae_int8_convrot.safetensors','RMBG\ToonOut\birefnet_finetuned_toonout.pth')
foreach($model in $models) {
    $from=if($model.EndsWith('.pth')){"$scail\models\$model"}else{"$Source\models\$model"}
    $to="$root\models\$model"
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $to))
    if(!(Test-Path -LiteralPath $to) -or (Get-Item -LiteralPath $to).Length -ne (Get-Item -LiteralPath $from).Length){
        Copy-Item -LiteralPath $from -Destination $to
    }
    if((Get-FileHash -LiteralPath $to).Hash -ne (Get-FileHash -LiteralPath $from).Hash){throw "Invalid $model"}
    Write-Output "Verified $model"
}
Install-LocalPython $Runtime311 '311' "$Source\.venv" "$pack\python" '..\..\ComfyUI'
foreach($dir in 'input','output','user','temp'){[void][IO.Directory]::CreateDirectory("$root\$dir")}
Set-Content -LiteralPath "$pack\run_h3.bat" -Encoding Ascii -Value @(
    '@echo off','cd /d "%~dp0"',
    'set AIOHTTP_NOSENDFILE=1&& .\python\Scripts\python.exe -s .\ComfyUI\main.py --listen 127.0.0.1 --port 8188 --reserve-vram 6 --preview-method auto --disable-auto-launch --disable-api-nodes'
)
if((Resolve-Path -LiteralPath $pack).Path -ne "$dest\runtimes\H3-staging"){throw 'Unexpected staging location'}
Rename-Item -LiteralPath $pack -NewName 'MiniMaxH3'
Write-Output 'H3 staged. Verify node and model coverage before use.'
exit 0
