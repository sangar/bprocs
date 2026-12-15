#include "theme.h"

#include <stddef.h>

#include "mc/encoding/yaml.h"
#include "mc/platform/platform.h"
#include "mc/text/path.h"

// GRADIENTS are bprocs' gradients for each of libtui's themes, by its name.
static const Theme GRADIENTS[] = {
    {
        .name = "tokyo-night",
        .memory = { { 0x7d, 0xcf, 0xff }, { 0x7a, 0xa2, 0xf7 }, { 0xbb, 0x9a, 0xf7 } },
        .download = { { 0x1a, 0xbc, 0x9c }, { 0x73, 0xda, 0xca }, { 0xb4, 0xf9, 0xf8 } },
        .upload = { { 0x9d, 0x7c, 0xd8 }, { 0xbb, 0x9a, 0xf7 }, { 0xff, 0x00, 0x7c } },
    },
    {
        .name = "dracula",
        .memory = { { 0x8b, 0xe9, 0xfd }, { 0xbd, 0x93, 0xf9 }, { 0xff, 0x79, 0xc6 } },
        .download = { { 0x50, 0xfa, 0x7b }, { 0x8b, 0xe9, 0xfd }, { 0xf8, 0xf8, 0xf2 } },
        .upload = { { 0xbd, 0x93, 0xf9 }, { 0xff, 0x79, 0xc6 }, { 0xff, 0x55, 0x55 } },
    },
    {
        .name = "nord",
        .memory = { { 0x8f, 0xbc, 0xbb }, { 0x81, 0xa1, 0xc1 }, { 0xb4, 0x8e, 0xad } },
        .download = { { 0x5e, 0x81, 0xac }, { 0x88, 0xc0, 0xd0 }, { 0x8f, 0xbc, 0xbb } },
        .upload = { { 0xb4, 0x8e, 0xad }, { 0xd0, 0x87, 0x70 }, { 0xbf, 0x61, 0x6a } },
    },
    {
        .name = "gruvbox",
        .memory = { { 0x83, 0xa5, 0x98 }, { 0x8e, 0xc0, 0x7c }, { 0xd3, 0x86, 0x9b } },
        .download = { { 0x45, 0x85, 0x88 }, { 0x83, 0xa5, 0x98 }, { 0x8e, 0xc0, 0x7c } },
        .upload = { { 0xb1, 0x62, 0x86 }, { 0xd3, 0x86, 0x9b }, { 0xfe, 0x80, 0x19 } },
    },
    {
        .name = "catppuccin",
        .memory = { { 0x89, 0xdc, 0xeb }, { 0x89, 0xb4, 0xfa }, { 0xcb, 0xa6, 0xf7 } },
        .download = { { 0x94, 0xe2, 0xd5 }, { 0x89, 0xdc, 0xeb }, { 0x74, 0xc7, 0xec } },
        .upload = { { 0xcb, 0xa6, 0xf7 }, { 0xf5, 0xc2, 0xe7 }, { 0xeb, 0xa0, 0xac } },
    },
};

size_t theme_count(void)
{
    return countof(GRADIENTS);
}

Theme theme_at(size_t index)
{
    Theme theme = GRADIENTS[index % countof(GRADIENTS)];
    theme.ui = *tui_theme_at(index % countof(GRADIENTS));
    return theme;
}

bool theme_find(String name, size_t *index)
{
    return tui_theme_find(name, index) && *index < countof(GRADIENTS);
}

static_assert(sizeof(Gradient) == 3 * sizeof(Rgb), "a gradient is three colours");

// THEME_GRADIENTS are the gradients of a theme file and where they go in a Theme.
static const struct {
    const char *key;
    size_t offset;
} THEME_GRADIENTS[] = {
    { "memory", offsetof(Theme, memory) },
    { "download", offsetof(Theme, download) },
    { "upload", offsetof(Theme, upload) },
};

[[nodiscard]] static Error read_gradient(const Node *node, String key, Gradient *gradient, Err *err)
{
    if (node->kind != NODE_SEQUENCE || node->count != 3) {
        return err_set(err, ERR_PARSE, "line %zu: %.*s: expected a list of 3 colours", node->line, (int)key.len,
                       key.data);
    }
    Rgb *colors = (Rgb *)gradient;
    for (size_t i = 0; i < 3; i++) {
        const Node *item = node->items[i];
        if (item->kind != NODE_STRING || !rgb_parse(item->text, &colors[i])) {
            return err_set(err, ERR_PARSE, "line %zu: %.*s: expected a colour, like \"#7aa2f7\"", item->line,
                           (int)key.len, key.data);
        }
    }
    return ERR_OK;
}

// read_gradients reads bprocs' gradients from a theme file, past libtui's colours.
[[nodiscard]] static Error read_gradients(Arena *arena, String text, Theme *theme, Err *err)
{
    Node *root;
    Error parsed = yaml_parse(arena, text, &root, err);
    if (parsed != ERR_OK) {
        return parsed;
    }
    for (size_t i = 0; i < countof(THEME_GRADIENTS); i++) {
        String key = S(THEME_GRADIENTS[i].key);
        const Node *node = node_get(root, key);
        if (node == nullptr) {
            return err_set(err, ERR_PARSE, "no %s colours", THEME_GRADIENTS[i].key);
        }
        Gradient *gradient = (Gradient *)((char *)theme + THEME_GRADIENTS[i].offset);
        Error e = read_gradient(node, key, gradient, err);
        if (e != ERR_OK) {
            return e;
        }
    }
    return ERR_OK;
}

Error theme_parse(Arena *arena, String text, Theme *theme, Err *err)
{
    Error e = tui_theme_parse(arena, text, &theme->ui, err);
    return e == ERR_OK ? read_gradients(arena, text, theme, err) : e;
}

static const char *name_of(Arena *arena, String path)
{
    return str_cstr(arena, str_trim_suffix(path_base(path), S(".yml")));
}

Error theme_load(Arena *arena, String path, Theme *theme, Err *err)
{
    String text;
    Error e = file_read_all(arena, path, &text, err);
    if (e == ERR_OK) {
        e = theme_parse(arena, text, theme, err);
    }
    if (e != ERR_OK) {
        return err_wrap(err, e, "%.*s", (int)path.len, path.data);
    }
    theme->name = name_of(arena, path);
    return ERR_OK;
}

Error theme_reload(Arena *arena, TuiThemeFile *file, Theme *theme, bool *reloaded, Err *err)
{
    Theme read = *theme;
    String text;
    Error e = tui_theme_file_reload(arena, file, &read.ui, reloaded, &text, err);
    if (e != ERR_OK || !*reloaded) {
        return e;
    }
    e = read_gradients(arena, text, &read, err);
    if (e != ERR_OK) {
        *reloaded = false;
        return err_wrap(err, e, "%.*s", (int)file->path.len, file->path.data);
    }
    read.name = name_of(arena, file->path);
    *theme = read;
    return ERR_OK;
}
