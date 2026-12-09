#include "ffmpeg_downloader.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static volatile sig_atomic_t interrupted;

static void interrupt_handler(int signal_id)
{
    (void)signal_id;
    interrupted = 1;
}

static bool is_cancelled(void *context)
{
    (void)context;
    return interrupted != 0;
}

static bool parse_size(const char *text, size_t *value)
{
    if (*text == '\0' || strspn(text, "0123456789") != strlen(text)) {
        return false;
    }
    errno = 0;
    uintmax_t parsed = strtoumax(text, NULL, 10);
    if (errno == ERANGE || parsed > SIZE_MAX) {
        return false;
    }
    *value = (size_t)parsed;
    return true;
}

static void usage(FILE *output)
{
    fputs("Usage: ffmpeg-downloader OUTPUT.mkv --input URL [--segment URL] [--input URL ...]\n"
          "                         [--video INPUT] [--audio INPUT] [--parallel N]\n"
          "Input indices start at zero. Repeat a track option to select several inputs.\n",
          output);
}

static int run_cli(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        usage(stdout);
        return 0;
    }
    if (argc < 6 || (argc - 2) % 2 != 0) {
        usage(stderr);
        return 2;
    }
    size_t count = (size_t)argc / 2;
    struct fmd_input *inputs = calloc(count, sizeof(*inputs));
    struct fmd_track *tracks = calloc(count, sizeof(*tracks));
    const char **urls = calloc(count, sizeof(*urls));
    int result = 1;
    if (inputs == NULL || tracks == NULL || urls == NULL) {
        fputs("Could not allocate command-line options\n", stderr);
        goto cleanup;
    }

    struct fmd_plan plan = {
        .output_path = argv[1],
        .inputs = inputs,
        .tracks = tracks,
        .is_cancelled = is_cancelled
    };
    size_t url_count = 0;
    for (int i = 2; i < argc; i += 2) {
        const char *option = argv[i];
        const char *value = argv[i + 1];
        if (strcmp(option, "--input") == 0) {
            inputs[plan.input_count++] = (struct fmd_input){ .urls = &urls[url_count], .url_count = 1 };
            urls[url_count++] = value;
        } else if (strcmp(option, "--segment") == 0 && plan.input_count != 0) {
            inputs[plan.input_count - 1].url_count++;
            urls[url_count++] = value;
        } else if (strcmp(option, "--video") == 0 || strcmp(option, "--audio") == 0) {
            size_t index = 0;
            if (!parse_size(value, &index)) {
                usage(stderr);
                result = 2;
                goto cleanup;
            }
            tracks[plan.track_count++] = (struct fmd_track){
                .input_index = index,
                .type = strcmp(option, "--video") == 0 ? FMD_VIDEO : FMD_AUDIO,
                .stream_index = -1
            };
        } else if (strcmp(option, "--parallel") != 0 || !parse_size(value, &plan.parallelism)) {
            usage(stderr);
            result = 2;
            goto cleanup;
        }
    }

    (void)signal(SIGINT, interrupt_handler);
    struct fmd_error error = {0};
    enum fmd_status status = fmd_init(&error);
    if (status == FMD_OK) {
        status = fmd_run(&plan, &error);
        fmd_cleanup();
    }
    if (status != FMD_OK) {
        fprintf(stderr, "ffmpeg-downloader: %s (%d)\n", error.message, (int)status);
    } else {
        result = 0;
    }

cleanup:
    free(urls);
    free(tracks);
    free(inputs);
    return result;
}

#ifdef _WIN32
int wmain(int argc, wchar_t **windows_args)
{
    char **args = calloc((size_t)argc, sizeof(*args));
    if (args == NULL) {
        fputs("Could not allocate UTF-8 argument array\n", stderr);
        return 1;
    }
    int result = 1;
    int converted = 0;
    for (; converted < argc; converted++) {
        int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, windows_args[converted], -1, NULL, 0,
                                         NULL, NULL);
        if (length <= 0) {
            break;
        }
        args[converted] = malloc((size_t)length);
        if (args[converted] == NULL ||
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, windows_args[converted], -1, args[converted], length,
                                NULL, NULL) == 0) {
            break;
        }
    }
    if (converted == argc) {
        result = run_cli(argc, args);
    } else {
        fputs("Could not convert a command-line argument to UTF-8\n", stderr);
    }
    for (int i = 0; i < argc; i++) {
        free(args[i]);
    }
    free(args);
    return result;
}
#else
int main(int argc, char **argv)
{
    return run_cli(argc, argv);
}
#endif
