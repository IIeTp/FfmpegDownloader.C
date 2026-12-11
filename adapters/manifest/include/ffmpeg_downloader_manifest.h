#ifndef FFMPEG_DOWNLOADER_MANIFEST_H
#define FFMPEG_DOWNLOADER_MANIFEST_H

#include "ffmpeg_downloader.h"

#ifdef __cplusplus
extern "C" {
#endif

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
    const char *const *dash_audio_ids;
    size_t dash_audio_count;
    const char *const *dash_subtitle_ids;
    size_t dash_subtitle_count;
    const size_t *hls_audio_renditions;
    size_t hls_audio_count;
    const size_t *hls_subtitle_renditions;
    size_t hls_subtitle_count;
    const char *subtitle_codec; /* NULL selects SubRip. "copy" preserves source packets. */
    bool select_video;
    bool select_audio; /* When both selection flags are false, use both available types. */
    const struct fmd_retry_policy *retry_policy;
    struct fmd_http_metadata http;
    fmd_runtime_fn runtime_settings;
    void *runtime_context;
    fmd_watch_runtime_fn watch_runtime;
    fmd_unwatch_runtime_fn unwatch_runtime;
    fmd_progress_fn progress;
    void *progress_context;
    const char *container; /* NULL uses Matroska. */
    const struct fmd_header *mux_options; /* Unspecified options use FFmpeg muxer defaults. */
    size_t mux_option_count;
    const struct fmd_http_options *http_options;
    bool enable_sensitive_diagnostics;
};

/* Resolve a finite manifest through options.transport, then submit the prepared
 * plan to the core. The HTTP metadata in options is scoped to the origin of
 * options.url. The transport must apply the same rule if it follows a redirect. */
enum fmd_status fmd_run_manifest(const struct fmd_manifest_options *options, struct fmd_error *error);

#ifdef __cplusplus
}
#endif

#endif
