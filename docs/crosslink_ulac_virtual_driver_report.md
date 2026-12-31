# Директива 17 — CrossLink (ULAC-256 Edition): звіт

**Дата:** 2026-12-15.

**Гілка:** `ulac256-edition` репозиторію CrossLink. Коміт локальний, без push.

**Машини:**

| Машина | Адреса | Конфігурація |
|---|---|---|
| Mac M1 Pro | .142, en11 | macOS, arm64, Release та ASan+UBSan |
| studio-node | .226 | Windows, MSVC 19.x x64 `/arch:AVX2`, Ninja |

**Бібліотека:** `libulac256` — `LanVid/ulac256/`, `main` @ `927b5b3` (код = тег `v1.8.1-eth-certified`, `24b7518`).
Підключена як піддерево CMake, **не змінювалась**. На studio-node зібрана з `git archive HEAD` того ж коміту.

Значення CPU % у звіті — відсоток одного ядра (може перевищувати 100 %). RAM — робочий набір процесу.

## 1. Підсумок

| Перевірка | macOS ARM64 Release | macOS ASan+UBSan (RelWithDebInfo) | Windows MSVC AVX2 Release |
|---|---|---|---|
| ctest | **14/14 PASS** | **14/14 PASS**, 0 звітів санітайзерів | **14/14 PASS** |
| `ulac_no_fp_check` | PASS: 0 FP-інструкцій у `libulac256.a` | PASS | PASS: 0 FP-інструкцій у 43 348, 13 об'єктів |
| `test_bit_identity` | 10/10 SHA-256 | 10/10 | 10/10 |
| `test_virtual_driver_abi_and_shm` | PASS (IO 48 і 512 у ctest; 48 / 256 / 1024 / 2048 вручну) | PASS | — (HAL лише macOS) |
| `test_asio_bridge_shm` | — | — | PASS (256 і 1024 у ctest; 32 / 48 / 2048 вручну) |
| `test_ui_all_controls_bound` | 1951 елемент, 0 мертвих | 1951, 0 мертвих | 1952, 0 мертвих |
| `test_engine_loopback` | PASS | PASS | PASS |
| `check_license_compliance` | PASS: 12 бінарників, 0 маркерів, 0 сторонніх | PASS | PASS: 16 бінарників, 196 залежностей, 0 маркерів |

**Живий тест Mac .142 ↔ studio-node .226:**

- взаємне виявлення;
- 256 каналів, L0 v3, RAID-6, LOCKED 12 мс — в обидва боки біт-у-біт через шину SHM і емулятор драйверної
  сторони, max_err 0;
- реакція LINK_GAP на блекаут і на зупинку TX.

Деталі — у розділі 6.

**Чого немає:** драйвер WaveRT для ядра Windows — лише вихідний код. WDK немає на жодній машині, тож він **не
скомпільований і не перевірений**. Решта обмежень — у розділі 8.

## 2. Крок 1: розвідка й резервні копії

Копії зроблено 2026-12-14 до будь-яких змін.

**Mac** — `~/Downloads/CrossLink-backups/` (SHA-256, перші 16 знаків):

| Файл | Розмір, B | SHA-256 |
|---|---|---|
| `CrossLink_mac_all_20261214.bundle` (git bundle усіх гілок) | 251 789 | `ee095084085b5f16` |
| `CrossLink_mac_src_20261214.tgz` | 862 994 | `b3ed3d5d15df1033` |
| `CrossLink_mac_installed_20261214.tgz` | 3 442 196 | `bf5d28b7f3cbbc46` |
| `lanvid_crosslink_core_20261214.tgz` | 255 829 | `790b2a4caf2fdaf2` |

**studio-node** — `crosslink-backups\`:

| Файл | Розмір, B |
|---|---|
| `CrossLink_pc_installed_20261214.tgz` | 3 840 628 |
| `CrossLink_pc_auditsrc_20261214.tgz` | 199 433 |
| `asio_crosslink_clsid.reg` | 618 |
| `asio_crosslink_reg.reg` | 384 |

Старий ASIO CLSID і його реєстрація **не чіпались**. Новий драйвер має окремий CLSID
`{3CB10CA0-2ABF-4844-96D9-44E98ECC55D5}`.

**Очищення:** легасі-дерево видалено з індексу (`git rm`) — 45 файлів, 18 886 рядків. Історія збережена в git і в
бандлі вище.

## 3. Що створено

Склад нового дерева:

| Каталог | Вміст |
|---|---|
| `include/crosslink/` | шина SHM v2 (`cl_virtual_shm.h`) і її відображення (`cl_shm_map.hpp`) |
| `driver/macos_hal/` | CoreAudio HAL plug-in: «CrossLink Multitrack» 256/256 + «CrossLink System» 2 ch |
| `driver/windows_asio_bridge/` | ASIO-драйвер «CrossLink ASIO (ULAC-256)» 256/256 на шині SHM v2; власне оголошення IASIO за публічним ABI |
| `driver/windows_wdm/` | PortCls / WaveRT + шина в ядрі + `.inf` / `.vcxproj` / скрипти збірки й підпису (**не скомпільовано**) |
| `src/engine/` | CrossLinkEngine: джерела VirtualDriver / Device (CoreAudio, WASAPI) / WASAPI Loopback (IAudioClock ppm) / TestGenerator; TX / RX / Duplex; patchbay 256×256; ULAC-256 v3 / v2; FEC; LOCKED / ADAPTIVE + Auto-Calibrate; PI-PLL / Bypass; Dual-NIC; 1–4 потоки; A/V delay; метри 60 FPS; CLNK discovery; пресети `.clnk` |
| `src/ui/` | CrossLink Studio: ядро + Cocoa/CoreGraphics/CoreText + Direct2D/DirectWrite |
| `src/app/` | `crosslink_node` (CLI) |
| `scripts/` | встановлення / видалення драйверів (macOS, Windows), перевірка ліцензій |
| `tests/` | 6 тестів + інструмент `cl_shm_host` |
| `docs/`, `README.md`, `THIRD_PARTY_NOTICES.md` | документація |

## 4. Результати ctest (сирі рядки)

### 4.1 macOS Release

```
check_no_fp.sh: PASSED (0 floating-point instructions in .../build-mac/ulac256/libulac256.a).
test_bit_identity: 10/10 canonical SHA-256 match
SHM_LAYOUT header=896 B total=16843648 B (16.06 MB) rings: rx/tx 256 ch x 8192 frames, sys_tx 2 ch
DRV_RATES 48000/96000 accepted, 44100 refused, config_requests=2
DRV_NO_ENGINE zero_ts 0 -> 16384 (clock runs on its own), input silent=1
DRV_SYSTEM_2CH input=rx ch 5-6 output=sys_tx frames=4800 max_err=0
DRV_CHAIN ... io_buffer=48  first_audio_at=526 ms compared_frames=358752 x 255 ch max_err=0 rx_complete=7739/7739 underruns=0 engine_state="LIVE L0 BIT-EXACT" io_allocations=0 shm_rx_underruns_after_first_audio=0
DRV_CHAIN ... io_buffer=512 first_audio_at=533 ms compared_frames=358048 x 255 ch max_err=0 rx_complete=7742/7742 underruns=0 engine_state="LIVE L0 BIT-EXACT" io_allocations=0 shm_rx_underruns_after_first_audio=0
UI_CONTROLS distinct_controls_pressed=1951 engine_effect=1931 view_effect=20 (re-selected via a sibling: 2) dead=0 draw_calls=4506093
LOOP_A_256CH_L0_RAID6 tx_frames=5733 rx_frames=5733 complete=5733 exact=5733 mismatch=0 max_err=0 plc=0 underruns=0 link_gaps=0 final_state="LIVE L0 BIT-EXACT" raw_lost_pkts=0 tx_packets=80053
LOOP_B_TX_BLACKOUT_300MS tx_frames=5719 rx_frames=5432 complete=5419 exact=5418 mismatch=0 max_err=0 plc=13 underruns=0 link_gaps=1 saw_link_gap=1 final_state="LIVE L0 BIT-EXACT" raw_lost_pkts=4104
LOOP_C_96K_64CH_CAUCHY25 tx_frames=3773 rx_frames=3773 complete=3773 exact=3773 max_err=0 final_state="LIVE L0 BIT-EXACT"
LOOP_D_ADAPTIVE_32CH tx_frames=3786 rx_frames=3786 complete=3786 exact=3786 max_err=0 final_state="LIVE" fill_target=4.00 ms
LICENSE_COMPLIANCE binaries=12 dependency_entries=46 source_files_scanned=80 copyleft_or_sdk_markers=0 third_party_components=0
```

**Про LOOP_B.** Один повний, але не точний кадр після паузи — це штатне 16-семплове перехресне згасання PLC у
`libulac256` (`kPlcCrossfadeLen = 16`). Тест вимагає `complete − exact ≤ link_gaps`.

**Драйверний ланцюг на інших IO-буферах** (ручні запуски, той самий код):

| IO-буфер | compared_frames × 255 ch | max_err | sink_primes |
|---|---|---|---|
| 256 | 358 592 | 0 | 12 |
| 1024 | 356 288 | 0 | 44 |
| 2048 | 352 176 | 0 | 87 |

Для всіх трьох: 0 SHM xruns після першого аудіо.

### 4.2 macOS ASan + UBSan

14/14 PASS. У `LastTest.log` 0 рядків `ERROR: AddressSanitizer` і 0 `runtime error`. Ключові часи:

| Тест | Час |
|---|---|
| `test_link_flap_recovery` | 38.00 с |
| `ulac_no_fp_check` | 10.21 с |
| `test_virtual_driver_abi_and_shm` | 9.42 с (IO 48), 9.14 с (IO 512) |
| `test_ui_all_controls_bound` | 4.89 с |
| `test_engine_loopback` | 22.08 с |

Усі DRV_CHAIN / LOOP_* мають max_err 0; LOOP_B — plc 12, link_gaps 1.

### 4.3 Windows MSVC AVX2

```
check_no_fp_msvc: PASSED (0 FP instructions in 43348, 13 objects)
test_bit_identity: 10/10 canonical SHA-256 match
UI_CONTROLS distinct_controls_pressed=1952 engine_effect=1932 view_effect=20 (re-selected via a sibling: 2) dead=0
LOOP_A_256CH_L0_RAID6 tx_frames=5730 rx_frames=5730 complete=5730 exact=5730 max_err=0 final_state="LIVE L0 BIT-EXACT" tx_packets=80082
LOOP_B_TX_BLACKOUT_300MS tx_frames=5729 rx_frames=5442 complete=5429 exact=5428 max_err=0 plc=13 link_gaps=1 final_state="LIVE L0 BIT-EXACT" raw_lost_pkts=4104
LOOP_C_96K_64CH_CAUCHY25 tx_frames=3775 exact=3775 max_err=0
LOOP_D_ADAPTIVE_32CH tx_frames=3783 exact=3783 max_err=0 final_state="LIVE"
ASIO_IDENTITY name="CrossLink ASIO (ULAC-256)" version=0x40000 in=256 out=256 type=18 (Int32LSB=18) ch256_name="CL In 256" buffer min=32 max=2048 pref=256 gran=-1 rates 48k=1 96k=1 44.1k=0
ASIO_NO_ENGINE cycles=58 inputs_silent=1
ASIO_CHAIN buffer=256  ... compared_frames=457040 x 255 ch max_err=0 rx_complete=9737/9737 engine_underruns=0 shm_rx_underruns_after_settle=0 shm_tx_overruns_after_settle=0 engine_state="LIVE L0 BIT-EXACT"
ASIO_CHAIN buffer=1024 ... compared_frames=457120 x 255 ch max_err=0 rx_complete=9740/9740 engine_underruns=0 ...
LICENSE_COMPLIANCE binaries=16 dependency_entries=196 source_files_scanned=85 copyleft_or_sdk_markers=0 third_party_components=0
```

**Ланцюг ASIO на крайніх буферах** (ручні запуски):

| Буфер | max_err | xruns | CPU тестового процесу |
|---|---|---|---|
| 32 | 0 | 0 | 139.8 % (хост + рушій Duplex в одному процесі) |
| 48 | 0 | 0 | 146.0 % |
| 2048 (2 запуски) | 0 | 0 | 61.8 % / 68.0 % |

**Стабільність ланцюга після виправлення затвора:** 1024 — 10/10 PASS (6 з тимчасовим запасом приймача, 4 без нього), 256 — 4/4, 2048 — 6/6.

## 5. Ліцензійна чистота

**Залежності macOS** (`otool -L`):

- застосунок: Cocoa, CoreText, CoreGraphics, CoreAudio, AudioToolbox, AppKit, CoreFoundation, Foundation, libc++,
  libSystem, libobjc;
- HAL-драйвер: CoreAudio, CoreFoundation, libc++, libSystem.

**Залежності Windows** (`dumpbin /dependents`):

| Бінарник | Розмір | Залежності |
|---|---|---|
| `CrossLinkStudio.exe` | 504 KB | d2d1, DWrite, USER32, GDI32, shcore-scaling, IPHLPAPI, ADVAPI32, WS2_32, ole32, AVRT, KERNEL32, MSVCP140 / VCRUNTIME140(_1), api-ms-win-crt-* |
| `CrossLinkAsioV2.dll` | 168 KB | AVRT, ADVAPI32, USER32, KERNEL32 (статичний CRT) |
| `crosslink_node.exe` | 348 KB | IPHLPAPI, ADVAPI32, WS2_32, ole32, AVRT, KERNEL32, USER32, MSVC CRT |

**Перевірка джерел:** немає маркерів GPL / LGPL / AGPL / SPDX-GPL, `asio.h` / `asiosys.h` / `iasiodrv.h`,
`pluginterfaces/`, JUCE, Qt-заголовків і копірайт-рядків Steinberg. Негативний тест (штучні `asio.h`,
SPDX GPL, `QWidget`) дав 3 маркери → FAIL, як і має бути.

`THIRD_PARTY_NOTICES.md`: 0 сторонніх компонентів.

## 6. Живий тест Mac .142 ↔ studio-node .226

**Схема.** Драйвери в ОС не встановлювались (вимога директиви). Драйверну сторону шини на обох машинах грає
`tests/cl_shm_host`:

- `out` щоцикла пише 255 каналів StudioHarmonicMix + канал 256 = індекс семплу;
- `in` читає шину, синхронізується за індексом і звіряє кожен семпл.

Решта — справжні компоненти: `crosslink_node` (CrossLinkEngine) TX → UDP через комутатор → RX → шина.

Параметри: 256 ch, 48 kHz, 24-bit, L0, Eth 1472 v3, RAID-6, LOCKED 12 мс, ASRC Bypass (для біт-точності), IO 256.

### 6.1 Виявлення (CLNK, UDP 50300)

```
PC  CL_PEER name=mac-node ip=<LAN>.142 port=50211 mode=RX ch=256    CL_DISCOVERY peers=1
MAC CL_PEER name=studio-node-node ip=<LAN>.226 port=50210 mode=RX ch=256    CL_DISCOVERY peers=1
```

Windows-UI теж показує Mac у списку пірів (знімок, розд. 6.5).

### 6.2 Mac → studio-node, 60 с (фінальні бінарники)

```
Mac  cl_shm_host out: sent_frames=2784000 tx_overruns_after_engine=0 worst_late=0.015 ms result=PASS
Mac  crosslink_node TX: tx_frames=60003, 170.79–171.51 Mbps, xruns=0, cpu_avg=56.78 %, ram_max=20.5 MB
PC   crosslink_node RX: rx_frames=60003 complete=60003 plc=0 raw_lost=0 underruns=0 max_err=0, 170.47–171.57 Mbps,
     14774–14864 pkt/s, PTP RTT 576–1175 us, xruns=0, cpu_avg=16.42 %, ram_max=21.9 MB, state "LIVE L0 BIT-EXACT"
PC   cl_shm_host in: compared_frames=2767824 x 255 ch max_err=0 mismatched_samples=0 ramp_jumps=0
     rx_underruns_while_audio=0 gaps=1 (кінець потоку) result=PASS
```

У першому ж рядку журналу після зупинки TX (журнал раз на 5 с) RX у стані `LINK_GAP — WAITING` («stream ended (BYE)»).

Попередній прогін №2 з тією ж конфігурацією: `compared_frames=2784000` = `sent_frames=2784000`, max_err 0.

### 6.3 studio-node → Mac, 30 с

```
PC   cl_shm_host out: sent_frames=1344000 result=PASS
PC   crosslink_node TX: tx_frames=30002, 167.38–167.46 Mbps, xruns=0, cpu_avg=22.48 %, ram_max=27.3 MB
Mac  crosslink_node RX: rx_frames=30002 complete=30002 plc=0 underruns=0 max_err=0, 167.08–167.66 Mbps,
     14532–14568 pkt/s, cpu_avg=28.27 %, ram_max=15.8 MB, state "LIVE L0 BIT-EXACT"
Mac  cl_shm_host in (IO 512): compared_frames=1336560 x 255 ch max_err=0 ramp_jumps=0 rx_underruns_while_audio=0 result=PASS
```

**Повторний прогін 20 с з індексами:** `sent_frames=864000`, `compared_frames=856560`, `first_index=7440`,
`last_index=863999`.

Отже, недоотримані кадри — лише **початок потоку** (7440 кадрів = 155 мс), кінець цілий, середина неперервна.

Пояснення (за дизайном): TX на старті відкидає те, що джерело записало до початку циклу TX (`read_pos = write_pos`).
Перед цим TX ще 200 мс прогріває RX пакетами SESSION / PTP. Емулятор стартував через 300 мс після вузла, тож
писав раніше, ніж почався цикл TX. Значення 7440 повторилось у двох прогонах з однаковим таймінгом. У Mac → PC
таке відкидання склало 16 176 кадрів (337 мс). У реальній роботі драйвер тактує безперервно, і це лише точка
входу в потік.

### 6.4 Реакція на розрив (TX blackout 300 мс на 10-й с, 25 с)

```
PC RX: link_gaps=1 plc=13 healed=3 raw_lost=4104 underruns=0, повернення в "LIVE L0 BIT-EXACT"
PC cl_shm_host in: last_error_at=13.525 s, exact_frames_after_last_error=627631 (x 255 ch, до кінця потоку)
```

300 мс аудіо фізично не передано, тому на цьому відрізку є розбіжності:

- 148 222 семпли;
- 572 стрибки рампи — PLC екстраполює і канал індексу.

Тому `result=FAIL` у цьому прогоні очікуваний. Після відновлення потік знову біт-у-біт.

Справжня зупинка TX (6.2, 6.3) → `LINK_GAP — WAITING`.

### 6.5 UI з живим потоком

Windows CrossLink Studio, RX з Mac, знімок через 8 с:

- «LIVE L0 BIT-EXACT»;
- Wire 167.42 Mbps, 14527 pkt/s;
- Fill 10.67 / 11.69 / 12.00 мс;
- PTP RTT 761 us;
- Exact 6194, PLC 0, Underruns 0, LINK_GAP 0;
- CPU 27.9 %, RAM 27.3 MB;
- 256 метрів у Meter Bridge;
- Mac у списку пірів.

Duplex loopback на Windows: «LIVE L0 BIT-EXACT», Wire 167.31 Mbps.

Знімки містять ім'я хоста й IP Mac, тому в репозиторій **не комітяться**.

### 6.6 WASAPI Loopback (studio-node)

20 с, 2 ch, без жодних змін системного звуку (лише читання міксу):

```
tx_frames=20009, xruns=0, cpu_avg=1.03 %, ram_max=13.3 MB
```

Що саме грало на ПК, невідомо (імовірно, тиша).

## 7. Дефекти, знайдені й виправлені на цьому кроці

1. **Неповні кадри в TX** (ASIO 1024: 3 провали з 5, нулі всередині потоку). TX читав кадр, коли в кільці було
   менше 48 семплів, — драйвер віддає по 1024. Додано стартовий затвор: читання з `IO + 2 кадри`, без часткових
   кадрів. Після виправлення ланцюг 1024 — 10/10, 2048 — 6/6, 256 — 4/4, 32 / 48 — PASS. Затвор поширено на джерела Device / Loopback.
   Тимчасовий запас io/2 на приймачі, доданий під час діагностики, після перевірки видалено (8/8 PASS без нього).
2. **xruns показували лічильники шини за весь час її існування** (20 762 на свіжому потоці). Тепер рахуються від
   старту потоку.
3. **Подвійний облік xruns кілець пристрою** (TX / RX + `AudioIo::xruns()`), який до того ж ріс після зупинки TX.
   Тепер додаються лише апаратні глюки пристрою.
4. **WASAPI Loopback дописував тишу під час реального аудіо.** Таймаут 10 мс дорівнює періоду пристрою, тож час
   рахувався двічі: ~73 xruns/с, backlog 167 мс. Тепер тиша вставляється лише після 40 мс без пакетів: 0 xruns
   за 20 с.
5. **UI у режимі RX показував «TX profile L0 FEC 0%»** (локальний TX не працює). Тепер показує «RX profile»
   отримуваного потоку.
6. **MSVC: `ulac_no_fp_check` шукав об'єкти не в тому каталозі** (бібліотека як підпроєкт). Тест перереєстровано
   з CrossLink з правильним шляхом. Бібліотека не змінена.
7. **Перевірка ліцензій хибно спрацьовувала на рядок про торговельну марку «ASIO»** у власному заголовку. Шаблон
   звужено до копірайт-рядків Steinberg; негативний тест далі ловить маркери.
8. **Помилки компіляції Windows:**
   - `SELFREG_E_CLASS` (бракувало `olectl.h`);
   - макрос `DrawText` → `DrawTextW`;
   - `LoadCursor` / `LoadIcon` з `IDC_*`;
   - C4324 (навмисне вирівнювання) вимкнено;
   - `_CRT_SECURE_NO_WARNINGS`.
9. **Тест ASIO на буфері 2048:** вікно «без рушія» 300 мс вміщало лише 7 циклів (вимога > 10). Тепер вікно
   ≥ 16 циклів.
10. **`cl_shm_host`** (власний інструмент) спершу звіряв тишу після кінця потоку як аудіо. Додано облік пауз,
    неперервність рампи, `first_index` / `last_index` і час останньої помилки.

## 8. Обмеження та невиконане (чесно)

- **WaveRT (ядро Windows) не скомпільований і не перевірений** — немає WDK. Є вихідний код, `.inf`, `.vcxproj`,
  скрипти збірки й тестового підпису (без `bcdedit`), README. Рушій поки не вміє відкривати шину ядра
  (`\\.\CrossLinkBus`); це наступний крок після першої збірки з WDK.
- **Драйвери в ОС не встановлювались** (вимога директиви): HAL не копіювався в `/Library/Audio/Plug-Ins/HAL`,
  `coreaudiod` не перезапускався; ASIO DLL не реєструвалась. Перевірка йшла через тестові хости:
  - `CFPlugIn` для HAL-драйвера;
  - пряме завантаження DLL для ASIO-моста;
  - `cl_shm_host` для живого тесту.
- **ASRC Bypass:** заповнення RX-буфера зростало з 12 до 15–16 мс за перші ~40 с, далі трималось (Mac → PC); у
  PC → Mac за 30 с — з 13 до 18 мс. Моя інтерпретація, не доведена окремим вимірюванням: сервопривід TX переносить
  надлишок стартового затвора з кільця джерела в буфер відтворення, а Bypass не може його поглинути. Для довгих
  сесій з різними тактовими генераторами потрібен Auto PI-PLL (тоді не біт-у-біт) або спільний годинник.
- **Показник PI-PLL у loopback на одній машині:** +44.598 ppm (Windows Duplex) і −39.038 ppm (RX з Mac), на Mac
  раніше −4.996 ppm. Не досліджено.
- **Не перевірено вживу:**
  - Device-джерело CoreAudio (мікрофон) після зміни затвора — щоб не запитувати доступ до мікрофона;
  - WASAPI Exclusive;
  - Dual-NIC;
  - Jumbo 8900;
  - Wi-Fi 1200.
- **96 kHz:** біт-точно в loopback (`LOOP_C`), але константи PLC / ABR у `libulac256` розраховані на 48 kHz.
- **Втрата на старті потоку:** 155–337 мс (розд. 6.3) — за дизайном, але її варто зробити керованою (параметр).

## 9. Середовище — нічого не порушено

- **REAPER на Mac:** PID 21302 до і після всіх прогонів (перевірка за іменем процесу).
- **studio-node:** процесів `reaper*` / `obs64` не було ні до, ні після жодного прогону. Частота й буфер
  `ASIO Fireface USB` не чіпались.
- **Системні зміни:**
  - `coreaudiod` / `Audiosrv` не перезапускались;
  - `bcdedit` не виконувався;
  - брандмауер лише прочитано (усі профілі вимкнені);
  - мережа й NIC не змінювались;
  - en11 не вимикався.
- **Розміщення:** на studio-node усе лише в `crosslink\v4\` і `crosslink-backups\` усередині `claude-audit`.
  `lanvid-audit` і `obs-sdk` не чіпались.
- **Порти:** 50210 (RX), 50211 (discovery Mac), 50217 (loopback), 50298 (dummy), 50300 (маяки); 5005 / 5006 не
  використовувались.
- **Процеси:** зупинялись лише власні процеси за їхнім PID.
