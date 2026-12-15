# CrossLink drivers for Windows — controlled installer (run elevated, never runs by itself).
#   -Asio <CrossLinkAsioV2.dll>   registers CrossLink ASIO (ULAC-256) (regsvr32: HKCR\CLSID + HKLM\SOFTWARE\ASIO)
# Safety: refuses while an audio host runs (REAPER, OBS, DAWs); never restarts Audiosrv; never runs bcdedit.
param([string]$Asio = '', [switch]$Force)
$ErrorActionPreference = 'Stop'
$id = [Security.Principal.WindowsIdentity]::GetCurrent()
if (-not (New-Object Security.Principal.WindowsPrincipal($id)).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Output 'ERROR: run this script from an elevated PowerShell'; exit 2
}
$hosts = 'reaper', 'reaper_host32', 'reaper_host64', 'obs64', 'obs32', 'Cubase*', 'Nuendo*', 'Studio One', 'Ableton Live*', 'Bitwig Studio',
         'FL64', 'Pro Tools', 'Audition', 'vMix64', 'Teams', 'Zoom', 'CrossLinkStudio', 'crosslink_node'
$running = foreach ($h in $hosts) { Get-Process -Name $h -ErrorAction SilentlyContinue | Select-Object -ExpandProperty ProcessName }
if ($running -and -not $Force) {
    Write-Output ("REFUSED: audio applications are running: {0}. Close them and run again." -f (($running | Sort-Object -Unique) -join ', '))
    exit 3
}
if ($Asio) {
    if (-not (Test-Path $Asio)) { Write-Output "ERROR: not found: $Asio"; exit 2 }
    $dst = Join-Path $env:ProgramFiles 'CrossLink'
    New-Item -ItemType Directory -Force -Path $dst | Out-Null
    $target = Join-Path $dst 'CrossLinkAsioV2.dll'
    if (Test-Path $target) { Copy-Item $target "$target.bak-$(Get-Date -Format yyyyMMdd-HHmmss)" }
    Copy-Item $Asio $target -Force
    $p = Start-Process -FilePath "$env:WINDIR\System32\regsvr32.exe" -ArgumentList '/s', "`"$target`"" -Wait -PassThru
    if ($p.ExitCode -ne 0) { Write-Output "ERROR: regsvr32 failed ($($p.ExitCode))"; exit 4 }
    Write-Output "registered: CrossLink ASIO (ULAC-256) -> $target (HKLM\SOFTWARE\ASIO\CrossLink ASIO (ULAC-256))"
}
if (-not $Asio) { Write-Output 'usage: install_windows_driver.ps1 -Asio <CrossLinkAsioV2.dll>' }
