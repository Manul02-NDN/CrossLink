# CrossLink Controller

Єдиний кросплатформений (**Windows / macOS / Linux**) застосунок для керування мережевою аудіо- та MIDI-комутацією, кодуванням/декодуванням і всіма налаштуваннями екосистеми **CrossLink** (`CLAP v1` 64ch AoIP + `MIDI 2.0` + `Personal Monitor Bus` + `CrossLink Grid L2 0x88B6` 256ch) з нативним інтерфейсом на **C++20 + SDL3 (Metal / Direct3D 11 / Vulkan) + Custom Studio UI поверх Dear ImGui**.

## Можливості
- **Повне нативне аудіо-ядро C++20 (`libcrosslink_core`) у єдиному застосунку**:
  - Формати: `PCM 16`, `PCM 24`, `PCM 32f`, `FLAC 24 (План)`, `Opus LL (CELT 2.5 ms)`, `IMA-ADPCM`; частоти `44.1 / 48 / 96 / 192 kHz`, бітрейти `64..320 кбіт/с/кан.`, `2–64 кан.` (до `256 кан.` у Grid L2), CPU SIMD (`NEON / AVX2 / SSE4.2`).
  - Протоколи: нативні `CLAP v1 (UDP)`, `CrossLink Grid (L2 0x88B6)`, `Personal Monitor Bus (UDP 5020)` + заплановані `AES67`, `SRT / ARQ`, `WebRTC ICE`, `Thunderbolt / USB Direct`.
- **Затримка, захист і синхронізація**: `1..2000 мс` з точним степером `▲/▼` та користувацькими пресетами, `Авто / Фіксована`, `Feedback Loop Guard`, `XOR FEC + NACK + 1+1 Wi-Fi`, `AES-128 / DTLS (План)`, `Atomic Frame Lock`, `Underrun Prefill`, `Dual-NIC 1+1 Failover`, `MasterClock Kalman`, `ControlSync 3×`, `Grid L2 Master/Slave`, `PTPv2 / Word Clock / Adaptive PLL (План)`.
- **Пристрої та NVA Hub**: фізичні інтерфейси ОС (CoreAudio / WASAPI + ASIO / ALSA), SHM DAW Bus (`CrossLinkAudioBus_v1`), комбіновані пристрої (із захистом від циклів і вибором Clock Source), віртуальні пристрої з інтерактивним набором каналів, розкривні списки каналів із міні-VU, віддалений `SRC` та LAN Auto-Discovery (`UDP 5021`).
- **Комутація (Карта + 2-режимна Матриця)**:
  - Суворі правила: `Пристрій → Блок` та `Блок ↔ Блок` (із захистом від `Пристрій → Пристрій`), безперетинний роутер кабелів (`Схема / Плавні`, 12 кольорів, інспектор дроту), магнітне прилипання блоків.
  - Матриця: **`Мережа`** та **`Усередині блоку`** з вертикально повернутими заголовками, фільтрами виходів, `Стерео / Моно`, `MIDI Panic` і сценаріями.
- **Моніторинг та Мобільне прев'ю**: контрольний мікшер (Main Mix / AoIP RX / будь-який пристрій), Monitor DSP-рек (`HPF`, `3-Band EQ`, `Compressor + Limiter`, `Reverb [План]`), 4 адаптивні KPI-картки, реалтайм-графік, `Тест каналу` + `Спайк`, та **Мобільна версія (iOS / Android прев'ю)** поруч із **Personal Monitor Bus (UDP 5020)**.

## Збірка

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Віртуальні 64-канальні DAW-драйвери (`CrossLinkAudioBus_v1`)

Збірка автоматично компілює нативний 64-канальний віртуальний аудіодрайвер, який зв'язує будь-яку DAW (Ableton Live, Reaper, Cubase, Logic Pro, Pro Tools, FL Studio, Studio One) із `CrossLink Controller` через lock-free shared-memory шину `CrossLinkAudioBus_v1`:

* **Windows (`CrossLinkASIO.dll` → `CrossLink Virtual ASIO`, 64 In / 64 Out):**
  * Інсталятор `CrossLink-Controller-*-Windows-x64-Setup.exe` реєструє драйвер автоматично.
  * Для портативної збірки або ручної реєстрації запустіть від адміністратора `scripts\install_windows_asio.bat` (або `regsvr32 /s build\CrossLinkASIO.dll`).
* **macOS (`CrossLinkAudio.driver` → `CrossLink Virtual 64ch`, Universal arm64 + x86_64):**
  * Інсталятор `CrossLink-Controller-*-macOS-arm64.pkg` встановлює застосунок і драйвер автоматично.
  * З локальної збірки запустіть `./scripts/install_macos_driver.command` (копіює у `/Library/Audio/Plug-Ins/HAL/CrossLinkAudio.driver` і перезапускає `coreaudiod`).
* **Linux (`crosslink-audio-bridge` → `CrossLink-64ch`, JACK / PipeWire):**
  * Запустіть `pw-jack ./build/crosslink-audio-bridge` (з `--pulse` для системного sink).

## Запуск

```bash
./build/CrossLinkController                 # Нативний GUI CrossLink Controller (Metal / D3D11 / Vulkan)
./build/CrossLinkController --demo          # Запуск із демо-студією (хости, iPhone, Pixel, NVA Hub, маршрути)
./build/CrossLinkController --channel-test  # Із запущеним loopback-тестом кодування/декодування
./build/CrossLinkController --headless      # Безвіконний режим (Linux / Windows / macOS)
```
