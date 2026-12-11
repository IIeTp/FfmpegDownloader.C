#ifndef FMD_FFMPEG_API_H
#define FMD_FFMPEG_API_H

#include "ffmpeg_downloader.h"

#ifdef _WIN32
#include <libavcodec/avcodec.h>
#include <libavcodec/codec_desc.h>
#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/bprint.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/random_seed.h>
#include <libavutil/sha.h>

/* Verify the libavutil structures shared by the common and ABI-specific code. */
static_assert(sizeof(AVBPrint) == 1024);
static_assert(offsetof(AVBPrint, str) == 0);
static_assert(offsetof(AVBPrint, len) == sizeof(char *));
static_assert(offsetof(AVBPrint, size) == sizeof(char *) + sizeof(unsigned int));
static_assert(sizeof(AVDictionaryEntry) == 2 * sizeof(char *));
static_assert(offsetof(AVDictionaryEntry, value) == sizeof(char *));

struct fmd_ffmpeg_api {
#define FMD_FF_COMMON(name) typeof(name) *p_##name;
#define FMD_FF_SYMBOL(library, name)
#include "ffmpeg_symbols.inc"
#undef FMD_FF_SYMBOL
#undef FMD_FF_COMMON
};

extern struct fmd_ffmpeg_api fmd_ffmpeg;

#ifdef FMD_FFMPEG_BACKEND
/* Types involving FFmpeg's media structures belong to this ABI alone. */
struct FMD_BACKEND_NAME(fmd_ffmpeg_native_api) {
#define FMD_FF_COMMON(name)
#define FMD_FF_SYMBOL(library, name) typeof(name) *p_##name;
#include "ffmpeg_symbols.inc"
#undef FMD_FF_SYMBOL
#undef FMD_FF_COMMON
};
extern struct FMD_BACKEND_NAME(fmd_ffmpeg_native_api) FMD_BACKEND_NAME(fmd_ffmpeg_native);
#endif

#define FMD_RESOLVE_FF_SYMBOL(destination, module, symbol) \
    do { \
        FARPROC address = GetProcAddress(module, symbol); \
        if (address == NULL) { \
            return fmd_fail(error, FMD_RUNTIME_ERROR, "FFmpeg DLL is missing the export " symbol "."); \
        } \
        static_assert(sizeof(*(destination)) == sizeof(address)); \
        memcpy(destination, &address, sizeof(address)); \
    } while (0)

#include "ffmpeg_aliases.h"
#endif

#endif
