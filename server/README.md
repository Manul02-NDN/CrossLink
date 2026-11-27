# CrossLink Server

Кросплатформений (**Windows / macOS / Linux**) аудіо-сервер, який перетворює сигнал із **фізичних аудіопристроїв ОС** (CoreAudio / WASAPI / ASIO / ALSA) у нативний протокол **CrossLink** та назад, із **нативною wire-рівневою інтеграцією з CrossLink Controller**.

Інтерфейс: **C++20 + SDL3 (Metal / Direct3D 11 / Vulkan) + Custom Studio UI поверх Dear ImGui**.

## Що вміє CrossLink Server
- **Фізичні аудіопристрої → Протокол CrossLink**: автоматично виявляє фізичні аудіоінтерфейси цього комп'ютера, вмикає/вимикає їх у реальному часі та послідовно відображає їхні канали в потік CrossLink (`TX Ch` / `RX Ch`), беручи на себе все навантаження захоплення, кодування та декодування.
- **Вид передачі та вибір мережевого обладнання**:
  - `CLAP v1 (UDP / IP)`: вибір основного мережевого інтерфейсу (`Primary NIC`), резервного інтерфейсу (`Dual-NIC 1+1 Failover`), портів `RX / TX / Discovery` та `MTU`.
  - `CrossLink Grid (L2 0x88B6)`: вибір Ethernet-адаптера Layer-2 без IP, `IEEE 802.1Q / 802.1p VLAN QoS (PCP=6)`, роль `Stagebox I/O` та `L2 Clock Master / Slave`.
- **Налаштування кодека**: `PCM 16`, `PCM 24`, `PCM 32f`, `Opus LL (CELT 2.5 ms @ 48 kHz)`, `IMA-ADPCM`, частота `48 / 96 kHz`, бітрейт `64–256 кбіт/с/кан.`, блок I/O `128 / 256 / 512 семплів`, прискорення `CPU SIMD`.
- **Налаштування протоколу CrossLink**: `Авто` / `Фіксована` затримка (`2..2000 мс` Reliability Ladder), `1+1 Wi-Fi` резервування (+stagger, `XOR FEC + NACK`), `Atomic Frame Lock`, `Underrun Prefill`, тактування (`MasterClock Kalman`, `Deterministic ±1000 ppm`, `Grid L2 Clock`).
- **Нативна інтеграція з CrossLink Controller**:
  - Автовиявлення `UDP 5021` (`CLDS_PRB / CLDS_RSP`) із публікацією реальних фізичних пристроїв і каналів.
  - Дзеркальні порти за замовчуванням (`Server RX 5004 / TX 5005` ↔ `Controller TX 5004 / RX 5005`) — працює навіть на одному комп'ютері без конфліктів портів.
  - Автоматична прив'язка до знайденого або вхідного контролера + пряме підключення по `IP:Port`.
  - Двосторонній `ControlSync` (3× redundant) — контролер може змінювати кодек, бітрейт і буфер сервера на льоту.
  - У режимі `Grid L2` працює як нативний `kStageboxIo` і виконує децентралізовані P2P-маршрути (`L2RouteRulePayload`) від `CrossLink Controller L2`.

## Збірка та запуск

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure

./build/CrossLinkServer                 # Нативний GUI (Metal / D3D11 / Vulkan)
./build/CrossLinkServer --headless      # Серверний режим без вікна
./build/CrossLinkServer --channel-test  # Із запущеним loopback-тестом
```
