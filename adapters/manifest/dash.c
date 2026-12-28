#include "manifest.h"

#ifdef FMD_HAVE_MPD_PARSER
#include <media-c/mpd_media.h>
#include <mpd-dash-compact.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    max_xml_depth = 128,
    max_xml_tokens = 262144,
    max_segments = 262144,
    max_url_bytes = 32 * 1024 * 1024,
    url_scratch_bytes = 5 * 16384
};

static void release_snapshot(mpd_dash_workspace *work)
{
    free(work->tracks);
    free(work->scope);
    free(work->names);
    free(work->tokens);
}

static enum fmd_status read_snapshot(const char *data, size_t length, mpd_dash_workspace *work,
                                     mpd_dash_snapshot *snapshot, struct fmd_error *error)
{
    if (length == 0 || length > INT32_MAX) {
        fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH manifest length");
        return FMD_MANIFEST_ERROR;
    }
    mpd_xml_name nesting[max_xml_depth];
    for (int32_t capacity = 256; capacity <= max_xml_tokens; capacity *= 2) {
        *work = (mpd_dash_workspace) {
            .tokens = calloc((size_t)capacity, sizeof(*work->tokens)),
            .names = calloc((size_t)capacity, sizeof(*work->names)),
            .token_capacity = capacity,
            .nesting = nesting,
            .max_depth = max_xml_depth,
            .scope = calloc((size_t)capacity, sizeof(*work->scope)),
            .scope_capacity = capacity,
            .tracks = calloc((size_t)capacity, sizeof(*work->tracks)),
            .track_capacity = capacity
        };
        if (work->tokens == NULL || work->names == NULL || work->scope == NULL || work->tracks == NULL) {
            fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate DASH XML workspace");
            return FMD_OUT_OF_MEMORY;
        }
        int32_t result = mpd_dash_read_snapshot_utf8((const uint8_t *)data, (int32_t)length, max_xml_tokens,
                                                     work, NULL, snapshot);
        if (result == 0) {
            return FMD_OK;
        }
        if (result != MPD_DASH_CAPACITY) {
            fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH manifest");
            return FMD_MANIFEST_ERROR;
        }
        release_snapshot(work);
        *work = (mpd_dash_workspace){0};
    }
    fmd_fail(error, FMD_MANIFEST_ERROR, "DASH manifest exceeds the XML workspace limit");
    return FMD_MANIFEST_ERROR;
}

static bool attribute_is(const mpd_dash_snapshot *snapshot, int32_t index, const char *name)
{
    const mpd_xml_resolved *resolved = &snapshot->names[index];
    return resolved->local_length > 0 && (size_t)resolved->local_length == strlen(name) &&
        memcmp(snapshot->document.source + resolved->local_offset, name, (size_t)resolved->local_length) == 0;
}

static enum fmd_status check_document(const mpd_dash_snapshot *snapshot, size_t *periods,
                                      struct fmd_error *error)
{
    if ((snapshot->live.flags & MPD_DASH_LIVE_DYNAMIC) != 0) {
        return fmd_fail(error, FMD_UNSUPPORTED, "Dynamic DASH manifests are unsupported");
    }
    for (int32_t i = 0; i < snapshot->document.token_count; ++i) {
        if (snapshot->tokens[i].kind == MPD_XML_OPEN &&
            snapshot->names[i].kind == MPD_DASH_CONTENTPROTECTION) {
            return fmd_fail(error, FMD_UNSUPPORTED, "Protected DASH manifests are unsupported");
        }
        if (snapshot->tokens[i].kind == MPD_XML_DOCTYPE ||
            (snapshot->tokens[i].kind == MPD_XML_ATTRIBUTE && attribute_is(snapshot, i, "href"))) {
            return fmd_fail(error, FMD_UNSUPPORTED, "DASH document types and external references are unsupported");
        }
    }
    int32_t root = snapshot->document.root;
    *periods = 0;
    for (int32_t i = root + 1; i < snapshot->names[root].after_token;) {
        if (snapshot->tokens[i].kind != MPD_XML_OPEN) {
            ++i;
            continue;
        }
        *periods += snapshot->names[i].kind == MPD_DASH_PERIOD;
        i = snapshot->names[i].after_token;
    }
    if (*periods == 0) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "DASH manifest contains no Period");
    }
    return FMD_OK;
}

static int32_t decode_attribute(const mpd_dash_snapshot *snapshot, int32_t index, uint8_t *scratch, int32_t capacity)
{
    if (index <= 0) {
        return -1;
    }
    const mpd_xml_token *token = &snapshot->tokens[index];
    return mpd_decode_dash_xml_value_utf8(snapshot->document.source + token->offset, token->length, scratch, capacity, 1);
}

static bool attribute_matches(const mpd_dash_snapshot *snapshot, int32_t index, const char *value,
                              bool prefix, uint8_t *scratch, int32_t scratch_capacity)
{
    int32_t length = decode_attribute(snapshot, index, scratch, scratch_capacity);
    const size_t size = strlen(value);
    return length >= 0 && (prefix ? (size_t)length >= size : (size_t)length == size) &&
        memcmp(scratch, value, size) == 0;
}

/* MIME type and subtype are ASCII case insensitive. Do not normalize
 * identifiers, codec parameters or other attributes in the document. */
static const char *media_type(const mpd_dash_snapshot *snapshot, int32_t index, uint8_t *scratch, int32_t capacity)
{
    int32_t length = decode_attribute(snapshot, index, scratch, capacity - 1);
    if (length <= 0 || length >= capacity) {
        return "";
    }
    int32_t first = 0;
    while (first < length && (scratch[first] == ' ' || scratch[first] == '\t')) {
        ++first;
    }
    int32_t end = first;
    while (end < length && scratch[end] != ';') {
        if (scratch[end] >= 'A' && scratch[end] <= 'Z') {
            scratch[end] += 'a' - 'A';
        }
        ++end;
    }
    while (end > first && (scratch[end - 1] == ' ' || scratch[end - 1] == '\t')) {
        --end;
    }
    scratch[end] = 0;
    return (const char *)scratch + first;
}

static enum fmd_status select_track(const mpd_dash_snapshot *snapshot, int32_t period, enum fmd_media_type type,
                                    const char *id, int32_t *selected, enum fmd_input_format *format,
                                    struct fmd_error *error)
{
    uint8_t scratch[16384];
    int32_t capacity = (int32_t)sizeof(scratch);
    *selected = -1;
    *format = FMD_INPUT_AUTO;
    for (int32_t i = 0; i < snapshot->document.track_count; ++i) {
        const mpd_dash_track *candidate = &snapshot->tracks[i];
        if (candidate->period != period) { continue; }
        mpd_dash_metadata metadata;
        const mpd_dash_document *document = &snapshot->document;
        if (mpd_dash_track_metadata_utf8(document->source, document->source_length, snapshot->tokens,
                                         snapshot->names, document->token_count, candidate->period,
                                         candidate->adaptation, candidate->representation, &metadata, NULL,
                                         0, scratch, capacity) != 0) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH representation metadata");
        }
        if (id != NULL && !attribute_matches(snapshot, metadata.representation_id, id, false, scratch, capacity)) {
            continue;
        }
        const char *content = type == FMD_VIDEO ? "video" : type == FMD_AUDIO ? "audio" : "text";
        bool matches = attribute_matches(snapshot, metadata.content_type, content, false, scratch, capacity);
        const char *mime = media_type(snapshot, metadata.mime_type, scratch, capacity);
        size_t size = strlen(content);
        matches |= strncmp(mime, content, size) == 0 && mime[size] == '/';
        if (type == FMD_SUBTITLE) {
            if (strcmp(mime, "text/vtt") == 0) {
                *format = FMD_INPUT_WEBVTT;
                matches = true;
            } else if (strcmp(mime, "application/x-subrip") == 0 || strcmp(mime, "text/srt") == 0 ||
                       strcmp(mime, "text/x-srt") == 0) {
                *format = FMD_INPUT_SRT;
                matches = true;
            } else if (attribute_matches(snapshot, metadata.codecs, "wvtt", true, scratch, capacity)) {
                *format = FMD_INPUT_FMP4;
                matches = true;
            } else if (matches) {
                return fmd_fail(error, FMD_UNSUPPORTED, "Unsupported DASH subtitle format");
            }
        } else if (strcmp(mime, type == FMD_VIDEO ? "video/mp4" : "audio/mp4") == 0) {
            *format = FMD_INPUT_FMP4;
        } else if (strcmp(mime, type == FMD_VIDEO ? "video/mp2t" : "audio/mp2t") == 0) {
            *format = FMD_INPUT_MPEGTS;
        }
        if (matches) {
            *selected = i;
            return FMD_OK;
        }
    }
    return FMD_OK;
}

static enum fmd_status copy_request(mpd_dash_location location, const uint8_t *urls, int32_t length,
                                    struct fmd_request *request, struct fmd_error *error)
{
    if (location.offset < 0 || location.length <= 0 || location.length > length ||
        location.offset > length - location.length ||
        memchr(urls + location.offset, '\0', (size_t)location.length) != NULL) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH resource URL");
    }
    if ((location.flags & ~((uint32_t)MPD_DASH_LOCATION_RANGE)) != 0) {
        return fmd_fail(error, FMD_UNSUPPORTED, "Unsupported DASH resource location");
    }
    struct fmd_request value = {0};
    if ((location.flags & MPD_DASH_LOCATION_RANGE) != 0) {
        if (location.first_byte < 0 || location.last_byte < location.first_byte) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH byte range");
        }
        value.has_range = true;
        value.range_offset = (uint64_t)location.first_byte;
        value.range_length = (uint64_t)location.last_byte - value.range_offset + 1;
    }
    char *url = malloc((size_t)location.length + 1);
    if (url == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate DASH resource URL");
    }
    memcpy(url, urls + location.offset, (size_t)location.length);
    url[location.length] = '\0';
    value.url = url;
    if (!fmd_valid_request(&value)) {
        free(url);
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH HTTP(S) resource");
    }
    *request = value;
    return FMD_OK;
}

static enum fmd_status complete_sidx(mpd_dash_track_plan *track, mpd_dash_plan_workspace *work,
                                     const mpd_dash_plan_options *plan_options,
                                     const struct fmd_manifest_options *options, struct fmd_error *error)
{
    if (track->initialization.length == 0 || (track->index.flags & MPD_DASH_LOCATION_RANGE) == 0) {
        return fmd_fail(error, FMD_UNSUPPORTED, "DASH SegmentBase needs an initialization and a ranged SIDX");
    }
    struct fmd_request request = {0};
    enum fmd_status status = copy_request(track->index, work->urls, track->url_bytes, &request, error);
    if (status != FMD_OK) {
        return status;
    }
    char *data = NULL;
    size_t length = 0;
    status = fmd_manifest_fetch(options, &request, &data, &length, NULL, error);
    free((void *)request.url);
    if (status != FMD_OK) {
        return status;
    }
    if (length < 28 || length > INT32_MAX) {
        free(data);
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH SIDX length");
    }

    /* A SIDX stores its 16-bit reference count followed by 12-byte entries. */
    int32_t rows = length / 12 > UINT16_MAX ? UINT16_MAX : (int32_t)(length / 12);
    mpd_sidx_entry *entries = calloc((size_t)rows, sizeof(*entries));
    if (entries == NULL) {
        free(data);
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate DASH SIDX entries");
    }
    if (rows > work->segment_capacity) {
        mpd_dash_plan_segment *grown = realloc(work->segments, (size_t)rows * sizeof(*work->segments));
        if (grown == NULL) {
            free(entries);
            free(data);
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate DASH SIDX segments");
        }
        work->segments = grown;
        work->segment_capacity = rows;
    }
    int32_t result = mpd_dash_complete_segment_base_sidx_utf8(
        track, work->urls, (const uint8_t *)data, (int32_t)length, (int64_t)request.range_offset,
        plan_options, entries, rows, work->segments, work->segment_capacity, track);
    free(entries);
    free(data);
    if (result == MPD_INDEX_UNSUPPORTED) {
        return fmd_fail(error, FMD_UNSUPPORTED, "Unsupported DASH SIDX layout");
    }
    if (result != MPD_INDEX_SUCCESS) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH SIDX");
    }
    return FMD_OK;
}

static int64_t gcd(int64_t first, int64_t second)
{
    while (second != 0) {
        int64_t remainder = first % second;
        first = second;
        second = remainder;
    }
    return first;
}

static bool scale_period(const struct fmd_input *previous, int64_t period_start, int64_t *scale)
{
    int64_t denominator = 10000000 / gcd(period_start, 10000000);
    if (ckd_mul(scale, *scale / gcd(*scale, denominator), denominator)) {
        return false;
    }
    return previous == NULL ||
        !ckd_mul(scale, *scale / gcd(*scale, previous->timescale), previous->timescale);
}

static bool can_rescale(const struct fmd_input *input, int64_t factor)
{
    for (size_t i = 0; i < input->segment_count; ++i) {
        int64_t start;
        int64_t duration;
        if (ckd_mul(&start, input->segments[i].start_ticks, factor) ||
            ckd_mul(&duration, input->segments[i].duration_ticks, factor)) {
            return false;
        }
    }
    return true;
}

static enum fmd_status append_track(struct fmd_manifest *manifest, const mpd_dash_track_plan *track,
                                    const mpd_dash_plan_workspace *work, enum fmd_media_type type,
                                    enum fmd_input_format format, size_t *input, size_t sequence,
                                    int64_t period_start, struct fmd_error *error)
{
    bool single = track->kind == MPD_DASH_ADDRESS_SINGLE;
    size_t init_count = track->initialization.length > 0 ? 1u : 0u;
    /* A MIME hint is local to the Period, even across a shared A/V input.
     * MPEG-TS can start directly with media. Keep probing standalone MP4s. */
    enum fmd_input_format group_format = FMD_INPUT_AUTO;
    if (type != FMD_SUBTITLE) {
        if (format == FMD_INPUT_MPEGTS || (format == FMD_INPUT_FMP4 && init_count != 0)) {
            group_format = format;
        }
        format = FMD_INPUT_AUTO;
    }
    if (!single && (track->segment_count <= 0 || track->timescale <= 0)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "DASH representation contains no media segments");
    }
    size_t media_count = single ? 1u : (size_t)track->segment_count;
    int64_t timescale = single ? 0 : track->timescale;
    for (size_t i = 0; timescale != 0 && i < media_count; ++i) {
        if (work->segments[i].duration == 0) { timescale = 0; }
    }
    struct fmd_input *previous = *input == SIZE_MAX ? NULL : &manifest->inputs[*input];
    if ((timescale == 0 && (previous != NULL || period_start != 0)) ||
        (previous != NULL && (previous->timescale == 0 || previous->format != format))) {
        return fmd_fail(error, FMD_UNSUPPORTED, "DASH Periods require timed segments and compatible formats");
    }
    if (timescale != 0 && !scale_period(previous, period_start, &timescale)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "DASH Period timescales overflow their common scale");
    }
    int64_t period_offset = 0;
    if (period_start != 0) {
        int64_t divisor = gcd(timescale, 10000000);
        int64_t denominator = 10000000 / divisor;
        if (period_start % denominator != 0 ||
            ckd_mul(&period_offset, period_start / denominator, timescale / divisor)) {
            return fmd_fail(error, FMD_UNSUPPORTED, "DASH Period start is not representable in track ticks");
        }
    }
    int64_t offset = 0;
    int64_t factor = timescale == 0 ? 1 : timescale / track->timescale;
    int64_t source_pto;
    if (ckd_mul(&source_pto, track->presentation_time_offset, factor)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "DASH presentation time offset overflows its common scale");
    }
    int64_t presentation_time_offset = source_pto;
    int64_t previous_factor = 1;
    if (previous != NULL) {
        previous_factor = timescale / previous->timescale;
        if (ckd_mul(&presentation_time_offset, previous->presentation_time_offset, previous_factor) ||
            !can_rescale(previous, previous_factor) ||
            ckd_add(&offset, presentation_time_offset, period_offset) ||
            ckd_sub(&offset, offset, source_pto)) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "DASH Period timeline exceeds its tick range");
        }
    } else if (ckd_sub(&presentation_time_offset, presentation_time_offset, period_offset)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "DASH Period timeline exceeds its tick range");
    }
    size_t segment_count = init_count + media_count;
    struct fmd_segment *segments = calloc(segment_count, sizeof(*segments));
    if (segments == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate DASH media segments");
    }
    enum fmd_status status = FMD_OK;
    if (group_format != FMD_INPUT_AUTO) {
        segments[0].has_group_format = true;
        segments[0].group_format = group_format;
    }
    if (init_count != 0) {
        status = copy_request(track->initialization, work->urls, track->url_bytes, &segments[0].request, error);
        segments[0].initialization = true;
        segments[0].sequence = sequence;
    }
    for (size_t i = 0; status == FMD_OK && i < media_count; ++i) {
        mpd_dash_location location = single ? track->media : work->segments[i].resource;
        struct fmd_segment *segment = &segments[init_count + i];
        segment->sequence = sequence;
        status = copy_request(location, work->urls, track->url_bytes, &segment->request, error);
        if (single && status == FMD_OK && init_count != 0 && !segment->request.has_range &&
            segments[0].request.url != NULL && segment->request.url != NULL &&
            strcmp(segments[0].request.url, segment->request.url) == 0) {
            const struct fmd_request *initialization = &segments[0].request;
            uint64_t after_init;
            if (!initialization->has_range || initialization->range_length == 0 ||
                ckd_add(&after_init, initialization->range_offset, initialization->range_length)) {
                status = fmd_fail(error, FMD_MANIFEST_ERROR, "DASH initialization cannot precede an open media range");
            } else {
                segment->request.has_range = true;
                segment->request.range_offset = after_init;
            }
        }
        if (!single && status == FMD_OK) {
            const mpd_dash_plan_segment *source = &work->segments[i];
            int64_t start;
            if (source->duration < 0 || ckd_mul(&start, source->time, factor) ||
                ckd_mul(&segment->duration_ticks, source->duration, factor) ||
                ckd_add(&segment->start_ticks, start, offset)) {
                status = fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH segment timing");
            } else {
                if (source->number >= 0 && (uint64_t)source->number <= SIZE_MAX) {
                    segment->has_segment_id = true;
                    segment->segment_id = (size_t)source->number;
                }
            }
        }
    }
    if (status == FMD_OK) {
        if (previous == NULL) {
            status = fmd_manifest_add_input(manifest, segments, segment_count, format, input, error);
            if (status == FMD_OK) {
                manifest->inputs[*input].timescale = timescale;
                manifest->inputs[*input].presentation_time_offset = timescale == 0 ? 0 : presentation_time_offset;
                return fmd_manifest_add_track(manifest, *input, type, error);
            }
        } else if (segment_count > SIZE_MAX / sizeof(*segments) - previous->segment_count) {
            status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Too many DASH Period segments");
        } else {
            size_t total = previous->segment_count + segment_count;
            struct fmd_segment *combined = realloc((struct fmd_segment *)previous->segments, total * sizeof(*combined));
            if (combined == NULL) {
                status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not append DASH Period segments");
            } else {
                for (size_t i = 0; i < previous->segment_count; ++i) {
                    combined[i].start_ticks *= previous_factor;
                    combined[i].duration_ticks *= previous_factor;
                }
                memcpy(combined + previous->segment_count, segments, segment_count * sizeof(*segments));
                previous->segments = combined;
                previous->segment_count = total;
                previous->presentation_time_offset = presentation_time_offset;
                previous->timescale = timescale;
                free(segments);
                return FMD_OK;
            }
        }
    }
    fmd_manifest_free_segments(segments, segment_count);
    return status;
}

struct dash_audio {
    struct fmd_manifest manifest;
    struct fmd_manifest_job job;
    bool started;
};

struct dash_selection_context {
    struct fmd_manifest *manifest;
    const mpd_dash_snapshot *snapshot;
    const mpd_dash_plan_options *plan;
    const struct fmd_manifest_options *options;
    size_t periods;
    struct dash_audio *audio;
};

static enum fmd_status plan_track(const struct dash_selection_context *context, int32_t ordinal,
                                  enum fmd_media_type type, enum fmd_input_format format,
                                  size_t *input, size_t sequence, int64_t period_start,
                                  struct fmd_error *error)
{
    const mpd_dash_snapshot *snapshot = context->snapshot;
    const mpd_dash_plan_options *plan_options = context->plan;
    uint8_t *scratch = malloc(url_scratch_bytes);
    if (scratch == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate DASH URL scratch");
    }
    mpd_dash_template_part parts[256];
    enum fmd_status status = FMD_OK;
    for (int32_t rows = 256, bytes = 32768;;) {
        mpd_dash_plan_workspace work = {
            .segments = calloc((size_t)rows, sizeof(*work.segments)),
            .segment_capacity = rows,
            .urls = malloc((size_t)bytes),
            .url_capacity = bytes,
            .scratch = scratch,
            .scratch_capacity = url_scratch_bytes,
            .parts = parts,
            .part_capacity = (int32_t)(sizeof(parts) / sizeof(*parts)),
            .runs = calloc((size_t)rows, sizeof(*work.runs)),
            .run_capacity = rows
        };
        int32_t result = MPD_DASH_INVALID;
        if (work.urls == NULL || work.segments == NULL || work.runs == NULL) {
            status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate DASH segment workspace");
        } else {
            mpd_dash_track_plan track;
            result = mpd_dash_plan_ordered_list_snapshot_track_utf8(snapshot, ordinal, plan_options, &work, &track);
            if (result == MPD_DASH_COMPACT_UNSUPPORTED) {
                result = mpd_dash_plan_snapshot_track_with_list_utf8(snapshot, ordinal, plan_options,
                                                                    &work, NULL, &track);
            }
            if (result >= 0) {
                if (track.kind == MPD_DASH_ADDRESS_BASE) {
                    if (track.initialization.length == 0 || (track.index.flags & MPD_DASH_LOCATION_RANGE) == 0) {
                        track.kind = MPD_DASH_ADDRESS_SINGLE;
                    } else {
                        if (type == FMD_VIDEO && context->audio != NULL) {
                            context->audio->started = fmd_start_manifest_job(&context->audio->job);
                        }
                        FMD_SCOPE("manifest.sidx");
                        status = complete_sidx(&track, &work, plan_options, context->options, error);
                        FMD_VALUES(0, status);
                    }
                }
                if (status == FMD_OK) {
                    status = append_track(context->manifest, &track, &work, type, format, input, sequence,
                                          period_start, error);
                }
            } else if (result == MPD_DASH_UNSUPPORTED_DECLARATION) {
                status = fmd_fail(error, FMD_UNSUPPORTED, "Unsupported DASH segment addressing");
            } else if (result != MPD_DASH_CAPACITY) {
                status = fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH representation segment addressing");
            }
        }
        free(work.runs);
        free(work.urls);
        free(work.segments);
        if (result != MPD_DASH_CAPACITY) {
            break;
        }
        if (rows == max_segments && bytes == max_url_bytes) {
            status = fmd_fail(error, FMD_MANIFEST_ERROR, "DASH representation exceeds the segment workspace limit");
            break;
        }
        rows = rows < max_segments ? rows * 2 : rows;
        bytes = bytes < max_url_bytes ? bytes * 2 : bytes;
    }
    free(scratch);
    return status;
}

static enum fmd_status add_selection(const struct dash_selection_context *context,
                                     enum fmd_media_type type, const char *id,
                                     bool required, struct fmd_error *error)
{
    const mpd_dash_snapshot *snapshot = context->snapshot;
    int32_t root = snapshot->document.root;
    size_t input = SIZE_MAX;
    size_t sequence = 0;
    for (int32_t i = root + 1; i < snapshot->names[root].after_token;) {
        if (snapshot->tokens[i].kind != MPD_XML_OPEN) {
            ++i;
            continue;
        }
        int32_t period = i;
        i = snapshot->names[period].after_token;
        if (snapshot->names[period].kind != MPD_DASH_PERIOD) { continue; }
        int32_t selected;
        enum fmd_input_format format;
        enum fmd_status status = select_track(snapshot, period, type, id, &selected, &format, error);
        if (status != FMD_OK) { return status; }
        if (selected < 0) {
            if (sequence == 0 && !required) { return FMD_OK; }
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Requested DASH representation is missing from a Period");
        }
        int64_t start = 0;
        if (context->periods > 1 &&
            mpd_dash_read_period_start_utf8(&snapshot->document, snapshot->tokens, snapshot->names, period, &start) != 1) {
            return fmd_fail(error, FMD_UNSUPPORTED, "DASH Periods require known start times");
        }
        status = plan_track(context, selected, type, format, &input, sequence++, start, error);
        if (status != FMD_OK) { return status; }
    }
    return FMD_OK;
}

static enum fmd_status add_explicit_selections(const struct dash_selection_context *context,
                                               enum fmd_media_type type, const char *const *ids,
                                               size_t count, struct fmd_error *error)
{
    for (size_t i = 0; i < count; ++i) {
        if (ids[i] == NULL || ids[i][0] == '\0') {
            return fmd_fail(error, FMD_INVALID_ARGUMENT, "Empty DASH representation ID");
        }
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(ids[i], ids[j]) == 0) {
                return fmd_fail(error, FMD_INVALID_ARGUMENT, "Duplicate DASH representation ID");
            }
        }
        enum fmd_status status = add_selection(context, type, ids[i], true, error);
        if (status != FMD_OK) { return status; }
    }
    return FMD_OK;
}

static enum fmd_status add_audio(const struct dash_selection_context *context, struct fmd_error *error)
{
    const struct fmd_manifest_options *options = context->options;
    return options->dash_audio_count == 0 ?
        add_selection(context, FMD_AUDIO, options->dash_audio_id,
                      options->select_audio || options->dash_audio_id != NULL, error) :
        add_explicit_selections(context, FMD_AUDIO, options->dash_audio_ids, options->dash_audio_count, error);
}

// Match fmd_manifest_job.run, which also handles mutable playlist fetches.
// cppcheck-suppress constParameterCallback
static enum fmd_status plan_audio(void *opaque, const struct fmd_manifest_options *options, struct fmd_error *error)
{
    FMD_SCOPE("manifest.dash_audio");
    struct dash_selection_context context = *(const struct dash_selection_context *)opaque;
    context.options = options;
    return add_audio(&context, error);
}

/* Only one audio representation can be in flight here. Transfer its
 * segments after the video so completion order never affects track indices. */
static enum fmd_status finish_audio(struct fmd_manifest *manifest, struct dash_audio *audio,
                                    enum fmd_status primary, struct fmd_error *error)
{
    enum fmd_status status = fmd_finish_manifest_job(&audio->job, primary, error);
    if (status == FMD_OK && audio->manifest.input_count != 0) {
        struct fmd_input *source = audio->manifest.inputs;
        size_t index;
        status = fmd_manifest_add_input(manifest, (struct fmd_segment *)source->segments,
                                        source->segment_count, source->format, &index, error);
        if (status == FMD_OK) {
            manifest->inputs[index] = *source;
            audio->manifest.input_count = 0;
            status = fmd_manifest_add_track(manifest, index, FMD_AUDIO, error);
        }
    }
    fmd_manifest_free(&audio->manifest);
    return status;
}

enum fmd_status fmd_dash_build(struct fmd_manifest *manifest, const char *url,
                               const struct fmd_manifest_options *options, struct fmd_error *error)
{
    char *data = NULL;
    char *base = NULL;
    size_t length = 0;
    enum fmd_status status = fmd_manifest_fetch(options, &(struct fmd_request){ .url = url },
                                                &data, &length, &base, error);
    if (status != FMD_OK) {
        return status;
    }
    size_t url_length = strlen(base);
    if (url_length > INT32_MAX) {
        free(data);
        free(base);
        return fmd_fail(error, FMD_MANIFEST_ERROR, "DASH manifest URL is too long");
    }
    mpd_dash_workspace workspace = {0};
    mpd_dash_snapshot snapshot;
    size_t periods = 0;
    status = read_snapshot(data, length, &workspace, &snapshot, error);
    if (status == FMD_OK) {
        status = check_document(&snapshot, &periods, error);
    }
    const mpd_dash_plan_options plan_options = {
        .effective_url = (const uint8_t *)base,
        .effective_url_length = (int32_t)url_length,
        .max_references = max_segments,
        .max_declarations = max_segments
    };
    struct dash_selection_context context = {
        .manifest = manifest, .snapshot = &snapshot, .plan = &plan_options, .options = options, .periods = periods
    };
    struct dash_selection_context sibling = context;
    struct dash_audio audio = {.job = {.run = plan_audio, .context = &sibling, .options = options}};
    if (periods == 1 && !options->select_video && !options->select_audio &&
        options->dash_audio_count <= 1 && options->parallelism != 1 && options->runtime_settings == NULL) {
        sibling.manifest = &audio.manifest;
        context.audio = &audio;
    }
    if (status == FMD_OK && (options->select_video || !options->select_audio)) {
        status = add_selection(&context, FMD_VIDEO, options->dash_video_id,
                               options->select_video || options->dash_video_id != NULL, error);
    }
    if (audio.started) {
        status = finish_audio(manifest, &audio, status, error);
    } else if (status == FMD_OK && (options->select_audio || !options->select_video)) {
        status = add_audio(&context, error);
    }
    if (status == FMD_OK && options->dash_subtitle_count != 0) {
        status = add_explicit_selections(&context, FMD_SUBTITLE, options->dash_subtitle_ids,
                                         options->dash_subtitle_count, error);
    }
    if (status == FMD_OK && manifest->track_count == 0) {
        status = fmd_fail(error, FMD_MANIFEST_ERROR, "DASH manifest has no supported requested representations");
    }
    release_snapshot(&workspace);
    free(data);
    free(base);
    return status;
}

#else

enum fmd_status fmd_dash_build(struct fmd_manifest *manifest, const char *url,
                               const struct fmd_manifest_options *options, struct fmd_error *error)
{
    (void)manifest;
    (void)url;
    (void)options;
    return fmd_fail(error, FMD_UNSUPPORTED, "DASH requires a build configured with the MPDParser.C SDK");
}

#endif
