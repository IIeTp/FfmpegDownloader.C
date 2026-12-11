#include "subtitle_transcode.h"
#include "fmd_internal.h"

#include <libavcodec/codec_desc.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <stdbool.h>
#include <stdckdint.h>
#include <string.h>
#include "ffmpeg_api.h"

enum { subtitle_packet_capacity = 1024 * 1024 };

static bool is_text_subtitle(enum AVCodecID id)
{
    const AVCodecDescriptor *descriptor = avcodec_descriptor_get(id);
    return descriptor != NULL && descriptor->type == AVMEDIA_TYPE_SUBTITLE &&
        (descriptor->props & AV_CODEC_PROP_TEXT_SUB) != 0;
}

const char *fmd_subtitle_encoder_name(const struct fmd_plan *plan, const struct fmd_track *track)
{
    const char *requested = track->subtitle_codec == NULL ? plan->subtitle_codec : track->subtitle_codec;
    if (requested == NULL) {
        return "subrip";
    }
    return strcmp(requested, "copy") == 0 ? NULL : requested;
}

enum fmd_status fmd_check_subtitle_output(const struct fmd_plan *plan, struct fmd_error *error)
{
    const AVOutputFormat *format = NULL;
    for (size_t index = 0; index < plan->track_count; ++index) {
        const struct fmd_track *track = &plan->tracks[index];
        if (track->type != FMD_SUBTITLE) {
            continue;
        }
        const char *name = fmd_subtitle_encoder_name(plan, track);
        if (name == NULL) {
            continue;
        }
        const AVCodec *encoder = avcodec_find_encoder_by_name(name);
        if (encoder == NULL || !is_text_subtitle(encoder->id)) {
            return fmd_fail(error, FMD_UNSUPPORTED, "Selected subtitle encoder is unavailable for text subtitles.");
        }
        if (format == NULL) {
            format = av_guess_format(plan->container == NULL ? "matroska" : plan->container, NULL, NULL);
        }
        if (format != NULL && avformat_query_codec(format, encoder->id, FF_COMPLIANCE_NORMAL) == 0) {
            return fmd_fail(error, FMD_UNSUPPORTED, "Selected subtitle encoder is incompatible with the output container.");
        }
    }
    return FMD_OK;
}

static int open_decoder(struct fmd_subtitle_transcoder *transcoder, const AVStream *source)
{
    const AVCodec *codec = avcodec_find_decoder(source->codecpar->codec_id);
    if (codec == NULL) {
        return AVERROR_DECODER_NOT_FOUND;
    }
    AVCodecContext *decoder = avcodec_alloc_context3(codec);
    if (decoder == NULL) {
        return AVERROR(ENOMEM);
    }
    transcoder->decoder = decoder;
    int status = avcodec_parameters_to_context(decoder, source->codecpar);
    if (status < 0) {
        return status;
    }
    decoder->pkt_timebase = source->time_base;
    return avcodec_open2(decoder, codec, NULL);
}

int fmd_open_subtitle_transcoder(struct fmd_subtitle_transcoder *transcoder,
                                  const AVStream *source, const char *target_codec)
{
    if (transcoder->encoder != NULL) {
        transcoder->decoder->pkt_timebase = source->time_base;
        return 0;
    }
    const AVCodec *codec = avcodec_find_encoder_by_name(target_codec);
    if (codec == NULL) {
        return AVERROR_ENCODER_NOT_FOUND;
    }
    if (!is_text_subtitle(source->codecpar->codec_id) || !is_text_subtitle(codec->id)) {
        return AVERROR(EINVAL);
    }
    int status = open_decoder(transcoder, source);
    if (status < 0) {
        return status;
    }
    AVCodecContext *encoder = avcodec_alloc_context3(codec);
    if (encoder == NULL) {
        return AVERROR(ENOMEM);
    }
    transcoder->encoder = encoder;
    encoder->time_base = AV_TIME_BASE_Q;
    encoder->width = source->codecpar->width;
    encoder->height = source->codecpar->height;
    const AVCodecContext *decoder = transcoder->decoder;
    if (decoder->subtitle_header != NULL && decoder->subtitle_header_size > 0) {
        size_t bytes = (size_t)decoder->subtitle_header_size;
        encoder->subtitle_header = av_mallocz(bytes + AV_INPUT_BUFFER_PADDING_SIZE);
        if (encoder->subtitle_header == NULL) {
            return AVERROR(ENOMEM);
        }
        memcpy(encoder->subtitle_header, decoder->subtitle_header, bytes);
        encoder->subtitle_header_size = decoder->subtitle_header_size;
    }
    return avcodec_open2(encoder, codec, NULL);
}

void fmd_close_subtitle_transcoder(struct fmd_subtitle_transcoder *transcoder)
{
    avcodec_free_context(&transcoder->decoder);
    avcodec_free_context(&transcoder->encoder);
    av_packet_free(&transcoder->previous);
    av_freep(&transcoder->scratch);
}

static bool is_webvtt_header(const AVSubtitle *subtitle)
{
    if (subtitle->num_rects == 0 || subtitle->rects == NULL || subtitle->rects[0] == NULL) {
        return false;
    }
    const AVSubtitleRect *rect = subtitle->rects[0];
    const char *text = rect->text != NULL ? rect->text : rect->ass;
    return text != NULL && (strncmp(text, "WEBVTT", 6) == 0 ||
        strncmp(text, "X-TIMESTAMP-MAP", 15) == 0 || strncmp(text, "STYLE", 5) == 0 ||
        strncmp(text, "REGION", 6) == 0 || strncmp(text, "NOTE", 4) == 0);
}

static int encode_subtitle(struct fmd_subtitle_transcoder *transcoder, AVSubtitle subtitle,
                             int64_t source_pts, AVPacket *packet)
{
    AVRational milliseconds = {1, 1000};
    int64_t pts = subtitle.pts;
    if (pts == AV_NOPTS_VALUE && source_pts != AV_NOPTS_VALUE) {
        pts = av_rescale_q(source_pts, transcoder->decoder->pkt_timebase, AV_TIME_BASE_Q);
    }
    if (pts == AV_NOPTS_VALUE || subtitle.num_rects == 0 ||
        (transcoder->decoder->codec_id == AV_CODEC_ID_WEBVTT && is_webvtt_header(&subtitle))) {
        return 0;
    }
    int64_t display_offset = av_rescale_q(subtitle.start_display_time, milliseconds, AV_TIME_BASE_Q);
    if (ckd_add(&subtitle.pts, pts, display_offset)) {
        return AVERROR(EOVERFLOW);
    }
    uint32_t duration_ms = subtitle.end_display_time >= subtitle.start_display_time ?
        subtitle.end_display_time - subtitle.start_display_time : 0;
    subtitle.start_display_time = 0;
    subtitle.end_display_time = duration_ms;
    if (transcoder->scratch == NULL) {
        transcoder->scratch = av_malloc(subtitle_packet_capacity + AV_INPUT_BUFFER_PADDING_SIZE);
        if (transcoder->scratch == NULL) {
            return AVERROR(ENOMEM);
        }
        memset(transcoder->scratch + subtitle_packet_capacity, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    }
    int size = avcodec_encode_subtitle(transcoder->encoder, transcoder->scratch,
                                       subtitle_packet_capacity, &subtitle);
    if (size <= 0) {
        return size;
    }
    int64_t duration = av_rescale_q(duration_ms, milliseconds, AV_TIME_BASE_Q);
    const AVPacket *previous = transcoder->previous;
    if (previous != NULL && previous->pts == pts && previous->duration == duration &&
        previous->size == size && memcmp(previous->data, transcoder->scratch, (size_t)size) == 0) {
        return 0;
    }
    av_packet_unref(packet);
    int status = av_new_packet(packet, size);
    if (status < 0) {
        return status;
    }
    memcpy(packet->data, transcoder->scratch, (size_t)size);
    packet->pts = pts;
    packet->dts = pts;
    packet->duration = duration;
    packet->time_base = AV_TIME_BASE_Q;
    if (transcoder->previous == NULL) {
        transcoder->previous = av_packet_alloc();
        if (transcoder->previous == NULL) {
            return AVERROR(ENOMEM);
        }
    }
    av_packet_unref(transcoder->previous);
    status = av_packet_ref(transcoder->previous, packet);
    return status < 0 ? status : 1;
}

int fmd_convert_subtitle_packet(struct fmd_subtitle_transcoder *transcoder, AVPacket *packet)
{
    AVSubtitle subtitle = {0};
    int available = 0;
    int status = avcodec_decode_subtitle2(transcoder->decoder, &subtitle, &available, packet);
    if (status >= 0) {
        status = available != 0 ? encode_subtitle(transcoder, subtitle, packet->pts, packet) : 0;
    }
    avsubtitle_free(&subtitle);
    return status;
}
