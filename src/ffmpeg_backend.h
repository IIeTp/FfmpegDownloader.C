#ifndef FMD_FFMPEG_BACKEND_H
#define FMD_FFMPEG_BACKEND_H

#include "fmd_internal.h"

#ifdef _WIN32
enum fmd_ffmpeg_component { avutil, avcodec, avformat, swresample, component_count };

struct fmd_ffmpeg_backend {
    const wchar_t *filenames[component_count];
    enum fmd_status (*bind)(const HMODULE modules[component_count], struct fmd_error *error);
    enum fmd_status (*mux)(struct fmd_session *session, FILE *output, struct fmd_error *error);
    enum fmd_status (*check_output_options)(const struct fmd_plan *plan, struct fmd_error *error);
    enum fmd_status (*check_subtitle_output)(const struct fmd_plan *plan, struct fmd_error *error);
    bool (*valid_codec_parameters)(const struct fmd_plan *plan, const struct fmd_track *track);
    bool (*valid_cover_art)(const struct fmd_cover_art *art);
    bool (*valid_attachment)(const struct fmd_attachment *attachment);
    bool (*supports_cenc_keys)(void);
};
#endif

#endif
