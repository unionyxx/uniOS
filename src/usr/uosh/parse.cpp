#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uosh.h"

namespace {

void set_error(char *error, size_t size, const char *message)
{
    if (error && size)
        snprintf(error, size, "%s", message);
}

bool push_token(UoshTokens *tokens, UoshTokenKind kind, const char *start, size_t length, int fd = -1,
                int target_fd = -1, bool append = false)
{
    if (tokens->count == tokens->capacity) {
        const size_t capacity = tokens->capacity ? tokens->capacity * 2 : 32;
        void *memory = realloc(tokens->items, capacity * sizeof(UoshToken));
        if (!memory)
            return false;
        tokens->items = static_cast<UoshToken *>(memory);
        tokens->capacity = capacity;
    }
    UoshToken &token = tokens->items[tokens->count++];
    token.kind = kind;
    token.text = nullptr;
    token.fd = fd;
    token.target_fd = target_fd;
    token.append = append;
    if (start) {
        token.text = static_cast<char *>(malloc(length + 1));
        if (!token.text)
            return false;
        memcpy(token.text, start, length);
        token.text[length] = '\0';
    }
    return true;
}

bool is_operator_start(char c)
{
    return c == ';' || c == '|' || c == '&' || c == '<' || c == '>' || c == '\n';
}

// Parses an I/O redirection at a token boundary. An optional leading digit is
// the source descriptor; >& and <& duplicate a descriptor instead of opening a
// file. uosh intentionally limits descriptors to the three standard streams.
bool lex_redirection(const char **cursor, UoshTokens *tokens, char *error, size_t error_size)
{
    const char *p = *cursor;
    int fd = *p == '<' ? 0 : 1;
    if (isdigit((unsigned char)*p)) {
        fd = *p++ - '0';
    }
    const char operation = *p++;
    bool append = false;
    bool duplicate = false;
    if (operation == '>' && *p == '>') {
        append = true;
        p++;
    } else if (*p == '&') {
        duplicate = true;
        p++;
    }
    if (operation == '<' && append) {
        set_error(error, error_size, "invalid input redirection");
        return false;
    }

    int target_fd = -1;
    if (duplicate) {
        if (!isdigit((unsigned char)*p)) {
            set_error(error, error_size, "descriptor duplication needs a numeric target");
            return false;
        }
        target_fd = *p++ - '0';
        if (isdigit((unsigned char)*p)) {
            set_error(error, error_size, "only standard descriptors 0, 1 and 2 are supported");
            return false;
        }
    }
    if (fd > 2 || target_fd > 2) {
        set_error(error, error_size, "only standard descriptors 0, 1 and 2 are supported");
        return false;
    }
    if (!push_token(tokens, duplicate ? UoshTokenKind::RedirectDup : UoshTokenKind::Redirect, nullptr, 0, fd, target_fd,
                    append)) {
        set_error(error, error_size, "out of memory");
        return false;
    }
    *cursor = p;
    return true;
}

struct Buffer
{
    char *data;
    size_t length;
    size_t capacity;
};

bool buffer_reserve(Buffer &buffer, size_t extra)
{
    if (buffer.length + extra + 1 <= buffer.capacity)
        return true;
    size_t capacity = buffer.capacity ? buffer.capacity : 32;
    while (capacity < buffer.length + extra + 1) {
        if (capacity > SIZE_MAX / 2)
            return false;
        capacity *= 2;
    }
    void *memory = realloc(buffer.data, capacity);
    if (!memory)
        return false;
    buffer.data = static_cast<char *>(memory);
    buffer.capacity = capacity;
    return true;
}

bool buffer_append(Buffer &buffer, const char *text, size_t length)
{
    if (!buffer_reserve(buffer, length))
        return false;
    memcpy(buffer.data + buffer.length, text, length);
    buffer.length += length;
    buffer.data[buffer.length] = '\0';
    return true;
}

bool buffer_char(Buffer &buffer, char c)
{
    return buffer_append(buffer, &c, 1);
}

bool buffer_string(Buffer &buffer, const char *text)
{
    return !text || buffer_append(buffer, text, strlen(text));
}

bool valid_name(const char *name, size_t length)
{
    if (!length || !(isalpha((unsigned char)name[0]) || name[0] == '_'))
        return false;
    for (size_t i = 1; i < length; i++) {
        if (!isalnum((unsigned char)name[i]) && name[i] != '_')
            return false;
    }
    return true;
}

bool append_positional(Buffer &buffer, int index)
{
    if (index >= 0 && index < g_uosh_argc && g_uosh_argv && g_uosh_argv[index])
        return buffer_string(buffer, g_uosh_argv[index]);
    return true;
}

bool append_all_positional(Buffer &buffer)
{
    for (int i = 1; i < g_uosh_argc; i++) {
        if (i > 1 && !buffer_char(buffer, ' '))
            return false;
        if (!append_positional(buffer, i))
            return false;
    }
    return true;
}

bool expand_parameter(Buffer &buffer, const char *raw, size_t *index)
{
    const size_t dollar = *index;
    size_t i = dollar + 1;
    char name[128];
    size_t name_length = 0;
    bool braces = false;
    if (raw[i] == '{') {
        braces = true;
        i++;
        const size_t start = i;
        while (raw[i] && raw[i] != '}' && i - start < sizeof(name))
            i++;
        if (raw[i] != '}' || i == start || i - start >= sizeof(name)) {
            errno = EINVAL;
            return false;
        }
        name_length = i - start;
        memcpy(name, raw + start, name_length);
        name[name_length] = '\0';
        i++;
    } else if (raw[i] == '?' || raw[i] == '#' || raw[i] == '$' || raw[i] == '@' || raw[i] == '*' ||
               isdigit((unsigned char)raw[i])) {
        name[name_length++] = raw[i++];
        name[name_length] = '\0';
    } else {
        const size_t start = i;
        while (isalnum((unsigned char)raw[i]) || raw[i] == '_')
            i++;
        name_length = i - start;
        if (!name_length)
            return buffer_char(buffer, '$');
        memcpy(name, raw + start, name_length);
        name[name_length] = '\0';
    }

    bool appended = true;
    if (strcmp(name, "?") == 0) {
        char status[16];
        snprintf(status, sizeof(status), "%d", g_uosh_last_status);
        appended = buffer_string(buffer, status);
    } else if (strcmp(name, "#") == 0) {
        char count[16];
        snprintf(count, sizeof(count), "%d", g_uosh_argc > 0 ? g_uosh_argc - 1 : 0);
        appended = buffer_string(buffer, count);
    } else if (strcmp(name, "$") == 0) {
        char pid[32];
        snprintf(pid, sizeof(pid), "%d", (int)getpid());
        appended = buffer_string(buffer, pid);
    } else if (strcmp(name, "@") == 0 || strcmp(name, "*") == 0) {
        appended = append_all_positional(buffer);
    } else {
        bool numeric = name_length > 0;
        int index = 0;
        for (size_t n = 0; n < name_length; n++) {
            if (!isdigit((unsigned char)name[n])) {
                numeric = false;
                break;
            }
            index = index * 10 + (name[n] - '0');
        }
        if (numeric) {
            appended = append_positional(buffer, index);
        } else {
            if (!valid_name(name, name_length)) {
                errno = EINVAL;
                return false;
            }
            appended = buffer_string(buffer, getenv(name));
        }
    }
    if (!appended)
        return false;
    *index = i - 1;
    (void)braces;
    (void)dollar;
    return true;
}

} // namespace

void uosh_tokens_free(UoshTokens *tokens)
{
    if (!tokens)
        return;
    for (size_t i = 0; i < tokens->count; i++)
        free(tokens->items[i].text);
    free(tokens->items);
    *tokens = {};
}

bool uosh_lex(const char *input, UoshTokens *out, char *error, size_t error_size)
{
    *out = {};
    if (!input)
        return false;
    const char *p = input;
    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\r') {
            p++;
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n')
                p++;
            continue;
        }
        if (*p == '\n') {
            if (!push_token(out, UoshTokenKind::Newline, nullptr, 0))
                goto no_memory;
            p++;
            continue;
        }
        if (*p == ';') {
            if (!push_token(out, UoshTokenKind::Semicolon, nullptr, 0))
                goto no_memory;
            p++;
            continue;
        }
        if (*p == '|') {
            const UoshTokenKind kind = p[1] == '|' ? UoshTokenKind::OrIf : UoshTokenKind::Pipe;
            if (!push_token(out, kind, nullptr, 0))
                goto no_memory;
            p += kind == UoshTokenKind::OrIf ? 2 : 1;
            continue;
        }
        if (*p == '&') {
            const UoshTokenKind kind = p[1] == '&' ? UoshTokenKind::AndIf : UoshTokenKind::Background;
            if (!push_token(out, kind, nullptr, 0))
                goto no_memory;
            p += kind == UoshTokenKind::AndIf ? 2 : 1;
            continue;
        }
        if (*p == '<' || *p == '>' || (isdigit((unsigned char)*p) && (p[1] == '<' || p[1] == '>'))) {
            if (!lex_redirection(&p, out, error, error_size))
                goto failed;
            continue;
        }

        const char *start = p;
        char quote = '\0';
        while (*p) {
            if (quote == '\'') {
                if (*p == '\'')
                    quote = '\0';
                p++;
                continue;
            }
            if (quote == '"') {
                if (*p == '"') {
                    quote = '\0';
                    p++;
                    continue;
                }
                if (*p == '\\' && p[1]) {
                    p += 2;
                    continue;
                }
                p++;
                continue;
            }
            if (*p == '\'' || *p == '"') {
                quote = *p++;
                continue;
            }
            if (*p == '\\') {
                if (!p[1]) {
                    set_error(error, error_size, "trailing backslash");
                    goto failed;
                }
                p += 2;
                continue;
            }
            if (*p == ' ' || *p == '\t' || *p == '\r' || is_operator_start(*p))
                break;
            p++;
        }
        if (quote) {
            set_error(error, error_size, "unterminated quote");
            goto failed;
        }
        if (!push_token(out, UoshTokenKind::Word, start, (size_t)(p - start)))
            goto no_memory;
    }
    return true;

no_memory:
    set_error(error, error_size, "out of memory");
failed:
    uosh_tokens_free(out);
    return false;
}

bool uosh_token_is(const UoshToken &token, const char *word)
{
    return token.kind == UoshTokenKind::Word && token.text && strcmp(token.text, word) == 0;
}

char *uosh_expand_word(const char *raw)
{
    if (!raw) {
        errno = EINVAL;
        return nullptr;
    }
    Buffer buffer = {};
    errno = 0;
    size_t i = 0;
    char quote = '\0';
    if (raw[0] == '~' && (raw[1] == '/' || raw[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home) {
            if (!buffer_string(buffer, home))
                goto no_memory;
            i = 1;
        }
    }

    for (; raw[i]; i++) {
        const char c = raw[i];
        if (quote == '\'') {
            if (c == '\'')
                quote = '\0';
            else if (!buffer_char(buffer, c))
                goto no_memory;
            continue;
        }
        if (c == '\'' && quote != '"') {
            quote = '\'';
            continue;
        }
        if (c == '"') {
            quote = quote == '"' ? '\0' : '"';
            continue;
        }
        if (c == '\\' && quote != '\'') {
            const char next = raw[++i];
            if (!next) {
                if (!buffer_char(buffer, '\\'))
                    goto no_memory;
                break;
            }
            if (next == '\n')
                continue;
            if (quote == '"' && next != '$' && next != '`' && next != '"' && next != '\\') {
                if (!buffer_char(buffer, '\\'))
                    goto no_memory;
            }
            if (!buffer_char(buffer, next))
                goto no_memory;
            continue;
        }
        if (c == '$' && quote != '\'') {
            if (!expand_parameter(buffer, raw, &i)) {
                if (errno != EINVAL)
                    goto no_memory;
                goto failed;
            }
            continue;
        }
        if (!buffer_char(buffer, c))
            goto no_memory;
    }
    if (!buffer.data) {
        buffer.data = static_cast<char *>(malloc(1));
        if (!buffer.data)
            goto no_memory;
        buffer.data[0] = '\0';
    }
    return buffer.data;

no_memory:
    errno = ENOMEM;
failed:
    free(buffer.data);
    return nullptr;
}
