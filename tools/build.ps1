# Build helper for KimiKissRecomp (Windows PowerShell 5.1+).
# Usage:
#   .\tools\build.ps1 [-Config Release|Debug] [-Targets ps2EntryRunner] [-Jobs 6]
#   .\tools\build.ps1 -Iso "C:\path\to\KimiKiss.iso" [-Config Release]
#
# Automatically detects Visual Studio 2026 / 2022 (via vswhere) and CMake.
# When -Iso is supplied (or generated/ee is missing), extracts SLPS_258.50 into
# out/launcher_cache/ and runs ps2_recomp using a temporary local TOML config so
# tracked files stay clean.

param(
    [ValidateSet("Release", "Debug")]
    [string]$Config = "Release",
    [string[]]$Targets = @("ps2_analyzer", "ps2_recomp", "ps2EntryRunner"),
    [string]$Iso = "",
    [int]$Jobs = 0
)

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$buildDir = Join-Path $root "out\build"
$cacheDir = Join-Path $root "out\launcher_cache"

if ($Jobs -le 0) {
    $cpuCount = [Environment]::ProcessorCount
    $Jobs = [Math]::Max(2, [Math]::Min($cpuCount, 8))
}

function Find-VsAndCmake {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    $vsPath = $null
    $vsMajor = 0

    if (Test-Path -LiteralPath $vswhere) {
        $json = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -format json 2>$null
        if ($json) {
            $parsed = $json | ConvertFrom-Json
            if ($parsed -and $parsed.Count -gt 0) {
                $vsPath = $parsed[0].installationPath
                $vsMajor = [int]($parsed[0].installationVersion.Split('.')[0])
            }
        }
    }

    $generator = $null
    if ($vsMajor -ge 18) { $generator = "Visual Studio 18 2026" }
    elseif ($vsMajor -eq 17) { $generator = "Visual Studio 17 2022" }
    elseif ($vsMajor -eq 16) { $generator = "Visual Studio 16 2019" }

    $cmakeExe = $null
    if ($vsPath) {
        $bundled = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
        if (Test-Path -LiteralPath $bundled) { $cmakeExe = $bundled }
    }
    if (-not $cmakeExe) {
        $cmd = Get-Command cmake.exe -ErrorAction SilentlyContinue
        if ($cmd) { $cmakeExe = $cmd.Source }
    }

    if (-not $cmakeExe) {
        throw "CMake not found. Install Visual Studio / Build Tools with 'Desktop development with C++' (and CMake) or add cmake.exe to PATH."
    }
    if (-not $generator) {
        throw "Visual Studio C++ x64 build tools (2022 or 2026) not found. Install 'Desktop development with C++'."
    }

    return @{ CMake = $cmakeExe; Generator = $generator; VsPath = $vsPath }
}

function Extract-ElfFromIso {
    param([string]$IsoPath, [string]$OutElfPath)
    $fs = [System.IO.File]::OpenRead($IsoPath)
    try {
        $sector = 2048
        $pvd = New-Object byte[] $sector
        [void]$fs.Seek(16 * $sector, [System.IO.SeekOrigin]::Begin)
        if ($fs.Read($pvd, 0, $sector) -ne $sector) { throw "ISO is too small." }
        $sig = [System.Text.Encoding]::ASCII.GetString($pvd, 1, 5)
        if ($sig -ne "CD001") { throw "Not a valid ISO9660 disc image." }

        $rootLsn = [BitConverter]::ToUInt32($pvd, 156 + 2)
        $rootSize = [Math]::Min([BitConverter]::ToUInt32($pvd, 156 + 10), [uint32](256 * 1024))
        $rootBuf = New-Object byte[] $rootSize
        [void]$fs.Seek([int64]$rootLsn * $sector, [System.IO.SeekOrigin]::Begin)
        [void]$fs.Read($rootBuf, 0, [int]$rootSize)

        $off = 0
        while ($off + 34 -le $rootSize) {
            $recLen = $rootBuf[$off]
            if ($recLen -eq 0) {
                $off = ([int][Math]::Floor($off / $sector) + 1) * $sector
                continue
            }
            if ($recLen -lt 34 -or $off + $recLen -gt $rootSize) { break }
            $nameLen = $rootBuf[$off + 32]
            if ($nameLen -gt 0 -and 33 + $nameLen -le $recLen) {
                $name = [System.Text.Encoding]::ASCII.GetString($rootBuf, $off + 33, $nameLen).ToUpperInvariant()
                $semi = $name.IndexOf(';')
                if ($semi -ge 0) { $name = $name.Substring(0, $semi) }
                if ($name -eq "SLPS_258.50") {
                    $fileLsn = [BitConverter]::ToUInt32($rootBuf, $off + 2)
                    $fileSize = [BitConverter]::ToUInt32($rootBuf, $off + 10)
                    $outDir = Split-Path -Parent $OutElfPath
                    if (-not (Test-Path -LiteralPath $outDir)) { New-Item -ItemType Directory -Path $outDir -Force | Out-Null }
                    $elfBytes = New-Object byte[] $fileSize
                    [void]$fs.Seek([int64]$fileLsn * $sector, [System.IO.SeekOrigin]::Begin)
                    $readTotal = 0
                    while ($readTotal -lt $fileSize) {
                        $n = $fs.Read($elfBytes, $readTotal, [int]$fileSize - $readTotal)
                        if ($n -le 0) { throw "Unexpected EOF reading SLPS_258.50 from ISO." }
                        $readTotal += $n
                    }
                    [System.IO.File]::WriteAllBytes($OutElfPath, $elfBytes)
                    return $fileSize
                }
            }
            $off += $recLen
        }
        throw "SLPS_258.50 not found in ISO root. Make sure you selected KimiKiss: EbiKore+ (SLPS-25850)."
    } finally {
        $fs.Dispose()
    }
}

$envInfo = Find-VsAndCmake
Write-Host "[build] Generator: $($envInfo.Generator)"
Write-Host "[build] CMake:     $($envInfo.CMake)"
Write-Host "[build] Config:    $Config (jobs: $Jobs)"

if (-not $env:VULKAN_SDK -or -not (Test-Path -LiteralPath (Join-Path $env:VULKAN_SDK "Bin\glslangValidator.exe"))) {
    Write-Warning "VULKAN_SDK is not set or Bin\glslangValidator.exe was not found. Vulkan SDK 1.4.x is required."
}

$genDir = Join-Path $root "generated\ee"
$needRecomp = -not (Test-Path -LiteralPath (Join-Path $genDir "register_functions.cpp"))

if ($Iso -ne "") {
    if (-not (Test-Path -LiteralPath $Iso)) { throw "ISO file not found: $Iso" }
    $elfOut = Join-Path $cacheDir "SLPS_258.50"
    Write-Host "[build] Extracting SLPS_258.50 from $Iso ..."
    $elfBytes = Extract-ElfFromIso -IsoPath $Iso -OutElfPath $elfOut
    Write-Host "[build] Extracted SLPS_258.50 ($elfBytes bytes)"
    $needRecomp = $true
}

Write-Host "[build] Configuring CMake..."
& $envInfo.CMake -S $root -B $buildDir -G $envInfo.Generator -A x64
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if ($needRecomp) {
    $elfPath = Join-Path $cacheDir "SLPS_258.50"
    if (-not (Test-Path -LiteralPath $elfPath)) {
        throw "generated/ee is missing and no -Iso was provided. Run: .\tools\build.ps1 -Iso `"C:\path\to\KimiKiss.iso`""
    }
    Write-Host "[build] Building ps2_recomp..."
    & $envInfo.CMake --build $buildDir --config $Config --target ps2_recomp -- "/m:$Jobs"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    $recompExe = Join-Path $buildDir "third_party\PS2Recomp\ps2xRecomp\$Config\ps2_recomp.exe"
    $baseToml = Get-Content (Join-Path $root "game\kimikiss\kimikiss.toml") -Raw
    $elfFwd = $elfPath.Replace('\', '/')
    $genFwd = $genDir.Replace('\', '/')
    $localToml = $baseToml -replace '(?m)^input\s*=\s*"[^"]*"\s*\r?$', "input = `"$elfFwd`""
    $localToml = $localToml -replace '(?m)^output\s*=\s*"[^"]*"\s*\r?$', "output = `"$genFwd`""
    if (-not $localToml.Contains("input = `"$elfFwd`"") -or -not $localToml.Contains("output = `"$genFwd`"")) {
        throw "Failed to patch input/output paths in kimikiss.local.toml."
    }
    $localTomlPath = Join-Path $cacheDir "kimikiss.local.toml"
    [System.IO.File]::WriteAllText($localTomlPath, $localToml, (New-Object System.Text.UTF8Encoding($false)))

    Write-Host "[build] Running ps2_recomp to generate generated/ee/..."
    & $recompExe $localTomlPath
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "[build] Re-configuring CMake to register generated/ee/..."
    & $envInfo.CMake -S $root -B $buildDir -G $envInfo.Generator -A x64
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

Write-Host "[build] Building targets: $($Targets -join ', ')..."
& $envInfo.CMake --build $buildDir --config $Config --target @Targets -- "/m:$Jobs"
exit $LASTEXITCODE
