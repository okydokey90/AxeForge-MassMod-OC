#pragma once
#include <stdint.h>

// What holds the clock below the normal (tuned or manual) point right now:
// quiet hours, solar surplus and heater mode. The lowest wins. The tuner runs
// the cut-down clock at the voltage it has (less clock at the same voltage is
// always stable), pauses meanwhile and keeps its saved point.
namespace throttle {
uint8_t pct();      // of the normal clock; 100 = not throttled
const char *why();  // "Quiet hours", "Solar", "Heater": the one that set pct()
uint8_t heater_pct();  // heater mode's share alone (also for the web UI)
}
