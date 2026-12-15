#pragma once

#include <stdatomic.h>

#include "client.h"
#include "group.h"
#include "mc/term/input.h"
#include "layout.h"
#include "mc/term/logbuf.h"
#include "mc/platform/platform.h"
#include "mc/platform/terminal.h"
#include "proc.h"
#include "tui/screen.h"
#include "tui/hints.h"
#include "tui/log.h"
#include "tui/tui.h"
#include "stats.h"
#include "theme.h"
#include "userconfig.h"

// ProcView is what the UI keeps about one process, as the daemon reports it.
typedef struct ProcView {
    ProcSpec spec;
    ProcStatus status;
    LogBuffer *log;
    ProcStats stats;
    TuiLogPosition position; // where its log shows from; the zero position follows the newest lines
    ProcState seen_state;
    int64_t state_changed_ns;
    uint64_t merged; // the first of its lines not yet in the merged log
} ProcView;

enum { SEARCH_BYTES = 119, LABEL_BYTES = 256 };

// UiBox is a part of the screen ui.c draws, each an element of the tree.
typedef enum UiBox {
    UI_CPU,
    UI_MEMORY,
    UI_NETWORK,
    UI_PROCS,
    UI_DETAIL,
    UI_LOG,
    UI_FOOTER,
    UI_INTRO, // the intro fading in, over everything
    UI_BOX_COUNT,
} UiBox;

// Daemon is a daemon the project switcher offers.
typedef struct Daemon {
    String config_path;
    size_t running;
    size_t total;
} Daemon;

typedef struct App {
    Arena *arena;
    Arena *frame; // reset every frame
    Arena *views_arena; // the views, made again when the daemon is
    Client *client; // nullptr while the daemon has gone
    String config_path;
    StringList config_files; // what the config was read from, in views_arena
    ProcView *views;
    size_t view_count;
    // all shows every proc's lines, each after its name, since the TUI opened.
    ProcView all;
    bool show_all;
    // The procs of each app of include: show under a header. A group's view
    // shows its procs together: their stats added up, their lines since the
    // TUI opened, and the status of the one most in need of attention.
    Group *groups;
    ProcView *group_views;
    size_t group_count;
    Row *rows; // what the list shows
    size_t row_count;
    size_t selected; // a row
    bool attached;   // keys go to the selected process
    size_t theme_index; // theme_count() for the theme file
    Theme file_theme;
    String theme_path; // empty without a theme file
    int64_t theme_mtime_ns;

    Terminal *terminal;
    InputReader reader;
    Screen *screen;
    Tui *ui;
    Element boxes[UI_BOX_COUNT];
    Element procs; // the list of rows
    Element log;   // the log view
    // The footer: hints, or what is typed into the attached process, and
    // the gap after the search while it is typed.
    Element hints;
    TuiHint footer_hints[9]; // what the hints show
    Element attached_text;
    Element search_gap;
    // What the borders of the list and the log show, kept until the next frame.
    char procs_info[LABEL_BYTES];
    char log_title[LABEL_BYTES];
    char log_info[LABEL_BYTES];
    Rgb ansi[16]; // the theme's, which the log view borrows
    Element toast;
    Element help;     // a dialog
    Element switcher; // a dialog of switcher_list, or of no_daemons when that is empty
    Element switcher_list;
    Element no_daemons;
    Element down;     // the dialog of going down
    Screen *canvas; // what ui.c draws on: the screen of the box painting, from its top-left
    ColorDepth color_depth;
    Layout layout;
    unsigned shown_boxes; // the LayoutBox bits the user has not hidden
    String user_config_path; // where they are remembered
    PtySize pty_size; // what the procs were last told their terminal is
    SystemStats system;

    int64_t now_ns;
    int64_t wall_ns; // the time of day the footer shows
    int64_t started_ns;
    int64_t next_sample_ns;
    int64_t last_frame_ns;
    bool dirty;
    bool going_down; // asked the daemon to stop everything; quits when it has
    size_t down_total;
    bool daemon_gone;
    bool done;

    // A search marks the lines of the log that hold it; filtering hides the rest.
    Element search;        // the field it is typed in
    Element search_return; // what had the focus before it was typed
    bool typing_search;
    bool filtering;

    // The project switcher lists the daemons running on this machine.
    Arena *daemons_arena;
    Daemon *daemons;
    size_t daemon_count;

    int64_t config_mtime_ns; // when a config file was last changed, to notice an edit
    bool reloading; // the daemon reloads its config; reconnect when it lets go

    // The signal thread and the client's reader wake the UI thread through
    // the terminal, which only lives while not closing.
    Mutex wake_lock;
    bool closing;
    atomic_bool stop_signal;
} App;

// app_create takes over client, which app_destroy closes.
// app_create draws in theme_index, or in the theme file at theme_path when
// theme_index is theme_count().
App *app_create(Client *client, size_t theme_index, String theme_path, ColorDepth color_depth,
                const UserConfig *user_config);
void app_destroy(App *app);
// app_run takes over the terminal until the user quits or the daemon has
// brought everything down at the user's request.
[[nodiscard]] Error app_run(App *app, Err *err);

// Without a daemon or a terminal, as the snapshot tests run it:
// app_create_detached makes an App of the procs info lists, with no client;
// app_take_message, app_feed, app_set_time and app_set_size stand in for the
// daemon, the keys and clicks the terminal sends as bytes, the clocks and the
// terminal's size; and app_frame draws a frame on app->screen, as app_run does.
App *app_create_detached(const ClientInfo *info, size_t theme_index, String theme_path, ColorDepth color_depth,
                         const UserConfig *user_config);
void app_take_message(App *app, const ClientMessage *message);
void app_feed(App *app, String bytes);
void app_set_time(App *app, int64_t now_ns, int64_t wall_ns);
void app_set_size(App *app, int columns, int rows);
void app_frame(App *app);

// app_theme is the theme the TUI draws in.
const Theme *app_theme(const App *app);
// app_accent is the colour of process index in the current theme.
Rgb app_accent(const App *app, size_t index);
// app_waiting_for names the needs of process index that are not up yet, in the frame arena.
String app_waiting_for(App *app, size_t index);
// app_selected_view is the view of the selected row: a proc's, or a group's.
ProcView *app_selected_view(App *app);
// app_log_view is the view the log pane shows: the selected row's, or every proc's.
ProcView *app_log_view(App *app);
// app_group_worst is the proc of group most in need of attention.
size_t app_group_worst(const App *app, size_t group);
// app_search is the text searched for, empty when none.
String app_search(const App *app);
