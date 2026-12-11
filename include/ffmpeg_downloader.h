#ifndef FFMPEG_DOWNLOADER_H
#define FFMPEG_DOWNLOADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(FMD_BUILDING_LIBRARY) && !defined(_WIN32)
#define FMD_API __attribute__((visibility("default")))
#else
#define FMD_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum fmd_status {
    FMD_OK = 0,
    FMD_INVALID_ARGUMENT = 1,
    FMD_OUT_OF_MEMORY = 2,
    FMD_HTTP_ERROR = 3,
    FMD_CANCELLED = 4,
    FMD_MEDIA_ERROR = 5,
    FMD_OUTPUT_ERROR = 6,
    FMD_MANIFEST_ERROR = 7,
    FMD_UNSUPPORTED = 8,
    FMD_SYSTEM_ERROR = 9,
    FMD_TLS_ERROR = 10,
    FMD_RESOURCE_CHANGED = 11,
    FMD_RETRY_EXHAUSTED = 12,
    FMD_RUNTIME_ERROR = 13,
    FMD_RESPONSE_DATA_ERROR = 14 /* A successful response contradicted its length or byte-range contract. */
};

enum fmd_media_type {
    FMD_VIDEO = 0,
    FMD_AUDIO = 1,
    FMD_SUBTITLE = 2
};

struct fmd_error {
    enum fmd_status code;
    enum fmd_status cause;
    unsigned int http_status;
    uint64_t retry_after_ms;
    char message[256];
};

struct fmd_header {
    const char *name;
    const char *value;
};

struct fmd_http_metadata {
    const struct fmd_header *headers;
    size_t header_count;
    const struct fmd_header *cookies;
    size_t cookie_count;
};

struct fmd_http_options {
    const char *proxy_url; /* NULL selects a direct connection. */
    const char *user_agent; /* NULL selects "aria2". A User-Agent header takes precedence. */
    bool disable_tls_verification;
};

struct fmd_request {
    const char *url;
    uint64_t range_offset;
    uint64_t range_length; /* Zero with has_range means open-ended. */
    bool has_range;
    bool probe_range; /* A full GET may probe with bytes=0-. A 200 response is usable. */
    uint64_t expected_length; /* Zero means unknown. */
    const char *if_range;
    const struct fmd_header *headers;
    size_t header_count;
    const struct fmd_header *cookies;
    size_t cookie_count;
    size_t input_index;
    size_t segment_index;
    const struct fmd_http_options *http_options; /* Set by fmd_run from the plan. */
};

struct fmd_response {
    const char *effective_url;
    const char *etag;
    unsigned int http_status;
    uint64_t retry_after_ms;
    uint64_t content_length;
    uint64_t range_start;
    uint64_t range_end; /* Inclusive. */
    uint64_t resource_length;
    bool has_content_length;
    bool has_range;
    bool has_resource_length;
    bool identity_encoding;
};

struct fmd_receiver {
    void *context;
    /* A transport with response metadata calls begin once before write.
     * The response and its strings are borrowed for the duration of begin.
     * A transport that verifies complete downloads itself may use write alone.
     * Early reading and offset-based resume require response metadata. */
    enum fmd_status (*begin)(void *context, const struct fmd_response *response);
    enum fmd_status (*write)(void *context, const void *data, size_t length);
    bool (*is_cancelled)(void *context);
    /* Internal destination capability. Transports use begin/write only.
     * Resets a failed attempt while its bytes are still private. */
    bool (*reset)(void *context);
};

/* Borrowed for the resolver call. Attempt counts replacements for the same
 * logical segment, starting at zero. Poll cancellation while resolving. */
struct fmd_fallback_context {
    const struct fmd_request *failed;
    const struct fmd_error *error;
    size_t attempt;
    bool (*is_cancelled)(void *context);
    void *cancel_context;
};

typedef enum fmd_status (*fmd_fallback_fn)(void *context, const struct fmd_fallback_context *failure,
                                          struct fmd_request *replacement);
struct fmd_retry_policy {
    size_t max_retries;
    uint64_t delay_ms;
    bool reconnect;
    size_t max_fallbacks;
    fmd_fallback_fn fallback;
    void *fallback_context;
};

/* Five retries, a two-second delay, reconnection, and up to five fallback
 * resolutions when a caller adds a resolver to the returned descriptor. */
struct fmd_retry_policy fmd_default_retry_policy(void);

struct fmd_retry_overrides {
    size_t max_retries;
    uint64_t delay_ms;
    bool override_max_retries;
    bool override_delay;
};

struct fmd_transport {
    void *context;
    /* Fetch the designated URL and any requested byte range. Calls may overlap
     * up to the configured parallelism. All request/receiver pointers
     * are borrowed until fetch returns. Deliver body bytes serially per call.
     * Honor request HTTP options, verify the response and requested range,
     * propagate sink errors and poll cancellation while waiting for data. */
    enum fmd_status (*fetch)(void *context, const struct fmd_request *request,
                            const struct fmd_receiver *receiver, struct fmd_error *error);
};

enum fmd_input_format {
    FMD_INPUT_AUTO = 0,
    FMD_INPUT_MPEGTS = 1,
    FMD_INPUT_FMP4 = 2,
    FMD_INPUT_WEBVTT = 3,
    FMD_INPUT_SRT = 4
};

struct fmd_segment {
    struct fmd_request request;
    int64_t duration_us; /* Zero indicates an unavailable media duration. */
    bool initialization; /* Leading segment of its continuous group. */
    size_t sequence;
    int64_t start_ticks;
    int64_t duration_ticks;
    size_t segment_id;
    bool has_segment_id;
    /* Only the first descriptor of a consecutive sequence may select its
     * demuxer. An unset override inherits fmd_input.format. Explicit AUTO
     * uses the normal probe allowlist. Names select a supported stock demuxer. */
    enum fmd_input_format group_format;
    bool has_group_format;
    const char *group_demuxer;
};

struct fmd_input {
    const struct fmd_segment *segments;
    size_t segment_count;
    enum fmd_input_format format;
    int64_t timescale;
    int64_t presentation_time_offset;
    const struct fmd_retry_policy *retry_policy;
    struct fmd_http_metadata http;
    /* Optional AES-128 CENC content key for this physical MP4 input.
     * Exactly 32 hexadecimal characters from the application's key provider. */
    const char *decryption_key;
    /* Select the first supplied key as a fallback if no selected track has a match. */
    bool requires_decryption;
    struct fmd_retry_overrides retry_overrides; /* Applied after selecting the retry policy. */
};

enum fmd_track_flag {
    FMD_TRACK_DEFAULT = 1u << 0,
    FMD_TRACK_FORCED = 1u << 1,
    FMD_TRACK_HEARING_IMPAIRED = 1u << 2,
    FMD_TRACK_AUDIO_DESCRIPTION = 1u << 3,
    FMD_TRACK_COMMENTARY = 1u << 4,
    FMD_TRACK_ORIGINAL = 1u << 5,
    FMD_TRACK_DUBBED = 1u << 6,
    FMD_TRACK_TEXT_DESCRIPTIONS = 1u << 7, /* Subtitle description track in Matroska or WebM. */
    FMD_TRACK_CAPTIONS = 1u << 8,          /* WebM WebVTT caption track. */
    FMD_TRACK_TIMED_METADATA = 1u << 9     /* WebM WebVTT timed metadata track. */
};

struct AVCodecParameters;

struct fmd_rational {
    int32_t numerator;
    int32_t denominator;
};

/* Optional manifest presentation used to generate a title if none was set.
 * The application may supply formatted codec, range and subtitle language labels. */
struct fmd_track_naming {
    const char *label;
    const char *track_id;
    const char *resolution;
    const char *range;
    const char *codec;
    const char *channels;
    uint64_t bitrate_bps;
    const char *subtitle_language;
    const char *title_template; /* Overrides the plan's track template. */
    const char *mux_stream_id;
    const char *mux_stream_type;
    const struct fmd_header *template_fields;
    size_t template_field_count;
};

struct fmd_track {
    size_t input_index;
    enum fmd_media_type type;
    int32_t stream_index;
    bool has_stream_index; /* With false, use FFmpeg's automatic stream selection. */
    const char *title; /* UTF-8. NULL uses the prepared metadata or the source title. */
    const char *language; /* NULL uses the source language or "und". */
    const char *subtitle_codec; /* NULL inherits the plan. "copy" preserves source packets. */
    uint32_t flags; /* Set any combination of fmd_track_flag values. */
    uint32_t clear_flags; /* Explicitly clear flags, including an inherited default. */
    /* Prepared C#-style track metadata. label.api and displayName select the title.
     * Flag keys are interpreted as booleans. Only title, artist and creation_time
     * are copied to the output dictionary from this array. */
    const struct fmd_header *metadata;
    size_t metadata_count;
    /* Optional lower-priority flag values from the parsed input descriptor. */
    const struct fmd_header *mux_metadata;
    size_t mux_metadata_count;
    /* Explicit output tags. These are applied last and may override title,
     * language and inherited tags when the selected container supports them. */
    const struct fmd_header *tags;
    size_t tag_count;
    const struct fmd_track_naming *output_naming;
    /* Optional coded dimensions from the selected video representation.
     * Zero in both fields keeps the demuxer's dimensions. */
    int32_t coded_width;
    int32_t coded_height;
    const char *track_id;
    const char *key_id; /* Optional 32-character hexadecimal CENC KID from the parsed input. */
    /* Video header overrides. A zero pair inherits the source. */
    struct fmd_rational sample_aspect_ratio;
    struct fmd_rational frame_rate;
    /* Optional complete descriptor for a stream-copied track. Use an object
     * allocated by the same FFmpeg runtime, such as avcodec_parameters_alloc().
     * Keep it alive through fmd_run and match the actual packets, codec and media type. This can
     * carry technical fields and coded side data supported by the chosen muxer.
     * The explicit dimensions and video rational fields are applied last. */
    const struct AVCodecParameters *codec_parameters;
};

/* Content keys already obtained by the application. A key may identify a KID,
 * one or more track IDs, or both. Exact KID matches win over track IDs. */
struct fmd_content_key {
    const char *key;
    const char *key_id;
    const char *const *track_ids;
    size_t track_id_count;
};

typedef bool (*fmd_cancel_fn)(void *context);

struct fmd_runtime_settings {
    uint64_t generation;
    size_t parallelism; /* Zero inherits plan.parallelism. */
    uint64_t bandwidth_bytes_per_second; /* Must be zero when inheriting. */
    bool override_bandwidth; /* With zero bandwidth this selects unlimited. */
};
typedef struct fmd_runtime_settings (*fmd_runtime_fn)(void *context);
typedef void (*fmd_runtime_notification)(void *session);
typedef enum fmd_status (*fmd_watch_runtime_fn)(void *context, fmd_runtime_notification notify, void *session);
typedef void (*fmd_unwatch_runtime_fn)(void *context, void *session);

enum fmd_progress_stage { FMD_STARTING, FMD_DOWNLOADING, FMD_FINALIZING, FMD_COMPLETED, FMD_FAULTED, FMD_CANCELED };
enum fmd_dispatch_reason {
    FMD_DISPATCH_NORMAL, FMD_DISPATCH_DEMAND, FMD_DISPATCH_INITIALIZATION,
    FMD_DISPATCH_TIMELINE, FMD_DISPATCH_PERCENTAGE
};
struct fmd_input_progress {
    size_t assigned;
    size_t completed;
    size_t total;
    size_t ready_prefix;
    size_t consumed_prefix;
    size_t ready_media;
    size_t consumed_media;
    size_t requested_segment; /* SIZE_MAX when there is no demand. */
    uint64_t demand_generation;
    uint64_t retained_bytes;
    bool ended;
};
struct fmd_track_progress {
    int64_t accepted_end_us;
    bool started;
    bool ended;
};
struct fmd_progress {
    uint64_t session_id;
    uint64_t sequence;
    enum fmd_progress_stage stage;
    size_t input_index;
    size_t segment_index;
    size_t assigned;
    size_t completed;
    size_t total;
    size_t segment_sequence;
    const struct fmd_input_progress *inputs;
    size_t input_count;
    const struct fmd_track_progress *tracks;
    size_t track_count;
    int64_t min_av_end_us;
    int64_t max_av_end_us;
    bool has_av_range;
    enum fmd_dispatch_reason reason;
    bool dispatched;
    const char *output_path; /* Borrowed for this callback. */
    uint64_t bytes_downloaded; /* Can decrease when a failed private transfer restarts. */
    uint64_t total_bytes;
    size_t completed_segments;
    size_t total_segments;
    double percent;
    double average_bytes_per_second;
    double instant_bytes_per_second;
    bool has_total_bytes;
    bool has_percent;
    bool has_average_speed;
    bool has_instant_speed;
    /* Snapshot indices map back to the supplied plan after omission or reordering.
     * NULL means identity for the corresponding array. */
    const size_t *input_indices;
    const size_t *track_indices;
};
/* A run invokes its observer serially on its caller and scheduler threads.
 * The snapshot and all pointed-to data are borrowed for the call. */
typedef void (*fmd_progress_fn)(void *context, const struct fmd_progress *progress);

struct fmd_chapter {
    int64_t start_us;
    int64_t end_us; /* -1 leaves the end unspecified. */
    const char *title;
    /* Matroska/WebM chapter UID. Zero uses the chapter's one-based plan position.
     * An explicit UID must be positive and unique across all chapters. */
    int64_t uid;
    /* Forward these Matroska chapter tags to FFmpeg's chapter metadata.
     * The required title takes precedence over a title tag. */
    const struct fmd_header *tags;
    size_t tag_count;
};

/* A required Matroska attachment. Supply one local UTF-8 path or borrowed
 * bytes. Path-based attachments default to the path's basename. The caller
 * keeps descriptors, strings and bytes alive for fmd_run. */
struct fmd_attachment {
    const char *filename; /* UTF-8 basename. Required with inline bytes. */
    const char *mime_type; /* Required type/subtype media type. */
    const void *data;
    size_t size;
    const char *path;
    const char *description; /* Optional Matroska FileDescription, exposed as title metadata. */
};

/* Optional Matroska cover art. Supply a local UTF-8 path or borrowed JPEG/PNG
 * bytes with a filename. For paths the filename defaults to the basename.
 * Unreadable and unsupported files are skipped, as in the managed builder.
 * WebM omits cover art. MP4 and MOV plans with cover art are unsupported. */
struct fmd_cover_art {
    const char *path;
    const char *filename;
    const void *data;
    size_t size;
};

enum fmd_mux_option {
    FMD_MUX_RESERVE_INDEX_SPACE,
    FMD_MUX_CUES_TO_FRONT,
    FMD_MUX_CLUSTER_SIZE_LIMIT,
    FMD_MUX_CLUSTER_TIME_LIMIT,
    FMD_MUX_WRITE_CRC32,
    FMD_MUX_DEFAULT_MODE,
    FMD_MUX_LIVE,
    FMD_MUX_DASH,
    FMD_MUX_ALLOW_RAW_VFW,
    FMD_MUX_FLIPPED_RAW_RGB,
    FMD_MUX_FASTSTART,
    FMD_MUX_USE_METADATA_TAGS,
    FMD_MUX_WRITE_TMCD,
    FMD_MUX_DASH_TRACK_NUMBER /* Track number when dash is enabled, default 1. */
};

/* Returns the option name for a known ID, or NULL for an unknown ID.
 * faststart and use_metadata_tags take boolean strings and modify movflags. */
FMD_API const char *fmd_mux_option_name(enum fmd_mux_option option);

/* Presentation values resolved by the application before muxing. The default
 * name is title (or media_id), year, quality, range, title suffix and tag. */
struct fmd_output_naming {
    const char *media_title;
    const char *media_id;
    const char *year;
    const char *video_quality; /* E.g. "1080p". */
    const char *video_range; /* E.g. "HDR10"; SDR is omitted. */
    bool omit_year;
    const char *output_template; /* NULL uses LW_OUTPUT_FILE_TEMPLATE or the default. */
    const char *series_folder_template;
    const char *media_kind; /* Movie, Clip, Series, Season, Episode or Unknown. */
    const char *series_title;
    const char *original_title;
    const char *series_original_title;
    const char *episode_title;
    const char *episode_original_title;
    const char *description;
    int32_t season_number;
    int32_t episode_number;
    bool has_season_number; /* Required to represent season zero. */
    bool has_episode_number; /* Required to represent episode zero. */
    uint64_t duration_seconds; /* Zero means unavailable. */
    const struct fmd_header *media_metadata;
    size_t media_metadata_count;
    const struct fmd_header *template_fields;
    size_t template_field_count;
};

/* A prepared plan. The caller supplies resolved segment requests, input timing
 * and selected output tracks in the desired order within each media type.
 * The output groups video first, then audio, subtitles and any attachments.
 * Each track's fields and metadata arrays are borrowed for fmd_run. */
struct fmd_plan {
    const char *output_path; /* Full UTF-8 path; exclusive with the separate directory/name. */
    const struct fmd_input *inputs;
    size_t input_count;
    const struct fmd_track *tracks;
    size_t track_count;
    const char *subtitle_codec; /* Global subtitle encoder. NULL selects SubRip. */
    const struct fmd_transport *transport;
    size_t parallelism; /* Zero uses four concurrent transfers. */
    uint64_t bandwidth_bytes_per_second;
    const struct fmd_retry_policy *retry_policy; /* NULL uses five retries with a two-second delay. */
    struct fmd_http_metadata http;
    fmd_runtime_fn runtime_settings; /* Initial snapshot on the caller, subsequent snapshots on the scheduler. */
    void *runtime_context;
    /* Optional notification pair. Unwatch must wait for callbacks in progress. */
    fmd_watch_runtime_fn watch_runtime;
    fmd_unwatch_runtime_fn unwatch_runtime;
    fmd_progress_fn progress;
    void *progress_context;
    bool overwrite;
    const char *container; /* NULL uses Matroska. */
    const char *title;
    const struct fmd_chapter *chapters;
    size_t chapter_count;
    const struct fmd_attachment *attachments;
    size_t attachment_count;
    const struct fmd_cover_art *cover_arts;
    size_t cover_art_count;
    const struct fmd_header *metadata;
    size_t metadata_count;
    const struct fmd_header *mux_options; /* Unspecified options use FFmpeg muxer defaults. */
    size_t mux_option_count;
    fmd_cancel_fn is_cancelled;
    void *cancel_context;
    const struct fmd_http_options *http_options;
    /* Each non-inherited setting wins over the live snapshot for this run.
     * The override's generation is ignored. */
    const struct fmd_runtime_settings *runtime_override;
    /* With no output_path, a NULL directory uses the OS temporary directory
     * under widevine-lightweight/outputs. Null name enables default naming.
     * A name must be a basename with the selected container's extension. */
    const char *output_directory;
    const char *output_file_name;
    const struct fmd_output_naming *output_naming;
    const char *track_title_template; /* NULL uses LW_PROGRESS_TRACK_TEMPLATE or the default. */
    bool enable_sensitive_diagnostics;
    /* Explicit output tags. Plan metadata applies the C# visible-tag filter. */
    const struct fmd_header *tags;
    size_t tag_count;
    const struct fmd_content_key *content_keys;
    size_t content_key_count;
};

/* Checks the prepared plan without starting downloads or creating output.
 * The application owns the plan and all nested storage. */
FMD_API enum fmd_status fmd_validate_plan(const struct fmd_plan *plan, struct fmd_error *error);

/* Load FFmpeg from an absolute UTF-8 shared library directory before plan
 * validation or execution. The loader selects a built-in FFmpeg ABI using
 * the shared library versions and checks its required symbols. The first successful
 * load pins that runtime for the lifetime of the process. Repeating the same
 * directory is safe. A failed load can be retried. */
FMD_API enum fmd_status fmd_load_ffmpeg(const char *directory, struct fmd_error *error);

struct fmd_result {
    char *output_path; /* Owned UTF-8 path, set only after successful publication. */
};

/* Keep the plan, transport and all their data alive and unchanged until return. The user
 * cancellation callback runs on the calling thread. Transport fetches run on
 * download threads and are joined before return. Independent calls may overlap.
 * The optional result is initialized by this call. Release it before reusing it. */
FMD_API enum fmd_status fmd_run(const struct fmd_plan *plan, struct fmd_result *result, struct fmd_error *error);
FMD_API void fmd_result_release(struct fmd_result *result);

#ifdef __cplusplus
}
#endif

#endif
