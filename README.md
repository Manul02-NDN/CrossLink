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

- **macOS:** `sudo scripts/install_macos_driver.sh <build>/CrossLinkAudio.driver`. Драйвер ставиться в
  `/Library/Audio/Plug-Ins/HAL`. CoreAudio побачить його після перезапуску `coreaudiod`: скрипт спитає, чи
  перезапускати.
- **Windows, ASIO:** у PowerShell від адміністратора:
  `scripts\install_windows_driver.ps1 -Asio <build>\CrossLinkAsioV2.dll`.
- **Windows, WaveRT:** див. [driver/windows_wdm/README.md](driver/windows_wdm/README.md). Потрібні WDK і підпис.

## Порти

| Порт | Призначення |
|---|---|
| UDP 50210 | RX за замовчуванням |
| UDP 50300 | discovery (маяки CLNK) |
| 50217 | лише тести loopback |
