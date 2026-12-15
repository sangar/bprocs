#pragma once

#include "app.h"

// ui_build makes the tree under app->body: a box for each UiBox, the toast,
// and the dialogs, whose events go to dialog_event first.
void ui_build(App *app, bool (*dialog_event)(Element dialog, const Event *event, void *state));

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

// ui_list_rows is how many rows the list shows at once.
int ui_list_rows(const App *app);
