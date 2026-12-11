# Build and package the prebuilt `canadjust_ble` dynamic library on Windows
# for Exact's std-only native-module shim (`shim/lib.rs`).
#
# Usage:
#   .\scripts\build-prebuilt.ps1 [-Target x86_64-pc-windows-msvc] [-OutDir dist] [-UrlBase https://...]
param(
    [string]$Target = "",
    [string]$OutDir = "",
    [string]$UrlBase = ""
)

$ErrorActionPreference = "Stop"

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$CrateDir = Resolve-Path (Join-Path $ScriptDir "..")
if (-not $OutDir) {
    $OutDir = Join-Path $CrateDir "dist"
}

if (-not $Target) {
    $HostLine = (& rustc -vV | Select-String "^host: ").ToString()
    $Target = $HostLine.Replace("host: ", "").Trim()
}

$Artifact = if ($Target -like "*-windows-*") {
    "canadjust_ble.dll"
} elseif ($Target -like "*-linux-*") {
    "libcanadjust_ble.so"
} elseif ($Target -like "*-apple-*") {
    "libcanadjust_ble.dylib"
} else {
    throw "Unsupported target triple: $Target"
}

Write-Host "Building canadjust_ble (cdylib, release) for $Target..."
& cargo rustc `
    --manifest-path (Join-Path $CrateDir "Cargo.toml") `
    --locked `
    --release `
    --lib `
    --crate-type cdylib `
    --target $Target
if ($LASTEXITCODE -ne 0) {
    throw "cargo rustc failed with exit code $LASTEXITCODE"
}

$MetaJson = (& cargo metadata --format-version 1 --no-deps --locked --manifest-path (Join-Path $CrateDir "Cargo.toml")) | ConvertFrom-Json
$ReleaseDir = Join-Path $MetaJson.target_directory "$Target\release"
$BuiltPath = Join-Path $ReleaseDir $Artifact
if (-not (Test-Path $BuiltPath)) {
    throw "Expected built artifact not found: $BuiltPath"
}

$LibDir = Join-Path $OutDir "libraries\$Target"
$PkgDir = Join-Path $OutDir "package"
New-Item -ItemType Directory -Force -Path $LibDir | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $PkgDir "shim") | Out-Null

$DestPath = Join-Path $LibDir $Artifact
Copy-Item -Force $BuiltPath $DestPath

foreach ($Extra in @("canadjust_ble.dll.lib", "libcanadjust_ble.dll.a")) {
    $ExtraPath = Join-Path $ReleaseDir $Extra
    if (Test-Path $ExtraPath) {
        Copy-Item -Force $ExtraPath (Join-Path $LibDir $Extra)
    }
}

$Sha256 = (Get-FileHash -Algorithm SHA256 -Path $DestPath).Hash.ToLowerInvariant()
$SizeBytes = (Get-Item $DestPath).Length

if ($UrlBase) {
    $ArtifactUrl = "$($UrlBase.TrimEnd('/'))/$Target-$Artifact"
} else {
    $ArtifactUrl = ([System.Uri](Resolve-Path $DestPath).Path).AbsoluteUri
}

Copy-Item -Force (Join-Path $CrateDir "package.json") (Join-Path $PkgDir "package.json")
Copy-Item -Force (Join-Path $CrateDir "shim\lib.rs") (Join-Path $PkgDir "shim\lib.rs")

$ExactJson = [ordered]@{
    name    = "@canadjust/ble-desktop"
    version = "0.1.0"
    native  = [ordered]@{
        rust    = "shim/lib.rs"
        class   = "CanAdjustBle"
        link    = "canadjust_ble"
        library = [ordered]@{
            $Target = [ordered]@{
                url    = $ArtifactUrl
                sha256 = $Sha256
            }
        }
    }
} | ConvertTo-Json -Depth 6
Set-Content -Encoding UTF8 -Path (Join-Path $PkgDir "exact.json") -Value $ExactJson

$ManifestJson = [ordered]@{
    crate      = "canadjust-ble"
    version    = "0.1.0"
    abiVersion = 1
    target     = $Target
    artifact   = $Artifact
    size       = $SizeBytes
    sha256     = $Sha256
    url        = $ArtifactUrl
} | ConvertTo-Json -Depth 4
Set-Content -Encoding UTF8 -Path (Join-Path $PkgDir "manifest.json") -Value $ManifestJson

Write-Host "Packaged prebuilt BLE library:"
Write-Host "  Target:   $Target"
Write-Host "  Artifact: $DestPath ($SizeBytes bytes)"
Write-Host "  SHA-256:  $Sha256"
Write-Host "  Package:  $PkgDir"
