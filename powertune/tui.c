/*
 * tui.c - interactive ncurses front end for powertune
 *
 * Two views:
 *   - Simple (default for normal users, or --simple): pick one of the presets
 *     (Power saver, Balanced, Performance, Ultra performance). Changes are
 *     applied by running 'powertune preset N' through sudo.
 *   - Full (when run as root): every low-level option plus the presets.
 *
 *   Keyboard: up/down (or j/k), PgUp/PgDn move; space/enter cycle levels
 *             (OFF/BAL/MAX/PERF/ULTRA, skipping levels an option lacks);
 *             +/- adjust brightness (on Dim screen) or option level;
 *             1-9 presets; r restore all; Esc dismiss popup; q quit
 *   Mouse:    hover an option/preset for info, click to cycle/apply, wheel scroll
 *
 * The full view needs root because changes are written to /sys and /proc
 * (unless POWERTUNE_ROOT is set for testing).
 */

#define _GNU_SOURCE
#include <ncurses.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "core.h"

#define HEADER_ROWS    4
#define PRESET_ROW     4
#define LIST_HDR_ROW   5
#define LIST_ROW0      6
#define LIST_COL_W     38
#define POPUP_MAX_W    52
#define MAX_PRESET_BTN 9
#define REFRESH_MS     1000LL

enum {
    CP_ON = 1,
    CP_MAX,
    CP_WARN,
    CP_OFF,
    CP_TITLE,
    CP_ACCENT,
    CP_INFO,
    CP_MSG,
    CP_ERR,
    CP_PERF,
    CP_ULTRA
};

enum { HOVER_NONE, HOVER_OPTION, HOVER_PRESET };

typedef struct {
    int rows;
    int cols;
    int preset_row;
    int list_hdr_row;
    int list_row0;
    int list_h;
    int list_hit_w;
    int info_row0;
    int info_h;
    int msg_row;
    int help_row;
} Layout;

static int focus;                  /* keyboard focus over the option list */
static int scroll_offset;          /* first visible option index */
static int hover_kind = HOVER_NONE;
static int hover_idx = -1;
static char message[256];
static bool message_is_error;

static SysInfo cached_si;
static long long last_refresh_ms = -REFRESH_MS;
static bool need_refresh = true;
static bool tui_active;
static volatile sig_atomic_t quit_requested;

/* Button extents of the preset row, filled in by draw_presets() for mouse hits */
static int preset_x[MAX_PRESET_BTN], preset_w[MAX_PRESET_BTN];

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void cleanup_tui(void)
{
    if (tui_active) {
        tui_active = false;
        endwin();
    }
}

static void on_signal(int sig)
{
    (void)sig;
    quit_requested = 1;
}

static void set_message(const char *text, bool err)
{
    snprintf(message, sizeof message, "%s", text ? text : "");
    message_is_error = err;
}

static void put(int y, int x, int attr, const char *s)
{
    int rows, cols;
    if (!s)
        return;
    getmaxyx(stdscr, rows, cols);
    if (y < 0 || y >= rows || x < 0 || x >= cols - 1)
        return;
    attron(attr);
    mvaddnstr(y, x, s, cols - x - 1);
    attroff(attr);
}

/* Word-wraps text into width columns. With draw=false it only counts rows. */
static int wrap_text(int y, int x, int width, int maxrows, const char *text, bool draw)
{
    int row = 0, col = 0;
    const char *p = text;
    char word[128];

    if (width <= 0 || maxrows <= 0 || !text || !*text)
        return 0;

    while (*p && row < maxrows) {
        int n = 0;
        int wl;
        while (*p == ' ')
            p++;
        while (*p && *p != ' ' && n < (int)sizeof word - 1)
            word[n++] = *p++;
        word[n] = '\0';
        if (n == 0)
            break;
        wl = (int)strlen(word);
        if (col > 0 && col + 1 + wl > width) {
            row++;
            col = 0;
            if (row >= maxrows)
                break;
        }
        if (draw) {
            int start_x = x + col + (col > 0 ? 1 : 0);
            int rem = width - (col + (col > 0 ? 1 : 0));
            if (rem > 0) {
                if (col > 0)
                    mvaddch(y + row, x + col, ' ');
                mvaddnstr(y + row, start_x, word, rem);
            }
        }
        col += (col > 0 ? 1 : 0) + wl;
    }
    return row + 1;
}

static void draw_box(int y, int x, int h, int w, const char *title, int attr)
{
    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    if (w < 4 || h < 3 || y < 0 || x < 0 || y + h > rows || x + w > cols)
        return;
    attron(attr);
    mvaddch(y, x, '+');
    mvhline(y, x + 1, '-', w - 2);
    mvaddch(y, x + w - 1, '+');
    for (int r = 1; r < h - 1; r++) {
        mvaddch(y + r, x, '|');
        mvaddch(y + r, x + w - 1, '|');
    }
    mvaddch(y + h - 1, x, '+');
    mvhline(y + h - 1, x + 1, '-', w - 2);
    mvaddch(y + h - 1, x + w - 1, '+');
    attroff(attr);
    if (title && w > 6) {
        attron(attr | A_BOLD);
        mvaddnstr(y, x + 2, title, w - 4);
        attroff(attr | A_BOLD);
    }
}

static void clear_rect(int y, int x, int h, int w)
{
    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    for (int r = 0; r < h; r++) {
        if (y + r < 0 || y + r >= rows)
            continue;
        int cw = w;
        if (x < 0 || x >= cols)
            continue;
        if (x + cw > cols)
            cw = cols - x;
        if (cw > 0)
            mvhline(y + r, x, ' ', cw);
    }
}

static void compute_layout(Layout *lay)
{
    int rows, cols, avail;

    getmaxyx(stdscr, rows, cols);
    lay->rows = rows;
    lay->cols = cols;
    lay->preset_row = PRESET_ROW;
    lay->list_hdr_row = LIST_HDR_ROW;
    lay->list_row0 = LIST_ROW0;
    lay->msg_row = (rows >= 2) ? rows - 2 : 0;
    lay->help_row = (rows >= 1) ? rows - 1 : 0;
    lay->list_hit_w = (cols - 2 < LIST_COL_W) ? (cols - 2) : LIST_COL_W;
    if (lay->list_hit_w < 1)
        lay->list_hit_w = 1;

    avail = lay->msg_row - lay->list_row0;
    if (avail < 1) {
        lay->list_h = 0;
        lay->info_row0 = 0;
        lay->info_h = 0;
        return;
    }

    if (avail >= OPT_COUNT + 6) {
        /* All options fit with a generous info box below */
        lay->list_h = OPT_COUNT;
        lay->info_row0 = lay->list_row0 + lay->list_h + 1;
        lay->info_h = lay->msg_row - lay->info_row0;
    } else if (avail >= 10) {
        /* Compact/short terminal: keep 4-5 row info box and scroll options */
        lay->info_h = (avail >= 12) ? 5 : 4;
        lay->list_h = avail - lay->info_h - 1;
        lay->info_row0 = lay->list_row0 + lay->list_h + 1;
    } else {
        /* Very short terminal: give all body rows to the scrollable list */
        lay->info_h = 0;
        lay->info_row0 = 0;
        lay->list_h = avail;
    }
    if (lay->list_h > OPT_COUNT)
        lay->list_h = OPT_COUNT;
}

static void clamp_scroll(const Layout *lay)
{
    int max_off;
    if (focus < 0)
        focus = 0;
    if (focus >= OPT_COUNT)
        focus = OPT_COUNT - 1;

    if (lay->list_h <= 0) {
        scroll_offset = 0;
        return;
    }
    if (focus < scroll_offset)
        scroll_offset = focus;
    if (focus >= scroll_offset + lay->list_h)
        scroll_offset = focus - lay->list_h + 1;

    max_off = OPT_COUNT - lay->list_h;
    if (max_off < 0)
        max_off = 0;
    if (scroll_offset < 0)
        scroll_offset = 0;
    if (scroll_offset > max_off)
        scroll_offset = max_off;
}

static void refresh_sysinfo_if_needed(void)
{
    long long t = now_ms();
    if (!need_refresh && (t - last_refresh_ms) < REFRESH_MS)
        return;
    sysinfo_read(&cached_si);
    last_refresh_ms = t;
    need_refresh = false;
}

static void draw_status(const Layout *lay)
{
    const SysInfo *si = &cached_si;
    char buf[512];
    const char *preset_name;
    int n;

    if (lay->rows < HEADER_ROWS)
        return;

    preset_name = (si->active_preset >= 0 && si->active_preset < npresets)
                  ? presets[si->active_preset].name
                  : (si->active_knobs > 0 ? "custom" : "none");

    put(0, 2, A_BOLD | COLOR_PAIR(CP_TITLE), "powertune");
    if (si->ac_source[0] && strcmp(si->ac_source, "None") != 0)
        snprintf(buf, sizeof buf, "%s (%.31s)  |  %d knob%s  |  preset: %.32s  |  dim: %d%%",
                 si->on_battery ? "on battery" : "plugged in",
                 si->ac_source,
                 si->active_knobs, si->active_knobs == 1 ? "" : "s",
                 preset_name, si->brightness_pct);
    else
        snprintf(buf, sizeof buf, "%s  |  %d knob%s  |  preset: %.32s  |  dim: %d%%",
                 si->on_battery ? "on battery" : "plugged in",
                 si->active_knobs, si->active_knobs == 1 ? "" : "s",
                 preset_name, si->brightness_pct);
    put(0, 13, 0, buf);

    if (si->has_battery) {
        if (si->bat_count > 1)
            n = snprintf(buf, sizeof buf, "Batteries (%d): %d%% (%.31s)  draw %.1f W",
                         si->bat_count, si->capacity, si->bat_status, si->watts);
        else
            n = snprintf(buf, sizeof buf, "Battery: %d%% (%.31s)  draw %.1f W",
                         si->capacity, si->bat_status, si->watts);
        if (si->hours_left >= 0 && n > 0 && n < (int)sizeof buf)
            snprintf(buf + n, sizeof buf - (size_t)n, "  ~%dh %02dm left",
                     (int)si->hours_left,
                     (int)((si->hours_left - (int)si->hours_left) * 60));
    } else {
        snprintf(buf, sizeof buf, "No battery detected");
    }
    put(1, 2, 0, buf);

    snprintf(buf, sizeof buf,
             "CPU %.2f GHz  gov %.31s%s  epp %.63s%s  turbo %.15s  plat %.63s",
             si->avg_ghz,
             si->governor, si->mixed_gov ? "*" : "",
             si->epp, si->mixed_epp ? "*" : "",
             si->turbo, si->platform);
    put(2, 2, 0, buf);

    n = snprintf(buf, sizeof buf, "RAM %.1f/%.1fG  swap %.1f/%.1fG%s  |  aspm %.63s",
                 si->ram_used_gib, si->ram_total_gib,
                 si->swap_used_gib, si->swap_total_gib,
                 si->has_zram ? " (zram)" : "",
                 si->aspm_policy);
    if (n > 0 && n < (int)sizeof buf) {
        if (si->gpu_freq_mhz >= 0 && si->gpu_max_mhz >= 0)
            snprintf(buf + n, sizeof buf - (size_t)n, "  gpu %d/%d MHz",
                     si->gpu_freq_mhz, si->gpu_max_mhz);
        else if (si->gpu_freq_mhz >= 0)
            snprintf(buf + n, sizeof buf - (size_t)n, "  gpu %d MHz",
                     si->gpu_freq_mhz);
        else if (si->gpu_max_mhz >= 0)
            snprintf(buf + n, sizeof buf - (size_t)n, "  gpu max %d MHz",
                     si->gpu_max_mhz);
    }
    put(3, 2, 0, buf);
}

static void draw_presets(const Layout *lay)
{
    int x = 2;
    char buf[64];

    for (int i = 0; i < MAX_PRESET_BTN; i++) {
        preset_x[i] = 0;
        preset_w[i] = 0;
    }
    if (lay->preset_row >= lay->msg_row)
        return;

    for (int i = 0; i < npresets && i < MAX_PRESET_BTN; i++) {
        bool is_active = (cached_si.active_preset == i);
        int attr = A_BOLD | COLOR_PAIR(is_active ? CP_ON : CP_ACCENT);
        int len, max_vis;

        if (x >= lay->cols - 2)
            break;
        if (hover_kind == HOVER_PRESET && hover_idx == i)
            attr |= A_REVERSE;
        snprintf(buf, sizeof buf, "[%d] %s%s", i + 1, presets[i].name,
                 is_active ? "*" : "");
        len = (int)strlen(buf);
        max_vis = (lay->cols - 1) - x;
        if (max_vis <= 0)
            break;
        preset_x[i] = x;
        preset_w[i] = (len < max_vis) ? len : max_vis;
        put(lay->preset_row, x, attr, buf);
        x += len + 3;
    }
}

static void format_opt_badge(int id, char *badge, size_t n, int *attr_out)
{
    OptStatus st = opt_status(id);
    int lvl = opt_level(id);

    switch (st) {
    case OPT_STATUS_UNAVAILABLE:
        snprintf(badge, n, "[N/A]");
        *attr_out = A_DIM | COLOR_PAIR(CP_OFF);
        break;
    case OPT_STATUS_PARTIAL:
        snprintf(badge, n, "[PRT]");
        *attr_out = A_BOLD | COLOR_PAIR(CP_WARN);
        break;
    case OPT_STATUS_ON:
        if (lvl >= OPT_LEVEL_ULTRA) {
            snprintf(badge, n, "[ULT]");
            *attr_out = A_BOLD | COLOR_PAIR(CP_ULTRA);
        } else if (lvl == OPT_LEVEL_PERF) {
            snprintf(badge, n, "[PRF]");
            *attr_out = A_BOLD | COLOR_PAIR(CP_PERF);
        } else if (lvl == OPT_LEVEL_MAX) {
            snprintf(badge, n, "[MAX]");
            *attr_out = A_BOLD | COLOR_PAIR(CP_MAX);
        } else {
            snprintf(badge, n, "[BAL]");
            *attr_out = A_BOLD | COLOR_PAIR(CP_ON);
        }
        break;
    case OPT_STATUS_OFF:
    default:
        snprintf(badge, n, "[   ]");
        *attr_out = COLOR_PAIR(CP_OFF);
        break;
    }
}

static void draw_options(const Layout *lay)
{
    char hdr[96];
    bool can_scroll_up = (scroll_offset > 0);
    bool can_scroll_dn = (lay->list_h > 0 && scroll_offset + lay->list_h < OPT_COUNT);

    if (lay->list_h <= 0)
        return;

    if (can_scroll_up || can_scroll_dn) {
        snprintf(hdr, sizeof hdr, "Options (%d-%d of %d) %s%s",
                 scroll_offset + 1, scroll_offset + lay->list_h, OPT_COUNT,
                 can_scroll_up ? "^ " : "", can_scroll_dn ? "v" : "");
    } else {
        snprintf(hdr, sizeof hdr, "Options (%d)", OPT_COUNT);
    }
    put(lay->list_hdr_row, 2, A_DIM | COLOR_PAIR(CP_INFO), hdr);

    for (int row = 0; row < lay->list_h; row++) {
        int i = scroll_offset + row;
        int y = lay->list_row0 + row;
        int base = (i == focus) ? A_REVERSE : 0;
        int badge_attr = 0;
        char badge[16], label[64], padded[96];

        if (i >= OPT_COUNT)
            break;
        if (hover_kind == HOVER_OPTION && hover_idx == i)
            base |= A_BOLD;

        format_opt_badge(i, badge, sizeof badge, &badge_attr);
        if (opt_status(i) == OPT_STATUS_UNAVAILABLE && i != focus)
            base |= A_DIM;

        if (i == OPT_BRIGHTNESS)
            snprintf(label, sizeof label, "%s (%d%%)",
                     option_info[i].name, core_get_brightness());
        else
            snprintf(label, sizeof label, "%s", option_info[i].name);

        put(y, 1, base, (i == focus) ? " > " : "   ");
        put(y, 4, base | badge_attr, badge);
        snprintf(padded, sizeof padded, " %-26s", label);
        put(y, 9, base, padded);

        if (row == 0 && can_scroll_up)
            put(y, lay->list_hit_w - 1, A_DIM | COLOR_PAIR(CP_INFO), "^");
        else if (row == lay->list_h - 1 && can_scroll_dn)
            put(y, lay->list_hit_w - 1, A_DIM | COLOR_PAIR(CP_INFO), "v");
    }
}

static const char *status_label(int id)
{
    OptStatus st = opt_status(id);
    int lvl = opt_level(id);
    switch (st) {
    case OPT_STATUS_UNAVAILABLE: return "N/A";
    case OPT_STATUS_PARTIAL:     return "PARTIAL";
    case OPT_STATUS_ON:
        switch (lvl) {
        case OPT_LEVEL_ULTRA: return "ULTRA";
        case OPT_LEVEL_PERF:  return "PERF";
        case OPT_LEVEL_MAX:   return "MAX";
        default:              return "BALANCED";
        }
    case OPT_STATUS_OFF:
    default:                     return "OFF";
    }
}

static void draw_info_box(const Layout *lay)
{
    const char *title, *text;
    char head[160], extra[280];

    if (lay->info_h < 3 || lay->cols < 12)
        return;

    if (hover_kind == HOVER_PRESET && hover_idx >= 0 && hover_idx < npresets) {
        title = presets[hover_idx].name;
        text = presets[hover_idx].info;
        snprintf(head, sizeof head, " Preset: %s ", title);
    } else {
        title = option_info[focus].name;
        text = option_info[focus].info;
        if (focus == OPT_BRIGHTNESS) {
            snprintf(head, sizeof head, " Info: %s [%s, %d%%] ", title,
                     status_label(focus), core_get_brightness());
            snprintf(extra, sizeof extra, "%s Use +/- to adjust target (5%% steps).", text);
            text = extra;
        } else {
            snprintf(head, sizeof head, " Info: %s [%s] ", title, status_label(focus));
        }
    }
    draw_box(lay->info_row0, 1, lay->info_h, lay->cols - 2, head, COLOR_PAIR(CP_INFO));
    wrap_text(lay->info_row0 + 1, 3, lay->cols - 6, lay->info_h - 2, text, true);
}

/* Floating info popup next to the hovered option. */
static void draw_hover_popup(const Layout *lay)
{
    int popup_x, w, lines, h, y, row_in_list;
    const char *text;
    char head[96];

    if (hover_kind != HOVER_OPTION || hover_idx < 0 || hover_idx >= OPT_COUNT)
        return;

    popup_x = lay->list_hit_w + 1;
    if (popup_x < 30)
        popup_x = 30;
    if (lay->cols - popup_x - 1 < 24)
        return;

    w = lay->cols - popup_x - 1;
    if (w > POPUP_MAX_W)
        w = POPUP_MAX_W;

    text = option_info[hover_idx].info;
    lines = wrap_text(0, 0, w - 4, 40, text, false);
    h = lines + 2;
    if (h > lay->msg_row)
        h = lay->msg_row;
    if (h < 3)
        return;

    row_in_list = hover_idx - scroll_offset;
    if (row_in_list < 0)
        row_in_list = 0;
    y = lay->list_row0 + row_in_list;
    if (y + h > lay->msg_row)
        y = lay->msg_row - h;
    if (y < 0)
        y = 0;

    clear_rect(y, popup_x, h, w);
    snprintf(head, sizeof head, " %s [%s] ", option_info[hover_idx].name,
             status_label(hover_idx));
    draw_box(y, popup_x, h, w, head, COLOR_PAIR(CP_INFO));
    wrap_text(y + 1, popup_x + 2, w - 4, h - 2, text, true);
}

static void draw(Layout *lay)
{
    refresh_sysinfo_if_needed();
    compute_layout(lay);
    clamp_scroll(lay);
    erase();

    draw_status(lay);
    draw_presets(lay);
    draw_options(lay);
    draw_info_box(lay);
    draw_hover_popup(lay);

    if (lay->msg_row >= 0) {
        put(lay->msg_row, 2,
            message_is_error ? (COLOR_PAIR(CP_ERR) | A_BOLD) : COLOR_PAIR(CP_MSG),
            message);
    }
    if (lay->help_row >= 0) {
        put(lay->help_row, 2, A_DIM,
            "up/dn/pg move  space/click cycle  +/- dim/lvl  1-4 preset  r restore  q quit");
    }
    refresh();
}

static void apply_option_level_ui(int id, int new_level)
{
    char text[192];
    if (opt_status(id) == OPT_STATUS_UNAVAILABLE) {
        snprintf(text, sizeof text, "%s is not available on this hardware",
                 option_info[id].name);
        set_message(text, true);
        return;
    }
    if (opt_set_level(id, new_level) != 0) {
        set_message(core_last_error(), true);
        need_refresh = true;
        return;
    }
    need_refresh = true;
    snprintf(text, sizeof text, "%s set to %s", option_info[id].name,
             opt_level_name(new_level));
    set_message(text, false);
}

static void cycle_option(int id)
{
    OptStatus st;
    int lvl, next;

    state_load();
    st = opt_status(id);
    if (st == OPT_STATUS_UNAVAILABLE) {
        char text[160];
        snprintf(text, sizeof text, "%s is not available on this hardware",
                 option_info[id].name);
        set_message(text, true);
        return;
    }
    /* OFF -> BAL -> MAX -> PERF -> ULTRA -> OFF, skipping missing levels */
    lvl = (st == OPT_STATUS_OFF) ? OPT_LEVEL_OFF : opt_level(id);
    next = lvl;
    do {
        next = (next + 1) % OPT_LEVEL_COUNT;
    } while (next != OPT_LEVEL_OFF && !opt_level_supported(id, next));
    apply_option_level_ui(id, next);
}

static void adjust_plus_minus(int delta)
{
    if (focus == OPT_BRIGHTNESS) {
        int pct = core_get_brightness() + delta * 5;
        char text[160];
        if (pct < 1) pct = 1;
        if (pct > 100) pct = 100;
        core_set_brightness(pct);
        if (opt_status(OPT_BRIGHTNESS) == OPT_STATUS_ON ||
            opt_status(OPT_BRIGHTNESS) == OPT_STATUS_PARTIAL) {
            int lvl = opt_level(OPT_BRIGHTNESS);
            bool prev_dim = core_get_dim_only();
            int rc;
            if (delta > 0)
                core_set_dim_only(false);
            rc = opt_set_level(OPT_BRIGHTNESS, lvl > 0 ? lvl : OPT_LEVEL_MAX);
            core_set_dim_only(prev_dim);
            need_refresh = true;
            if (rc != 0) {
                set_message(core_last_error(), true);
                return;
            }
            snprintf(text, sizeof text, "Dim screen target applied: %d%%",
                     core_get_brightness());
        } else {
            need_refresh = true;
            snprintf(text, sizeof text, "Dim screen target: %d%% (inactive)",
                     core_get_brightness());
        }
        set_message(text, false);
        return;
    }

    state_load();
    if (opt_status(focus) == OPT_STATUS_UNAVAILABLE) {
        char text[160];
        snprintf(text, sizeof text, "%s is not available on this hardware",
                 option_info[focus].name);
        set_message(text, true);
        return;
    }
    int cur = opt_level(focus);
    int next = cur;
    do {
        next += delta;
    } while (next > OPT_LEVEL_OFF && next < OPT_LEVEL_COUNT &&
             !opt_level_supported(focus, next));
    if (next < OPT_LEVEL_OFF || next >= OPT_LEVEL_COUNT)
        return;
    if (next != cur)
        apply_option_level_ui(focus, next);
}

static void apply_preset_ui(int index)
{
    char text[160];
    if (preset_apply(index) != 0) {
        set_message(core_last_error(), true);
        need_refresh = true;
        return;
    }
    need_refresh = true;
    snprintf(text, sizeof text, "Preset applied: %s", presets[index].name);
    set_message(text, false);
}

static void update_hover(const Layout *lay, int x, int y)
{
    hover_kind = HOVER_NONE;
    hover_idx = -1;
    if (lay->list_h > 0 &&
        y >= lay->list_row0 && y < lay->list_row0 + lay->list_h &&
        x >= 1 && x < lay->list_hit_w) {
        int idx = scroll_offset + (y - lay->list_row0);
        if (idx >= 0 && idx < OPT_COUNT) {
            hover_kind = HOVER_OPTION;
            hover_idx = idx;
        }
    } else if (y == lay->preset_row) {
        for (int i = 0; i < npresets && i < MAX_PRESET_BTN; i++) {
            if (preset_w[i] > 0 && x >= preset_x[i] && x < preset_x[i] + preset_w[i]) {
                hover_kind = HOVER_PRESET;
                hover_idx = i;
                break;
            }
        }
    }
}

static void scroll_by(const Layout *lay, int delta)
{
    if (lay->list_h >= OPT_COUNT || lay->list_h <= 0) {
        focus = (focus + delta + OPT_COUNT) % OPT_COUNT;
        return;
    }
    int max_off = OPT_COUNT - lay->list_h;
    scroll_offset += delta;
    if (scroll_offset < 0)
        scroll_offset = 0;
    if (scroll_offset > max_off)
        scroll_offset = max_off;
    if (focus < scroll_offset)
        focus = scroll_offset;
    if (focus >= scroll_offset + lay->list_h)
        focus = scroll_offset + lay->list_h - 1;
}

static void handle_mouse(const Layout *lay, const MEVENT *ev)
{
    update_hover(lay, ev->x, ev->y);
#ifdef BUTTON4_PRESSED
    if (ev->bstate & BUTTON4_PRESSED) {
        scroll_by(lay, -1);
        update_hover(lay, ev->x, ev->y);
        return;
    }
#endif
#ifdef BUTTON5_PRESSED
    if (ev->bstate & BUTTON5_PRESSED) {
        scroll_by(lay, 1);
        update_hover(lay, ev->x, ev->y);
        return;
    }
#endif
    if (ev->bstate & BUTTON1_PRESSED) {
        if (hover_kind == HOVER_OPTION) {
            focus = hover_idx;
            cycle_option(hover_idx);
        } else if (hover_kind == HOVER_PRESET) {
            apply_preset_ui(hover_idx);
        }
    }
}

/* ---------- simple (preset-only) view for normal users ---------- */

static int simple_sel;
static int simple_row[MAX_PRESET_BTN], simple_h[MAX_PRESET_BTN];

/* Path of the powertune CLI: next to this binary, else from $PATH. */
static void find_cli(char *out, size_t n)
{
    char self[PATH_MAX - 16];
    ssize_t len = readlink("/proc/self/exe", self, sizeof self - 1);
    if (len > 0) {
        char *slash;
        self[len] = '\0';
        slash = strrchr(self, '/');
        if (slash) {
            *slash = '\0';
            snprintf(out, n, "%s/powertune", self);
            if (access(out, X_OK) == 0)
                return;
        }
    }
    snprintf(out, n, "powertune");
}

/* Runs argv, optionally with stdio silenced; returns exit status or -1. */
static int run_cmd(char *const argv[], bool quiet)
{
    pid_t pid = fork();
    int status;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        if (quiet) {
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) {
                dup2(fd, STDIN_FILENO);
                dup2(fd, STDOUT_FILENO);
                dup2(fd, STDERR_FILENO);
                if (fd > 2)
                    close(fd);
            }
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0)
        ;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* Runs 'powertune <a1> [a2]' as root: silently via 'sudo -n' when allowed
 * (see powertune.sudoers), otherwise drops out of curses so sudo can ask for
 * a password on the terminal. */
static int run_privileged(const char *what, const char *a1, const char *a2)
{
    char cli[PATH_MAX];
    int rc;
    find_cli(cli, sizeof cli);

    if (geteuid() == 0 || core_get_root()[0] != '\0') {
        char *const argv[] = { cli, (char *)a1, (char *)a2, NULL };
        return run_cmd(argv, true);
    }

    char *const nargv[] = { "sudo", "-n", cli, (char *)a1, (char *)a2, NULL };
    rc = run_cmd(nargv, true);
    if (rc == 0)
        return 0;

    def_prog_mode();
    endwin();
    printf("\n%s needs administrator rights.\n", what);
    fflush(stdout);
    char *const iargv[] = { "sudo", cli, (char *)a1, (char *)a2, NULL };
    rc = run_cmd(iargv, false);
    if (rc != 0) {
        printf("\nFailed (exit %d). Press Enter to return.", rc);
        fflush(stdout);
        int c;
        while ((c = getchar()) != '\n' && c != EOF)
            ;
    }
    reset_prog_mode();
    refresh();
    return rc;
}

static void simple_apply(int idx)
{
    char num[16], what[96], text[192];
    if (idx < 0 || idx >= npresets)
        return;
    snprintf(num, sizeof num, "%d", idx + 1);
    snprintf(what, sizeof what, "Switching to '%s'", presets[idx].name);
    if (run_privileged(what, "preset", num) == 0) {
        snprintf(text, sizeof text, "Mode set: %s", presets[idx].name);
        set_message(text, false);
    } else {
        snprintf(text, sizeof text, "Could not switch to %s (sudo denied or failed)",
                 presets[idx].name);
        set_message(text, true);
    }
    state_load();
    need_refresh = true;
}

static void simple_restore(void)
{
    if (run_privileged("Restoring original settings", "restore", NULL) == 0)
        set_message("Original settings restored", false);
    else
        set_message("Restore failed (sudo denied or failed)", true);
    state_load();
    need_refresh = true;
}

static void draw_simple(Layout *lay)
{
    int y;
    refresh_sysinfo_if_needed();
    compute_layout(lay);
    erase();
    draw_status(lay);

    y = HEADER_ROWS + 1;
    put(y, 2, A_BOLD | COLOR_PAIR(CP_TITLE), "Power mode");
    y += 2;
    for (int i = 0; i < npresets && i < MAX_PRESET_BTN; i++) {
        bool active = (cached_si.active_preset == i);
        bool sel = (i == simple_sel);
        int cp = (i == PRESET_SAVER) ? CP_MAX
               : (i == PRESET_BALANCED) ? CP_ON
               : (i == PRESET_PERFORMANCE) ? CP_PERF : CP_ULTRA;
        char line[128];
        int h;

        simple_row[i] = y;
        snprintf(line, sizeof line, "%s [%d] %-18s %s", sel ? ">" : " ", i + 1,
                 presets[i].name, active ? "(active)" : "");
        put(y, 2, A_BOLD | COLOR_PAIR(cp) | (sel ? A_REVERSE : 0), line);
        h = 1;
        if (lay->rows - y > 8) {
            int avail_w = lay->cols - 10;
            int maxr = sel ? 4 : 2;
            if (avail_w > 10) {
                attron(A_DIM);
                h += wrap_text(y + 1, 8, avail_w, maxr, presets[i].info, true);
                attroff(A_DIM);
            }
        }
        simple_h[i] = h;
        y += h + 1;
        if (y >= lay->msg_row)
            break;
    }
    if (cached_si.active_preset < 0 && cached_si.active_knobs > 0 && y < lay->msg_row)
        put(y, 2, COLOR_PAIR(CP_WARN), "Current settings: custom (set in the full view)");

    put(lay->msg_row, 2,
        message_is_error ? (COLOR_PAIR(CP_ERR) | A_BOLD) : COLOR_PAIR(CP_MSG), message);
    put(lay->help_row, 2, A_DIM,
        "up/dn select  enter/click apply  1-4 apply  r restore originals  q quit"
        "  (sudo powertune-tui: all options)");
    refresh();
}

static void run_simple(void)
{
    Layout lay;
    int ch;
    state_load();
    simple_sel = (core_get_active_preset() >= 0) ? core_get_active_preset() : PRESET_BALANCED;
    set_message("Choose a power mode. Enter applies it (asks for your sudo password if needed).",
                false);
    while (!quit_requested) {
        draw_simple(&lay);
        ch = getch();
        if (quit_requested || ch == 'q' || ch == 'Q')
            break;
        switch (ch) {
        case ERR:
        case KEY_RESIZE:
            clear();
            break;
        case KEY_UP:
        case 'k':
            simple_sel = (simple_sel + npresets - 1) % npresets;
            break;
        case KEY_DOWN:
        case 'j':
            simple_sel = (simple_sel + 1) % npresets;
            break;
        case ' ':
        case '\n':
        case KEY_ENTER:
            simple_apply(simple_sel);
            break;
        case 'r':
        case 'R':
            simple_restore();
            break;
        case 'f':
        case 'F':
            need_refresh = true;
            clearok(stdscr, TRUE);
            break;
        case KEY_MOUSE: {
            MEVENT ev;
            if (getmouse(&ev) == OK && (ev.bstate & BUTTON1_PRESSED)) {
                for (int i = 0; i < npresets && i < MAX_PRESET_BTN; i++) {
                    if (ev.y >= simple_row[i] && ev.y < simple_row[i] + simple_h[i]) {
                        simple_sel = i;
                        simple_apply(i);
                        break;
                    }
                }
            }
            break;
        }
        default:
            if (ch >= '1' && ch < '1' + npresets) {
                simple_sel = ch - '1';
                simple_apply(simple_sel);
            }
            break;
        }
    }
}

int main(int argc, char **argv)
{
    struct sigaction sa;
    Layout lay;
    int ch;
    bool simple = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--simple") == 0) {
            simple = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("usage: powertune-tui [--simple]\n\n"
                   "  As a normal user: pick a power mode (Power saver, Balanced,\n"
                   "  Performance, Ultra performance); applied through sudo.\n"
                   "  As root (sudo powertune-tui): every low-level option and the presets.\n"
                   "  --simple  show the power-mode picker even when run as root\n");
            return 0;
        } else {
            fprintf(stderr, "powertune-tui: unknown argument '%s' (try --help)\n", argv[i]);
            return 2;
        }
    }
    if (geteuid() != 0 && core_get_root()[0] == '\0')
        simple = true;
    core_set_verbose(false);

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    atexit(cleanup_tui);

    initscr();
    tui_active = true;
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
#ifdef NCURSES_VERSION
    set_escdelay(25);
#endif

    if (has_colors()) {
        start_color();
        use_default_colors();
        init_pair(CP_ON, COLOR_GREEN, -1);
        init_pair(CP_MAX, COLOR_CYAN, -1);
        init_pair(CP_WARN, COLOR_YELLOW, -1);
        init_pair(CP_OFF, COLOR_WHITE, -1);
        init_pair(CP_TITLE, COLOR_CYAN, -1);
        init_pair(CP_ACCENT, COLOR_MAGENTA, -1);
        init_pair(CP_INFO, COLOR_CYAN, -1);
        init_pair(CP_MSG, COLOR_YELLOW, -1);
        init_pair(CP_ERR, COLOR_RED, -1);
        init_pair(CP_PERF, COLOR_YELLOW, -1);
        init_pair(CP_ULTRA, COLOR_RED, -1);
    }

    /* Report mouse motion so hovering can show the info popup. Motion
     * reporting needs a terminal that supports xterm mode 1003. */
    mousemask(ALL_MOUSE_EVENTS | REPORT_MOUSE_POSITION, NULL);
    mouseinterval(0);
    timeout(1000);          /* redraw about once a second to show live status */

    if (simple) {
        run_simple();
        cleanup_tui();
        return 0;
    }

    set_message("Ready. Space/click cycles OFF/BAL/MAX/PERF/ULTRA, +/- adjusts level, 1-4 presets.",
                false);
    compute_layout(&lay);

    while (!quit_requested) {
        draw(&lay);
        ch = getch();
        if (quit_requested)
            break;
        if (ch == ERR)
            continue;
        if (ch == KEY_MOUSE) {
            MEVENT ev;
            if (getmouse(&ev) == OK)
                handle_mouse(&lay, &ev);
            continue;
        }
        if (ch == KEY_RESIZE) {
            hover_kind = HOVER_NONE;
            hover_idx = -1;
            clear();
            compute_layout(&lay);
            clamp_scroll(&lay);
            continue;
        }

        /* Any keyboard action dismisses sticky mouse hover popups */
        hover_kind = HOVER_NONE;
        hover_idx = -1;

        switch (ch) {
        case 27: /* Esc */
            break;
        case 'q':
        case 'Q':
            goto done;
        case KEY_UP:
        case 'k':
            focus = (focus + OPT_COUNT - 1) % OPT_COUNT;
            break;
        case KEY_DOWN:
        case 'j':
            focus = (focus + 1) % OPT_COUNT;
            break;
        case KEY_PPAGE: {
            int step = (lay.list_h > 1) ? lay.list_h - 1 : 1;
            focus -= step;
            if (focus < 0)
                focus = 0;
            break;
        }
        case KEY_NPAGE: {
            int step = (lay.list_h > 1) ? lay.list_h - 1 : 1;
            focus += step;
            if (focus >= OPT_COUNT)
                focus = OPT_COUNT - 1;
            break;
        }
        case KEY_HOME:
            focus = 0;
            break;
        case KEY_END:
            focus = OPT_COUNT - 1;
            break;
        case ' ':
        case '\n':
        case KEY_ENTER:
            cycle_option(focus);
            break;
        case '+':
        case '=':
            adjust_plus_minus(1);
            break;
        case '-':
        case '_':
            adjust_plus_minus(-1);
            break;
        case 'f':
        case 'F':
        case '\f':
            need_refresh = true;
            clearok(stdscr, TRUE);
            break;
        case 'r':
        case 'R': {
            char text[160];
            int n = restore_all();
            need_refresh = true;
            if (core_last_error()[0] != '\0') {
                set_message(core_last_error(), true);
            } else {
                snprintf(text, sizeof text, "Restored %d setting(s)", n);
                set_message(text, false);
            }
            break;
        }
        default:
            if (ch >= '1' && ch <= '9') {
                int idx = ch - '1';
                if (idx < npresets)
                    apply_preset_ui(idx);
            }
            break;
        }
    }

done:
    cleanup_tui();
    return 0;
}
