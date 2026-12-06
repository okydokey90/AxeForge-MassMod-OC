#pragma once
#include <stdint.h>
#include "cJSON.h"

// What happened to the miner, kept over restarts: how it last came up (power-on,
// brownout, crash, ...), faults and power cuts, watchdog restarts, pool drops,
// price pauses and update rollbacks. The log on the System page only covers this
// boot; this is the history for "it was off this morning, why?".
//
// add() can be called from any task. It only fills RAM; the monitor task writes
// it to flash (flush), at most once a minute, so tasks on PSRAM stacks never
// touch flash.
namespace incidents {

enum Kind : uint8_t { Boot = 0, Fault, Watchdog, Pool, Pause, Update };

void load(const char *reset_reason, const char *restart_note);  // at boot, after nvs_flash_init
void add(Kind k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void flush();     // monitor task, once a second
void save_now();  // internal stack only: right before a restart that must not lose the last entry
void clear();
uint32_t added();  // entries added since boot (for the daily report)
// The newest `max` entries as screen lines, "28.11 01:03  Restart: ...", in local
// time (or "boot +5m" without a clock). Returns how many were written.
int lines(char (*out)[72], int max);
// [{"t":unix or 0,"up":seconds since that boot,"kind":"fault","text":"..."}], newest first
cJSON *json();

}
