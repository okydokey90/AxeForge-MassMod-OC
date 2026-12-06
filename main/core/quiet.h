#pragma once
#include <stdint.h>

// Quiet hours: a daily window (local time, from the weather page's clock) in
// which the miner runs at a lower clock and the fans are capped, for a miner in
// a bedroom or living room. The tuner pauses through the window and its saved
// point is untouched: the morning starts from it again. The hard limits and the
// fan boost near a temperature ceiling still apply, so quiet never means hot.
namespace quiet {

bool active();                       // false while the clock isn't set
uint8_t fan_cap_pct();

}
