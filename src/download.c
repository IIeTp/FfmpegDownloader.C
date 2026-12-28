#include "fmd_internal.h"
#include <stdlib.h>
#include <string.h>

static const uint64_t progress_interval_us = 250000;

enum fmd_status fmd_wait_for_mux_media(struct fmd_session *session, struct fmd_error *error)
{
    while (!fmd_cancelled(session->plan)) {
        fmd_lock(&session->mutex);
        if (fmd_session_cancelled(session)) {
            fmd_unlock(&session->mutex);
            break;
        }
        if (session->has_mux_media) {
            fmd_unlock(&session->mutex);
            return FMD_OK;
        }
        if (session->plan->is_cancelled == NULL) {
            fmd_wait(&session->changed, &session->mutex);
        } else {
            fmd_poll_wait(&session->changed, &session->mutex);
        }
        fmd_unlock(&session->mutex);
    }
    return fmd_fail(error, FMD_CANCELLED, "Download cancelled before mux startup");
}

struct transfer_sink {
    struct fmd_session *session;
    size_t input_index;
#ifdef FMD_PROFILE
    /* A multiplexing transport can deliver callbacks on its own I/O thread. */
    struct fmd_owner owner;
#endif
    struct fmd_ready_segment *segment;
    struct fmd_buffer buffer;
    enum fmd_status error;
    uint64_t expected_length;
    uint64_t received;
    uint64_t body_length;
    uint64_t progress_received;
    uint64_t progress_updated_us;
    bool can_stream;
    bool streaming;
    bool published;
};

// fmd_receiver.is_cancelled shares the mutable write context.
// cppcheck-suppress constParameterCallback
static bool stopped(void *opaque)
{
    const struct transfer_sink *sink = opaque;
    return fmd_session_cancelled(sink->session);
}

static bool release_reference(struct fmd_block *block)
{
    // The download worker sets shared counts before publication. One reader per
    // physical input releases them, then the joined session releases leftovers.
    if (block->references > 1) {
        --block->references;
        return false;
    }
    return true;
}

enum { block_size = 64 * 1024, first_block_size = 16 * 1024, max_spares = 512 };

/* Multi-input downloads have short audio transfers interleaved with bursts
 * of large video fragments. Let any worker reuse a reader's full-size block.
 * The session owns the free list and never preallocates its capacity. */
static struct fmd_block *take_spare(struct fmd_session *session)
{
    fmd_lock(&session->mutex);
    struct fmd_block *block = session->spare_blocks;
    if (block != NULL) {
        session->spare_blocks = block->next;
        --session->spare_count;
    }
    fmd_unlock(&session->mutex);
    return block;
}

static void discard_block(struct fmd_block *block)
{
    FMD_SCOPE("buffer.discard");
    FMD_VALUES(sizeof(*block) + block->capacity, 0);
    free(block);
}

void fmd_release_spares(struct fmd_session *session)
{
    /* All readers and workers have joined. */
    while (session->spare_blocks != NULL) {
        struct fmd_block *block = session->spare_blocks;
        session->spare_blocks = block->next;
        discard_block(block);
    }
    session->spare_count = 0;
}

static void release_block(struct fmd_session *session, struct fmd_block *block)
{
    FMD_SCOPE("buffer.free", .input = block->source_input, .segment = block->source_segment);
    FMD_VALUES(sizeof(*block) + block->capacity, 0);
    if (session != NULL && session->plan->input_count > 1 && block->capacity == block_size) {
        fmd_lock(&session->mutex);
        if (session->spare_count < max_spares &&
            session->completed < session->work_count - session->initialization_aliases) {
            block->next = session->spare_blocks;
            session->spare_blocks = block;
            ++session->spare_count;
            fmd_unlock(&session->mutex);
            return;
        }
        fmd_unlock(&session->mutex);
    }
    discard_block(block);
}

void fmd_release_blocks(struct fmd_block *block)
{
    while (block != NULL) {
        struct fmd_block *next = block->next;
        if (release_reference(block)) {
            release_block(NULL, block);
        }
        block = next;
    }
}

void fmd_release_payload_block(struct fmd_session *session, size_t input, struct fmd_block *block)
{
    if (release_reference(block)) {
        if (session->plan->progress != NULL && block->length != 0) {
            (void)atomic_fetch_sub_explicit(&session->inputs[input].retained_bytes, block->length,
                                            memory_order_relaxed);
        }
        release_block(session, block);
    }
}

void fmd_release_payload(struct fmd_session *session, size_t input, struct fmd_block *block)
{
    while (block != NULL) {
        struct fmd_block *next = block->next;
        fmd_release_payload_block(session, input, block);
        block = next;
    }
}

static void publish(struct transfer_sink *sink, struct fmd_buffer *buffer)
{
    if (buffer->head == NULL) {
        return;
    }
    FMD_SCOPE("buffer.publish");
    FMD_VALUES(buffer->length, sink->streaming);
    struct fmd_buffer *destination = &sink->segment->published;
    if (destination->tail == NULL) {
        destination->head = buffer->head;
    } else {
        destination->tail->next = buffer->head;
    }
    destination->tail = buffer->tail;
    sink->segment->body_length = sink->body_length;
    if (!sink->published && sink->can_stream && sink->segment->input_format == FMD_INPUT_FMP4 &&
        sink->session->plan->input_count > 1) {
        struct fmd_input_data *input = &sink->session->inputs[sink->input_index];
        if (input->video && sink->body_length > input->largest_video_fragment) {
            input->largest_video_fragment = sink->body_length;
        }
    }
    *buffer = (struct fmd_buffer){0};
    sink->published = true;
}

static bool has_input_media(const struct fmd_input_data *input)
{
    // The first complete media segment or open media stream must follow any initial map.
    return input->ready_prefix > input->first_media ||
        (input->ready_prefix == input->first_media && input->first_media_started);
}

static void update_transfer_progress(struct transfer_sink *sink, uint64_t now)
{
    struct fmd_session *session = sink->session;
    session->progress_bytes = session->progress_bytes - sink->progress_received + sink->received;
    sink->progress_received = sink->received;
    sink->progress_updated_us = now;
    if (!session->progress_pending && now >= session->progress_reported_us &&
        now - session->progress_reported_us >= progress_interval_us) {
        session->progress_pending = true;
        fmd_signal(&session->changed);
    }
}

static enum fmd_status begin_body(void *opaque, const struct fmd_response *response)
{
    struct transfer_sink *sink = opaque;
    if (sink->received == 0) {
        /* Transfer validation forwards an ETag only for a verified range. */
        sink->streaming = sink->can_stream && response->etag != NULL;
        FMD_SCOPE(!sink->can_stream ? "response.buffered" :
                  sink->streaming ? "response.range" :
                  response->http_status == 200 ? "response.whole" : "response.untagged",
                  .input = sink->owner.input, .segment = sink->owner.segment);
        sink->body_length = response->has_range ? response->range_end - response->range_start + 1 :
            (response->has_content_length ? response->content_length : 0);
        if (sink->streaming) {
            struct fmd_session *session = sink->session;
            struct fmd_input_data *input = &session->inputs[sink->input_index];
            if (sink->segment == &input->segments[input->first_media]) {
                fmd_lock(&session->mutex);
                input->first_media_started = true;
                if (!session->has_mux_media && has_input_media(input)) {
                    session->has_mux_media = true;
                    fmd_signal(&session->changed);
                }
                fmd_unlock(&session->mutex);
            }
        }
    }
    return FMD_OK;
}

static bool reset_sink(void *opaque)
{
    struct transfer_sink *sink = opaque;
    if (sink->published) {
        return false;
    }
    fmd_release_payload(sink->session, sink->input_index, sink->buffer.head);
    sink->buffer = (struct fmd_buffer){0};
    sink->received = 0;
    if (sink->session->plan->progress != NULL) {
        fmd_lock(&sink->session->mutex);
        update_transfer_progress(sink, fmd_clock_us());
        fmd_unlock(&sink->session->mutex);
    }
    sink->body_length = 0;
    sink->error = FMD_OK;
    sink->streaming = false;
    return true;
}

static bool consume_bandwidth(struct fmd_session *session, size_t bytes)
{
    uint64_t bandwidth = atomic_load_explicit(&session->bandwidth, memory_order_relaxed);
    if (bandwidth == 0 || bytes == 0) {
        return true;
    }
    FMD_SCOPE("bandwidth.reserve");
    FMD_VALUES(bytes, 0);
    fmd_lock(&session->mutex);
    uint64_t generation = session->bandwidth_generation;
    uint64_t due = 0;
    while (!fmd_session_cancelled(session)) {
        bandwidth = atomic_load_explicit(&session->bandwidth, memory_order_relaxed);
        if (bandwidth == 0) {
            fmd_unlock(&session->mutex);
            return true;
        }
        uint64_t now = fmd_clock_us();
        if (session->bandwidth_rate != bandwidth) {
            session->bandwidth_rate = bandwidth;
            session->bandwidth_next_us = now;
        }
        if (generation != session->bandwidth_generation) {
            generation = session->bandwidth_generation;
            due = 0;
        }
        if (due == 0) {
            unsigned _BitInt(128) total = (unsigned _BitInt(128))bytes * 1000000 + bandwidth - 1;
            unsigned _BitInt(128) duration = total / bandwidth;
            uint64_t credit = 65536U * UINT64_C(1000000) / bandwidth;
            uint64_t earliest = now > credit ? now - credit : 0;
            uint64_t start = session->bandwidth_next_us > earliest ? session->bandwidth_next_us : earliest;
            due = duration > UINT64_MAX - start ? UINT64_MAX : start + (uint64_t)duration;
            session->bandwidth_next_us = due;
        }
        if (due <= now) {
            fmd_unlock(&session->mutex);
            return true;
        }
        uint64_t wait = due - now;
        FMD_SCOPE("wait.bandwidth");
        fmd_wait_ms(&session->changed, &session->mutex, wait > 50000 ? 50 : (uint32_t)((wait + 999) / 1000));
    }
    fmd_unlock(&session->mutex);
    return false;
}

static struct fmd_block *allocate_block(const struct transfer_sink *sink)
{
    /* Cap allocations even when the response advertises an untrusted size. */
    uint64_t total = sink->body_length != 0 ? sink->body_length : sink->expected_length;
    const struct fmd_input_data *input = &sink->session->inputs[sink->input_index];
    size_t limit = block_size;
    if (sink->streaming && sink->received < block_size && sink->segment == &input->segments[input->first_media]) {
        /* Publish at 16, 32 and 64 KiB before returning to regular block boundaries. */
        limit = sink->received < first_block_size ? first_block_size : (size_t)sink->received;
    }
    size_t capacity = total > sink->received && total - sink->received < limit ?
        (size_t)(total - sink->received) : limit;
    FMD_SCOPE("buffer.alloc");
    struct fmd_block *block = capacity == block_size && sink->session->plan->input_count > 1 ?
        take_spare(sink->session) : NULL;
    if (block == NULL) {
        FMD_SCOPE("buffer.reserve");
        block = malloc(sizeof(*block) + capacity);
        FMD_VALUES(sizeof(*block) + capacity, block == NULL);
    }
    FMD_VALUES(sizeof(*block) + capacity, block == NULL);
    if (block != NULL) {
        block->next = NULL;
        block->length = 0;
        block->references = 1;
        block->capacity = capacity;
#ifdef FMD_PROFILE
        /* A reader, a retry or session cleanup can free this on a different
         * thread. Shared initialization aliases retain the original owner. */
        block->source_input = fmd_profile_index(sink->session->input_indices, sink->input_index);
        block->source_segment = (size_t)(sink->segment - input->segments) + 1;
#endif
    }
    return block;
}

static enum fmd_status append_body(void *opaque, const void *data, size_t length)
{
    struct transfer_sink *sink = opaque;
    FMD_SCOPE("download.receive", .input = sink->owner.input, .segment = sink->owner.segment);
    FMD_VALUES(length, 0);
    struct fmd_buffer *buffer = &sink->buffer;
    if (sink->error != FMD_OK) {
        return sink->error;
    }
    if (stopped(sink)) {
        return sink->error = FMD_CANCELLED;
    }
    if (length > UINT64_MAX - sink->received ||
        (sink->expected_length != 0 && length > sink->expected_length - sink->received) ||
        (length != 0 && data == NULL)) {
        return sink->error = FMD_HTTP_ERROR;
    }
    if (!consume_bandwidth(sink->session, length)) {
        return sink->error = FMD_CANCELLED;
    }

    const unsigned char *source = data;
    while (length > 0) {
        struct fmd_block *tail = buffer->tail;
        if (tail == NULL || tail->length == tail->capacity) {
            struct fmd_block *block = allocate_block(sink);
            if (block == NULL) {
                return sink->error = FMD_OUT_OF_MEMORY;
            }
            if (tail != NULL) {
                tail->next = block;
            } else {
                buffer->head = block;
            }
            buffer->tail = block;
            tail = block;
        }
        size_t available = tail->capacity - tail->length;
        size_t chunk = length < available ? length : available;
        memcpy(tail->data + tail->length, source, chunk);
        tail->length += chunk;
#ifdef FMD_PROFILE
        buffer->length += chunk;
#endif
        sink->received += chunk;
        if (sink->session->plan->progress != NULL) {
            (void)atomic_fetch_add_explicit(&sink->session->inputs[sink->input_index].retained_bytes, chunk,
                                            memory_order_relaxed);
        }
        source += chunk;
        length -= chunk;
        if (sink->streaming && tail->length == tail->capacity && sink->received < sink->body_length) {
            fmd_lock(&sink->session->mutex);
            struct fmd_input_data *input = &sink->session->inputs[sink->input_index];
            bool requested = input->demand != SIZE_MAX && &input->segments[input->demand] == sink->segment;
            bool empty = sink->segment->published.head == NULL;
            publish(sink, buffer);
            if (requested && empty) {
                fmd_notify_one(&input->payload_ready);
            }
            fmd_unlock(&sink->session->mutex);
        }
    }
    if (sink->session->plan->progress != NULL) {
        uint64_t now = fmd_clock_us();
        if (now - sink->progress_updated_us >= progress_interval_us) {
            fmd_lock(&sink->session->mutex);
            update_transfer_progress(sink, now);
            fmd_unlock(&sink->session->mutex);
        }
    }
    return FMD_OK;
}

static void share_initialization(struct fmd_input_data *input, const struct fmd_ready_segment *original)
{
    if (original->next_initialization_alias == 0) {
        return;
    }
    size_t references = 1;
    for (size_t i = original->next_initialization_alias; i != 0; i = input->segments[i].next_initialization_alias) {
        struct fmd_ready_segment *alias = &input->segments[i];
        alias->published = original->published;
        alias->body_length = original->body_length;
        alias->ready = true;
        ++references;
    }
    for (struct fmd_block *block = original->published.head; block != NULL; block = block->next) {
        block->references = references;
    }
}

static bool small_audio(const struct fmd_input_data *input, const struct fmd_ready_segment *segment)
{
    return input->av && !input->video && segment->input_format == FMD_INPUT_FMP4 &&
        segment->body_length <= FMD_AUDIO_LOOKAHEAD_BYTES;
}

void fmd_download_worker(void *opaque)
{
    struct fmd_session *session = opaque;
    FMD_SCOPE("download");
    struct fmd_work work;
    while (fmd_take_work(session, &work)) {
        FMD_SCOPE("download.segment", .input = fmd_profile_index(session->input_indices, work.input),
                  .segment = work.ordinal + 1);
        const struct fmd_input *input = &session->plan->inputs[work.input];
        const struct fmd_segment *segment = &input->segments[work.ordinal];
        struct fmd_request request = segment->request;
        request.input_index = session->input_indices == NULL ? work.input : session->input_indices[work.input];
        request.segment_index = segment->has_segment_id ? segment->segment_id : work.ordinal;
        request.http_options = session->plan->http_options;
        struct fmd_ready_segment *ready = &session->inputs[work.input].segments[work.ordinal];
        bool can_stream = !segment->initialization && session->inputs[work.input].cenc.key == NULL &&
            (ready->input_format == FMD_INPUT_MPEGTS ||
            ready->input_format == FMD_INPUT_FMP4);
        if (can_stream && !request.has_range) {
            request.probe_range = true;
        }
        struct transfer_sink sink = {
            .session = session, .input_index = work.input, .segment = ready, .can_stream = can_stream,
#ifdef FMD_PROFILE
            .owner = { .input = request.input_index + 1, .segment = work.ordinal + 1 },
#endif
            .expected_length = request.has_range && request.range_length != 0 ? request.range_length :
                request.expected_length
        };
        if (session->plan->progress != NULL) {
            sink.progress_updated_us = fmd_clock_us();
        }
        struct fmd_receiver receiver = { .context = &sink, .begin = begin_body, .write = append_body,
                                         .is_cancelled = stopped, .reset = reset_sink };
        struct fmd_error error = {0};
        struct fmd_header *owned = NULL;
        enum fmd_status status = fmd_prepare_request(&request, &session->plan->http, &input->http, &owned) ?
            fmd_fetch_segment(session, work.input, &request, &receiver, &error) :
            fmd_fail(&error, FMD_OUT_OF_MEMORY, "Could not merge HTTP request metadata");
        free(owned);
        if (sink.error != FMD_OK) {
            status = fmd_fail(&error, sink.error, "Could not receive segment body");
        } else if (status == FMD_OK && (sink.received == 0 ||
                   (sink.expected_length != 0 && sink.received != sink.expected_length))) {
            status = fmd_fail(&error, FMD_HTTP_ERROR, "Segment body length does not match the request");
        }
        fmd_lock(&session->mutex);
        if (!fmd_session_cancelled(session)) {
            if (status == FMD_OK) {
                if (session->plan->progress != NULL) {
                    update_transfer_progress(&sink, fmd_clock_us());
                }
                sink.body_length = sink.received;
                publish(&sink, &sink.buffer);
                sink.segment->body_length = sink.received;
                sink.segment->ready = true;
                struct fmd_input_data *state = &session->inputs[work.input];
                if (!segment->initialization && small_audio(state, sink.segment)) {
                    ++session->buffered_audio;
                    session->buffered_audio_bytes += sink.received;
                }
                share_initialization(state, sink.segment);
                ++state->completed;
                while (state->ready_prefix < input->segment_count && state->segments[state->ready_prefix].ready) {
                    if (!input->segments[state->ready_prefix].initialization) {
                        ++state->ready_media;
                    }
                    ++state->ready_prefix;
                }
                session->has_mux_media |= has_input_media(state);
                ++session->completed;
                session->finished_work[session->finished_count++] = work;
                /* Other media completions cannot satisfy this reader. Keep
                 * wakeups for map aliases and WebVTT demand for the tail. */
                if (!can_stream || state->demand == work.ordinal || state->demand == SIZE_MAX) {
                    fmd_notify_one(&state->payload_ready);
                }
                fmd_signal(&session->changed);
            } else {
                session->failure = error;
                session->failure.message[sizeof(session->failure.message) - 1] = '\0';
                session->failure.code = status;
                if (session->failure.message[0] == '\0') {
                    (void)fmd_fail(&session->failure, status, "Segment transport failed");
                }
                fmd_stop_session_locked(session);
            }
        }
        fmd_unlock(&session->mutex);
        FMD_VALUES(sink.received, status);
        fmd_release_payload(session, work.input, sink.buffer.head);
    }
}

static int take(struct fmd_session *session, size_t input_index, size_t ordinal,
                bool wait, bool allow_partial, struct fmd_block **blocks, bool *complete, uint64_t *total_length)
{
    struct fmd_input_data *input = &session->inputs[input_index];
    const struct fmd_input *descriptor = &session->plan->inputs[input_index];
    size_t demand = input->segments[ordinal].input_format == FMD_INPUT_WEBVTT ?
        descriptor->segment_count - 1 : ordinal;
    fmd_lock(&session->mutex);
    while (!fmd_session_cancelled(session)) {
        struct fmd_ready_segment *segment = &input->segments[ordinal];
        if (segment->ready || (allow_partial && segment->published.head != NULL)) {
            *blocks = segment->published.head;
            *complete = segment->ready;
            if (total_length != NULL) {
                *total_length = segment->body_length;
            }
            segment->published = (struct fmd_buffer){0};
            if (input->demand == ordinal) {
                input->demand = SIZE_MAX;
                ++input->demand_generation;
            }
            fmd_unlock(&session->mutex);
            return 1;
        }
        if (input->demand != demand) {
            input->demand = demand;
            ++input->demand_generation;
            /* The scheduler can only act on an unassigned ordinal. A reader
             * waiting for the next block still records demand for publish(). */
            if (input->assigned <= demand) {
                fmd_signal(&session->changed);
            }
        }
        if (!wait) {
            fmd_unlock(&session->mutex);
            return 0;
        }
        FMD_SCOPE("wait.segment", .input = fmd_profile_index(session->input_indices, input_index),
                  .segment = ordinal + 1);
        /* Status zero in earlier traces did not distinguish timeouts. */
        FMD_VALUES(0, 1);
        /* The sole AVIO reader runs on the caller, which must continue polling cancellation. */
        if (allow_partial && session->plan->input_count == 1 && session->plan->is_cancelled != NULL) {
            if (fmd_poll_wait(&input->payload_ready, &session->mutex)) {
                FMD_VALUES(0, 2);
            }
            fmd_unlock(&session->mutex);
            if (fmd_cancelled(session->plan)) {
                return -1;
            }
            fmd_lock(&session->mutex);
        } else {
            fmd_wait(&input->payload_ready, &session->mutex);
        }
    }
    fmd_unlock(&session->mutex);
    return -1;
}

int fmd_take_segment(struct fmd_session *session, size_t input_index, size_t ordinal,
                     bool wait, struct fmd_block **blocks)
{
    bool complete;
    return take(session, input_index, ordinal, wait, false, blocks, &complete, NULL);
}

int fmd_read_segment_blocks(struct fmd_session *session, size_t input, size_t ordinal,
                             bool wait, struct fmd_block **blocks, bool *complete, uint64_t *total_length)
{
    return take(session, input, ordinal, wait, true, blocks, complete, total_length);
}

static void retire_video_size(struct fmd_input_data *input, const struct fmd_input *descriptor, size_t index)
{
    /* A long opening fragment can overestimate later video sizes.
     * Recompute when the maximum leaves the window, or when the
     * backlog shrinks enough to scan it under the session mutex. */
    enum { scan_limit = 2 * FMD_MAX_EXTRA_MEDIA };
    size_t pending = input->assigned - input->consumed_prefix;
    if (input->largest_video_fragment == 0 || pending > scan_limit ||
        (pending != scan_limit && input->segments[index].body_length != input->largest_video_fragment)) {
        return;
    }
    uint64_t largest = 0;
    for (size_t i = input->consumed_prefix; i < input->assigned; ++i) {
        const struct fmd_ready_segment *segment = &input->segments[i];
        if (!descriptor->segments[i].initialization && segment->input_format == FMD_INPUT_FMP4 &&
            segment->body_length > largest) {
            largest = segment->body_length;
        }
    }
    input->largest_video_fragment = largest;
}

void fmd_segment_consumed(struct fmd_session *session, size_t input_index, size_t ordinal)
{
    FMD_SCOPE("reader.consumed", .input = fmd_profile_index(session->input_indices, input_index),
              .segment = ordinal + 1);
    fmd_lock(&session->mutex);
    struct fmd_input_data *input = &session->inputs[input_index];
    const struct fmd_input *descriptor = &session->plan->inputs[input_index];
    input->segments[ordinal].consumed = true;
    while (input->consumed_prefix < descriptor->segment_count && input->segments[input->consumed_prefix].consumed) {
        size_t index = input->consumed_prefix++;
        retire_video_size(input, descriptor, index);
        if (!descriptor->segments[index].initialization) {
            if (small_audio(input, &input->segments[index])) {
                --session->buffered_audio;
                session->buffered_audio_bytes -= input->segments[index].body_length;
            }
            --session->outstanding_media;
        }
    }
    fmd_signal(&session->changed);
    fmd_unlock(&session->mutex);
}
