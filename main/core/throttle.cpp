#include "sdkconfig.h"
#include "throttle.h"

#include "core/quiet.h"
#include "core/settings.h"
#include "core/state.h"
#include "net/solar.h"

namespace throttle {

uint8_t heater_pct()
{
    const Settings &c = settings::get();
    const WeatherState &w = g_state.weather;
    // no weather, or none for 3 hours: full power, as without heater mode
    if (!c.heater_on || !w.valid || g_state.uptime_s - w.updated_s > 3 * 3600) return 100;
    const uint8_t eco = c.heater_eco_pct < 30 ? 30 : c.heater_eco_pct > 100 ? 100 : c.heater_eco_pct;
    const float cold = c.heater_cold_c, warm = c.heater_warm_c;
    if (warm <= cold || w.temp <= cold) return 100;
    if (w.temp >= warm) return eco;
    // in between: from full at `cold` down to `eco` at `warm`
    return (uint8_t) (100 - (100 - eco) * (w.temp - cold) / (warm - cold));
}

static const char *s_why = "";

uint8_t pct()
{
    uint8_t best = 100;
    const char *why = "";
    if (quiet::active()) {
        uint8_t q = settings::get().quiet_clock_pct;
        q = q < 50 ? 50 : q > 100 ? 100 : q;
        if (q < best) best = q, why = "Quiet hours";
    }
    const uint8_t s = solar::clock_pct();
    if (s < best) best = s, why = "Solar";
    const uint8_t h = heater_pct();
    if (h < best) best = h, why = "Heater";
    s_why = why;
    return best;
}

const char *why() { return s_why; }

}
