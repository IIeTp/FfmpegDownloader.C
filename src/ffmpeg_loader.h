#ifndef FMD_FFMPEG_LOADER_H
#define FMD_FFMPEG_LOADER_H

#include "fmd_internal.h"

#ifdef _WIN32
typedef wchar_t fmd_ffmpeg_char;
typedef HMODULE fmd_ffmpeg_handle;
typedef FARPROC fmd_ffmpeg_symbol;
#else
typedef char fmd_ffmpeg_char;
typedef void *fmd_ffmpeg_handle;
typedef void *fmd_ffmpeg_symbol;
#endif

enum fmd_ffmpeg_component { avutil, avcodec, avformat, swresample, component_count };

struct fmd_ffmpeg_module {
    const fmd_ffmpeg_char *filename;
    fmd_ffmpeg_char *path;
    fmd_ffmpeg_handle handle;
};

fmd_ffmpeg_char *fmd_ffmpeg_directory(const char *text, struct fmd_error *error);
fmd_ffmpeg_char *fmd_ffmpeg_join_path(const fmd_ffmpeg_char *directory, const fmd_ffmpeg_char *filename);
bool fmd_ffmpeg_file_exists(const fmd_ffmpeg_char *path);
bool fmd_ffmpeg_path_equal(const fmd_ffmpeg_char *left, const fmd_ffmpeg_char *right);
enum fmd_status fmd_ffmpeg_check_loaded_modules(const struct fmd_ffmpeg_module modules[component_count],
                                               struct fmd_error *error);
fmd_ffmpeg_handle fmd_ffmpeg_open_module(const struct fmd_ffmpeg_module *module, struct fmd_error *error);
void fmd_ffmpeg_close_module(fmd_ffmpeg_handle module);
fmd_ffmpeg_symbol fmd_ffmpeg_find_symbol(fmd_ffmpeg_handle module, const char *name);

#endif
