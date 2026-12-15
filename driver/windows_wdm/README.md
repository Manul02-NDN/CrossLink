# CrossLink WaveRT — Windows kernel virtual audio driver (source)

Own PortCls / WaveRT adapter. It has two endpoint pairs:

| Endpoint | Render (apps play) | Capture (apps record) |
|---|---|---|
| **CrossLink System (2 ch)** | → bus `sys_tx` (the engine sums it into source channels 1-2) | ← bus `rx` lanes `sys_in_first`, +1 |
| **CrossLink Multitrack** | → bus `tx` (64 ch, `KSAUDIO_SPEAKER_DIRECTOUT`) | ← bus `rx` |

## Status

**Source only. It has not been compiled.** The development machines (macOS M1 Pro; studio-pc with VS 2022
BuildTools) have no Windows Driver Kit (WDK), and the WDK headers (`portcls.h`, `stdunk.h`, `ks.h`) are needed even
for a syntax check. The bus layout the driver shares with the engine *was* checked: compiled as C11 with
`CL_SHM_KERNEL` (the `volatile` instead of `std::atomic` mode this driver uses), `sizeof(ClShmRing)`, `sizeof(ClShmClock)`,
`sizeof(ClShmHeader)` and `offsetof(ClShmHeader, rx)` are 192 / 64 / 896 / 320 bytes, the same as the C++ build.

Until it is built and signed, Windows uses the **user-mode path**, which runs on studio-pc today:

* **CrossLink ASIO (ULAC-256)**: `driver/windows_asio_bridge`, 256 in / 256 out on the same SHM bus v2. Any ASIO
  host (REAPER, …) sees it after `scripts\install_windows_driver.ps1 -Asio`.
* **WASAPI** shared / exclusive device I/O and **WASAPI Loopback** of the default output (engine sources
  `Physical` / `Loopback`).

## Design

* **Bus.** `cl_kbus.cpp` keeps the bus in non-paged pool with the exact SHM v2 layout of
  `include/crosslink/cl_virtual_shm.h`. The control device `\\.\CrossLinkBus` maps it into the engine's process
  (`IOCTL_CROSSLINK_MAP_BUS`: one process at a time; it is unmapped on `IRP_MJ_CLEANUP`). After that, the engine
  uses the same code as with the user-mode mapping.
* **Streams.** WaveRT cyclic buffers come from `AllocatePagesForMdl`. The position is QPC time since RUN. A 1 ms
  high-resolution `ExTimer` moves the span between the last copied position and the current position between the
  buffer and the bus at `DISPATCH_LEVEL`. Float conversion is wrapped in `KeSaveExtendedProcessorState`.
* **Clock.** The driver publishes heartbeat, IO frames and the clock anchor (sample time ↔ QPC ns, nominal period)
  on every copy, like the macOS HAL plug-in and the ASIO bridge.
* **No engine.** Capture is silent and render data is dropped. The endpoint keeps running, so applications never stall.
* **Formats.** 48 / 96 kHz; 16 / 24 / 32-bit PCM or 32-bit float.

## Build

1. Install Visual Studio 2022 (Desktop C++), then the matching **WDK** (10.0.22621 or newer) and its VS extension.
2. In a Developer PowerShell, run `driver\windows_wdm\build_wdm.ps1 -Configuration Release`.
   The output goes to `out\Release\CrossLinkWaveRT\` (`.sys`, `.inf`, `.cat`).

## Signing

* **Development:** `sign_wdm_test.ps1` creates a self-signed code-signing certificate and signs `.sys` and `.cat`.
  A test-signed kernel driver loads only in TESTSIGNING mode. The scripts **never** run `bcdedit`. The machine owner
  does that by hand, elevated: `bcdedit /set testsigning on`, then reboot. Undo it with
  `bcdedit /set testsigning off`. The owner also imports the certificate into `LocalMachine\Root` and
  `LocalMachine\TrustedPublisher`.
* **Release:** attestation signing through the Microsoft Partner Center (hardware dev center account plus an EV
  code-signing certificate). The signed package installs on stock Windows 10/11 without test mode.

## Install / remove

`scripts\install_windows_driver.ps1 -WaveRT <package dir>` (elevated) installs the package. First it checks that no
audio host is running (`reaper.exe`, `reaper_host32.exe`, `obs64.exe`, …). It never restarts `Audiosrv` and never
runs `bcdedit`. It uses `pnputil /add-driver` with a root-enumerated device `Root\CrossLinkWaveRT`.
`scripts\uninstall_windows_driver.ps1` reverses it.
