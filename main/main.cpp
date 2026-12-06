// AxeForge MassMod OC Edition: NerdOctaxe Gamma only (8x BM1370).

#include <stdio.h>
#include <math.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "sdkconfig.h"
#if !defined(CONFIG_AF_BOARD_NERDOCTAXEGAMMA) || !CONFIG_AF_BOARD_NERDOCTAXEGAMMA
#error "AxeForge MassMod requires CONFIG_AF_BOARD_NERDOCTAXEGAMMA"
#endif

#include "core/board.h"
#include "core/commissioning.h"
#include "core/incidents.h"
#include "core/health.h"
#include "core/board_config.h"
#include "core/logbuf.h"
#include "core/monitor.h"
#include "core/dust.h"
#include "core/energy.h"
#include "core/ota_guard.h"
#include "core/settings.h"
#include "core/state.h"
#include "core/tuner.h"
#include "hw/bap.h"
#include "hw/purifier.h"
#include "asic/bm13xx.h"
#include "mining/stats.h"
#include "net/eth.h"
#include "net/fwupdate.h"
#include "net/notify.h"
#include "net/otp.h"
#include "net/price.h"
#include "net/solar.h"
#include "net/mqtt.h"
#include "mining/miner.h"
#include "net/captive.h"
#include "net/mempool.h"
#include "net/swarm.h"
#include "net/netping.h"
#include "net/weather.h"
#include "net/web.h"
#include "net/wifi.h"
#include "stratum/pools.h"
#include "ui/display.h"
#include "ui/layout_store.h"

static const char *TAG = "main";

MinerState g_state;

#if AF_HEX_FAMILY || AF_BITAXE_FAMILY
// Stock Bitaxe bootloaders have no app rollback. Installed through AxeOS's own
// update page, AxeOS stays in the factory slot: if AxeForge crashes on boot three
// times running, hand the board back to it instead of looping until someone finds
// a USB cable. After a full install the factory slot is AxeForge itself, and
// there is nothing to fall back to.
#define BOOT_FAIL_LIMIT 3
#define BOOT_HEALTHY_S 120

static void fall_back_to_stock(const char *why)
{
    const esp_partition_t *factory =
        esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    esp_app_desc_t desc;
    if (!factory || factory == esp_ota_get_running_partition() ||
        (esp_ota_get_partition_description(factory, &desc) == ESP_OK &&
         strcmp(desc.project_name, esp_app_get_description()->project_name) == 0)) {
        ESP_LOGE(TAG, "%s, and no stock firmware to fall back to", why);
        return;
    }
    ESP_LOGE(TAG, "%s - booting the stock firmware in '%s'", why, factory->label);
    if (esp_ota_set_boot_partition(factory) == ESP_OK) esp_restart();
}

static void set_boot_fails(uint8_t n)
{
    nvs_handle_t h;
    if (nvs_open("af_boot", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "bootfail", n);
    nvs_commit(h);
    nvs_close(h);
}

static void boot_guard(esp_reset_reason_t rr)
{
    bool crash = rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT ||
                 rr == ESP_RST_BROWNOUT;
    uint8_t fails = 0;
    nvs_handle_t h;
    // own namespace: settings::load() treats an empty "axeforge" namespace as a first boot
    if (nvs_open("af_boot", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "bootfail", &fails);
        nvs_close(h);
    }
    fails = crash ? fails + 1 : 0;
    if (fails >= BOOT_FAIL_LIMIT) {
        set_boot_fails(0);
        fall_back_to_stock("crashed during startup 3 times in a row");
    }
    set_boot_fails(fails);
    if (fails) ESP_LOGW(TAG, "crash restart %u of %d before falling back to stock", fails, BOOT_FAIL_LIMIT);

    esp_timer_create_args_t ta = {};
    ta.callback = [](void *) { set_boot_fails(0); };
    ta.name = "bootok";
    esp_timer_handle_t t;
    if (esp_timer_create(&ta, &t) == ESP_OK) esp_timer_start_once(t, BOOT_HEALTHY_S * 1000000LL);
}
#endif

extern "C" void app_main(void)
{
    logbuf::init();  // first, so the web console shows the whole boot
    // the SV2 Noise code dumps handshake key material at INFO; never let that reach the web console
    esp_log_level_set("sv2_noise", ESP_LOG_WARN);

    static const char *reasons[] = {"unknown", "power-on", "external", "software", "panic", "int-wdt", "task-wdt",
                                    "wdt", "deep-sleep", "brownout", "sdio", "usb", "jtag", "efuse", "pwr-glitch", "cpu-lockup"};
    esp_reset_reason_t rr = esp_reset_reason();
    snprintf(g_state.reset_reason, sizeof(g_state.reset_reason), "%s", rr < 16 ? reasons[rr] : "other");
    ESP_LOGW(TAG, "reset reason: %s", g_state.reset_reason);
    // RTC memory is only kept over a software restart; anything else leaves junk
    if (rr == ESP_RST_SW && web::previous_restart()[0]) ESP_LOGW(TAG, "previous restart: %s", web::previous_restart());
    else if (rr != ESP_RST_SW) web::previous_restart();  // read once so stale RTC contents are cleared
    if (monitor::last_emergency()[0])
        ESP_LOGW(TAG, "last emergency (%lu since power-on): %s", (unsigned long) monitor::emergency_count(), monitor::last_emergency());
    esp_err_t err = nvs_flash_init();
#if AF_HEX_FAMILY || AF_BITAXE_FAMILY
    // This NVS also holds AxeOS's settings and the board identity: never erase it.
    if (err != ESP_OK) fall_back_to_stock("settings storage unreadable");
    boot_guard(rr);
#elif AF_KEEP_STOCK_NVS
    // shares NVS with the stock firmware's settings: never erase it
    if (err != ESP_OK) ESP_LOGE(TAG, "NVS init failed (%s), running on defaults", esp_err_to_name(err));
#else
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
#endif
    settings::load();
    monitor::load_fault_latch();
    incidents::load(g_state.reset_reason, rr == ESP_RST_SW ? web::previous_restart() : "");
    Settings &cfg = settings::get();
    // After a crash, watchdog reset or brownout, don't automatically reuse a
    // previously approved high manual clock. Normal software reboots keep it.
    if (cfg.manual_valid_freq &&
        (rr == ESP_RST_PANIC || rr == ESP_RST_INT_WDT ||
         rr == ESP_RST_TASK_WDT || rr == ESP_RST_WDT ||
         rr == ESP_RST_BROWNOUT)) {
        cfg.manual_valid_freq = cfg.manual_valid_mv = cfg.manual_valid_cap = 0;
        cfg.manual_base_proof = 0;
        settings::save();
        ESP_LOGW(TAG, "MassMod manual high-clock approval cleared after crash/brownout");
    }
    cfg.auto_update = false;  // MassMod: disable upstream automatic updates
    if (!monitor::critical_latched()) ota_guard::boot(rr); // older images cannot enforce the new latch
    stats::load();
    dust::load();
    health::load();
    energy::load();
    otp::load();
    asic::set_vr_freq(cfg.vr_hz, false);  // used by the chip init below
#if !CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    if (cfg.autotune && cfg.tuned_freq) asic::set_chip_offsets(cfg.chip_off, false);  // the tuner's per-chip clocks
#endif
    layout_store::load();

#if AF_HAS_LCD
    display::start();
#endif

    board::Error e = board::init_hardware();
    commissioning::inspect(); // chip power still off; verifies stored identity and cooling
#if CONFIG_AF_BOARD_NERDOCTAXEGAMMA
    // NH1/Review2 automatic locks do not carry an authenticated cap/cooling
    // provenance. Keep historical manual offsets, but start a fresh auto search.
    if (cfg.autotune) {
        cfg.tuned_freq = cfg.tuned_mv = 0;
        memset(cfg.chip_off, 0, sizeof(cfg.chip_off));
        settings::save_later();
    }
#endif
#if !AF_HAS_LCD
    display::start();  // the OLED shares the I2C bus that init_hardware() brings up
#endif
    // The reset marker was consumed while locked; prepare stock settings before
    // background tasks can change or persist configuration.
    const bool fault_reset = monitor::prepare_fault_reset(e == board::Error::None);
    if (fault_reset) asic::set_vr_freq(cfg.vr_hz, false);
    purifier::start();  // Bitair: the panel's mode decides whether the chips may start
    bool awaiting_hardware = e == board::Error::None && !commissioning::approved();
    bool held_off = e == board::Error::None && (purifier::want_off() || awaiting_hardware);
    if (held_off) monitor::start_paused();
    monitor::start();  // telemetry + fans + emergency cut-off, before any power-up
    wifi::start();
    eth::start();
    captive::start();
    notify::start();
    bap::start();
    swarm::start();
    netping::start();
    web::start();
    weather::start();
    mempool::start();
    price::start();
    solar::start();
    mqtt::start();
    fwupdate::start();

    if (e != board::Error::None) {
        g_state.status = SysStatus::Fault;
        snprintf(g_state.fault, sizeof(g_state.fault), "%s", board::error_text(e));
        ESP_LOGE(TAG, "hardware init failed: %s", g_state.fault);
        incidents::add(incidents::Fault, "Start-up failed: %s", g_state.fault);
        // No power-up now, but the pool, miner and tuner tasks still start: when
        // the monitor's retry brings the chips up later they must find work (a
        // BS-1 came up 30 s after boot and then mined nothing, no pool connected).
        pools::start();
        miner::start();
        tuner::start();
        return;  // web UI and display stay up so the user can see why
    }

    if (monitor::critical_latched()) {
        g_state.status = SysStatus::Fault;
        if (!g_state.fault[0]) snprintf(g_state.fault, sizeof(g_state.fault), "Persistent safety lock; inspection required");
        return;
    }
    if (awaiting_hardware) {
        g_state.status = SysStatus::Paused;
        snprintf(g_state.fault, sizeof(g_state.fault), "Confirm detected board and cooling in System");
        ESP_LOGW(TAG, "ASIC power stays off until first-run hardware confirmation");
        return; // Wi-Fi and web settings stay available; miner/pools/tuner do not start
    }

    uint16_t freq = cfg.freq_mhz, mv = cfg.core_mv;
    if (cfg.autotune && cfg.tuned_freq) {
        freq = cfg.tuned_freq;
        mv = cfg.tuned_mv;
    } else if (cfg.autotune) {
        // No saved/validated automatic lock: boot at stock-or-lower. The
        // tuner will validate this point before attempting to climb.
        if (freq > commissioning::safe_start_freq()) freq = board::clamp_freq(commissioning::safe_start_freq());
        if (mv > commissioning::safe_start_mv()) mv = board::clamp_mv(commissioning::safe_start_mv());
    }
    // An unvalidated manual overclock must not be the very first operating
    // point after reboot. Begin at the stock point or lower; the manual tuner
    // applies and validates the selected clock once mining work is available.
    if (!cfg.autotune) {
        if (freq > commissioning::safe_start_freq()) {
            ESP_LOGW(TAG, "manual %u MHz requested: starting at stock %u MHz first",
                     freq, (unsigned) commissioning::safe_start_freq());
            freq = board::clamp_freq(commissioning::safe_start_freq());
        }
        // A user-selected voltage above stock is unvalidated even if the
        // requested frequency is already below the stock clock.
        if (mv > commissioning::safe_start_mv()) mv = commissioning::safe_start_mv();
    }
    if (held_off) {
        ESP_LOGW(TAG, "purifier %s: chips stay off until it's switched on", purifier::mode_name());
        g_state.status = SysStatus::Paused;
    } else {
        ESP_LOGI(TAG, "powering ASICs at %u MHz / %u mV", freq, mv);
        e = board::power_up(freq, mv);
    }
    if (fault_reset) {
        // Existing power-up checks plus an immediate regulator-status check;
        // no new validation engine. Keep the stored lock if startup fails.
        if (e == board::Error::None && board::is_powered()) {
            e = board::check_faults();
            board::read_telemetry();
            if (e == board::Error::None && (!g_state.temp_ok || !g_state.vr_temp_ok ||
                !isfinite(g_state.chip_temp_max) || !isfinite(g_state.vr_temp))) e = board::Error::NoTempSensor;
            if (e == board::Error::None && (!isfinite(g_state.vin) || g_state.vin < 11.4f || g_state.vin > 12.6f ||
                !isfinite(g_state.pin) || g_state.pin <= 0 || g_state.pin > cfg.power_cap_w ||
                !isfinite(g_state.iin) || g_state.iin <= 0 ||
                !isfinite(g_state.iout) || g_state.iout <= 0 ||
                !isfinite(g_state.vout) || g_state.vout < 0.5f * mv / 1000.0f)) e = board::Error::PsuFault;
            if (e == board::Error::None && (g_state.chip_temp_max >= CONFIG_AF_MAX_CHIP_TEMP ||
                g_state.vr_temp >= board::limits().vr_ceil_c)) e = board::Error::VrOverTemp;
        }
        const bool ready = e == board::Error::None && !held_off && board::is_powered() && !monitor::critical_latched();
        if (!ready && board::is_powered()) board::shutdown(); // cut power before flash writes
        if (!monitor::finish_fault_reset(ready)) {
            if (board::is_powered()) board::shutdown();
            if (e != board::Error::None) monitor::record_critical_fault(board::error_text(e));
            else monitor::record_critical_fault("Factory restart failed; inspect hardware and safety storage");
            g_state.status = SysStatus::Fault;
            return;
        }
        g_state.fault[0] = 0;
        g_state.status = SysStatus::Connecting;
    }
    if (e != board::Error::None) {
        // the monitor retries a few times; mining tasks idle until power is up
        g_state.status = SysStatus::Fault;
        snprintf(g_state.fault, sizeof(g_state.fault), "%s", board::error_text(e));
        ESP_LOGE(TAG, "power up failed: %s", g_state.fault);
    }

    pools::start();
    miner::start();
    tuner::start();
    ESP_LOGI(TAG, "boot done: internal RAM free %u, largest DMA block %u, PSRAM free %u",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
