#ifndef FFMPEG_DOWNLOADER_PRESET_H
#define FFMPEG_DOWNLOADER_PRESET_H

#include "ffmpeg_downloader.h"

#ifdef __cplusplus
extern "C" {
#endif

struct fmd_preset;
struct fmd_preset_plan;

struct fmd_preset_info {
    const char *name;
    const char *description;
    const char *ffmpeg_root; /* Application setting for the shared library directory passed to fmd_load_ffmpeg. */
    const char *const *selected_track_ids;
    size_t selected_track_count;
};

/* Parse a complete UTF-8 streaming configuration with schemaVersion 2.
 * Requires no FFmpeg runtime. Embedded NUL is invalid. The returned preset owns all parsed strings,
 * including the borrowed fields returned by fmd_preset_get_info. */
FMD_API enum fmd_status fmd_preset_parse(const char *json, size_t length, struct fmd_preset **preset,
                                 struct fmd_error *error);
FMD_API const struct fmd_preset_info *fmd_preset_get_info(const struct fmd_preset *preset);
FMD_API void fmd_preset_release(struct fmd_preset *preset);

/* Apply preset session settings and the subtitle mode, select and order tracks
 * by track_id, and remap the physical sources. IDs match using simple Unicode
 * case mappings. An Output section replaces the prepared destination.
 * fmd_run preserves this selection order within each media type.
 * The applied owner copies descriptors and borrows nested data from the
 * prepared plan and preset. Keep both sets of data alive through fmd_run.
 * Conflicting HTTP settings for one shared physical input are rejected.
 * Call fmd_load_ffmpeg before applying presets. */
FMD_API enum fmd_status fmd_preset_apply(const struct fmd_preset *preset, const struct fmd_plan *prepared,
                                 struct fmd_preset_plan **applied, struct fmd_error *error);
FMD_API const struct fmd_plan *fmd_preset_plan_get(const struct fmd_preset_plan *applied);
FMD_API void fmd_preset_plan_release(struct fmd_preset_plan *applied);

#ifdef __cplusplus
}
#endif

#endif
