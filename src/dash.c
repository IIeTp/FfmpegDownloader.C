#include "manifest.h"

#ifdef FMD_HAVE_MPD_PARSER
#include <libavutil/mathematics.h>
#include <media-c/mpd_media.h>
#include <mpd-dash-compact.h>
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

static enum fmd_status check_document(const mpd_dash_snapshot *snapshot, struct fmd_error *error)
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
    size_t periods = 0;
    for (int32_t i = root + 1; i < snapshot->names[root].after_token;) {
        if (snapshot->tokens[i].kind != MPD_XML_OPEN) {
            ++i;
            continue;
        }
        periods += snapshot->names[i].kind == MPD_DASH_PERIOD;
        i = snapshot->names[i].after_token;
    }
    if (periods != 1) {
        return fmd_fail(error, FMD_UNSUPPORTED, "DASH requires exactly one Period");
    }
    return FMD_OK;
}

static bool attribute_matches(const mpd_dash_snapshot *snapshot, int32_t index, const char *value,
                              bool prefix, uint8_t *scratch, int32_t scratch_capacity)
{
    if (index <= 0) {
        return false;
    }
    const mpd_xml_token *token = &snapshot->tokens[index];
    int32_t length = mpd_decode_dash_xml_value_utf8(snapshot->document.source + token->offset,
                                                   token->length, scratch, scratch_capacity, 1);
    const size_t size = strlen(value);
    return length >= 0 && (prefix ? (size_t)length >= size : (size_t)length == size) &&
        memcmp(scratch, value, size) == 0;
}

static enum fmd_status select_tracks(const mpd_dash_snapshot *snapshot, const struct fmd_manifest_options *options,
                                     int32_t selected[2], struct fmd_error *error)
{
    uint8_t scratch[16384];
    const char *ids[] = { options->dash_video_id, options->dash_audio_id };
    bool use_both = !options->select_video && !options->select_audio;
    const bool wanted[] = { use_both || options->select_video, use_both || options->select_audio };
    for (int32_t i = 0; i < snapshot->document.track_count; ++i) {
        const mpd_dash_track *candidate = &snapshot->tracks[i];
        mpd_dash_metadata metadata;
        const mpd_dash_document *document = &snapshot->document;
        if (mpd_dash_track_metadata_utf8(document->source, document->source_length, snapshot->tokens,
                                         snapshot->names, document->token_count, candidate->period,
                                         candidate->adaptation, candidate->representation, &metadata, NULL,
                                         0, scratch, (int32_t)sizeof(scratch)) != 0) {
            return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH representation metadata");
        }
        for (size_t type = 0; type < 2; ++type) {
            if (!wanted[type] || selected[type] >= 0) {
                continue;
            }
            const char *content = type == FMD_VIDEO ? "video" : "audio";
            const char *mime = type == FMD_VIDEO ? "video/" : "audio/";
            if ((attribute_matches(snapshot, metadata.content_type, content, false, scratch,
                                    (int32_t)sizeof(scratch)) ||
                 attribute_matches(snapshot, metadata.mime_type, mime, true, scratch, (int32_t)sizeof(scratch))) &&
                (ids[type] == NULL ||
                 attribute_matches(snapshot, metadata.representation_id, ids[type], false, scratch,
                                    (int32_t)sizeof(scratch)))) {
                selected[type] = i;
            }
        }
        if ((!wanted[FMD_VIDEO] || selected[FMD_VIDEO] >= 0) &&
            (!wanted[FMD_AUDIO] || selected[FMD_AUDIO] >= 0)) {
            break;
        }
    }
    if (selected[FMD_VIDEO] < 0 && wanted[FMD_VIDEO] && (options->select_video || ids[FMD_VIDEO] != NULL)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Requested DASH video representation was not found");
    }
    if (selected[FMD_AUDIO] < 0 && wanted[FMD_AUDIO] && (options->select_audio || ids[FMD_AUDIO] != NULL)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Requested DASH audio representation was not found");
    }
    if (selected[FMD_VIDEO] < 0 && selected[FMD_AUDIO] < 0) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "DASH manifest has no supported A/V representations");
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
    status = fmd_manifest_fetch(options, &request, &data, &length, error);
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

static enum fmd_status append_track(struct fmd_manifest *manifest, const mpd_dash_track_plan *track,
                                    const mpd_dash_plan_workspace *work, enum fmd_media_type type,
                                    struct fmd_error *error)
{
    if (track->presentation_time_offset != 0) {
        return fmd_fail(error, FMD_UNSUPPORTED, "Nonzero DASH presentation time offsets are unsupported");
    }
    bool single = track->kind == MPD_DASH_ADDRESS_SINGLE;
    size_t init_count = track->initialization.length > 0 ? 1u : 0u;
    if (!single && (track->segment_count <= 0 || track->timescale <= 0)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "DASH representation contains no media segments");
    }
    size_t media_count = single ? 1u : (size_t)track->segment_count;
    size_t segment_count = init_count + media_count;
    struct fmd_segment *segments = calloc(segment_count, sizeof(*segments));
    if (segments == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate DASH media segments");
    }
    enum fmd_status status = FMD_OK;
    if (init_count != 0) {
        status = copy_request(track->initialization, work->urls, track->url_bytes, &segments[0].request, error);
        segments[0].initialization = true;
    }
    for (size_t i = 0; status == FMD_OK && i < media_count; ++i) {
        mpd_dash_location location = single ? track->media : work->segments[i].resource;
        struct fmd_segment *segment = &segments[init_count + i];
        status = copy_request(location, work->urls, track->url_bytes, &segment->request, error);
        if (!single && status == FMD_OK) {
            int64_t duration = av_rescale_rnd(work->segments[i].duration, 1000000, track->timescale,
                                              AV_ROUND_NEAR_INF);
            if (duration < 0) {
                status = fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid DASH segment duration");
            } else {
                segment->duration_us = duration;
            }
        }
    }
    size_t input = 0;
    if (status == FMD_OK) {
        status = fmd_manifest_add_input(manifest, segments, segment_count, FMD_INPUT_AUTO, &input, error);
    }
    if (status != FMD_OK) {
        fmd_manifest_free_segments(segments, segment_count);
        return status;
    }
    return fmd_manifest_add_track(manifest, input, type, error);
}

static enum fmd_status plan_track(struct fmd_manifest *manifest, const mpd_dash_snapshot *snapshot,
                                  const mpd_dash_plan_options *plan_options, int32_t ordinal,
                                  enum fmd_media_type type, const struct fmd_manifest_options *options,
                                  struct fmd_error *error)
{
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
                    status = complete_sidx(&track, &work, plan_options, options, error);
                }
                if (status == FMD_OK) {
                    status = append_track(manifest, &track, &work, type, error);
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

enum fmd_status fmd_dash_build(struct fmd_manifest *manifest, const char *url,
                               const struct fmd_manifest_options *options, struct fmd_error *error)
{
    size_t url_length = strlen(url);
    if (url_length > INT32_MAX) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "DASH manifest URL is too long");
    }
    char *data = NULL;
    size_t length = 0;
    enum fmd_status status = fmd_manifest_fetch(options, &(struct fmd_request){ .url = url }, &data, &length, error);
    if (status != FMD_OK) {
        return status;
    }
    mpd_dash_workspace workspace = {0};
    mpd_dash_snapshot snapshot;
    status = read_snapshot(data, length, &workspace, &snapshot, error);
    if (status == FMD_OK) {
        status = check_document(&snapshot, error);
    }
    int32_t selected[2] = { -1, -1 };
    if (status == FMD_OK) {
        status = select_tracks(&snapshot, options, selected, error);
    }
    const mpd_dash_plan_options plan_options = {
        .effective_url = (const uint8_t *)url,
        .effective_url_length = (int32_t)url_length,
        .max_references = max_segments,
        .max_declarations = max_segments
    };
    for (size_t type = 0; status == FMD_OK && type < 2; ++type) {
        if (selected[type] >= 0) {
            status = plan_track(manifest, &snapshot, &plan_options, selected[type], (enum fmd_media_type)type,
                                options, error);
        }
    }
    release_snapshot(&workspace);
    free(data);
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
