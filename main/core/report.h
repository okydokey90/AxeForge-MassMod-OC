#pragma once

// Daily report: once a day at the hour picked in the notification settings, a
// short message to Discord / Telegram with the last 24 hours: average hashrate,
// shares, best share, energy and its cost, the hottest chip, and how many
// things went into the History (faults, watchdog restarts, ...).
namespace report {
void tick_minute();  // monitor task, once a minute
}
