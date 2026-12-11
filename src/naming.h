#ifndef FMD_NAMING_H
#define FMD_NAMING_H

#include "ffmpeg_downloader.h"
#include <libavutil/dict.h>

/* Return the width of one valid UTF-8 scalar, or zero. Decoding the value is optional. */
static inline size_t fmd_read_utf8(const uint8_t *source, const uint8_t *end, uint32_t *codepoint)
{
    if (source >= end) {
        return 0;
    }
    uint8_t first = source[0];
    if (first < 0x80) {
        if (codepoint != NULL) {
            *codepoint = first;
        }
        return 1;
    }
    size_t count = first <= 0xdf ? 2 : first <= 0xef ? 3 : 4;
    if (first < 0xc2 || first > 0xf4 || (size_t)(end - source) < count) {
        return 0;
    }
    uint8_t next = source[1];
    if ((first == 0xe0 && next < 0xa0) || (first == 0xed && next > 0x9f) ||
        (first == 0xf0 && next < 0x90) || (first == 0xf4 && next > 0x8f)) {
        return 0;
    }
    uint32_t value = first & (UINT32_C(0x7f) >> count);
    for (size_t i = 1; i < count; ++i) {
        if ((source[i] & 0xc0) != 0x80) {
            return 0;
        }
        value = (value << 6) | (source[i] & UINT32_C(0x3f));
    }
    if (codepoint != NULL) {
        *codepoint = value;
    }
    return count;
}

char *fmd_render_template(const char *text, const AVDictionary *fields);
bool fmd_utf8_case_equal(const char *left, const char *right);
char *fmd_build_filename(const struct fmd_plan *plan);
int fmd_build_series_folder(const struct fmd_plan *plan, char **folder);
int fmd_build_track_title(const struct fmd_plan *plan, size_t index, int disposition, bool encrypted, char **title);

#endif
