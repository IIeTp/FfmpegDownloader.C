#include "ffmpeg_loader.h"

#include <stdlib.h>
#include <tlhelp32.h>
#include <wchar.h>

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

wchar_t *fmd_ffmpeg_join_path(const wchar_t *directory, const wchar_t *filename)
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

bool fmd_ffmpeg_path_equal(const wchar_t *left, const wchar_t *right)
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
    if (fmd_ffmpeg_path_equal(name, path)) {
        return true;
    }
    wchar_t *actual = final_path(name);
    wchar_t *expected = final_path(path);
    bool match = actual != NULL && expected != NULL && fmd_ffmpeg_path_equal(actual, expected);
    free(expected);
    free(actual);
    return match;
}

enum fmd_status fmd_ffmpeg_check_loaded_modules(const struct fmd_ffmpeg_module modules[component_count],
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
            if (fmd_ffmpeg_path_equal(entry.szModule, modules[i].filename) && !module_matches(entry.hModule, modules[i].path)) {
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

wchar_t *fmd_ffmpeg_directory(const char *text, struct fmd_error *error)
{
    wchar_t *path = decode_path(text, error);
    if (path == NULL) {
        return NULL;
    }
    DWORD attributes = GetFileAttributesW(path);
    wchar_t *normalized = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ?
        final_path(path) : NULL;
    free(path);
    if (normalized == NULL) {
        (void)fmd_fail(error, FMD_RUNTIME_ERROR, "Could not open the selected FFmpeg directory.");
    }
    return normalized;
}

bool fmd_ffmpeg_file_exists(const wchar_t *path)
{
    DWORD attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

HMODULE fmd_ffmpeg_open_module(const struct fmd_ffmpeg_module *module, struct fmd_error *error)
{
    HMODULE handle = LoadLibraryExW(module->path, NULL,
                                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (handle == NULL) {
        char message[160];
        (void)snprintf(message, sizeof(message), "Could not load %ls or its dependencies (Windows error %lu).",
                       module->filename, (unsigned long)GetLastError());
        (void)fmd_fail(error, FMD_RUNTIME_ERROR, message);
    } else if (!module_matches(handle, module->path)) {
        (void)FreeLibrary(handle);
        (void)fmd_fail(error, FMD_RUNTIME_ERROR, "FFmpeg DLL resolved outside the selected directory.");
        return NULL;
    }
    return handle;
}

void fmd_ffmpeg_close_module(HMODULE module)
{
    (void)FreeLibrary(module);
}

FARPROC fmd_ffmpeg_find_symbol(HMODULE module, const char *name)
{
    return GetProcAddress(module, name);
}
