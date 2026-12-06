#include "gates.h"

#include "core/board.h"
#include "core/commissioning.h"
#include "core/monitor.h"
#include "core/board_config.h"
#include "core/psu.h"
#include "core/settings.h"
#include "sdkconfig.h"
#include <string.h>

#ifndef AF_ENV_POWER_PCT
#define AF_ENV_POWER_PCT 0
#endif
#ifndef AF_ENV_MV
#define AF_ENV_MV 0
#endif
#ifndef AF_ENV_FREQ_MHZ
#define AF_ENV_FREQ_MHZ 0
#endif
#define ABS_MAX_MV 1500  // the top of the Kconfig voltage range

namespace gates {

[[maybe_unused]] static bool has_env() { return AF_ENV_POWER_PCT > 0 || AF_ENV_MV > 0 || AF_ENV_FREQ_MHZ > 0; }

#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
static bool gamma_verified()
{
    return !monitor::critical_latched() && commissioning::approved() && board::regulator_detect_ok() &&
           (commissioning::cooling() == commissioning::Cooling::Air ||
            commissioning::cooling() == commissioning::Cooling::Liquid);
}
static bool gamma_six_phase()
{
    return !strcmp(board::detected_regulator(), "TPS53667");
}
static uint16_t gamma_freq_ceiling()
{
    const uint16_t cap = commissioning::is_air() ? (gamma_six_phase() ? 900 : 750)
                                                 : (gamma_six_phase() ? 1000 : 800);
    return cap < board::limits().max_freq_mhz ? cap : board::limits().max_freq_mhz;
}
static uint16_t gamma_mv_ceiling()
{
    const uint16_t cap = gamma_six_phase() ? 1260 : 1150;
    return cap < board::max_mv() ? cap : board::max_mv();
}
#endif

bool available()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    return gamma_verified() && gamma_freq_ceiling() > commissioning::safe_start_freq();
#else
    // rev7 stacks its chips in series and has its own limits: no known margin
    return has_env() && !board::is_rev7() && !commissioning::is_air();
#endif
}

bool active()
{
    if (!settings::get().overclock || !available()) return false;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    const Settings &c = settings::get();
    if (c.oc_warning_rev != OC_WARNING_REV || !c.power_cap_w ||
        c.power_cap_w > stock_max_power()) return false;
#endif
    psu::Level l = psu::state().level;
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    return l == psu::Level::Ok; // unknown is not electrical headroom
#else
    return l != psu::Level::Weak && l != psu::Level::Bad;
#endif
}

const char *reason()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    const Settings &c = settings::get();
    if (monitor::critical_latched()) return "Safety lock active";
    if (!board::regulator_detect_ok()) return "Regulator identity not verified";
    if (!commissioning::approved()) return "Confirm hardware and cooling in System";
    if (commissioning::cooling() == commissioning::Cooling::Unknown) return "Confirm cooling in System";
    if (!available()) return "No OC envelope for this hardware";
    if (!c.overclock || c.oc_warning_rev != OC_WARNING_REV) return "OC risk acknowledgement required";
    if (!c.power_cap_w || c.power_cap_w > stock_max_power()) return "Set a valid PSU-appropriate power cap";
    switch (psu::state().level) {
        case psu::Level::Unknown: return "Waiting for PSU stability qualification";
        case psu::Level::Weak: return "Paused: PSU voltage sag";
        case psu::Level::Bad: return "Paused: PSU voltage outside limits";
        case psu::Level::Ok: break;
    }
#else
    if (!available()) return "No OC envelope for this hardware";
    if (!settings::get().overclock) return "OC risk acknowledgement required";
    if (!active()) return "Paused: PSU health check";
#endif
    return "OC active";
}

uint16_t env_freq() {
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    return available() ? gamma_freq_ceiling() - stock_max_freq() : 0;
#else
    return available() ? AF_ENV_FREQ_MHZ : 0;
#endif
}
uint16_t env_mv() {
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    return available() && gamma_mv_ceiling() > stock_max_mv() ? gamma_mv_ceiling() - stock_max_mv() : 0;
#else
    return available() ? AF_ENV_MV : 0;
#endif
}
uint8_t env_power_pct()
{
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    return 0; // No experimental power uplift on either Gamma regulator.
#else
    if (!available()) return 0;
    return AF_ENV_POWER_PCT > MAX_POWER_PCT ? MAX_POWER_PCT : AF_ENV_POWER_PCT;
#endif
}

uint16_t stock_max_freq() {
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    const uint16_t f = commissioning::safe_start_freq();
    return f < board::limits().max_freq_mhz ? f : board::limits().max_freq_mhz;
#else
    return board::limits().max_freq_mhz;
#endif
}
uint16_t stock_max_mv() {
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    const uint16_t v = commissioning::safe_start_mv();
    return v < board::max_mv() ? v : board::max_mv();
#else
    return board::max_mv();
#endif
}
float stock_max_power() { return board::limits().max_power_w; }

uint16_t max_freq()
{
#if !CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    const uint16_t air = commissioning::air_freq_limit();
    if (air) return air < stock_max_freq() ? air : stock_max_freq();
#endif
    return stock_max_freq() + (active() ? env_freq() : 0);
}

uint16_t max_mv()
{
#if !CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    const uint16_t air = commissioning::air_mv_limit();
    if (air) return air < stock_max_mv() ? air : stock_max_mv();
#endif
    int mv = stock_max_mv() + (active() ? env_mv() : 0);
    return (uint16_t) (mv > ABS_MAX_MV ? ABS_MAX_MV : mv);
}

float max_power()
{
    return stock_max_power() * (active() ? 1.0f + env_power_pct() / 100.0f : 1.0f);
}

}
