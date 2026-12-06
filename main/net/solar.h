#pragma once
#include <stdint.h>
#include "cJSON.h"

// Solar surplus: mine on the power that would otherwise go to the grid. Reads
// the grid export (or a surplus figure) in watts from any URL that returns JSON:
// Home Assistant behind a template, a Shelly EM, an inverter's local API. With
// enough surplus for the miner it runs normally; with less it runs at a reduced
// clock, or is switched off, as set. A reading that stops coming means mining
// as normal: a dead feed must never leave the miner off.
namespace solar {
void start();
void refresh_now();
uint8_t clock_pct();  // 100 = no limit
bool want_pause();    // low surplus and the low setting is "off"
// {"on","export","available","full","state","age","error"} for the web UI
cJSON *json();
}
