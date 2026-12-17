#Requires -Version 5.1
<#
.SYNOPSIS
    Prepare one package release on Windows: set its version, build and test
    it against the Eta SDK, and put its sidecar in dist\.

.EXAMPLE
    scripts\release-package.ps1 duckdb 0.2.0 -EtaPrefix C:\eta -VcpkgRoot C:\Users\lewis\develop\vcpkg

.NOTES
    See scripts/release-package.cmake. Run from a Visual Studio developer
    prompt (vcvars64). Commit, tag and upload are left to you.
#>
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [ValidateSet('duckdb', 'lightgbm', 'http', 'mongodb', 'highs')]
    [string]$Package,
    [Parameter(Mandatory = $true, Position = 1)]
    [string]$Version,
    [string]$EtaPrefix,
    [string]$VcpkgRoot,
    [string]$BuildDir,
    [switch]$SkipTests
)
$ErrorActionPreference = 'Stop'
$Script = Join-Path $PSScriptRoot 'release-package.cmake'
$CmakeArgs = @("-DPACKAGE=$Package", "-DVERSION=$Version")
if ($EtaPrefix) { $CmakeArgs += "-DETA_PREFIX=$EtaPrefix" }
if ($VcpkgRoot) { $CmakeArgs += "-DTOOLCHAIN_FILE=$(Join-Path $VcpkgRoot 'scripts\buildsystems\vcpkg.cmake')" }
if ($BuildDir) { $CmakeArgs += "-DBUILD_DIR=$BuildDir" }
if ($SkipTests) { $CmakeArgs += "-DSKIP_TESTS=ON" }
& cmake @CmakeArgs -P $Script
if ($LASTEXITCODE -ne 0) { throw "release-package failed" }
