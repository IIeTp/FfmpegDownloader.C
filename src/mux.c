#include "fmd_internal.h"
#include "mp4_offsets.h"
#include "subtitle_transcode.h"

#include <errno.h>
#include <stdckdint.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/sha.h>
#include "ffmpeg_api.h"

bool fmd_valid_codec_parameters(const struct fmd_plan *plan, const struct fmd_track *track)
{
    const AVCodecParameters *parameters = track->codec_parameters;
    enum AVMediaType type = track->type == FMD_VIDEO ? AVMEDIA_TYPE_VIDEO :
        track->type == FMD_AUDIO ? AVMEDIA_TYPE_AUDIO : AVMEDIA_TYPE_SUBTITLE;
    return parameters->codec_type == type && parameters->codec_id != AV_CODEC_ID_NONE &&
        parameters->extradata_size >= 0 && (parameters->extradata_size == 0 || parameters->extradata != NULL) &&
        parameters->nb_coded_side_data >= 0 &&
        (parameters->nb_coded_side_data == 0 || parameters->coded_side_data != NULL) &&
        (type != AVMEDIA_TYPE_SUBTITLE || fmd_subtitle_encoder_name(plan, track) == NULL) &&
        (type != AVMEDIA_TYPE_VIDEO || (parameters->width > 0 && parameters->height > 0)) &&
        (type != AVMEDIA_TYPE_AUDIO || (parameters->sample_rate > 0 && av_channel_layout_check(&parameters->ch_layout)));
}

bool fmd_supports_cenc_keys(void)
{
    const AVInputFormat *format = av_find_input_format("mov");
    const AVClass *options = format != NULL ? format->priv_class : NULL;
    return options != NULL && av_opt_find(&options, "decryption_keys", NULL, 0, AV_OPT_SEARCH_FAKE_OBJ) != NULL;
}

enum { io_buffer_size = 32 * 1024, packet_lead_us = 100000 };

struct mux_track {
    AVCodecParameters *codec;
    struct fmd_subtitle_transcoder subtitle;
    AVRational output_base;
    AVRational queue_base;
    int64_t last_dts;
    int64_t written_us;
    int64_t previous_queue_timestamp;
    int64_t next_aac_dts;
    size_t next_in_input;
    int source_index;
    bool ended;
};

struct cue_key {
    int64_t pts;
    int64_t duration;
    int size;
    int track;
    uint8_t hash[32];
};

struct cue_list {
    struct cue_key *keys;
    size_t count;
    size_t capacity;
};

struct mux_packet {
    AVPacket *packet;
#ifdef FMD_PROFILE
    size_t segment;
    int64_t demux_position;
#endif
    AVRational time_base;
    int64_t queue_time;
    int64_t clock_us;
    bool clock_valid;
};

/* A reader owns the storage until publication. The muxer returns it only
 * after submitting the last packet. Large packets end a batch immediately. */
enum { batch_packets = 32, batch_bytes = 256 * 1024 };
struct packet_batch {
    struct mux_packet packets[batch_packets];
    size_t first, count, bytes;
    bool started;
};

struct mux_input {
    struct fmd_session *session;
    struct mux_track *tracks;
    size_t input_index;
    size_t first_track_index;
    size_t av_track_count;
    size_t next_segment;
#ifdef FMD_PROFILE
    size_t epoch_first;
#endif
    size_t epoch_end;
    uint64_t position;
    int64_t epoch_start_us;
    int64_t epoch_origin_us;
    int64_t clock_origin_us;
    int64_t output_origin_adjustment_us;
    int64_t prior_end_us;
    int64_t pto_us;
    struct fmd_block *block;
    size_t block_offset;
    AVIOContext *io;
    AVFormatContext *format;
    int *stream_map;
    unsigned int stream_map_count;
    enum AVCodecID placeholder_codec;
    enum fmd_input_format epoch_format;
    const char *group_demuxer;
    struct mux_packet pending;
    struct packet_batch *batch;
    int read_error;
    bool probe_epoch;
    bool relocate_offsets;
    bool first_epoch;
    bool output_origin_known;
    bool segment_complete;
    bool segment_started;
    bool transform_segment;
    struct fmd_mp4_stream mp4;
    struct AVSHA *cue_hash;
    struct cue_list previous_cues;
    struct cue_list current_cues;
    /* The shared session mutex protects reader requests and result handoff. */
    fmd_condition read_requested;
    fmd_thread reader;
    struct fmd_thread_call call;
    int result;
    bool opened;
    bool requested;
    bool ready;
    bool ended;
};

struct mux_output {
    FILE *file;
    const struct fmd_plan *plan;
    AVIOContext *read_io;
    int64_t read_position;
    int64_t read_end;
    int read_error;
};

// AVIOInterruptCB requires void * in the callback type.
// cppcheck-suppress constParameterCallback
static int interrupt_mux(void *opaque)
{
    const struct mux_input *input = opaque;
    return fmd_session_cancelled(input->session);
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

static bool looks_like_mp4(const struct fmd_block *block)
{
    if (block->length < 8) {
        return false;
    }
    const unsigned char *type = block->data + 4;
    return memcmp(type, "ftyp", 4) == 0 || memcmp(type, "styp", 4) == 0 ||
        memcmp(type, "moof", 4) == 0 || memcmp(type, "moov", 4) == 0 ||
        memcmp(type, "sidx", 4) == 0;
}

static void acknowledge_segment(struct mux_input *input)
{
    if (input->block == NULL && input->segment_complete &&
        (!input->transform_segment || fmd_mp4_stream_drained(&input->mp4))) {
        fmd_segment_consumed(input->session, input->input_index, input->next_segment++);
        input->segment_complete = false;
        input->segment_started = false;
    }
}

static bool handoff_partial_batch(struct mux_input *input)
{
    struct fmd_session *session = input->session;
    struct packet_batch *batch = input->batch;
    fmd_lock(&session->mutex);
    input->result = 0;
    input->ready = true;
    fmd_notify_one(session->mux_result_ready);
    while ((input->ready || !input->requested) && !interrupt_mux(input)) {
        FMD_MEASURE("wait.reader_request", fmd_wait(&input->read_requested, &session->mutex));
    }
    bool resume = !interrupt_mux(input);
    fmd_unlock(&session->mutex);
    if (resume) {
        batch->first = batch->count = batch->bytes = 0;
    }
    return resume;
}

static int acquire_payload(struct mux_input *input, bool wait)
{
    const struct fmd_input *source = &input->session->plan->inputs[input->input_index];
    const struct fmd_segment *segment = &source->segments[input->next_segment];
    bool complete;
    uint64_t length = 0;
    /* Do not hide already demuxed packets behind a stalled network read. */
    bool partial = wait && input->batch != NULL && input->batch->count != 0;
    int acquired = fmd_read_segment_blocks(input->session, input->input_index, input->next_segment,
                                          wait && !partial, &input->block, &complete, &length);
    if (partial && acquired == 0) {
        if (!handoff_partial_batch(input)) {
            return AVERROR_EXIT;
        }
        acquired = fmd_read_segment_blocks(input->session, input->input_index, input->next_segment,
                                           true, &input->block, &complete, &length);
    }
    if (acquired <= 0) {
        return acquired == 0 ? AVERROR(EAGAIN) : AVERROR_EXIT;
    }
    input->segment_complete = complete;
    if (input->block == NULL && !complete) {
        return AVERROR(EIO);
    }
    if (input->segment_started) {
        return 0;
    }
    input->segment_started = true;
#ifdef FMD_PROFILE
    input->session->inputs[input->input_index].segments[input->next_segment].io_start = input->position;
#endif
    input->transform_segment = false;
    if (input->block == NULL) {
        return 0;
    }
    if (input->position == 0) {
        input->relocate_offsets = input->epoch_format == FMD_INPUT_FMP4 ||
            (input->probe_epoch && looks_like_mp4(input->block));
    }
    uint64_t original = segment->request.range_offset;
    bool standalone = input->epoch_format == FMD_INPUT_FMP4 && looks_like_mp4(input->block);
    if (input->relocate_offsets && !segment->initialization &&
        (segment->request.has_range || standalone) && original != input->position) {
        if (length == 0) {
            return AVERROR_INVALIDDATA;
        }
        input->transform_segment = true;
        input->mp4 = (struct fmd_mp4_stream){
            .source_offset = original, .virtual_offset = input->position, .length = length
        };
    }
    return 0;
}

static int read_payload(void *opaque, uint8_t *destination, size_t capacity, bool wait)
{
    struct mux_input *input = opaque;
    size_t copied = 0;
    while (copied < capacity) {
        if (input->block == NULL) {
            if (input->segment_complete) {
                break;
            }
            int status = acquire_payload(input, wait && copied == 0);
            if (status < 0) {
                return status == AVERROR(EAGAIN) && copied > 0 ? (int)copied : status;
            }
            if (input->block == NULL) {
                break;
            }
        }
        size_t available = input->block->length - input->block_offset;
        size_t remaining = capacity - copied;
        size_t take = available < remaining ? available : remaining;
        {
            FMD_SCOPE("io.copy", .segment = input->next_segment + 1);
            memcpy(destination + copied, input->block->data + input->block_offset, take);
            FMD_VALUES(take, 0);
        }
        copied += take;
        input->block_offset += take;
        if (input->block_offset == input->block->length) {
            struct fmd_block *finished = input->block;
            input->block = finished->next;
            input->block_offset = 0;
            fmd_release_payload_block(input->session, input->input_index, finished);
        }
    }
    return (int)copied;
}

static int read_input_data(struct mux_input *input, uint8_t *destination, int capacity)
{
    if (interrupt_mux(input)) {
        return AVERROR_EXIT;
    }
    if (input->read_error < 0) {
        return input->read_error;
    }
    size_t copied = 0;
    while (copied < (size_t)capacity) {
        acknowledge_segment(input);
        if (input->next_segment == input->epoch_end) {
            break;
        }
        int count = 0;
        if (!input->segment_started) {
            count = acquire_payload(input, copied == 0);
        }
        if (count >= 0) {
            size_t remaining = (size_t)capacity - copied;
            count = input->transform_segment ?
                fmd_read_relocated_mp4(&input->mp4, input, read_payload, destination + copied, remaining, copied == 0) :
                read_payload(input, destination + copied, remaining, copied == 0);
        }
        if (count == AVERROR(EAGAIN)) {
            return copied > 0 ? (int)copied : count;
        }
        if (count < 0) {
            input->read_error = count;
            return count;
        }
        copied += (size_t)count;
        if (ckd_add(&input->position, input->position, (uint64_t)count) || input->position > INT64_MAX) {
            input->read_error = AVERROR_INVALIDDATA;
            return input->read_error;
        }
    }
    return copied > 0 ? (int)copied : AVERROR_EOF;
}

static int read_input(void *opaque, uint8_t *destination, int capacity)
{
    struct mux_input *input = opaque;
    /* AVIO may pass a buffer supplied by the demuxer. Its own buffer can
     * change during probing, so use the current range on each callback. */
    FMD_SCOPE((uintptr_t)destination - (uintptr_t)input->io->buffer < (uintptr_t)input->io->buffer_size ?
              "io.read" : "io.read_external", .input = fmd_profile_index(input->session->input_indices, input->input_index));
    int result = read_input_data(input, destination, capacity);
    FMD_VALUES(result > 0 ? (uint64_t)result : 0, result < 0 ? result : 0);
    return result;
}

#if defined(FF_API_AVIO_WRITE_NONCONST) && FF_API_AVIO_WRITE_NONCONST
static int write_output(void *opaque, uint8_t *source, int length)
#else
static int write_output(void *opaque, const uint8_t *source, int length)
#endif
{
    FILE *file = opaque;
    FMD_SCOPE("io.write");
    size_t written = fwrite(source, 1, (size_t)length, file);
    FMD_VALUES(written, written != (size_t)length);
    return written == (size_t)length ? length : AVERROR(EIO);
}

static int64_t tell_output(FILE *file)
{
#ifdef _WIN32
    int64_t position = _ftelli64(file);
#else
    int64_t position = ftello(file);
#endif
    return position >= 0 ? position : AVERROR(EIO);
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
#else
    if (fseeko(file, offset, whence) == 0) {
#endif
        return tell_output(file);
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

static int read_staged_output(void *opaque, uint8_t *destination, int length)
{
    struct mux_output *output = opaque;
    if (fmd_cancelled(output->plan)) {
        return output->read_error = AVERROR_EXIT;
    }
    int64_t remaining = output->read_end - output->read_position;
    if (remaining == 0) {
        return AVERROR_EOF;
    }
    size_t count = (size_t)(remaining < length ? remaining : length);
    FILE *file = output->file;
    int64_t writer_position = tell_output(file);
    if (writer_position < 0 || seek_output(file, output->read_position, SEEK_SET) < 0) {
        return output->read_error = AVERROR(EIO);
    }
    size_t received = fread(destination, 1, count, file);
    if (seek_output(file, writer_position, SEEK_SET) < 0 || received != count) {
        return output->read_error = AVERROR(EIO);
    }
    output->read_position += (int64_t)received;
    return (int)received;
}

static int64_t seek_staged_output(void *opaque, int64_t offset, int whence)
{
    struct mux_output *output = opaque;
    whence &= ~AVSEEK_FORCE;
    if (whence == AVSEEK_SIZE) {
        return output->read_end;
    }
    int64_t origin;
    switch (whence) {
    case SEEK_SET: origin = 0; break;
    case SEEK_CUR: origin = output->read_position; break;
    case SEEK_END: origin = output->read_end; break;
    default: return AVERROR(EINVAL);
    }
    int64_t position;
    if (ckd_add(&position, origin, offset) || position < 0 || position > output->read_end) {
        return AVERROR(EINVAL);
    }
    output->read_position = position;
    return position;
}

// Match AVFormatContext.io_open.
// cppcheck-suppress constParameterCallback
static int reopen_staged_output(AVFormatContext *format, AVIOContext **io, const char *url,
                                int flags, AVDictionary **options)
{
    (void)options;
    struct mux_output *output = format->opaque;
    if (output->read_io != NULL || flags != AVIO_FLAG_READ ||
        url == NULL || strcmp(url, format->url) != 0) {
        return AVERROR(EACCES);
    }
    /* Faststart and Matroska cues can shift data while writing the trailer.
     * Read from the already-open staging file with an independent logical cursor. */
    FILE *file = output->file;
    int64_t writer_position = tell_output(file);
    if (writer_position < 0 || fflush(file) != 0) {
        return AVERROR(EIO);
    }
    int64_t read_end = seek_output(file, 0, SEEK_END);
    if (seek_output(file, writer_position, SEEK_SET) < 0 || read_end < 0) {
        return AVERROR(EIO);
    }
    uint8_t *buffer = av_malloc(io_buffer_size);
    if (buffer == NULL) {
        return AVERROR(ENOMEM);
    }
    output->read_position = 0;
    output->read_end = read_end;
    output->read_error = 0;
    output->read_io = avio_alloc_context(buffer, io_buffer_size, 0, output,
                                         read_staged_output, NULL, seek_staged_output);
    if (output->read_io == NULL) {
        av_free(buffer);
        return AVERROR(ENOMEM);
    }
    *io = output->read_io;
    return 0;
}

// Match AVFormatContext.io_close2.
// cppcheck-suppress constParameterCallback
static int close_staged_output(AVFormatContext *format, AVIOContext *io)
{
    struct mux_output *output = format->opaque;
    if (io != output->read_io) {
        return AVERROR(EINVAL);
    }
    release_io(&output->read_io);
    return output->read_error;
}

static int open_demux(struct mux_input *input, const AVInputFormat *format, const struct fmd_cenc *cenc)
{
    if (cenc->key == NULL) {
        return avformat_open_input(&input->format, NULL, format, NULL);
    }

    AVDictionary *options = NULL;
    int result = av_dict_set(&options, "decryption_key", cenc->key, 0);
    if (result >= 0) {
        // Older stock MOV demuxers use cenc_decryption_key.
        result = av_dict_set(&options, "cenc_decryption_key", cenc->key, 0);
    }
    if (result >= 0 && cenc->keys != NULL) {
        result = av_dict_set(&options, "decryption_keys", cenc->keys, 0);
    }
    if (result >= 0) {
        result = avformat_open_input(&input->format, NULL, format, &options);
    }
    av_dict_free(&options);
    return result;
}

enum { probe_intervals = 20 };

/* A fragmented MOV header can expose an average rate and the entire first
 * sample index before any packets have been read. Only supply the missing
 * rate when the indexed DTS intervals prove it over the normal probe span. */
static bool indexed_frame_rate(AVStream *stream)
{
    AVRational rate = stream->avg_frame_rate;
    AVRational base = stream->time_base;
    if (stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO ||
        stream->r_frame_rate.num != 0 || (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0 ||
        base.num <= 0 || base.den <= 0 || (int64_t)base.num * 2000 > base.den) {
        return false;
    }
    bool standard = (rate.den == 1 && (rate.num == 15 || rate.num == 24 || rate.num == 25 || rate.num == 30 ||
                                      rate.num == 48 || rate.num == 50 || rate.num == 60 || rate.num == 120)) ||
                    (rate.den == 1001 && (rate.num == 15000 || rate.num == 24000 || rate.num == 30000 ||
                                         rate.num == 48000 || rate.num == 60000));
    if (!standard || avformat_index_get_entries_count(stream) <= probe_intervals) {
        return false;
    }
    int64_t numerator = (int64_t)base.den * rate.den;
    int64_t denominator = (int64_t)base.num * rate.num;
    if (numerator % denominator != 0) {
        return false;
    }
    int64_t step = numerator / denominator;
    int64_t expected = 0;
    for (int i = 0; i <= probe_intervals; ++i) {
        const AVIndexEntry *entry = avformat_index_get_entry(stream, i);
        if (entry == NULL || entry->timestamp == AV_NOPTS_VALUE ||
            (i && (ckd_add(&expected, expected, step) || expected != entry->timestamp))) {
            return false;
        }
        expected = entry->timestamp;
    }
    return true;
}

static bool indexed_codec(enum AVCodecID codec)
{
    return codec == AV_CODEC_ID_H264 || codec == AV_CODEC_ID_HEVC || codec == AV_CODEC_ID_AV1;
}

static AVStream *indexed_video(const AVFormatContext *format)
{
    if (format->nb_streams == 1) {
        AVStream *stream = format->streams[0];
        return indexed_codec(stream->codecpar->codec_id) && indexed_frame_rate(stream) ? stream : NULL;
    }
    if (format->nb_streams != 2) {
        return NULL;
    }
    unsigned int index = format->streams[0]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ? 0u : 1u;
    AVStream *video = format->streams[index];
    AVStream *audio = format->streams[1u - index];
    if (audio->codecpar->codec_type != AVMEDIA_TYPE_AUDIO || audio->codecpar->codec_id != AV_CODEC_ID_AAC ||
        !indexed_codec(video->codecpar->codec_id) || !indexed_frame_rate(video)) {
        return NULL;
    }
    /* If the first AAC packet follows the probe span, FFmpeg must read that
     * far anyway and may use more video samples when estimating the rate. */
    const AVIndexEntry *first_audio = avformat_index_get_entry(audio, 0);
    const AVIndexEntry *last_video = avformat_index_get_entry(video, probe_intervals);
    return first_audio != NULL && last_video != NULL && first_audio->pos >= 0 &&
        first_audio->pos < last_video->pos ? video : NULL;
}

static int open_epoch(struct mux_input *input)
{
    const struct fmd_input *source = &input->session->plan->inputs[input->input_index];
    size_t first = input->next_segment;
    const struct fmd_input_data *state = &input->session->inputs[input->input_index];
    const struct fmd_ready_segment *ready = &state->segments[first];
    enum fmd_input_format type = state->cenc.key == NULL ? ready->input_format : FMD_INPUT_FMP4;
    if (first == 0 || source->segments[first - 1].sequence != source->segments[first].sequence) {
        input->group_demuxer = source->segments[first].group_demuxer;
    }
    static const char *const names[] = {
        [FMD_INPUT_MPEGTS] = "mpegts", [FMD_INPUT_FMP4] = "mov",
        [FMD_INPUT_WEBVTT] = "webvtt", [FMD_INPUT_SRT] = "srt"
    };
    const char *name = input->group_demuxer == NULL ? names[type] : input->group_demuxer;
    const AVInputFormat *format = name == NULL ? NULL : av_find_input_format(name);
    if (name != NULL && format == NULL) {
        return AVERROR_DEMUXER_NOT_FOUND;
    }
    if (input->epoch_format == FMD_INPUT_WEBVTT && type != FMD_INPUT_WEBVTT) {
        input->previous_cues.count = 0;
        input->current_cues.count = 0;
    }
    input->epoch_format = type;
    input->probe_epoch = format == NULL;
    size_t end = first + 1;
    while (end < source->segment_count && source->segments[end].sequence == source->segments[first].sequence) {
        if (type == FMD_INPUT_WEBVTT &&
            (end != first + 1 || !source->segments[first].initialization)) {
            break;
        }
        ++end;
    }
    input->first_epoch = first == 0;
#ifdef FMD_PROFILE
    input->epoch_first = first;
#endif
    input->epoch_end = end;
    input->position = 0;
    input->relocate_offsets = type == FMD_INPUT_FMP4;
    input->epoch_start_us = input->first_epoch ? 0 : input->prior_end_us;
    input->epoch_origin_us = AV_NOPTS_VALUE;
    input->clock_origin_us = AV_NOPTS_VALUE;
    input->read_error = 0;
    if (type == FMD_INPUT_WEBVTT && source->segment_count > 1) {
        if (input->cue_hash == NULL) {
            input->cue_hash = av_sha_alloc();
            if (input->cue_hash == NULL) {
                return AVERROR(ENOMEM);
            }
        }
        if (input->current_cues.count != 0) {
            struct cue_list reusable = input->previous_cues;
            input->previous_cues = input->current_cues;
            input->current_cues = reusable;
            input->current_cues.count = 0;
        }
    }
    if (source->timescale > 0) {
        size_t media = first + (source->segments[first].initialization ? 1u : 0u);
        int64_t start_ticks;
        if (media == end || ckd_sub(&start_ticks, source->segments[media].start_ticks,
                                    source->presentation_time_offset)) {
            return AVERROR_INVALIDDATA;
        }
        input->epoch_start_us = av_rescale_rnd(start_ticks, 1000000, source->timescale, AV_ROUND_ZERO);
        input->pto_us = source->presentation_time_offset > 0 ?
            av_rescale_rnd(source->presentation_time_offset, 1000000, source->timescale, AV_ROUND_NEAR_INF) : 0;
        if (input->epoch_start_us == AV_NOPTS_VALUE || input->pto_us < 0) {
            return AVERROR_INVALIDDATA;
        }
    }
    uint8_t *buffer = av_malloc(io_buffer_size);
    if (buffer == NULL) {
        return AVERROR(ENOMEM);
    }
    input->io = avio_alloc_context(buffer, io_buffer_size, 0, input, read_input, NULL, NULL);
    if (input->io == NULL) {
        av_free(buffer);
        return AVERROR(ENOMEM);
    }

    input->format = avformat_alloc_context();
    if (input->format == NULL) {
        return AVERROR(ENOMEM);
    }
    input->format->pb = input->io;
    input->format->flags |= AVFMT_FLAG_CUSTOM_IO;
    input->format->format_whitelist = av_strdup(input->group_demuxer == NULL ?
                                              "mov,mpegts,webvtt,srt" : input->group_demuxer);
    if (input->format->format_whitelist == NULL) {
        return AVERROR(ENOMEM);
    }
    /* A named demuxer may have its own I/O policies. No URLs belong to a prepared input. */
    if (input->group_demuxer != NULL) {
        input->format->protocol_whitelist = av_strdup("none");
        if (input->format->protocol_whitelist == NULL) {
            return AVERROR(ENOMEM);
        }
    }
    input->format->io_open = reject_external_input;
    input->format->interrupt_callback = (AVIOInterruptCB){ interrupt_mux, input };

    if (type == FMD_INPUT_WEBVTT || type == FMD_INPUT_SRT) {
        input->format->probesize = 64 * 1024;
        input->format->max_analyze_duration = 1000000;
    }
    int result;
    FMD_RESULT("ffmpeg.open", result, open_demux(input, format, &state->cenc));
    if (result < 0) {
        return result;
    }
    if (type == FMD_INPUT_FMP4 && state->cenc.key == NULL) {
        AVStream *stream = indexed_video(input->format);
        if (stream != NULL) {
            FMD_SCOPE("ffmpeg.index_rate");
            stream->r_frame_rate = stream->avg_frame_rate;
        }
    }
    FMD_RESULT("ffmpeg.probe", result, avformat_find_stream_info(input->format, NULL));
    if (input->read_error < 0 || result < 0) {
        return input->read_error < 0 ? input->read_error : result;
    }
    input->stream_map_count = input->format->nb_streams;
    if (input->stream_map_count == 0) {
        return AVERROR_STREAM_NOT_FOUND;
    }
    input->stream_map = av_calloc(input->stream_map_count, sizeof(*input->stream_map));
    if (input->stream_map == NULL) {
        return AVERROR(ENOMEM);
    }
    for (unsigned int stream = 0; stream < input->stream_map_count; ++stream) {
        input->stream_map[stream] = -1;
    }
    return 0;
}

static void close_epoch(struct mux_input *input)
{
    av_freep(&input->stream_map);
    avformat_close_input(&input->format);
    release_io(&input->io);
    if (input->block != NULL) {
        fmd_release_payload(input->session, input->input_index, input->block);
    }
    input->block = NULL;
    input->block_offset = 0;
}

static int open_output(AVFormatContext **format, AVIOContext **io, struct mux_output *output)
{
    enum { output_io_buffer_size = 128 * 1024 };
    const struct fmd_plan *plan = output->plan;
    const char *name = plan->container == NULL ? "matroska" : plan->container;
    int result = avformat_alloc_output_context2(format, NULL, name, "output");
    if (result < 0) {
        return result;
    }
    if (((*format)->oformat->flags & AVFMT_NOFILE) != 0) {
        return AVERROR(EINVAL);
    }
    uint8_t *buffer = av_malloc(output_io_buffer_size);
    if (buffer == NULL) {
        return AVERROR(ENOMEM);
    }
    *io = avio_alloc_context(buffer, output_io_buffer_size, 1, output->file, NULL, write_output, seek_output);
    if (*io == NULL) {
        av_free(buffer);
        return AVERROR(ENOMEM);
    }
    (*format)->pb = *io;
    (*format)->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_FLUSH_PACKETS;
    (*format)->avoid_negative_ts = AVFMT_AVOID_NEG_TS_MAKE_ZERO;
    (*format)->max_interleave_delta = 10000000;
    (*format)->opaque = output;
    (*format)->io_open = reject_external_input;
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
    if (error != NULL && plan->enable_sensitive_diagnostics) {
        char detail[AV_ERROR_MAX_STRING_SIZE];
        if (av_strerror(result, detail, sizeof(detail)) == 0) {
            error->code = status;
            (void)snprintf(error->message, sizeof(error->message), "%s %s", message, detail);
            return status;
        }
    }
    return fmd_fail(error, status, message);
}

static enum AVMediaType track_kind(enum fmd_media_type type)
{
    switch (type) {
    case FMD_VIDEO: return AVMEDIA_TYPE_VIDEO;
    case FMD_AUDIO: return AVMEDIA_TYPE_AUDIO;
    case FMD_SUBTITLE: return AVMEDIA_TYPE_SUBTITLE;
    }
    return AVMEDIA_TYPE_UNKNOWN;
}

static bool matching_codec(const AVCodecParameters *first, const AVCodecParameters *next)
{
    return first->codec_id == next->codec_id && first->codec_type == next->codec_type &&
        first->width == next->width && first->height == next->height &&
        first->sample_rate == next->sample_rate &&
        (first->codec_type != AVMEDIA_TYPE_AUDIO || av_channel_layout_compare(&first->ch_layout, &next->ch_layout) == 0) &&
        first->extradata_size == next->extradata_size &&
        (first->extradata_size == 0 ||
         memcmp(first->extradata, next->extradata, (size_t)first->extradata_size) == 0);
}

static int map_epoch(struct mux_input *input)
{
    const struct fmd_plan *plan = input->session->plan;
    for (size_t index = input->first_track_index; index < plan->track_count;
         index = input->tracks[index].next_in_input) {
        const struct fmd_track *track = &plan->tracks[index];
        enum AVMediaType type = track_kind(track->type);
        int stream_index = track->has_stream_index ? track->stream_index :
            av_find_best_stream(input->format, type, -1, -1, NULL, 0);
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
            return AVERROR_STREAM_NOT_FOUND;
        }

        const AVStream *source = input->format->streams[stream_index];
        if (source->codecpar->codec_type != type || source->time_base.num <= 0 || source->time_base.den <= 0) {
            return AVERROR_INVALIDDATA;
        }
        if (input->stream_map[stream_index] >= 0) {
            return AVERROR(EINVAL);
        }
        struct mux_track *mapping = &input->tracks[index];
        if (mapping->codec == NULL) {
            mapping->codec = avcodec_parameters_alloc();
            if (mapping->codec == NULL) {
                return AVERROR(ENOMEM);
            }
            int result = avcodec_parameters_copy(mapping->codec, source->codecpar);
            if (result < 0) {
                return result;
            }
        } else if (!matching_codec(mapping->codec, source->codecpar)) {
            return AVERROR_INVALIDDATA;
        }
        const char *subtitle_encoder = track->type == FMD_SUBTITLE ?
            fmd_subtitle_encoder_name(plan, track) : NULL;
        if (subtitle_encoder != NULL) {
            int result = fmd_open_subtitle_transcoder(&mapping->subtitle, source, subtitle_encoder);
            if (result < 0) {
                return result;
            }
        }
        if (source->start_time != AV_NOPTS_VALUE) {
            int64_t start = av_rescale_q(source->start_time, source->time_base, AV_TIME_BASE_Q);
            if (input->epoch_origin_us == AV_NOPTS_VALUE || start < input->epoch_origin_us) {
                input->epoch_origin_us = start;
            }
            int64_t offset = av_rescale_q(input->pto_us, AV_TIME_BASE_Q, source->time_base);
            int64_t normalized = source->start_time;
            if (offset > 0) {
                normalized = normalized > offset ? normalized - offset : 0;
            }
            int64_t clock = av_rescale_q_rnd(normalized, source->time_base, AV_TIME_BASE_Q, AV_ROUND_ZERO);
            if (clock != AV_NOPTS_VALUE && (input->clock_origin_us == AV_NOPTS_VALUE || clock < input->clock_origin_us)) {
                input->clock_origin_us = clock;
            }
        }
        AVRational queue_base = mapping->subtitle.encoder != NULL ? AV_TIME_BASE_Q : source->time_base;
        if (mapping->previous_queue_timestamp != AV_NOPTS_VALUE && mapping->queue_base.den > 0 &&
            av_cmp_q(mapping->queue_base, queue_base) != 0) {
            mapping->previous_queue_timestamp = av_rescale_q(mapping->previous_queue_timestamp,
                                                             mapping->queue_base, queue_base);
        }
        mapping->queue_base = queue_base;
        mapping->next_aac_dts = AV_NOPTS_VALUE;
        mapping->source_index = stream_index;
        input->stream_map[stream_index] = (int)index;
    }
    return 0;
}

static int open_reader_epoch(struct mux_input *input)
{
    int result = open_epoch(input);
    return result < 0 ? result : map_epoch(input);
}

static enum AVCodecID subtitle_placeholder(struct mux_input *input)
{
    struct fmd_session *session = input->session;
    const struct fmd_plan *plan = session->plan;
    const struct fmd_input *source = &plan->inputs[input->input_index];
    struct fmd_input_data *state = &session->inputs[input->input_index];
    enum fmd_input_format type = state->segments[0].input_format;
    if (type != FMD_INPUT_WEBVTT && type != FMD_INPUT_SRT) {
        return AV_CODEC_ID_NONE;
    }

    fmd_lock(&session->mutex);
    bool first_ready = state->ready_prefix > state->first_media;
    if (type == FMD_INPUT_WEBVTT) {
        state->demand = source->segment_count - 1;
        ++state->demand_generation;
        fmd_signal(&session->changed);
    }
    fmd_unlock(&session->mutex);
    if (first_ready) {
        return AV_CODEC_ID_NONE;
    }

    const struct fmd_track *track = &plan->tracks[input->first_track_index];
    if (track->type != FMD_SUBTITLE || (track->has_stream_index && track->stream_index != 0)) {
        return AV_CODEC_ID_NONE;
    }
    if (input->tracks[input->first_track_index].next_in_input != plan->track_count) {
        return AV_CODEC_ID_NONE;
    }
    const char *name = fmd_subtitle_encoder_name(plan, track);
    if (name == NULL) {
        return type == FMD_INPUT_SRT ? AV_CODEC_ID_SUBRIP : AV_CODEC_ID_WEBVTT;
    }
    const AVCodec *encoder = avcodec_find_encoder_by_name(name);
    if (encoder == NULL || (encoder->id != AV_CODEC_ID_SUBRIP && encoder->id != AV_CODEC_ID_WEBVTT)) {
        return AV_CODEC_ID_NONE;
    }
    return encoder->id;
}

static enum fmd_status create_tracks(const struct fmd_plan *plan, const struct mux_input *inputs,
                                     const struct mux_track *tracks, AVFormatContext *output,
                                     struct fmd_error *error)
{
    for (size_t index = 0; index < plan->track_count; ++index) {
        const struct fmd_track *track = &plan->tracks[index];
        const struct mux_input *input = &inputs[track->input_index];
        const AVStream *source = input->placeholder_codec == AV_CODEC_ID_NONE ?
            input->format->streams[tracks[index].source_index] : NULL;
        const AVCodecContext *encoder = tracks[index].subtitle.encoder;
        const AVCodecParameters *parameters = track->codec_parameters;
        enum AVCodecID input_codec = source != NULL ? source->codecpar->codec_id : input->placeholder_codec;
        if (parameters != NULL && parameters->codec_id != input_codec) {
            return fmd_fail(error, FMD_MEDIA_ERROR, "Output codec parameters do not match the input codec.");
        }
        if (track->type == FMD_SUBTITLE && encoder == NULL &&
            avformat_query_codec(output->oformat, input_codec, FF_COMPLIANCE_NORMAL) == 0) {
            return fmd_fail(error, FMD_UNSUPPORTED, "Source subtitle codec is incompatible with the output container.");
        }
        uint32_t roles = track->flags & (FMD_TRACK_TEXT_DESCRIPTIONS | FMD_TRACK_CAPTIONS | FMD_TRACK_TIMED_METADATA);
        if (roles != 0 && strcmp(output->oformat->name, "webm") == 0 &&
            (encoder != NULL ? encoder->codec_id : input_codec) != AV_CODEC_ID_WEBVTT) {
            return fmd_fail(error, FMD_UNSUPPORTED, "WebM text track roles require WebVTT.");
        }
        AVStream *destination = avformat_new_stream(output, NULL);
        if (destination == NULL) {
            return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate output stream.");
        }
        int result = 0;
        if (encoder != NULL) {
            result = avcodec_parameters_from_context(destination->codecpar, encoder);
        } else if (source != NULL) {
            result = avcodec_parameters_copy(destination->codecpar, parameters != NULL ? parameters : source->codecpar);
        } else {
            // FFmpeg allocates the codec parameters with the runtime's struct size.
            destination->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
            destination->codecpar->codec_id = input_codec;
        }
        if (result >= 0) {
            bool encrypted = input->session->inputs[track->input_index].cenc.key != NULL;
            result = fmd_configure_track_output(destination, source, plan, index, encrypted);
        }
        if (result < 0) {
            return ffmpeg_failure(plan, error, result, FMD_MEDIA_ERROR, "Could not configure output stream.");
        }
        if (track->coded_width != 0) {
            destination->codecpar->width = track->coded_width;
            destination->codecpar->height = track->coded_height;
        }
        destination->codecpar->codec_tag = 0;
        AVRational input_base = source != NULL ? source->time_base : (AVRational){1, 1000};
        destination->time_base = encoder != NULL ? AV_TIME_BASE_Q : input_base;
        if (source != NULL) {
            destination->avg_frame_rate = source->avg_frame_rate;
            destination->r_frame_rate = source->r_frame_rate;
            destination->sample_aspect_ratio = source->sample_aspect_ratio;
        }
        if (parameters != NULL && track->type == FMD_VIDEO) {
            if (parameters->framerate.num > 0 && parameters->framerate.den > 0) {
                destination->avg_frame_rate = parameters->framerate;
                destination->r_frame_rate = parameters->framerate;
            }
            if (parameters->sample_aspect_ratio.num > 0 && parameters->sample_aspect_ratio.den > 0) {
                destination->sample_aspect_ratio = parameters->sample_aspect_ratio;
            }
        }
        if (track->frame_rate.numerator != 0) {
            AVRational rate = {track->frame_rate.numerator, track->frame_rate.denominator};
            destination->avg_frame_rate = rate;
            destination->r_frame_rate = rate;
            destination->codecpar->framerate = rate;
        }
        if (track->sample_aspect_ratio.numerator != 0) {
            AVRational ratio = {track->sample_aspect_ratio.numerator, track->sample_aspect_ratio.denominator};
            destination->sample_aspect_ratio = ratio;
            destination->codecpar->sample_aspect_ratio = ratio;
        }
    }
    return FMD_OK;
}

static bool fix_subtitle_timestamps(AVPacket *packet, int64_t last)
{
    if (packet->dts == AV_NOPTS_VALUE) {
        packet->dts = packet->pts;
    }
    if (packet->dts == AV_NOPTS_VALUE || (last != AV_NOPTS_VALUE && packet->dts <= last)) {
        if (last == INT64_MAX) {
            return false;
        }
        packet->dts = last == AV_NOPTS_VALUE ? 0 : last + 1;
    }
    if (packet->pts == AV_NOPTS_VALUE || packet->pts < packet->dts) {
        packet->pts = packet->dts;
    }
    return true;
}

static bool adjust_timestamp(int64_t *value, int64_t pto, int64_t shift)
{
    if (*value == AV_NOPTS_VALUE) {
        return true;
    }
    if (pto > 0) {
        *value = *value > pto ? *value - pto : 0;
    }
    return !ckd_add(value, *value, shift) && *value != AV_NOPTS_VALUE;
}

static int unique_cue(struct mux_input *input, int track)
{
    const AVPacket *packet = input->pending.packet;
    struct cue_list *current = &input->current_cues;
    struct cue_key key = {
        .pts = packet->pts, .duration = packet->duration, .size = packet->size, .track = track
    };
    if (key.size < 0 || av_sha_init(input->cue_hash, 256) < 0) {
        return AVERROR_INVALIDDATA;
    }
    if (key.size > 0) {
        av_sha_update(input->cue_hash, packet->data, (size_t)key.size);
    }
    av_sha_final(input->cue_hash, key.hash);
    if (current->count == current->capacity) {
        size_t capacity;
        if (ckd_add(&capacity, current->capacity, current->capacity / 2 + 8)) {
            return AVERROR(ENOMEM);
        }
        struct cue_key *keys = av_realloc_array(current->keys, capacity, sizeof(*current->keys));
        if (keys == NULL) {
            return AVERROR(ENOMEM);
        }
        current->keys = keys;
        current->capacity = capacity;
    }
    current->keys[current->count++] = key;
    for (size_t i = 0; i < input->previous_cues.count; ++i) {
        const struct cue_key *previous = &input->previous_cues.keys[i];
        if (previous->pts == key.pts && previous->duration == key.duration &&
            previous->size == key.size && previous->track == key.track &&
            memcmp(previous->hash, key.hash, sizeof(key.hash)) == 0) {
            return 0;
        }
    }
    return 1;
}

/* libavformat can finish probing before it fills the first audio
 * PES's empty timestamps. Match update_initial_durations() in libavformat
 * by rounding each frame duration down in the 90 kHz TS clock. */
static void fill_aac_clock(struct mux_track *track, const AVStream *stream, AVPacket *packet)
{
    int64_t next = track->next_aac_dts;
    track->next_aac_dts = AV_NOPTS_VALUE;
    const AVCodecParameters *codec = stream->codecpar;
    if (packet->duration != 0 || packet->dts != packet->pts || (packet->flags & AV_PKT_FLAG_CORRUPT) ||
        stream->time_base.num != 1 || stream->time_base.den != 90000 ||
        codec->frame_size != 1024 || codec->sample_rate != track->codec->sample_rate) {
        return;
    }
    /* ADTS sync, layer zero, matching sampling frequency, one raw data block. */
    const uint8_t *data = packet->data;
    if (packet->size < 7 || data == NULL || data[0] != 0xff || (data[1] & 0xf6) != 0xf0 ||
        (data[6] & 3) != 0) {
        return;
    }
    static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                22050, 16000, 12000, 11025, 8000, 7350};
    unsigned int index = (data[2] >> 2) & 15u;
    if (index >= sizeof(rates) / sizeof(*rates) || rates[index] != codec->sample_rate) {
        return;
    }
    int header = (data[1] & 1) != 0 ? 7 : 9;
    int length = ((data[3] & 3) << 11) | (data[4] << 3) | (data[5] >> 5);
    if (length <= header || length != packet->size) {
        return;
    }
    if (packet->dts == AV_NOPTS_VALUE) {
        if (next == AV_NOPTS_VALUE || packet->pos >= 0) {
            return;
        }
        packet->pts = packet->dts = next;
    }
    packet->duration = 1024 * 90000 / codec->sample_rate;
    if (packet->dts <= INT64_MAX - packet->duration) {
        track->next_aac_dts = packet->dts + packet->duration;
    }
}

static int prepare_packet(struct mux_input *input, int track_index, AVRational source_base)
{
    AVPacket *packet = input->pending.packet;
    FMD_SCOPE("packet.prepare", .track = fmd_profile_index(input->session->track_indices, track_index),
              .segment = input->pending.segment);
    FMD_VALUES(packet->size, 0);
    struct mux_track *track = &input->tracks[track_index];
    if (input->epoch_format == FMD_INPUT_MPEGTS && track->codec->codec_id == AV_CODEC_ID_AAC) {
        fill_aac_clock(track, input->format->streams[track->source_index], packet);
    }
    int64_t timestamp = packet->dts == AV_NOPTS_VALUE ? packet->pts : packet->dts;
    bool media_timestamp = timestamp != AV_NOPTS_VALUE;
    int64_t time_us = timestamp == AV_NOPTS_VALUE ? AV_NOPTS_VALUE :
        av_rescale_q(timestamp, source_base, AV_TIME_BASE_Q);
    if (input->epoch_origin_us == AV_NOPTS_VALUE) {
        input->epoch_origin_us = time_us;
    }
    int64_t origin = input->epoch_origin_us;
    if (origin != AV_NOPTS_VALUE && input->pto_us > 0) {
        origin = origin > input->pto_us ? origin - input->pto_us : 0;
    }
    int64_t shift_us = 0;
    if (origin != AV_NOPTS_VALUE && input->epoch_format != FMD_INPUT_WEBVTT) {
        if (input->first_epoch && !input->output_origin_known) {
            if (ckd_sub(&input->output_origin_adjustment_us, origin, input->epoch_start_us)) {
                return AVERROR(EOVERFLOW);
            }
            input->output_origin_known = true;
        } else if (!input->first_epoch) {
            int64_t output_start;
            if (ckd_add(&output_start, input->epoch_start_us, input->output_origin_adjustment_us) ||
                ckd_sub(&shift_us, output_start, origin)) {
                return AVERROR(EOVERFLOW);
            }
        }
    }
    int64_t shift = av_rescale_q(shift_us, AV_TIME_BASE_Q, source_base);
    int64_t pto = av_rescale_q(input->pto_us, AV_TIME_BASE_Q, source_base);
    if (timestamp == AV_NOPTS_VALUE) {
        if (track->previous_queue_timestamp == AV_NOPTS_VALUE) {
            timestamp = 0;
        } else if (ckd_add(&timestamp, track->previous_queue_timestamp, 1)) {
            return AVERROR(EOVERFLOW);
        }
    }
    if (shift == AV_NOPTS_VALUE || pto < 0 ||
        !adjust_timestamp(&packet->pts, pto, shift) || !adjust_timestamp(&packet->dts, pto, shift) ||
        !adjust_timestamp(&timestamp, pto, shift)) {
        return AVERROR(EOVERFLOW);
    }
    track->previous_queue_timestamp = timestamp;
    input->pending.queue_time = av_rescale_q(timestamp, source_base, (AVRational){1, 90000});
    av_packet_rescale_ts(packet, source_base, track->output_base);
    if (input->session->plan->tracks[track_index].type == FMD_SUBTITLE &&
        !fix_subtitle_timestamps(packet, track->last_dts)) {
        return AVERROR(EOVERFLOW);
    }
    int64_t output_timestamp = packet->dts == AV_NOPTS_VALUE ? packet->pts : packet->dts;
    input->pending.clock_valid = output_timestamp != AV_NOPTS_VALUE &&
        (media_timestamp || input->session->plan->tracks[track_index].type == FMD_SUBTITLE);
    if (input->pending.clock_valid) {
        AVRational time_base = track->output_base;
        signed _BitInt(128) numerator = (signed _BitInt(128))time_base.num * 1000000;
        int64_t duration = packet->duration > 0 ? packet->duration : 0;
        signed _BitInt(128) end = output_timestamp * numerator / time_base.den +
            duration * numerator / time_base.den;
        if (input->session->plan->inputs[input->input_index].timescale > 0 &&
            input->clock_origin_us != AV_NOPTS_VALUE) {
            int64_t applied_shift = av_rescale_q_rnd(shift, source_base, AV_TIME_BASE_Q, AV_ROUND_ZERO);
            end += (signed _BitInt(128))input->epoch_start_us - input->clock_origin_us - applied_shift;
        }
        if (end < INT64_MIN || end > INT64_MAX) {
            return AVERROR(EOVERFLOW);
        }
        input->pending.clock_us = (int64_t)end;
        int64_t timeline_end = input->pending.clock_us;
        if (input->session->plan->inputs[input->input_index].timescale == 0 && input->output_origin_known &&
            ckd_sub(&timeline_end, timeline_end, input->output_origin_adjustment_us)) {
            return AVERROR(EOVERFLOW);
        }
        if (timeline_end > input->prior_end_us) {
            input->prior_end_us = timeline_end;
        }
    }
    packet->stream_index = track_index;
    packet->pos = -1;
    input->pending.time_base = track->output_base;
    return 0;
}

#ifdef FMD_PROFILE
/* AVPacket.pos names a source position, not necessarily every byte of a
 * packet. FFmpeg buffers and reorders packets, so use the logical AVIO
 * boundaries of this demux context rather than the most recent read. */
static size_t packet_segment(const struct mux_input *input, int64_t position)
{
    if (position < 0 || (uint64_t)position >= input->position ||
        (!input->relocate_offsets && input->epoch_format != FMD_INPUT_MPEGTS)) {
        return 0;
    }
    const struct fmd_ready_segment *segments = input->session->inputs[input->input_index].segments;
    size_t first = input->epoch_first;
    size_t end = input->next_segment + (input->segment_started ? 1u : 0u);
    while (first < end) {
        size_t mid = first + (end - first) / 2;
        if (segments[mid].io_start <= (uint64_t)position) {
            first = mid + 1;
        } else {
            end = mid;
        }
    }
    return first > input->epoch_first ? first : 0; /* one-based */
}
#endif

static int read_pending(struct mux_input *input)
{
    struct fmd_session *session = input->session;
    while (!interrupt_mux(input)) {
        int result;
        {
            FMD_SCOPE("ffmpeg.read");
            result = av_read_frame(input->format, input->pending.packet);
            FMD_VALUES(result < 0 ? 0 : input->pending.packet->size, result);
#ifdef FMD_PROFILE
            if (result >= 0 && fmd_scope_.event != NULL) {
                int stream = input->pending.packet->stream_index;
                int track = stream >= 0 && (unsigned int)stream < input->stream_map_count ?
                    input->stream_map[stream] : -1;
                input->pending.demux_position = input->pending.packet->pos;
                input->pending.segment = packet_segment(input, input->pending.demux_position);
                size_t owner = track >= 0 ? fmd_profile_index(session->track_indices, (size_t)track) : 0;
                fmd_profile_source(fmd_scope_, input->pending.segment, owner);
                if (track >= 0) {
                    /* Preserve the demuxer's timestamps before any queue or
                     * output adjustments, including TS audio clock recovery. */
                    AVRational base = input->format->streams[stream]->time_base;
                    FMD_PACKET(owner, input->pending.packet, base, input->pending.demux_position);
                }
            }
#endif
        }
        if (input->read_error < 0) {
            return input->read_error;
        }
        if (result == AVERROR(EAGAIN)) {
            if (input->batch && input->batch->count && !handoff_partial_batch(input)) {
                return AVERROR_EXIT;
            }
            fmd_lock(&session->mutex);
            fmd_poll_wait(&session->inputs[input->input_index].payload_ready, &session->mutex);
            fmd_unlock(&session->mutex);
            if (session->plan->input_count == 1 && fmd_cancelled(session->plan)) {
                return AVERROR_EXIT;
            }
            continue;
        }
        if (result == AVERROR_EOF) {
            acknowledge_segment(input);
            if (input->next_segment != input->epoch_end) {
                return AVERROR_INVALIDDATA;
            }
            if (input->epoch_end == session->plan->inputs[input->input_index].segment_count) {
                return AVERROR_EOF;
            }
            close_epoch(input);
            result = open_reader_epoch(input);
            if (result < 0) {
                return result;
            }
            continue;
        }
        if (result < 0) {
            return result;
        }
        int index = input->pending.packet->stream_index;
        if (index >= 0 && (unsigned int)index < input->stream_map_count && input->stream_map[index] >= 0) {
            int track = input->stream_map[index];
            int unique = input->epoch_format == FMD_INPUT_WEBVTT && input->cue_hash != NULL ?
                unique_cue(input, track) : 1;
            if (unique < 0) {
                return unique;
            }
            if (unique != 0) {
                struct fmd_subtitle_transcoder *subtitle = &input->tracks[track].subtitle;
                if (subtitle->encoder != NULL) {
                    result = fmd_convert_subtitle_packet(subtitle, input->pending.packet);
                    if (result < 0) {
                        return result;
                    }
                    if (result != 0) {
                        return prepare_packet(input, track, AV_TIME_BASE_Q);
                    }
                } else {
                    return prepare_packet(input, track, input->format->streams[index]->time_base);
                }
            }
        }
        av_packet_unref(input->pending.packet);
    }
    return AVERROR_EXIT;
}

static int read_batch(struct mux_input *input)
{
    struct packet_batch *batch = input->batch;
    if (batch == NULL) {
        return read_pending(input);
    }
    batch->first = batch->count = batch->bytes = 0;
    do {
        int result = read_pending(input);
        if (result < 0) {
            if (batch->count && !handoff_partial_batch(input)) {
                return AVERROR_EXIT;
            }
            return result;
        }
        struct mux_packet *slot = &batch->packets[batch->count++];
        AVPacket *spare = slot->packet;
        *slot = input->pending;
        input->pending.packet = spare;
        batch->bytes += (size_t)slot->packet->size;
        if (!batch->started) {
            batch->started = true;
            break;
        }
    } while (batch->count < batch_packets && batch->bytes < batch_bytes);
    return 0;
}

static void free_batch(struct packet_batch *batch)
{
    if (batch != NULL) {
        for (size_t i = 0; i < batch_packets; ++i) {
            av_packet_free(&batch->packets[i].packet);
        }
        av_free(batch);
    }
}

static struct packet_batch *allocate_batch(const struct mux_input *input)
{
    const struct fmd_plan *plan = input->session->plan;
    /* Subtitle timestamp correction depends on the last submitted DTS. An
     * epoch change also needs all earlier packets to have been submitted. */
    /* relocate_offsets covers both explicit fMP4 and positively probed MP4. */
    if (!input->relocate_offsets || input->av_track_count != 1 ||
        input->tracks[input->first_track_index].next_in_input != plan->track_count ||
        input->epoch_end != plan->inputs[input->input_index].segment_count) {
        return NULL;
    }
    struct packet_batch *batch = av_calloc(1, sizeof(*batch));
    if (batch != NULL) {
        for (size_t i = 0; i < batch_packets; ++i) {
            batch->packets[i].packet = av_packet_alloc();
            if (batch->packets[i].packet == NULL) {
                free_batch(batch);
                return NULL;
            }
        }
    }
    return batch;
}

static void run_reader(void *opaque)
{
    struct mux_input *input = opaque;
    struct fmd_session *session = input->session;
    FMD_SCOPE("reader", .input = fmd_profile_index(session->input_indices, input->input_index));
    input->pending.packet = av_packet_alloc();
    input->placeholder_codec = input->pending.packet == NULL ? AV_CODEC_ID_NONE : subtitle_placeholder(input);
    int result = input->pending.packet == NULL ? AVERROR(ENOMEM) :
        input->placeholder_codec == AV_CODEC_ID_NONE ? open_reader_epoch(input) : 0;
    if (result >= 0 && input->placeholder_codec == AV_CODEC_ID_NONE) {
        input->batch = allocate_batch(input);
    }
    fmd_lock(&session->mutex);
    input->result = result;
    input->opened = true;
    fmd_notify_one(session->mux_result_ready);
    if (input->placeholder_codec != AV_CODEC_ID_NONE) {
        // The output description is complete. Open the decoder on the first
        // read request, which can wait for subtitle bytes on this worker.
        while (!input->requested && !interrupt_mux(input)) {
            FMD_MEASURE("wait.reader_request", fmd_wait(&input->read_requested, &session->mutex));
        }
        if (!interrupt_mux(input)) {
            fmd_unlock(&session->mutex);
            result = open_reader_epoch(input);
            fmd_lock(&session->mutex);
            if (result < 0) {
                input->result = result;
                input->ready = true;
                fmd_notify_one(session->mux_result_ready);
            }
        }
    }
    while (result >= 0 && !interrupt_mux(input)) {
        if (!input->requested || input->ready) {
            FMD_MEASURE("wait.reader_request", fmd_wait(&input->read_requested, &session->mutex));
            continue;
        }
        fmd_unlock(&session->mutex);
        {
            FMD_SCOPE("reader.fill");
            result = read_batch(input);
            FMD_VALUES(input->batch == NULL ? 0 : input->batch->bytes, result);
        }
        fmd_lock(&session->mutex);
        input->result = result;
        input->ready = true;
        fmd_notify_one(session->mux_result_ready);
    }
    fmd_unlock(&session->mutex);
}

/* Keep the polling interval unchanged. Older traces used status zero
 * for both notifications and timeouts. */
static void wait_for_reader(struct fmd_session *session, const char *operation)
{
    (void)operation;
    FMD_SCOPE(operation);
    if (fmd_poll_wait(session->mux_result_ready, &session->mutex)) {
        FMD_VALUES(0, 2);
    } else {
        FMD_VALUES(0, 1);
    }
}

static int await_open(const struct fmd_plan *plan, struct mux_input *inputs, struct fmd_session *session)
{
    for (;;) {
        if (fmd_cancelled(plan)) {
            return AVERROR_EXIT;
        }
        fmd_lock(&session->mutex);
        size_t opened = 0;
        int result = 0;
        for (size_t index = 0; index < plan->input_count; ++index) {
            if (inputs[index].opened) {
                ++opened;
                if (inputs[index].result < 0) {
                    result = inputs[index].result;
                    break;
                }
            }
        }
        bool stopped = interrupt_mux(&inputs[0]);
        if (result < 0 || opened == plan->input_count || stopped) {
            fmd_unlock(&session->mutex);
            return result < 0 || !stopped ? result : AVERROR_EXIT;
        }
        wait_for_reader(session, "wait.reader_open");
        fmd_unlock(&session->mutex);
    }
}

static int64_t trailing_dts(const struct fmd_plan *plan, const struct mux_track *tracks)
{
    int64_t trailing = INT64_MAX;
    for (size_t index = 0; index < plan->track_count; ++index) {
        if (tracks[index].ended || plan->tracks[index].type == FMD_SUBTITLE) {
            continue;
        }
        int64_t clock = tracks[index].written_us;
        if (clock < trailing) {
            trailing = clock;
        }
    }
    return trailing;
}

static bool may_advance(const struct mux_input *input, int64_t trailing)
{
    if (input->av_track_count == 0 || trailing > INT64_MAX - packet_lead_us) {
        return true;
    }
    size_t index = input->first_track_index;
    for (size_t remaining = input->av_track_count; remaining != 0; --remaining) {
        const struct mux_track *track = &input->tracks[index];
        int64_t written = track->written_us;
        if (written == AV_NOPTS_VALUE ||
            (trailing != AV_NOPTS_VALUE && written < trailing + packet_lead_us)) {
            return true;
        }
        index = track->next_in_input;
    }
    return false;
}

struct write_watermark {
    int64_t dts;
    AVRational time_base;
    bool submitted_unknown;
};

static const struct mux_packet *front_packet(const struct mux_input *input)
{
    return input->batch ? &input->batch->packets[input->batch->first] : &input->pending;
}

static bool can_drain(const struct fmd_plan *plan, const struct mux_input *inputs,
                       const struct mux_track *tracks, const struct write_watermark *watermark)
{
    if (watermark->dts == AV_NOPTS_VALUE || watermark->submitted_unknown) {
        return false;
    }
    for (size_t index = 0; index < plan->track_count; ++index) {
        if (tracks[index].ended) {
            continue;
        }
        const struct mux_input *input = &inputs[plan->tracks[index].input_index];
        if (!input->ready || input->result < 0) {
            return false;
        }
        const struct mux_packet *front = front_packet(input);
        if ((size_t)front->packet->stream_index != index || front->packet->dts == AV_NOPTS_VALUE ||
            av_compare_ts(front->packet->dts, front->time_base, watermark->dts, watermark->time_base) <= 0) {
            return false;
        }
    }
    return true;
}

static void mark_ended(struct mux_input *input)
{
    struct fmd_session *session = input->session;
    const struct fmd_plan *plan = session->plan;
    for (size_t index = input->first_track_index; index < plan->track_count;
         index = input->tracks[index].next_in_input) {
        input->tracks[index].ended = true;
        fmd_mux_track_ended(session, index);
    }
    fmd_mux_input_ended(session, input->input_index);
}

static bool sooner_packet(const struct fmd_plan *plan, const struct mux_input *candidate,
                           const struct mux_input *current)
{
    if (current == NULL || front_packet(candidate)->queue_time != front_packet(current)->queue_time) {
        return current == NULL || front_packet(candidate)->queue_time < front_packet(current)->queue_time;
    }
    enum fmd_media_type candidate_type = plan->tracks[front_packet(candidate)->packet->stream_index].type;
    enum fmd_media_type current_type = plan->tracks[front_packet(current)->packet->stream_index].type;
    return candidate_type == current_type ? candidate->first_track_index < current->first_track_index :
        candidate_type < current_type;
}

static int next_packet(struct fmd_session *session, struct mux_input *inputs, const struct mux_track *tracks,
                       const struct write_watermark *watermark, size_t *remaining,
                       const struct mux_packet **selected, bool *drain)
{
    const struct fmd_plan *plan = session->plan;
    if (plan->input_count == 1) {
        /* No competing DTS or other reader to service while this input waits for bytes. */
        FMD_SCOPE("reader.direct", .input = fmd_profile_index(session->input_indices, 0));
        int result = read_pending(inputs);
        if (result == AVERROR_EOF) {
            mark_ended(inputs);
            *remaining = 0;
            return 0;
        }
        *selected = &inputs->pending;
        return result;
    }
    fmd_lock(&session->mutex);
    if (interrupt_mux(&inputs[0])) {
        fmd_unlock(&session->mutex);
        return AVERROR_EXIT;
    }

    struct mux_input *finished = NULL;
    int failure = 0;
    for (size_t index = 0; index < plan->input_count; ++index) {
        struct mux_input *input = &inputs[index];
        if (input->ready && !input->ended && input->result < 0) {
            if (input->result == AVERROR_EOF) {
                finished = input;
            } else {
                failure = input->result;
                break;
            }
        }
    }
    if (failure < 0) {
        fmd_unlock(&session->mutex);
        return failure;
    }
    if (finished != NULL) {
        finished->ended = true;
        fmd_unlock(&session->mutex);
        mark_ended(finished);
        --*remaining;
        return 0;
    }

    int64_t trailing = *remaining > 1 ? trailing_dts(plan, tracks) : INT64_MAX;
    struct mux_input *next = NULL;
    for (size_t index = 0; index < plan->input_count; ++index) {
        struct mux_input *input = &inputs[index];
        if (input->ended || !may_advance(input, trailing)) {
            continue;
        }
        if (!input->requested) {
            input->requested = true;
            fmd_notify_one(&input->read_requested);
        }
        if (input->ready && sooner_packet(plan, input, next)) {
            next = input;
        }
    }
    if (next == NULL) {
        wait_for_reader(session, "wait.packet");
        fmd_unlock(&session->mutex);
        return 0;
    }
    *drain = *remaining < plan->input_count && can_drain(plan, inputs, tracks, watermark);
    *selected = front_packet(next);
    if (next->batch == NULL || ++next->batch->first == next->batch->count) {
        next->ready = false;
        next->requested = false;
    }
    fmd_unlock(&session->mutex);
    return 0;
}

static enum fmd_status write_packets(struct fmd_session *session, struct mux_input *inputs,
                                     struct mux_track *tracks, AVFormatContext *output,
                                     struct fmd_error *error)
{
    const struct fmd_plan *plan = session->plan;
    struct write_watermark watermark = { .dts = AV_NOPTS_VALUE };
    size_t remaining = plan->input_count;
    while (remaining > 0) {
        if (fmd_cancelled(plan)) {
            return fmd_fail(error, FMD_CANCELLED, "Mux cancelled.");
        }
        const struct mux_packet *next = NULL;
        bool drain = false;
        int read_result = next_packet(session, inputs, tracks, &watermark, &remaining, &next, &drain);
        if (read_result < 0) {
            return ffmpeg_failure(plan, error, read_result, FMD_MEDIA_ERROR, "Could not demux media packet.");
        }
        if (next == NULL) {
            continue;
        }
        if (drain) {
            int result;
            FMD_RESULT("ffmpeg.drain", result, av_interleaved_write_frame(output, NULL));
            if (result < 0) {
                return ffmpeg_failure(plan, error, result, FMD_OUTPUT_ERROR, "Could not drain FFmpeg interleaver.");
            }
        }

        AVPacket *packet = next->packet;
        size_t track_index = (size_t)packet->stream_index;
        int64_t dts = packet->dts;
        AVRational time_base = next->time_base;
        int result;
        {
            FMD_SCOPE("ffmpeg.write", .input = fmd_profile_index(session->input_indices,
                                                                 plan->tracks[track_index].input_index),
                      .segment = next->segment);
            FMD_PACKET(fmd_profile_index(session->track_indices, track_index), packet, time_base, next->demux_position);
#ifdef FMD_PROFILE
            int submitted = packet->size; /* FFmpeg takes ownership even on failure. */
#endif
            result = av_interleaved_write_frame(output, packet);
            FMD_VALUES(submitted, result);
        }
        if (result < 0) {
            return ffmpeg_failure(plan, error, result, FMD_OUTPUT_ERROR, "Could not write media packet.");
        }
        if (dts == AV_NOPTS_VALUE) {
            watermark.submitted_unknown = true;
        } else if (watermark.dts == AV_NOPTS_VALUE ||
                   av_compare_ts(dts, time_base, watermark.dts, watermark.time_base) > 0) {
            watermark.dts = dts;
            watermark.time_base = time_base;
        }
        tracks[track_index].last_dts = dts;
        if (dts != AV_NOPTS_VALUE) {
            int64_t written = av_rescale_q_rnd(dts, time_base, AV_TIME_BASE_Q, AV_ROUND_ZERO);
            if (tracks[track_index].written_us < written) {
                tracks[track_index].written_us = written;
            }
        }
        if (next->clock_valid) {
            fmd_mux_track_accepted(session, track_index, next->clock_us);
        }
    }
    return FMD_OK;
}

enum fmd_status fmd_mux(struct fmd_session *session, FILE *output, struct fmd_error *error)
{
#ifdef FMD_PROFILE
    /* A single executable can select different shared libraries at run time. */
    int version;
    FMD_RESULT("runtime.avformat_version", version, (int)avformat_version());
    FMD_RESULT("runtime.avcodec_version", version, (int)avcodec_version());
    FMD_RESULT("runtime.avutil_version", version, (int)avutil_version());
#endif
    const struct fmd_plan *plan = session->plan;
    enum fmd_status status;
    AVFormatContext *format = NULL;
    AVIOContext *io = NULL;
    struct mux_output output_state = { .file = output, .plan = plan };
    if (plan->track_count > INT_MAX) {
        return fmd_fail(error, FMD_INVALID_ARGUMENT, "Too many output streams.");
    }
    struct mux_input *inputs = av_calloc(plan->input_count, sizeof(*inputs));
    struct mux_track *tracks = av_calloc(plan->track_count, sizeof(*tracks));
    if (inputs == NULL || tracks == NULL) {
        av_free(tracks);
        av_free(inputs);
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not allocate media inputs.");
    }

    fmd_condition result_ready;
    if (!fmd_condition_init(&result_ready)) {
        av_free(tracks);
        av_free(inputs);
        return fmd_fail(error, FMD_SYSTEM_ERROR, "Could not initialize mux result notification.");
    }
    fmd_lock(&session->mutex);
    session->mux_result_ready = &result_ready;
    fmd_unlock(&session->mutex);

    for (size_t index = 0; index < plan->track_count; ++index) {
        tracks[index].last_dts = AV_NOPTS_VALUE;
        tracks[index].written_us = AV_NOPTS_VALUE;
        tracks[index].previous_queue_timestamp = AV_NOPTS_VALUE;
    }
    for (size_t index = 0; index < plan->input_count; ++index) {
        inputs[index].first_track_index = plan->track_count;
        inputs[index].input_index = index;
        inputs[index].session = session;
        inputs[index].tracks = tracks;
    }
    // The prepared plan places all A/V tracks before subtitles. The links preserve that order for each input.
    for (size_t index = plan->track_count; index-- > 0;) {
        const struct fmd_track *track = &plan->tracks[index];
        struct mux_input *input = &inputs[track->input_index];
        tracks[index].next_in_input = input->first_track_index;
        input->first_track_index = index;
        input->av_track_count += track->type != FMD_SUBTITLE;
    }
    size_t readers = 0;
    size_t reader_conditions = 0;
    for (; plan->input_count > 1 && readers < plan->input_count; ++readers) {
        struct mux_input *input = &inputs[readers];
        if (!fmd_condition_init(&input->read_requested)) {
            status = fmd_fail(error, FMD_SYSTEM_ERROR, "Could not initialize media reader notification.");
            goto cleanup;
        }
        ++reader_conditions;
        input->call = (struct fmd_thread_call){ .run = run_reader, .context = input };
        if (!fmd_thread_start(&input->reader, &input->call)) {
            status = fmd_fail(error, FMD_SYSTEM_ERROR, "Could not start media reader.");
            goto cleanup;
        }
    }
    int result;
    if (plan->input_count == 1) {
        FMD_SCOPE("reader.open", .input = fmd_profile_index(session->input_indices, 0));
        inputs->pending.packet = av_packet_alloc();
        result = inputs->pending.packet == NULL ? AVERROR(ENOMEM) : open_reader_epoch(inputs);
    } else {
        result = await_open(plan, inputs, session);
    }
    if (result < 0) {
        status = ffmpeg_failure(plan, error, result, FMD_MEDIA_ERROR, "Could not open media input.");
        goto cleanup;
    }

    result = open_output(&format, &io, &output_state);
    if (result < 0) {
        status = ffmpeg_failure(plan, error, result, FMD_OUTPUT_ERROR, "Could not open mux output.");
        goto cleanup;
    }
    status = create_tracks(plan, inputs, tracks, format, error);
    if (status != FMD_OK) {
        goto cleanup;
    }
    result = fmd_configure_output(format, plan);
    AVDictionary *options = NULL;
    if (result >= 0) {
        result = fmd_output_options(&options, plan);
    }
    if (result >= 0) {
        FMD_RESULT("ffmpeg.header", result, avformat_write_header(format, &options));
    }
    if (result >= 0 && av_dict_count(options) != 0) {
        result = AVERROR_OPTION_NOT_FOUND;
    }
    av_dict_free(&options);
    if (result >= 0) {
        avio_flush(io);
        result = io->error;
        if (result >= 0 && fflush(output) != 0) {
            result = AVERROR(EIO);
        }
    }
    if (result < 0) {
        const char *message = result == AVERROR_OPTION_NOT_FOUND ?
            "FFmpeg did not recognize an output muxer option." : "Could not write output header.";
        status = ffmpeg_failure(plan, error, result, FMD_OUTPUT_ERROR, message);
        goto cleanup;
    }
    for (size_t index = 0; index < plan->track_count; ++index) {
        tracks[index].output_base = format->streams[index]->time_base;
    }
    status = write_packets(session, inputs, tracks, format, error);
    if (status != FMD_OK) {
        goto cleanup;
    }
    format->io_open = reopen_staged_output;
    format->io_close2 = close_staged_output;
    FMD_RESULT("ffmpeg.trailer", result, av_write_trailer(format));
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
    if (status != FMD_OK) {
        fmd_lock(&session->mutex);
        fmd_stop_session_locked(session);
        for (size_t index = 0; index < readers; ++index) {
            fmd_notify_one(&inputs[index].read_requested);
        }
        fmd_unlock(&session->mutex);
    }
    for (size_t index = 0; index < readers; ++index) {
        fmd_thread_join(inputs[index].reader);
    }
    fmd_lock(&session->mutex);
    session->mux_result_ready = NULL;
    fmd_unlock(&session->mutex);
    fmd_condition_destroy(&result_ready);
    for (size_t index = 0; index < reader_conditions; ++index) {
        fmd_condition_destroy(&inputs[index].read_requested);
    }
    avformat_free_context(format);
    release_io(&output_state.read_io);
    release_io(&io);
    for (size_t index = 0; index < plan->input_count; ++index) {
        close_epoch(&inputs[index]);
        av_packet_free(&inputs[index].pending.packet);
        free_batch(inputs[index].batch);
        av_free(inputs[index].cue_hash);
        av_free(inputs[index].previous_cues.keys);
        av_free(inputs[index].current_cues.keys);
    }
    for (size_t index = 0; index < plan->track_count; ++index) {
        fmd_close_subtitle_transcoder(&tracks[index].subtitle);
        avcodec_parameters_free(&tracks[index].codec);
    }
    av_free(tracks);
    av_free(inputs);
    return status;
}
