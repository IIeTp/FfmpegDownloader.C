#ifndef FMD_MANIFEST_H
#define FMD_MANIFEST_H

#include "fmd_internal.h"
#include "ffmpeg_downloader_manifest.h"

struct fmd_manifest {
    struct fmd_input *inputs;
    size_t input_count;
    struct fmd_track *tracks;
    size_t track_count;
};

/* A successful call takes the segment array and all its allocated URL strings.
 * The parser retains ownership on failure. */
enum fmd_status fmd_manifest_add_input(struct fmd_manifest *manifest, struct fmd_segment *segments,
                                       size_t count, enum fmd_input_format format, size_t *input,
                                       struct fmd_error *error);
enum fmd_status fmd_manifest_add_track(struct fmd_manifest *manifest, size_t input,
                                       enum fmd_media_type type, struct fmd_error *error);
void fmd_manifest_free_segments(struct fmd_segment *segments, size_t count);
/* Returned data and, if requested, effective_url are owned by the caller. */
enum fmd_status fmd_manifest_fetch(const struct fmd_manifest_options *options,
                                   const struct fmd_request *request, char **data, size_t *length,
                                   char **effective_url, struct fmd_error *error);
/* Returns an owned absolute HTTP(S) URL. */
char *fmd_resolve_url(const char *base, const char *reference);
enum fmd_status fmd_hls_build(struct fmd_manifest *manifest, const char *url,
                              const struct fmd_manifest_options *options, struct fmd_error *error);
enum fmd_status fmd_dash_build(struct fmd_manifest *manifest, const char *url,
                               const struct fmd_manifest_options *options, struct fmd_error *error);

#endif
