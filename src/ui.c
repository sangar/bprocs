#include "ui.h"

#include <assert.h>
#include <math.h>
#include <string.h>

#include "mc/term/ansi.h"
#include "mc/term/spinner.h"
#include "tui/canvas.h"
#include "tui/dialog.h"
#include "tui/draw.h"
#include "tui/element.h"
#include "tui/field.h"
#include "tui/hints.h"
#include "tui/input.h"
#include "tui/list.h"
#include "tui/toast.h"
#include "mc/text/utf8.h"
#include "format.h"

static const float INTRO_MS = 700.0f;
static const float FLASH_MS = 1500.0f;

enum {
    PULSE_MS = 2400,
    CORE_COLUMN = 16, // "C12 ■■■■■■ 100%" and a gap
    NAME_MIN = 12,
};

enum {
    GLYPH_DOT = 0x25CF,       // ●
    GLYPH_CIRCLE = 0x25CB,    // ○
    GLYPH_SQUARE = 0x25A0,    // ■
    GLYPH_CHECK = 0x2714,     // ✔
    GLYPH_CROSS = 0x2716,     // ✖
    GLYPH_RESTART = 0x21BB,   // ↻
    GLYPH_WAITING = 0x25CC,   // ◌
    GLYPH_BLOCKED = 0x2298,   // ⊘
    GLYPH_DIVIDER = 0x2502,   // │
    GLYPH_EXPANDED = 0x25BE,  // ▾
    GLYPH_COLLAPSED = 0x25B8, // ▸
};

enum { GROUP_INDENT = 2 }; // where a proc under a header starts, past the header's arrow

static const float TAU = 6.2831853f;

static const Theme *current_theme(const App *app)
{
    return app_theme(app);
}

static float elapsed_ms(const App *app, int64_t since_ns)
{
    return (float)(app->now_ns - since_ns) / (float)NS_PER_MILLISECOND;
}

static float ease_out(float t)
{
    t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
    float rest = 1.0f - t;
    return 1.0f - rest * rest * rest;
}

// wave runs between 0 and 1 once a period, shifted by phase periods.
// spinner_glyph is the frame of libmc's dots spinner at time now_ns, so that
// every spinner on the screen turns together.
static uint32_t spinner_glyph(int64_t now_ns)
{
    size_t position = 0;
    uint32_t glyph = ' ';
    utf8_decode(spinner_frame(SPINNER_DOTS, now_ns / NS_PER_MILLISECOND), &position, &glyph);
    return glyph;
}

static float wave(const App *app, int period_ms, float phase)
{
    float t = (float)(app->now_ns / NS_PER_MILLISECOND % period_ms) / (float)period_ms;
    return 0.5f + 0.5f * sinf((t - phase) * TAU);
}

static Panel panel_style(const App *app, String title, Rgb title_color, String info, Rgb info_color, bool focused)
{
    const Theme *theme = current_theme(app);
    return (Panel) {
        .title = title,
        .title_color = title_color,
        .info = info,
        .info_color = info_color,
        .border = focused ? rgb_mix(theme->ui.focus, theme->ui.border, 0.55f) : theme->ui.border,
        .glow = focused ? theme->ui.focus : rgb_mix(theme->ui.border, theme->ui.focus, 0.4f),
    };
}

// keep copies as much of text as fits in label, whole characters only, and
// returns the copy, which lasts until label is written again.
static String keep(char label[static LABEL_BYTES], String text)
{
    size_t len = 0;
    size_t position = 0;
    while (position < text.len) {
        uint32_t codepoint;
        utf8_decode(text, &position, &codepoint);
        if (position > LABEL_BYTES) {
            break;
        }
        len = position;
    }
    memcpy(label, text.data, len);
    return (String) { label, len };
}

Rgb app_accent(const App *app, size_t index)
{
    const ProcSpec *spec = &app->views[index].spec;
    return spec->has_color ? spec->color : current_theme(app)->ui.accents[index % TUI_ACCENTS];
}

// ---- system ----

static void draw_cores(App *app, Rect area, int columns)
{
    const Theme *theme = current_theme(app);
    const SystemStats *stats = &app->system;
    size_t rows = (size_t)area.height;
    size_t shown = min_size(stats->core_count, (size_t)columns * rows);
    for (size_t i = 0; i < shown; i++) {
        int x = area.x + (int)(i / rows) * CORE_COLUMN;
        int y = area.y + (int)(i % rows);
        float share = stats->cores[i];
        screen_text(app->canvas, x, y, 3, str_format(app->frame, "C%zu", i), theme->ui.muted, 0);
        draw_meter(app->canvas, x + 4, y, 6, share, tui_theme_levels(&theme->ui), theme->ui.faint, (MeterGlyphs) { 0 });
        String percent = str_format(app->frame, "%3.0f%%", (double)share * 100.0);
        screen_text(app->canvas, x + 11, y, 4, percent, gradient_at(tui_theme_levels(&theme->ui), share), 0);
    }
}

static void draw_cpu(App *app, Rect rect)
{
    const Theme *theme = current_theme(app);
    const SystemStats *stats = &app->system;
    String info = str_format(app->frame, "load %.2f %.2f %.2f", stats->load[0], stats->load[1], stats->load[2]);
    draw_panel(app->canvas, rect, panel_style(app, S("cpu"), theme->ui.text, info, theme->ui.muted, false));
    Rect inner = rect_inner(rect);
    if (inner.width < 12 || inner.height < 1) {
        return;
    }
    int columns = 0;
    if (stats->core_count > 0 && inner.width >= 48) {
        size_t needed = (stats->core_count + (size_t)inner.height - 1) / (size_t)inner.height;
        int room = inner.width / 2 / CORE_COLUMN;
        columns = (int)needed < room ? (int)needed : room;
    }
    int panel = columns * CORE_COLUMN;
    Rect graph = { inner.x, inner.y, inner.width - panel, inner.height };
    draw_graph(app->canvas, graph, &stats->cpu, 1.0f, tui_theme_levels(&theme->ui), false);
    float now = history_newest(&stats->cpu);
    int x = graph.x + 1;
    x += screen_text(app->canvas, x, graph.y, 6, S("total "), theme->ui.muted, 0);
    String percent = str_format(app->frame, "%.0f%%", (double)now * 100.0);
    x += screen_text(app->canvas, x, graph.y, 6, percent, gradient_at(tui_theme_levels(&theme->ui), now), ATTR_BOLD);
    String span = format_span(app->frame, stats->uptime_seconds * NS_PER_SECOND);
    String uptime = str_format(app->frame, "up %.*s", (int)span.len, span.data);
    if (inner.height > 1) {
        screen_text(app->canvas, graph.x + 1, graph.y + graph.height - 1, graph.width - 2, uptime, theme->ui.muted, 0);
    }
    if (columns > 0) {
        draw_cores(app, (Rect) { graph.x + graph.width, inner.y, panel, inner.height }, columns);
    }
}

static void draw_usage_line(App *app, int x, int y, int width, String label, uint64_t used, uint64_t total)
{
    const Theme *theme = current_theme(app);
    screen_text(app->canvas, x, y, width, label, theme->ui.muted, 0);
    String used_text = format_size(app->frame, used);
    String total_text = format_size(app->frame, total);
    String amount = str_format(app->frame, "%.*s / %.*s", (int)used_text.len, used_text.data, (int)total_text.len,
                               total_text.data);
    draw_text_right(app->canvas, x + width, y, amount, theme->ui.text, 0);
}

static void draw_memory(App *app, Rect rect)
{
    const Theme *theme = current_theme(app);
    const SystemStats *stats = &app->system;
    float share = history_newest(&stats->memory);
    String info = str_format(app->frame, "%.0f%%", (double)share * 100.0);
    draw_panel(app->canvas, rect, panel_style(app, S("mem"), theme->ui.text, info, gradient_at(theme->memory, share), false));
    Rect inner = rect_inner(rect);
    if (inner.width < 12 || inner.height < 2) {
        return;
    }
    int y = inner.y;
    draw_usage_line(app, inner.x, y++, inner.width, S("used"), stats->memory_used, stats->memory_total);
    draw_meter(app->canvas, inner.x, y++, inner.width, share, theme->memory, theme->ui.faint, (MeterGlyphs) { 0 });
    if (stats->swap_total > 0 && inner.height >= 6) {
        float swap = (float)((double)stats->swap_used / (double)stats->swap_total);
        draw_usage_line(app, inner.x, y++, inner.width, S("swap"), stats->swap_used, stats->swap_total);
        draw_meter(app->canvas, inner.x, y++, inner.width, swap, theme->memory, theme->ui.faint, (MeterGlyphs) { 0 });
    }
    Rect graph = { inner.x, y, inner.width, inner.y + inner.height - y };
    if (graph.height > 0) {
        draw_graph(app->canvas, graph, &stats->memory, 1.0f, theme->memory, false);
    }
}

static void draw_network(App *app, Rect rect)
{
    const Theme *theme = current_theme(app);
    const SystemStats *stats = &app->system;
    draw_panel(app->canvas, rect, panel_style(app, S("net"), theme->ui.text, S(""), theme->ui.muted, false));
    Rect inner = rect_inner(rect);
    if (inner.width < 8 || inner.height < 2) {
        return;
    }
    size_t span = (size_t)inner.width * 2;
    float peak = fmaxf(history_peak(&stats->download, span), history_peak(&stats->upload, span));
    float scale = fmaxf(peak * 1.1f, 1024.0f);
    int top = (inner.height + 1) / 2;
    Rect down = { inner.x, inner.y, inner.width, top };
    Rect up = { inner.x, inner.y + top, inner.width, inner.height - top };
    draw_graph(app->canvas, down, &stats->download, scale, theme->download, false);
    draw_graph(app->canvas, up, &stats->upload, scale, theme->upload, true);
    String received = format_rate(app->frame, history_newest(&stats->download));
    String sent = format_rate(app->frame, history_newest(&stats->upload));
    int x = inner.x + 1;
    screen_text(app->canvas, x, inner.y, inner.width - 2,
                str_format(app->frame, "▼ %.*s", (int)received.len, received.data), theme->download.end, ATTR_BOLD);
    screen_text(app->canvas, x, inner.y + inner.height - 1, inner.width - 2,
                str_format(app->frame, "▲ %.*s", (int)sent.len, sent.data), theme->upload.middle, ATTR_BOLD);
    String peak_text = format_rate(app->frame, peak);
    draw_text_right(app->canvas, inner.x + inner.width - 1, inner.y, str_format(app->frame, "max %.*s",
                                                                                 (int)peak_text.len, peak_text.data),
                    theme->ui.muted, 0);
}

// ---- process list ----

typedef struct {
    int name_x;
    int name_width;
    int port_x;
    int cpu_x;
    int spark_x;
    int memory_x;
    int status_x;
    bool port;
    bool cpu;
    bool spark;
    bool memory;
    bool status;
} Columns;

enum { PORT_WIDTH = 6, CPU_WIDTH = 5, SPARK_WIDTH = 8, MEMORY_WIDTH = 5, STATUS_WIDTH = 8 };

// list_columns chooses the columns that fit, most useful first, and places
// them from the right edge.
static Columns list_columns(Rect inner)
{
    Columns columns = { .name_x = inner.x + 3 };
    int room = inner.width - 4 - NAME_MIN;
    struct {
        bool *shown;
        int width;
    } wanted[] = {
        { &columns.cpu, CPU_WIDTH },   { &columns.memory, MEMORY_WIDTH }, { &columns.status, STATUS_WIDTH },
        { &columns.spark, SPARK_WIDTH }, { &columns.port, PORT_WIDTH },
    };
    for (size_t i = 0; i < countof(wanted); i++) {
        if (room >= wanted[i].width + 1) {
            *wanted[i].shown = true;
            room -= wanted[i].width + 1;
        }
    }
    int x = inner.x + inner.width - 1;
    if (columns.status) {
        x -= STATUS_WIDTH;
        columns.status_x = x--;
    }
    if (columns.memory) {
        x -= MEMORY_WIDTH;
        columns.memory_x = x--;
    }
    if (columns.spark) {
        x -= SPARK_WIDTH;
        columns.spark_x = x--;
    }
    if (columns.cpu) {
        x -= CPU_WIDTH;
        columns.cpu_x = x--;
    }
    if (columns.port) {
        x -= PORT_WIDTH;
        columns.port_x = x--;
    }
    columns.name_width = x - columns.name_x;
    return columns;
}

static void status_mark(App *app, size_t index, ProcStatus status, uint32_t *glyph, Rgb *color)
{
    const Theme *theme = current_theme(app);
    *glyph = GLYPH_CIRCLE;
    *color = theme->ui.muted;
    if (status.restart_at_ns != 0) {
        *glyph = GLYPH_RESTART;
        *color = theme->ui.warning;
        return;
    }
    switch (status.state) {
    case PROC_RUNNING: {
        float pulse = wave(app, PULSE_MS, (float)index * 0.12f);
        *glyph = GLYPH_DOT;
        *color = rgb_mix(theme->ui.success, theme->ui.background, 0.45f * (1.0f - pulse));
        return;
    }
    case PROC_STARTING:
        *glyph = spinner_glyph(app->now_ns);
        *color = theme->ui.warning;
        return;
    case PROC_STOPPING:
        *glyph = spinner_glyph(app->now_ns);
        *color = theme->ui.error;
        return;
    case PROC_EXITED:
        *glyph = GLYPH_CHECK;
        *color = rgb_mix(theme->ui.success, theme->ui.muted, 0.4f);
        return;
    case PROC_CRASHED:
    case PROC_FAILED:
        *glyph = GLYPH_CROSS;
        *color = theme->ui.error;
        return;
    case PROC_STOPPED:
        *glyph = GLYPH_SQUARE;
        *color = theme->ui.muted;
        return;
    case PROC_WAITING:
        *glyph = GLYPH_WAITING;
        *color = rgb_mix(theme->ui.warning, theme->ui.muted, 0.5f);
        return;
    case PROC_BLOCKED:
        *glyph = GLYPH_BLOCKED;
        *color = theme->ui.error;
        return;
    case PROC_IDLE:
        return;
    }
}

// status_word says how a process is doing in a few characters.
static String status_word(App *app, ProcStatus status, Rgb *color)
{
    const Theme *theme = current_theme(app);
    *color = theme->ui.muted;
    if (status.restart_at_ns != 0) {
        *color = theme->ui.warning;
        String wait = format_span(app->frame, status.restart_at_ns - app->now_ns + NS_PER_SECOND);
        return str_format(app->frame, "↻ %.*s", (int)wait.len, wait.data);
    }
    switch (status.state) {
    case PROC_RUNNING:
        *color = status.health == HEALTH_UNHEALTHY ? theme->ui.error : theme->ui.text;
        return format_span(app->frame, app->now_ns - status.started_ns);
    case PROC_WAITING:
        return S("waiting");
    case PROC_BLOCKED:
        *color = theme->ui.error;
        return S("blocked");
    case PROC_STARTING:
        *color = theme->ui.warning;
        return S("starting");
    case PROC_STOPPING:
        *color = theme->ui.warning;
        return S("stopping");
    case PROC_STOPPED:
        return S("stopped");
    case PROC_EXITED:
        return S("done");
    case PROC_CRASHED:
        *color = theme->ui.error;
        return status.signal != 0 ? format_signal(app->frame, status.signal)
                                  : str_format(app->frame, "exit %d", status.exit_code);
    case PROC_FAILED:
        *color = theme->ui.error;
        return S("failed");
    case PROC_IDLE:
        return S("idle");
    }
    return S("");
}

// flash_row reddens the row of a process that has just crashed or failed,
// fading over FLASH_MS.
static void flash_row(App *app, Rect inner, int y, const ProcView *view)
{
    ProcState state = view->status.state;
    float flash_ms = elapsed_ms(app, view->state_changed_ns);
    if ((state != PROC_CRASHED && state != PROC_FAILED) || flash_ms >= FLASH_MS) {
        return;
    }
    Rgb failed = current_theme(app)->ui.error;
    for (int x = inner.x; x < inner.x + inner.width; x++) {
        Cell *cell = screen_cell(app->canvas, x, y);
        if (cell != nullptr) {
            float along = (float)(x - inner.x) / (float)inner.width;
            float strength = (1.0f - flash_ms / FLASH_MS) * (1.0f - along * 0.6f);
            cell->bg = rgb_mix(cell->bg, failed, strength * 0.45f);
        }
    }
}

// draw_usage fills the cpu, sparkline and memory columns of a row.
static void draw_usage(App *app, Columns columns, int y, const ProcStats *stats, bool active)
{
    const Theme *theme = current_theme(app);
    if (columns.cpu) {
        String cpu = active ? str_format(app->frame, "%.0f%%", (double)stats->cpu_now * 100.0) : S("·");
        draw_text_right(app->canvas, columns.cpu_x + CPU_WIDTH, y, cpu,
                        active ? gradient_at(tui_theme_levels(&theme->ui), stats->cpu_now) : theme->ui.muted, 0);
    }
    if (columns.spark) {
        float scale = fmaxf(1.0f, history_peak(&stats->cpu, SPARK_WIDTH));
        draw_sparkline(app->canvas, columns.spark_x, y, SPARK_WIDTH, &stats->cpu, scale, tui_theme_levels(&theme->ui), theme->ui.faint, (String) { 0 });
    }
    if (columns.memory) {
        String memory = active && stats->memory_now > 0 ? format_size(app->frame, stats->memory_now) : S("·");
        draw_text_right(app->canvas, columns.memory_x + MEMORY_WIDTH, y, memory, active ? theme->ui.text : theme->ui.muted,
                        0);
    }
}

// draw_proc_row draws a proc; under a header, indented and by its short name.
static void draw_proc_row(App *app, Rect inner, Columns columns, int y, size_t row)
{
    const Theme *theme = current_theme(app);
    size_t index = app->rows[row].proc;
    const ProcView *view = &app->views[index];
    const ProcSpec *spec = &view->spec;
    ProcStatus status = view->status;
    bool selected = row == app->selected;
    bool active = proc_state_active(status.state);
    int indent = app->rows[row].grouped ? GROUP_INDENT : 0;
    flash_row(app, inner, y, view);

    uint32_t glyph;
    Rgb glyph_color;
    status_mark(app, index, status, &glyph, &glyph_color);
    screen_glyph(app->canvas, inner.x + 1 + indent, y, glyph, glyph_color, 0);

    Rgb name_color = app_accent(app, index);
    if (!active && status.state != PROC_CRASHED) {
        name_color = rgb_mix(name_color, theme->ui.muted, 0.55f);
    }
    String name = indent > 0 ? group_short_name(spec->name) : spec->name;
    int name_width = columns.name_width - indent;
    screen_text(app->canvas, columns.name_x + indent, y, name_width, name, name_color,
                selected ? ATTR_BOLD : 0);
    if (columns.port && spec->port > 0) {
        screen_text(app->canvas, columns.port_x, y, PORT_WIDTH, str_format(app->frame, ":%d", spec->port),
                    theme->ui.muted, 0);
    }
    draw_usage(app, columns, y, &view->stats, active);
    if (columns.status) {
        Rgb color;
        String word = ansi_truncate(status_word(app, status, &color), STATUS_WIDTH);
        draw_text_right(app->canvas, columns.status_x + STATUS_WIDTH, y, word, color, 0);
    }
}

// is_up is whether a proc is as it should be once started: running, or a job that succeeded.
static bool is_up(ProcState state)
{
    return state == PROC_RUNNING || state == PROC_EXITED;
}

// count_group counts the procs of a group that are up and that run.
static void count_group(const App *app, size_t group, size_t *up, size_t *active)
{
    const Group *g = &app->groups[group];
    *up = 0;
    *active = 0;
    for (size_t i = g->first; i < g->first + g->count; i++) {
        *up += is_up(app->views[i].status.state);
        *active += proc_state_active(app->views[i].status.state);
    }
}

// group_word says how a group is doing: how many of its procs are up while
// they are fine, else how its proc most in need of attention is.
static String group_word(App *app, size_t group, Rgb *color)
{
    const Theme *theme = current_theme(app);
    ProcStatus worst = app->group_views[group].status;
    size_t up;
    size_t active;
    count_group(app, group, &up, &active);
    if (active == 0 || group_rank(worst) > RANK_RUNNING) {
        return status_word(app, worst, color);
    }
    *color = up == app->groups[group].count ? theme->ui.text : theme->ui.muted;
    return str_format(app->frame, "%zu/%zu", up, app->groups[group].count);
}

// draw_header draws a group: the status of its proc most in need of
// attention, an arrow that says whether its procs show, and their usage added up.
static void draw_header(App *app, Rect inner, Columns columns, int y, size_t row)
{
    const Theme *theme = current_theme(app);
    size_t group = app->rows[row].group;
    const Group *g = &app->groups[group];
    const ProcView *view = &app->group_views[group];
    size_t up;
    size_t active;
    count_group(app, group, &up, &active);
    flash_row(app, inner, y, view);

    uint32_t glyph;
    Rgb glyph_color;
    status_mark(app, app_group_worst(app, group), view->status, &glyph, &glyph_color);
    screen_glyph(app->canvas, inner.x + 1, y, glyph, glyph_color, 0);
    screen_glyph(app->canvas, columns.name_x, y, g->expanded ? GLYPH_EXPANDED : GLYPH_COLLAPSED, theme->ui.muted, 0);

    Rgb name_color = app_accent(app, g->first);
    if (active == 0 && view->status.state != PROC_CRASHED) {
        name_color = rgb_mix(name_color, theme->ui.muted, 0.55f);
    }
    int name_width = columns.name_width - GROUP_INDENT;
    screen_text(app->canvas, columns.name_x + GROUP_INDENT, y, name_width, g->name, name_color,
                ATTR_BOLD);
    draw_usage(app, columns, y, &view->stats, active > 0);
    if (columns.status) {
        Rgb color;
        String word = ansi_truncate(group_word(app, group, &color), STATUS_WIDTH);
        draw_text_right(app->canvas, columns.status_x + STATUS_WIDTH, y, word, color, 0);
    }
}

static void draw_list_header(App *app, Rect inner, Columns columns)
{
    const Theme *theme = current_theme(app);
    Rgb color = rgb_mix(theme->ui.muted, theme->ui.text, 0.25f);
    int y = inner.y;
    screen_text(app->canvas, columns.name_x, y, columns.name_width, S("name"), color, ATTR_BOLD);
    if (columns.port) {
        screen_text(app->canvas, columns.port_x, y, PORT_WIDTH, S("port"), color, ATTR_BOLD);
    }
    if (columns.cpu) {
        draw_text_right(app->canvas, columns.cpu_x + CPU_WIDTH, y, S("cpu"), color, ATTR_BOLD);
    }
    if (columns.memory) {
        draw_text_right(app->canvas, columns.memory_x + MEMORY_WIDTH, y, S("mem"), color, ATTR_BOLD);
    }
    if (columns.status) {
        draw_text_right(app->canvas, columns.status_x + STATUS_WIDTH, y, S("up"), color, ATTR_BOLD);
    }
}

// Hooks are what a widget of the app is given: the app, and what to tell it.
typedef struct Hooks {
    App *app;
    UiEvents events;
} Hooks;

static void paint_list_header(Canvas *canvas, const void *state)
{
    App *app = ((const Hooks *)state)->app;
    app->canvas = canvas_screen(canvas);
    Rect inner = { 0, 0, canvas_size(canvas).width, 1 };
    if (inner.width >= NAME_MIN) {
        draw_list_header(app, inner, list_columns(inner));
    }
}

// animates reports whether the row of view changes with time: its mark
// pulses or spins, a restart counts down, or a new state still flashes.
static bool animates(const App *app, const ProcView *view)
{
    ProcStatus status = view->status;
    return status.state == PROC_RUNNING || status.state == PROC_STARTING || status.state == PROC_STOPPING ||
           status.restart_at_ns != 0 || elapsed_ms(app, view->state_changed_ns) < FLASH_MS;
}

static void paint_list_row(Canvas *canvas, size_t row, bool selected, const void *state)
{
    App *app = ((const Hooks *)state)->app;
    app->canvas = canvas_screen(canvas);
    const Row *shown = &app->rows[row];
    if (animates(app, shown->header ? &app->group_views[shown->group] : &app->views[shown->proc])) {
        canvas_animate(canvas);
    }
    Rect inner = { 0, 0, canvas_size(canvas).width, 1 };
    if (inner.width < NAME_MIN) {
        return;
    }
    Columns columns = list_columns(inner);
    app->rows[row].header ? draw_header(app, inner, columns, 0, row) : draw_proc_row(app, inner, columns, 0, row);
}

static void list_selected(Element list, size_t row, void *state)
{
    Hooks *hooks = state;
    hooks->events.selected(list, row, hooks->app);
}

static void list_clicked_again(Element list, size_t row, void *state)
{
    Hooks *hooks = state;
    hooks->events.clicked_again(list, row, hooks->app);
}

static void update_procs(App *app)
{
    size_t running = 0;
    for (size_t i = 0; i < app->view_count; i++) {
        running += proc_state_active(app->views[i].status.state);
    }
    String info = str_format(app->frame, "%zu/%zu up", running, app->view_count);
    element_set_info(app->procs, keep(app->procs_info, info), tui_rgb(current_theme(app)->ui.success));
    tui_list_set_count(app->procs, app->row_count);
    tui_list_select(app->procs, app->selected);
}

// ---- details of the selected process ----

static int draw_fact(App *app, int x, int y, int end, String label, String value)
{
    const Theme *theme = current_theme(app);
    int width = (int)utf8_width(label) + 1 + (int)utf8_width(value);
    if (x + width > end) {
        return x;
    }
    x += screen_text(app->canvas, x, y, end - x, label, theme->ui.muted, 0) + 1;
    x += screen_text(app->canvas, x, y, end - x, value, theme->ui.text, 0);
    return x + 2;
}

static String state_label(App *app, size_t index, Rgb *color)
{
    const Theme *theme = current_theme(app);
    ProcStatus status = app->views[index].status;
    switch (status.state) {
    case PROC_RUNNING:
        *color = status.health == HEALTH_UNHEALTHY ? theme->ui.error : theme->ui.success;
        return status.health == HEALTH_UNHEALTHY ? S("running · unhealthy")
               : status.health == HEALTH_HEALTHY ? S("running · healthy")
                                                 : S("running");
    case PROC_WAITING: {
        *color = theme->ui.warning;
        String names = app_waiting_for(app, index);
        return str_format(app->frame, "waiting for %.*s", (int)names.len, names.data);
    }
    case PROC_BLOCKED:
        *color = theme->ui.error;
        return S("blocked");
    case PROC_STARTING:
        *color = theme->ui.warning;
        return S("starting");
    case PROC_STOPPING:
        *color = theme->ui.warning;
        return S("stopping");
    case PROC_CRASHED: {
        *color = theme->ui.error;
        if (status.signal == 0) {
            return str_format(app->frame, "crashed · exit %d", status.exit_code);
        }
        String name = format_signal(app->frame, status.signal);
        return str_format(app->frame, "crashed · %.*s", (int)name.len, name.data);
    }
    case PROC_FAILED:
        *color = theme->ui.error;
        return S("failed to start");
    case PROC_EXITED:
        *color = theme->ui.muted;
        return S("exited");
    case PROC_STOPPED:
        *color = theme->ui.muted;
        return S("stopped");
    case PROC_IDLE:
        *color = theme->ui.muted;
        return S("not started");
    }
    *color = theme->ui.muted;
    return S("");
}

static void draw_graph_label(App *app, int x, int y, String label, String value, Rgb value_color)
{
    const Theme *theme = current_theme(app);
    x += screen_text(app->canvas, x, y, 8, label, theme->ui.muted, 0) + 1;
    screen_text(app->canvas, x, y, 12, value, value_color, ATTR_BOLD);
}

// draw_detail_graphs draws the cpu and memory history of stats in the rows
// of inner below its first, above its last.
static void draw_detail_graphs(App *app, Rect inner, const ProcStats *stats)
{
    const Theme *theme = current_theme(app);
    int graph_height = inner.height - 2;
    if (graph_height < 1) {
        return;
    }
    int left_width = (inner.width - 1) / 2;
    Rect cpu = { inner.x, inner.y + 1, left_width, graph_height };
    Rect memory = { inner.x + left_width + 1, inner.y + 1, inner.width - left_width - 1, graph_height };
    size_t span = (size_t)cpu.width * 2;
    // Scaled to the recent peak, so that a mostly idle process still shows its activity.
    float cpu_scale = fmaxf(0.1f, history_peak(&stats->cpu, span) * 1.15f);
    float memory_scale = fmaxf(1024.0f * 1024.0f, history_peak(&stats->memory, span) * 1.25f);
    draw_graph(app->canvas, cpu, &stats->cpu, cpu_scale, tui_theme_levels(&theme->ui), false);
    draw_graph(app->canvas, memory, &stats->memory, memory_scale, theme->memory, false);
    for (int y = cpu.y; y < cpu.y + cpu.height; y++) {
        screen_glyph(app->canvas, cpu.x + cpu.width, y, GLYPH_DIVIDER, theme->ui.faint, 0);
    }
    float cpu_now = stats->cpu_now;
    draw_graph_label(app, cpu.x + 1, cpu.y, S("cpu"), str_format(app->frame, "%.1f%%", (double)cpu_now * 100.0),
                     gradient_at(tui_theme_levels(&theme->ui), cpu_now));
    draw_graph_label(app, memory.x + 1, memory.y, S("mem"), format_size(app->frame, stats->memory_now),
                     theme->memory.middle);
    float cpu_peak = history_peak(&stats->cpu, span);
    if (cpu_peak > 0.0f) {
        String peak = str_format(app->frame, "peak %.0f%%", (double)cpu_peak * 100.0);
        draw_text_right(app->canvas, cpu.x + cpu.width - 1, cpu.y, peak, theme->ui.muted, 0);
    }
    String memory_peak = format_size(app->frame, (uint64_t)history_peak(&stats->memory, span));
    draw_text_right(app->canvas, memory.x + memory.width - 1, memory.y,
                    str_format(app->frame, "peak %.*s", (int)memory_peak.len, memory_peak.data), theme->ui.muted, 0);
}

// draw_bottom_line puts a problem, or else text, on the last row of inner.
static void draw_bottom_line(App *app, Rect inner, const char *problem, String text)
{
    const Theme *theme = current_theme(app);
    int bottom = inner.y + inner.height - 1;
    if (problem[0] != '\0') {
        String line = str_format(app->frame, "✖ %s", problem);
        screen_text(app->canvas, inner.x + 1, bottom, inner.width - 2, line, theme->ui.error,
                    0);
        return;
    }
    screen_text(app->canvas, inner.x + 1, bottom, inner.width - 2, text,
                rgb_mix(theme->ui.muted, theme->ui.text, 0.2f), ATTR_ITALIC);
}

static void draw_proc_detail(App *app, Rect rect, size_t index)
{
    const ProcView *view = &app->views[index];
    const ProcSpec *spec = &view->spec;
    ProcStatus status = view->status;
    Rgb state_color;
    String state = state_label(app, index, &state_color);
    draw_panel(app->canvas, rect, panel_style(app, spec->name, app_accent(app, index), state, state_color, false));
    Rect inner = rect_inner(rect);
    if (inner.width < 20 || inner.height < 3) {
        return;
    }
    const ProcStats *stats = &view->stats;
    bool active = proc_state_active(status.state);
    int end = inner.x + inner.width;
    int x = inner.x + 1;
    if (active) {
        x = draw_fact(app, x, inner.y, end, S("pid"), str_format(app->frame, "%d", status.pid));
        x = draw_fact(app, x, inner.y, end, S("up"), format_span(app->frame, app->now_ns - status.started_ns));
        x = draw_fact(app, x, inner.y, end, S("procs"), str_format(app->frame, "%zu", stats->processes));
        x = draw_fact(app, x, inner.y, end, S("threads"), str_format(app->frame, "%zu", stats->threads));
    }
    x = draw_fact(app, x, inner.y, end, S("restarts"), str_format(app->frame, "%u", status.restarts));
    if (spec->need_count > 0) {
        StringList names = { 0 };
        for (size_t i = 0; i < spec->need_count; i++) {
            strlist_push(app->frame, &names, app->views[spec->needs[i]].spec.name);
        }
        draw_fact(app, x, inner.y, end, S("needs"), str_join(app->frame, names, S(" ")));
    }
    draw_bottom_line(app, inner, status.problem,
                     str_format(app->frame, "$ %.*s", (int)spec->command.len, spec->command.data));
    draw_detail_graphs(app, inner, stats);
}

// draw_group_detail shows a group: how its proc most in need of attention
// is, how many are up, and their usage added up.
static void draw_group_detail(App *app, Rect rect, size_t group)
{
    const Theme *theme = current_theme(app);
    const Group *g = &app->groups[group];
    const ProcView *view = &app->group_views[group];
    size_t worst = app_group_worst(app, group);
    Rgb state_color;
    String state = state_label(app, worst, &state_color);
    size_t up;
    size_t active;
    count_group(app, group, &up, &active);
    if (group_rank(view->status) > RANK_RUNNING) {
        String name = group_short_name(app->views[worst].spec.name);
        state = str_format(app->frame, "%.*s · %.*s", (int)name.len, name.data, (int)state.len, state.data);
    } else if (active > 0) {
        state = str_format(app->frame, "%zu/%zu up", up, g->count);
        state_color = up == g->count ? theme->ui.success : theme->ui.muted;
    }
    draw_panel(app->canvas, rect, panel_style(app, g->name, app_accent(app, g->first), state, state_color, false));
    Rect inner = rect_inner(rect);
    if (inner.width < 20 || inner.height < 3) {
        return;
    }
    const ProcStats *stats = &view->stats;
    unsigned restarts = 0;
    StringList names = { 0 };
    for (size_t i = g->first; i < g->first + g->count; i++) {
        restarts += app->views[i].status.restarts;
        strlist_push(app->frame, &names, group_short_name(app->views[i].spec.name));
    }
    int end = inner.x + inner.width;
    int x = inner.x + 1;
    x = draw_fact(app, x, inner.y, end, S("procs"), str_format(app->frame, "%zu", stats->processes));
    x = draw_fact(app, x, inner.y, end, S("threads"), str_format(app->frame, "%zu", stats->threads));
    draw_fact(app, x, inner.y, end, S("restarts"), str_format(app->frame, "%u", restarts));
    draw_bottom_line(app, inner, view->status.problem, str_join(app->frame, names, S(" · ")));
    draw_detail_graphs(app, inner, stats);
}

static void draw_detail(App *app, Rect rect)
{
    const Row *row = &app->rows[app->selected];
    row->header ? draw_group_detail(app, rect, row->group) : draw_proc_detail(app, rect, row->proc);
}

// ---- log ----

static String placeholder(ProcStatus status)
{
    switch (status.state) {
    case PROC_IDLE:
        return S("not started · press s to start");
    case PROC_WAITING:
        return S("waiting for what it needs…");
    case PROC_STARTING:
    case PROC_RUNNING:
        return S("waiting for output…");
    default:
        return S("no output");
    }
}

static String log_info(App *app, const ProcView *view, Rgb *color)
{
    const Theme *theme = current_theme(app);
    if (app->attached) {
        *color = theme->ui.highlight;
        return S("attached · ctrl-a detaches");
    }
    if (app->filtering) {
        *color = theme->ui.highlight;
        String search = app_search(app);
        return str_format(app->frame, "only \"%.*s\"", (int)search.len, search.data);
    }
    if (!view->position.held) {
        *color = theme->ui.success;
        return S("● live");
    }
    *color = theme->ui.warning;
    uint64_t end = logbuf_end(view->log);
    uint64_t newer = end > view->position.anchor + 1 ? end - 1 - view->position.anchor : 0;
    return str_format(app->frame, "↓ %llu newer lines", (unsigned long long)newer);
}

Element ui_log(App *app)
{
    ProcView *view = app_log_view(app);
    tui_log_show(app->log, view->log, &view->position);
    return app->log;
}

static void update_log(App *app)
{
    const Theme *theme = current_theme(app);
    Element log = ui_log(app);
    const ProcView *view = app_log_view(app);
    String title = str_format(app->frame, "log · %.*s", (int)view->spec.name.len, view->spec.name.data);
    Rgb title_color = app->show_all ? theme->ui.text : app_accent(app, app->rows[app->selected].proc);
    element_set_title(log, keep(app->log_title, title), tui_rgb(title_color));
    Rgb info_color;
    String info = log_info(app, view, &info_color);
    element_set_info(log, keep(app->log_info, info), tui_rgb(info_color));
    TuiColor border = { 0 };
    if (app->attached) {
        Rgb glow = rgb_mix(theme->ui.highlight, theme->ui.focus, wave(app, PULSE_MS, 0.0f));
        border = tui_rgb(rgb_mix(glow, theme->ui.border, 0.5f));
    }
    element_set_border_color(log, border);
    tui_log_search(log, app_search(app), app->filtering);
    tui_log_set_placeholder(log, app->show_all                     ? S("lines of every process show here as they come")
                                 : app->rows[app->selected].header ? S("lines of its processes show here as they come")
                                                                   : placeholder(view->status));
    tui_log_set_cursor(log, app->attached);
}

// ---- footer, toast and overlays ----

static void draw_brand(const App *app, Screen *screen, int x, int y)
{
    const Theme *theme = current_theme(app);
    Gradient gradient = { theme->ui.accents[0], theme->ui.accents[1], theme->ui.accents[6] };
    String brand = S("bprocs");
    float shift = (float)(app->now_ns / NS_PER_MILLISECOND % 6000) / 6000.0f;
    for (size_t i = 0; i < brand.len; i++) {
        float t = fmodf((float)i / (float)brand.len * 0.7f + shift * 2.0f, 2.0f);
        t = t > 1.0f ? 2.0f - t : t;
        screen_glyph(screen, x + (int)i, y, (uint32_t)brand.data[i], gradient_at(gradient, t), ATTR_BOLD);
    }
}

// FooterMode is what the footer shows before its hints, or in their place.
typedef enum FooterMode {
    FOOTER_HINTS,
    FOOTER_ATTACHED, // a pill, and where keys go, in place of the hints
    FOOTER_SEARCH,   // the search being typed
    FOOTER_DAEMON_GONE,
} FooterMode;

static FooterMode footer_mode(const App *app)
{
    return app->attached        ? FOOTER_ATTACHED
           : app->typing_search ? FOOTER_SEARCH
           : app->daemon_gone   ? FOOTER_DAEMON_GONE
                                : FOOTER_HINTS;
}

// pill_text is the word in the pill the footer starts with, if any.
static String pill_text(FooterMode mode)
{
    return mode == FOOTER_ATTACHED ? S(" ATTACHED ") : mode == FOOTER_DAEMON_GONE ? S(" DAEMON STOPPED ") : S("");
}

// measure_lead and paint_lead are the start of the footer: a column of
// space, then a pill and a space after it, or the / of a search.
static TuiSize measure_lead(const void *state)
{
    FooterMode mode = footer_mode(state);
    int pill = (int)utf8_width(pill_text(mode));
    return (TuiSize) { mode == FOOTER_SEARCH ? 2 : pill > 0 ? pill + 2 : 1, 1 };
}

static void paint_lead(Canvas *canvas, const void *state)
{
    const Theme *theme = current_theme(state);
    Screen *screen = canvas_screen(canvas);
    FooterMode mode = footer_mode(state);
    if (mode == FOOTER_SEARCH) {
        screen_text(screen, 1, 0, 1, S("/"), theme->ui.highlight, ATTR_BOLD);
        return;
    }
    String pill = pill_text(mode);
    int width = (int)utf8_width(pill);
    if (width > 0) {
        screen_paint(screen, (Rect) { 1, 0, width, 1 }, mode == FOOTER_ATTACHED ? theme->ui.highlight : theme->ui.error);
        screen_text(screen, 1, 0, width, pill, theme->ui.background, ATTR_BOLD);
    }
}

static void paint_attached_text(Canvas *canvas, const void *state)
{
    const App *app = state;
    const ProcSpec *spec = &app->views[app->rows[app->selected].proc].spec;
    String text = str_format(app->frame, "keys go to %.*s · ctrl-a detaches", (int)spec->name.len, spec->name.data);
    screen_text(canvas_screen(canvas), 0, 0, canvas_size(canvas).width, text, current_theme(app)->ui.text, 0);
}

// The end of the footer: "bprocs" 2 columns from the hints and 2 from the
// clock, which leaves the last column blank.
enum { BRAND_GAP = 2, BRAND_WIDTH = 6 };

static TuiSize measure_brand(const void *state)
{
    const App *app = state;
    String clock = format_clock(app->frame, app->wall_ns);
    return (TuiSize) { 2 * BRAND_GAP + BRAND_WIDTH + (int)utf8_width(clock) + 1, 1 };
}

static void paint_brand(Canvas *canvas, const void *state)
{
    const App *app = state;
    Screen *screen = canvas_screen(canvas);
    draw_brand(app, screen, BRAND_GAP, 0);
    String clock = format_clock(app->frame, app->wall_ns);
    screen_text(screen, 2 * BRAND_GAP + BRAND_WIDTH, 0, (int)utf8_width(clock), clock, current_theme(app)->ui.muted, 0);
}

static const char *const HINTS[][2] = {
    { "↑↓", "select" }, { "⏎", "attach" }, { "s", "start" }, { "x", "stop" }, { "r", "restart" },
    { "tab", "log" },   { "?", "help" },   { "q", "quit" },  { "D", "down" },
};
static const char *const SEARCH_HINTS[][2] = { { "⏎", "find" }, { "esc", "cancel" } };
static const char *const DAEMON_HINTS[][2] = { { "u", "start it again" }, { "q", "quit" } };

static_assert(countof(HINTS) <= countof(((App *)nullptr)->footer_hints), "the footer holds every hint");

static void update_footer(App *app)
{
    FooterMode mode = footer_mode(app);
    element_set_hidden(app->search_gap, mode != FOOTER_SEARCH);
    element_set_hidden(app->attached_text, mode != FOOTER_ATTACHED);
    element_set_hidden(app->hints, mode == FOOTER_ATTACHED);
    const char *const(*table)[2] = mode == FOOTER_SEARCH        ? SEARCH_HINTS
                                   : mode == FOOTER_DAEMON_GONE ? DAEMON_HINTS
                                                                : HINTS;
    size_t count = mode == FOOTER_SEARCH        ? countof(SEARCH_HINTS)
                   : mode == FOOTER_DAEMON_GONE ? countof(DAEMON_HINTS)
                                                : countof(HINTS);
    for (size_t i = 0; i < count; i++) {
        app->footer_hints[i] = (TuiHint) { S(table[i][0]), S(table[i][1]) };
    }
    tui_hints_set(app->hints, app->footer_hints, count);
}

// ---- dialogs ----

static const struct {
    const char *keys;
    const char *what;
} HELP_KEYS[] = {
    { "↑ ↓  j k", "select a process, or scroll the log" },
    { "enter  i", "attach: type into the process" },
    { "h l  ← →", "hide or show an app's processes; enter too" },
    { "ctrl-a", "detach again" },
    { "tab", "move between the list and the log" },
    { "s  x  r", "start, stop, restart" },
    { "K", "kill at once (SIGKILL)" },
    { "S  X", "start all, stop all" },
    { "D", "down: stop everything, then quit" },
    { "pgup pgdn", "scroll the log a page" },
    { "g  G", "oldest output, newest output" },
    { "f  c", "follow on or off, clear the log" },
    { "/  n N", "search the log, next older, next newer" },
    { "&", "show only the lines found, or all again" },
    { "a", "the log of every process together" },
    { "o", "open http://localhost:port" },
    { "p", "switch to another running project" },
    { "R", "reload the config" },
    { "1 2 3 4", "hide or show cpu, mem, net, details" },
    { "t", "next colour theme" },
    { "q", "quit, leaving everything running" },
    { "mouse", "click to select, wheel to scroll" },
};

static void paint_help(Canvas *canvas, const void *state)
{
    const Theme *theme = current_theme(state);
    Screen *screen = canvas_screen(canvas);
    int width = canvas_size(canvas).width;
    for (size_t i = 0; i < countof(HELP_KEYS); i++) {
        screen_text(screen, 1, (int)i, 12, S(HELP_KEYS[i].keys), theme->ui.highlight, ATTR_BOLD);
        screen_text(screen, 14, (int)i, width - 15, S(HELP_KEYS[i].what), theme->ui.text, 0);
    }
}

static void paint_daemon(Canvas *canvas, size_t row, bool selected, const void *state)
{
    const App *app = state;
    const Theme *theme = current_theme(app);
    const Daemon *daemon = &app->daemons[row];
    Screen *screen = canvas_screen(canvas);
    String count = str_format(app->frame, "%zu/%zu up", daemon->running, daemon->total);
    int right = draw_text_right(screen, canvas_size(canvas).width - 1, 0, count, theme->ui.muted, 0);
    bool current = str_equal(daemon->config_path, app->config_path);
    screen_text(screen, 2, 0, right - 4, daemon->config_path, current ? theme->ui.highlight : theme->ui.text,
                selected ? ATTR_BOLD : 0);
}

static void paint_no_daemons(Canvas *canvas, const void *state)
{
    screen_text(canvas_screen(canvas), 1, 0, canvas_size(canvas).width - 2, S("no daemon runs"),
                current_theme(state)->ui.muted, ATTR_ITALIC);
}

static void paint_going_down(Canvas *canvas, const void *state)
{
    const App *app = state;
    const Theme *theme = current_theme(app);
    Screen *screen = canvas_screen(canvas);
    int width = canvas_size(canvas).width;
    size_t left = 0;
    for (size_t i = 0; i < app->view_count; i++) {
        left += proc_state_active(app->views[i].status.state);
    }
    String text = str_format(app->frame, "stopping %zu of %zu processes", left, app->down_total);
    canvas_animate(canvas); // the spinner
    screen_glyph(screen, 1, 0, spinner_glyph(app->now_ns), theme->ui.warning, 0);
    screen_text(screen, 3, 0, width - 4, text, theme->ui.text, 0);
    float done = app->down_total > 0 ? 1.0f - (float)left / (float)app->down_total : 1.0f;
    draw_meter(screen, 1, 1, width - 2, done, tui_theme_levels(&theme->ui), theme->ui.faint, (MeterGlyphs) { 0 });
    screen_text(screen, 1, 2, width - 2, S("D again kills them · q leaves"), theme->ui.muted, ATTR_ITALIC);
}

void ui_show_help(App *app)
{
    element_set_info(tui_dialog_panel(app->help), S(current_theme(app)->name), (TuiColor) { 0 });
    Error presented = tui_present(app->help, nullptr);
    assert(presented == ERR_OK);
}

void ui_show_switcher(App *app, size_t current)
{
    tui_list_set_count(app->switcher_list, app->daemon_count);
    tui_list_select(app->switcher_list, current);
    element_set_hidden(app->switcher_list, app->daemon_count == 0);
    element_set_hidden(app->no_daemons, app->daemon_count > 0);
    Error presented = tui_present(app->switcher, nullptr);
    assert(presented == ERR_OK);
}

void ui_show_down(App *app)
{
    tui_dismiss(app->ui);
    Error presented = tui_present(app->down, nullptr);
    assert(presented == ERR_OK);
}

static void draw_intro(App *app, Rect rect)
{
    float intro = elapsed_ms(app, app->started_ns) / INTRO_MS;
    if (intro < 1.0f) {
        screen_shade(app->canvas, rect, 0.1f + 0.9f * ease_out(intro));
    }
}

// ---- the boxes ----

typedef struct BoxState {
    App *app;
    UiBox kind;
} BoxState;

// DRAW draws each box but the list's, the log's and the footer's, which hold widgets.
static void (*const DRAW[UI_BOX_COUNT])(App *app, Rect rect) = {
    [UI_CPU] = draw_cpu,       [UI_MEMORY] = draw_memory, [UI_NETWORK] = draw_network,
    [UI_DETAIL] = draw_detail, [UI_INTRO] = draw_intro,
};

// box_rect is where box kind goes on the screen.
static Rect box_rect(const App *app, UiBox kind)
{
    const Layout *layout = &app->layout;
    switch (kind) {
    case UI_CPU:
        return layout->cpu;
    case UI_MEMORY:
        return layout->memory;
    case UI_NETWORK:
        return layout->network;
    case UI_PROCS:
        return layout->procs;
    case UI_DETAIL:
        return layout->detail;
    case UI_LOG:
        return layout->log;
    case UI_FOOTER:
        return layout->footer;
    case UI_INTRO:
    case UI_BOX_COUNT:
        break;
    }
    return (Rect) { 0, 0, layout->footer.width, layout->footer.y + layout->footer.height };
}

static bool box_shown(const App *app, UiBox kind)
{
    const Layout *layout = &app->layout;
    switch (kind) {
    case UI_CPU:
        return layout->show_cpu;
    case UI_MEMORY:
        return layout->show_memory;
    case UI_NETWORK:
        return layout->show_network;
    case UI_PROCS:
    case UI_LOG:
        return app->view_count > 0;
    case UI_DETAIL:
        return app->view_count > 0 && layout->show_detail;
    case UI_FOOTER:
    case UI_INTRO:
    case UI_BOX_COUNT:
        break;
    }
    return true;
}

static TuiSize measure_box(const void *state)
{
    const BoxState *box = state;
    Rect rect = box_rect(box->app, box->kind);
    return (TuiSize) { rect.width, rect.height };
}

static void paint_box(Canvas *canvas, const void *state)
{
    const BoxState *box = state;
    App *app = box->app;
    app->canvas = canvas_screen(canvas);
    if (box->kind == UI_INTRO && elapsed_ms(app, app->started_ns) < INTRO_MS) {
        canvas_animate(canvas);
    }
    TuiSize size = canvas_size(canvas);
    DRAW[box->kind](app, (Rect) { 0, 0, size.width, size.height });
}

static void add(Element parent, Element child)
{
    Error added = element_add(parent, child, nullptr);
    assert(added == ERR_OK);
}

// painted is an element of rows rows that paint draws, given the app.
static Element painted(App *app, int rows, void (*paint)(Canvas *canvas, const void *state))
{
    return element_create(app->ui, (ElementSpec) { .height = tui_cells(rows), .ops = { .paint = paint }, .state = app });
}

static Element add_dialog(App *app, TuiDialogSpec spec)
{
    Element dialog = tui_dialog_create(app->ui, spec);
    element_set_z(dialog, 1); // over the toast, as it is the later sibling
    add(tui_root(app->ui), dialog);
    return dialog;
}

void ui_build(App *app, UiEvents events)
{
    Element root = tui_root(app->ui);
    for (UiBox kind = 0; kind < UI_BOX_COUNT; kind++) {
        BoxState *box = arena_push(app->arena, sizeof *box);
        *box = (BoxState) { app, kind };
        bool intro = kind == UI_INTRO;
        app->boxes[kind] = element_create(app->ui, (ElementSpec) {
                                                       .position = TUI_ABSOLUTE,
                                                       .width = tui_fit(),
                                                       .height = tui_fit(),
                                                       .z = intro ? 2 : 0,
                                                       .pass_through = intro,
                                                       .ops = { .measure = measure_box,
                                                                .paint = DRAW[kind] != nullptr ? paint_box : nullptr },
                                                       .state = box,
                                                   });
        add(root, app->boxes[kind]);
    }
    Hooks *hooks = arena_push(app->arena, sizeof *hooks);
    *hooks = (Hooks) { app, events };
    // The widgets are absolute, so that the boxes keep their own size
    // whatever the widgets would like to be.
    app->procs = tui_list_create(app->ui,
                                 (ElementSpec) { .position = TUI_ABSOLUTE, .border = BORDER_ROUNDED, .title = S("procs") },
                                 (TuiListSpec) { .paint_row = paint_list_row,
                                                 .paint_header = paint_list_header,
                                                 .changed = list_selected,
                                                 .activate = list_clicked_again,
                                                 .state = hooks });
    add(app->boxes[UI_PROCS], app->procs);
    app->log = tui_log_create(app->ui, (ElementSpec) { .position = TUI_ABSOLUTE, .border = BORDER_ROUNDED });
    add(app->boxes[UI_LOG], app->log);

    Element footer = element_create(app->ui, (ElementSpec) { .flow = FLOW_ROW, .position = TUI_ABSOLUTE });
    add(app->boxes[UI_FOOTER], footer);
    add(footer, element_create(app->ui, (ElementSpec) { .width = tui_fit(),
                                                        .ops = { .measure = measure_lead, .paint = paint_lead },
                                                        .state = app }));
    app->search = tui_field_create(app->ui, (ElementSpec) { .width = tui_fit(), .hidden = true },
                                   (TuiFieldSpec) { .capacity = SEARCH_BYTES });
    add(footer, app->search);
    app->search_gap = element_create(app->ui, (ElementSpec) { .width = tui_cells(1), .hidden = true });
    add(footer, app->search_gap);
    app->attached_text = element_create(app->ui, (ElementSpec) { .hidden = true,
                                                                 .ops = { .paint = paint_attached_text },
                                                                 .state = app });
    add(footer, app->attached_text);
    app->hints = tui_hints_create(app->ui, (ElementSpec) { 0 }, app->footer_hints, 0);
    add(footer, app->hints);
    add(footer, element_create(app->ui, (ElementSpec) { .width = tui_fit(),
                                                        .ops = { .measure = measure_brand, .paint = paint_brand },
                                                        .state = app }));

    app->toast = tui_toast_create(app->ui);
    element_set_offset(app->toast, -1, -1);
    add(root, app->toast);

    app->help = add_dialog(app, (TuiDialogSpec) { .title = S("keys"), .width = tui_cells(58), .height = tui_fit(),
                                                  .event = events.dialog, .state = app });
    add(tui_dialog_panel(app->help), painted(app, (int)countof(HELP_KEYS), paint_help));

    app->switcher = add_dialog(app, (TuiDialogSpec) { .title = S("projects"), .info = S("⏎ switch · esc"),
                                                      .width = tui_cells(72), .height = tui_fit(),
                                                      .event = events.dialog, .state = app });
    app->switcher_list = tui_list_create(app->ui, (ElementSpec) { .height = tui_fit() },
                                         (TuiListSpec) { .paint_row = paint_daemon, .state = app });
    add(tui_dialog_panel(app->switcher), app->switcher_list);
    app->no_daemons = painted(app, 1, paint_no_daemons);
    add(tui_dialog_panel(app->switcher), app->no_daemons);

    app->down = add_dialog(app, (TuiDialogSpec) { .title = S("down"), .width = tui_cells(46), .height = tui_fit(),
                                                  .shade = 0.5, .event = events.dialog, .state = app });
    add(tui_dialog_panel(app->down), painted(app, 3, paint_going_down));
}

void ui_frame(App *app)
{
    const Theme *theme = current_theme(app);
    tui_set_theme(app->ui, &theme->ui);
    for (UiBox kind = 0; kind < UI_BOX_COUNT; kind++) {
        Rect rect = box_rect(app, kind);
        element_set_offset(app->boxes[kind], rect.x, rect.y);
        element_set_hidden(app->boxes[kind], !box_shown(app, kind));
        element_invalidate(app->boxes[kind], WORK_LAYOUT);
    }
    if (app->view_count == 0) {
        update_footer(app);
        tui_frame(app->ui, app->frame, app->screen);
        return;
    }
    update_procs(app);
    update_log(app);
    update_footer(app);
    TuiLogPosition before = app_log_view(app)->position;
    tui_frame(app->ui, app->frame, app->screen);
    // The log view settles where it shows as it paints, back to the newest
    // lines when they all fit: draw again so that its border says where.
    TuiLogPosition after = app_log_view(app)->position;
    if (after.held != before.held || after.anchor != before.anchor) {
        update_log(app);
        tui_frame(app->ui, app->frame, app->screen);
    }
}
