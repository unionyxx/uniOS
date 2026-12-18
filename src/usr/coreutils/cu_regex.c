#include "cu_regex.h"

#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coreutils.h"

typedef enum
{
    NODE_EMPTY,
    NODE_LITERAL,
    NODE_DOT,
    NODE_CLASS,
    NODE_BOL,
    NODE_EOL,
    NODE_CONCAT,
    NODE_ALT,
    NODE_REPEAT,
    NODE_GROUP
} NodeType;

typedef struct Node Node;
struct Node
{
    NodeType type;
    Node *left;
    Node *right;
    size_t group;
    unsigned char literal;
    unsigned char repeat; // '*', '+' or '?'
    uint8_t bits[32];
};

typedef struct
{
    const char *position;
    bool extended;
    bool ignore_case;
    size_t groups;
    const char *error;
} Parser;

struct CuRegex
{
    struct Instruction *code;
    size_t count;
    size_t capacity;
    size_t groups;
    size_t save_slots;
    size_t repeats;
    size_t slots;
    bool ignore_case;
};

typedef enum
{
    OP_LITERAL,
    OP_DOT,
    OP_CLASS,
    OP_BOL,
    OP_EOL,
    OP_SAVE,
    OP_MARK,
    OP_PROGRESS,
    OP_SPLIT,
    OP_JUMP,
    OP_MATCH
} OpCode;

typedef struct Instruction
{
    OpCode op;
    size_t a;
    size_t b;
    unsigned char literal;
    uint8_t bits[32];
} Instruction;

static Node *node(NodeType type, Node *left, Node *right)
{
    Node *result = cu_alloc(sizeof(*result));
    memset(result, 0, sizeof(*result));
    result->type = type;
    result->left = left;
    result->right = right;
    return result;
}

static void free_node(Node *item)
{
    if (!item)
        return;
    free_node(item->left);
    free_node(item->right);
    free(item);
}

static unsigned char fold(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static bool group_close(const Parser *parser)
{
    return parser->extended ? *parser->position == ')' : parser->position[0] == '\\' && parser->position[1] == ')';
}

static bool alternation(const Parser *parser)
{
    return parser->extended ? *parser->position == '|' : parser->position[0] == '\\' && parser->position[1] == '|';
}

static bool quantifier(const Parser *parser, unsigned char *kind, size_t *length)
{
    const unsigned char c = (unsigned char)*parser->position;
    if (c == '*' || (parser->extended && (c == '+' || c == '?'))) {
        *kind = c;
        *length = 1;
        return true;
    }
    if (!parser->extended && c == '\\' && (parser->position[1] == '+' || parser->position[1] == '?')) {
        *kind = (unsigned char)parser->position[1];
        *length = 2;
        return true;
    }
    return false;
}

static void class_add(Node *item, unsigned char c)
{
    item->bits[c / 8] |= (uint8_t)(1u << (c % 8));
}

static bool class_has(const uint8_t bits[32], unsigned char c)
{
    return (bits[c / 8] & (uint8_t)(1u << (c % 8))) != 0;
}

static bool named_class(Node *item, const char *name, size_t length, bool *negated)
{
    *negated = false;
    for (int c = 0; c < 256; c++) {
        bool member;
        if (length == 5 && memcmp(name, "alnum", 5) == 0)
            member = isalnum(c) != 0;
        else if (length == 5 && memcmp(name, "alpha", 5) == 0)
            member = isalpha(c) != 0;
        else if (length == 5 && memcmp(name, "blank", 5) == 0)
            member = c == ' ' || c == '\t';
        else if (length == 5 && memcmp(name, "cntrl", 5) == 0)
            member = iscntrl(c) != 0;
        else if (length == 5 && memcmp(name, "digit", 5) == 0)
            member = c >= '0' && c <= '9';
        else if (length == 5 && memcmp(name, "graph", 5) == 0)
            member = isgraph(c) != 0;
        else if (length == 5 && memcmp(name, "lower", 5) == 0)
            member = c >= 'a' && c <= 'z';
        else if (length == 5 && memcmp(name, "print", 5) == 0)
            member = isprint(c) != 0;
        else if (length == 5 && memcmp(name, "punct", 5) == 0)
            member = ispunct(c) != 0;
        else if (length == 5 && memcmp(name, "space", 5) == 0)
            member = isspace(c) != 0;
        else if (length == 5 && memcmp(name, "upper", 5) == 0)
            member = c >= 'A' && c <= 'Z';
        else if (length == 6 && memcmp(name, "xdigit", 6) == 0)
            member = isxdigit(c) != 0;
        else
            return false;
        if (member)
            class_add(item, (unsigned char)c);
    }
    return true;
}

// Parses one bracket member. A named class is returned separately because it
// cannot be an endpoint of a range.
static bool bracket_member(Parser *parser, Node *item, unsigned char *literal, bool *is_literal, bool negated)
{
    const char *p = parser->position;
    if (p[0] == '[' && p[1] == ':') {
        const char *end = strstr(p + 2, ":]");
        if (!end) {
            parser->error = "unterminated character class";
            return false;
        }
        bool unused;
        if (!named_class(item, p + 2, (size_t)(end - p - 2), &unused)) {
            parser->error = "unknown character class";
            return false;
        }
        parser->position = end + 2;
        *is_literal = false;
        return true;
    }
    if (*p == '\\' && p[1] != '\0')
        p++;
    if (*p == '\0') {
        parser->error = "unterminated bracket expression";
        return false;
    }
    *literal = (unsigned char)*p++;
    parser->position = p;
    *is_literal = true;
    (void)negated;
    return true;
}

static Node *parse_bracket(Parser *parser)
{
    Node *item = node(NODE_CLASS, NULL, NULL);
    parser->position++; // '['
    bool negated = false;
    if (*parser->position == '^') {
        negated = true;
        parser->position++;
    }
    bool first = true;
    bool closed = false;
    while (*parser->position) {
        if (*parser->position == ']' && !first) {
            parser->position++;
            closed = true;
            break;
        }
        first = false;
        unsigned char lo = 0;
        bool literal;
        if (!bracket_member(parser, item, &lo, &literal, negated)) {
            free_node(item);
            return NULL;
        }
        if (!literal)
            continue;
        if (parser->position[0] == '-' && parser->position[1] != ']' && parser->position[1] != '\0') {
            parser->position++;
            unsigned char hi = 0;
            bool endpoint;
            if (!bracket_member(parser, item, &hi, &endpoint, negated)) {
                free_node(item);
                return NULL;
            }
            if (!endpoint || lo > hi) {
                parser->error = "invalid character range";
                free_node(item);
                return NULL;
            }
            for (unsigned int c = lo; c <= hi; c++)
                class_add(item, (unsigned char)c);
        } else {
            class_add(item, lo);
        }
    }
    if (!closed) {
        parser->error = "unterminated bracket expression";
        free_node(item);
        return NULL;
    }
    if (parser->ignore_case) {
        for (unsigned int c = 'A'; c <= 'Z'; c++) {
            if (class_has(item->bits, (unsigned char)c) || class_has(item->bits, (unsigned char)(c + 32))) {
                class_add(item, (unsigned char)c);
                class_add(item, (unsigned char)(c + 32));
            }
        }
    }
    if (negated) {
        for (size_t i = 0; i < sizeof(item->bits); i++)
            item->bits[i] = (uint8_t)~item->bits[i];
        // Sed can edit embedded newlines. Like REG_NEWLINE, a negated bracket
        // expression does not consume one.
        item->bits['\n' / 8] &= (uint8_t)~(1u << ('\n' % 8));
    }
    return item;
}

static Node *parse_alternation(Parser *parser);

static Node *parse_atom(Parser *parser)
{
    const char *p = parser->position;
    if (*p == '\0')
        return NULL;
    if (*p == '[')
        return parse_bracket(parser);
    if (*p == '.' || *p == '^' || *p == '$') {
        parser->position++;
        return node(*p == '.' ? NODE_DOT : (*p == '^' ? NODE_BOL : NODE_EOL), NULL, NULL);
    }
    const bool open = parser->extended ? *p == '(' : p[0] == '\\' && p[1] == '(';
    if (open) {
        parser->position += parser->extended ? 1 : 2;
        const size_t group = ++parser->groups;
        Node *inside = parse_alternation(parser);
        if (!inside)
            return NULL;
        if (!group_close(parser)) {
            parser->error = "unmatched '('";
            free_node(inside);
            return NULL;
        }
        parser->position += parser->extended ? 1 : 2;
        Node *result = node(NODE_GROUP, inside, NULL);
        result->group = group;
        return result;
    }
    if (group_close(parser)) {
        parser->error = "unmatched ')'";
        return NULL;
    }
    if (*p == '\\') {
        p++;
        if (*p >= '1' && *p <= '9') {
            parser->error = "pattern back-references are not supported";
            return NULL;
        }
        if (!parser->extended && *p == '{') {
            parser->error = "interval expressions are not supported";
            return NULL;
        }
        if (*p == '\0') {
            parser->error = "trailing backslash";
            return NULL;
        }
        parser->position = p + 1;
        Node *result = node(NODE_LITERAL, NULL, NULL);
        result->literal = (unsigned char)*p;
        return result;
    }
    if ((parser->extended && *p == '{') || (!parser->extended && *p == '{')) {
        // An unescaped brace is literal in BRE, but introducing an interval in
        // ERE is almost certainly intended and should not silently be literal.
        if (parser->extended) {
            parser->error = "interval expressions are not supported";
            return NULL;
        }
    }
    if ((parser->extended && (*p == '+' || *p == '?' || *p == '*')) || *p == '*') {
        parser->error = "quantifier has no operand";
        return NULL;
    }
    parser->position++;
    Node *result = node(NODE_LITERAL, NULL, NULL);
    result->literal = (unsigned char)*p;
    return result;
}

static Node *parse_repetition(Parser *parser)
{
    Node *item = parse_atom(parser);
    if (!item)
        return NULL;
    unsigned char kind;
    size_t length;
    bool repeated = false;
    while (quantifier(parser, &kind, &length)) {
        if (repeated) {
            parser->error = "multiple quantifiers on one atom";
            free_node(item);
            return NULL;
        }
        parser->position += length;
        item = node(NODE_REPEAT, item, NULL);
        item->repeat = kind;
        repeated = true;
    }
    return item;
}

static Node *parse_sequence(Parser *parser)
{
    Node *sequence = NULL;
    while (*parser->position && !group_close(parser) && !alternation(parser)) {
        Node *next = parse_repetition(parser);
        if (!next) {
            free_node(sequence);
            return NULL;
        }
        sequence = sequence ? node(NODE_CONCAT, sequence, next) : next;
    }
    return sequence ? sequence : node(NODE_EMPTY, NULL, NULL);
}

static Node *parse_alternation(Parser *parser)
{
    Node *left = parse_sequence(parser);
    if (!left)
        return NULL;
    while (alternation(parser)) {
        parser->position += parser->extended ? 1 : 2;
        Node *right = parse_sequence(parser);
        if (!right) {
            free_node(left);
            return NULL;
        }
        left = node(NODE_ALT, left, right);
    }
    return left;
}

static size_t emit(CuRegex *regex, OpCode op)
{
    if (regex->count == regex->capacity) {
        size_t capacity = regex->capacity ? regex->capacity * 2 : 32;
        if (capacity < regex->capacity || capacity > SIZE_MAX / sizeof(*regex->code)) {
            cu_error("regular expression is too large");
            exit(1);
        }
        Instruction *grown = realloc(regex->code, capacity * sizeof(*regex->code));
        if (!grown) {
            cu_error("out of memory");
            exit(1);
        }
        regex->code = grown;
        regex->capacity = capacity;
    }
    const size_t at = regex->count++;
    memset(&regex->code[at], 0, sizeof(regex->code[at]));
    regex->code[at].op = op;
    return at;
}

static void compile_node(CuRegex *regex, const Node *item)
{
    switch (item->type) {
        case NODE_EMPTY:
            return;
        case NODE_LITERAL: {
            const size_t at = emit(regex, OP_LITERAL);
            regex->code[at].literal = item->literal;
            return;
        }
        case NODE_DOT:
            emit(regex, OP_DOT);
            return;
        case NODE_CLASS: {
            const size_t at = emit(regex, OP_CLASS);
            memcpy(regex->code[at].bits, item->bits, sizeof(item->bits));
            return;
        }
        case NODE_BOL:
            emit(regex, OP_BOL);
            return;
        case NODE_EOL:
            emit(regex, OP_EOL);
            return;
        case NODE_CONCAT:
            compile_node(regex, item->left);
            compile_node(regex, item->right);
            return;
        case NODE_ALT: {
            const size_t split = emit(regex, OP_SPLIT);
            regex->code[split].a = regex->count;
            compile_node(regex, item->left);
            const size_t jump = emit(regex, OP_JUMP);
            regex->code[split].b = regex->count;
            compile_node(regex, item->right);
            regex->code[jump].a = regex->count;
            return;
        }
        case NODE_GROUP: {
            const size_t start = emit(regex, OP_SAVE);
            regex->code[start].a = item->group * 2;
            compile_node(regex, item->left);
            const size_t end = emit(regex, OP_SAVE);
            regex->code[end].a = item->group * 2 + 1;
            return;
        }
        case NODE_REPEAT:
            break;
    }

    if (item->repeat == '?') {
        const size_t split = emit(regex, OP_SPLIT);
        regex->code[split].a = regex->count;
        compile_node(regex, item->left);
        regex->code[split].b = regex->count;
        return;
    }

    const size_t mark_slot = regex->save_slots + regex->repeats++;
    if (item->repeat == '*') {
        const size_t split = emit(regex, OP_SPLIT);
        regex->code[split].a = regex->count;
        const size_t mark = emit(regex, OP_MARK);
        regex->code[mark].a = mark_slot;
        compile_node(regex, item->left);
        const size_t progress = emit(regex, OP_PROGRESS);
        regex->code[progress].a = mark_slot;
        regex->code[progress].b = split;
        regex->code[split].b = regex->count;
        return;
    }

    const size_t body = emit(regex, OP_MARK);
    regex->code[body].a = mark_slot;
    compile_node(regex, item->left);
    const size_t split = emit(regex, OP_SPLIT);
    regex->code[split].a = regex->count;
    const size_t progress = emit(regex, OP_PROGRESS);
    regex->code[progress].a = mark_slot;
    regex->code[progress].b = body;
    regex->code[split].b = regex->count;
}

CuRegex *cu_regex_compile(const char *pattern, bool extended, bool ignore_case, const char **error)
{
    Parser parser = {pattern, extended, ignore_case, 0, NULL};
    Node *root = parse_alternation(&parser);
    if (root && *parser.position) {
        parser.error = group_close(&parser) ? "unmatched ')'" : "invalid regular expression";
        free_node(root);
        root = NULL;
    }
    if (!root) {
        if (error)
            *error = parser.error ? parser.error : "invalid regular expression";
        return NULL;
    }

    CuRegex *regex = cu_alloc(sizeof(*regex));
    memset(regex, 0, sizeof(*regex));
    regex->groups = parser.groups;
    regex->save_slots = (parser.groups + 1) * 2;
    regex->ignore_case = ignore_case;
    compile_node(regex, root);
    emit(regex, OP_MATCH);
    regex->slots = regex->save_slots + regex->repeats;
    free_node(root);
    if (error)
        *error = NULL;
    return regex;
}

void cu_regex_free(CuRegex *regex)
{
    if (!regex)
        return;
    free(regex->code);
    free(regex);
}

typedef struct State
{
    size_t pc;
    size_t pos;
    size_t slots[];
} State;

static State *new_state(const CuRegex *regex, size_t pc, size_t pos, const State *copy)
{
    if (regex->slots > (SIZE_MAX - sizeof(State)) / sizeof(size_t)) {
        cu_error("regular expression is too large");
        exit(1);
    }
    State *state = cu_alloc(sizeof(State) + regex->slots * sizeof(size_t));
    state->pc = pc;
    state->pos = pos;
    if (copy) {
        memcpy(state->slots, copy->slots, regex->slots * sizeof(size_t));
    } else {
        for (size_t i = 0; i < regex->slots; i++)
            state->slots[i] = SIZE_MAX;
    }
    return state;
}

static State *match_at(const CuRegex *regex, const uint8_t *text, size_t length, size_t start)
{
    State *current = new_state(regex, 0, start, NULL);
    State **choices = NULL;
    size_t count = 0;
    size_t capacity = 0;

    for (;;) {
        const Instruction *instruction = &regex->code[current->pc];
        bool advance = true;
        switch (instruction->op) {
            case OP_LITERAL:
                advance = current->pos < length &&
                          (regex->ignore_case ? fold(text[current->pos]) == fold(instruction->literal)
                                              : text[current->pos] == instruction->literal);
                if (advance)
                    current->pos++;
                break;
            case OP_DOT:
                advance = current->pos < length && text[current->pos] != '\n';
                if (advance)
                    current->pos++;
                break;
            case OP_CLASS:
                advance = current->pos < length && class_has(instruction->bits, text[current->pos]);
                if (advance)
                    current->pos++;
                break;
            case OP_BOL:
                advance = current->pos == 0;
                break;
            case OP_EOL:
                advance = current->pos == length;
                break;
            case OP_SAVE:
            case OP_MARK:
                current->slots[instruction->a] = current->pos;
                break;
            case OP_PROGRESS:
                advance = current->slots[instruction->a] != current->pos;
                if (advance)
                    current->pc = instruction->b;
                break;
            case OP_SPLIT: {
                if (count == capacity) {
                    const size_t grown_capacity = capacity ? capacity * 2 : 16;
                    State **grown = realloc(choices, grown_capacity * sizeof(*choices));
                    if (!grown) {
                        cu_error("out of memory");
                        exit(1);
                    }
                    choices = grown;
                    capacity = grown_capacity;
                }
                choices[count++] = new_state(regex, instruction->b, current->pos, current);
                current->pc = instruction->a;
                break;
            }
            case OP_JUMP:
                current->pc = instruction->a;
                break;
            case OP_MATCH:
                current->slots[0] = start;
                current->slots[1] = current->pos;
                for (size_t i = 0; i < count; i++)
                    free(choices[i]);
                free(choices);
                return current;
        }
        if (!advance) {
            free(current);
            if (count == 0) {
                free(choices);
                return NULL;
            }
            current = choices[--count];
            continue;
        }
        if (instruction->op != OP_SPLIT && instruction->op != OP_JUMP && instruction->op != OP_PROGRESS &&
            instruction->op != OP_MATCH) {
            current->pc++;
        }
    }
}

bool cu_regex_search(const CuRegex *regex, const void *data, size_t length, size_t from, CuRegexMatch *match)
{
    const uint8_t *text = data;
    if (from > length)
        return false;
    for (size_t start = from;; start++) {
        State *state = match_at(regex, text, length, start);
        if (state) {
            memset(match, 0, sizeof(*match));
            match->start = state->slots[0];
            match->end = state->slots[1];
            match->groups = regex->groups < 9 ? regex->groups : 9;
            const size_t pairs = (match->groups + 1) * 2;
            memcpy(match->offsets, state->slots, pairs * sizeof(size_t));
            free(state);
            return true;
        }
        if (start == length)
            break;
    }
    return false;
}
