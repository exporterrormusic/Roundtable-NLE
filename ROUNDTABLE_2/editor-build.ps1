param([string[]]$Targets = @("Roundtable2"), [int]$Jobs = 3, [switch]$Compare, [switch]$Verify)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$cmake = Join-Path $root 'tools/cmake/cmake-3.31.6-windows-x86_64/bin/cmake.exe'
$bin = Join-Path $PSScriptRoot 'out'
$qt = Join-Path $root 'third_party/qt/6.8.3/msvc2022_64'
$config = @("-DCMAKE_PREFIX_PATH=$qt","-U","CMAKE_PROJECT_Roundtable_INCLUDE","-DROUNDTABLE_PORTABLE_EDITOR=ON",
    "-DSTUDIO_COMPARE:BOOL=$($Compare.IsPresent)","-DROUNDTABLE_LTO=OFF","-DROUNDTABLE_BUILD_TESTS=ON","-DROUNDTABLE_DEV_BUILD=OFF",
    "-DROUNDTABLE_ENABLE_WHISPER=ON","-DROUNDTABLE_ENABLE_WHISPER_CUDA=ON",
    "-DROUNDTABLE_ENABLE_CRISPERWHISPER_PERSONAL=ON","-DROUNDTABLE_ENABLE_FISH_S2_PERSONAL=ON",
    "-DROUNDTABLE_ENABLE_OMNIVOICE=ON","-DROUNDTABLE_ENABLE_BREEZE=ON")
foreach ($name in 'glm','googletest','libsndfile','portaudio','soundtouch','spdlog','stb','vma','vulkan_headers','whisper') {
    $src = Join-Path $root "build/_deps/$name-src"
    if (Test-Path $src) { $config += "-DFETCHCONTENT_SOURCE_DIR_$($name.ToUpperInvariant())=$src" }
}
if ($env:CUDA_PATH) {
    $config += "-DCUDAToolkit_ROOT=$env:CUDA_PATH"
    $config += "-DCMAKE_CUDA_COMPILER=$env:CUDA_PATH/bin/nvcc.exe"
}
& $cmake -S $root -B $bin -G 'Visual Studio 17 2022' -A x64 @config
if ($LASTEXITCODE) { exit $LASTEXITCODE }
$buildTargets = @($Targets)
if ($Verify) {
    $buildTargets = @($Targets | Where-Object { $_ -ne 'Roundtable2' }) + @('StudioChecks')
}
& $cmake --build $bin --config Release --parallel $Jobs --target @buildTargets -- /clp:ErrorsOnly "/flp:logfile=$bin/compile.log;verbosity=normal"
if ($LASTEXITCODE) {exit $LASTEXITCODE}
if ($Verify -or $Targets -contains 'Roundtable2' -or $Targets -contains 'StudioChecks') {
    & powershell -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\stage.ps1"
    if ($LASTEXITCODE) {exit $LASTEXITCODE}
}
if ($Verify) {
    & (Join-Path (Split-Path $cmake) 'ctest.exe') --test-dir $bin -C Release -R '^studio_' --output-on-failure
    exit $LASTEXITCODE
}
