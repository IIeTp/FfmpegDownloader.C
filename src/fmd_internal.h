#ifndef FMD_INTERNAL_H
#define FMD_INTERNAL_H

#include "ffmpeg_downloader.h"
#include "platform.h"
#include <stdatomic.h>
#include <stdio.h>

struct fmd_block {
    struct fmd_block *next;
    size_t length;
    unsigned char data[65536];
};

struct fmd_buffer {
    struct fmd_block *head;
    struct fmd_block *tail;
    size_t length;
};

struct fmd_ready_segment {
    struct fmd_block *head;
    int64_t end_us;
    bool ready;
};

struct fmd_input_data {
    struct fmd_ready_segment *segments;
    size_t assigned;
    size_t demand; /* SIZE_MAX when the reader has no outstanding request. */
    size_t first_media;
    _Atomic int64_t mux_end_us;
};

struct fmd_session {
    const struct fmd_plan *plan;
    struct fmd_input_data *inputs;
    fmd_mutex mutex;
    fmd_condition changed;
    fmd_thread *workers;
    struct fmd_thread_call download_call;
    size_t worker_count;
    size_t work_count;
    size_t remaining_to_assign;
    size_t completed;
    size_t outstanding_media;
    size_t dispatch_window;
    bool has_timeline;
    atomic_bool stopped;
    struct fmd_error failure;
};

enum fmd_status fmd_fail(struct fmd_error *error, enum fmd_status status, const char *message);
bool fmd_cancelled(const struct fmd_plan *plan);
bool fmd_valid_request(const struct fmd_request *request);
int64_t fmd_demand_clock(const struct fmd_session *session, size_t input);
void fmd_release_blocks(struct fmd_block *block);
enum fmd_status fmd_start_downloads(struct fmd_session *session, struct fmd_error *error);
enum fmd_status fmd_finish_downloads(struct fmd_session *session, enum fmd_status status,
                                     struct fmd_error *error);
/* 1 acquired and transfers ownership, 0 would block, -1 stopped. */
int fmd_take_segment(struct fmd_session *session, size_t input, size_t ordinal,
                     bool wait, struct fmd_block **blocks);
void fmd_segment_consumed(struct fmd_session *session, size_t input, size_t ordinal);
enum fmd_status fmd_mux(struct fmd_session *session, FILE *output, struct fmd_error *error);
enum fmd_status fmd_publish_mux(struct fmd_session *session, struct fmd_error *error);

#endif
