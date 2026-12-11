#ifndef FMD_MP4_OFFSETS_H
#define FMD_MP4_OFFSETS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct fmd_mp4_stream {
    uint64_t source_offset;
    uint64_t virtual_offset;
    uint64_t length;
    uint64_t position;
    uint64_t moof_end;
    uint64_t traf_end;
    uint64_t skip;
    uint8_t header[32];
    size_t size;
    size_t emitted;
    bool transformed;
};

typedef int (*fmd_read_fragment)(void *, uint8_t *, size_t, bool);

/* The raw reader is bounded to this segment and returns 0 at its completed end. */
int fmd_read_relocated_mp4(struct fmd_mp4_stream *stream, void *context, fmd_read_fragment read,
                            uint8_t *destination, size_t capacity, bool wait);
bool fmd_mp4_stream_drained(const struct fmd_mp4_stream *stream);

#endif
