#pragma once

#include "mc/core/arena.h"
#include "mc/core/error.h"
#include "tui/theme.h"

// Theme is a libtui theme and the gradients bprocs draws memory and the
// network in. A process shows the theme's success while it runs, warning
// while it starts, muted once stopped and error when it failed, and its cpu
// in tui_theme_levels.
typedef struct Theme {
    const char *name;
    TuiTheme ui;
    Gradient memory;
    Gradient download;
    Gradient upload;
} Theme;

// The built-in themes are libtui's, in its order.
size_t theme_count(void);
Theme theme_at(size_t index);
// theme_find looks a theme up by name.
bool theme_find(String name, size_t *index);
// theme_parse reads the YAML of a theme file: libtui's colours, and memory,
// download and upload as lists of three. Every one is needed; name is left
// as it is.
[[nodiscard]] Error theme_parse(Arena *arena, String text, Theme *theme, Err *err);
// theme_load reads the theme file at path, naming the theme after it.
[[nodiscard]] Error theme_load(Arena *arena, String path, Theme *theme, Err *err);
// theme_reload reads the theme file that file follows again when it has
// changed, as tui_theme_file_reload does, into theme named after it.
[[nodiscard]] Error theme_reload(Arena *arena, TuiThemeFile *file, Theme *theme, bool *reloaded, Err *err);
