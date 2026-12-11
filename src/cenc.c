#include "fmd_internal.h"
#include "naming.h"

#include <string.h>

#include <libavutil/avstring.h>
#include <libavutil/dict.h>
#include "ffmpeg_api.h"

bool fmd_valid_cenc_key(const char *hex)
{
    return hex != NULL && strlen(hex) == 32 && strspn(hex, "0123456789abcdefABCDEF") == 32;
}

bool fmd_valid_cenc_table(const struct fmd_plan *plan)
{
    if (plan->content_key_count > SIZE_MAX / sizeof(*plan->content_keys) ||
        (plan->content_key_count != 0 && plan->content_keys == NULL)) {
        return false;
    }
    for (size_t i = 0; i < plan->content_key_count; ++i) {
        const struct fmd_content_key *entry = &plan->content_keys[i];
        if (!fmd_valid_cenc_key(entry->key) ||
            (entry->key_id != NULL && !fmd_valid_cenc_key(entry->key_id)) ||
            entry->track_id_count > SIZE_MAX / sizeof(*entry->track_ids) ||
            (entry->track_id_count != 0 && entry->track_ids == NULL)) {
            return false;
        }
        for (size_t j = 0; j < entry->track_id_count; ++j) {
            if (entry->track_ids[j] == NULL || entry->track_ids[j][0] == '\0') {
                return false;
            }
        }
    }
    return true;
}

static const struct fmd_content_key *resolve_key(const struct fmd_plan *plan, const struct fmd_input *input,
                                                 const struct fmd_track *track)
{
    if (track->key_id != NULL) {
        for (size_t i = 0; i < plan->content_key_count; ++i) {
            const struct fmd_content_key *entry = &plan->content_keys[i];
            if (entry->key_id != NULL && av_strcasecmp(track->key_id, entry->key_id) == 0) {
                return entry;
            }
        }
    }
    if (track->track_id != NULL) {
        for (size_t i = 0; i < plan->content_key_count; ++i) {
            const struct fmd_content_key *entry = &plan->content_keys[i];
            for (size_t j = 0; j < entry->track_id_count; ++j) {
                if (fmd_utf8_case_equal(track->track_id, entry->track_ids[j])) {
                    return entry;
                }
            }
        }
    }
    return (input->requires_decryption || track->key_id != NULL) && plan->content_key_count != 0 ?
        &plan->content_keys[0] : NULL;
}

static enum fmd_status prepare_key_dictionary(const struct fmd_plan *plan, size_t index,
                                              struct fmd_cenc *cenc, struct fmd_error *error)
{
    if (!fmd_supports_cenc_keys()) {
        return fmd_fail(error, FMD_UNSUPPORTED, "FFmpeg MOV demuxer lacks CENC KID-map support");
    }

    AVDictionary *keys = NULL;
    enum fmd_status status = FMD_OK;
    for (size_t i = 0; i < plan->track_count && status == FMD_OK; ++i) {
        const struct fmd_track *track = &plan->tracks[i];
        if (track->input_index != index) {
            continue;
        }
        const struct fmd_content_key *entry = resolve_key(plan, &plan->inputs[index], track);
        const char *kid = track->key_id != NULL ? track->key_id : entry != NULL ? entry->key_id : NULL;
        if (entry == NULL || kid == NULL) {
            continue;
        }
        const AVDictionaryEntry *existing = av_dict_get(keys, kid, NULL, 0);
        if (existing != NULL && av_strcasecmp(existing->value, entry->key) != 0) {
            status = fmd_fail(error, FMD_INVALID_ARGUMENT, "Conflicting keys for one CENC KID");
        } else if (existing == NULL && av_dict_set(&keys, kid, entry->key, 0) < 0) {
            status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not prepare CENC KID map");
        }
    }
    if (status == FMD_OK && av_dict_get_string(keys, &cenc->keys, '=', ':') < 0) {
        status = fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not prepare CENC KID map");
    }
    av_dict_free(&keys);
    return status;
}

enum fmd_status fmd_prepare_cenc(const struct fmd_plan *plan, size_t index, struct fmd_cenc *cenc,
                                 struct fmd_error *error)
{
    const struct fmd_input *input = &plan->inputs[index];
    if (input->decryption_key != NULL) {
        cenc->key = input->decryption_key;
        return FMD_OK;
    }
    if (plan->content_key_count == 0) {
        return input->requires_decryption ?
            fmd_fail(error, FMD_INVALID_ARGUMENT, "Encrypted input has no content key") : FMD_OK;
    }

    const char *first_key = NULL;
    const char *key_without_kid = NULL;
    bool different_keys = false;
    for (size_t i = 0; i < plan->track_count; ++i) {
        const struct fmd_track *track = &plan->tracks[i];
        if (track->input_index != index) {
            continue;
        }
        const struct fmd_content_key *entry = resolve_key(plan, input, track);
        if (entry == NULL) {
            continue;
        }
        const char *key = entry->key;
        if (first_key == NULL) {
            first_key = key;
        } else {
            different_keys |= av_strcasecmp(first_key, key) != 0;
        }
        if (track->key_id == NULL && entry->key_id == NULL) {
            if (key_without_kid != NULL && av_strcasecmp(key_without_kid, key) != 0) {
                return fmd_fail(error, FMD_INVALID_ARGUMENT, "Differing keys in one input require distinct CENC KIDs");
            }
            key_without_kid = key;
        }
    }
    cenc->key = key_without_kid != NULL ? key_without_kid : first_key;
    return different_keys ? prepare_key_dictionary(plan, index, cenc, error) : FMD_OK;
}
