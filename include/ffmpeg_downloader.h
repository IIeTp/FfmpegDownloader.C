#ifndef FFMPEG_DOWNLOADER_H
#define FFMPEG_DOWNLOADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum fmd_status {
    FMD_OK = 0,
    FMD_INVALID_ARGUMENT = 1,
    FMD_OUT_OF_MEMORY = 2,
    FMD_HTTP_ERROR = 3,
    FMD_CANCELLED = 4,
    FMD_MEDIA_ERROR = 5,
    FMD_OUTPUT_ERROR = 6
};

enum fmd_media_type {
    FMD_VIDEO = 0,
    FMD_AUDIO = 1
};

struct fmd_error {
    enum fmd_status code;
    char message[256];
};

struct fmd_input {
    /* Complete HTTP(S) resources in demux order, including initialization if present. */
    const char *const *urls;
    size_t url_count;
};

struct fmd_track {
    size_t input_index;
    enum fmd_media_type type;
    int32_t stream_index; /* -1 selects the first stream of the requested type. */
};

typedef bool (*fmd_cancel_fn)(void *context);

struct fmd_plan {
    const char *output_path; /* UTF-8 path. Publication fails if the name exists. */
    const struct fmd_input *inputs;
    size_t input_count;
    const struct fmd_track *tracks;
    size_t track_count;
    size_t parallelism; /* Zero uses four concurrent transfers. */
    fmd_cancel_fn is_cancelled;
    void *cancel_context;
};

/* Call once before running sessions, including from other threads. */
enum fmd_status fmd_init(struct fmd_error *error);
/* Call after all sessions have returned. */
void fmd_cleanup(void);

/* Keep the plan and all its data alive and unchanged until return. Callbacks run
 * synchronously on the calling thread. Sessions may run on different threads. */
enum fmd_status fmd_run(const struct fmd_plan *plan, struct fmd_error *error);

#ifdef __cplusplus
}
#endif

#endif
