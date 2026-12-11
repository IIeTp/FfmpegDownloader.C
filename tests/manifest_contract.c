#include "ffmpeg_downloader_manifest.h"
#include "test_ffmpeg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct fixture {
    const char *effective_url;
    const char *playlist_url;
    const char *segment_url;
    const char *file;
    bool cross_origin;
    bool replace_segment;
    size_t requests;
    size_t fallbacks;
};

static const char original_manifest[] = "https://origin-a.test/root.m3u8";
static const char alternate_segment[] = "https://replacement.test/segment.ts";
static const struct fmd_header authorization = {"Authorization", "Bearer fixture"};
static const struct fmd_header cookie = {"manifest-session", "fixture"};
static const struct fmd_header replacement_authorization = {"Authorization", "Bearer replacement"};
static const struct fmd_header replacement_cookie = {"replacement-session", "replacement"};

static bool matching_credentials(const struct fmd_request *request, const struct fmd_header *header,
                                 const struct fmd_header *expected_cookie)
{
    return request->header_count == 1 && request->cookie_count == 1 &&
        strcmp(request->headers[0].name, header->name) == 0 &&
        strcmp(request->headers[0].value, header->value) == 0 &&
        strcmp(request->cookies[0].name, expected_cookie->name) == 0 &&
        strcmp(request->cookies[0].value, expected_cookie->value) == 0;
}

static enum fmd_status send_fixture(const char *path, const struct fmd_receiver *receiver)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return FMD_HTTP_ERROR;
    }
    enum fmd_status status = FMD_OK;
    unsigned char buffer[4096];
    size_t count;
    while ((count = fread(buffer, 1, sizeof(buffer), file)) != 0) {
        status = receiver->write(receiver->context, buffer, count);
        if (status != FMD_OK || count < sizeof(buffer)) {
            break;
        }
    }
    bool read_error = ferror(file) != 0;
    if (fclose(file) != 0 || read_error) {
        return FMD_HTTP_ERROR;
    }
    return status;
}

static enum fmd_status fetch_manifest_origin(void *opaque, const struct fmd_request *request,
                                             const struct fmd_receiver *receiver, struct fmd_error *error)
{
    struct fixture *fixture = opaque;
    const char *expected[] = {original_manifest, fixture->playlist_url, fixture->segment_url, alternate_segment};
    size_t ordinal = fixture->requests;
    size_t count = fixture->replace_segment ? 4 : 3;
    if (ordinal >= count || strcmp(request->url, expected[ordinal]) != 0) {
        fputs("Manifest did not resolve the redirected resource URL\n", stderr);
        return FMD_INVALID_ARGUMENT;
    }
    bool correct;
    if (ordinal == 3) {
        correct = matching_credentials(request, &replacement_authorization, &replacement_cookie);
    } else if (ordinal == 0 || !fixture->cross_origin) {
        correct = matching_credentials(request, &authorization, &cookie);
    } else {
        correct = request->header_count == 0 && request->cookie_count == 0;
    }
    if (!correct) {
        fprintf(stderr, "Unexpected manifest credentials on %s\n", request->url);
        return FMD_INVALID_ARGUMENT;
    }
    ++fixture->requests;
    if (ordinal == 2 && fixture->replace_segment) {
        *error = (struct fmd_error){.code = FMD_HTTP_ERROR, .http_status = 401};
        return FMD_HTTP_ERROR;
    }
    const struct fmd_response response = {
        .effective_url = ordinal == 0 ? fixture->effective_url : request->url,
        .http_status = 200, .identity_encoding = true
    };
    enum fmd_status status = receiver->begin(receiver->context, &response);
    if (status != FMD_OK) {
        return status;
    }
    static const char master[] = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=200000\nmedia.m3u8\n";
    static const char media[] = "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\nsegment.ts\n#EXT-X-ENDLIST\n";
    if (ordinal == 0) {
        return receiver->write(receiver->context, master, sizeof(master) - 1);
    }
    if (ordinal == 1) {
        return receiver->write(receiver->context, media, sizeof(media) - 1);
    }
    return send_fixture(fixture->file, receiver);
}

static enum fmd_status fallback(void *opaque, const struct fmd_fallback_context *failure,
                                struct fmd_request *replacement)
{
    struct fixture *fixture = opaque;
    const struct fmd_request *request = failure->failed;
    if (fixture->fallbacks != 0 || failure->attempt != 0 || !fixture->replace_segment ||
        failure->error->http_status != 401 ||
        strcmp(request->url, fixture->segment_url) != 0 || !matching_credentials(request, &authorization, &cookie)) {
        fputs("Unexpected manifest segment fallback\n", stderr);
        return FMD_INVALID_ARGUMENT;
    }
    ++fixture->fallbacks;
    *replacement = (struct fmd_request){
        .url = alternate_segment, .headers = &replacement_authorization, .header_count = 1,
        .cookies = &replacement_cookie, .cookie_count = 1
    };
    return FMD_OK;
}

static int test_manifest_origin(struct fixture *fixture, const char *output)
{
    const struct fmd_transport transport = {.context = fixture, .fetch = fetch_manifest_origin};
    const struct fmd_retry_policy retry = {.max_fallbacks = 1, .fallback = fallback, .fallback_context = fixture};
    const struct fmd_manifest_options options = {
        .kind = FMD_HLS, .url = original_manifest, .output_path = output, .transport = &transport,
        .parallelism = 1, .select_video = true, .retry_policy = &retry,
        .http = {.headers = &authorization, .header_count = 1, .cookies = &cookie, .cookie_count = 1}
    };
    struct fmd_error error = {0};
    enum fmd_status status = fmd_run_manifest(&options, &error);
    if (status != FMD_OK || fixture->requests != (fixture->replace_segment ? 4u : 3u) ||
        fixture->fallbacks != (fixture->replace_segment ? 1u : 0u)) {
        fprintf(stderr, "Manifest credential test failed after %zu requests with status %d: %s\n",
                fixture->requests, (int)status, error.message);
        return 1;
    }
    return 0;
}

static enum fmd_status unexpected_fetch(void *opaque, const struct fmd_request *request,
                                       const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)opaque;
    (void)request;
    (void)receiver;
    (void)error;
    fputs("Invalid manifest configuration reached the transport\n", stderr);
    abort();
}

static int test_invalid_manifest(const char *output)
{
    const struct fmd_transport transport = {.fetch = unexpected_fetch};
    const struct fmd_manifest_options options = {
        .kind = FMD_HLS, .url = original_manifest, .transport = &transport,
        .output_path = output, .mux_option_count = 1
    };
    struct fmd_error error = {0};
    if (fmd_run_manifest(&options, &error) != FMD_INVALID_ARGUMENT) {
        fputs("Expected malformed manifest mux options to be rejected before fetch\n", stderr);
        return 1;
    }
    return 0;
}

static enum fmd_status fail_manifest_fetch(void *opaque, const struct fmd_request *request,
                                          const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)opaque;
    (void)receiver;
    if (request->http_options == NULL || request->http_options->user_agent == NULL ||
        strcmp(request->http_options->user_agent, "Manifest fixture") != 0) {
        return FMD_INVALID_ARGUMENT;
    }
    error->http_status = 403;
    (void)snprintf(error->message, sizeof(error->message), "private signed resource");
    return FMD_HTTP_ERROR;
}

static int test_manifest_diagnostics(const char *output)
{
    const struct fmd_transport transport = {.fetch = fail_manifest_fetch};
    const struct fmd_http_options http = {.user_agent = "Manifest fixture"};
    struct fmd_manifest_options options = {
        .kind = FMD_HLS, .url = original_manifest, .output_path = output,
        .transport = &transport, .http_options = &http
    };
    struct fmd_error error = {0};
    if (fmd_run_manifest(&options, &error) != FMD_HTTP_ERROR || error.http_status != 403 ||
        strstr(error.message, "private") != NULL) {
        return 1;
    }
    options.enable_sensitive_diagnostics = true;
    return fmd_run_manifest(&options, &error) != FMD_HTTP_ERROR || error.http_status != 403 ||
        strstr(error.message, "private signed resource") == NULL;
}

int main(int argc, char **argv)
{
    if (!fmd_test_load_ffmpeg()) {
        return 1;
    }
    if (argc != 6) {
        return 2;
    }
    struct fixture same = {
        .effective_url = "https://origin-a.test/redirect/master.m3u8",
        .playlist_url = "https://origin-a.test/redirect/media.m3u8",
        .segment_url = "https://origin-a.test/redirect/segment.ts", .file = argv[1]
    };
    struct fixture cross = {
        .effective_url = "https://origin-b.test/redirect/master.m3u8",
        .playlist_url = "https://origin-b.test/redirect/media.m3u8",
        .segment_url = "https://origin-b.test/redirect/segment.ts", .file = argv[1], .cross_origin = true
    };
    struct fixture replacement = same;
    replacement.replace_segment = true;
    if (test_manifest_origin(&same, argv[2]) != 0 || test_manifest_origin(&cross, argv[3]) != 0 ||
        test_manifest_origin(&replacement, argv[4]) != 0) {
        return 1;
    }
    return test_invalid_manifest(argv[5]) || test_manifest_diagnostics(argv[5]);
}
