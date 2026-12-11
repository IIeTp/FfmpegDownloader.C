#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "ffmpeg_downloader.h"
#include "ffmpeg_downloader_preset.h"
#include "test_ffmpeg.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavformat/avformat.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/mem.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static void short_wait(void) { Sleep(10); }
#else
#include <time.h>
static void short_wait(void)
{
    const struct timespec delay = { .tv_nsec = 10000000 };
    (void)nanosleep(&delay, NULL);
}
#endif

struct fixture {
    char **files;
    size_t count;
    const char *gate;
    const char *mode;
    const char *output_path;
    uint64_t expected_bytes;
    bool known_total;
    uint64_t session_id;
    uint64_t sequence;
    enum fmd_progress_stage stage;
    bool observed_work;
    bool invalid_progress;
};

static const struct fmd_http_options fixture_http = {
    .proxy_url = "http://proxy.test:8080", .user_agent = "fixture/1.0", .disable_tls_verification = true
};

static bool marker_exists(const char *path)
{
    FILE *marker = fopen(path, "rb");
    if (marker == NULL) {
        return false;
    }
    (void)fclose(marker);
    return true;
}

static long fixture_file_length(const char *path)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return -1;
    }
    long length = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    return fclose(file) == 0 ? length : -1;
}

// Match fmd_cancel_fn.
// cppcheck-suppress constParameterCallback
static bool test_cancel(void *opaque)
{
    const struct fixture *fixture = opaque;
    return (strcmp(fixture->mode, "cancel") == 0 || strcmp(fixture->mode, "cancel-overwrite") == 0) &&
        marker_exists(fixture->gate);
}

static bool matching_header(const struct fmd_header *headers, size_t count, const char *name, const char *value)
{
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(headers[i].name, name) == 0 && strcmp(headers[i].value, value) == 0) {
            return true;
        }
    }
    return false;
}

static void observe_progress(void *opaque, const struct fmd_progress *progress)
{
    struct fixture *fixture = opaque;
    if (fixture->sequence != 0 && fixture->session_id != progress->session_id) {
        fixture->invalid_progress = true;
    }
    if (fixture->sequence + 1 != progress->sequence || progress->input_count != 1 || progress->track_count != 1) {
        fixture->invalid_progress = true;
    }
    if (progress->output_path == NULL || strcmp(progress->output_path, fixture->output_path) != 0 ||
        progress->total_segments != fixture->count || progress->completed_segments > fixture->count ||
        progress->has_total_bytes != fixture->known_total ||
        (fixture->known_total && progress->total_bytes != fixture->expected_bytes) || !progress->has_percent) {
        fixture->invalid_progress = true;
    }
    fixture->session_id = progress->session_id;
    fixture->sequence = progress->sequence;
    fixture->stage = progress->stage;
    fixture->observed_work |= progress->dispatched;
    if (progress->stage == FMD_COMPLETED &&
        (progress->inputs[0].retained_bytes != 0 || progress->inputs[0].completed != fixture->count ||
         progress->completed_segments != fixture->count || progress->bytes_downloaded != fixture->expected_bytes ||
         progress->percent != 100.0 || !progress->has_average_speed || progress->average_bytes_per_second <= 0.0)) {
        fixture->invalid_progress = true;
    }
}

static enum fmd_status send_fixture_file(const char *path, const struct fmd_receiver *receiver, bool fail)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return FMD_HTTP_ERROR;
    }
    enum fmd_status status = FMD_OK;
    unsigned char buffer[4096];
    for (;;) {
        size_t count = fread(buffer, 1, sizeof(buffer), file);
        if (count == 0) {
            break;
        }
        status = receiver->write(receiver->context, buffer, count);
        if (status != FMD_OK) {
            break;
        }
        if (fail) {
            status = FMD_HTTP_ERROR;
            break;
        }
        if (count < sizeof(buffer)) {
            break;
        }
    }
    bool read_error = ferror(file) != 0;
    if (fclose(file) != 0 || read_error) {
        return FMD_HTTP_ERROR;
    }
    return status;
}

// Match the injectable transport callback.
// cppcheck-suppress constParameterCallback
static enum fmd_status fetch_fixture(void *opaque, const struct fmd_request *request,
                                    const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)error;
    const struct fixture *fixture = opaque;
    if (request->http_options != &fixture_http || request->header_count != 2 || request->cookie_count != 2 ||
        !matching_header(request->headers, request->header_count, "X-Scope", "segment") ||
        !matching_header(request->headers, request->header_count, "X-Input", "input") ||
        !matching_header(request->cookies, request->cookie_count, "CookieName", "new") ||
        !matching_header(request->cookies, request->cookie_count, "cookiename", "distinct")) {
        return FMD_INVALID_ARGUMENT;
    }
    const char *name = strrchr(request->url, '/');
    if (name == NULL) {
        return FMD_HTTP_ERROR;
    }
    char *end;
    unsigned long long parsed = strtoull(name + 1, &end, 10);
    if (*end != '\0' || parsed >= fixture->count) {
        return FMD_HTTP_ERROR;
    }
    size_t index = (size_t)parsed;
    if (index == fixture->count - 1 && strcmp(fixture->mode, "fail") != 0) {
        unsigned int waits = 0;
        while (strcmp(fixture->mode, "cancel") == 0 || strcmp(fixture->mode, "cancel-overwrite") == 0 ||
               !marker_exists(fixture->gate)) {
            if (receiver->is_cancelled(receiver->context)) {
                return FMD_CANCELLED;
            }
            if (++waits == 1500) {
                return FMD_HTTP_ERROR;
            }
            short_wait();
        }
    }
    return send_fixture_file(fixture->files[index], receiver,
                              index == fixture->count - 1 && strcmp(fixture->mode, "fail") == 0);
}

struct track_fixture {
    const char *files[4];
    size_t requests[4];
};

static enum fmd_status fetch_tracks(void *opaque, const struct fmd_request *request,
                                   const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)error;
    struct track_fixture *fixture = opaque;
    size_t input = request->input_index;
    if (input >= sizeof(fixture->files) / sizeof(*fixture->files) || fixture->files[input] == NULL ||
        ++fixture->requests[input] != 1) {
        return FMD_INVALID_ARGUMENT;
    }
    return send_fixture_file(fixture->files[input], receiver, false);
}

struct track_order_progress {
    bool completed;
    bool invalid_mapping;
};

static void check_track_order_progress(void *opaque, const struct fmd_progress *progress)
{
    static const size_t expected_indices[] = {2, 4, 1, 5, 0, 3};
    struct track_order_progress *state = opaque;
    state->completed |= progress->stage == FMD_COMPLETED;
    state->invalid_mapping |= progress->input_count != 3 || progress->track_count != 6 ||
        progress->track_indices == NULL || memcmp(progress->track_indices, expected_indices, sizeof(expected_indices)) != 0;
}

static int test_tracks(const char *output, const char *media, const char *subtitles, const char *other_subtitles)
{
    struct track_fixture fixture = {.files = {media, subtitles, other_subtitles}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_tracks};
    const struct fmd_segment segments[] = {
        {.request = {.url = "http://fixture/tracks.mp4"}},
        {.request = {.url = "http://fixture/caption.vtt"}},
        {.request = {.url = "http://fixture/other-caption.vtt"}}
    };
    const struct fmd_input inputs[] = {
        {.segments = &segments[0], .segment_count = 1, .format = FMD_INPUT_FMP4},
        {.segments = &segments[1], .segment_count = 1, .format = FMD_INPUT_WEBVTT},
        {.segments = &segments[2], .segment_count = 1, .format = FMD_INPUT_WEBVTT}
    };
    const struct fmd_header audio_metadata[] = {
        {"LABEL.API", " API audio "},
        {"displayName", "Lower priority name"},
        {"aRtIsT", "Track artist"},
        {"internal.manifest", "diagnostic only"},
        {"fOrCeD", "false"},
        {"HeArInG_ImPaIrEd", "TrUe"},
        {"audio_description", "false"}
    };
    const struct fmd_header audio_mux_metadata[] = {{"OrIgInAl", "true"}, {"audio_description", "true"}};
    const struct fmd_header audio_tags[] = {{"X-Track-Tag", "custom value"}};
    const struct fmd_header accessibility_metadata[] = {
        {"DISPLAYNAME", " Accessibility audio "}, {"artist", "Fallback artist"}
    };
    const struct fmd_header accessibility_tags[] = {{"ARTIST", "Explicit artist"}};
    const struct fmd_header subtitle_metadata[] = {{"forced", "invalid boolean"}, {"TiTlE", "Caption tag"}};
    const struct fmd_header subtitle_mux_metadata[] = {{"FORCED", "true"}};
    const struct fmd_track_naming indexed_title = {.title_template = "Video {track.index}/{track.indexByType}"};
    const struct fmd_header caption_fields[] = {{"track.edition", "SDH"}};
    const struct fmd_header caption_tags[] = {{"language", "ita"}};
    const struct fmd_track_naming caption_naming = {
        .label = "Secondary caption", .mux_stream_id = "CC2", .mux_stream_type = "wvtt",
        .template_fields = caption_fields, .template_field_count = 1
    };
    const struct fmd_track tracks[] = {
        {
            .input_index = 2, .type = FMD_SUBTITLE, .language = "eng", .subtitle_codec = "copy",
            .flags = FMD_TRACK_HEARING_IMPAIRED, .clear_flags = FMD_TRACK_DEFAULT,
            .output_naming = &caption_naming, .tags = caption_tags, .tag_count = 1
        },
        {
            .type = FMD_AUDIO, .stream_index = 3, .has_stream_index = true, .title = "Other audio label",
            .flags = FMD_TRACK_HEARING_IMPAIRED | FMD_TRACK_AUDIO_DESCRIPTION | FMD_TRACK_ORIGINAL,
            .clear_flags = FMD_TRACK_DEFAULT, .metadata = accessibility_metadata, .metadata_count = 2,
            .tags = accessibility_tags, .tag_count = 1
        },
        {.type = FMD_VIDEO, .stream_index = 1, .has_stream_index = true, .output_naming = &indexed_title},
        {
            .input_index = 1, .type = FMD_SUBTITLE, .title = "Subtitle label",
            .language = "eng", .subtitle_codec = "copy", .flags = FMD_TRACK_DEFAULT,
            .metadata = subtitle_metadata, .metadata_count = 2,
            .mux_metadata = subtitle_mux_metadata, .mux_metadata_count = 1
        },
        {.type = FMD_VIDEO, .stream_index = 0, .has_stream_index = true, .title = "Video label"},
        {
            .type = FMD_AUDIO, .stream_index = 2, .has_stream_index = true, .title = "Explicit audio label", .language = " deu ",
            .flags = FMD_TRACK_FORCED | FMD_TRACK_COMMENTARY,
            .metadata = audio_metadata, .metadata_count = sizeof(audio_metadata) / sizeof(*audio_metadata),
            .mux_metadata = audio_mux_metadata, .mux_metadata_count = 2,
            .tags = audio_tags, .tag_count = 1
        }
    };
    const struct fmd_header mux_options[] = {{"default_mode", "passthrough"}};
    const char attachment_data[] = "Track order\n";
    const struct fmd_attachment attachment = {
        .filename = "order.txt", .mime_type = "text/plain", .data = attachment_data,
        .size = sizeof(attachment_data) - 1
    };
    const struct fmd_retry_policy one_attempt = {0};
    struct track_order_progress progress = {0};
    const struct fmd_plan plan = {
        .output_path = output, .inputs = inputs, .input_count = sizeof(inputs) / sizeof(*inputs),
        .tracks = tracks, .track_count = sizeof(tracks) / sizeof(*tracks),
        .subtitle_codec = "ass",
        .track_title_template = "{track.label} ({track.mux.streamId}, {track.mux.streamType}, {track.edition})",
        .transport = &transport, .parallelism = 1, .retry_policy = &one_attempt,
        .mux_options = mux_options, .mux_option_count = 1, .attachments = &attachment, .attachment_count = 1,
        .progress = check_track_order_progress, .progress_context = &progress
    };
    struct fmd_error error = {0};
    enum fmd_status status = fmd_run(&plan, NULL, &error);
    if (status != FMD_OK || fixture.requests[0] != 1 || fixture.requests[1] != 1 || fixture.requests[2] != 1) {
        fprintf(stderr, "Track metadata test failed with status %d: %s (requests %zu, %zu, %zu)\n",
                (int)status, error.message, fixture.requests[0], fixture.requests[1], fixture.requests[2]);
        return 1;
    }
    if (!progress.completed || progress.invalid_mapping) {
        fputs("Reordered track progress must map each snapshot back to the supplied plan\n", stderr);
        return 1;
    }
    return 0;
}

static enum fmd_status unexpected_fetch(void *opaque, const struct fmd_request *request,
                                        const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)opaque;
    (void)request;
    (void)receiver;
    (void)error;
    fputs("Invalid plan reached the transport\n", stderr);
    abort();
}

struct input_group_fixture {
    const char *path;
    unsigned int requests;
    bool inherited_format;
};

static enum fmd_status fetch_input_group(void *opaque, const struct fmd_request *request,
                                        const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)error;
    struct input_group_fixture *fixture = opaque;
    if (request->segment_index >= 3 || (fixture->requests & (1u << request->segment_index)) != 0 ||
        request->probe_range != (fixture->inherited_format || request->segment_index != 0)) {
        return FMD_INVALID_ARGUMENT;
    }
    fixture->requests |= 1u << request->segment_index;
    return send_fixture_file(fixture->path, receiver, false);
}

static int test_input_groups(const char *output, const char *media, bool inherited_format)
{
    struct input_group_fixture fixture = {.path = media, .inherited_format = inherited_format};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_input_group};
    const struct fmd_retry_policy one_attempt = {0};
    struct fmd_segment segments[] = {
        {.request = {.url = "http://fixture/group-0"}, .duration_us = 1000000,
         .has_group_format = true, .group_format = FMD_INPUT_AUTO},
        {.request = {.url = "http://fixture/group-1"}, .duration_us = 1000000, .sequence = 1,
         .group_demuxer = "mpegts"},
        {.request = {.url = "http://fixture/group-2"}, .duration_us = 1000000, .sequence = 2,
         .has_group_format = true, .group_format = FMD_INPUT_MPEGTS}
    };
    if (inherited_format) {
        segments[0].has_group_format = false;
        segments[1].group_demuxer = NULL;
        segments[2].has_group_format = false;
        segments[2].group_format = FMD_INPUT_AUTO;
    }
    const struct fmd_input input = {
        .segments = segments, .segment_count = 3, .format = inherited_format ? FMD_INPUT_MPEGTS : FMD_INPUT_FMP4
    };
    const struct fmd_track track = {.type = FMD_VIDEO};
    const struct fmd_plan plan = {
        .output_path = output, .inputs = &input, .input_count = 1, .tracks = &track, .track_count = 1,
        .transport = &transport, .retry_policy = &one_attempt, .parallelism = 1
    };
    struct fmd_error error = {0};
    enum fmd_status status = fmd_run(&plan, NULL, &error);
    if (status != FMD_OK || fixture.requests != 7u) {
        fprintf(stderr, "Input group formats test failed with status %d: %s (%u request mask)\n",
                (int)status, error.message, fixture.requests);
        return 1;
    }
    return 0;
}

static int test_generic_attachments(const char *output, const char *media, const char *audio,
                                    const char *video, const char *font)
{
    FILE *file = fopen(font, "rb");
    if (file == NULL) {
        return 1;
    }
    unsigned char font_data[4096];
    size_t font_size = fread(font_data, 1, sizeof(font_data), file);
    bool complete = feof(file) != 0 && ferror(file) == 0;
    if (fclose(file) != 0 || !complete || font_size == 0) {
        return 1;
    }

    struct track_fixture fixture = {.files = {media}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_tracks};
    const struct fmd_segment segment = {.request = {.url = "http://fixture/attachment-main.ts"}};
    const struct fmd_input input = {.segments = &segment, .segment_count = 1, .format = FMD_INPUT_MPEGTS};
    const struct fmd_track track = {.type = FMD_VIDEO};
    const struct fmd_retry_policy retry = {0};
    const struct fmd_attachment attachments[] = {
        {.path = audio, .mime_type = "audio/mpeg", .description = "Original soundtrack"},
        {.path = video, .filename = "Feature excerpt.mp4", .mime_type = "video/mp4"},
        {.filename = "Tiny.bdf", .mime_type = "application/x-font-bdf", .description = "Single-glyph font",
         .data = font_data, .size = font_size}
    };
    struct fmd_plan plan = {
        .output_path = output, .inputs = &input, .input_count = 1, .tracks = &track, .track_count = 1,
        .transport = &transport, .retry_policy = &retry,
        .attachments = attachments, .attachment_count = sizeof(attachments) / sizeof(*attachments)
    };
    struct fmd_error error = {0};
    if (fmd_validate_plan(&plan, &error) != FMD_OK || fixture.requests[0] != 0 ||
        fmd_run(&plan, NULL, &error) != FMD_OK || fixture.requests[0] != 1) {
        fprintf(stderr, "Could not write generic attachments: %s\n", error.message);
        return 1;
    }

    plan.overwrite = true;
    plan.attachment_count = 1;
    const struct fmd_attachment unreadable[] = {
        {.path = "missing-attachment.bin", .mime_type = "application/octet-stream"},
        {.path = "empty-attachment.bin", .mime_type = "application/octet-stream"}
    };
    for (size_t i = 0; i < sizeof(unreadable) / sizeof(*unreadable); ++i) {
        plan.attachments = &unreadable[i];
        fixture.requests[0] = 0;
        struct fmd_result result = {0};
        enum fmd_status status = fmd_run(&plan, &result, &error);
        bool published = result.output_path != NULL;
        fmd_result_release(&result);
        if (status != FMD_OUTPUT_ERROR || published) {
            fprintf(stderr, "Unreadable attachment %zu reached publication: %s\n", i, error.message);
            return 1;
        }
    }

    plan.transport = &(const struct fmd_transport){.fetch = unexpected_fetch};
    const struct fmd_attachment malformed[] = {
        {.path = audio, .mime_type = "audio/mpeg", .data = font_data, .size = font_size},
        {.path = "", .filename = "empty.bin", .mime_type = "application/octet-stream"},
        {.path = audio, .filename = "../outside.mp3", .mime_type = "audio/mpeg"},
        {.path = audio, .filename = "\xff" ".mp3", .mime_type = "audio/mpeg"},
        {.path = audio, .description = "\xff", .mime_type = "audio/mpeg"},
        {.path = audio, .mime_type = "audio/"},
        {.path = audio, .mime_type = "audio/mpeg/other"},
        {.path = audio, .mime_type = "audio mpeg"},
        {.path = audio},
        {.mime_type = "application/x-font-bdf", .data = font_data, .size = font_size},
        {.filename = "empty.bdf", .mime_type = "application/x-font-bdf", .data = font_data},
        {.filename = "huge.bdf", .mime_type = "application/x-font-bdf", .data = font_data, .size = (size_t)INT_MAX + 1}
    };
    for (size_t i = 0; i < sizeof(malformed) / sizeof(*malformed); ++i) {
        plan.attachments = &malformed[i];
        if (fmd_validate_plan(&plan, &error) != FMD_INVALID_ARGUMENT ||
            fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
            fprintf(stderr, "Invalid attachment %zu was not rejected by preflight\n", i);
            return 1;
        }
    }
    plan.attachments = attachments;
    plan.container = "webm";
    plan.output_path = "unsupported-attachment.webm";
    if (fmd_validate_plan(&plan, &error) != FMD_INVALID_ARGUMENT ||
        fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
        fputs("Expected non-Matroska file attachments to fail preflight\n", stderr);
        return 1;
    }
    return 0;
}

static int test_cover_art(const char *output, const char *media, const char *path_cover,
                          const char *inline_cover, const char *invalid_output, const char *unsupported_output)
{
    FILE *file = fopen(inline_cover, "rb");
    if (file == NULL) {
        return 1;
    }
    unsigned char image[16384];
    size_t image_size = fread(image, 1, sizeof(image), file);
    bool complete = feof(file) != 0 && ferror(file) == 0;
    if (fclose(file) != 0 || !complete || image_size == 0) {
        return 1;
    }

    struct track_fixture fixture = {.files = {media}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_tracks};
    const struct fmd_segment segment = {.request = {.url = "http://fixture/cover-source.ts"}};
    const struct fmd_input input = {.segments = &segment, .segment_count = 1, .format = FMD_INPUT_MPEGTS};
    const struct fmd_track track = {.type = FMD_VIDEO};
    const struct fmd_cover_art covers[] = {
        {.path = path_cover},
        {.path = invalid_output},
        {.path = media},
        {.filename = "custom-cover.jpg", .data = image, .size = image_size},
        {.path = path_cover, .filename = "alternate-cover.png"}
    };
    const struct fmd_chapter chapter = {.start_us = 0, .end_us = 400000, .title = "Opening"};
    const struct fmd_retry_policy one_attempt = {0};
    struct fmd_plan plan = {
        .output_path = output, .inputs = &input, .input_count = 1,
        .tracks = &track, .track_count = 1, .transport = &transport, .retry_policy = &one_attempt,
        .chapters = &chapter, .chapter_count = 1,
        .cover_arts = covers, .cover_art_count = sizeof(covers) / sizeof(*covers)
    };
    struct fmd_error error = {0};
    enum fmd_status status = fmd_run(&plan, NULL, &error);
    if (status != FMD_OK || fixture.requests[0] != 1) {
        fprintf(stderr, "Cover art test failed with status %d: %s\n", (int)status, error.message);
        return 1;
    }

    plan.output_path = invalid_output;
    plan.transport = &(const struct fmd_transport){.fetch = unexpected_fetch};
    plan.cover_arts = &(const struct fmd_cover_art){.filename = "invalid-cover.jpg", .data = "bad", .size = 3};
    plan.cover_art_count = 1;
    if (fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
        fputs("Expected invalid in-memory cover art to be rejected before fetch\n", stderr);
        return 1;
    }
    plan.output_path = unsupported_output;
    plan.container = "mp4";
    plan.cover_arts = covers;
    plan.cover_art_count = sizeof(covers) / sizeof(*covers);
    if (fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
        fputs("Expected cover art with an unsupported container to be rejected before fetch\n", stderr);
        return 1;
    }
    return 0;
}

static int test_invalid_plan(const char *output)
{
    const struct fmd_transport transport = {.fetch = unexpected_fetch};
    const struct fmd_segment decreasing[] = {
        {.request = {.url = "http://fixture/first"}, .start_ticks = 3, .duration_ticks = 2},
        {.request = {.url = "http://fixture/second"}, .start_ticks = 2, .duration_ticks = 2}
    };
    const struct fmd_input input = {.segments = decreasing, .segment_count = 2, .timescale = 10};
    const struct fmd_track tracks[] = {
        {.type = FMD_VIDEO},
        {.type = FMD_VIDEO, .stream_index = 1, .has_stream_index = true}
    };
    struct fmd_plan plan = {
        .output_path = output, .transport = &transport, .inputs = &input, .input_count = 1,
        .tracks = tracks, .track_count = 1
    };
    struct fmd_error error = {0};
    if (fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
        fputs("Expected decreasing times to be rejected before fetch\n", stderr);
        return 1;
    }
    plan.inputs = &(const struct fmd_input){.segments = decreasing, .segment_count = 1, .timescale = 10};
    plan.track_count = 2;
    if (fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
        fputs("Expected ambiguous stream selection to be rejected before fetch\n", stderr);
        return 1;
    }
    struct fmd_track invalid_track = {.type = FMD_VIDEO, .flags = UINT32_C(1) << 31};
    plan.tracks = &invalid_track;
    plan.track_count = 1;
    if (fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
        fputs("Expected unknown track flags to be rejected before fetch\n", stderr);
        return 1;
    }
    invalid_track = (struct fmd_track){.type = FMD_VIDEO, .mux_metadata_count = 1};
    if (fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
        fputs("Expected malformed track metadata to be rejected before fetch\n", stderr);
        return 1;
    }
    const struct fmd_segment invalid_groups[][2] = {
        {{.request = {.url = "http://fixture/group-0"}},
         {.request = {.url = "http://fixture/group-1"}, .group_demuxer = "mpegts"}},
        {{.request = {.url = "http://fixture/group-0"}, .group_demuxer = "concat"},
         {.request = {.url = "http://fixture/group-1"}, .sequence = 1}},
        {{.request = {.url = "http://fixture/group-0"}, .group_demuxer = "mpegts", .has_group_format = true},
         {.request = {.url = "http://fixture/group-1"}, .sequence = 1}}
    };
    for (size_t i = 0; i < sizeof(invalid_groups) / sizeof(*invalid_groups); ++i) {
        const struct fmd_input group_input = {.segments = invalid_groups[i], .segment_count = 2};
        const struct fmd_plan group_plan = {
            .output_path = output, .transport = &transport, .inputs = &group_input, .input_count = 1,
            .tracks = tracks, .track_count = 1
        };
        if (fmd_run(&group_plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
            fprintf(stderr, "Expected invalid format group case %zu to be rejected before fetch\n", i);
            return 1;
        }
    }
    static const char *const expected_mux_names[] = {
        "reserve_index_space", "cues_to_front", "cluster_size_limit", "cluster_time_limit",
        "write_crc32", "default_mode", "live", "dash", "allow_raw_vfw", "flipped_raw_rgb",
        "faststart", "use_metadata_tags", "write_tmcd", "dash_track_number"
    };
    for (size_t i = 0; i < sizeof(expected_mux_names) / sizeof(*expected_mux_names); ++i) {
        const char *name = fmd_mux_option_name((enum fmd_mux_option)i);
        if (name == NULL || strcmp(name, expected_mux_names[i]) != 0) {
            fputs("Unexpected typed mux option name\n", stderr);
            return 1;
        }
    }
    if (fmd_mux_option_name((enum fmd_mux_option)-1) != NULL ||
        fmd_mux_option_name((enum fmd_mux_option)(sizeof(expected_mux_names) / sizeof(*expected_mux_names))) != NULL) {
        fputs("Unexpected mux option name for an invalid ID\n", stderr);
        return 1;
    }
    const struct fmd_input mux_input = {.segments = decreasing, .segment_count = 1, .timescale = 10};
    const struct fmd_header invalid_options[] = {
        {"fmd_unknown_muxer_option", "1"},
        {fmd_mux_option_name(FMD_MUX_DASH_TRACK_NUMBER), "0"}
    };
    plan.inputs = &mux_input;
    plan.tracks = tracks;
    plan.mux_option_count = 1;
    for (size_t i = 0; i < sizeof(invalid_options) / sizeof(*invalid_options); ++i) {
        plan.mux_options = &invalid_options[i];
        if (fmd_validate_plan(&plan, &error) != FMD_INVALID_ARGUMENT ||
            fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
            fputs("Invalid mux option must fail validation before fetch\n", stderr);
            return 1;
        }
    }
    const struct fmd_segment large_time = {
        .request = {.url = "http://fixture/timeline"}, .start_ticks = INT64_MAX / 2, .duration_ticks = 1
    };
    const struct fmd_input large_timeline = {.segments = &large_time, .segment_count = 1, .timescale = 1};
    plan.mux_option_count = 0;
    if (fmd_validate_plan(&plan, &error) != FMD_OK) {
        fputs("Chapter validation fixture has an invalid base plan\n", stderr);
        return 1;
    }
    const struct fmd_header invalid_chapter_tag = {"", "value"};
    const struct fmd_chapter invalid_chapters[] = {
        {.start_us = -1, .end_us = 100000, .title = "Negative start"},
        {.start_us = 100000, .end_us = -2, .title = "Invalid sentinel"},
        {.start_us = 100000, .end_us = 99000, .title = "Reversed bounds"},
        {.start_us = 100000, .end_us = -1},
        {.title = "Negative UID", .uid = -1},
        {.title = "Missing list", .tag_count = 1},
        {.title = "Invalid tag", .tags = &invalid_chapter_tag, .tag_count = 1}
    };
    plan.chapter_count = 1;
    for (size_t i = 0; i < sizeof(invalid_chapters) / sizeof(*invalid_chapters); ++i) {
        plan.chapters = &invalid_chapters[i];
        if (fmd_validate_plan(&plan, &error) != FMD_INVALID_ARGUMENT ||
            fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
            fprintf(stderr, "Invalid chapter %zu reached execution\n", i);
            return 1;
        }
    }
    const struct fmd_chapter conflicting_chapters[][2] = {
        {{.title = "First", .uid = 42}, {.title = "Second", .uid = 42}},
        {{.title = "First", .uid = 2}, {.title = "Second"}}
    };
    plan.chapter_count = 2;
    for (size_t i = 0; i < sizeof(conflicting_chapters) / sizeof(*conflicting_chapters); ++i) {
        plan.chapters = conflicting_chapters[i];
        if (fmd_validate_plan(&plan, &error) != FMD_INVALID_ARGUMENT ||
            fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
            fputs("Conflicting chapter UIDs reached execution\n", stderr);
            return 1;
        }
    }
    const struct fmd_header chapter_tag = {"summary", "Content"};
    const struct fmd_chapter tagged_chapter = {.title = "Tagged", .tags = &chapter_tag, .tag_count = 1};
    const struct {
        const char *name;
        const char *container;
        const struct fmd_chapter *chapter;
    } incompatible_chapters[] = {
        {"chapter.mp4", "mp4", conflicting_chapters[0]},
        {"chapter.webm", "webm", &tagged_chapter}
    };
    for (size_t i = 0; i < sizeof(incompatible_chapters) / sizeof(*incompatible_chapters); ++i) {
        struct fmd_plan unsupported = plan;
        unsupported.output_path = NULL;
        unsupported.output_file_name = incompatible_chapters[i].name;
        unsupported.container = incompatible_chapters[i].container;
        unsupported.chapters = incompatible_chapters[i].chapter;
        unsupported.chapter_count = 1;
        if (fmd_validate_plan(&unsupported, &error) != FMD_INVALID_ARGUMENT ||
            fmd_run(&unsupported, NULL, &error) != FMD_INVALID_ARGUMENT) {
            fputs("Unsupported chapter fields reached execution\n", stderr);
            return 1;
        }
    }
    plan.chapter_count = 0;
    plan.inputs = &large_timeline;
    if (fmd_validate_plan(&plan, &error) != FMD_INVALID_ARGUMENT ||
        fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT) {
        fputs("An unrepresentable microsecond timestamp reached execution\n", stderr);
        return 1;
    }
    return 0;
}

static int test_output_naming(const char *directory, const char *media)
{
    struct track_fixture fixture = {.files = {media}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_tracks};
    const struct fmd_segment segment = {.request = {.url = "http://fixture/naming.ts"}};
    const struct fmd_input input = {.segments = &segment, .segment_count = 1, .format = FMD_INPUT_MPEGTS};
    const struct fmd_track_naming track_naming = {
        .label = "Main • source", .track_id = "v1", .resolution = "1920x1080", .range = "HDR10"
    };
    struct fmd_track track = {
        .type = FMD_VIDEO, .output_naming = &track_naming,
        .coded_width = 1920, .coded_height = 1080
    };
    const struct fmd_output_naming naming = {
        .media_title = " Test Film S01E02 ", .year = "2026", .video_quality = "1080p", .video_range = "HDR10"
    };
    const struct fmd_header metadata[] = {
        {"output.titleSuffix", "New Cut"}, {"output.tag", "Group"}, {"artist", "Prepared artist"}
    };
    const struct fmd_header tags[] = {{"X-Container", "explicit"}};
    struct fmd_plan plan = {
        .output_directory = directory, .output_naming = &naming, .metadata = metadata, .metadata_count = 3,
        .tags = tags, .tag_count = 1,
        .inputs = &input, .input_count = 1, .tracks = &track, .track_count = 1, .transport = &transport
    };
    struct fmd_error error = {0};
    if (fmd_validate_plan(&plan, &error) != FMD_OK || fixture.requests[0] != 0) {
        fputs("Plan validation must accept a valid plan without fetching\n", stderr);
        return 1;
    }
    struct fmd_result result;
    if (fmd_run(&plan, &result, &error) != FMD_OK) {
        fprintf(stderr, "Generated filename failed: %s\n", error.message);
        return 1;
    }
    bool has_name = result.output_path != NULL &&
        strstr(result.output_path, "Test.Film.2026.1080p.HDR10.New.Cut.Group.mkv") != NULL;
    fmd_result_release(&result);
    fmd_result_release(&result);
    if (!has_name || result.output_path != NULL) {
        fputs("Output result must own and release the generated path\n", stderr);
        return 1;
    }

    fixture.requests[0] = 0;
    track.coded_height = 0;
    if (fmd_validate_plan(&plan, &error) != FMD_INVALID_ARGUMENT || fixture.requests[0] != 0) {
        fputs("Output dimensions must be supplied as a positive pair\n", stderr);
        return 1;
    }
    track.coded_height = 1080;
    plan.output_file_name = "Nested/chosen.mkv";
    if (fmd_validate_plan(&plan, &error) != FMD_INVALID_ARGUMENT ||
        fmd_run(&plan, &result, &error) != FMD_INVALID_ARGUMENT || fixture.requests[0] != 0 ||
        result.output_path != NULL) {
        fputs("Output basename must reject path components before fetching\n", stderr);
        return 1;
    }
    plan.output_file_name = "chosen.webm";
    if (fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT || fixture.requests[0] != 0) {
        fputs("Output basename must match the container before fetching\n", stderr);
        return 1;
    }
    plan.output_file_name = "Готовый файл.mkv";
    if (fmd_run(&plan, NULL, &error) != FMD_OK) {
        fprintf(stderr, "Explicit filename failed: %s\n", error.message);
        return 1;
    }
    fixture.requests[0] = 0;
    plan.output_file_name = NULL;
    const struct fmd_output_naming episode_naming = {.media_title = "  S01E02  ", .media_id = "Fallback ID"};
    plan.output_naming = &episode_naming;
    plan.metadata_count = 0;
    if (fmd_run(&plan, NULL, &error) != FMD_OK) {
        fprintf(stderr, "Episode-only filename failed: %s\n", error.message);
        return 1;
    }
    fixture.requests[0] = 0;
    plan.output_file_name = "Fallback.mkv";
    plan.output_directory = NULL;
    if (fmd_run(&plan, NULL, &error) != FMD_OK) {
        fprintf(stderr, "Default output directory failed: %s\n", error.message);
        return 1;
    }

    fixture.requests[0] = 0;
    const struct fmd_header series_metadata[] = {{"studio", "Local Studio"}};
    const struct fmd_header series_fields[] = {{"release.edition", "Restored"}};
    const struct fmd_output_naming series_naming = {
        .media_title = "Pilot", .year = "2026", .omit_year = true, .media_kind = "Episode",
        .series_title = "Our Series", .series_original_title = "Original Series", .episode_title = "First Story",
        .has_season_number = true, .has_episode_number = true,
        .output_template = "{!media.year?'Undated':'Dated'}.{media.episodeCode}.{media.episodeTitle}."
                           "{media.metadata.studio}.{release.edition}",
        .series_folder_template = "{media.seriesOriginalTitle}",
        .media_metadata = series_metadata, .media_metadata_count = 1,
        .template_fields = series_fields, .template_field_count = 1
    };
    const struct fmd_header series_tags[] = {
        {"TITLE", "Final title"}, {"ARTIST", "Final artist"}, {"X-Container", "series"}
    };
    const struct fmd_header prepared_tags[] = {
        {"title", "Prepared title"}, {"artist", "Prepared artist"},
        {"creation_time", "2026-03-04T05:06:07Z"}, {"internal.manifest", "private"}
    };
    plan.output_directory = directory;
    plan.output_file_name = NULL;
    plan.output_naming = &series_naming;
    plan.title = "Display title";
    plan.metadata = prepared_tags;
    plan.metadata_count = sizeof(prepared_tags) / sizeof(*prepared_tags);
    plan.tags = series_tags;
    plan.tag_count = sizeof(series_tags) / sizeof(*series_tags);
    if (fmd_run(&plan, NULL, &error) != FMD_OK || fixture.requests[0] != 1) {
        fprintf(stderr, "Series template output failed: %s\n", error.message);
        return 1;
    }
    return 0;
}

static int test_encrypted_mp4(const char *mode, const char *output, const char *media)
{
    struct track_fixture fixture = {.files = {media}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_tracks};
    const struct fmd_segment segment = {.request = {.url = "http://fixture/cenc.mp4"}};
    struct fmd_input input = {
        .segments = &segment, .segment_count = 1, .format = FMD_INPUT_FMP4, .decryption_key = "wrong-key"
    };
    struct fmd_track track = {.type = FMD_VIDEO, .track_id = "Основное видео"};
    struct fmd_plan plan = {
        .output_path = output, .inputs = &input, .input_count = 1,
        .tracks = &track, .track_count = 1, .transport = &transport
    };
    struct fmd_error error = {0};
    if (fmd_run(&plan, NULL, &error) != FMD_INVALID_ARGUMENT || fixture.requests[0] != 0) {
        fputs("Malformed encryption key reached the transport\n", stderr);
        return 1;
    }
    const char *const track_ids[] = {"основное видео"};
    const struct fmd_content_key correct = {
        .key = "00112233445566778899aabbccddeeff", .key_id = "00000000000000000000000000000001",
        .track_ids = track_ids, .track_id_count = 1
    };
    bool by_kid = strcmp(mode, "encrypted-kid") == 0;
    const struct fmd_content_key keys[] = {
        {.key = "ffffffffffffffffffffffffffffffff", .key_id = "00000000000000000000000000000002",
         .track_ids = by_kid ? track_ids : NULL, .track_id_count = by_kid ? 1 : 0},
        correct
    };
    input.decryption_key = NULL;
    plan.content_keys = keys;
    plan.content_key_count = 2;
    if (strcmp(mode, "encrypted-mp4") == 0) {
        input.decryption_key = correct.key;
        plan.content_key_count = 0;
    } else if (by_kid) {
        // The case-insensitive track lookup would find the wrong key first.
        track.key_id = correct.key_id;
    } else if (strcmp(mode, "encrypted-first") == 0) {
        plan.content_keys = &correct;
        plan.content_key_count = 1;
        track.track_id = "Unmapped video";
        input.requires_decryption = true;
    }
    enum fmd_status status = fmd_run(&plan, NULL, &error);
    if (status != FMD_OK) {
        fprintf(stderr, "Encrypted MP4 failed: %s\n", error.message);
    }
    return (int)status;
}

static void check_pruned_progress(void *opaque, const struct fmd_progress *progress)
{
    (void)opaque;
    if (progress->input_count != 1 || progress->track_count != 1 || progress->input_indices == NULL ||
        progress->track_indices == NULL || progress->input_indices[0] != 1 || progress->track_indices[0] != 1 ||
        (progress->dispatched && progress->input_index != 1)) {
        fputs("Pruned progress indices must refer to the supplied plan\n", stderr);
        abort();
    }
}

static enum fmd_status fetch_encrypted_group(void *opaque, const struct fmd_request *request,
                                             const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)error;
    struct track_fixture *fixture = opaque;
    size_t index = request->segment_index;
    if (request->input_index != 0 || index >= 2 || request->probe_range || ++fixture->requests[index] != 1) {
        return FMD_INVALID_ARGUMENT;
    }
    return send_fixture_file(fixture->files[index], receiver, false);
}

static int test_cenc_key_map(const char *output, const char *first, const char *second)
{
    struct track_fixture fixture = {.files = {first, second}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_encrypted_group};
    const struct fmd_segment segments[] = {
        {.request = {.url = "http://fixture/group-0"}, .sequence = 0, .duration_ticks = 1000},
        {.request = {.url = "http://fixture/group-1"}, .sequence = 1, .start_ticks = 1100, .duration_ticks = 1000}
    };
    const struct fmd_input input = {.segments = segments, .segment_count = 2, .format = FMD_INPUT_FMP4,
                                    .timescale = 1000};
    const char *const audio_ids[] = {"main-audio"};
    const struct fmd_content_key keys[] = {
        {.key = "00112233445566778899aabbccddeeff", .key_id = "00000000000000000000000000000001"},
        {.key = "ffeeddccbbaa99887766554433221100", .key_id = "00000000000000000000000000000002",
         .track_ids = audio_ids, .track_id_count = 1}
    };
    const struct fmd_track tracks[] = {
        {.type = FMD_VIDEO, .key_id = "00000000000000000000000000000001"},
        {.type = FMD_AUDIO, .track_id = "Main-Audio"}
    };
    const struct fmd_plan plan = {
        .output_path = output, .transport = &transport, .inputs = &input, .input_count = 1,
        .tracks = tracks, .track_count = 2, .content_keys = keys, .content_key_count = 2,
        .track_title_template = "{track.requiresDecryption?Encrypted:Clear}"
    };
    struct fmd_error error = {0};
    enum fmd_status status = fmd_validate_plan(&plan, &error);
    if (status == FMD_UNSUPPORTED) {
        // Stock versions with only the legacy single-key option reject the map before fetch.
        return fmd_run(&plan, NULL, &error) == FMD_UNSUPPORTED &&
            fixture.requests[0] == 0 && fixture.requests[1] == 0 ? 77 : 1;
    }
    if (status != FMD_OK) {
        fprintf(stderr, "Key map validation failed: %s\n", error.message);
        return 1;
    }
    const struct fmd_track malformed[] = {
        tracks[0], {.type = FMD_AUDIO, .track_id = "Main-Audio", .key_id = "x"}
    };
    struct fmd_plan invalid_plan = plan;
    invalid_plan.tracks = malformed;
    if (fmd_validate_plan(&invalid_plan, &error) != FMD_INVALID_ARGUMENT) {
        fputs("Malformed key ID was accepted\n", stderr);
        return 1;
    }
    status = fmd_run(&plan, NULL, &error);
    if (status != FMD_OK) {
        fprintf(stderr, "Key map mux failed: %s\n", error.message);
    }
    return status != FMD_OK || fixture.requests[0] != 1 || fixture.requests[1] != 1;
}

static int test_ready_default(const char *mode, const char *output, const char *media)
{
    bool prune = strcmp(mode, "empty-subtitle") == 0;
    bool negative_pto = strcmp(mode, "negative-pto") == 0;
    struct track_fixture fixture = {.files = {prune ? NULL : media, media}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_tracks};
    const struct fmd_segment segment = {
        .request = {.url = "http://fixture/audio.mp4"},
        .duration_ticks = negative_pto ? 4 : 0
    };
    const struct fmd_input inputs[] = {
        {.format = FMD_INPUT_WEBVTT},
        {.segments = &segment, .segment_count = 1, .format = FMD_INPUT_FMP4,
         .timescale = negative_pto ? 10 : 0, .presentation_time_offset = negative_pto ? -1 : 0}
    };
    const struct fmd_track tracks[] = {
        {.type = FMD_SUBTITLE},
        {.type = FMD_AUDIO, .input_index = prune ? 1 : 0, .has_stream_index = strcmp(mode, "audio-index-0") == 0}
    };
    const struct fmd_header opening_tags[] = {{"TITLE", "Lower-priority title"}, {"summary", "Opening description"}};
    const struct fmd_header ending_tag = {"summary", "Implicit UID"};
    const struct fmd_chapter chapters[] = {
        {.start_us = 25000, .end_us = 80000, .title = "Opening", .uid = INT64_MAX,
         .tags = opening_tags, .tag_count = sizeof(opening_tags) / sizeof(*opening_tags)},
        {.start_us = 100000, .end_us = -1, .title = "End omitted", .tags = &ending_tag, .tag_count = 1}
    };
    bool add_chapter = strcmp(mode, "chapter-without-end") == 0;
    const struct fmd_plan plan = {
        .output_path = output, .transport = &transport,
        .inputs = prune ? inputs : &inputs[1], .input_count = prune ? 2 : 1,
        .tracks = prune ? tracks : &tracks[1], .track_count = prune ? 2 : 1,
        .chapters = add_chapter ? chapters : NULL,
        .chapter_count = add_chapter ? sizeof(chapters) / sizeof(*chapters) : 0,
        .progress = prune ? check_pruned_progress : NULL
    };
    struct fmd_error error = {0};
    if (fmd_validate_plan(&plan, &error) != FMD_OK || fmd_run(&plan, NULL, &error) != FMD_OK) {
        fprintf(stderr, "%s failed: %s\n", mode, error.message);
        return 1;
    }
    return fixture.requests[prune ? 1 : 0] != 1;
}

static int test_preset_mux(const char *output, const char *media)
{
    static const char json[] =
        "{\"schemaVersion\":2,\"Selection\":{\"SelectedTrackIds\":[\"ЯП\",\"en\"]},"
        "\"TrackNames\":{\"яп\":\"Japanese preset\",\"en\":\"English preset\"},"
        "\"Content\":{\"TrackLanguages\":{\"яп\":\"jpn\",\"en\":\"eng\"},"
        "\"Chapters\":[{\"StartSeconds\":0.1,\"Title\":\"Preset chapter\"}]}}";
    struct track_fixture fixture = {.files = {media}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_tracks};
    const struct fmd_segment segment = {.request = {.url = "http://fixture/audio.mp4"}};
    const struct fmd_input input = {.segments = &segment, .segment_count = 1, .format = FMD_INPUT_FMP4};
    const struct fmd_track tracks[] = {
        {.type = FMD_AUDIO, .track_id = "en", .has_stream_index = true},
        {.type = FMD_AUDIO, .track_id = "яп", .has_stream_index = true, .stream_index = 1}
    };
    const struct fmd_plan base = {
        .output_path = output, .transport = &transport, .inputs = &input, .input_count = 1,
        .tracks = tracks, .track_count = 2
    };
    struct fmd_error error = {0};
    struct fmd_result result = {0};
    struct fmd_preset *preset = NULL;
    struct fmd_preset_plan *applied = NULL;
    enum fmd_status status = fmd_preset_parse(json, sizeof(json) - 1, &preset, &error);
    if (status == FMD_OK) {
        status = fmd_preset_apply(preset, &base, &applied, &error);
    }
    if (status == FMD_OK) {
        status = fmd_run(fmd_preset_plan_get(applied), &result, &error);
    }
    fmd_preset_plan_release(applied);
    fmd_preset_release(preset);
    bool published = result.output_path != NULL && strcmp(result.output_path, output) == 0;
    fmd_result_release(&result);
    if (status != FMD_OK) {
        fprintf(stderr, "Preset mux failed: %s\n", error.message);
    }
    return status != FMD_OK || !published || fixture.requests[0] != 1;
}

static int test_webm_text_roles(const char *output, const char *audio, const char *captions,
                                const char *descriptions, const char *metadata)
{
    struct track_fixture fixture = {.files = {audio, captions, descriptions, metadata}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_tracks};
    const struct fmd_segment segments[] = {
        {.request = {.url = "http://fixture/audio.webm"}, .group_demuxer = "webm"},
        {.request = {.url = "http://fixture/captions.vtt"}},
        {.request = {.url = "http://fixture/descriptions.vtt"}},
        {.request = {.url = "http://fixture/metadata.vtt"}}
    };
    const struct fmd_input inputs[] = {
        {.segments = &segments[0], .segment_count = 1},
        {.segments = &segments[1], .segment_count = 1, .format = FMD_INPUT_WEBVTT},
        {.segments = &segments[2], .segment_count = 1, .format = FMD_INPUT_WEBVTT},
        {.segments = &segments[3], .segment_count = 1, .format = FMD_INPUT_WEBVTT}
    };
    const struct fmd_track tracks[] = {
        {.type = FMD_AUDIO},
        {.input_index = 1, .type = FMD_SUBTITLE, .flags = FMD_TRACK_CAPTIONS},
        {.input_index = 2, .type = FMD_SUBTITLE, .flags = FMD_TRACK_TEXT_DESCRIPTIONS},
        {.input_index = 3, .type = FMD_SUBTITLE, .flags = FMD_TRACK_TIMED_METADATA}
    };
    const struct fmd_plan plan = {
        .output_path = output, .container = "webm", .subtitle_codec = "copy", .transport = &transport,
        .inputs = inputs, .input_count = sizeof(inputs) / sizeof(*inputs),
        .tracks = tracks, .track_count = sizeof(tracks) / sizeof(*tracks)
    };
    struct fmd_error error = {0};
    struct fmd_track invalid_subtitle = tracks[1];
    invalid_subtitle.flags |= FMD_TRACK_TIMED_METADATA;
    struct fmd_plan invalid_plan = plan;
    invalid_plan.tracks = (const struct fmd_track[]){tracks[0], invalid_subtitle, tracks[2], tracks[3]};
    if (fmd_validate_plan(&invalid_plan, &error) != FMD_INVALID_ARGUMENT) {
        fputs("Mutually exclusive WebM text roles were accepted\n", stderr);
        return 1;
    }
    if (fmd_run(&plan, NULL, &error) != FMD_OK) {
        fprintf(stderr, "WebM text roles failed: %s\n", error.message);
        return 1;
    }
    for (size_t i = 0; i < plan.input_count; ++i) {
        if (fixture.requests[i] != 1) {
            return 1;
        }
    }
    return 0;
}

static int test_presentation_container(const char *mode, const char *output, const char *media, const char *cover_path)
{
    bool webm = strcmp(mode, "webm") == 0;
    bool timecode = strcmp(mode, "mov-timecode") == 0;
    const struct fmd_segment segment = {
        .request = {.url = "http://fixture/presentation"}, .group_demuxer = webm ? "webm" : NULL
    };
    const struct fmd_input input = {
        .segments = &segment, .segment_count = 1, .format = webm ? FMD_INPUT_AUTO : FMD_INPUT_FMP4
    };
    const struct fmd_track track = {.type = webm ? FMD_AUDIO : FMD_VIDEO};
    const struct fmd_cover_art cover = {.path = cover_path};
    const struct fmd_header tags[] = {
        {"timecode", "00:00:12:03"}, {"X-Presentation", "Private tag"}
    };
    const struct fmd_header options[] = {
        {fmd_mux_option_name(FMD_MUX_USE_METADATA_TAGS), timecode ? "1" : "0"},
        {fmd_mux_option_name(FMD_MUX_WRITE_TMCD), timecode ? "1" : "0"}
    };
    struct track_fixture fixture = {.files = {media}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_tracks};
    const struct fmd_retry_policy retry = {0};
    const struct fmd_plan plan = {
        .output_path = output, .container = webm ? "webm" : "mov",
        .inputs = &input, .input_count = 1, .tracks = &track, .track_count = 1,
        .transport = &transport, .retry_policy = &retry,
        .cover_arts = webm ? &cover : NULL, .cover_art_count = webm ? 1 : 0,
        .tags = webm ? NULL : tags, .tag_count = webm ? 0 : sizeof(tags) / sizeof(*tags),
        .mux_options = webm ? NULL : options, .mux_option_count = webm ? 0 : sizeof(options) / sizeof(*options)
    };
    struct fmd_error error = {0};
    if (fmd_run(&plan, NULL, &error) != FMD_OK || fixture.requests[0] != 1) {
        fprintf(stderr, "%s output failed: %s\n", mode, error.message);
        return 1;
    }
    return 0;
}

static int test_native_stream_parameters(const char *output, const char *media, const char *captions)
{
    AVFormatContext *source = NULL;
    if (avformat_open_input(&source, media, NULL, NULL) < 0) {
        return 1;
    }
    if (avformat_find_stream_info(source, NULL) < 0 ||
        source->nb_streams < 3 || source->streams[0]->codecpar->codec_type != AVMEDIA_TYPE_VIDEO ||
        source->streams[2]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
        avformat_close_input(&source);
        return 1;
    }
    AVCodecParameters *video = avcodec_parameters_alloc();
    AVCodecParameters *audio = avcodec_parameters_alloc();
    bool copied = video != NULL && audio != NULL &&
        avcodec_parameters_copy(video, source->streams[0]->codecpar) >= 0 &&
        avcodec_parameters_copy(audio, source->streams[2]->codecpar) >= 0;
    avformat_close_input(&source);
    int result = 1;
    if (!copied) {
        goto cleanup;
    }
    size_t light_size = 0;
    AVContentLightMetadata *light = av_content_light_metadata_alloc(&light_size);
    if (light == NULL) {
        goto cleanup;
    }
    light->MaxCLL = 1000;
    light->MaxFALL = 400;
    if (av_packet_side_data_add(&video->coded_side_data, &video->nb_coded_side_data,
                                AV_PKT_DATA_CONTENT_LIGHT_LEVEL, light, light_size, 0) == NULL) {
        av_free(light);
        goto cleanup;
    }
    video->color_primaries = AVCOL_PRI_BT2020;
    video->color_trc = AVCOL_TRC_SMPTE2084;
    video->color_space = AVCOL_SPC_BT2020_NCL;
    video->color_range = AVCOL_RANGE_JPEG;
    audio->bits_per_raw_sample = 24;
    struct track_fixture fixture = {.files = {media, captions}};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_tracks};
    const struct fmd_segment segments[] = {
        {.request = {.url = "http://fixture/native-parameters.mp4"}},
        {.request = {.url = "http://fixture/descriptions.vtt"}}
    };
    const struct fmd_input inputs[] = {
        {.segments = &segments[0], .segment_count = 1, .format = FMD_INPUT_FMP4},
        {.segments = &segments[1], .segment_count = 1, .format = FMD_INPUT_WEBVTT}
    };
    const struct fmd_track tracks[] = {
        {.type = FMD_VIDEO, .has_stream_index = true, .sample_aspect_ratio = {2, 1},
         .frame_rate = {50, 1}, .codec_parameters = video},
        {.type = FMD_AUDIO, .has_stream_index = true, .stream_index = 2,
         .flags = FMD_TRACK_DUBBED, .codec_parameters = audio},
        {.input_index = 1, .type = FMD_SUBTITLE, .subtitle_codec = "copy", .flags = FMD_TRACK_TEXT_DESCRIPTIONS}
    };
    const struct fmd_header mux_tags[] = {{"encoding_tool", "FMD Matroska API"}};
    const struct fmd_plan plan = {
        .inputs = inputs, .input_count = 2, .tracks = tracks, .track_count = 3,
        .transport = &transport, .output_path = output,
        .tags = mux_tags, .tag_count = 1
    };
    struct fmd_error error = {0};
    struct fmd_plan invalid_plan = plan;
    struct fmd_track invalid_track = tracks[0];
    invalid_track.sample_aspect_ratio.denominator = 0;
    invalid_plan.tracks = (const struct fmd_track[]){invalid_track, tracks[1], tracks[2]};
    enum fmd_status invalid_ratio = fmd_validate_plan(&invalid_plan, &error);
    invalid_track = tracks[1];
    invalid_track.flags |= FMD_TRACK_ORIGINAL;
    invalid_plan.tracks = (const struct fmd_track[]){tracks[0], invalid_track, tracks[2]};
    enum fmd_status invalid_flags = fmd_validate_plan(&invalid_plan, &error);
    invalid_track = tracks[2];
    invalid_track.flags = FMD_TRACK_TIMED_METADATA;
    invalid_plan.tracks = (const struct fmd_track[]){tracks[0], tracks[1], invalid_track};
    enum fmd_status invalid_role = fmd_validate_plan(&invalid_plan, &error);
    invalid_track = tracks[1];
    invalid_track.codec_parameters = video;
    invalid_plan.tracks = (const struct fmd_track[]){tracks[0], invalid_track, tracks[2]};
    enum fmd_status invalid_parameters = fmd_validate_plan(&invalid_plan, &error);
    enum AVCodecID codec = video->codec_id;
    video->codec_id = AV_CODEC_ID_H264;
    enum fmd_status mismatched_codec = fmd_run(&plan, NULL, &error);
    video->codec_id = codec;
    memset(fixture.requests, 0, sizeof(fixture.requests));
    enum fmd_status status = fmd_run(&plan, NULL, &error);
    if (invalid_ratio != FMD_INVALID_ARGUMENT || invalid_flags != FMD_INVALID_ARGUMENT ||
        invalid_role != FMD_INVALID_ARGUMENT || invalid_parameters != FMD_INVALID_ARGUMENT ||
        mismatched_codec != FMD_MEDIA_ERROR || status != FMD_OK) {
        fprintf(stderr, "Track parameter contract failed with status %d: %s\n", (int)status, error.message);
    } else {
        result = 0;
    }

cleanup:
    avcodec_parameters_free(&audio);
    avcodec_parameters_free(&video);
    return result;
}

int main(int argc, char **argv)
{
    fmd_test_load_ffmpeg();
    if (argc == 7 && strcmp(argv[1], "webm-text") == 0) {
        return test_webm_text_roles(argv[2], argv[3], argv[4], argv[5], argv[6]);
    }
    if (argc == 5 && strcmp(argv[2], "stream-parameters") == 0) {
        return test_native_stream_parameters(argv[1], argv[3], argv[4]);
    }
    if (argc == 7 && strcmp(argv[1], "generic-attachments") == 0) {
        return test_generic_attachments(argv[2], argv[3], argv[4], argv[5], argv[6]);
    }
    if (argc == 6 && strcmp(argv[1], "presentation-container") == 0) {
        return test_presentation_container(argv[2], argv[3], argv[4], argv[5]);
    }
    if (argc == 4 && strcmp(argv[1], "preset-mux") == 0) {
        return test_preset_mux(argv[2], argv[3]);
    }
    if (argc == 5 && strcmp(argv[1], "encrypted-map") == 0) {
        return test_cenc_key_map(argv[2], argv[3], argv[4]);
    }
    if (argc == 4 && strncmp(argv[1], "encrypted-", 10) == 0) {
        return test_encrypted_mp4(argv[1], argv[2], argv[3]);
    }
    if (argc == 5 && strcmp(argv[1], "ready-default") == 0) {
        return test_ready_default(argv[2], argv[3], argv[4]);
    }
    if (argc == 4 && strcmp(argv[1], "output-naming") == 0) {
        return test_output_naming(argv[2], argv[3]);
    }
    if (argc == 8 && strcmp(argv[2], "cover-art") == 0) {
        return test_cover_art(argv[1], argv[3], argv[4], argv[5], argv[6], argv[7]);
    }
    if (argc == 6 && strcmp(argv[2], "track-metadata") == 0) {
        return test_tracks(argv[1], argv[3], argv[4], argv[5]);
    }
    if (argc == 4 && strcmp(argv[2], "input-groups") == 0) {
        return test_input_groups(argv[1], argv[3], false);
    }
    if (argc == 4 && strcmp(argv[2], "inherited-input-groups") == 0) {
        return test_input_groups(argv[1], argv[3], true);
    }
    if (argc == 3 && strcmp(argv[2], "invalid-plan") == 0) {
        return test_invalid_plan(argv[1]);
    }
    if (argc < 6) {
        return 2;
    }
    struct fixture fixture = {
        .mode = argv[2], .gate = argv[3], .files = argv + 4, .count = (size_t)argc - 4,
        .output_path = argv[1], .known_total = strcmp(argv[2], "overwrite") == 0
    };
    struct fmd_segment *segments = calloc(fixture.count, sizeof(*segments));
    char (*urls)[48] = calloc(fixture.count, sizeof(*urls));
    if (segments == NULL || urls == NULL) {
        free(urls);
        free(segments);
        return 2;
    }
    const struct fmd_header segment_headers[] = {{"X-Scope", "segment"}};
    for (size_t index = 0; index < fixture.count; ++index) {
        long length = fixture_file_length(fixture.files[index]);
        if (length <= 0) {
            free(urls);
            free(segments);
            return 2;
        }
        fixture.expected_bytes += (uint64_t)length;
        (void)snprintf(urls[index], sizeof(urls[index]), "http://fixture/%zu", index);
        segments[index] = (struct fmd_segment){
            .request = { .url = urls[index], .headers = segment_headers, .header_count = 1,
                         .expected_length = fixture.known_total ? (uint64_t)length : 0 },
            .duration_us = 1000000
        };
    }
    const struct fmd_transport transport = { .context = &fixture, .fetch = fetch_fixture };
    const struct fmd_retry_policy one_attempt = {0};
    const struct fmd_header input_headers[] = {{"X-Input", "input"}, {"X-SCOPE", "input"}};
    const struct fmd_header input_cookies[] = {{"CookieName", "new"}, {"cookiename", "distinct"}};
    const struct fmd_header plan_headers[] = {{"x-scope", "session"}};
    const struct fmd_header plan_cookies[] = {{"CookieName", "old"}};
    const struct fmd_chapter chapter = {.start_us = 200000, .end_us = 800000, .title = "Probe chapter"};
    const unsigned char attachment_data[] = {1, 2, 3};
    const struct fmd_attachment attachment = {
        .filename = "probe.bin", .mime_type = "application/octet-stream",
        .data = attachment_data, .size = sizeof(attachment_data)
    };
    const struct fmd_input input = {
        .segments = segments, .segment_count = fixture.count, .format = FMD_INPUT_MPEGTS,
        .http = {.headers = input_headers, .header_count = 2, .cookies = input_cookies, .cookie_count = 2}
    };
    const struct fmd_track track = { .type = FMD_VIDEO, .title = "Probe track" };
    const struct fmd_plan plan = {
        .output_path = argv[1], .inputs = &input, .input_count = 1, .tracks = &track, .track_count = 1,
        .transport = &transport, .parallelism = 1, .is_cancelled = test_cancel, .cancel_context = &fixture,
        .retry_policy = &one_attempt,
        .http_options = &fixture_http,
        .http = {.headers = plan_headers, .header_count = 1, .cookies = plan_cookies, .cookie_count = 1},
        .progress = observe_progress, .progress_context = &fixture,
        .title = "Probe title", .chapters = &chapter, .chapter_count = 1,
        .overwrite = strcmp(fixture.mode, "overwrite") == 0 || strcmp(fixture.mode, "cancel-overwrite") == 0,
        .attachments = &attachment, .attachment_count = strcmp(fixture.mode, "overwrite") == 0 ? 1 : 0
    };
    struct fmd_error error;
    struct fmd_result result = {0};
    enum fmd_status status = fmd_run(&plan, &result, &error);
    bool published_path = status == FMD_OK ? result.output_path != NULL && strcmp(result.output_path, argv[1]) == 0 :
        result.output_path == NULL;
    fmd_result_release(&result);
    free(urls);
    free(segments);
    if (status != FMD_OK) {
        (void)fprintf(stderr, "%s (%d)\n", error.message, status);
    }
    if (status == FMD_RETRY_EXHAUSTED && error.cause != FMD_HTTP_ERROR) {
        return FMD_SYSTEM_ERROR;
    }
    enum fmd_progress_stage terminal = status == FMD_OK ? FMD_COMPLETED :
        status == FMD_CANCELLED ? FMD_CANCELED : FMD_FAULTED;
    if (!published_path || fixture.invalid_progress || !fixture.observed_work || fixture.stage != terminal) {
        fputs("Invalid progress or payload accounting\n", stderr);
        return FMD_SYSTEM_ERROR;
    }
    return (int)status;
}
