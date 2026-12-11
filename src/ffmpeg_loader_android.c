#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ffmpeg_loader.h"

#include <dlfcn.h>
#include <link.h>
#include <string.h>

struct android_module {
    void *handle;
    const void *base;
};

static const char *const library_names[component_count] = {
    [avutil] = "libavutil.so",
    [swresample] = "libswresample.so",
    [avcodec] = "libavcodec.so",
    [avformat] = "libavformat.so",
};

static const char *const version_symbols[component_count] = {
    [avutil] = "avutil_version",
    [swresample] = "swresample_version",
    [avcodec] = "avcodec_version",
    [avformat] = "avformat_version",
};

/* Accessed under the shared runtime lock. A successful runtime owns these
 * references for process lifetime, and rollback clears the opened slots. */
static struct android_module android_modules[component_count];

static enum fmd_ffmpeg_component component_for_filename(const char *filename)
{
    for (size_t i = 0; i < component_count; ++i) {
        if (strcmp(filename, library_names[i]) == 0) {
            return (enum fmd_ffmpeg_component)i;
        }
    }
    return component_count;
}

static bool module_info(void *handle, enum fmd_ffmpeg_component component, Dl_info *info)
{
    const void *version = dlsym(handle, version_symbols[component]);
    return version != NULL && dladdr(version, info) != 0 && info->dli_fname != NULL;
}

/* Match each component even when a foreign build uses a versioned SONAME. */
static bool matching_filename(const char *path, const char *filename)
{
    const char *leaf = strrchr(path, '/');
    leaf = leaf == NULL ? path : leaf + 1;
    size_t length = strcspn(filename, ".");
    return strncmp(leaf, filename, length) == 0 && leaf[length] == '.';
}

/* dl_iterate_phdr declares its callback argument without const. */
// cppcheck-suppress constParameterCallback
static int inspect_image(struct dl_phdr_info *image, size_t size, void *data)
{
    (void)size;
    const struct fmd_ffmpeg_module *modules = data;
    const char *path = image->dlpi_name;
    if (path == NULL) {
        return 0;
    }
    for (size_t i = 0; i < component_count; ++i) {
        if (matching_filename(path, modules[i].filename) && !fmd_ffmpeg_path_equal(path, modules[i].path)) {
            return 1;
        }
    }
    return 0;
}

enum fmd_status fmd_ffmpeg_check_loaded_modules(const struct fmd_ffmpeg_module modules[component_count],
                                               struct fmd_error *error)
{
    if (dl_iterate_phdr(inspect_image, (void *)modules) != 0) {
        return fmd_fail(error, FMD_RUNTIME_ERROR, "A foreign FFmpeg library is already loaded.");
    }
    /* A module with a different basename can still occupy the expected SONAME. */
    for (size_t i = 0; i < component_count; ++i) {
        void *loaded = dlopen(modules[i].filename, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL);
        if (loaded == NULL) {
            continue;
        }
        Dl_info info;
        bool matches = module_info(loaded, (enum fmd_ffmpeg_component)i, &info) &&
            fmd_ffmpeg_path_equal(info.dli_fname, modules[i].path);
        (void)dlclose(loaded);
        if (!matches) {
            return fmd_fail(error, FMD_RUNTIME_ERROR, "A foreign FFmpeg library is already loaded.");
        }
    }
    return FMD_OK;
}

void *fmd_ffmpeg_open_module(const struct fmd_ffmpeg_module *module, struct fmd_error *error)
{
    enum fmd_ffmpeg_component component = component_for_filename(module->filename);
    if (component == component_count || android_modules[component].handle != NULL) {
        (void)fmd_fail(error, FMD_RUNTIME_ERROR, "Could not select the Android FFmpeg component.");
        return NULL;
    }
    void *handle = dlopen(module->path, RTLD_NOW | RTLD_LOCAL);
    if (handle == NULL) {
        char message[160];
        (void)snprintf(message, sizeof(message), "Could not load %s or its dependencies.", module->filename);
        (void)fmd_fail(error, FMD_RUNTIME_ERROR, message);
        return NULL;
    }
    Dl_info info;
    if (!module_info(handle, component, &info) || !fmd_ffmpeg_path_equal(info.dli_fname, module->path)) {
        (void)dlclose(handle);
        (void)fmd_fail(error, FMD_RUNTIME_ERROR, "FFmpeg component could not be verified in the selected directory.");
        return NULL;
    }
    struct android_module *library = &android_modules[component];
    *library = (struct android_module){.handle = handle, .base = info.dli_fbase};
    return library;
}

void fmd_ffmpeg_close_module(void *module)
{
    struct android_module *library = module;
    (void)dlclose(library->handle);
    *library = (struct android_module){0};
}

void *fmd_ffmpeg_find_symbol(void *module, const char *name)
{
    const struct android_module *library = module;
    void *symbol = dlsym(library->handle, name);
    Dl_info info;
    /* Bionic's dlsym can also return an export from a dependency. */
    return symbol != NULL && dladdr(symbol, &info) != 0 && info.dli_fbase == library->base ? symbol : NULL;
}
