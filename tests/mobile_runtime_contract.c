#include "mobile_runtime_contract.h"
#include "ffmpeg_downloader.h"

#include <stdio.h>
#include <string.h>

struct fixture {
    const char *input;
    size_t requests;
};

static enum fmd_status fetch_local(void *opaque, const struct fmd_request *request,
                                   const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)error;
    struct fixture *fixture = opaque;
    if (++fixture->requests != 1 || request->input_index != 0 || request->segment_index != 0) {
        return FMD_INVALID_ARGUMENT;
    }
    FILE *file = fopen(fixture->input, "rb");
    if (file == NULL) {
        return FMD_HTTP_ERROR;
    }
    enum fmd_status status = FMD_OK;
    unsigned char buffer[8192];
    size_t count;
    do {
        count = fread(buffer, 1, sizeof(buffer), file);
        if (count != 0) {
            status = receiver->write(receiver->context, buffer, count);
        }
    } while (count == sizeof(buffer) && status == FMD_OK);
    bool read_error = ferror(file) != 0;
    return fclose(file) != 0 || read_error ? FMD_HTTP_ERROR : status;
}

static bool expect_status(const char *operation, enum fmd_status actual, enum fmd_status expected,
                          const struct fmd_error *error)
{
    if (actual == expected && (actual == FMD_OK || error->code == actual)) {
        return true;
    }
    fprintf(stderr, "%s returned %d (error %d), expected %d: %s\n", operation, (int)actual,
            (int)error->code, (int)expected, error->message);
    return false;
}

bool fmd_mobile_runtime_contract(const char *runtime, const char *input, const char *output)
{
    struct fixture fixture = {.input = input};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_local};
    const struct fmd_segment segment = {.request = {.url = "http://fixture/runtime.ts"}};
    const struct fmd_input source = {.segments = &segment, .segment_count = 1, .format = FMD_INPUT_MPEGTS};
    const struct fmd_track tracks[] = {
        {.type = FMD_AUDIO, .title = "Runtime audio", .language = "eng"},
        {.type = FMD_VIDEO, .title = "Runtime video"}
    };
    const struct fmd_chapter chapter = {.start_us = 0, .end_us = 400000, .title = "Runtime chapter"};
    const struct fmd_retry_policy retry = {0};
    const struct fmd_plan plan = {
        .output_path = output, .inputs = &source, .input_count = 1, .tracks = tracks, .track_count = 2,
        .chapters = &chapter, .chapter_count = 1, .transport = &transport, .retry_policy = &retry
    };
    struct fmd_error error = {0};
    struct fmd_result result = {0};
    bool preflight = expect_status("run before runtime selection", fmd_run(&plan, &result, &error),
                                   FMD_RUNTIME_ERROR, &error) && result.output_path == NULL && fixture.requests == 0;
    fmd_result_release(&result);
    if (!preflight ||
        !expect_status("invalid runtime argument", fmd_load_ffmpeg("relative-directory", &error),
                       FMD_INVALID_ARGUMENT, &error) ||
        !expect_status("runtime path is a file", fmd_load_ffmpeg(input, &error), FMD_RUNTIME_ERROR, &error) ||
        !expect_status("load app-supplied FFmpeg", fmd_load_ffmpeg(runtime, &error), FMD_OK, &error) ||
        !expect_status("reuse app-supplied FFmpeg", fmd_load_ffmpeg(runtime, &error), FMD_OK, &error)) {
        return false;
    }

    bool ok = expect_status("validate mobile plan", fmd_validate_plan(&plan, &error), FMD_OK, &error) &&
        expect_status("remux mobile fixture", fmd_run(&plan, &result, &error), FMD_OK, &error) &&
        fixture.requests == 1 && result.output_path != NULL && strcmp(result.output_path, output) == 0;
    fmd_result_release(&result);
    return ok;
}
