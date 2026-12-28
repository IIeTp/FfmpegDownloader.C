#ifndef FMD_INTERNAL_H
#define FMD_INTERNAL_H

#include "ffmpeg_downloader.h"
#include "platform.h"
#include "profile.h"
#include <stdatomic.h>
#include <stdio.h>

#ifdef FMD_FFMPEG_BACKEND
#include "ffmpeg_backend_names.h"
#endif

enum fmd_status fmd_require_ffmpeg(struct fmd_error *error);
bool fmd_valid_codec_parameters(const struct fmd_plan *plan, const struct fmd_track *track);
bool fmd_supports_cenc_keys(void);
enum fmd_status fmd_check_subtitle_output(const struct fmd_plan *plan, struct fmd_error *error);

struct fmd_block {
    struct fmd_block *next;
    size_t length;
    size_t references;
    size_t capacity;
#ifdef FMD_PROFILE
    size_t source_input, source_segment;
#endif
    unsigned char data[];
};

struct fmd_buffer {
    struct fmd_block *head;
    struct fmd_block *tail;
    size_t length;
};

struct fmd_ready_segment {
    struct fmd_buffer published;
#ifdef FMD_PROFILE
    uint64_t io_start; /* Logical AVIO offset, set and used only by the input reader. */
#endif
    uint64_t body_length;
    int64_t end_ticks;
    size_t order;
    size_t media_assigned;
    size_t next_initialization_alias; /* Zero terminates the list. */
    enum fmd_input_format input_format;
    bool ready;
    bool consumed;
    bool initialization_alias;
};

struct fmd_cenc {
    const char *key;
    char *keys; /* FFmpeg's dictionary option, allocated only for differing keys. */
};

enum { FMD_AUDIO_LOOKAHEAD_BYTES = 320 * 1024, FMD_MAX_EXTRA_MEDIA = 20 };

struct fmd_input_data {
    struct fmd_ready_segment *segments;
    fmd_condition payload_ready; /* One reader per physical input, under the session mutex. */
    size_t assigned;
    size_t assigned_requests;
    size_t initialization_aliases;
    size_t demand; /* SIZE_MAX when the reader has no outstanding request. */
    uint64_t demand_generation;
    size_t first_media;
    size_t consumed_prefix;
    size_t completed;
    size_t ready_prefix;
    size_t ready_media;
    uint64_t largest_video_fragment;
    int64_t start_ticks;
    int64_t timescale;
    int64_t observed_ticks;
    int64_t observed_scale;
    atomic_uint_fast64_t retained_bytes;
    bool av;
    bool video;
    bool ended;
    bool first_media_started;
    struct fmd_cenc cenc;
};

struct fmd_work {
    size_t input;
    size_t ordinal;
};

struct AVFormatContext;
struct AVStream;
struct AVDictionary;

static inline bool fmd_unicode_whitespace(int32_t codepoint)
{
    return (codepoint >= 0x09 && codepoint <= 0x0d) || codepoint == 0x20 || codepoint == 0x85 ||
        codepoint == 0xa0 || codepoint == 0x1680 || (codepoint >= 0x2000 && codepoint <= 0x200a) ||
        codepoint == 0x2028 || codepoint == 0x2029 || codepoint == 0x202f || codepoint == 0x205f ||
        codepoint == 0x3000;
}

struct fmd_track_state {
    int64_t accepted_end;
    bool started;
    bool ended;
};

struct fmd_session {
    const struct fmd_plan *plan;
    const char *output_path;
    const size_t *input_indices;
    const size_t *track_indices;
    struct fmd_input_data *inputs;
    fmd_mutex mutex;
    fmd_condition changed;
    fmd_condition work_ready;
    bool work_ready_initialized;
    size_t payload_conditions;
    fmd_condition *mux_result_ready; /* Registered by the muxer under the session mutex. */
    fmd_thread *workers;
    struct fmd_thread_call download_call;
    struct fmd_thread_call scheduler_call;
    fmd_thread scheduler_thread;
    bool scheduler_started;
    size_t worker_count;
    size_t worker_capacity;
    struct fmd_work *assigned_work;
    size_t work_read;
    size_t work_write;
    size_t active_count;
    struct fmd_work *finished_work;
    size_t finished_count;
    size_t finished_read;
    struct fmd_track_state *track_states;
    struct fmd_track_progress *progress_tracks;
    struct fmd_input_progress *progress_inputs;
    size_t work_count;
    size_t initialization_aliases;
    size_t remaining_to_assign;
    size_t completed;
    size_t outstanding_media;
    size_t buffered_audio;
    unsigned _BitInt(128) buffered_audio_bytes;
    struct fmd_block *spare_blocks;
    size_t spare_count;
    bool has_timeline;
    bool has_mux_media;
    struct fmd_runtime_settings runtime_snapshot;
    bool runtime_initialized;
    bool runtime_watched;
    uint64_t runtime_event;
    atomic_uint_fast64_t bandwidth;
    uint64_t bandwidth_next_us;
    uint64_t bandwidth_rate;
    uint64_t bandwidth_generation;
    uint64_t session_id;
    uint64_t sequence;
    unsigned _BitInt(128) progress_bytes;
    unsigned _BitInt(128) progress_last_bytes;
    uint64_t progress_expected_bytes;
    uint64_t progress_started_us;
    uint64_t progress_reported_us;
    bool progress_pending;
    atomic_bool stopped;
    struct fmd_error failure;
};

enum fmd_status fmd_fail(struct fmd_error *error, enum fmd_status status, const char *message);
bool fmd_cancelled(const struct fmd_plan *plan);
bool fmd_valid_request(const struct fmd_request *request);
bool fmd_valid_http_metadata(const struct fmd_http_metadata *metadata);
bool fmd_valid_http_options(const struct fmd_http_options *options);
bool fmd_valid_http_url(const char *url);
bool fmd_valid_output(const struct fmd_plan *plan);
bool fmd_valid_cover_art(const struct fmd_cover_art *art);
bool fmd_valid_attachment(const struct fmd_attachment *attachment);
bool fmd_valid_cenc_key(const char *hex);
bool fmd_valid_cenc_table(const struct fmd_plan *plan);
enum fmd_status fmd_prepare_cenc(const struct fmd_plan *plan, size_t index, struct fmd_cenc *cenc,
                                 struct fmd_error *error);
const char *fmd_container_extension(const char *container);
enum fmd_status fmd_resolve_output_path(const struct fmd_plan *plan, char **output, struct fmd_error *error);
bool fmd_same_origin(const char *left_url, const char *right_url);
bool fmd_runtime_settings_valid(struct fmd_runtime_settings snapshot);
bool fmd_prepare_request(struct fmd_request *request, const struct fmd_http_metadata *session,
                         const struct fmd_http_metadata *input, struct fmd_header **owned);
void fmd_prepare_input_timing(struct fmd_input_data *state, const struct fmd_input *input, bool *has_timeline);
void fmd_stop_session_locked(struct fmd_session *session);
void fmd_stop_session(struct fmd_session *session);
bool fmd_session_cancelled(struct fmd_session *session);
void fmd_mux_track_accepted(struct fmd_session *session, size_t track_index, int64_t end_us);
void fmd_mux_track_ended(struct fmd_session *session, size_t track_index);
void fmd_mux_input_ended(struct fmd_session *session, size_t input_index);
void fmd_report_stage(struct fmd_session *session, enum fmd_progress_stage stage);
/* Caller holds the session mutex. The observer runs with it released. */
void fmd_emit_progress(struct fmd_session *session, struct fmd_progress *progress, bool sample_speed);
void fmd_report_stage_locked(struct fmd_session *session, enum fmd_progress_stage stage);
void fmd_release_payload(struct fmd_session *session, size_t input, struct fmd_block *block);
void fmd_release_payload_block(struct fmd_session *session, size_t input, struct fmd_block *block);
void fmd_release_blocks(struct fmd_block *block);
void fmd_release_spares(struct fmd_session *session);
void fmd_download_worker(void *opaque);
bool fmd_take_work(struct fmd_session *session, struct fmd_work *work);
enum fmd_status fmd_fetch_segment(struct fmd_session *session, size_t input_index, const struct fmd_request *request,
                                   const struct fmd_receiver *receiver, struct fmd_error *error);
enum fmd_status fmd_start_downloads(struct fmd_session *session, struct fmd_error *error);
enum fmd_status fmd_wait_for_mux_media(struct fmd_session *session, struct fmd_error *error);
enum fmd_status fmd_finish_downloads(struct fmd_session *session, enum fmd_status status,
                                     struct fmd_error *error);
/* 1 acquired and transfers ownership, 0 would block, -1 stopped. */
int fmd_take_segment(struct fmd_session *session, size_t input, size_t ordinal,
                     bool wait, struct fmd_block **blocks);
int fmd_read_segment_blocks(struct fmd_session *session, size_t input, size_t ordinal,
                             bool wait, struct fmd_block **blocks, bool *complete, uint64_t *total_length);
void fmd_segment_consumed(struct fmd_session *session, size_t input, size_t ordinal);
enum fmd_status fmd_mux(struct fmd_session *session, FILE *output, struct fmd_error *error);
enum fmd_status fmd_publish_mux(struct fmd_session *session, struct fmd_error *error);
int fmd_configure_output(struct AVFormatContext *format, const struct fmd_plan *plan);
int fmd_output_options(struct AVDictionary **options, const struct fmd_plan *plan);
enum fmd_status fmd_check_output_options(const struct fmd_plan *plan, struct fmd_error *error);
int fmd_configure_track_output(struct AVStream *output, const struct AVStream *source,
                                const struct fmd_plan *plan, size_t index, bool encrypted);

#endif
