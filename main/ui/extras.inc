// Screen pages shared by both screens and every theme: History (h), Bitcoin
// price (r) and Lottery ticket (l), plus the celebration for a new best share or
// a found block. Included by ui.cpp and ui_small.cpp after their helpers
// (label, panel, fmt_diff) and with these set:
//   XF_BIG, XF_MID, XF_SMALL   fonts
//   X_HIST_LINES               how many History lines fit
// Pages size themselves from the page object they are given, so they fit the
// Forge layout and the DTV one (with its rail) alike.

#include <math.h>

#include "core/incidents.h"
#include "mining/work.h"

// ------------------------------------------------------------------ History
static lv_obj_t *x_hist_title, *x_hist_lines[X_HIST_LINES];

static void x_build_history(lv_obj_t *p)
{
    lv_obj_update_layout(p);
    const int w = lv_obj_get_width(p);
    x_hist_title = label(p, XF_MID, C_CYAN, "HISTORY");
    lv_obj_set_pos(x_hist_title, 8, 2);
    const int y0 = lv_font_get_line_height(XF_MID) + 8, lh = lv_font_get_line_height(XF_SMALL) + 4;
    for (int i = 0; i < X_HIST_LINES; i++) {
        x_hist_lines[i] = label(p, XF_SMALL, i ? C_TEXT : C_ORANGE, "");
        lv_label_set_long_mode(x_hist_lines[i], LV_LABEL_LONG_DOT);
        lv_obj_set_width(x_hist_lines[i], w - 16);
        lv_obj_set_pos(x_hist_lines[i], 8, y0 + i * lh);
    }
}

static void x_refresh_history()
{
    static char l[X_HIST_LINES][72];
    static uint32_t seen = UINT32_MAX;
    if (incidents::added() == seen && g_state.uptime_s % 30) return;  // redraw on news, else every 30 s
    seen = incidents::added();
    const int n = incidents::lines(l, X_HIST_LINES);
    for (int i = 0; i < X_HIST_LINES; i++) lv_label_set_text(x_hist_lines[i], i < n ? l[i] : (i == 0 ? "Nothing recorded yet" : ""));
}

// ------------------------------------------------------------------ Bitcoin price
static lv_obj_t *x_px_val, *x_px_chg, *x_px_sub, *x_px_chart;
static lv_chart_series_t *x_px_ser;

static void x_build_price(lv_obj_t *p)
{
    lv_obj_update_layout(p);
    const int w = lv_obj_get_width(p), h = lv_obj_get_height(p);
    lv_obj_t *t = label(p, XF_SMALL, C_DIM, "BITCOIN");
    lv_obj_set_pos(t, 8, 2);
    x_px_val = label(p, XF_BIG, C_ORANGE, "--");
    lv_obj_set_pos(x_px_val, 8, lv_font_get_line_height(XF_SMALL) + 4);
    x_px_chg = label(p, XF_MID, C_GREEN, "");
    lv_obj_align_to(x_px_chg, x_px_val, LV_ALIGN_OUT_RIGHT_BOTTOM, 10, 0);
    const int top = lv_font_get_line_height(XF_SMALL) + lv_font_get_line_height(XF_BIG) + 8;
    const int sub_h = 2 * lv_font_get_line_height(XF_SMALL) + 6;
    x_px_chart = lv_chart_create(p);
    lv_obj_set_pos(x_px_chart, 8, top);
    lv_obj_set_size(x_px_chart, w - 16, h - top - sub_h - 4);
    lv_chart_set_type(x_px_chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(x_px_chart, 48);
    lv_chart_set_div_line_count(x_px_chart, 0, 0);
    lv_obj_set_style_bg_opa(x_px_chart, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(x_px_chart, 0, 0);
    lv_obj_set_style_pad_all(x_px_chart, 0, 0);
    lv_obj_set_style_size(x_px_chart, 0, LV_PART_INDICATOR);  // no point dots
    lv_obj_set_style_line_width(x_px_chart, 2, LV_PART_ITEMS);
    x_px_ser = lv_chart_add_series(x_px_chart, C_ORANGE, LV_CHART_AXIS_PRIMARY_Y);
    x_px_sub = label(p, XF_SMALL, C_DIM, "");
    lv_obj_set_width(x_px_sub, w - 16);
    lv_obj_set_pos(x_px_sub, 8, h - sub_h);
}

static void x_money(float v, char *o, size_t n)
{
    if (v >= 1e6f) snprintf(o, n, "%.2fM", v / 1e6f);
    else if (v >= 1e4f) snprintf(o, n, "%.0f,%03.0f", floorf(v / 1000), fmodf(v, 1000));
    else snprintf(o, n, "%.2f", v);
}

static void x_refresh_price()
{
    const MempoolState &m = g_state.mempool;
    if (m.price <= 0) {
        lv_label_set_text(x_px_val, "--");
        lv_label_set_text(x_px_chg, "");
        lv_label_set_text(x_px_sub, settings::get().mempool_on ? "Waiting for the price (mempool.space)" : "Switch the mempool feed on for prices");
        return;
    }
    char v[24];
    x_money(m.price, v, sizeof(v));
    lv_label_set_text_fmt(x_px_val, "%s %s", m.fiat, v);
    float first = 0, lo = m.price, hi = m.price;
    for (float f : m.price_hist)
        if (f > 0) {
            if (!first) first = f;
            lo = fminf(lo, f);
            hi = fmaxf(hi, f);
        }
    if (first > 0 && first != m.price) {
        const float chg = 100 * (m.price - first) / first;
        lv_label_set_text_fmt(x_px_chg, "%+.1f%%", chg);
        lv_obj_set_style_text_color(x_px_chg, chg >= 0 ? C_GREEN : C_RED, 0);
    } else {
        lv_label_set_text(x_px_chg, "");
    }
    lv_obj_align_to(x_px_chg, x_px_val, LV_ALIGN_OUT_RIGHT_BOTTOM, 10, -4);
    // points are 16-bit: draw each price as its place between the day's low and high
    const float span = hi - lo > 1 ? hi - lo : 1;
    lv_chart_set_range(x_px_chart, LV_CHART_AXIS_PRIMARY_Y, -100, 1100);
    for (int i = 0; i < 48; i++)
        x_px_ser->y_points[i] = m.price_hist[i] > 0 ? (lv_coord_t) (1000 * (m.price_hist[i] - lo) / span) : LV_CHART_POINT_NONE;
    lv_chart_refresh(x_px_chart);
    // what a block is worth, and a sat in that money
    char blk[24];
    x_money(m.price * 3.125f, blk, sizeof(blk));
    lv_label_set_text_fmt(x_px_sub, "A block: 3.125 BTC = %s %s\n1 %s = %.0f sats", m.fiat, blk, m.fiat, 1e8f / m.price);
}

// ------------------------------------------------------------------ Lottery ticket
static lv_obj_t *x_lot_main, *x_lot_rows;

static void x_build_lottery(lv_obj_t *p)
{
    lv_obj_update_layout(p);
    const int w = lv_obj_get_width(p);
    lv_obj_t *t = label(p, XF_SMALL, C_DIM, "SOLO LOTTERY TICKET");
    lv_obj_set_pos(t, 8, 2);
    x_lot_main = label(p, XF_BIG, C_MAGENTA, "--");
    lv_obj_set_pos(x_lot_main, 8, lv_font_get_line_height(XF_SMALL) + 4);
    x_lot_rows = label(p, XF_SMALL, C_TEXT, "");
    lv_label_set_recolor(x_lot_rows, true);
    lv_obj_set_width(x_lot_rows, w - 16);
    lv_obj_set_style_text_line_space(x_lot_rows, 3, 0);
    lv_obj_set_pos(x_lot_rows, 8, lv_font_get_line_height(XF_SMALL) + lv_font_get_line_height(XF_BIG) + 10);
}

static void x_one_in(double p, char *o, size_t n)
{
    if (p <= 0) snprintf(o, n, "--");
    else if (p >= 0.5) snprintf(o, n, "%.0f%%", p * 100);
    else {
        const double inv = 1 / p;
        if (inv >= 1e9) snprintf(o, n, "1 in %.1fB", inv / 1e9);
        else if (inv >= 1e6) snprintf(o, n, "1 in %.1fM", inv / 1e6);
        else if (inv >= 1e4) snprintf(o, n, "1 in %.0fk", inv / 1e3);
        else snprintf(o, n, "1 in %.0f", inv);
    }
}

static void x_refresh_lottery()
{
    const double diff = g_state.network_nbits ? work::nbits_to_difficulty(g_state.network_nbits) : 0;
    const double hs = g_state.hashrate_ghs * 1e9;
    if (diff <= 0 || hs <= 0) {
        lv_label_set_text(x_lot_main, "--");
        lv_label_set_text(x_lot_rows, "Waiting for a pool job and hashrate");
        return;
    }
    const double mean_s = diff * 4294967296.0 / hs;  // expected time to a block
    auto odds = [&](double s) { return -expm1(-s / mean_s); };
    char day[24], year[24], best[16], net[16];
    x_one_in(odds(86400), day, sizeof(day));
    x_one_in(odds(86400 * 365.25), year, sizeof(year));
    lv_label_set_text_fmt(x_lot_main, "%s", day);
    fmt_diff(g_state.best_diff, best, sizeof(best));
    fmt_diff(diff, net, sizeof(net));
    const double years = mean_s / (86400 * 365.25);
    char avg[24];
    if (years >= 1e6) snprintf(avg, sizeof(avg), "%.1fM years", years / 1e6);
    else if (years >= 1e3) snprintf(avg, sizeof(avg), "%.0fk years", years / 1e3);
    else snprintf(avg, sizeof(avg), "%.0f years", years);
    lv_label_set_text_fmt(x_lot_rows,
                          "#9aa8bd today, at this hashrate#\n#9aa8bd this year# %s\n#9aa8bd on average one every# %s\n"
                          "#9aa8bd best share# %s #9aa8bd of# %s #9aa8bd (%.5f%%)#",
                          year, avg, best, net, 100.0 * g_state.best_diff / diff);
}

// ------------------------------------------------------------------ celebration
// A full-screen burst on the top layer: a new all-time best share (6 s) or a
// found block (20 s). Confetti squares fall while the text holds.
#define X_CONFETTI 18
static lv_obj_t *x_cel = nullptr;
static uint32_t x_cel_until = 0;

static void x_fall(void *o, int32_t v) { lv_obj_set_y((lv_obj_t *) o, (lv_coord_t) v); }

static void x_celebrate(bool block)
{
    lv_obj_t *top = lv_layer_top();
    if (x_cel) lv_obj_del(x_cel);
    const int w = lv_obj_get_width(top), h = lv_obj_get_height(top);
    x_cel = lv_obj_create(top);
    lv_obj_remove_style_all(x_cel);
    lv_obj_set_size(x_cel, w, h);
    lv_obj_set_style_bg_color(x_cel, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(x_cel, LV_OPA_80, 0);
    lv_obj_clear_flag(x_cel, LV_OBJ_FLAG_SCROLLABLE);
    static const uint32_t cols[] = {0xff9f1c, 0x00e5ff, 0xff2bd6, 0x2bff88, 0xffc83d, 0x8b5cff};
    for (int i = 0; i < X_CONFETTI; i++) {
        lv_obj_t *c = lv_obj_create(x_cel);
        lv_obj_remove_style_all(c);
        const int sz = 5 + (i * 7) % 6;
        lv_obj_set_size(c, sz, sz);
        lv_obj_set_style_bg_color(c, lv_color_hex(cols[i % 6]), 0);
        lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(c, i % 3 == 0 ? sz : 1, 0);
        lv_obj_set_x(c, (i * 97 + 13) % (w - 8));
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, c);
        lv_anim_set_exec_cb(&a, x_fall);
        lv_anim_set_values(&a, -20 - (i * 31) % h, h + 10);
        lv_anim_set_time(&a, 1800 + (i * 211) % 1400);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&a);
    }
    lv_obj_t *t = label(x_cel, XF_BIG, block ? C_ORANGE : C_CYAN, block ? "BLOCK FOUND!" : "NEW BEST");
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -lv_font_get_line_height(XF_MID) / 2);
    char d[16];
    fmt_diff(g_state.best_diff, d, sizeof(d));
    lv_obj_t *s = label(x_cel, XF_MID, C_TEXT, "");
    lv_label_set_text_fmt(s, block ? "Check your pool and wallet" : "difficulty %s", d);
    lv_obj_align_to(s, t, LV_ALIGN_OUT_BOTTOM_MID, 0, 6);
    x_cel_until = lv_tick_get() + (block ? 20000 : 6000);
}

// Called with every screen refresh (twice a second)
static void x_celebrate_tick()
{
    static double best = -1;
    static uint32_t blocks = UINT32_MAX;
    if (best < 0) {  // first call: what was there at boot is not news
        best = g_state.best_diff;
        blocks = g_state.blocks_found;
    }
    if (g_state.blocks_found != blocks) {
        blocks = g_state.blocks_found;
        best = g_state.best_diff;
        x_celebrate(true);
    } else if (g_state.best_diff > best) {
        const bool first = best <= 0;  // the very first share since a fresh install isn't a record
        best = g_state.best_diff;
        if (!first && g_state.uptime_s > 120) x_celebrate(false);
    }
    if (x_cel && (int32_t) (lv_tick_get() - x_cel_until) >= 0) {
        lv_obj_del(x_cel);  // deletes the confetti and their animations with it
        x_cel = nullptr;
    }
}
