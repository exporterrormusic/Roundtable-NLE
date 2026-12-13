$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$cmake = Join-Path $root 'tools/cmake/cmake-3.31.6-windows-x86_64/bin/cmake.exe'
$qt = Join-Path $root 'third_party/qt/6.8.3/msvc2022_64'
$bin = Join-Path $PSScriptRoot 'build'
& $cmake -S $PSScriptRoot -B $bin -G 'Visual Studio 17 2022' -A x64 "-DCMAKE_PREFIX_PATH=$qt"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& $cmake --build $bin --config Release --parallel
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& (Join-Path (Split-Path $cmake) 'ctest.exe') --test-dir $bin -C Release --output-on-failure
exit $LASTEXITCODE
