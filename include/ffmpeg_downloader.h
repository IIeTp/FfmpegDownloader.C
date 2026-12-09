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
    FMD_OUTPUT_ERROR = 6,
    FMD_MANIFEST_ERROR = 7,
    FMD_UNSUPPORTED = 8,
    FMD_SYSTEM_ERROR = 9
};

enum fmd_media_type {
    FMD_VIDEO = 0,
    FMD_AUDIO = 1
};

struct fmd_error {
    enum fmd_status code;
    char message[256];
};

struct fmd_request {
    const char *url;
    uint64_t range_offset;
    uint64_t range_length;
    bool has_range;
};

struct fmd_receiver {
    void *context;
    enum fmd_status (*write)(void *context, const void *data, size_t length);
    bool (*is_cancelled)(void *context);
};

struct fmd_transport {
    void *context;
    /* Calls may overlap up to plan.parallelism. All request/receiver pointers
     * are borrowed until fetch returns. Deliver body bytes serially per call.
     * Verify the HTTP response and requested range, propagate sink errors and
     * poll cancellation even when no response data is arriving. */
    enum fmd_status (*fetch)(void *context, const struct fmd_request *request,
                            const struct fmd_receiver *receiver, struct fmd_error *error);
};

enum fmd_input_format {
    FMD_INPUT_AUTO = 0,
    FMD_INPUT_MPEGTS = 1,
    FMD_INPUT_FMP4 = 2
};

struct fmd_segment {
    struct fmd_request request;
    int64_t duration_us; /* Zero indicates an unavailable media duration. */
    bool initialization; /* Only at the start of a continuous input. */
};

struct fmd_input {
    const struct fmd_segment *segments;
    size_t segment_count;
    enum fmd_input_format format;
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
    const struct fmd_transport *transport;
    size_t parallelism; /* Zero uses four concurrent transfers. */
    fmd_cancel_fn is_cancelled;
    void *cancel_context;
};

/* Keep the plan, transport and all their data alive until return. The user
 * cancellation callback runs on the calling thread. Transport fetches run on
 * download threads and are joined before return. Independent calls may overlap. */
enum fmd_status fmd_run(const struct fmd_plan *plan, struct fmd_error *error);

enum fmd_manifest_kind { FMD_HLS, FMD_DASH };

struct fmd_manifest_options {
    enum fmd_manifest_kind kind;
    const char *url;
    const char *output_path;
    const struct fmd_transport *transport;
    size_t parallelism;
    fmd_cancel_fn is_cancelled;
    void *cancel_context;
    size_t hls_chosen_variant; /* Zero-based. */
    size_t hls_audio_rendition; /* Zero-based, within the selected variant's group. */
    const char *dash_video_id; /* NULL selects the first eligible representation. */
    const char *dash_audio_id;
    bool select_video;
    bool select_audio; /* When both selection flags are false, use both available types. */
};

/* Resolve a finite manifest through options.transport, then execute its plan. */
enum fmd_status fmd_run_manifest(const struct fmd_manifest_options *options, struct fmd_error *error);

#ifdef __cplusplus
}
#endif

#endif
