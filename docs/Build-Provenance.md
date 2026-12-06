# Build configuration and verification scope

Release: `1.5.1-massmod-rc3.5-review4` • ESP32-S3 • NerdOctaxe Gamma • ESP-IDF 5.3.2.

The precompiled application is 2,391,920 bytes. SHA-256: `5B4431FE0E8FDD7D7215702952D0D56B48D00CE3429822096DD209AD567BF8B3`.

The recorded build sdkconfig is in [build-config/sdkconfig.review4.nerdoctaxegamma](build-config/sdkconfig.review4.nerdoctaxegamma). It is a build configuration, not a settings backup. OpenThread is disabled; its placeholder configuration is retained for fidelity. The upstream-derived source contains the original license and attribution, build defaults and dependency lock. Dependencies are obtained from the component registry using the locked versions.

Reported local source comparison: 274/274 expected files matched after line-ending normalization; no missing, different or extra files in the comparison scope. The recorded sdkconfig matched the public configuration defaults. Four installed component hash records matched the lockfile. These are current source and metadata checks, not independent rehashing of every dependency file or historical compiler input. Host tests previously passed 94/94; signed candidate tests passed 40/40. These are not hardware safety certification. The distributed OTA image was hash-verified against the recorded tested binary.

Reproducible build mode was disabled, and an independent byte-identical rebuild has not been established. Native bootloader application rollback, secure boot and flash encryption were disabled. A custom OTA Guard is not a replacement for a known-good recovery route.

Runtime code and build inputs in the reviewed public snapshot are unchanged by the OTA-only documentation update. The factory image is not distributed here; its physical boot/recovery test is pending. See [Installation](Installation.md) for the supported update scope.
