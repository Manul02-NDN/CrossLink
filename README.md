# CrossLink — ULAC-256 Edition

CrossLink передає до 256 каналів аудіо (48 / 96 kHz, 16 / 24 біт) по локальній мережі між Mac і Windows.
Він складається з таких частин:

- системний віртуальний аудіодрайвер:
  - macOS — CoreAudio HAL;
  - Windows — ASIO-міст (плюс WASAPI і SHM Ring v2 у рушії);
- рушій CrossLinkEngine на `libulac256` v1.8.1-eth-certified;
- студійна консоль CrossLink Studio.

Архітектура описана в [docs/crosslink_architecture.md](docs/crosslink_architecture.md), результати перевірки — у
[docs/crosslink_ulac_virtual_driver_report.md](docs/crosslink_ulac_virtual_driver_report.md).

## Готові інсталятори (`Suite v3.4.0`)

- **Windows (x64):** [`LanVid-Suite-v3.4.0-Windows-x64-Setup.exe`](https://github.com/Manul02-NDN/lanvid/releases/download/suite-v3.4.0/LanVid-Suite-v3.4.0-Windows-x64-Setup.exe) (`CrossLink Studio v1.2.0` + `CrossLinkAsioV2.dll`)
- **macOS (arm64):** [`LanVid-Suite-v3.4.0-macOS.pkg`](https://github.com/Manul02-NDN/lanvid/releases/download/suite-v3.4.0/LanVid-Suite-v3.4.0-macOS.pkg) / [`LanVid-Suite-v3.4.0-macOS.dmg`](https://github.com/Manul02-NDN/lanvid/releases/download/suite-v3.4.0/LanVid-Suite-v3.4.0-macOS.dmg) (`CrossLink Studio` + `crosslink_node` + `CrossLinkAudio.driver`)
- **Linux (x86_64):** [`lanvid-suite_3.4.0_amd64.deb`](https://github.com/Manul02-NDN/lanvid/releases/download/suite-v3.4.0/lanvid-suite_3.4.0_amd64.deb) / [`LanVid-Suite-v3.4.0-Linux-x86_64.run`](https://github.com/Manul02-NDN/lanvid/releases/download/suite-v3.4.0/LanVid-Suite-v3.4.0-Linux-x86_64.run) (`crosslink_node` + `crosslink-virtual-sink` + `crosslink-node@.service`)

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

Ядерного драйвера WaveRT у `main` немає: його нескомпільований вихідний код збережено в локальній гілці
`draft/windows-wdm`.

### Прямий слот для нашої DAW

DAW підключається до власного екземпляра рушія через окремий іменований слот шини, тож ніколи не конкурує зі
встановленим `CrossLinkAudio.driver` або `CrossLinkAsioV2.dll` за позиції системного слота:

```bash
crosslink_node --mode duplex --peer <IP> --source virtual --sink virtual --shm-name CrossLink_DAW_Direct
```

У CrossLink Studio той самий вибір — сегмент **SYS BUS / DAW BUS** у зоні I/O; у `.clnk` — ключ `shm_name`.
У вільних байтах 896-байтного заголовка `cl_virtual_shm.h` рушій ~100 разів/с публікує через seqlock блок
телеметрії (`engine_state`, `wire_mbps_x100`, `fill_cur_us`, `pll_ppm_x1000`, `fec_healed`, `plc_frames`,
`underruns`, `link_gaps`, `peer_count`, `telem_flags`); DAW читає його за O(1) функцією `telemetry_read()`.
DAW публікує `daw_active_tx_mask[4]` (`daw_mask_publish()`): рушій шле цифровий нуль (0 біт/с у ULAC-256) на
всіх каналах поза маскою. Зсуви всіх кілець не змінились, тож драйвери v1.0.0 сумісні з цим заголовком.

## Параметри синхронізації (v1.0.1-ulac)

| Параметр | CLI | `.clnk` | Значення |
|---|---|---|---|
| Розмір кадру N | `--frame 32\|48\|96\|192` | `frame_samples` | 0 = 1 мс (48 при 48 kHz, 96 при 96 kHz) |
| Pre-warm SESSION + PTP | `--prewarm-ms N` | `prewarm_ms` | 0 = за транспортом: Ethernet / Jumbo 20 мс, Wi-Fi 200 мс |
| Слот шини | `--shm-name NAME` | `shm_name` | порожньо = системний слот драйверів; `CrossLink_DAW_Direct` = DAW |

## Порти

| Порт | Призначення |
|---|---|
| UDP 50210 | RX за замовчуванням |
| UDP 50300 | discovery (маяки CLNK) |
| 50217 | лише тести loopback |
