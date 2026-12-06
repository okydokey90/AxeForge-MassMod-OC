#include "report.h"

#include <math.h>
#include <stdio.h>
#include <time.h>

#include "core/incidents.h"
#include "core/settings.h"
#include "core/state.h"
#include "net/notify.h"
#include "net/weather.h"

static double s_ghs_sum = 0;   // hashrate summed once a minute
static double s_wh = 0;        // input energy since the last report
static int s_minutes = 0;
static float s_tmax = 0;
static uint32_t s_shares0 = 0;
static uint32_t s_incidents0 = 0;
static int s_last_day = -1;    // day of the year the last report went out
static bool s_started = false;

static void fmt_diff(double d, char *out, size_t n)
{
    static const char *suf[] = {"", "k", "M", "G", "T", "P", "E"};
    int i = 0;
    while (d >= 1000 && i < 6) d /= 1000, i++;
    snprintf(out, n, "%.2f%s", d, suf[i]);
}

static void reset_window()
{
    s_ghs_sum = s_wh = 0;
    s_minutes = 0;
    s_tmax = 0;
    s_shares0 = g_state.shares_accepted;
    s_incidents0 = incidents::added();
}

namespace report {

void tick_minute()
{
    if (!s_started) {
        s_started = true;
        reset_window();
    }
    s_ghs_sum += g_state.hashrate_ghs;
    if (!isnan(g_state.pin) && g_state.pin > 0) s_wh += g_state.pin / 60.0;
    if (g_state.temp_ok && g_state.chip_temp_max > s_tmax) s_tmax = g_state.chip_temp_max;
    s_minutes++;

    const Settings &c = settings::get();
    struct tm t;
    if (!(c.notify_events & NOTIFY_REPORT) || !weather::local_time(&t)) return;
    if (t.tm_hour != c.report_hour || t.tm_yday == s_last_day) return;
    s_last_day = t.tm_yday;
    if (s_minutes < 60) return;  // just booted: nothing worth a report yet, wait for tomorrow

    const double hours = s_minutes / 60.0;
    char best[16];
    fmt_diff(g_state.session_best, best, sizeof(best));
    const uint32_t events = incidents::added() - s_incidents0;
    char cost[32] = "";
    if (c.energy_price > 0) snprintf(cost, sizeof(cost), " (%.2f %s)", s_wh / 1000.0 * c.energy_price, c.currency);
    notify::post(NOTIFY_REPORT,
                 "Daily report, last %.0f h: %.2f TH/s average, %lu shares, best share since boot %s, %.2f kWh%s, "
                 "hottest chip %.0f C, %lu %s in the History.",
                 hours, s_ghs_sum / s_minutes / 1000.0, (unsigned long) (g_state.shares_accepted - s_shares0), best,
                 s_wh / 1000.0, cost, s_tmax, (unsigned long) events, events == 1 ? "entry" : "entries");
    reset_window();
}

}
