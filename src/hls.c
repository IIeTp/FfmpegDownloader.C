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
    struct hls_range range;
};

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
        if (value.length == 0 || (quoted && index == attributes.length)) {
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

static enum fmd_status resolve_reference(const char *base, struct hls_text reference, char **url,
                                         struct fmd_error *error)
{
    for (size_t index = 0; index < reference.length; ++index) {
        unsigned char ch = (unsigned char)reference.data[index];
        if (ch <= ' ' || ch == 127 || (ch == '{' && index > 0 && reference.data[index - 1] == '$')) {
            (void)fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS resource URI");
            return FMD_MANIFEST_ERROR;
        }
    }
    char *relative = malloc(reference.length + 1);
    if (relative == NULL) {
        (void)fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate HLS resource URI");
        return FMD_OUT_OF_MEMORY;
    }
    memcpy(relative, reference.data, reference.length);
    relative[reference.length] = '\0';
    *url = fmd_resolve_url(base, relative);
    free(relative);
    if (*url == NULL) {
        (void)fmd_fail(error, FMD_MANIFEST_ERROR, "Could not resolve HLS resource URI");
        return FMD_MANIFEST_ERROR;
    }
    return FMD_OK;
}

static enum fmd_status fetch_playlist(const struct fmd_manifest_options *options, const char *url,
                                      char **text, struct fmd_error *error)
{
    const struct fmd_request request = {.url = url};
    size_t length = 0;
    enum fmd_status status = fmd_manifest_fetch(options, &request, text, &length, error);
    if (status != FMD_OK) {
        return status;
    }
    const char *cursor = *text;
    if (memchr(*text, '\0', length) != NULL || !is_text(next_line(&cursor), "#EXTM3U")) {
        free(*text);
        *text = NULL;
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS playlist header");
    }
    return FMD_OK;
}

static enum fmd_status append_segment(struct hls_media *media, struct fmd_segment segment,
                                       struct fmd_error *error)
{
    if (media->count == media->capacity) {
        size_t limit = SIZE_MAX / sizeof(*media->segments);
        if (media->capacity >= limit) {
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Too many HLS segments");
        }
        size_t capacity = media->capacity == 0 ? 16 : media->capacity * 2;
        if (capacity > limit) {
            capacity = limit;
        }
        struct fmd_segment *segments = realloc(media->segments, capacity * sizeof(*segments));
        if (segments == NULL) {
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate HLS segments");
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
        const struct fmd_segment *previous = media->count == 0 ? NULL : &media->segments[media->count - 1];
        if (previous == NULL || previous->initialization || !previous->request.has_range ||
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
    if (initialization && media->count != 0) {
        const struct fmd_segment *first = &media->segments[0];
        bool unchanged = first->initialization && strcmp(first->request.url, url) == 0 &&
            first->request.range_offset == range.offset && first->request.range_length == range.length;
        free(url);
        return unchanged ? FMD_OK : fmd_fail(error, FMD_UNSUPPORTED, "Changing HLS initialization maps is unsupported");
    }

    struct fmd_segment segment = {
        .request = {.url = url, .has_range = range.length != 0, .range_offset = range.offset, .range_length = range.length},
        .duration_us = initialization ? 0 : media->duration_us,
        .initialization = initialization
    };
    status = append_segment(media, segment, error);
    if (status != FMD_OK) {
        free(url);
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
    } else if (is_text(line, "#EXT-X-DISCONTINUITY") || is_text(line, "#EXT-X-GAP") ||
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
                                   size_t *input, struct fmd_error *error)
{
    struct hls_media media = {0};
    enum fmd_status status = FMD_OK;
    const char *cursor = text;
    while (cursor != NULL && status == FMD_OK) {
        status = media_line(&media, base, next_line(&cursor), error);
    }
    if (status == FMD_OK) {
        if (!media.endlist) {
            status = fmd_fail(error, FMD_UNSUPPORTED, "Only HLS playlists with EXT-X-ENDLIST are supported");
        } else if (media.count == 0 || media.segments[media.count - 1].initialization ||
                   media.has_duration || media.range.length != 0) {
            status = fmd_fail(error, FMD_MANIFEST_ERROR, "HLS playlist has missing media segments");
        } else {
            enum fmd_input_format format = media.segments[0].initialization ? FMD_INPUT_FMP4 : FMD_INPUT_MPEGTS;
            status = fmd_manifest_add_input(manifest, media.segments, media.count, format, input, error);
            if (status == FMD_OK) {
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
                                      struct hls_text *audio_group, struct fmd_error *error)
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

static enum fmd_status choose_audio(const char *text, struct hls_text group, size_t chosen,
                                    struct hls_text *uri, struct fmd_error *error)
{
    if (group.data == NULL && chosen == 0) {
        return FMD_OK; /* Audio is in the variant's physical input. */
    }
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
        if (type.quoted || !is_text(type.value, "AUDIO") || !candidate.quoted || !equal_text(candidate.value, group)) {
            continue;
        }
        if (index++ == chosen) {
            struct hls_attribute selected;
            if (!read_attribute(value, "URI", &selected) || (selected.value.data != NULL && !selected.quoted)) {
                return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid HLS audio rendition URI");
            }
            *uri = selected.value;
            return FMD_OK;
        }
    }
    return fmd_fail(error, FMD_MANIFEST_ERROR, "Requested HLS audio rendition is missing");
}

static enum fmd_status fetch_media(struct fmd_manifest *manifest, const struct fmd_manifest_options *options,
                                   const char *url, size_t *input, struct fmd_error *error)
{
    char *text = NULL;
    enum fmd_status status = fetch_playlist(options, url, &text, error);
    if (status == FMD_OK) {
        status = build_media(manifest, url, text, input, error);
    }
    free(text);
    return status;
}

enum fmd_status fmd_hls_build(struct fmd_manifest *manifest, const char *url,
                              const struct fmd_manifest_options *options, struct fmd_error *error)
{
    char *text = NULL;
    enum fmd_status status = fetch_playlist(options, url, &text, error);
    if (status != FMD_OK) {
        return status;
    }
    bool video = options->select_video || !options->select_audio;
    bool audio = options->select_audio || !options->select_video;
    size_t video_input = 0;
    size_t audio_input = 0;
    if (is_master(text)) {
        struct hls_text variant_uri = {0};
        struct hls_text audio_group = {0};
        struct hls_text audio_uri = {0};
        char *variant_url = NULL;
        char *audio_url = NULL;
        status = choose_variant(text, options->hls_chosen_variant, &variant_uri, &audio_group, error);
        if (status == FMD_OK && audio) {
            status = choose_audio(text, audio_group, options->hls_audio_rendition, &audio_uri, error);
        }
        if (status == FMD_OK) {
            status = resolve_reference(url, variant_uri, &variant_url, error);
        }
        if (status == FMD_OK && audio_uri.data != NULL) {
            status = resolve_reference(url, audio_uri, &audio_url, error);
        }
        if (status == FMD_OK) {
            bool separate_audio = audio_url != NULL && strcmp(variant_url, audio_url) != 0;
            if (video || !separate_audio) {
                status = fetch_media(manifest, options, variant_url, &video_input, error);
            }
            audio_input = video_input;
            if (status == FMD_OK && separate_audio) {
                status = fetch_media(manifest, options, audio_url, &audio_input, error);
            }
        }
        free(audio_url);
        free(variant_url);
    } else if (options->hls_chosen_variant != 0 || options->hls_audio_rendition != 0) {
        status = fmd_fail(error, FMD_MANIFEST_ERROR, "Variant and rendition selection requires an HLS master playlist");
    } else {
        status = build_media(manifest, url, text, &video_input, error);
        audio_input = video_input;
    }
    free(text);

    if (status == FMD_OK && video) {
        status = fmd_manifest_add_track(manifest, video_input, FMD_VIDEO, error);
    }
    if (status == FMD_OK && audio) {
        status = fmd_manifest_add_track(manifest, audio_input, FMD_AUDIO, error);
    }
    return status;
}
