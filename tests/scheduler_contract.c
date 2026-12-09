#include "fmd_internal.h"

#include <string.h>

struct scheduler_fixture {
    struct fmd_session session;
    struct fmd_input_data inputs[2];
    struct fmd_ready_segment ready[2][4];
    struct fmd_plan plan;
    struct fmd_transport transport;
    char requests[7];
    size_t count;
    bool hold_long_request;
    bool long_started;
    char projected_choice;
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
    return receiver->write(receiver->context, &marker, sizeof(marker));
}

static bool initialize(struct scheduler_fixture *fixture, const struct fmd_input *inputs,
                       size_t parallelism)
{
    fixture->transport = (struct fmd_transport){.context = fixture, .fetch = fetch_marker};
    fixture->plan = (struct fmd_plan){
        .inputs = inputs, .input_count = 2, .parallelism = parallelism, .transport = &fixture->transport
    };
    struct fmd_session *session = &fixture->session;
    session->plan = &fixture->plan;
    session->inputs = fixture->inputs;
    session->has_timeline = true;
    atomic_init(&session->stopped, false);

    for (size_t input = 0; input < fixture->plan.input_count; ++input) {
        fixture->inputs[input].segments = fixture->ready[input];
        fixture->inputs[input].demand = SIZE_MAX;
        fixture->inputs[input].first_media = inputs[input].segments[0].initialization ? 1 : 0;
        atomic_init(&fixture->inputs[input].mux_end_us, 0);
        int64_t end_us = 0;
        for (size_t ordinal = 0; ordinal < inputs[input].segment_count; ++ordinal) {
            end_us += inputs[input].segments[ordinal].duration_us;
            fixture->ready[input][ordinal].end_us = end_us;
        }
        session->work_count += inputs[input].segment_count;
    }
    session->remaining_to_assign = session->work_count;
    if (!fmd_sync_init(&session->mutex, &session->changed)) {
        fputs("Could not initialize scheduler test synchronization\n", stderr);
        return false;
    }
    return true;
}

static bool read_marker(struct fmd_session *session, size_t input, size_t ordinal, char expected)
{
    struct fmd_block *block = NULL;
    if (fmd_take_segment(session, input, ordinal, true, &block) != 1) {
        fprintf(stderr, "Could not take scheduler test segment %c\n", expected);
        return false;
    }
    bool valid = block != NULL && block->length == 1 && block->data[0] == (unsigned char)expected &&
        block->next == NULL;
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
            fmd_release_blocks(fixture->ready[input][ordinal].head);
        }
    }
    if (status != FMD_OK) {
        fprintf(stderr, "Scheduler test failed (%d): %s\n", (int)status, error->message);
    }
    return status == FMD_OK;
}

static bool demand_precedes_initialization_and_window(void)
{
    const struct fmd_segment first[] = {
        {.request = {.url = "http://fixture/A"}, .initialization = true},
        {.request = {.url = "http://fixture/a"}, .duration_us = 5000}
    };
    const struct fmd_segment second[] = {
        {.request = {.url = "http://fixture/B"}, .initialization = true},
        {.request = {.url = "http://fixture/1"}, .duration_us = 5000},
        {.request = {.url = "http://fixture/2"}, .duration_us = 5000},
        {.request = {.url = "http://fixture/3"}, .duration_us = 5000}
    };
    const struct fmd_input inputs[] = {
        {.segments = first, .segment_count = 2}, {.segments = second, .segment_count = 4}
    };
    struct scheduler_fixture fixture = {0};
    if (!initialize(&fixture, inputs, 1)) {
        return false;
    }

    struct fmd_session *session = &fixture.session;
    struct fmd_error error = {0};
    struct fmd_block *unexpected = NULL;
    enum fmd_status status;
    if (fmd_take_segment(session, 1, 3, false, &unexpected) != 0 || unexpected != NULL) {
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

static bool balance_counts_assigned_media(void)
{
    const struct fmd_segment first[] = {
        {.request = {.url = "http://fixture/L"}, .duration_us = 10000},
        {.request = {.url = "http://fixture/l"}, .duration_us = 10000}
    };
    const struct fmd_segment second[] = {
        {.request = {.url = "http://fixture/S"}, .duration_us = 4000},
        {.request = {.url = "http://fixture/s"}, .duration_us = 4000}
    };
    const struct fmd_input inputs[] = {
        {.segments = first, .segment_count = 2}, {.segments = second, .segment_count = 2}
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
    // S consumed a slot while L was still in fetch. The next assignment must compare 4 ms and 10 ms.
    if (fixture.projected_choice != 's') {
        fprintf(stderr, "Projected balance chose '%c' while the longer first request was still active\n",
                fixture.projected_choice);
        return false;
    }
    return true;
}

int main(void)
{
    bool demand = demand_precedes_initialization_and_window();
    bool balance = balance_counts_assigned_media();
    return demand && balance ? 0 : 1;
}
