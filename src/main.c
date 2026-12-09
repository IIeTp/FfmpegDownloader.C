#include "ffmpeg_downloader.h"
#include "curl_transport.h"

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
          "       ffmpeg-downloader OUTPUT.mkv --hls URL [--variant N] [--audio-rendition N]\n"
          "       ffmpeg-downloader OUTPUT.mkv --dash URL [--video-id ID] [--audio-id ID]\n"
          "       Manifest options: [--audio-only | --video-only] [--parallel N]\n"
          "Input indices start at zero. Repeat a track option to select several inputs.\n",
          output);
}

static int run_cli(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        usage(stdout);
        return 0;
    }
    if (argc < 4) {
        usage(stderr);
        return 2;
    }
    size_t count = (size_t)argc / 2;
    struct fmd_input *inputs = calloc(count, sizeof(*inputs));
    struct fmd_track *tracks = calloc(count, sizeof(*tracks));
    struct fmd_segment *segments = calloc(count, sizeof(*segments));
    int result = 1;
    if (inputs == NULL || tracks == NULL || segments == NULL) {
        fputs("Could not allocate command-line options\n", stderr);
        goto cleanup;
    }

    struct fmd_plan plan = {
        .output_path = argv[1],
        .inputs = inputs,
        .tracks = tracks,
        .is_cancelled = is_cancelled
    };
    struct fmd_manifest_options manifest = { .output_path = argv[1], .is_cancelled = is_cancelled };
    size_t segment_count = 0;
    bool hls_selection = false;
    bool dash_selection = false;
    for (int i = 2; i < argc;) {
        const char *option = argv[i++];
        if (strcmp(option, "--video-only") == 0) {
            manifest.select_video = true;
            continue;
        }
        if (strcmp(option, "--audio-only") == 0) {
            manifest.select_audio = true;
            continue;
        }
        if (i == argc) {
            goto invalid;
        }
        const char *value = argv[i++];
        if (strcmp(option, "--input") == 0) {
            inputs[plan.input_count++] = (struct fmd_input){ .segments = &segments[segment_count], .segment_count = 1 };
            segments[segment_count++].request.url = value;
        } else if (strcmp(option, "--segment") == 0 && plan.input_count != 0) {
            ++inputs[plan.input_count - 1].segment_count;
            segments[segment_count++].request.url = value;
        } else if (strcmp(option, "--video") == 0 || strcmp(option, "--audio") == 0) {
            size_t index = 0;
            if (!parse_size(value, &index)) {
                goto invalid;
            }
            tracks[plan.track_count++] = (struct fmd_track){
                .input_index = index,
                .type = strcmp(option, "--video") == 0 ? FMD_VIDEO : FMD_AUDIO,
                .stream_index = -1
            };
        } else if (strcmp(option, "--hls") == 0 || strcmp(option, "--dash") == 0) {
            if (manifest.url != NULL) {
                goto invalid;
            }
            manifest.kind = strcmp(option, "--hls") == 0 ? FMD_HLS : FMD_DASH;
            manifest.url = value;
        } else if (strcmp(option, "--variant") == 0) {
            hls_selection = true;
            if (!parse_size(value, &manifest.hls_chosen_variant)) {
                goto invalid;
            }
        } else if (strcmp(option, "--audio-rendition") == 0) {
            hls_selection = true;
            if (!parse_size(value, &manifest.hls_audio_rendition)) {
                goto invalid;
            }
        } else if (strcmp(option, "--video-id") == 0) {
            manifest.dash_video_id = value;
            dash_selection = true;
        } else if (strcmp(option, "--audio-id") == 0) {
            manifest.dash_audio_id = value;
            dash_selection = true;
        } else if (strcmp(option, "--parallel") != 0 || !parse_size(value, &plan.parallelism)) {
            goto invalid;
        }
    }

    if (manifest.url != NULL) {
        if (plan.input_count != 0 || plan.track_count != 0 || (manifest.select_audio && manifest.select_video) ||
            (hls_selection && manifest.kind != FMD_HLS) || (dash_selection && manifest.kind != FMD_DASH)) {
            goto invalid;
        }
    } else if (plan.input_count == 0 || plan.track_count == 0 || manifest.select_audio || manifest.select_video ||
               hls_selection || dash_selection) {
        goto invalid;
    }

    (void)signal(SIGINT, interrupt_handler);
    struct fmd_error error = {0};
    struct fmd_transport transport;
    enum fmd_status status = fmd_curl_open(&transport, &error);
    if (status == FMD_OK) {
        if (manifest.url == NULL) {
            plan.transport = &transport;
            status = fmd_run(&plan, &error);
        } else {
            manifest.transport = &transport;
            manifest.parallelism = plan.parallelism;
            status = fmd_run_manifest(&manifest, &error);
        }
        fmd_curl_close(&transport);
    }
    if (status != FMD_OK) {
        fprintf(stderr, "ffmpeg-downloader: %s (%d)\n", error.message, (int)status);
    } else {
        result = 0;
    }
    goto cleanup;

invalid:
    usage(stderr);
    result = 2;

cleanup:
    free(segments);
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
