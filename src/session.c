#include "fmd_internal.h"

#include <stdlib.h>
#include <string.h>

enum fmd_status fmd_fail(struct fmd_error *error, enum fmd_status status, const char *message)
{
    if (error != NULL) {
        error->code = status;
        (void)snprintf(error->message, sizeof(error->message), "%s", message);
    }
    return status;
}

bool fmd_cancelled(const struct fmd_plan *plan)
{
    return plan->is_cancelled != NULL && plan->is_cancelled(plan->cancel_context);
}

bool fmd_valid_request(const struct fmd_request *request)
{
    const char *url = request->url;
    if (url == NULL) {
        return false;
    }
    const char *authority;
    if (strncmp(url, "https://", 8) == 0) {
        authority = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        authority = url + 7;
    } else {
        return false;
    }
    size_t authority_length = strcspn(authority, "/?#");
    if (authority_length == 0 || memchr(authority, '@', authority_length) != NULL) {
        return false;
    }
    for (const unsigned char *cursor = (const unsigned char *)authority; *cursor != '\0'; ++cursor) {
        if (*cursor <= ' ' || *cursor == 127 || *cursor == '\\' || *cursor == '#') {
            return false;
        }
    }
    if (!request->has_range) {
        return request->range_offset == 0 && request->range_length == 0;
    }
    return request->range_length != 0 && request->range_offset <= UINT64_MAX - (request->range_length - 1);
}

static bool valid_plan(const struct fmd_plan *plan)
{
    if (plan == NULL || plan->output_path == NULL || *plan->output_path == '\0' ||
        plan->inputs == NULL || plan->input_count == 0 || plan->tracks == NULL || plan->track_count == 0 ||
        plan->input_count > SIZE_MAX / sizeof(struct fmd_input_data) ||
        plan->transport == NULL || plan->transport->fetch == NULL) {
        return false;
    }

    size_t work_count = 0;
    for (size_t i = 0; i < plan->input_count; i++) {
        const struct fmd_input *input = &plan->inputs[i];
        if (input->segments == NULL || input->segment_count == 0 ||
            input->segment_count > SIZE_MAX / sizeof(struct fmd_ready_segment) ||
            input->segment_count > SIZE_MAX - work_count ||
            (input->format != FMD_INPUT_AUTO && input->format != FMD_INPUT_MPEGTS && input->format != FMD_INPUT_FMP4)) {
            return false;
        }
        work_count += input->segment_count;
        int64_t end_us = 0;
        for (size_t j = 0; j < input->segment_count; ++j) {
            const struct fmd_segment *segment = &input->segments[j];
            if (!fmd_valid_request(&segment->request) || segment->duration_us < 0 ||
                segment->duration_us > INT64_MAX - end_us ||
                (segment->initialization && (j != 0 || input->segment_count == 1 || segment->duration_us != 0))) {
                return false;
            }
            end_us += segment->duration_us;
        }
    }
    for (size_t i = 0; i < plan->track_count; i++) {
        const struct fmd_track *track = &plan->tracks[i];
        if (track->input_index >= plan->input_count || track->stream_index < -1 ||
            (track->type != FMD_VIDEO && track->type != FMD_AUDIO)) {
            return false;
        }
    }
    for (size_t i = 0; i < plan->input_count; i++) {
        size_t track = 0;
        while (track < plan->track_count && plan->tracks[track].input_index != i) {
            track++;
        }
        if (track == plan->track_count) {
            return false;
        }
    }
    return true;
}

static void release_inputs(const struct fmd_plan *plan, struct fmd_input_data *inputs, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (inputs[i].segments == NULL) {
            continue;
        }
        for (size_t j = 0; j < plan->inputs[i].segment_count; j++) {
            fmd_release_blocks(inputs[i].segments[j].head);
        }
        free(inputs[i].segments);
    }
    free(inputs);
}

int64_t fmd_demand_clock(const struct fmd_session *session, size_t input)
{
    return atomic_load_explicit(&session->inputs[input].mux_end_us, memory_order_relaxed);
}

enum fmd_status fmd_run(const struct fmd_plan *plan, struct fmd_error *error)
{
    if (!valid_plan(plan)) {
        return fmd_fail(error, FMD_INVALID_ARGUMENT, "Invalid download plan");
    }
    if (fmd_cancelled(plan)) {
        return fmd_fail(error, FMD_CANCELLED, "Cancelled");
    }
    const size_t input_count = plan->input_count;
    struct fmd_input_data *inputs = calloc(input_count, sizeof(*inputs));
    if (inputs == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate input state");
    }

    struct fmd_session session = { .plan = plan, .inputs = inputs, .has_timeline = true };
    atomic_init(&session.stopped, false);
    if (!fmd_sync_init(&session.mutex, &session.changed)) {
        free(inputs);
        return fmd_fail(error, FMD_SYSTEM_ERROR, "Could not initialize download synchronization");
    }
    enum fmd_status status = FMD_OK;
    for (size_t i = 0; i < input_count; i++) {
        const struct fmd_input *input = &plan->inputs[i];
        size_t count = input->segment_count;
        inputs[i].segments = calloc(count, sizeof(*inputs[i].segments));
        if (inputs[i].segments == NULL) {
            status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate segment state");
            break;
        }
        inputs[i].demand = SIZE_MAX;
        inputs[i].first_media = input->segments[0].initialization ? 1 : 0;
        atomic_init(&inputs[i].mux_end_us, 0);
        int64_t end_us = 0;
        for (size_t index = 0; index < count; ++index) {
            int64_t duration = input->segments[index].duration_us;
            end_us += duration;
            inputs[i].segments[index].end_us = end_us;
            if (index >= inputs[i].first_media && duration == 0) {
                session.has_timeline = false;
            }
        }
        session.work_count += count;
    }
    if (status == FMD_OK) {
        session.remaining_to_assign = session.work_count;
        status = fmd_publish_mux(&session, error);
    }
    fmd_sync_destroy(&session.mutex, &session.changed);
    release_inputs(plan, inputs, input_count);
    return status == FMD_OK ? fmd_fail(error, FMD_OK, "") : status;
}
