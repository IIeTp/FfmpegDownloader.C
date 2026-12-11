#include "ffmpeg_backend.h"
#include "ffmpeg_api.h"
#include "ffmpeg_backend_registry.h"

#include <stdlib.h>
#include <string.h>

struct fmd_ffmpeg_api fmd_ffmpeg;
#ifdef _WIN32
static fmd_mutex runtime_lock = SRWLOCK_INIT;
#else
static fmd_mutex runtime_lock = PTHREAD_MUTEX_INITIALIZER;
#endif
static atomic_bool runtime_ready;
static fmd_ffmpeg_char *runtime_directory;
static const struct fmd_ffmpeg_backend *runtime_backend;

static const struct fmd_ffmpeg_backend *select_backend(const fmd_ffmpeg_char *directory, struct fmd_error *error)
{
    const struct fmd_ffmpeg_backend *backend = NULL;
    for (size_t i = 0; i < sizeof(fmd_ffmpeg_backends) / sizeof(*fmd_ffmpeg_backends); ++i) {
        const struct fmd_ffmpeg_backend *candidate = fmd_ffmpeg_backends[i];
        fmd_ffmpeg_char *path = fmd_ffmpeg_join_path(directory, candidate->filenames[avformat]);
        if (path == NULL) {
            (void)fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate the FFmpeg library path.");
            return NULL;
        }
        bool exists = fmd_ffmpeg_file_exists(path);
        free(path);
        if (!exists) {
            continue;
        }
        if (backend != NULL) {
            (void)fmd_fail(error, FMD_RUNTIME_ERROR, "The selected directory contains multiple supported FFmpeg ABIs.");
            return NULL;
        }
        backend = candidate;
    }
    if (backend == NULL) {
        (void)fmd_fail(error, FMD_RUNTIME_ERROR,
                       "The selected directory has no libavformat with a supported major version.");
    }
    return backend;
}

static enum fmd_status bind_util(struct fmd_ffmpeg_api *api, fmd_ffmpeg_handle module, struct fmd_error *error)
{
#define FMD_FF_COMMON(name) FMD_RESOLVE_FF_SYMBOL(&api->p_##name, module, #name);
#define FMD_FF_SYMBOL(library, name)
#include "ffmpeg_symbols.inc"
#undef FMD_FF_SYMBOL
#undef FMD_FF_COMMON
    return FMD_OK;
}

static enum fmd_status load_runtime(const fmd_ffmpeg_char *directory, struct fmd_error *error)
{
    const struct fmd_ffmpeg_backend *backend = select_backend(directory, error);
    if (backend == NULL) {
        return error->code;
    }
    enum fmd_status status = FMD_OK;
    const enum fmd_ffmpeg_component load_order[] = {avutil, swresample, avcodec, avformat};
    struct fmd_ffmpeg_module modules[component_count] = {0};
    struct fmd_ffmpeg_api api = {0};
    for (size_t i = 0; i < component_count; ++i) {
        modules[i].filename = backend->filenames[i];
        modules[i].path = fmd_ffmpeg_join_path(directory, modules[i].filename);
        if (modules[i].path == NULL) {
            status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate the FFmpeg library path.");
            goto cleanup;
        }
    }
    status = fmd_ffmpeg_check_loaded_modules(modules, error);
    if (status != FMD_OK) {
        goto cleanup;
    }
    for (size_t i = 0; i < component_count; ++i) {
        struct fmd_ffmpeg_module *module = &modules[load_order[i]];
        if (load_order[i] == swresample && !fmd_ffmpeg_file_exists(module->path)) {
            continue;
        }
        module->handle = fmd_ffmpeg_open_module(module, error);
        if (module->handle == NULL) {
            status = error->code;
            goto cleanup;
        }
    }
    status = fmd_ffmpeg_check_loaded_modules(modules, error);
    if (status != FMD_OK) {
        goto cleanup;
    }
    status = bind_util(&api, modules[avutil].handle, error);
    if (status == FMD_OK) {
        fmd_ffmpeg_handle handles[component_count] = {0};
        for (size_t i = 0; i < component_count; ++i) {
            handles[i] = modules[i].handle;
        }
        status = backend->bind(handles, error);
    }
    if (status == FMD_OK) {
        fmd_ffmpeg = api;
        runtime_backend = backend;
    }

cleanup:
    for (size_t i = component_count; i-- > 0;) {
        fmd_ffmpeg_handle handle = modules[load_order[i]].handle;
        if (status != FMD_OK && handle != NULL) {
            fmd_ffmpeg_close_module(handle);
        }
        free(modules[i].path);
    }
    return status;
}

enum fmd_status fmd_load_ffmpeg(const char *directory, struct fmd_error *error)
{
    struct fmd_error local = {0};
    if (error == NULL) {
        error = &local;
    }
    *error = (struct fmd_error){0};
    if (directory == NULL) {
        return fmd_fail(error, FMD_INVALID_ARGUMENT, "FFmpeg directory is required.");
    }
    fmd_ffmpeg_char *normalized = fmd_ffmpeg_directory(directory, error);
    if (normalized == NULL) {
        return error->code;
    }
    fmd_lock(&runtime_lock);
    enum fmd_status status = FMD_OK;
    if (runtime_directory != NULL) {
        if (!fmd_ffmpeg_path_equal(runtime_directory, normalized)) {
            status = fmd_fail(error, FMD_RUNTIME_ERROR, "A different FFmpeg directory is already configured.");
        }
    } else {
        status = load_runtime(normalized, error);
        if (status == FMD_OK) {
            runtime_directory = normalized;
            normalized = NULL;
            atomic_store_explicit(&runtime_ready, true, memory_order_release);
        }
    }
    fmd_unlock(&runtime_lock);
    free(normalized);
    return status;
}

enum fmd_status fmd_require_ffmpeg(struct fmd_error *error)
{
    return atomic_load_explicit(&runtime_ready, memory_order_acquire) ? FMD_OK :
        fmd_fail(error, FMD_RUNTIME_ERROR, "Call fmd_load_ffmpeg with the FFmpeg shared library directory first.");
}

enum fmd_status fmd_mux(struct fmd_session *session, FILE *output, struct fmd_error *error)
{
    return runtime_backend->mux(session, output, error);
}

enum fmd_status fmd_check_output_options(const struct fmd_plan *plan, struct fmd_error *error)
{
    return runtime_backend->check_output_options(plan, error);
}

enum fmd_status fmd_check_subtitle_output(const struct fmd_plan *plan, struct fmd_error *error)
{
    return runtime_backend->check_subtitle_output(plan, error);
}

bool fmd_valid_codec_parameters(const struct fmd_plan *plan, const struct fmd_track *track)
{
    return runtime_backend->valid_codec_parameters(plan, track);
}

bool fmd_valid_attachment(const struct fmd_attachment *attachment)
{
    return runtime_backend->valid_attachment(attachment);
}

bool fmd_valid_cover_art(const struct fmd_cover_art *art)
{
    return runtime_backend->valid_cover_art(art);
}

bool fmd_supports_cenc_keys(void)
{
    return runtime_backend->supports_cenc_keys();
}
