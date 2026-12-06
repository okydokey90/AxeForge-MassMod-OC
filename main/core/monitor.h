#pragma once
#include <stdint.h>

// 1 Hz telemetry, fan PID and the emergency cut-off. Runs independently of
// the tuner so a stuck tuner can never stop the thermal protection.
namespace monitor {
void start();
// Advances after a monitor power/temperature/PSU telemetry pass.
uint32_t telemetry_generation();
// Gamma safety latch; load before any ASIC power-up or OTA rollback.
void load_fault_latch();
bool critical_latched();
// One operator-requested factory boot, using normal startup/monitor checks.
bool request_fault_reset(uint16_t cap_w);
bool fault_reset_in_progress();
bool prepare_fault_reset(bool hardware_ok);
bool finish_fault_reset(bool startup_ok);
// Caller must have disabled ASIC power first. Internal-stack task only.
void record_critical_fault(const char *why);
// Internal-stack tuner task: use the same pre-cut recorder as the monitor.
void tuning_fault(const char *why);
// Before start(): the chips were left off on purpose at boot (Bitair panel off);
// the monitor powers them up once nothing wants them off.
void start_paused();
// Last emergency with readings; Gamma also saves it in NVS across power loss.
// Empty if none has been recorded.
const char *last_emergency();
uint32_t emergency_count();  // Gamma: retained count; other boards: since power-on
}
