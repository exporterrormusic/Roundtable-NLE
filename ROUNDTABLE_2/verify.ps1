$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$tools = "$repo\tools\cmake\cmake-3.31.6-windows-x86_64\bin"
$bin = "$PSScriptRoot\validation"
$release = "$PSScriptRoot\out\bin\Release"
if (!(Test-Path "$release\assets\character_metadata.json")) {throw 'Run stage.ps1 first'}
& "$tools\cmake.exe" -S "$PSScriptRoot\tests" -B $bin -G 'Visual Studio 17 2022' -A x64 "-DCMAKE_PREFIX_PATH=$repo\third_party\qt\6.8.3\msvc2022_64"
if ($LASTEXITCODE) {exit $LASTEXITCODE}
& "$tools\cmake.exe" --build $bin --config Release --parallel 2 -- "/flp:logfile=$bin/check.log;verbosity=normal"
if ($LASTEXITCODE) {exit $LASTEXITCODE}
& "$tools\ctest.exe" --test-dir $bin -C Release --output-on-failure
exit $LASTEXITCODE
