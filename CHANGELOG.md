# Release notes — RC3.5 Review 4

Version `1.5.1-massmod-rc3.5-review4` • proposed GitHub pre-release tag `v1.5.1-massmod-rc3.5-review4`.

## Changes

- Exclusive NerdOctaxe Gamma build target; verified four/six-phase commissioning and separate physical cooling confirmation.
- Hardware-aware factory start and bounded OC limits, unchanged 250 W board ceilings, staged voltage readback, persistent safety faults and per-ASIC stall monitoring.
- Signed individual ASIC optimization, two-window downclock acceptance, preserved signed profiles and bounded accelerated manual restoration.
- Reporting-only settings save path; browser reload on subsequent detected version changes; generic pooled payout wording and corrected four-phase air OC explanation.
- Restored experimental quiet hours, heater, solar surplus and MQTT switches through the conservative operating-request path. Thermal fan control retains authority. No remote direct tuning, restart or fault reset through MQTT.

## Release assets and installation scope

- OTA application only, for confirmed compatible NerdOctaxe Gamma partition layouts. No publicly distributed factory image until physical USB boot/recovery testing passes.
- Custom OTA Guard is not native ESP-IDF bootloader rollback. Secure boot, flash encryption and native bootloader rollback are disabled. Keep a known-good recovery path.
- Source, configuration and dependency metadata comparisons were performed; bit-for-bit reproducibility has not been established.
- The installation guide and these release notes take precedence over the manuals' full-image reference instructions.

## Known limitations

- Physical testing covers core tuning on six-phase liquid-cooled hardware only. Extended endurance, air-cooled/four-phase hardware, full factory flash boot and automation integration testing are pending.
- Host mocks are not hardware safety certification. Negative offset eligibility covers all ASICs; physical acceptance is chip-specific.
- No manual individual offset editor or accelerated automatic profile restoration. Auto mode may search again after automation. Reporting changes may affect operation when solar mode is enabled.
- Solar requires valid calibrated AC estimates and meter data; no zero-import guarantee, no hard AC power cap. Heater uses outdoor weather, not indoor thermostat control. Quiet fan cap unavailable on Gamma.
- BTC/BCH chain selector changes the reward label only; BCH CashAddr solo recognition is not implemented. Other chain odds/payout support is not guaranteed.
- External PCB photos may not load; identify printed revision with power disconnected. Hardware reference documentation, NVS capacity and inherited API contract discrepancies still need audit.
- Old browser pages may require a hard refresh after OTA; stock update installation is blocked.

Report issues with sanitized logs and hardware profile. Do not attach settings backups or private identifiers. Do not intentionally induce faults.
