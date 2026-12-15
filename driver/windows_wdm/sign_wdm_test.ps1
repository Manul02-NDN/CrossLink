# Test-signs the built package with a self-signed code-signing certificate (development machines only).
# Loading a test-signed kernel driver requires TESTSIGNING mode, which this script does NOT enable: the user has to
# run `bcdedit /set testsigning on` themselves (elevated) and reboot, and undo it with `bcdedit /set testsigning off`.
# Release builds must instead be attestation-signed through the Microsoft Partner Center (EV certificate required).
param([string]$Package = (Join-Path $PSScriptRoot 'out\Release\CrossLinkWaveRT'))
$ErrorActionPreference = 'Stop'
$subject = 'CN=CrossLink Test Signing'
$cert = Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Subject -eq $subject } | Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears(2)
    Write-Output "created test certificate $($cert.Thumbprint) in CurrentUser\My"
}
$inf2cat = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin' -Recurse -Filter inf2cat.exe -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $inf2cat) { Write-Output 'inf2cat.exe not found (WDK missing)'; exit 2 }
& $inf2cat.FullName /driver:$Package /os:10_X64 /uselocaltime
signtool sign /fd sha256 /sha1 $cert.Thumbprint /t http://timestamp.digicert.com (Join-Path $Package 'CrossLinkWaveRT.sys')
signtool sign /fd sha256 /sha1 $cert.Thumbprint /t http://timestamp.digicert.com (Join-Path $Package 'crosslinkwavert.cat')
Write-Output 'signed. To trust it on a test machine: import the certificate into LocalMachine\Root and LocalMachine\TrustedPublisher (manually).'
