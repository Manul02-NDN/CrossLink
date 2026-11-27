# CrossLink Controller

Кросплатформений (**Windows / macOS / Linux**) контролер мережевої аудіо- та MIDI-комутації для екосистеми **CrossLink** (`CLAP v1` 64ch AoIP + `MIDI 2.0` + `Personal Monitor Bus` + `CrossLink Grid L2 0x88B6` 256ch) з нативним інтерфейсом на **C++20 + SDL3 (Metal / Direct3D 11 / Vulkan) + Custom Studio UI поверх Dear ImGui**.

## Архітектура: Контролер та Головний CrossLink Server
- **CrossLink Controller** виконує легкі завдання керування: топологія пристроїв, візуальна карта і 2-режимна матриця, сценарії, телеметрія, налаштування протоколу й персонального моніторингу.
- **Головний CrossLink Server** бере на себе важке аудіонавантаження (багатоканальне мікшування, кодування та DSP) — перемикання доступне у вкладці **Моніторинг → Головний CrossLink Server** або через меню `⋯`.

## Можливості
- **100% нативне аудіо-ядро C++20 (`libcrosslink_core`) + підтримка запланованих режимів**:
  - Формати: `PCM 16`, `PCM 24`, `PCM 32f`, `FLAC 24 (План)`, `Opus LL (CELT 2.5 ms)`, `IMA-ADPCM`; частоти `44.1 / 48 / 96 / 192 kHz`, бітрейти `64..320 кбіт/с/кан.`, `2–64 кан.` (до `256 кан.` у Grid L2).
  - Протоколи: нативні `CLAP v1 (UDP)`, `CrossLink Grid (L2 0x88B6)`, `Personal Monitor Bus (UDP 5020)` + заплановані `AES67`, `SRT / ARQ`, `WebRTC ICE`, `Thunderbolt / USB Direct`.
- **Затримка, захист і синхронізація**: `1..2000 мс` з точним степером `▲/▼` та користувацькими пресетами, `Авто / Фіксована`, `Feedback Loop Guard`, `XOR FEC + NACK + 1+1 Wi-Fi`, `AES-128 / DTLS (План)`, `Atomic Frame Lock`, `Underrun Prefill`, `Dual-NIC 1+1 Failover`, `MasterClock Kalman`, `ControlSync 3×`, `Grid L2 Master/Slave`, `PTPv2 / Word Clock / Adaptive PLL (План)`.
- **Пристрої та NVA Hub**: фізичні інтерфейси ОС (CoreAudio / WASAPI + ASIO / ALSA), SHM DAW Bus (`CrossLinkAudioBus_v1`), комбіновані пристрої (із захистом від циклів і вибором Clock Source), віртуальні пристрої з інтерактивним набором каналів, розкривні списки каналів із міні-VU, віддалений `SRC` та LAN Auto-Discovery (`UDP 5021`).
- **Комутація (Карта + 2-режимна Матриця)**:
  - Суворі правила: `Пристрій → Блок` та `Блок ↔ Блок` (із захистом від `Пристрій → Пристрій`), безперетинний роутер кабелів (`Схема / Плавні`, 12 кольорів, інспектор дроту), магнітне прилипання блоків.
  - Матриця: **`Мережа`** та **`Усередині блоку`** з вертикально повернутими заголовками, фільтрами виходів, `Стерео / Моно`, `MIDI Panic` і сценаріями.
- **Моніторинг та Мобільне прев'ю**: контрольний мікшер (Main Mix / AoIP RX / будь-який пристрій), Monitor DSP-рек (`HPF`, `3-Band EQ`, `Compressor + Limiter`, `Reverb [План]`), 4 адаптивні KPI-картки, реалтайм-графік, `Тест каналу` + `Спайк`, та **Мобільна версія (iOS / Android прев'ю)** поруч із сервером **Personal Monitor Bus (UDP 5020)**.

## Збірка

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Запуск

```bash
./build/CrossLinkServer                 # Нативний GUI CrossLink Controller (Metal / D3D11 / Vulkan)
./build/CrossLinkServer --demo          # Запуск із демо-студією (хости, iPhone, Pixel, NVA Hub, маршрути)
./build/CrossLinkServer --channel-test  # Із запущеним loopback-тестом кодування/декодування
./build/CrossLinkServer --headless      # Безвіконний серверний режим (Linux / Windows / macOS)
```
