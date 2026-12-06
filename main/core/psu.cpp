#include "psu.h"

#include <math.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "core/board.h"
#include "core/incidents.h"
#include "core/settings.h"  // NOTIFY_*
#include "core/state.h"
#include "net/notify.h"

static const char *TAG = "psu";

#define AVG_S 60          // averaging window under load
#define SETTLE_S 30       // after power-up, before readings count
#define WEAK_PCT 5.0f     // sag that earns a warning
#define BAD_PCT 8.0f      // sag where faults are close (12 V: 11.04 V, 5 V: 4.6 V)
#define CONFIRM_S 120     // a level has to hold this long before it is reported

static psu::State s_st;

// 24 h of 5-minute slots for the System page graph
#define SLOT_S 300
#define SLOTS 288
#define DIP_PCT 10.0f       // a one-second reading this far under nominal is a dip
#define DIP_GAP_S 600       // one History entry per this long
struct Slot {
    float min_v, avg_v;  // NAN: chips off the whole slot
};
EXT_RAM_BSS_ATTR static Slot s_hist[SLOTS];
static int s_hist_head = 0, s_hist_n = 0;
static double s_slot_sum = 0;
static int s_slot_n = 0, s_slot_s = 0;
static float s_slot_min = 0;

static void slot_tick(bool loaded, float v)
{
    if (loaded) {
        s_slot_sum += v;
        s_slot_n++;
        if (s_slot_min == 0 || v < s_slot_min) s_slot_min = v;
    }
    if (++s_slot_s < SLOT_S) return;
    Slot &sl = s_hist[s_hist_head];
    sl.min_v = s_slot_n ? s_slot_min : NAN;
    sl.avg_v = s_slot_n ? (float) (s_slot_sum / s_slot_n) : NAN;
    s_hist_head = (s_hist_head + 1) % SLOTS;
    if (s_hist_n < SLOTS) s_hist_n++;
    s_slot_sum = 0;
    s_slot_n = s_slot_s = 0;
    s_slot_min = 0;
}

namespace psu {

const State &state() { return s_st; }

const char *level_name(Level l)
{
    switch (l) {
    case Level::Ok: return "ok";
    case Level::Weak: return "weak";
    case Level::Bad: return "bad";
    default: return "unknown";
    }
}

void tick()
{
    static double sum_v = 0, sum_w = 0;
    static int n = 0, powered_s = 0, held_s = 0;
    static Level candidate = Level::Unknown;
    static bool told = false;

    static uint32_t last_dip_s = 0;
    float v = g_state.vin;
    bool readable = !isnan(v) && v >= 1.0f;  // some boards can't read it with the chips off
    slot_tick(board::is_powered() && readable && powered_s >= SETTLE_S, v);
    if (!board::is_powered()) {
        powered_s = 0;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
        // No old load assessment after a power cycle.
        sum_v = sum_w = 0;
        n = held_s = 0;
        candidate = s_st.level = Level::Unknown;
#endif
        if (readable) s_st.idle_v = v;
        return;
    }
    if (!readable) return;
    if (s_st.nominal == 0) s_st.nominal = v > 8.0f ? 12.0f : 5.0f;
    if (++powered_s < SETTLE_S) return;
    if (s_st.min_v == 0 || v < s_st.min_v) s_st.min_v = v;
    if (v < s_st.nominal * (1 - DIP_PCT / 100) && (!last_dip_s || g_state.uptime_s - last_dip_s >= DIP_GAP_S)) {
        last_dip_s = g_state.uptime_s;
        ESP_LOGW(TAG, "input dipped to %.2f V at %.0f W", v, g_state.pin);
        incidents::add(incidents::Fault, "Supply dipped to %.2f V at %.0f W", v, g_state.pin);
    }
    sum_v += v;
    sum_w += g_state.pin;
    if (++n < AVG_S) return;

    s_st.load_v = (float) (sum_v / n);
    s_st.load_w = (float) (sum_w / n);
    sum_v = sum_w = 0;
    n = 0;
    s_st.sag_pct = 100.0f * (s_st.nominal - s_st.load_v) / s_st.nominal;
    if (s_st.sag_pct < 0) s_st.sag_pct = 0;
    float amps = s_st.load_v > 0 ? s_st.load_w / s_st.load_v : 0;
    s_st.ohms = s_st.idle_v > s_st.load_v && amps > 0.5f ? (s_st.idle_v - s_st.load_v) / amps : 0;

    Level now = s_st.sag_pct >= BAD_PCT ? Level::Bad : s_st.sag_pct >= WEAK_PCT ? Level::Weak : Level::Ok;
    if (now != candidate) {
        candidate = now;
        held_s = 0;
    }
    held_s += AVG_S;
    if (held_s < CONFIRM_S && s_st.level != Level::Unknown) return;
    if (now == s_st.level) return;
    s_st.level = now;
    if (now == Level::Ok) {
        ESP_LOGI(TAG, "%.2f V under %.0f W (%.1f%% below %.0f V)", s_st.load_v, s_st.load_w, s_st.sag_pct, s_st.nominal);
        return;
    }
    ESP_LOGW(TAG, "supply %s: %.2f V under %.0f W, %.1f%% below %.0f V (lowest %.2f V, ~%.0f mOhm)", level_name(now),
             s_st.load_v, s_st.load_w, s_st.sag_pct, s_st.nominal, s_st.min_v, s_st.ohms * 1000);
    incidents::add(incidents::Fault, "Supply %s: %.2f V under %.0f W (%.0f%% low)", level_name(now), s_st.load_v,
                   s_st.load_w, s_st.sag_pct);
    if (!told) {  // once per boot is enough to make the point
        told = true;
        notify::post(NOTIFY_FAULT, "power supply %s: %.2f V under %.0f W load (%.0f%% below %.0f V)", level_name(now),
                     s_st.load_v, s_st.load_w, s_st.sag_pct, s_st.nominal);
    }
}

cJSON *history_json()
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "step", SLOT_S);
    cJSON_AddNumberToObject(r, "nominal", s_st.nominal);
    cJSON *mn = cJSON_AddArrayToObject(r, "min");
    cJSON *av = cJSON_AddArrayToObject(r, "avg");
    for (int i = 0; i < s_hist_n; i++) {
        const Slot &sl = s_hist[(s_hist_head - s_hist_n + i + SLOTS) % SLOTS];
        cJSON_AddItemToArray(mn, isnan(sl.min_v) ? cJSON_CreateNull() : cJSON_CreateNumber(roundf(sl.min_v * 100) / 100));
        cJSON_AddItemToArray(av, isnan(sl.avg_v) ? cJSON_CreateNull() : cJSON_CreateNumber(roundf(sl.avg_v * 100) / 100));
    }
    return r;
}

}
