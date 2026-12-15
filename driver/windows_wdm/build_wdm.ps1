# Builds CrossLinkWaveRT.sys + .cat with Visual Studio 2022 and the Windows Driver Kit (not installed on the CI / test
# machines). Requirements: VS 2022 (Desktop C++), WDK 10.0.22621+ with the VS extension, Spectre-mitigated libs.
# usage (Developer PowerShell): .\build_wdm.ps1 [-Configuration Release]
param([string]$Configuration = 'Release')
$ErrorActionPreference = 'Stop'
$wdk = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\Include' -Directory -ErrorAction SilentlyContinue | Where-Object { Test-Path (Join-Path $_.FullName 'km\portcls.h') }
if (-not $wdk) { Write-Output 'WDK not found (km\portcls.h missing): install the Windows Driver Kit first. Nothing was built.'; exit 2 }
msbuild (Join-Path $PSScriptRoot 'CrossLinkWaveRT.vcxproj') /p:Configuration=$Configuration /p:Platform=x64 /m /nologo
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$out = Join-Path $PSScriptRoot "out\$Configuration\CrossLinkWaveRT"
Write-Output "built: $out (CrossLinkWaveRT.sys, CrossLinkWaveRT.inf, crosslinkwavert.cat)"
