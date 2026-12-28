#include "manifest.h"

#include <stdlib.h>
#include <string.h>

struct hls_text {
    const char *data;
    size_t length;
};

struct hls_attribute {
    struct hls_text value;
    bool quoted;
};

struct hls_range {
    uint64_t length;
    uint64_t offset;
    bool explicit_offset;
};

struct hls_media {
    struct fmd_segment *segments;
    size_t count;
    size_t capacity;
    bool endlist;
    bool has_duration;
    int64_t duration_us;
    int64_t start_ticks;
    size_t sequence;
    size_t next_id;
    size_t previous_media;
    bool media_in_sequence;
    bool new_sequence;
    bool has_fmp4;
    bool has_ts;
    bool has_untimed;
    enum fmd_media_type type;
    struct fmd_request map;
    struct hls_range range;
};

struct hls_variable {
    struct hls_text name;
    struct hls_text value;
    char *owned;
};

struct hls_variables {
    struct hls_variable *values;
    size_t count;
    size_t capacity;
};

struct hls_string {
    char *data;
    size_t length;
    size_t capacity;
};

enum { max_playlist_bytes = 64 * 1024 * 1024, max_playlist_depth = 16 };

static struct hls_text next_line(const char **cursor)
{
    const char *line = *cursor;
    if (line == NULL) {
        return (struct hls_text){0};
    }
    const char *newline = strchr(line, '\n');
    size_t length = newline == NULL ? strlen(line) : (size_t)(newline - line);
    *cursor = newline == NULL ? NULL : newline + 1;
    if (length != 0 && line[length - 1] == '\r') {
        --length;
    }
    return (struct hls_text){line, length};
}

static bool equal_text(struct hls_text left, struct hls_text right)
{
    return left.length == right.length && (left.length == 0 || memcmp(left.data, right.data, left.length) == 0);
}

static bool is_text(struct hls_text text, const char *literal)
{
    return equal_text(text, (struct hls_text){literal, strlen(literal)});
}

static bool read_tag(struct hls_text line, const char *tag, struct hls_text *value)
{
    size_t length = strlen(tag);
    if (line.length < length || memcmp(line.data, tag, length) != 0) {
        return false;
    }
    *value = (struct hls_text){line.data + length, line.length - length};
    return true;
}

static bool digit(char value)
{
    return value >= '0' && value <= '9';
}

static bool read_uint(struct hls_text text, uint64_t *value)
{
    if (text.length == 0) {
        return false;
    }
    uint64_t result = 0;
    for (size_t index = 0; index < text.length; ++index) {
        char ch = text.data[index];
        if (!digit(ch) || result > (UINT64_MAX - (uint64_t)(ch - '0')) / 10) {
            return false;
        }
        result = result * 10 + (uint64_t)(ch - '0');
    }
    *value = result;
    return true;
}

static bool read_duration(struct hls_text text, int64_t *duration_us)
{
    const char *comma = memchr(text.data, ',', text.length);
    if (comma == NULL) {
        return false;
    }
    size_t length = (size_t)(comma - text.data);
    const char *decimal = memchr(text.data, '.', length);
    size_t seconds_length = decimal == NULL ? length : (size_t)(decimal - text.data);
    uint64_t seconds = 0;
    if (!read_uint((struct hls_text){text.data, seconds_length}, &seconds)) {
        return false;
    }

    uint64_t fraction = 0;
    if (decimal != NULL) {
        if (++decimal == comma) {
            return false;
        }
        uint64_t place = 100000;
        for (; decimal != comma; ++decimal) {
            if (!digit(*decimal)) {
                return false;
            }
            fraction += (uint64_t)(*decimal - '0') * place;
            place /= 10;
        }
    }
    if (seconds > ((uint64_t)INT64_MAX - fraction) / 1000000) {
        return false;
    }
    *duration_us = (int64_t)(seconds * 1000000 + fraction);
    return true;
}

static bool read_range(struct hls_text text, struct hls_range *range)
{
    const char *separator = memchr(text.data, '@', text.length);
    size_t length = separator == NULL ? text.length : (size_t)(separator - text.data);
    *range = (struct hls_range){.explicit_offset = separator != NULL};
    return read_uint((struct hls_text){text.data, length}, &range->length) && range->length != 0 &&
        (separator == NULL || read_uint((struct hls_text){separator + 1, text.length - length - 1}, &range->offset));
}

static bool read_attribute(struct hls_text attributes, const char *name, struct hls_attribute *attribute)
{
    *attribute = (struct hls_attribute){0};
    size_t index = 0;
    while (index < attributes.length) {
        size_t key_start = index;
        while (index < attributes.length) {
            char ch = attributes.data[index];
            if (!((ch >= 'A' && ch <= 'Z') || digit(ch) || ch == '-')) {
                break;
            }
            ++index;
        }
        if (index == key_start || index == attributes.length || attributes.data[index] != '=') {
            return false;
        }
        struct hls_text key = {attributes.data + key_start, index - key_start};
        if (++index == attributes.length) {
            return false;
        }

        bool quoted = attributes.data[index] == '"';
        if (quoted) {
            ++index;
        }
        size_t value_start = index;
        char terminator = quoted ? '"' : ',';
        while (index < attributes.length && attributes.data[index] != terminator) {
            char ch = attributes.data[index];
            if (ch == '\r' || (!quoted && (ch == ' ' || ch == '\t' || ch == '"'))) {
                return false;
            }
            ++index;
        }
        struct hls_text value = {attributes.data + value_start, index - value_start};
        if ((!quoted && value.length == 0) || (quoted && index == attributes.length)) {
            return false;
        }
        if (quoted) {
            ++index;
        }
        if (is_text(key, name)) {
            if (attribute->value.data != NULL) {
                return false;
            }
            *attribute = (struct hls_attribute){value, quoted};
        }
        if (index != attributes.length) {
            if (attributes.data[index] != ',' || ++index == attributes.length) {
                return false;
            }
        }
    }
    return true;
}

static char *copy_text(struct hls_text text)
{
    char *copy = malloc(text.length + 1);
    if (copy != NULL) {
        memcpy(copy, text.data, text.length);
        copy[text.length] = '\0';
    }
    return copy;
}

static const struct hls_variable *lookup_variable(const struct hls_variables *variables,
                                                  struct hls_text name)
{
    for (size_t i = 0; variables != NULL && i < variables->count; ++i) {
        if (equal_text(variables->values[i].name, name)) {
            return &variables->values[i];
        }
    }
    return NULL;
}

static void release_variables(struct hls_variables *variables)
{
    for (size_t i = 0; i < variables->count; ++i) {
        free(variables->values[i].owned);
    }
    free(variables->values);
}

static int hex_digit(char byte)
{
    if (digit(byte)) { return byte - '0'; }
    if (byte >= 'A' && byte <= 'F') { return byte - 'A' + 10; }
    if (byte >= 'a' && byte <= 'f') { return byte - 'a' + 10; }
    return -1;
}

static bool decode_query(struct hls_text text, char *destination, size_t *written)
{
    size_t length = 0;
    for (size_t i = 0; i < text.length; ++i) {
        char byte = text.data[i];
        if (byte == '%') {
            if (text.length - i < 3) { return false; }
            int high = hex_digit(text.data[i + 1]);
            int low = hex_digit(text.data[i + 2]);
            if (high < 0 || low < 0) { return false; }
            byte = (char)(high * 16 + low);
            i += 2;
        }
        if (byte == '\0' || byte == '\r' || byte == '\n') { return false; }
        destination[length++] = byte;
    }
    for (size_t i = 0; i < length;) {
        unsigned char first = (unsigned char)destination[i++];
        if (first < 0x80) { continue; }
        if (first < 0xc2 || first > 0xf4) { return false; }
        size_t continuation = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if (continuation > length - i) { return false; }
        unsigned char next = (unsigned char)destination[i];
        if ((first == 0xe0 && next < 0xa0) || (first == 0xed && next >= 0xa0) ||
            (first == 0xf0 && next < 0x90) || (first == 0xf4 && next >= 0x90)) { return false; }
        for (size_t j = 0; j < continuation; ++j) {
            if (((unsigned char)destination[i++] & 0xc0) != 0x80) { return false; }
        }
    }
    destination[length] = '\0';
    *written = length;
    return true;
}

static enum fmd_status query_variable(const char *url, struct hls_variable *variable,
                                      struct fmd_error *error)
{
    const char *query = strchr(url, '?');
    const char *fragment = strchr(url, '#');
    if (query != NULL && fragment != NULL && query > fragment) { query = NULL; }
    while (query != NULL && (*query == '?' || *query == '&')) {
        ++query;
        size_t length = strcspn(query, "&#");
        const char *equals = memchr(query, '=', length);
        size_t key_length = equals == NULL ? length : (size_t)(equals - query);
        char *decoded = malloc(length + 1);
        if (decoded == NULL) {
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not decode HLS query variable");
        }
        size_t written = 0;
        if (!decode_query((struct hls_text){query, key_length}, decoded, &written)) {
            free(decoded);
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS query parameter encoding");
        }
        if (equal_text((struct hls_text){decoded, written}, variable->name)) {
            if (equals == NULL || !decode_query((struct hls_text){equals + 1, length - key_length - 1},
                                               decoded, &written) || written == 0) {
                free(decoded);
                return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS query variable value");
            }
            variable->owned = decoded;
            variable->value = (struct hls_text){decoded, written};
            return FMD_OK;
        }
        free(decoded);
        query += length;
    }
    return fmd_fail(error, FMD_MANIFEST_ERROR, "Requested HLS query parameter is missing");
}

static bool required_attribute(struct hls_text attributes)
{
    bool quoted = false;
    for (size_t i = 0; i < attributes.length; ++i) {
        if (attributes.data[i] == '"') { quoted = !quoted; }
        if (!quoted && (i == 0 || attributes.data[i - 1] == ',') && attributes.length - i >= 4 &&
            memcmp(attributes.data + i, "REQ-", 4) == 0) { return true; }
    }
    return false;
}

static enum fmd_status define_variable(struct hls_text attributes, const char *url,
                                       const struct hls_variables *parent, struct hls_variables *variables,
                                       struct fmd_error *error)
{
    if (required_attribute(attributes)) { return FMD_OK; }
    struct hls_attribute name, value, import, query;
    if (!read_attribute(attributes, "NAME", &name) || !read_attribute(attributes, "VALUE", &value) ||
        !read_attribute(attributes, "IMPORT", &import) || !read_attribute(attributes, "QUERYPARAM", &query)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS variable declaration");
    }
    struct hls_variable variable = {0};
    if (name.quoted && value.quoted && import.value.data == NULL && query.value.data == NULL) {
        variable.name = name.value;
        variable.value = value.value;
    } else if (import.quoted && name.value.data == NULL && value.value.data == NULL && query.value.data == NULL) {
        const struct hls_variable *inherited = lookup_variable(parent, import.value);
        if (inherited == NULL) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Imported HLS variable is missing");
        }
        variable.name = import.value;
        variable.value = inherited->value;
    } else if (query.quoted && name.value.data == NULL && value.value.data == NULL && import.value.data == NULL) {
        variable.name = query.value;
    } else {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS variable declaration");
    }
    if (variable.name.length == 0 || lookup_variable(variables, variable.name) != NULL) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Empty or duplicate HLS variable name");
    }
    for (size_t i = 0; i < variable.name.length; ++i) {
        char ch = variable.name.data[i];
        if (!digit(ch) && !(ch >= 'A' && ch <= 'Z') && !(ch >= 'a' && ch <= 'z') && ch != '-' && ch != '_') {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS variable name");
        }
    }
    if (variables->count == variables->capacity) {
        size_t limit = SIZE_MAX / sizeof(*variables->values);
        if (variables->capacity >= limit / 2) {
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Too many HLS variables");
        }
        size_t capacity = variables->capacity == 0 ? 8 : variables->capacity * 2;
        struct hls_variable *values = realloc(variables->values, capacity * sizeof(*values));
        if (values == NULL) {
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate HLS variable table");
        }
        variables->values = values;
        variables->capacity = capacity;
    }
    if (query.quoted) {
        enum fmd_status status = query_variable(url, &variable, error);
        if (status != FMD_OK) { return status; }
    }
    variables->values[variables->count++] = variable;
    return FMD_OK;
}

static enum fmd_status append_text(struct hls_string *output, struct hls_text text, struct fmd_error *error)
{
    if (text.length > max_playlist_bytes - output->length) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Expanded HLS playlist exceeds its byte limit");
    }
    size_t needed = output->length + text.length + 1;
    if (needed > output->capacity) {
        size_t capacity = output->capacity == 0 ? 4096 : output->capacity * 2;
        if (capacity < needed) { capacity = needed; }
        if (capacity > max_playlist_bytes + 1u) { capacity = max_playlist_bytes + 1u; }
        char *data = realloc(output->data, capacity);
        if (data == NULL) {
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate expanded HLS playlist");
        }
        output->data = data;
        output->capacity = capacity;
    }
    memcpy(output->data + output->length, text.data, text.length);
    output->length += text.length;
    output->data[output->length] = '\0';
    return FMD_OK;
}

static bool has_attribute_list(struct hls_text line)
{
    const char *colon = memchr(line.data, ':', line.length);
    if (colon == NULL) { return false; }
    struct hls_text tag = {line.data, (size_t)(colon - line.data)};
    const char *const known[] = {
        "#EXT-X-KEY", "#EXT-X-MAP", "#EXT-X-DATERANGE", "#EXT-X-MEDIA", "#EXT-X-STREAM-INF",
        "#EXT-X-I-FRAME-STREAM-INF", "#EXT-X-SESSION-DATA", "#EXT-X-SESSION-KEY", "#EXT-X-START",
        "#EXT-X-SERVER-CONTROL", "#EXT-X-PART-INF", "#EXT-X-PART", "#EXT-X-PRELOAD-HINT",
        "#EXT-X-SKIP", "#EXT-X-RENDITION-REPORT", "#EXT-X-CONTENT-STEERING", "#EXT-X-IMAGE-STREAM-INF", "#EXT-X-TILES"
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(*known); ++i) {
        if (is_text(tag, known[i])) { return true; }
    }
    return false;
}

static enum fmd_status expand_line(struct hls_string *output, struct hls_text line,
                                  const struct hls_variables *variables, struct fmd_error *error)
{
    bool uri = line.length != 0 && line.data[0] != '#';
    bool attributes = !uri && has_attribute_list(line);
    bool quoted = false;
    size_t copied = 0;
    for (size_t i = 0; (uri || attributes) && i < line.length; ++i) {
        if (attributes && line.data[i] == '"') { quoted = !quoted; }
        if ((uri || quoted) && line.length - i >= 2 && line.data[i] == '{' && line.data[i + 1] == '$') {
            const char *name = line.data + i + 2;
            const char *end = memchr(name, '}', line.length - i - 2);
            const struct hls_variable *variable = end == NULL ? NULL :
                lookup_variable(variables, (struct hls_text){name, (size_t)(end - name)});
            if (variable == NULL) {
                return fmd_fail(error, FMD_MANIFEST_ERROR, "Undefined or malformed HLS variable reference");
            }
            enum fmd_status status = append_text(output, (struct hls_text){line.data + copied, i - copied}, error);
            if (status == FMD_OK) { status = append_text(output, variable->value, error); }
            if (status != FMD_OK) { return status; }
            i = (size_t)(end - line.data);
            copied = i + 1;
        }
    }
    enum fmd_status status = append_text(output, (struct hls_text){line.data + copied, line.length - copied}, error);
    return status == FMD_OK ? append_text(output, (struct hls_text){"\n", 1}, error) : status;
}

static enum fmd_status resolve_reference(const char *base, struct hls_text reference, char **url,
                                         struct fmd_error *error)
{
    if (reference.length == 0) {
        (void)fmd_fail(error, FMD_MANIFEST_ERROR, "Empty HLS resource URI");
        return FMD_MANIFEST_ERROR;
    }
    for (size_t index = 0; index < reference.length; ++index) {
        unsigned char ch = (unsigned char)reference.data[index];
        if (ch <= ' ' || ch == 127 || (ch == '{' && index > 0 && reference.data[index - 1] == '$')) {
            (void)fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS resource URI");
            return FMD_MANIFEST_ERROR;
        }
    }
    char *relative = copy_text(reference);
    if (relative == NULL) {
        (void)fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate HLS resource URI");
        return FMD_OUT_OF_MEMORY;
    }
    *url = fmd_resolve_url(base, relative);
    free(relative);
    if (*url == NULL) {
        (void)fmd_fail(error, FMD_MANIFEST_ERROR, "Could not resolve HLS resource URI");
        return FMD_MANIFEST_ERROR;
    }
    return FMD_OK;
}

static enum fmd_status fetch_playlist(const struct fmd_manifest_options *options, const char *url,
                                      char **text, char **base, struct fmd_error *error)
{
    const struct fmd_request request = {.url = url};
    size_t length = 0;
    enum fmd_status status = fmd_manifest_fetch(options, &request, text, &length, base, error);
    if (status != FMD_OK) {
        return status;
    }
    const char *cursor = *text;
    if (length > max_playlist_bytes || memchr(*text, '\0', length) != NULL || !is_text(next_line(&cursor), "#EXTM3U")) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS playlist header");
    }
    return FMD_OK;
}

static enum fmd_status expand_playlist(const struct fmd_manifest_options *options, const char *text,
                                      const char *url, const struct hls_variables *parent,
                                      struct hls_variables *variables, struct hls_string *expanded,
                                      struct fmd_error *error)
{
    if (strstr(text, "#EXT-X-DEFINE") == NULL && strstr(text, "{$") == NULL) { return FMD_OK; }
    while (text != NULL) {
        if (options->is_cancelled != NULL && options->is_cancelled(options->cancel_context)) {
            return fmd_fail(error, FMD_CANCELLED, "Cancelled");
        }
        struct hls_text line = next_line(&text);
        struct hls_text attributes;
        enum fmd_status status;
        if (read_tag(line, "#EXT-X-DEFINE:", &attributes)) {
            status = define_variable(attributes, url, parent, variables, error);
        } else if (is_text(line, "#EXT-X-DEFINE")) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS variable declaration");
        } else {
            status = expand_line(expanded, line, variables, error);
        }
        if (status != FMD_OK) { return status; }
    }
    return FMD_OK;
}

static enum fmd_status append_segment(struct hls_media *media, struct fmd_segment segment,
                                       struct fmd_error *error)
{
    if (media->count == media->capacity) {
        size_t limit = SIZE_MAX / sizeof(*media->segments);
        if (media->capacity >= limit) {
            (void)fmd_fail(error, FMD_OUT_OF_MEMORY, "Too many HLS segments");
            return FMD_OUT_OF_MEMORY;
        }
        size_t capacity = media->capacity == 0 ? 16 : media->capacity * 2;
        if (capacity > limit) {
            capacity = limit;
        }
        struct fmd_segment *segments = realloc(media->segments, capacity * sizeof(*segments));
        if (segments == NULL) {
            (void)fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate HLS segments");
            return FMD_OUT_OF_MEMORY;
        }
        media->segments = segments;
        media->capacity = capacity;
    }
    media->segments[media->count++] = segment;
    return FMD_OK;
}

static enum fmd_status add_resource(struct hls_media *media, const char *base, struct hls_text reference,
                                    struct hls_range range, bool initialization, struct fmd_error *error)
{
    char *url = NULL;
    enum fmd_status status = resolve_reference(base, reference, &url, error);
    if (status != FMD_OK) {
        return status;
    }
    if (range.length != 0 && !range.explicit_offset) {
        const struct fmd_segment *previous = media->previous_media == SIZE_MAX ? NULL :
            &media->segments[media->previous_media];
        if (previous == NULL || !previous->request.has_range ||
            strcmp(previous->request.url, url) != 0 ||
            previous->request.range_length > UINT64_MAX - previous->request.range_offset) {
            free(url);
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Implicit HLS byte range needs a preceding range for the same resource");
        }
        range.offset = previous->request.range_offset + previous->request.range_length;
    }
    if (range.length != 0 && range.length - 1 > UINT64_MAX - range.offset) {
        free(url);
        return fmd_fail(error, FMD_MANIFEST_ERROR, "HLS byte range is out of bounds");
    }
    struct fmd_request request = {
        .url = url, .has_range = range.length != 0, .range_offset = range.offset, .range_length = range.length
    };
    if (initialization) {
        if (media->map.url != NULL && strcmp(media->map.url, url) == 0 &&
            media->map.range_offset == range.offset && media->map.range_length == range.length) {
            free(url);
            return FMD_OK;
        }
        media->new_sequence |= media->media_in_sequence;
        free((void *)media->map.url);
        media->map = request;
        return FMD_OK;
    }
    if (media->duration_us > INT64_MAX - media->start_ticks || media->next_id == SIZE_MAX) {
        free(url);
        return fmd_fail(error, FMD_MANIFEST_ERROR, "HLS media timeline is out of bounds");
    }
    if (media->media_in_sequence && (media->new_sequence || media->type == FMD_SUBTITLE)) {
        ++media->sequence;
        media->media_in_sequence = false;
    }
    media->new_sequence = false;
    if (!media->media_in_sequence && media->map.url != NULL) {
        struct fmd_segment map = {
            .request = media->map, .initialization = true, .sequence = media->sequence,
            .start_ticks = media->start_ticks
        };
        map.request.url = copy_text((struct hls_text){media->map.url, strlen(media->map.url)});
        if (map.request.url == NULL) {
            free(url);
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not retain HLS initialization URI");
        }
        status = append_segment(media, map, error);
        if (status != FMD_OK) {
            free((void *)map.request.url);
            free(url);
            return status;
        }
    }

    struct fmd_segment segment = {
        .request = request, .duration_us = media->duration_us, .sequence = media->sequence, .start_ticks = media->start_ticks,
        .duration_ticks = media->duration_us, .segment_id = media->next_id, .has_segment_id = true
    };
    status = append_segment(media, segment, error);
    if (status != FMD_OK) {
        free(url);
    } else {
        media->has_fmp4 |= media->map.url != NULL;
        media->has_ts |= media->map.url == NULL;
        media->has_untimed |= media->duration_us == 0;
        media->media_in_sequence = true;
        media->previous_media = media->count - 1;
        media->start_ticks += media->duration_us;
        ++media->next_id;
    }
    return status;
}

static enum fmd_status media_line(struct hls_media *media, const char *base, struct hls_text line,
                                  struct fmd_error *error)
{
    struct hls_text value;
    if (read_tag(line, "#EXTINF:", &value)) {
        if (media->has_duration || !read_duration(value, &media->duration_us)) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS segment duration");
        }
        media->has_duration = true;
    } else if (read_tag(line, "#EXT-X-BYTERANGE:", &value)) {
        if (media->range.length != 0 || !read_range(value, &media->range)) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS media byte range");
        }
    } else if (read_tag(line, "#EXT-X-MAP:", &value)) {
        struct hls_attribute uri;
        struct hls_attribute range_attribute;
        struct hls_range range = {0};
        if (!read_attribute(value, "URI", &uri) || !uri.quoted ||
            !read_attribute(value, "BYTERANGE", &range_attribute) ||
            (range_attribute.value.data != NULL && (!range_attribute.quoted || !read_range(range_attribute.value, &range)))) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS initialization map");
        }
        return add_resource(media, base, uri.value, range, true, error);
    } else if (read_tag(line, "#EXT-X-MEDIA-SEQUENCE:", &value)) {
        uint64_t number;
        if (media->previous_media != SIZE_MAX || !read_uint(value, &number) || number >= SIZE_MAX) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS media sequence number");
        }
        media->next_id = (size_t)number;
    } else if (read_tag(line, "#EXT-X-KEY:", &value)) {
        struct hls_attribute method;
        if (!read_attribute(value, "METHOD", &method) || method.quoted || method.value.data == NULL) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS encryption method");
        }
        if (!is_text(method.value, "NONE")) {
            return fmd_fail(error, FMD_UNSUPPORTED, "Encrypted HLS is unsupported");
        }
    } else if (is_text(line, "#EXT-X-ENDLIST")) {
        media->endlist = true;
    } else if (is_text(line, "#EXT-X-DISCONTINUITY")) {
        media->new_sequence = true;
    } else if (is_text(line, "#EXT-X-GAP") ||
               is_text(line, "#EXT-X-I-FRAMES-ONLY") || read_tag(line, "#EXT-X-SKIP:", &value)) {
        return fmd_fail(error, FMD_UNSUPPORTED, "HLS playlist requires unsupported segment handling");
    } else if (read_tag(line, "#EXT-X-STREAM-INF:", &value) || read_tag(line, "#EXT-X-MEDIA:", &value)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Expected an HLS media playlist");
    } else if (line.length != 0 && line.data[0] != '#') {
        if (!media->has_duration) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Missing HLS segment duration");
        }
        enum fmd_status status = add_resource(media, base, line, media->range, false, error);
        media->has_duration = false;
        media->range = (struct hls_range){0};
        return status;
    }
    return FMD_OK;
}

static enum fmd_status build_media(struct fmd_manifest *manifest, const char *base, const char *text,
                                   enum fmd_media_type type, size_t *input, struct fmd_error *error)
{
    struct hls_media media = {.previous_media = SIZE_MAX, .type = type};
    enum fmd_status status = FMD_OK;
    const char *cursor = text;
    while (cursor != NULL && status == FMD_OK) {
        status = media_line(&media, base, next_line(&cursor), error);
    }
    free((void *)media.map.url);
    if (status == FMD_OK) {
        if (!media.endlist) {
            status = fmd_fail(error, FMD_UNSUPPORTED, "Only HLS playlists with EXT-X-ENDLIST are supported");
        } else if (media.previous_media == SIZE_MAX || media.has_duration || media.range.length != 0) {
            status = fmd_fail(error, FMD_MANIFEST_ERROR, "HLS playlist has missing media segments");
        } else {
            enum fmd_input_format format = type == FMD_SUBTITLE ? FMD_INPUT_WEBVTT : FMD_INPUT_AUTO;
            if (type != FMD_SUBTITLE && media.has_fmp4 != media.has_ts) {
                format = media.has_fmp4 ? FMD_INPUT_FMP4 : FMD_INPUT_MPEGTS;
            }
            status = fmd_manifest_add_input(manifest, media.segments, media.count, format, input, error);
            if (status == FMD_OK) {
                manifest->inputs[*input].timescale = media.has_untimed ? 0 : 1000000;
                return status;
            }
        }
    }
    fmd_manifest_free_segments(media.segments, media.count);
    return status;
}

static bool is_master(const char *text)
{
    struct hls_text value;
    while (text != NULL) {
        if (read_tag(next_line(&text), "#EXT-X-STREAM-INF:", &value)) {
            return true;
        }
    }
    return false;
}

static enum fmd_status choose_variant(const char *text, size_t chosen, struct hls_text *uri,
                                      struct hls_text *audio_group, struct hls_text *subtitle_group,
                                      struct fmd_error *error)
{
    bool pending = false;
    size_t index = 0;
    struct hls_text attributes = {0};
    while (text != NULL) {
        struct hls_text line = next_line(&text);
        struct hls_text value;
        if (read_tag(line, "#EXT-X-STREAM-INF:", &value)) {
            if (pending) {
                return fmd_fail(error, FMD_MANIFEST_ERROR, "Missing HLS variant URI");
            }
            attributes = value;
            pending = true;
        } else if (read_tag(line, "#EXT-X-SESSION-KEY:", &value)) {
            return fmd_fail(error, FMD_UNSUPPORTED, "Encrypted HLS is unsupported");
        } else if (read_tag(line, "#EXTINF:", &value)) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "HLS master playlist contains media segments");
        } else if (line.length != 0 && line.data[0] != '#') {
            if (!pending) {
                return fmd_fail(error, FMD_MANIFEST_ERROR, "HLS master URI lacks a variant declaration");
            }
            if (index == chosen) {
                struct hls_attribute group;
                if (!read_attribute(attributes, "AUDIO", &group) || (group.value.data != NULL && !group.quoted)) {
                    return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS variant audio group");
                }
                *uri = line;
                *audio_group = group.value;
                if (!read_attribute(attributes, "SUBTITLES", &group) || (group.value.data != NULL && !group.quoted)) {
                    return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS variant subtitle group");
                }
                *subtitle_group = group.value;
            }
            ++index;
            pending = false;
        }
    }
    if (pending || uri->data == NULL) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Requested HLS variant is missing");
    }
    return FMD_OK;
}

static enum fmd_status choose_rendition(const char *text, const char *kind, struct hls_text group,
                                        size_t chosen, struct hls_text *uri, struct fmd_error *error)
{
    size_t index = 0;
    while (text != NULL && group.data != NULL) {
        struct hls_text value;
        if (!read_tag(next_line(&text), "#EXT-X-MEDIA:", &value)) {
            continue;
        }
        struct hls_attribute type;
        struct hls_attribute candidate;
        if (!read_attribute(value, "TYPE", &type) || !read_attribute(value, "GROUP-ID", &candidate)) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS rendition declaration");
        }
        if (type.quoted || !is_text(type.value, kind) || !candidate.quoted || !equal_text(candidate.value, group)) {
            continue;
        }
        if (index++ == chosen) {
            struct hls_attribute selected;
            if (!read_attribute(value, "URI", &selected) || (selected.value.data != NULL && !selected.quoted)) {
                return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS rendition URI");
            }
            *uri = selected.value;
            return FMD_OK;
        }
    }
    return fmd_fail(error, FMD_MANIFEST_ERROR, "Requested HLS rendition is missing");
}

struct hls_selection {
    size_t variant;
    const size_t *audio;
    size_t audio_count;
    const size_t *subtitles;
    size_t subtitle_count;
    bool video;
    bool subtitle_media;
};

struct hls_playlist {
    const struct fmd_manifest_options *options;
    const struct hls_playlist *parent;
    struct hls_variables variables;
    const char *url;
    const char *text;
    size_t depth;
};

struct playlist_fetch {
    const struct fmd_manifest_options *options;
    const char *url;
    char *text, *base;
    struct fmd_error error;
    enum fmd_status status;
    fmd_mutex mutex;
    fmd_condition changed;
    fmd_thread thread;
    struct fmd_thread_call call;
    atomic_bool stop;
    bool done;
};

// Match fmd_cancel_fn.
// cppcheck-suppress constParameterCallback
static bool fetch_stopped(void *opaque)
{
    const struct playlist_fetch *fetch = opaque;
    return atomic_load_explicit(&fetch->stop, memory_order_relaxed);
}

static void fetch_audio(void *opaque)
{
    FMD_SCOPE("manifest.audio");
    struct playlist_fetch *fetch = opaque;
    struct fmd_manifest_options options = *fetch->options;
    options.is_cancelled = fetch_stopped;
    options.cancel_context = fetch;
    fetch->status = fetch_playlist(&options, fetch->url, &fetch->text, &fetch->base, &fetch->error);
    fmd_lock(&fetch->mutex);
    fetch->done = true;
    fmd_notify_one(&fetch->changed);
    fmd_unlock(&fetch->mutex);
}

/* Only the caller invokes application cancellation and mutates the plan.
 * Limit prefetch to one sibling at the root, even for nested masters. */
static bool start_audio(struct playlist_fetch *fetch)
{
    if (!fmd_sync_init(&fetch->mutex, &fetch->changed)) {
        return false;
    }
    atomic_init(&fetch->stop, false);
    fetch->call = (struct fmd_thread_call){fetch_audio, fetch};
    if (!fmd_thread_start(&fetch->thread, &fetch->call)) {
        fmd_sync_destroy(&fetch->mutex, &fetch->changed);
        return false;
    }
    return true;
}

static enum fmd_status finish_audio(struct playlist_fetch *fetch, enum fmd_status primary,
                                    struct fmd_error *error)
{
    const struct fmd_manifest_options *options = fetch->options;
    while (primary == FMD_OK && options->is_cancelled != NULL) {
        fmd_lock(&fetch->mutex);
        if (!fetch->done) {
            FMD_MEASURE("wait.playlist", fmd_poll_wait(&fetch->changed, &fetch->mutex));
        }
        bool done = fetch->done;
        fmd_unlock(&fetch->mutex);
        if (done) {
            break;
        }
        if (options->is_cancelled(options->cancel_context)) {
            primary = fmd_fail(error, FMD_CANCELLED, "Cancelled");
        }
    }
    if (primary != FMD_OK) {
        atomic_store_explicit(&fetch->stop, true, memory_order_relaxed);
    }
    fmd_thread_join(fetch->thread);
    fmd_sync_destroy(&fetch->mutex, &fetch->changed);
    if (primary != FMD_OK) {
        return primary;
    }
    if (fetch->status != FMD_OK && error != NULL) {
        *error = fetch->error;
    }
    return fetch->status;
}

static bool has_ancestor(const struct hls_playlist *playlist, const char *url);

static enum fmd_status build_playlist(struct fmd_manifest *manifest, const struct fmd_manifest_options *options,
                                       const struct hls_playlist *parent, const char *url,
                                       struct hls_selection selection, struct playlist_fetch *loaded,
                                       struct fmd_error *error);

static enum fmd_status append_rendition(struct fmd_manifest *manifest, const struct hls_playlist *playlist,
                                        const char *url, bool subtitle, struct playlist_fetch *loaded,
                                        struct fmd_error *error)
{
    static const size_t first = 0;
    struct hls_selection choice = {.subtitle_media = subtitle};
    if (!subtitle) {
        choice.audio = &first;
        choice.audio_count = 1;
    }
    return build_playlist(manifest, playlist->options, playlist, url, choice, loaded, error);
}

static enum fmd_status build_master(struct fmd_manifest *manifest, const struct hls_playlist *playlist,
                                    struct hls_selection selection, struct fmd_error *error)
{
    if (selection.subtitle_media) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Expected an HLS subtitle media playlist");
    }
    struct hls_text uri = {0}, audio_group = {0}, subtitle_group = {0};
    enum fmd_status status = choose_variant(playlist->text, selection.variant, &uri, &audio_group, &subtitle_group, error);
    char *variant_url = NULL;
    if (status == FMD_OK) {
        status = resolve_reference(playlist->url, uri, &variant_url, error);
    }
    if (status != FMD_OK) { return status; }
    char **audio_urls = NULL;
    struct hls_selection primary = selection;
    primary.variant = 0;
    static const size_t first = 0;
    if (audio_group.data != NULL && selection.audio_count != 0) {
        primary.audio_count = 0;
        audio_urls = calloc(selection.audio_count, sizeof(*audio_urls));
        if (audio_urls == NULL) {
            free(variant_url);
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate HLS rendition URLs");
        }
        for (size_t i = 0; status == FMD_OK && i < selection.audio_count; ++i) {
            struct hls_text audio_uri = {0};
            status = choose_rendition(playlist->text, "AUDIO", audio_group, selection.audio[i], &audio_uri, error);
            if (status != FMD_OK) { break; }
            if (audio_uri.data != NULL) {
                status = resolve_reference(playlist->url, audio_uri, &audio_urls[i], error);
            }
            if (status == FMD_OK && (audio_urls[i] == NULL || strcmp(audio_urls[i], variant_url) == 0)) {
                free(audio_urls[i]);
                audio_urls[i] = NULL;
                if (primary.audio_count != 0) {
                    status = fmd_fail(error, FMD_UNSUPPORTED, "Multiple in-band HLS audio tracks are unsupported");
                }
                primary.audio = &first;
                primary.audio_count = 1;
            }
        }
    }
    if (subtitle_group.data != NULL) { primary.subtitle_count = 0; }
    struct playlist_fetch fetch = {.options = playlist->options};
    size_t prefetched = SIZE_MAX;
    if (status == FMD_OK && (primary.video || primary.audio_count != 0 || primary.subtitle_count != 0)) {
        if (playlist->depth == 0 && audio_urls != NULL && playlist->options->parallelism != 1 &&
            playlist->options->runtime_settings == NULL && !has_ancestor(playlist, variant_url)) {
            for (size_t i = 0; i < selection.audio_count; ++i) {
                if (audio_urls[i] != NULL) {
                    fetch.url = audio_urls[i];
                    if (!has_ancestor(playlist, fetch.url) && start_audio(&fetch)) {
                        prefetched = i;
                    }
                    break;
                }
            }
        }
        status = build_playlist(manifest, playlist->options, playlist, variant_url, primary, NULL, error);
        if (prefetched != SIZE_MAX) {
            status = finish_audio(&fetch, status, error);
        }
    }
    for (size_t i = 0; audio_urls != NULL && status == FMD_OK && i < selection.audio_count; ++i) {
        if (audio_urls[i] != NULL) {
            status = append_rendition(manifest, playlist, audio_urls[i], false,
                                      i == prefetched ? &fetch : NULL, error);
        }
    }
    for (size_t i = 0; subtitle_group.data != NULL && status == FMD_OK && i < selection.subtitle_count; ++i) {
        struct hls_text subtitle_uri = {0};
        status = choose_rendition(playlist->text, "SUBTITLES", subtitle_group, selection.subtitles[i], &subtitle_uri, error);
        char *subtitle_url = NULL;
        if (status == FMD_OK) {
            status = resolve_reference(playlist->url, subtitle_uri, &subtitle_url, error);
        }
        if (status == FMD_OK) { status = append_rendition(manifest, playlist, subtitle_url, true, NULL, error); }
        free(subtitle_url);
    }
    free(fetch.text);
    free(fetch.base);
    if (audio_urls != NULL) {
        for (size_t i = 0; i < selection.audio_count; ++i) { free(audio_urls[i]); }
        free(audio_urls);
    }
    free(variant_url);
    return status;
}

static enum fmd_status append_media_tracks(struct fmd_manifest *manifest, const struct hls_playlist *playlist,
                                           struct hls_selection selection, struct fmd_error *error)
{
    if (selection.variant != 0 || selection.audio_count > 1 || selection.subtitle_count != 0 ||
        (selection.audio_count != 0 && selection.audio[0] != 0)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Requested HLS selection requires a master playlist");
    }
    size_t input = SIZE_MAX;
    enum fmd_media_type type = selection.subtitle_media ? FMD_SUBTITLE : FMD_VIDEO;
    enum fmd_status status = build_media(manifest, playlist->url, playlist->text, type, &input, error);
    if (status == FMD_OK && input >= manifest->input_count) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Missing HLS media input");
    }
    if (status == FMD_OK && (selection.video || selection.subtitle_media)) {
        status = fmd_manifest_add_track(manifest, input, type, error);
    }
    if (status == FMD_OK && selection.audio_count != 0) {
        status = fmd_manifest_add_track(manifest, input, FMD_AUDIO, error);
    }
    return status;
}

static bool has_ancestor(const struct hls_playlist *playlist, const char *url)
{
    for (; playlist != NULL; playlist = playlist->parent) {
        if (strcmp(playlist->url, url) == 0) { return true; }
    }
    return false;
}

static enum fmd_status build_playlist(struct fmd_manifest *manifest, const struct fmd_manifest_options *options,
                                       const struct hls_playlist *parent, const char *url,
                                       struct hls_selection selection, struct playlist_fetch *loaded,
                                       struct fmd_error *error)
{
    size_t depth = parent == NULL ? 0 : parent->depth + 1;
    if (depth >= max_playlist_depth || has_ancestor(parent, url)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Cyclic or deeply nested HLS playlist");
    }
    char *text = NULL;
    char *base = NULL;
    struct hls_playlist playlist = {.options = options, .parent = parent, .depth = depth};
    struct hls_string expanded = {0};
    enum fmd_status status = FMD_OK;
    if (loaded != NULL) {
        text = loaded->text;
        base = loaded->base;
        loaded->text = loaded->base = NULL;
    } else {
        status = fetch_playlist(options, url, &text, &base, error);
    }
    if (status == FMD_OK) {
        if (base == NULL || text == NULL) {
            status = fmd_fail(error, FMD_MANIFEST_ERROR, "Missing HLS playlist or effective URL");
        } else if (has_ancestor(parent, base)) {
            status = fmd_fail(error, FMD_MANIFEST_ERROR, "Cyclic HLS playlist redirect");
        } else {
            const struct hls_variables *inherited = parent == NULL ? NULL : &parent->variables;
            status = expand_playlist(options, text, base, inherited, &playlist.variables, &expanded, error);
            if (status == FMD_OK) {
                playlist.url = base;
                playlist.text = expanded.data == NULL ? text : expanded.data;
                status = is_master(playlist.text) ? build_master(manifest, &playlist, selection, error) :
                    append_media_tracks(manifest, &playlist, selection, error);
            }
        }
    }
    release_variables(&playlist.variables);
    free(expanded.data);
    free(text);
    free(base);
    return status;
}

enum fmd_status fmd_hls_build(struct fmd_manifest *manifest, const char *url,
                              const struct fmd_manifest_options *options, struct fmd_error *error)
{
    bool video = options->select_video || !options->select_audio;
    bool audio = options->select_audio || !options->select_video;
    struct hls_selection selection = {
        .variant = options->hls_chosen_variant,
        .video = video,
        .audio = options->hls_audio_count == 0 ? &options->hls_audio_rendition : options->hls_audio_renditions,
        .audio_count = !audio ? 0 : options->hls_audio_count == 0 ? 1 : options->hls_audio_count,
        .subtitles = options->hls_subtitle_renditions,
        .subtitle_count = options->hls_subtitle_count
    };
    return build_playlist(manifest, options, NULL, url, selection, NULL, error);
}
