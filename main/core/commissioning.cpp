#include "core/commissioning.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "core/board.h"
#include "core/board_config.h"
#include "core/settings.h"
#include "core/gates.h"
#include "asic/bm13xx.h"

static const char *TAG = "commission";

namespace commissioning {
static char s_signature[80] = "";
static bool s_approved = false;
static Cooling s_cooling = Cooling::Unknown;

static void reset_unapproved_tuning()
{
    if (!board::regulator_detect_ok()) return;
    Settings &c = settings::get();
    bool changed = false;
    const uint16_t f = safe_start_freq(), v = safe_start_mv();
    if (c.oc_warning_rev) c.oc_warning_rev = 0, changed = true;
    if (c.overclock) c.overclock = false, changed = true;
    if (c.freq_mhz > f) c.freq_mhz = f, changed = true;
    if (c.core_mv > v) c.core_mv = v, changed = true;
    bool auto_incompatible = c.tuned_freq > f || c.tuned_mv > v;
    for (int i = 0; i < AF_NUM_ASICS; ++i)
        if (c.tuned_freq && (int)c.tuned_freq + c.chip_off[i] > f) auto_incompatible = true;
    if (auto_incompatible) {
        c.tuned_freq = c.tuned_mv = 0;
        memset(c.chip_off, 0, sizeof(c.chip_off));
        changed = true;
    }
    if (c.manual_valid_freq > f || c.manual_valid_mv > v) {
        c.manual_valid_freq = c.manual_valid_mv = c.manual_valid_cap = 0;
        c.manual_base_proof = 0;
        changed = true;
    }
    // Keep historical manual offsets for measured restoration at the exact point;
    // they are not applied on boot in manual mode.
    int8_t zero[AF_NUM_ASICS] = {};
    if (auto_incompatible || !c.autotune || !c.tuned_freq)
        asic::set_chip_offsets(zero, false);
    if (changed) {
        ESP_LOGW(TAG, "OC policy reset: constrained active clocks/offsets to factory limits");
        settings::save_later();
    }
}

void inspect()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    // The model is build-selected. The VR ID must be verified by PMBus and GPIO3.
    snprintf(s_signature, sizeof(s_signature), "%s|%s|%u|%s", AF_BOARD_ID,
             board::detected_regulator(), (unsigned) AF_NUM_ASICS, asic::MODEL);
    s_approved = false;
    s_cooling = Cooling::Unknown;
    nvs_handle_t h;
    if (nvs_open("af_hwguard", NVS_READONLY, &h) == ESP_OK) {
        uint8_t version = 0, saved_cooling = 0;
        char saved_sig[sizeof(s_signature)] = "";
        size_t n = sizeof(saved_sig);
        const bool match = nvs_get_u8(h, "rev", &version) == ESP_OK && version == 1 &&
            nvs_get_u8(h, "cooling", &saved_cooling) == ESP_OK &&
            nvs_get_str(h, "identity", saved_sig, &n) == ESP_OK &&
            !strcmp(saved_sig, s_signature) &&
            (saved_cooling == (uint8_t) Cooling::Air || saved_cooling == (uint8_t) Cooling::Liquid);
        nvs_close(h);
        if (match && board::regulator_detect_ok()) {
            s_cooling = (Cooling) saved_cooling;
            s_approved = true;
            const Settings &c = settings::get();
            if (c.oc_warning_rev != gates::OC_WARNING_REV || !c.overclock)
                reset_unapproved_tuning();
        }
    }
    if (!s_approved)
        ESP_LOGW(TAG, "ASIC power locked: confirm detected hardware and cooling in System; detected %s", s_signature);
    else
        ESP_LOGI(TAG, "hardware confirmed: %s (%s)", s_signature, s_cooling == Cooling::Air ? "air" : "liquid");
#else
    // Other board families are outside this limited beta's detection scope.
    s_approved = true;
#endif
}

bool approved() { return s_approved; }
bool is_air() { return s_approved && s_cooling == Cooling::Air; }
Cooling cooling() { return s_cooling; }
const char *signature() { return s_signature; }
const char *regulator()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    return board::detected_regulator();
#else
    return "not supported in this beta";
#endif
}

uint16_t air_freq_limit()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (is_air() && board::regulator_detect_ok())
        return !strcmp(board::detected_regulator(), "TPS53667") ? 700 : AF_STOCK_FREQ_MHZ;
#endif
    return 0;
}
uint16_t air_mv_limit()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (is_air() && board::regulator_detect_ok())
        return !strcmp(board::detected_regulator(), "TPS53667") ? 1210 : AF_STOCK_MV;
#endif
    return 0;
}

uint16_t safe_start_freq()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    // Hardware cooling cannot be sensed electronically: require stored human
    // confirmation *and* a PMBus/strap regulator match before using a higher
    // hardware-specific start. An unconfirmed unit never powers its ASICs.
    if (s_approved && board::regulator_detect_ok() &&
        (s_cooling == Cooling::Air || s_cooling == Cooling::Liquid) &&
        !strcmp(board::detected_regulator(), "TPS53667")) return 700;
#endif
    return AF_STOCK_FREQ_MHZ;
}

uint16_t safe_start_mv()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (s_approved && board::regulator_detect_ok() &&
        (s_cooling == Cooling::Air || s_cooling == Cooling::Liquid) &&
        !strcmp(board::detected_regulator(), "TPS53667")) return 1210;
#endif
    return AF_STOCK_MV;
}

bool confirm(const char *sig, Cooling cooling)
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (s_approved || !board::regulator_detect_ok() || !sig || strcmp(sig, s_signature) ||
        (cooling != Cooling::Air && cooling != Cooling::Liquid)) return false;
    nvs_handle_t h;
    if (nvs_open("af_hwguard", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t ok = nvs_set_u8(h, "rev", 1);
    if (ok == ESP_OK) ok = nvs_set_str(h, "identity", s_signature);
    if (ok == ESP_OK) ok = nvs_set_u8(h, "cooling", (uint8_t)cooling);
    if (ok == ESP_OK) ok = nvs_commit(h);
    nvs_close(h);
    if (ok != ESP_OK) return false;

    s_cooling = cooling;
    s_approved = true;
    {
        // Never inherit old OC clocks on a newly commissioned hardware profile.
        Settings &c = settings::get();
        c.overclock = false;
        c.oc_warning_rev = 0;
        c.autotune = false; // explicitly opt back into autotune after checking cooling
        c.freq_mhz = safe_start_freq();
        c.core_mv = safe_start_mv();
        c.tuned_freq = c.tuned_mv = 0;
        c.manual_valid_freq = c.manual_valid_mv = c.manual_valid_cap = 0;
        c.manual_base_proof = 0;
        c.manual_profile_freq = c.manual_profile_mv = c.manual_profile_cap = 0;
        for (int i = 0; i < AF_NUM_ASICS; ++i) c.chip_off[i] = c.manual_chip_off[i] = 0;
        c.chip_tune = c.manual_chip_tune = false;
        if (cooling == Cooling::Air) {
            c.fan_mode[0] = c.fan_mode[1] = 0;
            if (c.fan_min_pct < 50) c.fan_min_pct = 50;
        }
        settings::save();
    }
    ESP_LOGW(TAG, "human approved hardware %s; cooling %s; reboot required", s_signature,
             cooling == Cooling::Air ? "AIR (factory start)" : "LIQUID");
    return true;
#else
    (void)sig; (void)cooling;
    return false;
#endif
}
} // namespace commissioning
