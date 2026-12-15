#pragma once

#include "app.h"

// UiEvents are what the tree hands the app, each given the app: the events
// of the dialog that shows, before the dialog's own; the user moving the
// list's selection to row; and the user clicking the selected row again.
typedef struct UiEvents {
    bool (*dialog)(Element dialog, const Event *event, void *app);
    void (*selected)(Element list, size_t row, void *app);
    void (*clicked_again)(Element list, size_t row, void *app);
} UiEvents;

// ui_build makes the tree: a box for each UiBox, the list of rows and the
// log view in theirs, the toast, and the dialogs.
void ui_build(App *app, UiEvents events);

// ui_log is the log view, showing the lines of app_log_view.
Element ui_log(App *app);

// ui_show_help, ui_show_switcher and ui_show_down present a dialog: the
// keys, the daemons with the current one selected, and going down, which
// takes the place of any other.
void ui_show_help(App *app);
void ui_show_switcher(App *app, size_t current);
void ui_show_down(App *app);

// ui_frame places the boxes as app->layout says and brings app->screen up to
// date with the app's state at app->now_ns.
void ui_frame(App *app);

// ui_animating reports whether the picture changes with time alone, so the
// app keeps drawing frames without new events.
bool ui_animating(App *app);

