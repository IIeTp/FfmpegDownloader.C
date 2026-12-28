#include "fmd_internal.h"
#include <stdlib.h>

struct schedule_priority {
    size_t input;
    size_t budget;
};

struct seconds {
    int64_t ticks;
    int64_t scale;
};

static int compare_time(struct seconds a, struct seconds b)
{
    signed _BitInt(128) left = (signed _BitInt(128))a.ticks * b.scale;
    signed _BitInt(128) right = (signed _BitInt(128))b.ticks * a.scale;
    return (left > right) - (left < right);
}

static struct seconds projected(const struct fmd_input_data *input)
{
    int64_t end = input->assigned == 0 ? input->start_ticks : input->segments[input->assigned - 1].end_ticks;
    return (struct seconds){end, input->timescale};
}

static void observe_consumption(struct fmd_session *session)
{
    for (size_t index = 0; index < session->plan->input_count; ++index) {
        struct fmd_input_data *input = &session->inputs[index];
        if (!input->av || input->ended) {
            continue;
        }
        int64_t minimum = INT64_MAX;
        bool unstarted = false;
        for (size_t track = 0; track < session->plan->track_count; ++track) {
            const struct fmd_track *descriptor = &session->plan->tracks[track];
            const struct fmd_track_state *state = &session->track_states[track];
            if (descriptor->input_index == index && descriptor->type != FMD_SUBTITLE && !state->ended) {
                unstarted |= !state->started;
                if (state->started && state->accepted_end < minimum) {
                    minimum = state->accepted_end;
                }
            }
        }
        if (!unstarted && minimum != INT64_MAX) {
            struct seconds accepted = {minimum, 1000000};
            struct seconds horizon = projected(input);
            struct seconds previous = {input->observed_ticks, input->observed_scale};
            if (compare_time(accepted, horizon) > 0) {
                accepted = horizon;
            }
            if (compare_time(accepted, previous) > 0) {
                input->observed_ticks = accepted.ticks;
                input->observed_scale = accepted.scale;
            }
        }
    }
}

static size_t requests_in_input(const struct fmd_session *session, size_t input)
{
    return session->plan->inputs[input].segment_count - session->inputs[input].initialization_aliases;
}

static struct schedule_priority percentage_priority(const struct fmd_session *session, size_t slots)
{
    size_t low = SIZE_MAX;
    size_t high = SIZE_MAX;
    for (size_t i = 0; i < session->plan->input_count; ++i) {
        if (!session->inputs[i].av) {
            continue;
        }
        if (low == SIZE_MAX) {
            low = i;
            high = i;
            continue;
        }
        unsigned _BitInt(128) finished = session->inputs[i].completed;
        unsigned _BitInt(128) total = requests_in_input(session, i);
        if (finished * requests_in_input(session, high) > total * session->inputs[high].completed) {
            high = i;
        } else if (finished * requests_in_input(session, low) < total * session->inputs[low].completed) {
            low = i;
        }
    }
    if (low == SIZE_MAX || low == high) {
        return (struct schedule_priority){SIZE_MAX, 0};
    }
    unsigned _BitInt(128) max_total = requests_in_input(session, high);
    unsigned _BitInt(128) gap = (unsigned _BitInt(128))session->inputs[high].completed *
        requests_in_input(session, low) - max_total * session->inputs[low].completed;
    unsigned _BitInt(128) needed = (gap + max_total - 1) / max_total;
    return (struct schedule_priority){low, needed < slots ? (size_t)needed : slots};
}

static bool sooner(const struct fmd_session *session, size_t candidate, size_t current)
{
    if (current == SIZE_MAX) {
        return true;
    }
    const struct fmd_input_data *a = &session->inputs[candidate];
    const struct fmd_input_data *b = &session->inputs[current];
    return a->segments[a->assigned].order < b->segments[b->assigned].order;
}

static size_t single_video(const struct fmd_session *session)
{
    size_t index = SIZE_MAX;
    for (size_t i = 0; i < session->plan->input_count; ++i) {
        if (session->inputs[i].video) {
            if (index != SIZE_MAX) { return SIZE_MAX; }
            index = i;
        }
    }
    return index;
}

static size_t audio_allowance(const struct fmd_input_data *video, size_t count, size_t slots, size_t positions)
{
    size_t budget = 16 * 1024 * 1024;
    uint64_t bytes = video->largest_video_fragment;
    if (bytes == 0 || video->assigned == 0 || video->assigned == count) {
        return 0;
    }
    size_t half = slots / 2;
    size_t assigned = video->segments[video->assigned - 1].media_assigned;
    size_t consumed = video->consumed_prefix == 0 ? 0 :
        video->segments[video->consumed_prefix - 1].media_assigned;
    size_t pending = assigned - consumed;
    if (half >= 2 && pending >= half) {
        /* Large fragments can leave half the workers idle for repeated
         * windows. Require two windows of video before spending more RAM. */
        bool large = bytes > budget / half;
        bool extend = large && video->segments[count - 1].media_assigned / 2 >= slots;
        if (extend) {
            budget *= 2;
        }
        /* Count video beyond its existing half-window, including the next
         * request as video. Keep the conservative charge on short plans. */
        size_t extra = pending - half + 1;
        if ((!large || extend) && extra < positions) {
            positions = extra;
        }
    }
    return bytes <= budget / positions ? budget - (size_t)bytes * positions : 0;
}

static bool window_full(const struct fmd_session *session, size_t slots)
{
    size_t window = slots < 2 ? 2 : slots;
    if (session->outstanding_media < window) {
        return false;
    }
    size_t extra = session->outstanding_media - window;
    if (slots < 2 || !session->has_timeline || session->plan->input_count < 2 ||
        extra >= slots || extra >= FMD_MAX_EXTRA_MEDIA || extra >= session->buffered_audio) {
        return true;
    }
    /* Charge every extra position at least one mean audio fragment.
     * Price video at the largest known fragment still pending. */
    size_t positions = extra + 1;
    size_t allowance = extra < slots / 2 && extra < 10 ? FMD_AUDIO_LOOKAHEAD_BYTES : 0;
    size_t index = single_video(session);
    if (index != SIZE_MAX) {
        const struct fmd_input_data *video = &session->inputs[index];
        size_t remaining = audio_allowance(video, session->plan->inputs[index].segment_count, slots, positions);
        if (remaining > allowance) {
            allowance = remaining;
        }
    }
    return positions * session->buffered_audio_bytes > (unsigned _BitInt(128))session->buffered_audio * allowance;
}

static size_t choose_input(const struct fmd_session *session, size_t slots,
                           struct schedule_priority *preferred, enum fmd_dispatch_reason *reason)
{
    size_t demand = SIZE_MAX;
    size_t initialization = SIZE_MAX;
    size_t first = SIZE_MAX;
    size_t best = SIZE_MAX;
    for (size_t i = 0; i < session->plan->input_count; ++i) {
        const struct fmd_input_data *input = &session->inputs[i];
        if (input->assigned == session->plan->inputs[i].segment_count) {
            continue;
        }
        if (!input->ended && input->demand != SIZE_MAX && input->assigned <= input->demand && sooner(session, i, demand)) {
            demand = i;
        }
        if (session->plan->inputs[i].segments[input->assigned].initialization && sooner(session, i, initialization)) {
            initialization = i;
        }
        if (sooner(session, i, first)) {
            first = i;
        }
        if (session->has_timeline && input->av && !input->ended) {
            int order = best == SIZE_MAX ? -1 : compare_time(projected(input), projected(&session->inputs[best]));
            if (order == 0) {
                const struct fmd_input_data *previous = &session->inputs[best];
                order = compare_time((struct seconds){input->observed_ticks, input->observed_scale},
                                     (struct seconds){previous->observed_ticks, previous->observed_scale});
            }
            if (order < 0 || (order == 0 && sooner(session, i, best))) {
                best = i;
            }
        }
    }
    if (demand != SIZE_MAX) {
        *reason = FMD_DISPATCH_DEMAND;
        return demand;
    }
    if (initialization != SIZE_MAX) {
        *reason = FMD_DISPATCH_INITIALIZATION;
        return initialization;
    }
    *reason = FMD_DISPATCH_NORMAL;
    if (window_full(session, slots)) {
        return SIZE_MAX;
    }
    if (session->has_timeline) {
        if (best != SIZE_MAX) {
            *reason = FMD_DISPATCH_TIMELINE;
        }
        return best == SIZE_MAX ? first : best;
    }
    if (preferred->budget != 0 &&
        session->inputs[preferred->input].assigned < session->plan->inputs[preferred->input].segment_count) {
        --preferred->budget;
        *reason = FMD_DISPATCH_PERCENTAGE;
        return preferred->input;
    }
    preferred->budget = 0;
    return first;
}

static size_t prepare_order(struct fmd_session *session)
{
    size_t count = session->plan->input_count;
    size_t *next = calloc(count, sizeof(*next));
    if (next == NULL) {
        return SIZE_MAX;
    }
    size_t order = 0;
    for (size_t i = 0; i < count; ++i) {
        if (session->plan->inputs[i].segments[0].initialization) {
            session->inputs[i].segments[0].order = order++;
            next[i] = 1;
        }
    }
    while (order < session->work_count) {
        for (size_t i = 0; i < count; ++i) {
            const struct fmd_input *input = &session->plan->inputs[i];
            size_t ordinal = next[i];
            if (ordinal == input->segment_count) {
                continue;
            }
            if (input->segments[ordinal].initialization) {
                session->inputs[i].segments[ordinal++].order = order++;
            }
            session->inputs[i].segments[ordinal++].order = order++;
            next[i] = ordinal;
        }
    }
    free(next);
    return order;
}

static void report_work(struct fmd_session *session, struct fmd_work work, enum fmd_dispatch_reason reason,
                        bool dispatched)
{
    if (session->plan->progress == NULL) {
        return;
    }
    const struct fmd_input *input = &session->plan->inputs[work.input];
    const struct fmd_segment *segment = &input->segments[work.ordinal];
    struct fmd_progress progress = {
        .stage = FMD_DOWNLOADING,
        .input_index = work.input, .segment_index = segment->has_segment_id ? segment->segment_id : work.ordinal,
        .assigned = session->inputs[work.input].assigned_requests, .completed = session->inputs[work.input].completed,
        .total = requests_in_input(session, work.input), .segment_sequence = segment->sequence, .reason = reason, .dispatched = dispatched
    };
    fmd_emit_progress(session, &progress, !dispatched);
}

bool fmd_runtime_settings_valid(struct fmd_runtime_settings snapshot)
{
    return snapshot.override_bandwidth || snapshot.bandwidth_bytes_per_second == 0;
}

static size_t update_parallelism(struct fmd_session *session)
{
    const struct fmd_plan *plan = session->plan;
    size_t slots = plan->parallelism == 0 ? 4 : plan->parallelism;
    if (plan->runtime_settings == NULL && plan->runtime_override == NULL) {
        return slots;
    }
    if (plan->runtime_settings != NULL) {
        struct fmd_runtime_settings live = plan->runtime_settings(plan->runtime_context);
        if (!fmd_runtime_settings_valid(live)) {
            return 0;
        }
        if (!session->runtime_initialized || live.generation > session->runtime_snapshot.generation) {
            session->runtime_initialized = true;
            session->runtime_snapshot = live;
        } else if (live.generation == session->runtime_snapshot.generation &&
                   (live.parallelism != session->runtime_snapshot.parallelism ||
                    live.override_bandwidth != session->runtime_snapshot.override_bandwidth ||
                    live.bandwidth_bytes_per_second != session->runtime_snapshot.bandwidth_bytes_per_second)) {
            return 0;
        }
    }
    struct fmd_runtime_settings snapshot = session->runtime_snapshot;
    const struct fmd_runtime_settings *override = plan->runtime_override;
    if (override != NULL) {
        if (!fmd_runtime_settings_valid(*override)) {
            return 0;
        }
        if (override->parallelism != 0) {
            snapshot.parallelism = override->parallelism;
        }
        if (override->override_bandwidth) {
            snapshot.override_bandwidth = true;
            snapshot.bandwidth_bytes_per_second = override->bandwidth_bytes_per_second;
        }
    }
    uint64_t bandwidth = snapshot.override_bandwidth ? snapshot.bandwidth_bytes_per_second : plan->bandwidth_bytes_per_second;
    if (atomic_load_explicit(&session->bandwidth, memory_order_relaxed) != bandwidth) {
        fmd_lock(&session->mutex);
        atomic_store_explicit(&session->bandwidth, bandwidth, memory_order_relaxed);
        ++session->bandwidth_generation;
        fmd_signal(&session->changed);
        fmd_unlock(&session->mutex);
    }
    return snapshot.parallelism == 0 ? slots : snapshot.parallelism;
}

static bool ensure_workers(struct fmd_session *session, size_t slots)
{
    size_t requests = session->work_count - session->initialization_aliases;
    if (slots > requests) {
        slots = requests;
    }
    if (slots <= session->worker_count) {
        return true;
    }
    FMD_SCOPE("scheduler.grow");
    if (slots > session->worker_capacity) {
        if (slots > SIZE_MAX / sizeof(*session->workers)) {
            return false;
        }
        fmd_thread *workers = realloc(session->workers, slots * sizeof(*workers));
        if (workers == NULL) {
            return false;
        }
        session->workers = workers;
        session->worker_capacity = slots;
    }
    while (session->worker_count < slots && !fmd_session_cancelled(session)) {
        if (!fmd_thread_start(&session->workers[session->worker_count], &session->download_call)) {
            return false;
        }
        ++session->worker_count;
    }
    return true;
}

static size_t fmp4_startup_requests(const struct fmd_session *session, size_t slots)
{
    const struct fmd_input_data *video = &session->inputs[0];
    if (slots < 2 || !session->has_timeline || !video->video || video->cenc.key != NULL ||
        video->first_media != 1 || video->segments[0].input_format != FMD_INPUT_FMP4) {
        return 0;
    }
    if (session->plan->input_count == 1) {
        return 2;
    }
    if (slots < 4 || session->plan->input_count != 2) {
        return 0;
    }
    const struct fmd_input_data *audio = &session->inputs[1];
    return audio->av && !audio->video && audio->cenc.key == NULL && audio->first_media == 1 &&
        audio->segments[0].input_format == FMD_INPUT_FMP4 ? 4 : 0;
}

static void schedule(void *opaque)
{
    struct fmd_session *session = opaque;
    FMD_SCOPE("scheduler");
    bool downloaded = false;
    for (;;) {
        fmd_lock(&session->mutex);
        uint64_t event = session->runtime_event;
        fmd_unlock(&session->mutex);
        size_t slots = update_parallelism(session);
        /* Dispatch the first media request while starting the other workers.
         * It can reuse the playlist connection. Do not wait for a response or
         * sample a live runtime callback an extra time during startup. */
        bool starting = session->work_write == 0 && session->plan->runtime_settings == NULL;
        bool start_first = starting && slots > 1 &&
            session->plan->input_count == 1 && session->work_count > 1 &&
            !session->plan->inputs[0].segments[0].initialization;
        /* Queue the maps and first media for one fMP4 video input with
         * optional separate audio. Let video reuse a warm connection while
         * the maps arrive in parallel. Keep dispatch callbacks in order. */
        size_t startup = starting ? fmp4_startup_requests(session, slots) : 0;
        if (start_first) {
            slots = 1;
        }
        bool workers = startup != 0 || (slots != 0 && ensure_workers(session, slots));
        fmd_lock(&session->mutex);
        if (fmd_session_cancelled(session)) {
            break;
        }
        if (!workers) {
            (void)fmd_fail(&session->failure, slots == 0 ? FMD_RUNTIME_ERROR : FMD_SYSTEM_ERROR,
                           slots == 0 ? "Invalid runtime settings or conflicting generation" : "Could not start download workers");
            fmd_stop_session_locked(session);
            break;
        }
        if (session->finished_read < session->finished_count) {
            --session->active_count;
            report_work(session, session->finished_work[session->finished_read++], FMD_DISPATCH_NORMAL, false);
        }
        if (session->progress_pending) {
            fmd_report_stage_locked(session, FMD_DOWNLOADING);
        }
        struct schedule_priority preferred = {SIZE_MAX, 0};
        if (!session->has_timeline && session->active_count < slots) {
            preferred = percentage_priority(session, slots - session->active_count);
        }
        size_t limit = startup != 0 ? startup : slots;
        while (!fmd_session_cancelled(session) && session->remaining_to_assign != 0 && session->active_count < limit) {
            if (session->has_timeline) {
                observe_consumption(session);
            }
            enum fmd_dispatch_reason reason;
            size_t index = choose_input(session, slots, &preferred, &reason);
            if (index == SIZE_MAX) {
                break;
            }
            struct fmd_input_data *input = &session->inputs[index];
            struct fmd_work work = {index, input->assigned++};
            if (--session->remaining_to_assign == 0) {
                /* No future work, including when the last ordinal is an initialization alias. */
                fmd_signal(&session->work_ready);
            }
            if (input->segments[work.ordinal].initialization_alias) {
                continue;
            }
            ++input->assigned_requests;
            if (!session->plan->inputs[index].segments[work.ordinal].initialization) {
                ++session->outstanding_media;
            }
            FMD_SCOPE("scheduler.dispatch", .input = fmd_profile_index(session->input_indices, index),
                      .segment = work.ordinal + 1);
            FMD_VALUES(0, reason);
            ++session->active_count;
            FMD_QUEUE(slots, session);
            size_t position = session->work_write++;
            if (startup != 0 && index == 0 && work.ordinal == 1) {
                session->assigned_work[position] = session->assigned_work[0];
                position = 0;
            }
            session->assigned_work[position] = work;
            if (session->remaining_to_assign != 0) {
                fmd_notify_one(&session->work_ready);
            }
            report_work(session, work, reason, true);
        }
        downloaded = session->remaining_to_assign == 0 && session->active_count == 0;
        if (fmd_session_cancelled(session) || downloaded) {
            break;
        }
        if (!start_first && startup == 0 && session->finished_read == session->finished_count &&
            session->runtime_event == event && !session->progress_pending) {
            FMD_SCOPE(session->active_count < slots && session->remaining_to_assign ? "wait.window" : "wait.scheduler");
            FMD_QUEUE(slots, session);
            if (session->plan->runtime_settings == NULL || session->runtime_watched) {
                fmd_wait(&session->changed, &session->mutex);
            } else {
                fmd_poll_wait(&session->changed, &session->mutex);
            }
        }
        fmd_unlock(&session->mutex);
    }
    fmd_unlock(&session->mutex);
    if (downloaded && !fmd_session_cancelled(session)) {
        fmd_report_stage(session, FMD_FINALIZING);
    }
}

static void notify_runtime(void *context)
{
    struct fmd_session *session = context;
    fmd_lock(&session->mutex);
    ++session->runtime_event;
    fmd_signal(&session->changed);
    fmd_unlock(&session->mutex);
}

bool fmd_session_cancelled(struct fmd_session *session)
{
    return atomic_load_explicit(&session->stopped, memory_order_acquire);
}

void fmd_stop_session_locked(struct fmd_session *session)
{
    atomic_store_explicit(&session->stopped, true, memory_order_release);
    fmd_signal(&session->changed);
    if (session->work_ready_initialized) {
        fmd_signal(&session->work_ready);
    }
    for (size_t i = 0; i < session->payload_conditions; ++i) {
        fmd_notify_one(&session->inputs[i].payload_ready);
    }
    if (session->mux_result_ready != NULL) {
        fmd_notify_one(session->mux_result_ready);
    }
}

void fmd_stop_session(struct fmd_session *session)
{
    fmd_lock(&session->mutex);
    fmd_stop_session_locked(session);
    fmd_unlock(&session->mutex);
}

enum fmd_status fmd_start_downloads(struct fmd_session *session, struct fmd_error *error)
{
    size_t requests = session->work_count - session->initialization_aliases;
    if (requests > SIZE_MAX / sizeof(*session->assigned_work) || prepare_order(session) == SIZE_MAX) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate playlist order");
    }
    session->assigned_work = calloc(requests, sizeof(*session->assigned_work));
    session->finished_work = calloc(requests, sizeof(*session->finished_work));
    if (session->assigned_work == NULL || session->finished_work == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate download queues");
    }
    if (!fmd_condition_init(&session->work_ready)) {
        return fmd_fail(error, FMD_SYSTEM_ERROR, "Could not initialize download notification");
    }
    session->work_ready_initialized = true;
    for (size_t i = 0; i < session->plan->input_count; ++i) {
        if (!fmd_condition_init(&session->inputs[i].payload_ready)) {
            return fmd_fail(error, FMD_SYSTEM_ERROR, "Could not initialize segment notification");
        }
        ++session->payload_conditions;
    }
    if (session->plan->watch_runtime != NULL) {
        enum fmd_status status = session->plan->watch_runtime(session->plan->runtime_context, notify_runtime, session);
        if (status != FMD_OK) {
            return fmd_fail(error, FMD_RUNTIME_ERROR, "Could not subscribe to runtime settings");
        }
        session->runtime_watched = true;
    }
    session->download_call = (struct fmd_thread_call){fmd_download_worker, session};
    session->scheduler_call = (struct fmd_thread_call){schedule, session};
    if (!fmd_thread_start(&session->scheduler_thread, &session->scheduler_call)) {
        return fmd_fail(error, FMD_SYSTEM_ERROR, "Could not start download scheduler");
    }
    session->scheduler_started = true;
    return FMD_OK;
}

bool fmd_take_work(struct fmd_session *session, struct fmd_work *work)
{
    fmd_lock(&session->mutex);
    while (session->work_read == session->work_write && !fmd_session_cancelled(session) &&
           session->remaining_to_assign != 0) {
        FMD_SCOPE("wait.work");
        fmd_wait(&session->work_ready, &session->mutex);
    }
    bool ready = !fmd_session_cancelled(session) && session->work_read != session->work_write;
    if (ready) {
        *work = session->assigned_work[session->work_read++];
    }
    fmd_unlock(&session->mutex);
    return ready;
}

enum fmd_status fmd_finish_downloads(struct fmd_session *session, enum fmd_status status,
                                     struct fmd_error *error)
{
    if (status != FMD_OK) {
        fmd_stop_session(session);
    }
    if (session->scheduler_started) {
        if (status == FMD_OK) {
            fmd_lock(&session->mutex);
            if (session->completed != session->work_count - session->initialization_aliases) {
                status = fmd_fail(error, FMD_MEDIA_ERROR, "Demux ended before all segments were supplied");
                fmd_stop_session_locked(session);
            }
            fmd_unlock(&session->mutex);
        }
        fmd_thread_join(session->scheduler_thread);
    }
    if (session->runtime_watched) {
        session->plan->unwatch_runtime(session->plan->runtime_context, session);
    }
    for (size_t i = 0; i < session->worker_count; ++i) {
        fmd_thread_join(session->workers[i]);
    }
    fmd_release_spares(session);
    while (session->payload_conditions != 0) {
        fmd_condition_destroy(&session->inputs[--session->payload_conditions].payload_ready);
    }
    if (session->failure.code != FMD_OK) {
        if (error != NULL) {
            *error = session->failure;
        }
        status = session->failure.code;
    }
    if (session->work_ready_initialized) {
        fmd_condition_destroy(&session->work_ready);
        session->work_ready_initialized = false;
    }
    free(session->workers);
    free(session->assigned_work);
    free(session->finished_work);
    return status;
}
