#!/usr/bin/env pwsh
#
# Build the airfrog CLI for Windows into build\cli\, with the file names
# airfrog-site's ci/release-cli.py matches: airfrog-cli-VERSION-windows-x86_64.zip
# and airfrog-cli-VERSION-windows-aarch64.zip, each containing airfrog.exe,
# signed with ci\sign-win.ps1.
#
# ci/build-cli.sh builds the macOS and Linux files.
#
# Usage: ci\build-cli.ps1 [nodeps] [nosign | pin=PIN]
#   nodeps  don't install the Rust targets
#   nosign  don't sign airfrog.exe
#   PIN     the signing smartcard's PIN
#
# Requires the MSVC build tools for x64 and ARM64.

$ErrorActionPreference = "Stop"

$Usage = "Usage: ci\build-cli.ps1 [nodeps] [nosign | pin=PIN]"
$Deps = $true
$Sign = $true
$Pin = $null
foreach ($arg in $args) {
    if ($arg -eq "nodeps") {
        $Deps = $false
    } elseif ($arg -eq "nosign") {
        $Sign = $false
    } elseif ($arg -like "pin=?*") {
        $Pin = $arg.Substring(4)
    } else {
        Write-Error $Usage
    }
}
if ($Sign -ne [bool]$Pin) {
    Write-Error $Usage
}

function Invoke-Native {
    & $args[0] $args[1..($args.Count - 1)]
    if ($LASTEXITCODE -ne 0) {
        throw "$($args[0]) failed with exit code $LASTEXITCODE"
    }
}

$Root = Split-Path -Parent $PSScriptRoot
$Out = Join-Path $Root "build\cli"
$Manifest = Join-Path $Root "rust\Cargo.toml"
$Version = (Select-String -Path (Join-Path $Root "rust\airfrog\Cargo.toml") `
    -Pattern '^version = "(.*)"').Matches[0].Groups[1].Value
$TargetDir = (cargo metadata --format-version 1 --no-deps --manifest-path $Manifest |
    ConvertFrom-Json).target_directory
New-Item -ItemType Directory -Force -Path $Out | Out-Null

foreach ($Target in @("x86_64-pc-windows-msvc", "aarch64-pc-windows-msvc")) {
    if ($Deps) {
        Invoke-Native rustup target add $Target
    }
    Invoke-Native cargo build --manifest-path $Manifest -p airfrog --release --target $Target

    # Signed in a copy, so the build's own airfrog.exe stays unsigned.
    $Dir = Join-Path ([System.IO.Path]::GetTempPath()) ([System.Guid]::NewGuid())
    New-Item -ItemType Directory -Path $Dir | Out-Null
    $Exe = Join-Path $Dir "airfrog.exe"
    Copy-Item (Join-Path $TargetDir "$Target\release\airfrog.exe") $Exe
    if ($Sign) {
        & (Join-Path $PSScriptRoot "sign-win.ps1") $Exe $Pin
    }
    $Arch = $Target.Split("-")[0]
    $Zip = Join-Path $Out "airfrog-cli-$Version-windows-$Arch.zip"
    Compress-Archive -Path $Exe -DestinationPath $Zip -Force
    Remove-Item -Recurse $Dir
}

Get-ChildItem $Out | Format-Table Name, Length
