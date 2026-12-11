#ifndef FMD_FFMPEG_BACKEND_H
#define FMD_FFMPEG_BACKEND_H

#include "ffmpeg_loader.h"

#if defined(__ANDROID__) || defined(FMD_FFMPEG_IOS)
#define FMD_FFMPEG_VERSION_FROM_MODULE 1
#endif

struct fmd_ffmpeg_backend {
    const fmd_ffmpeg_char *filenames[component_count];
#ifdef FMD_FFMPEG_VERSION_FROM_MODULE
    unsigned int format_major;
#endif
    enum fmd_status (*bind)(const fmd_ffmpeg_handle modules[component_count], struct fmd_error *error);
    enum fmd_status (*mux)(struct fmd_session *session, FILE *output, struct fmd_error *error);
    enum fmd_status (*check_output_options)(const struct fmd_plan *plan, struct fmd_error *error);
    enum fmd_status (*check_subtitle_output)(const struct fmd_plan *plan, struct fmd_error *error);
    bool (*valid_codec_parameters)(const struct fmd_plan *plan, const struct fmd_track *track);
    bool (*valid_cover_art)(const struct fmd_cover_art *art);
    bool (*valid_attachment)(const struct fmd_attachment *attachment);
    bool (*supports_cenc_keys)(void);
};

#endif
