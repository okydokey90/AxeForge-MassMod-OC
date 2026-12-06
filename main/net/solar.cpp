#include "sdkconfig.h"
#include "solar.h"

#include <math.h>
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "core/board.h"
#include "core/gates.h"
#include "core/incidents.h"
#include "core/json_util.h"
#include "core/settings.h"
#include "core/state.h"
#include "core/wall_power.h"
#include "net/http_util.h"
#include "net/wifi.h"

static const char *TAG = "solar";

#define POLL_S 30
#define STALE_S 600       // no reading this long: pause hashing
#define MIN_SWITCH_S 300  // at least this long between full and low
#define BODY_MAX (16 * 1024)

static TaskHandle_t s_task;
static float s_export = NAN;   // W sent to the grid (negative: drawn from it)
static float s_avail = NAN;    // export plus what the miner draws now
static std::atomic<uint32_t> s_read_s{0};  // uptime of the last good reading
static std::atomic<bool> s_low{true};
static char s_err[64] = "";

// the surplus that counts as enough: the user's figure, else the board's power limit
static bool calibrated()
{
    const Settings &c = settings::get();
    return wall_power::valid(c.wallcal_on, c.wallcal_in1, c.wallcal_ac1, c.wallcal_in2, c.wallcal_ac2);
}

static float calibrated_draw(float input)
{
    const Settings &c = settings::get();
    return wall_power::estimate(input, c.wallcal_on, c.wallcal_in1, c.wallcal_ac1, c.wallcal_in2, c.wallcal_ac2);
}

static uint32_t meter_config()
{
    const Settings &c = settings::get();
    uint32_t h = 2166136261u;
    auto mix = [&h](const void *p, size_t n) {
        const auto *b = static_cast<const unsigned char *>(p);
        while (n--) { h ^= *b++; h *= 16777619u; }
    };
    mix(c.solar_url, strlen(c.solar_url)); mix(c.solar_path, strlen(c.solar_path));
    mix(&c.solar_invert, sizeof(c.solar_invert)); mix(&c.solar_on, sizeof(c.solar_on));
    mix(&c.solar_full_w, sizeof(c.solar_full_w)); mix(&c.solar_low_pct, sizeof(c.solar_low_pct));
    mix(&c.wallcal_on, sizeof(c.wallcal_on)); mix(&c.wallcal_in1, sizeof(c.wallcal_in1));
    mix(&c.wallcal_ac1, sizeof(c.wallcal_ac1)); mix(&c.wallcal_in2, sizeof(c.wallcal_in2));
    mix(&c.wallcal_ac2, sizeof(c.wallcal_ac2));
    return h;
}
static std::atomic<uint32_t> s_meter_config{0};

static bool fresh_meter()
{
    const Settings &c = settings::get();
    const uint32_t last = s_read_s.load();
    return c.solar_url[0] && last && g_state.uptime_s - last < STALE_S && calibrated() && s_meter_config.load() == meter_config();
}

static float full_w()
{
    const uint16_t w = settings::get().solar_full_w;
    return w ? (float) w : calibrated_draw(gates::max_power());
}

static bool fetch(const char *url, const char *path, bool invert)
{
    char *body = http::get(url, BODY_MAX, 8000, true);
    if (!body) {
        snprintf(s_err, sizeof(s_err), "The URL didn't answer");
        return false;
    }
    cJSON *j = json_parse(body);
    free(body);
    float v = json_number(json_walk(j, path));
    cJSON_Delete(j);
    if (!isfinite(v)) {
        snprintf(s_err, sizeof(s_err), "No number at \"%.40s\"", path);
        return false;
    }
    s_export = invert ? -v : v;
    return true;
}

static void solar_task(void *)
{
    uint32_t switched_s = 0;
    while (true) {
        const Settings &c = settings::get();
        if (!c.solar_on || !c.solar_url[0]) {
            s_low = true;
            s_export = s_avail = NAN;
            s_read_s = 0;
            s_err[0] = 0;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30000));
            continue;
        }
        if (!wifi::connected()) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000));
            continue;
        }
        const uint32_t up = g_state.uptime_s;
        const uint32_t config = meter_config();
        const uint32_t previous = s_read_s.load();
        if (s_meter_config.load() != config || !previous || up - previous >= STALE_S) {
            s_read_s = 0;
            s_low = true;
            switched_s = 0;
        }
        const bool read_ok = fetch(c.solar_url, c.solar_path, c.solar_invert) && config == meter_config();
        if (read_ok) {
            s_err[0] = 0;
        } else {
            ESP_LOGW(TAG, "%s", s_err);
        }
        const uint32_t last = s_read_s.load();
        const bool fresh = read_ok || (last && up - last < STALE_S);
        // the meter already counts what the miner draws: add it back to get what
        // would be there for it
        const float draw = board::is_powered() && isfinite(g_state.pin) ? calibrated_draw(g_state.pin) : 0;
        s_avail = fresh ? s_export + draw : NAN;
        const float full = full_w();
        const bool want_low = !fresh || !calibrated() || !isfinite(s_avail) || (s_low ? s_avail < full : s_avail < full * 0.9f);  // 10 % hysteresis
        if (want_low != s_low && (!switched_s || up - switched_s >= MIN_SWITCH_S)) {
            s_low = want_low;
            switched_s = up;
            ESP_LOGW(TAG, "%.0f W surplus for a %.0f W miner: %s", s_avail, full,
                     want_low ? (c.solar_low_pct ? "reduced clock" : "chips off") : "full power");
            if (want_low)
                incidents::add(incidents::Pause, "Solar: %.0f W surplus, %s", s_avail,
                               c.solar_low_pct ? "reduced clock" : "chips off");
        }
        if (read_ok) { s_meter_config = config; s_read_s = up; }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(POLL_S * 1000));
    }
}

namespace solar {

void start()
{
    // PSRAM stack: HTTP only, no flash writes (the monitor writes the History)
    xTaskCreatePinnedToCoreWithCaps(solar_task, "solar", 6144, NULL, 2, &s_task, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}

void refresh_now()
{
    if (s_task) xTaskNotifyGive(s_task);
}

uint8_t clock_pct()
{
    const Settings &c = settings::get();
    if (!c.solar_on || !s_low || !c.solar_low_pct) return 100;
    return c.solar_low_pct < 30 ? 30 : c.solar_low_pct > 100 ? 100 : c.solar_low_pct;
}

bool want_pause()
{
    const Settings &c = settings::get();
    return c.solar_on && (!fresh_meter() || (s_low && !c.solar_low_pct));
}

cJSON *json()
{
    const Settings &c = settings::get();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "on", c.solar_on);
    if (!isnan(s_export)) cJSON_AddNumberToObject(r, "export", roundf(s_export));
    if (!isnan(s_avail)) cJSON_AddNumberToObject(r, "available", roundf(s_avail));
    cJSON_AddNumberToObject(r, "full", roundf(full_w()));
    cJSON_AddStringToObject(r, "state", !c.solar_on ? "off" : !fresh_meter() ? "paused" : !s_low ? "full" : c.solar_low_pct ? "reduced" : "paused");
    const uint32_t last = s_read_s.load();
    cJSON_AddNumberToObject(r, "age", last ? (double) (g_state.uptime_s - last) : -1.0);
    cJSON_AddStringToObject(r, "error", s_err);
    return r;
}

}
