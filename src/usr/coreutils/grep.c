#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"
#include "cu_regex.h"

static const char synopsis[] = "[-EFHhLchilnqsvwx] [-e pattern] [-f file] [pattern] [file ...]";

typedef struct
{
    CuRegex *regex;
    char *fixed;
    size_t fixed_length;
} Pattern;

typedef struct
{
    Pattern *items;
    size_t count;
    size_t capacity;
    bool extended;
    bool fixed;
    bool ignore_case;
    bool invert;
    bool count_only;
    bool line_numbers;
    bool show_names;
    bool hide_names;
    bool quiet;
    bool list_matching;
    bool list_nonmatching;
    bool silent_errors;
    bool whole_line;
    bool word;
} Options;

static unsigned char fold(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static bool add_pattern(Options *options, const char *text, size_t length)
{
    if (memchr(text, '\0', length) != NULL) {
        cu_error("a pattern cannot contain a NUL byte");
        return false;
    }
    if (options->count == options->capacity) {
        const size_t capacity = options->capacity ? options->capacity * 2 : 8;
        Pattern *grown = realloc(options->items, capacity * sizeof(*options->items));
        if (!grown) {
            cu_error("out of memory");
            exit(1);
        }
        options->items = grown;
        options->capacity = capacity;
    }
    Pattern *pattern = &options->items[options->count++];
    memset(pattern, 0, sizeof(*pattern));
    if (!options->fixed) {
        char *terminated = cu_alloc(length + 1);
        memcpy(terminated, text, length);
        terminated[length] = '\0';
        const char *wrapped = terminated;
        char *whole = NULL;
        if (options->whole_line) {
            const size_t overhead = options->extended ? 5 : 7;
            whole = cu_alloc(length + overhead + 1);
            if (options->extended) {
                memcpy(whole, "^(", 2);
                memcpy(whole + 2, terminated, length);
                memcpy(whole + 2 + length, ")$", 3);
            } else {
                memcpy(whole, "^\\(", 3);
                memcpy(whole + 3, terminated, length);
                memcpy(whole + 3 + length, "\\)$", 4);
            }
            wrapped = whole;
        }
        const char *error;
        pattern->regex = cu_regex_compile(wrapped, options->extended, options->ignore_case, &error);
        free(whole);
        free(terminated);
        if (!pattern->regex) {
            cu_error("%s", error);
            options->count--;
            return false;
        }
    } else {
        pattern->fixed = cu_alloc(length + 1);
        memcpy(pattern->fixed, text, length);
        pattern->fixed[length] = '\0';
        pattern->fixed_length = length;
    }
    return true;
}

static bool read_pattern_file(Options *options, const char *path)
{
    const bool standard_input = strcmp(path, "-") == 0;
    const int fd = standard_input ? STDIN_FILENO : open(path, O_RDONLY);
    if (fd < 0) {
        cu_fail(path);
        return false;
    }
    CuLines reader;
    cu_lines_init(&reader, fd);
    CuBuf line = {0};
    bool newline;
    bool ok = true;
    int result;
    while ((result = cu_lines_next(&reader, &line, &newline)) > 0) {
        if (!add_pattern(options, (const char *)line.data, line.size)) {
            ok = false;
            break;
        }
    }
    if (result < 0) {
        cu_fail(path);
        ok = false;
    }
    free(line.data);
    cu_lines_destroy(&reader);
    if (!standard_input)
        close(fd);
    return ok;
}

static bool word_byte(unsigned char c)
{
    return c == '_' || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool word_match(const Options *options, const uint8_t *line, size_t length, const CuRegexMatch *match)
{
    if (!options->word)
        return true;
    const bool left = match->start > 0 && word_byte(line[match->start - 1]);
    const bool right = match->end < length && word_byte(line[match->end]);
    return !left && !right;
}

static bool fixed_match(const Options *options, const Pattern *pattern, const uint8_t *line, size_t length,
                        CuRegexMatch *match)
{
    if (options->whole_line && pattern->fixed_length != length)
        return false;
    if (pattern->fixed_length > length)
        return false;
    const size_t last = length - pattern->fixed_length;
    for (size_t start = 0; start <= last; start++) {
        size_t i = 0;
        while (i < pattern->fixed_length) {
            const unsigned char a = options->ignore_case ? fold(line[start + i]) : line[start + i];
            const unsigned char b =
                options->ignore_case ? fold((unsigned char)pattern->fixed[i]) : (unsigned char)pattern->fixed[i];
            if (a != b)
                break;
            i++;
        }
        if (i != pattern->fixed_length)
            continue;
        match->start = start;
        match->end = start + pattern->fixed_length;
        if (word_match(options, line, length, match))
            return true;
    }
    return false;
}

static bool regex_match(const Options *options, const Pattern *pattern, const uint8_t *line, size_t length)
{
    size_t from = 0;
    CuRegexMatch match;
    while (cu_regex_search(pattern->regex, line, length, from, &match)) {
        if (word_match(options, line, length, &match))
            return true;
        if (!options->word || match.start == length)
            return false;
        from = match.start + 1;
    }
    return false;
}

static bool selected_line(const Options *options, const CuBuf *line)
{
    bool matched = false;
    for (size_t i = 0; i < options->count && !matched; i++) {
        const Pattern *pattern = &options->items[i];
        CuRegexMatch match;
        matched = options->fixed ? fixed_match(options, pattern, line->data, line->size, &match)
                                 : regex_match(options, pattern, line->data, line->size);
    }
    return options->invert ? !matched : matched;
}

static const char *display_name(const char *operand)
{
    return strcmp(operand, "-") == 0 ? "(standard input)" : operand;
}

static bool print_prefix(CuOut *out, const Options *options, const char *operand, uint64_t line, bool line_prefix)
{
    if (options->show_names && !options->hide_names) {
        if (!cu_out_puts(out, display_name(operand)) || !cu_out_putc(out, ':'))
            return false;
    }
    if (line_prefix && options->line_numbers) {
        if (!cu_out_u64(out, line) || !cu_out_putc(out, ':'))
            return false;
    }
    return true;
}

static bool grep_file(const Options *options, const char *operand, int fd, uint64_t *selected, bool *listed)
{
    CuLines reader;
    cu_lines_init(&reader, fd);
    CuBuf line = {0};
    CuOut out;
    cu_out_init(&out, STDOUT_FILENO);
    uint64_t line_number = 0;
    bool ok = true;
    bool output_error = false;
    *selected = 0;
    *listed = false;
    int result;
    bool newline;
    while ((result = cu_lines_next(&reader, &line, &newline)) > 0) {
        line_number++;
        if (!selected_line(options, &line))
            continue;
        (*selected)++;
        if (options->quiet)
            break;
        if (options->list_matching) {
            if (!cu_out_puts(&out, display_name(operand)) || !cu_out_putc(&out, '\n')) {
                output_error = true;
                ok = false;
            } else {
                *listed = true;
            }
            break;
        }
        if (options->list_nonmatching)
            break;
        if (options->count_only)
            continue;
        if (!print_prefix(&out, options, operand, line_number, true) || !cu_out_write(&out, line.data, line.size) ||
            (newline && !cu_out_putc(&out, '\n'))) {
            output_error = true;
            ok = false;
            break;
        }
    }
    if (result < 0) {
        if (!options->silent_errors)
            cu_fail(operand);
        ok = false;
    }
    if (ok && options->count_only && !options->quiet) {
        if (!print_prefix(&out, options, operand, 0, false) || !cu_out_u64(&out, *selected) ||
            !cu_out_putc(&out, '\n')) {
            output_error = true;
            ok = false;
        }
    }
    if (ok && options->list_nonmatching && *selected == 0 && !options->quiet) {
        if (!cu_out_puts(&out, display_name(operand)) || !cu_out_putc(&out, '\n')) {
            output_error = true;
            ok = false;
        } else {
            *listed = true;
        }
    }
    if (!cu_out_flush(&out)) {
        output_error = true;
        ok = false;
    }
    if (output_error)
        cu_fail("stdout");
    free(line.data);
    cu_out_destroy(&out);
    cu_lines_destroy(&reader);
    return ok;
}

COREUTIL_COMMAND(grep)
{
    Options options = {0};
    bool source_given = false;
    int option;
    while ((option = cu_getopt(argc, argv, "Ee:Ff:HhicLlnqsvwx", synopsis)) != -1) {
        switch (option) {
            case 'E':
                options.extended = true;
                options.fixed = false;
                break;
            case 'F':
                options.fixed = true;
                break;
            case 'e': {
                // Delay compilation until all mode flags are known.
                source_given = true;
                if (options.count == options.capacity) {
                    const size_t capacity = options.capacity ? options.capacity * 2 : 8;
                    Pattern *grown = realloc(options.items, capacity * sizeof(*options.items));
                    if (!grown) {
                        cu_error("out of memory");
                        return 1;
                    }
                    options.items = grown;
                    options.capacity = capacity;
                }
                Pattern *pattern = &options.items[options.count++];
                memset(pattern, 0, sizeof(*pattern));
                pattern->fixed = optarg;
                pattern->fixed_length = strlen(optarg);
                break;
            }
            case 'f':
                // Pattern files are read below, after option parsing. Mark the
                // operand by storing it as a fixed pattern for now.
                source_given = true;
                if (options.count == options.capacity) {
                    const size_t capacity = options.capacity ? options.capacity * 2 : 8;
                    Pattern *grown = realloc(options.items, capacity * sizeof(*options.items));
                    if (!grown) {
                        cu_error("out of memory");
                        return 1;
                    }
                    options.items = grown;
                    options.capacity = capacity;
                }
                Pattern *pattern = &options.items[options.count++];
                memset(pattern, 0, sizeof(*pattern));
                pattern->fixed = optarg;
                pattern->fixed_length = SIZE_MAX;
                break;
            case 'H':
                options.show_names = true;
                options.hide_names = false;
                break;
            case 'h':
                options.hide_names = true;
                break;
            case 'i':
                options.ignore_case = true;
                break;
            case 'c':
                options.count_only = true;
                break;
            case 'L':
                options.list_nonmatching = true;
                options.list_matching = false;
                break;
            case 'l':
                options.list_matching = true;
                options.list_nonmatching = false;
                break;
            case 'n':
                options.line_numbers = true;
                break;
            case 'q':
                options.quiet = true;
                break;
            case 's':
                options.silent_errors = true;
                break;
            case 'v':
                options.invert = true;
                break;
            case 'w':
                options.word = true;
                break;
            case 'x':
                options.whole_line = true;
                break;
            default:
                break;
        }
    }

    // Preserve pattern order while allowing -e and -f to precede the final
    // -E/-F/-i/-x mode flags. FILE patterns have fixed_length == SIZE_MAX.
    Pattern *sources = options.items;
    const size_t source_count = options.count;
    options.items = NULL;
    options.count = options.capacity = 0;
    for (size_t i = 0; i < source_count; i++) {
        const Pattern *source = &sources[i];
        const bool file = source->fixed_length == SIZE_MAX;
        const bool ok = file ? read_pattern_file(&options, source->fixed)
                             : add_pattern(&options, source->fixed, source->fixed_length);
        if (!ok) {
            free(sources);
            return 2;
        }
    }
    free(sources);
    if (!source_given) {
        if (optind == argc)
            cu_usage(synopsis);
        if (!add_pattern(&options, argv[optind], strlen(argv[optind])))
            return 2;
        optind++;
    }

    const int operands = argc - optind;
    const int inputs = operands > 0 ? operands : 1;
    if (operands > 1 && !options.hide_names)
        options.show_names = true;
    bool any = false;
    bool errors = false;
    for (int i = 0; i < inputs; i++) {
        const char *operand = operands > 0 ? argv[optind + i] : "-";
        const bool standard_input = strcmp(operand, "-") == 0;
        const int fd = standard_input ? STDIN_FILENO : open(operand, O_RDONLY);
        if (fd < 0) {
            if (!options.silent_errors)
                cu_fail(operand);
            errors = true;
            continue;
        }
        uint64_t selected;
        bool listed;
        const bool ok = grep_file(&options, operand, fd, &selected, &listed);
        if (!standard_input)
            close(fd);
        any = any || (options.list_nonmatching ? listed : selected > 0 || listed);
        errors = errors || !ok;
        if (options.quiet && selected > 0)
            return 0;
    }
    for (size_t i = 0; i < options.count; i++) {
        cu_regex_free(options.items[i].regex);
        if (options.fixed)
            free(options.items[i].fixed);
    }
    free(options.items);
    return errors ? 2 : (any ? 0 : 1);
}
