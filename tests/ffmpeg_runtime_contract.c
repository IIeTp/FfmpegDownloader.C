#include "ffmpeg_downloader.h"
#include "ffmpeg_downloader_preset.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

struct fixture {
    const wchar_t *input_path;
    size_t requests;
};

struct load_probe {
    const char *directory;
    HANDLE gate;
    struct fmd_error error;
    enum fmd_status status;
};

static char *utf8(const wchar_t *value)
{
    int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, NULL, 0, NULL, NULL);
    if (size == 0) {
        return NULL;
    }
    char *result = malloc((size_t)size);
    if (result != NULL && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1,
                                              result, size, NULL, NULL) == 0) {
        free(result);
        return NULL;
    }
    return result;
}

static bool expect_status(const char *operation, enum fmd_status status, enum fmd_status expected,
                          const struct fmd_error *error)
{
    if (status != expected || (status != FMD_OK && error->code != status)) {
        fprintf(stderr, "%s returned %d (error %d), expected %d: %s\n", operation, (int)status,
                (int)error->code, (int)expected, error->message);
        return false;
    }
    return true;
}

static bool check_preset_before_load(void)
{
    const char json[] =
        "{\"schemaVersion\":2,\"PresetName\":\"\\u0424\\u0438\\u043b\\u044c\\u043c\","
        "\"Ffmpeg\":{\"Root\":\"D:/\\u0411\\u0438\\u043d\"},\"Selection\":{\"SelectedTrackIds\":[\"\\u0410\",\"\\u0411\"]}}";
    struct fmd_preset *preset = NULL;
    struct fmd_error error = {0};
    bool ok = expect_status("parse preset before runtime selection",
                            fmd_preset_parse(json, sizeof(json) - 1, &preset, &error), FMD_OK, &error);
    if (ok) {
        const struct fmd_preset_info *info = fmd_preset_get_info(preset);
        ok = info != NULL && info->ffmpeg_root != NULL && strcmp(info->ffmpeg_root, "D:/\xd0\x91\xd0\xb8\xd0\xbd") == 0;
        if (!ok) {
            fputs("Preset lost the configured FFmpeg directory\n", stderr);
        }
    }
    fmd_preset_release(preset);
    return ok;
}

static bool check_modules(const wchar_t *const *names, const wchar_t *directory)
{
    for (size_t i = 0; i < 3; ++i) {
        HMODULE module = GetModuleHandleW(names[i]);
        if (directory == NULL) {
            if (module != NULL) {
                fprintf(stderr, "Unexpected preloaded FFmpeg module %ls\n", names[i]);
                return false;
            }
            continue;
        }
        wchar_t path[32768];
        DWORD length = module == NULL ? 0 : GetModuleFileNameW(module, path, (DWORD)(sizeof(path) / sizeof(*path)));
        if (length == 0 || length >= sizeof(path) / sizeof(*path)) {
            fprintf(stderr, "Could not read the selected FFmpeg module path for %ls\n", names[i]);
            return false;
        }
        wchar_t *separator = wcsrchr(path, L'\\');
        if (separator == NULL) {
            return false;
        }
        *separator = L'\0';
        const wchar_t *actual = wcsncmp(path, L"\\\\?\\", 4) == 0 ? path + 4 : path;
        if (_wcsicmp(actual, directory) != 0) {
            fprintf(stderr, "FFmpeg module %ls was loaded outside the selected runtime directory\n", names[i]);
            return false;
        }
    }
    return true;
}

static DWORD WINAPI load_on_thread(void *opaque)
{
    struct load_probe *probe = opaque;
    probe->status = WaitForSingleObject(probe->gate, 5000) == WAIT_OBJECT_0 ?
        fmd_load_ffmpeg(probe->directory, &probe->error) : FMD_SYSTEM_ERROR;
    return 0;
}

static bool load_concurrently(const char *directory)
{
    HANDLE gate = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (gate == NULL) {
        return false;
    }
    struct load_probe probes[] = {{.directory = directory, .gate = gate}, {.directory = directory, .gate = gate}};
    HANDLE threads[] = {
        CreateThread(NULL, 0, load_on_thread, &probes[0], 0, NULL),
        CreateThread(NULL, 0, load_on_thread, &probes[1], 0, NULL)
    };
    bool ok = SetEvent(gate) != 0;
    for (size_t i = 0; i < sizeof(threads) / sizeof(*threads); ++i) {
        if (threads[i] == NULL) {
            ok = false;
        } else {
            bool joined = WaitForSingleObject(threads[i], INFINITE) == WAIT_OBJECT_0;
            ok = joined && expect_status("concurrent runtime load", probes[i].status, FMD_OK, &probes[i].error) && ok;
            (void)CloseHandle(threads[i]);
        }
    }
    (void)CloseHandle(gate);
    if (!ok) {
        fputs("Concurrent runtime initialization failed\n", stderr);
    }
    return ok;
}

static enum fmd_status fetch_local(void *opaque, const struct fmd_request *request,
                                  const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)error;
    struct fixture *fixture = opaque;
    if (++fixture->requests != 1 || request->input_index != 0 || request->segment_index != 0) {
        return FMD_INVALID_ARGUMENT;
    }
    FILE *file = NULL;
    if (_wfopen_s(&file, fixture->input_path, L"rb") != 0 || file == NULL) {
        return FMD_HTTP_ERROR;
    }
    enum fmd_status status = FMD_OK;
    unsigned char buffer[8192];
    size_t read;
    while ((read = fread(buffer, 1, sizeof(buffer), file)) != 0) {
        status = receiver->write(receiver->context, buffer, read);
        if (status != FMD_OK) {
            break;
        }
    }
    bool failed = ferror(file) != 0;
    return fclose(file) != 0 || failed ? FMD_HTTP_ERROR : status;
}

static bool reject_runtime(wchar_t *const arguments[4], struct fmd_error *error)
{
    char *directory = utf8(arguments[0]);
    if (directory == NULL) {
        return false;
    }
    const wchar_t *const modules[] = {arguments[1], arguments[2], arguments[3]};
    bool rejected = expect_status("incompatible runtime directory", fmd_load_ffmpeg(directory, error),
                                  FMD_RUNTIME_ERROR, error);
    free(directory);
    return rejected && check_modules(modules, NULL);
}

static bool reject_foreign_avutil(const wchar_t *directory, const wchar_t *library_name,
                                  const char *selected_directory, struct fmd_error *error)
{
    wchar_t path[32768];
    const size_t capacity = sizeof(path) / sizeof(*path);
    int length = swprintf(path, capacity, L"%ls\\%ls", directory, library_name);
    if (length < 0 || (size_t)length >= capacity) {
        fputs("Could not construct the foreign avutil fixture path\n", stderr);
        return false;
    }
    HMODULE foreign = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (foreign == NULL) {
        fprintf(stderr, "Could not load the foreign avutil fixture (Windows error %lu)\n",
                (unsigned long)GetLastError());
        return false;
    }
    bool rejected = expect_status("already-loaded avutil from another directory",
                                  fmd_load_ffmpeg(selected_directory, error), FMD_RUNTIME_ERROR, error);
    if (!FreeLibrary(foreign)) {
        fputs("Could not unload the foreign avutil fixture\n", stderr);
        return false;
    }
    return rejected;
}

static bool check_runtime(const char *const paths[5], int argc, wchar_t *const *args)
{
    const char *runtime = paths[0];
    const char *missing = paths[1];
    const char *incomplete = paths[2];
    const char *alternate = paths[3];
    const char *output = paths[4];
    const wchar_t *const modules[] = {args[7], args[8], args[9]};
    struct fixture fixture = {.input_path = args[6]};
    const struct fmd_transport transport = {.context = &fixture, .fetch = fetch_local};
    const struct fmd_segment segment = {.request = {.url = "http://fixture/runtime.ts"}};
    const struct fmd_input input = {.segments = &segment, .segment_count = 1, .format = FMD_INPUT_MPEGTS};
    const struct fmd_track tracks[] = {
        {.type = FMD_AUDIO, .title = "Runtime audio", .language = "eng"},
        {.type = FMD_VIDEO, .title = "Runtime video"}
    };
    const struct fmd_chapter chapter = {.start_us = 0, .end_us = 400000, .title = "Runtime chapter"};
    const struct fmd_retry_policy retry = {0};
    const struct fmd_plan plan = {
        .output_path = output, .inputs = &input, .input_count = 1, .tracks = tracks, .track_count = 2,
        .chapters = &chapter, .chapter_count = 1,
        .transport = &transport, .retry_policy = &retry
    };
    struct fmd_error error = {0};
    struct fmd_result result = {0};
    if (!check_modules(modules, NULL) || !check_preset_before_load() || !check_modules(modules, NULL) ||
        !expect_status("validate before runtime selection", fmd_validate_plan(&plan, &error), FMD_RUNTIME_ERROR, &error) ||
        !expect_status("run before runtime selection", fmd_run(&plan, &result, &error), FMD_RUNTIME_ERROR, &error) ||
        result.output_path != NULL || fixture.requests != 0 || GetFileAttributesW(args[5]) != INVALID_FILE_ATTRIBUTES) {
        fputs("An uninitialized run reached FFmpeg, transport or publication\n", stderr);
        return false;
    }

    static const char *const invalid[] = {NULL, "", "relative-runtime", "C:\\broken-\xff"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        if (!expect_status("invalid runtime argument", fmd_load_ffmpeg(invalid[i], &error), FMD_INVALID_ARGUMENT, &error)) {
            return false;
        }
    }
    if (!expect_status("missing runtime directory", fmd_load_ffmpeg(missing, &error), FMD_RUNTIME_ERROR, &error) ||
        !expect_status("incomplete runtime directory", fmd_load_ffmpeg(incomplete, &error), FMD_RUNTIME_ERROR, &error) ||
        !check_modules(modules, NULL)) {
        return false;
    }
    for (int i = 10; i < argc; i += 4) {
        if (!reject_runtime(args + i, &error)) {
            return false;
        }
    }
    if (!check_modules(modules, NULL) || !reject_foreign_avutil(args[4], modules[2], runtime, &error) ||
        !check_modules(modules, NULL) || !load_concurrently(runtime) || !check_modules(modules, args[1]) ||
        !expect_status("repeated runtime selection", fmd_load_ffmpeg(runtime, &error), FMD_OK, &error) ||
        !expect_status("different runtime directory", fmd_load_ffmpeg(alternate, &error), FMD_RUNTIME_ERROR, &error) ||
        !check_modules(modules, args[1])) {
        return false;
    }
    bool ok = expect_status("validate using selected runtime", fmd_validate_plan(&plan, &error), FMD_OK, &error) &&
        expect_status("remux using selected runtime", fmd_run(&plan, &result, &error), FMD_OK, &error) &&
        fixture.requests == 1 && result.output_path != NULL && strcmp(result.output_path, output) == 0;
    fmd_result_release(&result);
    return ok;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 10 || (argc - 10) % 4 != 0) {
        fputs("Expected runtime, missing, incomplete, alternate, output, input and three module names, "
              "then any rejected directories with their three module names\n", stderr);
        return 2;
    }
    char *paths[5];
    bool valid = true;
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        paths[i] = utf8(argv[i + 1]);
        valid = paths[i] != NULL && valid;
    }
    const char *const runtime_paths[] = {paths[0], paths[1], paths[2], paths[3], paths[4]};
    bool ok = valid && check_runtime(runtime_paths, argc, argv);
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        free(paths[i]);
    }
    return ok ? 0 : 1;
}
