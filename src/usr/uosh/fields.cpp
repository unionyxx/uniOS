#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "uosh.h"

namespace {

struct Builder
{
    UoshFields *fields;
    char *data;
    size_t length;
    size_t capacity;
    bool started;
};

bool reserve(Builder &builder, size_t extra)
{
    if (builder.length + extra + 1 <= builder.capacity)
        return true;
    size_t capacity = builder.capacity ? builder.capacity : 32;
    while (capacity < builder.length + extra + 1)
        capacity *= 2;
    void *memory = realloc(builder.data, capacity);
    if (!memory)
        return false;
    builder.data = static_cast<char *>(memory);
    builder.capacity = capacity;
    return true;
}

bool append_data(Builder &builder, const char *text, size_t length, bool start)
{
    if (start)
        builder.started = true;
    if (!reserve(builder, length))
        return false;
    if (length) {
        if (!builder.data)
            return false;
        memcpy(builder.data + builder.length, text, length);
    }
    builder.length += length;
    builder.data[builder.length] = '\0';
    return true;
}

bool append_char(Builder &builder, char c)
{
    return append_data(builder, &c, 1, true);
}

bool append_quoted(Builder &builder, const char *text)
{
    return append_data(builder, text, strlen(text), true);
}

bool push_field(Builder &builder)
{
    if (!builder.started)
        return true;
    if (!builder.data) {
        builder.data = static_cast<char *>(malloc(1));
        if (!builder.data)
            return false;
        builder.data[0] = '\0';
    }
    UoshFields &fields = *builder.fields;
    if (fields.count == fields.capacity) {
        const size_t capacity = fields.capacity ? fields.capacity * 2 : 8;
        void *memory = realloc((void *)fields.items, capacity * sizeof(char *));
        if (!memory)
            return false;
        fields.items = static_cast<char **>(memory);
        fields.capacity = capacity;
    }
    fields.items[fields.count++] = builder.data;
    builder.data = nullptr;
    builder.length = 0;
    builder.capacity = 0;
    builder.started = false;
    return true;
}

bool ifs_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n';
}

bool append_unquoted(Builder &builder, const char *text)
{
    while (*text) {
        if (ifs_space(*text)) {
            if (!push_field(builder))
                return false;
            text++;
            continue;
        }
        const char *start = text;
        while (*text && !ifs_space(*text))
            text++;
        if (!append_data(builder, start, (size_t)(text - start), true))
            return false;
    }
    return true;
}

size_t parameter_end(const char *raw, size_t start)
{
    size_t i = start + 1;
    if (raw[i] == '{') {
        i++;
        while (raw[i] && raw[i] != '}')
            i++;
        return raw[i] == '}' ? i + 1 : i;
    }
    if (raw[i] == '?' || raw[i] == '#' || raw[i] == '$' || raw[i] == '@' || raw[i] == '*' ||
        isdigit((unsigned char)raw[i]))
        return i + 1;
    while (isalnum((unsigned char)raw[i]) || raw[i] == '_')
        i++;
    return i == start + 1 ? start + 1 : i;
}

bool at_parameter(const char *raw, size_t start)
{
    return raw[start + 1] == '@' || (raw[start + 1] == '{' && raw[start + 2] == '@' && raw[start + 3] == '}');
}

bool expand_atom(Builder &builder, const char *raw, size_t start, size_t end, bool quoted)
{
    const size_t length = end - start;
    char *atom = static_cast<char *>(malloc(length + 1));
    if (!atom)
        return false;
    memcpy(atom, raw + start, length);
    atom[length] = '\0';
    char *value = uosh_expand_word(atom);
    free(atom);
    if (!value)
        return false;
    const bool ok = quoted ? append_quoted(builder, value) : append_unquoted(builder, value);
    free(value);
    return ok;
}

bool append_quoted_at(Builder &builder)
{
    for (int i = 1; i < g_uosh_argc; i++) {
        if (i > 1 && !push_field(builder))
            return false;
        if (!append_quoted(builder, g_uosh_argv[i]))
            return false;
    }
    return true;
}

} // namespace

void uosh_fields_free(UoshFields *fields)
{
    if (!fields)
        return;
    for (size_t i = 0; i < fields->count; i++)
        free(fields->items[i]);
    free((void *)fields->items);
    *fields = {};
}

bool uosh_expand_fields(const char *raw, UoshFields *fields)
{
    *fields = {};
    if (!raw) {
        errno = EINVAL;
        return false;
    }
    if (g_uosh_argc <= 1 && (strcmp(raw, "\"$@\"") == 0 || strcmp(raw, "\"${@}\"") == 0))
        return true;

    Builder builder = {.fields = fields};
    size_t i = 0;
    if (raw[0] == '~' && (raw[1] == '/' || raw[1] == '\0')) {
        char *home = uosh_expand_word("~");
        if (!home || !append_data(builder, home, strlen(home), true)) {
            free(home);
            goto no_memory;
        }
        free(home);
        i = 1;
    }

    while (raw[i]) {
        if (raw[i] == '\'') {
            builder.started = true;
            i++;
            while (raw[i] && raw[i] != '\'') {
                if (!append_char(builder, raw[i++]))
                    goto no_memory;
            }
            if (raw[i] == '\'')
                i++;
            continue;
        }
        if (raw[i] == '"') {
            i++;
            while (raw[i] && raw[i] != '"') {
                if (raw[i] == '\\' && raw[i + 1]) {
                    const char next = raw[i + 1];
                    if (next == '\n') {
                        i += 2;
                        continue;
                    }
                    if (next == '$' || next == '`' || next == '"' || next == '\\')
                        i++;
                    if (!append_char(builder, raw[i++]))
                        goto no_memory;
                    continue;
                }
                if (raw[i] == '$') {
                    if (at_parameter(raw, i)) {
                        if (!append_quoted_at(builder))
                            goto no_memory;
                    } else {
                        const size_t end = parameter_end(raw, i);
                        if (!expand_atom(builder, raw, i, end, true))
                            goto expansion_failed;
                    }
                    i = parameter_end(raw, i);
                    continue;
                }
                if (!append_char(builder, raw[i++]))
                    goto no_memory;
            }
            builder.started = true;
            if (raw[i] == '"')
                i++;
            continue;
        }
        if (raw[i] == '\\' && raw[i + 1]) {
            if (raw[i + 1] != '\n' && !append_char(builder, raw[i + 1]))
                goto no_memory;
            i += 2;
            continue;
        }
        if (raw[i] == '$') {
            const size_t end = parameter_end(raw, i);
            if (!expand_atom(builder, raw, i, end, false))
                goto expansion_failed;
            i = end;
            continue;
        }
        if (!append_char(builder, raw[i++]))
            goto no_memory;
    }
    if (!push_field(builder))
        goto no_memory;
    free(builder.data);
    return true;

no_memory:
    errno = ENOMEM;
expansion_failed:
    free(builder.data);
    uosh_fields_free(fields);
    return false;
}
