#pragma once
#include <stdint.h>

// Safety interlock for first-boot NerdOctaxe-Gamma board and cooling confirmation.
// Other board builds retain their existing commissioning behavior; this is NOT
// a universal cross-board identification algorithm.
namespace commissioning {
enum class Cooling : uint8_t { Unknown = 0, Air = 1, Liquid = 2 };
void inspect(); // after board::init_hardware(), before any ASIC power-up
bool approved();
bool is_air();
Cooling cooling();
const char *signature();
const char *regulator();
bool confirm(const char *signature, Cooling cooling);
uint16_t air_freq_limit(); // regulator-specific factory point (zero if not air)
uint16_t air_mv_limit();
// Safe initial frequency/voltage for a *new* tuner search or a recovery start.
// For a verified six-phase NerdOctaxe Gamma, factory is 700 MHz / 1210 mV;
// for other board builds (or unconfirmed hardware) use compiled conservative stock.
// A saved, validated tuning point remains separate from these start values.
uint16_t safe_start_freq();
uint16_t safe_start_mv();
}
