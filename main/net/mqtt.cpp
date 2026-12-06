#include "sdkconfig.h"
#include "mqtt.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "mqtt_client.h"

#include "core/board_config.h"
#include "core/settings.h"
#include "core/state.h"
#include "net/web.h"
#include "net/wifi.h"

static const char *TAG = "mqtt";
#define STATE_S 10

static esp_mqtt_client_handle_t s_client = nullptr;
static TaskHandle_t s_task;
static volatile bool s_connected = false, s_announce = false, s_reconf = false;
static char s_base[48];     // axeforge/<hostname>
static char s_err[64] = "";

static const char *status_name(SysStatus s)
{
    switch (s) {
    case SysStatus::Mining: return "mining";
    case SysStatus::Paused: return "paused";
    case SysStatus::Fault: return "fault";
    case SysStatus::Overheat: return "overheat";
    case SysStatus::SetupAP: return "setup";
    default: return "connecting";
    }
}

static void topic(char *out, size_t n, const char *leaf) { snprintf(out, n, "%s/%s", s_base, leaf); }

// One discovery entry. `kind` is the HA component (sensor, switch, button).
static void announce_one(const char *kind, const char *id, const char *name, const char *key, const char *unit,
                         const char *dev_class, const char *icon, const char *dev)
{
    const Settings &c = settings::get();
    char t[128], cfg[640], st[64], cmd[80] = "";
    snprintf(t, sizeof(t), "%s/%s/%s_%s/config", c.mqtt_prefix, kind, g_state.hostname, id);
    topic(st, sizeof(st), "state");
    int n = snprintf(cfg, sizeof(cfg), "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"avty_t\":\"%s/avail\",%s", name,
                     g_state.hostname, id, s_base, dev);
    if (!strcmp(kind, "sensor")) {
        n += snprintf(cfg + n, sizeof(cfg) - n, ",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.%s }}\"", st, key);
        if (unit[0]) n += snprintf(cfg + n, sizeof(cfg) - n, ",\"unit_of_meas\":\"%s\",\"stat_cla\":\"measurement\"", unit);
    } else {
        snprintf(cmd, sizeof(cmd), "%s/%s/set", s_base, id);
        n += snprintf(cfg + n, sizeof(cfg) - n, ",\"cmd_t\":\"%s\"", cmd);
        if (!strcmp(kind, "switch"))
            n += snprintf(cfg + n, sizeof(cfg) - n, ",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.%s }}\"", st, key);
    }
    if (dev_class[0]) n += snprintf(cfg + n, sizeof(cfg) - n, ",\"dev_cla\":\"%s\"", dev_class);
    if (icon[0]) n += snprintf(cfg + n, sizeof(cfg) - n, ",\"ic\":\"%s\"", icon);
    snprintf(cfg + n, sizeof(cfg) - n, "}");
    esp_mqtt_client_publish(s_client, t, cfg, 0, 1, 1);
}

static void announce()
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char dev[256];
    snprintf(dev, sizeof(dev),
             "\"dev\":{\"ids\":[\"axeforge_%02x%02x%02x%02x%02x%02x\"],\"name\":\"%s\",\"mf\":\"AxeForge\",\"mdl\":\"%s\","
             "\"sw\":\"%s\",\"cu\":\"http://%s/\"}",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], g_state.hostname, AF_BOARD_NAME,
             esp_app_get_description()->version, g_state.ip);
    struct S {
        const char *id, *name, *key, *unit, *cls, *icon;
    };
    static const S sensors[] = {
        {"hashrate", "Hashrate", "hashrate", "TH/s", "", "mdi:pickaxe"},
        {"power", "Power", "power", "W", "power", ""},
        {"chip_temp", "Chip temperature", "chip_temp", "°C", "temperature", ""},
        {"vr_temp", "Regulator temperature", "vr_temp", "°C", "temperature", ""},
        {"fan", "Fan", "fan", "%", "", "mdi:fan"},
        {"efficiency", "Efficiency", "efficiency", "J/TH", "", "mdi:lightning-bolt"},
        {"frequency", "Frequency", "frequency", "MHz", "frequency", ""},
        {"input_voltage", "Input voltage", "vin", "V", "voltage", ""},
        {"shares", "Shares accepted", "shares", "", "", "mdi:check-circle"},
        {"best", "Best share", "best", "", "", "mdi:trophy"},
        {"best_session", "Best share since boot", "best_session", "", "", "mdi:trophy-outline"},
        {"uptime", "Uptime", "uptime", "s", "duration", ""},
        {"status", "Status", "status", "", "", "mdi:state-machine"},
    };
    for (const S &s : sensors) announce_one("sensor", s.id, s.name, s.key, s.unit, s.cls, s.icon, dev);
    char t[64];
    announce_one("switch", "quiet", "Quiet hours", "quiet_on", "", "", "mdi:weather-night", dev);
    announce_one("switch", "heater", "Heater mode", "heater_on", "", "", "mdi:radiator", dev);
    topic(t, sizeof(t), "quiet/set");
    esp_mqtt_client_subscribe(s_client, t, 1);
    topic(t, sizeof(t), "heater/set");
    esp_mqtt_client_subscribe(s_client, t, 1);
    topic(t, sizeof(t), "avail");
    esp_mqtt_client_publish(s_client, t, "online", 0, 1, 1);
    ESP_LOGI(TAG, "announced to Home Assistant as %s", g_state.hostname);
}

static void publish_state()
{
    const MinerState &s = g_state;
    const Settings &c = settings::get();
    const float th = s.hashrate_ghs / 1000.0f;
    char js[512], t[64];
    snprintf(js, sizeof(js),
             "{\"hashrate\":%.3f,\"power\":%.1f,\"chip_temp\":%.1f,\"vr_temp\":%.1f,\"fan\":%u,\"efficiency\":%.1f,"
             "\"frequency\":%u,\"vin\":%.2f,\"shares\":%lu,\"best\":%.0f,\"best_session\":%.0f,\"uptime\":%lu,"
             "\"status\":\"%s\",\"quiet_on\":\"%s\",\"heater_on\":\"%s\",\"quiet_now\":%s}",
             th, isnan(s.pin) ? 0 : s.pin, s.chip_temp_max, s.vr_temp, s.fan_pct,
             th > 0.01f && !isnan(s.pin) ? s.pin / th : 0, s.freq_mhz, isnan(s.vin) ? 0 : s.vin,
             (unsigned long) s.shares_accepted, s.best_diff, s.session_best, (unsigned long) s.uptime_s,
             status_name(s.status), c.quiet_on ? "ON" : "OFF", c.heater_on ? "ON" : "OFF", s.quiet ? "true" : "false");
    topic(t, sizeof(t), "state");
    esp_mqtt_client_publish(s_client, t, js, 0, 0, 0);
}

static void on_event(void *, esp_event_base_t, int32_t id, void *data)
{
    auto *e = (esp_mqtt_event_handle_t) data;
    switch ((esp_mqtt_event_id_t) id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        s_announce = true;  // the work is done on our task, not the client's
        s_err[0] = 0;
        if (s_task) xTaskNotifyGive(s_task);
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        break;
    case MQTT_EVENT_ERROR:
        if (e->error_handle && e->error_handle->connect_return_code)
            snprintf(s_err, sizeof(s_err), "Broker refused the login (code %d)", (int) e->error_handle->connect_return_code);
        else
            snprintf(s_err, sizeof(s_err), "Can't reach the broker");
        break;
    case MQTT_EVENT_DATA: {
        // Only complete, live ON/OFF automation commands; no remote clock/fault controls.
        if (e->retain || e->current_data_offset || e->total_data_len != e->data_len ||
            e->topic_len <= 0 || e->topic_len >= 80 || e->data_len <= 0 || e->data_len >= 16 ||
            !e->topic || !e->data || memchr(e->topic, 0, e->topic_len) || memchr(e->data, 0, e->data_len)) break;
        char t[80], v[16];
        snprintf(t, sizeof(t), "%.*s", e->topic_len, e->topic);
        snprintf(v, sizeof(v), "%.*s", e->data_len, e->data);
        const char *leaf = strncmp(t, s_base, strlen(s_base)) ? "" : t + strlen(s_base);
        if (strcasecmp(v, "ON") && strcasecmp(v, "OFF")) break;
        const bool on = !strcasecmp(v, "ON");
        Settings &c = settings::get();
        if (!strcmp(leaf, "/quiet/set")) {
            c.quiet_on = on;
            settings::save_later();
            ESP_LOGI(TAG, "Home Assistant: quiet hours %s", on ? "on" : "off");
        } else if (!strcmp(leaf, "/heater/set")) {
            c.heater_on = on;
            settings::save_later();
            ESP_LOGI(TAG, "Home Assistant: heater mode %s", on ? "on" : "off");
        }
        if (s_task) xTaskNotifyGive(s_task);  // send the new state now
        break;
    }
    default: break;
    }
}

static void stop_client()
{
    if (!s_client) return;
    esp_mqtt_client_stop(s_client);
    esp_mqtt_client_destroy(s_client);
    s_client = nullptr;
    s_connected = false;
}

static bool start_client()
{
    const Settings &c = settings::get();
    snprintf(s_base, sizeof(s_base), "axeforge/%s", g_state.hostname);
    static char will[64];
    topic(will, sizeof(will), "avail");
    esp_mqtt_client_config_t cfg = {};
    cfg.broker.address.uri = c.mqtt_uri;
    cfg.credentials.username = c.mqtt_user[0] ? c.mqtt_user : nullptr;
    cfg.credentials.authentication.password = c.mqtt_pass[0] ? c.mqtt_pass : nullptr;
    cfg.credentials.client_id = g_state.hostname;
    cfg.session.last_will.topic = will;
    cfg.session.last_will.msg = "offline";
    cfg.session.last_will.qos = 1;
    cfg.session.last_will.retain = 1;
    cfg.session.keepalive = 30;
    cfg.network.reconnect_timeout_ms = 15000;
    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) {
        snprintf(s_err, sizeof(s_err), "Broker address not valid (mqtt://host:1883)");
        return false;
    }
    esp_mqtt_client_register_event(s_client, MQTT_EVENT_ANY, on_event, nullptr);
    if (esp_mqtt_client_start(s_client) != ESP_OK) {
        stop_client();
        snprintf(s_err, sizeof(s_err), "Couldn't start the MQTT client");
        return false;
    }
    ESP_LOGI(TAG, "connecting to %s", c.mqtt_uri);
    return true;
}

static void mqtt_task(void *)
{
    uint32_t last_state = 0;
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(STATE_S * 1000));
        const Settings &c = settings::get();
        const bool want = c.mqtt_on && c.mqtt_uri[0] && wifi::connected();
        if (s_reconf || !want) {
            s_reconf = false;
            stop_client();
            if (!c.mqtt_on) s_err[0] = 0;
        }
        if (want && !s_client) start_client();
        if (!s_client || !s_connected) continue;
        if (s_announce) {
            s_announce = false;
            announce();
            last_state = 0;
        }
        if (!last_state || g_state.uptime_s - last_state >= STATE_S - 1) {
            last_state = g_state.uptime_s ? g_state.uptime_s : 1;
            publish_state();
        }
    }
}

namespace mqtt {

void start()
{
    // PSRAM stack: network only; settings changes are saved by the monitor
    xTaskCreatePinnedToCoreWithCaps(mqtt_task, "mqtt", 6144, NULL, 2, &s_task, tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
}

void reconfigure()
{
    s_reconf = true;
    if (s_task) xTaskNotifyGive(s_task);
}

cJSON *json()
{
    const Settings &c = settings::get();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "on", c.mqtt_on);
    cJSON_AddBoolToObject(r, "connected", s_connected);
    cJSON_AddStringToObject(r, "topic", s_base);
    cJSON_AddStringToObject(r, "error", s_err);
    return r;
}

}
