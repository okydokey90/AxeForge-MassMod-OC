#include "incidents.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#include "core/state.h"

static const char *TAG = "incidents";
#define NS "af_incid"
#define MAX_ENTRIES 24
#define WRITE_GAP_S 60          // flash writes at most this often
#define CLOCK_VALID 1700000000  // a clock before this is still at 1970

struct Entry {
    uint32_t t;   // unix time, 0 = the clock wasn't set
    uint32_t up;  // seconds since that boot
    uint8_t kind;
    char text[55];
};

struct Store {
    uint8_t version;
    uint8_t count;  // entries in use, up to MAX_ENTRIES
    uint8_t head;   // where the next one goes
    uint8_t pad;
    Entry e[MAX_ENTRIES];
};

static Store s_st;
static bool s_fresh[MAX_ENTRIES];  // added in this boot: its time can be filled in once the clock is set
static bool s_dirty = false;
static uint32_t s_last_write = 0;
static SemaphoreHandle_t s_lock;
static uint32_t s_added = 0;  // changed under the lock

static const char *kind_name(uint8_t k)
{
    static const char *names[] = {"boot", "fault", "watchdog", "pool", "pause", "update"};
    return k < sizeof(names) / sizeof(names[0]) ? names[k] : "other";
}

static bool write_store()
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, "st", &s_st, sizeof(s_st));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "History save failed: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

static void add_v(uint8_t kind, const char *fmt, va_list ap)
{
    if (!s_lock) return;  // before load(): nothing to add to
    time_t now = time(nullptr);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    Entry &e = s_st.e[s_st.head];
    e.t = now >= CLOCK_VALID ? (uint32_t) now : 0;
    e.up = g_state.uptime_s;
    e.kind = kind;
    vsnprintf(e.text, sizeof(e.text), fmt, ap);
    s_fresh[s_st.head] = true;
    s_st.head = (s_st.head + 1) % MAX_ENTRIES;
    if (s_st.count < MAX_ENTRIES) s_st.count++;
    s_dirty = true;
    s_added++;
    xSemaphoreGive(s_lock);
}

namespace incidents {

void load(const char *reset_reason, const char *restart_note)
{
    s_lock = xSemaphoreCreateMutex();
    nvs_handle_t h;
    size_t len = sizeof(s_st);
    bool ok = false;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_blob(h, "st", &s_st, &len) == ESP_OK && len == sizeof(s_st) && s_st.version == 1 &&
             s_st.count <= MAX_ENTRIES && s_st.head < MAX_ENTRIES;
        nvs_close(h);
    }
    if (!ok) {
        memset(&s_st, 0, sizeof(s_st));
        s_st.version = 1;
    }
    for (Entry &e : s_st.e) e.text[sizeof(e.text) - 1] = 0;

    // how this boot came about, in words a miner owner knows
    const char *r = reset_reason;
    char line[56];
    if (!strcmp(r, "power-on")) snprintf(line, sizeof(line), "Power on (the supply was off or unplugged)");
    else if (!strcmp(r, "brownout")) snprintf(line, sizeof(line), "Brownout: the supply dipped and the ESP32 reset");
    else if (!strcmp(r, "panic")) snprintf(line, sizeof(line), "Crash (firmware panic), restarted");
    else if (strstr(r, "wdt")) snprintf(line, sizeof(line), "Hung (%s watchdog), restarted", r);
    else if (!strcmp(r, "software")) snprintf(line, sizeof(line), "Restart: %s", restart_note && restart_note[0] ? restart_note : "by the firmware");
    else snprintf(line, sizeof(line), "Reset (%s)", r);
    add(Boot, "%s", line);
}

void add(Kind k, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    add_v(k, fmt, ap);
    va_end(ap);
}

void flush()
{
    if (!s_lock) return;
    const time_t now = time(nullptr);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    // entries from before the clock was set get their time once it is
    if (now >= CLOCK_VALID) {
        for (int i = 0; i < MAX_ENTRIES; i++) {
            Entry &e = s_st.e[i];
            if (!s_fresh[i] || e.t) continue;
            e.t = (uint32_t) now - (g_state.uptime_s - e.up);
            s_dirty = true;
        }
    }
    bool go = s_dirty && (!s_last_write || g_state.uptime_s - s_last_write >= WRITE_GAP_S);
    if (go) {
        s_dirty = !write_store();
        s_last_write = g_state.uptime_s ? g_state.uptime_s : 1;
    }
    xSemaphoreGive(s_lock);
}

void save_now()
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_dirty = !write_store();
    xSemaphoreGive(s_lock);
}

void clear()
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memset(&s_st, 0, sizeof(s_st));
    s_st.version = 1;
    memset(s_fresh, 0, sizeof(s_fresh));
    s_dirty = true;
    s_last_write = 0;  // write the empty list at the next flush
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "history cleared");
}

uint32_t added() { return s_added; }

int lines(char (*out)[72], int max)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = 0;
    for (; n < s_st.count && n < max; n++) {
        const Entry &e = s_st.e[(s_st.head + MAX_ENTRIES - 1 - n) % MAX_ENTRIES];
        if (e.t) {
            time_t t = (time_t) e.t + g_state.weather.utc_offset_s;
            struct tm tm;
            gmtime_r(&t, &tm);
            snprintf(out[n], 72, "%02d.%02d %02d:%02d  %s", tm.tm_mday, tm.tm_mon + 1, tm.tm_hour, tm.tm_min, e.text);
        } else {
            snprintf(out[n], 72, "boot+%lum  %s", (unsigned long) (e.up / 60), e.text);
        }
    }
    xSemaphoreGive(s_lock);
    return n;
}

cJSON *json()
{
    cJSON *a = cJSON_CreateArray();
    if (!s_lock) return a;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int n = 0; n < s_st.count; n++) {
        const Entry &e = s_st.e[(s_st.head + MAX_ENTRIES - 1 - n) % MAX_ENTRIES];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "t", e.t);
        cJSON_AddNumberToObject(o, "up", e.up);
        cJSON_AddStringToObject(o, "kind", kind_name(e.kind));
        cJSON_AddStringToObject(o, "text", e.text);
        cJSON_AddItemToArray(a, o);
    }
    xSemaphoreGive(s_lock);
    return a;
}

}
