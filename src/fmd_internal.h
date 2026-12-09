#ifndef FMD_INTERNAL_H
#define FMD_INTERNAL_H

#include "ffmpeg_downloader.h"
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

struct fmd_input_data {
    struct fmd_buffer *segments;
    size_t segment_count;
};

enum fmd_status fmd_fail(struct fmd_error *error, enum fmd_status status, const char *message);
bool fmd_cancelled(const struct fmd_plan *plan);
enum fmd_status fmd_download(const struct fmd_plan *plan, struct fmd_input_data *inputs, struct fmd_error *error);
enum fmd_status fmd_mux(const struct fmd_plan *plan, const struct fmd_input_data *inputs, FILE *output,
                       struct fmd_error *error);
enum fmd_status fmd_publish_mux(const struct fmd_plan *plan, const struct fmd_input_data *inputs,
                               struct fmd_error *error);

#endif
