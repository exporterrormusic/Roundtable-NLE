param([string]$Cache=(Join-Path $env:USERPROFILE '.cache\huggingface\hub'))
# Copy the already-installed personal provider. The editor retains its consent
# check. This script never requests weights or uses a Hugging Face login.
$ErrorActionPreference='Stop'
$repo=Split-Path -Parent $PSScriptRoot
$dest=Join-Path $PSScriptRoot 'Portable\Roundtable 2'
. "$PSScriptRoot\worker-runtime.ps1"
$pkg='models--nyralabs--CrisperWhisper2.0_large'
$rev='f4334f6e8193f2691212d49b20fa12d370e13896'
$base="$dest\.voice-runtime\omnivoice-src\.venv"
$venv="$dest\.venv"
$bin="$venv\Scripts"
if(!(Test-Path "$base\Scripts\python311.dll") -or !(Test-Path "$Cache\$pkg\snapshots\$rev\model.safetensors")){throw 'This pack needs the installed OmniVoice runtime and cached personal model revision'}
if((Test-Path "$venv\pyvenv.cfg") -or ((Test-Path $venv) -and !(Test-Path "$venv\studio-crisper.txt"))){throw 'Keeping existing Python installation'}
[void][IO.Directory]::CreateDirectory($bin)
Set-Content -LiteralPath "$venv\studio-crisper.txt" -Encoding Ascii -Value $rev
Copy-Item -LiteralPath "$base\Scripts\python.exe" -Destination $bin
Copy-Item -Path "$base\Scripts\*.dll" -Destination $bin
foreach($part in 'crisperwhisper','crisperwhisper-2.0.2.dist-info') {
    Copy-WorkerFiles "$repo\.venv\Lib\site-packages\$part" "$venv\Lib\site-packages\$part"
}
$paths=@('.','..\Lib\site-packages','..\..\.voice-runtime\omnivoice-src\.venv\DLLs','..\..\.voice-runtime\omnivoice-src\.venv\Lib','..\..\.voice-runtime\omnivoice-src\.venv\Lib\site-packages','import site')
Set-Content -Encoding Ascii -LiteralPath "$bin\python311._pth" -Value $paths
$target="$venv\hub\$pkg"
[void][IO.Directory]::CreateDirectory("$target\refs")
[void][IO.Directory]::CreateDirectory("$target\snapshots\$rev")
foreach($leaf in 'added_tokens.json','config.json','generation_config.json','merges.txt','model.safetensors','normalizer.json','preprocessor_config.json','special_tokens_map.json','tokenizer.json','tokenizer_config.json','vocab.json'){
    $src="$Cache\$pkg\snapshots\$rev\$leaf"
    $to="$target\snapshots\$rev\$leaf"
    if(!(Test-Path -LiteralPath $to)){[IO.File]::Copy($src,$to,$false)}
    if(((Get-Item -LiteralPath $to).Attributes -band [IO.FileAttributes]::ReparsePoint) -or (Get-FileHash -LiteralPath $to).Hash -ne (Get-FileHash -LiteralPath $src).Hash){throw "Invalid local model file $leaf"}
}
[IO.File]::WriteAllText("$target\refs\main",$rev,[Text.Encoding]::ASCII)
Set-Content -LiteralPath "$bin\sitecustomize.py" -Encoding Ascii -Value @(
    'from pathlib import Path','import os','home = Path(__file__).resolve().parents[1]',
    'os.environ.update(HF_HOME=str(home), HF_HUB_CACHE=str(home / "hub"), HF_HUB_OFFLINE="1", TRANSFORMERS_OFFLINE="1")'
)
$env:PATH="$env:SystemRoot\System32;$env:SystemRoot"
& "$bin\python.exe" -B -s -c 'import sys,pathlib,crisperwhisper; from transformers import AutoProcessor,AutoModelForSpeechSeq2Seq; from huggingface_hub import constants; p=pathlib.Path(sys.executable).resolve().parents[1]; assert constants.HF_HUB_OFFLINE and pathlib.Path(constants.HF_HUB_CACHE).resolve()==p / sys.argv[1]' hub
if($LASTEXITCODE){throw 'Personal worker import or offline configuration failed'}
Write-Output 'Local personal files and imports verified. Consent remains with the user.'
exit 0
