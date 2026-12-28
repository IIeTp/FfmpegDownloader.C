#include "ffmpeg_downloader_curl.h"
#include "multi.h"
#include "manifest.h"
#include "profile.h"

#include <curl/curl.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Keep connections across bursts of completed segments. Only handles
 * that have actually been used occupy space in the idle pool. */
enum { IDLE_HANDLES = 32, MAX_REDIRECTS = 8 };

struct curl_adapter {
    _Atomic(CURL *) idle[IDLE_HANDLES];
    struct fmd_curl_options options;
    struct curl_loop loop;
};

struct curl_fetch {
    struct curl_loop *loop;
    bool require_http2;
    CURL *easy;
    const struct fmd_request *request;
    const struct fmd_receiver *receiver;
    uint64_t range_end;
    uint64_t response_length;
    uint64_t received;
    uint64_t retry_after_ms;
    unsigned int http_status;
    enum fmd_status status;
    bool checked_response;
    bool has_response_length;
    bool sink_failed;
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

static bool read_content_range(CURL *easy, struct fmd_response *response)
{
    struct curl_header *header = NULL;
    if (curl_easy_header(easy, "Content-Range", 0, CURLH_HEADER, -1, &header) != CURLHE_OK ||
        header->amount != 1 || !curl_strnequal(header->value, "bytes ", 6)) {
        return false;
    }
    const char *next = header->value + 6;
    if (!read_number(&next, &response->range_start) || *next++ != '-' ||
        !read_number(&next, &response->range_end) || *next++ != '/' ||
        response->range_end < response->range_start || response->range_end - response->range_start == UINT64_MAX) {
        return false;
    }
    if (*next == '*' && next[1] == '\0') {
        response->has_range = true;
        return true;
    }
    response->has_resource_length = true;
    response->has_range = read_number(&next, &response->resource_length) && *next == '\0' &&
        response->range_end < response->resource_length;
    return response->has_range;
}

static bool redirect_status(unsigned int response)
{
    return (response >= 300 && response <= 303) || response == 307 || response == 308;
}

static enum fmd_status announce_response(struct curl_fetch *fetch)
{
    if (fetch->require_http2) {
        long version = 0;
        if (curl_easy_getinfo(fetch->easy, CURLINFO_HTTP_VERSION, &version) != CURLE_OK ||
            version != CURL_HTTP_VERSION_2_0) {
            return FMD_UNSUPPORTED;
        }
    }
    long status = 0;
    if (curl_easy_getinfo(fetch->easy, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK || status < 0 || status > 999) {
        return FMD_HTTP_ERROR;
    }
    fetch->http_status = (unsigned int)status;
    curl_off_t retry = 0;
    if (curl_easy_getinfo(fetch->easy, CURLINFO_RETRY_AFTER, &retry) == CURLE_OK && retry > 0) {
        fetch->retry_after_ms = (uint64_t)retry > UINT64_MAX / 1000 ? UINT64_MAX : (uint64_t)retry * 1000;
    }
    if (status < 200 || status >= 300) {
        return FMD_HTTP_ERROR;
    }
    bool probed_range = !fetch->request->has_range && fetch->request->probe_range && status == 206;
    bool ranged = fetch->request->has_range || probed_range;
    if (status != (ranged ? 206 : 200)) {
        return fetch->request->if_range != NULL ? FMD_RESOURCE_CHANGED : FMD_RESPONSE_DATA_ERROR;
    }

    char *effective = NULL;
    curl_off_t length = -1;
    if (curl_easy_getinfo(fetch->easy, CURLINFO_EFFECTIVE_URL, &effective) != CURLE_OK ||
        curl_easy_getinfo(fetch->easy, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length) != CURLE_OK) {
        return FMD_HTTP_ERROR;
    }
    struct curl_header *header = NULL;
    CURLHcode encoding = curl_easy_header(fetch->easy, "Content-Encoding", 0, CURLH_HEADER, -1, &header);
    struct fmd_response response = {
        .effective_url = effective,
        .http_status = (unsigned int)status,
        .retry_after_ms = fetch->retry_after_ms,
        .content_length = length >= 0 ? (uint64_t)length : 0,
        .has_content_length = length >= 0,
        .identity_encoding = encoding == CURLHE_MISSING || encoding == CURLHE_NOHEADERS ||
            (encoding == CURLHE_OK && header->amount == 1 && curl_strequal(header->value, "identity"))
    };
    if (ranged) {
        if (!response.identity_encoding || !read_content_range(fetch->easy, &response) ||
            response.range_start != fetch->request->range_offset ||
            (probed_range && !response.has_resource_length) ||
            (fetch->request->range_length != 0 && response.range_end != fetch->range_end) ||
            (fetch->request->range_length == 0 && response.has_resource_length &&
             response.range_end != response.resource_length - 1)) {
            return fetch->request->if_range != NULL ? FMD_RESOURCE_CHANGED : FMD_RESPONSE_DATA_ERROR;
        }
        fetch->response_length = response.range_end - response.range_start + 1;
        fetch->has_response_length = true;
        if (response.has_content_length && response.content_length != fetch->response_length) {
            return fetch->request->if_range != NULL ? FMD_RESOURCE_CHANGED : FMD_RESPONSE_DATA_ERROR;
        }
    } else {
        fetch->response_length = response.content_length;
        fetch->has_response_length = response.has_content_length;
    }
    if (fetch->request->expected_length != 0 && fetch->has_response_length &&
        fetch->request->expected_length != fetch->response_length) {
        return fetch->request->if_range != NULL ? FMD_RESOURCE_CHANGED : FMD_RESPONSE_DATA_ERROR;
    }
    if (curl_easy_header(fetch->easy, "ETag", 0, CURLH_HEADER, -1, &header) == CURLHE_OK && header->amount == 1) {
        response.etag = header->value;
    }
    if (fetch->receiver->begin != NULL) {
        enum fmd_status result = fetch->receiver->begin(fetch->receiver->context, &response);
        fetch->sink_failed = result != FMD_OK;
        return result;
    }
    return FMD_OK;
}

static size_t receive_body(char *data, size_t size, size_t count, void *context)
{
    struct curl_fetch *fetch = context;
    if (size != 1) {
        fetch->status = FMD_HTTP_ERROR;
        return 0;
    }
    if (!fetch->checked_response) {
        fetch->status = announce_response(fetch);
        fetch->checked_response = true;
    }
    if (fetch->status != FMD_OK) {
        return 0;
    }
    if (count == 0) {
        return 0;
    }
    if (count > UINT64_MAX - fetch->received ||
        (fetch->has_response_length && count > fetch->response_length - fetch->received)) {
        fetch->status = FMD_RESPONSE_DATA_ERROR;
        return 0;
    }
    fetch->status = fetch->receiver->write(fetch->receiver->context, data, count);
    if (fetch->status != FMD_OK) {
        fetch->sink_failed = true;
        return 0;
    }
    fetch->received += count;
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
        if (atomic_load_explicit(&adapter->idle[i], memory_order_relaxed) == NULL) {
            continue;
        }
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
        if (atomic_load_explicit(&adapter->idle[i], memory_order_relaxed) != NULL) {
            continue;
        }
        CURL *empty = NULL;
        if (atomic_compare_exchange_strong(&adapter->idle[i], &empty, easy)) {
            return;
        }
    }
    curl_easy_cleanup(easy);
}

static bool matching_part(CURLU *left, CURLU *right, CURLUPart part, unsigned int flags)
{
    char *left_value = NULL;
    char *right_value = NULL;
    bool matches = curl_url_get(left, part, &left_value, flags) == CURLUE_OK &&
        curl_url_get(right, part, &right_value, flags) == CURLUE_OK && curl_strequal(left_value, right_value);
    curl_free(left_value);
    curl_free(right_value);
    return matches;
}

static bool same_origin(const char *left_url, const char *right_url)
{
    CURLU *left = curl_url();
    CURLU *right = curl_url();
    bool matches = left != NULL && right != NULL &&
        curl_url_set(left, CURLUPART_URL, left_url, 0) == CURLUE_OK &&
        curl_url_set(right, CURLUPART_URL, right_url, 0) == CURLUE_OK &&
        matching_part(left, right, CURLUPART_SCHEME, 0) && matching_part(left, right, CURLUPART_HOST, 0) &&
        matching_part(left, right, CURLUPART_PORT, CURLU_DEFAULT_PORT);
    curl_url_cleanup(left);
    curl_url_cleanup(right);
    return matches;
}

static bool safe_field(const struct fmd_header *field)
{
    return field->name != NULL && field->value != NULL && *field->name != '\0' &&
        field->name[strspn(field->name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+-.^_`|~")] == '\0' &&
        field->value[strcspn(field->value, "\r\n")] == '\0';
}

static enum fmd_status add_header(struct curl_slist **list, const char *name, const char *value)
{
    size_t name_length = strlen(name);
    size_t value_length = strlen(value);
    if (name_length > SIZE_MAX - 3 || value_length > SIZE_MAX - 3 - name_length) {
        return FMD_OUT_OF_MEMORY;
    }
    size_t capacity = name_length + value_length + 3;
    char *line = malloc(capacity);
    if (line == NULL) {
        return FMD_OUT_OF_MEMORY;
    }
    (void)snprintf(line, capacity, "%s%s%s", name, value_length == 0 ? ";" : ": ", value);
    struct curl_slist *result = curl_slist_append(*list, line);
    free(line);
    if (result == NULL) {
        return FMD_OUT_OF_MEMORY;
    }
    *list = result;
    return FMD_OK;
}

static enum fmd_status build_cookie_header(const struct fmd_request *request, char **cookie)
{
    size_t length = 1;
    for (size_t i = 0; i < request->cookie_count; ++i) {
        const struct fmd_header *entry = &request->cookies[i];
        if (!safe_field(entry) || entry->value[strcspn(entry->value, ";")] != '\0') {
            return FMD_INVALID_ARGUMENT;
        }
        size_t name = strlen(entry->name);
        size_t value = strlen(entry->value);
        if (length > SIZE_MAX - 3 || name > SIZE_MAX - 3 - length || value > SIZE_MAX - 3 - length - name) {
            return FMD_OUT_OF_MEMORY;
        }
        length += name + value + 3;
    }
    *cookie = malloc(length);
    if (*cookie == NULL) {
        return FMD_OUT_OF_MEMORY;
    }
    size_t used = 0;
    for (size_t i = 0; i < request->cookie_count; ++i) {
        const struct fmd_header *entry = &request->cookies[i];
        size_t name = strlen(entry->name);
        size_t value = strlen(entry->value);
        if (i != 0) {
            memcpy(*cookie + used, "; ", 2);
            used += 2;
        }
        memcpy(*cookie + used, entry->name, name);
        used += name;
        (*cookie)[used++] = '=';
        memcpy(*cookie + used, entry->value, value);
        used += value;
    }
    (*cookie)[used] = '\0';
    return FMD_OK;
}

static enum fmd_status request_headers(const struct fmd_request *request, bool include_metadata,
                                       struct curl_slist **headers, char **cookie)
{
    if (include_metadata) {
        if ((request->header_count != 0 && request->headers == NULL) ||
            (request->cookie_count != 0 && request->cookies == NULL)) {
            return FMD_INVALID_ARGUMENT;
        }
        for (size_t i = 0; i < request->header_count; ++i) {
            const struct fmd_header *field = &request->headers[i];
            if (!safe_field(field)) {
                return FMD_INVALID_ARGUMENT;
            }
            if (curl_strequal(field->name, "Host") || curl_strequal(field->name, "Range") ||
                curl_strequal(field->name, "If-Range") || curl_strequal(field->name, "Proxy-Authorization") ||
                curl_strequal(field->name, "Content-Length") || curl_strequal(field->name, "Transfer-Encoding") ||
                (request->cookie_count != 0 && curl_strequal(field->name, "Cookie"))) {
                continue;
            }
            enum fmd_status result = add_header(headers, field->name, field->value);
            if (result != FMD_OK) {
                return result;
            }
        }
        if (request->cookie_count != 0) {
            enum fmd_status result = build_cookie_header(request, cookie);
            if (result != FMD_OK) {
                return result;
            }
        }
    }
    if (request->if_range == NULL) {
        return FMD_OK;
    }
    const struct fmd_header if_range = { "If-Range", request->if_range };
    return safe_field(&if_range) ? add_header(headers, if_range.name, if_range.value) : FMD_INVALID_ARGUMENT;
}

static enum fmd_status classify_curl(CURLcode result)
{
    switch (result) {
    case CURLE_OUT_OF_MEMORY:
        return FMD_OUT_OF_MEMORY;
    case CURLE_URL_MALFORMAT:
    case CURLE_UNSUPPORTED_PROTOCOL:
    case CURLE_NOT_BUILT_IN:
    case CURLE_LOGIN_DENIED:
        return FMD_INVALID_ARGUMENT;
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_CRL_BADFILE:
    case CURLE_SSL_ISSUER_ERROR:
    case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
    case CURLE_SSL_INVALIDCERTSTATUS:
    case CURLE_SSL_CIPHER:
    case CURLE_SSL_SHUTDOWN_FAILED:
    case CURLE_USE_SSL_FAILED:
        return FMD_TLS_ERROR;
    default:
        return FMD_HTTP_ERROR;
    }
}

static enum fmd_status configure_request(struct curl_fetch *fetch, const char *url, const char *range,
                                         struct curl_slist *headers, const char *cookie, struct fmd_error *error)
{
    CURL *easy = fetch->easy;
    CURLcode configured;
    const struct fmd_http_options *options = fetch->request->http_options;
    const char *proxy = options != NULL && options->proxy_url != NULL ? options->proxy_url : "";
    const char *agent = options != NULL && options->user_agent != NULL ? options->user_agent : "aria2";
    bool verify_tls = options == NULL || !options->disable_tls_verification;
    long version = fetch->require_http2 ? CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE :
        fetch->loop ? CURL_HTTP_VERSION_2TLS : CURL_HTTP_VERSION_1_1;
    if ((configured = curl_easy_setopt(easy, CURLOPT_URL, url)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, version)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_PIPEWAIT, fetch->loop ? 1L : 0L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https")) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_PROXY, proxy)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_NOPROXY, "")) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_USERAGENT, agent)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, verify_tls ? 1L : 0L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, verify_tls ? 2L : 0L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_PROXY_SSL_VERIFYPEER, verify_tls ? 1L : 0L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_PROXY_SSL_VERIFYHOST, verify_tls ? 2L : 0L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 60L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 60L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_RANGE, range)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_COOKIE, cookie)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, receive_body)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_WRITEDATA, (void *)fetch)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, poll_cancellation)) != CURLE_OK ||
        (configured = curl_easy_setopt(easy, CURLOPT_XFERINFODATA, (void *)fetch->receiver)) != CURLE_OK) {
        return curl_error(error, classify_curl(configured), "Could not configure an HTTP request");
    }
    return FMD_OK;
}

static char *resolve_redirect(CURL *easy)
{
    struct curl_header *location = NULL;
    char *effective = NULL;
    if (curl_easy_header(easy, "Location", 0, CURLH_HEADER, -1, &location) != CURLHE_OK ||
        location->amount != 1 || *location->value == '\0' ||
        curl_easy_getinfo(easy, CURLINFO_EFFECTIVE_URL, &effective) != CURLE_OK || effective == NULL) {
        return NULL;
    }
    /* URL-part normalization changes percent-escape spelling in signed queries. */
    return fmd_resolve_url(effective, location->value);
}

static enum fmd_status fetch_response(struct curl_fetch *fetch, char **redirect, struct fmd_error *error)
{
    CURLcode result;
    {
        FMD_SCOPE("http.perform");
        result = fetch->loop ? fmd_curl_loop_perform(fetch->loop, fetch->easy, fetch->receiver) :
            curl_easy_perform(fetch->easy);
#ifdef FMD_PROFILE
        if (fmd_scope_.event != NULL) {
            const CURLINFO keys[] = {CURLINFO_NAMELOOKUP_TIME_T, CURLINFO_CONNECT_TIME_T,
                                     CURLINFO_APPCONNECT_TIME_T, CURLINFO_STARTTRANSFER_TIME_T, CURLINFO_TOTAL_TIME_T};
            int64_t times[6];
            for (size_t i = 0; i < 5; ++i) {
                curl_off_t value;
                times[i] = curl_easy_getinfo(fetch->easy, keys[i], &value) == CURLE_OK ? value : -1;
            }
            long opened;
            times[5] = curl_easy_getinfo(fetch->easy, CURLINFO_NUM_CONNECTS, &opened) == CURLE_OK ? opened : -1;
            fmd_profile_http(fmd_scope_, times);
            FMD_VALUES(0, result);
        }
#endif
    }
    if (result == CURLE_ABORTED_BY_CALLBACK || cancelled(fetch->receiver)) {
        return curl_error(error, FMD_CANCELLED, "Download cancelled");
    }
    if (!fetch->checked_response) {
        long response_status = 0;
        if (result == CURLE_OK || (classify_curl(result) == FMD_HTTP_ERROR &&
            curl_easy_getinfo(fetch->easy, CURLINFO_RESPONSE_CODE, &response_status) == CURLE_OK &&
            response_status >= 200)) {
            fetch->status = announce_response(fetch);
        }
    }
    if (fetch->status == FMD_UNSUPPORTED && fetch->require_http2 && !fetch->sink_failed) {
        return curl_error(error, FMD_UNSUPPORTED, "The server did not negotiate HTTP/2");
    }
    if (redirect_status(fetch->http_status)) {
        *redirect = resolve_redirect(fetch->easy);
        if (*redirect != NULL) {
            return FMD_OK;
        }
    }
    if (fetch->status != FMD_OK) {
        enum fmd_status status = curl_error(error, fetch->status, "HTTP response could not be accepted");
        if (error != NULL && !fetch->sink_failed) {
            error->http_status = fetch->http_status;
            error->retry_after_ms = fetch->retry_after_ms;
        }
        return status;
    }
    if (result != CURLE_OK) {
        return curl_error(error, classify_curl(result), curl_easy_strerror(result));
    }
    if (fetch->has_response_length && fetch->received != fetch->response_length) {
        return curl_error(error, FMD_HTTP_ERROR, "HTTP body ended before the declared length");
    }
    return FMD_OK;
}

static enum fmd_status fetch_url(void *context, const struct fmd_request *request,
                                 const struct fmd_receiver *receiver, struct fmd_error *error)
{
    if (cancelled(receiver)) {
        return curl_error(error, FMD_CANCELLED, "Download cancelled");
    }
    uint64_t range_end = 0;
    char range[48] = "0-";
    if (request->has_range) {
        int size;
        if (request->range_length == 0) {
            size = snprintf(range, sizeof(range), "%" PRIu64 "-", request->range_offset);
        } else {
            if (request->range_length - 1 > UINT64_MAX - request->range_offset) {
                return curl_error(error, FMD_INVALID_ARGUMENT, "Invalid HTTP byte range");
            }
            range_end = request->range_offset + (request->range_length - 1);
            size = snprintf(range, sizeof(range), "%" PRIu64 "-%" PRIu64, request->range_offset, range_end);
        }
        if (size < 0 || (size_t)size >= sizeof(range)) {
            return curl_error(error, FMD_INVALID_ARGUMENT, "Invalid HTTP byte range");
        }
    }
    struct curl_adapter *adapter = context;
    CURL *easy = borrow_handle(adapter);
    if (easy == NULL) {
        return curl_error(error, FMD_OUT_OF_MEMORY, "Could not allocate an HTTP request");
    }
    /* curl_easy_reset clears the trust store between requests. */
    if (adapter->options.ca_file != NULL && *adapter->options.ca_file != '\0') {
        CURLcode trust = curl_easy_setopt(easy, CURLOPT_CAINFO, adapter->options.ca_file);
        if (trust != CURLE_OK) {
            curl_easy_cleanup(easy);
            return curl_error(error, classify_curl(trust), "Could not configure the CA file");
        }
    }
    CURLcode cookie_engine = curl_easy_setopt(easy, CURLOPT_COOKIEFILE, "");
    if (cookie_engine != CURLE_OK) {
        curl_easy_cleanup(easy);
        return curl_error(error, classify_curl(cookie_engine), "Could not allocate HTTP cookie state");
    }

    enum fmd_status status = FMD_OK;
    char *redirect = NULL;
    for (size_t hop = 0;; ++hop) {
        const char *url = redirect != NULL ? redirect : request->url;
        struct curl_slist *headers = NULL;
        char *cookie = NULL;
        status = request_headers(request, hop == 0 || same_origin(request->url, url), &headers, &cookie);
        bool require_http2 = adapter->options.http_version == FMD_CURL_HTTP_2;
        bool multiplex = require_http2 || (adapter->loop.multi && curl_strnequal(url, "https://", 8));
        struct curl_fetch fetch = {
            .easy = easy, .request = request, .receiver = receiver, .range_end = range_end,
            .loop = multiplex ? &adapter->loop : NULL, .require_http2 = require_http2
        };
        if (status == FMD_OK) {
            status = configure_request(&fetch, url, request->has_range || request->probe_range ? range : NULL,
                                       headers, cookie, error);
        } else {
            (void)curl_error(error, status, "Invalid or unavailable HTTP request headers");
        }
        free(redirect);
        redirect = NULL;
        if (status == FMD_OK) {
            status = fetch_response(&fetch, &redirect, error);
        }
        free(cookie);
        curl_slist_free_all(headers);
        if (status != FMD_OK || redirect == NULL) {
            break;
        }
        if (hop == MAX_REDIRECTS) {
            status = curl_error(error, FMD_HTTP_ERROR, "HTTP redirect limit exceeded");
            if (error != NULL) {
                error->http_status = fetch.http_status;
            }
            break;
        }
    }
    free(redirect);
    if (curl_easy_setopt(easy, CURLOPT_COOKIELIST, "ALL") == CURLE_OK) {
        release_handle(adapter, easy);
    } else {
        curl_easy_cleanup(easy);
    }
    return status;
}

enum fmd_status fmd_curl_open(struct fmd_transport *transport, struct fmd_error *error)
{
    return fmd_curl_open_with_options(transport, NULL, error);
}

enum fmd_status fmd_curl_open_with_options(struct fmd_transport *transport,
                                            const struct fmd_curl_options *options, struct fmd_error *error)
{
    if (!transport || (options && options->http_version != FMD_CURL_AUTO &&
                       options->http_version != FMD_CURL_HTTP_1_1 && options->http_version != FMD_CURL_HTTP_2)) {
        return curl_error(error, FMD_INVALID_ARGUMENT, "Invalid curl transport options");
    }
    struct curl_adapter *adapter = calloc(1, sizeof(*adapter));
    if (adapter == NULL) {
        return curl_error(error, FMD_OUT_OF_MEMORY, "Could not allocate the HTTP adapter");
    }
    CURLcode initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) {
        free(adapter);
        enum fmd_status status = initialized == CURLE_OUT_OF_MEMORY ? FMD_OUT_OF_MEMORY : FMD_HTTP_ERROR;
        return curl_error(error, status, "Could not initialize libcurl");
    }
    if (options) {
        adapter->options = *options;
    }
    bool require_http2 = adapter->options.http_version == FMD_CURL_HTTP_2;
    const curl_version_info_data *version = curl_version_info(CURLVERSION_NOW);
    bool http2 = version && (version->features & CURL_VERSION_HTTP2);
    if (require_http2 && !http2) {
        curl_global_cleanup();
        free(adapter);
        return curl_error(error, FMD_UNSUPPORTED, "libcurl was built without HTTP/2");
    }
    if (http2 && adapter->options.http_version != FMD_CURL_HTTP_1_1 &&
        !fmd_curl_loop_start(&adapter->loop, require_http2)) {
        curl_global_cleanup();
        free(adapter);
        return curl_error(error, FMD_SYSTEM_ERROR, "Could not start the HTTP/2 transport");
    }
    for (size_t i = 0; i < IDLE_HANDLES; ++i) {
        atomic_init(&adapter->idle[i], NULL);
    }
    *transport = (struct fmd_transport){ .context = adapter, .fetch = fetch_url };
    return FMD_OK;
}

void fmd_curl_close(const struct fmd_transport *transport)
{
    struct curl_adapter *adapter = transport->context;
    if (adapter->loop.multi) {
        fmd_curl_loop_stop(&adapter->loop);
    }
    for (size_t i = 0; i < IDLE_HANDLES; ++i) {
        CURL *easy = atomic_load(&adapter->idle[i]);
        if (easy != NULL) {
            curl_easy_cleanup(easy);
        }
    }
    free(adapter);
    curl_global_cleanup();
}
