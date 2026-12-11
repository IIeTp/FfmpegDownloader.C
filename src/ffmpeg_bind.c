#include "ffmpeg_backend.h"
#include "subtitle_transcode.h"
#include "ffmpeg_api.h"

#include <libswresample/version_major.h>
#include <string.h>

#define FMD_STRING_VALUE(value) #value
#define FMD_STRING(value) FMD_STRING_VALUE(value)
#ifdef _WIN32
#define FMD_WIDE_VALUE(value) L##value
#define FMD_WIDE(value) FMD_WIDE_VALUE(value)
#define FMD_FFMPEG_FILENAME(name, major) L##name L"-" FMD_WIDE(FMD_STRING(major)) L".dll"
#elif defined(__ANDROID__)
#define FMD_FFMPEG_FILENAME(name, major) "lib" name ".so"
#elif defined(FMD_FFMPEG_IOS)
#define FMD_FFMPEG_FILENAME(name, major) "lib" name ".framework/lib" name
#elif defined(__APPLE__)
#define FMD_FFMPEG_FILENAME(name, major) "lib" name "." FMD_STRING(major) ".dylib"
#else
#define FMD_FFMPEG_FILENAME(name, major) "lib" name ".so." FMD_STRING(major)
#endif

struct FMD_BACKEND_NAME(fmd_ffmpeg_native_api) FMD_BACKEND_NAME(fmd_ffmpeg_native);

static bool compatible_version(unsigned int actual, unsigned int baseline)
{
    /* A minor version can add API. Micro updates preserve binary compatibility. */
    return (actual >> 16) == (baseline >> 16) && (actual >> 8) >= (baseline >> 8);
}

static enum fmd_status bind_backend(const fmd_ffmpeg_handle modules[component_count], struct fmd_error *error)
{
    struct FMD_BACKEND_NAME(fmd_ffmpeg_native_api) api = {0};
#define FMD_FF_COMMON(name)
#define FMD_FF_SYMBOL(library, name) FMD_RESOLVE_FF_SYMBOL(&api.p_##name, modules[library], #name);
#include "ffmpeg_symbols.inc"
#undef FMD_FF_SYMBOL
#undef FMD_FF_COMMON
    if (!compatible_version(api.p_avutil_version(), LIBAVUTIL_VERSION_INT) ||
        !compatible_version(api.p_avcodec_version(), LIBAVCODEC_VERSION_INT) ||
        !compatible_version(api.p_avformat_version(), LIBAVFORMAT_VERSION_INT)) {
        return fmd_fail(error, FMD_RUNTIME_ERROR, "FFmpeg libraries are older than this ABI's supported version or have mismatched majors.");
    }
    FMD_BACKEND_NAME(fmd_ffmpeg_native) = api;
    return FMD_OK;
}

const struct fmd_ffmpeg_backend FMD_BACKEND_NAME(fmd_ffmpeg_backend) = {
    .filenames = {
        [avutil] = FMD_FFMPEG_FILENAME("avutil", LIBAVUTIL_VERSION_MAJOR),
        [avcodec] = FMD_FFMPEG_FILENAME("avcodec", LIBAVCODEC_VERSION_MAJOR),
        [avformat] = FMD_FFMPEG_FILENAME("avformat", LIBAVFORMAT_VERSION_MAJOR),
        [swresample] = FMD_FFMPEG_FILENAME("swresample", LIBSWRESAMPLE_VERSION_MAJOR)
    },
#ifdef FMD_FFMPEG_VERSION_FROM_MODULE
    .format_major = LIBAVFORMAT_VERSION_MAJOR,
#endif
    .bind = bind_backend,
    .mux = fmd_mux,
    .check_output_options = fmd_check_output_options,
    .check_subtitle_output = fmd_check_subtitle_output,
    .valid_codec_parameters = fmd_valid_codec_parameters,
    .valid_cover_art = fmd_valid_cover_art,
    .valid_attachment = fmd_valid_attachment,
    .supports_cenc_keys = fmd_supports_cenc_keys
};
