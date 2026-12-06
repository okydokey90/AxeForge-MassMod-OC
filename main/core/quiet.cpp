#include "sdkconfig.h"
#include "quiet.h"

#include <time.h>
#include "core/settings.h"
#include "net/weather.h"

namespace quiet {

bool active()
{
    const Settings &c = settings::get();
    if (!c.quiet_on || c.quiet_from == c.quiet_to) return false;
    struct tm t;
    if (!weather::local_time(&t)) return false;
    const int h = t.tm_hour, from = c.quiet_from, to = c.quiet_to;
    return from < to ? h >= from && h < to : h >= from || h < to;  // 22 to 7 runs over midnight
}

uint8_t fan_cap_pct()
{
    uint8_t p = settings::get().quiet_fan_pct;
    return p < 20 ? 20 : p > 100 ? 100 : p;
}

}
