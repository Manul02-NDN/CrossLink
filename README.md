# CrossLink Studio — 256×256 Побітово Точний AoIP-Маршрутизатор (`ULAC-256` + `CFAB2`)

[![Suite Release](https://img.shields.io/badge/LanVid_Suite-v6.5.1-0A84FF?style=flat-square&logo=github)](https://github.com/Manul02-NDN/lanvid/releases/latest)
[![Codec](https://img.shields.io/badge/ULAC--256-0--FP_Bit--Exact-2EA043?style=flat-square)](https://github.com/Manul02-NDN/ulac256)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue?style=flat-square)](LICENSE)

> **English Summary:** **CrossLink Studio** (shipped in **LanVid & CrossLink Studio Suite v6.5.1**) is a 100% sovereign `MIT` 256×256 Audio-over-IP router, **1-click `⚡ Простий Ефір` (`8..256` ch) stage bridge**, LAN audio device matrix, `LAN MIDI2` hub, and system virtual audio driver (`CrossLinkAsioV2.dll` 256-ch Multi-Host `SPMC` Virtual ASIO with `PI-PLL` DAC clock servo on Windows; `CrossLinkAudio.driver` 256-ch CoreAudio HAL on macOS; `crosslink_node` + PipeWire/ALSA sink on Linux). Powered by the deterministic `0-FP` `libulac256` codec (`48 / 96 kHz`, `RAID-6 / Cauchy FEC`, `Q24 Polyphase ASRC`), `rt_alloc == 0`, and `SSE4.2` to `AVX2` runtime CPUID dispatch.

**CrossLink Studio** — кросплатформний студійний маршрутизатор мережевого звуку до **256×256 каналів** (`48 / 96 кГц`, `24 біти`), системний віртуальний аудіодрайвер для будь-яких DAW і прямий міст до ефірної станції [`BroadcastDAW v6.5.1`](https://github.com/Manul02-NDN/BroadcastDAW), плагіна [`obs-lanvid`](https://github.com/Manul02-NDN/obs-lanvid) та виділеного аудіосервера [`ChronoOS v2.4.1`](https://github.com/Manul02-NDN/ChronoOS).

---

## Готові інсталятори (`LanVid & CrossLink Studio Suite v6.5.1`)

- **Windows x64 (`SSE4.2+` / `AVX2`):** **[`LanVid-Suite-Windows-x64-Setup.exe`](https://github.com/Manul02-NDN/lanvid/releases/latest/download/LanVid-Suite-Windows-x64-Setup.exe)** (`CrossLinkStudio.exe`, `crosslink_node.exe`, системний 256-канальний драйвер `CrossLinkAsioV2.dll`)
- **macOS (`Apple Silicon arm64`):** **[`LanVid-Suite-macOS.pkg`](https://github.com/Manul02-NDN/lanvid/releases/latest/download/LanVid-Suite-macOS.pkg)** · **[`LanVid-Suite-macOS.dmg`](https://github.com/Manul02-NDN/lanvid/releases/latest/download/LanVid-Suite-macOS.dmg)** (`CrossLink Studio.app`, `crosslink_node`, системний драйвер `CrossLinkAudio.driver`)
- **Linux (`x86_64`):** **[`lanvid-suite_amd64.deb`](https://github.com/Manul02-NDN/lanvid/releases/latest/download/lanvid-suite_amd64.deb)** · **[`LanVid-Suite-Linux-x86_64.run`](https://github.com/Manul02-NDN/lanvid/releases/latest/download/LanVid-Suite-Linux-x86_64.run)** (`crosslink_node`, `crosslink-virtual-sink`, `crosslink-node@.service`)

---

## Ключові можливості

- **3-кроковий режим `⚡ Простий Ефір` (`8..256` каналів) + `PI-PLL` синхронізація годинників:** стартова вкладка в 1 клік з'єднує сервер `ChronoOS v2.4.1` (`1. Швидкий Ефір`), локальну DAW (`BroadcastDAW` або будь-яку ASIO DAW / **Blackmagic Fairlight Live**) та фізичний аудіовихід ПК (RME Fireface UCX, Audient, WASAPI) із замкненою петлею `PI-PLL` (`±300 ppm`) та нулем динамічних RT-алокацій.
- **Детермінований транспорт `ULAC-256` (`0 FP`) + `RAID-6 / Cauchy FEC`:** побітова точність передачі `24-біт PCM` (`L0 max_err == 0`), відновлення втрачених UDP-сегментів на льоту без повторних запитів, резервування `SMPTE 2022-7` (`1+1`) та фазокогерентний `Q24 Polyphase ASRC` для зшивки незалежних апаратних клок-доменів.
- **Системні віртуальні драйвери без сторонніх SDK (Multi-Host `SPMC`):**
  - **Windows:** `CrossLinkAsioV2.dll` (`256×256` каналів для Fairlight Live, REAPER, Cubase, Ableton Live, Studio One — чиста власна реалізація COM ABI без заголовків Steinberg ASIO SDK, із безкурсорним Multi-Host `SPMC` читанням RX та ізольованими слотами повернення `CrossLink_ASIO_MultiTx` для одночасної роботи кількох ASIO-хостів).
  - **macOS:** `CrossLinkAudio.driver` (`256×256` CoreAudio AudioServerPlugIn у `/Library/Audio/Plug-Ins/HAL`).
  - **Спільна пам'ять Zero-Copy (`CrossLink SHM Ring v2`):** прямий обмін із `BroadcastDAW` та 256-канальним Broadcast Tap у `obs-lanvid`.
- **Матриця `256×256`, сцени `.clscene` та автовиявлення `CFAB1 / CFAB2`:** візуальна матриця комутації з індикацією рівнів реального сигналу (чесна тиша `-inf dB` без демо-генерації), збереження й завантаження сцен `.clscene` через системні діалоги й `Drag & Drop` (повна підтримка кириличних `UTF-16` шляхів), синхронізація 256 імен каналів `CSPL2` із `ChronoOS v2.4.1` та двосторонній міст `LAN MIDI2 (:50215)`.

---

## Збірка з вихідного коду

Потребує репозиторію [`ulac256`](https://github.com/Manul02-NDN/ulac256) поруч (`../ulac256` або `-DULAC256_DIR=...`).

```powershell
# Windows x64 (MSVC + Ninja, SSE4.2 baseline + runtime CPUID AVX2)
cmake -S . -B build-win64 -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-win64 --config Release --parallel
ctest --test-dir build-win64 --output-on-failure
```

```bash
# macOS (arm64) / Linux (x86_64)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Ліцензія
100% **[MIT License](LICENSE)** (`0` GPL/LGPL, `0` JUCE/Qt, `0` Steinberg SDK).
