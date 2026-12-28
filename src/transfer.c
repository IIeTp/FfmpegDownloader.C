#include "fmd_internal.h"

#include <stdlib.h>
#include <string.h>

struct transfer {
    const struct fmd_receiver *destination;
    const struct fmd_request *request;
    const char *failure_message;
    char *effective_url;
    char *etag;
    uint64_t accepted;
    uint64_t attempt_start;
    uint64_t expected_length;
    uint64_t range_end;
    uint64_t resource_length;
    unsigned int http_status;
    uint64_t retry_after_ms;
    enum fmd_status failure;
    bool has_resource_length;
    bool has_expected_length;
    bool began;
    bool resuming;
    bool reconnect;
    bool destination_failed;
    bool sensitive_diagnostics;
};

static char *copy_text(const char *value)
{
    size_t length = strlen(value) + 1;
    char *copy = malloc(length);
    if (copy != NULL) {
        memcpy(copy, value, length);
    }
    return copy;
}

static bool strong_etag(const char *etag)
{
    if (etag == NULL || *etag != '"') {
        return false;
    }
    const char *end = etag + 1 + strcspn(etag + 1, "\"\r\n");
    return *end == '"' && end[1] == '\0';
}

// fmd_receiver callbacks share a mutable context.
// cppcheck-suppress constParameterCallback
static bool transfer_cancelled(void *opaque)
{
    const struct transfer *transfer = opaque;
    const struct fmd_receiver *receiver = transfer->destination;
    return receiver->is_cancelled != NULL && receiver->is_cancelled(receiver->context);
}

static enum fmd_status fail_transfer(struct transfer *transfer, enum fmd_status status, const char *message)
{
    transfer->failure = status;
    transfer->failure_message = message;
    return status;
}

static bool range_length(const struct fmd_request *request, const struct fmd_response *response, uint64_t *length)
{
    if (!response->has_range || !response->identity_encoding || response->range_start != request->range_offset ||
        response->range_end < response->range_start || response->range_end - response->range_start == UINT64_MAX ||
        (response->has_resource_length && response->range_end >= response->resource_length)) {
        return false;
    }
    *length = response->range_end - response->range_start + 1;
    if (request->range_length != 0) {
        return *length == request->range_length;
    }
    return !response->has_resource_length || response->range_end == response->resource_length - 1;
}

static enum fmd_status begin_transfer(void *opaque, const struct fmd_response *response)
{
    struct transfer *transfer = opaque;
    const struct fmd_request *request = transfer->request;
    if (transfer->failure != FMD_OK) {
        return transfer->failure;
    }
    if (response == NULL || transfer->began || transfer->accepted != transfer->attempt_start) {
        return fail_transfer(transfer, FMD_INVALID_ARGUMENT, "Invalid transport response sequence");
    }
    transfer->began = true;
    transfer->http_status = response->http_status;
    transfer->retry_after_ms = response->retry_after_ms;
    if (response->http_status < 200 || response->http_status >= 300) {
        return fail_transfer(transfer, FMD_HTTP_ERROR, "HTTP response was unsuccessful");
    }

    uint64_t length = response->has_content_length ? response->content_length : 0;
    bool probed_range = !request->has_range && request->probe_range && response->http_status == 206;
    bool ranged = request->has_range || probed_range;
    if (ranged) {
        if (response->http_status != 206 || !range_length(request, response, &length) ||
            (probed_range && !response->has_resource_length) ||
            (response->has_content_length && response->content_length != length)) {
            enum fmd_status status = transfer->resuming || request->if_range != NULL ? FMD_RESOURCE_CHANGED : FMD_RESPONSE_DATA_ERROR;
            return fail_transfer(transfer, status, "HTTP response did not match the requested byte range");
        }
    } else if (response->http_status != 200) {
        return fail_transfer(transfer, FMD_RESPONSE_DATA_ERROR, "HTTP response did not contain a complete resource");
    }

    if (transfer->resuming) {
        if (response->effective_url == NULL || strcmp(response->effective_url, transfer->effective_url) != 0 ||
            response->etag == NULL || strcmp(response->etag, transfer->etag) != 0 ||
            (transfer->has_resource_length && (!response->has_resource_length ||
             response->resource_length != transfer->resource_length))) {
            return fail_transfer(transfer, FMD_RESOURCE_CHANGED, "HTTP resource changed during reconnection");
        }
        return FMD_OK;
    }

    bool has_length = ranged || response->has_content_length;
    if (request->expected_length != 0 && has_length && request->expected_length != length) {
        return fail_transfer(transfer, FMD_RESPONSE_DATA_ERROR, "HTTP response length contradicts the segment plan");
    }
    transfer->expected_length = request->expected_length != 0 ? request->expected_length : length;
    transfer->has_expected_length = request->expected_length != 0 || has_length;
    bool verified_tag = ranged && strong_etag(response->etag);
    if (transfer->reconnect && verified_tag && response->effective_url != NULL && *response->effective_url != '\0') {
        transfer->effective_url = copy_text(response->effective_url);
        transfer->etag = copy_text(response->etag);
        if (transfer->effective_url == NULL || transfer->etag == NULL) {
            return fail_transfer(transfer, FMD_OUT_OF_MEMORY, "Could not retain HTTP resource identity");
        }
        transfer->range_end = response->range_end;
        transfer->resource_length = response->resource_length;
        transfer->has_resource_length = response->has_resource_length;
    }

    const struct fmd_receiver *destination = transfer->destination;
    if (destination->begin != NULL) {
        struct fmd_response validated = *response;
        if (!verified_tag) {
            validated.etag = NULL;
        }
        transfer->failure = destination->begin(destination->context, &validated);
        transfer->destination_failed = transfer->failure != FMD_OK;
    }
    return transfer->failure;
}

static enum fmd_status write_transfer(void *opaque, const void *data, size_t length)
{
    struct transfer *transfer = opaque;
    if (transfer->failure != FMD_OK || length == 0) {
        return transfer->failure;
    }
    if (transfer->resuming && !transfer->began) {
        return fail_transfer(transfer, FMD_RESOURCE_CHANGED, "Reconnected response did not identify its resource");
    }
    if (length > UINT64_MAX - transfer->accepted ||
        (transfer->has_expected_length && length > transfer->expected_length - transfer->accepted)) {
        return fail_transfer(transfer, FMD_RESPONSE_DATA_ERROR, "HTTP body exceeds its declared length");
    }
    const struct fmd_receiver *destination = transfer->destination;
    transfer->failure = destination->write(destination->context, data, length);
    if (transfer->failure == FMD_OK) {
        transfer->accepted += length;
    } else {
        transfer->destination_failed = true;
    }
    return transfer->failure;
}

static void release_identity(struct transfer *transfer)
{
    free(transfer->effective_url);
    free(transfer->etag);
    transfer->effective_url = NULL;
    transfer->etag = NULL;
}

static bool rewind_transfer(struct transfer *transfer)
{
    const struct fmd_receiver *destination = transfer->destination;
    if (transfer->accepted != 0 && (destination->reset == NULL || !destination->reset(destination->context))) {
        return false;
    }
    release_identity(transfer);
    transfer->accepted = 0;
    transfer->resuming = false;
    return true;
}

static bool retry_delay(struct fmd_session *session, struct transfer *transfer, uint64_t delay)
{
    FMD_SCOPE("wait.retry");
    uint64_t start = fmd_clock_us();
    while (!transfer_cancelled(transfer)) {
        uint64_t elapsed = (fmd_clock_us() - start) / 1000;
        if (elapsed >= delay) {
            return true;
        }
        fmd_lock(&session->mutex);
        if (!transfer_cancelled(transfer)) {
            uint64_t remaining = delay - elapsed;
            fmd_wait_ms(&session->changed, &session->mutex, remaining > 50 ? 50 : (uint32_t)remaining);
        }
        fmd_unlock(&session->mutex);
    }
    FMD_VALUES(0, FMD_CANCELLED);
    return false;
}

static bool gateway_error(unsigned int status)
{
    return status == 429 || status == 502 || status == 503 || status == 504;
}

static bool retryable(const struct transfer *transfer, const struct fmd_error *error)
{
    unsigned int status = error->http_status;
    /* A transport can report the validated response status alongside a connection failure. */
    bool interrupted_response = transfer->began && transfer->failure == FMD_OK && status == transfer->http_status;
    return error->code == FMD_HTTP_ERROR && (interrupted_response || status == 0 || status == 408 ||
        gateway_error(status) || (status >= 500 && status < 600));
}

static enum fmd_status attempt_fetch(const struct fmd_transport *transport, struct transfer *transfer,
                                    struct fmd_request *request, struct fmd_error *error)
{
    *error = (struct fmd_error){0};
    transfer->failure_message = NULL;
    transfer->request = request;
    transfer->attempt_start = transfer->accepted;
    transfer->began = false;
    transfer->failure = FMD_OK;
    transfer->destination_failed = false;
    transfer->http_status = 0;
    transfer->retry_after_ms = 0;
    if (!transfer->resuming) {
        transfer->expected_length = request->expected_length != 0 ? request->expected_length : request->range_length;
        transfer->has_expected_length = transfer->expected_length != 0;
    }
    struct fmd_receiver reader = {
        .context = transfer, .begin = begin_transfer, .write = write_transfer, .is_cancelled = transfer_cancelled
    };
    enum fmd_status status;
    {
        FMD_SCOPE("transport.fetch");
        status = transport->fetch(transport->context, request, &reader, error);
        FMD_VALUES(transfer->accepted - transfer->attempt_start, status);
        FMD_ATTEMPT(transfer->attempt_start, transfer->http_status ? transfer->http_status : error->http_status);
    }
    if (transfer->failure != FMD_OK) {
        status = transfer->failure;
    }
    if (!transfer->sensitive_diagnostics) {
        memset(error->message, 0, sizeof(error->message));
    }
    if (transfer->failure_message != NULL) {
        (void)fmd_fail(error, status, transfer->failure_message);
    }
    if (transfer_cancelled(transfer)) {
        return fmd_fail(error, FMD_CANCELLED, "Download cancelled");
    }
    if (status == FMD_OK && (transfer->accepted == 0 ||
        (transfer->has_expected_length && transfer->accepted != transfer->expected_length))) {
        status = fmd_fail(error, FMD_HTTP_ERROR, "HTTP body ended before the declared length");
        /* A short body can be retried even when its HTTP status was successful. */
        transfer->http_status = 0;
        error->http_status = 0;
    }
    error->code = status;
    if (error->http_status == 0 && (transfer->failure != FMD_OK || transfer->http_status >= 300)) {
        error->http_status = transfer->http_status;
    }
    if (transfer->retry_after_ms > error->retry_after_ms) {
        error->retry_after_ms = transfer->retry_after_ms;
    }
    error->message[sizeof(error->message) - 1] = '\0';
    if (status != FMD_OK && *error->message == '\0') {
        error->code = fmd_fail(error, status, "Segment transport failed");
    }
    return status;
}

struct origin {
    const char *host;
    size_t host_length;
    unsigned int port;
    bool secure;
};

static unsigned char ascii_lower(unsigned char value)
{
    return value >= 'A' && value <= 'Z' ? (unsigned char)(value + ('a' - 'A')) : value;
}

static bool same_letters(const char *left, const char *right, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        if (ascii_lower((unsigned char)left[i]) != ascii_lower((unsigned char)right[i])) {
            return false;
        }
    }
    return true;
}

static bool ascii_hex(unsigned char value)
{
    value = ascii_lower(value);
    return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

static bool uri_unreserved(unsigned char value)
{
    value = ascii_lower(value);
    return (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') ||
        value == '-' || value == '.' || value == '_' || value == '~';
}

static bool uri_sub_delimiter(unsigned char value)
{
    return strchr("!$&'()*+,;=", value) != NULL;
}

static bool valid_host_text(const char *begin, const char *end, bool zone)
{
    if (begin == end) {
        return false;
    }
    for (const char *cursor = begin; cursor < end; ++cursor) {
        unsigned char value = (unsigned char)*cursor;
        if (value == '%') {
            if (end - cursor < 3 || !ascii_hex((unsigned char)cursor[1]) || !ascii_hex((unsigned char)cursor[2])) {
                return false;
            }
            cursor += 2;
        } else if (!uri_unreserved(value) && (zone || (value < 128 && !uri_sub_delimiter(value)))) {
            return false;
        }
    }
    return true;
}

static bool valid_ipv_future(const char *begin, const char *end)
{
    const char *cursor = begin + 1;
    while (cursor < end && ascii_hex((unsigned char)*cursor)) {
        ++cursor;
    }
    if (cursor == begin + 1 || cursor == end || *cursor++ != '.' || cursor == end) {
        return false;
    }
    for (; cursor < end; ++cursor) {
        unsigned char value = (unsigned char)*cursor;
        if (!uri_unreserved(value) && !uri_sub_delimiter(value) && value != ':') {
            return false;
        }
    }
    return true;
}

static bool valid_ip_literal(const char *begin, const char *end)
{
    if (begin == end) {
        return false;
    }
    if (*begin == 'v' || *begin == 'V') {
        return valid_ipv_future(begin, end);
    }
    const char *zone = memchr(begin, '%', (size_t)(end - begin));
    if (zone != NULL && (end - zone <= 3 || zone[1] != '2' || zone[2] != '5' ||
                         !valid_host_text(zone + 3, end, true))) {
        return false;
    }
    char address[46]; /* IPv6 literal plus the terminator, excluding any zone. */
    size_t length = (size_t)((zone != NULL ? zone : end) - begin);
    if (length >= sizeof(address)) {
        return false;
    }
    memcpy(address, begin, length);
    address[length] = '\0';
    return fmd_ipv6_address(address);
}

static bool read_origin(const char *url, struct origin *origin)
{
    if (url == NULL) {
        return false;
    }
    origin->secure = same_letters(url, "https://", 8);
    if (!origin->secure && !same_letters(url, "http://", 7)) {
        return false;
    }
    origin->host = url + (origin->secure ? 8 : 7);
    const char *end = origin->host + strcspn(origin->host, "/?#");
    const char *host_end;
    if (*origin->host == '[') {
        const char *bracket = memchr(origin->host, ']', (size_t)(end - origin->host));
        if (bracket == NULL || !valid_ip_literal(origin->host + 1, bracket)) {
            return false;
        }
        host_end = bracket + 1;
    } else {
        host_end = memchr(origin->host, ':', (size_t)(end - origin->host));
        if (host_end == NULL) {
            host_end = end;
        }
        if (!valid_host_text(origin->host, host_end, false)) {
            return false;
        }
    }
    origin->host_length = (size_t)(host_end - origin->host);
    origin->port = origin->secure ? 443 : 80;
    if (host_end == end) {
        return true;
    }
    if (*host_end != ':') {
        return false;
    }
    if (++host_end == end) {
        return true;
    }
    unsigned int port = 0;
    for (const char *cursor = host_end; cursor < end; ++cursor) {
        if (*cursor < '0' || *cursor > '9') {
            return false;
        }
        port = port * 10 + (unsigned int)(*cursor - '0');
        if (port > 65535) {
            return false;
        }
    }
    origin->port = port;
    return true;
}

bool fmd_valid_http_url(const char *url)
{
    struct origin origin;
    if (!read_origin(url, &origin)) {
        return false;
    }
    for (const unsigned char *cursor = (const unsigned char *)origin.host + origin.host_length; *cursor != '\0'; ++cursor) {
        if (*cursor <= ' ' || *cursor == 127 || *cursor == '\\' || *cursor == '#') {
            return false;
        }
    }
    return true;
}

bool fmd_same_origin(const char *left_url, const char *right_url)
{
    struct origin left;
    struct origin right;
    if (!read_origin(left_url, &left) || !read_origin(right_url, &right) || left.secure != right.secure ||
        left.port != right.port || left.host_length != right.host_length) {
        return false;
    }
    const char *zone = left.host[0] == '[' ? memchr(left.host, '%', left.host_length) : NULL;
    if (zone == NULL) {
        return same_letters(left.host, right.host, left.host_length);
    }
    size_t address_length = (size_t)(zone - left.host);
    return same_letters(left.host, right.host, address_length) &&
        memcmp(zone, right.host + address_length, left.host_length - address_length) == 0;
}

static enum fmd_status merge_metadata(const struct fmd_header *base, size_t base_count,
                                      const struct fmd_header *overrides, size_t override_count,
                                      bool cookies, struct fmd_header **merged, size_t *count)
{
    *merged = NULL;
    *count = 0;
    if (base_count > SIZE_MAX / sizeof(**merged) || override_count > SIZE_MAX / sizeof(**merged) - base_count) {
        return FMD_OUT_OF_MEMORY;
    }
    if (base_count + override_count == 0) {
        return FMD_OK;
    }
    *merged = malloc((base_count + override_count) * sizeof(**merged));
    if (*merged == NULL) {
        return FMD_OUT_OF_MEMORY;
    }
    if (base_count != 0) {
        memcpy(*merged, base, base_count * sizeof(**merged));
    }
    *count = base_count;
    for (size_t i = 0; i < override_count; ++i) {
        const struct fmd_header value = overrides[i];
        size_t length = strlen(value.name);
        size_t index = 0;
        while (index < *count) {
            const char *name = (*merged)[index].name;
            if (cookies ? strcmp(name, value.name) == 0 :
                strlen(name) == length && same_letters(name, value.name, length)) {
                break;
            }
            ++index;
        }
        (*merged)[index] = value;
        if (index == *count) {
            ++*count;
        }
    }
    return FMD_OK;
}

static enum fmd_status apply_fallback(struct fmd_request *request, const struct fmd_request *replacement,
                                       struct fmd_header **owned_headers, struct fmd_header **owned_cookies)
{
    struct fmd_request next = *request;
    next.url = replacement->url;
    next.if_range = NULL;
    next.headers = replacement->headers;
    next.header_count = replacement->header_count;
    next.cookies = replacement->cookies;
    next.cookie_count = replacement->cookie_count;
    if (!fmd_valid_request(&next)) {
        return FMD_INVALID_ARGUMENT;
    }

    bool preserve = fmd_same_origin(request->url, replacement->url);
    struct fmd_header *headers;
    struct fmd_header *cookies = NULL;
    enum fmd_status status = merge_metadata(request->headers, preserve ? request->header_count : 0,
        replacement->headers, replacement->header_count, false, &headers, &next.header_count);
    if (status == FMD_OK) {
        status = merge_metadata(request->cookies, preserve ? request->cookie_count : 0,
            replacement->cookies, replacement->cookie_count, true, &cookies, &next.cookie_count);
    }
    if (status != FMD_OK) {
        free(headers);
        return status;
    }
    free(*owned_headers);
    free(*owned_cookies);
    *owned_headers = headers;
    *owned_cookies = cookies;
    next.headers = headers;
    next.cookies = cookies;
    *request = next;
    return FMD_OK;
}

struct fmd_retry_policy fmd_default_retry_policy(void)
{
    return (struct fmd_retry_policy){ .max_retries = 5, .delay_ms = 2000, .reconnect = true, .max_fallbacks = 5 };
}

enum fmd_status fmd_fetch_segment(struct fmd_session *session, size_t input_index, const struct fmd_request *request,
                                  const struct fmd_receiver *receiver, struct fmd_error *error)
{
    const struct fmd_plan *plan = session->plan;
    const struct fmd_input *input = &plan->inputs[input_index];
    const struct fmd_retry_policy *configured = input->retry_policy != NULL ? input->retry_policy : plan->retry_policy;
    struct fmd_retry_policy policy = configured != NULL ? *configured : fmd_default_retry_policy();
    if (input->retry_overrides.override_max_retries) {
        policy.max_retries = input->retry_overrides.max_retries;
    }
    if (input->retry_overrides.override_delay) {
        policy.delay_ms = input->retry_overrides.delay_ms;
    }

    struct transfer transfer = {
        .destination = receiver, .reconnect = policy.reconnect,
        .sensitive_diagnostics = plan->enable_sensitive_diagnostics
    };
    struct fmd_request source = *request;
    struct fmd_request attempt = source;
    struct fmd_error failure = {0};
    size_t failures = 0;
    size_t fallbacks = 0;
    struct fmd_header *owned_headers = NULL;
    struct fmd_header *owned_cookies = NULL;
    enum fmd_status status;
    for (;;) {
        if (transfer_cancelled(&transfer)) {
            status = fmd_fail(&failure, FMD_CANCELLED, "Download cancelled");
            break;
        }
        FMD_RESULT("transfer.attempt", status, attempt_fetch(plan->transport, &transfer, &attempt, &failure));
        if (status == FMD_OK || transfer.destination_failed) {
            break;
        }
        if (retryable(&transfer, &failure)) {
            if (failures < policy.max_retries || gateway_error(failure.http_status)) {
                if (transfer.etag != NULL && transfer.accepted != 0 && transfer.accepted < transfer.expected_length) {
                    transfer.resuming = true;
                    attempt.has_range = true;
                    attempt.probe_range = false;
                    attempt.range_offset = source.range_offset + transfer.accepted;
                    attempt.range_length = transfer.range_end - attempt.range_offset + 1;
                    attempt.expected_length = transfer.expected_length - transfer.accepted;
                    attempt.if_range = transfer.etag;
                } else if (rewind_transfer(&transfer)) {
                    attempt = source;
                } else {
                    status = fmd_fail(&failure, FMD_RESOURCE_CHANGED, "Published segment bytes cannot safely restart");
                    break;
                }
                if (failures < SIZE_MAX) {
                    ++failures;
                }
                uint64_t delay = failure.retry_after_ms > policy.delay_ms ? failure.retry_after_ms : policy.delay_ms;
                if (!retry_delay(session, &transfer, delay)) {
                    status = fmd_fail(&failure, FMD_CANCELLED, "Download cancelled");
                    break;
                }
                continue;
            }
            failure.cause = status;
            failure.code = status = FMD_RETRY_EXHAUSTED;
        }

        if ((status != FMD_HTTP_ERROR && status != FMD_RETRY_EXHAUSTED) || policy.fallback == NULL ||
            fallbacks >= policy.max_fallbacks || !rewind_transfer(&transfer)) {
            break;
        }
        struct fmd_request replacement = {0};
        const struct fmd_fallback_context fallback = {
            .failed = &source, .error = &failure, .attempt = fallbacks,
            .is_cancelled = transfer_cancelled, .cancel_context = &transfer
        };
        enum fmd_status resolved;
        FMD_RESULT("transfer.fallback", resolved, policy.fallback(policy.fallback_context, &fallback, &replacement));
        if (transfer_cancelled(&transfer)) {
            status = fmd_fail(&failure, FMD_CANCELLED, "Download cancelled");
            break;
        }
        if (resolved != FMD_OK) {
            if (failure.cause == FMD_OK) {
                failure.cause = status;
            }
            status = fmd_fail(&failure, resolved, "Segment fallback failed");
            break;
        }
        if (replacement.url == NULL) {
            break;
        }
        resolved = apply_fallback(&source, &replacement, &owned_headers, &owned_cookies);
        if (resolved != FMD_OK) {
            if (failure.cause == FMD_OK) {
                failure.cause = status;
            }
            status = fmd_fail(&failure, resolved, "Invalid segment fallback target");
            break;
        }
        ++fallbacks;
        failures = 0;
        attempt = source;
    }
    release_identity(&transfer);
    free(owned_headers);
    free(owned_cookies);
    if (error != NULL) {
        *error = failure;
    }
    return status;
}
