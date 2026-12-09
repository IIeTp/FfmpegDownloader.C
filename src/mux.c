#include "fmd_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>

enum { io_buffer_size = 32 * 1024 };

struct mux_clock {
    int64_t first_us;
    int64_t end_us;
    bool started;
};

struct mux_input {
    struct fmd_session *session;
    size_t input_index;
    size_t next_segment;
    struct fmd_block *block;
    size_t block_offset;
    AVIOContext *io;
    AVFormatContext *format;
    int *stream_map;
    struct mux_clock *clocks;
    unsigned int stream_map_count;
    AVPacket *pending;
    int64_t pending_time_us;
    bool has_pending;
};

// AVIOInterruptCB requires void * in the callback type.
// cppcheck-suppress constParameterCallback
static int interrupt_mux(void *opaque)
{
    const struct mux_input *input = opaque;
    return atomic_load_explicit(&input->session->stopped, memory_order_acquire) ||
        fmd_cancelled(input->session->plan);
}

static int reject_external_input(AVFormatContext *format, AVIOContext **io, const char *url,
                                 int flags, AVDictionary **options)
{
    (void)format;
    (void)io;
    (void)url;
    (void)flags;
    (void)options;
    return AVERROR(EACCES);
}

static int read_input(void *opaque, uint8_t *destination, int capacity)
{
    struct mux_input *input = opaque;
    if (interrupt_mux(input)) {
        return AVERROR_EXIT;
    }

    size_t segment_count = input->session->plan->inputs[input->input_index].segment_count;
    size_t copied = 0;
    while (copied < (size_t)capacity) {
        if (input->block == NULL) {
            if (input->next_segment == segment_count) {
                break;
            }
            int acquired = fmd_take_segment(input->session, input->input_index, input->next_segment,
                                             copied == 0, &input->block);
            if (acquired < 0) {
                return AVERROR_EXIT;
            }
            if (acquired == 0) {
                break;
            }
        }

        size_t available = input->block->length - input->block_offset;
        size_t remaining = (size_t)capacity - copied;
        size_t take = available < remaining ? available : remaining;
        memcpy(destination + copied, input->block->data + input->block_offset, take);
        copied += take;
        input->block_offset += take;
        if (input->block_offset == input->block->length) {
            struct fmd_block *finished = input->block;
            input->block = finished->next;
            input->block_offset = 0;
            free(finished);
            if (input->block == NULL) {
                fmd_segment_consumed(input->session, input->input_index, input->next_segment++);
            }
        }
    }
    return copied > 0 ? (int)copied : AVERROR_EOF;
}

static int write_output(void *opaque, const uint8_t *source, int length)
{
    FILE *file = opaque;
    return fwrite(source, 1, (size_t)length, file) == (size_t)length ? length : AVERROR(EIO);
}

static int64_t seek_output(void *opaque, int64_t offset, int whence)
{
    FILE *file = opaque;
    whence &= ~AVSEEK_FORCE;
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) {
        return AVERROR(ENOSYS);
    }
#ifdef _WIN32
    if (_fseeki64(file, offset, whence) == 0) {
        int64_t position = _ftelli64(file);
#else
    if (fseeko(file, offset, whence) == 0) {
        int64_t position = ftello(file);
#endif
        if (position >= 0) {
            return position;
        }
    }
    return AVERROR(EIO);
}

static void release_io(AVIOContext **io)
{
    if (*io != NULL) {
        // Probing can replace the original buffer. Free the current one.
        av_freep(&(*io)->buffer);
        avio_context_free(io);
    }
}

static int open_input(struct mux_input *input, struct fmd_session *session, size_t index)
{
    input->session = session;
    input->input_index = index;
    uint8_t *buffer = av_malloc(io_buffer_size);
    if (buffer == NULL) {
        return AVERROR(ENOMEM);
    }
    input->io = avio_alloc_context(buffer, io_buffer_size, 0, input, read_input, NULL, NULL);
    if (input->io == NULL) {
        av_free(buffer);
        return AVERROR(ENOMEM);
    }

    char *allowed_formats = av_strdup("mov,mpegts");
    if (allowed_formats == NULL) {
        return AVERROR(ENOMEM);
    }
    input->format = avformat_alloc_context();
    if (input->format == NULL) {
        av_free(allowed_formats);
        return AVERROR(ENOMEM);
    }
    input->format->pb = input->io;
    input->format->flags |= AVFMT_FLAG_CUSTOM_IO;
    input->format->format_whitelist = allowed_formats;
    input->format->io_open = reject_external_input;
    input->format->interrupt_callback = (AVIOInterruptCB){ interrupt_mux, input };

    enum fmd_input_format type = session->plan->inputs[index].format;
    const AVInputFormat *format = type == FMD_INPUT_AUTO ? NULL :
        av_find_input_format(type == FMD_INPUT_FMP4 ? "mov" : "mpegts");
    if (type != FMD_INPUT_AUTO && format == NULL) {
        return AVERROR_DEMUXER_NOT_FOUND;
    }
    int result = avformat_open_input(&input->format, NULL, format, NULL);
    if (result < 0) {
        return result;
    }
    result = avformat_find_stream_info(input->format, NULL);
    if (result < 0) {
        return result;
    }
    input->stream_map_count = input->format->nb_streams;
    if (input->stream_map_count == 0) {
        return AVERROR_STREAM_NOT_FOUND;
    }
    input->stream_map = av_calloc(input->stream_map_count, sizeof(*input->stream_map));
    if (session->has_timeline) {
        input->clocks = av_calloc(input->stream_map_count, sizeof(*input->clocks));
        if (input->clocks == NULL) {
            return AVERROR(ENOMEM);
        }
    }
    input->pending = av_packet_alloc();
    if (input->stream_map == NULL || input->pending == NULL) {
        return AVERROR(ENOMEM);
    }
    for (unsigned int stream = 0; stream < input->stream_map_count; ++stream) {
        input->stream_map[stream] = -1;
    }
    return 0;
}

static void close_input(struct mux_input *input)
{
    av_packet_free(&input->pending);
    av_free(input->stream_map);
    av_free(input->clocks);
    avformat_close_input(&input->format);
    release_io(&input->io);
    fmd_release_blocks(input->block);
}

static int open_output(AVFormatContext **format, AVIOContext **io, FILE *file)
{
    int result = avformat_alloc_output_context2(format, NULL, "matroska", NULL);
    if (result < 0) {
        return result;
    }
    uint8_t *buffer = av_malloc(io_buffer_size);
    if (buffer == NULL) {
        return AVERROR(ENOMEM);
    }
    *io = avio_alloc_context(buffer, io_buffer_size, 1, file, NULL, write_output, seek_output);
    if (*io == NULL) {
        av_free(buffer);
        return AVERROR(ENOMEM);
    }
    (*format)->pb = *io;
    (*format)->flags |= AVFMT_FLAG_CUSTOM_IO;
    return 0;
}

static enum fmd_status ffmpeg_failure(const struct fmd_plan *plan, struct fmd_error *error,
                                      int result, enum fmd_status status, const char *message)
{
    if (result == AVERROR_EXIT || fmd_cancelled(plan)) {
        return fmd_fail(error, FMD_CANCELLED, "Mux cancelled.");
    }
    if (result == AVERROR(ENOMEM)) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate FFmpeg state.");
    }
    return fmd_fail(error, status, message);
}

static enum fmd_status map_tracks(const struct fmd_plan *plan, struct mux_input *inputs,
                                  AVFormatContext *output, struct fmd_error *error)
{
    for (size_t index = 0; index < plan->track_count; ++index) {
        const struct fmd_track *track = &plan->tracks[index];
        struct mux_input *input = &inputs[track->input_index];
        enum AVMediaType type = track->type == FMD_VIDEO ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO;
        int stream_index = track->stream_index;
        if (stream_index < 0) {
            for (unsigned int candidate = 0; candidate < input->stream_map_count; ++candidate) {
                const AVStream *stream = input->format->streams[candidate];
                if (stream->codecpar->codec_type == type) {
                    stream_index = stream->index;
                    break;
                }
            }
        }
        if (stream_index < 0 || (unsigned int)stream_index >= input->stream_map_count) {
            return fmd_fail(error, FMD_MEDIA_ERROR, "Requested media stream is missing.");
        }

        const AVStream *source = input->format->streams[stream_index];
        if (source->codecpar->codec_type != type || source->time_base.num <= 0 || source->time_base.den <= 0) {
            return fmd_fail(error, FMD_MEDIA_ERROR, "Requested media stream is incompatible.");
        }
        if (input->stream_map[stream_index] >= 0) {
            return fmd_fail(error, FMD_INVALID_ARGUMENT, "Two tracks select the same media stream.");
        }

        AVStream *destination = avformat_new_stream(output, NULL);
        if (destination == NULL) {
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate output stream.");
        }
        int result = avcodec_parameters_copy(destination->codecpar, source->codecpar);
        if (result >= 0) {
            result = av_dict_copy(&destination->metadata, source->metadata, 0);
        }
        if (result < 0) {
            return ffmpeg_failure(plan, error, result, FMD_MEDIA_ERROR, "Could not copy stream parameters.");
        }
        destination->codecpar->codec_tag = 0;
        destination->time_base = source->time_base;
        destination->avg_frame_rate = source->avg_frame_rate;
        destination->r_frame_rate = source->r_frame_rate;
        destination->sample_aspect_ratio = source->sample_aspect_ratio;
        destination->disposition = source->disposition;
        input->stream_map[stream_index] = destination->index;
    }
    return FMD_OK;
}

static int read_pending(struct mux_input *input)
{
    input->has_pending = false;
    while (!interrupt_mux(input)) {
        int result = av_read_frame(input->format, input->pending);
        if (result < 0) {
            return result == AVERROR_EOF ? 0 : result;
        }
        int stream_index = input->pending->stream_index;
        if (stream_index >= 0 && (unsigned int)stream_index < input->stream_map_count &&
            input->stream_map[stream_index] >= 0) {
            int64_t timestamp = input->pending->dts;
            if (timestamp == AV_NOPTS_VALUE) {
                timestamp = input->pending->pts;
            }
            AVRational time_base = input->format->streams[stream_index]->time_base;
            input->pending_time_us = timestamp == AV_NOPTS_VALUE ? AV_NOPTS_VALUE :
                av_rescale_q(timestamp, time_base, AV_TIME_BASE_Q);
            input->has_pending = true;
            return 0;
        }
        av_packet_unref(input->pending);
    }
    return AVERROR_EXIT;
}

static void accept_packet_clock(struct mux_input *input, int stream_index, int64_t time_us,
                                int64_t duration_us)
{
    if (input->clocks == NULL || time_us == AV_NOPTS_VALUE) {
        return;
    }
    struct mux_clock *clock = &input->clocks[stream_index];
    if (!clock->started) {
        clock->first_us = time_us;
        clock->started = true;
    }
    if (time_us < clock->first_us || (clock->first_us < 0 && time_us > INT64_MAX + clock->first_us)) {
        return;
    }
    int64_t relative_us = time_us - clock->first_us;
    if (duration_us > 0) {
        if (duration_us > INT64_MAX - relative_us) {
            return;
        }
        relative_us += duration_us;
    }
    if (relative_us > clock->end_us) {
        clock->end_us = relative_us;
        int64_t minimum = relative_us;
        for (unsigned int index = 0; index < input->stream_map_count; ++index) {
            if (input->stream_map[index] >= 0 && input->clocks[index].end_us < minimum) {
                minimum = input->clocks[index].end_us;
            }
        }
        atomic_store_explicit(&input->session->inputs[input->input_index].mux_end_us, minimum, memory_order_relaxed);
    }
}

static enum fmd_status write_packets(const struct fmd_plan *plan, struct mux_input *inputs,
                                     AVFormatContext *output, struct fmd_error *error)
{
    for (size_t index = 0; index < plan->input_count; ++index) {
        int result = read_pending(&inputs[index]);
        if (result < 0) {
            return ffmpeg_failure(plan, error, result, FMD_MEDIA_ERROR, "Could not demux media packet.");
        }
    }

    while (!fmd_cancelled(plan)) {
        struct mux_input *next = NULL;
        for (size_t index = 0; index < plan->input_count; ++index) {
            struct mux_input *candidate = &inputs[index];
            if (candidate->has_pending && (next == NULL || candidate->pending_time_us < next->pending_time_us)) {
                next = candidate;
            }
        }
        if (next == NULL) {
            return FMD_OK;
        }

        // Keep a single queued packet per physical input, including mixed audio/video inputs.
        AVPacket *packet = next->pending;
        int source_index = packet->stream_index;
        int destination_index = next->stream_map[source_index];
        AVRational time_base = next->format->streams[source_index]->time_base;
        int64_t duration_us = next->clocks == NULL || packet->duration <= 0 ? 0 :
            av_rescale_q(packet->duration, time_base, AV_TIME_BASE_Q);
        av_packet_rescale_ts(packet, time_base, output->streams[destination_index]->time_base);
        packet->stream_index = destination_index;
        packet->pos = -1;
        int result = av_interleaved_write_frame(output, packet);
        if (result < 0) {
            return ffmpeg_failure(plan, error, result, FMD_OUTPUT_ERROR, "Could not write media packet.");
        }
        accept_packet_clock(next, source_index, next->pending_time_us, duration_us);

        result = read_pending(next);
        if (result < 0) {
            return ffmpeg_failure(plan, error, result, FMD_MEDIA_ERROR, "Could not demux media packet.");
        }
    }
    return fmd_fail(error, FMD_CANCELLED, "Mux cancelled.");
}

enum fmd_status fmd_mux(struct fmd_session *session, FILE *output, struct fmd_error *error)
{
    const struct fmd_plan *plan = session->plan;
    enum fmd_status status;
    AVFormatContext *format = NULL;
    AVIOContext *io = NULL;
    struct mux_input *inputs = av_calloc(plan->input_count, sizeof(*inputs));
    if (inputs == NULL) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate media inputs.");
    }

    for (size_t index = 0; index < plan->input_count; ++index) {
        int result = open_input(&inputs[index], session, index);
        if (result < 0) {
            status = ffmpeg_failure(plan, error, result, FMD_MEDIA_ERROR, "Could not open media input.");
            goto cleanup;
        }
    }

    int result = open_output(&format, &io, output);
    if (result < 0) {
        status = ffmpeg_failure(plan, error, result, FMD_OUTPUT_ERROR, "Could not open mux output.");
        goto cleanup;
    }
    status = map_tracks(plan, inputs, format, error);
    if (status != FMD_OK) {
        goto cleanup;
    }
    result = avformat_write_header(format, NULL);
    if (result >= 0) {
        avio_flush(io);
        result = io->error;
        if (result >= 0 && fflush(output) != 0) {
            result = AVERROR(EIO);
        }
    }
    if (result < 0) {
        status = ffmpeg_failure(plan, error, result, FMD_OUTPUT_ERROR, "Could not write output header.");
        goto cleanup;
    }
    status = write_packets(plan, inputs, format, error);
    if (status != FMD_OK) {
        goto cleanup;
    }
    result = av_write_trailer(format);
    avio_flush(io);
    if (result >= 0) {
        result = io->error;
    }
    if (result >= 0 && (fflush(output) != 0 || ferror(output))) {
        result = AVERROR(EIO);
    }
    if (result < 0) {
        status = ffmpeg_failure(plan, error, result, FMD_OUTPUT_ERROR, "Could not finalize mux output.");
    } else if (fmd_cancelled(plan)) {
        status = fmd_fail(error, FMD_CANCELLED, "Mux cancelled.");
    }

cleanup:
    avformat_free_context(format);
    release_io(&io);
    for (size_t index = 0; index < plan->input_count; ++index) {
        close_input(&inputs[index]);
    }
    av_free(inputs);
    return status;
}
