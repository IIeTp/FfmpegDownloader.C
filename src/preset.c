#include "preset_internal.h"
#include "fmd_internal.h"
#include "naming.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

struct preset_allocation {
    struct preset_allocation *next;
    alignas(max_align_t) unsigned char memory[];
};

struct preset_reader {
    struct fmd_preset *preset;
    struct fmd_error *error;
    enum fmd_status status;
};

void *fmd_preset_allocate(struct preset_allocation **storage, size_t count, size_t width)
{
    if (count > (SIZE_MAX - sizeof(struct preset_allocation)) / width) {
        return NULL;
    }
    struct preset_allocation *entry = calloc(1, sizeof(*entry) + count * width);
    if (entry == NULL) {
        return NULL;
    }
    entry->next = *storage;
    *storage = entry;
    return entry->memory;
}

void fmd_preset_free_allocations(struct preset_allocation *storage)
{
    while (storage != NULL) {
        struct preset_allocation *next = storage->next;
        free(storage);
        storage = next;
    }
}

static bool invalid(struct preset_reader *reader, const char *path)
{
    if (reader->status == FMD_OK) {
        reader->status = fmd_fail(reader->error, FMD_INVALID_ARGUMENT, path);
    }
    return false;
}

static void *read_allocate(struct preset_reader *reader, size_t count, size_t width)
{
    void *result = fmd_preset_allocate(&reader->preset->storage, count, width);
    if (result == NULL) {
        reader->status = fmd_fail(reader->error, FMD_OUT_OF_MEMORY, "Could not allocate streaming preset");
    }
    return result;
}

static bool object_fields(const struct preset_json_node *object, const char *const *names, size_t count,
                          const struct preset_json_node **fields)
{
    if (object == NULL) {
        return true;
    }
    if (object->type != JSON_OBJECT) {
        return false;
    }
    const struct preset_json_node *next = object + 1;
    for (size_t i = 0; i < object->count; ++i) {
        size_t name = 0;
        while (name < count && !fmd_preset_key_equal(next->text, names[name])) {
            ++name;
        }
        if (name == count) {
            return false;
        }
        fields[name] = next + 1;
        next += 1 + next[1].span;
    }
    return true;
}

#define READ_FIELDS(object, names, fields) object_fields(object, names, sizeof(names) / sizeof(*names), fields)

static bool optional_string(const struct preset_json_node *value, const char **text, bool allow_null)
{
    if (value == NULL) {
        return true;
    }
    if (value->type == JSON_STRING) {
        *text = value->text;
        return true;
    }
    if (value->type == JSON_NULL && allow_null) {
        *text = NULL;
        return true;
    }
    return false;
}

static bool boolean(const struct preset_json_node *value, bool *result)
{
    if (value == NULL) {
        return true;
    }
    if (value->type != JSON_TRUE && value->type != JSON_FALSE) {
        return false;
    }
    *result = value->type == JSON_TRUE;
    return true;
}

static bool natural(const struct preset_json_node *value, int *result)
{
    if (value == NULL) {
        return true;
    }
    if (value->type != JSON_NUMBER) {
        return false;
    }
    if (value->length == 2 && value->text[0] == '-' && value->text[1] == '0') {
        *result = 0;
        return true;
    }
    int number = 0;
    for (size_t i = 0; i < value->length; ++i) {
        int digit = value->text[i] - '0';
        if (digit < 0 || digit > 9 || number > (INT32_MAX - digit) / 10) {
            return false;
        }
        number = number * 10 + digit;
    }
    *result = number;
    return true;
}

/* Convert a JSON number independently of the caller's numeric locale. Keep
 * enough significant digits to round to double, as System.Text.Json does. */
static bool seconds(const struct preset_json_node *value, double *result)
{
    if (value == NULL) {
        return true;
    }
    if (value->type != JSON_NUMBER) {
        return false;
    }
    const char *p = value->text;
    const char *end = p + value->length;
    bool negative = *p == '-';
    p += negative;
    bool fraction = false;
    unsigned int digits = 0;
    uint64_t mantissa = 0;
    signed _BitInt(128) exponent = 0;
    for (; p < end && *p != 'e' && *p != 'E'; ++p) {
        if (*p == '.') {
            fraction = true;
            continue;
        }
        unsigned int digit = (unsigned int)(*p - '0');
        if (digits < 18) {
            mantissa = mantissa * 10 + digit;
            digits += mantissa != 0;
            exponent -= fraction;
        } else {
            exponent += !fraction;
        }
    }
    if (mantissa == 0) {
        *result = 0;
        return true;
    }
    if (p < end) {
        ++p;
        bool subtract = *p == '-';
        p += subtract || *p == '+';
        signed _BitInt(128) power = 0;
        const signed _BitInt(128) limit = (signed _BitInt(128))PTRDIFF_MAX + 512;
        for (; p < end && power < limit; ++p) {
            power = power * 10 + (*p - '0');
        }
        exponent += subtract ? -power : power;
    }
    if (exponent < -400) {
        *result = 0;
        return true;
    }
    if (exponent > 400) {
        return false;
    }
    unsigned int power = (unsigned int)(exponent < 0 ? -exponent : exponent);
    long double factor = exponent < 0 ? 0.1L : 10.0L;
    long double number = (long double)mantissa;
    while (power != 0) {
        if ((power & 1u) != 0) {
            number *= factor;
        }
        power >>= 1;
        if (power != 0) {
            factor *= factor;
        }
    }
    double converted = (double)number;
    if ((negative && converted != 0) || !isfinite(converted) || converted * 10000000.0 >= 0x1p63) {
        return false;
    }
    *result = converted;
    return true;
}

static uint64_t milliseconds(double seconds_value)
{
    return (uint64_t)(seconds_value * 10000000.0) / 10000;
}

static bool empty_text(const char *text)
{
    if (text == NULL) {
        return true;
    }
    const uint8_t *cursor = (const uint8_t *)text;
    const uint8_t *end = cursor + strlen(text);
    while (cursor < end) {
        uint32_t codepoint;
        size_t length = fmd_read_utf8(cursor, end, &codepoint);
        if (length == 0 || !fmd_unicode_whitespace((int32_t)codepoint)) {
            return false;
        }
        cursor += length;
    }
    return true;
}

static bool read_fields(struct preset_reader *reader, const struct preset_json_node *object,
                        struct preset_fields *fields, bool exact)
{
    if (object == NULL) {
        return true;
    }
    if (object->type != JSON_OBJECT) {
        return false;
    }
    if (object->count == 0) {
        return true;
    }
    struct fmd_header *items = read_allocate(reader, object->count, sizeof(*items));
    if (items == NULL) {
        return false;
    }
    const struct preset_json_node *next = object + 1;
    for (size_t i = 0; i < object->count; ++i, next += 2) {
        if (next[1].type != JSON_STRING) {
            return false;
        }
        size_t index = 0;
        while (index < fields->count && (exact ? strcmp(items[index].name, next->text) != 0 :
                                         !fmd_preset_key_equal(items[index].name, next->text))) {
            ++index;
        }
        if (index < fields->count && strcmp(items[index].name, next->text) != 0) {
            return false; /* A managed case-insensitive dictionary cannot copy both spellings. */
        }
        if (index == fields->count) {
            ++fields->count;
        }
        items[index] = (struct fmd_header){next->text, next[1].text};
    }
    fields->items = items;
    return true;
}

static bool read_map(struct preset_reader *reader, const struct preset_json_node *object,
                     struct preset_map *map, bool exact, bool network)
{
    if (object == NULL) {
        return true;
    }
    if (object->type != JSON_OBJECT) {
        return false;
    }
    if (object->count == 0) {
        return true;
    }
    struct preset_map_entry *items = read_allocate(reader, object->count, sizeof(*items));
    if (items == NULL) {
        return false;
    }
    const struct preset_json_node *next = object + 1;
    for (size_t i = 0; i < object->count; ++i) {
        struct preset_fields fields = {0};
        if (!read_fields(reader, next + 1, &fields, exact)) {
            return false;
        }
        struct fmd_http_metadata http = exact ?
            (struct fmd_http_metadata){.cookies = fields.items, .cookie_count = fields.count} :
            (struct fmd_http_metadata){.headers = fields.items, .header_count = fields.count};
        if (network && !fmd_valid_http_metadata(&http)) {
            return false;
        }
        size_t index = 0;
        while (index < map->count && !fmd_preset_key_equal(items[index].id, next->text)) {
            ++index;
        }
        if (index == map->count) {
            ++map->count;
        }
        items[index] = (struct preset_map_entry){next->text, fields};
        next += 1 + next[1].span;
    }
    map->items = items;
    return true;
}

static bool read_ids(struct preset_reader *reader, const struct preset_json_node *array,
                     struct preset_ids *ids, bool selection)
{
    if (array == NULL) {
        return true;
    }
    if (array->type != JSON_ARRAY) {
        return false;
    }
    if (array->count == 0) {
        return true;
    }
    const char **items = read_allocate(reader, array->count, sizeof(*items));
    if (items == NULL) {
        return false;
    }
    const struct preset_json_node *next = array + 1;
    for (size_t i = 0; i < array->count; ++i, ++next) {
        if (next->type != JSON_STRING) {
            return false;
        }
        if (selection) {
            if (empty_text(next->text)) {
                return false;
            }
            for (size_t j = 0; j < i; ++j) {
                if (fmd_preset_key_equal(items[j], next->text)) {
                    return false;
                }
            }
        }
        items[i] = next->text;
    }
    *ids = (struct preset_ids){items, array->count};
    return true;
}

static bool read_output(struct preset_reader *reader, const struct preset_json_node *object)
{
    static const char *const names[] = {"Directory", "FileName", "Container"};
    static const char *const containers[] = {"matroska", "webm", "mp4", "mov"};
    const struct preset_json_node *fields[3] = {0};
    struct fmd_plan *output = &reader->preset->defaults;
    int container = 0;
    if (!READ_FIELDS(object, names, fields) || !optional_string(fields[0], &output->output_directory, true) ||
        !optional_string(fields[1], &output->output_file_name, true) ||
        !natural(fields[2], &container) || (unsigned int)container >= sizeof(containers) / sizeof(*containers)) {
        return invalid(reader, "Invalid Output configuration");
    }
    reader->preset->has_output = object != NULL;
    output->container = containers[container];
    if (empty_text(output->output_directory)) {
        output->output_directory = NULL;
    }
    const char *name = output->output_file_name;
    if (name == NULL || empty_text(name)) {
        output->output_file_name = NULL;
        return true;
    }
    const char *extension = strrchr(name, '.');
    if (extension == NULL || strpbrk(name, "/\\:") != NULL ||
        !fmd_preset_key_equal(extension, fmd_container_extension(output->container))) {
        return invalid(reader, "Output.FileName must be a basename with the selected container extension");
    }
    return true;
}

static bool read_pipeline(struct preset_reader *reader, const struct preset_json_node *object)
{
    static const char *const names[] = {
        "MaxRetryCount", "MaxFallbackCount", "RetryDelaySeconds", "AllowParallelDownloads",
        "EnableThrottling", "MaxBandwidthKib", "Proxy", "UserAgent", "Reconnect", "VerifyTls"
    };
    const struct preset_json_node *fields[10] = {0};
    struct fmd_preset *preset = reader->preset;
    int retries = 5, fallbacks = 5, bandwidth = 0;
    double delay = 2;
    bool parallel = true, throttle = false, verify_tls = true;
    if (!READ_FIELDS(object, names, fields) || !natural(fields[0], &retries) || !natural(fields[1], &fallbacks) ||
        !seconds(fields[2], &delay) || !boolean(fields[3], &parallel) || !boolean(fields[4], &throttle) ||
        (fields[5] != NULL && fields[5]->type != JSON_NULL && !natural(fields[5], &bandwidth)) ||
        !optional_string(fields[6], &preset->http_options.proxy_url, true) ||
        !optional_string(fields[7], &preset->http_options.user_agent, false) ||
        !boolean(fields[8], &preset->retry.reconnect) || !boolean(fields[9], &verify_tls) ||
        !fmd_valid_http_options(&preset->http_options)) {
        return invalid(reader, "Invalid Download.Pipeline configuration");
    }
    preset->retry.max_retries = (size_t)retries;
    preset->retry.max_fallbacks = (size_t)fallbacks;
    preset->retry.delay_ms = milliseconds(delay);
    preset->http_options.disable_tls_verification = !verify_tls;
    preset->defaults.parallelism = parallel ? preset->defaults.parallelism : 1;
    preset->defaults.bandwidth_bytes_per_second = throttle ? (uint64_t)bandwidth * 1024 : 0;
    return true;
}

static bool read_download(struct preset_reader *reader, const struct preset_json_node *object)
{
    static const char *const names[] = {"MaxParallelDownloads", "Pipeline", "RequestHeaders", "Cookies"};
    const struct preset_json_node *fields[4] = {0};
    int parallelism = 4;
    struct preset_fields headers = {0}, cookies = {0};
    if (!READ_FIELDS(object, names, fields) || !natural(fields[0], &parallelism) || parallelism == 0 ||
        !read_fields(reader, fields[2], &headers, false) || !read_fields(reader, fields[3], &cookies, true)) {
        return invalid(reader, "Invalid Download configuration");
    }
    struct fmd_plan *plan = &reader->preset->defaults;
    plan->parallelism = (size_t)parallelism;
    plan->http = (struct fmd_http_metadata){headers.items, headers.count, cookies.items, cookies.count};
    if (!fmd_valid_http_metadata(&plan->http)) {
        return invalid(reader, "Invalid Download HTTP fields");
    }
    return read_pipeline(reader, fields[1]);
}

static bool read_pictures(struct preset_reader *reader, const struct preset_json_node *array)
{
    if (array == NULL || (array->type == JSON_ARRAY && array->count == 0)) {
        return true;
    }
    if (array->type != JSON_ARRAY) {
        return false;
    }
    struct fmd_cover_art *pictures = read_allocate(reader, array->count, sizeof(*pictures));
    if (pictures == NULL) {
        return false;
    }
    static const char *const names[] = {"Path", "FileName"};
    const struct preset_json_node *next = array + 1;
    for (size_t i = 0; i < array->count; ++i) {
        const struct preset_json_node *fields[2] = {0};
        if (!READ_FIELDS(next, names, fields) || !optional_string(fields[0], &pictures[i].path, false) ||
            !optional_string(fields[1], &pictures[i].filename, true) || empty_text(pictures[i].path)) {
            return false;
        }
        if (empty_text(pictures[i].filename)) {
            pictures[i].filename = NULL;
        }
        next += next->span;
    }
    reader->preset->defaults.cover_arts = pictures;
    reader->preset->defaults.cover_art_count = array->count;
    return true;
}

static bool read_chapters(struct preset_reader *reader, const struct preset_json_node *array)
{
    if (array == NULL || (array->type == JSON_ARRAY && array->count == 0)) {
        return true;
    }
    if (array->type != JSON_ARRAY) {
        return false;
    }
    struct fmd_chapter *chapters = read_allocate(reader, array->count, sizeof(*chapters));
    if (chapters == NULL) {
        return false;
    }
    static const char *const names[] = {"StartSeconds", "EndSeconds", "Title"};
    const struct preset_json_node *next = array + 1;
    for (size_t i = 0; i < array->count; ++i) {
        const struct preset_json_node *fields[3] = {0};
        double start = 0, end = 0;
        if (!READ_FIELDS(next, names, fields) || !seconds(fields[0], &start) ||
            !optional_string(fields[2], &chapters[i].title, false) || empty_text(chapters[i].title)) {
            return false;
        }
        bool end_set = fields[1] != NULL && fields[1]->type != JSON_NULL;
        if (end_set && (!seconds(fields[1], &end) || end < start)) {
            return false;
        }
        chapters[i].start_us = (int64_t)(milliseconds(start) * 1000);
        chapters[i].end_us = end_set ? (int64_t)(milliseconds(end) * 1000) : -1;
        next += next->span;
    }
    reader->preset->defaults.chapters = chapters;
    reader->preset->defaults.chapter_count = array->count;
    return true;
}

const uint32_t fmd_preset_track_flags[preset_flag_count] = {
    FMD_TRACK_DEFAULT, FMD_TRACK_COMMENTARY, FMD_TRACK_ORIGINAL, FMD_TRACK_FORCED,
    FMD_TRACK_HEARING_IMPAIRED, FMD_TRACK_AUDIO_DESCRIPTION
};

static bool read_flags(struct preset_reader *reader, const struct preset_json_node *object)
{
    static const char *const names[] = {
        "CommentaryTrackIds", "OriginalTrackIds", "ForcedTrackIds", "HearingImpairedTrackIds", "AudioDescriptionTrackIds"
    };
    const struct preset_json_node *fields[preset_flag_count - 1] = {0};
    if (!READ_FIELDS(object, names, fields)) {
        return false;
    }
    for (size_t i = 0; i < preset_flag_count - 1; ++i) {
        if (!read_ids(reader, fields[i], &reader->preset->flags[i + 1], false)) {
            return false;
        }
    }
    return true;
}

static bool read_content(struct preset_reader *reader, const struct preset_json_node *object)
{
    static const char *const names[] = {
        "SubtitleFormat", "SubtitleTranscodeMode", "Metadata", "AttachedPictures", "Chapters", "TrackLanguages",
        "DefaultTrackIds", "TrackMetadata", "TrackRequestHeaders", "TrackCookies", "TrackFlags", "MuxOptions"
    };
    static const char *const codecs[] = {"subrip", "webvtt", "ass"};
    const struct preset_json_node *fields[12] = {0};
    struct fmd_preset *preset = reader->preset;
    int format = 0, transcode = 1;
    struct preset_fields metadata = {0}, mux = {0};
    if (!READ_FIELDS(object, names, fields) || !natural(fields[0], &format) ||
        (unsigned int)format >= sizeof(codecs) / sizeof(*codecs) || !natural(fields[1], &transcode) || transcode > 1 ||
        !read_fields(reader, fields[2], &metadata, false) || !read_pictures(reader, fields[3]) ||
        !read_chapters(reader, fields[4]) || !read_fields(reader, fields[5], &preset->languages, false) ||
        !read_ids(reader, fields[6], &preset->flags[0], false) ||
        !read_map(reader, fields[7], &preset->track_metadata, false, false) ||
        !read_map(reader, fields[8], &preset->track_headers, false, true) ||
        !read_map(reader, fields[9], &preset->track_cookies, true, true) ||
        !read_flags(reader, fields[10]) || !read_fields(reader, fields[11], &mux, false)) {
        return invalid(reader, "Invalid Content configuration");
    }
    struct fmd_plan *output = &preset->defaults;
    output->subtitle_codec = transcode == 0 ? "copy" : codecs[format];
    output->metadata = metadata.items;
    output->metadata_count = metadata.count;
    output->mux_options = mux.items;
    output->mux_option_count = mux.count;
    return true;
}

static bool read_info(struct preset_reader *reader, const struct preset_json_node *ffmpeg,
                      const struct preset_json_node *selection)
{
    static const char *const ffmpeg_names[] = {"Root"};
    static const char *const selection_names[] = {"SelectedTrackIds"};
    const struct preset_json_node *ffmpeg_fields[1] = {0};
    const struct preset_json_node *selection_fields[1] = {0};
    struct fmd_preset_info *info = &reader->preset->info;
    struct preset_ids ids = {0};
    if (!READ_FIELDS(ffmpeg, ffmpeg_names, ffmpeg_fields) ||
        !optional_string(ffmpeg_fields[0], &info->ffmpeg_root, true)) {
        return invalid(reader, "Invalid Ffmpeg configuration");
    }
    if (!READ_FIELDS(selection, selection_names, selection_fields) ||
        !read_ids(reader, selection_fields[0], &ids, true)) {
        return invalid(reader, "Invalid Selection configuration");
    }
    info->selected_track_ids = ids.items;
    info->selected_track_count = ids.count;
    return true;
}

static bool read_document(struct preset_reader *reader, const struct preset_json_node *root)
{
    static const char *const names[] = {
        "schemaVersion", "PresetName", "Description", "Output", "Ffmpeg", "Download", "Selection", "TrackNames", "Content"
    };
    const struct preset_json_node *fields[9] = {0};
    if (!READ_FIELDS(root, names, fields)) {
        return invalid(reader, "Unknown streaming configuration member or invalid root object");
    }
    int version = 0;
    if (!natural(fields[0], &version) || version != 2) {
        return invalid(reader, "Streaming configuration requires schemaVersion 2");
    }
    /* A version gate inspects the first occurrence before deserialization. */
    for (const struct preset_json_node *next = root + 1; next < root + root->span; next += 1 + next[1].span) {
        if (fmd_preset_key_equal(next->text, names[0])) {
            if (!natural(next + 1, &version) || version != 2) {
                return invalid(reader, "Streaming configuration requires schemaVersion 2");
            }
            break;
        }
    }
    struct fmd_preset *preset = reader->preset;
    if (!optional_string(fields[1], &preset->info.name, true) ||
        !optional_string(fields[2], &preset->info.description, true)) {
        return invalid(reader, "Invalid preset name or description");
    }
    if (!read_output(reader, fields[3]) || !read_info(reader, fields[4], fields[6]) ||
        !read_download(reader, fields[5])) {
        return false;
    }
    if (!read_fields(reader, fields[7], &preset->names, false)) {
        return invalid(reader, "Invalid TrackNames configuration");
    }
    return read_content(reader, fields[8]);
}

enum fmd_status fmd_preset_parse(const char *json, size_t length, struct fmd_preset **preset,
                                 struct fmd_error *error)
{
    if (error != NULL) {
        *error = (struct fmd_error){0};
    }
    if (preset == NULL) {
        return fmd_fail(error, FMD_INVALID_ARGUMENT, "Missing streaming preset output");
    }
    *preset = NULL;
    struct preset_json document = {0};
    enum fmd_status status = fmd_preset_read_json(json, length, &document);
    if (status != FMD_OK) {
        return fmd_fail(error, status, status == FMD_OUT_OF_MEMORY ?
                        "Could not allocate streaming preset JSON" : "Invalid streaming preset JSON");
    }
    struct fmd_preset *created = calloc(1, sizeof(*created));
    if (created == NULL) {
        free(document.nodes);
        free(document.text);
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate streaming preset");
    }
    created->document = document.text;
    created->info.name = "";
    created->retry = fmd_default_retry_policy();
    created->http_options.user_agent = "aria2";
    struct preset_reader reader = {created, error, FMD_OK};
    bool valid = read_document(&reader, document.nodes);
    free(document.nodes);
    if (!valid) {
        fmd_preset_release(created);
        return reader.status;
    }
    *preset = created;
    return FMD_OK;
}

const struct fmd_preset_info *fmd_preset_get_info(const struct fmd_preset *preset)
{
    return preset == NULL ? NULL : &preset->info;
}

void fmd_preset_release(struct fmd_preset *preset)
{
    if (preset != NULL) {
        fmd_preset_free_allocations(preset->storage);
        free(preset->document);
        free(preset);
    }
}
