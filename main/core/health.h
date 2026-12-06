#pragma once
#include "cJSON.h"

// Two slow watchers, once a minute from the monitor task:
//
// Chip health: each chip's error rate, hour by hour. Over its first two days of
// mining a chip's own normal is learned and kept in flash; once a day every chip
// is held against it. A chip that makes three times its usual errors (and at
// least 1 %) is named in a notification and the History, long before it fails.
//
// Hashrate drop: under 80 % of what the chips should do at their clock for 15
// minutes in a row, while not tuning: a notification and a History entry, once,
// until it has been back above 90 % for 10 minutes.
namespace health {
void load();         // at boot, after settings
void tick_minute();  // monitor task (writes flash rarely: internal stack only)
void reset();        // forget the learned normal (after replacing a chip, say)
// {"learning":bool,"hours":n,"chips":[{"base":%,"day":%,"hours":[% x up to 72]}],"drop":bool}
cJSON *json();
}
