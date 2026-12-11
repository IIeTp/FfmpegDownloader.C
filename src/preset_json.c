#include "preset_internal.h"
#include "naming.h"

#include <stdlib.h>
#include <string.h>

struct json_parser {
    char *cursor;
    const char *end;
    struct preset_json_node *nodes;
    size_t count;
    size_t capacity;
    bool out_of_memory;
};

static void skip_space(struct json_parser *parser)
{
    while (parser->cursor < parser->end && strchr(" \t\r\n", *parser->cursor) != NULL && *parser->cursor != '\0') {
        ++parser->cursor;
    }
}

static bool consume_char(struct json_parser *parser, char character)
{
    if (parser->cursor == parser->end || *parser->cursor != character) {
        return false;
    }
    ++parser->cursor;
    return true;
}

static bool four_hex(struct json_parser *parser, uint32_t *value)
{
    if ((size_t)(parser->end - parser->cursor) < 4) {
        return false;
    }
    *value = 0;
    for (unsigned int i = 0; i < 4; ++i) {
        unsigned char character = (unsigned char)*parser->cursor++;
        if (character >= '0' && character <= '9') {
            character -= '0';
        } else if (character >= 'a' && character <= 'f') {
            character -= 'a' - 10;
        } else if (character >= 'A' && character <= 'F') {
            character -= 'A' - 10;
        } else {
            return false;
        }
        *value = (*value << 4) | character;
    }
    return true;
}

static bool unicode_escape(struct json_parser *parser, uint32_t *value)
{
    if (!four_hex(parser, value) || *value == 0) {
        return false; /* The public descriptor stores NUL-terminated strings. */
    }
    if (*value >= 0xd800 && *value <= 0xdbff) {
        uint32_t low;
        if (!consume_char(parser, '\\') || !consume_char(parser, 'u') || !four_hex(parser, &low) ||
            low < 0xdc00 || low > 0xdfff) {
            return false;
        }
        *value = 0x10000 + ((*value - 0xd800) << 10) + (low - 0xdc00);
        return true;
    }
    return *value < 0xdc00 || *value > 0xdfff;
}

static char *write_utf8(char *destination, uint32_t value)
{
    if (value >= 0x10000) {
        *destination++ = (char)(0xf0 | (value >> 18));
        *destination++ = (char)(0x80 | ((value >> 12) & 0x3f));
    } else if (value >= 0x800) {
        *destination++ = (char)(0xe0 | (value >> 12));
    }
    if (value >= 0x800) {
        *destination++ = (char)(0x80 | ((value >> 6) & 0x3f));
    } else if (value >= 0x80) {
        *destination++ = (char)(0xc0 | (value >> 6));
    }
    *destination++ = value < 0x80 ? (char)value : (char)(0x80 | (value & 0x3f));
    return destination;
}

static bool json_string(struct json_parser *parser, struct preset_json_node *node)
{
    if (!consume_char(parser, '"')) {
        return false;
    }
    char *start = parser->cursor;
    char *write = start;
    while (parser->cursor < parser->end) {
        const char *read = parser->cursor;
        unsigned char character = (unsigned char)*parser->cursor++;
        if (character == '"') {
            *write = '\0';
            node->type = JSON_STRING;
            node->text = start;
            node->length = (size_t)(write - start);
            return true;
        }
        if (character < 0x20) {
            return false;
        }
        if (character >= 0x80) {
            size_t length = fmd_read_utf8((const uint8_t *)read, (const uint8_t *)parser->end, NULL);
            if (length == 0) {
                return false;
            }
            memmove(write, read, length);
            write += length;
            parser->cursor += length - 1;
            continue;
        }
        if (character != '\\') {
            *write++ = (char)character;
            continue;
        }
        if (parser->cursor == parser->end) {
            return false;
        }
        char escaped = *parser->cursor++;
        switch (escaped) {
        case '"': case '\\': case '/': *write++ = escaped; break;
        case 'b': *write++ = '\b'; break;
        case 'f': *write++ = '\f'; break;
        case 'n': *write++ = '\n'; break;
        case 'r': *write++ = '\r'; break;
        case 't': *write++ = '\t'; break;
        case 'u': {
            uint32_t codepoint;
            if (!unicode_escape(parser, &codepoint)) {
                return false;
            }
            write = write_utf8(write, codepoint);
            break;
        }
        default: return false;
        }
    }
    return false;
}

static bool json_digits(struct json_parser *parser)
{
    const char *start = parser->cursor;
    while (parser->cursor < parser->end && *parser->cursor >= '0' && *parser->cursor <= '9') {
        ++parser->cursor;
    }
    return parser->cursor != start;
}

static bool json_number(struct json_parser *parser, struct preset_json_node *node)
{
    const char *start = parser->cursor;
    (void)consume_char(parser, '-');
    if (!consume_char(parser, '0') && !json_digits(parser)) {
        return false;
    }
    if (consume_char(parser, '.') && !json_digits(parser)) {
        return false;
    }
    if (consume_char(parser, 'e') || consume_char(parser, 'E')) {
        if (!consume_char(parser, '+')) {
            (void)consume_char(parser, '-');
        }
        if (!json_digits(parser)) {
            return false;
        }
    }
    node->type = JSON_NUMBER;
    node->text = start;
    node->length = (size_t)(parser->cursor - start);
    return true;
}

static bool push_node(struct json_parser *parser, size_t *index)
{
    if (parser->count == parser->capacity) {
        size_t capacity = parser->capacity == 0 ? 32 : parser->capacity * 2;
        if (capacity > SIZE_MAX / sizeof(*parser->nodes) || capacity < parser->capacity) {
            parser->out_of_memory = true;
            return false;
        }
        struct preset_json_node *nodes = realloc(parser->nodes, capacity * sizeof(*nodes));
        if (nodes == NULL) {
            parser->out_of_memory = true;
            return false;
        }
        parser->nodes = nodes;
        parser->capacity = capacity;
    }
    *index = parser->count++;
    parser->nodes[*index] = (struct preset_json_node){.span = 1};
    return true;
}

static bool json_value(struct json_parser *parser, unsigned int depth);

static bool json_collection(struct json_parser *parser, size_t index, unsigned int depth, bool object)
{
    if (depth == 64) { /* System.Text.Json's default maximum nesting. */
        return false;
    }
    parser->nodes[index].type = object ? JSON_OBJECT : JSON_ARRAY;
    char close = object ? '}' : ']';
    skip_space(parser);
    if (consume_char(parser, close)) {
        return true;
    }
    do {
        skip_space(parser);
        if (object) {
            size_t key;
            if (!push_node(parser, &key) || !json_string(parser, &parser->nodes[key])) {
                return false;
            }
            skip_space(parser);
            if (!consume_char(parser, ':')) {
                return false;
            }
        }
        if (!json_value(parser, depth + 1)) {
            return false;
        }
        ++parser->nodes[index].count;
        skip_space(parser);
    } while (consume_char(parser, ','));
    parser->nodes[index].span = parser->count - index;
    return consume_char(parser, close);
}

static bool json_literal(struct json_parser *parser, struct preset_json_node *node,
                         const char *text, enum preset_json_type type)
{
    size_t length = strlen(text);
    if ((size_t)(parser->end - parser->cursor) < length || memcmp(parser->cursor, text, length) != 0) {
        return false;
    }
    parser->cursor += length;
    node->type = type;
    return true;
}

static bool json_value(struct json_parser *parser, unsigned int depth)
{
    skip_space(parser);
    size_t index;
    if (parser->cursor == parser->end || !push_node(parser, &index)) {
        return false;
    }
    switch (*parser->cursor) {
    case '{':
        ++parser->cursor;
        return json_collection(parser, index, depth, true);
    case '[':
        ++parser->cursor;
        return json_collection(parser, index, depth, false);
    case '"': return json_string(parser, &parser->nodes[index]);
    case 't': return json_literal(parser, &parser->nodes[index], "true", JSON_TRUE);
    case 'f': return json_literal(parser, &parser->nodes[index], "false", JSON_FALSE);
    case 'n': return json_literal(parser, &parser->nodes[index], "null", JSON_NULL);
    default: return json_number(parser, &parser->nodes[index]);
    }
}

enum fmd_status fmd_preset_read_json(const char *source, size_t length, struct preset_json *document)
{
    if (source == NULL || length == 0 || length > PTRDIFF_MAX) {
        return FMD_INVALID_ARGUMENT;
    }
    char *text = malloc(length + 1);
    if (text == NULL) {
        return FMD_OUT_OF_MEMORY;
    }
    memcpy(text, source, length);
    text[length] = '\0';
    struct json_parser parser = {.cursor = text, .end = text + length};
    bool valid = json_value(&parser, 0);
    skip_space(&parser);
    if (!valid || parser.cursor != parser.end) {
        free(parser.nodes);
        free(text);
        return parser.out_of_memory ? FMD_OUT_OF_MEMORY : FMD_INVALID_ARGUMENT;
    }
    *document = (struct preset_json){parser.nodes, text};
    return FMD_OK;
}

static unsigned char ascii_fold(unsigned char character)
{
    return character >= 'A' && character <= 'Z' ? (unsigned char)(character + ('a' - 'A')) : character;
}

bool fmd_preset_key_equal(const char *left, const char *right)
{
    while ((unsigned char)*left < 0x80 && (unsigned char)*right < 0x80) {
        if (ascii_fold((unsigned char)*left) != ascii_fold((unsigned char)*right)) {
            return false;
        }
        if (*left++ == '\0') {
            return true;
        }
        ++right;
    }
    return fmd_utf8_case_equal(left, right);
}
