#pragma once
#include <stddef.h>
#include <stdint.h>

#include "core/board_config.h"  // AF_NUM_ASICS

#define AF_MAX_POOLS 4

enum class PoolProto : uint8_t { V1 = 0, V1Tls = 1, V2 = 2 };
enum class PoolMode : uint8_t { Split = 0, Failover = 1 };

struct PoolCfg {
    bool enabled = false;
    char url[64] = "";
    uint16_t port = 3333;
    char user[96] = "";
    char pass[32] = "x";
    PoolProto proto = PoolProto::V1;
    uint8_t weight = 100;     // split mode: share of work in percent
    char sv2_key[64] = "";    // optional SV2 authority pubkey (base58)
};

// Persistent user settings (NVS namespace "axeforge").
struct Settings {
    char wifi_ssid[33] = "";
    char wifi_pass[65] = "";
    char hostname[33] = "";       // empty: stock firmware's name, else axeforge-XXXX

    PoolCfg pools[AF_MAX_POOLS];
    PoolMode pool_mode = PoolMode::Split;
    bool chip_workers = false;     // Stratum V1: each chip submits under its own worker name

    uint16_t freq_mhz = 600;     // stock NerdQaxe++ point
    uint16_t core_mv = 1150;
    bool autotune = true;
    // last stable point found by the tuner, reused on boot
    uint16_t tuned_freq = 0;
    uint16_t tuned_mv = 0;
    // what the tuner looks for: 0 = most hashrate, 1 = most hashrate under
    // power_cap_w, 2 = best efficiency (J/TH)
    uint8_t tune_goal = 0;
    // overclock unlocked (typed confirmation in the UI): the tuner and the manual
    // values may use the board's envelope instead of its stock limits (core/gates.h)
    bool overclock = false;
    uint8_t oc_warning_rev = 0; // Gamma risk acknowledgement; not transferable through backup
    uint16_t power_cap_w = 0;      // 0 = the board's limit
    // per-chip clocks: once locked, the tuner raises each chip on its own;
    // chip_off is each chip's offset (MHz) from the chain clock
    bool chip_tune = true;
    int8_t chip_off[AF_NUM_ASICS] = {};
    // Separate manual-mode per-chip profile.
    // Never overwrite the locked automatic offsets.
    bool manual_chip_tune = false;
    int8_t manual_chip_off[AF_NUM_ASICS] = {};
    // The exact operating point that last passed full manual chip-offset validation.
    // Zero frequency means no validated, restorable manual profile exists.
    uint16_t manual_profile_freq = 0;
    uint16_t manual_profile_mv = 0;
    uint16_t manual_profile_cap = 0;
    // Last fully validated high manual chain clock, stored independently of
    // the automatic tune and the separately validated per-chip offsets.
    uint16_t manual_valid_freq = 0;
    uint16_t manual_valid_mv = 0;
    uint16_t manual_valid_cap = 0;
    uint64_t manual_base_proof = 0; // exact local zero-offset validation fingerprint (Review 3)

    uint8_t fan_target_c = 60;   // PID target for hottest chip
    uint8_t fan_min_pct = 30;
    // per fan header: 0 = auto (temperature loop), 1 = manual duty
    uint8_t fan_mode[2] = {0, 0};
    uint8_t fan_manual[2] = {60, 60};
    uint8_t tiles = 0;             // dashboard telemetry cards: 0 = bars (as before), 1 = gauges
    uint8_t theme = 0;             // 0 = Forge (dark neon), 1 = Paper (e-ink style), 2 = Ember (Bitcoin orange), 3 = DTV (DTV Electronics, First Supporter)
    uint8_t brightness = 100;
    uint8_t screen_off_min = 0;   // backlight off after this many idle minutes, 0 = never

    // display
    uint8_t display_type = 0;      // 0 = 3.5" 480x320, 1 = LilyGo T-Display-S3 320x170
    char pages[12] = "dcbpxs";     // page order, see ui.cpp PAGE_* letters
    uint8_t default_page = 0;      // index into pages
    uint8_t page_rotate_s = 0;     // 0 = off, else seconds per page
    bool rotate_180 = false;

    // clock & weather
    char city[48] = "";
    float lat = 0, lon = 0;        // resolved from city, 0/0 = unset
    bool fahrenheit = false;
    bool clock_24h = true;

    // mempool.space (or a self-hosted instance)
    bool mempool_on = true;
    char mempool_url[64] = "https://mempool.space";

    // solo payout check: 0 = warn only, 1 = don't mine on a pool whose coinbase
    // doesn't pay the address in its username (or keeps more than payout_max_fee %)
    uint8_t payout_mode = 0;
    uint8_t payout_max_fee = 100;  // percent; 100 = no fee limit
    uint8_t chain = 0;             // display only: 0 BTC, 1 BCH; never infer from block explorer

    // advanced chip timing, 0 = the board's default
    uint16_t job_ms = 0;           // new job for the chips every N ms
    uint32_t vr_hz = 0;            // BM1370 version-rolling speed (Hz)

    // notifications
    char discord_url[160] = "";    // https://discord.com/api/webhooks/...
    char tg_token[64] = "";        // Telegram bot token
    char tg_chat[24] = "";         // Telegram chat id
    uint8_t notify_events = 0x3f;  // NOTIFY_* bits

    bool bap_on = true;            // Bitaxe accessory port
    bool eth_only = false;         // Wi-Fi off while the Ethernet cable is in
    bool ble_setup = true;         // Bluetooth Wi-Fi setup while in setup mode

    // after a web update, go back to the previous firmware if the new one
    // crashes at start-up or doesn't mine within 10 minutes
    bool ota_guard = true;
    // install a new GitHub release by itself (checked every 6 h); off = the web UI
    // offers it and the user presses Update now
    bool auto_update = false;

    // electricity price: stop mining while the price is above price_max
    bool price_on = false;
    uint8_t price_src = 0;         // 0 = Energy-Charts day-ahead price, 1 = your own URL
    char price_zone[12] = "DE-LU"; // Energy-Charts bidding zone
    char price_url[128] = "";      // returns JSON with a number (or numeric string)
    char price_path[40] = "";      // dotted path to it, e.g. "state" or "data.0.price"
    float price_max = 15;          // ct/kWh for Energy-Charts, the URL's own unit otherwise

    // what the electricity costs, for the power bill card: per kWh in `currency`;
    // 0 = use the market price from the price mode, if that is on
    bool wallcal_on = false;       // apply only with two valid wall-meter samples
    float wallcal_in1 = 0, wallcal_ac1 = 0; // miner-reported input W, AC wall W
    float wallcal_in2 = 0, wallcal_ac2 = 0;
    float energy_price = 0;
    char currency[5] = "€";

    // quiet hours: a lower clock and capped fans from quiet_from to quiet_to (local hours)
    bool quiet_on = false;
    uint8_t quiet_from = 22;
    uint8_t quiet_to = 7;
    uint8_t quiet_clock_pct = 80;  // of the normal clock, 50..100
    uint8_t quiet_fan_pct = 50;    // fan cap, 20..100
    uint8_t quiet_screen_pct = 10; // screen brightness cap in quiet hours, 0 = screen off
    uint8_t report_hour = 8;       // local hour of the daily report (NOTIFY_REPORT)

    // solar surplus: watts exported to the grid, read from a URL
    bool solar_on = false;
    char solar_url[128] = "";
    char solar_path[40] = "";
    bool solar_invert = false;     // the meter reports import as positive
    uint16_t solar_full_w = 0;     // surplus needed for full power; 0 = the board's power limit
    uint8_t solar_low_pct = 0;     // clock with less surplus, % of normal; 0 = chips off

    // heater mode: full power when it's cold outside, less when it's warm
    bool heater_on = false;
    int8_t heater_cold_c = 5;
    int8_t heater_warm_c = 18;
    uint8_t heater_eco_pct = 60;

    bool pool_auto = false;        // failover: mine on the pool that sees new blocks first

    // Home Assistant over MQTT (auto-discovery)
    bool mqtt_on = false;
    char mqtt_uri[96] = "";        // mqtt://host:1883 or mqtts://host:8883
    char mqtt_user[40] = "";
    char mqtt_pass[64] = "";
    char mqtt_prefix[24] = "homeassistant";
};

// notify_events bits
#define NOTIFY_BLOCK 0x01
#define NOTIFY_BEST 0x02
#define NOTIFY_FAULT 0x04
#define NOTIFY_POOL 0x08
#define NOTIFY_BOOT 0x10
#define NOTIFY_MAINTENANCE 0x20  // clean the heatsink
#define NOTIFY_REPORT 0x40       // the daily report (off by default)

namespace settings {
void load();
void save();
// Checked write of factory tuning settings before an operator-requested fault reset.
bool save_fault_reset_stock(uint16_t freq, uint16_t mv, uint16_t cap);
// For tasks whose stack is in PSRAM, which must never touch flash: the monitor
// task does the save within a second (flush()).
void save_later();
void flush();  // the monitor: a pending save_later()
Settings &get();
// pools are stored as one JSON blob
char *pools_to_json();  // caller frees
void pools_from_json(const char *json);
// A consistent copy of a pool's username (the web server may be rewriting it).
void pool_user(int pool, char *out, size_t len);
// 1-32 letters, digits and hyphens, not starting or ending with a hyphen
bool valid_hostname(const char *h);
// The worker part of a pool user ("address.worker" -> "worker"), or "".
void worker_of(const char *user, char *out, size_t len);
// This miner's worker name on the pool it is mining for.
void own_worker(char *out, size_t len);
}
