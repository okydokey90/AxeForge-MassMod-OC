#include "monitor.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include "nvs.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

#include "core/board.h"
#include "core/commissioning.h"
#include "asic/bm13xx.h"
#include "core/board_config.h"
#include "core/dust.h"
#include "core/energy.h"
#include "core/gates.h"
#include "core/incidents.h"
#include "core/ota_guard.h"
#include "core/psu.h"
#include "core/quiet.h"
#include "core/health.h"
#include "core/report.h"
#include "core/settings.h"
#include "core/tuner.h"
#include "core/state.h"
#include "hw/purifier.h"
#include "hw/sensors.h"
#include "mining/miner.h"
#include "net/notify.h"
#include "net/price.h"
#include "net/solar.h"
#include "net/swarm.h"
#include "net/wifi.h"

static const char *TAG = "monitor";
static std::atomic<uint32_t> s_telemetry_generation{0};

#define VR_FAN_TARGET_C AF_VR_FAN_TARGET_C  // per board, 65 C unless board_config.h says otherwise
#define COOLDOWN_HYST_C 20.0f
#define RECOVERY_FREQ_DROP 50
// Do not reapply an old saved overclock after a cut-off or a price pause.
// On the NerdOctaxe, board::shutdown() leaves the last chain frequency cached.
static uint16_t restart_ceiling(uint16_t requested, bool manual)
{
    // board::shutdown() may retain the last chain clock, including an
    // overclock. Never resume a manual session above stock without letting
    // the manual tuner reapply and validate that operating point.
    const uint16_t last = board::freq_mhz();
    if (last && last < requested) requested = last;
    // Even in automatic mode, a search with no validated lock must never
    // be resumed directly at a requested overclock after a price pause/fault.
    const bool fresh_auto = settings::get().autotune && !settings::get().tuned_freq;
    if ((manual || fresh_auto) && requested > commissioning::safe_start_freq())
        requested = commissioning::safe_start_freq();
    return board::clamp_freq(requested);
}
static uint16_t recovery_clock(uint16_t requested, bool manual)
{
    return board::clamp_freq((int)restart_ceiling(requested, manual) - RECOVERY_FREQ_DROP);
}
// Clear RAM-only per-chip trials across power cycles in manual mode. Saved
// manual and automatic offsets are intentionally left untouched.
static void reset_manual_live_offsets()
{
    if (settings::get().autotune) return;
    int8_t zero[AF_NUM_ASICS] = {};
    asic::set_chip_offsets(zero, false);
}
#define MAX_FAULT_RETRIES 3
#define SLOW_RETRY_S 600  // input (supply) faults, once the quick retries are used
#define MAX_OVERHEAT_RETRIES 3
#define MAX_RESUME_TRIES 5   // power-ups after a price pause before it counts as a fault
#define RESUME_WAIT_S 60
#define RECOVERY_WAIT_S 30  // between recovery attempts, so a failing power-up is not hammered
#define SENSOR_LOSS_S 3  // consecutive failed temperature reads before cutting power
// Over-temperature and over-power cut-offs need this many consecutive readings:
// a single corrupted sensor read must not shut the miner down.
#define CRIT_CONFIRM_S 2
// Powered, past start-up, and the core reads under half its set voltage this long:
// the regulator dropped out (a tripped domain, say) while everything else looks fine.
#define VOUT_SETTLE_S 10
#define VOUT_LOST_S 5
// A fan driven at least this hard but turning slower than this, for this long, has
// stalled. Only fans seen spinning since boot count: a fan that is not fitted reads
// 0 rpm too, and must not keep a one-fan miner from running.
#define FAN_STALL_MIN_DUTY 30.0f
#define FAN_STALL_RPM 300
#define FAN_STALL_S 10
// Fans need more to start than to run: some stop at the 30% floor from a cold
// start. Both get a burst at 100% after every power-up, a fan that reads stopped
// gets one before it counts as stalled, and a fan that came back from a kick runs
// a step higher for the rest of the session.
#define FAN_START_KICK_S 5
#define FAN_KICK_S 4
#define FAN_FLOOR_STEP 10
#define FAN_FLOOR_MAX 60
// Within this many degrees of the tuner's ceiling the fans go to 100%, whatever the
// fan target says: the tuner must never back off for heat while cooling is left.
#define FAN_BOOST_MARGIN_C 3.0f

// Small PI controller; output is fan duty in percent.
struct FanPI {
    float integral = 0;
    float update(float temp, float target, float min_pct)
    {
        if (temp <= 0) return 100;  // sensor lost: fail safe
        float err = temp - target;
        integral += err * 0.5f;
        if (integral < -40) integral = -40;
        if (integral > 100) integral = 100;
        float out = 50 + err * 6.0f + integral;
        if (out < min_pct) out = min_pct;
        if (out > 100) out = 100;
        return out;
    }
};

// The last emergency, with the readings that caused it. Kept in RTC memory, so it
// survives software restarts and crashes (not a power cut) and the next boot can
// still say what happened.
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
#define EMERGENCY_NOTE_MAGIC 0x454d4753  // enlarged snapshot format
#else
#define EMERGENCY_NOTE_MAGIC 0x454d4752
#endif
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    uint32_t count;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    char text[224];
#else
    char text[140];
#endif
} s_note;

static void emergency(SysStatus status, const char *why);
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
static void persist_critical_fault(const char *why, bool snapshot);
#endif
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
static std::atomic<bool> s_critical_latched{true}; // fail closed until boot storage check
static std::atomic<bool> s_reset_pending{false};
static std::atomic<bool> s_emergency_active{false};
static std::atomic<bool> s_runtime_fault_recorded{false};
static uint16_t s_reset_cap = 0; // read at boot, used before tasks start
static SemaphoreHandle_t s_safety_mutex = nullptr;
// critical: 0 = normal, 1 = locked, 2 = operator requested one factory reboot.
// The boot consumes 2 back to 1 BEFORE energizing anything.
static esp_err_t write_safety_state(uint8_t state, const char *reason = nullptr, bool snapshot = false)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open("af_safety", NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_set_u8(h, "critical", state);
    if (e == ESP_OK) e = nvs_commit(h);
    if (e == ESP_OK && reason) {
        // Reason is diagnostic only; failure must never undo a committed lock.
        esp_err_t r = nvs_set_str(h, "reason", reason);
        if (r == ESP_OK) r = nvs_commit(h);
        if (r != ESP_OK) ESP_LOGW(TAG, "Could not save fault reason: %s", esp_err_to_name(r));
    }
    if (e == ESP_OK && snapshot) {
        esp_err_t r = nvs_set_blob(h, "last_event", &s_note, sizeof(s_note));
        if (r == ESP_OK) r = nvs_commit(h);
        if (r != ESP_OK) ESP_LOGE(TAG, "Could not save emergency readings: %s", esp_err_to_name(r));
    }
    nvs_close(h);
    return e;
}
#endif

// The watchdog's answer to a silent chain (the "flatline", see miner.cpp): power
// the chips down and up again at the same clock and voltage, as a restart does,
// without counting it as a fault or stepping the clock down. Three in an hour
// means something else is wrong: then it is a fault like any other.
#define CHAIN_RESTARTS_PER_HOUR 3
static bool restart_chain()
{
    // In manual overclock mode, a flatlined chain should enter the fault
    // recovery ladder, rather than restarting repeatedly at the failed clock.
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    const bool stop_chain = true; // no blind same-clock restart on Gamma
#else
    const bool stop_chain = !settings::get().autotune;
#endif
    if (stop_chain) {
        emergency(SysStatus::Fault, "ASIC chain stopped responding");
        return false;
    }
    static uint32_t when[CHAIN_RESTARTS_PER_HOUR] = {};
    static int next = 0;
    const uint32_t now = g_state.uptime_s;
    int recent = 0;
    for (uint32_t t : when)
        if (t && now - t < 3600) recent++;
    if (recent >= CHAIN_RESTARTS_PER_HOUR) {
        emergency(SysStatus::Fault, "Chips keep going silent (3 restarts in an hour)");
        return false;
    }
    when[next] = now ? now : 1;
    next = (next + 1) % CHAIN_RESTARTS_PER_HOUR;
    const uint16_t f = board::freq_mhz(), mv = board::core_mv();
    ESP_LOGW(TAG, "watchdog: restarting the chain at %u MHz / %u mV (%s)", f, mv, g_state.wd_last);
    miner::pause(true);
    board::shutdown();
    reset_manual_live_offsets();
    vTaskDelay(pdMS_TO_TICKS(2000));
    board::Error e = board::power_up(f, mv);
    if (e != board::Error::None) {
        emergency(SysStatus::Fault, board::error_text(e));
        return false;
    }
    g_state.wd_chain++;
    incidents::add(incidents::Watchdog, "Chips restarted: %s", g_state.wd_last);
    miner::pause(false);
    notify::post(NOTIFY_FAULT, "watchdog restarted the chips: %s", g_state.wd_last);
    return true;
}

static void emergency(SysStatus status, const char *why)
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    // First fault owns the record and power cut; prevents a concurrent tuner
    // failure from overwriting the monitor's original reason (or vice versa).
    if (s_emergency_active.exchange(true)) return;
    if (s_critical_latched.exchange(true)) { s_emergency_active = false; return; }
    s_runtime_fault_recorded = true;
#endif
    // whatever else was pending belongs to the power-up being cut now
    g_state.chip_stall = 0;
    g_state.no_hash = false;
    ESP_LOGE(TAG, "EMERGENCY: %s", why);
    Settings &cfg = settings::get();
    if (cfg.manual_valid_freq) {
        // A previous high-clock approval cannot survive an actual hardware
        // fault: next attempt must validate the selected clock again.
        cfg.manual_valid_freq = cfg.manual_valid_mv = cfg.manual_valid_cap = 0;
        cfg.manual_base_proof = 0;
        settings::save_later();
    }
    if (s_note.magic != EMERGENCY_NOTE_MAGIC) s_note.count = 0;
    s_note.count++;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    snprintf(s_note.text, sizeof(s_note.text), "%s | chip %.1fC, VR %.1fC, %.1fW, %.2fV in, %.1fA out, %.3fV last telemetry, %uMHz @ %umV cmd, trial %uMHz/%umV, up %lus",
             why, g_state.chip_temp_max, g_state.vr_temp, g_state.pin, g_state.vin, g_state.iout, g_state.vout,
             board::freq_mhz(), board::core_mv(), g_state.tuner.trial_freq, g_state.tuner.trial_mv,
             (unsigned long) g_state.uptime_s);
#else
    snprintf(s_note.text, sizeof(s_note.text), "%s | chip %.1fC, VR %.1fC, %.1f W, %.2f V in, %u MHz @ %u mV, up %lus",
             why, g_state.chip_temp_max, g_state.vr_temp, g_state.pin, g_state.vin, board::freq_mhz(), board::core_mv(),
             (unsigned long) g_state.uptime_s);
#endif
    s_note.magic = EMERGENCY_NOTE_MAGIC;
    ESP_LOGE(TAG, "readings: %s", s_note.text);
    miner::pause(true);
    board::shutdown();
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    persist_critical_fault(why, true);
#endif
    reset_manual_live_offsets();
    g_state.status = status;
    snprintf(g_state.fault, sizeof(g_state.fault), "%s", why);
#if !CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    incidents::add(incidents::Fault, "Power cut: %s", why);
#endif
    notify::post(NOTIFY_FAULT, "power cut: %s (chip %.0f C, VR %.0f C, %.0f W)", why, g_state.chip_temp_max,
                 g_state.vr_temp, g_state.pin);
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    s_emergency_active = false;
#endif
}

static bool s_start_paused = false;

static void monitor_task(void *)
{
    FanPI asic_pi, vr_pi;
    int tick = 0;
    int fault_retries = 0;
    int healthy_s = 0;        // mining without a fault since the last retry
    bool input_fault = false; // the last fault was the regulator's input (a supply dip)
    int slow_wait = 0;
    int overheat_retries = 0, recovery_wait = 0;
    int sensor_bad = 0;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    int power_bad = 0;
    int air_bad = 0;
    int electrical_age = 0;
#endif
    int crit_chip = 0, crit_vr = 0, crit_power = 0;
    int powered_s = 0, vout_low = 0;
    int stall[2] = {0, 0};
    int kick[2] = {0, 0};            // seconds left at 100% for this fan
    bool kicked[2] = {false, false}; // this stop already had its kick
    float fan_floor[2] = {0, 0};     // raised after a kick brought the fan back
    bool was_powered = false;
    bool price_paused = s_start_paused;  // chips off on purpose: price limit, or the Bitair's panel
    int resume_fails = 0, resume_wait = 0;
    char why[64];

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        g_state.uptime_s++;
        // The fault retries are for this fault, not for the miner's life: after an
        // hour of normal mining the budget is full again. Without this, a 12 V dip
        // days later (a BS-1 in the field) found it spent and left the miner off.
        if (g_state.status == SysStatus::Mining) {
            input_fault = false;
            if (++healthy_s >= 3600 && fault_retries) {
                fault_retries = 0;
                ESP_LOGI(TAG, "an hour without faults: the fault retries are available again");
            }
        } else {
            healthy_s = 0;
        }
        // flash writes asked for by the tasks that run on PSRAM stacks
        settings::flush();
        swarm::flush();
        incidents::flush();
        g_state.quiet = quiet::active();
        board::read_telemetry();
        psu::tick();
        s_telemetry_generation.fetch_add(1, std::memory_order_release);
        ota_guard::tick();
        energy::tick();
        if (g_state.uptime_s % 60 == 0) {
            dust::tick_minute();
            report::tick_minute();
            health::tick_minute();
        }
        Settings &cfg = settings::get();
        const board::Limits &lim = board::limits();
        bool sensors_ok = g_state.temp_ok && g_state.vr_temp_ok;

        // A header counts as connected once its fan has been seen spinning; an
        // empty header reads 0 rpm and must not trip the stall check.
        for (int i = 0; i < 2; i++) {
            if (g_state.fan_rpm[i] >= FAN_STALL_RPM && !g_state.fan_present[i]) {
                g_state.fan_present[i] = true;
                ESP_LOGI(TAG, "fan %d connected (%u rpm)", i + 1, g_state.fan_rpm[i]);
            }
        }
        if (g_state.uptime_s == 60) {
            for (int i = 0; i < 2; i++)
                if (!g_state.fan_present[i]) ESP_LOGW(TAG, "fan header %d: nothing connected (0 rpm since boot)", i + 1);
        }

        if (!board::is_powered()) powered_s = vout_low = 0, was_powered = false;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
        if (!board::is_powered()) electrical_age = power_bad = air_bad = 0;
#endif
        if (board::is_powered()) {
            if (!was_powered) kick[0] = kick[1] = FAN_START_KICK_S;  // start from a firm spin
            was_powered = true;
            // a lost sensor reads as -1 here, which the PI treats as "full fan"
            float a = asic_pi.update(g_state.temp_ok ? g_state.chip_temp_max : -1, cfg.fan_target_c,
                                     fmaxf(cfg.fan_min_pct, fan_floor[0]));
            float v = vr_pi.update(g_state.vr_temp_ok ? g_state.vr_temp : -1, VR_FAN_TARGET_C,
                                   fmaxf(cfg.fan_min_pct, fan_floor[1]));
#if AF_HEX_FAMILY
            // both Hex fans blow across chips and regulator alike
            float duty[2] = {v > a ? v : a, v > a ? v : a};
#else
            float duty[2] = {a, v > a ? v : a};  // header 1: ASIC fan, header 2: VR fan
#endif
            // manual headers hold their duty, except when the miner needs the air:
            // lost sensors and the last few degrees before a ceiling always mean 100 %
            for (int i = 0; i < 2; i++)
                if (cfg.fan_mode[i] == 1) duty[i] = sensors_ok ? cfg.fan_manual[i] : 100;
            // quiet hours cap the fans; the boosts below still win near a ceiling
#if !CONFIG_AF_BOARD_NERDOCTAXEGAMMA
            if (g_state.quiet)
                for (int i = 0; i < 2; i++)
                    if (duty[i] > quiet::fan_cap_pct()) duty[i] = quiet::fan_cap_pct();
#endif
            if (g_state.chip_temp_max >= CONFIG_AF_MAX_CHIP_TEMP - FAN_BOOST_MARGIN_C) duty[0] = duty[1] = 100;
            if (g_state.vr_temp >= lim.vr_ceil_c - FAN_BOOST_MARGIN_C) duty[1] = 100;
            // Bitair: the fan the purifier panel asked for is the least it gets
            float panel = purifier::fan_floor_pct();
            for (int i = 0; i < 2; i++) {
                if (kick[i] > 0 || g_state.uptime_s < g_state.fan_test_until) duty[i] = 100;
                if (duty[i] < panel) duty[i] = panel;
                fan::set_pct(i, duty[i]);
                g_state.fan_duty[i] = (uint8_t) duty[i];
            }
            g_state.fan_pct = (uint8_t) duty[0];

            // ---- hard limits: these cut power, no questions asked ----
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
            const bool telemetry_ok = isfinite(g_state.pin) && g_state.pin > 0 &&
                isfinite(g_state.vin) && g_state.vin > 0 &&
                isfinite(g_state.iin) && g_state.iin > 0 &&
                isfinite(g_state.iout) && g_state.iout > 0 &&
                isfinite(g_state.vout) && g_state.vout > 0;
            // ASIC initialization can briefly report zero current before hashing.
            power_bad = ++electrical_age <= VOUT_SETTLE_S || telemetry_ok ? 0 : power_bad + 1;
            if (psu::state().level == psu::Level::Bad) {
                emergency(SysStatus::Fault, "PSU sag exceeded permitted range");
                continue;
            }
            air_bad = commissioning::is_air() &&
                (g_state.fan_rpm[0] < FAN_STALL_RPM || g_state.fan_rpm[1] < FAN_STALL_RPM) ? air_bad + 1 : 0;
            bool above_gate = board::freq_mhz() > gates::max_freq() || board::core_mv() > gates::max_mv();
            for (int i = 0; i < AF_NUM_ASICS; ++i)
                if ((int)board::freq_mhz() + asic::chip_offset(i) > gates::max_freq()) above_gate = true;
            if (above_gate && electrical_age > VOUT_SETTLE_S) {
                emergency(SysStatus::Fault, "Live clock or voltage exceeds current limit");
                continue;
            }
            if (power_bad >= SENSOR_LOSS_S || air_bad >= SENSOR_LOSS_S) {
                emergency(SysStatus::Fault, power_bad >= SENSOR_LOSS_S ? "Electrical telemetry invalid" : "Required air fan stopped");
                continue;
            }
#endif
            if (g_state.chip_stall) {
                // 1-based, like the ASIC numbers on the screen and in the web UI
                const uint8_t event = g_state.chip_stall;
                snprintf(why, sizeof(why), (event & 0x80)
                    ? "ASIC %u sustained anomalous hashrate telemetry"
                    : "ASIC %u sustained abnormally low hashrate", (unsigned)(event & 0x7f));
                g_state.chip_stall = 0;
                emergency(SysStatus::Fault, why);
                continue;
            }
            if (g_state.no_hash) {
                g_state.no_hash = false;
                emergency(SysStatus::Fault, "No chip is hashing");
                continue;
            }
            if (g_state.no_results) {
                g_state.no_results = false;
                if (!restart_chain()) continue;
            }
            float set_v = board::core_mv() / 1000.0f;
            // a failed read is NAN and doesn't count either way (a busy bus is not a lost rail)
            if (!isnan(g_state.vout))
                vout_low = ++powered_s > VOUT_SETTLE_S && set_v > 0 && g_state.vout < 0.5f * set_v ? vout_low + 1 : 0;
            if (vout_low >= VOUT_LOST_S) {
                snprintf(why, sizeof(why), "Core voltage lost (%.2f V of %.2f V)", g_state.vout, set_v);
                board::log_regulator(why);  // before the cut-off clears what it says
                vout_low = 0;
                emergency(SysStatus::Fault, why);
                continue;
            }
            fan::check();  // re-applies the fan setup if the controller lost it
            // With one temperature sensor, a dead fan over the far chips would only
            // show up once they were already too hot.
            int stalled = -1;
            for (int i = 0; i < 2; i++) {
                bool slow = g_state.fan_present[i] && duty[i] >= FAN_STALL_MIN_DUTY && g_state.fan_rpm[i] < FAN_STALL_RPM;
                if (kick[i] > 0) {
                    kick[i]--;
                    if (kicked[i] && !slow) {
                        // the kick brought it back: it was stopping at its floor, so raise that
                        fan_floor[i] = fminf(fmaxf(fan_floor[i], (float) cfg.fan_min_pct) + FAN_FLOOR_STEP, FAN_FLOOR_MAX);
                        ESP_LOGW(TAG, "fan %d turns again after a kick (%u rpm): its floor is %.0f%% until the next boot", i + 1,
                                 g_state.fan_rpm[i], fan_floor[i]);
                        kicked[i] = false;
                        kick[i] = 0;
                    }
                    stall[i] = 0;
                    continue;
                }
                if (slow && !kicked[i]) {
                    ESP_LOGW(TAG, "fan %d reads %u rpm at %.0f%%: 100%% for %d s before calling it stalled", i + 1,
                             g_state.fan_rpm[i], duty[i], FAN_KICK_S);
                    kick[i] = FAN_KICK_S;
                    kicked[i] = true;
                    stall[i] = 0;
                    continue;
                }
                if (!slow) kicked[i] = false;  // turning normally: the next stop gets its own kick
                stall[i] = slow ? stall[i] + 1 : 0;
                if (stall[i] >= FAN_STALL_S) stalled = i;
            }
            if (stalled >= 0) {
                snprintf(why, sizeof(why), "Fan %d stalled (%u rpm at %.0f%%)", stalled + 1, g_state.fan_rpm[stalled],
                         duty[stalled]);
                stall[0] = stall[1] = 0;
                emergency(SysStatus::Fault, why);  // shutdown also runs both fans at 100%
                continue;
            }
            sensor_bad = sensors_ok ? 0 : sensor_bad + 1;
            if (sensor_bad >= SENSOR_LOSS_S) {
                snprintf(why, sizeof(why), "%s temperature sensor not responding", g_state.temp_ok ? "VR" : "Chip");
                emergency(SysStatus::Fault, why);
                continue;
            }
            crit_chip = g_state.chip_temp_max >= CONFIG_AF_CRIT_CHIP_TEMP ? crit_chip + 1 : 0;
            crit_vr = g_state.vr_temp >= lim.vr_crit_c ? crit_vr + 1 : 0;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
            const float hard_power = cfg.power_cap_w > 0 ? fminf(cfg.power_cap_w, lim.max_power_w) : lim.max_power_w;
            crit_power = g_state.pin > hard_power ? crit_power + 1 : 0;
#else
            crit_power = g_state.pin > lim.max_power_w * 1.15f ? crit_power + 1 : 0;
#endif
            if (crit_chip >= CRIT_CONFIRM_S) {
                snprintf(why, sizeof(why), "Chip %.0fC >= %dC", g_state.chip_temp_max, CONFIG_AF_CRIT_CHIP_TEMP);
                crit_chip = crit_vr = crit_power = 0;
                emergency(SysStatus::Overheat, why);
                continue;
            }
            if (crit_vr >= CRIT_CONFIRM_S) {
                snprintf(why, sizeof(why), "VR %.0fC >= %.0fC", g_state.vr_temp, lim.vr_crit_c);
                crit_chip = crit_vr = crit_power = 0;
                emergency(SysStatus::Overheat, why);
                continue;
            }
            if (crit_power >= CRIT_CONFIRM_S) {
                snprintf(why, sizeof(why), "Power %.0fW over limit", g_state.pin);
                crit_chip = crit_vr = crit_power = 0;
                emergency(SysStatus::Fault, why);
                continue;
            }
            if (++tick % 5 == 0) {
                board::Error e = board::check_faults();
                if (e != board::Error::None) {
                    emergency(SysStatus::Fault, board::error_text(e));
                    input_fault = e == board::Error::PsuFault;
                    continue;
                }
            }
            if ((price::want_pause() || purifier::want_off() || solar::want_pause()) && g_state.status != SysStatus::Overheat &&
                g_state.status != SysStatus::Fault) {
                if (purifier::want_off()) ESP_LOGW(TAG, "purifier %s: chips off until it's switched on", purifier::mode_name());
                else if (price::want_pause()) ESP_LOGW(TAG, "electricity price above the limit: chips off until it drops");
                else ESP_LOGW(TAG, "not enough solar surplus: chips off until there is");
                if (!solar::want_pause() || price::want_pause() || purifier::want_off())  // solar logs its own
                    incidents::add(incidents::Pause, "%s", purifier::want_off() ? "Chips off: purifier switched off" : "Chips off: electricity price above the limit");
                price_paused = true;
                miner::pause(true);
                board::shutdown();
                reset_manual_live_offsets();
                g_state.status = SysStatus::Paused;
                continue;
            }
            if (g_state.status != SysStatus::Overheat && g_state.status != SysStatus::Fault) {
                if (wifi::in_setup_mode()) g_state.status = SysStatus::SetupAP;
                else if (!wifi::connected()) g_state.status = SysStatus::Connecting;
                else g_state.status = g_state.pool_connected ? SysStatus::Mining : SysStatus::Connecting;
            }
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
        } else if (s_critical_latched) {
            // Persistent lock: no automatic retry, even after reboot.
            fan::set_pct(0, 100);
            fan::set_pct(1, 100);
            g_state.fan_duty[0] = g_state.fan_duty[1] = g_state.fan_pct = 100;
            g_state.status = SysStatus::Fault;
            if (!g_state.fault[0]) snprintf(g_state.fault, sizeof(g_state.fault), "Safety lock: inspection/service required");
#endif
        } else if (price_paused) {
            // chips off: only the cooling down needs air (shutdown left the fans at 100 %),
            // except on a Bitair whose panel can't be read, which gets full air
            float d = g_state.chip_temp_max > 45 || g_state.vr_temp > 50 ? 40 : 0;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
            // Never stop cooling headers during an automation pause (liquid hardware may use them).
            d = 100;
#endif
            if (purifier::mode() == purifier::Mode::Unknown && purifier::want_off()) d = purifier::fan_floor_pct();
            for (int i = 0; i < 2; i++) {
                fan::set_pct(i, d);
                g_state.fan_duty[i] = (uint8_t) d;
            }
            g_state.fan_pct = (uint8_t) d;
            g_state.status = wifi::in_setup_mode() ? SysStatus::SetupAP : SysStatus::Paused;
            if (resume_wait > 0) {
                resume_wait--;
            } else if (!price::want_pause() && !purifier::want_off() && !solar::want_pause() && commissioning::approved()) {
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                // Restart from factory-or-lower with no stale auto lock/offsets.
                cfg.tuned_freq = cfg.tuned_mv = 0;
                int8_t zero[AF_NUM_ASICS] = {};
                asic::set_chip_offsets(zero, false);
                settings::save_later();
#endif
                const uint16_t selected = cfg.autotune && cfg.tuned_freq ? cfg.tuned_freq : cfg.freq_mhz;
                uint16_t f = restart_ceiling(selected, !cfg.autotune);
                uint16_t mv = cfg.autotune && cfg.tuned_mv ? cfg.tuned_mv : cfg.core_mv;
                // Do not resume above stock voltage in manual mode, even if the
                // board cached a nonzero frequency across shutdown.
                if ((!cfg.autotune || !cfg.tuned_freq) && mv > commissioning::safe_start_mv())
                    mv = commissioning::safe_start_mv();
                ESP_LOGI(TAG, "%s: powering up at %u MHz", purifier::mode_name()[0] ? "purifier on" : "electricity price back under the limit", f);
                board::Error e = board::power_up(f, mv);
                snprintf(g_state.fault, sizeof(g_state.fault), "%s", e == board::Error::None ? "" : board::error_text(e));
                if (e == board::Error::None) {
                    price_paused = false;
                    resume_fails = 0;
                    g_state.status = SysStatus::Connecting;
                    miner::pause(false);
                } else if (++resume_fails < MAX_RESUME_TRIES) {
                    ESP_LOGW(TAG, "power-up after the price pause failed (%d/%d), again in %d s", resume_fails,
                             MAX_RESUME_TRIES, RESUME_WAIT_S);
                    resume_wait = RESUME_WAIT_S;
                } else {
                    // the fault retries take it from here, with their own budget: the
                    // ones used earlier in a long uptime must not leave it off for good
                    price_paused = false;
                    resume_fails = 0;
                    fault_retries = 0;
                    g_state.status = SysStatus::Fault;
                }
            }
        } else if (g_state.status == SysStatus::Overheat && overheat_retries < MAX_OVERHEAT_RETRIES) {
            fan::set_pct(0, 100);
            fan::set_pct(1, 100);
            // wait until well below the trip point, then restart lower
            if (sensors_ok && g_state.chip_temp_max < CONFIG_AF_CRIT_CHIP_TEMP - COOLDOWN_HYST_C &&
                g_state.vr_temp < lim.vr_crit_c - COOLDOWN_HYST_C && ++recovery_wait >= RECOVERY_WAIT_S) {
                recovery_wait = 0;
                overheat_retries++;
                const uint16_t selected = cfg.autotune && cfg.tuned_freq ? cfg.tuned_freq : cfg.freq_mhz;
                uint16_t f = recovery_clock(selected, !cfg.autotune);
                uint16_t mv = cfg.autotune && cfg.tuned_mv ? cfg.tuned_mv : cfg.core_mv;
                if (!cfg.autotune && mv > commissioning::safe_start_mv()) mv = commissioning::safe_start_mv();
                ESP_LOGW(TAG, "cooled down, restarting at %u MHz (%d/%d)", f, overheat_retries, MAX_OVERHEAT_RETRIES);
                if (board::power_up(f, mv) == board::Error::None) {
                    tuner::hold(f);  // manual mode would otherwise go straight back up
                    // Persist a successful safer point in the active mode.
                    // A reboot must not remove the recovery cap.
                    if (cfg.autotune && cfg.tuned_freq) {
                        cfg.tuned_freq = f;
                        cfg.tuned_mv = mv;
                    } else {
                        // A power-up is not stability validation. Keep an
                        // unlocked automatic search unlocked for the tuner.
                        cfg.freq_mhz = f;
                        cfg.core_mv = mv;
                    }
                    settings::save();
                    g_state.status = SysStatus::Mining;
                    g_state.fault[0] = 0;
                    miner::pause(false);
                }
            }
        } else if (g_state.status == SysStatus::Fault &&
                   (fault_retries < MAX_FAULT_RETRIES || (input_fault && ++slow_wait >= SLOW_RETRY_S))) {
            // An input fault is the supply, not the miner: a dip passes. After the
            // quick retries it keeps trying every SLOW_RETRY_S; other faults stay off.
            static int wait = 0;
            if (fault_retries >= MAX_FAULT_RETRIES || ++wait >= 30) {
                wait = 0;
                slow_wait = 0;
                if (fault_retries < MAX_FAULT_RETRIES) fault_retries++;
                else ESP_LOGW(TAG, "input fault: trying again (every %d min)", SLOW_RETRY_S / 60);
                ESP_LOGW(TAG, "retrying after fault (%d/%d)", fault_retries, MAX_FAULT_RETRIES);
                const uint16_t selected = cfg.autotune && cfg.tuned_freq ? cfg.tuned_freq : cfg.freq_mhz;
                uint16_t mv = cfg.autotune && cfg.tuned_mv ? cfg.tuned_mv : cfg.core_mv;
                if (!cfg.autotune && mv > commissioning::safe_start_mv()) mv = commissioning::safe_start_mv();
                uint16_t lower = recovery_clock(selected, !cfg.autotune);
                // The saved point itself may be what fails (#89: 0 chips at 450 MHz /
                // 1.2 V on a Naja Duo, on every boot). From the second retry on, use
                // the board's stock point, and keep it, so a restart comes up too.
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                const bool stock = fault_retries >= 2;
#else
                // (not after a supply dip: the saved point had nothing to do with it)
                const bool stock = !input_fault && fault_retries >= 2 && (lower != AF_STOCK_FREQ_MHZ || mv != AF_STOCK_MV);
#endif
                if (stock) {
                    // The stock fallback is a CEILING, never an upward jump when
                    // the last working configuration was already below stock.
                    if (lower > commissioning::safe_start_freq())
                        lower = board::clamp_freq(commissioning::safe_start_freq());
                    if (mv > commissioning::safe_start_mv()) mv = commissioning::safe_start_mv();
                    ESP_LOGW(TAG, "falling back at/below stock: %u MHz / %u mV", lower, mv);
                }
                if (board::power_up(lower, mv) == board::Error::None) {
                    tuner::hold(lower);
                    // Persist the successful recovery point for the ACTIVE mode;
                    // do not erase an automatic profile during a manual fault.
                    if (cfg.autotune && cfg.tuned_freq) {
                        cfg.tuned_freq = lower;
                        cfg.tuned_mv = mv;
                    } else {
                        // Never save an automatic lock that wasn't measured.
                        cfg.freq_mhz = lower;
                        cfg.core_mv = mv;
                    }
                    settings::save();
                    g_state.status = SysStatus::Mining;
                    g_state.fault[0] = 0;
                    incidents::add(incidents::Fault, "Back up at %u MHz / %u mV after the fault", lower, mv);
                    miner::pause(false);
                }
            }
        }
    }
}

namespace board {
// boards without a regulator that reports its own status
__attribute__((weak)) void log_regulator(const char *) {}
}

#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
static void persist_critical_fault(const char *why, bool snapshot)
{
    s_critical_latched = true;
    if (s_safety_mutex) xSemaphoreTake(s_safety_mutex, portMAX_DELAY);
    esp_err_t e = write_safety_state(1, why, snapshot);
    s_reset_pending = false;
    if (e != ESP_OK) ESP_LOGE(TAG, "Safety lock persistence FAILED (%s); keep hardware disconnected", esp_err_to_name(e));
    Settings &cfg = settings::get();
    cfg.overclock = false;
    cfg.oc_warning_rev = 0;
    cfg.autotune = false;
    cfg.freq_mhz = commissioning::safe_start_freq();
    cfg.core_mv = commissioning::safe_start_mv();
    cfg.tuned_freq = cfg.tuned_mv = 0;
    cfg.manual_valid_freq = cfg.manual_valid_mv = cfg.manual_valid_cap = 0;
    cfg.manual_base_proof = 0;
    cfg.manual_profile_freq = cfg.manual_profile_mv = cfg.manual_profile_cap = 0;
    cfg.chip_tune = cfg.manual_chip_tune = false;
    settings::save_later();
    g_state.status = SysStatus::Fault;
    snprintf(g_state.fault, sizeof(g_state.fault), "%s", why);
    ESP_LOGE(TAG, "Safety lock: %s; inspection/service required", why);
    // The lock is already committed; history must not delay the power cut.
    incidents::add(incidents::Fault, "%s", why);
    if (snapshot) incidents::add(incidents::Fault, "%uMHz/%umV trial; see lastEmergency", g_state.tuner.trial_freq, g_state.tuner.trial_mv);
    incidents::save_now();
    if (s_safety_mutex) xSemaphoreGive(s_safety_mutex);
}
#endif

namespace monitor {
uint32_t telemetry_generation() { return s_telemetry_generation.load(std::memory_order_acquire); }
void load_fault_latch()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    // Dedicated namespace, not transferable in a settings backup. A missing key
    // is first installation; initialize it and commit before arming.
    s_safety_mutex = xSemaphoreCreateMutex();
    if (!s_safety_mutex) {
        snprintf(g_state.fault, sizeof(g_state.fault), "Safety storage lock unavailable");
        ESP_LOGE(TAG, "Safety mutex allocation failed; ASIC power inhibited");
        return; // fail closed
    }
    nvs_handle_t h;
    esp_err_t e = nvs_open("af_safety", NVS_READWRITE, &h);
    uint8_t locked = 1;
    if (e == ESP_OK) {
        if (s_note.magic != EMERGENCY_NOTE_MAGIC) {
            size_t len = sizeof(s_note);
            if (nvs_get_blob(h, "last_event", &s_note, &len) != ESP_OK ||
                len != sizeof(s_note) || s_note.magic != EMERGENCY_NOTE_MAGIC) s_note.magic = 0;
            else s_note.text[sizeof(s_note.text) - 1] = 0;
        }
        e = nvs_get_u8(h, "critical", &locked);
        if (e == ESP_ERR_NVS_NOT_FOUND) {
            locked = 0;
            e = nvs_set_u8(h, "critical", locked);
            if (e == ESP_OK) e = nvs_commit(h);
        }
        if (e == ESP_OK && locked != 0) {
            size_t len = sizeof(g_state.fault);
            if (nvs_get_str(h, "reason", g_state.fault, &len) != ESP_OK)
                g_state.fault[0] = 0;
        }
        if (e == ESP_OK && locked == 2) {
            const bool cap_ok = nvs_get_u16(h, "reset_cap", &s_reset_cap) == ESP_OK;
            locked = 1;
            e = nvs_set_u8(h, "critical", locked);
            if (e == ESP_OK) e = nvs_commit(h);
            s_reset_pending = e == ESP_OK && cap_ok;
        }
        nvs_close(h);
    }
    s_critical_latched = e != ESP_OK || locked != 0;
    if (s_critical_latched) {
        if (e != ESP_OK) {
            snprintf(g_state.fault, sizeof(g_state.fault), "Safety storage unreadable; ASIC power inhibited");
            ESP_LOGE(TAG, "Safety storage unreadable (%s); ASIC power inhibited", esp_err_to_name(e));
        } else {
            ESP_LOGE(TAG, "Stored safety lock: ASIC power inhibited (%s)", g_state.fault);
        }
    }
#endif
}
bool critical_latched()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    return s_critical_latched.load();
#else
    return false;
#endif
}
bool fault_reset_in_progress()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    return s_reset_pending.load();
#else
    return false;
#endif
}
bool request_fault_reset(uint16_t cap_w)
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (!s_safety_mutex || !critical_latched() || board::is_powered() ||
        !commissioning::approved() || !board::regulator_detect_ok() ||
        !cap_w || cap_w > board::limits().max_power_w) return false;
    xSemaphoreTake(s_safety_mutex, portMAX_DELAY);
    bool ok = false;
    if (!s_reset_pending && !s_emergency_active && s_critical_latched && (g_state.status == SysStatus::Fault || g_state.status == SysStatus::Overheat)) {
        nvs_handle_t h;
        esp_err_t e = nvs_open("af_safety", NVS_READWRITE, &h);
        if (e == ESP_OK) {
            uint8_t old = 0;
            e = nvs_get_u8(h, "critical", &old);
            if (e == ESP_OK && old == 1) {
                e = nvs_set_u16(h, "reset_cap", cap_w);
                if (e == ESP_OK) e = nvs_commit(h);
                if (e == ESP_OK) e = nvs_set_u8(h, "critical", 2);
                if (e == ESP_OK) e = nvs_commit(h);
                ok = e == ESP_OK;
                if (!ok) { // best effort: cancel a partly written reset request
                    nvs_set_u8(h, "critical", 1);
                    nvs_commit(h);
                }
            }
            nvs_close(h);
        }
        if (ok) s_reset_pending = true;
    }
    xSemaphoreGive(s_safety_mutex);
    return ok;
#else
    (void)cap_w;
    return false;
#endif
}
bool prepare_fault_reset(bool hardware_ok)
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (!s_reset_pending) return false;
    const uint16_t f = commissioning::safe_start_freq(), mv = commissioning::safe_start_mv();
    if (!hardware_ok || !commissioning::approved() || !board::regulator_detect_ok() ||
        !s_reset_cap || s_reset_cap > board::limits().max_power_w ||
        f != board::clamp_freq(f) || mv != board::clamp_mv(mv) ||
        !settings::save_fault_reset_stock(f, mv, s_reset_cap)) {
        record_critical_fault("Factory reset refused: hardware or settings check failed");
        return false;
    }
    // Only this boot may try factory startup. The persisted lock is still 1.
    s_critical_latched = false;
    ESP_LOGW(TAG, "Operator fault reset: one factory startup at %u MHz / %u mV", f, mv);
    return true;
#else
    (void)hardware_ok;
    return false;
#endif
}
bool finish_fault_reset(bool startup_ok)
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (!s_safety_mutex) return false;
    xSemaphoreTake(s_safety_mutex, portMAX_DELAY);
    bool ok = startup_ok && s_reset_pending && !s_critical_latched && board::is_powered();
    if (ok) ok = write_safety_state(0) == ESP_OK;
    // A concurrent monitor cut sets the RAM latch before shutting down. Never
    // leave its lock cleared by the startup completion write.
    if (s_critical_latched) ok = false;
    if (!ok) {
        s_critical_latched = true;
        if (write_safety_state(1) != ESP_OK)
            ESP_LOGE(TAG, "Cannot confirm persistent reset failure; disconnect hardware");
    }
    s_reset_pending = false;
    xSemaphoreGive(s_safety_mutex);
    return ok;
#else
    (void)startup_ok;
    return false;
#endif
}
void record_critical_fault(const char *why)
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (!s_runtime_fault_recorded) persist_critical_fault(why, false);
#else
    (void)why;
#endif
}
void tuning_fault(const char *why)
{
    emergency(SysStatus::Fault, why);
}
const char *last_emergency() { return s_note.magic == EMERGENCY_NOTE_MAGIC ? s_note.text : ""; }
uint32_t emergency_count() { return s_note.magic == EMERGENCY_NOTE_MAGIC ? s_note.count : 0; }
void start_paused() { s_start_paused = true; }
void start() { xTaskCreate(monitor_task, "monitor", 4096, NULL, 15, NULL); }
}
