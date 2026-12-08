#!/usr/bin/env pwsh
#
# Sign a Windows executable in place with One ROM's Certum signing server on
# sb1.
#
# Usage: ci\sign-win.ps1 FILE PIN
#   PIN  the smartcard's PIN
#
# The server's certificate must be trusted first, with
# ci\install-signing-cert.ps1.

$ErrorActionPreference = "Stop"

$File = $args[0]
$Pin = $args[1]
if (-not $File -or -not $Pin) {
    Write-Error "Usage: ci\sign-win.ps1 FILE PIN"
}
$File = (Resolve-Path $File).Path

$SigningUrl = "https://sb1:8443/sign"
$Signed = [System.IO.Path]::GetTempFileName()

try {
    $Content = [System.IO.File]::ReadAllBytes($File)
    $Boundary = [System.Guid]::NewGuid().ToString()
    $LF = "`r`n"
    $Body = @(
        "--$Boundary",
        "Content-Disposition: form-data; name=`"file`"; filename=`"$(Split-Path $File -Leaf)`"",
        "Content-Type: application/octet-stream$LF",
        [System.Text.Encoding]::GetEncoding("iso-8859-1").GetString($Content),
        "--$Boundary",
        "Content-Disposition: form-data; name=`"pin`"$LF",
        $Pin,
        "--$Boundary--$LF"
    ) -join $LF
    $Response = Invoke-WebRequest -Uri $SigningUrl -Method Post `
        -ContentType "multipart/form-data; boundary=$Boundary" -Body $Body -UseBasicParsing
    [System.IO.File]::WriteAllBytes($Signed, $Response.Content)
    Move-Item -Path $Signed -Destination $File -Force
    Write-Host "Signed $File"
} catch {
    if (Test-Path $Signed) {
        Remove-Item $Signed
    }
    if ($_.Exception.Message -match "SSL|certificate|trust|TLS") {
        Write-Error "Signing failed: the signing server's certificate isn't trusted. Use ci\install-signing-cert.ps1 to trust it, then build again."
    }
    Write-Error "Signing failed: $_"
}
