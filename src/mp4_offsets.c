#include "mp4_offsets.h"

#include <libavutil/error.h>
#include <stdckdint.h>
#include <string.h>

static uint64_t big_endian(const unsigned char *data, size_t length)
{
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        value = (value << 8) | data[i];
    }
    return value;
}

static int fill_header(struct fmd_mp4_stream *stream, void *context, fmd_read_fragment read,
                        size_t size, uint64_t end, bool wait)
{
    if (stream->size >= size) {
        return 0;
    }
    if (end < stream->position || size - stream->size > end - stream->position) {
        return AVERROR_INVALIDDATA;
    }
    while (stream->size < size) {
        int count = read(context, stream->header + stream->size, size - stream->size, wait);
        if (count <= 0) {
            return count == 0 ? AVERROR_INVALIDDATA : count;
        }
        stream->size += (size_t)count;
        stream->position += (uint64_t)count;
    }
    return 0;
}

static int transform_header(struct fmd_mp4_stream *stream, void *context, fmd_read_fragment read, bool wait)
{
    uint64_t start = stream->position - stream->size;
    if (start == stream->traf_end) {
        stream->traf_end = 0;
    }
    if (start == stream->moof_end) {
        stream->moof_end = 0;
    }
    uint64_t parent = stream->traf_end != 0 ? stream->traf_end :
        stream->moof_end != 0 ? stream->moof_end : stream->length;
    int status = fill_header(stream, context, read, 8, parent, wait);
    if (status < 0) {
        return status;
    }
    uint64_t size = big_endian(stream->header, 4);
    size_t header_size = 8;
    if (size == 1) {
        header_size = 16;
        status = fill_header(stream, context, read, header_size, parent, wait);
        if (status < 0) {
            return status;
        }
        size = big_endian(stream->header + 8, 8);
    } else if (size == 0) {
        size = parent - start;
    }
    if (size < header_size || size > parent - start) {
        return AVERROR_INVALIDDATA;
    }
    uint64_t end = start + size;
    const uint8_t *type = stream->header + 4;
    if (stream->moof_end == 0 && memcmp(type, "moof", 4) == 0) {
        stream->moof_end = end;
    } else if (stream->moof_end != 0 && stream->traf_end == 0 && memcmp(type, "traf", 4) == 0) {
        stream->traf_end = end;
    } else {
        if (stream->traf_end != 0 && memcmp(type, "tfhd", 4) == 0) {
            status = fill_header(stream, context, read, header_size + 8, end, wait);
            if (status < 0) {
                return status;
            }
            if ((stream->header[header_size + 3] & 1u) != 0) {
                status = fill_header(stream, context, read, header_size + 16, end, wait);
                if (status < 0) {
                    return status;
                }
                uint8_t *field = stream->header + header_size + 8;
                uint64_t source = big_endian(field, 8);
                uint64_t relocated;
                if (source < stream->source_offset || source - stream->source_offset >= stream->length ||
                    ckd_add(&relocated, source - stream->source_offset, stream->virtual_offset) ||
                    relocated > INT64_MAX) {
                    return AVERROR_INVALIDDATA;
                }
                for (size_t i = 8; i != 0; --i) {
                    field[i - 1] = (uint8_t)relocated;
                    relocated >>= 8;
                }
            }
        }
        stream->skip = end - stream->position;
    }
    stream->transformed = true;
    return 0;
}

bool fmd_mp4_stream_drained(const struct fmd_mp4_stream *stream)
{
    return stream->position == stream->length && stream->skip == 0 &&
        (stream->size == 0 || (stream->transformed && stream->emitted == stream->size));
}

int fmd_read_relocated_mp4(struct fmd_mp4_stream *stream, void *context, fmd_read_fragment read,
                            uint8_t *destination, size_t capacity, bool wait)
{
    size_t copied = 0;
    while (copied < capacity) {
        if (stream->transformed) {
            size_t bytes = stream->size - stream->emitted;
            if (bytes > capacity - copied) {
                bytes = capacity - copied;
            }
            memcpy(destination + copied, stream->header + stream->emitted, bytes);
            copied += bytes;
            stream->emitted += bytes;
            if (stream->emitted == stream->size) {
                stream->size = stream->emitted = 0;
                stream->transformed = false;
            }
        } else if (fmd_mp4_stream_drained(stream)) {
            uint8_t extra;
            int count = read(context, &extra, 1, wait && copied == 0);
            if (count > 0) {
                return AVERROR_INVALIDDATA;
            }
            return copied > 0 && (count == 0 || count == AVERROR(EAGAIN)) ? (int)copied : count;
        } else if (stream->skip != 0) {
            size_t bytes = capacity - copied;
            if (stream->skip < bytes) {
                bytes = (size_t)stream->skip;
            }
            int count = read(context, destination + copied, bytes, wait && copied == 0);
            if (count <= 0) {
                return count == AVERROR(EAGAIN) && copied > 0 ? (int)copied :
                    count == 0 ? AVERROR_INVALIDDATA : count;
            }
            copied += (size_t)count;
            stream->position += (uint64_t)count;
            stream->skip -= (uint64_t)count;
        } else {
            int status = transform_header(stream, context, read, wait && copied == 0);
            if (status < 0) {
                return status == AVERROR(EAGAIN) && copied > 0 ? (int)copied : status;
            }
        }
    }
    return (int)copied;
}
