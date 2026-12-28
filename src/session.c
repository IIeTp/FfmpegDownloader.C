#include "fmd_internal.h"
#include "naming.h"
#include <limits.h>

#include <stdlib.h>
#include <string.h>

#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include "ffmpeg_api.h"

static atomic_uint_fast64_t next_session_id = 1;

enum fmd_status fmd_fail(struct fmd_error *error, enum fmd_status status, const char *message)
{
    if (error != NULL) {
        error->code = status;
        (void)snprintf(error->message, sizeof(error->message), "%s", message);
    }
    return status;
}

bool fmd_cancelled(const struct fmd_plan *plan)
{
    return plan->is_cancelled != NULL && plan->is_cancelled(plan->cancel_context);
}

static bool field_name(const char *name)
{
    if (name == NULL || *name == '\0') {
        return false;
    }
    return name[strspn(name, "!#$%&'*+-.^_`|~0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz")] == '\0';
}

static int compare_header_names(const char *left, const char *right)
{
    for (;;) {
        unsigned char a = (unsigned char)*left++;
        unsigned char b = (unsigned char)*right++;
        if (a >= 'A' && a <= 'Z') { a += 'a' - 'A'; }
        if (b >= 'A' && b <= 'Z') { b += 'a' - 'A'; }
        if (a != b || a == '\0') {
            return (a > b) - (a < b);
        }
    }
}

static bool case_equal(const char *left, const char *right)
{
    return compare_header_names(left, right) == 0;
}

static bool field_value(const char *value, bool cookie)
{
    if (value == NULL) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)value; *p != 0; ++p) {
        if ((*p < 32 && *p != '\t') || *p == 127 || (cookie && (*p <= ' ' || *p == ';' || *p == ','))) {
            return false;
        }
    }
    return true;
}

static bool valid_fields(const struct fmd_header *fields, size_t count, bool cookies)
{
    if (count != 0 && fields == NULL) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        const char *name = fields[i].name;
        if (!field_name(name) || !field_value(fields[i].value, cookies)) {
            return false;
        }
        if (!cookies && (case_equal(name, "Host") || case_equal(name, "Range") || case_equal(name, "If-Range") ||
                         case_equal(name, "Content-Length") || case_equal(name, "Transfer-Encoding"))) {
            return false;
        }
    }
    return true;
}

bool fmd_valid_http_metadata(const struct fmd_http_metadata *metadata)
{
    return valid_fields(metadata->headers, metadata->header_count, false) &&
        valid_fields(metadata->cookies, metadata->cookie_count, true);
}

static size_t add_fields(struct fmd_header *dest, size_t count, const struct fmd_header *fields,
                         size_t length, bool cookies)
{
    for (size_t i = 0; i < length; ++i) {
        size_t index = 0;
        while (index < count) {
            bool same = cookies ? strcmp(dest[index].name, fields[i].name) == 0 :
                case_equal(dest[index].name, fields[i].name);
            if (same) {
                break;
            }
            ++index;
        }
        dest[index] = fields[i];
        if (index == count) {
            ++count;
        }
    }
    return count;
}

bool fmd_prepare_request(struct fmd_request *request, const struct fmd_http_metadata *session,
                         const struct fmd_http_metadata *input, struct fmd_header **owned)
{
    if (session->header_count == 0 && session->cookie_count == 0 &&
        input->header_count == 0 && input->cookie_count == 0) {
        return true;
    }
    unsigned _BitInt(128) headers = (unsigned _BitInt(128))session->header_count + input->header_count + request->header_count;
    unsigned _BitInt(128) cookies = (unsigned _BitInt(128))session->cookie_count + input->cookie_count + request->cookie_count;
    if (headers + cookies > SIZE_MAX / sizeof(**owned)) {
        return false;
    }
    *owned = malloc((size_t)(headers + cookies) * sizeof(**owned));
    if (*owned == NULL) {
        return false;
    }
    struct fmd_header *merged_headers = *owned;
    struct fmd_header *merged_cookies = *owned + (size_t)headers;
    size_t count = add_fields(merged_headers, 0, session->headers, session->header_count, false);
    count = add_fields(merged_headers, count, input->headers, input->header_count, false);
    request->header_count = add_fields(merged_headers, count, request->headers, request->header_count, false);
    request->headers = merged_headers;
    count = add_fields(merged_cookies, 0, session->cookies, session->cookie_count, true);
    count = add_fields(merged_cookies, count, input->cookies, input->cookie_count, true);
    request->cookie_count = add_fields(merged_cookies, count, request->cookies, request->cookie_count, true);
    request->cookies = merged_cookies;
    return true;
}

bool fmd_valid_http_options(const struct fmd_http_options *options)
{
    if (options == NULL) {
        return true;
    }
    if (options->proxy_url != NULL && !fmd_valid_http_url(options->proxy_url)) {
        return false;
    }
    const char *agent = options->user_agent;
    return agent == NULL || (agent[strspn(agent, " ")] != '\0' && strchr(agent, '\t') == NULL && field_value(agent, false));
}

bool fmd_valid_request(const struct fmd_request *request)
{
    if (!fmd_valid_http_url(request->url)) {
        return false;
    }
    if (!valid_fields(request->headers, request->header_count, false) ||
        !valid_fields(request->cookies, request->cookie_count, true) ||
        (request->if_range != NULL && !field_value(request->if_range, false))) {
        return false;
    }
    if (!request->has_range) {
        return request->range_offset == 0 && request->range_length == 0;
    }
    return !request->probe_range && (request->range_length == 0 ||
        (request->range_offset <= UINT64_MAX - (request->range_length - 1) &&
         (request->expected_length == 0 || request->expected_length == request->range_length)));
}

static bool signed_ticks(int64_t start, int64_t duration, int64_t offset, int64_t *value)
{
    signed _BitInt(128) ticks = (signed _BitInt(128))start + duration - offset;
    if (ticks > INT64_MAX || ticks < INT64_MIN) {
        return false;
    }
    *value = (int64_t)ticks;
    return true;
}

struct segment_identity {
    size_t sequence;
    size_t id;
};

static int compare_ids(const void *left, const void *right)
{
    const struct segment_identity *a = left;
    const struct segment_identity *b = right;
    if (a->sequence != b->sequence) {
        return (a->sequence > b->sequence) - (a->sequence < b->sequence);
    }
    return (a->id > b->id) - (a->id < b->id);
}

static bool valid_ids(const struct fmd_input *input)
{
    size_t count = input->segment_count;
    bool explicit_ids = false;
    for (size_t i = 0; i < count && !explicit_ids; ++i) {
        explicit_ids = input->segments[i].has_segment_id;
    }
    if (!explicit_ids) {
        return true;
    }
    struct segment_identity *ids = malloc(count * sizeof(*ids));
    if (ids == NULL) {
        return false;
    }
    size_t media_count = 0;
    for (size_t i = 0; i < count; ++i) {
        const struct fmd_segment *segment = &input->segments[i];
        if (!segment->initialization) {
            ids[media_count++] = (struct segment_identity){segment->sequence, segment->has_segment_id ? segment->segment_id : i};
        }
    }
    qsort(ids, media_count, sizeof(*ids), compare_ids);
    bool unique = true;
    for (size_t i = 1; i < media_count && unique; ++i) {
        unique = compare_ids(&ids[i], &ids[i - 1]) != 0;
    }
    free(ids);
    return unique;
}

static bool valid_metadata(const struct fmd_header *fields, size_t count)
{
    if (count > SIZE_MAX / sizeof(*fields) || (count != 0 && fields == NULL)) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (fields[i].name == NULL || *fields[i].name == '\0' || fields[i].value == NULL) {
            return false;
        }
    }
    return true;
}

const char *fmd_container_extension(const char *container)
{
    if (container == NULL || strcmp(container, "matroska") == 0) {
        return ".mkv";
    }
    if (strcmp(container, "webm") == 0) {
        return ".webm";
    }
    if (strcmp(container, "mp4") == 0) {
        return ".mp4";
    }
    return strcmp(container, "mov") == 0 ? ".mov" : NULL;
}

static bool valid_output_name(const struct fmd_plan *plan, const char *extension)
{
    const char *filename = plan->output_file_name;
    if (plan->output_path != NULL) {
        if (filename != NULL || plan->output_directory != NULL) {
            return false;
        }
        filename = plan->output_path;
        for (const char *p = filename; *p != '\0'; ++p) {
            if (*p == '/' || *p == '\\') {
                filename = p + 1;
            }
        }
    } else if (filename == NULL) {
        return true;
    } else if (strpbrk(filename, "/\\:") != NULL) {
        return false;
    }
    const char *supplied_extension = strrchr(filename, '.');
    return *filename != '\0' && (supplied_extension != NULL ? case_equal(supplied_extension, extension) :
                               plan->output_path != NULL);
}

bool fmd_valid_output(const struct fmd_plan *plan)
{
    const char *extension = fmd_container_extension(plan->container);
    if (extension == NULL || !valid_output_name(plan, extension) ||
        plan->chapter_count > UINT_MAX || plan->attachment_count > UINT_MAX || plan->cover_art_count > UINT_MAX ||
        (plan->cover_art_count != 0 && strcmp(extension, ".mkv") != 0 && strcmp(extension, ".webm") != 0) ||
        (plan->chapter_count != 0 && plan->chapters == NULL) ||
        (plan->attachment_count != 0 && (plan->attachments == NULL || strcmp(extension, ".mkv") != 0)) ||
        (plan->cover_art_count != 0 && plan->cover_arts == NULL) ||
        !valid_metadata(plan->metadata, plan->metadata_count) ||
        !valid_metadata(plan->tags, plan->tag_count) ||
        (plan->output_naming != NULL &&
         (!valid_metadata(plan->output_naming->media_metadata, plan->output_naming->media_metadata_count) ||
          !valid_metadata(plan->output_naming->template_fields, plan->output_naming->template_field_count))) ||
        !valid_metadata(plan->mux_options, plan->mux_option_count)) {
        return false;
    }
    for (size_t i = 0; i < plan->chapter_count; ++i) {
        const struct fmd_chapter *chapter = &plan->chapters[i];
        if (chapter->start_us < 0 || (chapter->end_us != -1 && chapter->end_us < chapter->start_us) ||
            chapter->title == NULL || chapter->uid < 0 ||
            !valid_metadata(chapter->tags, chapter->tag_count) ||
            (chapter->tag_count != 0 && strcmp(extension, ".mkv") != 0)) {
            return false;
        }
        if (chapter->uid == 0) {
            continue;
        }
        if ((strcmp(extension, ".mkv") != 0 && strcmp(extension, ".webm") != 0) ||
            ((uint64_t)chapter->uid <= plan->chapter_count && plan->chapters[(size_t)chapter->uid - 1].uid == 0)) {
            return false;
        }
        for (size_t previous = 0; previous < i; ++previous) {
            if (plan->chapters[previous].uid == chapter->uid) {
                return false;
            }
        }
    }
    for (size_t i = 0; i < plan->attachment_count; ++i) {
        if (!fmd_valid_attachment(&plan->attachments[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < plan->cover_art_count; ++i) {
        if (!fmd_valid_cover_art(&plan->cover_arts[i])) {
            return false;
        }
    }
    return true;
}

struct prepared_demuxer {
    const char *name;
    enum fmd_input_format format;
};

static const struct prepared_demuxer *find_prepared_demuxer(const char *name)
{
    static const struct prepared_demuxer demuxers[] = {
        {"mov", FMD_INPUT_FMP4}, {"mp4", FMD_INPUT_FMP4}, {"mpegts", FMD_INPUT_MPEGTS},
        {"webvtt", FMD_INPUT_WEBVTT}, {"srt", FMD_INPUT_SRT}, {"ass", FMD_INPUT_AUTO},
        {"matroska", FMD_INPUT_AUTO}, {"webm", FMD_INPUT_AUTO}, {"aac", FMD_INPUT_AUTO},
        {"mp3", FMD_INPUT_AUTO}, {"flac", FMD_INPUT_AUTO}, {"wav", FMD_INPUT_AUTO}
    };
    if (name != NULL) {
        for (size_t i = 0; i < sizeof(demuxers) / sizeof(*demuxers); ++i) {
            if (strcmp(demuxers[i].name, name) == 0) {
                return &demuxers[i];
            }
        }
    }
    return NULL;
}

static bool valid_input_format(enum fmd_input_format format)
{
    return format >= FMD_INPUT_AUTO && format <= FMD_INPUT_SRT;
}

static bool valid_group_format(const struct fmd_input *input, const struct fmd_segment *segment, bool head,
                               bool encrypted)
{
    if (!segment->has_group_format && segment->group_format != FMD_INPUT_AUTO) {
        return false;
    }
    if (!head) {
        return !segment->has_group_format && segment->group_demuxer == NULL;
    }
    if ((segment->has_group_format && !valid_input_format(segment->group_format)) ||
        (segment->has_group_format && segment->group_demuxer != NULL)) {
        return false;
    }
    const struct prepared_demuxer *named = find_prepared_demuxer(segment->group_demuxer);
    if (segment->group_demuxer != NULL && named == NULL) {
        return false;
    }
    enum fmd_input_format format = segment->has_group_format ? segment->group_format : input->format;
    if (encrypted) {
        return named != NULL ? named->format == FMD_INPUT_FMP4 :
            format == FMD_INPUT_AUTO || format == FMD_INPUT_FMP4;
    }
    return true;
}

static bool empty_input(const struct fmd_input *input)
{
    return input->segment_count == 0 || (input->segment_count == 1 && input->segments[0].initialization);
}

static bool fits_in_microseconds(int64_t start, int64_t end, int64_t timescale)
{
    if (timescale > 1000000) {
        return true;
    }
    // The mux uses truncation toward zero and reserves INT64_MIN for invalid timestamps.
    signed _BitInt(128) lower = (signed _BitInt(128))INT64_MIN * timescale;
    signed _BitInt(128) upper = ((signed _BitInt(128))INT64_MAX + 1) * timescale;
    return (signed _BitInt(128))start * 1000000 > lower &&
        (signed _BitInt(128))end * 1000000 < upper;
}

static bool valid_video_rational(struct fmd_rational value)
{
    return (value.numerator == 0 && value.denominator == 0) ||
        (value.numerator > 0 && value.denominator > 0);
}

static bool valid_track_parameters(const struct fmd_plan *plan, const struct fmd_track *track)
{
    uint32_t roles = track->flags & (FMD_TRACK_TEXT_DESCRIPTIONS | FMD_TRACK_CAPTIONS | FMD_TRACK_TIMED_METADATA);
    if (roles != 0) {
        bool webm = plan->container != NULL && strcmp(plan->container, "webm") == 0;
        bool matroska = plan->container == NULL || strcmp(plan->container, "matroska") == 0;
        if (track->type != FMD_SUBTITLE || (roles & (roles - 1)) != 0 ||
            (!webm && (!matroska || roles != FMD_TRACK_TEXT_DESCRIPTIONS))) {
            return false;
        }
    }
    if ((track->flags & (FMD_TRACK_ORIGINAL | FMD_TRACK_DUBBED)) == (FMD_TRACK_ORIGINAL | FMD_TRACK_DUBBED) ||
        !valid_video_rational(track->sample_aspect_ratio) || !valid_video_rational(track->frame_rate) ||
        (track->type != FMD_VIDEO &&
         (track->sample_aspect_ratio.numerator != 0 || track->frame_rate.numerator != 0))) {
        return false;
    }
    return track->codec_parameters == NULL || fmd_valid_codec_parameters(plan, track);
}

static bool valid_plan(const struct fmd_plan *plan)
{
    if (plan == NULL ||
        plan->inputs == NULL || plan->input_count == 0 || plan->tracks == NULL || plan->track_count == 0 ||
        plan->input_count > SIZE_MAX / sizeof(struct fmd_input_data) ||
        plan->track_count > INT_MAX || plan->track_count > SIZE_MAX / sizeof(struct fmd_track_state) ||
        plan->transport == NULL || plan->transport->fetch == NULL || !fmd_valid_output(plan) ||
        !fmd_valid_cenc_table(plan) ||
        (plan->subtitle_codec != NULL && plan->subtitle_codec[0] == '\0') ||
        !fmd_valid_http_metadata(&plan->http) || !fmd_valid_http_options(plan->http_options) ||
        ((plan->watch_runtime == NULL) != (plan->unwatch_runtime == NULL)) ||
        (plan->watch_runtime != NULL && plan->runtime_settings == NULL)) {
        return false;
    }

    size_t work_count = 0;
    for (size_t i = 0; i < plan->input_count; i++) {
        const struct fmd_input *input = &plan->inputs[i];
        if ((input->segment_count != 0 && input->segments == NULL) ||
            input->segment_count > SIZE_MAX / sizeof(struct fmd_ready_segment) ||
            input->segment_count > SIZE_MAX - work_count ||
            !valid_input_format(input->format) ||
            input->timescale < 0 || (input->timescale == 0 && input->presentation_time_offset != 0) ||
            (input->presentation_time_offset > 0 &&
             av_rescale_rnd(input->presentation_time_offset, 1000000, input->timescale, AV_ROUND_NEAR_INF) < 0) ||
            !fmd_valid_http_metadata(&input->http) ||
            (input->decryption_key != NULL && !fmd_valid_cenc_key(input->decryption_key))) {
            return false;
        }
        work_count += input->segment_count;
        int64_t end_us = 0;
        int64_t previous_start = INT64_MIN;
        for (size_t j = 0; j < input->segment_count; ++j) {
            const struct fmd_segment *segment = &input->segments[j];
            bool new_sequence = j == 0 || input->segments[j - 1].sequence != segment->sequence;
            if (!fmd_valid_request(&segment->request) ||
                !valid_group_format(input, segment, new_sequence, input->decryption_key != NULL) ||
                segment->duration_us < 0 || segment->duration_ticks < 0 ||
                (segment->initialization &&
                 (!new_sequence || segment->duration_us != 0 || segment->duration_ticks != 0 ||
                  (input->segment_count != 1 && (j + 1 == input->segment_count ||
                   input->segments[j + 1].sequence != segment->sequence))))) {
                return false;
            }
            if (!segment->initialization && input->timescale != 0) {
                int64_t start;
                if (segment->duration_ticks == 0 || segment->start_ticks < previous_start ||
                    segment->start_ticks > INT64_MAX - segment->duration_ticks ||
                    !signed_ticks(segment->start_ticks, 0, input->presentation_time_offset, &start) ||
                    !signed_ticks(segment->start_ticks, segment->duration_ticks, input->presentation_time_offset, &end_us) ||
                    !fits_in_microseconds(start, end_us, input->timescale)) {
                    return false;
                }
                previous_start = segment->start_ticks;
            } else if (input->timescale == 0) {
                if (segment->duration_us > INT64_MAX - end_us) {
                    return false;
                }
                end_us += segment->duration_us;
            }
        }
        if (!valid_ids(input)) {
            return false;
        }
    }
    const uint32_t known_flags = FMD_TRACK_DEFAULT | FMD_TRACK_FORCED | FMD_TRACK_HEARING_IMPAIRED |
        FMD_TRACK_AUDIO_DESCRIPTION | FMD_TRACK_COMMENTARY | FMD_TRACK_ORIGINAL | FMD_TRACK_DUBBED |
        FMD_TRACK_TEXT_DESCRIPTIONS | FMD_TRACK_CAPTIONS | FMD_TRACK_TIMED_METADATA;
    bool media = false;
    for (size_t i = 0; i < plan->track_count; i++) {
        const struct fmd_track *track = &plan->tracks[i];
        if (track->input_index >= plan->input_count ||
            (track->has_stream_index ? track->stream_index < 0 : track->stream_index != 0) ||
            (track->type != FMD_VIDEO && track->type != FMD_AUDIO && track->type != FMD_SUBTITLE) ||
            (track->type != FMD_SUBTITLE && empty_input(&plan->inputs[track->input_index])) ||
            (track->track_id != NULL && *track->track_id == '\0') ||
            (track->key_id != NULL &&
             (!fmd_valid_cenc_key(track->key_id) ||
              (plan->content_key_count == 0 && plan->inputs[track->input_index].decryption_key == NULL))) ||
            ((track->coded_width != 0 || track->coded_height != 0) &&
             (track->type != FMD_VIDEO || track->coded_width <= 0 || track->coded_height <= 0)) ||
            (track->subtitle_codec != NULL && (track->type != FMD_SUBTITLE || track->subtitle_codec[0] == '\0')) ||
            ((track->flags | track->clear_flags) & ~known_flags) != 0 || (track->flags & track->clear_flags) != 0 ||
            !valid_track_parameters(plan, track) ||
            !valid_metadata(track->metadata, track->metadata_count) ||
            !valid_metadata(track->mux_metadata, track->mux_metadata_count) ||
            (track->output_naming != NULL &&
             !valid_metadata(track->output_naming->template_fields, track->output_naming->template_field_count)) ||
            !valid_metadata(track->tags, track->tag_count)) {
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            const struct fmd_track *other = &plan->tracks[j];
            if (track->track_id != NULL && other->track_id != NULL &&
                fmd_utf8_case_equal(track->track_id, other->track_id)) {
                return false;
            }
            if (other->input_index == track->input_index &&
                ((track->has_stream_index && other->has_stream_index && other->stream_index == track->stream_index) ||
                 (other->type == track->type && (!other->has_stream_index || !track->has_stream_index)))) {
                return false;
            }
        }
        media |= track->type != FMD_SUBTITLE;
    }
    for (size_t i = 0; i < plan->input_count; i++) {
        size_t track = 0;
        while (track < plan->track_count && plan->tracks[track].input_index != i) {
            track++;
        }
        if (track == plan->track_count && !empty_input(&plan->inputs[i])) {
            return false;
        }
    }
    return media;
}

static void release_inputs(const struct fmd_plan *plan, struct fmd_input_data *inputs, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        av_free(inputs[i].cenc.keys);
        if (inputs[i].segments == NULL) {
            continue;
        }
        for (size_t j = 0; j < plan->inputs[i].segment_count; j++) {
            fmd_release_blocks(inputs[i].segments[j].published.head);
        }
        free(inputs[i].segments);
    }
    free(inputs);
}

struct initialization_reference {
    const struct fmd_request *request;
    size_t ordinal;
};

static int compare_number(uint64_t left, uint64_t right)
{
    return (left > right) - (left < right);
}

static int compare_fields(const struct fmd_header *left, size_t left_count, const struct fmd_header *right,
                          size_t right_count, bool cookies)
{
    int comparison = compare_number(left_count, right_count);
    for (size_t i = 0; comparison == 0 && i < left_count; ++i) {
        comparison = cookies ? strcmp(left[i].name, right[i].name) : compare_header_names(left[i].name, right[i].name);
        if (comparison == 0) {
            comparison = strcmp(left[i].value, right[i].value);
        }
    }
    return comparison;
}

static int compare_initialization_requests(const struct fmd_request *left, const struct fmd_request *right)
{
    int comparison = strcmp(left->url, right->url);
    if (comparison == 0) { comparison = compare_number(left->has_range, right->has_range); }
    if (comparison == 0) { comparison = compare_number(left->probe_range, right->probe_range); }
    if (comparison == 0) { comparison = compare_number(left->range_offset, right->range_offset); }
    if (comparison == 0) { comparison = compare_number(left->range_length, right->range_length); }
    if (comparison == 0) { comparison = compare_number(left->expected_length, right->expected_length); }
    if (comparison == 0 && left->if_range != right->if_range) {
        comparison = left->if_range == NULL ? -1 : right->if_range == NULL ? 1 : strcmp(left->if_range, right->if_range);
    }
    if (comparison == 0) {
        comparison = compare_fields(left->headers, left->header_count, right->headers, right->header_count, false);
    }
    if (comparison == 0) {
        comparison = compare_fields(left->cookies, left->cookie_count, right->cookies, right->cookie_count, true);
    }
    return comparison;
}

static int compare_initializations(const void *left, const void *right)
{
    const struct initialization_reference *a = left;
    const struct initialization_reference *b = right;
    int comparison = compare_initialization_requests(a->request, b->request);
    return comparison != 0 ? comparison : compare_number(a->ordinal, b->ordinal);
}

static bool prepare_initialization_reuse(const struct fmd_input *descriptor, struct fmd_input_data *input)
{
    size_t count = 0;
    for (size_t ordinal = 0; ordinal < descriptor->segment_count; ++ordinal) {
        count += descriptor->segments[ordinal].initialization;
    }
    if (count < 2) {
        return true;
    }
    if (count > SIZE_MAX / sizeof(struct initialization_reference)) {
        return false;
    }
    struct initialization_reference *entries = malloc(count * sizeof(*entries));
    if (entries == NULL) {
        return false;
    }
    size_t index = 0;
    for (size_t ordinal = 0; ordinal < descriptor->segment_count; ++ordinal) {
        const struct fmd_segment *segment = &descriptor->segments[ordinal];
        if (segment->initialization) {
            entries[index++] = (struct initialization_reference){&segment->request, ordinal};
        }
    }
    // Every comparison is within one input, so input/session HTTP defaults are shared.
    qsort(entries, count, sizeof(*entries), compare_initializations);
    for (size_t i = 1; i < count; ++i) {
        if (compare_initialization_requests(entries[i - 1].request, entries[i].request) == 0) {
            size_t ordinal = entries[i].ordinal;
            input->segments[entries[i - 1].ordinal].next_initialization_alias = ordinal;
            input->segments[ordinal].initialization_alias = true;
            ++input->initialization_aliases;
        }
    }
    free(entries);
    return true;
}

void fmd_mux_track_accepted(struct fmd_session *session, size_t track_index, int64_t end_us)
{
    fmd_lock(&session->mutex);
    struct fmd_track_state *state = &session->track_states[track_index];
    if (!state->started || state->accepted_end < end_us) {
        state->accepted_end = end_us;
        state->started = true;
    }
    fmd_unlock(&session->mutex);
}

void fmd_mux_track_ended(struct fmd_session *session, size_t track_index)
{
    fmd_lock(&session->mutex);
    session->track_states[track_index].ended = true;
    fmd_signal(&session->changed);
    fmd_unlock(&session->mutex);
}

void fmd_mux_input_ended(struct fmd_session *session, size_t input_index)
{
    fmd_lock(&session->mutex);
    struct fmd_input_data *input = &session->inputs[input_index];
    input->ended = true;
    input->demand = SIZE_MAX;
    ++input->demand_generation;
    fmd_signal(&session->changed);
    fmd_unlock(&session->mutex);
}

static void snapshot_progress(const struct fmd_session *session, struct fmd_progress *progress)
{
    const struct fmd_plan *plan = session->plan;
    progress->inputs = session->progress_inputs;
    progress->input_count = plan->input_count;
    progress->tracks = session->progress_tracks;
    progress->track_count = plan->track_count;
    progress->input_indices = session->input_indices;
    progress->track_indices = session->track_indices;
    for (size_t i = 0; i < plan->input_count; ++i) {
        const struct fmd_input_data *state = &session->inputs[i];
        const struct fmd_input *input = &plan->inputs[i];
        size_t id = state->demand;
        if (id != SIZE_MAX && input->segments[id].has_segment_id) {
            id = input->segments[id].segment_id;
        }
        session->progress_inputs[i] = (struct fmd_input_progress){
            .assigned = state->assigned_requests, .completed = state->completed,
            .total = input->segment_count - state->initialization_aliases,
            .ready_prefix = state->ready_prefix, .consumed_prefix = state->consumed_prefix,
            .ready_media = state->ready_media, .consumed_media = state->consumed_prefix == 0 ? 0 :
                state->segments[state->consumed_prefix - 1].media_assigned,
            .requested_segment = id, .demand_generation = state->demand_generation,
            .retained_bytes = atomic_load_explicit(&state->retained_bytes, memory_order_relaxed), .ended = state->ended
        };
    }
    for (size_t i = 0; i < plan->track_count; ++i) {
        const struct fmd_track_state *state = &session->track_states[i];
        int64_t end = state->accepted_end;
        session->progress_tracks[i] = (struct fmd_track_progress){end, state->started, state->ended};
        if (!state->started || state->ended || plan->tracks[i].type == FMD_SUBTITLE) {
            continue;
        }
        if (!progress->has_av_range || end < progress->min_av_end_us) {
            progress->min_av_end_us = end;
        }
        if (!progress->has_av_range || end > progress->max_av_end_us) {
            progress->max_av_end_us = end;
        }
        progress->has_av_range = true;
    }
}

static double progress_bytes_as_double(unsigned _BitInt(128) bytes)
{
#if SIZE_MAX < UINT64_MAX
    /* The 32-bit compiler runtime can convert a uint64_t, but not a 128-bit integer. */
    uint64_t high = (uint64_t)(bytes >> 64);
    if (high == 0) {
        return (double)(uint64_t)bytes;
    }
    unsigned int shift = 64u - (unsigned int)__builtin_clzll(high);
    uint64_t significant = (uint64_t)(bytes >> shift);
    uint64_t discarded = (uint64_t)bytes & (UINT64_MAX >> (64u - shift));
    /* Keep a sticky bit so the conversion rounds once, including at ties. */
    significant |= (uint64_t)(discarded != 0);
    return (double)significant * (double)(UINT64_C(1) << (shift - 1)) * 2.0;
#else
    return (double)bytes;
#endif
}

void fmd_emit_progress(struct fmd_session *session, struct fmd_progress *progress, bool sample_speed)
{
    uint64_t now = fmd_clock_us();
    unsigned _BitInt(128) bytes = session->progress_bytes;
    progress->session_id = session->session_id;
    progress->sequence = ++session->sequence;
    progress->output_path = session->output_path;
    if (session->input_indices != NULL && progress->input_index != SIZE_MAX) {
        progress->input_index = session->input_indices[progress->input_index];
    }
    progress->bytes_downloaded = bytes > UINT64_MAX ? UINT64_MAX : (uint64_t)bytes;
    progress->total_bytes = session->progress_expected_bytes;
    progress->has_total_bytes = progress->total_bytes != 0;
    progress->completed_segments = session->completed;
    progress->total_segments = session->work_count - session->initialization_aliases;
    if (progress->has_total_bytes) {
        progress->percent = progress_bytes_as_double(bytes) * 100.0 / (double)progress->total_bytes;
        progress->has_percent = true;
    } else if (progress->total_segments != 0) {
        progress->percent = (double)progress->completed_segments * 100.0 / (double)progress->total_segments;
        progress->has_percent = true;
    }
    if (now > session->progress_started_us) {
        progress->average_bytes_per_second = progress_bytes_as_double(bytes) * 1000000.0 /
            (double)(now - session->progress_started_us);
        progress->has_average_speed = true;
    }
    if (now > session->progress_reported_us) {
        unsigned _BitInt(128) delta = bytes > session->progress_last_bytes ? bytes - session->progress_last_bytes : 0;
        progress->instant_bytes_per_second = progress_bytes_as_double(delta) * 1000000.0 /
            (double)(now - session->progress_reported_us);
        progress->has_instant_speed = true;
    }
    if (sample_speed) {
        session->progress_last_bytes = bytes;
        session->progress_reported_us = now;
        session->progress_pending = false;
    }
    FMD_MEASURE("progress.snapshot", snapshot_progress(session, progress));
    fmd_unlock(&session->mutex);
    FMD_MEASURE("progress.callback", session->plan->progress(session->plan->progress_context, progress));
    fmd_lock(&session->mutex);
}

void fmd_report_stage_locked(struct fmd_session *session, enum fmd_progress_stage stage)
{
    struct fmd_progress progress = {
        .stage = stage, .input_index = SIZE_MAX, .segment_index = SIZE_MAX,
        .assigned = session->work_write, .completed = session->completed,
        .total = session->work_count - session->initialization_aliases
    };
    fmd_emit_progress(session, &progress, true);
}

void fmd_report_stage(struct fmd_session *session, enum fmd_progress_stage stage)
{
    if (session->plan->progress != NULL) {
        fmd_lock(&session->mutex);
        fmd_report_stage_locked(session, stage);
        fmd_unlock(&session->mutex);
    }
}

static uint64_t expected_download_bytes(const struct fmd_session *session)
{
    uint64_t total = 0;
    for (size_t i = 0; i < session->plan->input_count; ++i) {
        const struct fmd_input *input = &session->plan->inputs[i];
        for (size_t ordinal = 0; ordinal < input->segment_count; ++ordinal) {
            if (session->inputs[i].segments[ordinal].initialization_alias) {
                continue;
            }
            const struct fmd_request *request = &input->segments[ordinal].request;
            uint64_t length = request->range_length != 0 ? request->range_length : request->expected_length;
            if (length == 0 || length > UINT64_MAX - total) {
                return 0;
            }
            total += length;
        }
    }
    return total;
}

void fmd_prepare_input_timing(struct fmd_input_data *state, const struct fmd_input *input, bool *has_timeline)
{
    state->first_media = input->segments[0].initialization ? 1 : 0;
    state->timescale = input->timescale == 0 ? 1000000 : input->timescale;
    if (input->timescale != 0) {
        (void)signed_ticks(input->segments[state->first_media].start_ticks, 0,
                           input->presentation_time_offset, &state->start_ticks);
    }
    state->observed_ticks = state->start_ticks;
    state->observed_scale = state->timescale;
    int64_t end = state->start_ticks;
    size_t media_assigned = 0;
    enum fmd_input_format group_format = input->format;
    for (size_t index = 0; index < input->segment_count; ++index) {
        const struct fmd_segment *segment = &input->segments[index];
        if (index == 0 || input->segments[index - 1].sequence != segment->sequence) {
            const struct prepared_demuxer *named = find_prepared_demuxer(segment->group_demuxer);
            group_format = named != NULL ? named->format :
                (segment->has_group_format ? segment->group_format : input->format);
        }
        if (!segment->initialization) {
            if (input->timescale != 0) {
                int64_t previous_end = end;
                (void)signed_ticks(segment->start_ticks, segment->duration_ticks, input->presentation_time_offset, &end);
                // Validation already established that both endpoints fit in int64_t.
                if (state->av && media_assigned != 0 && end - segment->duration_ticks < previous_end) {
                    *has_timeline = false;
                }
            } else {
                end += segment->duration_us;
                if (segment->duration_us == 0 && state->av) {
                    *has_timeline = false;
                }
            }
            ++media_assigned;
        }
        state->segments[index].end_ticks = end;
        state->segments[index].media_assigned = media_assigned;
        state->segments[index].input_format = group_format;
    }
}

struct prepared_plan {
    const struct fmd_plan *source;
    const struct fmd_plan *plan;
    struct fmd_plan compact;
    struct fmd_input *inputs;
    struct fmd_track *tracks;
    size_t *input_indices;
    size_t *track_indices;
};

static void release_prepared_plan(struct prepared_plan *view)
{
    free(view->inputs);
    free(view->tracks);
    free(view->input_indices);
    free(view->track_indices);
}

static enum fmd_status prepare_plan(const struct fmd_plan *plan, struct prepared_plan *view,
                                    struct fmd_error *error)
{
    if (error != NULL) {
        *error = (struct fmd_error){0};
    }
    enum fmd_status runtime = fmd_require_ffmpeg(error);
    if (runtime != FMD_OK) {
        return runtime;
    }
    if (!valid_plan(plan)) {
        return fmd_fail(error, FMD_INVALID_ARGUMENT, "Invalid download plan");
    }
    if (plan->runtime_override != NULL && !fmd_runtime_settings_valid(*plan->runtime_override)) {
        return fmd_fail(error, FMD_RUNTIME_ERROR, "Invalid runtime override");
    }
    view->source = plan;
    view->plan = plan;
    size_t input_count = 0;
    for (size_t i = 0; i < plan->input_count; ++i) {
        input_count += !empty_input(&plan->inputs[i]);
    }
    bool ordered = true;
    for (size_t i = 1; i < plan->track_count; ++i) {
        if (plan->tracks[i].type < plan->tracks[i - 1].type) {
            ordered = false;
            break;
        }
    }

    if (!ordered || input_count != plan->input_count) {
        view->compact = *plan;
        view->tracks = calloc(plan->track_count, sizeof(*view->tracks));
        view->track_indices = calloc(plan->track_count, sizeof(*view->track_indices));
        if (view->tracks == NULL || view->track_indices == NULL) {
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not prepare output track order");
        }

        size_t *input_remap = NULL;
        if (input_count != plan->input_count) {
            view->inputs = calloc(input_count, sizeof(*view->inputs));
            view->input_indices = calloc(input_count, sizeof(*view->input_indices));
            input_remap = calloc(plan->input_count, sizeof(*input_remap));
            if (view->inputs == NULL || view->input_indices == NULL || input_remap == NULL) {
                free(input_remap);
                return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not omit empty subtitle inputs");
            }
            size_t active = 0;
            for (size_t i = 0; i < plan->input_count; ++i) {
                if (empty_input(&plan->inputs[i])) {
                    input_remap[i] = SIZE_MAX;
                } else {
                    input_remap[i] = active;
                    view->input_indices[active] = i;
                    view->inputs[active++] = plan->inputs[i];
                }
            }
            view->compact.inputs = view->inputs;
            view->compact.input_count = input_count;
        }

        size_t track_count = 0;
        const enum fmd_media_type types[] = {FMD_VIDEO, FMD_AUDIO, FMD_SUBTITLE};
        for (size_t group = 0; group < sizeof(types) / sizeof(*types); ++group) {
            for (size_t i = 0; i < plan->track_count; ++i) {
                const struct fmd_track *track = &plan->tracks[i];
                size_t input = input_remap == NULL ? track->input_index : input_remap[track->input_index];
                if (track->type == types[group] && input != SIZE_MAX) {
                    view->tracks[track_count] = *track;
                    view->tracks[track_count].input_index = input;
                    view->track_indices[track_count++] = i;
                }
            }
        }
        free(input_remap);
        view->compact.tracks = view->tracks;
        view->compact.track_count = track_count;
        view->plan = &view->compact;
    }
    enum fmd_status status = fmd_check_subtitle_output(view->plan, error);
    return status == FMD_OK ? fmd_check_output_options(view->plan, error) : status;
}

static enum fmd_status prepare_input_cenc(const struct prepared_plan *view, size_t index, struct fmd_cenc *cenc,
                                         struct fmd_error *error)
{
    // Key fallback follows the supplied track order, independent of mux stream numbering.
    const struct fmd_plan *plan = view->source;
    if (view->input_indices != NULL) {
        index = view->input_indices[index];
    }
    enum fmd_status status = fmd_prepare_cenc(plan, index, cenc, error);
    if (status != FMD_OK || (cenc->key == NULL && cenc->keys == NULL)) {
        return status;
    }
    const struct fmd_input *input = &plan->inputs[index];
    for (size_t i = 0; i < input->segment_count; ++i) {
        const struct fmd_segment *head = &input->segments[i];
        if ((i == 0 || head->sequence != input->segments[i - 1].sequence) &&
            !valid_group_format(input, head, true, true)) {
            return fmd_fail(error, FMD_INVALID_ARGUMENT, "CENC keys require MP4 input groups");
        }
    }
    return FMD_OK;
}

enum fmd_status fmd_validate_plan(const struct fmd_plan *plan, struct fmd_error *error)
{
    struct prepared_plan view = {0};
    enum fmd_status status = prepare_plan(plan, &view, error);
    if (status == FMD_OK) {
        for (size_t i = 0; status == FMD_OK && i < view.plan->input_count; ++i) {
            struct fmd_cenc cenc = {0};
            status = prepare_input_cenc(&view, i, &cenc, error);
            av_free(cenc.keys);
        }
    }
    release_prepared_plan(&view);
    return status;
}

void fmd_result_release(struct fmd_result *result)
{
    if (result != NULL && result->output_path != NULL) {
        av_freep(&result->output_path);
    }
}

static enum fmd_status run_prepared(const struct prepared_plan *view, struct fmd_result *result,
                                     struct fmd_error *error)
{
    const struct fmd_plan *plan = view->plan;
    if (fmd_cancelled(plan)) {
        return fmd_fail(error, FMD_CANCELLED, "Cancelled");
    }
    struct fmd_runtime_settings initial_runtime = {0};
    if (plan->runtime_settings != NULL) {
        initial_runtime = plan->runtime_settings(plan->runtime_context);
        if (!fmd_runtime_settings_valid(initial_runtime)) {
            return fmd_fail(error, FMD_RUNTIME_ERROR, "Invalid initial runtime settings");
        }
    }
    const size_t input_count = plan->input_count;
    struct fmd_input_data *inputs = calloc(input_count, sizeof(*inputs));
    if (inputs == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate input state");
    }

    struct fmd_session session = {
        .plan = plan, .output_path = plan->output_path, .inputs = inputs, .has_timeline = true,
        .input_indices = view->input_indices, .track_indices = view->track_indices,
        .runtime_snapshot = initial_runtime, .runtime_initialized = plan->runtime_settings != NULL
    };
    atomic_init(&session.stopped, false);
    atomic_init(&session.bandwidth, plan->bandwidth_bytes_per_second);
    session.session_id = atomic_fetch_add_explicit(&next_session_id, 1, memory_order_relaxed);
    session.track_states = calloc(plan->track_count, sizeof(*session.track_states));
    if (session.track_states == NULL) {
        free(inputs);
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate logical track state");
    }
    if (plan->progress != NULL) {
        session.progress_inputs = calloc(input_count, sizeof(*session.progress_inputs));
        session.progress_tracks = calloc(plan->track_count, sizeof(*session.progress_tracks));
        if (session.progress_inputs == NULL || session.progress_tracks == NULL) {
            free(session.progress_inputs);
            free(session.progress_tracks);
            free(session.track_states);
            free(inputs);
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate progress snapshots");
        }
    }
    if (!fmd_sync_init(&session.mutex, &session.changed)) {
        free(session.progress_inputs);
        free(session.progress_tracks);
        free(session.track_states);
        free(inputs);
        return fmd_fail(error, FMD_SYSTEM_ERROR, "Could not initialize download synchronization");
    }
    enum fmd_status status = FMD_OK;
    for (size_t track = 0; track < plan->track_count; ++track) {
        if (plan->tracks[track].type != FMD_SUBTITLE) {
            struct fmd_input_data *state = &inputs[plan->tracks[track].input_index];
            state->av = true;
            state->video |= plan->tracks[track].type == FMD_VIDEO;
        }
    }
    for (size_t i = 0; i < input_count; i++) {
        const struct fmd_input *input = &plan->inputs[i];
        status = prepare_input_cenc(view, i, &inputs[i].cenc, error);
        if (status != FMD_OK) {
            break;
        }
        size_t count = input->segment_count;
        inputs[i].segments = calloc(count, sizeof(*inputs[i].segments));
        if (inputs[i].segments == NULL) {
            status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate segment state");
            break;
        }
        if (!prepare_initialization_reuse(input, &inputs[i])) {
            status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not prepare initialization reuse");
            break;
        }
        session.initialization_aliases += inputs[i].initialization_aliases;
        inputs[i].demand = SIZE_MAX;
        atomic_init(&inputs[i].retained_bytes, 0);
        fmd_prepare_input_timing(&inputs[i], input, &session.has_timeline);
        session.work_count += count;
    }
    char *owned_output_path = NULL;
    if (status == FMD_OK && session.output_path == NULL) {
        status = fmd_resolve_output_path(plan, &owned_output_path, error);
        session.output_path = owned_output_path;
    } else if (status == FMD_OK && result != NULL) {
        owned_output_path = av_strdup(session.output_path);
        if (owned_output_path == NULL) {
            status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not retain output path");
        }
    }
    if (status == FMD_OK) {
        session.remaining_to_assign = session.work_count;
        if (plan->progress != NULL) {
            session.progress_expected_bytes = expected_download_bytes(&session);
            session.progress_started_us = fmd_clock_us();
            session.progress_reported_us = session.progress_started_us;
        }
        fmd_report_stage(&session, FMD_STARTING);
        status = fmd_publish_mux(&session, error);
        fmd_report_stage(&session, status == FMD_OK ? FMD_COMPLETED :
                         status == FMD_CANCELLED ? FMD_CANCELED : FMD_FAULTED);
    }
    fmd_sync_destroy(&session.mutex, &session.changed);
    free(session.progress_inputs);
    free(session.progress_tracks);
    free(session.track_states);
    release_inputs(plan, inputs, input_count);
    if (status == FMD_OK && result != NULL) {
        result->output_path = owned_output_path;
    } else {
        av_free(owned_output_path);
    }
    return status == FMD_OK ? fmd_fail(error, FMD_OK, "") : status;
}

enum fmd_status fmd_run(const struct fmd_plan *plan, struct fmd_result *result, struct fmd_error *error)
{
    if (result != NULL) {
        *result = (struct fmd_result){0};
    }
    struct prepared_plan view = {0};
    enum fmd_status status = prepare_plan(plan, &view, error);
    if (status == FMD_OK) {
        status = run_prepared(&view, result, error);
    }
    release_prepared_plan(&view);
    return status;
}
