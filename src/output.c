#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "fmd_internal.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>

typedef wchar_t path_char;
#define STAGE_SUFFIX L".part.XXXXXX"

static path_char *native_path(const char *utf8)
{
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, NULL, 0);
    if (count <= 0 || (size_t)count > SIZE_MAX / sizeof(path_char)) {
        return NULL;
    }
    path_char *path = malloc((size_t)count * sizeof(*path));
    if (path != NULL && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, path, count) == 0) {
        free(path);
        return NULL;
    }
    return path;
}

static int create_stage(path_char *path, size_t count)
{
    if (_wmktemp_s(path, count) != 0) {
        return -1;
    }
    int fd = -1;
    int flags = _O_RDWR | _O_BINARY | _O_CREAT | _O_EXCL | _O_NOINHERIT;
    if (_wsopen_s(&fd, path, flags, _SH_DENYRW, _S_IREAD | _S_IWRITE) != 0) {
        return -1;
    }
    return fd;
}

static bool publish(const path_char *stage, const path_char *dest)
{
    return MoveFileExW(stage, dest, 0) != 0;
}

#define discard_stage _wunlink
#define close_stage _close
#define stream_stage _fdopen
#define path_length wcslen
#else
#include <fcntl.h>
#include <unistd.h>

typedef char path_char;
#define STAGE_SUFFIX ".part.XXXXXX"

static path_char *native_path(const char *utf8)
{
    return strdup(utf8);
}

static int create_stage(path_char *path, size_t count)
{
    (void)count;
#ifdef __linux__
    return mkostemp(path, O_CLOEXEC);
#else
    int fd = mkstemp(path);
    if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        (void)close(fd);
        (void)unlink(path);
        return -1;
    }
    return fd;
#endif
}

static bool publish(const path_char *stage, const path_char *dest)
{
    return link(stage, dest) == 0;
}

#define discard_stage unlink
#define close_stage close
#define stream_stage fdopen
#define path_length strlen
#endif

enum fmd_status fmd_publish_mux(struct fmd_session *session, struct fmd_error *error)
{
    const struct fmd_plan *plan = session->plan;
    path_char *dest = native_path(plan->output_path);
    if (dest == NULL) {
        return fmd_fail(error, FMD_OUTPUT_ERROR, "Could not prepare output path");
    }
    size_t length = path_length(dest);
    size_t suffix = sizeof(STAGE_SUFFIX) / sizeof(path_char);
    if (length > SIZE_MAX / sizeof(path_char) - suffix) {
        free(dest);
        return fmd_fail(error, FMD_OUTPUT_ERROR, "Output path is too long");
    }
    path_char *stage = malloc((length + suffix) * sizeof(*stage));
    if (stage == NULL) {
        free(dest);
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate staging path");
    }
    memcpy(stage, dest, length * sizeof(*stage));
    memcpy(stage + length, STAGE_SUFFIX, sizeof(STAGE_SUFFIX));
    int fd = create_stage(stage, length + suffix);
    if (fd < 0) {
        free(stage);
        free(dest);
        return fmd_fail(error, FMD_OUTPUT_ERROR, "Could not create staging file");
    }

    enum fmd_status status;
    FILE *file = stream_stage(fd, "w+b");
    if (file == NULL) {
        (void)close_stage(fd);
        status = fmd_fail(error, FMD_OUTPUT_ERROR, "Could not open staging stream");
    } else {
        status = fmd_start_downloads(session, error);
        if (status == FMD_OK) {
            status = fmd_mux(session, file, error);
        }
        status = fmd_finish_downloads(session, status, error);
        if (fclose(file) != 0 && status == FMD_OK) {
            status = fmd_fail(error, FMD_OUTPUT_ERROR, "Could not close staging stream");
        }
        if (status == FMD_OK && fmd_cancelled(plan)) {
            status = fmd_fail(error, FMD_CANCELLED, "Cancelled");
        }
        if (status == FMD_OK && !publish(stage, dest)) {
            status = fmd_fail(error, FMD_OUTPUT_ERROR, "Could not publish output. The destination may already exist");
        }
    }
#ifdef _WIN32
    if (status != FMD_OK) {
        (void)discard_stage(stage);
    }
#else
    (void)discard_stage(stage);
#endif
    free(stage);
    free(dest);
    return status;
}
