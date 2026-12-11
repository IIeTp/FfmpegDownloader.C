#include "ffmpeg_downloader.h"

#define SIZE(type, size) static_assert(sizeof(struct fmd_##type) == size, #type " size")
#define FIELD(type, field, offset) static_assert(offsetof(struct fmd_##type, field) == offset, #type "." #field)

static_assert(sizeof(void *) == 8);
SIZE(error, 280);
FIELD(error, code, 0);
FIELD(error, cause, 4);
FIELD(error, message, 24);
SIZE(request, 104);
FIELD(request, url, 0);
FIELD(request, has_range, 24);
FIELD(request, input_index, 80);
FIELD(request, segment_index, 88);
SIZE(receiver, 40);
FIELD(receiver, context, 0);
FIELD(receiver, write, 16);
SIZE(transport, 16);
FIELD(transport, context, 0);
FIELD(transport, fetch, 8);
SIZE(segment, 176);
FIELD(segment, request, 0);
SIZE(input, 120);
FIELD(input, segments, 0);
FIELD(input, segment_count, 8);
FIELD(input, format, 16);
SIZE(track, 160);
FIELD(track, type, 8);
FIELD(track, title, 24);
FIELD(track, language, 32);
SIZE(chapter, 48);
FIELD(chapter, end_us, 8);
FIELD(chapter, title, 16);
SIZE(plan, 368);
FIELD(plan, output_path, 0);
FIELD(plan, inputs, 8);
FIELD(plan, input_count, 16);
FIELD(plan, tracks, 24);
FIELD(plan, track_count, 32);
FIELD(plan, transport, 48);
FIELD(plan, parallelism, 56);
FIELD(plan, chapters, 184);
FIELD(plan, chapter_count, 192);
SIZE(result, 8);
FIELD(result, output_path, 0);
