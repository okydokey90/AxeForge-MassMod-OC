# Beta validation and issue report

Record firmware version, detected regulator, PCB revision if known, cooling type, supply rating and test conditions. Remove credentials, wallet/account IDs, local addresses, serial numbers and other personal details. Keep logs and incident history before restarting; never intentionally create a hardware fault.

| Test | Expected | Result |
|---|---|---|
| First boot | Hardware identity and cooling approved; correct factory point | |
| Air fans / liquid cooling | Physical cooling verified, expected tach readings | |
| Factory run (at least 60 min supervised) | Stable hashing, no faults, healthy telemetry | |
| Manual OC (optional, small increments) | Staged validation, no safety limit exceeded | |
| Individual optimizer | Eligible chips evaluated; signed offsets and acceptance recorded | |
| Reporting-only save (solar off) | Existing lock preserved | |
| Software reboot | Profile restoration and final verification | |
| Extended factory stability | No unexpected faults or restarts | |
| Automation (optional supervised test only) | Safe reductions, pause/recovery, preserved limits | |

For each test record elapsed time, mode, requested and applied base clocks, per-chip offsets, hashrate, errors, board power, voltage, temperatures and fan readings. Include actual wall power where available. Stop immediately on abnormal temperature, supply sag, fan/flow failure, hardware faults or unexpected behavior; investigate before proceeding. Beta overclocking must not be left unattended.
