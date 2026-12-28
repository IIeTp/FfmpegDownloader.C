#include "fmd_internal.h"
#include "test_ffmpeg.h"

#include <string.h>

enum { max_test_segments = 44 };

struct scheduler_fixture {
    struct fmd_session session;
    struct fmd_input_data inputs[3];
    struct fmd_ready_segment ready[3][max_test_segments];
    struct fmd_plan plan;
    struct fmd_transport transport;
    char requests[max_test_segments + 4];
    size_t count;
    bool hold_long_request;
    bool long_started;
    char projected_choice;
    bool hold_startup_payload;
    bool startup_polled;
    bool release_startup_payload;
    bool hold_progress_payload;
    bool observed_partial_progress;
    struct fmd_input_progress progress_inputs[3];
    atomic_size_t runtime_parallelism;
    fmd_runtime_notification notify;
    void *session_context;
};

static enum fmd_status fetch_marker(void *opaque, const struct fmd_request *request,
                                    const struct fmd_receiver *receiver, struct fmd_error *error)
{
    struct scheduler_fixture *fixture = opaque;
    struct fmd_session *session = &fixture->session;
    char marker = request->url[strlen(request->url) - 1];

    fmd_lock(&session->mutex);
    if (fixture->count == sizeof(fixture->requests) - 1) {
        fmd_unlock(&session->mutex);
        return fmd_fail(error, FMD_HTTP_ERROR, "Unexpected additional request");
    }
    fixture->requests[fixture->count++] = marker;
    fmd_signal(&session->changed);
    if (fixture->hold_long_request) {
        if (marker == 'L') {
            fixture->long_started = true;
            fmd_signal(&session->changed);
            while (fixture->projected_choice == '\0' && !receiver->is_cancelled(receiver->context)) {
                fmd_wait(&session->changed, &session->mutex);
            }
        } else if (marker == 'S') {
            while (!fixture->long_started && !receiver->is_cancelled(receiver->context)) {
                fmd_wait(&session->changed, &session->mutex);
            }
        } else if (fixture->projected_choice == '\0') {
            fixture->projected_choice = marker;
            fmd_signal(&session->changed);
        }
    }
    fmd_unlock(&session->mutex);
    if (fixture->hold_startup_payload && marker == 'a') {
        fmd_lock(&session->mutex);
        while (!fixture->startup_polled && !receiver->is_cancelled(receiver->context)) {
            fmd_wait(&session->changed, &session->mutex);
        }
        fmd_unlock(&session->mutex);
        if (receiver->is_cancelled(receiver->context)) {
            return FMD_CANCELLED;
        }
        const struct fmd_response response = {
            .effective_url = request->url, .etag = "\"fixture\"", .http_status = 206,
            .has_range = true, .has_resource_length = true, .resource_length = 1, .identity_encoding = true
        };
        enum fmd_status status = receiver->begin(receiver->context, &response);
        if (status != FMD_OK) {
            return status;
        }
        fmd_lock(&session->mutex);
        while (!fixture->release_startup_payload && !receiver->is_cancelled(receiver->context)) {
            fmd_wait(&session->changed, &session->mutex);
        }
        fmd_unlock(&session->mutex);
    }
    if (fixture->hold_progress_payload && marker == 'a') {
        uint64_t start = fmd_clock_us();
        fmd_lock(&session->mutex);
        while (fmd_clock_us() - start < 260000 && !receiver->is_cancelled(receiver->context)) {
            fmd_wait_ms(&session->changed, &session->mutex, 260);
        }
        fmd_unlock(&session->mutex);
        enum fmd_status status = receiver->write(receiver->context, &marker, sizeof(marker));
        if (status != FMD_OK) {
            return status;
        }
        fmd_lock(&session->mutex);
        while (!fixture->observed_partial_progress && !receiver->is_cancelled(receiver->context)) {
            fmd_wait(&session->changed, &session->mutex);
        }
        fmd_unlock(&session->mutex);
        return FMD_OK;
    }
    enum fmd_status status = receiver->write(receiver->context, &marker, sizeof(marker));
    static const char padding[4096] = {0};
    uint64_t remaining = request->expected_length;
    while (status == FMD_OK && remaining > 1) {
        size_t chunk = remaining - 1 < sizeof(padding) ? (size_t)(remaining - 1) : sizeof(padding);
        status = receiver->write(receiver->context, padding, chunk);
        remaining -= chunk;
    }
    return status;
}

static bool initialize_inputs(struct scheduler_fixture *fixture, const struct fmd_input *inputs,
                              size_t count, size_t parallelism)
{
    fixture->transport = (struct fmd_transport){.context = fixture, .fetch = fetch_marker};
    fixture->plan = (struct fmd_plan){
        .inputs = inputs, .input_count = count, .parallelism = parallelism, .transport = &fixture->transport
    };
    struct fmd_session *session = &fixture->session;
    session->plan = &fixture->plan;
    session->inputs = fixture->inputs;
    session->has_timeline = true;
    atomic_init(&session->stopped, false);
    atomic_init(&session->bandwidth, 0);
    atomic_init(&fixture->runtime_parallelism, 1);

    for (size_t input = 0; input < count; ++input) {
        fixture->inputs[input].segments = fixture->ready[input];
        fixture->inputs[input].demand = SIZE_MAX;
        fixture->inputs[input].av = true;
        atomic_init(&fixture->inputs[input].retained_bytes, 0);
        fmd_prepare_input_timing(&fixture->inputs[input], &inputs[input], &session->has_timeline);
        session->work_count += inputs[input].segment_count;
    }
    session->remaining_to_assign = session->work_count;
    if (!fmd_sync_init(&session->mutex, &session->changed)) {
        fputs("Could not initialize scheduler test synchronization\n", stderr);
        return false;
    }
    return true;
}

static bool initialize(struct scheduler_fixture *fixture, const struct fmd_input *inputs,
                       size_t parallelism)
{
    return initialize_inputs(fixture, inputs, 2, parallelism);
}

static bool read_marker(struct fmd_session *session, size_t input, size_t ordinal, char expected)
{
    struct fmd_block *block = NULL;
    if (fmd_take_segment(session, input, ordinal, true, &block) != 1) {
        fprintf(stderr, "Could not take scheduler test segment %c\n", expected);
        return false;
    }
    uint64_t size = session->plan->inputs[input].segments[ordinal].request.expected_length;
    uint64_t received = 0;
    for (const struct fmd_block *part = block; part != NULL; part = part->next) {
        received += part->length;
    }
    bool valid = block != NULL && block->length != 0 && block->data[0] == (unsigned char)expected &&
        received == (size == 0 ? 1 : size);
    fmd_release_blocks(block);
    if (!valid) {
        fprintf(stderr, "Scheduler test segment %c has unexpected payload\n", expected);
    }
    return valid;
}

static bool consume_marker(struct fmd_session *session, size_t input, size_t ordinal, char expected)
{
    if (!read_marker(session, input, ordinal, expected)) {
        return false;
    }
    fmd_segment_consumed(session, input, ordinal);
    return true;
}

static bool finish(struct scheduler_fixture *fixture, enum fmd_status status, struct fmd_error *error)
{
    status = fmd_finish_downloads(&fixture->session, status, error);
    fmd_sync_destroy(&fixture->session.mutex, &fixture->session.changed);
    for (size_t input = 0; input < fixture->plan.input_count; ++input) {
        for (size_t ordinal = 0; ordinal < fixture->plan.inputs[input].segment_count; ++ordinal) {
            fmd_release_blocks(fixture->ready[input][ordinal].published.head);
        }
    }
    if (status != FMD_OK) {
        fprintf(stderr, "Scheduler test failed (%d): %s\n", (int)status, error->message);
    }
    return status == FMD_OK;
}

static bool demand_precedes_initialization_and_window(bool subtitles)
{
    const struct fmd_segment first[] = {
        {.request = {.url = "http://fixture/A"}, .initialization = true},
        {.request = {.url = "http://fixture/a"}, .duration_us = 5000}
    };
    const struct fmd_segment second[] = {
        {.request = {.url = "http://fixture/B"}, .initialization = true},
        {.request = {.url = "http://fixture/1"}, .duration_us = 5000, .segment_id = 40, .has_segment_id = true},
        {.request = {.url = "http://fixture/2"}, .duration_us = 5000, .segment_id = 10, .has_segment_id = true},
        {.request = {.url = "http://fixture/3"}, .duration_us = 5000, .segment_id = 20, .has_segment_id = true}
    };
    const struct fmd_input inputs[] = {
        {.segments = first, .segment_count = 2},
        {.segments = second, .segment_count = 4, .format = subtitles ? FMD_INPUT_WEBVTT : FMD_INPUT_AUTO}
    };
    struct scheduler_fixture fixture = {0};
    if (!initialize(&fixture, inputs, 1)) {
        return false;
    }

    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    struct fmd_block *unexpected = NULL;
    enum fmd_status status;
    size_t requested = subtitles ? 1 : 3;
    if (fmd_take_segment(session, 1, requested, false, &unexpected) != 0 || unexpected != NULL ||
        session->inputs[1].demand != 3) {
        fmd_release_blocks(unexpected);
        status = fmd_fail(&error, FMD_MEDIA_ERROR, "Far request should wait before the worker starts");
    } else {
        status = fmd_start_downloads(session, &error);
    }

    // Keep the earlier media unconsumed until the third media request fills above the two-slot window.
    if (status == FMD_OK) {
        if (read_marker(session, 1, 3, '3') &&
            consume_marker(session, 1, 0, 'B') && consume_marker(session, 1, 1, '1') &&
            consume_marker(session, 1, 2, '2')) {
            fmd_segment_consumed(session, 1, 3);
        } else {
            status = FMD_MEDIA_ERROR;
        }
    }
    if (status == FMD_OK && (!consume_marker(session, 0, 0, 'A') || !consume_marker(session, 0, 1, 'a'))) {
        status = FMD_MEDIA_ERROR;
    }
    if (!finish(&fixture, status, &error)) {
        return false;
    }
    if (strcmp(fixture.requests, "B123Aa") != 0) {
        fprintf(stderr, "Far demand order was '%s'; expected 'B123Aa'\n", fixture.requests);
        return false;
    }
    return true;
}

/* The reader requests the tail to schedule all cues but still consumes
 * the first segment before the last request can finish. */
static enum fmd_status fetch_subtitle(void *opaque, const struct fmd_request *request,
                                       const struct fmd_receiver *receiver, struct fmd_error *error)
{
    struct scheduler_fixture *fixture = opaque;
    struct fmd_session *session = &fixture->session;
    const struct fmd_input_data *input = session->inputs;
    fmd_lock(&session->mutex);
    uint64_t start = fmd_clock_us();
    while (request->segment_index == 0 ? input->demand != 1 : input->consumed_prefix == 0) {
        if (fmd_session_cancelled(session) || fmd_clock_us() - start >= 2000000) {
            fmd_unlock(&session->mutex);
            return fmd_fail(error, FMD_MEDIA_ERROR, "Subtitle demand or consumption stalled");
        }
        fmd_poll_wait(&session->changed, &session->mutex);
    }
    fmd_unlock(&session->mutex);
    return fetch_marker(opaque, request, receiver, error);
}

static bool notifies_subtitle_reader(void)
{
    const struct fmd_segment media[] = {
        {.request = {.url = "http://fixture/a"}, .duration_us = 100000},
        {.request = {.url = "http://fixture/b"}, .duration_us = 100000}
    };
    const struct fmd_input input = {.segments = media, .segment_count = 2, .format = FMD_INPUT_WEBVTT};
    struct scheduler_fixture fixture = {0};
    if (!initialize_inputs(&fixture, &input, 1, 1)) {
        return false;
    }
    fixture.transport.fetch = fetch_subtitle;
    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(session, &error);
    if (status == FMD_OK && (!consume_marker(session, 0, 0, 'a') || !consume_marker(session, 0, 1, 'b'))) {
        fputs("WebVTT tail demand prevented ordered cue delivery\n", stderr);
        status = FMD_MEDIA_ERROR;
    }
    return finish(&fixture, status, &error);
}

static bool balance_counts_assigned_media(bool overlap)
{
    const struct fmd_segment first[] = {
        {.request = {.url = "http://fixture/L"}, .start_ticks = 2, .duration_ticks = 10},
        {.request = {.url = "http://fixture/l"}, .start_ticks = overlap ? 6 : 12, .duration_ticks = 10}
    };
    const struct fmd_segment second[] = {
        {.request = {.url = "http://fixture/S"}, .duration_ticks = 4},
        {.request = {.url = "http://fixture/s"}, .start_ticks = 4, .duration_ticks = 4}
    };
    const struct fmd_input inputs[] = {
        {.segments = first, .segment_count = 2, .timescale = 1000, .presentation_time_offset = 2},
        {.segments = second, .segment_count = 2, .timescale = 1000}
    };
    struct scheduler_fixture fixture = {.hold_long_request = true};
    if (!initialize(&fixture, inputs, 2)) {
        return false;
    }

    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(session, &error);
    if (status == FMD_OK &&
        (!consume_marker(session, 1, 0, 'S') || !consume_marker(session, 0, 0, 'L') ||
         !consume_marker(session, 0, 1, 'l') || !consume_marker(session, 1, 1, 's'))) {
        status = FMD_MEDIA_ERROR;
    }
    if (!finish(&fixture, status, &error)) {
        return false;
    }
    // S consumed a slot while L was still in fetch. A valid timeline compares
    // assigned endpoints (4 ms and 10 ms). An overlap falls back to actual completions (1 and 0).
    char expected = overlap ? 'l' : 's';
    if (fixture.projected_choice != expected) {
        fprintf(stderr, "Timeline %s overlap chose '%c' instead of '%c'\n",
                overlap ? "with" : "without", fixture.projected_choice, expected);
        return false;
    }
    return true;
}

static bool fallback_counts_completions(void)
{
    const struct fmd_segment first[] = {
        {.request = {.url = "http://fixture/L"}},
        {.request = {.url = "http://fixture/l"}}
    };
    const struct fmd_segment second[] = {
        {.request = {.url = "http://fixture/S"}}, {.request = {.url = "http://fixture/s"}},
        {.request = {.url = "http://fixture/2"}}, {.request = {.url = "http://fixture/3"}},
        {.request = {.url = "http://fixture/4"}}, {.request = {.url = "http://fixture/5"}},
        {.request = {.url = "http://fixture/6"}}, {.request = {.url = "http://fixture/7"}}
    };
    const struct fmd_input inputs[] = {
        {.segments = first, .segment_count = 2}, {.segments = second, .segment_count = 8}
    };
    struct scheduler_fixture fixture = {.hold_long_request = true};
    if (!initialize(&fixture, inputs, 2)) {
        return false;
    }
    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(session, &error);
    if (status == FMD_OK && (!consume_marker(session, 1, 0, 'S') ||
        !consume_marker(session, 0, 0, 'L') || !consume_marker(session, 0, 1, 'l') ||
        !consume_marker(session, 1, 1, 's'))) {
        status = FMD_MEDIA_ERROR;
    }
    for (size_t i = 2; i < 8 && status == FMD_OK; ++i) {
        if (!consume_marker(session, 1, i, (char)('0' + i))) {
            status = FMD_MEDIA_ERROR;
        }
    }
    if (!finish(&fixture, status, &error) || fixture.projected_choice != 'l') {
        fprintf(stderr, "Completed-work fallback chose '%c' instead of 'l'\n", fixture.projected_choice);
        return false;
    }
    return true;
}

static bool tie_breaks_demand_by_playlist_order(void)
{
    const struct fmd_segment first[] = {
        {.request = {.url = "http://fixture/a"}}, {.request = {.url = "http://fixture/b"}},
        {.request = {.url = "http://fixture/c"}}
    };
    const struct fmd_segment second[] = {
        {.request = {.url = "http://fixture/d"}}, {.request = {.url = "http://fixture/e"}}
    };
    const struct fmd_input inputs[] = {
        {.segments = first, .segment_count = 3}, {.segments = second, .segment_count = 2}
    };
    struct scheduler_fixture fixture = {0};
    if (!initialize(&fixture, inputs, 1)) {
        return false;
    }
    struct fmd_session *session = &fixture.session;
    session->has_timeline = false;
    session->inputs[0].assigned = 2;
    session->inputs[0].completed = 2;
    session->completed = 2;
    session->remaining_to_assign -= 2;
    session->outstanding_media = 2;
    struct fmd_block *unused = NULL;
    struct fmd_error error = {0};
    enum fmd_status status = FMD_MEDIA_ERROR;
    if (fmd_take_segment(session, 0, 2, false, &unused) == 0 &&
        fmd_take_segment(session, 1, 1, false, &unused) == 0) {
        status = fmd_start_downloads(session, &error);
    }
    if (status == FMD_OK) {
        fmd_lock(&session->mutex);
        while (fixture.count < 3 && !fmd_session_cancelled(session)) {
            fmd_wait(&session->changed, &session->mutex);
        }
        fmd_unlock(&session->mutex);
        if (!consume_marker(session, 1, 0, 'd') || !consume_marker(session, 1, 1, 'e') ||
            !read_marker(session, 0, 2, 'c')) {
            status = FMD_MEDIA_ERROR;
        }
    }
    if (!finish(&fixture, status, &error) || strcmp(fixture.requests, "dec") != 0) {
        fprintf(stderr, "Concurrent demands selected '%s' instead of 'dec'\n", fixture.requests);
        return false;
    }
    return true;
}

// Match fmd_runtime_fn.
// cppcheck-suppress constParameterCallback
static struct fmd_runtime_settings runtime_snapshot(void *opaque)
{
    const struct scheduler_fixture *fixture = opaque;
    size_t slots = atomic_load_explicit(&fixture->runtime_parallelism, memory_order_relaxed);
    return (struct fmd_runtime_settings){
        .generation = slots, .parallelism = slots, .override_bandwidth = true, .bandwidth_bytes_per_second = 1024
    };
}

static enum fmd_status watch_runtime(void *context, fmd_runtime_notification notify, void *session)
{
    struct scheduler_fixture *fixture = context;
    fixture->notify = notify;
    fixture->session_context = session;
    return FMD_OK;
}

static void unwatch_runtime(void *context, void *session)
{
    (void)session;
    struct scheduler_fixture *fixture = context;
    fixture->notify = NULL;
}

static bool uses_runtime_overrides(bool override_parallelism)
{
    const struct fmd_segment first[] = {
        {.request = {.url = "http://fixture/L"}}, {.request = {.url = "http://fixture/l"}}
    };
    const struct fmd_segment second[] = {
        {.request = {.url = "http://fixture/S"}}, {.request = {.url = "http://fixture/s"}}
    };
    const struct fmd_input inputs[] = {
        {.segments = first, .segment_count = 2}, {.segments = second, .segment_count = 2}
    };
    struct scheduler_fixture fixture = {.hold_long_request = true};
    if (!initialize(&fixture, inputs, 1)) {
        return false;
    }
    struct fmd_session *session = &fixture.session;
    session->has_timeline = false;
    fixture.plan.runtime_settings = runtime_snapshot;
    fixture.plan.runtime_context = &fixture;
    fixture.plan.watch_runtime = watch_runtime;
    fixture.plan.unwatch_runtime = unwatch_runtime;
    const struct fmd_runtime_settings override = {
        .parallelism = override_parallelism ? 2 : 0, .override_bandwidth = !override_parallelism
    };
    fixture.plan.runtime_override = &override;
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(session, &error);
    if (status == FMD_OK) {
        fmd_lock(&session->mutex);
        while (!fixture.long_started && !fmd_session_cancelled(session)) {
            fmd_wait(&session->changed, &session->mutex);
        }
        uint64_t cap = atomic_load_explicit(&session->bandwidth, memory_order_relaxed);
        if (!override_parallelism) {
            atomic_store_explicit(&fixture.runtime_parallelism, 2, memory_order_relaxed);
        }
        fmd_unlock(&session->mutex);
        if (!override_parallelism) {
            fixture.notify(fixture.session_context);
        }
        if (cap != (override_parallelism ? 1024u : 0u)) {
            status = fmd_fail(&error, FMD_RUNTIME_ERROR, "Incorrect runtime bandwidth precedence");
        } else if (!consume_marker(session, 1, 0, 'S') || !consume_marker(session, 0, 0, 'L') ||
            !consume_marker(session, 0, 1, 'l') || !consume_marker(session, 1, 1, 's')) {
            status = FMD_MEDIA_ERROR;
        }
    }
    return finish(&fixture, status, &error) && fixture.notify == NULL;
}

static bool uses_absolute_timeline(void)
{
    const struct fmd_segment first = {.request = {.url = "http://fixture/L"}, .start_ticks = 10000, .duration_ticks = 10};
    const struct fmd_segment second = {.request = {.url = "http://fixture/S"}, .duration_ticks = 10};
    const struct fmd_input inputs[] = {
        {.segments = &first, .segment_count = 1, .timescale = 1000},
        {.segments = &second, .segment_count = 1, .timescale = 1000}
    };
    struct scheduler_fixture fixture = {0};
    if (!initialize(&fixture, inputs, 1)) {
        return false;
    }
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(&fixture.session, &error);
    if (status == FMD_OK) {
        fmd_lock(&fixture.session.mutex);
        while (fixture.count == 0 && !fmd_session_cancelled(&fixture.session)) {
            fmd_wait(&fixture.session.changed, &fixture.session.mutex);
        }
        bool first_eligible = fixture.requests[0] == 'S';
        fmd_unlock(&fixture.session.mutex);
        if (!first_eligible || !consume_marker(&fixture.session, 1, 0, 'S') ||
            !consume_marker(&fixture.session, 0, 0, 'L')) {
            status = FMD_MEDIA_ERROR;
        }
    }
    return finish(&fixture, status, &error);
}

static bool startup_cancel(void *context)
{
    struct scheduler_fixture *fixture = context;
    struct fmd_session *session = &fixture->session;
    fmd_lock(&session->mutex);
    fixture->startup_polled = true;
    fmd_signal(&session->changed);
    fmd_unlock(&session->mutex);
    return false;
}

static bool initialize_fmp4(struct scheduler_fixture *fixture, size_t count, size_t slots)
{
    static const struct fmd_segment first[] = {
        {.request = {.url = "http://fixture/A"}, .initialization = true},
        {.request = {.url = "http://fixture/a"}, .duration_us = 10000}
    };
    static const struct fmd_segment second[] = {
        {.request = {.url = "http://fixture/B"}, .initialization = true},
        {.request = {.url = "http://fixture/b"}, .duration_us = 10000}
    };
    static const struct fmd_input inputs[] = {
        {.segments = first, .segment_count = 2, .format = FMD_INPUT_FMP4},
        {.segments = second, .segment_count = 2, .format = FMD_INPUT_FMP4}
    };
    if (!initialize_inputs(fixture, inputs, count, slots)) {
        return false;
    }
    fixture->inputs[0].video = true;
    return true;
}

static bool waits_for_first_media_headers(void)
{
    struct scheduler_fixture fixture = {.hold_startup_payload = true};
    if (!initialize_fmp4(&fixture, 2, 1)) {
        return false;
    }
    struct fmd_session *session = &fixture.session;
    const struct fmd_retry_policy no_reconnect = {0};
    fixture.plan.retry_policy = &no_reconnect;
    fixture.plan.is_cancelled = startup_cancel;
    fixture.plan.cancel_context = &fixture;
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(session, &error);
    if (status == FMD_OK) {
        status = fmd_wait_for_mux_media(session, &error);
    }
    if (status == FMD_OK) {
        fmd_lock(&session->mutex);
        bool expected = fixture.startup_polled && strcmp(fixture.requests, "ABa") == 0 && !fixture.ready[0][1].ready;
        fixture.release_startup_payload = true;
        fmd_signal(&session->changed);
        fmd_unlock(&session->mutex);
        if (!expected || !consume_marker(session, 0, 0, 'A') || !consume_marker(session, 0, 1, 'a') ||
            !consume_marker(session, 1, 0, 'B') || !consume_marker(session, 1, 1, 'b')) {
            status = fmd_fail(&error, FMD_MEDIA_ERROR, "Mux startup must wait for media headers and permit an open body");
        }
    }
    return finish(&fixture, status, &error);
}

static void observe_partial_progress(void *opaque, const struct fmd_progress *progress)
{
    struct scheduler_fixture *fixture = opaque;
    if (progress->stage == FMD_DOWNLOADING && progress->input_index == SIZE_MAX &&
        progress->bytes_downloaded == 1 && progress->completed_segments == 0 &&
        progress->has_total_bytes && progress->total_bytes == 2 && progress->has_percent && progress->percent == 50.0 &&
        progress->has_average_speed && progress->average_bytes_per_second > 0.0 &&
        progress->has_instant_speed && progress->instant_bytes_per_second > 0.0) {
        fmd_lock(&fixture->session.mutex);
        fixture->observed_partial_progress = true;
        fmd_signal(&fixture->session.changed);
        fmd_unlock(&fixture->session.mutex);
    }
}

static bool reports_progress_before_transfer_completes(void)
{
    const struct fmd_segment first = {.request = {.url = "http://fixture/a", .expected_length = 1}};
    const struct fmd_segment second = {.request = {.url = "http://fixture/b", .expected_length = 1}};
    const struct fmd_input inputs[] = {
        {.segments = &first, .segment_count = 1}, {.segments = &second, .segment_count = 1}
    };
    struct scheduler_fixture fixture = {.hold_progress_payload = true};
    if (!initialize(&fixture, inputs, 1)) {
        return false;
    }
    struct fmd_session *session = &fixture.session;
    fixture.plan.progress = observe_partial_progress;
    fixture.plan.progress_context = &fixture;
    session->progress_inputs = fixture.progress_inputs;
    session->progress_expected_bytes = 2;
    session->progress_started_us = fmd_clock_us();
    session->progress_reported_us = session->progress_started_us;
    struct fmd_error error = {0};
    fmd_report_stage(session, FMD_STARTING);
    enum fmd_status status = fmd_start_downloads(session, &error);
    if (status == FMD_OK && (!consume_marker(session, 0, 0, 'a') || !consume_marker(session, 1, 0, 'b'))) {
        status = fmd_fail(&error, FMD_MEDIA_ERROR, "Could not read the progress test segments");
    }
    return finish(&fixture, status, &error) && fixture.observed_partial_progress;
}

static void record_progress(void *opaque, const struct fmd_progress *progress)
{
    *(struct fmd_progress *)opaque = *progress;
}

/* The caller holds session->mutex and keeps the consumer idle. */
static void wait_for_completions(struct fmd_session *session, size_t target)
{
    uint64_t start = fmd_clock_us();
    while ((session->completed < target || session->active_count != 0) &&
           !fmd_session_cancelled(session) && fmd_clock_us() - start < 2000000) {
        fmd_poll_wait(&session->changed, &session->mutex);
    }
}

static void observe_fmp4_dispatch(void *opaque, const struct fmd_progress *progress)
{
    size_t *next = opaque;
    if (progress->dispatched) {
        size_t ordinal = *next;
        size_t count = progress->input_count;
        *next = ordinal < 2 * count && progress->input_index == ordinal % count &&
            progress->segment_index == ordinal / count ? ordinal + 1 : SIZE_MAX;
    }
}

static bool startup_queue(size_t count, size_t slots, bool live, size_t first_ordinal)
{
    struct scheduler_fixture fixture = {0};
    if (!initialize_fmp4(&fixture, count, slots)) {
        return false;
    }
    /* Dispatch events must still list all maps before media requests. */
    size_t dispatched = 0;
    fixture.plan.progress = observe_fmp4_dispatch;
    fixture.plan.progress_context = &dispatched;
    fixture.session.progress_inputs = fixture.progress_inputs;
    if (live) {
        fixture.plan.runtime_settings = runtime_snapshot;
        fixture.plan.runtime_context = &fixture;
        atomic_store_explicit(&fixture.runtime_parallelism, slots, memory_order_relaxed);
    }
    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(session, &error);
    if (status == FMD_OK) {
        fmd_lock(&session->mutex);
        wait_for_completions(session, 2 * count);
        /* Workers can reach the transport in any order after dequeueing. */
        bool valid = session->completed == 2 * count && session->work_read == 2 * count &&
            session->assigned_work[0].input == 0 && session->assigned_work[0].ordinal == first_ordinal;
        fmd_unlock(&session->mutex);
        if (!valid || !consume_marker(session, 0, 0, 'A') || !consume_marker(session, 0, 1, 'a') ||
            (count == 2 && (!consume_marker(session, 1, 0, 'B') || !consume_marker(session, 1, 1, 'b')))) {
            status = fmd_fail(&error, FMD_MEDIA_ERROR, "Unexpected fMP4 startup queue or payload");
        }
    }
    return finish(&fixture, status, &error) && dispatched == 2 * count;
}

static bool overlaps_leading_request(void)
{
    const struct fmd_segment media[] = {
        {.request = {.url = "http://fixture/L"}, .duration_us = 100000},
        {.request = {.url = "http://fixture/M"}, .duration_us = 100000}
    };
    const struct fmd_input input = {.segments = media, .segment_count = 2, .format = FMD_INPUT_MPEGTS};
    /* The first fetch cannot return until a worker has picked up the second. */
    struct scheduler_fixture fixture = {.hold_long_request = true};
    if (!initialize_inputs(&fixture, &input, 1, 2)) {
        return false;
    }
    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(session, &error);
    if (status == FMD_OK) {
        fmd_lock(&session->mutex);
        wait_for_completions(session, 2);
        bool complete = session->completed == 2 && fixture.long_started && fixture.projected_choice == 'M';
        fmd_unlock(&session->mutex);
        if (!complete || !consume_marker(session, 0, 0, 'L') || !consume_marker(session, 0, 1, 'M')) {
            status = fmd_fail(&error, FMD_MEDIA_ERROR, "Leading media request blocked the second worker");
        }
    }
    return finish(&fixture, status, &error);
}

struct blocked_reader {
    struct fmd_session *session;
    size_t input;
    bool cancelled;
};

static void wait_for_cancel(void *opaque)
{
    struct blocked_reader *reader = opaque;
    struct fmd_block *block = NULL;
    reader->cancelled = fmd_take_segment(reader->session, reader->input, 0, true, &block) == -1;
    fmd_release_blocks(block);
}

static bool cancels_blocked_readers(void)
{
    /* Both downloads wait for a marker that will never be scheduled. */
    const struct fmd_segment segment = {.request = {.url = "http://fixture/L"}, .duration_us = 100000};
    const struct fmd_input inputs[] = {
        {.segments = &segment, .segment_count = 1}, {.segments = &segment, .segment_count = 1}
    };
    struct scheduler_fixture fixture = {.hold_long_request = true};
    if (!initialize(&fixture, inputs, 2)) {
        return false;
    }
    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    struct blocked_reader readers[] = {{session, 0, false}, {session, 1, false}};
    struct fmd_thread_call calls[2];
    fmd_thread threads[2];
    size_t started = 0;
    if (fmd_start_downloads(session, &error) == FMD_OK) {
        while (started < 2) {
            calls[started] = (struct fmd_thread_call){wait_for_cancel, &readers[started]};
            if (!fmd_thread_start(&threads[started], &calls[started])) {
                break;
            }
            ++started;
        }
    }
    fmd_lock(&session->mutex);
    uint64_t start = fmd_clock_us();
    while (started == 2 && (fixture.inputs[0].demand != 0 || fixture.inputs[1].demand != 0) &&
           !fmd_session_cancelled(session) && fmd_clock_us() - start < 2000000) {
        fmd_poll_wait(&session->changed, &session->mutex);
    }
    bool waiting = fixture.inputs[0].demand == 0 && fixture.inputs[1].demand == 0;
    fmd_stop_session_locked(session);
    fmd_unlock(&session->mutex);
    for (size_t i = 0; i < started; ++i) {
        fmd_thread_join(threads[i]);
    }
    enum fmd_status status = fmd_finish_downloads(session, FMD_CANCELLED, &error);
    fmd_sync_destroy(&session->mutex, &session->changed);
    return status == FMD_CANCELLED && waiting && readers[0].cancelled && readers[1].cancelled &&
        session->payload_conditions == 0;
}

enum lookahead_layout { one_pair, two_audio, two_video };

static bool check_lookahead(size_t slots, size_t limit, size_t bytes, size_t video_bytes,
                            enum lookahead_layout layout)
{
    size_t videos = video_bytes == 0 ? 1 : 2;
    const struct fmd_segment video[] = {
        {.request = {.url = "http://fixture/V", .expected_length = video_bytes}, .duration_us = (int64_t)limit * 100000},
        {.request = {.url = "http://fixture/W"}, .duration_us = 100000}
    };
    struct fmd_segment audio[max_test_segments] = {0};
    char urls[max_test_segments][sizeof("http://fixture/a")];
    static const char markers[] = "abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGH";
    static_assert(sizeof(markers) > max_test_segments);
    if (limit > sizeof(audio) / sizeof(*audio)) {
        return false;
    }
    for (size_t i = 0; i < limit; ++i) {
        (void)snprintf(urls[i], sizeof(urls[i]), "http://fixture/%c", markers[i]);
        audio[i] = (struct fmd_segment){.request = {.url = urls[i], .expected_length = bytes}, .duration_us = 100000};
    }
    size_t first_count = layout == two_audio ? limit / 2 : limit;
    struct fmd_input inputs[] = {
        {.segments = video, .segment_count = videos, .format = FMD_INPUT_FMP4},
        {.segments = audio, .segment_count = first_count, .format = FMD_INPUT_FMP4},
        {.segments = audio + first_count, .segment_count = limit - first_count, .format = FMD_INPUT_FMP4}
    };
    if (layout == two_video) {
        inputs[2] = inputs[0];
    }
    struct scheduler_fixture fixture = {0};
    if (!initialize_inputs(&fixture, inputs, layout == one_pair ? 2 : 3, slots)) {
        return false;
    }
    fixture.inputs[0].video = true;
    fixture.inputs[2].video = layout == two_video;
    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(session, &error);
    if (status == FMD_OK) {
        /* Hold every payload until the scheduler has processed all completions. */
        fmd_lock(&session->mutex);
        wait_for_completions(session, limit);
        size_t eligible = bytes > 320 * 1024 ? 0 : limit - (layout == two_video ? 2 : 1);
        bool bounded = session->outstanding_media == limit && session->buffered_audio == eligible &&
            session->buffered_audio_bytes == eligible * bytes && session->remaining_to_assign == videos * (layout == two_video ? 2u : 1u);
        fmd_unlock(&session->mutex);
        if (!bounded || !consume_marker(session, 0, 0, 'V')) {
            status = fmd_fail(&error, FMD_MEDIA_ERROR, "Small audio lookahead exceeded its limit or stalled");
        }
    }
    if (status == FMD_OK && layout == two_video && !consume_marker(session, 2, 0, 'V')) {
        status = FMD_MEDIA_ERROR;
    }
    for (size_t i = 0; status == FMD_OK && i < limit; ++i) {
        size_t input = i < first_count ? 1 : 2;
        size_t ordinal = i < first_count ? i : i - first_count;
        if (!consume_marker(session, input, ordinal, markers[i])) {
            status = FMD_MEDIA_ERROR;
        }
    }
    if (status == FMD_OK && videos == 2 && (!consume_marker(session, 0, 1, 'W') ||
        (layout == two_video && !consume_marker(session, 2, 1, 'W')))) {
        status = FMD_MEDIA_ERROR;
    }
    return finish(&fixture, status, &error) && session->buffered_audio == 0 &&
        session->buffered_audio_bytes == 0 && session->outstanding_media == 0;
}

static bool bounds_lookahead(size_t slots, size_t limit, size_t bytes, size_t video_bytes)
{
    return check_lookahead(slots, limit, bytes, video_bytes, one_pair);
}

static bool aligned_lookahead(size_t count, size_t video_bytes, size_t limit)
{
    enum { capacity = 8 };
    /* A map must not turn seven video fragments into two four-slot windows. */
    struct fmd_segment video[capacity + 1] = {{.request = {.url = "http://fixture/I"}, .initialization = true}};
    struct fmd_segment audio[capacity];
    if (count == 0 || count > capacity) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        video[i + 1] = (struct fmd_segment){.request = {.url = "http://fixture/V"}, .duration_us = 100000};
        audio[i] = (struct fmd_segment){
            .request = {.url = "http://fixture/a", .expected_length = 128 * 1024}, .duration_us = 100000
        };
    }
    const struct fmd_input inputs[] = {
        {.segments = video, .segment_count = count + 1, .format = FMD_INPUT_FMP4},
        {.segments = audio, .segment_count = count, .format = FMD_INPUT_FMP4}
    };
    struct scheduler_fixture fixture = {0};
    if (!initialize(&fixture, inputs, 4)) {
        return false;
    }
    fixture.inputs[0].video = true;
    /* Retain an earlier high-water mark without allocating large test payloads. */
    fixture.inputs[0].largest_video_fragment = video_bytes;
    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(session, &error);
    if (status == FMD_OK && !consume_marker(session, 0, 0, 'I')) {
        status = FMD_MEDIA_ERROR;
    }
    for (size_t i = 0; status == FMD_OK && i < count; ++i) {
        if (i < 2) {
            fmd_lock(&session->mutex);
            wait_for_completions(session, 1 + limit + 2 * i);
            bool bounded = session->outstanding_media == limit &&
                session->inputs[0].assigned == 1 + i + (limit + 1) / 2;
            fmd_unlock(&session->mutex);
            if (!bounded) {
                status = fmd_fail(&error, FMD_MEDIA_ERROR, "Unexpected aligned video lookahead");
                break;
            }
        }
        if (!consume_marker(session, 0, i + 1, 'V') || !consume_marker(session, 1, i, 'a')) {
            status = FMD_MEDIA_ERROR;
        }
    }
    return finish(&fixture, status, &error) && session->outstanding_media == 0;
}

static bool prices_pending_video(void)
{
    /* A large opening fragment leaves the queue. A subsequent map and
     * a TS segment are not estimates of the next fMP4 media size. */
    const struct fmd_segment video[] = {
        {.duration_us = 100000}, {.sequence = 1, .initialization = true},
        {.sequence = 1, .duration_us = 100000},
        {.sequence = 2, .duration_us = 100000, .has_group_format = true, .group_format = FMD_INPUT_MPEGTS},
        {.sequence = 3, .duration_us = 100000}, {.sequence = 3, .duration_us = 100000}
    };
    const struct fmd_input inputs[] = {
        {.segments = video, .segment_count = 6, .format = FMD_INPUT_FMP4},
        {.segments = video, .segment_count = 1, .format = FMD_INPUT_FMP4}
    };
    struct scheduler_fixture fixture = {0};
    if (!initialize(&fixture, inputs, 4)) {
        return false;
    }
    struct fmd_session *session = &fixture.session;
    struct fmd_input_data *input = session->inputs;
    input->video = true;
    input->assigned = 6;
    session->outstanding_media = 5;
    input->largest_video_fragment = 8000;
    input->segments[0].body_length = 8000;
    input->segments[1].body_length = 16000;
    input->segments[2].body_length = 4000;
    input->segments[3].body_length = 12000;
    input->segments[4].body_length = 4000;
    /* Keep the duplicate maximum until the second 4000-byte fragment
     * leaves. The final request has not published a length yet. */
    const uint64_t expected[] = {4000, 4000, 4000, 4000, 0};
    bool valid = true;
    for (size_t i = 0; i < sizeof(expected) / sizeof(*expected); ++i) {
        fmd_segment_consumed(session, 0, i);
        if (input->largest_video_fragment != expected[i]) {
            valid = false;
            break;
        }
    }
    fmd_sync_destroy(&session->mutex, &session->changed);
    return valid;
}

static bool reprices_after_backlog(void)
{
    enum { count = 2 * FMD_MAX_EXTRA_MEDIA + 2 };
    static_assert(count <= max_test_segments);
    const struct fmd_segment video[count] = {
        {.duration_us = 100000}, {.initialization = true}, {.duration_us = 100000}
    };
    const struct fmd_input inputs[] = {
        {.segments = video, .segment_count = count, .format = FMD_INPUT_FMP4},
        {.segments = video, .segment_count = 1, .format = FMD_INPUT_FMP4}
    };
    struct scheduler_fixture fixture = {0};
    if (!initialize(&fixture, inputs, count)) {
        return false;
    }
    struct fmd_input_data *input = fixture.inputs;
    input->video = true;
    input->assigned = count;
    fixture.session.outstanding_media = count - 1;
    input->largest_video_fragment = 8000;
    input->segments[0].body_length = 8000;
    input->segments[2].body_length = 4000;
    fmd_segment_consumed(&fixture.session, 0, 0);
    bool deferred = input->largest_video_fragment == 8000;
    fmd_segment_consumed(&fixture.session, 0, 1);
    fmd_sync_destroy(&fixture.session.mutex, &fixture.session.changed);
    return deferred && input->largest_video_fragment == 4000;
}

static bool reuses_consumed_video_block(bool audio_first)
{
    const struct fmd_segment video[] = {
        {.request = {.url = "http://fixture/A", .expected_length = 65536}, .duration_us = 100000},
        {.request = {.url = "http://fixture/B", .expected_length = 65536}, .duration_us = 100000}
    };
    /* If audio follows the first video, declare its size so it cannot borrow
     * the returned full-size block. An unknown-length response can use it. */
    const struct fmd_segment audio = {
        .request = {.url = "http://fixture/a", .expected_length = audio_first ? 0 : 1}, .duration_us = 200000
    };
    const struct fmd_input inputs[] = {
        {.segments = video, .segment_count = 2, .format = FMD_INPUT_FMP4},
        {.segments = &audio, .segment_count = 1, .format = FMD_INPUT_FMP4}
    };
    struct scheduler_fixture fixture = {0};
    if (!initialize(&fixture, inputs, 1)) {
        return false;
    }
    fixture.inputs[0].video = true;
    fixture.inputs[audio_first ? 1 : 0].demand = 0;
    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    enum fmd_status status = fmd_start_downloads(session, &error);
    struct fmd_block *first = NULL;
    if (status == FMD_OK && audio_first && !read_marker(session, 1, 0, 'a')) {
        status = fmd_fail(&error, FMD_MEDIA_ERROR, "Missing leading audio block");
    }
    if (status == FMD_OK) {
        /* With one slot and a two-position window, the second video request
         * cannot start until the first is consumed. */
        if (fmd_take_segment(session, 0, 0, true, &first) != 1 || first == NULL ||
            first->length != 65536 || first->data[0] != 'A' || first->next != NULL) {
            status = fmd_fail(&error, FMD_MEDIA_ERROR, "Missing first video block");
        }
        fmd_release_payload(session, 0, first);
    }
    if (status == FMD_OK) {
        fmd_lock(&session->mutex);
        bool retained = session->spare_count == 1 && session->spare_blocks == first;
        fmd_unlock(&session->mutex);
        if (!retained) {
            status = fmd_fail(&error, FMD_MEDIA_ERROR, "Full-size video block was not retained");
        }
    }
    if (status == FMD_OK) {
        fmd_segment_consumed(session, 0, 0);
        struct fmd_block *second = NULL;
        if ((!audio_first && !read_marker(session, 1, 0, 'a')) || fmd_take_segment(session, 0, 1, true, &second) != 1 ||
            second == NULL || second != first || second->length != 65536 || second->data[0] != 'B' ||
            second->next != NULL) {
            status = fmd_fail(&error, FMD_MEDIA_ERROR, "Video block was not reset and reused");
        }
        fmd_release_payload(session, 0, second);
        if (status == FMD_OK) {
            fmd_segment_consumed(session, 1, 0);
            fmd_segment_consumed(session, 0, 1);
        }
    }
    return finish(&fixture, status, &error) && session->spare_count == 0 && session->spare_blocks == NULL &&
        strcmp(fixture.requests, audio_first ? "aAB" : "AaB") == 0;
}

static bool reports_track_clocks(void)
{
    const struct fmd_track tracks[] = {{.type = FMD_VIDEO}, {.type = FMD_AUDIO}, {.type = FMD_SUBTITLE}};
    struct fmd_track_state states[3] = {0};
    struct fmd_track_progress clocks[3] = {0};
    struct fmd_progress observed = {0};
    const struct fmd_plan plan = {
        .tracks = tracks, .track_count = 3, .progress = record_progress, .progress_context = &observed
    };
    struct fmd_session session = {.plan = &plan, .track_states = states, .progress_tracks = clocks};
    if (!fmd_sync_init(&session.mutex, &session.changed)) {
        return false;
    }

    fmd_mux_track_accepted(&session, 2, 5000000);
    fmd_report_stage(&session, FMD_DOWNLOADING);
    bool subtitles = !observed.has_av_range && !clocks[0].started && !clocks[1].started &&
        clocks[2].started && clocks[2].accepted_end_us == 5000000;

    /* An initial negative clock is valid. An earlier packet cannot move it back. */
    fmd_mux_track_accepted(&session, 0, -35000);
    fmd_mux_track_accepted(&session, 0, -70000);
    fmd_mux_track_accepted(&session, 1, 20000);
    fmd_report_stage(&session, FMD_DOWNLOADING);
    bool active = observed.has_av_range && observed.min_av_end_us == -35000 && observed.max_av_end_us == 20000 &&
        clocks[0].started && clocks[0].accepted_end_us == -35000 &&
        clocks[1].started && clocks[1].accepted_end_us == 20000;

    fmd_mux_track_accepted(&session, 0, 90000);
    fmd_mux_track_ended(&session, 1);
    fmd_report_stage(&session, FMD_DOWNLOADING);
    bool video = observed.has_av_range && observed.min_av_end_us == 90000 && observed.max_av_end_us == 90000 &&
        clocks[1].ended && clocks[1].accepted_end_us == 20000;

    fmd_mux_track_ended(&session, 0);
    fmd_report_stage(&session, FMD_DOWNLOADING);
    fmd_sync_destroy(&session.mutex, &session.changed);
    return subtitles && active && video && !observed.has_av_range && clocks[0].ended && !clocks[2].ended;
}

static bool reports_wide_byte_progress(void)
{
    struct fmd_progress observed = {0};
    const struct fmd_plan plan = {.progress = record_progress, .progress_context = &observed};
    struct fmd_session session = {
        .plan = &plan,
        .progress_bytes = ((unsigned _BitInt(128))1 << 64) + 2049,
        .progress_expected_bytes = UINT64_C(1) << 63,
    };
    if (!fmd_sync_init(&session.mutex, &session.changed)) {
        return false;
    }
    fmd_report_stage(&session, FMD_DOWNLOADING);
    fmd_sync_destroy(&session.mutex, &session.changed);
    const double expected = (0x1p64 + 4096.0) * 100.0 / 0x1p63;
    return observed.bytes_downloaded == UINT64_MAX && observed.has_percent && observed.percent == expected;
}

struct startup_events {
    atomic_size_t snapshot_reads;
    bool conflict_after_preflight;
    bool watched;
    bool reported;
    bool fetched;
};

static struct fmd_runtime_settings startup_snapshot(void *opaque)
{
    struct startup_events *events = opaque;
    size_t reads = atomic_fetch_add_explicit(&events->snapshot_reads, 1, memory_order_relaxed) + 1;
    if (events->conflict_after_preflight) {
        return (struct fmd_runtime_settings){.generation = 1, .parallelism = reads};
    }
    return (struct fmd_runtime_settings){.bandwidth_bytes_per_second = 1024};
}

static enum fmd_status observe_subscription(void *opaque, fmd_runtime_notification notify, void *session)
{
    (void)notify;
    (void)session;
    struct startup_events *events = opaque;
    events->watched = true;
    return FMD_OK;
}

static void ignore_unsubscribe(void *opaque, void *session)
{
    (void)opaque;
    (void)session;
}

static void observe_startup(void *opaque, const struct fmd_progress *progress)
{
    (void)progress;
    struct startup_events *events = opaque;
    events->reported = true;
}

static enum fmd_status observe_fetch(void *opaque, const struct fmd_request *request,
                                    const struct fmd_receiver *receiver, struct fmd_error *error)
{
    (void)request;
    (void)receiver;
    struct startup_events *events = opaque;
    events->fetched = true;
    return fmd_fail(error, FMD_HTTP_ERROR, "Invalid settings should fail before fetching");
}

static bool validates_runtime_before_startup(void)
{
    struct startup_events events = {0};
    atomic_init(&events.snapshot_reads, 0);
    const struct fmd_transport transport = {.context = &events, .fetch = observe_fetch};
    const struct fmd_runtime_settings invalid_override = {.bandwidth_bytes_per_second = 1024};
    const struct fmd_segment segment = {.request = {.url = "http://fixture/a"}};
    const struct fmd_input input = {.segments = &segment, .segment_count = 1};
    const struct fmd_track track = {.type = FMD_VIDEO};
    const struct fmd_retry_policy retry = {0};
    struct fmd_plan plan = {
        .inputs = &input, .input_count = 1, .tracks = &track, .track_count = 1, .transport = &transport,
        .output_path = "runtime-rejected.mkv", .retry_policy = &retry, .runtime_override = &invalid_override,
        .runtime_settings = startup_snapshot, .runtime_context = &events,
        .watch_runtime = observe_subscription, .unwatch_runtime = ignore_unsubscribe,
        .progress = observe_startup, .progress_context = &events
    };
    struct fmd_error error = {0};
    if (fmd_validate_plan(&plan, &error) != FMD_RUNTIME_ERROR || error.code != FMD_RUNTIME_ERROR ||
        fmd_run(&plan, NULL, &error) != FMD_RUNTIME_ERROR ||
        atomic_load_explicit(&events.snapshot_reads, memory_order_relaxed) != 0) {
        fputs("Invalid explicit runtime override passed preflight\n", stderr);
        return false;
    }
    plan.runtime_override = NULL;
    if (fmd_validate_plan(&plan, &error) != FMD_OK ||
        atomic_load_explicit(&events.snapshot_reads, memory_order_relaxed) != 0 ||
        fmd_run(&plan, NULL, &error) != FMD_RUNTIME_ERROR || error.code != FMD_RUNTIME_ERROR ||
        atomic_load_explicit(&events.snapshot_reads, memory_order_relaxed) != 1 ||
        events.watched || events.reported || events.fetched) {
        fputs("Invalid initial live settings passed preflight\n", stderr);
        return false;
    }
    atomic_store_explicit(&events.snapshot_reads, 0, memory_order_relaxed);
    events.conflict_after_preflight = true;
    if (fmd_run(&plan, NULL, &error) != FMD_RUNTIME_ERROR || error.code != FMD_RUNTIME_ERROR ||
        atomic_load_explicit(&events.snapshot_reads, memory_order_relaxed) != 2 ||
        !events.watched || !events.reported || events.fetched) {
        fputs("A live conflict was not compared to the preflight generation\n", stderr);
        return false;
    }
    return true;
}

int main(void)
{
    fmd_test_load_ffmpeg();
    bool demand = demand_precedes_initialization_and_window(false);
    bool subtitle_tail = demand_precedes_initialization_and_window(true) && notifies_subtitle_reader();
    bool balance = balance_counts_assigned_media(false);
    bool overlap = balance_counts_assigned_media(true);
    bool fallback = fallback_counts_completions();
    bool concurrent_demands = tie_breaks_demand_by_playlist_order() && cancels_blocked_readers();
    bool live = uses_runtime_overrides(false);
    bool explicit_slots = uses_runtime_overrides(true);
    bool timeline = uses_absolute_timeline();
    bool startup = waits_for_first_media_headers() && overlaps_leading_request() &&
        startup_queue(2, 3, false, 0) && startup_queue(2, 4, true, 0) &&
        startup_queue(2, 4, false, 1) && startup_queue(2, 20, false, 1) &&
        startup_queue(1, 1, false, 0) && startup_queue(1, 2, true, 0) &&
        startup_queue(1, 2, false, 1) && startup_queue(1, 20, false, 1);
    bool progress = reports_progress_before_transfer_completes() && reports_track_clocks();
    bool lookahead = bounds_lookahead(4, 6, 1, 0) && bounds_lookahead(20, 30, 32 * 1024, 0) &&
        bounds_lookahead(24, 34, 1, 0) && bounds_lookahead(20, 24, 80 * 1024, 0) &&
        bounds_lookahead(20, 23, 80 * 1024 + 1, 0) && bounds_lookahead(20, 22, 128 * 1024, 0) &&
        bounds_lookahead(20, 22, 128 * 1024 + 1, 0) && bounds_lookahead(20, 21, 320 * 1024, 0) &&
        bounds_lookahead(20, 20, 320 * 1024 + 1, 0) && bounds_lookahead(4, 8, 1, 1024) &&
        bounds_lookahead(24, 44, 1, 1024) && bounds_lookahead(20, 36, 80 * 1024, 944 * 1024) &&
        bounds_lookahead(20, 35, 80 * 1024 + 1, 944 * 1024) && bounds_lookahead(20, 35, 80 * 1024, 944 * 1024 + 1) &&
        bounds_lookahead(20, 30, 144 * 1024, 1360 * 1024) && bounds_lookahead(20, 30, 1, 2 * 1024 * 1024) &&
        bounds_lookahead(20, 20, 320 * 1024 + 1, 1024) &&
        check_lookahead(20, 36, 80 * 1024, 944 * 1024, two_audio) &&
        check_lookahead(20, 35, 80 * 1024, 944 * 1024 + 1, two_audio) &&
        check_lookahead(20, 24, 80 * 1024, 0, two_audio) &&
        check_lookahead(20, 24, 80 * 1024, 944 * 1024, two_video) &&
        /* Two additional video charges and three 128 KiB audio charges fit exactly. */
        aligned_lookahead(6, 8000 * 1024, 7) && aligned_lookahead(6, 8000 * 1024 + 1, 6) &&
        /* With two full windows of video, two video charges and three
         * 128 KiB audio charges fit exactly in the extended allowance. */
        aligned_lookahead(7, 16192 * 1024, 6) && aligned_lookahead(8, 16192 * 1024, 7) &&
        aligned_lookahead(8, 16192 * 1024 + 1, 6) && prices_pending_video() && reprices_after_backlog();
    bool reuse = reuses_consumed_video_block(false) && reuses_consumed_video_block(true);
    bool wide_progress = reports_wide_byte_progress();
    bool runtime_validation = validates_runtime_before_startup();
    return demand && subtitle_tail && balance && overlap && fallback && concurrent_demands && live && explicit_slots && timeline &&
        startup && progress && lookahead && reuse && wide_progress && runtime_validation ? 0 : 1;
}
