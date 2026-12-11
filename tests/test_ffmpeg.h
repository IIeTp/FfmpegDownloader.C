#ifndef FMD_TEST_FFMPEG_H
#define FMD_TEST_FFMPEG_H

#include "ffmpeg_downloader.h"
#include <stdio.h>
#include <stdlib.h>

static inline bool fmd_test_load_ffmpeg(void)
{
#ifdef _WIN32
    struct fmd_error error = {0};
    if (fmd_load_ffmpeg(getenv("FMD_TEST_FFMPEG_DIR"), &error) != FMD_OK) {
        fprintf(stderr, "FMD_TEST_FFMPEG_DIR: %s\n", error.message);
        return false;
    }
#endif
    return true;
}

#endif
