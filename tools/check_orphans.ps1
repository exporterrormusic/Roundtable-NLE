<#
.SYNOPSIS
    Check first-party .cpp paths against explicit CMake source lists.

.DESCRIPTION
    The pre-commit and CI checks run before configuration. Read only the root,
    src/ and tests/ manifests, including conditional sources for other builds.
    add_roundtable_test(name ... GROUP group) maps to tests/group/name.cpp.

    Supply -BuildDirectory to also compare the selected configuration in an
    existing CMake File API codemodel v2 reply. Use a freshly configured full
    build with tests enabled. Disabled targets will be reported as missing.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File tools/check_orphans.ps1
.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File tools/check_orphans.ps1 -BuildDirectory build -Configuration Release
#>
param(
    [string]$BuildDirectory,
    [string]$Configuration = 'Release'
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
$comparison = if ([IO.Path]::DirectorySeparatorChar -eq '\') {
    [StringComparer]::OrdinalIgnoreCase
} else {
    [StringComparer]::Ordinal
}
$declared = [Collections.Generic.HashSet[string]]::new($comparison)
$generated = [Collections.Generic.HashSet[string]]::new($comparison)

function Get-SourcePath([string]$Directory, [string]$Source) {
    $path = $Source.Replace('\', '/').Replace('${CMAKE_CURRENT_SOURCE_DIR}', $Directory)
    $path = $path.Replace('${CMAKE_SOURCE_DIR}', $repoRoot).Replace('${PROJECT_SOURCE_DIR}', $repoRoot)
    return [IO.Path]::GetFullPath([IO.Path]::Combine($Directory, $path))
}

function Read-SourceManifest([string]$Manifest) {
    $directory = [IO.Path]::GetDirectoryName($Manifest)
    $contents = [IO.File]::ReadAllText($Manifest)
    # Preserve quoted paths (including spaces and #) while removing comments.
    $contents = [regex]::Replace($contents, '(?s)("(?:\\.|[^"\\])*")|#\[(=*)\[.*?\]\2\]|#[^\r\n]*', '$1')
    $defaultGroup = 'core'
    if ($contents -match '(?i)\bset\s*\(\s*ART_GROUP\s+"?([^\s)"]+)') {
        $defaultGroup = $Matches[1]
    }
    # References in diagnostics, comments or source properties do not count.
    $commands = '(?im)^\s*(add_library|add_executable|target_sources|add_roundtable_test)\s*\(((?:"(?:\\.|[^"\\])*"|[^")])*)\)'
    foreach ($command in [regex]::Matches($contents, $commands)) {
        $tokens = [regex]::Matches($command.Groups[2].Value, '"[^"]*"|[^;\s"]+')
        if ($tokens.Count -lt 1) { continue }
        if ($command.Groups[1].Value -eq 'add_roundtable_test') {
            $name = $tokens[0].Value.Trim('"')
            $group = $defaultGroup
            for ($i = 1; $i + 1 -lt $tokens.Count; ++$i) {
                if ($tokens[$i].Value -eq 'GROUP') {
                    $group = $tokens[$i + 1].Value.Trim('"')
                    break
                }
            }
            [void]$declared.Add((Get-SourcePath $directory "$group/$name.cpp"))
            continue
        }
        # Skip the target name and unresolved placeholders in the test helper.
        for ($i = 1; $i -lt $tokens.Count; ++$i) {
            $source = $tokens[$i].Value.Trim('"')
            if ($source -notlike '*.cpp' -or $source -match '\$\{(?:ART_GROUP|name)\}') { continue }
            [void]$declared.Add((Get-SourcePath $directory $source))
        }
    }
}

function Read-CMakeReply([string]$FileName) {
    if (!$FileName -or [IO.Path]::GetFileName($FileName) -ne $FileName -or $FileName -notlike '*.json') {
        throw "Invalid CMake File API reply filename '$FileName'."
    }
    return [IO.File]::ReadAllText([IO.Path]::Combine($replyDirectory, $FileName)) | ConvertFrom-Json
}

function Read-GeneratedSources {
    $replyDirectory = Get-SourcePath $repoRoot "$BuildDirectory/.cmake/api/v1/reply"
    $index = Get-ChildItem -LiteralPath $replyDirectory -File -Filter 'index-*.json' |
        Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
    if (!$index) { throw "No CMake File API reply in $replyDirectory." }
    $info = (Read-CMakeReply $index.Name).objects |
        Where-Object { $_.kind -eq 'codemodel' -and $_.version.major -eq 2 } | Select-Object -First 1
    if (!$info) { throw "No codemodel-v2 in $($index.FullName)." }
    $model = Read-CMakeReply $info.jsonFile
    if (!$comparison.Equals([IO.Path]::GetFullPath($model.paths.source), $repoRoot)) {
        throw "The selected build belongs to a different source tree: $($model.paths.source)"
    }
    $config = $model.configurations | Where-Object { $_.name -eq $Configuration } | Select-Object -First 1
    if (!$config) { throw "Configuration '$Configuration' not found in the CMake codemodel." }
    foreach ($target in $config.targets) {
        $dir = $config.directories[$target.directoryIndex].source
        if ($dir -notmatch '^(?:\.|(?:src|tests)(?:/.*)?)$') { continue }
        foreach ($source in (Read-CMakeReply $target.jsonFile).sources) {
            if ($source.isGenerated -or $source.path -notlike '*.cpp' -or $null -eq $source.compileGroupIndex) {
                continue
            }
            [void]$generated.Add((Get-SourcePath $repoRoot $source.path))
        }
    }
}

Read-SourceManifest (Join-Path $repoRoot 'CMakeLists.txt')
$roots = foreach ($name in 'src', 'tests') {
    $tree = Join-Path $repoRoot $name
    if (Test-Path -LiteralPath $tree -PathType Container) {
        foreach ($manifest in Get-ChildItem -LiteralPath $tree -File -Recurse -Filter 'CMakeLists.txt') {
            Read-SourceManifest $manifest.FullName
        }
        $tree
    }
}
if ($BuildDirectory) { Read-GeneratedSources }

$orphans = [Collections.Generic.List[string]]::new()
$missing = [Collections.Generic.List[string]]::new()
$count = 0
foreach ($tree in $roots) {
    foreach ($file in Get-ChildItem -LiteralPath $tree -Recurse -File -Filter '*.cpp') {
        $count++
        $relative = $file.FullName.Substring($repoRoot.Length + 1).Replace('\', '/')
        if (!$declared.Contains($file.FullName)) { $orphans.Add($relative) }
        elseif ($BuildDirectory -and !$generated.Contains($file.FullName)) { $missing.Add($relative) }
    }
}
if ($orphans.Count) {
    Write-Host 'ORPHAN .cpp files missing from first-party CMake source lists:' -ForegroundColor Red
    $orphans | Sort-Object | ForEach-Object { Write-Host "  $_" -ForegroundColor Red }
}
if ($missing.Count) {
    Write-Host "Declared files absent from generated $Configuration compilation targets:" -ForegroundColor Red
    $missing | Sort-Object | ForEach-Object { Write-Host "  $_" -ForegroundColor Red }
}
if ($orphans.Count -or $missing.Count) { exit 1 }

$checked = if ($BuildDirectory) { "CMake lists and generated $Configuration targets" } else { 'CMake lists' }
Write-Host "check_orphans OK - $count src and test .cpp files matched $checked." -ForegroundColor Green
exit 0
