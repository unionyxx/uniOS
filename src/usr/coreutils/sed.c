#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"
#include "cu_regex.h"

static const char synopsis[] = "[-En] [-e script] [-f script-file] [script] [file ...]";

typedef enum
{
    ADDRESS_LINE,
    ADDRESS_LAST,
    ADDRESS_REGEX
} AddressType;

typedef struct
{
    AddressType type;
    uint64_t line;
    CuRegex *regex;
} Address;

typedef enum
{
    CMD_PRINT,
    CMD_DELETE,
    CMD_QUIT,
    CMD_SUBSTITUTE,
    CMD_TRANSLATE,
    CMD_APPEND,
    CMD_INSERT,
    CMD_CHANGE,
    CMD_NUMBER,
    CMD_NEXT,
    CMD_HOLD,
    CMD_HOLD_APPEND,
    CMD_GET,
    CMD_GET_APPEND,
    CMD_EXCHANGE,
    CMD_WRITE,
    CMD_READ,
    CMD_GROUP
} CommandType;

typedef struct SedFile SedFile;

typedef struct Command Command;
struct Command
{
    Address first;
    Address second;
    bool has_first;
    bool has_second;
    bool in_range;
    bool negate;
    bool change_done;
    CommandType type;
    Command *children;
    size_t child_count;
    char *text;
    CuRegex *regex;
    char *replacement;
    bool global;
    bool print;
    bool ignore_case;
    size_t occurrence;
    SedFile *write_file;
    char delimiter;
    uint8_t translation[256];
};

typedef struct
{
    Command *items;
    size_t count;
    size_t capacity;
} CommandList;

struct SedFile
{
    char *path;
    int fd;
    CuOut output;
};

typedef struct
{
    CommandList commands;
    SedFile **files;
    size_t file_count;
    size_t file_capacity;
    char *last_pattern;
    bool extended;
    bool no_print;
    bool io_error;
    CuOut output;
    CuBuf hold;
} Program;

typedef struct
{
    const char *position;
    Program *program;
    bool failed;
} Parser;

typedef struct
{
    CuBuf data;
    bool newline;
    bool last;
} Line;

typedef struct Input Input;

static void parser_error(Parser *parser, const char *message)
{
    if (!parser->failed)
        cu_error("%s", message);
    parser->failed = true;
}

static void free_command(Command *command);

static void free_commands(CommandList *list)
{
    for (size_t i = 0; i < list->count; i++)
        free_command(&list->items[i]);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static void free_command(Command *command)
{
    cu_regex_free(command->first.regex);
    cu_regex_free(command->second.regex);
    cu_regex_free(command->regex);
    free(command->text);
    free(command->replacement);
    for (size_t i = 0; i < command->child_count; i++)
        free_command(&command->children[i]);
    free(command->children);
}

static void skip_blanks(Parser *parser)
{
    while (*parser->position == ' ' || *parser->position == '\t')
        parser->position++;
}

static void skip_separators(Parser *parser)
{
    for (;;) {
        skip_blanks(parser);
        if (*parser->position == ';' || *parser->position == '\n') {
            parser->position++;
            continue;
        }
        if (*parser->position == '#') {
            while (*parser->position && *parser->position != '\n')
                parser->position++;
            continue;
        }
        break;
    }
}

static char *component(Parser *parser, char delimiter)
{
    CuBuf result = {0};
    for (;;) {
        const char c = *parser->position;
        if (c == '\0' || c == '\n') {
            parser_error(parser, "unterminated delimited expression");
            free(result.data);
            return NULL;
        }
        parser->position++;
        if (c == delimiter) {
            cu_buf_putc(&result, '\0');
            return (char *)result.data;
        }
        if (c == '\\') {
            const char next = *parser->position;
            if (next == '\0' || next == '\n') {
                parser_error(parser, "trailing backslash in delimited expression");
                free(result.data);
                return NULL;
            }
            cu_buf_putc(&result, '\\');
            cu_buf_putc(&result, (unsigned char)next);
            parser->position++;
        } else {
            cu_buf_putc(&result, (unsigned char)c);
        }
    }
}

static CuRegex *compile_pattern(Parser *parser, const char *pattern, bool ignore_case)
{
    const char *effective = pattern;
    if (*pattern == '\0') {
        if (!parser->program->last_pattern) {
            parser_error(parser, "empty regular expression with no previous expression");
            return NULL;
        }
        effective = parser->program->last_pattern;
    }
    const char *error;
    CuRegex *regex = cu_regex_compile(effective, parser->program->extended, ignore_case, &error);
    if (!regex) {
        parser_error(parser, error);
        return NULL;
    }
    if (*pattern != '\0') {
        char *saved = strdup(pattern);
        if (!saved) {
            cu_error("out of memory");
            exit(1);
        }
        free(parser->program->last_pattern);
        parser->program->last_pattern = saved;
    }
    return regex;
}

static bool parse_address(Parser *parser, Address *address, bool *present)
{
    skip_blanks(parser);
    *present = true;
    memset(address, 0, sizeof(*address));
    if (*parser->position >= '0' && *parser->position <= '9') {
        uint64_t line = 0;
        do {
            const unsigned int digit = (unsigned int)(*parser->position - '0');
            if (line > (UINT64_MAX - digit) / 10) {
                parser_error(parser, "line address is too large");
                return false;
            }
            line = line * 10 + digit;
            parser->position++;
        } while (*parser->position >= '0' && *parser->position <= '9');
        if (line == 0) {
            parser_error(parser, "line addresses start at 1");
            return false;
        }
        address->type = ADDRESS_LINE;
        address->line = line;
        return true;
    }
    if (*parser->position == '$') {
        parser->position++;
        address->type = ADDRESS_LAST;
        return true;
    }
    if (*parser->position == '/') {
        parser->position++;
        char *pattern = component(parser, '/');
        if (!pattern)
            return false;
        address->type = ADDRESS_REGEX;
        address->regex = compile_pattern(parser, pattern, false);
        free(pattern);
        return address->regex != NULL;
    }
    *present = false;
    return true;
}

static bool command_end(const Parser *parser)
{
    return *parser->position == '\0' || *parser->position == ';' || *parser->position == '\n' ||
           *parser->position == '}';
}

static bool require_end(Parser *parser)
{
    skip_blanks(parser);
    if (!command_end(parser)) {
        parser_error(parser, "unexpected text after command");
        return false;
    }
    return true;
}

static char *parse_text(Parser *parser)
{
    if (parser->position[0] == '\\' && parser->position[1] == '\n') {
        parser->position += 2;
    } else {
        skip_blanks(parser);
    }
    CuBuf text = {0};
    while (*parser->position && *parser->position != '\n') {
        if (parser->position[0] == '\\' && parser->position[1] == '\n') {
            parser->position += 2;
            cu_buf_putc(&text, '\n');
            continue;
        }
        cu_buf_putc(&text, (unsigned char)*parser->position++);
    }
    cu_buf_putc(&text, '\0');
    return (char *)text.data;
}

static char *parse_filename(Parser *parser)
{
    skip_blanks(parser);
    const char *start = parser->position;
    while (*parser->position && *parser->position != '\n' && *parser->position != ';' && *parser->position != '}')
        parser->position++;
    const char *end = parser->position;
    while (end > start && (end[-1] == ' ' || end[-1] == '\t'))
        end--;
    if (end == start) {
        parser_error(parser, "missing file name");
        return NULL;
    }
    char *name = cu_alloc((size_t)(end - start) + 1);
    memcpy(name, start, (size_t)(end - start));
    name[end - start] = '\0';
    return name;
}

static SedFile *register_file(Program *program, char *name)
{
    for (size_t i = 0; i < program->file_count; i++) {
        if (strcmp(program->files[i]->path, name) == 0) {
            free(name);
            return program->files[i];
        }
    }
    if (program->file_count == program->file_capacity) {
        const size_t capacity = program->file_capacity ? program->file_capacity * 2 : 4;
        SedFile **grown = realloc(program->files, capacity * sizeof(*program->files));
        if (!grown) {
            cu_error("out of memory");
            exit(1);
        }
        program->files = grown;
        program->file_capacity = capacity;
    }
    SedFile *file = cu_alloc(sizeof(*file));
    memset(file, 0, sizeof(*file));
    file->path = name;
    file->fd = -1;
    program->files[program->file_count++] = file;
    return file;
}

static bool decode_bytes(Parser *parser, const char *encoded, char delimiter, CuBuf *decoded)
{
    for (const char *p = encoded; *p;) {
        unsigned char c = (unsigned char)*p++;
        if (c == '\\') {
            if (*p == '\0') {
                parser_error(parser, "trailing backslash in transliteration");
                return false;
            }
            c = (unsigned char)*p++;
            if (c == 'n')
                c = '\n';
            else if (c == 't')
                c = '\t';
            else if (c == 'r')
                c = '\r';
            else if (c >= '0' && c <= '7') {
                unsigned int value = c - '0';
                unsigned int digits = 1;
                while (digits < 3 && *p >= '0' && *p <= '7') {
                    value = value * 8 + (unsigned int)(*p++ - '0');
                    digits++;
                }
                if (value > 255) {
                    parser_error(parser, "octal escape is larger than one byte");
                    return false;
                }
                c = (unsigned char)value;
            }
        }
        (void)delimiter;
        cu_buf_putc(decoded, c);
    }
    return true;
}

static bool parse_list(Parser *parser, CommandList *list, bool group)
{
    while (!parser->failed) {
        skip_separators(parser);
        if (*parser->position == '\0') {
            if (group)
                parser_error(parser, "unmatched '{'");
            return !parser->failed;
        }
        if (*parser->position == '}') {
            if (!group) {
                parser_error(parser, "unmatched '}'");
                return false;
            }
            parser->position++;
            return true;
        }

        Command command;
        memset(&command, 0, sizeof(command));
        if (!parse_address(parser, &command.first, &command.has_first))
            goto command_failed;
        if (command.has_first) {
            skip_blanks(parser);
            if (*parser->position == ',') {
                parser->position++;
                if (!parse_address(parser, &command.second, &command.has_second))
                    goto command_failed;
                if (!command.has_second) {
                    parser_error(parser, "missing second address");
                    goto command_failed;
                }
            }
        }
        skip_blanks(parser);
        if (*parser->position == '!') {
            command.negate = true;
            parser->position++;
            skip_blanks(parser);
        }

        const char kind = *parser->position++;
        switch (kind) {
            case 'p':
                command.type = CMD_PRINT;
                break;
            case 'd':
                command.type = CMD_DELETE;
                break;
            case 'q':
                command.type = CMD_QUIT;
                break;
            case '=':
                command.type = CMD_NUMBER;
                break;
            case 'n':
                command.type = CMD_NEXT;
                break;
            case 'h':
                command.type = CMD_HOLD;
                break;
            case 'H':
                command.type = CMD_HOLD_APPEND;
                break;
            case 'g':
                command.type = CMD_GET;
                break;
            case 'G':
                command.type = CMD_GET_APPEND;
                break;
            case 'x':
                command.type = CMD_EXCHANGE;
                break;
            case 'a':
                command.type = CMD_APPEND;
                command.text = parse_text(parser);
                break;
            case 'i':
                command.type = CMD_INSERT;
                command.text = parse_text(parser);
                break;
            case 'c':
                command.type = CMD_CHANGE;
                command.text = parse_text(parser);
                break;
            case 'r':
                command.type = CMD_READ;
                command.text = parse_filename(parser);
                if (!command.text)
                    goto command_failed;
                break;
            case 'w': {
                command.type = CMD_WRITE;
                char *name = parse_filename(parser);
                if (!name)
                    goto command_failed;
                command.write_file = register_file(parser->program, name);
                break;
            }
            case 's': {
                command.type = CMD_SUBSTITUTE;
                command.occurrence = 1;
                command.delimiter = *parser->position;
                if (command.delimiter == '\0' || command.delimiter == '\n' || command.delimiter == '\\') {
                    parser_error(parser, "missing substitution delimiter");
                    goto command_failed;
                }
                parser->position++;
                char *pattern = component(parser, command.delimiter);
                if (!pattern)
                    goto command_failed;
                command.replacement = component(parser, command.delimiter);
                if (!command.replacement) {
                    free(pattern);
                    goto command_failed;
                }
                bool number_started = false;
                while (!command_end(parser)) {
                    skip_blanks(parser);
                    if (command_end(parser))
                        break;
                    const char flag = *parser->position++;
                    if (flag == 'g') {
                        command.global = true;
                    } else if (flag == 'p') {
                        command.print = true;
                    } else if (flag == 'i' || flag == 'I') {
                        command.ignore_case = true;
                    } else if (flag >= '0' && flag <= '9') {
                        if (!number_started) {
                            command.occurrence = 0;
                            number_started = true;
                        }
                        const unsigned int digit = (unsigned int)(flag - '0');
                        if (command.occurrence > (SIZE_MAX - digit) / 10) {
                            free(pattern);
                            parser_error(parser, "substitution occurrence is too large");
                            goto command_failed;
                        }
                        command.occurrence = command.occurrence * 10 + digit;
                    } else if (flag == 'w') {
                        char *name = parse_filename(parser);
                        if (!name) {
                            free(pattern);
                            goto command_failed;
                        }
                        command.write_file = register_file(parser->program, name);
                        break;
                    } else {
                        free(pattern);
                        parser_error(parser, "unknown substitution flag");
                        goto command_failed;
                    }
                }
                if (command.occurrence == 0) {
                    free(pattern);
                    parser_error(parser, "substitution occurrence starts at 1");
                    goto command_failed;
                }
                command.regex = compile_pattern(parser, pattern, command.ignore_case);
                free(pattern);
                if (!command.regex)
                    goto command_failed;
                break;
            }
            case 'y': {
                command.type = CMD_TRANSLATE;
                const char delimiter = *parser->position;
                if (delimiter == '\0' || delimiter == '\n' || delimiter == '\\') {
                    parser_error(parser, "missing transliteration delimiter");
                    goto command_failed;
                }
                parser->position++;
                char *from = component(parser, delimiter);
                if (!from)
                    goto command_failed;
                char *to = component(parser, delimiter);
                if (!to) {
                    free(from);
                    goto command_failed;
                }
                CuBuf left = {0}, right = {0};
                const bool decoded =
                    decode_bytes(parser, from, delimiter, &left) && decode_bytes(parser, to, delimiter, &right);
                free(from);
                free(to);
                if (!decoded || left.size == 0 || left.size != right.size) {
                    if (decoded)
                        parser_error(parser, "transliteration strings must have equal nonzero lengths");
                    free(left.data);
                    free(right.data);
                    goto command_failed;
                }
                for (unsigned int c = 0; c < 256; c++)
                    command.translation[c] = (uint8_t)c;
                for (size_t i = 0; i < left.size; i++)
                    command.translation[left.data[i]] = right.data[i];
                free(left.data);
                free(right.data);
                break;
            }
            case '{': {
                command.type = CMD_GROUP;
                CommandList children = {0};
                if (!parse_list(parser, &children, true)) {
                    free_commands(&children);
                    goto command_failed;
                }
                command.children = children.items;
                command.child_count = children.count;
                break;
            }
            case '\0':
                parser_error(parser, "missing command");
                goto command_failed;
            default:
                parser_error(parser, "unsupported sed command");
                goto command_failed;
        }
        if (command.type != CMD_APPEND && command.type != CMD_INSERT && command.type != CMD_CHANGE &&
            command.type != CMD_GROUP && !require_end(parser))
            goto command_failed;
        if (list->count == list->capacity) {
            const size_t capacity = list->capacity ? list->capacity * 2 : 16;
            Command *grown = realloc(list->items, capacity * sizeof(*list->items));
            if (!grown) {
                cu_error("out of memory");
                exit(1);
            }
            list->items = grown;
            list->capacity = capacity;
        }
        list->items[list->count++] = command;
        continue;

    command_failed:
        free_command(&command);
        parser->failed = true;
        free_commands(list);
        return false;
    }
    free_commands(list);
    return false;
}

static bool address_matches(const Address *address, const Line *line, uint64_t number)
{
    if (address->type == ADDRESS_LINE)
        return number == address->line;
    if (address->type == ADDRESS_LAST)
        return line->last;
    return cu_regex_search(address->regex, line->data.data, line->data.size, 0, &(CuRegexMatch){0});
}

static bool selected(Command *command, const Line *line, uint64_t number)
{
    if (!command->has_first)
        return !command->negate;
    bool result;
    if (!command->has_second) {
        result = address_matches(&command->first, line, number);
    } else if (!command->in_range) {
        result = address_matches(&command->first, line, number);
        if (result) {
            command->in_range = true;
            command->change_done = false;
            bool ends = false;
            if (command->second.type == ADDRESS_LINE)
                ends = number >= command->second.line;
            else if (command->second.type == ADDRESS_LAST)
                ends = line->last;
            if (ends)
                command->in_range = false;
        }
    } else {
        result = true;
        if (address_matches(&command->second, line, number))
            command->in_range = false;
    }
    return command->negate ? !result : result;
}

static bool output_line(Program *program, const Line *line)
{
    if (!cu_out_write(&program->output, line->data.data, line->data.size) ||
        (line->newline && !cu_out_putc(&program->output, '\n'))) {
        cu_fail("stdout");
        program->io_error = true;
        return false;
    }
    return true;
}

static bool output_text(Program *program, const char *text)
{
    if (!cu_out_puts(&program->output, text) || !cu_out_putc(&program->output, '\n')) {
        cu_fail("stdout");
        program->io_error = true;
        return false;
    }
    return true;
}

static void copy_buffer(CuBuf *destination, const uint8_t *data, size_t size)
{
    destination->size = 0;
    cu_buf_put(destination, data, size);
}

static void append_replacement(CuBuf *output, const char *replacement, char delimiter, const uint8_t *text,
                               const CuRegexMatch *match)
{
    for (const char *p = replacement; *p;) {
        unsigned char c = (unsigned char)*p++;
        if (c == '&') {
            cu_buf_put(output, text + match->start, match->end - match->start);
            continue;
        }
        if (c != '\\') {
            cu_buf_putc(output, c);
            continue;
        }
        if (*p == '\0') {
            cu_buf_putc(output, '\\');
            break;
        }
        c = (unsigned char)*p++;
        if (c == '&' || c == '\\' || c == (unsigned char)delimiter) {
            cu_buf_putc(output, c);
        } else if (c >= '1' && c <= '9') {
            const size_t group = (size_t)(c - '0');
            if (group <= match->groups) {
                const size_t start = match->offsets[group * 2];
                const size_t end = match->offsets[group * 2 + 1];
                if (start != SIZE_MAX && end != SIZE_MAX)
                    cu_buf_put(output, text + start, end - start);
            }
        } else {
            cu_buf_putc(output, c);
        }
    }
}

static bool substitute(Command *command, Line *line)
{
    CuBuf output = {0};
    size_t cursor = 0;
    size_t search = 0;
    size_t matches = 0;
    bool changed = false;
    const uint8_t *text = line->data.data;
    const size_t length = line->data.size;
    const char delimiter = command->delimiter;

    while (search <= length) {
        CuRegexMatch match;
        if (!cu_regex_search(command->regex, text, length, search, &match))
            break;
        matches++;
        const bool replace = command->global ? matches >= command->occurrence : matches == command->occurrence;
        cu_buf_put(&output, text + cursor, match.start - cursor);
        if (replace) {
            append_replacement(&output, command->replacement, delimiter, text, &match);
            changed = true;
        } else {
            cu_buf_put(&output, text + match.start, match.end - match.start);
        }
        cursor = match.end;
        if (!command->global && changed)
            break;
        if (!command->global && matches >= command->occurrence)
            break;
        if (match.end == match.start) {
            if (match.end == length)
                break;
            search = match.end + 1;
        } else {
            search = match.end;
        }
    }
    cu_buf_put(&output, text + cursor, length - cursor);
    free(line->data.data);
    line->data.data = output.data;
    line->data.size = output.size;
    line->data.capacity = output.capacity;
    return changed;
}

static bool next_line(Input *input, Line *line);

typedef enum
{
    ACTION_NONE,
    ACTION_DELETE,
    ACTION_QUIT,
    ACTION_STOP
} Action;

typedef struct
{
    const char **items;
    size_t count;
    size_t capacity;
    bool *files;
} After;

static bool flush_after(Program *program, After *after);

static void queue_after(After *after, const char *text, bool file)
{
    if (after->count == after->capacity) {
        const size_t capacity = after->capacity ? after->capacity * 2 : 4;
        const char **grown_items = realloc(after->items, capacity * sizeof(*after->items));
        if (!grown_items) {
            cu_error("out of memory");
            exit(1);
        }
        bool *grown_files = realloc(after->files, capacity * sizeof(*after->files));
        if (!grown_files) {
            cu_error("out of memory");
            exit(1);
        }
        after->items = grown_items;
        after->files = grown_files;
        after->capacity = capacity;
    }
    after->items[after->count] = text;
    after->files[after->count] = file;
    after->count++;
}

static Action execute_list(Program *program, Command *commands, size_t count, Line *line, uint64_t *number,
                           After *after, Input *input)
{
    for (size_t i = 0; i < count && !program->io_error; i++) {
        Command *command = &commands[i];
        if (!selected(command, line, *number))
            continue;
        switch (command->type) {
            case CMD_PRINT:
                output_line(program, line);
                break;
            case CMD_DELETE:
                return ACTION_DELETE;
            case CMD_QUIT:
                return ACTION_QUIT;
            case CMD_SUBSTITUTE:
                if (substitute(command, line)) {
                    if (command->print)
                        output_line(program, line);
                    if (command->write_file &&
                        (!cu_out_write(&command->write_file->output, line->data.data, line->data.size) ||
                         (line->newline && !cu_out_putc(&command->write_file->output, '\n')))) {
                        cu_fail(command->write_file->path);
                        program->io_error = true;
                    }
                }
                break;
            case CMD_TRANSLATE:
                for (size_t j = 0; j < line->data.size; j++)
                    line->data.data[j] = command->translation[line->data.data[j]];
                break;
            case CMD_APPEND:
                queue_after(after, command->text, false);
                break;
            case CMD_INSERT:
                output_text(program, command->text);
                break;
            case CMD_CHANGE:
                if (!command->has_second || !command->change_done)
                    output_text(program, command->text);
                if (command->has_second)
                    command->change_done = true;
                return ACTION_DELETE;
            case CMD_NUMBER:
                if (!cu_out_u64(&program->output, *number) || !cu_out_putc(&program->output, '\n')) {
                    cu_fail("stdout");
                    program->io_error = true;
                }
                break;
            case CMD_NEXT:
                if (!program->no_print)
                    output_line(program, line);
                flush_after(program, after);
                free(line->data.data);
                memset(line, 0, sizeof(*line));
                if (!next_line(input, line))
                    return ACTION_STOP;
                break;
            case CMD_HOLD:
                copy_buffer(&program->hold, line->data.data, line->data.size);
                break;
            case CMD_HOLD_APPEND:
                cu_buf_putc(&program->hold, '\n');
                cu_buf_put(&program->hold, line->data.data, line->data.size);
                break;
            case CMD_GET:
                copy_buffer(&line->data, program->hold.data, program->hold.size);
                break;
            case CMD_GET_APPEND:
                cu_buf_putc(&line->data, '\n');
                cu_buf_put(&line->data, program->hold.data, program->hold.size);
                break;
            case CMD_EXCHANGE: {
                const CuBuf swap = line->data;
                line->data = program->hold;
                program->hold = swap;
                break;
            }
            case CMD_WRITE:
                if (!cu_out_write(&command->write_file->output, line->data.data, line->data.size) ||
                    (line->newline && !cu_out_putc(&command->write_file->output, '\n'))) {
                    cu_fail(command->write_file->path);
                    program->io_error = true;
                }
                break;
            case CMD_READ:
                queue_after(after, command->text, true);
                break;
            case CMD_GROUP: {
                const Action action =
                    execute_list(program, command->children, command->child_count, line, number, after, input);
                if (action != ACTION_NONE)
                    return action;
                break;
            }
        }
    }
    return ACTION_NONE;
}

struct Input
{
    char **paths;
    int path_count;
    int path_index;
    int fd;
    bool standard_input;
    bool reader_ready;
    CuLines reader;
    CuBuf pending;
    bool pending_newline;
    bool has_pending;
    uint64_t number;
    bool io_error;
};

static void close_input_file(Input *input)
{
    if (!input->reader_ready)
        return;
    cu_lines_destroy(&input->reader);
    if (!input->standard_input && close(input->fd) != 0) {
        cu_fail("input");
        input->io_error = true;
    }
    input->reader_ready = false;
}

static int read_raw(Input *input, Line *line)
{
    memset(line, 0, sizeof(*line));
    for (;;) {
        if (!input->reader_ready) {
            if (input->path_index == input->path_count)
                return 0;
            const char *path = input->paths[input->path_index++];
            input->standard_input = strcmp(path, "-") == 0;
            input->fd = input->standard_input ? STDIN_FILENO : open(path, O_RDONLY);
            if (input->fd < 0) {
                cu_fail(path);
                input->io_error = true;
                continue;
            }
            cu_lines_init(&input->reader, input->fd);
            input->reader_ready = true;
        }
        const int result = cu_lines_next(&input->reader, &line->data, &line->newline);
        if (result > 0)
            return 1;
        if (result < 0) {
            cu_fail("input");
            input->io_error = true;
        }
        close_input_file(input);
        free(line->data.data);
        memset(&line->data, 0, sizeof(line->data));
    }
}

static bool next_line(Input *input, Line *line)
{
    if (input->has_pending) {
        line->data = input->pending;
        line->newline = input->pending_newline;
        input->pending.data = NULL;
        input->pending.size = input->pending.capacity = 0;
        input->has_pending = false;
    } else if (read_raw(input, line) == 0) {
        return false;
    }
    Line following;
    const int result = read_raw(input, &following);
    if (result > 0) {
        input->pending = following.data;
        input->pending_newline = following.newline;
        input->has_pending = true;
        line->last = false;
    } else {
        line->last = true;
    }
    input->number++;
    return true;
}

static bool flush_after(Program *program, After *after)
{
    for (size_t i = 0; i < after->count && !program->io_error; i++) {
        if (!after->files[i]) {
            output_text(program, after->items[i]);
            continue;
        }
        const int fd = open(after->items[i], O_RDONLY);
        if (fd < 0) {
            cu_fail(after->items[i]);
            program->io_error = true;
            break;
        }
        uint8_t *buffer = cu_alloc(CU_IO_BYTES);
        for (;;) {
            const ssize_t got = read(fd, buffer, CU_IO_BYTES);
            if (got < 0 && errno == EINTR)
                continue;
            if (got < 0) {
                cu_fail(after->items[i]);
                program->io_error = true;
                break;
            }
            if (got == 0)
                break;
            if (!cu_out_write(&program->output, buffer, (size_t)got)) {
                cu_fail("stdout");
                program->io_error = true;
                break;
            }
        }
        free(buffer);
        close(fd);
    }
    after->count = 0;
    return !program->io_error;
}

static bool read_script(const char *path, CuBuf *script)
{
    const bool standard_input = strcmp(path, "-") == 0;
    const int fd = standard_input ? STDIN_FILENO : open(path, O_RDONLY);
    if (fd < 0) {
        cu_fail(path);
        return false;
    }
    uint8_t *buffer = cu_alloc(CU_IO_BYTES);
    bool ok = true;
    for (;;) {
        const ssize_t got = read(fd, buffer, CU_IO_BYTES);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            cu_fail(path);
            ok = false;
            break;
        }
        if (got == 0)
            break;
        cu_buf_put(script, buffer, (size_t)got);
    }
    free(buffer);
    if (!standard_input)
        close(fd);
    cu_buf_putc(script, '\n');
    return ok;
}

COREUTIL_COMMAND(sed)
{
    Program program = {0};
    CuBuf script = {0};
    bool script_given = false;
    int option;
    while ((option = cu_getopt(argc, argv, "Ee:f:n", synopsis)) != -1) {
        if (option == 'E') {
            program.extended = true;
        } else if (option == 'n') {
            program.no_print = true;
        } else if (option == 'e') {
            cu_buf_puts(&script, optarg);
            cu_buf_putc(&script, '\n');
            script_given = true;
        } else if (!read_script(optarg, &script)) {
            free(script.data);
            return 1;
        } else {
            script_given = true;
        }
    }
    if (!script_given) {
        if (optind == argc) {
            free(script.data);
            cu_usage(synopsis);
        }
        cu_buf_puts(&script, argv[optind++]);
        cu_buf_putc(&script, '\n');
    }
    if (memchr(script.data, '\0', script.size) != NULL) {
        cu_error("a script cannot contain a NUL byte");
        free(script.data);
        return 2;
    }
    cu_buf_putc(&script, '\0');
    Parser parser = {(const char *)script.data, &program, false};
    if (!parse_list(&parser, &program.commands, false) || parser.failed) {
        free_commands(&program.commands);
        free(script.data);
        free(program.last_pattern);
        return 2;
    }
    free(script.data);

    cu_out_init(&program.output, STDOUT_FILENO);
    program.hold.data = cu_alloc(1);
    program.hold.capacity = 1;
    for (size_t i = 0; i < program.file_count; i++) {
        SedFile *file = program.files[i];
        file->fd = open(file->path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (file->fd < 0) {
            cu_fail(file->path);
            program.io_error = true;
        } else {
            cu_out_init(&file->output, file->fd);
        }
    }

    Input input = {.paths = optind < argc ? argv + optind : (char *[]){"-"},
                   .path_count = optind < argc ? argc - optind : 1,
                   .fd = -1};
    Line line = {0};
    After after = {0};
    bool quit = false;
    while (!quit && !program.io_error && next_line(&input, &line)) {
        const Action action = execute_list(&program, program.commands.items, program.commands.count, &line,
                                           &input.number, &after, &input);
        if (action == ACTION_DELETE) {
            flush_after(&program, &after);
        } else if (action == ACTION_STOP) {
            quit = true;
        } else if (action == ACTION_QUIT) {
            if (!program.no_print)
                output_line(&program, &line);
            flush_after(&program, &after);
            quit = true;
        } else {
            if (!program.no_print)
                output_line(&program, &line);
            flush_after(&program, &after);
        }
        free(line.data.data);
        memset(&line, 0, sizeof(line));
        after.count = 0;
    }
    free(line.data.data);
    free(input.pending.data);
    close_input_file(&input);
    if (input.io_error)
        program.io_error = true;
    if (!cu_out_flush(&program.output)) {
        cu_fail("stdout");
        program.io_error = true;
    }
    cu_out_destroy(&program.output);
    for (size_t i = 0; i < program.file_count; i++) {
        SedFile *file = program.files[i];
        if (file->fd >= 0) {
            if (!cu_out_flush(&file->output)) {
                cu_fail(file->path);
                program.io_error = true;
            }
            cu_out_destroy(&file->output);
            if (close(file->fd) != 0) {
                cu_fail(file->path);
                program.io_error = true;
            }
        }
        free(file->path);
        free(file);
    }
    free(program.files);
    free(after.items);
    free(after.files);
    free(program.hold.data);
    free(program.last_pattern);
    free_commands(&program.commands);
    return program.io_error ? 1 : 0;
}
