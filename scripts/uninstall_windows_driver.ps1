# CrossLink drivers for Windows — controlled uninstaller (elevated; same audio-host check; no Audiosrv restart, no bcdedit)
param([switch]$Asio, [switch]$Force)
$ErrorActionPreference = 'Stop'
$hosts = 'reaper', 'reaper_host32', 'reaper_host64', 'obs64', 'obs32', 'CrossLinkStudio', 'crosslink_node'
$running = foreach ($h in $hosts) { Get-Process -Name $h -ErrorAction SilentlyContinue | Select-Object -ExpandProperty ProcessName }
if ($running -and -not $Force) { Write-Output ("REFUSED: running: {0}" -f (($running | Sort-Object -Unique) -join ', ')); exit 3 }
if ($Asio) {
    $target = Join-Path (Join-Path $env:ProgramFiles 'CrossLink') 'CrossLinkAsioV2.dll'
    if (Test-Path $target) { Start-Process "$env:WINDIR\System32\regsvr32.exe" -ArgumentList '/u', '/s', "`"$target`"" -Wait; Write-Output "unregistered $target" }
}
