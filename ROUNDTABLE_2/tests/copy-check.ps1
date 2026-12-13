$ErrorActionPreference='Stop'
$studio=Split-Path -Parent $PSScriptRoot
$test=Join-Path $studio "validation\copy-$([guid]::NewGuid().ToString('N'))"
$app="$test\Roundtable 2"
$workers=@('.venv\Scripts\python.exe','runtimes\MiniMaxH3\run_h3.bat','runtimes\MiniMaxH3\python\Scripts\python.exe','runtimes\MiniMaxH3\ComfyUI\main.py','.voice-runtime\omnivoice-src\.venv\Scripts\python.exe','.voice-runtime\fish-speech\.venv\Scripts\python.exe','runtimes\corridorkey\venv\Scripts\python.exe','tools\corridorkey\roundtable_corridorkey.py','third_party\corridorkey\corridorkey\runtime.py')
foreach($name in $workers+@('runtimes\MiniMaxH3\ComfyUI\user\history.json','runtimes\H3-staging\partial.bin','runtimes\corridorkey\jobs\input.png','Roundtable2.exe','Qt6Widgets.dll','platforms\qwindows.dll','ffmpeg.exe','assets\character_metadata.json','shaders\composite.comp.spv','assets\OriginalLayouts.ini','logs\report.log','projects\test.rtp','settings\user.ini','data\TimingVoices\draft.wav','runtimes\ComfyUI_windows_portable\python_embeded\python.exe','runtimes\ComfyUI_windows_portable\ComfyUI\main.py','runtimes\ComfyUI_windows_portable\ComfyUI\user\history.txt')) {
    $p=Join-Path $app $name
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $p))
    Set-Content -LiteralPath $p -Value $name
}
Copy-Item -LiteralPath "$studio\copy-editor.ps1" -Destination $test
& powershell -NoProfile -STA -ExecutionPolicy Bypass -File "$test\copy-editor.ps1" -CheckPicker
if($LASTEXITCODE) {throw 'Copy profile form failed'}
foreach($kind in 'Full','WithoutH3','EditorOnly') {
    $parent="$test\$kind install"
    [void][IO.Directory]::CreateDirectory($parent)
    $extra=@()
    if($kind -eq 'WithoutH3') {$extra+='-WithoutH3'}
    if($kind -eq 'EditorOnly') {
        $extra+='-EditorOnly'
        # Simulate transient Windows locks in this disposable fixture only.
        $script=Get-Content -LiteralPath "$studio\copy-editor.ps1" -Raw -Encoding UTF8
        $rename='Rename-Item -LiteralPath $stage'
        if(!$script.Contains($rename)){throw 'Missing publish step'}
        $fault='if($attempt -eq 0){throw [IO.IOException]::new("Sharing violation")}; if($attempt -eq 1){throw [UnauthorizedAccessException]::new("Temporary access denial")}; '
        Set-Content -LiteralPath "$test\copy-editor.ps1" -Value $script.Replace($rename,$fault+$rename) -Encoding UTF8
    }
    & powershell -NoProfile -ExecutionPolicy Bypass -File "$test\copy-editor.ps1" -Parent $parent @extra
    if($LASTEXITCODE) {throw 'Copy utility failed'}
    $folder="$parent\Roundtable 2"
    if(!(Test-Path -LiteralPath "$folder\assets\OriginalLayouts.ini")) {throw 'Missing layouts'}
    if((Test-Path -LiteralPath "$folder\runtimes\ComfyUI_windows_portable\ComfyUI\main.py") -ne ($kind -ne 'EditorOnly')) {throw 'Wrong runtime selection'}
    foreach($worker in $workers) {
        if((Test-Path -LiteralPath "$folder\$worker") -ne ($kind -ne 'EditorOnly' -and !($kind -eq 'WithoutH3' -and $worker.StartsWith('runtimes\MiniMaxH3\')))) {throw "Wrong worker selection $worker"}
    }
    foreach($name in 'runtimes\MiniMaxH3\ComfyUI\user\history.json','runtimes\H3-staging\partial.bin','runtimes\corridorkey\jobs\input.png','projects\test.rtp','settings\user.ini','logs\report.log','data\TimingVoices\draft.wav','runtimes\ComfyUI_windows_portable\ComfyUI\user\history.txt') {
        if(Test-Path -LiteralPath "$folder\$name") {throw "Unexpected personal file $name"}
    }
    Set-Content -LiteralPath "$folder\projects\keep.rtp" -Value 'existing'
    $ErrorActionPreference="Continue"
    & powershell -NoProfile -ExecutionPolicy Bypass -File "$test\copy-editor.ps1" -Parent $parent 2>&1 | Out-Null
    $ErrorActionPreference="Stop"
    if(!$LASTEXITCODE -or (Get-Content "$folder\projects\keep.rtp") -ne 'existing') {throw 'Existing install guard failed'}
}
Write-Output 'Verified three copy modes, excluded personal folders and existing install guard.'
exit 0
