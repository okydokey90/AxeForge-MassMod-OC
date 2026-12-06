// The NerdQaxe family: NerdQaxe++ (rev5.1/rev6: TPS53647, rev7: TPS546 stack),
// NerdQAxe+, NerdOctaxe+, NerdOctaxe-g, NerdQX and the Bitfortun BS-1. They share the ESP32 module,
// regulator wiring, fans and board sensors; board_config.h holds what differs.
// The NerdAxe and the Supra Hex have their own files; exactly one is compiled.
#include "core/board_config.h"
#if AF_NQ_FAMILY

#include "board.h"

#include <math.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "asic/bm13xx.h"
#include "core/settings.h"
#include "core/commissioning.h"
#include "core/gates.h"
#include "core/monitor.h"
#include "core/state.h"
#include "hw/i2c_bus.h"
#include "hw/sensors.h"
#include "hw/tmp451.h"
#include "hw/tps53647.h"
#include "hw/tps546.h"

static const char *TAG = "board";

#define PIN_VR_EN GPIO_NUM_10
#define PIN_LDO_EN GPIO_NUM_13
#define PIN_ASIC_RST GPIO_NUM_1

#define PIN_VR_DETECT GPIO_NUM_3  // NerdOctaxe-g rev3.0+: strapped high for a TPS53667
#define G67_4PH_FREQ 600          // settings.cpp's NerdOctaxe-g defaults
#define G67_4PH_MV 1150

#define START_DIFFICULTY AF_ASIC_DIFF_MAX
#if AF_ASIC_BM1368
#define NO_CHIPS_TEXT "No BM1368 chips answered"
#elif AF_ASIC_BM1373
#define NO_CHIPS_TEXT "No BM1373 chips answered"
#else
#define NO_CHIPS_TEXT "No BM1370 chips answered"
#endif

// The TMP1075s sit on the PCB next to the chips; the die runs ~10 C hotter.
// The NerdQaxe++ adds this on rev7 only; rev <= 6 reports the raw sensor (PR #6).
#define REV7_DIE_TEMP_OFFSET 10.0f

static bool s_powered = false;
static bool s_rev7 = false;
static int s_phases = AF_VR_PHASES, s_imax = AF_VR_IMAX_A;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
static bool s_reg_id_ok = false, s_reg_id_seen = false, s_reg_id_match = false, s_reg_id_67 = false;
#endif
static float s_ifault = AF_VR_IFAULT_A;
[[maybe_unused]] static float s_vr_offset = 0;  // the TPS53667 board's VR sensor reads low
static uint16_t s_max_mv = CONFIG_AF_MAX_CORE_MV;
static int s_die_sensors = 0;  // chips with a TMP451 die reading
static board::Limits s_limits = {CONFIG_AF_MAX_FREQ_MHZ, CONFIG_AF_MAX_POWER_W, CONFIG_AF_MAX_VR_TEMP,
                                 CONFIG_AF_CRIT_VR_TEMP};
#if AF_DETECT_REV7
static const board::Limits REV7_LIMITS = {CONFIG_AF_REV7_MAX_FREQ_MHZ, CONFIG_AF_REV7_MAX_POWER_W,
                                          CONFIG_AF_REV7_MAX_VR_TEMP, CONFIG_AF_REV7_CRIT_VR_TEMP};
#endif
static SemaphoreHandle_t s_lock;  // monitor and tuner both drive power

namespace {
struct Guard {
    Guard() { xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); }
    ~Guard() { xSemaphoreGiveRecursive(s_lock); }
};
}
static uint16_t s_mv = 0;
static uint16_t s_freq = 0;

static void out_pin(gpio_num_t pin, int level)
{
    gpio_reset_pin(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, level);
}

namespace board {

const Limits &limits() { return s_limits; }
bool is_rev7() { return s_rev7; }
const char *detected_regulator()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (!s_reg_id_seen) return "Unknown (PMBus ID unavailable)";
    return s_reg_id_67 ? "TPS53667" : "TPS53647";
#else
    return s_rev7 ? "TPS546" : "TPS53647";
#endif
}
bool regulator_detect_ok()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    return s_reg_id_ok;
#else
    return true;
#endif
}
const char *regulator_detect_issue()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (!s_reg_id_seen) return "Regulator did not return a recognized PMBus device ID";
    if (!s_reg_id_match) return "Regulator ID conflicts with board revision strap (GPIO3)";
    return "None";
#else
    return "Not applicable to this board";
#endif
}

uint16_t clamp_mv(int mv)
{
    if (mv < CONFIG_AF_MIN_CORE_MV) mv = CONFIG_AF_MIN_CORE_MV;
    if (mv > gates::max_mv()) mv = gates::max_mv();  // stock limit, or the envelope when overclocked
    return (uint16_t) mv;
}

uint16_t max_mv() { return s_max_mv; }

uint16_t clamp_freq(int mhz)
{
    if (mhz < AF_MIN_FREQ_MHZ) mhz = AF_MIN_FREQ_MHZ;
    if (mhz > gates::max_freq()) mhz = gates::max_freq();
    return (uint16_t) mhz;
}

Error init_hardware()
{
    s_lock = xSemaphoreCreateRecursiveMutex();
    out_pin(PIN_VR_EN, 0);
    out_pin(PIN_LDO_EN, 0);
    out_pin(PIN_ASIC_RST, 0);

    if (i2c_bus::init() != ESP_OK) return Error::NoRegulator;
    fan::init();
    fan::set_pct(0, 100);
    fan::set_pct(1, 100);
    temp::detect();
    asic::uart_init();
    ESP_LOGI(TAG, "%s: %d x %s", AF_BOARD_NAME, AF_NUM_ASICS, asic::MODEL);

#if AF_DETECT_REV7
    if (tps546::detect()) {
        s_rev7 = true;
        s_limits = REV7_LIMITS;
        ESP_LOGI(TAG, "rev7 board (TPS546) - limits %u MHz / %.0f W", s_limits.max_freq_mhz, s_limits.max_power_w);
    }
#endif
#if AF_DETECT_TPS53667
    // the strap has a pull-down: boards before rev3.0 read low (TPS53647)
    gpio_reset_pin(PIN_VR_DETECT);
    gpio_set_direction(PIN_VR_DETECT, GPIO_MODE_INPUT);
    gpio_set_pull_mode(PIN_VR_DETECT, GPIO_PULLDOWN_ONLY);
    vTaskDelay(pdMS_TO_TICKS(1));
    if (gpio_get_level(PIN_VR_DETECT)) {
        s_phases = 6;
        s_imax = 240;
        s_ifault = 235;
        s_vr_offset = 8;
        s_limits.max_power_w = CONFIG_AF_G67_MAX_POWER_W;
        s_limits.max_freq_mhz = CONFIG_AF_G67_MAX_FREQ_MHZ;
        // the stock firmware's 6-phase starting point; only while the settings
        // still hold the 4-phase defaults, a point the user picked is kept
        Settings &c = settings::get();
        if (c.freq_mhz == G67_4PH_FREQ && c.core_mv == G67_4PH_MV) {
            c.freq_mhz = 700;
            c.core_mv = 1210;
        }
        ESP_LOGI(TAG, "TPS53667 board (6 phases) - limits %u MHz / %.0f W", s_limits.max_freq_mhz, s_limits.max_power_w);
    } else {
        ESP_LOGI(TAG, "TPS53647 board (4 phases) - limits %u MHz / %.0f W", s_limits.max_freq_mhz, s_limits.max_power_w);
    }
#endif
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    // First-boot read-only PMBus identification, before the ASIC core rail is
    // enabled. The controller may require its auxiliary LDO to answer I2C;
    // maintain VR_EN=0 and ASIC_RST=0 throughout this probe.
    gpio_set_level(PIN_VR_EN, 0);
    gpio_set_level(PIN_ASIC_RST, 0);
    gpio_set_level(PIN_LDO_EN, 1);
    vTaskDelay(pdMS_TO_TICKS(120));
    s_reg_id_seen = tps53647::detect(); // MFR_44_DEVCODE, no regulator configuration
    s_reg_id_67 = s_reg_id_seen && tps53647::is_tps53667();
    s_reg_id_match = s_reg_id_seen && (s_reg_id_67 == (s_phases == 6));
    s_reg_id_ok = s_reg_id_seen && s_reg_id_match;
    gpio_set_level(PIN_LDO_EN, 0);
    if (!s_reg_id_ok) {
        ESP_LOGE(TAG, "regulator identification FAILED: %s; strap expects %s, PMBus reports %s",
                 regulator_detect_issue(), s_phases == 6 ? "TPS53667" : "TPS53647", detected_regulator());
        return Error::NoRegulator; // web UI remains available for visual guidance
    }
    ESP_LOGI(TAG, "regulator verified by PMBus ID and strap: %s", detected_regulator());
#endif
    s_die_sensors = tmp451::start();
#ifdef AF_NO_MUX_MAX_FREQ
    if (s_die_sensors == 0) {
        // the QX is told apart from a NerdQaxe++ by its die sensor mux
        s_limits.max_freq_mhz = AF_NO_MUX_MAX_FREQ;
        s_max_mv = AF_NO_MUX_MAX_MV;
        ESP_LOGE(TAG, "no die temperature mux: not a NerdQX? limited to %u MHz / %u mV", AF_NO_MUX_MAX_FREQ,
                 AF_NO_MUX_MAX_MV);
    }
#endif
    g_state.board_rev7 = s_rev7;
    // without a working chip sensor there is no over-temperature protection, unless
    // the board reads the chip from its regulator (BS-1), which the power-up checks
    if (temp::count() == 0 && s_die_sensors == 0 && !AF_CHIP_TEMP_FROM_VR) return Error::NoTempSensor;
    return Error::None;
}

static Error power_up_once(uint16_t freq, uint16_t mv, bool last_try);

// A chip that misses the count still hashes, but without an address of its own it
// shares chip 1's: repeated nonces and a nonsense hash counter. Seen when powering
// back up after a cut; a fresh power cycle finds all of them again.
#define POWER_UP_TRIES 3

Error power_up(uint16_t freq, uint16_t mv)
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (monitor::critical_latched()) return Error::SafetyLocked;
    if (!commissioning::approved() || !regulator_detect_ok()) {
        ESP_LOGE(TAG, "ASIC power inhibited: board confirmation or regulator verification pending");
        return Error::Unconfirmed;
    }
    if (commissioning::is_air()) {
        // Air-cooled beta requires two fans with live tach feedback. Keep
        // ASIC core power OFF if either is missing or stalled at startup.
        fan::set_pct(0, 100);
        fan::set_pct(1, 100);
        vTaskDelay(pdMS_TO_TICKS(2500));
        for (int i = 0; i < 2; ++i) {
            uint16_t rpm = fan::rpm(i);
            if (rpm < 300) {
                ESP_LOGE(TAG, "Air cooling fan %d failed startup check (%u RPM), not powering ASICs", i+1, rpm);
                monitor::record_critical_fault("Required air fan failed startup check");
                return Error::AirFanFault;
            }
        }
    }
#endif
    Guard g;
    const int tries = monitor::fault_reset_in_progress() ? 1 : POWER_UP_TRIES;
    for (int i = 1;; i++) {
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
        if (monitor::critical_latched()) return Error::SafetyLocked;
#endif
        Error e = power_up_once(freq, mv, i == tries);
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
        if (e != Error::None) {
            shutdown();
            monitor::record_critical_fault(error_text(e));
            return e;
        }
        if (i == tries && g_state.chips_detected != AF_NUM_ASICS) {
            shutdown();
            monitor::record_critical_fault("Incomplete ASIC chain at startup");
            return Error::ChipMissing;
        }
#endif
        bool short_chain = e == Error::ChipMissing || (e == Error::None && g_state.chips_detected < AF_NUM_ASICS);
        if (!short_chain || i == tries) return e;
        ESP_LOGW(TAG, "%d of %d chips answered: power cycling (try %d of %d)", g_state.chips_detected, AF_NUM_ASICS,
                 i + 1, tries);
        shutdown();
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

static Error power_up_once(uint16_t freq, uint16_t mv, bool last_try)
{
    freq = clamp_freq(freq);
    mv = clamp_mv(mv);

    read_telemetry();
#if AF_VR_TEMP_FROM_CONTROLLER
    // the regulator's own sensor may only answer once the LDO is on: checked
    // again below, after the regulator is set up and before its output is on
    if (!g_state.temp_ok && !AF_CHIP_TEMP_FROM_VR) {
#else
    if (!g_state.temp_ok || !g_state.vr_temp_ok) {
#endif
        ESP_LOGE(TAG, "temperature sensor not answering, refusing to power up");
        return Error::NoTempSensor;
    }

#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (monitor::fault_reset_in_progress()) {
        if (!g_state.temp_ok || !g_state.vr_temp_ok ||
            !isfinite(g_state.chip_temp_max) || !isfinite(g_state.vr_temp)) return Error::NoTempSensor;
        if (g_state.chip_temp_max >= CONFIG_AF_MAX_CHIP_TEMP || g_state.vr_temp >= s_limits.vr_ceil_c)
            return Error::VrOverTemp;
    }
#endif
    gpio_set_level(PIN_VR_EN, 0);
    gpio_set_level(PIN_LDO_EN, 0);
    gpio_set_level(PIN_ASIC_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(250));

    gpio_set_level(PIN_LDO_EN, 1);
    vTaskDelay(pdMS_TO_TICKS(100));

    uint16_t init_mv = mv > AF_INIT_MV ? mv : AF_INIT_MV;
    if (s_rev7) {
        // TPS546: EN first, then configure; the output turns on with the first VOUT
        gpio_set_level(PIN_VR_EN, 1);
        vTaskDelay(pdMS_TO_TICKS(50));
        if (!tps546::init(tps546::NERDQAXE_REV7) || !tps546::set_core(init_mv / 1000.0f)) {
            tps546::off();
            gpio_set_level(PIN_VR_EN, 0);
            gpio_set_level(PIN_LDO_EN, 0);
            return Error::NoRegulator;
        }
    } else {
        if (!tps53647::init(s_phases, s_imax, s_ifault)) {
            gpio_set_level(PIN_LDO_EN, 0);
            return Error::NoRegulator;
        }
#if AF_DETECT_TPS53667
        // phases and current limits come from the GPIO3 strap: a 6-phase setup on a
        // 4-phase TPS53647 (or the reverse) would leave the regulator unprotected
        if (tps53647::is_tps53667() != (s_phases == 6)) {
            ESP_LOGE(TAG, "GPIO3 strap says %s but the regulator is a %s: not powering up",
                     s_phases == 6 ? "TPS53667" : "TPS53647", tps53647::is_tps53667() ? "TPS53667" : "TPS53647");
            gpio_set_level(PIN_LDO_EN, 0);
            return Error::NoRegulator;
        }
#endif
#if AF_VR_TEMP_FROM_CONTROLLER
        // the controller's first readings after setup can miss (a BS-1 failed its
        // first power-up on every boot this way): give it up to a second
        for (int i = 0; i < 10; i++) {
            read_telemetry();
            if (g_state.temp_ok && g_state.vr_temp_ok) break;
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (!g_state.temp_ok || !g_state.vr_temp_ok) {
            ESP_LOGE(TAG, "temperature sensor not answering, refusing to power up");
            gpio_set_level(PIN_LDO_EN, 0);
            return Error::NoTempSensor;
        }
#endif
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
        if (monitor::critical_latched()) {
            gpio_set_level(PIN_LDO_EN, 0);
            return Error::SafetyLocked;
        }
        if (monitor::fault_reset_in_progress()) {
            float vin = 0, temp_c = 0;
            bool ok = tps53647::peek(&vin, &temp_c);
            const uint8_t si = tps53647::status_iout(), sv = tps53647::status_vout();
            const uint8_t sn = tps53647::status_input(), st = tps53647::status_temp();
            // Off output can legitimately report undervoltage; never ignore
            // input, overcurrent, overvoltage, temperature or missing reads.
            if (!ok || !isfinite(vin) || vin < 11.4f || vin > 12.6f ||
                !isfinite(temp_c) || temp_c >= s_limits.vr_ceil_c ||
                si == 0xff || sv == 0xff || sn == 0xff || st == 0xff ||
                (si & 0x80) || (sv & 0x80) || (sn & 0x94) || (st & 0x80)) {
                gpio_set_level(PIN_LDO_EN, 0);
                return Error::PsuFault;
            }
        }
#endif
        gpio_set_level(PIN_VR_EN, 1);
        if (!tps53647::set_vout(init_mv / 1000.0f)) {
            ESP_LOGE(TAG, "Initial core voltage command failed; cutting ASIC power");
            shutdown();
            return Error::VoutFault;
        }
    }
    s_mv = init_mv;
    s_powered = true;
    vTaskDelay(pdMS_TO_TICKS(500));

    gpio_set_level(PIN_ASIC_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(250));

    int chips = asic::init(freq, AF_NUM_ASICS, START_DIFFICULTY);
    g_state.chips_detected = chips;
    if (chips == 0) {
        shutdown();
        return Error::NoChips;
    }
    if (chips != AF_NUM_ASICS && !last_try) return Error::None;  // power_up() cycles and tries again
    // rev7 stacks the chips in two series domains: a missing chip overvolts its partner
    if (s_rev7 && chips != AF_NUM_ASICS) {
        ESP_LOGE(TAG, "only %d of %d chips answered: not powering a broken stack", chips, AF_NUM_ASICS);
        shutdown();
        return Error::ChipMissing;
    }
    tmp451::enable(true);
    asic::switch_to_fast_baud();
    vTaskDelay(pdMS_TO_TICKS(500));

    if (!set_core_mv(mv)) {
        ESP_LOGE(TAG, "Final core voltage command failed; cutting ASIC power");
        shutdown();
        return Error::VoutFault;
    }
    s_freq = freq;
    g_state.freq_mhz = freq;
    g_state.expected_ghs = (freq * chips + asic::offset_total()) * (float) asic::SMALL_CORES / 1000.0f;
    return Error::None;
}

void shutdown()
{
    Guard g;
    ESP_LOGW(TAG, "shutting down ASIC power");
    tmp451::enable(false);
    if (s_rev7) tps546::off();
    gpio_set_level(PIN_VR_EN, 0);
    vTaskDelay(pdMS_TO_TICKS(500));
    gpio_set_level(PIN_LDO_EN, 0);
    gpio_set_level(PIN_ASIC_RST, 0);
    s_powered = false;
    s_mv = 0;
    g_state.core_mv = 0;
    // telemetry stops updating while off; don't leave the last readings on screen
    g_state.pin = g_state.iin = g_state.vout = g_state.iout = 0;
    fan::set_pct(0, 100);
    fan::set_pct(1, 100);
}

bool set_core_mv(uint16_t mv)
{
    Guard g;
    if (!s_powered || monitor::critical_latched()) return false;
    mv = clamp_mv(mv);
    bool ok = s_rev7 ? tps546::set_core(mv / 1000.0f) : tps53647::set_vout(mv / 1000.0f);
    if (!ok || monitor::critical_latched()) return false;
    s_mv = mv;
    g_state.core_mv = mv;
    return true;
}

bool set_freq_mhz(uint16_t mhz)
{
    Guard g;
    if (!s_powered || monitor::critical_latched()) return false;
    mhz = clamp_freq(mhz);
    if (!asic::set_frequency(mhz) || monitor::critical_latched()) return false;
    s_freq = mhz;
    g_state.freq_mhz = mhz;
    g_state.expected_ghs = (mhz * g_state.chips_detected + asic::offset_total()) * (float) asic::SMALL_CORES / 1000.0f;
    return true;
}

#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
bool verify_core_voltage()
{
    // Provisional readback tolerance, not a new allowed voltage range. The
    // regulator reports in 1/512 V steps; require three consecutive fresh
    // readings within 35 mV of the commanded rail before raising clocks.
    // Release the board lock between samples so the monitor can cut power.
    constexpr float tolerance_v = 0.035f;
    const uint16_t expected = core_mv();
    if (!expected) return false;
    int consecutive = 0;
    for (int i = 0; i < 6; ++i) {
        {
            Guard g;
            if (!s_powered || monitor::critical_latched() || s_mv != expected) return false;
            const float v = tps53647::vout();
            if (!isfinite(v) || v <= 0) {
                ESP_LOGE(TAG, "Core readback invalid at %u mV", expected);
                return false;
            }
            consecutive = fabsf(v - expected / 1000.0f) <= tolerance_v ? consecutive + 1 : 0;
            if (consecutive >= 3) {
                // All status transfers must answer; use the existing critical
                // bit masks, without clearing any regulator fault flags.
                const uint8_t sb = tps53647::status_byte();
                if (sb == 0xff || monitor::critical_latched()) return false;
                const uint8_t si = tps53647::status_iout();
                if (si == 0xff || monitor::critical_latched()) return false;
                const uint8_t sv = tps53647::status_vout();
                if (sv == 0xff || monitor::critical_latched()) return false;
                const uint8_t sn = tps53647::status_input();
                if (sn == 0xff || monitor::critical_latched()) return false;
                const uint8_t st = tps53647::status_temp();
                if (st == 0xff || monitor::critical_latched()) return false;
                if ((si & 0x80) || (sv & 0x90) || (sn & 0x94) || (st & 0x80)) {
                    ESP_LOGE(TAG, "Core readback regulator status: %02x %02x %02x %02x %02x", sb, si, sv, sn, st);
                    return false;
                }
                if (monitor::critical_latched()) return false;
                ESP_LOGI(TAG, "Core readback verified %.3f V for %u mV", v, expected);
                return true;
            }
            if (consecutive) ESP_LOGI(TAG, "Core readback %.3f V for %u mV (sample %d/3 within tolerance)", v, expected, consecutive);
            else ESP_LOGW(TAG, "Core readback %.3f V outside tolerance for %u mV (attempt %d)", v, expected, i + 1);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGE(TAG, "Core readback did not settle at %u mV", expected);
    return false;
}

bool set_live_chip_offsets(const int8_t *offsets)
{
    Guard g;
    if (!s_powered || monitor::critical_latched()) return false;
    return asic::set_chip_offsets(offsets, true) && !monitor::critical_latched();
}
#endif

uint16_t core_mv() { return s_mv; }
uint16_t freq_mhz() { return s_freq; }
bool is_powered() { return s_powered; }

void read_telemetry()
{
    // The board has 1-3 TMP1075s near the chips; chips without their own sensor
    // show the nearest one, flagged. The NerdQX and NerdOctaxe-g also read each
    // die through a TMP451 mux. Those diodes only work while the chips are
    // powered, so before power-up (and if a die reading goes missing) the board
    // sensors stand in. A failed read clears temp_ok; the monitor cuts power if
    // that persists.
    float tmax = 0;
    int n = temp::count();
    // TPS53647 boards measure the regulator with the TMP1075 on its back side
    // (the HX-6 and BS-1 have none there and read the controller), the TPS546
    // reports its own die temperature
#if AF_VR_TEMP_FROM_CONTROLLER
    float vr = tps53647::temperature();
#else
    float vr = s_rev7 ? tps546::temperature() : temp::vr_board() + s_vr_offset;
#endif
#if AF_CHIP_TEMP_FROM_VR
    // no chip sensor found (BS-1): the regulator sits next to the one chip and
    // stands in for it, so the miner still has a temperature to protect it
    bool vr_proxy = n == 0 && s_die_sensors == 0 && !isnan(vr);
#else
    const bool vr_proxy = false;
#endif
    bool ok = n > 0 || s_die_sensors > 0 || vr_proxy;
    float last = NAN;
    const float proxy_offset = s_rev7 ? REV7_DIE_TEMP_OFFSET : AF_PROXY_DIE_OFFSET;
    // each board sensor once per tick (the bus is shared with the TMP451 reader);
    // the hottest stands in for a chip whose die reading is missing
    float area[4];
    float board_max = NAN;
    for (int k = 0; k < n && k < 4; k++) {
        area[k] = temp::asic_area(k);
        if (!isnan(area[k])) area[k] += proxy_offset;
        if (!isnan(area[k]) && (isnan(board_max) || area[k] > board_max)) board_max = area[k];
    }
    for (int i = 0; i < AF_NUM_ASICS; i++) {
        float t = i < s_die_sensors ? tmp451::chip(i) : NAN;
        bool own = !isnan(t);
        if (!own && i < n && i < 4) {
            t = area[i];
            own = s_die_sensors == 0;  // a board sensor is only "own" on boards without die sensors
            last = t;
        } else if (!own) {
            t = s_die_sensors > 0 ? board_max : last;
        }
        if (vr_proxy) t = vr + proxy_offset;
        if (isnan(t)) {
            ok = false;
            t = 0;
        }
        g_state.chip_temp[i] = t;
        g_state.chip_temp_own[i] = own;
        if (t > tmax) tmax = t;
    }
    g_state.chip_temp_max = tmax;
    g_state.temp_ok = ok;
    g_state.fan_rpm[0] = fan::rpm(0);
    g_state.fan_rpm[1] = fan::rpm(1);
    g_state.vr_temp_ok = !isnan(vr);
    g_state.vr_temp = g_state.vr_temp_ok ? vr : 0;
    if (!s_powered) return;
    if (s_rev7) {
        // no input-side sensing on rev7: output power stands in for input power
        g_state.vin = tps546::vin();
        float v = tps546::vout();
        if (!isnan(v)) g_state.vout = v;  // a failed read keeps the last value
        g_state.iout = tps546::iout();
        float p = tps546::pout();
        if (!isnan(p)) g_state.pin = p;
        g_state.iin = g_state.vin > 1 ? g_state.pin / g_state.vin : 0;
        return;
    }
    g_state.vin = tps53647::vin();
    g_state.iin = tps53647::iin();
    g_state.pin = tps53647::pin();
    float v = tps53647::vout();
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    g_state.vout = v; // do not pass stale voltage off as a successful reading
#else
    if (!isnan(v)) g_state.vout = v;
#endif
    g_state.iout = tps53647::iout();
}

Error check_faults()
{
    if (!s_powered) return Error::None;
    uint8_t sb = s_rev7 ? tps546::status_byte() : tps53647::status_byte();
    uint8_t si = s_rev7 ? tps546::status_iout() : tps53647::status_iout();
    uint8_t sv = s_rev7 ? tps546::status_vout() : tps53647::status_vout();
    uint8_t sn = s_rev7 ? tps546::status_input() : tps53647::status_input();
    uint8_t st = s_rev7 ? tps546::status_temp() : tps53647::status_temp();
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (monitor::fault_reset_in_progress() &&
        (sb == 0xff || si == 0xff || sv == 0xff || sn == 0xff || st == 0xff)) return Error::PsuFault;
#endif
    if (sb == 0xff && si == 0xff && sv == 0xff && sn == 0xff && st == 0xff) return Error::PsuFault;
    if (si != 0xff && (si & 0x80)) return Error::OverCurrent;
    if (sv != 0xff && (sv & 0x90)) return Error::VoutFault;
    if (st != 0xff && (st & 0x80)) return Error::VrOverTemp;
    if (sn != 0xff && (sn & 0x94)) return Error::PsuFault;
    return Error::None;
}

const char *error_text(Error e)
{
    switch (e) {
    case Error::None: return "OK";
    case Error::NoRegulator: return "Voltage regulator not found";
    case Error::NoTempSensor: return "Temperature sensor not responding";
    case Error::NoChips: return NO_CHIPS_TEXT;
    case Error::ChipMissing: return "A chip in a stacked voltage domain didn't answer";
    case Error::PsuFault: return "PSU / input voltage fault";
    case Error::OverCurrent: return "Core over-current";
    case Error::VoutFault: return "Core voltage fault";
    case Error::VrOverTemp: return "Regulator over-temperature";
    case Error::Unconfirmed: return "Hardware confirmation required";
    case Error::AirFanFault: return "Air cooling fan missing or tach reading invalid";
    case Error::SafetyLocked: return "Persistent safety lock; inspection/service required";
    }
    return "?";
}

} // namespace board

#endif // AF_NQ_FAMILY
