// Self-bootstrapping build program. Bootstrap once with:
//     cc tools/build.c -o nob
// Afterwards ./nob rebuilds itself when this file changes.
//
//     ./nob                 debug binary with sanitizers  -> out/debug/bprocs
//     ./nob release         optimised binary              -> out/release/bprocs
//     ./nob test            build and run the tests (debug)
//     ./nob check           modern-c contract check, then the tests
//     ./nob bless           build the tests and rewrite tests/snapshots/ from what they draw
//     ./nob cross           release binary for every target with zig cc
//     ./nob install         release binary              -> $DESTDIR$PREFIX/bin/bprocs
//     ./nob uninstall       remove $DESTDIR$PREFIX/bin/bprocs
//     ./nob clean           remove out/
//     ./nob hash DIR        print the deps.lock hash of DIR
//
// Host builds compile with $CC, or cc when it is unset. $PREFIX defaults to ~/.local.
// Every build fetches libtui into deps/ when it does not match deps.lock, and
// the libmc libtui's own deps.lock pins into deps/libtui/deps/, builds libmc
// there with its own build program, and compiles libtui's sources against it.

#include <dirent.h>
#include <errno.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum { MAX_ARGS = 256, MAX_FILES = 128, PATH_MAX_LEN = 1024, FINGERPRINT_LEN = 8192, LOCK_HASH_LEN = 72 };

typedef struct {
    const char *items[MAX_ARGS];
    size_t count;
} Command;

typedef struct {
    char items[MAX_FILES][PATH_MAX_LEN];
    size_t count;
} FileList;

typedef struct {
    const char *name;
    const char *zig_target;
} Target;

// Linux binaries link against glibc 2.39, as libmc's cross builds do: its
// objects compiled for that glibc need it at link time.
static const Target TARGETS[] = {
    { "linux-x86_64", "x86_64-linux-gnu.2.39" },
    { "linux-aarch64", "aarch64-linux-gnu.2.39" },
    { "macos-aarch64", "aarch64-macos" },
};

static const char *const WARNING_FLAGS[] = {
    "-std=c23", "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wshadow", "-Wvla",
    "-Wstrict-prototypes", "-Wimplicit-fallthrough", "-Wno-unused-parameter",
};
static const char *const DEBUG_FLAGS[] = { "-g", "-O0", "-fsanitize=address,undefined", "-fno-omit-frame-pointer" };
static const char *const RELEASE_FLAGS[] = { "-O2" };
static const char *const INCLUDE_FLAGS[] = { "-Isrc", "-Ideps/libtui/include", "-Ideps/libtui/deps/libmc/include" };
static const char *const LIBMC_DIR = "deps/libtui/deps/libmc";
static const char *const SOURCE_DIRECTORIES[] = { "src", "src/platform" };
static const char *const MAIN_SOURCE = "src/main.c";

static void command_push(Command *command, const char *item)
{
    if (command->count + 1 >= MAX_ARGS) {
        fprintf(stderr, "build: too many arguments\n");
        exit(2);
    }
    command->items[command->count++] = item;
    command->items[command->count] = NULL;
}

static void command_push_many(Command *command, const char *const *items, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        command_push(command, items[i]);
    }
}

static int command_run(const Command *command)
{
    for (size_t i = 0; i < command->count; i++) {
        printf("%s%s", i == 0 ? "" : " ", command->items[i]);
    }
    printf("\n");
    fflush(stdout);
    pid_t pid;
    int status = posix_spawnp(&pid, command->items[0], NULL, NULL, (char *const *)command->items, environ);
    if (status != 0) {
        fprintf(stderr, "build: cannot run %s: %s\n", command->items[0], strerror(status));
        return 1;
    }
    int wait_status = 0;
    if (waitpid(pid, &wait_status, 0) < 0) {
        return 1;
    }
    return WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : 1;
}

static void run_or_die(const Command *command)
{
    int status = command_run(command);
    if (status != 0) {
        fprintf(stderr, "build: command failed with status %d\n", status);
        exit(status);
    }
}

static time_t mtime_of(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? st.st_mtime : 0;
}

static void mkdir_p(const char *path)
{
    char buffer[PATH_MAX_LEN];
    snprintf(buffer, sizeof buffer, "%s", path);
    for (char *p = buffer + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(buffer, 0755);
            *p = '/';
        }
    }
    mkdir(buffer, 0755);
}

static void list_files(FileList *list, const char *directory, const char *extension)
{
    DIR *dir = opendir(directory);
    if (dir == NULL) {
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        size_t name_len = strlen(entry->d_name);
        size_t ext_len = strlen(extension);
        if (name_len <= ext_len || strcmp(entry->d_name + name_len - ext_len, extension) != 0) {
            continue;
        }
        if (list->count >= MAX_FILES) {
            fprintf(stderr, "build: too many files in %s\n", directory);
            exit(2);
        }
        snprintf(list->items[list->count++], PATH_MAX_LEN, "%s/%s", directory, entry->d_name);
    }
    closedir(dir);
}

static time_t newest_of(const FileList *files)
{
    time_t newest = 0;
    for (size_t i = 0; i < files->count; i++) {
        time_t t = mtime_of(files->items[i]);
        newest = t > newest ? t : newest;
    }
    return newest;
}

// newest_header_mtime covers the project's headers; a change of libmc's or libtui's shows
// in deps.lock, which is part of the fingerprint.
static time_t newest_header_mtime(void)
{
    FileList headers = { 0 };
    for (size_t i = 0; i < sizeof SOURCE_DIRECTORIES / sizeof *SOURCE_DIRECTORIES; i++) {
        list_files(&headers, SOURCE_DIRECTORIES[i], ".h");
    }
    list_files(&headers, "tests", ".h");
    return newest_of(&headers);
}

// ---- dependencies ----

// deps.lock pins each dependency by the `modern-c hash` of its directory:
// SHA-256 over each file's relative path, a NUL, the hex SHA-256 of its
// content and a newline, in byte order of path, skipping .DS_Store and, at the
// top, .git and what the dependency's own build creates, deps/, out/ and nob.
// This copy of SHA-256 is libmc's, since this program builds libmc and cannot
// link it.

enum { SHA256_LEN = 32, SHA256_BLOCK_LEN = 64, SHA256_HEX_LEN = 2 * SHA256_LEN };

typedef struct {
    uint32_t state[8];
    uint64_t length;
    uint8_t buffer[SHA256_BLOCK_LEN];
    size_t buffered;
} Sha256;

static const uint32_t SHA256_ROUND_CONSTANTS[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t rotate_right(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256_transform(Sha256 *hash, const uint8_t block[SHA256_BLOCK_LEN])
{
    uint32_t w[64];
    for (size_t i = 0; i < 16; i++) {
        w[i] = (uint32_t)block[i * 4] << 24 | (uint32_t)block[i * 4 + 1] << 16 | (uint32_t)block[i * 4 + 2] << 8 |
               block[i * 4 + 3];
    }
    for (size_t i = 16; i < 64; i++) {
        uint32_t s0 = rotate_right(w[i - 15], 7) ^ rotate_right(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotate_right(w[i - 2], 17) ^ rotate_right(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t v[8];
    memcpy(v, hash->state, sizeof v);
    for (size_t i = 0; i < 64; i++) {
        uint32_t s1 = rotate_right(v[4], 6) ^ rotate_right(v[4], 11) ^ rotate_right(v[4], 25);
        uint32_t choice = (v[4] & v[5]) ^ (~v[4] & v[6]);
        uint32_t t1 = v[7] + s1 + choice + SHA256_ROUND_CONSTANTS[i] + w[i];
        uint32_t s0 = rotate_right(v[0], 2) ^ rotate_right(v[0], 13) ^ rotate_right(v[0], 22);
        uint32_t majority = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
        memmove(v + 1, v, 7 * sizeof *v);
        v[4] += t1;
        v[0] = t1 + s0 + majority;
    }
    for (size_t i = 0; i < 8; i++) {
        hash->state[i] += v[i];
    }
}

static void sha256_init(Sha256 *hash)
{
    static const uint32_t initial[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };
    memcpy(hash->state, initial, sizeof initial);
    hash->length = 0;
    hash->buffered = 0;
}

static void sha256_update(Sha256 *hash, const void *data, size_t len)
{
    const uint8_t *bytes = data;
    hash->length += len;
    while (len > 0) {
        size_t take = SHA256_BLOCK_LEN - hash->buffered < len ? SHA256_BLOCK_LEN - hash->buffered : len;
        memcpy(hash->buffer + hash->buffered, bytes, take);
        hash->buffered += take;
        bytes += take;
        len -= take;
        if (hash->buffered == SHA256_BLOCK_LEN) {
            sha256_transform(hash, hash->buffer);
            hash->buffered = 0;
        }
    }
}

static void sha256_final_hex(Sha256 *hash, char hex[SHA256_HEX_LEN + 1])
{
    uint64_t bits = hash->length * 8;
    uint8_t padding[SHA256_BLOCK_LEN + 8] = { 0x80 };
    size_t pad_len = hash->buffered < 56 ? 56 - hash->buffered : SHA256_BLOCK_LEN + 56 - hash->buffered;
    for (size_t i = 0; i < 8; i++) {
        padding[pad_len + i] = (uint8_t)(bits >> (56 - i * 8));
    }
    sha256_update(hash, padding, pad_len + 8);
    for (size_t i = 0; i < 8; i++) {
        snprintf(hex + i * 8, 9, "%08x", hash->state[i]);
    }
}

static bool hash_file(const char *path, char hex[SHA256_HEX_LEN + 1])
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    Sha256 hash;
    sha256_init(&hash);
    uint8_t chunk[16384];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, file)) > 0) {
        sha256_update(&hash, chunk, n);
    }
    fclose(file);
    sha256_final_hex(&hash, hex);
    return true;
}

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} PathList;

static void path_list_add(PathList *list, const char *path)
{
    if (list->count == list->capacity) {
        list->capacity = list->capacity == 0 ? 256 : list->capacity * 2;
        list->items = realloc(list->items, list->capacity * sizeof *list->items);
    }
    if (list->items == NULL || (list->items[list->count] = strdup(path)) == NULL) {
        fprintf(stderr, "build: out of memory\n");
        exit(1);
    }
    list->count++;
}

static void list_tree(PathList *list, const char *root, const char *relative)
{
    static const char *const SKIPPED_AT_TOP[] = { ".git", "deps", "out", "nob" };
    char directory[PATH_MAX_LEN];
    snprintf(directory, sizeof directory, "%s/%s", root, relative);
    DIR *dir = opendir(directory);
    struct dirent *entry;
    while (dir != NULL && (entry = readdir(dir)) != NULL) {
        const char *name = entry->d_name;
        bool skipped = strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, ".DS_Store") == 0;
        for (size_t i = 0; relative[0] == '\0' && i < sizeof SKIPPED_AT_TOP / sizeof *SKIPPED_AT_TOP; i++) {
            skipped = skipped || strcmp(name, SKIPPED_AT_TOP[i]) == 0;
        }
        if (skipped) {
            continue;
        }
        char child[PATH_MAX_LEN];
        snprintf(child, sizeof child, "%s%s%s", relative, relative[0] == '\0' ? "" : "/", name);
        char path[PATH_MAX_LEN];
        snprintf(path, sizeof path, "%s/%s", root, child);
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            list_tree(list, root, child);
        } else if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            path_list_add(list, child);
        }
    }
    if (dir != NULL) {
        closedir(dir);
    }
}

static int compare_paths(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

// tree_hash stores the deps.lock hash of root; a missing root hashes as an empty one.
static void tree_hash(const char *root, char out[LOCK_HASH_LEN])
{
    PathList files = { 0 };
    list_tree(&files, root, "");
    qsort(files.items, files.count, sizeof *files.items, compare_paths);
    Sha256 hash;
    sha256_init(&hash);
    for (size_t i = 0; i < files.count; i++) {
        char path[PATH_MAX_LEN];
        snprintf(path, sizeof path, "%s/%s", root, files.items[i]);
        char file_hex[SHA256_HEX_LEN + 1] = { 0 };
        hash_file(path, file_hex);
        sha256_update(&hash, files.items[i], strlen(files.items[i]) + 1);
        sha256_update(&hash, file_hex, SHA256_HEX_LEN);
        sha256_update(&hash, "\n", 1);
        free(files.items[i]);
    }
    free(files.items);
    char hex[SHA256_HEX_LEN + 1];
    sha256_final_hex(&hash, hex);
    snprintf(out, LOCK_HASH_LEN, "sha256:%s", hex);
}

typedef struct {
    char name[128];
    char version[128];
    char url[PATH_MAX_LEN];
    char hash[LOCK_HASH_LEN];
} Locked;

// read_lock reads the line of name in the deps.lock at path.
static Locked read_lock(const char *path, const char *name)
{
    FILE *lock = fopen(path, "r");
    char line[2 * PATH_MAX_LEN];
    Locked locked = { 0 };
    while (lock != NULL && fgets(line, sizeof line, lock) != NULL) {
        if (line[0] != '#' && sscanf(line, "%127s %127s %1023s %71s", locked.name, locked.version, locked.url,
                                     locked.hash) == 4 &&
            strcmp(locked.name, name) == 0) {
            fclose(lock);
            return locked;
        }
    }
    if (lock != NULL) {
        fclose(lock);
    }
    fprintf(stderr, "build: %s needs a line for %s: <name> <version> <url> sha256:<hash>\n", path, name);
    exit(1);
}

static void remove_tree(const char *path)
{
    Command command = { 0 };
    command_push(&command, "rm");
    command_push(&command, "-rf");
    command_push(&command, path);
    run_or_die(&command);
}

// only_entry stores the path of the one entry of directory, or fails.
static void only_entry(const char *directory, char *out)
{
    DIR *dir = opendir(directory);
    struct dirent *entry;
    size_t count = 0;
    while (dir != NULL && (entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] != '.') {
            snprintf(out, PATH_MAX_LEN, "%s/%s", directory, entry->d_name);
            count++;
        }
    }
    if (dir != NULL) {
        closedir(dir);
    }
    if (count != 1) {
        fprintf(stderr, "build: the archive must hold one top-level directory\n");
        exit(1);
    }
}

// fetch_dependency makes <parent>/<name> match the line of name in the
// deps.lock at lock, downloading the archive when it does not.
static void fetch_dependency(const char *lock, const char *name, const char *parent)
{
    Locked locked = read_lock(lock, name);
    char directory[PATH_MAX_LEN];
    snprintf(directory, sizeof directory, "%s/%s", parent, name);
    char actual[LOCK_HASH_LEN];
    tree_hash(directory, actual);
    if (strcmp(actual, locked.hash) == 0) {
        return;
    }
    char staging[PATH_MAX_LEN];
    char archive_path[PATH_MAX_LEN];
    snprintf(staging, sizeof staging, "out/fetch/%s", name);
    snprintf(archive_path, sizeof archive_path, "out/fetch/%s.tar.gz", name);
    remove_tree(staging);
    mkdir_p(staging);
    Command download = { 0 };
    command_push(&download, "curl");
    command_push(&download, "-fsSL");
    command_push(&download, "-o");
    command_push(&download, archive_path);
    command_push(&download, locked.url);
    if (command_run(&download) != 0) {
        fprintf(stderr, "build: fetching %s needs the network and curl\n", name);
        exit(1);
    }
    Command unpack = { 0 };
    command_push(&unpack, "tar");
    command_push(&unpack, "-xzf");
    command_push(&unpack, archive_path);
    command_push(&unpack, "-C");
    command_push(&unpack, staging);
    run_or_die(&unpack);
    char unpacked[PATH_MAX_LEN];
    only_entry(staging, unpacked);
    tree_hash(unpacked, actual);
    if (strcmp(actual, locked.hash) != 0) {
        fprintf(stderr, "build: %s holds %s,\n%s says %s\n", locked.url, actual, lock, locked.hash);
        exit(1);
    }
    mkdir_p(parent);
    remove_tree(directory);
    if (rename(unpacked, directory) != 0) {
        fprintf(stderr, "build: cannot move %s to %s: %s\n", unpacked, directory, strerror(errno));
        exit(1);
    }
    remove_tree("out/fetch");
}

typedef struct {
    bool release;
    const Target *target;
    char out_dir[PATH_MAX_LEN];
    char obj_dir[PATH_MAX_LEN];
    time_t headers_mtime;
} Build;

// host_compiler is $CC when set, so one checkout can build with clang and gcc.
static const char *host_compiler(void)
{
    const char *compiler = getenv("CC");
    return compiler != NULL && compiler[0] != '\0' ? compiler : "cc";
}

static void push_compiler(Command *command, const Build *build)
{
    if (build->target != NULL) {
        command_push(command, "zig");
        command_push(command, "cc");
        command_push(command, "-target");
        command_push(command, build->target->zig_target);
    } else {
        command_push(command, host_compiler());
    }
}

// Sanitizers need the host's runtime, so cross builds only compile.
static bool sanitized(const Build *build)
{
    return !build->release && build->target == NULL;
}

static void object_path(char *out, const char *obj_dir, const char *source)
{
    char flat[PATH_MAX_LEN];
    snprintf(flat, sizeof flat, "%s", source);
    for (char *p = flat; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '_';
        }
    }
    flat[strlen(flat) - 2] = '\0';
    snprintf(out, PATH_MAX_LEN, "%s/%s.o", obj_dir, flat);
}

// push_compile_command pushes everything but the input and output files.
static void push_compile_command(Command *command, const Build *build)
{
    push_compiler(command, build);
    command_push_many(command, WARNING_FLAGS, sizeof WARNING_FLAGS / sizeof *WARNING_FLAGS);
    if (build->release) {
        command_push_many(command, RELEASE_FLAGS, sizeof RELEASE_FLAGS / sizeof *RELEASE_FLAGS);
    } else if (sanitized(build)) {
        command_push_many(command, DEBUG_FLAGS, sizeof DEBUG_FLAGS / sizeof *DEBUG_FLAGS);
    } else {
        command_push(command, "-g");
    }
    command_push_many(command, INCLUDE_FLAGS, sizeof INCLUDE_FLAGS / sizeof *INCLUDE_FLAGS);
}

static void command_text(const Command *command, char *out, size_t size)
{
    size_t at = 0;
    out[0] = '\0';
    for (size_t i = 0; i < command->count && at < size; i++) {
        int n = snprintf(out + at, size - at, "%s%s", i == 0 ? "" : " ", command->items[i]);
        at += n > 0 ? (size_t)n : 0;
    }
}

static bool file_holds(const char *path, const char *text)
{
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return false;
    }
    size_t len = strlen(text);
    size_t at = 0;
    bool same = true;
    int c;
    while (same && (c = fgetc(file)) != EOF) {
        same = at < len && (char)c == text[at++];
    }
    fclose(file);
    return same && at == len;
}

static void write_text(const char *path, const char *text)
{
    FILE *file = fopen(path, "w");
    if (file == NULL || fputs(text, file) < 0 || fclose(file) != 0) {
        fprintf(stderr, "build: cannot write %s\n", path);
        exit(1);
    }
}

// fingerprint describes what shapes objects besides their sources and headers:
// the compiler's version and the compile command.
static void fingerprint(const Build *build, char *out, size_t size)
{
    Command command = { 0 };
    push_compiler(&command, build);
    command_push(&command, "--version");
    char version_command[FINGERPRINT_LEN];
    command_text(&command, version_command, sizeof version_command);
    char version[FINGERPRINT_LEN / 2] = "";
    FILE *pipe = popen(version_command, "r");
    if (pipe != NULL) {
        version[fread(version, 1, sizeof version - 1, pipe)] = '\0';
        pclose(pipe);
    }
    Command compile_command = { 0 };
    push_compile_command(&compile_command, build);
    char flags[FINGERPRINT_LEN / 4];
    command_text(&compile_command, flags, sizeof flags);
    char lock[FINGERPRINT_LEN / 4] = "";
    FILE *file = fopen("deps.lock", "r");
    if (file != NULL) {
        lock[fread(lock, 1, sizeof lock - 1, file)] = '\0';
        fclose(file);
    }
    snprintf(out, size, "%s%s\n%s", version, flags, lock);
}

// discard_stale_objects removes the objects when the fingerprint changed since they were built.
static void discard_stale_objects(const Build *build)
{
    char current[FINGERPRINT_LEN];
    fingerprint(build, current, sizeof current);
    char path[PATH_MAX_LEN];
    snprintf(path, sizeof path, "%s/fingerprint", build->out_dir);
    if (file_holds(path, current)) {
        return;
    }
    Command command = { 0 };
    command_push(&command, "rm");
    command_push(&command, "-rf");
    command_push(&command, build->obj_dir);
    run_or_die(&command);
    mkdir_p(build->obj_dir);
    write_text(path, current);
}

static void compile(const Build *build, const char *source, const char *object)
{
    if (mtime_of(object) > mtime_of(source) && mtime_of(object) > build->headers_mtime) {
        return;
    }
    Command command = { 0 };
    push_compile_command(&command, build);
    command_push(&command, "-c");
    command_push(&command, source);
    command_push(&command, "-o");
    command_push(&command, object);
    run_or_die(&command);
}

// compile_directory compiles every source in directory but skip into objects.
static void compile_directory(const Build *build, const char *directory, const char *skip, FileList *objects)
{
    FileList sources = { 0 };
    list_files(&sources, directory, ".c");
    for (size_t i = 0; i < sources.count; i++) {
        if (skip != NULL && strcmp(sources.items[i], skip) == 0) {
            continue;
        }
        char *object = objects->items[objects->count++];
        object_path(object, build->obj_dir, sources.items[i]);
        compile(build, sources.items[i], object);
    }
}

static void archive(const Build *build, const FileList *objects, const char *library)
{
    // The member list catches a removed source, which leaves every object older than the archive.
    char members[MAX_FILES * PATH_MAX_LEN];
    size_t at = 0;
    for (size_t i = 0; i < objects->count; i++) {
        at += (size_t)snprintf(members + at, sizeof members - at, "%s\n", objects->items[i]);
    }
    char members_path[PATH_MAX_LEN];
    snprintf(members_path, sizeof members_path, "%s.members", library);
    if (mtime_of(library) > newest_of(objects) && file_holds(members_path, members)) {
        return;
    }
    remove(library);
    Command command = { 0 };
    if (build->target != NULL) {
        command_push(&command, "zig");
    }
    command_push(&command, "ar");
    command_push(&command, "rcs");
    command_push(&command, library);
    for (size_t i = 0; i < objects->count; i++) {
        command_push(&command, objects->items[i]);
    }
    run_or_die(&command);
    write_text(members_path, members);
}

// fetch_dependencies fetches libtui, then the libmc libtui's own deps.lock
// pins: a program links one libmc, the one libtui is built for.
static void fetch_dependencies(void)
{
    fetch_dependency("deps.lock", "libtui", "deps");
    fetch_dependency("deps/libtui/deps.lock", "libmc", "deps/libtui/deps");
}

// build_libmc runs libmc's own build program in LIBMC_DIR, which fetches
// libmc's dependencies and builds its library incrementally: with sanitizers
// for debug builds, and for every target for cross builds.
static void build_libmc(const Build *build, char *libmc)
{
    char root[PATH_MAX_LEN];
    if (getcwd(root, sizeof root) == NULL || chdir(LIBMC_DIR) != 0) {
        fprintf(stderr, "build: cannot enter %s\n", LIBMC_DIR);
        exit(1);
    }
    if (access("nob", X_OK) != 0) {
        Command bootstrap = { 0 };
        command_push(&bootstrap, "cc");
        command_push(&bootstrap, "tools/build.c");
        command_push(&bootstrap, "-o");
        command_push(&bootstrap, "nob");
        run_or_die(&bootstrap);
    }
    Command command = { 0 };
    command_push(&command, "./nob");
    command_push(&command, build->target != NULL ? "cross" : build->release ? "release" : "build");
    run_or_die(&command);
    if (chdir(root) != 0) {
        fprintf(stderr, "build: cannot return to %s\n", root);
        exit(1);
    }
    if (build->target != NULL) {
        snprintf(libmc, PATH_MAX_LEN, "%s/out/%s/release/libmc.a", LIBMC_DIR, build->target->name);
    } else {
        snprintf(libmc, PATH_MAX_LEN, "%s/out/%s/libmc.a", LIBMC_DIR, build->release ? "release" : "debug");
    }
}

// build_libraries builds libmc, archives libtui, and archives the project
// without its main, so the binary and the tests link only the modules they call.
static void build_libraries(const Build *build, char *libmc, char *libtui, char *project)
{
    fetch_dependencies();
    build_libmc(build, libmc);
    mkdir_p(build->obj_dir);
    discard_stale_objects(build);

    FileList libtui_objects = { 0 };
    compile_directory(build, "deps/libtui/src", NULL, &libtui_objects);
    snprintf(libtui, PATH_MAX_LEN, "%s/libtui.a", build->out_dir);
    archive(build, &libtui_objects, libtui);

    FileList project_objects = { 0 };
    for (size_t i = 0; i < sizeof SOURCE_DIRECTORIES / sizeof *SOURCE_DIRECTORIES; i++) {
        compile_directory(build, SOURCE_DIRECTORIES[i], MAIN_SOURCE, &project_objects);
    }
    snprintf(project, PATH_MAX_LEN, "%s/libbprocs.a", build->out_dir);
    archive(build, &project_objects, project);
}

static void link_binary(const Build *build, const FileList *objects, const char *project, const char *libtui,
                        const char *libmc, const char *binary)
{
    if (mtime_of(binary) > newest_of(objects) && mtime_of(binary) > mtime_of(project) &&
        mtime_of(binary) > mtime_of(libtui) && mtime_of(binary) > mtime_of(libmc)) {
        return;
    }
    Command command = { 0 };
    push_compiler(&command, build);
    if (sanitized(build)) {
        command_push(&command, "-fsanitize=address,undefined");
    }
    for (size_t i = 0; i < objects->count; i++) {
        command_push(&command, objects->items[i]);
    }
    command_push(&command, project);
    command_push(&command, libtui);
    command_push(&command, libmc);
    command_push(&command, "-lpthread");
    command_push(&command, "-lm");
    command_push(&command, "-o");
    command_push(&command, binary);
    run_or_die(&command);
}

static void build_program(const Build *build, char *binary)
{
    char libmc[PATH_MAX_LEN];
    char libtui[PATH_MAX_LEN];
    char project[PATH_MAX_LEN];
    build_libraries(build, libmc, libtui, project);
    FileList main_object = { 0 };
    object_path(main_object.items[main_object.count++], build->obj_dir, MAIN_SOURCE);
    compile(build, MAIN_SOURCE, main_object.items[0]);
    snprintf(binary, PATH_MAX_LEN, "%s/bprocs", build->out_dir);
    link_binary(build, &main_object, project, libtui, libmc, binary);
}

// build_and_run_tests runs the tests, passing argument to them when it is not NULL.
static int build_and_run_tests(const Build *build, const char *argument)
{
    char libmc[PATH_MAX_LEN];
    char libtui[PATH_MAX_LEN];
    char project[PATH_MAX_LEN];
    build_libraries(build, libmc, libtui, project);
    Build tests = *build;
    snprintf(tests.obj_dir, sizeof tests.obj_dir, "%s/tests", build->obj_dir);
    mkdir_p(tests.obj_dir);
    FileList test_objects = { 0 };
    compile_directory(&tests, "tests", NULL, &test_objects);
    char binary[PATH_MAX_LEN];
    snprintf(binary, sizeof binary, "%s/tests", build->out_dir);
    link_binary(build, &test_objects, project, libtui, libmc, binary);
    Command run = { 0 };
    command_push(&run, binary);
    if (argument != NULL) {
        command_push(&run, argument);
    }
    return command_run(&run);
}

static void configure(Build *build, bool release, const Target *target)
{
    build->release = release;
    build->target = target;
    build->headers_mtime = newest_header_mtime();
    snprintf(build->out_dir, sizeof build->out_dir, "out/%s%s%s", target != NULL ? target->name : "",
             target != NULL ? "/" : "", release ? "release" : "debug");
    snprintf(build->obj_dir, sizeof build->obj_dir, "%s/obj", build->out_dir);
}

static int run_cross(void)
{
    for (size_t i = 0; i < sizeof TARGETS / sizeof *TARGETS; i++) {
        Build build;
        configure(&build, true, &TARGETS[i]);
        char binary[PATH_MAX_LEN];
        build_program(&build, binary);
        printf("built %s\n", binary);
    }
    return 0;
}

static void rebuild_self_if_needed(char **argv)
{
    const char *source = "tools/build.c";
    if (mtime_of(source) <= mtime_of(argv[0])) {
        return;
    }
    printf("build: rebuilding self\n");
    Command command = { 0 };
    command_push(&command, "cc");
    command_push(&command, source);
    command_push(&command, "-o");
    command_push(&command, argv[0]);
    run_or_die(&command);
    execv(argv[0], argv);
    fprintf(stderr, "build: exec failed: %s\n", strerror(errno));
    exit(1);
}

// installed_paths writes $DESTDIR$PREFIX/bin and the binary's path in it.
// PREFIX defaults to ~/.local; DESTDIR stages the install for packaging.
static void installed_paths(char *bin_dir, char *binary)
{
    const char *destdir = getenv("DESTDIR");
    const char *prefix = getenv("PREFIX");
    char default_prefix[PATH_MAX_LEN];
    if (prefix == NULL || prefix[0] == '\0') {
        const char *home = getenv("HOME");
        if (home == NULL || home[0] == '\0') {
            fprintf(stderr, "build: set PREFIX or HOME to install\n");
            exit(2);
        }
        snprintf(default_prefix, sizeof default_prefix, "%s/.local", home);
        prefix = default_prefix;
    }
    snprintf(bin_dir, PATH_MAX_LEN, "%s%s/bin", destdir != NULL ? destdir : "", prefix);
    snprintf(binary, PATH_MAX_LEN, "%s/bprocs", bin_dir);
}

static int run_install(void)
{
    Build build;
    configure(&build, true, NULL);
    char built[PATH_MAX_LEN];
    build_program(&build, built);
    char bin_dir[PATH_MAX_LEN];
    char installed[PATH_MAX_LEN];
    installed_paths(bin_dir, installed);
    Command make_dir = { 0 };
    command_push(&make_dir, "install");
    command_push(&make_dir, "-d");
    command_push(&make_dir, bin_dir);
    run_or_die(&make_dir);
    Command copy = { 0 };
    command_push(&copy, "install");
    command_push(&copy, "-m");
    command_push(&copy, "755");
    command_push(&copy, built);
    command_push(&copy, installed);
    run_or_die(&copy);
    printf("installed %s\n", installed);
    return 0;
}

static int run_uninstall(void)
{
    char bin_dir[PATH_MAX_LEN];
    char installed[PATH_MAX_LEN];
    installed_paths(bin_dir, installed);
    if (access(installed, F_OK) != 0) {
        printf("nothing installed at %s\n", installed);
        return 0;
    }
    Command command = { 0 };
    command_push(&command, "rm");
    command_push(&command, "-f");
    command_push(&command, installed);
    run_or_die(&command);
    printf("removed %s\n", installed);
    return 0;
}

// run_check fetches the dependencies first, since the checker compares them with deps.lock.
static int run_check(void)
{
    fetch_dependencies();
    const char *home = getenv("HOME");
    char checker[PATH_MAX_LEN];
    snprintf(checker, sizeof checker, "%s/.agents/tools/modern-c/modern-c", home == NULL ? "" : home);
    Command command = { 0 };
    command_push(&command, "ruby");
    command_push(&command, checker);
    command_push(&command, "check");
    command_push(&command, ".");
    return command_run(&command);
}

int main(int argc, char **argv)
{
    rebuild_self_if_needed(argv);
    const char *mode = argc > 1 ? argv[1] : "build";

    if (strcmp(mode, "clean") == 0) {
        Command command = { 0 };
        command_push(&command, "rm");
        command_push(&command, "-rf");
        command_push(&command, "out");
        return command_run(&command);
    }
    if (strcmp(mode, "cross") == 0) {
        return run_cross();
    }
    if (strcmp(mode, "hash") == 0 && argc == 3) {
        char hash[LOCK_HASH_LEN];
        tree_hash(argv[2], hash);
        printf("%s\n", hash);
        return 0;
    }
    if (strcmp(mode, "install") == 0) {
        return run_install();
    }
    if (strcmp(mode, "uninstall") == 0) {
        return run_uninstall();
    }

    Build build;
    configure(&build, strcmp(mode, "release") == 0, NULL);
    if (strcmp(mode, "build") == 0 || strcmp(mode, "release") == 0) {
        char binary[PATH_MAX_LEN];
        build_program(&build, binary);
        printf("built %s\n", binary);
        return 0;
    }
    if (strcmp(mode, "test") == 0) {
        return build_and_run_tests(&build, NULL);
    }
    if (strcmp(mode, "bless") == 0) {
        return build_and_run_tests(&build, "--bless");
    }
    if (strcmp(mode, "check") == 0) {
        int status = run_check();
        return status != 0 ? status : build_and_run_tests(&build, NULL);
    }

    fprintf(stderr, "build: unknown mode '%s'\nmodes: build, release, test, bless, check, cross, install, uninstall, clean, hash DIR\n", mode);
    return 2;
}
