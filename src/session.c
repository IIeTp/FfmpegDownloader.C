#include "fmd_internal.h"

#include <curl/curl.h>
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

enum fmd_status fmd_init(struct fmd_error *error)
{
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        return fmd_fail(error, FMD_HTTP_ERROR, "Could not initialize libcurl");
    }
    return fmd_fail(error, FMD_OK, "");
}

void fmd_cleanup(void)
{
    curl_global_cleanup();
}

static bool supported_url(const char *url)
{
    return url != NULL && (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0);
}

static bool valid_plan(const struct fmd_plan *plan)
{
    if (plan == NULL || plan->output_path == NULL || *plan->output_path == '\0' ||
        plan->inputs == NULL || plan->input_count == 0 || plan->tracks == NULL || plan->track_count == 0 ||
        plan->input_count > SIZE_MAX / sizeof(struct fmd_input_data)) {
        return false;
    }

    size_t url_count = 0;
    for (size_t i = 0; i < plan->input_count; i++) {
        const struct fmd_input *input = &plan->inputs[i];
        if (input->urls == NULL || input->url_count == 0 || input->url_count > SIZE_MAX / sizeof(struct fmd_buffer) ||
            input->url_count > SIZE_MAX - url_count) {
            return false;
        }
        url_count += input->url_count;
        for (size_t j = 0; j < input->url_count; j++) {
            if (!supported_url(input->urls[j])) {
                return false;
            }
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

static void release_inputs(struct fmd_input_data *inputs, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        for (size_t j = 0; j < inputs[i].segment_count; j++) {
            struct fmd_block *block = inputs[i].segments[j].head;
            while (block != NULL) {
                struct fmd_block *next = block->next;
                free(block);
                block = next;
            }
        }
        free(inputs[i].segments);
    }
    free(inputs);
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

    enum fmd_status status = FMD_OK;
    for (size_t i = 0; i < input_count; i++) {
        size_t count = plan->inputs[i].url_count;
        inputs[i].segments = calloc(count, sizeof(*inputs[i].segments));
        if (inputs[i].segments == NULL) {
            status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate segment state");
            break;
        }
        inputs[i].segment_count = count;
    }
    if (status == FMD_OK) {
        status = fmd_download(plan, inputs, error);
    }
    if (status == FMD_OK) {
        status = fmd_publish_mux(plan, inputs, error);
    }
    release_inputs(inputs, input_count);
    return status == FMD_OK ? fmd_fail(error, FMD_OK, "") : status;
}
