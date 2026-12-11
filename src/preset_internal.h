#ifndef FMD_PRESET_INTERNAL_H
#define FMD_PRESET_INTERNAL_H

#include "ffmpeg_downloader_preset.h"

enum preset_json_type {
    JSON_OBJECT, JSON_ARRAY, JSON_STRING, JSON_NUMBER, JSON_TRUE, JSON_FALSE, JSON_NULL
};

struct preset_json_node {
    enum preset_json_type type;
    const char *text;
    size_t length;
    size_t count;
    size_t span;
};

struct preset_json {
    struct preset_json_node *nodes;
    char *text;
};

enum fmd_status fmd_preset_read_json(const char *source, size_t length, struct preset_json *document);
bool fmd_preset_key_equal(const char *left, const char *right);

struct preset_allocation;
void *fmd_preset_allocate(struct preset_allocation **storage, size_t count, size_t width);
void fmd_preset_free_allocations(struct preset_allocation *storage);

struct preset_fields {
    const struct fmd_header *items;
    size_t count;
};

struct preset_map_entry {
    const char *id;
    struct preset_fields fields;
};

struct preset_map {
    const struct preset_map_entry *items;
    size_t count;
};

struct preset_ids {
    const char *const *items;
    size_t count;
};

enum { preset_flag_count = 6 };

struct fmd_preset {
    struct preset_allocation *storage;
    char *document;
    struct fmd_preset_info info;
    struct fmd_plan defaults;
    struct fmd_retry_policy retry;
    struct fmd_http_options http_options;
    struct preset_fields names;
    struct preset_fields languages;
    struct preset_map track_metadata;
    struct preset_map track_headers;
    struct preset_map track_cookies;
    struct preset_ids flags[preset_flag_count];
    bool has_output;
};

extern const uint32_t fmd_preset_track_flags[preset_flag_count];

#endif
