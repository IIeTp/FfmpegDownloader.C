#ifndef FMD_SUBTITLE_TRANSCODE_H
#define FMD_SUBTITLE_TRANSCODE_H

#include "fmd_internal.h"
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

struct fmd_subtitle_transcoder {
    AVCodecContext *decoder;
    AVCodecContext *encoder;
    AVPacket *previous;
    uint8_t *scratch;
};

const char *fmd_subtitle_encoder_name(const struct fmd_plan *plan, const struct fmd_track *track);

/* Preserve the decoder and encoder across epoch boundaries with validated
 * compatible codec parameters, but use the current source time base. */
int fmd_open_subtitle_transcoder(struct fmd_subtitle_transcoder *transcoder,
                                  const AVStream *source, const char *target_codec);
void fmd_close_subtitle_transcoder(struct fmd_subtitle_transcoder *transcoder);

/* 1 replaces the packet with encoded bytes in AV_TIME_BASE_Q, 0 drops the
 * decoded event, and a negative result aborts the mux. Caller owns the packet. */
int fmd_convert_subtitle_packet(struct fmd_subtitle_transcoder *transcoder, AVPacket *packet);

#endif
