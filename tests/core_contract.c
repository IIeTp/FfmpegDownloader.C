#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "ffmpeg_downloader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

// Match fmd_cancel_fn.
// cppcheck-suppress constParameterCallback
static bool test_cancel(void *opaque)
{
    const struct fixture *fixture = opaque;
    return strcmp(fixture->mode, "cancel") == 0 && marker_exists(fixture->gate);
}

// Match the injectable transport callback.
// cppcheck-suppress constParameterCallback
static enum fmd_status fetch_fixture(void *opaque, const struct fmd_request *request,
                                    const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)error;
    const struct fixture *fixture = opaque;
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
        while (strcmp(fixture->mode, "cancel") == 0 || !marker_exists(fixture->gate)) {
            if (receiver->is_cancelled(receiver->context)) {
                return FMD_CANCELLED;
            }
            if (++waits == 1500) {
                return FMD_HTTP_ERROR;
            }
            short_wait();
        }
    }
    FILE *file = fopen(fixture->files[index], "rb");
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
        if (index == fixture->count - 1 && strcmp(fixture->mode, "fail") == 0) {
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

int main(int argc, char **argv)
{
    if (argc < 6) {
        return 2;
    }
    struct fixture fixture = { .mode = argv[2], .gate = argv[3], .files = argv + 4, .count = (size_t)argc - 4 };
    struct fmd_segment *segments = calloc(fixture.count, sizeof(*segments));
    char (*urls)[48] = calloc(fixture.count, sizeof(*urls));
    if (segments == NULL || urls == NULL) {
        free(urls);
        free(segments);
        return 2;
    }
    for (size_t index = 0; index < fixture.count; ++index) {
        (void)snprintf(urls[index], sizeof(urls[index]), "http://fixture/%zu", index);
        segments[index] = (struct fmd_segment){ .request = { .url = urls[index] }, .duration_us = 1000000 };
    }
    const struct fmd_transport transport = { .context = &fixture, .fetch = fetch_fixture };
    const struct fmd_input input = { .segments = segments, .segment_count = fixture.count, .format = FMD_INPUT_MPEGTS };
    const struct fmd_track track = { .type = FMD_VIDEO, .stream_index = -1 };
    const struct fmd_plan plan = {
        .output_path = argv[1], .inputs = &input, .input_count = 1, .tracks = &track, .track_count = 1,
        .transport = &transport, .parallelism = 1, .is_cancelled = test_cancel, .cancel_context = &fixture
    };
    struct fmd_error error;
    enum fmd_status status = fmd_run(&plan, &error);
    free(urls);
    free(segments);
    if (status != FMD_OK) {
        (void)fprintf(stderr, "%s (%d)\n", error.message, status);
    }
    return (int)status;
}
