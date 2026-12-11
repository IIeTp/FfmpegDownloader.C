#include "preset_internal.h"
#include "fmd_internal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

struct fmd_preset_plan {
    struct preset_allocation *storage;
    struct fmd_plan plan;
    struct fmd_retry_policy retry;
};

static bool matching_name(const char *left, const char *right, bool exact)
{
    return exact ? strcmp(left, right) == 0 : fmd_preset_key_equal(left, right);
}

static const char *field_value(struct preset_fields fields, const char *name, bool exact)
{
    for (size_t i = fields.count; i != 0; --i) {
        const struct fmd_header *field = &fields.items[i - 1];
        if (matching_name(field->name, name, exact)) {
            return field->value;
        }
    }
    return NULL;
}

static struct preset_fields track_fields(struct preset_map map, const char *id)
{
    if (id != NULL) {
        for (size_t i = 0; i < map.count; ++i) {
            if (fmd_preset_key_equal(map.items[i].id, id)) {
                return map.items[i].fields;
            }
        }
    }
    return (struct preset_fields){0};
}

static bool prepared_fields_are_valid(struct preset_fields fields)
{
    if (fields.count > SIZE_MAX / sizeof(*fields.items) || (fields.count != 0 && fields.items == NULL)) {
        return false;
    }
    for (size_t i = 0; i < fields.count; ++i) {
        if (fields.items[i].name == NULL || fields.items[i].value == NULL) {
            return false;
        }
    }
    return true;
}

static size_t add_fields(struct fmd_header *destination, size_t count, struct preset_fields fields, bool exact)
{
    for (size_t i = 0; i < fields.count; ++i) {
        struct fmd_header field = fields.items[i];
        size_t index = 0;
        while (index < count && !matching_name(destination[index].name, field.name, exact)) {
            ++index;
        }
        destination[index] = field;
        count += index == count;
    }
    return count;
}

static enum fmd_status merge_fields(struct fmd_preset_plan *applied, struct preset_fields base,
                                     struct preset_fields overlay, bool exact, struct preset_fields *merged)
{
    if (!prepared_fields_are_valid(base)) {
        return FMD_INVALID_ARGUMENT;
    }
    if (base.count == 0 || overlay.count == 0) {
        *merged = base.count == 0 ? overlay : base;
        return FMD_OK;
    }
    if (overlay.count > SIZE_MAX - base.count) {
        return FMD_OUT_OF_MEMORY;
    }
    struct fmd_header *items = fmd_preset_allocate(&applied->storage, base.count + overlay.count, sizeof(*items));
    if (items == NULL) {
        return FMD_OUT_OF_MEMORY;
    }
    size_t count = add_fields(items, 0, base, exact);
    count = add_fields(items, count, overlay, exact);
    *merged = (struct preset_fields){items, count};
    return FMD_OK;
}

static struct preset_fields headers(struct fmd_http_metadata http)
{
    return (struct preset_fields){http.headers, http.header_count};
}

static struct preset_fields cookies(struct fmd_http_metadata http)
{
    return (struct preset_fields){http.cookies, http.cookie_count};
}

static enum fmd_status merge_http(struct fmd_preset_plan *applied, struct fmd_http_metadata base,
                                  struct fmd_http_metadata overlay, struct fmd_http_metadata *http)
{
    struct preset_fields added_headers, added_cookies;
    enum fmd_status status = merge_fields(applied, headers(base), headers(overlay), false, &added_headers);
    if (status == FMD_OK) {
        status = merge_fields(applied, cookies(base), cookies(overlay), true, &added_cookies);
    }
    if (status == FMD_OK) {
        *http = (struct fmd_http_metadata){
            added_headers.items, added_headers.count, added_cookies.items, added_cookies.count
        };
    }
    return status;
}

static bool inherited_fields_match(struct preset_fields fields, struct preset_fields alternate,
                                    struct preset_fields inherited, bool exact)
{
    for (size_t i = 0; i < fields.count; ++i) {
        const struct fmd_header *field = &fields.items[i];
        const char *value = field_value(alternate, field->name, exact);
        if (value == NULL) {
            value = field_value(inherited, field->name, exact);
        }
        if (value == NULL || strcmp(field_value(fields, field->name, exact), value) != 0) {
            return false;
        }
    }
    return true;
}

static bool same_http(struct fmd_http_metadata left, struct fmd_http_metadata right,
                      struct fmd_http_metadata inherited)
{
    return inherited_fields_match(headers(left), headers(right), headers(inherited), false) &&
        inherited_fields_match(headers(right), headers(left), headers(inherited), false) &&
        inherited_fields_match(cookies(left), cookies(right), cookies(inherited), true) &&
        inherited_fields_match(cookies(right), cookies(left), cookies(inherited), true);
}

static uint32_t requested_flags(const struct fmd_preset *preset, const char *id)
{
    uint32_t flags = 0;
    for (size_t i = 0; i < preset_flag_count; ++i) {
        struct preset_ids ids = preset->flags[i];
        for (size_t j = 0; j < ids.count; ++j) {
            if (fmd_preset_key_equal(ids.items[j], id)) {
                flags |= fmd_preset_track_flags[i];
                break;
            }
        }
    }
    return flags;
}

static const struct fmd_track *find_track(const struct fmd_plan *prepared, const char *id)
{
    const struct fmd_track *found = NULL;
    for (size_t i = 0; i < prepared->track_count; ++i) {
        const struct fmd_track *track = &prepared->tracks[i];
        if (track->track_id != NULL && fmd_preset_key_equal(track->track_id, id)) {
            if (found != NULL) {
                return NULL;
            }
            found = track;
        }
    }
    return found;
}

static enum fmd_status apply_session(const struct fmd_preset *preset, const struct fmd_plan *prepared,
                                     struct fmd_preset_plan *applied)
{
    struct fmd_plan *result = &applied->plan;
    const struct fmd_plan *defaults = &preset->defaults;
    *result = *prepared;
    result->container = defaults->container;
    if (preset->has_output) {
        result->output_path = NULL;
        result->output_directory = defaults->output_directory;
        result->output_file_name = defaults->output_file_name;
    }
    result->parallelism = defaults->parallelism;
    result->bandwidth_bytes_per_second = defaults->bandwidth_bytes_per_second;
    result->subtitle_codec = defaults->subtitle_codec;
    result->http_options = &preset->http_options;
    result->cover_arts = defaults->cover_arts;
    result->cover_art_count = defaults->cover_art_count;
    result->chapters = defaults->chapters;
    result->chapter_count = defaults->chapter_count;
    applied->retry = preset->retry;
    if (prepared->retry_policy != NULL) {
        applied->retry.fallback = prepared->retry_policy->fallback;
        applied->retry.fallback_context = prepared->retry_policy->fallback_context;
    }
    result->retry_policy = &applied->retry;

    struct preset_fields metadata, mux;
    enum fmd_status status = merge_http(applied, prepared->http, defaults->http, &result->http);
    if (status == FMD_OK) {
        status = merge_fields(applied, (struct preset_fields){prepared->metadata, prepared->metadata_count},
                              (struct preset_fields){defaults->metadata, defaults->metadata_count}, false, &metadata);
    }
    if (status == FMD_OK) {
        status = merge_fields(applied, (struct preset_fields){prepared->mux_options, prepared->mux_option_count},
                              (struct preset_fields){defaults->mux_options, defaults->mux_option_count}, false, &mux);
    }
    if (status == FMD_OK) {
        result->metadata = metadata.items;
        result->metadata_count = metadata.count;
        result->mux_options = mux.items;
        result->mux_option_count = mux.count;
    }
    return status;
}

static enum fmd_status apply_track(const struct fmd_preset *preset, struct fmd_preset_plan *applied,
                                   struct fmd_track *track, struct fmd_input *input)
{
    if (track->type == FMD_SUBTITLE) {
        track->subtitle_codec = NULL;
    }
    const char *id = track->track_id;
    if (id == NULL) {
        return FMD_OK;
    }
    const char *name = field_value(preset->names, id, false);
    const char *language = field_value(preset->languages, id, false);
    track->title = name != NULL ? name : track->title;
    track->language = language != NULL ? language : track->language;
    uint32_t flags = requested_flags(preset, id);
    track->flags |= flags;
    track->clear_flags &= ~flags;
    struct preset_fields metadata;
    enum fmd_status status = merge_fields(applied, (struct preset_fields){track->metadata, track->metadata_count},
                                          track_fields(preset->track_metadata, id), false, &metadata);
    if (status != FMD_OK) {
        return status;
    }
    track->metadata = metadata.items;
    track->metadata_count = metadata.count;
    struct preset_fields new_headers = track_fields(preset->track_headers, id);
    struct preset_fields new_cookies = track_fields(preset->track_cookies, id);
    return merge_http(applied, input->http,
                      (struct fmd_http_metadata){new_headers.items, new_headers.count, new_cookies.items, new_cookies.count},
                      &input->http);
}

static enum fmd_status apply_tracks(const struct fmd_preset *preset, const struct fmd_plan *prepared,
                                    struct fmd_preset_plan *applied, struct fmd_error *error)
{
    const struct fmd_preset_info *info = &preset->info;
    size_t track_count = info->selected_track_count == 0 ? prepared->track_count : info->selected_track_count;
    size_t input_capacity = prepared->input_count < track_count ? prepared->input_count : track_count;
    struct fmd_input *inputs = fmd_preset_allocate(&applied->storage, input_capacity, sizeof(*inputs));
    struct fmd_track *tracks = fmd_preset_allocate(&applied->storage, track_count, sizeof(*tracks));
    size_t *remap = fmd_preset_allocate(&applied->storage, prepared->input_count, sizeof(*remap));
    if (inputs == NULL || tracks == NULL || remap == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate preset track selection");
    }

    size_t input_count = 0;
    for (size_t i = 0; i < track_count; ++i) {
        const struct fmd_track *selected = info->selected_track_count == 0 ? &prepared->tracks[i] :
            find_track(prepared, info->selected_track_ids[i]);
        if (selected == NULL) {
            return fmd_fail(error, FMD_INVALID_ARGUMENT, "Preset selected an unknown or ambiguous track id");
        }
        if (selected->input_index >= prepared->input_count) {
            return fmd_fail(error, FMD_INVALID_ARGUMENT, "Prepared track has an invalid physical input");
        }
        size_t old_input = selected->input_index;
        struct fmd_input input = prepared->inputs[old_input];
        if (!prepared_fields_are_valid(headers(input.http)) || !prepared_fields_are_valid(cookies(input.http))) {
            return fmd_fail(error, FMD_INVALID_ARGUMENT, "Prepared physical input has invalid HTTP fields");
        }
        tracks[i] = *selected;
        enum fmd_status status = apply_track(preset, applied, &tracks[i], &input);
        if (status != FMD_OK) {
            return fmd_fail(error, status, "Could not apply preset track settings");
        }
        size_t mapped = remap[old_input];
        if (mapped == 0) {
            inputs[input_count++] = input;
            mapped = remap[old_input] = input_count;
        } else if (!same_http(inputs[mapped - 1].http, input.http, applied->plan.http)) {
            return fmd_fail(error, FMD_INVALID_ARGUMENT, "Preset has conflicting HTTP fields for a shared input");
        }
        tracks[i].input_index = mapped - 1;
    }
    applied->plan.tracks = tracks;
    applied->plan.track_count = track_count;
    applied->plan.inputs = inputs;
    applied->plan.input_count = input_count;
    return fmd_validate_plan(&applied->plan, error);
}

enum fmd_status fmd_preset_apply(const struct fmd_preset *preset, const struct fmd_plan *prepared,
                                 struct fmd_preset_plan **applied, struct fmd_error *error)
{
    if (error != NULL) {
        *error = (struct fmd_error){0};
    }
    if (applied == NULL) {
        return fmd_fail(error, FMD_INVALID_ARGUMENT, "Missing prepared preset output");
    }
    *applied = NULL;
    enum fmd_status runtime = fmd_require_ffmpeg(error);
    if (runtime != FMD_OK) {
        return runtime;
    }
    if (preset == NULL || prepared == NULL || prepared->tracks == NULL || prepared->track_count == 0 ||
        prepared->track_count > INT_MAX || prepared->track_count > SIZE_MAX / sizeof(*prepared->tracks) ||
        prepared->inputs == NULL || prepared->input_count == 0 ||
        prepared->input_count > SIZE_MAX / sizeof(*prepared->inputs) ||
        preset->info.selected_track_count > prepared->track_count) {
        return fmd_fail(error, FMD_INVALID_ARGUMENT, "Preset requires a prepared media plan");
    }
    struct fmd_preset_plan *created = calloc(1, sizeof(*created));
    if (created == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate prepared preset");
    }
    enum fmd_status status = apply_session(preset, prepared, created);
    if (status != FMD_OK) {
        status = fmd_fail(error, status, "Could not apply preset session settings");
    } else {
        status = apply_tracks(preset, prepared, created, error);
    }
    if (status != FMD_OK) {
        fmd_preset_plan_release(created);
        return status;
    }
    *applied = created;
    return FMD_OK;
}

const struct fmd_plan *fmd_preset_plan_get(const struct fmd_preset_plan *applied)
{
    return applied == NULL ? NULL : &applied->plan;
}

void fmd_preset_plan_release(struct fmd_preset_plan *applied)
{
    if (applied != NULL) {
        fmd_preset_free_allocations(applied->storage);
        free(applied);
    }
}
