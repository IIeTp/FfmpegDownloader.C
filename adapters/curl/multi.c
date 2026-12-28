#include "multi.h"

/* A fetch lends the easy handle and its callbacks to the loop until completion.
 * Only the loop thread operates on attached handles. No receiver runs with
 * the queue mutex held. */
struct curl_job {
    CURL *easy;
    const struct fmd_receiver *receiver;
    struct curl_job *next;
    fmd_condition finished;
    CURLcode result;
    bool done;
};

static void complete(struct curl_loop *loop, struct curl_job *job, CURLcode result)
{
    fmd_lock(&loop->mutex);
    job->result = result;
    job->done = true;
    fmd_notify_one(&job->finished);
    fmd_unlock(&loop->mutex);
    /* The submitting thread can now destroy the job. */
}

static void detach(struct curl_loop *loop, struct curl_job **link, CURLcode result)
{
    struct curl_job *job = *link;
    *link = job->next;
    (void)curl_multi_remove_handle(loop->multi, job->easy);
    complete(loop, job, result);
}

static bool accept_jobs(struct curl_loop *loop, struct curl_job **active)
{
    fmd_lock(&loop->mutex);
    while (!loop->stopped && !loop->pending && !*active) {
        fmd_wait(&loop->work, &loop->mutex);
    }
    struct curl_job *pending = loop->pending;
    loop->pending = NULL;
    loop->tail = &loop->pending;
    bool stopped = loop->stopped;
    fmd_unlock(&loop->mutex);

    while (pending) {
        struct curl_job *job = pending;
        pending = job->next;
        CURLMcode code = curl_multi_add_handle(loop->multi, job->easy);
        if (code != CURLM_OK) {
            complete(loop, job, code == CURLM_OUT_OF_MEMORY ? CURLE_OUT_OF_MEMORY : CURLE_FAILED_INIT);
        } else {
            job->next = *active;
            *active = job;
        }
    }
    return !stopped;
}

static void run_loop(void *context)
{
    struct curl_loop *loop = context;
    struct curl_job *active = NULL;
    while (accept_jobs(loop, &active)) {
        int running;
        if (curl_multi_perform(loop->multi, &running) != CURLM_OK) {
            break;
        }
        CURLMsg *message;
        int remaining;
        while ((message = curl_multi_info_read(loop->multi, &remaining)) != NULL) {
            if (message->msg != CURLMSG_DONE) {
                continue;
            }
            struct curl_job **link = &active;
            while (*link && (*link)->easy != message->easy_handle) {
                link = &(*link)->next;
            }
            if (*link) {
                detach(loop, link, message->data.result);
            }
        }
        /* libcurl can defer progress callbacks on idle or queued streams. */
        struct curl_job **link = &active;
        while (*link) {
            const struct fmd_receiver *receiver = (*link)->receiver;
            if (receiver->is_cancelled && receiver->is_cancelled(receiver->context)) {
                detach(loop, link, CURLE_ABORTED_BY_CALLBACK);
            } else {
                link = &(*link)->next;
            }
        }
        if (active && curl_multi_poll(loop->multi, NULL, 0, 100, NULL) != CURLM_OK) {
            break;
        }
    }

    /* A multi-level error invalidates the loop. Release both attached jobs
     * and submissions that raced with the failure. */
    fmd_lock(&loop->mutex);
    loop->stopped = true;
    struct curl_job *pending = loop->pending;
    loop->pending = NULL;
    fmd_unlock(&loop->mutex);
    while (active) {
        detach(loop, &active, CURLE_FAILED_INIT);
    }
    while (pending) {
        struct curl_job *job = pending;
        pending = job->next;
        complete(loop, job, CURLE_FAILED_INIT);
    }
}

bool fmd_curl_loop_start(struct curl_loop *loop, bool require_http2)
{
    if (!fmd_sync_init(&loop->mutex, &loop->work)) {
        return false;
    }
    loop->call = (struct fmd_thread_call){ .run = run_loop, .context = loop };
    loop->tail = &loop->pending;
    loop->multi = curl_multi_init();
    if (loop->multi &&
        curl_multi_setopt(loop->multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX) == CURLM_OK &&
        (!require_http2 || curl_multi_setopt(loop->multi, CURLMOPT_MAX_HOST_CONNECTIONS, 1L) == CURLM_OK) &&
        fmd_thread_start(&loop->thread, &loop->call)) {
        return true;
    }
    if (loop->multi) {
        curl_multi_cleanup(loop->multi);
    }
    fmd_sync_destroy(&loop->mutex, &loop->work);
    return false;
}

CURLcode fmd_curl_loop_perform(struct curl_loop *loop, CURL *easy, const struct fmd_receiver *receiver)
{
    struct curl_job job = { .easy = easy, .receiver = receiver, .result = CURLE_FAILED_INIT };
    if (!fmd_condition_init(&job.finished)) {
        return CURLE_FAILED_INIT;
    }
    fmd_lock(&loop->mutex);
    if (!loop->stopped) {
        *loop->tail = &job;
        loop->tail = &job.next;
        fmd_notify_one(&loop->work);
        (void)curl_multi_wakeup(loop->multi);
        while (!job.done) {
            fmd_wait(&job.finished, &loop->mutex);
        }
    }
    fmd_unlock(&loop->mutex);
    fmd_condition_destroy(&job.finished);
    return job.result;
}

void fmd_curl_loop_stop(struct curl_loop *loop)
{
    fmd_lock(&loop->mutex);
    loop->stopped = true;
    fmd_notify_one(&loop->work);
    fmd_unlock(&loop->mutex);
    fmd_thread_join(loop->thread);
    curl_multi_cleanup(loop->multi);
    fmd_sync_destroy(&loop->mutex, &loop->work);
}
