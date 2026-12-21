# CrossLink (ULAC-256 Edition): архітектура

CrossLink передає до 256 каналів аудіо по локальній мережі між Mac і Windows. Транспорт і кодек — бібліотека
`libulac256` (v1.8.1-eth-certified, `../ulac256/`, із fallback на `../LanVid/ulac256/`). Вона підключається як піддерево CMake і **не змінюється**.
Усе інше в цьому репозиторії — власний код на нативних API ОС (див. `THIRD_PARTY_NOTICES.md`: 0 сторонніх
компонентів).

```
 застосунок (DAW, OBS, браузер)                                         застосунок
        │  CoreAudio / WASAPI / ASIO                                         ▲
        ▼                                                                    │
 ┌──────────────────────┐   SHM bus v2 (16.06 MB)   ┌──────────────────────────────┐
 │ віртуальний драйвер  │ ───── tx / sys_tx ──────▶ │ CrossLinkEngine  TX          │
 │  macOS: HAL plug-in  │                           │  джерело → patchbay → кодек  │──┐
 │  Windows: ASIO-міст  │ ◀──────── rx ──────────── │ CrossLinkEngine  RX          │  │ UDP: ULAC-256 v3
 │  DAW: слот DAW_Direct│                           │  кодек → playout → patchbay  │◀─┘ (Eth 1472 / Wi-Fi 1200 /
 └──────────────────────┘                           └──────────────────────────────┘     Jumbo 8900), RAID-6 / Cauchy
                                                             ▲                            / Ghost FEC, PTP-lite
                                                             │ EngineStatus (seqlock)
                                                    ┌──────────────────┐
                                                    │ CrossLink Studio │ Cocoa+CoreGraphics+CoreText /
                                                    │       UI         │ Direct2D+DirectWrite, 60 FPS
                                                    └──────────────────┘
```
Драйвери працюють із системним слотом шини, наша DAW — з окремим слотом `CrossLink_DAW_Direct` (`--shm-name`).

## 1. Шина SHM v2 (`include/crosslink/cl_virtual_shm.h`)

Це єдиний контракт між драйвером (або DAW) і рушієм. Заголовок C99/C++20 компілюється у двох режимах:

- C++ (`std::atomic`);
- C11.

Слоти: `""` — системний (`/crosslink_shm_v2`, `Local\CrossLinkShmV2`); іменований слот `NAME` —
`/NAME` або `Local\NAME` (літери, цифри, `_`, `-`, до 30 символів; `shm_platform_name()`).

Заголовок має 896 байт. У колишньому вирівнювальному заповненні лежать:

| Зсув | Поле | Пише |
|---|---|---|
| 32..63 | `daw_active_tx_mask[4]` | DAW |
| 112 | `daw_mask_valid` | DAW |
| 148..191 | блок телеметрії (`telem_seq` + 10 полів) | рушій, ~100 Гц, seqlock |

Зсуви кілець (`rx` 320, `tx` 512, `sys_tx` 704) не змінились, що перевіряє `static_assert`.

Розкладка перевіряється `static_assert` і тестом `test_shm_ring`:

| Блок | Розмір |
|---|---|
| `ClShmRing` | 192 B |
| `ClShmClock` | 64 B |
| Заголовок `ClShmHeader` | 896 B |
| `offsetof(rx)` | 320 |
| Усього | 16 843 648 B |

**Кільця.** Усі кільця планарні, 24-бітні в `int32`, 8192 кадри; `write_pos` і `read_pos` лежать у різних
кеш-лініях.

| Кільце | Канали | Напрямок |
|---|---|---|
| `rx` | 256 | рушій → драйвер (входи застосунків) |
| `tx` | 256 | драйвер → рушій (виходи застосунків) |
| `sys_tx` | 2 | вихід «CrossLink System (2 ch)», рушій підмішує його в канали 1–2 |

**Поля драйвера:**

- `driver_heartbeat_ns`;
- `driver_io_running` — бітова маска (1 = multitrack, 2 = system);
- `driver_io_frames` — розмір IO-буфера хоста;
- `driver_channels`;
- `clock` — seqlock-якір (sample time ↔ host ns, Q32 період кадру).

**Поля рушія:** `engine_heartbeat_ns`, `sample_rate`, `active_channels`, `engine_pid`.

Серцебиття вважається застарілим через 200 мс. Без живого рушія драйвер віддає тишу й продовжує тактувати,
тому застосунки ніколи не зависають.

**Лічильники кілець** (`underruns`, `overruns`) живуть, доки живе спільна пам'ять. Рушій звітує лише частку
поточного потоку: базу знімає на старті.

## 2. Драйвери

### macOS — `driver/macos_hal/CrossLinkAudio.cpp`

AudioServerPlugIn (CoreAudio HAL), власна реалізація інтерфейсу. Два пристрої:

- «CrossLink Multitrack» — 256 входів / 256 виходів;
- «CrossLink System» — 2 канали.

Частоти 48 / 96 kHz (44.1 kHz відмовляє). У `DoIO` немає алокацій (`io_allocations=0` у тесті). Драйвер публікує
`driver_io_frames` і годинник.

**Встановлення:** `scripts/install_macos_driver.sh` — з `sudo`, в `/Library/Audio/Plug-Ins/HAL`. Скрипт:

- відмовляє, якщо запущені REAPER / Logic / Live / Pro Tools / OBS;
- робить резервну копію в `/Library/Audio/Plug-Ins/CrossLink-backups`;
- перевіряє підпис через `codesign --verify`;
- перезапускає `coreaudiod` **лише** після явного `RESTART` або `--restart-coreaudiod`.

Видалення — `scripts/uninstall_macos_driver.sh`.

### Windows, користувацький режим — `driver/windows_asio_bridge/` (працює зараз)

`CrossLinkAsioV2.dll` — ASIO-драйвер «CrossLink ASIO (ULAC-256)»:

- CLSID `{3CB10CA0-2ABF-4844-96D9-44E98ECC55D5}`;
- 256 входів / 256 виходів, Int32LSB;
- буфери 32–2048 (бажаний 256);
- 48 / 96 kHz.

**Інтерфейс IASIO** оголошений власноруч за публічним бінарним ABI (`cl_iasio.h`). Офіційний ASIO SDK не
використовується.

**IO-потік:** QPC + high-resolution waitable timer, MMCSS «Pro Audio».

**Частота:** драйвер іде за частотою рушія через `kAsioResetRequest`.

**Реєстрація:** `scripts/install_windows_driver.ps1 -Asio <dll>` (elevated `regsvr32`). Скрипт перевіряє, що не
запущені `reaper.exe`, `reaper_host32.exe`, `obs64.exe` тощо.

### Windows, режим ядра

Ядерного драйвера WaveRT у `main` немає. Його нескомпільований вихідний код (PortCls / WaveRT, шина в non-paged
pool, `\\.\CrossLinkBus`) збережено в локальній архівній гілці `draft/windows-wdm`.

## 3. CrossLinkEngine (`src/engine/`)

Публічний API — `cl_engine.hpp`: `Engine::start / stop / status / set_config`, патчі, піри, пресети. Рушій
запускає такі потоки:

- **TX:**
  - джерело (VirtualDriver | Device | Loopback | TestGenerator);
  - `Patchbay` 256×256 (банки 8 / 16 / 32);
  - кодек ULAC-256 (`SfPacketizer` v3; `ChronoPacketizer` v2 для ADAPTIVE і Ghost — живі зміни профілю);
  - FEC: RAID-6, Cauchy 12.5 / 25 / 33 %, Ghost;
  - UDP з пейсингом 32 датаграми / 75 мкс;
  - Dual-NIC (основний і резервний шлях).
- **RX:**
  - `UdpEngine` → `ChronoRxMatrix` → `PlayoutBuffer`;
  - буфер LOCKED 2–20 мс або ADAPTIVE (ABR);
  - ASRC: Auto PI-PLL або Bypass;
  - PLC;
  - патчбей;
  - приймач (VirtualDriver | Device | None).
- **Discovery:** маяки CLNK на UDP 50300; SESSION кожні 250 мс, BYE ×3.
- **Метри:** 60 FPS, фіксована кома, піки й «silent-skip».

### Тактування

**Тактування джерела.** Кадр TX — 1 мс (48 семплів @ 48 kHz). Його дедлайн коригує `ClockServo`:

- feed-forward ppm від годинника джерела (якір драйвера або IAudioClock);
- 20 ppm на кадр похибки заповнення;
- обмеження ±1000 ppm.

`BurstMeter` (пік приростів позиції із загасанням 10 с) задає ціль заповнення: половина пакета + 2 кадри.

**Стартовий затвор джерела (D17).** Драйвер і пристрої віддають аудіо пакетами (IO-буфер до 2048 кадрів;
WASAPI ≈ 10 мс), а TX споживає по 1 кадру.

- Читання починається, лише коли в кільці є `пакет + 2 кадри`.
- Неповний кадр не споживається ніколи: при нестачі затвор закривається (1 кадр тиші, без втрати семплів) і
  відкривається на тому ж рівні.
- До цього виправлення ланцюг ASIO 1024 періодично отримував нулі всередині потоку (3 провали з 5).

**Приймач і `timeline_lock` (v1.0.2-ulac).** На старті відтворення й після кожного underrun споживача кільце приймача доповнюється тишею до
`io_frames + target·N`. Коли увімкнено `timeline_lock` (`--timeline-lock 1` для запису в DAW), приймач прив'язує позицію запису в кільце `rx` до `sample_seq` вхідного потоку відносно лічильника спожитих кадрів (`read_pos`): під час `LINK_GAP` пропущені кадри заповнюються точно такою самою кількістю нульових семплів, а перший живий кадр після відновлення лягає рівно у свою фазову позицію таймлінії (`timeline_shift_samples == 0`).

### Межі 96 kHz

`libulac256` має константи, розраховані на 48 kHz (кадр 48 семплів, вікна PLC). 96 kHz передається кадрами по
96 семплів і в тестах біт-точна (`LOOP_C_96K_64CH_CAUCHY25`). Проте профілі ABR і пороги PLC не перекалібровані
для 96 kHz.

## 4. CrossLink Studio UI (`src/ui/`)

Платформо-незалежне ядро `StudioUi` (`cl_ui.cpp`) працює через інтерфейс `Canvas` (fill / stroke / line / text).
Є дві реалізації:

- macOS — `mac/cl_mac_app.mm` (Cocoa + CoreGraphics + CoreText);
- Windows — `win/cl_win_app.cpp` (Direct2D + DirectWrite, per-monitor DPI).

Тема темна. Чотири зони:

1. Транспорт / піри / пресети.
2. Аудіо I/O і патчбей 256 каналів.
3. Codec & Sync Deck.
4. Meter Bridge 16×16 / 8×32 / банки.

Унизу — смуга здоров'я.

**Тест `test_ui_all_controls_bound`** натискає кожен елемент через шлях hit-test (1951–1952 унікальних) і
вимагає: 0 «мертвих» кнопок.

**`--snapshot`** рендерить вікно поза екраном (PNG на Mac, BMP на Windows) для перевірки без GUI-сесії.

## 5. Збірка і тести

Збірка: `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release [-DULAC256_DIR=../ulac256]`. Тести ctest:

| Тест | Платформа | Що перевіряє |
|---|---|---|
| `ulac_no_fp_check` | обидві | 0 FP-інструкцій у ядрі `libulac256` |
| `test_bit_identity` | обидві | 10/10 канонічних SHA-256 |
| інші `ulac_*` | обидві | тести самої бібліотеки |
| `test_shm_ring` | обидві | ABI шини |
| `test_virtual_driver_abi_and_shm` (+`_io512`) | macOS | HAL-драйвер через `CFPlugIn`, повний ланцюг біт-у-біт |
| `test_ui_all_controls_bound` | обидві | 0 мертвих елементів UI |
| `test_engine_loopback` | обидві | 256 ch L0 RAID-6; блекаут → LINK_GAP; `LOOP_TIMELINE_LOCK` (shift=0); 96 kHz Cauchy; ADAPTIVE |
| `test_daw_direct_slot` | обидві | слот `CrossLink_DAW_Direct`, `Silent-Skip` маска активних каналів, телеметрія лінку |
| `test_asio_bridge_shm` (256 і 1024) | Windows | ASIO-міст, повний ланцюг біт-у-біт |
| `check_license_compliance` (`.sh` / `.ps1`) | обидві | `otool -L` / `dumpbin /dependents` лише системні; 0 маркерів GPL / SDK |

`ulac_no_fp_check` на MSVC реєструється з цього репозиторію: скрипт бібліотеки отримує правильний каталог
об'єктів підпроєкту, сама бібліотека не змінюється.

`tests/cl_shm_host` — інструмент для живого тесту на двох машинах. Він грає драйверну сторону шини: `out` пише
сигнал і рампу-індекс, `in` звіряє біт-у-біт, рахує паузи та розриви рампи.
