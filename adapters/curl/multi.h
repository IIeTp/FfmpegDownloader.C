#ifndef FMD_CURL_MULTI_H
#define FMD_CURL_MULTI_H

#include "ffmpeg_downloader.h"
#include <curl/curl.h>
#include "platform.h"

struct curl_job;

struct curl_loop {
    CURLM *multi;
    fmd_thread thread;
    struct fmd_thread_call call;
    fmd_mutex mutex;
    fmd_condition work;
    struct curl_job *pending;
    struct curl_job **tail;
    bool stopped;
};

bool fmd_curl_loop_start(struct curl_loop *loop, bool require_http2);
CURLcode fmd_curl_loop_perform(struct curl_loop *loop, CURL *easy, const struct fmd_receiver *receiver);
void fmd_curl_loop_stop(struct curl_loop *loop);

#endif
