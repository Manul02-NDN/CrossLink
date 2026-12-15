# CrossLink — ULAC-256 Edition

CrossLink передає до 256 каналів аудіо (48 / 96 kHz, 16 / 24 біт) по локальній мережі між Mac і Windows.
Він складається з таких частин:

- системний віртуальний аудіодрайвер:
  - macOS — CoreAudio HAL;
  - Windows — ASIO-міст; ядро WaveRT поки лише як вихідний код;
- рушій CrossLinkEngine на `libulac256` v1.8.1-eth-certified;
- студійна консоль CrossLink Studio.

Архітектура описана в [docs/crosslink_architecture.md](docs/crosslink_architecture.md), результати перевірки — у
[docs/crosslink_ulac_virtual_driver_report.md](docs/crosslink_ulac_virtual_driver_report.md).

## Ліцензійна політика

Тут лише власний код на нативних API ОС. Сторонніх компонентів 0, усі залежності — системні
(див. [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)). Не використовуються:

- GPL / LGPL / AGPL;
- Steinberg ASIO / VST SDK;
- Qt, JUCE;
- сторонні бінарні драйвери.

Перевіряє це `scripts/check_license_compliance.{sh,ps1}` (входить у ctest).

## Збірка

Потрібен `libulac256` поруч: `../LanVid/ulac256`, або передайте `-DULAC256_DIR=...`.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
```

```bash
cmake --build build && ctest --test-dir build
```

- **macOS:** Xcode Command Line Tools, arm64.
- **Windows:** VS 2022 BuildTools x64 (Developer PowerShell), Ninja; MSVC збирає з `/arch:AVX2`.
- **ASan + UBSan:** `-DCROSSLINK_ASAN=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo`. У Debug -O0 кодек не встигає в
  реальному часі.

Що виходить після збірки:

| Файл | Що це |
|---|---|
| `crosslink_node` | консольний вузол TX / RX / Duplex / discovery |
| `CrossLink Studio.app` / `CrossLinkStudio.exe` | UI |
| `CrossLinkAudio.driver` | macOS HAL-драйвер |
| `CrossLinkAsioV2.dll` | Windows ASIO-міст |

## Встановлення драйверів

Скрипти змінюють систему, тож запускайте їх **лише вручну**. Перед роботою вони перевіряють, що аудіо-застосунки
закриті. Аудіосервіс не перезапускають без явної згоди, `bcdedit` не виконують ніколи.

### Тест у REAPER: точні команди

**macOS.** Закрийте REAPER та інші аудіо-застосунки, потім у Terminal з кореня репозиторію (одна команда):

```bash
sudo scripts/install_macos_driver.sh build-mac/CrossLinkAudio.driver
```

Скрипт скопіює бандл у `/Library/Audio/Plug-Ins/HAL` (стару версію збереже в
`/Library/Audio/Plug-Ins/CrossLink-backups`) і перевірить підпис. Потім спитає, чи перезапускати `coreaudiod`; якщо
відмовитися, драйвер підхопиться після виходу з сеансу або перезавантаження. У REAPER: *Preferences → Audio → Device*
→ *CoreAudio* → вхід/вихід **CrossLink Audio**, потім запустіть `crosslink_node` або CrossLink Studio з
`--source virtual` / `--sink virtual`. Видалення: `sudo scripts/uninstall_macos_driver.sh`.

**Windows.** Закрийте REAPER, OBS та інші аудіо-застосунки, потім у PowerShell **від адміністратора** з кореня
репозиторію (одна команда):

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install_windows_driver.ps1 -Asio build-win\CrossLinkAsioV2.dll
```

Скрипт скопіює DLL у `%ProgramFiles%\CrossLink` (стару версію збереже як `.bak-<час>`) і зареєструє її через
`regsvr32 /s`. `Audiosrv` не чіпає. У REAPER: *Options → Preferences → Audio → Device* → *ASIO* → **CrossLink ASIO
(ULAC-256)**. Частоту й буфер вашого основного ASIO-інтерфейсу (наприклад, Fireface) це не змінює. Видалення:
`powershell -ExecutionPolicy Bypass -File scripts\uninstall_windows_driver.ps1 -Asio`.

**Windows, WaveRT (необов'язково).** Див. [driver/windows_wdm/README.md](driver/windows_wdm/README.md); потрібні WDK і
підпис. Якщо ядерний драйвер встановлено, рушій сам відкриває `\\.\CrossLinkBus` (`WinKernelWaveRtBridge`) і мапить
його шину; без драйвера він тихо працює через SHM Ring v2 (`bus=kernel` / `bus=shm` у рядку `CL_STAT`).

## Параметри синхронізації (v1.0.0-ulac)

| Параметр | CLI | `.clnk` | Значення |
|---|---|---|---|
| Розмір кадру N | `--frame 32\|48\|96\|192` | `frame_samples` | 0 = 1 мс (48 при 48 kHz, 96 при 96 kHz) |
| Pre-warm SESSION + PTP | `--prewarm-ms N` | `prewarm_ms` | 0 = за транспортом: Ethernet / Jumbo 20 мс, Wi-Fi 200 мс |

## Порти

| Порт | Призначення |
|---|---|
| UDP 50210 | RX за замовчуванням |
| UDP 50300 | discovery (маяки CLNK) |
| 50217 | лише тести loopback |
