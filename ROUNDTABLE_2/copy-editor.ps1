param([string]$Parent,[switch]$EditorOnly,[switch]$WithoutH3,[switch]$CheckPicker)
$ErrorActionPreference='Stop'
$source=Join-Path $PSScriptRoot 'Roundtable 2'
if(!(Test-Path -LiteralPath "$source\Roundtable2.exe")) {throw 'Keep this utility next to the Roundtable 2 folder.'}
if(!$Parent) {
    Add-Type -AssemblyName System.Windows.Forms
    [Windows.Forms.Application]::EnableVisualStyles()
    if(!$EditorOnly -and !$WithoutH3 -and (Test-Path "$source\runtimes\ComfyUI_windows_portable\ComfyUI\main.py")) {
        $hasH3=Test-Path "$source\runtimes\MiniMaxH3\run_h3.bat"
        $dialog=New-Object Windows.Forms.Form
        $dialog.Text='Copy Roundtable 2'
        $dialog.StartPosition='CenterScreen'
        $dialog.FormBorderStyle='FixedDialog'
        $dialog.MaximizeBox=$false
        $dialog.MinimizeBox=$false
        $dialog.Font=[Drawing.Font]::new('Segoe UI',10)
        $dialog.AutoScaleMode='Dpi'
        $dialog.BackColor=[Drawing.ColorTranslator]::FromHtml('#24272b')
        $dialog.ForeColor=[Drawing.Color]::WhiteSmoke
        $layout=New-Object Windows.Forms.FlowLayoutPanel
        $layout.AutoSize=$true
        $layout.AutoSizeMode='GrowAndShrink'
        $layout.FlowDirection='TopDown'
        $layout.WrapContents=$false
        $layout.Padding=[Windows.Forms.Padding]::new(20)
        $dialog.AutoSize=$true
        $dialog.AutoSizeMode='GrowAndShrink'
        $dialog.Controls.Add($layout)
        $intro=New-Object Windows.Forms.Label
        $intro.AutoSize=$true
        $intro.Text='Create a fresh installation'
        $intro.Font=[Drawing.Font]::new('Segoe UI Semibold',14)
        $layout.Controls.Add($intro)
        $note=New-Object Windows.Forms.Label
        $note.AutoSize=$true
        $note.ForeColor=[Drawing.Color]::LightGray
        $note.Text='Projects, settings and job history stay on this computer.'
        $layout.Controls.Add($note)
        $choices=[ordered]@{}
        if($hasH3){$choices.Full='Full installation including MiniMax H3     |     Allow 165 GB'}
        $choices.Standard='Editor, SCAIL, voice tools and CorridorKey     |     Allow 90 GB'
        $choices.Editor='Editor, show assets and Whisper     |     Allow 10 GB'
        foreach($item in $choices.GetEnumerator()){
            $choice=New-Object Windows.Forms.RadioButton
            $choice.AutoSize=$true
            $choice.Margin=[Windows.Forms.Padding]::new(4,13,4,3)
            $choice.Name=$item.Key
            $choice.Text=$item.Value
            $layout.Controls.Add($choice)
        }
        $layout.Controls['Standard'].Checked=$true
        $go=New-Object Windows.Forms.Button
        $go.Text='Choose folder...'
        $go.FlatStyle='Flat'
        $go.AutoSize=$true
        $go.Margin=[Windows.Forms.Padding]::new(4,20,4,2)
        $go.BackColor=[Drawing.ColorTranslator]::FromHtml('#245c93')
        $go.DialogResult='OK'
        $dialog.AcceptButton=$go
        $layout.Controls.Add($go)
        try {
            if($CheckPicker){
                if(!$layout.Controls['Standard'].Checked -or !$layout.Controls['Editor'] -or ($hasH3 -and !$layout.Controls['Full'])){throw 'Missing installation choices'}
                Write-Output 'Verified copy choices.'
                exit 0
            }
            if($dialog.ShowDialog() -ne [Windows.Forms.DialogResult]::OK) {exit 0}
            $EditorOnly=$layout.Controls['Editor'].Checked
            $WithoutH3=$layout.Controls['Standard'].Checked
        } finally {$dialog.Dispose()}
    }
    if($CheckPicker){throw 'The test installation has no local tools'}
    $picker=New-Object System.Windows.Forms.FolderBrowserDialog
    $space=if($EditorOnly){'10 GB'}elseif(!$WithoutH3 -and (Test-Path "$source\runtimes\MiniMaxH3\run_h3.bat")){'165 GB'}else{'90 GB'}
    $picker.Description="Choose where to create a fresh Roundtable 2 folder. Allow $space of free space for this copy. Your projects and local settings stay in the current installation."
    try {
        if($picker.ShowDialog() -ne [Windows.Forms.DialogResult]::OK) {exit 0}
        $Parent=$picker.SelectedPath
    } finally {$picker.Dispose()}
}
$base=Get-Item -LiteralPath $Parent
if(!$base.PSIsContainer -or $base.PSProvider.Name -ne 'FileSystem') {throw 'Choose an existing folder.'}
$target=Join-Path $base.FullName 'Roundtable 2'
if(Test-Path -LiteralPath $target) {throw "Already exists. Choose an empty location to preserve $target."}
$source=[IO.Path]::GetFullPath($source)
$walk=$base
while($walk) {
    if($walk.FullName -eq $source -or ($walk.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'Choose a regular folder outside the installation.'
    }
    $walk=$walk.Parent
}
$stage=Join-Path $base.FullName ("Roundtable-copy-"+[guid]::NewGuid().ToString('N'))
[void][IO.Directory]::CreateDirectory($stage)
$runtime="$source\runtimes\ComfyUI_windows_portable\ComfyUI"
$exclude=@("$source\projects","$source\settings","$source\data","$source\logs",
    "$runtime\input","$runtime\output","$runtime\user","$runtime\temp","__pycache__")
$exclude+="$source\runtimes\corridorkey\jobs"
foreach($hidden in 'input','output','user','temp') {$exclude+="$source\runtimes\MiniMaxH3\ComfyUI\$hidden"}
$exclude+=@("$source\runtimes\H3-staging","$source\runtimes\SCAIL-staging")
if($WithoutH3){$exclude+="$source\runtimes\MiniMaxH3"}
$exclude+=@("$source\.voice-runtime\huggingface","$source\.venv\hub\.locks")
if($EditorOnly) {$exclude+=@("$source\runtimes","$source\.voice-runtime","$source\.venv","$source\third_party\corridorkey","$source\tools\corridorkey")}
Write-Host "Copying to $target. Your original installation will stay intact."
& robocopy $source $stage /E /XJ /R:1 /W:2 /MT:4 /NDL /NFL /NP /XD @exclude /XF *.log *.dmp
if($LASTEXITCODE -ge 8) {throw "Copy incomplete. Staging folder is $stage"}
foreach($dir in 'projects','settings','data','logs','runtimes') {
    [void][IO.Directory]::CreateDirectory((Join-Path $stage $dir))
}
$critical=@('Roundtable2.exe','Qt6Widgets.dll','platforms\qwindows.dll','ffmpeg.exe','assets\character_metadata.json','shaders\composite.comp.spv')
if(!$EditorOnly -and (Test-Path -LiteralPath "$runtime\main.py")) {
    $critical+='runtimes\ComfyUI_windows_portable\ComfyUI\main.py'
    $critical+='runtimes\ComfyUI_windows_portable\python_embeded\python.exe'
}
if(!$EditorOnly -and !$WithoutH3 -and (Test-Path "$source\runtimes\MiniMaxH3\run_h3.bat")) {
    $critical+=@('runtimes\MiniMaxH3\run_h3.bat','runtimes\MiniMaxH3\python\Scripts\python.exe','runtimes\MiniMaxH3\ComfyUI\main.py')
}
if(!$EditorOnly) {
    foreach($entry in '.venv\Scripts\python.exe','.voice-runtime\omnivoice-src\.venv\Scripts\python.exe','.voice-runtime\fish-speech\.venv\Scripts\python.exe','runtimes\corridorkey\venv\Scripts\python.exe','tools\corridorkey\roundtable_corridorkey.py','third_party\corridorkey\corridorkey\runtime.py') {
        if(Test-Path -LiteralPath "$source\$entry" -PathType Leaf) {$critical+=$entry}
    }
}
foreach($part in $critical) {
    $a=Get-FileHash -LiteralPath (Join-Path $source $part)
    $b=Get-FileHash -LiteralPath (Join-Path $stage $part)
    if(!$a.Hash -or $a.Hash -ne $b.Hash) {throw "Verification failed for $part"}
}
# Recently copied DLLs may briefly be held open. Keep the verified files
# together and retry only the final same-parent rename.
for($attempt=0; $attempt -le 8; $attempt++) {
    $item=Get-Item -LiteralPath $stage
    if(!$item.PSIsContainer -or $item.Parent.FullName -ne $base.FullName -or
        ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
        $item.Name -notmatch '^Roundtable-copy-[0-9a-f]{32}$' -or
        (Split-Path -Parent $target) -ne $base.FullName) {throw 'Unexpected staging location'}
    if(Test-Path -LiteralPath $target) {throw "A folder already exists at $target. Verified files remain at $stage."}
    try {
        Rename-Item -LiteralPath $stage -NewName 'Roundtable 2' -ErrorAction Stop
        break
    } catch [System.IO.IOException],[System.UnauthorizedAccessException] {
        if($attempt -ge 8 -or (Test-Path -LiteralPath $target)) {
            throw "Unable to rename the verified copy at $stage. The original is intact. $($_.Exception.Message)"
        }
        Start-Sleep -Milliseconds ([math]::Min(1800,200*($attempt+1)))
    }
}
Write-Host "Ready. Open $target\Roundtable2.exe"
exit 0
