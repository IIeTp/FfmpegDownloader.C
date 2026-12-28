#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "fmd_internal.h"
#include "naming.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <libavutil/avstring.h>
#include <libavutil/mem.h>
#include "ffmpeg_api.h"

const char *fmd_mux_option_name(enum fmd_mux_option option)
{
    static const char *const names[] = {
        [FMD_MUX_RESERVE_INDEX_SPACE] = "reserve_index_space",
        [FMD_MUX_CUES_TO_FRONT] = "cues_to_front",
        [FMD_MUX_CLUSTER_SIZE_LIMIT] = "cluster_size_limit",
        [FMD_MUX_CLUSTER_TIME_LIMIT] = "cluster_time_limit",
        [FMD_MUX_WRITE_CRC32] = "write_crc32",
        [FMD_MUX_DEFAULT_MODE] = "default_mode",
        [FMD_MUX_LIVE] = "live",
        [FMD_MUX_DASH] = "dash",
        [FMD_MUX_ALLOW_RAW_VFW] = "allow_raw_vfw",
        [FMD_MUX_FLIPPED_RAW_RGB] = "flipped_raw_rgb",
        [FMD_MUX_FASTSTART] = "faststart",
        [FMD_MUX_USE_METADATA_TAGS] = "use_metadata_tags",
        [FMD_MUX_WRITE_TMCD] = "write_tmcd",
        [FMD_MUX_DASH_TRACK_NUMBER] = "dash_track_number"
    };
    return (unsigned int)option < sizeof(names) / sizeof(*names) ? names[option] : NULL;
}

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
    errno_t result = _wmktemp_s(path, count);
    if (result != 0) {
        errno = result;
        return -1;
    }
    int fd = -1;
    int flags = _O_RDWR | _O_BINARY | _O_CREAT | _O_EXCL | _O_NOINHERIT;
    result = _wsopen_s(&fd, path, flags, _SH_DENYRW, _S_IREAD | _S_IWRITE);
    if (result != 0) {
        errno = result;
        return -1;
    }
    return fd;
}

static bool publish(const path_char *stage, const path_char *dest, bool overwrite)
{
    return MoveFileExW(stage, dest, overwrite ? MOVEFILE_REPLACE_EXISTING : 0) != 0;
}

static bool is_directory(const path_char *path)
{
    DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static bool make_directory(const path_char *path)
{
    return CreateDirectoryW(path, NULL) != 0 ||
        (GetLastError() == ERROR_ALREADY_EXISTS && is_directory(path));
}

static bool path_separator(path_char code)
{
    return code == L'/' || code == L'\\';
}

static char *default_output_directory(void)
{
    DWORD capacity = GetTempPathW(0, NULL);
    if (capacity == 0 || capacity > INT_MAX) {
        return NULL;
    }
    wchar_t *temp = av_malloc_array(capacity, sizeof(*temp));
    if (temp == NULL) {
        return NULL;
    }
    char *result = NULL;
    DWORD length = GetTempPathW(capacity, temp);
    if (length != 0 && length < capacity) {
        int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, temp, -1, NULL, 0, NULL, NULL);
        char *path = size > 0 ? av_malloc((size_t)size) : NULL;
        if (path != NULL && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, temp, -1,
                                               path, size, NULL, NULL) != 0) {
            result = av_append_path_component(path, "widevine-lightweight/outputs");
        }
        av_free(path);
    }
    av_free(temp);
    return result;
}

#define discard_stage _wunlink
#define close_stage _close
#define stream_stage _fdopen
#define path_length wcslen
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <linux/fs.h>
#include <sys/syscall.h>
#endif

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

static bool publish(const path_char *stage, const path_char *dest, bool overwrite)
{
    if (overwrite) {
        return rename(stage, dest) == 0;
    }
#ifdef __ANDROID__
    /* Android apps cannot create hard links. The Bionic renameat2 wrapper
     * was added in API 30, later than the minimum SDK we target. */
    return syscall(SYS_renameat2, AT_FDCWD, stage, AT_FDCWD, dest, RENAME_NOREPLACE) == 0;
#else
    return link(stage, dest) == 0;
#endif
}

static bool is_directory(const path_char *path)
{
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static bool make_directory(const path_char *path)
{
    return mkdir(path, 0777) == 0 || (errno == EEXIST && is_directory(path));
}

static bool path_separator(path_char code)
{
    return code == '/';
}

static char *default_output_directory(void)
{
    const char *temp = getenv("TMPDIR");
    return av_append_path_component(temp == NULL || *temp == '\0' ? "/tmp" : temp, "widevine-lightweight/outputs");
}

#define discard_stage unlink
#define close_stage close
#define stream_stage fdopen
#define path_length strlen
#endif

/* Walk backwards to an existing ancestor, then create the missing suffix.
 * The explicit-path fast path never calls this when the parent exists. */
static bool create_missing_parent(path_char *path)
{
    path_char *end = path + path_length(path);
    for (; end > path; --end) {
        if (!path_separator(*end)) {
            continue;
        }
        path_char separator = *end;
        *end = 0;
        bool exists = is_directory(path);
        *end = separator;
        if (exists) {
            break;
        }
    }
    for (path_char *cursor = end + 1; *cursor != 0; ++cursor) {
        if (path_separator(*cursor) && !path_separator(cursor[-1])) {
            path_char separator = *cursor;
            *cursor = 0;
            bool created = make_directory(path);
            *cursor = separator;
            if (!created) {
                return false;
            }
        }
    }
    return true;
}

enum fmd_status fmd_resolve_output_path(const struct fmd_plan *plan, char **output, struct fmd_error *error)
{
    char *owned_directory = NULL;
    const char *directory = plan->output_directory;
    if (directory == NULL || *directory == '\0') {
        owned_directory = default_output_directory();
        directory = owned_directory;
        if (directory == NULL) {
            return fmd_fail(error, FMD_OUTPUT_ERROR, "Could not resolve the default output directory");
        }
    }
    char *owned_name = NULL;
    const char *name = plan->output_file_name;
    if (name == NULL) {
        owned_name = fmd_build_filename(plan);
        name = owned_name;
    }
    char *series = NULL;
    char *series_directory = NULL;
    if (name != NULL && fmd_build_series_folder(plan, &series) >= 0) {
        if (series != NULL && *series != '\0') {
            series_directory = av_append_path_component(directory, series);
            directory = series_directory;
        }
        *output = directory == NULL ? NULL : av_append_path_component(directory, name);
    } else {
        *output = NULL;
    }
    av_free(series_directory);
    av_free(series);
    av_free(owned_name);
    av_free(owned_directory);
    return *output != NULL ? FMD_OK : fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate output path");
}

enum fmd_status fmd_publish_mux(struct fmd_session *session, struct fmd_error *error)
{
    path_char *dest = native_path(session->output_path);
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
    if (fd < 0 && errno == ENOENT && create_missing_parent(dest)) {
        memcpy(stage + length, STAGE_SUFFIX, sizeof(STAGE_SUFFIX));
        fd = create_stage(stage, length + suffix);
    }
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
        /* MP4/MOV flush AVIO at packet boundaries. Coalesce these writes
         * in the private staging stream until the next seek or flush. */
        const struct fmd_plan *plan = session->plan;
        enum { stage_buffer_size = 128 * 1024 };
        char *stage_buffer = NULL;
        if (plan->container != NULL && (strcmp(plan->container, "mp4") == 0 || strcmp(plan->container, "mov") == 0)) {
            stage_buffer = malloc(stage_buffer_size);
            if (stage_buffer != NULL) {
                (void)setvbuf(file, stage_buffer, _IOFBF, stage_buffer_size);
            }
        }
        FMD_RESULT("download.start", status, fmd_start_downloads(session, error));
        if (status == FMD_OK) {
            FMD_RESULT("wait.first_media", status, fmd_wait_for_mux_media(session, error));
        }
        if (status == FMD_OK) {
            FMD_RESULT("mux", status, fmd_mux(session, file, error));
        }
        FMD_RESULT("download.finish", status, fmd_finish_downloads(session, status, error));
        int closed;
        FMD_RESULT("io.close", closed, fclose(file));
        free(stage_buffer);
        if (closed != 0 && status == FMD_OK) {
            status = fmd_fail(error, FMD_OUTPUT_ERROR, "Could not close staging stream");
        }
        if (status == FMD_OK && fmd_cancelled(plan)) {
            status = fmd_fail(error, FMD_CANCELLED, "Cancelled");
        }
        if (status == FMD_OK) {
            FMD_SCOPE("output.publish");
            if (!publish(stage, dest, plan->overwrite)) {
                status = fmd_fail(error, FMD_OUTPUT_ERROR, "Could not publish output. The destination may already exist");
            }
            FMD_VALUES(0, status);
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
