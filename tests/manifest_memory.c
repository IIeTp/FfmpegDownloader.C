/* Test transport for repeatable end-to-end measurements without filesystem reads in fetch(). */
#include "ffmpeg_downloader_manifest.h"
#include "platform.h"
#include "profile.h"
#include "test_ffmpeg.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <string.h>
#include <time.h>

struct resource {
    const char *name;
    unsigned char *data;
    size_t size;
};

struct library {
    struct resource *files;
    size_t count;
    bool full;
    unsigned delay_us;
    unsigned request_ms;
    unsigned source_mbps;
    size_t chunk_size;
    pthread_mutex_t lock;
    uint64_t first_ns, due_ns, busy_ns, bytes, chunks;
};

static int compare(const void *left, const void *right)
{
    const struct resource *a = left, *b = right;
    return strcmp(a->name, b->name);
}

static bool load(struct resource *file, const char *path)
{
    const char *slash = strrchr(path, '/');
    file->name = slash == NULL ? path : slash + 1;
    FILE *source = fopen(path, "rb");
    if (source == NULL)
        return false;
    off_t size = fseeko(source, 0, SEEK_END) == 0 ? ftello(source) : -1;
    bool ok = size > 0 && (uintmax_t)size <= SIZE_MAX && fseeko(source, 0, SEEK_SET) == 0;
    if (ok) {
        file->size = (size_t)size;
        file->data = malloc(file->size);
        ok = file->data && fread(file->data, 1, file->size, source) == file->size;
    }
    return fclose(source) == 0 && ok;
}

static bool sleep_ns(uint64_t ns)
{
    struct timespec delay = {.tv_sec = (time_t)(ns / 1000000000), .tv_nsec = (long)(ns % 1000000000)};
    while (nanosleep(&delay, &delay) != 0) {
        if (errno != EINTR)
            return false;
    }
    return true;
}

/* Model a single link for all fixture responses. Reserve only the next
 * chunk under the lock, so independent readers can queue while we sleep. */
static bool pace(struct library *library, size_t chunk)
{
    uint64_t cost = ((uint64_t)chunk * 1000 + library->source_mbps - 1) / library->source_mbps;
    pthread_mutex_lock(&library->lock);
    uint64_t start = fmd_clock_us() * 1000;
    if (start < library->due_ns)
        start = library->due_ns;
    uint64_t due = start + cost;
    if (!library->chunks)
        library->first_ns = start;
    library->due_ns = due;
    library->busy_ns += cost;
    library->bytes += chunk;
    ++library->chunks;
    pthread_mutex_unlock(&library->lock);

    uint64_t now = fmd_clock_us() * 1000;
    return now >= due || sleep_ns(due - now);
}

static enum fmd_status fetch(void *opaque, const struct fmd_request *request,
                             const struct fmd_receiver *receiver, struct fmd_error *error)
{
    struct library *library = opaque;
    const char *slash = strrchr(request->url, '/');
    struct resource key = {.name = slash ? slash + 1 : request->url};
    const struct resource *file = bsearch(&key, library->files, library->count, sizeof(*file), compare);
    uint64_t start = request->has_range ? request->range_offset : 0;
    if (!file || start >= file->size ||
        (request->has_range && request->range_length > file->size - start)) {
        error->code = FMD_HTTP_ERROR;
        snprintf(error->message, sizeof(error->message), "Missing fixture or invalid range for %.100s", key.name);
        return error->code;
    }
    bool partial = request->has_range || (request->probe_range && !library->full);
    uint64_t length = request->has_range && request->range_length ? request->range_length : file->size - start;
    struct fmd_response response = {
        .effective_url = request->url, .etag = "\"fixture\"", .http_status = partial ? 206 : 200,
        .identity_encoding = true, .has_range = partial, .range_start = start, .range_end = start + length - 1,
        .has_content_length = true, .content_length = length,
        .has_resource_length = true, .resource_length = file->size
    };
    if (library->request_ms && !sleep_ns((uint64_t)library->request_ms * 1000000))
        return FMD_SYSTEM_ERROR;
    if (receiver->is_cancelled(receiver->context))
        return FMD_CANCELLED;
    enum fmd_status status = receiver->begin(receiver->context, &response);
    while (status == FMD_OK && length) {
        size_t chunk = length > library->chunk_size ? library->chunk_size : (size_t)length;
        if ((library->delay_us && !sleep_ns((uint64_t)library->delay_us * 1000)) ||
            (library->source_mbps && !pace(library, chunk)))
            return FMD_SYSTEM_ERROR;
        if (receiver->is_cancelled(receiver->context))
            return FMD_CANCELLED;
        status = receiver->write(receiver->context, file->data + start, chunk);
        start += chunk;
        length -= chunk;
    }
    return status;
}

static void progress(void *context, const struct fmd_progress *event)
{
    (void)context;
    (void)event;
}

static int run(const struct fmd_manifest_options *options, const struct library *library)
{
    fmd_test_load_ffmpeg();
    fmd_profile_start();
    FMD_SCOPE("benchmark");
    struct fmd_error error = {};
    uint64_t start = fmd_clock_us();
    clock_t cpu = clock();
    enum fmd_status result = fmd_run_manifest(options, &error);
    cpu = clock() - cpu;
    uint64_t wall = fmd_clock_us() - start;
    FMD_VALUES(0, result);
    if (result != FMD_OK) {
        fprintf(stderr, "%d: %s\n", result, error.message);
        return 1;
    }
    printf("%.3f %.3f", wall / 1000.0, cpu * 1000.0 / CLOCKS_PER_SEC);
    if (library->source_mbps) {
        uint64_t end = (start + wall) * 1000;
        if (!library->chunks || library->first_ns < start * 1000 || library->due_ns > end)
            return 1;
        printf(" %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64,
               library->bytes, library->chunks, library->busy_ns,
               library->due_ns - library->first_ns - library->busy_ns,
               library->first_ns - start * 1000, end - library->due_ns);
    }
    putchar('\n');
    return 0;
}

static bool number(const char *text, unsigned *out)
{
    char *end;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    if (errno || *text < '0' || *text > '9' || *end || value > UINT_MAX)
        return false;
    *out = (unsigned)value;
    return true;
}

int main(int argc, char **argv)
{
    if (argc < 6) {
        fputs("manifest-memory OUTPUT hls-fmp4|dash|hls WORKERS CONTAINER "
              "[--progress] [--full] [--delay-us=N] [--source-MBps=N] [--request-ms=N] "
              "[--source-chunk-kib=N] [--mux-option=NAME=VALUE] FILES...\n", stderr);
        return 2;
    }
    bool dash = !strcmp(argv[2], "dash");
    bool ts = !strcmp(argv[2], "hls");
    char *end;
    unsigned long workers = strtoul(argv[3], &end, 10);
    if ((!ts && !dash && strcmp(argv[2], "hls-fmp4")) || *end || !workers || workers > 1024)
        return 2;
    struct library library = {.chunk_size = 16384};
    struct fmd_transport transport = {.context = &library, .fetch = fetch};
    struct fmd_manifest_options options = {
        .output_path = argv[1], .kind = dash ? FMD_DASH : FMD_HLS, .parallelism = workers,
        .url = dash ? "https://fixture.invalid/stream.mpd" :
               ts ? "https://fixture.invalid/playlist.m3u8" : "https://fixture.invalid/master.m3u8",
        .container = argv[4], .dash_video_id = dash ? "0" : NULL, .dash_audio_id = dash ? "1" : NULL,
        .transport = &transport
    };
    struct fmd_header mux_option;
    int index = 5;
    for (; index < argc && !strncmp(argv[index], "--", 2); ++index) {
        if (!strcmp(argv[index], "--progress"))
            options.progress = progress;
        else if (!strcmp(argv[index], "--full"))
            library.full = true;
        else if (!strncmp(argv[index], "--mux-option=", 13)) {
            char *name = argv[index] + 13;
            char *separator = strchr(name, '=');
            if (separator == NULL || separator == name || options.mux_option_count)
                return 2;
            *separator = '\0';
            mux_option = (struct fmd_header){.name = name, .value = separator + 1};
            options.mux_options = &mux_option;
            options.mux_option_count = 1;
        } else if (!strncmp(argv[index], "--delay-us=", 11)) {
            if (!number(argv[index] + 11, &library.delay_us) || library.delay_us >= 1000000)
                return 2;
        } else if (!strncmp(argv[index], "--source-MBps=", 14)) {
            if (!number(argv[index] + 14, &library.source_mbps))
                return 2;
        } else if (!strncmp(argv[index], "--request-ms=", 13)) {
            if (!number(argv[index] + 13, &library.request_ms))
                return 2;
        } else if (!strncmp(argv[index], "--source-chunk-kib=", 19)) {
            unsigned kib;
            if (!number(argv[index] + 19, &kib) || !kib || (uint64_t)kib * 1024 > SIZE_MAX)
                return 2;
            library.chunk_size = (size_t)kib * 1024;
        } else
            return 2;
    }
    library.count = (size_t)(argc - index);
    if (!library.count || !(library.files = calloc(library.count, sizeof(*library.files))))
        return 2;
    int result = 2;
    for (size_t i = 0; i < library.count; ++i) {
        if (!load(&library.files[i], argv[index + i])) {
            fprintf(stderr, "Unable to read %s\n", argv[index + i]);
            goto done;
        }
    }
    qsort(library.files, library.count, sizeof(*library.files), compare);
    for (size_t i = 1; i < library.count; ++i) {
        if (!compare(&library.files[i - 1], &library.files[i]))
            goto done;
    }
    if (pthread_mutex_init(&library.lock, NULL) != 0)
        goto done;
    result = run(&options, &library);
    pthread_mutex_destroy(&library.lock);
done:
    for (size_t i = 0; i < library.count; ++i)
        free(library.files[i].data);
    free(library.files);
    return result;
}
