#ifdef __linux__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#elif defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif

#include "ffmpeg_loader.h"

#include <dlfcn.h>
#include <string.h>

#ifdef __APPLE__
#include <TargetConditionals.h>
#include <mach-o/dyld.h>
#else
#include <link.h>
#endif

static bool matching_filename(const char *path, const char *filename)
{
    const char *leaf = strrchr(path, '/');
    leaf = leaf == NULL ? path : leaf + 1;
#if defined(__APPLE__) && TARGET_OS_IOS
    /* Framework paths contain a directory and an unversioned executable name. */
    const char *binary = strrchr(filename, '/');
    filename = binary == NULL ? filename : binary + 1;
    if (strcmp(leaf, filename) == 0) {
        return true;
    }
#endif
    /* A library from another major can interpose the same ELF symbols. */
    size_t length = strcspn(filename, ".");
    return strncmp(leaf, filename, length) == 0 && leaf[length] == '.';
}

static bool foreign_module(const char *path, const struct fmd_ffmpeg_module modules[component_count])
{
    for (size_t i = 0; i < component_count; ++i) {
        if (matching_filename(path, modules[i].filename) && !fmd_ffmpeg_path_equal(path, modules[i].path)) {
            return true;
        }
    }
    return false;
}

#ifdef __APPLE__
static const char *module_path(void *module)
{
    static const char *const version_symbols[] = {
        "avutil_version", "swresample_version", "avcodec_version", "avformat_version",
    };
    for (size_t i = 0; i < sizeof(version_symbols) / sizeof(*version_symbols); ++i) {
        const void *symbol = dlsym(module, version_symbols[i]);
        Dl_info info;
        if (symbol != NULL && dladdr(symbol, &info) != 0) {
            return info.dli_fname;
        }
    }
    return NULL;
}
#else
static const char *module_path(void *module)
{
    struct link_map *map = NULL;
    return dlinfo(module, RTLD_DI_LINKMAP, &map) == 0 && map != NULL ? map->l_name : NULL;
}

/* dl_iterate_phdr declares the callback argument without const. */
// cppcheck-suppress constParameterCallback
static int inspect_image(struct dl_phdr_info *image, size_t size, void *data)
{
    (void)size;
    return image->dlpi_name != NULL && foreign_module(image->dlpi_name, data);
}
#endif

enum fmd_status fmd_ffmpeg_check_loaded_modules(const struct fmd_ffmpeg_module modules[component_count],
                                               struct fmd_error *error)
{
#ifdef __APPLE__
    uint32_t count = _dyld_image_count();
    for (uint32_t i = 0; i < count; ++i) {
        const char *path = _dyld_get_image_name(i);
        if (path != NULL && foreign_module(path, modules)) {
            return fmd_fail(error, FMD_RUNTIME_ERROR, "A foreign FFmpeg library is already loaded.");
        }
    }
#else
    if (dl_iterate_phdr(inspect_image, (void *)modules) != 0) {
        return fmd_fail(error, FMD_RUNTIME_ERROR, "A foreign FFmpeg library is already loaded.");
    }
    /* This also checks a selected SONAME already loaded under a different filename. */
    for (size_t i = 0; i < component_count; ++i) {
        void *loaded = dlopen(modules[i].filename, RTLD_NOLOAD | RTLD_LAZY | RTLD_LOCAL);
        if (loaded != NULL) {
            const char *path = module_path(loaded);
            bool matches = path != NULL && fmd_ffmpeg_path_equal(path, modules[i].path);
            (void)dlclose(loaded);
            if (!matches) {
                return fmd_fail(error, FMD_RUNTIME_ERROR, "A foreign FFmpeg library is already loaded.");
            }
        }
    }
#endif
    return FMD_OK;
}

void *fmd_ffmpeg_open_module(const struct fmd_ffmpeg_module *module, struct fmd_error *error)
{
    int mode = RTLD_NOW | RTLD_LOCAL;
#ifdef __APPLE__
    mode |= RTLD_FIRST;
#endif
    void *handle = dlopen(module->path, mode);
    if (handle == NULL) {
        char message[160];
        (void)snprintf(message, sizeof(message), "Could not load %s or its dependencies.", module->filename);
        (void)fmd_fail(error, FMD_RUNTIME_ERROR, message);
        return NULL;
    }
    const char *path = module_path(handle);
    if (path == NULL || !fmd_ffmpeg_path_equal(path, module->path)) {
        (void)dlclose(handle);
        (void)fmd_fail(error, FMD_RUNTIME_ERROR, "FFmpeg library resolved outside the selected directory.");
        return NULL;
    }
    return handle;
}

void fmd_ffmpeg_close_module(void *module)
{
    (void)dlclose(module);
}

void *fmd_ffmpeg_find_symbol(void *module, const char *name)
{
    void *symbol = dlsym(module, name);
#ifndef __APPLE__
    /* On ELF, dlsym can return an export of a dependency instead. */
    if (symbol != NULL) {
        Dl_info info;
        const char *path = module_path(module);
        if (path == NULL || dladdr(symbol, &info) == 0 || info.dli_fname == NULL ||
            !fmd_ffmpeg_path_equal(info.dli_fname, path)) {
            return NULL;
        }
    }
#endif
    return symbol;
}
