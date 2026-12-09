#include "fmd_internal.h"

#include <curl/curl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct fmd_transfer {
    CURL *easy;
    struct fmd_buffer *buffer;
    enum fmd_status write_status;
    bool accepted_response;
};

struct fmd_download_cursor {
    size_t input;
    size_t segment;
    size_t remaining;
};

// CURLOPT_WRITEFUNCTION requires char * in the callback type.
// cppcheck-suppress constParameterCallback
static size_t append_body(char *data, size_t size, size_t count, void *context)
{
    struct fmd_transfer *transfer = context;
    struct fmd_buffer *buffer = transfer->buffer;

    if (size != 0 && count > SIZE_MAX / size) {
        transfer->write_status = FMD_OUT_OF_MEMORY;
        return 0;
    }
    size_t length = size * count;
    if (length == 0) {
        return 0;
    }
    if (!transfer->accepted_response) {
        long response = 0;
        if (curl_easy_getinfo(transfer->easy, CURLINFO_RESPONSE_CODE, &response) != CURLE_OK || response != 200) {
            transfer->write_status = FMD_HTTP_ERROR;
            return 0;
        }
        transfer->accepted_response = true;
    }
    if (length > SIZE_MAX - buffer->length) {
        transfer->write_status = FMD_OUT_OF_MEMORY;
        return 0;
    }

    size_t copied = 0;
    while (copied < length) {
        struct fmd_block *tail = buffer->tail;
        if (tail == NULL || tail->length == sizeof(tail->data)) {
            struct fmd_block *block = malloc(sizeof(*block));
            if (block == NULL) {
                transfer->write_status = FMD_OUT_OF_MEMORY;
                return 0;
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
        size_t pending = length - copied;
        size_t chunk = pending < available ? pending : available;
        memcpy(tail->data + tail->length, data + copied, chunk);
        tail->length += chunk;
        buffer->length += chunk;
        copied += chunk;
    }
    return length;
}

static enum fmd_status start_transfer(CURLM *multi, struct fmd_transfer *transfer,
                                      const struct fmd_plan *plan, struct fmd_input_data *inputs,
                                      struct fmd_download_cursor *cursor, struct fmd_error *error)
{
    while (cursor->segment == plan->inputs[cursor->input].url_count) {
        ++cursor->input;
        cursor->segment = 0;
    }
    const char *url = plan->inputs[cursor->input].urls[cursor->segment];
    struct fmd_buffer *buffer = &inputs[cursor->input].segments[cursor->segment];
    CURL *easy = curl_easy_init();
    if (easy == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate an HTTP request");
    }
    *transfer = (struct fmd_transfer){ .easy = easy, .buffer = buffer, .write_status = FMD_OK };

    CURLcode configured;
    if ((configured = curl_easy_setopt(easy, CURLOPT_URL, url)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https")) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_PROXY, "")) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, 60000L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 60L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, append_body)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_WRITEDATA, (void *)transfer)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_PRIVATE, (void *)transfer)) != CURLE_OK) {
        curl_easy_cleanup(easy);
        transfer->easy = NULL;
        enum fmd_status status = configured == CURLE_OUT_OF_MEMORY ? FMD_OUT_OF_MEMORY : FMD_HTTP_ERROR;
        return fmd_fail(error, status, "Could not configure an HTTP request");
    }
    CURLMcode added = curl_multi_add_handle(multi, easy);
    if (added != CURLM_OK) {
        curl_easy_cleanup(easy);
        transfer->easy = NULL;
        enum fmd_status status = added == CURLM_OUT_OF_MEMORY ? FMD_OUT_OF_MEMORY : FMD_HTTP_ERROR;
        return fmd_fail(error, status, "Could not start an HTTP request");
    }
    ++cursor->segment;
    --cursor->remaining;
    return FMD_OK;
}

static enum fmd_status finish_transfer(CURLM *multi, struct fmd_transfer *transfer,
                                       CURLcode result, struct fmd_error *error)
{
    if (transfer->write_status == FMD_OUT_OF_MEMORY || result == CURLE_OUT_OF_MEMORY) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not store an HTTP response");
    }
    long response = 0;
    if (curl_easy_getinfo(transfer->easy, CURLINFO_RESPONSE_CODE, &response) != CURLE_OK) {
        return fmd_fail(error, FMD_HTTP_ERROR, "Could not read the HTTP response status");
    }
    if (response != 0 && response != 200) {
        return fmd_fail(error, FMD_HTTP_ERROR, "The server did not return HTTP 200");
    }
    if (result != CURLE_OK || transfer->write_status != FMD_OK || response != 200) {
        return fmd_fail(error, FMD_HTTP_ERROR, "HTTP transfer failed");
    }
    if (curl_multi_remove_handle(multi, transfer->easy) != CURLM_OK) {
        return fmd_fail(error, FMD_HTTP_ERROR, "Could not detach a completed HTTP request");
    }
    curl_easy_cleanup(transfer->easy);
    transfer->easy = NULL;
    return FMD_OK;
}

static enum fmd_status download_all(CURLM *multi, struct fmd_transfer *transfers, size_t slots,
                                    struct fmd_download_cursor *cursor, const struct fmd_plan *plan,
                                    struct fmd_input_data *inputs, struct fmd_error *error)
{
    for (size_t i = 0; i < slots; ++i) {
        if (fmd_cancelled(plan)) {
            return fmd_fail(error, FMD_CANCELLED, "Download cancelled");
        }
        enum fmd_status status = start_transfer(multi, &transfers[i], plan, inputs, cursor, error);
        if (status != FMD_OK) {
            return status;
        }
    }

    size_t active = slots;
    while (active != 0) {
        if (fmd_cancelled(plan)) {
            return fmd_fail(error, FMD_CANCELLED, "Download cancelled");
        }
        int running = 0;
        CURLMcode performed = curl_multi_perform(multi, &running);
        if (performed != CURLM_OK) {
            enum fmd_status status = performed == CURLM_OUT_OF_MEMORY ? FMD_OUT_OF_MEMORY : FMD_HTTP_ERROR;
            return fmd_fail(error, status, "HTTP event processing failed");
        }

        bool started_request = false;
        int queued = 0;
        CURLMsg *message;
        while ((message = curl_multi_info_read(multi, &queued)) != NULL) {
            if (message->msg != CURLMSG_DONE) {
                continue;
            }
            if (fmd_cancelled(plan)) {
                return fmd_fail(error, FMD_CANCELLED, "Download cancelled");
            }
            char *context = NULL;
            if (curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &context) != CURLE_OK || context == NULL) {
                return fmd_fail(error, FMD_HTTP_ERROR, "Could not identify a completed HTTP request");
            }
            struct fmd_transfer *transfer = (struct fmd_transfer *)context;
            enum fmd_status status = finish_transfer(multi, transfer, message->data.result, error);
            if (status != FMD_OK) {
                return status;
            }
            --active;
            if (cursor->remaining != 0) {
                status = start_transfer(multi, transfer, plan, inputs, cursor, error);
                if (status != FMD_OK) {
                    return status;
                }
                ++active;
                started_request = true;
            }
        }

        if (active != 0 && !started_request) {
            CURLMcode polled = curl_multi_poll(multi, NULL, 0, 100, NULL);
            if (polled != CURLM_OK) {
                enum fmd_status status = polled == CURLM_OUT_OF_MEMORY ? FMD_OUT_OF_MEMORY : FMD_HTTP_ERROR;
                return fmd_fail(error, status, "HTTP event polling failed");
            }
        }
    }
    return FMD_OK;
}

enum fmd_status fmd_download(const struct fmd_plan *plan, struct fmd_input_data *inputs, struct fmd_error *error)
{
    struct fmd_download_cursor cursor = { 0 };
    for (size_t i = 0; i < plan->input_count; ++i) {
        size_t count = plan->inputs[i].url_count;
        if (count > SIZE_MAX - cursor.remaining) {
            return fmd_fail(error, FMD_INVALID_ARGUMENT, "Too many segment URLs");
        }
        cursor.remaining += count;
    }
    if (cursor.remaining == 0) {
        return FMD_OK;
    }
    size_t slots = plan->parallelism == 0 ? 4 : plan->parallelism;
    if (slots > cursor.remaining) {
        slots = cursor.remaining;
    }
    if (slots > SIZE_MAX / sizeof(struct fmd_transfer)) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Too many concurrent HTTP requests");
    }
    struct fmd_transfer *transfers = calloc(slots, sizeof(*transfers));
    if (transfers == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate HTTP request slots");
    }
    CURLM *multi = curl_multi_init();
    if (multi == NULL) {
        free(transfers);
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate the HTTP event loop");
    }

    enum fmd_status status = download_all(multi, transfers, slots, &cursor, plan, inputs, error);
    for (size_t i = 0; i < slots; ++i) {
        if (transfers[i].easy != NULL && curl_multi_remove_handle(multi, transfers[i].easy) != CURLM_OK && status == FMD_OK) {
            status = fmd_fail(error, FMD_HTTP_ERROR, "Could not detach an HTTP request");
        }
    }
    if (curl_multi_cleanup(multi) != CURLM_OK && status == FMD_OK) {
        status = fmd_fail(error, FMD_HTTP_ERROR, "Could not close the HTTP event loop");
    }
    for (size_t i = 0; i < slots; ++i) {
        if (transfers[i].easy != NULL) {
            curl_easy_cleanup(transfers[i].easy);
        }
    }
    free(transfers);
    return status;
}
