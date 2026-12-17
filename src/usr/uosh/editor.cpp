#include <dir.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <textedit.h>
#include <uapi/event.h>
#include <unistd.h>

#include "uosh.h"

namespace {

constexpr size_t kLineCapacity = 4096;
constexpr size_t kHistoryCapacity = 64;

char g_line[kLineCapacity];
TextEdit g_edit;
char g_history[kHistoryCapacity][kLineCapacity];
size_t g_history_count;
bool g_editor_ready;

void write_all(const char *data, size_t length)
{
    while (length) {
        const ssize_t written = write(1, data, length);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        data += written;
        length -= (size_t)written;
    }
}

void write_text(const char *text)
{
    write_all(text, strlen(text));
}

void prompt_text(char *output, size_t capacity)
{
    const char *user = getenv("USER");
    const char *pwd = getenv("PWD");
    char physical[PATH_MAX];
    if (!pwd || pwd[0] != '/') {
        if (getcwd(physical, sizeof(physical)))
            pwd = physical;
        else
            pwd = "/";
    }
    snprintf(output, capacity, "\x1b[90m%s@unios\x1b[0m \x1b[34m%s\x1b[0m $ ", user && *user ? user : "root", pwd);
}

void redraw_line()
{
    char prompt[512];
    prompt_text(prompt, sizeof(prompt));
    char output[8192];
    int length = snprintf(output, sizeof(output), "\r\x1b[K%s%s", prompt, g_line);
    if (length < 0)
        return;
    if ((size_t)length < sizeof(output) && g_edit.cursor < g_edit.len) {
        const int movement =
            snprintf(output + length, sizeof(output) - (size_t)length, "\x1b[%zuD", g_edit.len - g_edit.cursor);
        if (movement > 0)
            length += movement;
    }
    if ((size_t)length > sizeof(output))
        length = sizeof(output);
    write_all(output, (size_t)length);
}

void set_line(const char *text)
{
    textedit_set(&g_edit, text);
    redraw_line();
}

void insert_text(const char *text)
{
    if (textedit_insert(&g_edit, text, strlen(text)))
        redraw_line();
}

bool starts_with(const char *text, const char *prefix)
{
    while (*prefix) {
        if (*text++ != *prefix++)
            return false;
    }
    return true;
}

struct Match
{
    char text[256];
    bool directory;
};

int add_match(Match *matches, int count, const char *name, bool directory)
{
    if (count >= 48 || strlen(name) >= sizeof(matches[0].text))
        return count;
    for (int i = 0; i < count; i++) {
        if (strcmp(matches[i].text, name) == 0)
            return count;
    }
    snprintf(matches[count].text, sizeof(matches[count].text), "%s", name);
    matches[count].directory = directory;
    return count + 1;
}

int command_matches(const char *prefix, Match *matches)
{
    int count = 0;
    size_t builtin_count;
    const char *const *builtins = uosh_builtin_names(&builtin_count);
    for (size_t i = 0; i < builtin_count; i++) {
        if (starts_with(builtins[i], prefix))
            count = add_match(matches, count, builtins[i], false);
    }

    const char *path = getenv("PATH");
    if (!path)
        path = "/bin:/usr/bin";
    while (*path && count < 48) {
        const char *end = strchr(path, ':');
        const size_t length = end ? (size_t)(end - path) : strlen(path);
        char directory[PATH_MAX];
        if (length)
            snprintf(directory, sizeof(directory), "%.*s", (int)length, path);
        else
            snprintf(directory, sizeof(directory), ".");
        Dir dir;
        if (dir_open(&dir, directory)) {
            while (count < 48 && dir_next(&dir)) {
                if (!starts_with(dir.name, prefix))
                    continue;
                char full[PATH_MAX];
                snprintf(full, sizeof(full), "%s/%s", directory, dir.name);
                struct stat st;
                if (stat(full, &st) == 0 && !S_ISDIR(st.st_mode) && access(full, X_OK) == 0)
                    count = add_match(matches, count, dir.name, false);
            }
            dir_close(&dir);
        }
        if (!end)
            break;
        path = end + 1;
    }
    return count;
}

int file_matches(const char *token, Match *matches)
{
    char directory[PATH_MAX];
    char base[256];
    const char *slash = strrchr(token, '/');
    if (!slash) {
        snprintf(directory, sizeof(directory), ".");
        snprintf(base, sizeof(base), "%s", token);
    } else {
        const size_t length = slash == token ? 1 : (size_t)(slash - token);
        if (length >= sizeof(directory) || strlen(slash + 1) >= sizeof(base))
            return 0;
        memcpy(directory, token, length);
        directory[length] = '\0';
        snprintf(base, sizeof(base), "%s", slash + 1);
    }

    int count = 0;
    Dir dir;
    if (!dir_open(&dir, directory))
        return 0;
    while (count < 48 && dir_next(&dir)) {
        if (!starts_with(dir.name, base))
            continue;
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", directory, dir.name);
        struct stat st;
        if (stat(full, &st) == 0)
            count = add_match(matches, count, dir.name, S_ISDIR(st.st_mode));
    }
    dir_close(&dir);
    return count;
}

bool command_position(size_t token_start)
{
    while (token_start > 0 && (g_line[token_start - 1] == ' ' || g_line[token_start - 1] == '\t'))
        token_start--;
    if (!token_start)
        return true;
    const char previous = g_line[token_start - 1];
    return previous == '|' || previous == ';' || previous == '&' || previous == '\n';
}

int common_prefix(const Match *matches, int count)
{
    if (!count)
        return 0;
    int length = (int)strlen(matches[0].text);
    for (int i = 1; i < count; i++) {
        int n = 0;
        while (n < length && matches[i].text[n] == matches[0].text[n])
            n++;
        length = n;
    }
    return length;
}

void complete_line()
{
    size_t token_start = g_edit.cursor;
    while (token_start > 0 && !strchr(" \t|;&", g_line[token_start - 1]))
        token_start--;
    char token[256];
    size_t length = g_edit.cursor - token_start;
    if (length >= sizeof(token))
        return;
    memcpy(token, g_line + token_start, length);
    token[length] = '\0';

    const bool command = command_position(token_start) && !strchr(token, '/');
    Match matches[48];
    const int count = command ? command_matches(token, matches) : file_matches(token, matches);
    if (!count)
        return;
    const char *slash = command ? nullptr : strrchr(token, '/');
    const int base_length = slash ? (int)strlen(slash + 1) : (int)length;
    if (count == 1) {
        insert_text(matches[0].text + base_length);
        if (matches[0].directory)
            insert_text("/");
        else if (command)
            insert_text(" ");
        return;
    }
    const int prefix = common_prefix(matches, count);
    if (prefix > base_length) {
        char suffix[256];
        const int suffix_length = prefix - base_length;
        memcpy(suffix, matches[0].text + base_length, (size_t)suffix_length);
        suffix[suffix_length] = '\0';
        insert_text(suffix);
        return;
    }

    write_text("\n");
    for (int i = 0; i < count; i++) {
        if (matches[i].directory)
            printf("\x1b[34m%s/\x1b[0m  ", matches[i].text);
        else
            printf("%s  ", matches[i].text);
    }
    write_text("\n");
    redraw_line();
}

} // namespace

void uosh_print_prompt()
{
    char prompt[512];
    prompt_text(prompt, sizeof(prompt));
    write_text(prompt);
}

void uosh_history_add(const char *line)
{
    if (!line || !*line)
        return;
    if (g_history_count && strcmp(g_history[(g_history_count - 1) % kHistoryCapacity], line) == 0)
        return;
    char *destination = g_history[g_history_count % kHistoryCapacity];
    snprintf(destination, kLineCapacity, "%s", line);
    g_history_count++;
}

size_t uosh_history_size()
{
    return g_history_count;
}

const char *uosh_history_at(size_t index)
{
    return index < g_history_count ? g_history[index % kHistoryCapacity] : "";
}

bool uosh_read_interactive(char *buffer, size_t capacity)
{
    if (!g_editor_ready) {
        textedit_init(&g_edit, g_line, sizeof(g_line));
        g_editor_ready = true;
    }
    textedit_set(&g_edit, "");
    size_t history_cursor = g_history_count;

    for (;;) {
        if (g_uosh_sigint_pending) {
            g_uosh_sigint_pending = 0;
            write_text("^C\n");
            buffer[0] = '\0';
            return true;
        }
        char raw;
        const ssize_t got = read(0, &raw, 1);
        if (got == 0) {
            write_text("\n");
            return false;
        }
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        const unsigned char c = (unsigned char)raw;
        if (c == '\n' || c == '\r') {
            write_text("\n");
            break;
        }
        if (c == '\t') {
            complete_line();
            continue;
        }
        if (c == '\b' || c == 127) {
            if (textedit_backspace(&g_edit))
                redraw_line();
            continue;
        }
        if (c == KEY_DELETE) {
            if (textedit_delete(&g_edit))
                redraw_line();
            continue;
        }
        if (c == KEY_CTRL_BACKSPACE) {
            if (textedit_delete_word_back(&g_edit))
                redraw_line();
            continue;
        }
        if (c == KEY_CTRL_DELETE) {
            if (textedit_delete_word_forward(&g_edit))
                redraw_line();
            continue;
        }
        if (c == KEY_LEFT_ARROW) {
            if (g_edit.cursor > 0) {
                textedit_move(&g_edit, -1, false);
                write_text("\x1b[1D");
            }
            continue;
        }
        if (c == KEY_RIGHT_ARROW) {
            if (g_edit.cursor < g_edit.len) {
                textedit_move(&g_edit, 1, false);
                write_text("\x1b[1C");
            }
            continue;
        }
        if (c == KEY_CTRL_LEFT) {
            textedit_move_word(&g_edit, -1, false);
            redraw_line();
            continue;
        }
        if (c == KEY_CTRL_RIGHT) {
            textedit_move_word(&g_edit, 1, false);
            redraw_line();
            continue;
        }
        if (c == KEY_HOME || c == 1 || c == KEY_CTRL_HOME) {
            textedit_move_home(&g_edit, false);
            redraw_line();
            continue;
        }
        if (c == KEY_END || c == 5 || c == KEY_CTRL_END) {
            textedit_move_end(&g_edit, false);
            redraw_line();
            continue;
        }
        if (c == KEY_UP_ARROW) {
            if (g_history_count) {
                const size_t first = g_history_count > kHistoryCapacity ? g_history_count - kHistoryCapacity : 0;
                if (history_cursor > first)
                    history_cursor--;
                set_line(g_history[history_cursor % kHistoryCapacity]);
            }
            continue;
        }
        if (c == KEY_DOWN_ARROW) {
            if (history_cursor + 1 < g_history_count) {
                history_cursor++;
                set_line(g_history[history_cursor % kHistoryCapacity]);
            } else {
                history_cursor = g_history_count;
                set_line("");
            }
            continue;
        }
        if (c == 4) {
            if (!g_edit.len) {
                write_text("\n");
                return false;
            }
            if (textedit_delete(&g_edit))
                redraw_line();
            continue;
        }
        if (c == 11) {
            if (textedit_kill_to_end(&g_edit))
                redraw_line();
            continue;
        }
        if (c == 12) {
            write_text("\x1b[2J\x1b[H");
            redraw_line();
            continue;
        }
        if (c == 21) {
            if (textedit_kill_to_start(&g_edit))
                redraw_line();
            continue;
        }
        if (c == 23) {
            if (textedit_delete_word_back(&g_edit))
                redraw_line();
            continue;
        }
        if (c >= 32 && c <= 126 && g_edit.len + 1 < sizeof(g_line)) {
            if (textedit_insert_char(&g_edit, (char)c))
                redraw_line();
        }
    }

    snprintf(buffer, capacity, "%s", g_line);
    uosh_history_add(buffer);
    return true;
}
