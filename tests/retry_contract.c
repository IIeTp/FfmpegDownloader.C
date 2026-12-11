#include "fmd_internal.h"
#include "test_ffmpeg.h"

#include <stdlib.h>
#include <string.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        (void)fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expression); \
        exit(1); \
    } \
} while (0)

enum scenario {
    GATEWAY, EXHAUSTED, RESUME, CHANGE, REWIND, TLS, TLS_SENSITIVE, FALLBACK,
    FALLBACK_DEFAULT, FALLBACK_NONE, RETRIES_OVERRIDE, DELAY_OVERRIDE, MALFORMED_RANGE,
    CONTRADICTORY_LENGTH, BODY_OVERRUN, SHORT_BODY, SINK_FAILURE
};

struct fixture {
    enum scenario scenario;
    unsigned int attempts;
    unsigned int begin_calls;
    unsigned int resets;
    unsigned int fallbacks;
    char bytes[6];
    size_t written;
};

static enum fmd_status begin_sink(void *opaque, const struct fmd_response *response)
{
    struct fixture *fixture = opaque;
    CHECK(response->has_content_length && response->content_length == 6);
    ++fixture->begin_calls;
    return FMD_OK;
}

static enum fmd_status write_sink(void *opaque, const void *data, size_t length)
{
    struct fixture *fixture = opaque;
    if (fixture->scenario == SINK_FAILURE) {
        return FMD_HTTP_ERROR;
    }
    CHECK(length <= sizeof(fixture->bytes) - fixture->written);
    memcpy(fixture->bytes + fixture->written, data, length);
    fixture->written += length;
    return FMD_OK;
}

static bool reset_sink(void *opaque)
{
    struct fixture *fixture = opaque;
    fixture->written = 0;
    ++fixture->resets;
    return true;
}

static enum fmd_status http_failure(struct fmd_error *error, unsigned int status)
{
    (void)fmd_fail(error, FMD_HTTP_ERROR, "Fixture HTTP failure");
    error->http_status = status;
    return FMD_HTTP_ERROR;
}

static enum fmd_status fetch(void *opaque, const struct fmd_request *request,
                            const struct fmd_receiver *receiver, struct fmd_error *error)
{
    struct fixture *fixture = opaque;
    ++fixture->attempts;
    if (fixture->scenario == GATEWAY && fixture->attempts <= 6) {
        return http_failure(error, 503);
    }
    if (fixture->scenario == EXHAUSTED) {
        return http_failure(error, 500);
    }
    if (fixture->scenario == TLS || fixture->scenario == TLS_SENSITIVE) {
        return fmd_fail(error, FMD_TLS_ERROR, "Fixture TLS failure");
    }
    if (fixture->scenario == DELAY_OVERRIDE && fixture->attempts == 1) {
        return http_failure(error, 500);
    }
    if (fixture->scenario == FALLBACK || fixture->scenario == FALLBACK_DEFAULT || fixture->scenario == FALLBACK_NONE ||
        fixture->scenario == RETRIES_OVERRIDE) {
        if (fixture->attempts == 1) {
            CHECK(strcmp(request->url, "https://origin.test/resource") == 0);
            return http_failure(error, fixture->scenario == RETRIES_OVERRIDE ? 500 : 401);
        }
        CHECK(strcmp(request->url, "https://alternate.test/resource") == 0);
        CHECK(request->header_count == 1 && strcmp(request->headers[0].name, "X-Refresh") == 0);
        CHECK(request->cookie_count == 1 && strcmp(request->cookies[0].name, "refresh") == 0);
        if (fixture->scenario == FALLBACK_DEFAULT) {
            return http_failure(error, 401);
        }
    }

    bool ranged = request->has_range;
    bool resuming = ranged && fixture->attempts == 2;
    if (ranged) {
        CHECK(request->has_range && request->range_offset == (resuming ? 103u : 100u));
        CHECK(request->range_length == (resuming ? 3u : 6u));
        CHECK(resuming ? request->if_range != NULL && strcmp(request->if_range, "\"entity\"") == 0 :
              request->if_range == NULL);
    }
    struct fmd_response response = {
        .effective_url = request->url, .etag = resuming && fixture->scenario == CHANGE ? "\"changed\"" : "\"entity\"",
        .http_status = ranged ? 206u : 200u, .has_range = ranged, .has_resource_length = ranged, .identity_encoding = true,
        .has_content_length = true, .content_length = fixture->scenario == CONTRADICTORY_LENGTH ? 0u : resuming ? 3u : 6u,
        .range_start = resuming ? 103u : 100u, .range_end = fixture->scenario == MALFORMED_RANGE ? 106u : 105u,
        .resource_length = 500
    };
    enum fmd_status status = receiver->begin(receiver->context, &response);
    if (status != FMD_OK) {
        return status;
    }
    if (fixture->scenario == BODY_OVERRUN) {
        return receiver->write(receiver->context, "abcdefg", 7);
    }
    if (fixture->scenario == SHORT_BODY && fixture->attempts == 1) {
        return receiver->write(receiver->context, "abc", 3);
    }
    if ((ranged || fixture->scenario == REWIND) && fixture->attempts == 1) {
        status = receiver->write(receiver->context, "abc", 3);
        return status == FMD_OK ? http_failure(error, response.http_status) : status;
    }
    return receiver->write(receiver->context, resuming ? "def" : "abcdef", resuming ? 3 : 6);
}

static enum fmd_status fallback(void *opaque, const struct fmd_fallback_context *failure,
                                struct fmd_request *replacement)
{
    struct fixture *fixture = opaque;
    const struct fmd_request *failed = failure->failed;
    const struct fmd_error *error = failure->error;
    CHECK(failure->attempt == fixture->fallbacks && !failure->is_cancelled(failure->cancel_context));
    if (fixture->scenario == RETRIES_OVERRIDE) {
        CHECK(error->http_status == 500 && error->code == FMD_RETRY_EXHAUSTED && error->cause == FMD_HTTP_ERROR);
    } else {
        CHECK((fixture->scenario == FALLBACK || fixture->scenario == FALLBACK_DEFAULT) && error->http_status == 401);
    }
    CHECK(failed->header_count == 1 && failed->cookie_count == 1);
    ++fixture->fallbacks;
    static const struct fmd_header headers[] = { { "X-Refresh", "new" } };
    static const struct fmd_header cookies[] = { { "refresh", "new" } };
    *replacement = (struct fmd_request){ .url = "https://alternate.test/resource",
        .headers = headers, .header_count = 1, .cookies = cookies, .cookie_count = 1 };
    return FMD_OK;
}

static void check_scenario(enum scenario scenario, enum fmd_status expected, unsigned int attempts,
                           unsigned int begin_calls, unsigned int resets)
{
    struct fixture fixture = { .scenario = scenario };
    struct fmd_retry_policy retry = { .max_retries = scenario == GATEWAY ? 0u : 1u, .reconnect = true,
        .max_fallbacks = 1, .fallback = fallback, .fallback_context = &fixture };
    struct fmd_input input = { .retry_policy = &retry };
    struct fmd_transport transport = { .context = &fixture, .fetch = fetch };
    struct fmd_plan plan = {
        .inputs = &input, .input_count = 1, .transport = &transport, .enable_sensitive_diagnostics = scenario == TLS_SENSITIVE
    };
    struct fmd_session session = { .plan = &plan };
    atomic_init(&session.stopped, false);
    CHECK(fmd_sync_init(&session.mutex, &session.changed));
    struct fmd_receiver receiver = { .context = &fixture, .begin = begin_sink, .write = write_sink, .reset = reset_sink };
    struct fmd_header headers[] = { { "Authorization", "old" } };
    struct fmd_header cookies[] = { { "origin", "old" } };
    bool ranged = scenario == RESUME || scenario == CHANGE || scenario == MALFORMED_RANGE;
    struct fmd_request request = { .url = "https://origin.test/resource", .headers = headers, .header_count = 1,
        .cookies = cookies, .cookie_count = 1, .has_range = ranged, .range_offset = ranged ? 100u : 0u,
        .range_length = ranged ? 6u : 0u, .expected_length = scenario == CONTRADICTORY_LENGTH ? 6u : 0u };
    struct fmd_error error = {0};
    if (scenario == FALLBACK_DEFAULT) {
        retry = fmd_default_retry_policy();
        CHECK(retry.max_retries == 5 && retry.delay_ms == 2000 && retry.reconnect && retry.max_fallbacks == 5);
        CHECK(retry.fallback == NULL);
        retry.fallback = fallback;
        retry.fallback_context = &fixture;
        input.retry_policy = NULL;
        plan.retry_policy = &retry;
    } else if (scenario == FALLBACK_NONE) {
        input.retry_policy = NULL;
    } else if (scenario == RETRIES_OVERRIDE || scenario == DELAY_OVERRIDE) {
        input.retry_policy = NULL;
        plan.retry_policy = &retry;
        if (scenario == RETRIES_OVERRIDE) {
            input.retry_overrides.override_max_retries = true;
        } else {
            input.retry_overrides.override_delay = true;
            retry.delay_ms = UINT64_MAX;
            retry.max_fallbacks = 0;
        }
    } else if (scenario != FALLBACK && scenario != SINK_FAILURE && expected != FMD_RESPONSE_DATA_ERROR) {
        retry.max_fallbacks = 0;
    }
    CHECK(fmd_fetch_segment(&session, 0, &request, &receiver, &error) == expected);
    CHECK(error.code == expected && fixture.attempts == attempts && fixture.begin_calls == begin_calls && fixture.resets == resets);
    unsigned int expected_fallbacks = scenario == FALLBACK_DEFAULT ? 5u :
        scenario == FALLBACK || scenario == RETRIES_OVERRIDE ? 1u : 0u;
    CHECK(fixture.fallbacks == expected_fallbacks);
    if (expected == FMD_OK) {
        CHECK(fixture.written == 6 && memcmp(fixture.bytes, "abcdef", 6) == 0);
    } else if (expected == FMD_RETRY_EXHAUSTED) {
        CHECK(error.cause == FMD_HTTP_ERROR && error.http_status == 500);
    } else if (expected == FMD_RESOURCE_CHANGED) {
        CHECK(fixture.written == 3 && memcmp(fixture.bytes, "abc", 3) == 0);
    } else if (expected == FMD_TLS_ERROR) {
        CHECK(strcmp(error.message, scenario == TLS_SENSITIVE ? "Fixture TLS failure" : "Segment transport failed") == 0);
    } else if (expected == FMD_RESPONSE_DATA_ERROR || scenario == SINK_FAILURE) {
        CHECK(fixture.written == 0);
    }
    fmd_sync_destroy(&session.mutex, &session.changed);
}

static void check_http_urls(void)
{
    const char *valid[] = {
        "HTTP://Fixture.test:65535/resource?query=hello", "http://fixture.test:/", "http://fixture.test:0/",
        "https://[::1]:443/", "https://[fe80::a%25ether0]:80/", "http://[::ffff:192.0.2.1]/",
        "http://[v1.address:section]/", "http://m\xc3\xbcnich.test/"
    };
    const char *invalid[] = {
        "http://", "http://:80/", "http://fixture.test:65536/", "http://fixture.test:+80/",
        "http://fixture.test:80:90/", "http://user@fixture.test/", "http://[::1/", "http://::1/",
        "http://[]/", "http://[127.0.0.1]/", "http://[bad::ip]/", "http://[::1]more/",
        "http://[fe80::1%25]/", "http://[fe80::1%eth0]/", "http://[v.bad]/", "http://fixture%xy.test/"
    };
    for (size_t i = 0; i < sizeof(valid) / sizeof(*valid); ++i) {
        CHECK(fmd_valid_request(&(struct fmd_request){.url = valid[i]}));
        CHECK(fmd_valid_http_options(&(struct fmd_http_options){.proxy_url = valid[i]}));
    }
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        CHECK(!fmd_valid_request(&(struct fmd_request){.url = invalid[i]}));
        CHECK(!fmd_valid_http_options(&(struct fmd_http_options){.proxy_url = invalid[i]}));
    }
    CHECK(fmd_same_origin("https://[::1]", "HTTPS://[::1]:443/other"));
    CHECK(!fmd_same_origin("http://[fe80::1%25ETH0]", "http://[fe80::1%25eth0]"));
}

int main(void)
{
    if (!fmd_test_load_ffmpeg()) {
        return 1;
    }
    check_scenario(GATEWAY, FMD_OK, 7, 1, 0);
    check_scenario(EXHAUSTED, FMD_RETRY_EXHAUSTED, 2, 0, 0);
    check_scenario(RESUME, FMD_OK, 2, 1, 0);
    check_scenario(CHANGE, FMD_RESOURCE_CHANGED, 2, 1, 0);
    check_scenario(REWIND, FMD_OK, 2, 2, 1);
    check_scenario(TLS, FMD_TLS_ERROR, 1, 0, 0);
    check_scenario(TLS_SENSITIVE, FMD_TLS_ERROR, 1, 0, 0);
    check_scenario(FALLBACK, FMD_OK, 2, 1, 0);
    check_scenario(FALLBACK_DEFAULT, FMD_HTTP_ERROR, 6, 0, 0);
    check_scenario(FALLBACK_NONE, FMD_HTTP_ERROR, 1, 0, 0);
    check_scenario(RETRIES_OVERRIDE, FMD_OK, 2, 1, 0);
    check_scenario(DELAY_OVERRIDE, FMD_OK, 2, 1, 0);
    check_scenario(MALFORMED_RANGE, FMD_RESPONSE_DATA_ERROR, 1, 0, 0);
    check_scenario(CONTRADICTORY_LENGTH, FMD_RESPONSE_DATA_ERROR, 1, 0, 0);
    check_scenario(BODY_OVERRUN, FMD_RESPONSE_DATA_ERROR, 1, 1, 0);
    check_scenario(SHORT_BODY, FMD_OK, 2, 2, 1);
    check_scenario(SINK_FAILURE, FMD_HTTP_ERROR, 1, 1, 0);
    check_http_urls();
    return 0;
}
