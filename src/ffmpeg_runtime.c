#include "ffmpeg_backend.h"
#include "ffmpeg_api.h"

#ifdef _WIN32
#include "ffmpeg_backend_registry.h"
#include <stdlib.h>
#include <string.h>
#include <tlhelp32.h>
#include <wchar.h>

struct ffmpeg_module {
    const wchar_t *filename;
    wchar_t *path;
    HMODULE handle;
};

struct fmd_ffmpeg_api fmd_ffmpeg;
static SRWLOCK runtime_lock = SRWLOCK_INIT;
static atomic_bool runtime_ready;
static wchar_t *runtime_directory;
static const struct fmd_ffmpeg_backend *runtime_backend;

static bool is_separator(wchar_t value)
{
    return value == L'\\' || value == L'/';
}

static bool is_absolute(const wchar_t *path)
{
    return (is_separator(path[0]) && is_separator(path[1]) && path[2] != 0) ||
        (((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
         path[1] == L':' && is_separator(path[2]));
}

static wchar_t *decode_path(const char *text, struct fmd_error *error)
{
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
    if (count < 2) {
        (void)fmd_fail(error, FMD_INVALID_ARGUMENT, "FFmpeg directory must be a nonempty UTF-8 path.");
        return NULL;
    }
    wchar_t *path = calloc((size_t)count, sizeof(*path));
    if (path == NULL) {
        (void)fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate the FFmpeg directory path.");
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, path, count) == 0 || !is_absolute(path)) {
        free(path);
        (void)fmd_fail(error, FMD_INVALID_ARGUMENT, "FFmpeg directory must be an absolute UTF-8 path.");
        return NULL;
    }
    return path;
}

static wchar_t *final_path(const wchar_t *path)
{
    HANDLE file = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    DWORD size = GetFinalPathNameByHandleW(file, NULL, 0, FILE_NAME_NORMALIZED);
    wchar_t *name = size == 0 ? NULL : calloc(size, sizeof(*name));
    if (name != NULL) {
        DWORD length = GetFinalPathNameByHandleW(file, name, size, FILE_NAME_NORMALIZED);
        if (length == 0 || length >= size) {
            free(name);
            name = NULL;
        }
    }
    (void)CloseHandle(file);
    return name;
}

static wchar_t *library_path(const wchar_t *directory, const wchar_t *filename)
{
    size_t root_length = wcslen(directory);
    size_t filename_length = wcslen(filename);
    size_t separator = !is_separator(directory[root_length - 1]);
    wchar_t *path = calloc(root_length + separator + filename_length + 1, sizeof(*path));
    if (path != NULL) {
        wmemcpy(path, directory, root_length);
        if (separator != 0) {
            path[root_length] = L'\\';
        }
        wmemcpy(path + root_length + separator, filename, filename_length + 1);
    }
    return path;
}

static bool same_path(const wchar_t *left, const wchar_t *right)
{
    return CompareStringOrdinal(left, -1, right, -1, TRUE) == CSTR_EQUAL;
}

static bool module_matches(HMODULE module, const wchar_t *path)
{
    wchar_t name[32768];
    DWORD length = GetModuleFileNameW(module, name, sizeof(name) / sizeof(*name));
    if (length == 0 || length >= sizeof(name) / sizeof(*name)) {
        return false;
    }
    if (same_path(name, path)) {
        return true;
    }
    wchar_t *actual = final_path(name);
    wchar_t *expected = final_path(path);
    bool match = actual != NULL && expected != NULL && same_path(actual, expected);
    free(expected);
    free(actual);
    return match;
}

static enum fmd_status check_loaded_modules(const struct ffmpeg_module modules[component_count],
                                             struct fmd_error *error)
{
    HANDLE snapshot;
    do {
        snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
    } while (snapshot == INVALID_HANDLE_VALUE && GetLastError() == ERROR_BAD_LENGTH);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return fmd_fail(error, FMD_RUNTIME_ERROR, "Could not enumerate loaded DLLs.");
    }
    enum fmd_status status = FMD_OK;
    MODULEENTRY32W entry = {.dwSize = sizeof(entry)};
    for (BOOL found = Module32FirstW(snapshot, &entry); found; found = Module32NextW(snapshot, &entry)) {
        for (size_t i = 0; i < component_count; ++i) {
            if (same_path(entry.szModule, modules[i].filename) && !module_matches(entry.hModule, modules[i].path)) {
                status = fmd_fail(error, FMD_RUNTIME_ERROR, "An FFmpeg DLL is already loaded from another directory.");
                goto cleanup_snapshot;
            }
        }
    }
    if (GetLastError() != ERROR_NO_MORE_FILES) {
        status = fmd_fail(error, FMD_RUNTIME_ERROR, "Could not inspect loaded DLLs.");
    }
cleanup_snapshot:
    (void)CloseHandle(snapshot);
    return status;
}

static const struct fmd_ffmpeg_backend *select_backend(const wchar_t *directory, struct fmd_error *error)
{
    const struct fmd_ffmpeg_backend *backend = NULL;
    for (size_t i = 0; i < sizeof(fmd_ffmpeg_backends) / sizeof(*fmd_ffmpeg_backends); ++i) {
        const struct fmd_ffmpeg_backend *candidate = fmd_ffmpeg_backends[i];
        wchar_t *path = library_path(directory, candidate->filenames[avformat]);
        if (path == NULL) {
            (void)fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate the FFmpeg DLL path.");
            return NULL;
        }
        DWORD attributes = GetFileAttributesW(path);
        free(path);
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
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
                       "The selected directory has no libavformat DLL with a supported major version.");
    }
    return backend;
}

static enum fmd_status bind_util(struct fmd_ffmpeg_api *api, HMODULE module, struct fmd_error *error)
{
#define FMD_FF_COMMON(name) FMD_RESOLVE_FF_SYMBOL(&api->p_##name, module, #name);
#define FMD_FF_SYMBOL(library, name)
#include "ffmpeg_symbols.inc"
#undef FMD_FF_SYMBOL
#undef FMD_FF_COMMON
    return FMD_OK;
}

static enum fmd_status load_runtime(const wchar_t *directory, struct fmd_error *error)
{
    const struct fmd_ffmpeg_backend *backend = select_backend(directory, error);
    if (backend == NULL) {
        return error->code;
    }
    enum fmd_status status = FMD_OK;
    struct ffmpeg_module modules[component_count] = {0};
    struct fmd_ffmpeg_api api = {0};
    for (size_t i = 0; i < component_count; ++i) {
        modules[i].filename = backend->filenames[i];
        modules[i].path = library_path(directory, modules[i].filename);
        if (modules[i].path == NULL) {
            status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate the FFmpeg DLL path.");
            goto cleanup;
        }
    }
    status = check_loaded_modules(modules, error);
    if (status != FMD_OK) {
        goto cleanup;
    }
    for (size_t i = avutil; i <= avformat; ++i) {
        modules[i].handle = LoadLibraryExW(modules[i].path, NULL,
                                         LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (modules[i].handle == NULL) {
            char message[160];
            (void)snprintf(message, sizeof(message), "Could not load %ls or its dependencies (Windows error %lu).",
                           modules[i].filename, (unsigned long)GetLastError());
            status = fmd_fail(error, FMD_RUNTIME_ERROR, message);
            goto cleanup;
        }
        if (!module_matches(modules[i].handle, modules[i].path)) {
            status = fmd_fail(error, FMD_RUNTIME_ERROR, "FFmpeg DLL resolved outside the selected directory.");
            goto cleanup;
        }
    }
    status = check_loaded_modules(modules, error);
    if (status != FMD_OK) {
        goto cleanup;
    }
    status = bind_util(&api, modules[avutil].handle, error);
    if (status == FMD_OK) {
        HMODULE handles[component_count] = {0};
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
        if (status != FMD_OK && modules[i].handle != NULL) {
            (void)FreeLibrary(modules[i].handle);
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
    wchar_t *path = decode_path(directory, error);
    if (path == NULL) {
        return error->code;
    }
    DWORD attributes = GetFileAttributesW(path);
    wchar_t *normalized = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ?
        final_path(path) : NULL;
    free(path);
    if (normalized == NULL) {
        return fmd_fail(error, FMD_RUNTIME_ERROR, "Could not open the selected FFmpeg directory.");
    }
    AcquireSRWLockExclusive(&runtime_lock);
    enum fmd_status status = FMD_OK;
    if (runtime_directory != NULL) {
        if (!same_path(runtime_directory, normalized)) {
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
    ReleaseSRWLockExclusive(&runtime_lock);
    free(normalized);
    return status;
}

enum fmd_status fmd_require_ffmpeg(struct fmd_error *error)
{
    return atomic_load_explicit(&runtime_ready, memory_order_acquire) ? FMD_OK :
        fmd_fail(error, FMD_RUNTIME_ERROR, "Call fmd_load_ffmpeg with the FFmpeg DLL directory first.");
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

#else
enum fmd_status fmd_load_ffmpeg(const char *directory, struct fmd_error *error)
{
    (void)directory;
    return fmd_fail(error, FMD_UNSUPPORTED, "DLL directory loading is available on Windows.");
}

enum fmd_status fmd_require_ffmpeg(struct fmd_error *error)
{
    (void)error;
    return FMD_OK;
}
#endif
