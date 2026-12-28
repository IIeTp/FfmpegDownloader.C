#include "manifest.h"
#include "profile.h"

#include <stdlib.h>
#include <string.h>

void fmd_manifest_free_segments(struct fmd_segment *segments, size_t count)
{
    for (size_t index = 0; index < count; ++index) {
        free((void *)segments[index].request.url);
    }
    free(segments);
}

enum fmd_status fmd_manifest_add_input(struct fmd_manifest *manifest, struct fmd_segment *segments,
                                       size_t count, enum fmd_input_format format, size_t *input,
                                       struct fmd_error *error)
{
    if (manifest->input_count == SIZE_MAX / sizeof(*manifest->inputs)) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Too many manifest inputs");
    }
    struct fmd_input *inputs = realloc(manifest->inputs, (manifest->input_count + 1) * sizeof(*inputs));
    if (inputs == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate manifest inputs");
    }
    manifest->inputs = inputs;
    *input = manifest->input_count++;
    inputs[*input] = (struct fmd_input){ .segments = segments, .segment_count = count, .format = format };
    return FMD_OK;
}

enum fmd_status fmd_manifest_add_track(struct fmd_manifest *manifest, size_t input,
                                       enum fmd_media_type type, struct fmd_error *error)
{
    if (manifest->track_count == SIZE_MAX / sizeof(*manifest->tracks)) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Too many manifest tracks");
    }
    struct fmd_track *tracks = realloc(manifest->tracks, (manifest->track_count + 1) * sizeof(*tracks));
    if (tracks == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate manifest tracks");
    }
    manifest->tracks = tracks;
    tracks[manifest->track_count++] = (struct fmd_track){ .input_index = input, .type = type };
    return FMD_OK;
}

struct text_receiver {
    const struct fmd_manifest_options *options;
    char *data;
    char *effective_url;
    size_t length;
    size_t capacity;
    enum fmd_status failure;
    bool capture_url;
};

// fmd_receiver.is_cancelled shares the mutable write context.
// cppcheck-suppress constParameterCallback
static bool manifest_cancelled(void *opaque)
{
    const struct text_receiver *reader = opaque;
    return reader->options->is_cancelled != NULL &&
        reader->options->is_cancelled(reader->options->cancel_context);
}

static enum fmd_status record_effective_url(struct text_receiver *reader, const char *url)
{
    if (!fmd_valid_request(&(struct fmd_request){.url = url})) {
        return reader->failure = FMD_MANIFEST_ERROR;
    }
    size_t length = strlen(url) + 1;
    char *copy = malloc(length);
    if (copy == NULL) {
        return reader->failure = FMD_OUT_OF_MEMORY;
    }
    memcpy(copy, url, length);
    free(reader->effective_url);
    reader->effective_url = copy;
    return FMD_OK;
}

static enum fmd_status begin_manifest(void *opaque, const struct fmd_response *response)
{
    struct text_receiver *reader = opaque;
    if (reader->failure != FMD_OK || !reader->capture_url || response->effective_url == NULL) {
        return reader->failure;
    }
    return record_effective_url(reader, response->effective_url);
}

static enum fmd_status receive_text(void *opaque, const void *data, size_t length)
{
    struct text_receiver *reader = opaque;
    if (reader->failure != FMD_OK || length == 0) {
        return reader->failure;
    }
    if (manifest_cancelled(reader)) {
        return reader->failure = FMD_CANCELLED;
    }
    if (data == NULL || length >= SIZE_MAX - reader->length) {
        return reader->failure = FMD_OUT_OF_MEMORY;
    }
    size_t needed = reader->length + length + 1;
    if (needed > reader->capacity) {
        size_t capacity = reader->capacity == 0 ? 4096 : reader->capacity;
        while (capacity < needed) {
            capacity = capacity > SIZE_MAX / 2 ? needed : capacity * 2;
        }
        char *replacement = realloc(reader->data, capacity);
        if (replacement == NULL) {
            return reader->failure = FMD_OUT_OF_MEMORY;
        }
        reader->data = replacement;
        reader->capacity = capacity;
    }
    memcpy(reader->data + reader->length, data, length);
    reader->length += length;
    return FMD_OK;
}

enum fmd_status fmd_manifest_fetch(const struct fmd_manifest_options *options,
                                   const struct fmd_request *request, char **data, size_t *length,
                                   char **effective_url, struct fmd_error *error)
{
    FMD_SCOPE("manifest.fetch");
    if (!fmd_valid_request(request)) {
        return fmd_fail(error, FMD_MANIFEST_ERROR, "Invalid manifest resource request");
    }
    struct text_receiver reader = { .options = options, .capture_url = effective_url != NULL };
    if (manifest_cancelled(&reader)) {
        return fmd_fail(error, FMD_CANCELLED, "Cancelled");
    }
    struct fmd_receiver receiver = {
        .context = &reader, .begin = begin_manifest, .write = receive_text, .is_cancelled = manifest_cancelled
    };
    struct fmd_error transport_error = {0};
    struct fmd_request prepared = *request;
    prepared.http_options = options->http_options;
    struct fmd_header *owned = NULL;
    const struct fmd_http_metadata empty = {0};
    const struct fmd_http_metadata *http = fmd_same_origin(options->url, request->url) ? &options->http : &empty;
    if (!fmd_prepare_request(&prepared, http, &empty, &owned)) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not merge manifest HTTP request metadata");
    }
    enum fmd_status status = options->transport->fetch(options->transport->context, &prepared, &receiver,
                                                       &transport_error);
    free(owned);
    FMD_VALUES(reader.length, status);
    if (reader.failure != FMD_OK) {
        status = fmd_fail(error, reader.failure, "Could not receive manifest resource");
    } else if (status == FMD_OK && (reader.length == 0 ||
               (request->has_range && reader.length != request->range_length))) {
        status = fmd_fail(error, FMD_MANIFEST_ERROR, "Unexpected manifest resource length");
    } else if (status != FMD_OK) {
        transport_error.message[sizeof(transport_error.message) - 1] = '\0';
        if (error != NULL) {
            error->cause = transport_error.cause;
            error->http_status = transport_error.http_status;
            error->retry_after_ms = transport_error.retry_after_ms;
        }
        const char *message = options->enable_sensitive_diagnostics && transport_error.message[0] != '\0' ?
            transport_error.message : "Manifest transport failed";
        (void)fmd_fail(error, status, message);
    }
    if (status == FMD_OK && effective_url != NULL && reader.effective_url == NULL) {
        status = record_effective_url(&reader, request->url);
        if (status != FMD_OK) {
            (void)fmd_fail(error, status, "Could not retain manifest resource URL");
        }
    }
    if (status != FMD_OK) {
        free(reader.data);
        free(reader.effective_url);
        return status;
    }
    reader.data[reader.length] = '\0';
    *data = reader.data;
    *length = reader.length;
    if (effective_url != NULL) {
        *effective_url = reader.effective_url;
    }
    return FMD_OK;
}

// Match fmd_cancel_fn.
// cppcheck-suppress constParameterCallback
static bool job_stopped(void *opaque)
{
    const struct fmd_manifest_job *job = opaque;
    return atomic_load_explicit(&job->stop, memory_order_relaxed);
}

static void run_job(void *opaque)
{
    struct fmd_manifest_job *job = opaque;
    struct fmd_manifest_options options = *job->options;
    options.is_cancelled = job_stopped;
    options.cancel_context = job;
    job->status = job->run(job->context, &options, &job->error);
    fmd_lock(&job->mutex);
    job->done = true;
    fmd_notify_one(&job->changed);
    fmd_unlock(&job->mutex);
}

bool fmd_start_manifest_job(struct fmd_manifest_job *job)
{
    if (!fmd_sync_init(&job->mutex, &job->changed)) {
        return false;
    }
    atomic_init(&job->stop, false);
    job->call = (struct fmd_thread_call){run_job, job};
    if (!fmd_thread_start(&job->thread, &job->call)) {
        fmd_sync_destroy(&job->mutex, &job->changed);
        return false;
    }
    return true;
}

enum fmd_status fmd_finish_manifest_job(struct fmd_manifest_job *job, enum fmd_status primary,
                                        struct fmd_error *error)
{
    const struct fmd_manifest_options *options = job->options;
    while (primary == FMD_OK && options->is_cancelled != NULL) {
        fmd_lock(&job->mutex);
        if (!job->done) {
            FMD_MEASURE("wait.manifest", fmd_poll_wait(&job->changed, &job->mutex));
        }
        bool done = job->done;
        fmd_unlock(&job->mutex);
        if (done) {
            break;
        }
        if (options->is_cancelled(options->cancel_context)) {
            primary = fmd_fail(error, FMD_CANCELLED, "Cancelled");
        }
    }
    if (primary != FMD_OK) {
        atomic_store_explicit(&job->stop, true, memory_order_relaxed);
    }
    fmd_thread_join(job->thread);
    fmd_sync_destroy(&job->mutex, &job->changed);
    if (primary != FMD_OK) {
        return primary;
    }
    if (job->status != FMD_OK && error != NULL) {
        *error = job->error;
    }
    return job->status;
}

void fmd_manifest_free(struct fmd_manifest *manifest)
{
    for (size_t index = 0; index < manifest->input_count; ++index) {
        struct fmd_input *input = &manifest->inputs[index];
        fmd_manifest_free_segments((struct fmd_segment *)input->segments, input->segment_count);
    }
    free(manifest->inputs);
    free(manifest->tracks);
}

static void normalize_path(char *url, size_t origin, size_t length)
{
    size_t query = origin;
    while (query < length && url[query] != '?') {
        ++query;
    }
    size_t read = origin;
    size_t write = origin;
    while (read < query) {
        size_t end = read + 1;
        while (end < query && url[end] != '/') {
            ++end;
        }
        size_t count = end - read;
        bool parent = count == 3 && memcmp(url + read, "/..", 3) == 0;
        bool current = count == 2 && memcmp(url + read, "/.", 2) == 0;
        if (parent) {
            while (write > origin && url[write - 1] != '/') {
                --write;
            }
            if (write > origin) {
                --write;
            }
        }
        if (!parent && !current) {
            memmove(url + write, url + read, count);
            write += count;
        } else if (end == query) {
            url[write++] = '/';
        }
        read = end;
    }
    memmove(url + write, url + query, length - query + 1);
}

char *fmd_resolve_url(const char *base, const char *reference)
{
    if (base == NULL || reference == NULL) {
        return NULL;
    }
    size_t reference_length = strcspn(reference, "#");
    const char *base_authority = strstr(base, "://");
    if (base_authority == NULL) {
        return NULL;
    }
    size_t origin = (size_t)(base_authority + 3 - base) + strcspn(base_authority + 3, "/?#");
    size_t prefix;
    bool add_slash = false;
    if (reference[strcspn(reference, ":/?#")] == ':') {
        prefix = 0;
    } else if (strncmp(reference, "//", 2) == 0) {
        prefix = (size_t)(base_authority - base) + 1;
    } else if (reference[0] == '/') {
        prefix = origin;
    } else if (reference_length == 0) {
        prefix = strcspn(base, "#");
    } else {
        prefix = strcspn(base, "?#");
        if (reference[0] != '?') {
            while (prefix > origin && base[prefix - 1] != '/') {
                --prefix;
            }
            add_slash = prefix == origin;
        }
    }

    size_t separator = add_slash ? 1 : 0;
    if (reference_length >= SIZE_MAX - separator || prefix >= SIZE_MAX - separator - reference_length) {
        return NULL;
    }
    size_t length = prefix + separator + reference_length;
    char *url = malloc(length + 1);
    if (url == NULL) {
        return NULL;
    }
    memcpy(url, base, prefix);
    if (add_slash) {
        url[prefix] = '/';
    }
    memcpy(url + prefix + separator, reference, reference_length);
    url[length] = '\0';
    if (!fmd_valid_request(&(struct fmd_request){ .url = url })) {
        free(url);
        return NULL;
    }
    const char *authority = strstr(url, "://") + 3;
    size_t url_origin = (size_t)(authority - url) + strcspn(authority, "/?");
    normalize_path(url, url_origin, length);
    return url;
}

static void scope_segment_requests(struct fmd_manifest *manifest, const struct fmd_manifest_options *options)
{
    const struct fmd_http_metadata *http = &options->http;
    if (http->header_count == 0 && http->cookie_count == 0) {
        return;
    }
    for (size_t input = 0; input < manifest->input_count; ++input) {
        struct fmd_segment *segments = (struct fmd_segment *)manifest->inputs[input].segments;
        for (size_t segment = 0; segment < manifest->inputs[input].segment_count; ++segment) {
            struct fmd_request *request = &segments[segment].request;
            if (fmd_same_origin(options->url, request->url)) {
                request->headers = http->headers;
                request->header_count = http->header_count;
                request->cookies = http->cookies;
                request->cookie_count = http->cookie_count;
            }
        }
    }
}

enum fmd_status fmd_run_manifest(const struct fmd_manifest_options *options, struct fmd_error *error)
{
    if (error != NULL) {
        *error = (struct fmd_error){0};
    }
    enum fmd_status runtime = fmd_require_ffmpeg(error);
    if (runtime != FMD_OK) {
        return runtime;
    }
    if (options == NULL || options->transport == NULL || options->transport->fetch == NULL ||
        options->output_path == NULL || options->output_path[0] == '\0' ||
        (options->kind != FMD_HLS && options->kind != FMD_DASH) ||
        (options->dash_audio_count != 0 && options->dash_audio_ids == NULL) ||
        (options->dash_subtitle_count != 0 && options->dash_subtitle_ids == NULL) ||
        (options->hls_audio_count != 0 && options->hls_audio_renditions == NULL) ||
        (options->hls_subtitle_count != 0 && options->hls_subtitle_renditions == NULL) ||
        (options->subtitle_codec != NULL && options->subtitle_codec[0] == '\0') ||
        !fmd_valid_http_metadata(&options->http) || !fmd_valid_http_options(options->http_options) ||
        ((options->watch_runtime == NULL) != (options->unwatch_runtime == NULL)) ||
        (options->watch_runtime != NULL && options->runtime_settings == NULL) ||
        !fmd_valid_request(&(struct fmd_request){ .url = options->url })) {
        return fmd_fail(error, FMD_INVALID_ARGUMENT, "Invalid manifest options");
    }
    struct fmd_plan plan = {
        .output_path = options->output_path,
        .subtitle_codec = options->subtitle_codec,
        .container = options->container,
        .mux_options = options->mux_options,
        .mux_option_count = options->mux_option_count,
        .transport = options->transport,
        .http_options = options->http_options,
        .enable_sensitive_diagnostics = options->enable_sensitive_diagnostics,
        .parallelism = options->parallelism,
        .retry_policy = options->retry_policy,
        .runtime_settings = options->runtime_settings,
        .runtime_context = options->runtime_context,
        .watch_runtime = options->watch_runtime,
        .unwatch_runtime = options->unwatch_runtime,
        .progress = options->progress,
        .progress_context = options->progress_context,
        .is_cancelled = options->is_cancelled,
        .cancel_context = options->cancel_context
    };
    if (!fmd_valid_output(&plan)) {
        return fmd_fail(error, FMD_INVALID_ARGUMENT, "Invalid manifest output options");
    }

    struct fmd_manifest manifest = {0};
    enum fmd_status status;
    {
        FMD_SCOPE(options->kind == FMD_HLS ? "manifest.hls" : "manifest.dash");
        status = options->kind == FMD_HLS ?
            fmd_hls_build(&manifest, options->url, options, error) :
            fmd_dash_build(&manifest, options->url, options, error);
        FMD_VALUES(0, status);
    }
    if (status == FMD_OK) {
        scope_segment_requests(&manifest, options);
        plan.inputs = manifest.inputs;
        plan.input_count = manifest.input_count;
        plan.tracks = manifest.tracks;
        plan.track_count = manifest.track_count;
        FMD_MEASURE("run", status = fmd_run(&plan, NULL, error));
    }
    fmd_manifest_free(&manifest);
    return status;
}
