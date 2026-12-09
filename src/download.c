#include "fmd_internal.h"

#include <stdlib.h>
#include <string.h>

struct transfer_sink {
    struct fmd_session *session;
    struct fmd_buffer buffer;
    enum fmd_status error;
    uint64_t expected_length;
};

// fmd_receiver.is_cancelled shares the mutable write context.
// cppcheck-suppress constParameterCallback
static bool stopped(void *opaque)
{
    const struct transfer_sink *sink = opaque;
    return atomic_load_explicit(&sink->session->stopped, memory_order_acquire);
}

void fmd_release_blocks(struct fmd_block *block)
{
    while (block != NULL) {
        struct fmd_block *next = block->next;
        free(block);
        block = next;
    }
}

static enum fmd_status append_body(void *opaque, const void *data, size_t length)
{
    struct transfer_sink *sink = opaque;
    struct fmd_buffer *buffer = &sink->buffer;
    if (sink->error != FMD_OK) {
        return sink->error;
    }
    if (stopped(sink)) {
        return sink->error = FMD_CANCELLED;
    }
    if (length > SIZE_MAX - buffer->length) {
        return sink->error = FMD_OUT_OF_MEMORY;
    }
    if ((length != 0 && data == NULL) ||
        (sink->expected_length != 0 && length > sink->expected_length - buffer->length)) {
        return sink->error = FMD_HTTP_ERROR;
    }

    const unsigned char *source = data;
    while (length > 0) {
        struct fmd_block *tail = buffer->tail;
        if (tail == NULL || tail->length == sizeof(tail->data)) {
            struct fmd_block *block = malloc(sizeof(*block));
            if (block == NULL) {
                return sink->error = FMD_OUT_OF_MEMORY;
            }
            block->next = NULL;
            block->length = 0;
            if (tail != NULL) {
                tail->next = block;
            } else {
                buffer->head = block;
            }
            buffer->tail = block;
            tail = block;
        }
        size_t available = sizeof(tail->data) - tail->length;
        size_t chunk = length < available ? length : available;
        memcpy(tail->data + tail->length, source, chunk);
        tail->length += chunk;
        buffer->length += chunk;
        source += chunk;
        length -= chunk;
    }
    return FMD_OK;
}

struct work_item {
    size_t input;
    size_t ordinal;
};

static long double projected(const struct fmd_session *session, size_t input)
{
    const struct fmd_input_data *state = &session->inputs[input];
    if (state->assigned <= state->first_media) {
        return 0;
    }
    if (session->has_timeline) {
        return state->segments[state->assigned - 1].end_us;
    }
    size_t media_count = session->plan->inputs[input].segment_count - state->first_media;
    return (long double)(state->assigned - state->first_media) / media_count;
}

static size_t choose_input(const struct fmd_session *session)
{
    size_t initialization = SIZE_MAX;
    size_t best = SIZE_MAX;
    long double best_projected = 0;
    int64_t best_consumed = 0;
    size_t best_ordinal = 0;
    for (size_t index = 0; index < session->plan->input_count; ++index) {
        const struct fmd_input_data *input = &session->inputs[index];
        if (input->assigned == session->plan->inputs[index].segment_count) {
            continue;
        }
        if (input->demand != SIZE_MAX && input->assigned <= input->demand) {
            return index;
        }
        if (input->assigned < input->first_media) {
            if (initialization == SIZE_MAX) {
                initialization = index;
            }
            continue;
        }
        if (session->outstanding_media >= session->dispatch_window) {
            continue;
        }
        long double prediction = projected(session, index);
        int64_t consumed = session->has_timeline ? fmd_demand_clock(session, index) : 0;
        size_t ordinal = input->assigned - input->first_media;
        if (best == SIZE_MAX || prediction < best_projected ||
            (prediction == best_projected && (consumed < best_consumed ||
             (consumed == best_consumed && ordinal < best_ordinal)))) {
            best = index;
            best_projected = prediction;
            best_consumed = consumed;
            best_ordinal = ordinal;
        }
    }
    return initialization == SIZE_MAX ? best : initialization;
}

static bool take_work(struct fmd_session *session, struct work_item *work)
{
    fmd_lock(&session->mutex);
    while (session->remaining_to_assign != 0 && !atomic_load_explicit(&session->stopped, memory_order_relaxed)) {
        size_t index = choose_input(session);
        if (index == SIZE_MAX) {
            fmd_wait(&session->changed, &session->mutex);
            continue;
        }
        struct fmd_input_data *input = &session->inputs[index];
        *work = (struct work_item){ .input = index, .ordinal = input->assigned++ };
        --session->remaining_to_assign;
        if (work->ordinal >= input->first_media) {
            ++session->outstanding_media;
        }
        fmd_unlock(&session->mutex);
        return true;
    }
    fmd_unlock(&session->mutex);
    return false;
}

static void download_worker(void *opaque)
{
    struct fmd_session *session = opaque;
    struct work_item work;
    while (take_work(session, &work)) {
        const struct fmd_request *request = &session->plan->inputs[work.input].segments[work.ordinal].request;
        struct transfer_sink sink = { .session = session,
                                      .expected_length = request->has_range ? request->range_length : 0 };
        struct fmd_receiver receiver = { .context = &sink, .write = append_body, .is_cancelled = stopped };
        struct fmd_error error = {0};
        const struct fmd_transport *transport = session->plan->transport;
        enum fmd_status status = transport->fetch(transport->context, request, &receiver, &error);
        if (sink.error != FMD_OK) {
            status = fmd_fail(&error, sink.error, "Could not receive segment body");
        } else if (status == FMD_OK && (sink.buffer.length == 0 ||
                   (request->has_range && sink.buffer.length != request->range_length))) {
            status = fmd_fail(&error, FMD_HTTP_ERROR, "Segment body length does not match the request");
        }
        fmd_lock(&session->mutex);
        if (!atomic_load_explicit(&session->stopped, memory_order_relaxed)) {
            if (status == FMD_OK) {
                struct fmd_ready_segment *segment = &session->inputs[work.input].segments[work.ordinal];
                segment->head = sink.buffer.head;
                segment->ready = true;
                sink.buffer.head = NULL;
                ++session->completed;
            } else {
                session->failure = error;
                session->failure.message[sizeof(session->failure.message) - 1] = '\0';
                session->failure.code = status;
                if (session->failure.message[0] == '\0') {
                    (void)fmd_fail(&session->failure, status, "Segment transport failed");
                }
                atomic_store_explicit(&session->stopped, true, memory_order_release);
            }
        }
        fmd_signal(&session->changed);
        fmd_unlock(&session->mutex);
        fmd_release_blocks(sink.buffer.head);
    }
}

enum fmd_status fmd_start_downloads(struct fmd_session *session, struct fmd_error *error)
{
    size_t slots = session->plan->parallelism == 0 ? 4 : session->plan->parallelism;
    if (slots > session->work_count) {
        slots = session->work_count;
    }
    session->dispatch_window = slots < 2 ? 2 : slots;
    if (slots > SIZE_MAX / sizeof(*session->workers)) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Too many download workers");
    }
    session->workers = calloc(slots, sizeof(*session->workers));
    if (session->workers == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate download workers");
    }
    session->download_call = (struct fmd_thread_call){ .run = download_worker, .context = session };
    for (size_t index = 0; index < slots; ++index) {
        if (!fmd_thread_start(&session->workers[index], &session->download_call)) {
            return fmd_fail(error, FMD_SYSTEM_ERROR, "Could not start download worker");
        }
        ++session->worker_count;
    }
    return FMD_OK;
}

enum fmd_status fmd_finish_downloads(struct fmd_session *session, enum fmd_status status,
                                     struct fmd_error *error)
{
    fmd_lock(&session->mutex);
    if (session->failure.code != FMD_OK) {
        if (error != NULL) {
            *error = session->failure;
        }
        status = session->failure.code;
    } else if (status == FMD_OK && session->completed != session->work_count) {
        status = fmd_fail(error, FMD_MEDIA_ERROR, "Demux ended before all segments were supplied");
    }
    atomic_store_explicit(&session->stopped, true, memory_order_release);
    fmd_signal(&session->changed);
    fmd_unlock(&session->mutex);

    for (size_t index = 0; index < session->worker_count; ++index) {
        fmd_thread_join(session->workers[index]);
    }
    session->worker_count = 0;
    free(session->workers);
    session->workers = NULL;
    return status;
}

int fmd_take_segment(struct fmd_session *session, size_t input_index, size_t ordinal,
                     bool wait, struct fmd_block **blocks)
{
    struct fmd_input_data *input = &session->inputs[input_index];
    fmd_lock(&session->mutex);
    while (!atomic_load_explicit(&session->stopped, memory_order_relaxed)) {
        struct fmd_ready_segment *segment = &input->segments[ordinal];
        if (segment->ready) {
            *blocks = segment->head;
            segment->head = NULL;
            segment->ready = false;
            if (input->demand == ordinal) {
                input->demand = SIZE_MAX;
            }
            fmd_unlock(&session->mutex);
            return 1;
        }
        if (input->demand != ordinal) {
            input->demand = ordinal;
            fmd_signal(&session->changed);
        }
        if (!wait) {
            fmd_unlock(&session->mutex);
            return 0;
        }
        fmd_poll_wait(&session->changed, &session->mutex);
        fmd_unlock(&session->mutex);
        if (fmd_cancelled(session->plan)) {
            return -1;
        }
        fmd_lock(&session->mutex);
    }
    fmd_unlock(&session->mutex);
    return -1;
}

void fmd_segment_consumed(struct fmd_session *session, size_t input_index, size_t ordinal)
{
    fmd_lock(&session->mutex);
    const struct fmd_input_data *input = &session->inputs[input_index];
    if (ordinal >= input->first_media) {
        --session->outstanding_media;
    }
    fmd_signal(&session->changed);
    fmd_unlock(&session->mutex);
}
