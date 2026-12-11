#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include "ffmpeg_loader.h"
#include "naming.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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
