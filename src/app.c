#include "app.h"

#include <string.h>

#include "mc/text/path.h"
#include "mc/term/ansi.h"
#include "protocol.h"
#include "tui/element.h"
#include "tui/field.h"
#include "tui/input.h"
#include "tui/list.h"
#include "tui/toast.h"
#include "ui.h"

enum {
    FRAME_MIN_MS = 16,
    ANIMATION_FRAME_MS = 50,
    SAMPLE_MS = 1000,
    LOG_PADDING = 2, // a blank column each side inside the log border
    OUTPUT_CAPACITY = 1 << 16,
    LOG_BYTES = 8 << 20,
};

static const char ENTER_SCREEN[] = ANSI_ALT_SCREEN_ON ANSI_CURSOR_HIDE ANSI_AUTOWRAP_OFF ANSI_MOUSE_ON ANSI_PASTE_ON;
static const char LEAVE_SCREEN[] = ANSI_PASTE_OFF ANSI_MOUSE_OFF ANSI_RESET_STYLE ANSI_AUTOWRAP_ON ANSI_CURSOR_SHOW ANSI_ALT_SCREEN_OFF;

static int64_t ms(int64_t milliseconds)
{
    return milliseconds * NS_PER_MILLISECOND;
}

// wake is called from other threads; the terminal only exists until closing.
static void wake(void *context)
{
    App *app = context;
    mutex_lock(&app->wake_lock);
    if (!app->closing && app->terminal != nullptr) {
        terminal_wake(app->terminal);
    }
    mutex_unlock(&app->wake_lock);
}

// on_stop_signal turns SIGINT and SIGTERM from outside into leaving the TUI.
static void on_stop_signal(void *context, Signal signal)
{
    App *app = context;
    if (signal != SIGNAL_STOP) {
        return;
    }
    atomic_store(&app->stop_signal, true);
    wake(app);
}

static void destroy_views(App *app)
{
    for (size_t i = 0; i < app->view_count; i++) {
        logbuf_destroy(app->views[i].log);
    }
    for (size_t i = 0; i < app->group_count; i++) {
        logbuf_destroy(app->group_views[i].log);
    }
    arena_reset(app->views_arena);
    app->config_files = (StringList) { 0 };
    app->views = nullptr;
    app->view_count = 0;
    app->groups = nullptr;
    app->group_views = nullptr;
    app->group_count = 0;
    app->rows = nullptr;
    app->row_count = 0;
}

ProcView *app_selected_view(App *app)
{
    const Row *row = &app->rows[app->selected];
    return row->header ? &app->group_views[row->group] : &app->views[row->proc];
}

static bool selected_header(const App *app)
{
    return app->row_count > 0 && app->rows[app->selected].header;
}

// build_rows lists the rows again after a group was expanded or collapsed,
// keeping the selected one.
static void build_rows(App *app)
{
    app->row_count = group_rows(app->groups, app->group_count, app->view_count, app->rows);
    app->selected = app->selected < app->row_count ? app->selected : 0;
}

// build_groups finds the groups among the views, expanding the ones named in expanded.
static void build_groups(App *app, size_t scrollback, StringList expanded)
{
    StringList names = { 0 };
    for (size_t i = 0; i < app->view_count; i++) {
        strlist_push(app->frame, &names, app->views[i].spec.name);
    }
    app->groups = arena_push(app->views_arena, arena_size_mul(app->view_count, sizeof *app->groups));
    app->group_count = group_find(names, app->groups);
    app->group_views = arena_push(app->views_arena, arena_size_mul(app->group_count, sizeof *app->group_views));
    for (size_t i = 0; i < app->group_count; i++) {
        app->groups[i].expanded = strlist_contains(expanded, app->groups[i].name);
        app->group_views[i] = (ProcView) {
            .spec = { .name = app->groups[i].name },
            .log = logbuf_create(scrollback, LOG_BYTES),
        };
    }
    app->rows = arena_push(app->views_arena, arena_size_mul(app->view_count + app->group_count, sizeof *app->rows));
    build_rows(app);
}

// select_named selects the row of the proc or group called name, else the first.
static void select_named(App *app, String name)
{
    for (app->selected = 0; app->selected < app->row_count; app->selected++) {
        if (str_equal(app_selected_view(app)->spec.name, name)) {
            return;
        }
    }
    app->selected = 0;
}

// build_views makes a view for each proc info lists, and one for each group,
// which keep being expanded and selected by name.
static void build_views(App *app, const ClientInfo *info)
{
    StringList expanded = { 0 };
    for (size_t i = 0; i < app->group_count; i++) {
        if (app->groups[i].expanded) {
            strlist_push(app->frame, &expanded, str_copy(app->frame, app->groups[i].name));
        }
    }
    String selected = app->row_count > 0 ? str_copy(app->frame, app_selected_view(app)->spec.name) : S("");
    destroy_views(app);
    app->config_path = str_copy(app->arena, info->config_path);
    app->config_files = strlist_copy(app->views_arena, info->config_files);
    for (size_t i = 0; i < app->config_files.count; i++) {
        app->config_files.items[i] = str_copy(app->views_arena, app->config_files.items[i]);
    }
    app->view_count = info->count;
    app->views = arena_push(app->views_arena, arena_size_mul(info->count, sizeof(ProcView)));
    for (size_t i = 0; i < info->count; i++) {
        ProcSpec spec = info->specs[i];
        spec.name = str_copy(app->views_arena, spec.name);
        spec.command = str_copy(app->views_arena, spec.command);
        spec.cwd = str_copy(app->views_arena, spec.cwd);
        spec.log_path = str_copy(app->views_arena, spec.log_path);
        spec.ready.text = str_copy(app->views_arena, spec.ready.text);
        spec.health.text = str_copy(app->views_arena, spec.health.text);
        size_t *needs = arena_push(app->views_arena, arena_size_mul(spec.need_count, sizeof *needs));
        if (spec.need_count > 0) {
            memcpy(needs, spec.needs, spec.need_count * sizeof *needs);
        }
        spec.needs = needs;
        app->views[i] = (ProcView) {
            .spec = spec,
            .log = logbuf_create(info->scrollback, LOG_BYTES),
        };
    }
    build_groups(app, info->scrollback, expanded);
    select_named(app, selected);
    logbuf_clear(app->all.log);
    app->all.position = (TuiLogPosition) { 0 };
}

static void detach(App *app);
static bool take_dialog_event(Element dialog, const Event *event, void *state);
static void take_selected(Element list, size_t row, void *state);
static void take_clicked_again(Element list, size_t row, void *state);

// show_theme draws in the theme at theme_index, or in the theme file's.
static void show_theme(App *app)
{
    app->theme = app->theme_index == theme_count() ? app->file_theme : theme_at(app->theme_index);
}

App *app_create(Client *client, size_t theme_index, String theme_path, ColorDepth color_depth,
                const UserConfig *user_config)
{
    App *app = app_create_detached(client_info(client), theme_index, theme_path, color_depth, user_config);
    app->client = client;
    return app;
}

App *app_create_detached(const ClientInfo *info, size_t theme_index, String theme_path, ColorDepth color_depth,
                         const UserConfig *user_config)
{
    Arena *arena = arena_create(0);
    App *app = arena_push(arena, sizeof *app);
    app->arena = arena;
    app->frame = arena_create(0);
    app->views_arena = arena_create(0);
    app->theme_index = theme_index;
    app->theme_file.path = str_copy(arena, theme_path);
    if (theme_index == theme_count()) {
        bool read = false;
        Err err = { 0 };
        if (theme_reload(arena, &app->theme_file, &app->file_theme, &read, &err) != ERR_OK || !read) {
            app->theme_index = 0;
        }
    }
    show_theme(app);
    app->user_config_path = str_copy(arena, user_config->path);
    app->shown_boxes = user_config->boxes;
    app->color_depth = color_depth;
    app->daemons_arena = arena_create(0);
    mutex_init(&app->wake_lock);
    atomic_init(&app->stop_signal, false);
    app->all = (ProcView) {
        .spec = { .name = S("all") },
        .log = logbuf_create(info->scrollback, LOG_BYTES),
    };
    build_views(app, info);
    app->screen = screen_create(color_depth);
    app->ui = tui_create(arena, color_depth);
    ui_build(app, (UiEvents) {
                      .dialog = take_dialog_event,
                      .selected = take_selected,
                      .clicked_again = take_clicked_again,
                  });
    return app;
}

void app_destroy(App *app)
{
    if (app->client != nullptr) {
        client_close(app->client);
    }
    destroy_views(app);
    logbuf_destroy(app->all.log);
    screen_destroy(app->screen);
    mutex_destroy(&app->wake_lock);
    arena_destroy(app->daemons_arena);
    arena_destroy(app->views_arena);
    arena_destroy(app->frame);
    arena_destroy(app->arena);
}

static void write_out(App *app, String text)
{
    if (terminal_write(app->terminal, text, nullptr) != ERR_OK) {
        // The terminal has gone: the daemon keeps the processes.
        app->done = true;
    }
}

[[gnu::format(printf, 2, 3)]] static void toast(App *app, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    String text = str_format_va(app->frame, format, args);
    va_end(args);
    tui_toast_show(app->toast, text);
}

static String selected_name(App *app)
{
    return app_selected_view(app)->spec.name;
}

static bool selected_active(App *app)
{
    return app->view_count > 0 && proc_state_active(app_selected_view(app)->status.state);
}

String app_waiting_for(App *app, size_t index)
{
    const ProcSpec *spec = &app->views[index].spec;
    StringList names = { 0 };
    for (size_t i = 0; i < spec->need_count; i++) {
        const ProcView *need = &app->views[spec->needs[i]];
        ProcState state = need->status.state;
        bool met = need->spec.job ? state == PROC_EXITED : state == PROC_RUNNING;
        if (!met) {
            strlist_push(app->frame, &names, need->spec.name);
        }
    }
    return str_join(app->frame, names, S(", "));
}

ProcView *app_log_view(App *app)
{
    return app->show_all ? &app->all : app_selected_view(app);
}

size_t app_group_worst(const App *app, size_t group)
{
    const Group *g = &app->groups[group];
    size_t worst = g->first;
    for (size_t i = g->first + 1; i < g->first + g->count; i++) {
        if (group_rank(app->views[i].status) > group_rank(app->views[worst].status)) {
            worst = i;
        }
    }
    return worst;
}

// group_of is the group proc index is in, or false when it is a top-level proc.
static bool group_of(const App *app, size_t index, size_t *group)
{
    for (size_t i = 0; i < app->group_count; i++) {
        if (index >= app->groups[i].first && index < app->groups[i].first + app->groups[i].count) {
            *group = i;
            return true;
        }
    }
    return false;
}

String app_search(const App *app)
{
    return tui_field_text(app->search);
}

// note_after_name adds line to log after name in color, padded to width.
static void note_after_name(App *app, LogBuffer *log, String name, int width, Rgb color, String line)
{
    ArenaMark mark = arena_mark(app->frame);
    logbuf_note(log, str_format(app->frame, "\x1b[38;2;%d;%d;%dm%-*.*s │\x1b[0m %.*s", color.r, color.g, color.b, width,
                                (int)name.len, name.data, (int)line.len, line.data));
    arena_release(mark);
}

// merge_lines copies the new complete lines of view index into the merged
// log, each after the proc's name in its colour, and into its group's log
// after its short name.
static void merge_lines(App *app, size_t index)
{
    ProcView *view = &app->views[index];
    int width = 0;
    for (size_t i = 0; i < app->view_count; i++) {
        width = (int)app->views[i].spec.name.len > width ? (int)app->views[i].spec.name.len : width;
    }
    size_t group;
    bool grouped = group_of(app, index, &group);
    int short_width = 0;
    for (size_t i = 0; grouped && i < app->groups[group].count; i++) {
        int len = (int)group_short_name(app->views[app->groups[group].first + i].spec.name).len;
        short_width = len > short_width ? len : short_width;
    }
    Rgb color = app_accent(app, index);
    uint64_t first = logbuf_first(view->log);
    for (uint64_t n = view->merged > first ? view->merged : first; n < logbuf_end(view->log); n++) {
        String line = logbuf_line(view->log, n);
        note_after_name(app, app->all.log, view->spec.name, width, color, line);
        if (grouped) {
            note_after_name(app, app->group_views[group].log, group_short_name(view->spec.name), short_width, color,
                            line);
        }
    }
    view->merged = logbuf_end(view->log);
}

// ---- requests to the daemon ----

// send_request sends a request about the proc called name, or about every
// proc when name is empty; the reply comes back as a message.
static void send_request(App *app, Node *request, String name, String body)
{
    if (app->client == nullptr) {
        toast(app, "the daemon has stopped · u starts it again");
        return;
    }
    if (name.len > 0) {
        Node *names = message_list(app->frame);
        message_append_text(app->frame, names, name);
        message_put(app->frame, request, "names", names);
    }
    Err err = { 0 };
    if (client_send(app->client, request, body, &err) != ERR_OK) {
        toast(app, "%s", err.msg);
    }
}

static void send_simple(App *app, const char *type, String name)
{
    send_request(app, message(app->frame, type), name, S(""));
}

static void send_input(App *app, String bytes)
{
    Node *request = message(app->frame, "input");
    message_bool(app->frame, request, "reply", false);
    send_request(app, request, selected_name(app), bytes);
}

static void send_size(App *app)
{
    Rect log = rect_inner(app->layout.log);
    PtySize size = { .columns = log.width - LOG_PADDING, .rows = log.height };
    size.columns = size.columns < 20 ? 20 : size.columns;
    size.rows = size.rows < 5 ? 5 : size.rows;
    if (app->client == nullptr || (size.columns == app->pty_size.columns && size.rows == app->pty_size.rows)) {
        return;
    }
    app->pty_size = size;
    Node *request = message(app->frame, "resize");
    message_int(app->frame, request, "columns", size.columns);
    message_int(app->frame, request, "rows", size.rows);
    send_request(app, request, S(""), S(""));
}

// subscribe asks for everything the daemon reports.
[[nodiscard]] static Error subscribe(App *app, Err *err)
{
    Error e = client_listen(app->client, wake, app, err);
    if (e != ERR_OK) {
        return e;
    }
    Node *request = message(app->frame, "subscribe");
    message_int(app->frame, request, "history", (int64_t)client_info(app->client)->scrollback);
    e = client_send(app->client, request, S(""), err);
    app->pty_size = (PtySize) { 0 };
    return e;
}

static void reconnect(App *app, const char *done)
{
    Err err = { 0 };
    bool started;
    Client *client;
    if (client_ensure_daemon(app->frame, app->config_path, &started, &err) != ERR_OK ||
        client_connect(app->config_path, &client, &err) != ERR_OK) {
        toast(app, "%s", err.msg);
        return;
    }
    app->client = client;
    build_views(app, client_info(client));
    app->layout = layout_compute(screen_width(app->screen), screen_height(app->screen), app->row_count, app->shown_boxes);
    if (subscribe(app, &err) != ERR_OK) {
        toast(app, "%s", err.msg);
        return;
    }
    if (started) {
        send_simple(app, "up", S(""));
    }
    app->daemon_gone = false;
    send_size(app);
    toast(app, "%s", done);
}

static void reconnect(App *app, const char *done);

static void daemon_left(App *app)
{
    if (app->going_down) {
        app->done = true;
        return;
    }
    if (app->reloading) {
        app->reloading = false;
        client_close(app->client);
        app->client = nullptr;
        reconnect(app, "↻ reloaded the config");
        return;
    }
    client_close(app->client);
    app->client = nullptr;
    app->daemon_gone = true;
    detach(app);
    toast(app, "the daemon stopped · u starts it again");
}

// ---- what the daemon reports ----

static ProcView *message_view(App *app, const Node *header)
{
    int64_t index = node_get_int(header, S("proc"), -1);
    return index >= 0 && (size_t)index < app->view_count ? &app->views[index] : nullptr;
}

static void take_stats(ProcStats *stats, const Node *node)
{
    stats->cpu_now = (float)node_get_int(node, S("cpu_permille"), 0) / 1000.0f;
    stats->memory_now = (uint64_t)node_get_int(node, S("memory"), 0);
    stats->processes = (size_t)node_get_int(node, S("processes"), 0);
    stats->threads = (size_t)node_get_int(node, S("threads"), 0);
}

static void take_snapshot(ProcView *view, const Node *header, String body)
{
    logbuf_clear(view->log);
    logbuf_write(view->log, body);
    view->position = (TuiLogPosition) { 0 };
    view->status = status_from_node(node_get(header, S("status")));
    view->seen_state = view->status.state;
    view->stats = (ProcStats) { 0 };
    history_from_node(node_get(header, S("cpu")), &view->stats.cpu);
    history_from_node(node_get(header, S("memory")), &view->stats.memory);
    take_stats(&view->stats, node_get(header, S("stats")));
}

static void take_all_stats(App *app, const Node *header)
{
    const Node *procs = node_get(header, S("procs"));
    size_t count = procs != nullptr && procs->kind == NODE_SEQUENCE ? procs->count : 0;
    for (size_t i = 0; i < count && i < app->view_count; i++) {
        ProcStats *stats = &app->views[i].stats;
        take_stats(stats, procs->items[i]);
        history_push(&stats->cpu, stats->cpu_now);
        history_push(&stats->memory, (float)stats->memory_now);
    }
    for (size_t g = 0; g < app->group_count; g++) {
        ProcStats *sum = &app->group_views[g].stats;
        *sum = (ProcStats) { .cpu = sum->cpu, .memory = sum->memory };
        for (size_t i = app->groups[g].first; i < app->groups[g].first + app->groups[g].count; i++) {
            const ProcStats *stats = &app->views[i].stats;
            sum->cpu_now += stats->cpu_now;
            sum->memory_now += stats->memory_now;
            sum->processes += stats->processes;
            sum->threads += stats->threads;
        }
        history_push(&sum->cpu, sum->cpu_now);
        history_push(&sum->memory, (float)sum->memory_now);
    }
}

void app_take_message(App *app, const ClientMessage *message)
{
    const Node *header = message->header;
    if (header == nullptr) {
        daemon_left(app);
        return;
    }
    String type = message_type(header);
    ProcView *view = message_view(app, header);
    if (str_equal(type, S("output")) && view != nullptr) {
        logbuf_write(view->log, message->body);
        merge_lines(app, (size_t)(view - app->views));
    } else if (str_equal(type, S("note")) && view != nullptr) {
        logbuf_note(view->log, message->body);
        merge_lines(app, (size_t)(view - app->views));
    } else if (str_equal(type, S("reload"))) {
        app->reloading = true;
    } else if (str_equal(type, S("state")) && view != nullptr) {
        view->status = status_from_node(node_get(header, S("status")));
    } else if (str_equal(type, S("snapshot")) && view != nullptr) {
        take_snapshot(view, header, message->body);
        view->merged = logbuf_end(view->log);
    } else if (str_equal(type, S("cleared")) && view != nullptr) {
        logbuf_clear(view->log);
        view->position = (TuiLogPosition) { 0 };
        view->merged = logbuf_end(view->log);
    } else if (str_equal(type, S("stats"))) {
        take_all_stats(app, header);
    } else if (str_equal(type, S("reply")) && message_error(header).len > 0) {
        String error = message_error(header);
        toast(app, "%.*s", (int)error.len, error.data);
    } else if (str_equal(type, S("bye"))) {
        daemon_left(app);
    }
}

static void take_messages(App *app)
{
    ClientMessage message;
    while (app->client != nullptr && client_next(app->client, &message)) {
        app_take_message(app, &message);
        client_message_release(&message);
        app->dirty = true;
    }
}

void app_set_size(App *app, int columns, int rows)
{
    screen_resize(app->screen, columns, rows);
    app->layout = layout_compute(columns, rows, app->row_count, app->shown_boxes);
    send_size(app);
    app->dirty = true;
}

static void resize(App *app)
{
    TerminalSize size = terminal_size(app->terminal);
    app_set_size(app, size.columns, size.rows);
}

// ---- actions ----

// focus gives element the keys. Without procs the list and the log hide, and
// there is nothing to focus: the first that shows again takes the keys.
static void focus(Element element)
{
    Error focused = element_focus(element, nullptr);
    unused(focused);
}

// detach stops sending keys to the selected process.
static void detach(App *app)
{
    if (app->attached) {
        app->attached = false;
        focus(app->procs);
    }
}

static void select_row(App *app, size_t row)
{
    if (row < app->row_count && row != app->selected) {
        app->selected = row;
        detach(app);
    }
}

// expand_group shows or hides the procs of the selected row's group; on a
// proc under a header, collapsing selects the header.
static void expand_group(App *app, bool expanded)
{
    const Row *row = &app->rows[app->selected];
    if (!row->grouped || app->groups[row->group].expanded == expanded) {
        return;
    }
    size_t group = row->group;
    app->groups[group].expanded = expanded;
    String name = app->groups[group].name;
    build_rows(app);
    select_named(app, name);
    app->layout = layout_compute(screen_width(app->screen), screen_height(app->screen), app->row_count, app->shown_boxes);
    send_size(app);
}

static int log_page(App *app)
{
    int rows = app->layout.log.height - 3;
    return rows > 1 ? rows : 1;
}

// scroll_log moves the bottom of the log by delta lines, negative toward
// older output; reaching the newest line follows it again.
static void scroll_log(App *app, int64_t delta)
{
    tui_log_scroll(ui_log(app), delta);
}

// follow_log shows the newest lines of the log as they come.
static void follow_log(App *app)
{
    app_log_view(app)->position.held = false;
}

static void attach(App *app)
{
    if (selected_header(app)) {
        String name = selected_name(app);
        toast(app, "%.*s is an app · l shows its procs", (int)name.len, name.data);
        return;
    }
    if (!selected_active(app)) {
        String name = selected_name(app);
        toast(app, "%.*s is not running · s starts it", (int)name.len, name.data);
        return;
    }
    app->attached = true;
    app->show_all = false;
    app_selected_view(app)->position.held = false;
    focus(app->log);
}

// enter expands or collapses a header, and attaches to a proc.
static void enter(App *app)
{
    if (selected_header(app)) {
        expand_group(app, !app->groups[app->rows[app->selected].group].expanded);
        return;
    }
    attach(app);
}

static void start_selected(App *app)
{
    String name = selected_name(app);
    if (selected_active(app)) {
        toast(app, "%.*s is already running", (int)name.len, name.data);
        return;
    }
    send_simple(app, "start", name);
    toast(app, "▶ starting %.*s", (int)name.len, name.data);
}

static void stop_selected(App *app)
{
    String name = selected_name(app);
    send_simple(app, "stop", name);
    toast(app, "■ stopping %.*s", (int)name.len, name.data);
}

static void restart_selected(App *app)
{
    String name = selected_name(app);
    send_simple(app, "restart", name);
    app_selected_view(app)->position.held = false;
    toast(app, "↻ restarting %.*s", (int)name.len, name.data);
}

static size_t count_active(App *app)
{
    size_t active = 0;
    for (size_t i = 0; i < app->view_count; i++) {
        active += proc_state_active(app->views[i].status.state);
    }
    return active;
}

static void start_all(App *app)
{
    for (size_t i = 0; i < app->view_count; i++) {
        if (!proc_state_active(app->views[i].status.state)) {
            send_simple(app, "start", app->views[i].spec.name);
        }
    }
    toast(app, "▶ starting everything");
}

static void stop_all(App *app)
{
    for (size_t i = 0; i < app->view_count; i++) {
        send_simple(app, "stop", app->views[i].spec.name);
    }
    toast(app, "■ stopping everything");
}

// down asks the daemon to stop everything and end; asked again, it kills them.
static void down(App *app)
{
    if (app->client == nullptr) {
        app->done = true;
        return;
    }
    send_simple(app, "down", S(""));
    if (app->going_down) {
        return;
    }
    app->going_down = true;
    app->down_total = count_active(app);
    detach(app);
    ui_show_down(app);
}

// jump_to_match scrolls the log to the next line holding the search, older or newer.
static void jump_to_match(App *app, bool older)
{
    String search = app_search(app);
    const LogBuffer *log = app_log_view(app)->log;
    if (search.len == 0 || logbuf_end(log) == logbuf_first(log)) {
        toast(app, "/ starts a search");
        return;
    }
    if (!tui_log_find(ui_log(app), app->frame, older)) {
        toast(app, "no %s line holds \"%.*s\"", older ? "older" : "newer", (int)search.len, search.data);
    }
}

static void toggle_filter(App *app)
{
    String search = app_search(app);
    if (search.len == 0) {
        toast(app, "/ starts a search, & then shows only its lines");
        return;
    }
    app->filtering = !app->filtering;
    toast(app, app->filtering ? "showing only lines with \"%.*s\"" : "showing every line", (int)search.len,
          search.data);
}

// start_search shows the search field, empty, and gives it the keys.
static void start_search(App *app)
{
    app->typing_search = true;
    app->search_return = tui_focused(app->ui);
    tui_field_set_text(app->search, S(""));
    element_set_hidden(app->search, false);
    focus(app->search);
}

// end_search gives the keys back to what had them before the search.
static void end_search(App *app)
{
    app->typing_search = false;
    element_set_hidden(app->search, true);
    focus(app->search_return);
}

// take_search_key takes every key while the search is typed: Enter finds
// it, Escape and ctrl-c drop it, Tab does nothing and the field takes the rest.
static void take_search_key(App *app, Event event)
{
    if (event.key == KEY_TAB || event.key == KEY_BACKTAB) {
        return;
    }
    if (event.key == KEY_ENTER) {
        end_search(app);
        if (app_search(app).len > 0) {
            jump_to_match(app, true);
        }
    } else if (event.key == KEY_ESCAPE || (event.key == KEY_CHAR && event.ctrl && event.codepoint == 'c')) {
        end_search(app);
        tui_field_set_text(app->search, S(""));
        app->filtering = false;
    } else {
        tui_dispatch(app->ui, app->frame, &event);
    }
}

// clear_selected clears the log of the selected proc, or of every proc of the selected group.
static void clear_selected(App *app)
{
    const Row *row = &app->rows[app->selected];
    if (!row->header) {
        send_simple(app, "clear", selected_name(app));
        return;
    }
    const Group *group = &app->groups[row->group];
    for (size_t i = group->first; i < group->first + group->count; i++) {
        send_simple(app, "clear", app->views[i].spec.name);
    }
    logbuf_clear(app->group_views[row->group].log);
    app->group_views[row->group].position = (TuiLogPosition) { 0 };
}

// port_spec is the selected proc, or the first proc of the selected group with a port.
static const ProcSpec *port_spec(App *app)
{
    const Row *row = &app->rows[app->selected];
    if (!row->header) {
        return &app->views[row->proc].spec;
    }
    const Group *group = &app->groups[row->group];
    for (size_t i = group->first; i < group->first + group->count; i++) {
        if (app->views[i].spec.port > 0) {
            return &app->views[i].spec;
        }
    }
    return &app->group_views[row->group].spec;
}

static void open_port(App *app)
{
    const ProcSpec *spec = port_spec(app);
    if (spec->port == 0) {
        toast(app, "%.*s has no port · set port: in the config", (int)spec->name.len, spec->name.data);
        return;
    }
    String url = str_format(app->frame, "http://localhost:%d", spec->port);
    Err err = { 0 };
    if (process_open_default(url, &err) != ERR_OK) {
        toast(app, "%s", err.msg);
        return;
    }
    toast(app, "↗ %.*s", (int)url.len, url.data);
}

// ---- noticing an edited config ----

// config_mtime is when the file of the config that changed last did, and which file that is.
static int64_t config_mtime(App *app, String *latest)
{
    int64_t mtime = 0;
    for (size_t i = 0; i < app->config_files.count; i++) {
        FileInfo info = { 0 };
        if (file_info_follow(app->config_files.items[i], &info, nullptr) == ERR_OK && info.mtime_ns > mtime) {
            mtime = info.mtime_ns;
            *latest = app->config_files.items[i];
        }
    }
    return mtime;
}

// notice_config_change says so when a file of the config, an included one or
// an env file, has changed since they were last looked at.
static void notice_config_change(App *app)
{
    String latest = app->config_path;
    int64_t mtime = config_mtime(app, &latest);
    if (mtime != 0 && app->config_mtime_ns != 0 && mtime != app->config_mtime_ns) {
        String shown;
        if (!path_relative(path_dir(app->config_path), latest, &shown)) {
            shown = path_base(latest);
        }
        toast(app, "%.*s changed · R reloads it", (int)shown.len, shown.data);
    }
    app->config_mtime_ns = mtime;
}

// notice_theme_change reads the theme file again when it has changed, as
// Omarchy changes it when the system's theme changes.
// follow_theme_file reads the theme file again when something, such as
// Omarchy changing its theme, has rewritten it.
static void follow_theme_file(App *app)
{
    if (app->theme_file.path.len == 0) {
        return;
    }
    bool reloaded;
    Err err = { 0 };
    if (theme_reload(app->arena, &app->theme_file, &app->file_theme, &reloaded, &err) != ERR_OK) {
        toast(app, "%s", err.msg);
        return;
    }
    if (reloaded) {
        show_theme(app);
    }
}

// ---- the project switcher ----

static void open_switcher(App *app)
{
    arena_reset(app->daemons_arena);
    Arena *arena = app->daemons_arena;
    String directory;
    StringList names = { 0 };
    if (runtime_directory(arena, &directory, nullptr) != ERR_OK || dir_list(arena, directory, &names, nullptr) != ERR_OK) {
        names = (StringList) { 0 };
    }
    app->daemons = arena_push(arena, arena_size_mul(names.count + 1, sizeof *app->daemons));
    app->daemon_count = 0;
    size_t current = 0;
    for (size_t i = 0; i < names.count; i++) {
        Client *client;
        if (!str_ends_with(names.items[i], S(".sock")) ||
            client_connect_socket(path_join(arena, directory, names.items[i]), &client, nullptr) != ERR_OK) {
            continue;
        }
        Daemon *daemon = &app->daemons[app->daemon_count++];
        *daemon = (Daemon) {
            .config_path = str_copy(arena, client_info(client)->config_path),
            .total = client_info(client)->count,
        };
        Node *reply;
        if (client_request(client, arena, message(arena, "status"), S(""), &reply, nullptr, nullptr) == ERR_OK) {
            const Node *procs = node_get(reply, S("procs"));
            for (size_t p = 0; procs != nullptr && p < procs->count; p++) {
                daemon->running += proc_state_active(status_from_node(procs->items[p]).state);
            }
        }
        if (str_equal(daemon->config_path, app->config_path)) {
            current = app->daemon_count - 1;
        }
        client_close(client);
    }
    ui_show_switcher(app, current);
}

static void switch_project(App *app)
{
    tui_dismiss(app->ui);
    size_t selected = tui_list_selected(app->switcher_list);
    if (selected >= app->daemon_count) {
        return;
    }
    String path = app->daemons[selected].config_path;
    if (str_equal(path, app->config_path) && app->client != nullptr) {
        return;
    }
    Client *client;
    Err err = { 0 };
    if (client_connect(path, &client, &err) != ERR_OK) {
        toast(app, "%s", err.msg);
        return;
    }
    if (app->client != nullptr) {
        client_close(app->client);
    }
    app->client = client;
    app->show_all = false;
    app->daemon_gone = false;
    detach(app);
    build_views(app, client_info(client));
    app->layout = layout_compute(screen_width(app->screen), screen_height(app->screen), app->row_count, app->shown_boxes);
    if (subscribe(app, &err) != ERR_OK) {
        toast(app, "%s", err.msg);
        return;
    }
    send_size(app);
    String latest;
    app->config_mtime_ns = config_mtime(app, &latest);
    toast(app, "⇄ %.*s", (int)app->config_path.len, app->config_path.data);
}

// take_switcher_key takes the keys the switcher's list leaves: its list
// moves the selection.
static bool take_switcher_key(App *app, Event event)
{
    if (event.key == KEY_ENTER) {
        switch_project(app);
        return true;
    }
    if (event.key == KEY_CHAR && (event.codepoint == 'p' || event.codepoint == 'q')) {
        tui_dismiss(app->ui);
        return true;
    }
    return false;
}

static void toggle_box(App *app, LayoutBox box, const char *name)
{
    app->shown_boxes ^= box;
    app->layout = layout_compute(screen_width(app->screen), screen_height(app->screen), app->row_count, app->shown_boxes);
    send_size(app);
    Err err = { 0 };
    if (user_config_save_boxes(app->frame, app->user_config_path, app->shown_boxes, &err) != ERR_OK) {
        toast(app, "%s", err.msg);
        return;
    }
    toast(app, app->shown_boxes & box ? "%s · shown" : "%s · hidden", name);
}

const Theme *app_theme(const App *app)
{
    return &app->theme;
}

static void next_theme(App *app)
{
    app->theme_index = (app->theme_index + 1) % (theme_count() + (app->theme_file.path.len > 0));
    show_theme(app);
    toast(app, "theme · %s", app->theme.name);
}

// ---- input ----

static void handle_char(App *app, uint32_t c)
{
    switch (c) {
    case 'q':
        app->done = true;
        return;
    case 'D':
        down(app);
        return;
    case 'u':
        if (app->daemon_gone) {
            reconnect(app, "▶ the daemon is back");
        }
        return;
    case '?':
        ui_show_help(app);
        return;
    case 'g':
        scroll_log(app, INT32_MIN);
        return;
    case 'G':
        follow_log(app);
        return;
    case 'f':
        app_log_view(app)->position.held ? follow_log(app) : scroll_log(app, -1);
        return;
    case '/':
        start_search(app);
        return;
    case 'n':
        jump_to_match(app, true);
        return;
    case 'N':
        jump_to_match(app, false);
        return;
    case '&':
        toggle_filter(app);
        return;
    case 'a':
        app->show_all = !app->show_all;
        toast(app, app->show_all ? "log · every proc" : "log · %.*s", (int)selected_name(app).len,
              selected_name(app).data);
        return;
    case 'o':
        open_port(app);
        return;
    case 'R':
        send_simple(app, "reload", S(""));
        toast(app, "↻ reloading the config");
        return;
    case 'p':
        open_switcher(app);
        return;
    case 's':
        start_selected(app);
        return;
    case 'x':
        stop_selected(app);
        return;
    case 'r':
        restart_selected(app);
        return;
    case 'K':
        send_simple(app, "kill", selected_name(app));
        return;
    case 'S':
        start_all(app);
        return;
    case 'X':
        stop_all(app);
        return;
    case 'i':
        attach(app);
        return;
    case 'c':
        clear_selected(app);
        return;
    case 'h':
        expand_group(app, false);
        return;
    case 'l':
        expand_group(app, true);
        return;
    case 't':
        next_theme(app);
        return;
    case '1':
        toggle_box(app, BOX_CPU, "cpu");
        return;
    case '2':
        toggle_box(app, BOX_MEMORY, "mem");
        return;
    case '3':
        toggle_box(app, BOX_NETWORK, "net");
        return;
    case '4':
        toggle_box(app, BOX_DETAIL, "details");
        return;
    default:
        return;
    }
}

static void handle_control(App *app, uint32_t c)
{
    switch (c) {
    case 'c':
        app->done = true;
        return;
    case 'a':
        attach(app);
        return;
    case 'u':
        scroll_log(app, -log_page(app) / 2);
        return;
    case 'd':
        scroll_log(app, log_page(app) / 2);
        return;
    case 'l':
        screen_invalidate(app->screen);
        return;
    default:
        return;
    }
}

static void handle_key(App *app, Event event)
{
    switch (event.key) {
    case KEY_CHAR:
        event.ctrl ? handle_control(app, event.codepoint) : handle_char(app, event.codepoint);
        return;
    case KEY_PAGE_UP:
        scroll_log(app, -log_page(app));
        return;
    case KEY_PAGE_DOWN:
        scroll_log(app, log_page(app));
        return;
    case KEY_LEFT:
        expand_group(app, false);
        return;
    case KEY_RIGHT:
        expand_group(app, true);
        return;
    case KEY_ENTER:
        enter(app);
        return;
    case KEY_ESCAPE:
        focus(app->procs);
        return;
    default:
        return;
    }
}

// take_down_key takes every event while going down: D again kills what is
// left, q or ctrl-c leaves.
static void take_down_key(App *app, Event event)
{
    if (event.key == KEY_CHAR && !event.ctrl && event.codepoint == 'D') {
        down(app);
    } else if (event.key == KEY_CHAR && (event.codepoint == 'q' || (event.ctrl && event.codepoint == 'c'))) {
        app->done = true;
    }
}

// take_dialog_event hands the app the events of the dialog that shows, before the dialog's own.
static bool take_dialog_event(Element dialog, const Event *event, void *state)
{
    App *app = state;
    if (element_equal(dialog, app->down)) {
        take_down_key(app, *event);
        return true;
    }
    if (event->key == KEY_MOUSE) {
        return false;
    }
    if (element_equal(dialog, app->help)) {
        tui_dismiss(app->ui);
        return true;
    }
    return take_switcher_key(app, *event);
}

static void handle_event(App *app, Event event)
{
    if (app->view_count == 0) {
        if (event.key == KEY_CHAR && (event.codepoint == 'q' || event.codepoint == 'u' || event.codepoint == 'D' ||
                                      event.codepoint == 'p' || (event.ctrl && event.codepoint == 'c'))) {
            handle_key(app, event);
        }
        return;
    }
    handle_key(app, event);
}

// take_selected hears the user move the list's selection.
static void take_selected(Element list, size_t row, void *state)
{
    select_row(state, row);
}

// take_clicked_again hears a second click on the selected row: a header
// expands or collapses, a process stays as it is.
static void take_clicked_again(Element list, size_t row, void *state)
{
    App *app = state;
    if (app->rows[row].header) {
        enter(app);
    }
}

// take_attached_key sends a key to the attached process; ctrl-a detaches.
static void take_attached_key(App *app, Event event)
{
    if (event.key == KEY_CHAR && event.ctrl && event.codepoint == 'a') {
        detach(app);
        return;
    }
    // The program did not ask for paste markers.
    send_input(app, event.key == KEY_PASTE ? input_paste_text(event.raw) : event.raw);
    app_selected_view(app)->position.held = false;
}

// keeps_key reports whether bprocs takes event before the tree, wherever the
// focus is: Enter attaches or expands, and the rest scroll the log.
static bool keeps_key(const Event *event)
{
    bool plain = event->key == KEY_CHAR && !event->ctrl && !event->alt;
    return event->key == KEY_ENTER || event->key == KEY_PAGE_UP || event->key == KEY_PAGE_DOWN ||
           (plain && (event->codepoint == 'g' || event->codepoint == 'G'));
}

// take_input routes one event: keys to the attached process, the search
// being typed or the keys bprocs keeps, the rest through the tree, and what
// the tree leaves without a dialog to bprocs.
static void take_input(App *app, const Event *event)
{
    bool modal = element_is_live(tui_presented(app->ui));
    bool key = event->key != KEY_MOUSE;
    if (!modal && key && app->typing_search) {
        take_search_key(app, *event);
        return;
    }
    if (!modal && key && (app->attached || keeps_key(event))) {
        app->attached ? take_attached_key(app, *event) : handle_event(app, *event);
        return;
    }
    if (!tui_dispatch(app->ui, app->frame, event) && !modal && key) {
        handle_event(app, *event);
    }
    if (app->typing_search) {
        focus(app->search); // a click while the search is typed leaves it the keys
    }
}

static void read_input(App *app)
{
    Event event;
    while (input_read(&app->reader, app->terminal, &event)) {
        take_input(app, &event);
    }
    app->dirty = true;
}

void app_feed(App *app, String bytes)
{
    while (bytes.len > 0) {
        Event event;
        size_t used;
        input_decode(bytes, true, &event, &used);
        take_input(app, &event);
        bytes = str_slice(bytes, used, bytes.len);
    }
    app->dirty = true;
}

// ---- the loop ----

void app_set_time(App *app, int64_t now_ns, int64_t wall_ns)
{
    app->now_ns = now_ns;
    app->wall_ns = wall_ns;
    tui_set_time(app->ui, now_ns / NS_PER_MILLISECOND);
}

static void set_now(App *app)
{
    app_set_time(app, clock_monotonic_ns(), clock_wall_ns());
}

static void tick(App *app)
{
    for (size_t i = 0; i < app->view_count; i++) {
        ProcView *view = &app->views[i];
        if (view->status.state == view->seen_state) {
            continue;
        }
        view->seen_state = view->status.state;
        view->state_changed_ns = app->now_ns;
        app->dirty = true;
        String name = view->spec.name;
        if (view->status.state == PROC_CRASHED && !app->going_down) {
            toast(app, "✖ %.*s crashed", (int)name.len, name.data);
        } else if (view->status.state == PROC_BLOCKED) {
            toast(app, "⊘ %.*s cannot start: %s", (int)name.len, name.data, view->status.problem);
        }
    }
    // A group shows its proc most in need of attention, and flashes as a proc does.
    for (size_t i = 0; i < app->group_count; i++) {
        ProcView *view = &app->group_views[i];
        view->status = app->views[app_group_worst(app, i)].status;
        if (view->status.state != view->seen_state) {
            view->seen_state = view->status.state;
            view->state_changed_ns = app->now_ns;
        }
    }
    if (app->attached && !selected_active(app)) {
        detach(app);
    }
}

void app_frame(App *app)
{
    tick(app);
    ui_frame(app);
}

static void draw(App *app)
{
    ui_frame(app);
    StringBuilder out = str_builder_create(app->frame, OUTPUT_CAPACITY);
    str_builder_append(&out, S(ANSI_SYNC_BEGIN));
    screen_render(app->screen, &out);
    str_builder_append(&out, S(ANSI_SYNC_END));
    write_out(app, (String) { out.data, out.len });
    app->last_frame_ns = app->now_ns;
    app->dirty = false;
}

static int wait_ms(App *app)
{
    int64_t due = app->next_sample_ns;
    if (app->dirty) {
        due = app->last_frame_ns + ms(FRAME_MIN_MS) < due ? app->last_frame_ns + ms(FRAME_MIN_MS) : due;
    } else if (ui_animating(app)) {
        due = app->last_frame_ns + ms(ANIMATION_FRAME_MS) < due ? app->last_frame_ns + ms(ANIMATION_FRAME_MS) : due;
    }
    int64_t wait = (due - app->now_ns) / NS_PER_MILLISECOND;
    return wait < 0 ? 0 : wait > SAMPLE_MS ? SAMPLE_MS : (int)wait;
}

static bool frame_due(App *app)
{
    int64_t since = app->now_ns - app->last_frame_ns;
    return since >= ms(FRAME_MIN_MS) && (app->dirty || (since >= ms(ANIMATION_FRAME_MS) && ui_animating(app)));
}

static void step(App *app)
{
    set_now(app);
    TerminalReady ready = terminal_wait(app->terminal, wait_ms(app));
    arena_reset(app->frame);
    set_now(app);
    if (ready.resized) {
        resize(app);
    }
    if (ready.input) {
        read_input(app);
    }
    if (ready.woken) {
        app->dirty = true;
    }
    if (atomic_exchange(&app->stop_signal, false)) {
        app->done = true;
    }
    take_messages(app);
    if (app->now_ns >= app->next_sample_ns) {
        system_stats_sample(&app->system, app->frame, app->now_ns);
        notice_config_change(app);
        follow_theme_file(app);
        app->dirty = true;
        app->next_sample_ns += ms(SAMPLE_MS);
        if (app->next_sample_ns <= app->now_ns) {
            app->next_sample_ns = app->now_ns + ms(SAMPLE_MS);
        }
    }
    tick(app);
    if (frame_due(app)) {
        draw(app);
    }
}

Error app_run(App *app, Err *err)
{
    Error opened = terminal_open(&app->terminal, err);
    if (opened != ERR_OK) {
        return opened;
    }
    SignalWatch *watch;
    Error watching = signal_watch_start(on_stop_signal, app, &watch, err);
    if (watching != ERR_OK) {
        terminal_close(app->terminal);
        return watching;
    }
    write_out(app, S(ENTER_SCREEN));
    set_now(app);
    app->started_ns = app->now_ns;
    app->next_sample_ns = app->now_ns;
    Error listening = subscribe(app, err);
    if (listening == ERR_OK) {
        resize(app);
        while (!app->done) {
            step(app);
        }
    }
    write_out(app, S(LEAVE_SCREEN));
    signal_watch_stop(watch);
    mutex_lock(&app->wake_lock);
    app->closing = true;
    mutex_unlock(&app->wake_lock);
    terminal_close(app->terminal);
    return listening;
}
