#!/usr/bin/env pwsh
#
# Trust the signing server's certificate, ci\certs\signing-server.pem, for the
# current user. ci\sign-win.ps1 requires it. Run once on each machine.
#
# Usage: ci\install-signing-cert.ps1

$ErrorActionPreference = "Stop"

$CertPath = Join-Path $PSScriptRoot "certs\signing-server.pem"
$Cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2($CertPath)
$Store = New-Object System.Security.Cryptography.X509Certificates.X509Store("Root", "CurrentUser")
$Store.Open("ReadWrite")
$Store.Add($Cert)
$Store.Close()
Write-Host "Installed $CertPath"
