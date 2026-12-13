function Copy-WorkerFiles([string]$From,[string]$To) {
    if(!(Test-Path -LiteralPath $From -PathType Container)){throw "Cannot find $From"}
    if(!([IO.Path]::GetFullPath($To)).StartsWith("$dest\",[StringComparison]::OrdinalIgnoreCase)){throw 'Unexpected worker folder'}
    & robocopy $From $To /E /XJ /R:1 /W:1 /MT:4 /NFL /NDL /NJH /NJS /NP /XD .git .github .cache __pycache__ .pytest_cache .venv .aws .ssh site-packages-disabled /XF *.pyc *.log .env .env.* *.key *.pfx *.bak *.sqlite *.db *.token *.pdb *.pth __editable__* *credentials.json secrets.json direct_url.json
    if($LASTEXITCODE -ge 8){ throw "Copy failed for $From" }
}
function Install-LocalPython([string]$Base,[string]$Version,[string]$SourceEnv,[string]$TargetEnv,[string]$Code) {
    $bin=Join-Path $TargetEnv 'Scripts'
    [void][IO.Directory]::CreateDirectory($bin)
    foreach($file in 'python.exe','python3.dll',"python$Version.dll") {
        Copy-Item -LiteralPath "$Base\$file" -Destination $bin
    }
    foreach($file in 'LICENSE','LICENSE.txt','LICENSE_PYTHON.txt','vcruntime140.dll','vcruntime140_1.dll') {
        if(Test-Path -LiteralPath "$Base\$file") {Copy-Item -LiteralPath "$Base\$file" -Destination $bin}
    }
    if($Version -eq '311') {
        foreach($dll in 'libcrypto*.dll','libssl*.dll','libffi*.dll','libbz2*.dll','liblzma*.dll','libexpat*.dll','sqlite3.dll','zlib*.dll','bz2.dll','ffi*.dll','libzstd*.dll','expat.dll') {
            Get-ChildItem "$Base\Library\bin" -Filter $dll -File | Copy-Item -Destination $bin
        }
    }
    Copy-WorkerFiles "$Base\DLLs" "$TargetEnv\DLLs"
    & robocopy "$Base\Lib" "$TargetEnv\Lib" /E /XJ /R:1 /W:1 /MT:4 /NFL /NDL /NJH /NJS /NP /XD site-packages test __pycache__ idlelib /XF *.pyc *.log .env *.pth *.pdb
    if($LASTEXITCODE -ge 8){throw 'Failed to stage standard library'}
    Copy-WorkerFiles "$SourceEnv\Lib\site-packages" "$TargetEnv\Lib\site-packages"
    $paths=@('.','..\DLLs','..\Lib','..\Lib\site-packages')
    if($Code){$paths+=$Code}
    $paths+='import site'
    Set-Content -Encoding Ascii -LiteralPath "$bin\python$Version._pth" -Value $paths
    Write-Output "Bundled $TargetEnv"
}
