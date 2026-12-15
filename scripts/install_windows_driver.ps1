# CrossLink drivers for Windows — controlled installer (run elevated, never runs by itself).
#   -Asio <CrossLinkAsioV2.dll>   registers CrossLink ASIO (ULAC-256) (regsvr32: HKCR\CLSID + HKLM\SOFTWARE\ASIO)
#   -WaveRT <package dir>         installs the signed CrossLink WaveRT kernel package (needs devcon.exe from the WDK
#                                 to create the root device Root\CrossLinkWaveRT)
# Safety: refuses while an audio host runs (REAPER, OBS, DAWs); never restarts Audiosrv; never runs bcdedit.
param([string]$Asio = '', [string]$WaveRT = '', [switch]$Force)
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
if ($WaveRT) {
    $inf = Join-Path $WaveRT 'CrossLinkWaveRT.inf'
    if (-not (Test-Path $inf)) { Write-Output "ERROR: $inf not found (build it with driver\windows_wdm\build_wdm.ps1)"; exit 2 }
    $sig = Get-AuthenticodeSignature (Join-Path $WaveRT 'CrossLinkWaveRT.sys')
    if ($sig.Status -ne 'Valid') {
        Write-Output "NOTE: CrossLinkWaveRT.sys signature status: $($sig.Status). A test-signed driver only loads in TESTSIGNING mode,"
        Write-Output '      which this script does not enable (bcdedit is left to the machine owner, see driver\windows_wdm\README.md).'
    }
    pnputil /add-driver $inf
    $devcon = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\Tools' -Recurse -Filter devcon.exe -ErrorAction SilentlyContinue | Where-Object { $_.FullName -match 'x64' } | Select-Object -First 1
    if ($devcon) { & $devcon.FullName install $inf 'Root\CrossLinkWaveRT' }
    else { Write-Output 'driver package staged; create the device with: devcon install CrossLinkWaveRT.inf Root\CrossLinkWaveRT (devcon.exe is part of the WDK)' }
}
if (-not $Asio -and -not $WaveRT) { Write-Output 'usage: install_windows_driver.ps1 -Asio <CrossLinkAsioV2.dll> | -WaveRT <package dir>' }
