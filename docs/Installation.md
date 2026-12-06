# Installation and recovery

Read the [manual](User-Manual.pdf), especially sections 1–3. Confirm the board, regulator, cooling and power supply. This beta is only for NerdOctaxe Gamma with eight BM1370 chips. Verify release SHA-256 before any write. Use factory settings initially, disable experimental controls, save a private configuration backup and retain original firmware.

## OTA

This release provides only `axeforge-nerdoctaxegamma.bin`. Use it through System → Firmware update only on a confirmed compatible layout matching `partitions.csv` (16 MiB flash). The application does not migrate the partition table. If unsure, stop; do not assume stock firmware is compatible. Do not use the full factory image in the web UI. Reconnect, reload the browser, check version and commissioning, and supervise stock operation. If anything fails, stop and use the known-good recovery route; do not bypass fault locks or force acceptance of the image.

## Full USB image — not included in this release

A full factory image has been assembled and its binary layout checked, but physical boot and recovery have not been validated. It is not a public download in this pre-release. The full-image instructions in the manuals are reference material for a future validated release. Use the original manufacturer recovery instructions and a verified backup for your own hardware. Do not publish a backup. Do not flash a full image intended for a different board or partition layout.

The custom OTA Guard is not native ESP-IDF bootloader rollback and cannot guarantee recovery from a firmware failure before its logic executes. Retain a known-good USB recovery route. Only use an app-only rollback if the prior image is compatible with the current partition layout. Resetting a hardware fault is not an OTA rollback; fix its cause first.

## Developer image layout

| Component | Offset |
|---|---:|
| Bootloader | 0x0 |
| Partition table | 0x8000 |
| Factory app | 0x10000 |
| OTA initializer | 0xf10000 |

Do not use the old upstream 0xc10000 initializer address. The offsets are developer reference only; this public beta does not supply a full USB image. No upstream web-flasher publishing is enabled.
