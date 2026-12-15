#include "ui.h"

#include <assert.h>
#include <math.h>

#include "mc/term/ansi.h"
#include "tui/canvas.h"
#include "tui/draw.h"
#include "tui/element.h"
#include "mc/text/unicode.h"
#include "mc/text/utf8.h"
#include "format.h"

static const float INTRO_MS = 700.0f;
static const float TOAST_MS = 2600.0f;
static const float TOAST_FADE_IN_MS = 150.0f;
static const float TOAST_FADE_OUT_MS = 400.0f;
static const float FLASH_MS = 1500.0f;

enum {
    PULSE_MS = 2400,
    BLINK_MS = 1000,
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
    GLYPH_SELECTED = 0x258E,  // ▎
    GLYPH_DIVIDER = 0x2502,   // │
    GLYPH_THUMB = 0x2503,     // ┃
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
// spinner_glyph is the frame of a braille spinner at time now_ns.
static uint32_t spinner_glyph(int64_t now_ns)
{
    static const uint32_t FRAMES[] = { 0x280B, 0x2819, 0x2839, 0x2838, 0x283C, 0x2834, 0x2826, 0x2827, 0x2807, 0x280F };
    int64_t frame = now_ns / (80 * NS_PER_MILLISECOND);
    return FRAMES[(size_t)(frame % (int64_t)countof(FRAMES))];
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
        .border = focused ? rgb_mix(theme->focus, theme->border, 0.55f) : theme->border,
        .glow = focused ? theme->focus : rgb_mix(theme->border, theme->focus, 0.4f),
    };
}

Rgb app_accent(const App *app, size_t index)
{
    const ProcSpec *spec = &app->views[index].spec;
    return spec->has_color ? spec->color : current_theme(app)->accents[index % THEME_ACCENTS];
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
        screen_text(app->canvas, x, y, 3, str_format(app->frame, "C%zu", i), theme->muted, 0);
        draw_meter(app->canvas, x + 4, y, 6, share, theme->cpu, theme->faint, (MeterGlyphs) { 0 });
        String percent = str_format(app->frame, "%3.0f%%", (double)share * 100.0);
        screen_text(app->canvas, x + 11, y, 4, percent, gradient_at(theme->cpu, share), 0);
    }
}

static void draw_cpu(App *app, Rect rect)
{
    const Theme *theme = current_theme(app);
    const SystemStats *stats = &app->system;
    String info = str_format(app->frame, "load %.2f %.2f %.2f", stats->load[0], stats->load[1], stats->load[2]);
    draw_panel(app->canvas, rect, panel_style(app, S("cpu"), theme->text, info, theme->muted, false));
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
    draw_graph(app->canvas, graph, &stats->cpu, 1.0f, theme->cpu, false);
    float now = history_newest(&stats->cpu);
    int x = graph.x + 1;
    x += screen_text(app->canvas, x, graph.y, 6, S("total "), theme->muted, 0);
    String percent = str_format(app->frame, "%.0f%%", (double)now * 100.0);
    x += screen_text(app->canvas, x, graph.y, 6, percent, gradient_at(theme->cpu, now), ATTR_BOLD);
    String span = format_span(app->frame, stats->uptime_seconds * NS_PER_SECOND);
    String uptime = str_format(app->frame, "up %.*s", (int)span.len, span.data);
    if (inner.height > 1) {
        screen_text(app->canvas, graph.x + 1, graph.y + graph.height - 1, graph.width - 2, uptime, theme->muted, 0);
    }
    if (columns > 0) {
        draw_cores(app, (Rect) { graph.x + graph.width, inner.y, panel, inner.height }, columns);
    }
}

static void draw_usage_line(App *app, int x, int y, int width, String label, uint64_t used, uint64_t total)
{
    const Theme *theme = current_theme(app);
    screen_text(app->canvas, x, y, width, label, theme->muted, 0);
    String used_text = format_size(app->frame, used);
    String total_text = format_size(app->frame, total);
    String amount = str_format(app->frame, "%.*s / %.*s", (int)used_text.len, used_text.data, (int)total_text.len,
                               total_text.data);
    draw_text_right(app->canvas, x + width, y, amount, theme->text, 0);
}

static void draw_memory(App *app, Rect rect)
{
    const Theme *theme = current_theme(app);
    const SystemStats *stats = &app->system;
    float share = history_newest(&stats->memory);
    String info = str_format(app->frame, "%.0f%%", (double)share * 100.0);
    draw_panel(app->canvas, rect, panel_style(app, S("mem"), theme->text, info, gradient_at(theme->memory, share), false));
    Rect inner = rect_inner(rect);
    if (inner.width < 12 || inner.height < 2) {
        return;
    }
    int y = inner.y;
    draw_usage_line(app, inner.x, y++, inner.width, S("used"), stats->memory_used, stats->memory_total);
    draw_meter(app->canvas, inner.x, y++, inner.width, share, theme->memory, theme->faint, (MeterGlyphs) { 0 });
    if (stats->swap_total > 0 && inner.height >= 6) {
        float swap = (float)((double)stats->swap_used / (double)stats->swap_total);
        draw_usage_line(app, inner.x, y++, inner.width, S("swap"), stats->swap_used, stats->swap_total);
        draw_meter(app->canvas, inner.x, y++, inner.width, swap, theme->memory, theme->faint, (MeterGlyphs) { 0 });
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
    draw_panel(app->canvas, rect, panel_style(app, S("net"), theme->text, S(""), theme->muted, false));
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
                    theme->muted, 0);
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
    *color = theme->muted;
    if (status.restart_at_ns != 0) {
        *glyph = GLYPH_RESTART;
        *color = theme->starting;
        return;
    }
    switch (status.state) {
    case PROC_RUNNING: {
        float pulse = wave(app, PULSE_MS, (float)index * 0.12f);
        *glyph = GLYPH_DOT;
        *color = rgb_mix(theme->running, theme->background, 0.45f * (1.0f - pulse));
        return;
    }
    case PROC_STARTING:
        *glyph = spinner_glyph(app->now_ns);
        *color = theme->starting;
        return;
    case PROC_STOPPING:
        *glyph = spinner_glyph(app->now_ns);
        *color = theme->failed;
        return;
    case PROC_EXITED:
        *glyph = GLYPH_CHECK;
        *color = rgb_mix(theme->running, theme->muted, 0.4f);
        return;
    case PROC_CRASHED:
    case PROC_FAILED:
        *glyph = GLYPH_CROSS;
        *color = theme->failed;
        return;
    case PROC_STOPPED:
        *glyph = GLYPH_SQUARE;
        *color = theme->muted;
        return;
    case PROC_WAITING:
        *glyph = GLYPH_WAITING;
        *color = rgb_mix(theme->starting, theme->muted, 0.5f);
        return;
    case PROC_BLOCKED:
        *glyph = GLYPH_BLOCKED;
        *color = theme->failed;
        return;
    case PROC_IDLE:
        return;
    }
}

// status_word says how a process is doing in a few characters.
static String status_word(App *app, ProcStatus status, Rgb *color)
{
    const Theme *theme = current_theme(app);
    *color = theme->muted;
    if (status.restart_at_ns != 0) {
        *color = theme->starting;
        String wait = format_span(app->frame, status.restart_at_ns - app->now_ns + NS_PER_SECOND);
        return str_format(app->frame, "↻ %.*s", (int)wait.len, wait.data);
    }
    switch (status.state) {
    case PROC_RUNNING:
        *color = status.health == HEALTH_UNHEALTHY ? theme->failed : theme->text;
        return format_span(app->frame, app->now_ns - status.started_ns);
    case PROC_WAITING:
        return S("waiting");
    case PROC_BLOCKED:
        *color = theme->failed;
        return S("blocked");
    case PROC_STARTING:
        *color = theme->starting;
        return S("starting");
    case PROC_STOPPING:
        *color = theme->starting;
        return S("stopping");
    case PROC_STOPPED:
        return S("stopped");
    case PROC_EXITED:
        return S("done");
    case PROC_CRASHED:
        *color = theme->failed;
        return status.signal != 0 ? format_signal(app->frame, status.signal)
                                  : str_format(app->frame, "exit %d", status.exit_code);
    case PROC_FAILED:
        *color = theme->failed;
        return S("failed");
    case PROC_IDLE:
        return S("idle");
    }
    return S("");
}

static void paint_row(App *app, Rect inner, int y, size_t row, const ProcView *view)
{
    const Theme *theme = current_theme(app);
    bool selected = row == app->selected;
    ProcStatus status = view->status;
    float flash_ms = elapsed_ms(app, view->state_changed_ns);
    bool flashing = (status.state == PROC_CRASHED || status.state == PROC_FAILED) && flash_ms < FLASH_MS;
    for (int x = inner.x; x < inner.x + inner.width; x++) {
        Cell *cell = screen_cell(app->canvas, x, y);
        if (cell == nullptr) {
            continue;
        }
        float along = (float)(x - inner.x) / (float)inner.width;
        Rgb bg = selected ? rgb_mix(theme->selection, theme->background, along * along * 0.85f) : theme->background;
        if (flashing) {
            float strength = (1.0f - flash_ms / FLASH_MS) * (1.0f - along * 0.6f);
            bg = rgb_mix(bg, theme->failed, strength * 0.45f);
        }
        cell->bg = bg;
    }
    if (selected) {
        Rgb marker = app->focus == FOCUS_PROCS ? theme->focus : theme->muted;
        screen_glyph(app->canvas, inner.x, y, GLYPH_SELECTED, marker, 0);
    }
}

// draw_usage fills the cpu, sparkline and memory columns of a row.
static void draw_usage(App *app, Columns columns, int y, const ProcStats *stats, bool active)
{
    const Theme *theme = current_theme(app);
    if (columns.cpu) {
        String cpu = active ? str_format(app->frame, "%.0f%%", (double)stats->cpu_now * 100.0) : S("·");
        draw_text_right(app->canvas, columns.cpu_x + CPU_WIDTH, y, cpu,
                        active ? gradient_at(theme->cpu, stats->cpu_now) : theme->muted, 0);
    }
    if (columns.spark) {
        float scale = fmaxf(1.0f, history_peak(&stats->cpu, SPARK_WIDTH));
        draw_sparkline(app->canvas, columns.spark_x, y, SPARK_WIDTH, &stats->cpu, scale, theme->cpu, theme->faint, (String) { 0 });
    }
    if (columns.memory) {
        String memory = active && stats->memory_now > 0 ? format_size(app->frame, stats->memory_now) : S("·");
        draw_text_right(app->canvas, columns.memory_x + MEMORY_WIDTH, y, memory, active ? theme->text : theme->muted,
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
    paint_row(app, inner, y, row, view);

    uint32_t glyph;
    Rgb glyph_color;
    status_mark(app, index, status, &glyph, &glyph_color);
    screen_glyph(app->canvas, inner.x + 1 + indent, y, glyph, glyph_color, 0);

    Rgb name_color = app_accent(app, index);
    if (!active && status.state != PROC_CRASHED) {
        name_color = rgb_mix(name_color, theme->muted, 0.55f);
    }
    String name = indent > 0 ? group_short_name(spec->name) : spec->name;
    int name_width = columns.name_width - indent;
    screen_text(app->canvas, columns.name_x + indent, y, name_width, name, name_color,
                selected ? ATTR_BOLD : 0);
    if (columns.port && spec->port > 0) {
        screen_text(app->canvas, columns.port_x, y, PORT_WIDTH, str_format(app->frame, ":%d", spec->port),
                    theme->muted, 0);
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
    *color = up == app->groups[group].count ? theme->text : theme->muted;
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
    paint_row(app, inner, y, row, view);

    uint32_t glyph;
    Rgb glyph_color;
    status_mark(app, app_group_worst(app, group), view->status, &glyph, &glyph_color);
    screen_glyph(app->canvas, inner.x + 1, y, glyph, glyph_color, 0);
    screen_glyph(app->canvas, columns.name_x, y, g->expanded ? GLYPH_EXPANDED : GLYPH_COLLAPSED, theme->muted, 0);

    Rgb name_color = app_accent(app, g->first);
    if (active == 0 && view->status.state != PROC_CRASHED) {
        name_color = rgb_mix(name_color, theme->muted, 0.55f);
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
    Rgb color = rgb_mix(theme->muted, theme->text, 0.25f);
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

// draw_scrollbar puts a thumb on the right border of rect for a view of
// visible items out of total, starting at first.
static void draw_scrollbar(App *app, Rect rect, size_t first, size_t visible, size_t total, Rgb color)
{
    int track = rect.height - 2;
    if (total <= visible || track < 2) {
        return;
    }
    int thumb = (int)((size_t)track * visible / total);
    thumb = thumb < 1 ? 1 : thumb;
    int start = (int)((size_t)(track - thumb) * first / (total - visible));
    for (int i = 0; i < thumb; i++) {
        screen_glyph(app->canvas, rect.x + rect.width - 1, rect.y + 1 + start + i, GLYPH_THUMB, color, 0);
    }
}

int ui_list_rows(const App *app)
{
    int rows = app->layout.procs.height - 3;
    return rows > 0 ? rows : 0;
}

static void draw_procs(App *app, Rect rect)
{
    const Theme *theme = current_theme(app);
    size_t running = 0;
    for (size_t i = 0; i < app->view_count; i++) {
        running += proc_state_active(app->views[i].status.state);
    }
    String info = str_format(app->frame, "%zu/%zu up", running, app->view_count);
    bool focused = app->focus == FOCUS_PROCS;
    draw_panel(app->canvas, rect, panel_style(app, S("procs"), theme->text, info, theme->running, focused));
    Rect inner = rect_inner(rect);
    if (inner.width < NAME_MIN || inner.height < 2) {
        return;
    }
    Columns columns = list_columns(inner);
    draw_list_header(app, inner, columns);
    size_t rows = (size_t)ui_list_rows(app);
    for (size_t i = 0; i < rows && app->list_offset + i < app->row_count; i++) {
        size_t row = app->list_offset + i;
        int y = inner.y + 1 + (int)i;
        app->rows[row].header ? draw_header(app, inner, columns, y, row) : draw_proc_row(app, inner, columns, y, row);
    }
    draw_scrollbar(app, rect, app->list_offset, rows, app->row_count, theme->focus);
}

// ---- details of the selected process ----

static int draw_fact(App *app, int x, int y, int end, String label, String value)
{
    const Theme *theme = current_theme(app);
    int width = (int)utf8_width(label) + 1 + (int)utf8_width(value);
    if (x + width > end) {
        return x;
    }
    x += screen_text(app->canvas, x, y, end - x, label, theme->muted, 0) + 1;
    x += screen_text(app->canvas, x, y, end - x, value, theme->text, 0);
    return x + 2;
}

static String state_label(App *app, size_t index, Rgb *color)
{
    const Theme *theme = current_theme(app);
    ProcStatus status = app->views[index].status;
    switch (status.state) {
    case PROC_RUNNING:
        *color = status.health == HEALTH_UNHEALTHY ? theme->failed : theme->running;
        return status.health == HEALTH_UNHEALTHY ? S("running · unhealthy")
               : status.health == HEALTH_HEALTHY ? S("running · healthy")
                                                 : S("running");
    case PROC_WAITING: {
        *color = theme->starting;
        String names = app_waiting_for(app, index);
        return str_format(app->frame, "waiting for %.*s", (int)names.len, names.data);
    }
    case PROC_BLOCKED:
        *color = theme->failed;
        return S("blocked");
    case PROC_STARTING:
        *color = theme->starting;
        return S("starting");
    case PROC_STOPPING:
        *color = theme->starting;
        return S("stopping");
    case PROC_CRASHED: {
        *color = theme->failed;
        if (status.signal == 0) {
            return str_format(app->frame, "crashed · exit %d", status.exit_code);
        }
        String name = format_signal(app->frame, status.signal);
        return str_format(app->frame, "crashed · %.*s", (int)name.len, name.data);
    }
    case PROC_FAILED:
        *color = theme->failed;
        return S("failed to start");
    case PROC_EXITED:
        *color = theme->muted;
        return S("exited");
    case PROC_STOPPED:
        *color = theme->muted;
        return S("stopped");
    case PROC_IDLE:
        *color = theme->muted;
        return S("not started");
    }
    *color = theme->muted;
    return S("");
}

static void draw_graph_label(App *app, int x, int y, String label, String value, Rgb value_color)
{
    const Theme *theme = current_theme(app);
    x += screen_text(app->canvas, x, y, 8, label, theme->muted, 0) + 1;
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
    draw_graph(app->canvas, cpu, &stats->cpu, cpu_scale, theme->cpu, false);
    draw_graph(app->canvas, memory, &stats->memory, memory_scale, theme->memory, false);
    for (int y = cpu.y; y < cpu.y + cpu.height; y++) {
        screen_glyph(app->canvas, cpu.x + cpu.width, y, GLYPH_DIVIDER, theme->faint, 0);
    }
    float cpu_now = stats->cpu_now;
    draw_graph_label(app, cpu.x + 1, cpu.y, S("cpu"), str_format(app->frame, "%.1f%%", (double)cpu_now * 100.0),
                     gradient_at(theme->cpu, cpu_now));
    draw_graph_label(app, memory.x + 1, memory.y, S("mem"), format_size(app->frame, stats->memory_now),
                     theme->memory.middle);
    float cpu_peak = history_peak(&stats->cpu, span);
    if (cpu_peak > 0.0f) {
        String peak = str_format(app->frame, "peak %.0f%%", (double)cpu_peak * 100.0);
        draw_text_right(app->canvas, cpu.x + cpu.width - 1, cpu.y, peak, theme->muted, 0);
    }
    String memory_peak = format_size(app->frame, (uint64_t)history_peak(&stats->memory, span));
    draw_text_right(app->canvas, memory.x + memory.width - 1, memory.y,
                    str_format(app->frame, "peak %.*s", (int)memory_peak.len, memory_peak.data), theme->muted, 0);
}

// draw_bottom_line puts a problem, or else text, on the last row of inner.
static void draw_bottom_line(App *app, Rect inner, const char *problem, String text)
{
    const Theme *theme = current_theme(app);
    int bottom = inner.y + inner.height - 1;
    if (problem[0] != '\0') {
        String line = str_format(app->frame, "✖ %s", problem);
        screen_text(app->canvas, inner.x + 1, bottom, inner.width - 2, line, theme->failed,
                    0);
        return;
    }
    screen_text(app->canvas, inner.x + 1, bottom, inner.width - 2, text,
                rgb_mix(theme->muted, theme->text, 0.2f), ATTR_ITALIC);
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
        state_color = up == g->count ? theme->running : theme->muted;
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

typedef struct {
    App *app;
    Rect area;
    int remaining; // rows still free above what is drawn
} LogCanvas;

// Search is the search text as lower case glyphs and the columns they take.
typedef struct {
    uint32_t glyphs[SEARCH_LIMIT];
    size_t count;
    int columns;
} Search;

static Search lowered_search(String text)
{
    Search search = { 0 };
    size_t position = 0;
    while (position < text.len) {
        uint32_t glyph;
        utf8_decode(text, &position, &glyph);
        search.glyphs[search.count++] = unicode_lower_codepoint(glyph);
        search.columns += utf8_codepoint_width(glyph);
    }
    return search;
}

// matches_at is whether search shows from (x, row), stepping over the second
// cell of each wide glyph.
static bool matches_at(Screen *screen, int x, int row, const Search *search)
{
    for (size_t i = 0; i < search->count; i++) {
        Cell *cell = screen_cell(screen, x, row);
        if (cell == nullptr || unicode_lower_codepoint(cell->glyph) != search->glyphs[i]) {
            return false;
        }
        x += utf8_codepoint_width(search->glyphs[i]);
    }
    return true;
}

// highlight_matches marks where the search shows in rows y to y + rows of area.
static void highlight_matches(App *app, Rect area, int y, int rows)
{
    Search search = lowered_search(app_search(app));
    if (search.count == 0 || search.columns > area.width) {
        return;
    }
    const Theme *theme = current_theme(app);
    for (int row = y; row < y + rows; row++) {
        for (int x = area.x; x + search.columns <= area.x + area.width; x++) {
            if (!matches_at(app->canvas, x, row, &search)) {
                continue;
            }
            for (int i = 0; i < search.columns; i++) {
                Cell *cell = screen_cell(app->canvas, x + i, row);
                cell->bg = theme->highlight;
                cell->fg = theme->background;
            }
        }
    }
}

static TextStyle log_style(const Theme *theme)
{
    return (TextStyle) { .fg = theme->text, .ansi = theme->ansi };
}

// draw_log_line puts line just above what is drawn so far, or as much of
// its bottom as fits, and returns the row it starts on.
static int draw_log_line(LogCanvas *canvas, String line)
{
    int rows = wrapped_rows(line, canvas->area.width);
    int skip = rows > canvas->remaining ? rows - canvas->remaining : 0;
    int shown = rows - skip;
    int y = canvas->area.y + canvas->remaining - shown;
    Rect rect = { canvas->area.x, y, canvas->area.width, shown };
    screen_wrapped(canvas->app->canvas, rect, skip, line, log_style(current_theme(canvas->app)));
    highlight_matches(canvas->app, canvas->area, y, shown);
    canvas->remaining -= shown;
    return y - skip;
}

// shown is whether the log shows line: every line, or only matches while filtering.
static bool shown(App *app, String line)
{
    return !app->filtering || app_matches(app, line);
}

// draw_log_from_top fills area with the lines from first on and returns the
// number of the last line it reached.
static uint64_t draw_log_from_top(App *app, const LogBuffer *log, Rect area, uint64_t first, uint64_t end)
{
    int bottom = area.y + area.height;
    int y = area.y;
    uint64_t last = first;
    for (uint64_t n = first; n < end && y < bottom; n++) {
        String line = logbuf_line(log, n);
        if (!shown(app, line)) {
            continue;
        }
        Rect rect = { area.x, y, area.width, bottom - y };
        screen_wrapped(app->canvas, rect, 0, line, log_style(current_theme(app)));
        int rows = wrapped_rows(line, area.width);
        highlight_matches(app, area, y, rows);
        y += rows;
        last = n;
    }
    return last;
}

static void draw_cursor(App *app, Rect area, int line_y, String partial)
{
    const Theme *theme = current_theme(app);
    int row;
    int column;
    wrapped_end(partial, area.width, &row, &column);
    Cell *cell = screen_cell(app->canvas, area.x + column, line_y + row);
    bool visible = (app->now_ns / NS_PER_MILLISECOND / (BLINK_MS / 2)) % 2 == 0;
    if (cell != nullptr && line_y + row < area.y + area.height && visible) {
        cell->bg = theme->text;
        cell->fg = theme->background;
    }
}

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

static String log_info(App *app, const ProcView *view, uint64_t end, Rgb *color)
{
    const Theme *theme = current_theme(app);
    if (app->focus == FOCUS_INPUT) {
        *color = theme->highlight;
        return S("attached · ctrl-a detaches");
    }
    if (app->filtering) {
        *color = theme->highlight;
        return str_format(app->frame, "only \"%.*s\"", (int)app->search_len, app->search);
    }
    if (view->following) {
        *color = theme->running;
        return S("● live");
    }
    *color = theme->starting;
    return str_format(app->frame, "↓ %llu newer lines", (unsigned long long)(end - 1 - view->anchor));
}

static void draw_log(App *app, Rect rect)
{
    const Theme *theme = current_theme(app);
    ProcView *view = app_log_view(app);
    const ProcSpec *spec = &view->spec;
    ProcStatus status = view->status;
    bool attached = app->focus == FOCUS_INPUT;
    bool focused = attached || app->focus == FOCUS_LOG;

    const LogBuffer *log = view->log;
    uint64_t first = logbuf_first(log);
    uint64_t end = logbuf_end(log);
    String partial = logbuf_partial(log);
    if (!view->following && (view->anchor < first || view->anchor >= end)) {
        view->following = true;
    }
    Rgb info_color;
    String info = log_info(app, view, end, &info_color);
    String title = str_format(app->frame, "log · %.*s", (int)spec->name.len, spec->name.data);
    Rgb title_color = app->show_all ? theme->text : app_accent(app, app->rows[app->selected].proc);
    Panel box = panel_style(app, title, title_color, info, info_color, focused);
    if (attached) {
        box.glow = rgb_mix(theme->highlight, theme->focus, wave(app, PULSE_MS, 0.0f));
        box.border = rgb_mix(box.glow, theme->border, 0.5f);
    }
    draw_panel(app->canvas, rect, box);
    Rect inner = rect_inner(rect);
    if (inner.width < 4 || inner.height < 1) {
        return;
    }
    Rect area = { inner.x + 1, inner.y, inner.width - 2, inner.height };
    LogCanvas canvas = { .app = app, .area = area, .remaining = area.height };
    if (view->following && partial.len > 0 && shown(app, partial)) {
        int y = draw_log_line(&canvas, partial);
        if (attached) {
            draw_cursor(app, area, y, partial);
        }
    }
    uint64_t n = view->following ? end : view->anchor + 1;
    while (canvas.remaining > 0 && n > first) {
        n--;
        if (shown(app, logbuf_line(log, n))) {
            draw_log_line(&canvas, logbuf_line(log, n));
        }
    }
    if (!view->following && canvas.remaining > 0) {
        // Scrolled back to the oldest output, which does not fill the view:
        // show it from the top and the newer lines after it.
        screen_paint(app->canvas, area, theme->background);
        view->anchor = draw_log_from_top(app, log, area, first, end);
        view->following = view->anchor + 1 >= end;
    }
    bool empty = end == first && partial.len == 0;

    if (empty) {
        String text = app->show_all                       ? S("lines of every process show here as they come")
                      : app->rows[app->selected].header ? S("lines of its processes show here as they come")
                                                        : placeholder(status);
        int x = area.x + (area.width - (int)utf8_width(text)) / 2;
        screen_text(app->canvas, x, area.y + area.height / 2, area.width, text, theme->muted, ATTR_ITALIC);
    }
    size_t total = (size_t)(end - first);
    size_t bottom = view->following ? total : (size_t)(view->anchor - first + 1);
    size_t visible = min_size((size_t)area.height, total);
    draw_scrollbar(app, rect, bottom > visible ? bottom - visible : 0, visible, total, theme->focus);
}

// ---- footer, toast and overlays ----

static void draw_brand(App *app, int x, int y)
{
    const Theme *theme = current_theme(app);
    Gradient gradient = { theme->accents[0], theme->accents[1], theme->accents[6] };
    String brand = S("bprocs");
    float shift = (float)(app->now_ns / NS_PER_MILLISECOND % 6000) / 6000.0f;
    for (size_t i = 0; i < brand.len; i++) {
        float t = fmodf((float)i / (float)brand.len * 0.7f + shift * 2.0f, 2.0f);
        t = t > 1.0f ? 2.0f - t : t;
        screen_glyph(app->canvas, x + (int)i, y, (uint32_t)brand.data[i], gradient_at(gradient, t), ATTR_BOLD);
    }
}

static int draw_hint(App *app, int x, int y, int end, const char *key, const char *label)
{
    const Theme *theme = current_theme(app);
    int width = (int)utf8_width(S(key)) + 1 + (int)utf8_width(S(label));
    if (x + width > end) {
        return end;
    }
    x += screen_text(app->canvas, x, y, end - x, S(key), theme->highlight, ATTR_BOLD) + 1;
    x += screen_text(app->canvas, x, y, end - x, S(label), theme->muted, 0);
    return x + 2;
}

static void draw_footer(App *app, Rect rect)
{
    const Theme *theme = current_theme(app);
    String clock = format_clock(app->frame, clock_wall_ns());
    int right = rect.x + rect.width - 1;
    int clock_x = draw_text_right(app->canvas, right, rect.y, clock, theme->muted, 0);
    int brand_x = clock_x - 8;
    draw_brand(app, brand_x, rect.y);
    int end = brand_x - 2;
    int x = rect.x + 1;
    if (app->focus == FOCUS_INPUT) {
        String pill = S(" ATTACHED ");
        int width = (int)utf8_width(pill);
        screen_paint(app->canvas, (Rect) { x, rect.y, width, 1 }, theme->highlight);
        screen_text(app->canvas, x, rect.y, width, pill, theme->background, ATTR_BOLD);
        x += width + 1;
        const ProcSpec *spec = &app_selected_view(app)->spec;
        String text = str_format(app->frame, "keys go to %.*s · ctrl-a detaches", (int)spec->name.len, spec->name.data);
        screen_text(app->canvas, x, rect.y, end - x, text, theme->text, 0);
        return;
    }
    if (app->typing_search) {
        x += screen_text(app->canvas, x, rect.y, end - x, S("/"), theme->highlight, ATTR_BOLD);
        x += screen_text(app->canvas, x, rect.y, end - x, app_search(app), theme->text, 0);
        screen_glyph(app->canvas, x, rect.y, ' ', theme->text, 0);
        Cell *cursor = screen_cell(app->canvas, x, rect.y);
        if (cursor != nullptr) {
            cursor->bg = theme->text;
        }
        x = draw_hint(app, x + 2, rect.y, end, "⏎", "find");
        draw_hint(app, x, rect.y, end, "esc", "cancel");
        return;
    }
    if (app->daemon_gone) {
        String pill = S(" DAEMON STOPPED ");
        int width = (int)utf8_width(pill);
        screen_paint(app->canvas, (Rect) { x, rect.y, width, 1 }, theme->failed);
        screen_text(app->canvas, x, rect.y, width, pill, theme->background, ATTR_BOLD);
        x += width + 1;
        x = draw_hint(app, x, rect.y, end, "u", "start it again");
        draw_hint(app, x, rect.y, end, "q", "quit");
        return;
    }
    static const struct {
        const char *key;
        const char *label;
    } HINTS[] = {
        { "↑↓", "select" }, { "⏎", "attach" }, { "s", "start" }, { "x", "stop" }, { "r", "restart" },
        { "tab", "log" },   { "?", "help" },   { "q", "quit" },  { "D", "down" },
    };
    for (size_t i = 0; i < countof(HINTS) && x < end; i++) {
        x = draw_hint(app, x, rect.y, end, HINTS[i].key, HINTS[i].label);
    }
}

static void draw_toast(App *app)
{
    float age = elapsed_ms(app, app->toast_ns);
    if (app->toast_len == 0 || age > TOAST_MS) {
        return;
    }
    const Theme *theme = current_theme(app);
    float fade_in = age / TOAST_FADE_IN_MS;
    float fade_out = (TOAST_MS - age) / TOAST_FADE_OUT_MS;
    float alpha = ease_out(fminf(fminf(fade_in, fade_out), 1.0f));
    String text = { app->toast, app->toast_len };
    int width = (int)utf8_width(text) + 4;
    int screen_w = screen_width(app->canvas);
    width = width > screen_w - 2 ? screen_w - 2 : width;
    Rect rect = { screen_w - width - 1, app->layout.footer.y - 3, width, 3 };
    Rgb background = rgb_mix(theme->background, theme->surface, alpha);
    screen_paint(app->canvas, rect, background);
    Rgb border = rgb_mix(theme->background, theme->focus, alpha);
    draw_panel(app->canvas, rect, (Panel) { .border = rgb_mix(background, border, 0.6f), .glow = border });
    screen_text(app->canvas, rect.x + 2, rect.y + 1, width - 4, text,
                rgb_mix(theme->background, theme->text, alpha), 0);
}

static Rect centered(App *app, int width, int height)
{
    int screen_w = screen_width(app->canvas);
    int screen_h = screen_height(app->canvas);
    width = width > screen_w ? screen_w : width;
    height = height > screen_h ? screen_h : height;
    return (Rect) { (screen_w - width) / 2, (screen_h - height) / 2, width, height };
}

static void draw_help(App *app)
{
    static const struct {
        const char *keys;
        const char *what;
    } KEYS[] = {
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
    const Theme *theme = current_theme(app);
    Rect all = { 0, 0, screen_width(app->canvas), screen_height(app->canvas) };
    screen_shade(app->canvas, all, 0.35f);
    Rect rect = centered(app, 58, (int)countof(KEYS) + 4);
    screen_paint(app->canvas, rect, theme->surface);
    draw_panel(app->canvas, rect,
             panel_style(app, S("keys"), theme->text, S(current_theme(app)->name), theme->muted, true));
    for (size_t i = 0; i < countof(KEYS); i++) {
        int y = rect.y + 2 + (int)i;
        screen_text(app->canvas, rect.x + 3, y, 12, S(KEYS[i].keys), theme->highlight, ATTR_BOLD);
        screen_text(app->canvas, rect.x + 16, y, rect.width - 19, S(KEYS[i].what), theme->text, 0);
    }
}

static void draw_switcher(App *app)
{
    const Theme *theme = current_theme(app);
    Rect all = { 0, 0, screen_width(app->canvas), screen_height(app->canvas) };
    screen_shade(app->canvas, all, 0.35f);
    int rows = app->daemon_count > 0 ? (int)app->daemon_count : 1;
    Rect rect = centered(app, 72, rows + 4);
    screen_paint(app->canvas, rect, theme->surface);
    draw_panel(app->canvas, rect, panel_style(app, S("projects"), theme->text, S("⏎ switch · esc"), theme->muted, true));
    if (app->daemon_count == 0) {
        screen_text(app->canvas, rect.x + 3, rect.y + 2, rect.width - 6, S("no daemon runs"), theme->muted, ATTR_ITALIC);
        return;
    }
    for (size_t i = 0; i < app->daemon_count; i++) {
        const Daemon *daemon = &app->daemons[i];
        int y = rect.y + 2 + (int)i;
        bool selected = i == app->daemon_selected;
        if (selected) {
            screen_paint(app->canvas, (Rect) { rect.x + 1, y, rect.width - 2, 1 }, theme->selection);
            screen_glyph(app->canvas, rect.x + 1, y, GLYPH_SELECTED, theme->focus, 0);
        }
        String count = str_format(app->frame, "%zu/%zu up", daemon->running, daemon->total);
        int right = draw_text_right(app->canvas, rect.x + rect.width - 3, y, count, theme->muted, 0);
        bool current = str_equal(daemon->config_path, app->config_path);
        screen_text(app->canvas, rect.x + 3, y, right - rect.x - 5, daemon->config_path,
                    current ? theme->highlight : theme->text, selected ? ATTR_BOLD : 0);
    }
}

static void draw_going_down(App *app)
{
    const Theme *theme = current_theme(app);
    size_t left = 0;
    for (size_t i = 0; i < app->view_count; i++) {
        left += proc_state_active(app->views[i].status.state);
    }
    Rect all = { 0, 0, screen_width(app->canvas), screen_height(app->canvas) };
    screen_shade(app->canvas, all, 0.5f);
    Rect rect = centered(app, 46, 6);
    screen_paint(app->canvas, rect, theme->surface);
    draw_panel(app->canvas, rect, panel_style(app, S("down"), theme->text, S(""), theme->muted, true));
    String text = str_format(app->frame, "stopping %zu of %zu processes", left, app->down_total);
    screen_glyph(app->canvas, rect.x + 3, rect.y + 2, spinner_glyph(app->now_ns), theme->starting, 0);
    screen_text(app->canvas, rect.x + 5, rect.y + 2, rect.width - 8, text, theme->text, 0);
    float done = app->down_total > 0 ? 1.0f - (float)left / (float)app->down_total : 1.0f;
    draw_meter(app->canvas, rect.x + 3, rect.y + 3, rect.width - 6, done, theme->cpu, theme->faint, (MeterGlyphs) { 0 });
    screen_text(app->canvas, rect.x + 3, rect.y + 4, rect.width - 6, S("D again kills them · q leaves"), theme->muted,
                ATTR_ITALIC);
}

// draw_overlays draws what shows over the boxes, and the intro fading in.
static void draw_overlays(App *app, Rect rect)
{
    draw_toast(app);
    if (app->show_help) {
        draw_help(app);
    }
    if (app->switching) {
        draw_switcher(app);
    }
    if (app->going_down) {
        draw_going_down(app);
    }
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

static void (*const DRAW[UI_BOX_COUNT])(App *app, Rect rect) = {
    [UI_CPU] = draw_cpu,       [UI_MEMORY] = draw_memory, [UI_NETWORK] = draw_network, [UI_PROCS] = draw_procs,
    [UI_DETAIL] = draw_detail, [UI_LOG] = draw_log,       [UI_FOOTER] = draw_footer,   [UI_OVERLAY] = draw_overlays,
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
    case UI_OVERLAY:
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
    case UI_OVERLAY:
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
    TuiSize size = canvas_size(canvas);
    DRAW[box->kind](app, (Rect) { 0, 0, size.width, size.height });
}

void ui_build(App *app)
{
    for (UiBox kind = 0; kind < UI_BOX_COUNT; kind++) {
        BoxState *box = arena_push(app->arena, sizeof *box);
        *box = (BoxState) { app, kind };
        bool over = kind == UI_OVERLAY;
        app->boxes[kind] = element_create(app->ui, (ElementSpec) {
                                                       .position = TUI_ABSOLUTE,
                                                       .width = tui_fit(),
                                                       .height = tui_fit(),
                                                       .z = over,
                                                       .pass_through = over,
                                                       .ops = { .measure = measure_box, .paint = paint_box },
                                                       .state = box,
                                                   });
        Error added = element_add(app->body, app->boxes[kind], nullptr);
        assert(added == ERR_OK);
    }
}

void ui_frame(App *app)
{
    const Theme *theme = current_theme(app);
    tui_set_theme(app->ui, &(TuiTheme) {
                               .background = theme->background,
                               .surface = theme->surface,
                               .border = theme->border,
                               .focus = theme->focus,
                               .text = theme->text,
                               .muted = theme->muted,
                               .faint = theme->faint,
                               .highlight = theme->highlight,
                               .selection = theme->selection,
                           });
    for (UiBox kind = 0; kind < UI_BOX_COUNT; kind++) {
        Rect rect = box_rect(app, kind);
        element_set_offset(app->boxes[kind], rect.x, rect.y);
        element_set_hidden(app->boxes[kind], !box_shown(app, kind));
        element_invalidate(app->boxes[kind], WORK_LAYOUT);
    }
    tui_frame(app->ui, app->frame, app->screen);
}

bool ui_animating(App *app)
{
    if (app->going_down || app->typing_search || app->focus == FOCUS_INPUT || elapsed_ms(app, app->started_ns) < INTRO_MS ||
        (app->toast_len > 0 && elapsed_ms(app, app->toast_ns) < TOAST_MS)) {
        return true;
    }
    for (size_t i = 0; i < app->view_count; i++) {
        ProcStatus status = app->views[i].status;
        if (status.state == PROC_RUNNING || status.state == PROC_STARTING || status.state == PROC_STOPPING ||
            status.restart_at_ns != 0 || elapsed_ms(app, app->views[i].state_changed_ns) < FLASH_MS) {
            return true;
        }
    }
    return false;
}
