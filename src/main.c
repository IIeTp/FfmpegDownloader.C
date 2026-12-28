#include "ffmpeg_downloader_manifest.h"
#include "ffmpeg_downloader_curl.h"
#include "test_ffmpeg.h"
#include "profile.h"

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

static void progress_summary(void *context, const struct fmd_progress *progress)
{
    (void)context;
    if (progress->stage == FMD_COMPLETED) {
        printf("events=%" PRIu64 " segments=%zu/%zu bytes=%" PRIu64 "\n",
               progress->sequence, progress->completed_segments, progress->total_segments,
               progress->bytes_downloaded);
    }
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
          "       ffmpeg-downloader OUTPUT.mkv --hls URL [--variant N] [--audio-rendition N] [--subtitle-rendition N]\n"
          "       ffmpeg-downloader OUTPUT.mkv --dash URL [--video-id ID] [--audio-id ID] [--subtitle-id ID]\n"
          "       Manifest options: [--audio-only | --video-only] [--subtitle-codec NAME|copy] [--parallel N]\n"
          "       HTTP options: [--http-version auto|1.1|2] (default: auto)\n"
          "       Output options: [--container matroska|webm|mp4|mov] [--mux-option NAME=VALUE ...]\n"
          "       --progress-summary enables progress callbacks and prints final counts on success.\n"
          "Indices start at zero. Repeat audio or subtitle options to select several tracks.\n",
          output);
}

static int run_cli(int argc, char **argv)
{
    fmd_profile_start();
    FMD_SCOPE("cli");
    FMD_MEASURE("runtime.load", fmd_test_load_ffmpeg());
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
    size_t *hls_audio = calloc(count, sizeof(*hls_audio));
    size_t *hls_subtitles = calloc(count, sizeof(*hls_subtitles));
    const char **dash_audio = calloc(count, sizeof(*dash_audio));
    const char **dash_subtitles = calloc(count, sizeof(*dash_subtitles));
    struct fmd_header *mux_options = calloc(count, sizeof(*mux_options));
    int result = 1;
    if (inputs == NULL || tracks == NULL || segments == NULL || hls_audio == NULL || hls_subtitles == NULL ||
        dash_audio == NULL || dash_subtitles == NULL || mux_options == NULL) {
        fputs("Could not allocate command-line options\n", stderr);
        goto cleanup;
    }

    struct fmd_plan plan = {
        .output_path = argv[1],
        .inputs = inputs,
        .tracks = tracks,
        .mux_options = mux_options,
        .is_cancelled = is_cancelled
    };
    struct fmd_manifest_options manifest = {
        .output_path = argv[1], .is_cancelled = is_cancelled,
        .hls_audio_renditions = hls_audio, .hls_subtitle_renditions = hls_subtitles,
        .dash_audio_ids = dash_audio, .dash_subtitle_ids = dash_subtitles
    };
    struct fmd_curl_options curl = { .ca_file = getenv("FMD_TEST_HTTPS_CA_FILE") };
    size_t segment_count = 0;
    bool hls_selection = false;
    bool dash_selection = false;
    for (int i = 2; i < argc;) {
        const char *option = argv[i++];
        if (strcmp(option, "--progress-summary") == 0) {
            plan.progress = progress_summary;
            manifest.progress = progress_summary;
            continue;
        }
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
        char *value = argv[i++];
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
            if (!parse_size(value, &hls_audio[manifest.hls_audio_count])) {
                goto invalid;
            }
            ++manifest.hls_audio_count;
        } else if (strcmp(option, "--subtitle-rendition") == 0) {
            hls_selection = true;
            if (!parse_size(value, &hls_subtitles[manifest.hls_subtitle_count])) {
                goto invalid;
            }
            ++manifest.hls_subtitle_count;
        } else if (strcmp(option, "--video-id") == 0) {
            manifest.dash_video_id = value;
            dash_selection = true;
        } else if (strcmp(option, "--audio-id") == 0) {
            dash_audio[manifest.dash_audio_count++] = value;
            dash_selection = true;
        } else if (strcmp(option, "--subtitle-id") == 0) {
            dash_subtitles[manifest.dash_subtitle_count++] = value;
            dash_selection = true;
        } else if (strcmp(option, "--subtitle-codec") == 0) {
            manifest.subtitle_codec = value;
        } else if (strcmp(option, "--http-version") == 0) {
            if (strcmp(value, "auto") == 0) {
                curl.http_version = FMD_CURL_AUTO;
            } else if (strcmp(value, "1.1") == 0 || strcmp(value, "http1.1") == 0) {
                curl.http_version = FMD_CURL_HTTP_1_1;
            } else if (strcmp(value, "2") == 0 || strcmp(value, "http2") == 0) {
                curl.http_version = FMD_CURL_HTTP_2;
            } else {
                goto invalid;
            }
        } else if (strcmp(option, "--container") == 0) {
            plan.container = value;
        } else if (strcmp(option, "--mux-option") == 0) {
            char *separator = strchr(value, '=');
            if (separator == NULL || separator == value) {
                goto invalid;
            }
            *separator = '\0';
            mux_options[plan.mux_option_count++] = (struct fmd_header){.name = value, .value = separator + 1};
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
               hls_selection || dash_selection || manifest.subtitle_codec != NULL) {
        goto invalid;
    }

    (void)signal(SIGINT, interrupt_handler);
    struct fmd_error error = {0};
    struct fmd_transport transport;
    enum fmd_status status = fmd_curl_open_with_options(&transport, &curl, &error);
    if (status == FMD_OK) {
        if (manifest.url == NULL) {
            plan.transport = &transport;
            status = fmd_run(&plan, NULL, &error);
        } else {
            manifest.transport = &transport;
            manifest.parallelism = plan.parallelism;
            manifest.container = plan.container;
            manifest.mux_options = plan.mux_options;
            manifest.mux_option_count = plan.mux_option_count;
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
    free(mux_options);
    free(dash_subtitles);
    free(dash_audio);
    free(hls_subtitles);
    free(hls_audio);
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
