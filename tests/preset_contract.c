#include "ffmpeg_downloader_preset.h"
#include "test_ffmpeg.h"

#include <stdio.h>
#include <string.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "Line %d: %s (%s)\n", __LINE__, #expression, error.message); \
        return false; \
    } \
} while (false)

static enum fmd_status unexpected_fetch(void *context, const struct fmd_request *request,
                                        const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)context;
    (void)request;
    (void)receiver;
    (void)error;
    return FMD_SYSTEM_ERROR;
}

static const struct fmd_segment segments[] = {
    {.request.url = "https://example.test/a"},
    {.request.url = "https://example.test/unused"},
    {.request.url = "https://example.test/b"}
};
static const struct fmd_input inputs[] = {
    {.segments = &segments[0], .segment_count = 1},
    {.segments = &segments[1], .segment_count = 1},
    {.segments = &segments[2], .segment_count = 1}
};
static const struct fmd_track tracks[] = {
    {.track_id = "A", .type = FMD_VIDEO},
    {.track_id = "unused", .type = FMD_AUDIO, .input_index = 1},
    {.track_id = "B", .type = FMD_AUDIO, .input_index = 2, .clear_flags = FMD_TRACK_DEFAULT}
};
static const struct fmd_transport transport = {.fetch = unexpected_fetch};
static const struct fmd_plan prepared = {
    .inputs = inputs, .input_count = 3, .tracks = tracks, .track_count = 3,
    .transport = &transport, .output_path = "prepared.mkv"
};

static enum fmd_status parse(const char *json, struct fmd_preset **preset, struct fmd_error *error)
{
    return fmd_preset_parse(json, strlen(json), preset, error);
}

static bool invalid_presets(void)
{
    const char *const invalid[] = {
        "{}", "{\"schemaVersion\":1}", "{\"schemaVersion\":3}", "{\"schemaVersion\":2.0}",
        "{\"schemaVersion\":1,\"SchemaVersion\":2}", "{\"schemaVersion\":2,\"extra\":true}",
        "{\"schemaVersion\":2,\"Download\":null}", "{\"schemaVersion\":2,\"Content\":{\"Metadata\":null}}",
        "{\"schemaVersion\":2,\"Download\":{\"Pipeline\":{\"RetryDelaySeconds\":-1}}}",
        "{\"schemaVersion\":2,\"Download\":{\"Pipeline\":{\"RetryDelaySeconds\":1e99999}}}",
        "{\"schemaVersion\":2,\"Download\":{\"Pipeline\":{\"Unused\":true}}}",
        "{\"schemaVersion\":2,\"Download\":{\"RequestHeaders\":{\"HOST\":\"foreign.test\"}}}",
        "{\"schemaVersion\":2,\"Download\":{\"RequestHeaders\":{\"X-Bad\":\"bad\\r\\nvalue\"}}}",
        "{\"schemaVersion\":2,\"Download\":{\"RequestHeaders\":{\"X-Case\":\"a\",\"x-case\":\"b\"}}}",
        "{\"schemaVersion\":2,\"Content\":{\"TrackCookies\":{\"A\":{\"x\":\"a;b\"}}}}",
        "{\"schemaVersion\":2,\"Content\":{\"SubtitleTranscodeMode\":\"Transcode\"}}",
        "{\"schemaVersion\":2,\"Content\":{\"SubtitleTranscodeMode\":2}}",
        "{\"schemaVersion\":2,\"Content\":{\"Chapters\":[{\"StartSeconds\":2,\"EndSeconds\":1,\"Title\":\"x\"}]}}",
        "{\"schemaVersion\":2,\"Output\":{\"Container\":2,\"FileName\":\"wrong.mkv\"}}",
        "{\"schemaVersion\":2,\"Output\":{\"FileName\":\"nested/a.mkv\"}}",
        "{\"schemaVersion\":2,\"Selection\":{\"SelectedTrackIds\":[\"A\",\"a\"]}}",
        "{\"schemaVersion\":2,\"PresetName\":\"\\uD800\"}",
        "{\"schemaVersion\":2,\"PresetName\":\"\\u0000\"}",
        "{\"schemaVersion\":2,\"PresetName\":\"\xF0\x80\x80\x80\"}",
        "{\"schemaVersion\":2,\"PresetName\":\"x\"}x",
        "{\"schemaVersion\":2,}", "{/*ignored?*/\"schemaVersion\":2}"
    };
    struct fmd_error error = {0};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        struct fmd_preset *preset = NULL;
        if (parse(invalid[i], &preset, &error) != FMD_INVALID_ARGUMENT || preset != NULL ||
            error.code != FMD_INVALID_ARGUMENT || error.message[0] == '\0') {
            fprintf(stderr, "Invalid preset case %zu unexpectedly passed.\n", i);
            fmd_preset_release(preset);
            return false;
        }
    }
    return true;
}

static bool defaults(void)
{
    struct fmd_preset *preset = NULL;
    struct fmd_preset_plan *applied = NULL;
    struct fmd_error error = {0};
    CHECK(parse("{\"schemaVersion\":2}", &preset, &error) == FMD_OK);
    CHECK(fmd_preset_apply(preset, &prepared, &applied, &error) == FMD_OK);
    const struct fmd_plan *plan = fmd_preset_plan_get(applied);
    CHECK(plan->track_count == 3 && plan->input_count == 3);
    CHECK(plan->tracks[1].input_index == 1 && plan->inputs[1].segments == inputs[1].segments);
    CHECK(plan->parallelism == 4 && plan->bandwidth_bytes_per_second == 0);
    CHECK(plan->retry_policy->max_retries == 5 && plan->retry_policy->max_fallbacks == 5);
    CHECK(plan->retry_policy->delay_ms == 2000 && plan->retry_policy->reconnect);
    CHECK(!plan->http_options->disable_tls_verification);
    CHECK(strcmp(plan->container, "matroska") == 0 && strcmp(plan->subtitle_codec, "subrip") == 0);
    CHECK(strcmp(plan->output_path, prepared.output_path) == 0);
    fmd_preset_plan_release(applied);
    fmd_preset_release(preset);
    return true;
}

static bool apply_settings(void)
{
    const char json[] =
        "{\"SchemaVersion\":2,\"PresetName\":\"Preset \\uD83C\\uDFAC\",\"Description\":\"label\","
        "\"Ffmpeg\":{\"Root\":\"C:/FFmpeg\"},\"Output\":{\"Directory\":\"library\",\"FileName\":\"movie.MKV\",\"Container\":0},"
        "\"Download\":{\"MaxParallelDownloads\":7,\"Pipeline\":{\"MaxRetryCount\":0,\"MaxFallbackCount\":3,"
        "\"RetryDelaySeconds\":1.25,\"AllowParallelDownloads\":false,\"EnableThrottling\":true,\"MaxBandwidthKib\":85,"
        "\"Proxy\":\"http://proxy.test:8080\",\"UserAgent\":\"local-agent\",\"Reconnect\":false,\"VerifyTls\":false},"
        "\"RequestHeaders\":{\"X-Config\":\"global\"},\"Cookies\":{\"Name\":\"a\",\"name\":\"b\"}},"
        "\"Selection\":{\"SelectedTrackIds\":[\"b\",\"A\"]},\"TrackNames\":{\"B\":\"Audio \\u0411\"},"
        "\"Content\":{\"SubtitleFormat\":1,\"SubtitleTranscodeMode\":0,\"Metadata\":{\"artist\":\"example\"},"
        "\"AttachedPictures\":[{\"Path\":\"cover.png\",\"FileName\":\" \"}],"
        "\"Chapters\":[{\"StartSeconds\":1.25,\"Title\":\"Start\"}],"
        "\"TrackLanguages\":{\"b\":\"rus\"},\"DefaultTrackIds\":[\"B\"],\"TrackMetadata\":{\"B\":{\"artist\":\"Track artist\"}},"
        "\"TrackRequestHeaders\":{\"B\":{\"X-Config\":\"local\"}},\"TrackCookies\":{\"B\":{\"Name\":\"new\"}},"
        "\"TrackFlags\":{\"AudioDescriptionTrackIds\":[\"B\"]},\"MuxOptions\":{\"write_crc32\":\"0\"}}}";
    struct fmd_error error = {0};
    struct fmd_preset *preset = NULL;
    struct fmd_preset_plan *applied = NULL;
    CHECK(parse(json, &preset, &error) == FMD_OK);
    const struct fmd_preset_info *info = fmd_preset_get_info(preset);
    CHECK(strcmp(info->name, "Preset \xF0\x9F\x8E\xAC") == 0 && strcmp(info->description, "label") == 0);
    CHECK(strcmp(info->ffmpeg_root, "C:/FFmpeg") == 0);
    CHECK(info->selected_track_count == 2 && strcmp(info->selected_track_ids[0], "b") == 0);
    CHECK(fmd_preset_apply(preset, &prepared, &applied, &error) == FMD_OK);
    const struct fmd_plan *plan = fmd_preset_plan_get(applied);
    CHECK(plan->track_count == 2 && plan->input_count == 2);
    CHECK(strcmp(plan->tracks[0].track_id, "B") == 0 && plan->tracks[0].input_index == 0);
    CHECK(strcmp(plan->tracks[1].track_id, "A") == 0 && plan->tracks[1].input_index == 1);
    CHECK(plan->inputs[0].segments == inputs[2].segments && plan->inputs[1].segments == inputs[0].segments);
    CHECK(plan->parallelism == 1 && plan->bandwidth_bytes_per_second == 85 * 1024);
    CHECK(plan->retry_policy->max_retries == 0 && plan->retry_policy->max_fallbacks == 3);
    CHECK(plan->retry_policy->delay_ms == 1250 && !plan->retry_policy->reconnect);
    CHECK(plan->http_options->disable_tls_verification);
    CHECK(strcmp(plan->http_options->proxy_url, "http://proxy.test:8080") == 0);
    CHECK(strcmp(plan->http_options->user_agent, "local-agent") == 0);
    CHECK(strcmp(plan->subtitle_codec, "copy") == 0 && plan->output_path == NULL);
    CHECK(strcmp(plan->output_directory, "library") == 0 && strcmp(plan->output_file_name, "movie.MKV") == 0);
    CHECK(plan->http.header_count == 1 && strcmp(plan->http.headers[0].value, "global") == 0);
    CHECK(plan->http.cookie_count == 2 && strcmp(plan->http.cookies[1].name, "name") == 0);
    CHECK(plan->inputs[0].http.header_count == 1 && strcmp(plan->inputs[0].http.headers[0].value, "local") == 0);
    CHECK(plan->inputs[0].http.cookie_count == 1 && strcmp(plan->inputs[0].http.cookies[0].value, "new") == 0);
    CHECK(strcmp(plan->tracks[0].title, "Audio \xD0\x91") == 0 && strcmp(plan->tracks[0].language, "rus") == 0);
    CHECK(plan->tracks[0].flags == (FMD_TRACK_DEFAULT | FMD_TRACK_AUDIO_DESCRIPTION) && plan->tracks[0].clear_flags == 0);
    CHECK(plan->tracks[0].metadata_count == 1 && strcmp(plan->tracks[0].metadata[0].value, "Track artist") == 0);
    CHECK(plan->metadata_count == 1 && strcmp(plan->metadata[0].value, "example") == 0);
    CHECK(plan->cover_art_count == 1 && strcmp(plan->cover_arts[0].path, "cover.png") == 0);
    CHECK(plan->cover_arts[0].filename == NULL);
    CHECK(plan->chapter_count == 1 && plan->chapters[0].start_us == 1250000 && plan->chapters[0].end_us == -1);
    CHECK(plan->mux_option_count == 1 && strcmp(plan->mux_options[0].name, "write_crc32") == 0);
    CHECK(prepared.tracks[0].input_index == 0 && prepared.tracks[2].title == NULL);
    fmd_preset_plan_release(applied);
    fmd_preset_release(preset);
    return true;
}

static bool shared_input(void)
{
    struct fmd_plan shared = prepared;
    struct fmd_track shared_tracks[] = {tracks[0], tracks[2]};
    shared_tracks[1].input_index = 0;
    shared.tracks = shared_tracks;
    shared.track_count = 2;
    struct fmd_preset *preset = NULL;
    struct fmd_preset_plan *applied = NULL;
    struct fmd_error error = {0};
    CHECK(parse("{\"schemaVersion\":2,\"Content\":{\"TrackRequestHeaders\":{\"A\":{\"X-Input\":\"a\"}}}}",
                &preset, &error) == FMD_OK);
    CHECK(fmd_preset_apply(preset, &shared, &applied, &error) == FMD_INVALID_ARGUMENT);
    CHECK(applied == NULL && strstr(error.message, "shared") != NULL);
    fmd_preset_release(preset);

    CHECK(parse("{\"schemaVersion\":2,\"Download\":{\"RequestHeaders\":{\"x-input\":\"a\"}},"
                "\"Content\":{\"TrackRequestHeaders\":{\"A\":{\"X-Input\":\"a\"}}}}", &preset, &error) == FMD_OK);
    CHECK(fmd_preset_apply(preset, &shared, &applied, &error) == FMD_OK);
    const struct fmd_plan *plan = fmd_preset_plan_get(applied);
    CHECK(plan->input_count == 1 && plan->track_count == 2);
    CHECK(plan->tracks[0].input_index == plan->tracks[1].input_index && plan->inputs[0].segments == inputs[0].segments);
    fmd_preset_plan_release(applied);
    fmd_preset_release(preset);

    CHECK(parse("{\"schemaVersion\":2,\"Selection\":{\"SelectedTrackIds\":[\"missing\"]}}", &preset, &error) == FMD_OK);
    CHECK(fmd_preset_apply(preset, &shared, &applied, &error) == FMD_INVALID_ARGUMENT);
    CHECK(applied == NULL && strstr(error.message, "track id") != NULL);
    fmd_preset_release(preset);
    return true;
}

static bool subtitle_mode(void)
{
    struct fmd_plan with_subtitle = prepared;
    struct fmd_track subtitle_tracks[] = {tracks[0], tracks[2]};
    subtitle_tracks[1].type = FMD_SUBTITLE;
    subtitle_tracks[1].subtitle_codec = "copy";
    with_subtitle.tracks = subtitle_tracks;
    with_subtitle.track_count = 2;
    struct fmd_preset *preset = NULL;
    struct fmd_preset_plan *applied = NULL;
    struct fmd_error error = {0};
    CHECK(parse("{\"schemaVersion\":2,\"Content\":{\"SubtitleFormat\":1,\"SubtitleTranscodeMode\":1}}",
                &preset, &error) == FMD_OK);
    CHECK(fmd_preset_apply(preset, &with_subtitle, &applied, &error) == FMD_OK);
    const struct fmd_plan *plan = fmd_preset_plan_get(applied);
    CHECK(strcmp(plan->subtitle_codec, "webvtt") == 0 && plan->tracks[1].subtitle_codec == NULL);
    fmd_preset_plan_release(applied);
    fmd_preset_release(preset);
    return true;
}

int main(void)
{
    if (!fmd_test_load_ffmpeg()) {
        return 1;
    }
    return invalid_presets() && defaults() && apply_settings() && shared_input() && subtitle_mode() ? 0 : 1;
}
