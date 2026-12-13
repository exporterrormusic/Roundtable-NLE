param([Parameter(Mandatory=$true)][string]$Source)
# Build a private portable pack from this installation's SCAIL workflow.
# Keep credentials, source control, previous jobs and other workflows out.
$ErrorActionPreference='Stop'
$target=Join-Path $PSScriptRoot 'Portable\Roundtable 2\runtimes'
$finished=Join-Path $target 'ComfyUI_windows_portable'
$pending=Join-Path $target 'SCAIL-staging'
$src=Join-Path $Source 'ComfyUI'
if (Test-Path -LiteralPath $finished) {throw 'A local runtime already exists. Keeping it intact.'}
if (!(Test-Path -LiteralPath "$Source\python_embeded\python.exe") -or !(Test-Path -LiteralPath "$src\main.py")) {throw 'Expected a Windows portable ComfyUI folder'}
[void][IO.Directory]::CreateDirectory("$pending\ComfyUI")
function Copy-ScailTree([string]$relative) {
    $sourceDir=Join-Path $Source $relative
    $destDir=Join-Path $pending $relative
    if (!(Test-Path -LiteralPath $sourceDir -PathType Container)) {throw "Missing $relative"}
    if ((Get-Item -LiteralPath $sourceDir).Attributes -band [IO.FileAttributes]::ReparsePoint) {throw "Unexpected linked folder $relative"}
    & robocopy $sourceDir $destDir /E /XJ /MT:6 /R:1 /W:1 /NP /NFL /NDL /NJH /NJS /XD .git .github .venv .vscode __pycache__ .pytest_cache .cache .ssh .aws /XF .env .env.* *.log *.pyc *.pyo *.bak *.key *.pfx *.sqlite *.db credentials.json secrets.json *.token .git-credentials
    if($LASTEXITCODE -ge 8) {throw "Could not stage $relative"}
    Write-Output "Staged $relative"
}
foreach($file in 'alembic.ini','comfyui_version.py','cuda_malloc.py','execution.py','folder_paths.py','hook_breaker_ac10a0.py','latent_preview.py','LICENSE','main.py','nodes.py','node_helpers.py','protocol.py','requirements.txt','server.py','pyproject.toml') {
    Copy-Item -LiteralPath "$src\$file" -Destination "$pending\ComfyUI"
}
foreach($dir in 'alembic_db','api_server','app','blueprints','comfy','comfy_api','comfy_config','comfy_execution','comfy_extras','middleware','utils') {
    Copy-ScailTree "ComfyUI\$dir"
}
foreach ($dir in 'comfyui-videohelpersuite','ComfyUI-JNK-Tiny-Nodes','comfyui-kjnodes','wan-scail2-gap','scail_fused_ffn','roundtable_batch') {
    Copy-ScailTree "ComfyUI\custom_nodes\$dir"
}
$models=@(
    'checkpoints\sam3.1_multiplex_int8_convrot_selective_fp16clip_fp32source.safetensors',
    'clip_vision\clip_vision_h.safetensors',
    'RMBG\ToonOut\birefnet_finetuned_toonout.pth',
    'text_encoders\umt5_xxl_fp8_e4m3fn_scaled.safetensors',
    'unet\wan2.1_14B_SCAIL_2_DPO1_lightx2v_rank128_1_int8_convrot_merged_00001_.safetensors',
    'vae\Wan2.1_VAE.safetensors'
)
foreach($model in $models) {
    $from=Join-Path "$src\models" $model
    $to=Join-Path "$pending\ComfyUI\models" $model
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $to))
    if (!(Test-Path -LiteralPath $to) -or (Get-Item -LiteralPath $from).Length -ne (Get-Item -LiteralPath $to).Length) {
        Copy-Item -LiteralPath $from -Destination $to
    }
    if ((Get-Item -LiteralPath $from).Length -ne (Get-Item -LiteralPath $to).Length) {throw "Incomplete copy $model"}
    Write-Output "Staged $model"
}
Copy-ScailTree 'python_embeded'
& "$PSScriptRoot\pack-toon.ps1" -Pack $pending
foreach($dir in 'input','output','user','temp') {[void][IO.Directory]::CreateDirectory("$pending\ComfyUI\$dir")}
Set-Content -Encoding ASCII -LiteralPath "$pending\run_nvidia_gpu.bat" -Value @(
    '@echo off',
    'cd /d "%~dp0"',
    '.\python_embeded\python.exe -s .\ComfyUI\main.py --windows-standalone-build --listen 127.0.0.1 --port 8188 --disable-api-nodes --disable-cuda-malloc --reserve-vram 6 --vram-headroom 6 --use-sage-attention --preview-method latent2rgb --disable-auto-launch'
)
if ((Resolve-Path -LiteralPath $pending).Path -ne "$PSScriptRoot\Portable\Roundtable 2\runtimes\SCAIL-staging") {throw 'Unexpected staging location'}
Rename-Item -LiteralPath $pending -NewName 'ComfyUI_windows_portable'
Write-Output "Local SCAIL runtime ready at $finished"
exit 0
