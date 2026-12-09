#include "curl_transport.h"

#include <curl/curl.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

enum { IDLE_HANDLES = 4 };

struct curl_adapter {
    _Atomic(CURL *) idle[IDLE_HANDLES];
};

struct curl_fetch {
    CURL *easy;
    const struct fmd_request *request;
    const struct fmd_receiver *receiver;
    uint64_t range_end;
    uint64_t received;
    enum fmd_status status;
    bool checked_response;
};

static enum fmd_status curl_error(struct fmd_error *error, enum fmd_status status, const char *message)
{
    if (error != NULL) {
        error->code = status;
        (void)snprintf(error->message, sizeof(error->message), "%s", message);
    }
    return status;
}

static bool read_number(const char **cursor, uint64_t *value)
{
    const char *next = *cursor;
    if (*next < '0' || *next > '9') {
        return false;
    }
    uint64_t parsed = 0;
    do {
        unsigned digit = (unsigned)(*next - '0');
        if (parsed > (UINT64_MAX - digit) / 10) {
            return false;
        }
        parsed = parsed * 10 + digit;
        ++next;
    } while (*next >= '0' && *next <= '9');
    *cursor = next;
    *value = parsed;
    return true;
}

static bool valid_range(const struct curl_fetch *fetch)
{
    struct curl_header *header = NULL;
    if (curl_easy_header(fetch->easy, "Content-Range", 0, CURLH_HEADER, -1, &header) != CURLHE_OK ||
        header->amount != 1 || !curl_strnequal(header->value, "bytes ", 6)) {
        return false;
    }
    const char *next = header->value + 6;
    uint64_t start;
    uint64_t end;
    uint64_t total;
    if (!read_number(&next, &start) || *next++ != '-' || !read_number(&next, &end) || *next++ != '/' ||
        !read_number(&next, &total) || *next != '\0') {
        return false;
    }
    if (start != fetch->request->range_offset || end != fetch->range_end || end >= total) {
        return false;
    }
    CURLHcode encoding = curl_easy_header(fetch->easy, "Content-Encoding", 0, CURLH_HEADER, -1, &header);
    return encoding == CURLHE_MISSING ||
           (encoding == CURLHE_OK && header->amount == 1 && curl_strequal(header->value, "identity"));
}

static bool valid_response(const struct curl_fetch *fetch)
{
    long response = 0;
    if (curl_easy_getinfo(fetch->easy, CURLINFO_RESPONSE_CODE, &response) != CURLE_OK) {
        return false;
    }
    return fetch->request->has_range ? response == 206 && valid_range(fetch) : response == 200;
}

static size_t receive_body(char *data, size_t size, size_t count, void *context)
{
    struct curl_fetch *fetch = context;
    if (size != 1 || (!fetch->checked_response && !valid_response(fetch))) {
        fetch->status = FMD_HTTP_ERROR;
        return 0;
    }
    fetch->checked_response = true;
    if (count == 0) {
        return 0;
    }
    if (fetch->request->has_range && count > fetch->request->range_length - fetch->received) {
        fetch->status = FMD_HTTP_ERROR;
        return 0;
    }
    fetch->status = fetch->receiver->write(fetch->receiver->context, data, count);
    if (fetch->status != FMD_OK) {
        return 0;
    }
    if (fetch->request->has_range) {
        fetch->received += count;
    }
    return count;
}

static bool cancelled(const struct fmd_receiver *receiver)
{
    return receiver->is_cancelled != NULL && receiver->is_cancelled(receiver->context);
}

// CURLOPT_XFERINFOFUNCTION specifies a void * callback parameter.
// cppcheck-suppress constParameterCallback
static int poll_cancellation(void *context, curl_off_t read_total, curl_off_t read_now,
                             curl_off_t write_total, curl_off_t write_now)
{
    (void)read_total;
    (void)read_now;
    (void)write_total;
    (void)write_now;
    const struct fmd_receiver *receiver = context;
    return cancelled(receiver) ? 1 : 0;
}

static CURL *borrow_handle(struct curl_adapter *adapter)
{
    for (size_t i = 0; i < IDLE_HANDLES; ++i) {
        CURL *easy = atomic_exchange(&adapter->idle[i], NULL);
        if (easy != NULL) {
            return easy;
        }
    }
    return curl_easy_init();
}

static void release_handle(struct curl_adapter *adapter, CURL *easy)
{
    /* Reset callbacks and options while retaining libcurl's connection cache. */
    curl_easy_reset(easy);
    for (size_t i = 0; i < IDLE_HANDLES; ++i) {
        CURL *empty = NULL;
        if (atomic_compare_exchange_strong(&adapter->idle[i], &empty, easy)) {
            return;
        }
    }
    curl_easy_cleanup(easy);
}

static enum fmd_status fetch_body(struct curl_fetch *fetch, const char *range, struct fmd_error *error)
{
    CURL *easy = fetch->easy;
    CURLcode configured;
    if ((configured = curl_easy_setopt(easy, CURLOPT_URL, fetch->request->url)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https")) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_PROXY, "")) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_RANGE, range)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, receive_body)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_WRITEDATA, (void *)fetch)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, poll_cancellation)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_XFERINFODATA, (void *)fetch->receiver)) != CURLE_OK) {
        enum fmd_status status = configured == CURLE_OUT_OF_MEMORY ? FMD_OUT_OF_MEMORY : FMD_HTTP_ERROR;
        return curl_error(error, status, "Could not configure an HTTP request");
    }

    CURLcode result = curl_easy_perform(easy);
    if (result == CURLE_ABORTED_BY_CALLBACK || cancelled(fetch->receiver)) {
        return curl_error(error, FMD_CANCELLED, "Download cancelled");
    }
    if (fetch->status != FMD_OK) {
        return curl_error(error, fetch->status, "HTTP response could not be accepted");
    }
    if (result != CURLE_OK) {
        enum fmd_status status = result == CURLE_OUT_OF_MEMORY ? FMD_OUT_OF_MEMORY : FMD_HTTP_ERROR;
        return curl_error(error, status, curl_easy_strerror(result));
    }
    if ((!fetch->checked_response && !valid_response(fetch)) ||
        (fetch->request->has_range && fetch->received != fetch->request->range_length)) {
        return curl_error(error, FMD_HTTP_ERROR, "The HTTP response did not match the requested resource or range");
    }
    return FMD_OK;
}

static enum fmd_status fetch_url(void *context, const struct fmd_request *request,
                                 const struct fmd_receiver *receiver, struct fmd_error *error)
{
    if (cancelled(receiver)) {
        return curl_error(error, FMD_CANCELLED, "Download cancelled");
    }
    struct curl_fetch fetch = { .request = request, .receiver = receiver, .status = FMD_OK };
    char range[48];
    if (request->has_range) {
        if (request->range_length == 0 || request->range_length - 1 > UINT64_MAX - request->range_offset) {
            return curl_error(error, FMD_INVALID_ARGUMENT, "Invalid HTTP byte range");
        }
        fetch.range_end = request->range_offset + (request->range_length - 1);
        int size = snprintf(range, sizeof(range), "%" PRIu64 "-%" PRIu64, request->range_offset, fetch.range_end);
        if (size < 0 || (size_t)size >= sizeof(range)) {
            return curl_error(error, FMD_INVALID_ARGUMENT, "Invalid HTTP byte range");
        }
    }
    struct curl_adapter *adapter = context;
    fetch.easy = borrow_handle(adapter);
    if (fetch.easy == NULL) {
        return curl_error(error, FMD_OUT_OF_MEMORY, "Could not allocate an HTTP request");
    }
    enum fmd_status status = fetch_body(&fetch, request->has_range ? range : NULL, error);
    release_handle(adapter, fetch.easy);
    return status;
}

enum fmd_status fmd_curl_open(struct fmd_transport *transport, struct fmd_error *error)
{
    struct curl_adapter *adapter = malloc(sizeof(*adapter));
    if (adapter == NULL) {
        return curl_error(error, FMD_OUT_OF_MEMORY, "Could not allocate the HTTP adapter");
    }
    CURLcode initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) {
        free(adapter);
        enum fmd_status status = initialized == CURLE_OUT_OF_MEMORY ? FMD_OUT_OF_MEMORY : FMD_HTTP_ERROR;
        return curl_error(error, status, "Could not initialize libcurl");
    }
    for (size_t i = 0; i < IDLE_HANDLES; ++i) {
        atomic_init(&adapter->idle[i], NULL);
    }
    *transport = (struct fmd_transport){ .context = adapter, .fetch = fetch_url };
    return FMD_OK;
}

void fmd_curl_close(struct fmd_transport *transport)
{
    struct curl_adapter *adapter = transport->context;
    for (size_t i = 0; i < IDLE_HANDLES; ++i) {
        CURL *easy = atomic_load(&adapter->idle[i]);
        if (easy != NULL) {
            curl_easy_cleanup(easy);
        }
    }
    free(adapter);
    curl_global_cleanup();
}
