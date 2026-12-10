[CmdletBinding()]
param(
    [switch]$TestsOnly,
    [switch]$Release,
    [switch]$Clean
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$nativeDir = $PSScriptRoot
$buildDir = Join-Path $nativeDir 'build'

if ($Clean -or $Release) {
    if (Test-Path -LiteralPath $buildDir) {
        Remove-Item -LiteralPath $buildDir -Recurse -Force
    }
}
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

# Read unified CR_VERSION from native/src/core/paths.hpp
$pathsHeader = Get-Content -LiteralPath (Join-Path $nativeDir 'src\core\paths.hpp') -Raw
$versionMatch = [regex]::Match($pathsHeader, 'CR_VERSION\s*=\s*"([^"]+)"')
$appVersion = if ($versionMatch.Success) { $versionMatch.Groups[1].Value } else { '1.0.0' }

$cxx = 'g++'
$commonFlags = @(
    '-std=c++17', '-O2', '-Wall', '-Wextra', '-Wno-unused-parameter',
    '-DUNICODE', '-D_UNICODE', '-DWIN32_LEAN_AND_MEAN', '-DNOMINMAX', '-D_WIN32_WINNT=0x0601',
    "-I$nativeDir\src", "-I$nativeDir\third_party"
)
$coreLibs = @(
    '-lwinhttp', '-liphlpapi', '-lshell32', '-lole32', '-lversion', '-lws2_32', '-ladvapi32',
    '-static-libgcc', '-static-libstdc++', '-Wl,-Bstatic', '-lwinpthread', '-Wl,-Bdynamic'
)
$guiLibs = @(
    '-ld2d1', '-ldwrite', '-lwindowscodecs', '-lcomctl32', '-lcomdlg32', '-lgdi32', '-luser32', '-luxtheme', '-luuid', '-limm32'
) + $coreLibs

# Track latest header timestamp so header changes always trigger recompilation
$headers = @(Get-ChildItem -LiteralPath (Join-Path $nativeDir 'src') -Recurse -Filter '*.hpp' -ErrorAction SilentlyContinue)
$latestHeaderTime = [datetime]::MinValue
foreach ($h in $headers) {
    if ($h.LastWriteTimeUtc -gt $latestHeaderTime) { $latestHeaderTime = $h.LastWriteTimeUtc }
}

$coreSources = @(Get-ChildItem -LiteralPath (Join-Path $nativeDir 'src\core') -Filter '*.cpp' -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })

function Compile-Obj([string]$src) {
    $rel = $src.Substring($nativeDir.Length + 1).Replace('\', '_').Replace('/', '_')
    $obj = Join-Path $buildDir ($rel + '.o')
    $srcTime = (Get-Item -LiteralPath $src).LastWriteTimeUtc
    $depTime = if ($latestHeaderTime -gt $srcTime) { $latestHeaderTime } else { $srcTime }
    if (-not (Test-Path -LiteralPath $obj) -or (Get-Item -LiteralPath $obj).LastWriteTimeUtc -lt $depTime) {
        Write-Host "CXX $rel"
        & $cxx @commonFlags -c $src -o $obj
        if ($LASTEXITCODE -ne 0) { throw "Compilation failed: $src" }
    }
    return $obj
}

$coreObjs = @()
foreach ($s in $coreSources) { $coreObjs += (Compile-Obj $s) }

$testSrc = Join-Path $nativeDir 'tests\test_core.cpp'
if (Test-Path -LiteralPath $testSrc) {
    $testObj = Compile-Obj $testSrc
    $testExe = Join-Path $buildDir 'test_core.exe'
    Write-Host "LINK test_core.exe"
    & $cxx @($coreObjs + $testObj) -o $testExe @coreLibs
    if ($LASTEXITCODE -ne 0) { throw "Linking test_core.exe failed" }
    Write-Host "RUN test_core.exe"
    & $testExe
    if ($LASTEXITCODE -ne 0) { throw "Unit tests failed" }
}

if ($TestsOnly) { exit 0 }

$uiSources = @(Get-ChildItem -LiteralPath (Join-Path $nativeDir 'src\ui') -Filter '*.cpp' -ErrorAction SilentlyContinue | ForEach-Object { $_.FullName })
$mainSrc = Join-Path $nativeDir 'src\main.cpp'
if (-not (Test-Path -LiteralPath $mainSrc)) {
    Write-Host "main.cpp not present yet; skipping GUI link."
    exit 0
}

$guiObjs = @()
foreach ($s in ($uiSources + $mainSrc)) { $guiObjs += (Compile-Obj $s) }

$rcObj = Join-Path $buildDir 'clearroute_rc.o'
$windres = Get-Command windres -ErrorAction SilentlyContinue
if ($windres) {
    Push-Location (Join-Path $nativeDir 'resources')
    try {
        & $windres.Source 'clearroute.rc' '-O' 'coff' '-o' $rcObj
        if ($LASTEXITCODE -ne 0) { throw "windres failed" }
    } finally { Pop-Location }
    $guiObjs += $rcObj
}

$outExe = Join-Path $buildDir 'ClearRoute.exe'
Write-Host "LINK ClearRoute.exe (v$appVersion)"
& $cxx -mwindows -s @($coreObjs + $guiObjs) -o $outExe @guiLibs
if ($LASTEXITCODE -ne 0) { throw "Linking ClearRoute.exe failed" }
$sizeMB = [math]::Round((Get-Item -LiteralPath $outExe).Length / 1MB, 2)
Write-Host "Built $outExe ($sizeMB MiB)"

if ($Release) {
    $releaseRoot = Join-Path $root 'releases'
    $releaseName = "ClearRoute-v$appVersion-win-x64"
    $releaseDir = Join-Path $releaseRoot $releaseName
    $releaseZip = Join-Path $releaseRoot ($releaseName + '.zip')

    New-Item -ItemType Directory -Force -Path $releaseRoot | Out-Null
    if (Test-Path -LiteralPath $releaseDir) { Remove-Item -LiteralPath $releaseDir -Recurse -Force }
    if (Test-Path -LiteralPath $releaseZip) { Remove-Item -LiteralPath $releaseZip -Force }
    New-Item -ItemType Directory -Force -Path $releaseDir | Out-Null

    Copy-Item -LiteralPath $outExe -Destination (Join-Path $releaseDir 'ClearRoute.exe')

    # Bundle runtime binaries if present locally (bin/mihomo.exe, bin/proxifyre/)
    $binSrc = Join-Path $root 'bin'
    if (Test-Path -LiteralPath $binSrc) {
        $binDst = Join-Path $releaseDir 'bin'
        New-Item -ItemType Directory -Force -Path $binDst | Out-Null
        $mihomoExe = Join-Path $binSrc 'mihomo.exe'
        if (Test-Path -LiteralPath $mihomoExe) {
            Copy-Item -LiteralPath $mihomoExe -Destination (Join-Path $binDst 'mihomo.exe')
        }
        $pfDir = Join-Path $binSrc 'proxifyre'
        if (Test-Path -LiteralPath $pfDir) {
            Copy-Item -LiteralPath $pfDir -Destination (Join-Path $binDst 'proxifyre') -Recurse
        }
    }

    $readmeSrc = Join-Path $root 'README.md'
    if (Test-Path -LiteralPath $readmeSrc) {
        Copy-Item -LiteralPath $readmeSrc -Destination (Join-Path $releaseDir 'README.md')
    }
    $licenseSrc = Join-Path $root 'LICENSE'
    if (Test-Path -LiteralPath $licenseSrc) {
        Copy-Item -LiteralPath $licenseSrc -Destination (Join-Path $releaseDir 'LICENSE')
    }

    Compress-Archive -Path $releaseDir -DestinationPath $releaseZip -CompressionLevel Optimal
    $zipMB = [math]::Round((Get-Item -LiteralPath $releaseZip).Length / 1MB, 2)
    Write-Host "Packaged Release: $releaseDir"
    Write-Host "Packaged Archive: $releaseZip ($zipMB MiB)"
}
