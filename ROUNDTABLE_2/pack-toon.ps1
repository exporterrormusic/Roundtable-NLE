param([string]$Pack=(Join-Path $PSScriptRoot 'Portable\Roundtable 2\runtimes\ComfyUI_windows_portable'),
      [string]$Snapshot=(Join-Path $env:USERPROFILE '.cache\huggingface\hub\models--ZhengPeng7--BiRefNet\snapshots\e2bf8e4460fc8fa32bba5ea4d94b3233d367b0e4'))
$ErrorActionPreference='Stop'
$parent=[IO.Path]::GetFullPath("$PSScriptRoot\Portable\Roundtable 2\runtimes")
$Pack=[IO.Path]::GetFullPath($Pack)
if((Split-Path -Parent $Pack) -ne $parent -or (Split-Path -Leaf $Pack) -notin 'SCAIL-staging','ComfyUI_windows_portable') {throw 'Use a local Roundtable 2 runtime'}
$node=Join-Path $Pack 'ComfyUI\custom_nodes\ComfyUI-JNK-Tiny-Nodes\nodes.py'
$target=Join-Path $Pack 'ComfyUI\bundled\BiRefNet'
$files=@{
    'birefnet.py'='208771AE626F653D64128FBF2D6AC9F8E645C5CC5E286258A73EC3322BBFE5EF'
    'BiRefNet_config.py'='E7B8C2A74F6CEA6A59553D517F71D47F2C1D90E670A13416AF17C25FE2F3DC52'
    'config.json'='C97EA21569DAF66B205491A4635147DD3BC42C7C168B89D7D75B53F67EF548AE'
    'model.safetensors'='9AB37426BF4DE0567AF6B5D21B16151357149139362E6E8992021B8CE356A154'
}
[void][IO.Directory]::CreateDirectory($target)
foreach($file in $files.Keys) {
    $dst=Join-Path $target $file
    if(!(Test-Path -LiteralPath $dst)) {
        $src=Join-Path $Snapshot $file
        if((Get-FileHash -LiteralPath $src).Hash -ne $files[$file]) {throw "Unexpected BiRefNet file $file"}
        [IO.File]::Copy($src,$dst,$false)
    }
    if(((Get-Item -LiteralPath $dst).Attributes -band [IO.FileAttributes]::ReparsePoint) -or (Get-FileHash -LiteralPath $dst).Hash -ne $files[$file]) {throw "Invalid portable copy of $file"}
}
$code=[IO.File]::ReadAllText($node)
$before='"ZhengPeng7/BiRefNet",'
$after='os.path.join(os.path.dirname(folder_paths.models_dir), "bundled", "BiRefNet"), local_files_only=True,'
if ($code.Contains($before)) {
    $code=$code.Replace($before,$after)
    [IO.File]::WriteAllText($node,$code,[Text.UTF8Encoding]::new($false))
}
if(!$code.Contains($after)) {throw 'Review the ToonOut model loader.'}
Write-Output 'Verified local BiRefNet model and implementation for ToonOut.'
