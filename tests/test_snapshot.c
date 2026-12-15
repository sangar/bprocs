#include "test.h"

#include <stdlib.h>
#include <time.h>

#include "app.h"
#include "mc/platform/platform.h"
#include "mc/text/utf8.h"
#include "protocol.h"

// The snapshots draw a demo without a daemon or a terminal, at a fixed time,
// and compare the screen's text with tests/snapshots/NAME.txt. ./nob bless
// writes those files again from what is drawn.

static const int64_t NOW_NS = 3600LL * NS_PER_SECOND;
static const int64_t WALL_NS = 1767269073LL * NS_PER_SECOND; // 2026-01-01 12:04:33 UTC

typedef struct DemoProc {
    const char *name;
    const char *command;
    int port;
    bool job;
    ProcState state;
    int64_t up_seconds; // how long it has run, or ran before it ended
    int exit_code;
    int cpu_permille;
    int64_t memory;
    const char *output;
    int requests; // the requests it logged after its output, more than the log shows at once
} DemoProc;

static const DemoProc PROCS[] = {
    { .name = "db", .command = "postgres -D .data/db", .port = 5432, .state = PROC_RUNNING, .up_seconds = 327,
      .memory = 2 << 20, .output = "database system is ready to accept connections\n" },
    { .name = "migrate", .command = "bin/rails db:migrate", .job = true, .state = PROC_EXITED, .up_seconds = 3,
      .output = "migrated\n" },
    { .name = "web", .command = "bin/rails server", .port = 3000, .state = PROC_RUNNING, .up_seconds = 324,
      .cpu_permille = 12, .memory = 3 << 20, .output = "* Listening on http://127.0.0.1:3000\n", .requests = 30 },
    { .name = "flaky", .command = "bin/flaky", .state = PROC_CRASHED, .up_seconds = 2, .exit_code = 1,
      .output = "boom\n" },
    { .name = "console", .command = "bin/rails console", .state = PROC_IDLE, .output = "" },
    { .name = "shop:web", .command = "bin/rails server -p 3001", .port = 3001, .state = PROC_RUNNING,
      .up_seconds = 300, .cpu_permille = 5, .memory = 4 << 20, .output = "* Listening on http://127.0.0.1:3001\n" },
    { .name = "shop:worker", .command = "bin/jobs", .state = PROC_STARTING, .up_seconds = 1, .memory = 1 << 20,
      .output = "" },
};

// Snapshot is one screen: its size and the keys and clicks before it, each
// as the terminal sends it. A click is at a column and row counted from 1.
typedef struct Snapshot {
    const char *name;
    int columns;
    int rows;
    const char *events[8];
} Snapshot;

static const Snapshot SNAPSHOTS[] = {
    { "start", 120, 40, { nullptr } },
    { "narrow", 70, 20, { nullptr } },
    { "help", 120, 40, { "?" } },
    { "search_typed", 120, 40, { "j", "j", "/", "G", "E", "T" } },
    { "search_filtered", 120, 40, { "j", "j", "/", "G", "E", "T", "\r", "&" } },
    { "log_scrolled", 120, 40, { "j", "j", "\t", "k", "k", "k" } },
    // db's log fits, so scrolling it leaves it live.
    { "short_log_scrolled", 120, 40, { "\t", "k" } },
    { "group_expanded", 120, 40, { "j", "j", "j", "j", "j", "l" } },
    // A click on the shop row selects it, a second one opens it, and one on web selects web.
    { "clicks", 120, 40, { "\x1b[<0;6;18M", "\x1b[<0;6;18M", "\x1b[<0;6;15M" } },
    { "attached", 120, 40, { "j", "j", "\r" } },
};

static ProcStatus demo_status(const DemoProc *proc, size_t index)
{
    ProcStatus status = { .state = proc->state, .exit_code = proc->exit_code };
    if (proc->state == PROC_IDLE) {
        return status;
    }
    bool ended = !proc_state_active(proc->state);
    status.pid = ended ? 0 : 1000 + (int)index;
    status.started_ns = NOW_NS - (ended ? 600 : proc->up_seconds) * NS_PER_SECOND;
    status.ready_ns = proc->state == PROC_STARTING ? 0 : status.started_ns;
    status.ended_ns = ended ? status.started_ns + proc->up_seconds * NS_PER_SECOND : 0;
    return status;
}

static void report(App *app, Arena *arena, Node *header, String body)
{
    app_take_message(app, &(ClientMessage) { .arena = arena, .header = header, .body = body });
}

// demo_app is an App of PROCS as the daemon would report them.
static App *demo_app(Arena *arena)
{
    ProcSpec *specs = arena_push(arena, countof(PROCS) * sizeof *specs);
    for (size_t i = 0; i < countof(PROCS); i++) {
        specs[i] = (ProcSpec) { .name = S(PROCS[i].name),
                                .command = S(PROCS[i].command),
                                .cwd = S("/home/me/demo"),
                                .port = PROCS[i].port,
                                .job = PROCS[i].job,
                                .autostart = PROCS[i].state != PROC_IDLE };
    }
    ClientInfo info = {
        .config_path = S("/home/me/demo/bprocs.yml"), .scrollback = 1000, .specs = specs, .count = countof(PROCS)
    };
    UserConfig user_config = { .boxes = BOX_ALL };
    App *app = app_create_detached(&info, 0, S(""), COLOR_DEPTH_TRUE, &user_config);
    app_set_time(app, NOW_NS, WALL_NS);

    Node *stats = message_list(arena);
    for (size_t i = 0; i < countof(PROCS); i++) {
        const DemoProc *proc = &PROCS[i];
        Node *state = message(arena, "state");
        message_int(arena, state, "proc", (int64_t)i);
        message_put(arena, state, "status", status_to_node(arena, demo_status(proc, i)));
        report(app, arena, state, S(""));
        Node *output = message(arena, "output");
        message_int(arena, output, "proc", (int64_t)i);
        report(app, arena, output, S(proc->output));
        for (int n = 1; n <= proc->requests; n++) {
            String request = str_format(arena, "\x1b[36mStarted\x1b[0m GET \"/page/%d\" for 127.0.0.1\n", n);
            report(app, arena, output, request);
            report(app, arena, output, str_format(arena, "Completed 200 OK in %dms\n", n * 7 % 90 + 3));
        }
        Node *entry = node_create(arena, NODE_MAPPING);
        message_int(arena, entry, "cpu_permille", proc->cpu_permille);
        message_int(arena, entry, "memory", proc->memory);
        message_int(arena, entry, "processes", proc_state_active(proc->state) ? 1 : 0);
        message_int(arena, entry, "threads", proc_state_active(proc->state) ? 2 : 0);
        node_append(arena, stats, entry);
    }
    Node *all_stats = message(arena, "stats");
    message_put(arena, all_stats, "procs", stats);
    report(app, arena, all_stats, S(""));

    SystemStats system = { .core_count = 8,
                           .memory_used = 15ull << 30,
                           .memory_total = 18ull << 30,
                           .swap_used = 8ull << 30,
                           .swap_total = 9ull << 30,
                           .load = { 2.38, 3.03, 3.50 },
                           .uptime_seconds = 9 * 86400 + 3600 };
    for (size_t i = 0; i < system.core_count; i++) {
        system.cores[i] = (float)(i + 1) / 10.0f;
    }
    for (int i = 0; i < 90; i++) {
        history_push(&system.cpu, 0.1f + 0.05f * (float)(i % 5));
        history_push(&system.memory, 0.8f);
        history_push(&system.download, 1000.0f * (float)(i % 7));
        history_push(&system.upload, 500.0f * (float)(i % 3));
    }
    app->system = system;
    return app;
}

// text_of is the text of screen, a line a row without the spaces at its end.
static String text_of(Arena *arena, Screen *screen)
{
    StringBuilder text = str_builder_create(arena, 4096);
    for (int y = 0; y < screen_height(screen); y++) {
        size_t start = text.len;
        size_t kept = text.len;
        for (int x = 0; x < screen_width(screen); x++) {
            uint32_t glyph = screen_cell(screen, x, y)->glyph;
            if (glyph != 0) {
                char bytes[UTF8_MAX_BYTES];
                str_builder_append(&text, (String) { bytes, utf8_encode(glyph, bytes) });
                kept = glyph != ' ' ? text.len : kept;
            }
        }
        text.len = kept > start ? kept : start;
        str_builder_append(&text, S("\n"));
    }
    return str_builder_finish(&text);
}

static String draw(Arena *arena, const Snapshot *snapshot)
{
    App *app = demo_app(arena);
    Screen *screen = screen_create(COLOR_DEPTH_TRUE);
    screen_resize(screen, snapshot->columns, snapshot->rows);
    app_frame(app, screen);
    for (size_t i = 0; i < countof(snapshot->events) && snapshot->events[i] != nullptr; i++) {
        app_feed(app, S(snapshot->events[i]));
        app_frame(app, screen);
    }
    String text = text_of(arena, screen);
    app_destroy(app);
    screen_destroy(screen);
    return text;
}

// check_snapshot compares text with the expected screen, and leaves a screen
// that differs in out/debug/snapshots/ to diff against it.
static void check_snapshot(Test *test, const Snapshot *snapshot, String text)
{
    Err err = { 0 };
    String expected_path = str_format(test->arena, "tests/snapshots/%s.txt", snapshot->name);
    if (test->bless) {
        test_check(test, file_write_all(expected_path, text, 0644, &err) == ERR_OK, err.msg);
        return;
    }
    String expected;
    if (file_read_all(test->arena, expected_path, &expected, &err) != ERR_OK) {
        test_check(test, false, err.msg);
        return;
    }
    if (str_equal(text, expected)) {
        test_check(test, true, snapshot->name);
        return;
    }
    String actual_path = str_format(test->arena, "out/debug/snapshots/%s.txt", snapshot->name);
    bool kept = dir_create_all(S("out/debug/snapshots"), 0755, &err) == ERR_OK &&
                file_write_all(actual_path, text, 0644, &err) == ERR_OK;
    test_check(test, false,
               str_format(test->arena, "%s differs: diff %s %s%s", snapshot->name, expected_path.data,
                          kept ? actual_path.data : "(not written)", kept ? "" : err.msg)
                   .data);
}

static void screens_match_their_snapshots(Test *test)
{
    // The footer's clock shows the time of day in UTC wherever the tests run.
    setenv("TZ", "UTC", 1);
    tzset();
    for (size_t i = 0; i < countof(SNAPSHOTS); i++) {
        ArenaMark mark = arena_mark(test->arena);
        check_snapshot(test, &SNAPSHOTS[i], draw(test->arena, &SNAPSHOTS[i]));
        arena_release(mark);
    }
}

const TestCase SNAPSHOT_TESTS[] = {
    { "screens_match_their_snapshots", screens_match_their_snapshots },
    { nullptr, nullptr },
};
