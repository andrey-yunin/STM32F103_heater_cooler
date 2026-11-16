# DDS-240 Heater/Cooler Executor

## Current checkpoint — 2026-09-30: paused pending complete board assembly

This section supersedes historical statuses below, including STUB/REAL and
REAL-GET_STATUS-pending descriptions. ADC/DMA is now connected unconditionally;
nonblocking acquisition, last-good sample aging and 0810 DATA/DONE are implemented.
Normal acquisition period/max age are provisionally 100/300 ms. ADC diagnostic
errors do not autonomously disable outputs or latch faults; Conductor owns that
policy. Existing RES/watchdog protections remain in place.

All ADC/watchdog/fault injection hooks are disabled. The user loaded the normal
firmware. Debug build/model checks and the selected CAN tests passed, including
aging/recovery, invalid parameters and enabled/disabled status of all four channels.
Analog accuracy and load operation are not established by these CAN results.

**HC work is paused until the complete power board is assembled. Release is
postponed until full verification.** Full safety/watchdog acceptance, self-test,
analog/power acceptance and Conductor integration remain open.

See [checkpoint and evidence](readme/BENCH_CHECKPOINT_20260930.md).
HC is a reference for verified common blocks, not a fully accepted production board.
The next separate activity is discussion of the Thermo unification audit.

---

![MCU](https://img.shields.io/badge/MCU-STM32F103C8T6-03234B)
![RTOS](https://img.shields.io/badge/RTOS-FreeRTOS%20CMSIS--V2-0B6E4F)
![CAN](https://img.shields.io/badge/CAN-1%20Mbit%2Fs-2E6FBB)
![Device](https://img.shields.io/badge/Device%20Type-0x07-8B0000)

STM32F103 firmware for the **Heater/Cooler Executor** in the DDS-240 analyzer
ecosystem. The board controls two SSR heater outputs and two Peltier PWM
channels through CAN commands from the DDS-240 Conductor.

The Conductor owns temperature regulation, setpoints and zone mapping. This
executor handles low-level output control, fault latching, service commands
and watchdog supervision. Channel status is implemented in ADC STUB mode;
real ADC feedback integration remains open.

## Current Status — 2026-09-29

| Area | Status |
| --- | --- |
| Build | Clean local build confirmed by the developer |
| CAN transport and dispatcher | Implemented; basic CAN service/domain scenarios tested |
| Service commands `F001..F007` | Basic positive scenarios tested, including COMMIT/reset persistence and factory reset; Flash failure injection pending |
| Heater channels 0/3 | GPIO on/off control for external SSR-25DD relays |
| Peltier channels 1/2 | PWM duty control and active-low RES fault latching |
| Safety | Startup/resource failure, Error_Handler and CPU fault safe-off implemented |
| Service reset | Output activation inhibited before reboot or factory reset |
| Watchdog | Three heartbeat clients, supervisor and hardware IWDG integrated |
| Fault reporting foundation | Status reports latched faults; RES behavior tested on both Peltier channels |
| ADC | STUB selected and tested; REAL domain integration pending |
| Domain `GET_STATUS` | STUB DATA/DONE implemented and tested; Peltier REAL still returns `DEVICE_BUSY` |
| `CHANNEL_SELF_TEST` | Not implemented; currently returns `UNKNOWN_CMD` |
| Bench acceptance | Digital PWM/GPIO/RES and basic service tests completed; full acceptance remains open |

Static review and a clean build do not establish hardware or system acceptance.
Separate Debug/Release acceptance and runtime tests remain open.

## Hardware Baseline

| Parameter | Value |
| --- | --- |
| MCU | STM32F103C8T6 |
| Clocks | SYSCLK 64 MHz, APB1 32 MHz, APB2 64 MHz |
| RTOS | FreeRTOS through CMSIS-RTOS V2; 1 kHz tick |
| CAN | bxCAN, 1 Mbit/s, 29-bit Extended ID, strict DLC=8 |
| Default NodeID | `0x80` |
| Conductor / broadcast | `0x10` / `0x00` |
| Device type | `0x07` |

Logical channel IDs are zero-based:

| Channel | Function | Control output | Feedback / protection |
| ---: | --- | --- | --- |
| 0 | Sample disk heater | PA4, GPIO on/off for SSR | No ADC feedback |
| 1 | Reagent cooler zone 1 | PA15 / TIM2_CH1, PWM | PA0 ADC, PA2 RES |
| 2 | Reagent cooler zone 2 | PA6 / TIM3_CH1, PWM | PA1 ADC, PA3 RES |
| 3 | Scanner glass heater | PA5, GPIO on/off for SSR | No ADC feedback |

Peltier PWM is configured at 4 kHz. PA0/PA1 measure filtered shunt signals,
not voltage directly across a Peltier element. RES inputs are active-low with
internal pull-ups; firmware polls them and disables the affected PWM channel.
The RES signal itself does not autonomously stop the timer.

CAN uses PA11/PA12. PA7 is the configured transceiver STB output; thermal
safe-off does not change it.

## Firmware Architecture

Four tasks implement transport, dispatch, thermal output control and supervision:

```text
CAN RX ISR -> can_rx_queue -> task_can_handler
                                  |
                           dispatcher_queue
                                  |
                           task_dispatcher
                                  |
                         heater_cooler_queue
                                  |
                      task_heater_cooler_ctrl

Application responses -> can_tx_queue -> task_can_handler -> CAN TX

CAN / Dispatcher / Heater-Cooler heartbeats -> task_watchdog -> IWDG
```

Two hardware filter banks accept broadcast and direct command traffic.
Configuration is held in RAM and explicitly committed to the reserved Flash
page. Temperature regulation and Host-level error mapping remain on the Conductor.

## CAN Commands

### Service Layer

| Command | Code | Purpose |
| --- | --- | --- |
| GET_DEVICE_INFO | `0xF001` | Device identity, firmware version and channel count |
| REBOOT | `0xF002` | Safe reboot with Magic Key `0x55AA` |
| FLASH_COMMIT | `0xF003` | Persist RAM configuration |
| GET_UID | `0xF004` | Read MCU unique ID |
| SET_NODE_ID | `0xF005` | Change RAM NodeID and direct CAN filter |
| FACTORY_RESET | `0xF006` | Erase configuration with Magic Key `0xDEAD`, then reboot |
| GET_STATUS | `0xF007` | Common CAN/queue diagnostic metrics |

Successful factory reset responds from the current NodeID before reboot.
Defaults are loaded at the next startup. Flash failure produces NACK rather
than a successful DONE; the accepted reset path does not resume output control.

### Heater/Cooler Layer

| Command | Code | Current behavior |
| --- | --- | --- |
| SET_POWER | `0x0801` | Store duty 0–100% for Peltier; apply when enabled; reject SSR channels |
| ENABLE | `0x0802` | Set SSR GPIO HIGH or enable Peltier at stored duty |
| DISABLE | `0x0803` | Switch output off; retain requested Peltier duty |
| CHANNEL_SELF_TEST | `0x0804` | Not implemented; NACK `UNKNOWN_CMD` |
| GET_STATUS | `0x0810` | STUB channel status DATA/DONE; Peltier REAL returns `DEVICE_BUSY` |
| SAFE_OFF | `0x08FF` | Disable all thermal outputs and clear requested duty; retain faults |

Commands use the common ACK/DATA/DONE/NACK response conventions. Transport ACK
is not proof that the requested action succeeded. The executor reports technical
results; the Conductor maps them to the Host API.

The emitted `0x0810` channel DATA payload in STUB mode is:

```text
channel:u8, duty_applied:u8, feedback_mV:u16 LE, fault_flags:u8, state:u8
```

- `duty_applied`: Peltier 0–100%; SSR 0/100 means OFF/ON, not software PWM.
- `feedback_mV = 0xFFFF`: measurement unavailable or absent.
- `fault_flags`: bit 0 RES, bit 1 ADC, bit 2 PWM startup failure.
- `state`: 0 OFF, 1 ENABLED, 2 FAULT. Enabled Peltier may have zero duty.

## Safety and Watchdog

- Safe-off drives heater GPIO LOW and stops both Peltier PWM channels. It
  supports partial peripheral initialization on the fatal startup path.
- Queue/task allocation failures, Error_Handler and CPU faults enter safe-off.
  Fatal paths disable normal interrupts and do not return to application tasks.
- RES faults latch per channel. Failure to start the PWM pair latches both
  Peltier channels. Faulted channels reject ENABLE and SET_POWER.
- REBOOT and FACTORY_RESET set a persistent activation inhibit before output
  shutdown. Driver checks and output activation use short protected sections
  that restore the previous PRIMASK. The inhibit clears only on MCU restart.
- CAN, Dispatcher and the domain task publish progress. Only the supervisor
  refreshes IWDG, with one startup refresh and subsequent supervised refreshes.
- Watchdog profile since 2026-11-13: supervisor period 1000 ms, idle timeout 500 ms, strict
  progress without tolerance. The earlier 500 ms / one-miss experimental profile is closed;
  one period without progress from any client triggers fatal safe-off.
- IWDG uses prescaler 256 and reload 624: nominally 4 s at 40 kHz LSI, measured
  from the last refresh. Actual timeout depends on LSI frequency.

Watchdog protection does not replace fast hardware current protection. Physical
output levels, timing, reset recovery and false-trip behavior require bench tests.

## Build

Developed with **STM32CubeIDE 1.19.x**.

1. Import this repository as an existing STM32CubeIDE project.
2. Select the Debug configuration and build `STM32F103_heater_cooler`.
3. Build Release separately when performing configuration acceptance.

The CubeMX configuration is [STM32F103_heater_cooler.ioc](STM32F103_heater_cooler.ioc).
IWDG starts before the scheduler; debugger halts require deliberate watchdog
handling and do not substitute for runtime fault-injection tests.

## Bench Plan and Next Work

Stage 1 uses an STM32F103 prototype board and CAN transceiver, without analog
or power stages. A logic analyzer was used to observe GPIO/PWM and injected RES inputs.
These tests validate MCU signals, not actual SSR switching or Peltier current.

Current checkpoint:

- Runtime NodeID is **0x80** after FACTORY_RESET and a subsequent test of an
  uncommitted address change. UID: `0C2207145216303030303032`.
- ADC STUB and GET_STATUS are committed as `ea08c8b`.
- PWM 100% correction is committed as `afc75d8`: CCR=ARR+1 produces continuous
  HIGH. Both PWM outputs passed 30% → 100% → 0% logic-analyzer testing;
  CAN tests rejected 101% without changing the applied duty.
- ENABLE/DISABLE/SAFE_OFF, output independence and RES fault latching were
  tested on the digital prototype. Basic positive F001–F007, incorrect reset
  keys and address changes with/without COMMIT have recorded results.
- PA4/PA5 showed about 4.25 ms HIGH during reset when connected directly to
  the analyzer. Active MCU drive is not proven. Repeat with the real SSR input
  circuit; early AllOff at main entry was proposed but deferred, not applied.

Current addressing and safety checkpoint (2026-09-29):

- F005 and Flash loading accept HC addresses **0x80..0x8F**; invalid F005
  returns `INVALID_PARAM` (0x0006). Shared address bounds are 0x20..0x9F.
  Invalid Flash magic, checksum or HC address loads defaults into RAM;
  saving remains an explicit F003 operation.
- Selected watchdog/fault-handler scenarios and recovery were bench-tested.
  Both fault-injection flags are **0U**; TIM2 then TIM3 initialization is restored.
  The fault-handler hook calls the C handler directly, not a hardware exception.
- Normal operation after disabling hooks passed CAN and logic-analyzer testing:
  channel 1 → both channels → channel 2 → SAFE_OFF; approximately 4.005 kHz,
  30% PWM, no extra edges after stopping, complete F004/F007 responses.
- A 10 kOhm PA6-to-GND resistor eliminated reset HIGH on that pin in three
  fault/reset cycles without affecting PWM. PA15 without the resistor retained
  the pulse. This is a digital-bench result, not complete power-stage acceptance.
- The RCC reset-cause snapshot is retained for diagnostics. A production-build
  guard against enabled test hooks has not been implemented.

See [readme/BENCH_CHECKPOINT_20260929.md](readme/BENCH_CHECKPOINT_20260929.md)
for the checkpoint and hook procedure. Shared ecosystem report sections 32–34.11
contain measurements and artifacts. Remaining work includes real ADC/DMA,
channel self-test/fault recovery, the remaining watchdog/safety matrix and
analog, power and thermal acceptance with the assembled output circuits.

A JDS6600 Lite and oscilloscope are available for later ADC input tests through
an independently checked input network. That setup is not assembled or validated.
The ADC stub is implemented and tested. Full analog, power and thermal
acceptance remains a separate stage.

## Repository Layout

```text
App/inc, App/src       Configuration, protocol, Flash, safety and queues
App/*/drivers         GPIO, PWM, ADC and RES drivers
App/*/tasks           CAN, Dispatcher, Heater/Cooler and watchdog tasks
Core                  Generated startup, HAL initialization and interrupts
Drivers               STM32 HAL and CMSIS
Middlewares           FreeRTOS and CMSIS-RTOS V2
readme                Shared-workspace documentation pointers
```

## Documentation

This repository contains the firmware and its public overview. Detailed reports,
implementation plans, test procedures and the ecosystem standard are maintained
in the shared development workspace:

```text
DDS-240_readme/DDS-240_eko_system/Heater_Cooler/
```

See the [local documentation pointer](readme/README.md). Shared workspace files
are not included in a standalone clone of this firmware repository.

## 2026-11-13 — CAN transport: bus-off recovery and RX overrun accounting

Ecosystem rollout of the LLD reference implementation (DDS-240_ECOSYSTEM_STANDARD 2.6):

- `app_config.h`: `FLAG_CAN_BUSOFF 0x04`.
- `task_can_handler.c`: `CAN_RecoverFromBusOff()` — 100 ms settle, restart limit 3 per 10 s, `HAL_CAN_Stop` → bank0/bank1 restore → `HAL_CAN_Start` → notifications re-armed; queues preserved. The bus-off flag is handled before RX/TX.
- `stm32f1xx_it.c`: `HAL_CAN_ErrorCallback` signals the task on `HAL_CAN_ERROR_BOF`, accounts `HAL_CAN_ERROR_RX_FOV0` into `rx_queue_overflow`, and clears `hcan->ErrorCode` (HAL clears it only in Init/Start, so latched error bits would otherwise re-trigger on every later interrupt).
- Same pass: unified `CAN_ConfigureFilterBank(bank, destination, msg_type)` signature.

Debug build PASS: text 46096 / data 16 / bss 15848, 0 warnings. BENCH NOT RUN (bus-off injection, overrun flood).

## 2026-11-13 — Watchdog aligned to the shared profile (WD-01)

- `task_watchdog.h`: supervisor period 500 → **1000 ms**, `APP_WATCHDOG_MAX_MISSED_CHECKS` removed;
  idle timeout stays 500 ms.
- `task_watchdog.c`: `AppWatchdog_AllClientsHealthy(previous, missed)` replaced by
  `AppWatchdog_AllClientsProgressed(previous)` — every client must advance in every period,
  `missed[]` removed; on loss of progress `Error_Handler()` runs the terminal path.
- The experimental 500 ms / two-miss variant from the Heater bench plan is closed; the domain loop
  keeps its own 10 ms service interval, so strict progress at a 1000 ms period is safe.
- Supervisor priority was already `osPriorityRealtime` (48), above CAN (40).

Debug build PASS: text 46032 / data 16 / bss 15848, 0 warnings. BENCH NOT RUN (watchdog progress loss).

## 2026-11-16 — Семейный диапазон NodeID в F005

Адресация приведена к канону `dds240_global_config.h`: границы семейства заданы в
`App/inc/app_config.h` как `CAN_NODE_ID / CAN_NODE_ID_MIN / CAN_NODE_ID_MAX`, макросы
`CAN_DYNAMIC_NODE_ID_MIN/MAX` удалены из `can_protocol.h`. Валидация F005 (SET_NODE_ID) и
`AppConfig_IsValidNodeId` сравнивают только с границами семейства — прежняя форма
«0x02..0x7F, кроме 0x10» устарела и не отражала фактическое разбиение адресов по платам.

Debug-сборка PASS: text 46032 / data 16 / bss 15848, 0 ошибок, 0 предупреждений.
Прошивка не выполнялась, BENCH NOT RUN (приёмка F005 не перепроверялась на железе).
