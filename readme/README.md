# DDS-240 shared documentation pointer

## Current checkpoint — 2026-09-30

[HC checkpoint](BENCH_CHECKPOINT_20260930.md) is the current firmware-local
summary. Work is paused pending complete power-board assembly; Release is deferred.
ADC/0810 is implemented and selected CAN checks passed. Full acceptance is open.
The 2026-09-29 checkpoint and older references below are historical.

---

This project uses the shared DDS-240 documentation folder from the STM32CubeIDE
workspace instead of keeping a local copy of ecosystem documents.

## Shared Documentation

Common documentation root:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme
```

Ecosystem documentation:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system
```

Heater/Cooler executor documentation:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/Heater_Cooler
```

## Current checkpoint — 2026-09-29

See [BENCH_CHECKPOINT_20260929.md](BENCH_CHECKPOINT_20260929.md).
HC addresses 0x80..0x8F are implemented in F005 and Flash validation.
Both diagnostic hooks are disabled. Normal two-channel PWM operation after
fault tests passed CAN/SR verification. ADC remains STUB; full power-stage
and watchdog/safety acceptance remain open.

Detailed evidence: shared Heater/Cooler report sections 32–34.11.
The shared NEXT_SESSION_PROMPT.md is the historical 28.09 checkpoint;
section 34 of the report contains subsequent results.

## Key Entry Points

DDS-240 ecosystem standard:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/DDS-240_ECOSYSTEM_STANDARD.md
```

Global ecosystem configuration:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/dds240_global_config.h
```

CAN protocol documentation:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/CAN_Protocol
```

Host Commands API:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/Host_Commands_API/User_Commands
```

Executor industrialization playbook:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/EXECUTOR_INDUSTRIALIZATION_PLAYBOOK.md
```

Executor testing guide:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/EXECUTOR_TESTING_GUIDE.md
```

## Heater/Cooler Documents

Implementation plan:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/Heater_Cooler/HEATER_COOLER_EXECUTOR_IMPLEMENTATION_PLAN.md
```

Project report:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/Heater_Cooler/HEATER_COOLER_EXECUTOR_REPORT.md
```

Test plan (prototype scope, watchdog profiles and ADC input setup):

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/Heater_Cooler/HEATER_COOLER_EXECUTOR_TEST_PLAN.md
```

Next session prompt:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/Heater_Cooler/NEXT_SESSION_PROMPT.md
```

Hardware pinout draft:

```text
/home/andrey/STM32CubeIDE/workspace_1.19.0/DDS-240_readme/DDS-240_eko_system/Heater_Cooler/HEATER_COOLER_PINOUT_DRAFT.md
```

## Documentation Policy

The firmware repository contains the project-specific README and this pointer
file. Detailed ecosystem documents remain in the shared workspace so that the
Conductor, Host API and all executor projects use one common contract source.
# F003 correction — 2026-10-07

AppConfig_Commit now skips erase/program after failed Flash unlock and
includes Flash lock failure in its result, so F003 reports FLASH_WRITE
instead of a false DONE. Configuration layout and CRC are unchanged.

Full Debug rebuild passed without compiler warnings/errors.
`python3 tests/check_flash_commit.py` passed 768 HAL-status/word-position
combinations plus mutex acquisition failure and NULL mutex checks.
HC has not been flashed or bench-tested with this correction.
Shared report: `DDS-240_eko_system/Heater_Cooler/HEATER_COOLER_EXECUTOR_REPORT.md`,
section 36. Power-stage acceptance and Release remain deferred.
