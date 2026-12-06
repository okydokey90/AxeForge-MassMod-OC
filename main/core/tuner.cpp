#include "tuner.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "asic/bm13xx.h"
#include "core/board.h"
#include "core/commissioning.h"
#include "core/gates.h"
#include "core/monitor.h"
#include "core/quiet.h"
#include "core/throttle.h"
#include "core/settings.h"
#include "core/state.h"
#include "mining/miner.h"
#include "net/solar.h"

static const char *TAG = "tuner";

#define FREQ_STEP 12            // MHz per climb step (ramped in 6.25 MHz PLL steps)
#define MV_STEP 10              // mV per voltage bump
#define MAX_MV_BUMPS 4          // voltage bumps allowed at one frequency before giving up
#define WARMUP_S 120            // let temps settle after a change
#define WINDOW_S 300            // measurement window
#define WATCH_WINDOW_S 600      // rolling check once locked
#define MAX_ERR_PCT 1.0f        // hw error rate that still counts as stable
#define WATCH_MAX_ERR_PCT 2.0f
#define WORST_CHIP_PCT 2.0f     // any one chip, while climbing
#define WATCH_WORST_CHIP_PCT 3.0f  // any one chip, once locked (chips without a sensor drift first)
#define MIN_EFFICIENCY 0.92f    // measured / theoretical hashrate
#define THERMAL_MARGIN_C 2.0f   // stop climbing this close to the ceiling
#define TRIM_MARGIN_MV 10       // added back after voltage trim
#define CHIP_STEP 12            // MHz per per-chip raise
#define CHIP_MAX_MHZ 48         // no chip more than this above the chain clock
#define WEAK_PEER_RATIO 0.96f    // trial a chip >4% below similarly-clocked peers
#define EFF_WORSE_STEPS 2       // efficiency goal: stop climbing after this many worse steps
#define EFF_MARGIN 0.01f        // a J/TH difference smaller than this is window noise, not a trend

enum Goal : uint8_t { GOAL_HASHRATE = 0, GOAL_POWER_CAP = 1, GOAL_EFFICIENCY = 2 };

enum class Verdict { Stable, Errors, Thermal, Power, Aborted };

struct Result {
    Verdict verdict;
    float ghs, err, worst_chip, tmax, vrmax, pmax, pavg;
    float chip_w;  // average regulator output power: what the chips draw, without the fans
};

// The highest readings of this search and what ended its climb, for the headroom
// readout on the Tuning page (a lock restored at boot has neither). Power counts only
// from stable windows, so a failing step past the lock doesn't widen the proposed
// envelope; temperatures count from every window, since a thermal wall is one that failed.
static void peaks(const Result &r)
{
    TunerState &t = g_state.tuner;
    if (r.verdict == Verdict::Stable && r.pmax > t.peak_w) t.peak_w = r.pmax;
    if (r.tmax > t.peak_chip_c) t.peak_chip_c = r.tmax;
    if (r.vrmax > t.peak_vr_c) t.peak_vr_c = r.vrmax;
}

// a climb that starts again (aborted, or retried lower) measures from scratch
static void fresh_readout()
{
    TunerState &t = g_state.tuner;
    t.wall = TunerWall::None;
    t.wall_freq = t.wall_mv = 0;
    t.wall_watch = false;
    t.peak_w = t.peak_chip_c = t.peak_vr_c = 0;
}

static void wall(TunerWall w, uint16_t f, uint16_t mv, bool watch = false)
{
    g_state.tuner.wall = w;
    g_state.tuner.wall_watch = watch;
    g_state.tuner.wall_freq = f;
    g_state.tuner.wall_mv = mv;
}

static TunerWall verdict_wall(Verdict v)
{
    switch (v) {
    case Verdict::Thermal: return TunerWall::Thermal;
    case Verdict::Power: return TunerWall::Power;
    default: return TunerWall::Errors;
    }
}

static volatile bool s_restart = false;
static volatile uint16_t s_hold = 0;  // clock cap after a fault retry, 0 = none

// The clock actually run for a requested one, after any fault hold. Everything the
// tuner records goes through this, so it never saves a point it didn't measure.
static uint16_t held(uint16_t f)
{
    uint16_t h = s_hold;
    return h && f > h ? h : f;
}

static const char *verdict_text(Verdict v)
{
    switch (v) {
    case Verdict::Stable: return "stable";
    case Verdict::Errors: return "hw errors";
    case Verdict::Thermal: return "thermal limit";
    case Verdict::Power: return "power limit";
    case Verdict::Aborted: return "aborted";
    }
    return "?";
}

static void note(const char *fmt, float a = 0, float b = 0)
{
    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), fmt, a, b);
    ESP_LOGI(TAG, "%s", g_state.tuner.note);
}

static bool should_abort(bool manual = false)
{
    const Settings &cfg = settings::get();
    // A disconnected pool supplies no work: never treat its low hashrate as
    // an ASIC failure or save a lower automatic lock because of it.
    return s_restart || monitor::critical_latched() || !board::is_powered() || !g_state.pool_connected ||
           throttle::pct() < 100 || solar::want_pause() ||
           (manual ? cfg.autotune : !cfg.autotune);
}

// The input power the tuner may use: the board's limit, or the user's cap below it.
static float power_ceiling()
{
    const Settings &cfg = settings::get();
    float lim = gates::max_power();
    if (cfg.power_cap_w > 0 && cfg.power_cap_w < lim)
       return cfg.power_cap_w;
    return lim;
}

// From the chips' own power where the regulator reports it: input power also
// carries the fans, whose speed changes between steps more than one clock step does.
static float joules_per_th(const Result &r)
{
    float w = r.chip_w > 0 ? r.chip_w : r.pavg;
    return r.ghs > 0 ? w / (r.ghs / 1000.0f) : 1e9f;
}

// Apply trial offsets only to the ASICs. A trial is not a saved/validated profile.
static void tuning_fault(const char *why);
static bool apply_live_offsets(const int8_t *off)
{
    if (monitor::critical_latched()) return false;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (!board::is_powered()) return false;
    bool raises = false;
    for (int i = 0; i < AF_NUM_ASICS; ++i) raises |= off[i] > asic::chip_offset(i);
    if (raises && !board::verify_core_voltage()) {
        tuning_fault("Core readback failed before per-chip increase");
        return false;
    }
    if (!board::set_live_chip_offsets(off)) {
#else
    if (!asic::set_chip_offsets(off, board::is_powered())) {
#endif
        tuning_fault("ASIC clock command could not be queued");
        return false;
    }
    g_state.expected_ghs =
        (board::freq_mhz() * g_state.chips_detected + asic::offset_total()) *
        (float) asic::SMALL_CORES / 1000.0f;
    return true;
}

// Hand a failed manual operating point to the independent fault monitor.
// A bare board::shutdown() would otherwise leave the board off with status Mining.
static void tuning_fault(const char *why)
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    monitor::tuning_fault(why);
#else
    if (monitor::critical_latched()) return; // preserve the first critical fault
    ESP_LOGE(TAG, "%s", why);
    Settings &cfg = settings::get();
    if (cfg.manual_valid_freq) {
        cfg.manual_valid_freq = cfg.manual_valid_mv = cfg.manual_valid_cap = 0;
        cfg.manual_base_proof = 0;
        settings::save_later();  // let the monitor flush NVS safely
    }
    miner::pause(true);
    board::shutdown();
    g_state.status = SysStatus::Fault;
    snprintf(g_state.fault, sizeof(g_state.fault), "%s", why);
#endif
}

// Commit offsets to the selected profile (caller decides when to save NVS).
static bool set_offsets(const int8_t *off, bool manual = false)
{
    Settings &cfg = settings::get();
    int8_t *saved = manual ? cfg.manual_chip_off : cfg.chip_off;
    if (!apply_live_offsets(off)) return false;
    if (off != saved) memcpy(saved, off, sizeof(cfg.chip_off));
    return true;
}

static bool any_offset()
{
    for (int i = 0; i < AF_NUM_ASICS; i++)
        if (settings::get().chip_off[i]) return true;
    return false;
}

static void clear_offsets()
{
    int8_t zero[AF_NUM_ASICS] = {};
    set_offsets(zero);
}

// Applies a point in a safe order: voltage up before frequency up,
// frequency down before voltage down.
static bool apply(uint16_t freq, uint16_t mv)
{
    freq = board::clamp_freq(held(freq));
    mv = board::clamp_mv(mv);
    g_state.tuner.trial_freq = freq;
    g_state.tuner.trial_mv = mv;
    // Stop on the first failed operation. A voltage increase that failed
    // must never be followed by a requested frequency increase.
    if (!board::is_powered() || monitor::critical_latched()) return false;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (mv > board::core_mv()) {
        if (!board::set_core_mv(mv)) { tuning_fault("Core voltage increase command failed"); return false; }
        ESP_LOGI(TAG, "Confirming measured core voltage before clock transition");
        if (!board::verify_core_voltage()) { tuning_fault("Core voltage increase readback failed"); return false; }
    } else if (freq > board::freq_mhz() && !board::verify_core_voltage()) {
        tuning_fault("Core readback failed before clock increase");
        return false;
    }
    if (monitor::critical_latched() || !board::is_powered()) return false;
    if (freq != board::freq_mhz() && !board::set_freq_mhz(freq)) {
        tuning_fault("ASIC PLL clock transition failed"); return false;
    }
    if (monitor::critical_latched() || !board::is_powered()) return false;
    if (mv < board::core_mv()) {
        if (!board::set_core_mv(mv)) { tuning_fault("Core voltage decrease command failed"); return false; }
        if (!board::verify_core_voltage()) { tuning_fault("Core voltage decrease readback failed"); return false; }
    }
#else
    if (mv > board::core_mv() && !board::set_core_mv(mv)) return false;
    if (freq != board::freq_mhz() && !board::set_freq_mhz(freq)) return false;
    if (mv < board::core_mv() && !board::set_core_mv(mv)) return false;
#endif
    // A concurrent limit change can clamp the operation again at the board.
    // Do not report a different command as the requested operating point.
    return !monitor::critical_latched() && board::is_powered() && board::freq_mhz() == freq && board::core_mv() == mv;
}

struct WindowProgress {
    explicit WindowProgress(uint16_t total) {
        g_state.tuner.progress = 0;
        g_state.tuner.elapsed_s = 0;
        g_state.tuner.window_s = total;
    }
    ~WindowProgress() { g_state.tuner.window_s = 0; g_state.tuner.elapsed_s = 0; }
};

#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
static bool live_base_has_no_offsets()
{
    for (int i = 0; i < AF_NUM_ASICS; ++i) if (asic::chip_offset(i)) return false;
    return true;
}

static uint64_t base_proof(uint16_t f, uint16_t mv)
{
    // Local identity/config fingerprint only, not a portable or cryptographic approval.
    const Settings &c = settings::get();
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&h](uint32_t v) {
        for (int i = 0; i < 4; ++i) { h ^= (uint8_t)(v >> (8*i)); h *= 1099511628211ULL; }
    };
    mix(3); // proof schema/version: older approvals are not accepted
    mix(f); mix(mv); mix(c.power_cap_w); mix((uint8_t)commissioning::cooling());
    mix(c.vr_hz); mix(c.fan_target_c); mix(c.fan_min_pct);
    for (int i = 0; i < 2; ++i) { mix(c.fan_mode[i]); mix(c.fan_manual[i]); }
    for (const char *s = commissioning::signature(); *s; ++s) mix((uint8_t)*s);
    return h ? h : 1;
}

static bool fast_approval(uint16_t f, uint16_t mv)
{
    const Settings &c = settings::get();
    if (!c.manual_base_proof || c.manual_base_proof != base_proof(f, mv) ||
        c.manual_valid_freq != f || c.manual_valid_mv != mv ||
        c.manual_valid_cap != c.power_cap_w || !c.power_cap_w || !gates::active() ||
        c.freq_mhz != f || c.core_mv != mv || !commissioning::approved() ||
        !board::regulator_detect_ok() || s_hold || c.autotune) return false;
    return board::clamp_freq(f) == f && board::clamp_mv(mv) == mv;
}

// A reduced-mode request is a ceiling, never a request to raise a live chip.
static int reduced_clock_ceiling(int normal, unsigned pct, int base, const int8_t *offsets, int stock)
{
    int limit = normal * (int)pct / 100;
    if (limit > stock) limit = stock;
    if (limit > base) limit = base;
    for (int i = 0; i < AF_NUM_ASICS; ++i)
        if (base + offsets[i] < limit) limit = base + offsets[i];
    return limit;
}

static bool fast_clock_allowed(uint16_t next, uint16_t f, uint16_t mv)
{
    const Settings &c = settings::get();
    int ceiling = f;
    if (c.manual_profile_freq == f && c.manual_profile_mv == mv && c.manual_profile_cap == c.power_cap_w)
        for (int i = 0; i < AF_NUM_ASICS; ++i) {
            const int effective = (int)f + c.manual_chip_off[i];
            if (effective < ceiling) ceiling = effective;
        }
    return next <= ceiling;
}

static Verdict fast_step(uint16_t target_f, uint16_t target_mv, uint16_t cap, bool chip_enabled)
{
    WindowProgress progress(6); // timeout, not a promise to finish in six seconds
    uint32_t last = monitor::telemetry_generation();
    unsigned fresh = 0;
    bool discarded_inflight = false;
    for (int t = 0; t < 6; ++t) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        const Settings &c = settings::get();
        if (should_abort(true) || c.freq_mhz != target_f || c.core_mv != target_mv ||
            c.power_cap_w != cap || c.manual_chip_tune != chip_enabled || !fast_approval(target_f, target_mv) ||
            !fast_clock_allowed(board::freq_mhz(), target_f, target_mv))
            return Verdict::Aborted;
        g_state.tuner.elapsed_s = t + 1;
        g_state.tuner.progress = (t + 1) * 100 / 6;
        const uint32_t generation = monitor::telemetry_generation();
        if (generation == last) continue;
        last = generation;
        // The first completed monitor pass may have started before the clock command.
        if (!discarded_inflight) { discarded_inflight = true; continue; }
        if (!g_state.temp_ok || !g_state.vr_temp_ok || !isfinite(g_state.chip_temp_max) ||
            !isfinite(g_state.vr_temp) || g_state.chip_temp_max >= CONFIG_AF_MAX_CHIP_TEMP - THERMAL_MARGIN_C ||
            g_state.vr_temp >= board::limits().vr_ceil_c - THERMAL_MARGIN_C) return Verdict::Thermal;
        if (!isfinite(g_state.pin) || g_state.pin <= 0 || g_state.pin >= power_ceiling() * 0.95f ||
            !isfinite(g_state.vin) || g_state.vin < 11.4f || g_state.vin > 12.6f ||
            !isfinite(g_state.iin) || g_state.iin <= 0 || !isfinite(g_state.iout) || g_state.iout <= 0 ||
            !isfinite(g_state.vout) || fabsf(g_state.vout - board::core_mv() / 1000.0f) > 0.035f)
            return Verdict::Power;
        if (++fresh >= 2 && t >= 1) return Verdict::Stable;
    }
    return Verdict::Power; // insufficient fresh telemetry: hold/rollback, never advance
}
#endif

static Result measure(int warmup_s, int window_s, float max_err,
                      float max_chip_err, bool manual = false)
{
    Result r = {Verdict::Stable, 0, 0, 0, 0, 0, 0, 0, 0};
    const float t_ceil = CONFIG_AF_MAX_CHIP_TEMP;
    const float vr_ceil = board::limits().vr_ceil_c;
    const float p_ceil = power_ceiling();
    const Settings &start = settings::get();
    const uint16_t manual_freq = start.freq_mhz;
    const uint16_t manual_mv = start.core_mv;
    const uint16_t manual_cap = start.power_cap_w;
    const bool manual_chip_enabled = start.manual_chip_tune;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    const uint64_t config_at_start = base_proof(manual_freq, manual_mv);
#endif
    const int total = warmup_s + window_s;
    WindowProgress progress(total);
    const uint16_t effective_request_f = board::clamp_freq(held(manual_freq));
    const uint16_t effective_request_mv = board::clamp_mv(manual_mv);
    int hot = 0, watts = 0;
    double psum = 0, csum = 0;
    int pn = 0, cn = 0;

    for (int t = 0; t < total; t++) {
        vTaskDelay(pdMS_TO_TICKS(1000));

        const Settings &now = settings::get();
        if (should_abort(manual) ||
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
            (manual && config_at_start != base_proof(manual_freq, manual_mv)) ||
#endif
            (manual && (now.freq_mhz != manual_freq ||
                        now.core_mv != manual_mv ||
                        now.power_cap_w != manual_cap ||
                        now.manual_chip_tune != manual_chip_enabled ||
                        board::clamp_freq(held(now.freq_mhz)) != effective_request_f ||
                        board::clamp_mv(now.core_mv) != effective_request_mv))) {
            r.verdict = Verdict::Aborted;
            return r;
        }

        if (t == warmup_s) miner::reset_window();
        g_state.tuner.progress = (uint8_t) (100 * (t + 1) / total);
        g_state.tuner.elapsed_s = t + 1;

        if (g_state.chip_temp_max > r.tmax) r.tmax = g_state.chip_temp_max;
        if (g_state.vr_temp > r.vrmax) r.vrmax = g_state.vr_temp;
        if (g_state.pin > r.pmax) r.pmax = g_state.pin;
        if (t >= warmup_s) {
            psum += g_state.pin;
            pn++;
            float cw = g_state.vout * g_state.iout;
            if (!isnan(cw) && g_state.vout > 0.3f && g_state.iout > 0.1f) {
                csum += cw;
                cn++;
            }
        }

        // fail fast on clear limit violations (sustained, not single spikes)
        // no reading counts as too hot: never climb blind
        bool blind = !g_state.temp_ok || !g_state.vr_temp_ok;
        hot = (blind || g_state.chip_temp_max > t_ceil || g_state.vr_temp > vr_ceil) ? hot + 1 : 0;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
        if (!isfinite(g_state.pin) || g_state.pin <= 0 ||
            !isfinite(g_state.vin) || g_state.vin <= 0 ||
            !isfinite(g_state.iin) || g_state.iin <= 0 ||
            !isfinite(g_state.iout) || g_state.iout <= 0 ||
            !isfinite(g_state.vout) || g_state.vout <= 0) {
            r.verdict = Verdict::Power;
            return r;
        }
#endif
        watts = (g_state.pin > p_ceil) ? watts + 1 : 0;
        if (hot >= 10) {
            r.verdict = Verdict::Thermal;
            return r;
        }
        if (watts >= 10) {
            r.verdict = Verdict::Power;
            return r;
        }
        if (t >= warmup_s + 60) {
            float ghs, err;
            miner::window_stats(&ghs, &err);
            if (err > max_err * 4) {
                r.ghs = ghs;
                r.err = err;
                r.verdict = Verdict::Errors;
                return r;
            }
        }
    }
    miner::window_stats(&r.ghs, &r.err);
    r.pavg = pn ? (float) (psum / pn) : 0;
    r.chip_w = cn > pn / 2 ? (float) (csum / cn) : 0;  // only if the regulator reported most of the window
    r.worst_chip = miner::window_worst_chip_err();
    float eff = g_state.expected_ghs > 0 ? r.ghs / g_state.expected_ghs : 0;
    // the weakest chip fails first; an average over four chips can hide it
    if (r.err > max_err || r.worst_chip > max_chip_err ||
       eff < MIN_EFFICIENCY)
       r.verdict = Verdict::Errors;
    return r;
}

static void lock_point(uint16_t freq, uint16_t mv, float ghs)
{
    freq = held(freq);
    Settings &cfg = settings::get();
    cfg.tuned_freq = freq;
    cfg.tuned_mv = mv;
    settings::save();
    g_state.tuner.best_freq = freq;
    g_state.tuner.best_mv = mv;
    g_state.tuner.best_ghs = ghs;
    ESP_LOGI(TAG, "locked %u MHz @ %u mV (%.0f GH/s)", freq, mv, ghs);
}

// Phase 1: climb. Returns false if aborted.
static bool climb(uint16_t &best_f, uint16_t &best_mv, float &best_ghs)
{
    uint16_t f = board::freq_mhz();
    uint16_t mv = board::core_mv();
    int bumps = 0;
    // efficiency goal: hold the voltage (raising it costs more than it gains) and
    // keep the point with the fewest joules per terahash
    const bool eff_goal = settings::get().tune_goal == GOAL_EFFICIENCY;
    float best_jth = 1e9f;
    int worse = 0;

    while (true) {
        g_state.tuner.phase = TunerPhase::Measuring;
        note("Testing %.0f MHz @ %.0f mV", f, mv);
        Result r = measure(WARMUP_S, WINDOW_S, MAX_ERR_PCT, WORST_CHIP_PCT);
        g_state.tuner.steps_done++;
        if (r.verdict == Verdict::Aborted) return false;
        peaks(r);
        ESP_LOGI(TAG, "%u MHz %u mV: %s, %.0f GH/s, err %.2f%% (worst chip %.2f%%), tmax %.1f, vr %.1f, %.0f W", f, mv,
                 verdict_text(r.verdict), r.ghs, r.err, r.worst_chip, r.tmax, r.vrmax, r.pmax);

        if (r.verdict == Verdict::Stable) {
            float jth = joules_per_th(r);
            // a step only counts as better or worse beyond the noise of one window;
            // in between, the climb goes on without counting it either way
            bool better = eff_goal ? jth < best_jth * (1 - EFF_MARGIN) : r.ghs > best_ghs;
            bool clearly_worse = eff_goal && jth > best_jth * (1 + EFF_MARGIN);
            if (eff_goal) ESP_LOGI(TAG, "%u MHz: %.2f J/TH (%s power)", f, jth, r.chip_w > 0 ? "chip" : "input");
            if (better) {
                best_f = f;
                best_mv = mv;
                best_ghs = r.ghs;
                best_jth = jth;
                worse = 0;
                g_state.tuner.best_freq = f;
                g_state.tuner.best_mv = mv;
                g_state.tuner.best_ghs = r.ghs;
            } else if (clearly_worse && ++worse >= EFF_WORSE_STEPS) {
                note("Efficiency peaked at %.0f MHz (%.1f J/TH)", best_f, best_jth);
                wall(TunerWall::Peak, f, mv);
                return true;
            }
            bumps = 0;
            bool near_thermal = r.tmax > CONFIG_AF_MAX_CHIP_TEMP - THERMAL_MARGIN_C ||
                                r.vrmax > board::limits().vr_ceil_c - THERMAL_MARGIN_C;
            bool near_power = r.pmax > power_ceiling() * 0.95f;
            const uint16_t limit = gates::max_freq();
            const uint16_t next = held(f + FREQ_STEP > limit ? limit : f + FREQ_STEP);
            bool at_hold = next <= f && held(limit) < limit;
            if (near_thermal || near_power || next <= f) {
                note(near_power ? "Power ceiling reached" : near_thermal ? "Thermal ceiling reached"
                                : at_hold                ? "Held after a fault"
                                                         : "Max freq reached");
                wall(near_power ? TunerWall::Power : near_thermal ? TunerWall::Thermal : at_hold ? TunerWall::Hold : TunerWall::Gate, f, mv);
                return true;
            }
            f = next;
            g_state.tuner.phase = TunerPhase::StepUp;
            if (!apply(f, mv)) {
                tuning_fault("Automatic climb transition failed");
                return false;
            }
            continue;
        }

        if (r.verdict == Verdict::Errors && !eff_goal && bumps < MAX_MV_BUMPS && mv + MV_STEP <= gates::max_mv() &&
            r.pmax > 0 && r.pmax < power_ceiling() * 0.95f &&
            r.tmax < CONFIG_AF_MAX_CHIP_TEMP - THERMAL_MARGIN_C &&
            r.vrmax < board::limits().vr_ceil_c - THERMAL_MARGIN_C) {
            // more voltage usually fixes errors at a given clock
            mv += MV_STEP;
            bumps++;
            g_state.tuner.phase = TunerPhase::StepUp;
            note("Errors, raising voltage to %.0f mV", mv);
            if (!apply(f, mv)) {
                tuning_fault("Automatic climb transition failed");
                return false;
            }
            continue;
        }

        snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Wall: %s at %u MHz", verdict_text(r.verdict), f);
        // errors that more voltage might have fixed, had the voltage limit allowed it: the
        // gate stopped this climb, not the chips
        bool mv_gate = r.verdict == Verdict::Errors && !eff_goal && bumps < MAX_MV_BUMPS;
        wall(mv_gate ? TunerWall::MvGate : verdict_wall(r.verdict), f, mv);
        return true;
    }
}

// Phase 2: lower the voltage at the best frequency while it stays stable.
static bool trim(uint16_t f, uint16_t &mv, float &ghs)
{
    bool trimmed = false;
    while (mv - MV_STEP >= CONFIG_AF_MIN_CORE_MV) {
        uint16_t trial = mv - MV_STEP;
        g_state.tuner.phase = TunerPhase::Measuring;
        note("Trimming: %.0f MHz @ %.0f mV", f, trial);
        if (!apply(f, trial)) {
            tuning_fault("Automatic voltage trim failed");
            return false;
        }
        Result r = measure(WARMUP_S / 2, WINDOW_S, MAX_ERR_PCT, WORST_CHIP_PCT);
        g_state.tuner.steps_done++;
        if (r.verdict == Verdict::Aborted) return false;
        peaks(r);
        if (r.verdict != Verdict::Stable || r.ghs < ghs * 0.98f) break;
        mv = trial;
        ghs = r.ghs;
        trimmed = true;
    }
    // The margin goes back only if the voltage came down; otherwise it would put the
    // lock above the point that was measured (and could push it over the power cap).
    if (trimmed) mv = board::clamp_mv(mv + TRIM_MARGIN_MV);
    if (!apply(f, mv)) {
        tuning_fault("Automatic trim restoration failed");
        return false;
    }
    return true;
}

// What one chip should hash at the chain clock plus its offset.
static float chip_expected_ghs(uint16_t f, int off) { return (held(f) + off) * (float) asic::SMALL_CORES / 1000.0f; }

// Takes one raised chip down a step (watch phase), keeping the chain where it is.
static void lower_chip(int chip, const char *why, bool manual = false)
{
    Settings &cfg = settings::get();
    int8_t off[AF_NUM_ASICS];
    memcpy(off, manual ? cfg.manual_chip_off : cfg.chip_off, sizeof(off));
    if (manual) {
    const int proposed = static_cast<int>(off[chip]) - CHIP_STEP;
    const int mhz = static_cast<int>(board::freq_mhz()) + proposed;

    if (proposed >= -CHIP_MAX_MHZ &&
        board::clamp_freq(mhz) == mhz) {
        off[chip] = static_cast<int8_t>(proposed);
    }
} else {
    off[chip] = off[chip] > CHIP_STEP ? off[chip] - CHIP_STEP : 0;
}
    if (!set_offsets(off, manual)) return;
    settings::save();
    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
         "%s: chip %d to %+d MHz offset",
         why, chip + 1, off[chip]);
    ESP_LOGW(TAG, "%s", g_state.tuner.note);
}

// A raised chip hashing below MIN_EFFICIENCY of its own clock over the last window, or -1.
static int slow_raised_chip(uint16_t f)
{
    const Settings &cfg = settings::get();
    for (int i = 0; i < g_state.chips_detected && i < AF_NUM_ASICS; i++)
        if (cfg.chip_off[i] > 0 && miner::window_chip_ghs(i) < MIN_EFFICIENCY * chip_expected_ghs(f, cfg.chip_off[i]))
            return i;
    return -1;
}

// Phase 2b: per-chip clocks. All chips that can go higher step up together; the
// per-chip error counts say which ones held. A chip that fails goes back one step
// and stays there. Returns false if aborted.
// Phase 2b: tune per-chip clocks. Manual trials begin at zero offset, not at
// a previously saved manual profile that may belong to another operating point.
// Manual candidates are returned to the caller but not committed to NVS until a
// separate full validation passes. On abort, restore the prior live offsets.
static bool tune_chips(uint16_t f, float &ghs, bool manual = false,
                       int8_t *manual_candidate = nullptr)
{
    Settings &cfg = settings::get();
    const bool enabled = manual ? cfg.manual_chip_tune : cfg.chip_tune;
    if (!asic::PER_CHIP_CLOCK || board::is_rev7() || !enabled ||
        (!manual && cfg.tune_goal == GOAL_EFFICIENCY) ||
        g_state.chips_detected < 2) {
        if (manual && manual_candidate) memset(manual_candidate, 0, AF_NUM_ASICS);
        return true;
    }

    const int chips = g_state.chips_detected < AF_NUM_ASICS ?
                      g_state.chips_detected : AF_NUM_ASICS;
    const int fmax = gates::max_freq();
    int8_t off[AF_NUM_ASICS] = {};
    if (!manual) memcpy(off, cfg.chip_off, sizeof(off));
    int8_t original[AF_NUM_ASICS] = {};
    for (int i = 0; i < chips; ++i) original[i] = (int8_t)asic::chip_offset(i);
    bool frozen[AF_NUM_ASICS] = {};

    for (int round = 0; round < CHIP_MAX_MHZ / CHIP_STEP; round++) {
        // Do not begin another round after a mode change or hardware fault.
        if (should_abort(manual)) {
            apply_live_offsets(original);
            return false;
        }
        bool raised[AF_NUM_ASICS] = {};
        int n = 0;
        for (int i = 0; i < chips; i++) {
            if (frozen[i] || off[i] + CHIP_STEP > CHIP_MAX_MHZ ||
                held(f) + off[i] + CHIP_STEP > fmax) continue;
            off[i] += CHIP_STEP;
            raised[i] = true;
            n++;
        }
        if (!n) break;
        g_state.tuner.phase = TunerPhase::Measuring;
        snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
                 "Per-chip round %d: %d ASICs up %d MHz", round + 1, n, CHIP_STEP);
        ESP_LOGI(TAG, "%s", g_state.tuner.note);
        if (!apply_live_offsets(off)) return false;
        Result r = measure(WARMUP_S / 2, WINDOW_S, MAX_ERR_PCT, 100.0f, manual);
        peaks(r);
        g_state.tuner.steps_done++;
        if (r.verdict == Verdict::Aborted) {
            apply_live_offsets(original);
            return false;
        }
        bool stop = r.verdict == Verdict::Thermal || r.verdict == Verdict::Power;
        int failed = 0;
        for (int i = 0; i < chips; i++) {
            if (!raised[i]) continue;
            float chip_err = miner::window_chip_err(i);
            float chip_ghs = miner::window_chip_ghs(i);
            float expected = chip_expected_ghs(f, off[i]);
            bool bad = stop || chip_err > WORST_CHIP_PCT ||
                       chip_ghs < MIN_EFFICIENCY * expected ||
                       (r.verdict == Verdict::Errors && chip_err > MAX_ERR_PCT);
            if (bad) {
                off[i] -= CHIP_STEP;
                frozen[i] = true;
                failed++;
            }
            ESP_LOGI(TAG, "chip %d at +%d MHz: %.0f of %.0f GH/s, %.2f%% errors%s",
                     i + 1, off[i] + (bad ? CHIP_STEP : 0),
                     chip_ghs, expected, chip_err, bad ? ", back one step" : "");
        }
        if (r.verdict == Verdict::Errors && !failed) {
            for (int i = 0; i < chips; i++) {
                if (raised[i]) {
                    off[i] -= CHIP_STEP;
                    frozen[i] = true;
                }
            }
            stop = true;
        }
        if (r.verdict == Verdict::Stable && !failed && r.ghs > ghs) ghs = r.ghs;
        if ((stop || failed) && !apply_live_offsets(off)) return false;
        if (stop) break;
    }

    if (should_abort(manual)) {
        apply_live_offsets(original);
        return false;
    }
    if (!apply_live_offsets(off)) return false;
    if (manual) {
        if (!manual_candidate) {
            apply_live_offsets(original);
            return false;
        }
        memcpy(manual_candidate, off, sizeof(off));
    } else {
        Result final_offsets = measure(WARMUP_S / 2, WINDOW_S, MAX_ERR_PCT, WORST_CHIP_PCT);
        if (final_offsets.verdict != Verdict::Stable) {
            apply_live_offsets(original);
            return final_offsets.verdict != Verdict::Aborted;
        }
        if (!set_offsets(off)) return false;
        settings::save();
    }
    char line[8 * AF_NUM_ASICS + 1] = "";
    for (int i = 0; i < chips; i++)
        snprintf(line + strlen(line), sizeof(line) - strlen(line),
                 "%s%+d", i ? " " : "", off[i]);
    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
             "Per-chip offsets: %s MHz", line);
    snprintf(g_state.tuner.chip_result, sizeof(g_state.tuner.chip_result),
             "Per-chip search complete; offsets %s MHz%s", line, manual ? " (awaiting validation)" : " (validated)");
    ESP_LOGI(TAG, "%s", g_state.tuner.note);
    return true;
}

// Compare productive GH/s per effective MHz, so a chip with a saved positive
// or negative offset can still be evaluated fairly against its peers. Keep all
// valid samples in the peer average; only choose a chip whose *next* -12 MHz
// step stays inside the existing per-chip and board safety limits. This is a
// candidate selector only: acceptance requires two stable measurements,
// better chip output and no material chain-output or efficiency regression.
static int weak_chip_vs_peers(int chips, float &lowest_ratio)
{
    float yield[AF_NUM_ASICS] = {};
    float total = 0;
    int valid = 0;
    const int chain_mhz = board::freq_mhz();
    for (int i = 0; i < chips; ++i) {
        const int effective_mhz = chain_mhz + asic::chip_offset(i);
        const float actual = miner::window_chip_ghs(i);
        if (effective_mhz <= 0 || !isfinite(actual) || actual <= 0) continue;
        yield[i] = actual / effective_mhz;
        total += yield[i];
        valid++;
    }
    lowest_ratio = 1.0f;
    if (valid < 4) return -1;
    int weakest = -1;
    for (int i = 0; i < chips; ++i) {
        if (yield[i] <= 0) continue;
        const int next_off = asic::chip_offset(i) - CHIP_STEP;
        const int next_mhz = chain_mhz + next_off;
        if (next_off < -CHIP_MAX_MHZ || next_off > CHIP_MAX_MHZ ||
            next_mhz <= 0 || board::clamp_freq(next_mhz) != next_mhz) continue;
        const float peer_mean = (total - yield[i]) / (valid - 1);
        if (peer_mean <= 0) continue;
        const float ratio = yield[i] / peer_mean;
        if (ratio < lowest_ratio) {
            lowest_ratio = ratio;
            weakest = i;
        }
    }
    return lowest_ratio < WEAK_PEER_RATIO ? weakest : -1;
}

// A weak-chip recovery is a performance optimization, not a safety backoff.
// Both measurement windows must independently pass these criteria; no safety
// limit is relaxed. Error tolerance is in percentage points, not percent change.
struct DownclockSample {
    Result result;
    float chip_ghs, chip_err;
};

static bool downclock_sample_valid(const DownclockSample &s)
{
    return s.result.verdict == Verdict::Stable &&
           isfinite(s.chip_ghs) && s.chip_ghs > 0 &&
           isfinite(s.result.ghs) && s.result.ghs > 0 &&
           isfinite(s.chip_err) && s.chip_err >= 0 && s.chip_err <= 100 &&
           isfinite(s.result.pavg) && s.result.pavg > 0;
}

static const char *downclock_rejection(const DownclockSample &base,
                                       const DownclockSample &trial)
{
    if (trial.result.verdict != Verdict::Stable) return verdict_text(trial.result.verdict);
    if (!downclock_sample_valid(base) || !downclock_sample_valid(trial))
        return "invalid measurement";
    if (trial.chip_ghs < base.chip_ghs * 1.01f) return "chip gain below 1%";
    if (trial.result.ghs < base.result.ghs * 0.9975f) return "chain loss exceeds 0.25%";
    if (trial.chip_err > base.chip_err + 0.10f) return "chip errors increased";
    // Compare board input J/TH consistently; never mix regulator output watts
    // with board input watts when one of the windows lacks output telemetry.
    if (trial.result.pavg / trial.result.ghs >
        (base.result.pavg / base.result.ghs) * 1.01f)
        return "board J/TH worsened >1%";
    return nullptr;
}

static DownclockSample downclock_sample(const Result &r, int chip)
{
    return {r, miner::window_chip_ghs(chip), miner::window_chip_err(chip)};
}

// Shared measured trial for both modes. Only one ASIC is changed. Two
// consecutive windows must pass against the same measured baseline before
// either caller may save the trial. Manual mode retains its later full-window
// validation. A rejected trial must not feed watch logic as if it were the
// restored operating point.
static bool measured_downclock(uint16_t f, const Result &baseline, bool manual,
                               int8_t *candidate, bool &accepted)
{
    accepted = false;
    const int chips = g_state.chips_detected < AF_NUM_ASICS ?
                      g_state.chips_detected : AF_NUM_ASICS;
    float weakest_ratio = 1.0f;
    const int weakest = weak_chip_vs_peers(chips, weakest_ratio);
    if (weakest < 0) {
        snprintf(g_state.tuner.chip_result, sizeof(g_state.tuner.chip_result),
                 "No eligible ASIC >4%% below clock-normalized peers (or insufficient samples)");
        return true;
    }
    if (should_abort(manual)) return false;
    const DownclockSample base = downclock_sample(baseline, weakest);
    const Settings &cfg = settings::get();
    const uint16_t mv = board::core_mv();
    const uint16_t requested_f = cfg.freq_mhz, requested_mv = cfg.core_mv;
    const uint16_t cap = cfg.power_cap_w;
    const uint8_t goal = cfg.tune_goal;
    const bool chip_enabled = manual ? cfg.manual_chip_tune : cfg.chip_tune;
    const uint64_t proof = base_proof(f, mv);
    const bool oc_active = gates::active();
    int8_t original[AF_NUM_ASICS] = {};
    for (int i = 0; i < chips; i++) original[i] = (int8_t)asic::chip_offset(i);
    int8_t trial[AF_NUM_ASICS];
    memcpy(trial, original, sizeof(trial));
    trial[weakest] = (int8_t)(original[weakest] - CHIP_STEP);
    const int start_mhz = (int)f + original[weakest];
    const int target = (int)f + trial[weakest];
    auto same_context = [&]() {
        const Settings &now = settings::get();
        return board::freq_mhz() == f && board::core_mv() == mv &&
               now.autotune == !manual && now.freq_mhz == requested_f &&
               now.core_mv == requested_mv && now.power_cap_w == cap &&
               now.tune_goal == goal &&
               (manual ? now.manual_chip_tune : now.chip_tune) == chip_enabled &&
               gates::active() == oc_active && base_proof(f, mv) == proof &&
               g_state.chips_detected == chips;
    };
    auto offsets_match = [&]() {
        for (int i = 0; i < chips; ++i)
            if (asic::chip_offset(i) != trial[i]) return false;
        return true;
    };
    auto abort_trial = [&]() {
        // Never raise a clock after a changed configuration or a safety shutdown.
        // The enclosing tuner will re-enter its conservative initialization path.
        if (same_context() && offsets_match() && board::is_powered() &&
            !monitor::critical_latched() && !s_restart && throttle::pct() == 100) {
            apply_live_offsets(original);
        } else {
            s_restart = true;
        }
        return false;
    };
    if (!downclock_sample_valid(base)) {
        snprintf(g_state.tuner.chip_result, sizeof(g_state.tuner.chip_result),
                 "ASIC %d: downclock skipped; invalid baseline", weakest + 1);
        return true;
    }
    g_state.tuner.phase = TunerPhase::Measuring;
    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
             "Testing ASIC %d: %d -> %d MHz", weakest + 1, start_mhz, target);
    snprintf(g_state.tuner.chip_result, sizeof(g_state.tuner.chip_result),
             "ASIC %d: testing %d MHz (%.0f GH/s baseline)", weakest + 1, target, base.chip_ghs);
    ESP_LOGI(TAG, "%s", g_state.tuner.note);
    if (!same_context() || should_abort(manual)) return false;
    if (!apply_live_offsets(trial)) return false;
    for (int window = 1; window <= 2; ++window) {
        if (window == 2) {
            snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
                     "Confirming ASIC %d at %d MHz (2/2)", weakest + 1, target);
            snprintf(g_state.tuner.chip_result, sizeof(g_state.tuner.chip_result),
                     "ASIC %d: first window passed; confirming improvement", weakest + 1);
        }
        const Result r = measure(window == 1 ? WARMUP_S / 2 : 0, WINDOW_S,
                                 MAX_ERR_PCT, WORST_CHIP_PCT, manual);
        g_state.tuner.steps_done++;
        if (r.verdict == Verdict::Power || r.verdict == Verdict::Thermal) {
            tuning_fault("Safety limit reached during downward chip trial");
            return false;
        }
        if (r.verdict == Verdict::Aborted || should_abort(manual) ||
            !same_context() || !offsets_match()) return abort_trial();
        const DownclockSample after = downclock_sample(r, weakest);
        const char *reason = downclock_rejection(base, after);
        ESP_LOGI(TAG, "ASIC %d downclock window %d: %.0f -> %.0f GH/s, chain %.0f -> %.0f GH/s, chip err %.3f -> %.3f%%, board %.2f -> %.2f W: %s",
                 weakest + 1, window, base.chip_ghs, after.chip_ghs,
                 base.result.ghs, r.ghs, base.chip_err, after.chip_err,
                 base.result.pavg, r.pavg, reason ? reason : "passed");
        if (reason) {
            if (!apply_live_offsets(original)) return false;
            snprintf(g_state.tuner.chip_result, sizeof(g_state.tuner.chip_result),
                     "ASIC %d: %d MHz rejected (%d/2: %s); restored %d MHz",
                     weakest + 1, target, window, reason, start_mhz);
            ESP_LOGI(TAG, "%s", g_state.tuner.chip_result);
            return true;
        }
    }
    if (should_abort(manual) || !same_context() || !offsets_match()) return abort_trial();
    memcpy(candidate, trial, sizeof(trial));
    accepted = true;
    snprintf(g_state.tuner.chip_result, sizeof(g_state.tuner.chip_result),
             "ASIC %d: %d MHz downclock confirmed (2/2)%s", weakest + 1, target,
             manual ? "; final validation pending" : "");
    ESP_LOGI(TAG, "%s", g_state.tuner.chip_result);
    return true;
}

static bool try_weak_chip_downclock(uint16_t f, const Result &baseline)
{
    Settings &cfg = settings::get();
    if (!cfg.chip_tune || cfg.tune_goal == GOAL_EFFICIENCY ||
        !asic::PER_CHIP_CLOCK || board::is_rev7() || baseline.verdict != Verdict::Stable)
        return true;
    int8_t candidate[AF_NUM_ASICS] = {};
    bool accepted = false;
    if (!measured_downclock(f, baseline, false, candidate, accepted)) return false;
    if (accepted) {
        if (!set_offsets(candidate)) return false;
        settings::save();
    }
    g_state.tuner.phase = TunerPhase::Locked;
    return true;
}

static bool trial_manual_weak_chip(uint16_t freq, const Result &baseline,
                                   int8_t *candidate, bool &accepted)
{
    accepted = false;
    if (!candidate || !settings::get().manual_chip_tune ||
        !asic::PER_CHIP_CLOCK || board::is_rev7() ||
        baseline.verdict != Verdict::Stable) return true;
    return measured_downclock(freq, baseline, true, candidate, accepted);
}

static void tuner_task(void *)
{
    if (settings::get().autotune) {
        g_state.tuner.phase = TunerPhase::WarmUp;
        snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Waiting for hashrate to settle");
    }
    vTaskDelay(pdMS_TO_TICKS(30000));  // let the pool connection and hashrate settle

    bool manual_profile_applied = false;
    bool previous_manual_chip_tune = false;
    uint16_t previous_manual_freq = 0;
    uint16_t previous_manual_mv = 0;
    uint16_t previous_manual_cap = 0;
    bool manual_point_validated = false;
    bool manual_chips_attempted = false;
    bool manual_weak_checked = false;  // one measured downward trial per manual profile/session
    bool manual_candidate_pending = false;
    bool manual_skip_chip_recovery = false;
    bool manual_ramp_blocked = false;
    bool manual_chip_blocked = false;
    bool auto_fresh_prepared = false;
    int8_t manual_candidate[AF_NUM_ASICS] = {};
    int8_t manual_good[AF_NUM_ASICS] = {};
    uint16_t good_f = 0, good_mv = 0, good_cap = 0;
    uint16_t previous_target_freq = 0, previous_target_mv = 0;

    while (true) {
        Settings &cfg = settings::get();
        static uint16_t seen_freq = 0;
        if (cfg.freq_mhz != seen_freq) {
            if (seen_freq) s_hold = 0;
            seen_freq = cfg.freq_mhz;
        }
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
        // Automation can only reduce clocks. Restoration belongs to the normal staged tuner.
        static bool automation_reduced = false;
        const uint8_t request_pct = throttle::pct();
        if (solar::want_pause()) {
            manual_profile_applied = false;
            manual_point_validated = false;
            manual_candidate_pending = false;
            auto_fresh_prepared = false;
            good_f = 0;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue; // independent monitor owns power-off and restart
        }
        if (request_pct < 100) {
            manual_profile_applied = false;
            manual_point_validated = false;
            manual_candidate_pending = false;
            auto_fresh_prepared = false;
            good_f = 0;
            if (board::is_powered() && !monitor::critical_latched()) {
                const uint16_t normal = cfg.autotune && cfg.tuned_freq ? cfg.tuned_freq : cfg.freq_mhz;
                const int base = board::freq_mhz();
                int8_t live[AF_NUM_ASICS] = {};
                bool offsets = false;
                for (int i = 0; i < AF_NUM_ASICS; ++i) {
                    live[i] = (int8_t)asic::chip_offset(i);
                    offsets |= live[i] != 0;
                }
                // Go to factory-or-lower before clearing offsets. Never raise the rail here.
                const int reduced = reduced_clock_ceiling(normal, request_pct, base, live, commissioning::safe_start_freq());
                const uint16_t qf = board::clamp_freq(reduced);
                const int lowest = reduced_clock_ceiling(base, 100, base, live, base);
                if (qf > base || qf > lowest) {
                    tuning_fault("Automation reduction incompatible with current clock limits");
                    continue;
                }
                if (qf != base && !apply(qf, board::core_mv())) {
                    tuning_fault("Automation clock reduction failed");
                    continue;
                }
                if (offsets) {
                    int8_t zero[AF_NUM_ASICS] = {};
                    if (!apply_live_offsets(zero)) continue;
                }
                g_state.tuner.phase = TunerPhase::Off;
                snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
                         "%s: reduced to %u MHz; staged restore when released", throttle::why(), board::freq_mhz());
                if (!automation_reduced) ESP_LOGI(TAG, "%s: conservative clock reduction", throttle::why());
            }
            automation_reduced = true;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        if (automation_reduced) {
            ESP_LOGI(TAG, "Automation released: staged tuning resumes");
            automation_reduced = false;
            if (cfg.autotune) s_restart = true;
        }
#else
        static uint8_t was_pct = 100;
        const uint8_t pct = throttle::pct();
        if (was_pct < 100 && pct == 100) ESP_LOGI(TAG, "throttle off: back to the normal point");
        if (pct < 100) {
            // Quiet hours, solar or heater: the normal clock, cut down, at the
            // voltage it has now (less clock at the same voltage is always stable).
            // When it ends, the branches below put the normal point back.
            if (board::is_powered()) {
                uint16_t normal = cfg.autotune && cfg.tuned_freq ? cfg.tuned_freq : cfg.freq_mhz;
                uint16_t qf = board::clamp_freq(held((uint16_t) (normal * pct / 100)));
                if (board::freq_mhz() != qf) apply(qf, board::core_mv());
                if (pct != was_pct) ESP_LOGI(TAG, "%s: %u%% of the clock, %u MHz", throttle::why(), pct, qf);
                g_state.tuner.phase = cfg.autotune ? TunerPhase::Locked : TunerPhase::Off;
                if (g_state.quiet)
                    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "%s: %u MHz, fans up to %u%%",
                             throttle::why(), qf, quiet::fan_cap_pct());
                else
                    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "%s: %u MHz (%u%%)", throttle::why(), qf, pct);
            }
            was_pct = pct;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        was_pct = 100;
#endif
        if (!cfg.autotune) {
            // Only the operator's requested frequency (bounded by the current
            // fault hold) is the destination. Never treat the build
            // ceiling as an automatically approved operating point.
            auto_fresh_prepared = false;
            const uint16_t target_freq = board::clamp_freq(held(cfg.freq_mhz));
            const uint16_t target_mv = board::clamp_mv(cfg.core_mv);
            if (s_restart) s_restart = false;

            if (!board::is_powered() || !g_state.pool_connected) {
                // A pool interruption must not leave unvalidated per-chip clocks active.
                if (board::is_powered()) {
                    bool live_offsets = false;
                    for (int i = 0; i < AF_NUM_ASICS; i++)
                        if (asic::chip_offset(i)) live_offsets = true;
                    if (live_offsets) {
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                        if (!apply(board::clamp_freq(fminf(board::freq_mhz(), commissioning::safe_start_freq())),
                                   board::clamp_mv(fminf(board::core_mv(), commissioning::safe_start_mv())))) {
                            tuning_fault("Pool interruption safe backoff failed");
                            continue;
                        }
#endif
                        int8_t zero[AF_NUM_ASICS] = {};
                        if (!apply_live_offsets(zero)) continue;
                    }
                }
                manual_profile_applied = false;
                manual_point_validated = false;
                manual_candidate_pending = false;
                good_f = 0;
                g_state.tuner.phase = TunerPhase::Off;
                snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "%s", !board::is_powered() ? "ASIC power disabled" : "Waiting for pool work");
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }

            // Manual frequency is a request, not an automatic climb target.
            // Requests above the hardware factory clock OR voltage require validation.
            // A matching saved approval can be reused only with healthy telemetry.
            const bool needs_oc_validation = target_freq > commissioning::safe_start_freq() ||
                                             target_mv > commissioning::safe_start_mv();
            const bool previously_validated = needs_oc_validation &&
                cfg.manual_valid_freq == target_freq &&
                cfg.manual_valid_mv == target_mv &&
                cfg.manual_valid_cap == cfg.power_cap_w;

            if (!manual_profile_applied ||
                previous_manual_chip_tune != cfg.manual_chip_tune ||
                previous_manual_freq != cfg.freq_mhz ||
                previous_manual_mv != cfg.core_mv ||
                previous_manual_cap != cfg.power_cap_w ||
                previous_target_freq != target_freq || previous_target_mv != target_mv) {
                // Downclock before clearing old negative offsets. New targets
                // must not resume directly from an old overclock on Gamma.
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                const uint16_t baseline_f = board::clamp_freq(fminf(board::freq_mhz(), commissioning::safe_start_freq()));
                const uint16_t baseline_mv = board::clamp_mv(fminf(board::core_mv(), commissioning::safe_start_mv()));
                if (!apply(baseline_f, baseline_mv)) { tuning_fault("Manual baseline transition failed"); continue; }
#endif
                int8_t zero[AF_NUM_ASICS] = {};
                if (!apply_live_offsets(zero)) continue;
                good_f = 0;
                g_state.tuner.best_freq = g_state.tuner.best_mv = 0;
                g_state.tuner.best_ghs = 0;
                previous_target_freq = target_freq;
                previous_target_mv = target_mv;
                previous_manual_freq = cfg.freq_mhz;
                previous_manual_mv = cfg.core_mv;
                previous_manual_cap = cfg.power_cap_w;
                previous_manual_chip_tune = cfg.manual_chip_tune;
                manual_profile_applied = true;
                manual_point_validated = false;
                manual_chips_attempted = false;
                manual_weak_checked = false;
                g_state.tuner.chip_result[0] = 0;
                manual_candidate_pending = false;
                manual_skip_chip_recovery = false;
                manual_ramp_blocked = false;
                manual_chip_blocked = false;

                if (previously_validated &&
                    (!g_state.temp_ok || !g_state.vr_temp_ok ||
                     !isfinite(g_state.pin) || g_state.pin <= 0 ||
                     g_state.pin >= power_ceiling() * 0.95f ||
                     g_state.chip_temp_max >= CONFIG_AF_MAX_CHIP_TEMP - THERMAL_MARGIN_C ||
                     g_state.vr_temp >= board::limits().vr_ceil_c - THERMAL_MARGIN_C)) {
                    // Even an approved high clock is only reused when the
                    // present cooling and power readings have healthy headroom.
                    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
                             "Manual approved overclock waiting for healthy telemetry");
                    manual_profile_applied = false;
                    vTaskDelay(pdMS_TO_TICKS(2000));
                    continue;
                }

                if (!needs_oc_validation
#if !CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                    || previously_validated
#endif
                ) {
                    // The operator chose this exact manual point. Skip the
                    // initial multi-minute window, but keep watching it.
                    if (!apply(target_freq, target_mv)) {
                        tuning_fault("Manual operating point could not be applied");
                        manual_profile_applied = false;
                        vTaskDelay(pdMS_TO_TICKS(2000));
                        continue;
                    }
                    manual_point_validated = true;
                    // A saved per-chip profile gets a fresh 300-second chain
                    // validation rather than waiting for the 600-second watch
                    // window before its offsets can even be considered.
                    const bool saved_chip_point = cfg.manual_chip_tune &&
                        cfg.manual_profile_freq == target_freq &&
                        cfg.manual_profile_mv == target_mv &&
                        cfg.manual_profile_cap == cfg.power_cap_w;
                    if (saved_chip_point) {
                        for (int i = 0; i < AF_NUM_ASICS; ++i)
                            if (cfg.manual_chip_off[i]) manual_point_validated = false;
                        if (!manual_point_validated)
                            ESP_LOGI(TAG, "Saved per-chip profile found: validating base chain before restore");
                    }
                    ESP_LOGI(TAG, "Manual %u MHz @ %u mV applied (%s)",
                             target_freq, target_mv,
                             previously_validated ? "previously validated" : "watching without initial validation");
                } else {
                    // New high manual overclock: start from stock-or-lower.
                    // Intermediate steps are measured briefly; the destination
                    // receives a complete validation window.
                    uint16_t start_f = board::clamp_freq(
                        target_freq < commissioning::safe_start_freq() ? target_freq : commissioning::safe_start_freq());
                    const uint16_t current_f = board::freq_mhz();
                    if (current_f && current_f < start_f) start_f = current_f;
                    const uint16_t start_mv = board::clamp_mv(
                        target_mv < commissioning::safe_start_mv() ? target_mv : commissioning::safe_start_mv());
                    if (!apply(start_f, start_mv)) {
                        tuning_fault("Manual safe starting point could not be applied");
                        manual_profile_applied = false;
                        vTaskDelay(pdMS_TO_TICKS(2000));
                        continue;
                    }
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                    g_state.tuner.phase = TunerPhase::WarmUp;
                    note("Establishing baseline stability at %.0f MHz", start_f);
                    const Result baseline = measure(15, 60, MAX_ERR_PCT, WORST_CHIP_PCT, true);
                    if (baseline.verdict == Verdict::Aborted) {
                        manual_profile_applied = false;
                        continue;
                    }
                    if (baseline.verdict != Verdict::Stable) manual_ramp_blocked = true;
                    else if (fast_approval(target_freq, target_mv))
                        ESP_LOGI(TAG, "Saved base proof matches; fast ramp bounded by weakest saved ASIC clock");
                    else ESP_LOGI(TAG, "Conservative ramp: no eligible matching base proof or OC gate unavailable");
#endif
                }
            }

            if (!manual_point_validated && !manual_candidate_pending &&
                !manual_ramp_blocked &&
                (board::freq_mhz() != target_freq || board::core_mv() != target_mv)) {
                // A cold or failed sensor prevents an unvalidated increase.
                // Retry when readings recover; never bypass hard monitor faults.
                if (!g_state.temp_ok || !g_state.vr_temp_ok ||
                    !isfinite(g_state.pin) || g_state.pin <= 0) {
                    snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
                             "Manual ramp waiting for temperature/power telemetry");
                    vTaskDelay(pdMS_TO_TICKS(2000));
                    continue;
                }
                if (g_state.pin >= power_ceiling() * 0.95f ||
                    g_state.chip_temp_max >= CONFIG_AF_MAX_CHIP_TEMP - THERMAL_MARGIN_C ||
                    g_state.vr_temp >= board::limits().vr_ceil_c - THERMAL_MARGIN_C) {
                    // A limit has been reached: hold the running point and
                    // watch it rather than continuing toward the requested OC.
                    manual_ramp_blocked = true;
                    ESP_LOGW(TAG, "Manual ramp held at %u MHz / %u mV: insufficient headroom",
                             board::freq_mhz(), board::core_mv());
                } else {
                    const uint16_t current_f = board::freq_mhz();
                    const uint16_t current_mv = board::core_mv();
                    uint16_t next_mv = target_mv;
                    if (current_mv < target_mv && target_mv - current_mv > MV_STEP)
                        next_mv = current_mv + MV_STEP;
                    uint16_t next_f = target_freq;
                    if (current_f < target_freq) {
                        // Raise voltage before clock, when voltage needs increasing.
                        if (next_mv < target_mv) next_f = current_f;
                        else if (target_freq - current_f > FREQ_STEP)
                            next_f = current_f + FREQ_STEP;
                    }
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                    const bool fast = fast_approval(target_freq, target_mv) && live_base_has_no_offsets() &&
                                      fast_clock_allowed(next_f, target_freq, target_mv);
#else
                    const bool fast = false;
#endif
                    g_state.tuner.phase = TunerPhase::StepUp;
                    note(fast ? "Restoring validated point: %.0f MHz / %.0f mV" :
                                "New operating point: %.0f MHz / %.0f mV", next_f, next_mv);
                    if (should_abort(true) || cfg.freq_mhz != previous_manual_freq ||
                        cfg.core_mv != previous_manual_mv || cfg.power_cap_w != previous_manual_cap ||
                        cfg.manual_chip_tune != previous_manual_chip_tune ||
                        board::clamp_freq(held(cfg.freq_mhz)) != target_freq || board::clamp_mv(cfg.core_mv) != target_mv) {
                        manual_profile_applied = false;
                        continue;
                    }
                    if (!apply(next_f, next_mv)) {
                        tuning_fault("Manual overclock ramp step failed");
                        manual_profile_applied = false;
                        manual_point_validated = false;
                        vTaskDelay(pdMS_TO_TICKS(2000));
                        continue;
                    }
                    if (next_f != target_freq || next_mv != target_mv || fast) {
                        Result step = {};
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                        if (fast) {
                            note("Fast ramp: checking fresh telemetry at %.0f MHz", next_f);
                            step.verdict = fast_step(target_freq, target_mv, previous_manual_cap, previous_manual_chip_tune);
                        } else
#endif
                        {
                            g_state.tuner.phase = TunerPhase::Measuring;
                            note("Intermediate validation: %.0f MHz / %.0f mV", next_f, next_mv);
                            step = measure(15, 60, MAX_ERR_PCT, WORST_CHIP_PCT, true);
                        }
                        if (step.verdict == Verdict::Aborted) {
                            if (fast && !monitor::critical_latched()) {
                                cfg.manual_base_proof = 0;
                                settings::save();
                            }
                            manual_profile_applied = false;
                            continue;
                        }
                        if (step.verdict != Verdict::Stable) {
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                            if (fast) {
                                cfg.manual_base_proof = 0;
                                cfg.manual_valid_freq = cfg.manual_valid_mv = cfg.manual_valid_cap = 0;
                                settings::save();
                            }
                            // Recover only chip-local errors, not power/thermal faults.
                            // A successful trial holds this step; it never resumes climbing.
                            if (step.verdict == Verdict::Errors && cfg.manual_chip_tune &&
                                asic::PER_CHIP_CLOCK && next_f > current_f &&
                                g_state.temp_ok && g_state.vr_temp_ok &&
                                isfinite(g_state.pin) && g_state.pin > 0 &&
                                g_state.pin < power_ceiling() * 0.95f &&
                                g_state.chip_temp_max < CONFIG_AF_MAX_CHIP_TEMP - THERMAL_MARGIN_C &&
                                g_state.vr_temp < board::limits().vr_ceil_c - THERMAL_MARGIN_C) {
                                int worst = -1;
                                const float err = miner::window_worst_chip_err(&worst);
                                const int lower_chip_f = (int)board::freq_mhz() - CHIP_STEP;
                                if (worst >= 0 && worst < AF_NUM_ASICS && worst < g_state.chips_detected &&
                                    err > MAX_ERR_PCT && board::clamp_freq(lower_chip_f) == lower_chip_f) {
                                    memset(manual_candidate, 0, sizeof(manual_candidate));
                                    manual_candidate[worst] = -CHIP_STEP;
                                    if (!apply_live_offsets(manual_candidate)) continue;
                                    const Result chip_step = measure(15, 60, MAX_ERR_PCT, WORST_CHIP_PCT, true);
                                    if (chip_step.verdict == Verdict::Aborted) {
                                        manual_profile_applied = false;
                                        continue;
                                    }
                                    if (chip_step.verdict == Verdict::Stable) {
                                        manual_candidate_pending = true;
                                        manual_ramp_blocked = true;
                                        manual_chips_attempted = true;
                                        ESP_LOGW(TAG, "Intermediate ASIC error recovered; holding for full validation");
                                        continue;
                                    }
                                }
                            }
#endif
                            int8_t zero[AF_NUM_ASICS] = {};
                            if (!apply(current_f, current_mv) || !apply_live_offsets(zero)) {
                                tuning_fault("Manual ramp rollback failed");
                                manual_profile_applied = false;
                                continue;
                            }
                            manual_ramp_blocked = true;
                            ESP_LOGW(TAG, "Manual ramp stopped after intermediate %s", verdict_text(step.verdict));
                        }
                    }
                    continue;
                }
            }

            const bool validating = !manual_point_validated;
            g_state.tuner.phase = validating ? TunerPhase::Measuring : TunerPhase::Locked;
            snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
                     validating ? (manual_candidate_pending ? "Verifying chip offsets %u MHz @ %u mV"
                                                        : "Full validation at %u MHz / %u mV")
                                : manual_ramp_blocked ? "Manual held by safety limit %u MHz @ %u mV"
                                : manual_chip_blocked ? "Locked; per-chip held by limits %u MHz @ %u mV"
                                : "Manual locked %u MHz @ %u mV",
                     board::freq_mhz(), board::core_mv());
            Result r = validating
                ? measure(WARMUP_S / 2, WINDOW_S, MAX_ERR_PCT, WORST_CHIP_PCT, true)
                : measure(0, WATCH_WINDOW_S, WATCH_MAX_ERR_PCT, WATCH_WORST_CHIP_PCT, true);
            if (r.verdict == Verdict::Aborted) {
                // A changed mode, clock or power limit must not commit a candidate.
                // Next iteration drops to baseline before clearing offsets.
#if !CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                int8_t zero[AF_NUM_ASICS] = {};
                apply_live_offsets(zero);
#endif
                manual_profile_applied = false;
                manual_candidate_pending = false;
                manual_point_validated = false;
                continue;
            }
            peaks(r);
            if (r.verdict == Verdict::Stable) {
                // Only a measured, stable candidate becomes the saved manual profile.
                if (manual_candidate_pending) {
                    // Persist only a candidate verified by a complete window.
                    if (!set_offsets(manual_candidate, true)) continue;
                    cfg.manual_profile_freq = board::freq_mhz();
                    cfg.manual_profile_mv = board::core_mv();
                    cfg.manual_profile_cap = cfg.power_cap_w;
                    settings::save();
                    manual_candidate_pending = false;
                    manual_chip_blocked = false;
                    char *pending = strstr(g_state.tuner.chip_result, "; final validation pending");
                    if (pending) {
                        const size_t remaining = sizeof(g_state.tuner.chip_result) -
                            (pending - g_state.tuner.chip_result);
                        snprintf(pending, remaining, "; revalidated and saved");
                    } else {
                        snprintf(g_state.tuner.chip_result, sizeof(g_state.tuner.chip_result),
                                 "Manual per-chip offsets revalidated and saved");
                    }
                }
                manual_point_validated = true;
                good_f = board::freq_mhz();
                good_mv = board::core_mv();
                good_cap = cfg.power_cap_w;
                for (int i = 0; i < AF_NUM_ASICS; i++) manual_good[i] = (int8_t)asic::chip_offset(i);
                // Persist an exact high manual point after ONE completed stable
                // measurement. Only a matching zero-offset proof can accelerate later ramps;
                // errors still invalidate this approval and trigger backoff.
                if (needs_oc_validation &&
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                    validating && live_base_has_no_offsets() && gates::active() && cfg.freq_mhz == target_freq && cfg.core_mv == target_mv &&
#endif
                    board::freq_mhz() == target_freq &&
                    board::core_mv() == target_mv &&
                    isfinite(r.pmax) && r.pmax > 0 &&
                    r.pmax < power_ceiling() * 0.95f &&
                    r.tmax < CONFIG_AF_MAX_CHIP_TEMP - THERMAL_MARGIN_C &&
                    r.vrmax < board::limits().vr_ceil_c - THERMAL_MARGIN_C &&
                    (
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                     cfg.manual_base_proof != base_proof(target_freq, target_mv) ||
#endif
                     cfg.manual_valid_freq != target_freq ||
                     cfg.manual_valid_mv != target_mv ||
                     cfg.manual_valid_cap != cfg.power_cap_w)) {
                    cfg.manual_valid_freq = target_freq;
                    cfg.manual_valid_mv = target_mv;
                    cfg.manual_valid_cap = cfg.power_cap_w;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
                    cfg.manual_base_proof = base_proof(target_freq, target_mv);
#endif
                    settings::save();
                    ESP_LOGI(TAG, "Validated manual chain profile saved: %u MHz @ %u mV", target_freq, target_mv);
                }
                g_state.tuner.best_freq = board::freq_mhz();
                g_state.tuner.best_mv = board::core_mv();
                g_state.tuner.best_ghs = r.ghs;

                // Do not climb into a nearly exhausted thermal/power budget.
                // If wattage telemetry is missing, refuse further increases.
                const bool at_target = board::freq_mhz() == target_freq &&
                                       board::core_mv() == target_mv;
                if (!at_target && !manual_ramp_blocked &&
                    (!isfinite(r.pmax) || r.pmax <= 0.0f ||
                     r.pmax >= power_ceiling() * 0.95f ||
                     r.tmax >= CONFIG_AF_MAX_CHIP_TEMP - THERMAL_MARGIN_C ||
                     r.vrmax >= board::limits().vr_ceil_c - THERMAL_MARGIN_C)) {
                    manual_ramp_blocked = true;
                    ESP_LOGW(TAG, "Manual ramp held at %u MHz / %u mV: near a limit or missing power telemetry",
                             board::freq_mhz(), board::core_mv());
                }

                // Chip optimization runs only at the requested chain point.
                // Upward trials require headroom; a downward trial need not.
                if (at_target && cfg.manual_chip_tune && !manual_chips_attempted) {
                    manual_chips_attempted = true;
                    const bool headroom = isfinite(r.pmax) && r.pmax > 0.0f &&
                        r.pmax < power_ceiling() * 0.95f &&
                        r.tmax < CONFIG_AF_MAX_CHIP_TEMP - THERMAL_MARGIN_C &&
                        r.vrmax < board::limits().vr_ceil_c - THERMAL_MARGIN_C;
                    if (!headroom) {
                        manual_chip_blocked = true;
                        ESP_LOGW(TAG, "Skipping manual per-chip increases: power/thermal headroom unavailable");
                    } else {
                        // Only restore offsets at the exact saved chain point,
                        // after validating the base clock again after reboot.
                        bool restore = cfg.manual_profile_freq == board::freq_mhz() &&
                                       cfg.manual_profile_mv == board::core_mv() &&
                                       cfg.manual_profile_cap == cfg.power_cap_w;
                        bool has_offset = false;
                        if (restore) {
                            for (int i = 0; i < AF_NUM_ASICS; ++i) {
                                const int off = cfg.manual_chip_off[i];
                                const int target = (int)board::freq_mhz() + off;
                                if (off) has_offset = true;
                                if (off < -CHIP_MAX_MHZ || off > CHIP_MAX_MHZ ||
                                    target <= 0 || target > gates::max_freq() ||
                                    board::clamp_freq(target) != target) {
                                    restore = false;
                                    break;
                                }
                            }
                        }
                        if (restore && has_offset) {
                            memcpy(manual_candidate, cfg.manual_chip_off,
                                   sizeof(manual_candidate));
                            if (!apply_live_offsets(manual_candidate)) continue;
                            manual_candidate_pending = true;
                            manual_point_validated = false;
                            ESP_LOGI(TAG, "Revalidating saved manual per-chip profile");
                        } else {
                            float chip_ghs = r.ghs;
                            if (!tune_chips(board::freq_mhz(), chip_ghs,
                                            true, manual_candidate)) {
                                manual_point_validated = false;
                                continue;
                            }
                            bool changed = false;
                            for (int i = 0; i < AF_NUM_ASICS; i++)
                                if (manual_candidate[i]) changed = true;
                            // At the effective frequency cap there may be no
                            // upward candidates; don't waste another 360 s
                            // validating an all-zero profile.
                            if (changed) {
                                manual_candidate_pending = true;
                                manual_point_validated = false;
                            }
                        }
                    }
                }
                // After completing (or skipping) the positive search, try one
                // weak ASIC at a lower effective frequency, even with saved offsets.
                // when the effective ceiling leaves no upward headroom.
                if (at_target && cfg.manual_chip_tune && manual_chips_attempted &&
                    !manual_candidate_pending && !manual_weak_checked) {
                    manual_weak_checked = true;
                    bool accepted = false;
                    if (!trial_manual_weak_chip(board::freq_mhz(), r,
                                                manual_candidate, accepted)) {
                        manual_profile_applied = false;
                        manual_point_validated = false;
                        continue;
                    }
                    if (accepted) {
                        manual_candidate_pending = true;
                        manual_point_validated = false;
                    }
                }
                continue;
            }

            // A failed watch window invalidates any saved approval for this
            // exact chain point, even if a chip offset is retried first.
            if (cfg.manual_valid_freq == target_freq &&
                cfg.manual_valid_mv == target_mv &&
                cfg.manual_valid_cap == cfg.power_cap_w) {
                cfg.manual_valid_freq = 0;
                cfg.manual_valid_mv = 0;
                cfg.manual_valid_cap = 0;
                cfg.manual_base_proof = 0;
                settings::save();
                ESP_LOGW(TAG, "Invalidated manual high-clock approval after %s", verdict_text(r.verdict));
            }

            if (manual_candidate_pending) {
                // Never restore a higher load after a power/thermal failure.
                // Restore only an actually measured same-point RAM snapshot.
                bool restore = r.verdict == Verdict::Errors && good_f != 0 &&
                    good_f == board::freq_mhz() && good_mv == board::core_mv() &&
                    good_cap == cfg.power_cap_w && g_state.temp_ok && g_state.vr_temp_ok &&
                    isfinite(g_state.pin) && g_state.pin > 0 && g_state.pin < power_ceiling() * 0.95f &&
                    g_state.chip_temp_max < CONFIG_AF_MAX_CHIP_TEMP - THERMAL_MARGIN_C &&
                    g_state.vr_temp < board::limits().vr_ceil_c - THERMAL_MARGIN_C;
                for (int i = 0; i < AF_NUM_ASICS && restore; i++) {
                    const int f = (int)good_f + manual_good[i];
                    if (board::clamp_freq(f) != f) restore = false;
                }
                manual_candidate_pending = false;
                manual_point_validated = false;
                manual_skip_chip_recovery = true;
                if (restore) {
                    if (!apply_live_offsets(manual_good)) continue;
                    good_f = 0; // require another full window; no endless retry
                    ESP_LOGW(TAG, "Failed chip trial: restoring last measured offsets");
                    snprintf(g_state.tuner.chip_result, sizeof(g_state.tuner.chip_result),
                             "Restored last measured per-chip clocks; revalidating");
                    continue;
                }
                // No proven safe same-point rollback: fall through to chain backoff.
                good_f = 0;
            }

            // On a chip-specific error, try lowering that ASIC alone before the
            // whole chain. The trial is not saved until a full window passes.
            if (r.verdict == Verdict::Errors && cfg.manual_chip_tune &&
                !manual_skip_chip_recovery && asic::PER_CHIP_CLOCK && !board::is_rev7()) {
                int worst = -1;
                float worst_err = miner::window_worst_chip_err(&worst);
                if (worst >= 0 && worst < g_state.chips_detected &&
                    worst < AF_NUM_ASICS && worst_err > MAX_ERR_PCT) {
                    int8_t trial[AF_NUM_ASICS] = {};
                    for (int i = 0; i < AF_NUM_ASICS; ++i)
                        trial[i] = (int8_t)asic::chip_offset(i);
                    const int next = (int)trial[worst] - CHIP_STEP;
                    const int target = (int)board::freq_mhz() + next;
                    if (next >= -CHIP_MAX_MHZ && board::clamp_freq(target) == target) {
                        trial[worst] = (int8_t)next;
                        memcpy(manual_candidate, trial, sizeof(trial));
                        if (!apply_live_offsets(manual_candidate)) continue;
                        manual_candidate_pending = true;
                        manual_point_validated = false;
                        snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
                                 "Testing manual chip %d at %+d MHz offset", worst + 1, next);
                        ESP_LOGW(TAG, "%s", g_state.tuner.note);
                        continue;
                    }
                }
            }

            g_state.tuner.phase = TunerPhase::Backoff;
            const uint16_t current = board::freq_mhz();
            int low_effective = current;
            for (int i = 0; i < AF_NUM_ASICS; i++) {
                const int f = (int)current + asic::chip_offset(i);
                if (f < low_effective) low_effective = f;
            }
            const uint16_t lower = board::clamp_freq(low_effective - FREQ_STEP);
            if (lower >= current) {
                ESP_LOGE(TAG, "Manual tune failed at minimum frequency: %s",
                         verdict_text(r.verdict));
                tuning_fault("Manual tuning unstable at minimum frequency");
                manual_profile_applied = false;
                manual_point_validated = false;
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
            s_hold = lower;
            int8_t zero[AF_NUM_ASICS] = {};
            good_f = 0;
            manual_candidate_pending = false;
            manual_chips_attempted = false;
            manual_weak_checked = false;
            manual_point_validated = false;
            manual_skip_chip_recovery = false;
            manual_ramp_blocked = false;
            manual_chip_blocked = false;
            snprintf(g_state.tuner.note, sizeof(g_state.tuner.note),
                     "Manual %s: backing off to %u MHz", verdict_text(r.verdict), lower);
            ESP_LOGW(TAG, "%s", g_state.tuner.note);
            if (!apply(lower, board::core_mv()) || !apply_live_offsets(zero)) {
                tuning_fault("Manual backoff could not be applied");
                manual_profile_applied = false;
            } else {
                // Save the reduced request (not an approved point) across reboots. The operator may
                // explicitly raise the clock again, but a crash cannot undo it.
                cfg.freq_mhz = lower;
                settings::save();
            }
            continue;
        }

        // Leaving manual mode: clear any uncommitted trial offsets before
        // the automatic controller restores its own saved clock profile.
        if (manual_profile_applied) {
            int8_t zero[AF_NUM_ASICS] = {};
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
            if (board::is_powered()) {
                if (!apply(board::clamp_freq(fminf(board::freq_mhz(), commissioning::safe_start_freq())),
                           board::clamp_mv(fminf(board::core_mv(), commissioning::safe_start_mv())))) {
                    tuning_fault("Automatic baseline transition failed");
                    continue;
                }
            }
#endif
            if (!apply_live_offsets(zero)) continue;
        }
        good_f = 0;
        manual_profile_applied = false;
        manual_point_validated = false;
        manual_candidate_pending = false;

        if (!board::is_powered() || !g_state.pool_connected) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
        // A stored lock may only describe the currently running measured point;
        // never jump to another saved automatic OC after a mode/power change.
        bool matches_running = cfg.tuned_freq == board::freq_mhz() && cfg.tuned_mv == board::core_mv();
        for (int i = 0; i < AF_NUM_ASICS && matches_running; i++)
            matches_running = cfg.chip_off[i] == asic::chip_offset(i);
        if (cfg.tuned_freq && !matches_running) s_restart = true;
#endif
        if (s_restart) {
            s_restart = false;
            auto_fresh_prepared = false;
            cfg.tuned_freq = cfg.tuned_mv = 0;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
            if (!apply(board::clamp_freq(fminf(board::freq_mhz(), commissioning::safe_start_freq())),
                       board::clamp_mv(fminf(board::core_mv(), commissioning::safe_start_mv())))) {
                tuning_fault("Automatic restart baseline failed");
                continue;
            }
#endif
            clear_offsets();
            settings::save();
            g_state.tuner = TunerState();
        }

        uint16_t best_f = board::freq_mhz(), best_mv = board::core_mv();
        float best_ghs = 0;
        bool climbed = false;  // this search measured its own lock; a restored one didn't

        if (!cfg.tuned_freq) {
            if (!auto_fresh_prepared) {
                // Entering automatic tuning with no VALIDATED lock: never begin
                // a new search at the prior manual overclock. Prepare once so
                // an unstable starting point may be retried below stock.
                const uint16_t start_f = board::clamp_freq(
                    cfg.freq_mhz < commissioning::safe_start_freq() ? cfg.freq_mhz : commissioning::safe_start_freq());
                const uint16_t start_mv = board::clamp_mv(
                    cfg.core_mv < commissioning::safe_start_mv() ? cfg.core_mv : commissioning::safe_start_mv());
                if (!apply(start_f, start_mv)) {
                    tuning_fault("Automatic safe starting point could not be applied");
                    vTaskDelay(pdMS_TO_TICKS(2000));
                    continue;
                }
                // Only clear after returning to the safe starting clock.
                if (any_offset()) { clear_offsets(); settings::save(); }
                int8_t zero[AF_NUM_ASICS] = {};
                if (!apply_live_offsets(zero)) continue;
                auto_fresh_prepared = true;
                best_f = board::freq_mhz();
                best_mv = board::core_mv();
            }
            g_state.tuner.phase = TunerPhase::WarmUp;
            note("Starting search from %.0f MHz", best_f);
            fresh_readout();
            if (!climb(best_f, best_mv, best_ghs)) continue;
            climbed = true;
            if (best_ghs <= 0) {
                // Nothing was stable, not even the start point: start lower and climb
                // again, rather than locking a point that was never measured.
                uint16_t lower = board::clamp_freq(best_f - 2 * FREQ_STEP);
                if (lower < best_f) {
                    note("Start point unstable, retrying from %.0f MHz", lower);
                    if (!apply(lower, best_mv)) {
                        auto_fresh_prepared = false;
                        tuning_fault("Automatic start-point backoff failed");
                    }
                    continue;
                }
                note("Unstable even at %.0f MHz", best_f);
                // Never save a lock that has not passed a stable measurement.
                auto_fresh_prepared = false;
                tuning_fault("Automatic tune unstable at minimum frequency");
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
            if (!apply(best_f, best_mv)) {
                tuning_fault("Automatic best-point restoration failed");
                continue;
            }
            if (!trim(best_f, best_mv, best_ghs)) continue;
            Result final_point = measure(WARMUP_S / 2, WINDOW_S, MAX_ERR_PCT, WORST_CHIP_PCT);
            if (final_point.verdict == Verdict::Aborted) continue;
            if (final_point.verdict != Verdict::Stable) {
                tuning_fault("Automatic final point failed validation");
                continue;
            }
            best_f = board::freq_mhz();
            best_mv = board::core_mv();
            best_ghs = final_point.ghs;
            lock_point(best_f, best_mv, best_ghs);
            if (!tune_chips(best_f, best_ghs)) continue;
        } else {
            // Gamma only reaches this branch when the saved lock matches the
            // running point. Watch/revalidate rather than reapplying it.
#if !CONFIG_AF_BOARD_NERDOCTAXEGAMMA
            if (!apply(cfg.tuned_freq, cfg.tuned_mv)) {
                tuning_fault("Saved automatic operating point could not be applied");
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
            if (!set_offsets(cfg.chip_off)) continue;
#endif
            best_f = board::freq_mhz();
            best_mv = cfg.tuned_mv;
        }

        // Phase 3: watch. Back off one step if the point stops being stable.
        g_state.tuner.phase = TunerPhase::Locked;
        g_state.tuner.best_freq = best_f;
        g_state.tuner.best_mv = best_mv;
        bool weak_chip_checked = false;
        while (!should_abort()) {
            snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Locked %u MHz @ %u mV", best_f, best_mv);
            Result r = measure(0, WATCH_WINDOW_S, WATCH_MAX_ERR_PCT, WATCH_WORST_CHIP_PCT);
            if (r.verdict == Verdict::Aborted) break;
            peaks(r);
            if (r.verdict == Verdict::Stable) {
                if (r.ghs > 0) g_state.tuner.best_ghs = r.ghs;
                // After the first stable watch, test one clearly underperforming
                // ASIC at a lower clock. No saved offsets change on failure.
                if (!weak_chip_checked) {
                    weak_chip_checked = true;
                    if (!try_weak_chip_downclock(best_f, r)) break;
                    continue; // trial window is not a fresh sample of the restored lock
                }
                int slow = slow_raised_chip(best_f);
                if (slow >= 0) lower_chip(slow, "Slow");
                continue;
            }
            int wc = -1;
            miner::window_worst_chip_err(&wc);
            // Do not remove a negative offset after error drift: that would
            // increase the frequency of the failing ASIC. Back off instead.
            if (r.verdict == Verdict::Errors && wc >= 0 && wc < AF_NUM_ASICS && cfg.chip_off[wc] > 0) {
                lower_chip(wc, "Drift");  // a raised chip is the likely cause: not the chain
                continue;
            }
            g_state.tuner.phase = TunerPhase::Backoff;
            if (climbed) wall(verdict_wall(r.verdict), best_f, best_mv, true);  // the lock itself failed: that is the wall now
            best_f = board::clamp_freq((int)board::freq_mhz() - FREQ_STEP);
            if (best_f >= board::freq_mhz()) { tuning_fault("Automatic backoff reached minimum"); break; }
            snprintf(g_state.tuner.note, sizeof(g_state.tuner.note), "Drift (%s): backing off to %u MHz",
                     verdict_text(r.verdict), best_f);
            ESP_LOGW(TAG, "%s", g_state.tuner.note);
            if (!apply(best_f, board::core_mv())) { tuning_fault("Automatic backoff failed"); break; }
            Result backoff = measure(WARMUP_S / 2, WINDOW_S, MAX_ERR_PCT, WORST_CHIP_PCT);
            if (backoff.verdict == Verdict::Aborted) break;
            if (backoff.verdict != Verdict::Stable) { tuning_fault("Automatic backoff unstable"); break; }
            lock_point(board::freq_mhz(), board::core_mv(), backoff.ghs);
            g_state.tuner.phase = TunerPhase::Locked;
        }
    }
}

namespace tuner {
void start()
{
    if (xTaskCreate(tuner_task, "tuner", 4096, NULL, 4, NULL) != pdPASS) ESP_LOGE(TAG, "could not start tuner task");
}
void restart()
{
    s_hold = 0;
    s_restart = true;
}

void hold(uint16_t mhz)
{
    s_hold = mhz;
    ESP_LOGW(TAG, "holding at or below %u MHz after a fault", mhz);
}
}
