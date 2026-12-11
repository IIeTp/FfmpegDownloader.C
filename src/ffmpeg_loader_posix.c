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
#include "naming.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#else
#include <link.h>
#endif

char *fmd_ffmpeg_directory(const char *text, struct fmd_error *error)
{
    if (text == NULL || text[0] != '/') {
        (void)fmd_fail(error, FMD_INVALID_ARGUMENT, "FFmpeg directory must be an absolute UTF-8 path.");
        return NULL;
    }
    const uint8_t *cursor = (const uint8_t *)text;
    const uint8_t *end = cursor + strlen(text);
    while (cursor < end) {
        size_t width = fmd_read_utf8(cursor, end, NULL);
        if (width == 0) {
            (void)fmd_fail(error, FMD_INVALID_ARGUMENT, "FFmpeg directory must be an absolute UTF-8 path.");
            return NULL;
        }
        cursor += width;
    }
    char *directory = realpath(text, NULL);
    if (directory == NULL && errno == ENOMEM) {
        (void)fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate the FFmpeg directory path.");
        return NULL;
    }
    struct stat properties;
    if (directory == NULL || stat(directory, &properties) != 0 || !S_ISDIR(properties.st_mode)) {
        free(directory);
        (void)fmd_fail(error, FMD_RUNTIME_ERROR, "Could not open the selected FFmpeg directory.");
        return NULL;
    }
    return directory;
}

char *fmd_ffmpeg_join_path(const char *directory, const char *filename)
{
    size_t root_length = strlen(directory);
    size_t name_length = strlen(filename);
    size_t separator = directory[root_length - 1] != '/';
    if (root_length >= SIZE_MAX - name_length - separator) {
        return NULL;
    }
    char *path = malloc(root_length + separator + name_length + 1);
    if (path != NULL) {
        memcpy(path, directory, root_length);
        if (separator != 0) {
            path[root_length] = '/';
        }
        memcpy(path + root_length + separator, filename, name_length + 1);
    }
    return path;
}

bool fmd_ffmpeg_file_exists(const char *path)
{
    struct stat properties;
    return stat(path, &properties) == 0 && S_ISREG(properties.st_mode);
}

bool fmd_ffmpeg_path_equal(const char *left, const char *right)
{
    struct stat a, b;
    return strcmp(left, right) == 0 ||
        (stat(left, &a) == 0 && stat(right, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino);
}

static bool matching_filename(const char *path, const char *filename)
{
    const char *leaf = strrchr(path, '/');
    leaf = leaf == NULL ? path : leaf + 1;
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
