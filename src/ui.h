#pragma once

#include "app.h"

// ui_build makes a box under app->body for each UiBox.
void ui_build(App *app);

// ui_frame places the boxes as app->layout says and brings app->screen up to
// date with the app's state at app->now_ns.
void ui_frame(App *app);

// ui_animating reports whether the picture changes with time alone, so the
// app keeps drawing frames without new events.
bool ui_animating(App *app);

// ui_list_rows is how many rows the list shows at once.
int ui_list_rows(const App *app);
