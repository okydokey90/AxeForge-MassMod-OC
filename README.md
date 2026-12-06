# AxeForge MassMod · OC Edition

**NerdOctaxe Gamma only · RC3.5 Review 4 · public beta candidate**

An independent GPL-3.0 modification of [AxeForge](https://github.com/IsSasoriDev/AxeForge) 1.5.1, focused on hardware-aware commissioning, staged overclocking and individual ASIC optimization for the eight-chip BM1370 NerdOctaxe Gamma.

> **Beta warning:** overclocking can damage hardware. The limits below are firmware ceilings, not recommended settings. Six-phase liquid-cooled core tuning has been exercised; air-cooled and four-phase hardware, extended endurance and restored automation control paths remain unvalidated. Use factory settings for commissioning and unattended beta operation. Do not bypass safety locks.

## Hardware compatibility

| Regulator / cooling | Factory MHz / mV | Permitted OC max MHz / mV | Maximum board input |
|---|---:|---:|---:|
| TPS53647 (4-phase), air | 600 / 1150 | 750 / 1150 | 250 W |
| TPS53647 (4-phase), liquid | 600 / 1150 | 800 / 1150 | 250 W |
| TPS53667 (6-phase), air | 700 / 1210 | 900 / 1260 | 250 W |
| TPS53667 (6-phase), liquid | 700 / 1210 | 1000 / 1260 | 250 W |

Electrical identity and installed cooling must be verified separately. Set a lower cap when the actual power supply, connectors or cooling require one. No other AxeForge board is a supported MassMod target.

## Features

- Hardware identity and cooling confirmation before ASIC operation.
- Manual and automatic staged tuning; power-cap and efficiency objectives; independent hardware protections.
- Automatic signed per-chip optimization across every detected ASIC, up to ±48 MHz within the active hardware envelope. Separate auto/manual saved profiles. No user-editable individual offset fields in this version.
- Saved manual profile restoration, including conservative acceleration with negative offsets; final validation and continuous stability monitoring.
- Up to four pools, split or failover, Stratum V1/TLS/V2, solo payout checks for supported BTC addresses.
- Dashboard, display customization, Swarm, network setup, incident history, notifications, backups and optional two-factor login.
- AC wall-meter calibration and reporting-only saves that preserve tuning when solar control is off.
- Experimental quiet hours, heater, solar surplus and Home Assistant switches. Leave these disabled unless conducting supervised integration tests.

## Documentation

- [Complete User Manual (PDF)](docs/User-Manual.pdf)
- [Offline HTML manual](docs/User-Manual.html) — download and open locally.
- [Installation and recovery](docs/Installation.md)
- [Beta validation and issue reporting](docs/Beta-Validation.md)
- [Release notes](CHANGELOG.md)
- [Build configuration and verification scope](docs/Build-Provenance.md)

## Installation

**This pre-release is OTA-only.** Download `axeforge-nerdoctaxegamma.bin` from the Releases page and verify `SHA256SUMS.txt` before updating. Only update an eight-chip BM1370 NerdOctaxe Gamma whose existing partition layout is confirmed compatible with this build's `partitions.csv`. A matching board name or a stock AxeForge version alone is not sufficient. Do not attempt to convert an incompatible partition layout with an application-only update. Return to stock settings, disable experimental automation, and retain a private backup and known-good USB recovery route before updating.

The full factory image is **not distributed in this beta**: its physical boot/recovery test is pending. The PDF and HTML manuals describe full USB installation for reference, not as an available or validated release method. The current [installation instructions](docs/Installation.md) take precedence. The upstream web installer is **not** a MassMod installer. If you cannot confirm layout compatibility, do not flash; wait for the validated installation path.

## Building from source

ESP-IDF 5.3.2, ESP32-S3. From the source root, in an activated ESP-IDF shell, use a fresh build directory:

```sh
idf.py -B build_gamma_massmod -D SDKCONFIG=build_gamma_massmod/sdkconfig -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.nerdoctaxegamma" build
```

Verify the generated sdkconfig selects `CONFIG_AF_BOARD_NERDOCTAXEGAMMA=y`, four/six-phase power ceilings of 250 W, frequency ceilings of 800/1000 MHz and compiled voltage ceiling of 1300 mV. Runtime hardware limits are narrower. Compare image metadata and board marker. Rebuilds may have different hashes; do not describe them as the tested binary without independent verification. The recorded build configuration is included in `docs/build-config/sdkconfig.review4.nerdoctaxegamma`. Ordinary users do not need to compile anything.

The inherited upstream all-board publishing workflow and web-flasher deployment are disabled in this distribution. Do not re-enable them without a Gamma-only review and correct partition offsets. The MassMod OTA-data initializer belongs at `0xf10000`, not the upstream address `0xc10000`.

## Recovery and security limitations

The custom OTA Guard can attempt recovery from certain failures when its recovery logic executes; native ESP-IDF bootloader application rollback, secure boot and flash encryption are disabled in this build. Keep a known-good recovery route and do not rely on automatic rollback. Do not expose the miner directly to the public internet.

## Attribution and licensing

Based on [AxeForge](https://github.com/IsSasoriDev/AxeForge), upstream release 1.5.1, commit `44365d3c7c8d925192db27fcb7fa7f9378675ec9`. Thanks to IsSasoriDev and all upstream contributors, including cbyam. Upstream code draws on [ESP-Miner](https://github.com/bitaxeorg/ESP-Miner) and [ESP-Miner-NerdQAxePlus](https://github.com/shufps/ESP-Miner-NerdQAxePlus). Original notices and GPL-3.0 license apply. Hardware documentation: [NerdOCTAXE-Gamma](https://github.com/Patsch91/NerdOCTAXE-Gamma).

This project is an independent modification, not an official AxeForge release. Distribute corresponding source with binaries under GPL-3.0. See [LICENSE](LICENSE). Upstream credits are preserved in [docs/Upstream-Credits.md](docs/Upstream-Credits.md).
