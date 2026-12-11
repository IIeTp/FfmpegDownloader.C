#include "fmd_internal.h"
#include "naming.h"
#include <limits.h>
#include <string.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avstring.h>
#include <libavutil/dict.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include "ffmpeg_api.h"

static int copy_dictionary(AVDictionary **destination, const struct fmd_header *fields, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        int result = av_dict_set(destination, fields[i].name, fields[i].value, 0);
        if (result < 0) {
            return result;
        }
    }
    return 0;
}

static int copy_visible_tags(AVDictionary **destination, const struct fmd_header *fields, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (av_match_name(fields[i].name, "title,creation_time,artist")) {
            int result = av_dict_set(destination, fields[i].name, fields[i].value, 0);
            if (result < 0) {
                return result;
            }
        }
    }
    return 0;
}

struct text_view {
    const char *data;
    size_t length;
};

static struct text_view trim_text(const char *text)
{
    struct text_view trimmed = {text, 0};
    if (text == NULL) {
        return trimmed;
    }
    const uint8_t *cursor = (const uint8_t *)text;
    const uint8_t *end = cursor + strlen(text);
    while (cursor < end) {
        const uint8_t *start = cursor;
        int32_t codepoint;
        int result = av_utf8_decode(&codepoint, &cursor, end, 0);
        if (result < 0) {
            cursor = start + 1;
        } else if (fmd_unicode_whitespace(codepoint)) {
            continue;
        }
        if (trimmed.length == 0) {
            trimmed.data = (const char *)start;
        }
        trimmed.length = (size_t)((const char *)cursor - trimmed.data);
    }
    return trimmed;
}

static const char *metadata_value(const struct fmd_header *fields, size_t count, const char *name)
{
    for (size_t i = count; i != 0; --i) {
        const struct fmd_header *field = &fields[i - 1];
        if (av_strcasecmp(field->name, name) == 0) {
            return field->value;
        }
    }
    return NULL;
}

static struct text_view track_title(const struct fmd_track *track)
{
    struct text_view title = trim_text(metadata_value(track->metadata, track->metadata_count, "label.api"));
    if (title.length == 0) {
        title = trim_text(metadata_value(track->metadata, track->metadata_count, "displayName"));
    }
    return title.length != 0 ? title : trim_text(track->title);
}

static int set_text(AVDictionary **metadata, const char *key, struct text_view text)
{
    if (text.length == 0) {
        return 0;
    }
    if (text.data[text.length] == '\0') {
        return av_dict_set(metadata, key, text.data, 0);
    }
    char *value = av_strndup(text.data, text.length);
    if (value == NULL) {
        return AVERROR(ENOMEM);
    }
    return av_dict_set(metadata, key, value, AV_DICT_DONT_STRDUP_VAL);
}

static bool metadata_boolean(const struct fmd_header *fields, size_t count, const char *name, bool *enabled)
{
    struct text_view value = trim_text(metadata_value(fields, count, name));
    if (value.length == 4 && av_strncasecmp(value.data, "true", 4) == 0) {
        *enabled = true;
        return true;
    }
    if (value.length == 5 && av_strncasecmp(value.data, "false", 5) == 0) {
        *enabled = false;
        return true;
    }
    return false;
}

static bool track_flag_enabled(const struct fmd_track *track, const char *name)
{
    bool enabled = false;
    if (!metadata_boolean(track->metadata, track->metadata_count, name, &enabled)) {
        (void)metadata_boolean(track->mux_metadata, track->mux_metadata_count, name, &enabled);
    }
    return enabled;
}

static int track_disposition(const struct fmd_track *track, int source_disposition)
{
    static const struct {
        uint32_t flag;
        int disposition;
        const char *name;
    } mappings[] = {
        {FMD_TRACK_DEFAULT, AV_DISPOSITION_DEFAULT, "default"},
        {FMD_TRACK_FORCED, AV_DISPOSITION_FORCED, "forced"},
        {FMD_TRACK_HEARING_IMPAIRED, AV_DISPOSITION_HEARING_IMPAIRED, "hearing_impaired"},
        {FMD_TRACK_AUDIO_DESCRIPTION, AV_DISPOSITION_VISUAL_IMPAIRED, "audio_description"},
        {FMD_TRACK_COMMENTARY, AV_DISPOSITION_COMMENT, "commentary"},
        {FMD_TRACK_ORIGINAL, AV_DISPOSITION_ORIGINAL, "original"},
        {FMD_TRACK_DUBBED, AV_DISPOSITION_DUB, NULL},
        {FMD_TRACK_TEXT_DESCRIPTIONS, AV_DISPOSITION_DESCRIPTIONS, NULL},
        {FMD_TRACK_CAPTIONS, AV_DISPOSITION_CAPTIONS, NULL},
        {FMD_TRACK_TIMED_METADATA, AV_DISPOSITION_METADATA, NULL}
    };
    int disposition = source_disposition;
    if ((track->flags & (FMD_TRACK_TEXT_DESCRIPTIONS | FMD_TRACK_CAPTIONS | FMD_TRACK_TIMED_METADATA)) != 0) {
        disposition &= ~(AV_DISPOSITION_DESCRIPTIONS | AV_DISPOSITION_CAPTIONS | AV_DISPOSITION_METADATA);
    }
    for (size_t i = 0; i < sizeof(mappings) / sizeof(*mappings); ++i) {
        uint32_t flag = mappings[i].flag;
        bool cleared = (track->clear_flags & flag) != 0;
        if ((flag != FMD_TRACK_DEFAULT && mappings[i].name != NULL) || cleared) {
            disposition &= ~mappings[i].disposition;
        }
        if (!cleared && ((track->flags & flag) != 0 ||
                         (mappings[i].name != NULL && track_flag_enabled(track, mappings[i].name)))) {
            disposition |= mappings[i].disposition;
        }
    }
    if ((track->flags & FMD_TRACK_DUBBED) != 0) {
        disposition &= ~AV_DISPOSITION_ORIGINAL;
    } else if ((disposition & AV_DISPOSITION_ORIGINAL) != 0) {
        disposition &= ~AV_DISPOSITION_DUB;
    }
    return disposition;
}

int fmd_configure_track_output(struct AVStream *output, const struct AVStream *source,
                                const struct fmd_plan *plan, size_t index, bool encrypted)
{
    const struct fmd_track *track = &plan->tracks[index];
    const AVDictionary *source_tags = source != NULL ? source->metadata : NULL;
    output->disposition = track_disposition(track, source != NULL ? source->disposition : 0);
    int result = av_dict_copy(&output->metadata, source_tags, 0);
    if (result >= 0) {
        result = av_dict_set(&output->metadata, "vendor_id", NULL, 0);
    }
    if (result >= 0) {
        struct text_view language = trim_text(track->language);
        if (language.length == 0 && av_dict_get(source_tags, "language", NULL, 0) == NULL) {
            language = (struct text_view){"und", 3};
        }
        result = set_text(&output->metadata, "language", language);
    }
    if (result >= 0) {
        struct text_view title = track_title(track);
        if (title.length != 0) {
            result = set_text(&output->metadata, "title", title);
        } else {
            char *generated = NULL;
            result = fmd_build_track_title(plan, index, output->disposition, encrypted, &generated);
            if (result >= 0 && generated != NULL && *generated != '\0') {
                result = av_dict_set(&output->metadata, "title", generated, AV_DICT_DONT_STRDUP_VAL);
            } else {
                av_free(generated);
            }
        }
    }
    if (result >= 0) {
        result = copy_visible_tags(&output->metadata, track->metadata, track->metadata_count);
    }
    if (result >= 0) {
        result = copy_dictionary(&output->metadata, track->tags, track->tag_count);
    }
    return result;
}

static const char *mov_flag(const char *value, const char *enable, const char *disable)
{
    if (value == NULL) {
        return "";
    }
    if (av_match_name(value, "1,true,y,yes,enable,enabled,on")) {
        return enable;
    }
    if (av_match_name(value, "0,false,n,no,disable,disabled,off")) {
        return disable;
    }
    return NULL;
}

int fmd_output_options(struct AVDictionary **options, const struct fmd_plan *plan)
{
    const char *faststart = NULL;
    const char *metadata_tags = NULL;
    for (size_t i = 0; i < plan->mux_option_count; ++i) {
        const struct fmd_header *field = &plan->mux_options[i];
        if (av_strcasecmp(field->name, "faststart") == 0) {
            faststart = field->value;
        } else if (av_strcasecmp(field->name, "use_metadata_tags") == 0) {
            metadata_tags = field->value;
        } else {
            int result = av_dict_set(options, field->name, field->value, 0);
            if (result < 0) {
                return result;
            }
        }
    }
    if (faststart == NULL && metadata_tags == NULL) {
        return 0;
    }

    // Both names are flag constants in FFmpeg, not standalone options.
    const char *faststart_flag = mov_flag(faststart, "+faststart", "-faststart");
    const char *metadata_flag = mov_flag(metadata_tags, "+use_metadata_tags", "-use_metadata_tags");
    if (faststart_flag == NULL || metadata_flag == NULL) {
        return AVERROR(EINVAL);
    }
    const AVDictionaryEntry *flags = av_dict_get(*options, "movflags", NULL, 0);
    char *combined = av_asprintf("%s%s%s", flags == NULL ? "" : flags->value, faststart_flag, metadata_flag);
    if (combined == NULL) {
        return AVERROR(ENOMEM);
    }
    int result = av_dict_set(options, "movflags", combined, 0);
    av_free(combined);
    return result;
}

enum fmd_status fmd_check_output_options(const struct fmd_plan *plan, struct fmd_error *error)
{
    if (plan->mux_option_count == 0) {
        return FMD_OK;
    }

    AVDictionary *options = NULL;
    AVFormatContext *format = NULL;
    int result = fmd_output_options(&options, plan);
    if (result >= 0) {
        const char *name = plan->container != NULL ? plan->container : "matroska";
        result = avformat_alloc_output_context2(&format, NULL, name, "output");
    }
    if (result >= 0) {
        result = av_opt_set_dict(format, &options);
    }
    if (result >= 0 && format->priv_data != NULL) {
        result = av_opt_set_dict2(format->priv_data, &options, AV_OPT_SEARCH_CHILDREN);
    }
    if (result >= 0 && av_dict_count(options) != 0) {
        result = AVERROR_OPTION_NOT_FOUND;
    }
    avformat_free_context(format);
    av_dict_free(&options);
    if (result == AVERROR(ENOMEM)) {
        return fmd_fail(error, FMD_OUT_OF_MEMORY, "Could not check FFmpeg output options");
    }
    return result >= 0 ? FMD_OK :
        fmd_fail(error, FMD_INVALID_ARGUMENT, "Invalid option for the selected FFmpeg output muxer");
}

static int add_chapters(AVFormatContext *format, const struct fmd_plan *plan)
{
    if (plan->chapter_count == 0) {
        return 0;
    }
    format->chapters = av_calloc(plan->chapter_count, sizeof(*format->chapters));
    if (format->chapters == NULL) {
        return AVERROR(ENOMEM);
    }
    bool explicit_uids = false;
    for (size_t i = 0; i < plan->chapter_count; ++i) {
        if (plan->chapters[i].uid != 0) {
            explicit_uids = true;
            break;
        }
    }
    for (size_t i = 0; i < plan->chapter_count; ++i) {
        const struct fmd_chapter *descriptor = &plan->chapters[i];
        AVChapter *chapter = av_mallocz(sizeof(*chapter));
        if (chapter == NULL) {
            return AVERROR(ENOMEM);
        }
        format->chapters[format->nb_chapters++] = chapter;
        /* A zero native ID asks FFmpeg to regenerate every UID. Keep that fast path
         * for wholly implicit plans and number the implicit chapters in mixed plans. */
        chapter->id = descriptor->uid != 0 ? descriptor->uid : (int64_t)(i + explicit_uids);
        chapter->time_base = AV_TIME_BASE_Q;
        chapter->start = descriptor->start_us;
        chapter->end = descriptor->end_us < 0 ? descriptor->start_us : descriptor->end_us;
        int result = copy_dictionary(&chapter->metadata, descriptor->tags, descriptor->tag_count);
        if (result >= 0) {
            result = av_dict_set(&chapter->metadata, "title", descriptor->title, 0);
        }
        if (result < 0) {
            return result;
        }
    }
    return 0;
}

static int take_attachment(AVFormatContext *format, const char *filename, const char *mime_type,
                           const char *description, uint8_t *data, int length, enum AVCodecID codec)
{
    AVStream *stream = avformat_new_stream(format, NULL);
    if (stream == NULL) {
        av_free(data);
        return AVERROR(ENOMEM);
    }
    stream->codecpar->codec_type = AVMEDIA_TYPE_ATTACHMENT;
    stream->codecpar->codec_id = codec;
    stream->codecpar->extradata = data;
    stream->codecpar->extradata_size = length;
    if (codec != AV_CODEC_ID_NONE) {
        stream->disposition = AV_DISPOSITION_ATTACHED_PIC;
    }
    int result = av_dict_set(&stream->metadata, "filename", filename, 0);
    if (result >= 0) {
        result = av_dict_set(&stream->metadata, "mimetype", mime_type, 0);
    }
    if (result >= 0 && description != NULL && *description != '\0') {
        result = av_dict_set(&stream->metadata, "title", description, 0);
    }
    return result;
}

static const char *attachment_filename(const struct fmd_attachment *attachment)
{
    return attachment->filename != NULL || attachment->path == NULL ?
        attachment->filename : av_basename(attachment->path);
}

static size_t media_type_name_length(const char *name)
{
    static const char alnum[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    if (*name == '\0' || strchr(alnum, *name) == NULL) {
        return 0;
    }
    size_t length = strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$&-^_.+");
    return length <= 127 ? length : 0;
}

static bool attachment_utf8(const char *text)
{
    const uint8_t *cursor = (const uint8_t *)text;
    const uint8_t *end = cursor + strlen(text);
    while (cursor < end) {
        int32_t codepoint;
        if (av_utf8_decode(&codepoint, &cursor, end, 0) < 0) {
            return false;
        }
    }
    return true;
}

bool fmd_valid_attachment(const struct fmd_attachment *attachment)
{
    const char *filename = attachment_filename(attachment);
    const char *mime_type = attachment->mime_type;
    if (filename == NULL || trim_text(filename).length == 0 || strpbrk(filename, "/\\:") != NULL ||
        strcmp(filename, ".") == 0 || strcmp(filename, "..") == 0 || mime_type == NULL ||
        !attachment_utf8(filename) || (attachment->description != NULL && !attachment_utf8(attachment->description))) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)filename; *p != 0; ++p) {
        if (*p < 32 || *p == 127) {
            return false;
        }
    }
    size_t type = media_type_name_length(mime_type);
    if (type == 0 || mime_type[type] != '/') {
        return false;
    }
    const char *subtype = mime_type + type + 1;
    size_t subtype_length = media_type_name_length(subtype);
    if (subtype_length == 0 || subtype[subtype_length] != '\0') {
        return false;
    }
    if (attachment->path != NULL) {
        return *attachment->path != '\0' && attachment_utf8(attachment->path) &&
            attachment->data == NULL && attachment->size == 0;
    }
    return attachment->data != NULL && attachment->size != 0 && attachment->size <= INT_MAX;
}

static enum AVCodecID art_codec(const void *data, size_t length)
{
    if (length >= 2 && memcmp(data, "\xff\xd8", 2) == 0) {
        return AV_CODEC_ID_MJPEG;
    }
    return length >= 4 && memcmp(data, "\x89PNG", 4) == 0 ? AV_CODEC_ID_PNG : AV_CODEC_ID_NONE;
}

bool fmd_valid_cover_art(const struct fmd_cover_art *art)
{
    if (art->path != NULL) {
        return trim_text(art->path).length != 0 && art->data == NULL && art->size == 0;
    }
    return trim_text(art->filename).length != 0 && art->data != NULL && art->size <= INT_MAX &&
        art_codec(art->data, art->size) != AV_CODEC_ID_NONE;
}

static int load_attachment_file(const char *path, uint8_t **data, enum AVCodecID *image_codec)
{
    /* A caller's path always names a local file. */
    char *url = av_asprintf("file:%s", path);
    if (url == NULL) {
        return AVERROR(ENOMEM);
    }
    AVIOContext *input = NULL;
    int result = avio_open2(&input, url, AVIO_FLAG_READ, NULL, NULL);
    av_free(url);
    if (result < 0) {
        return result;
    }
    int64_t size = avio_size(input);
    uint8_t magic[4];
    int prefix_size = 0;
    if (size <= 0 || size > INT_MAX) {
        result = AVERROR_INVALIDDATA;
    } else if (image_codec != NULL) {
        prefix_size = size < (int64_t)sizeof(magic) ? (int)size : (int)sizeof(magic);
        if (avio_read(input, magic, prefix_size) != prefix_size ||
            (*image_codec = art_codec(magic, (size_t)prefix_size)) == AV_CODEC_ID_NONE) {
            result = AVERROR_INVALIDDATA;
        }
    }
    if (result >= 0) {
        *data = av_mallocz((size_t)size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (*data == NULL) {
            result = AVERROR(ENOMEM);
        } else {
            if (prefix_size != 0) {
                memcpy(*data, magic, (size_t)prefix_size);
            }
            int remaining = (int)size - prefix_size;
            result = remaining == 0 || avio_read(input, *data + prefix_size, remaining) == remaining ?
                (int)size : AVERROR(EIO);
        }
    }
    int closed = avio_closep(&input);
    return result < 0 || closed >= 0 ? result : closed;
}

static int add_attachment(AVFormatContext *format, const struct fmd_attachment *attachment)
{
    uint8_t *data = NULL;
    int length;
    if (attachment->path != NULL) {
        length = load_attachment_file(attachment->path, &data, NULL);
        if (length < 0) {
            av_free(data);
            return length;
        }
    } else {
        data = av_mallocz(attachment->size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (data == NULL) {
            return AVERROR(ENOMEM);
        }
        memcpy(data, attachment->data, attachment->size);
        length = (int)attachment->size;
    }
    return take_attachment(format, attachment_filename(attachment), attachment->mime_type,
                           attachment->description, data, length, AV_CODEC_ID_NONE);
}

static int add_cover_art(AVFormatContext *format, const struct fmd_cover_art *art)
{
    const char *filename = art->filename;
    enum AVCodecID codec;
    uint8_t *data = NULL;
    int length;
    if (art->path != NULL) {
        if (trim_text(filename).length == 0) {
            filename = av_basename(art->path);
        }
        length = load_attachment_file(art->path, &data, &codec);
        if (length < 0) {
            av_free(data);
            if (length == AVERROR(ENOMEM)) {
                return length;
            }
            av_log(format, AV_LOG_WARNING, "Skipping unreadable or unsupported cover art file.\n");
            return 0;
        }
    } else {
        data = av_mallocz(art->size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (data == NULL) {
            return AVERROR(ENOMEM);
        }
        memcpy(data, art->data, art->size);
        length = (int)art->size;
        codec = art_codec(data, art->size);
    }
    const char *mime_type = codec == AV_CODEC_ID_PNG ? "image/png" : "image/jpeg";
    return take_attachment(format, filename, mime_type, NULL, data, length, codec);
}

int fmd_configure_output(struct AVFormatContext *format, const struct fmd_plan *plan)
{
    const char *title = plan->title;
    if (trim_text(title).length == 0 && plan->output_naming != NULL) {
        title = plan->output_naming->media_title;
    }
    int result = trim_text(title).length == 0 ? 0 : av_dict_set(&format->metadata, "title", title, 0);
    if (result >= 0) {
        result = copy_visible_tags(&format->metadata, plan->metadata, plan->metadata_count);
    }
    if (result >= 0) {
        result = copy_dictionary(&format->metadata, plan->tags, plan->tag_count);
    }
    if (result >= 0) {
        result = add_chapters(format, plan);
    }
    for (size_t i = 0; result >= 0 && i < plan->attachment_count; ++i) {
        result = add_attachment(format, &plan->attachments[i]);
    }
    if (plan->cover_art_count != 0 && strcmp(format->oformat->name, "webm") == 0) {
        av_log(format, AV_LOG_WARNING, "Skipping cover art because WebM does not support attachments.\n");
    } else {
        for (size_t i = 0; result >= 0 && i < plan->cover_art_count; ++i) {
            result = add_cover_art(format, &plan->cover_arts[i]);
        }
    }
    return result;
}
