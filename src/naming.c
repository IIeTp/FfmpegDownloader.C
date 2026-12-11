#include "fmd_internal.h"
#include "naming.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavformat/avformat.h>
#include <libavutil/avstring.h>
#include <libavutil/bprint.h>
#include <libavutil/mem.h>
#include <libavutil/random_seed.h>
#include "ffmpeg_api.h"

struct text {
    const char *begin;
    const char *end;
};

struct unicode_mapping {
    uint32_t first;
    uint32_t last;
    uint32_t target;
    uint8_t input_step;
    int8_t output_step;
};

struct unicode_word {
    uint32_t first;
    uint32_t last;
    uint8_t step;
};

struct unicode_expansion {
    uint32_t codepoint;
    uint32_t result[3];
};

#include "naming_unicode_data.h"

#define ARRAY_COUNT(values) (sizeof(values) / sizeof(*(values)))

static uint32_t unicode_map(uint32_t codepoint, const struct unicode_mapping *ranges, size_t count)
{
    size_t first = 0;
    while (first < count) {
        size_t mid = first + (count - first) / 2;
        const struct unicode_mapping *range = &ranges[mid];
        if (codepoint < range->first) {
            count = mid;
        } else if (codepoint > range->last) {
            first = mid + 1;
        } else {
            uint32_t offset = codepoint - range->first;
            if (offset % range->input_step == 0) {
                return (uint32_t)(range->target + (int64_t)(offset / range->input_step) * range->output_step);
            }
            break;
        }
    }
    return codepoint;
}

static uint32_t next_upper(const uint8_t **cursor, const uint8_t *end)
{
    const uint8_t *start = *cursor;
    if (*start < 0x80) {
        *cursor = start + 1;
        return (uint32_t)av_toupper(*start);
    }
    uint32_t codepoint;
    size_t length = fmd_read_utf8(start, end, &codepoint);
    if (length == 0) {
        *cursor = start + 1;
        return UINT32_C(0x110000) + *start;
    }
    *cursor = start + length;
    return unicode_map(codepoint, upper_ranges, ARRAY_COUNT(upper_ranges));
}

bool fmd_utf8_case_equal(const char *left, const char *right)
{
    if (left == right) { return true; }
    if (left == NULL || right == NULL) { return false; }
    const uint8_t *a = (const uint8_t *)left;
    const uint8_t *b = (const uint8_t *)right;
    const uint8_t *a_end = a + strlen(left);
    const uint8_t *b_end = b + strlen(right);
    while (a < a_end && b < b_end) {
        if (next_upper(&a, a_end) != next_upper(&b, b_end)) {
            return false;
        }
    }
    return a == a_end && b == b_end;
}

static const char *find_case(const char *value, const char *search, const char **end)
{
    const uint8_t *haystack = (const uint8_t *)value;
    const uint8_t *needle = (const uint8_t *)search;
    const uint8_t *haystack_end = haystack + strlen(value);
    const uint8_t *needle_end = needle + strlen(search);
    do {
        const uint8_t *at = haystack;
        const uint8_t *pattern = needle;
        while (at < haystack_end && pattern < needle_end) {
            uint32_t actual = next_upper(&at, haystack_end);
            uint32_t wanted = next_upper(&pattern, needle_end);
            if (actual != wanted) {
                pattern = needle;
                break;
            }
        }
        if (pattern == needle_end) {
            if (end != NULL) { *end = (const char *)at; }
            return (const char *)haystack;
        }
        if (haystack == haystack_end) { break; }
        (void)next_upper(&haystack, haystack_end);
    } while (true);
    return NULL;
}

static bool unicode_word(uint32_t codepoint)
{
    size_t first = 0;
    size_t count = ARRAY_COUNT(word_ranges);
    while (first < count) {
        size_t mid = first + (count - first) / 2;
        const struct unicode_word *range = &word_ranges[mid];
        if (codepoint < range->first) {
            count = mid;
        } else if (codepoint > range->last) {
            first = mid + 1;
        } else {
            return (codepoint - range->first) % range->step == 0;
        }
    }
    return false;
}

static void put_unicode(AVBPrint *out, uint32_t ch)
{
    if (ch < 0x80) {
        av_bprint_chars(out, (char)ch, 1);
        return;
    }
    char bytes[4];
    unsigned int length = ch < 0x800 ? 2 : ch < 0x10000 ? 3 : 4;
    for (unsigned int i = length - 1; i > 0; --i) {
        bytes[i] = (char)(0x80 | (ch & 0x3f));
        ch >>= 6;
    }
    static const unsigned int prefixes[] = {0, 0, 0xc0, 0xe0, 0xf0};
    bytes[0] = (char)(prefixes[length] | ch);
    av_bprint_append_data(out, bytes, length);
}

static void put_plain_unicode(AVBPrint *out, uint32_t ch)
{
    for (size_t i = 0; i < ARRAY_COUNT(plain_expansions); ++i) {
        if (plain_expansions[i].codepoint == ch) {
            for (size_t j = 0; j < ARRAY_COUNT(plain_expansions[i].result); ++j) {
                if (plain_expansions[i].result[j] != 0) {
                    put_unicode(out, plain_expansions[i].result[j]);
                }
            }
            return;
        }
    }
    uint32_t plain = unicode_map(ch, plain_ranges, ARRAY_COUNT(plain_ranges));
    if (plain != 0) {
        put_unicode(out, plain);
    }
}

static bool unicode_contains(const char *text, int32_t codepoint)
{
    const uint8_t *cursor = (const uint8_t *)text;
    const uint8_t *end = cursor + strlen(text);
    while (cursor < end) {
        const uint8_t *start = cursor;
        int32_t candidate;
        if (av_utf8_decode(&candidate, &cursor, end, 0) < 0) {
            cursor = start + 1;
        } else if (candidate == codepoint) {
            return true;
        }
    }
    return false;
}

static struct text text_of(const char *str)
{
    str = str == NULL ? "" : str;
    return (struct text){str, str + strlen(str)};
}

static bool empty(struct text text)
{
    return text.begin == text.end;
}

static struct text trim(struct text text, const char *chars, bool start, bool end)
{
    const uint8_t *cursor = (const uint8_t *)text.begin;
    struct text result = {text.end, text.end};
    while (cursor < (const uint8_t *)text.end) {
        const uint8_t *first = cursor;
        int32_t codepoint = 0;
        bool valid = av_utf8_decode(&codepoint, &cursor, (const uint8_t *)text.end, 0) >= 0;
        if (!valid) {
            cursor = first + 1;
        }
        bool blank = valid && (chars[0] == '\0' ? fmd_unicode_whitespace(codepoint) : unicode_contains(chars, codepoint));
        if (blank) {
            continue;
        }
        if (empty(result)) {
            result.begin = (const char *)first;
        }
        result.end = (const char *)cursor;
    }
    if (empty(result) && start != end) {
        return start ? (struct text){text.end, text.end} : (struct text){text.begin, text.begin};
    }
    if (!start) {
        result.begin = text.begin;
    }
    if (!end) {
        result.end = text.end;
    }
    if (result.begin > result.end) {
        result.begin = result.end;
    }
    return result;
}

static struct text trimmed(const char *text)
{
    return trim(text_of(text), "", true, true);
}

static char *copy(struct text text)
{
    return av_strndup(text.begin, (size_t)(text.end - text.begin));
}

static void append(AVBPrint *out, struct text text)
{
    size_t length = (size_t)(text.end - text.begin);
    if (length <= UINT_MAX) {
        av_bprint_append_data(out, text.begin, (unsigned int)length);
    } else {
        out->len = UINT_MAX;
    }
}

static char *finish(AVBPrint *out)
{
    char *result = NULL;
    if (!av_bprint_is_complete(out)) {
        (void)av_bprint_finalize(out, NULL);
        return NULL;
    }
    return av_bprint_finalize(out, &result) >= 0 ? result : NULL;
}

static const char *field(const AVDictionary *fields, const char *name)
{
    const AVDictionaryEntry *entry = av_dict_get(fields, name, NULL, 0);
    return entry == NULL ? NULL : entry->value;
}

static const char *metadata_value(const struct fmd_header *headers, size_t count, const char *key)
{
    for (size_t i = count; i > 0; --i) {
        if (av_strcasecmp(headers[i - 1].name, key) == 0) {
            return headers[i - 1].value;
        }
    }
    return NULL;
}

struct scan {
    size_t braces;
    size_t parens;
    char quote;
};

static bool escaped(const char *at, const char *begin)
{
    return at > begin && at[-1] == '\\';
}

/* Find a separator outside quotes, transform arguments and nested branches. */
static const char *outside(struct text text, const char *separators)
{
    struct scan state = {0};
    for (const char *at = text.begin; at < text.end; ++at) {
        const char ch = *at;
        if (state.quote != 0) {
            if (ch == state.quote && !escaped(at, text.begin)) {
                state.quote = 0;
            }
            continue;
        }
        if (state.braces == 0 && state.parens == 0 && strchr(separators, ch) != NULL) {
            return at;
        }
        switch (ch) {
        case '"': case '\'':
            if (!escaped(at, text.begin)) { state.quote = ch; }
            break;
        case '{': ++state.braces; break;
        case '}': if (state.braces != 0) { --state.braces; } break;
        case '(': ++state.parens; break;
        case ')': if (state.parens != 0) { --state.parens; } break;
        default: break;
        }
    }
    return text.end;
}

static struct text unquote(struct text text)
{
    text = trim(text, "", true, true);
    if (text.end - text.begin >= 2 && (*text.begin == '"' || *text.begin == '\'') &&
        *text.begin == text.end[-1]) {
        ++text.begin;
        --text.end;
    }
    return text;
}

static char *unescape_branch(struct text text)
{
    char *branch = copy(unquote(text));
    if (branch == NULL) {
        return NULL;
    }
    char *out = branch;
    for (const char *in = branch; *in != '\0'; ++in) {
        if (*in == '\\' && in[1] != '\0' && strchr("'\"\\", in[1]) != NULL) {
            ++in;
        }
        *out++ = *in;
    }
    *out = '\0';
    return branch;
}

struct label_map {
    const char *input;
    const char *output;
};

static const struct label_map video_ranges[] = {
    {"dolby vision", "DV"}, {"dolbyvision", "DV"}, {"dv", "DV"}, {"hdr10+", "HDR10+"},
    {"hdr10plus", "HDR10+"}, {"hdr10", "HDR10"}, {"hdr", "HDR10"}, {"hlg", "HLG"}, {NULL, NULL}
};

static const struct label_map resolutions[] = {
    {"3840x2160", "2160p"}, {"4k", "2160p"}, {"uhd", "2160p"},
    {"1920x1080", "1080p"}, {"fullhd", "1080p"}, {"fhd", "1080p"},
    {"1280x720", "720p"}, {"hd", "720p"}, {"720x480", "480p"}, {"sd", "480p"}, {NULL, NULL}
};

static const struct label_map codecs[] = {
    {"h.264", "x264"}, {"avc", "x264"}, {"h264", "x264"}, {"h.265", "x265"}, {"hevc", "x265"},
    {"h265", "x265"}, {"av1", "AV1"}, {"aac", "AAC"}, {"ac3", "AC3"}, {"eac3", "EAC3"},
    {"e-ac-3", "EAC3"}, {"dts", "DTS"}, {"dts-hd", "DTS-HD"}, {"dts:x", "DTS-X"},
    {"truehd", "TrueHD"}, {"dolby truehd", "TrueHD"}, {"atmos", "Atmos"}, {"dolby atmos", "Atmos"},
    {"flac", "FLAC"}, {"pcm", "PCM"}, {"lpcm", "LPCM"}, {NULL, NULL}
};

static const struct label_map channel_layouts[] = {
    {"1", "Mono"}, {"2", "Stereo"}, {"6", "5.1"}, {"8", "7.1"}, {"1.0", "Mono"},
    {"2.0", "Stereo"}, {NULL, NULL}
};

static const char *mapped(const struct label_map *map, const char *str)
{
    for (; map->input != NULL; ++map) {
        if (av_strcasecmp(map->input, str) == 0) {
            return map->output;
        }
    }
    return str;
}

static const char *const common_languages[][3] = {
    {"russian", "ru", "rus"}, {"english", "en", "eng"}, {"french", "fr", "fra"},
    {"german", "de", "deu"}, {"spanish", "es", "spa"}, {"italian", "it", "ita"},
    {"japanese", "ja", "jpn"}, {"korean", "ko", "kor"}, {"chinese", "zh", "zho"}
};

/* Primary neutral CultureInfo names and their ISO 639-2/T equivalents. */
static const char neutral_language_codes[] =
    "aaaarafafrakakaamamhararaasasmazazebabakbebelbgbulbmbambnbenbobod"
    "brbrebsboscacatcechecocoscscescuchucvchvcycymdadandedeudvdivdzdzo"
    "eeeweelellenengeoepoesspaetesteueusfafasfffulfifinfofaofrfrafyfry"
    "gaglegdglaglglggngrngugujgvglvhahauhehebhihinhrhrvhuhunhyhyeiaina"
    "idindigiboiiiiiisislititaiuikujajpnjvjavkakatkikikkkkazklkalkmkhm"
    "knkankokorkrkaukskaskwcorkykirlalatlbltzlgluglnlinlolaoltlitlulub"
    "lvlavmgmlgmimrimkmkdmlmalmnmonmrmarmsmsamtmltmymyanbnobndndenenep"
    "nlnldnnnnononornrnblocociomormororiososspapanplpolpspusptporquque"
    "rmrohrnrunroronrurusrwkinsasanscsrdsdsndsesmesgsagsisinskslkslslv"
    "snsnasosomsqsqisrsrpsssswstsotsusunsvsweswswatatamteteltgtgkththa"
    "titirtktuktntsntotontrturtstsotttatuguigukukrururduzuzbvevenvivie"
    "vovolwowolxhxhoyiyidyoyorzhzhozuzul";

static const char *neutral_iso3(const char *code)
{
    if (strlen(code) < 2 || (code[2] != '\0' && code[2] != '-' && code[2] != '_')) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(neutral_language_codes) - 1; i += 5) {
        if (strncmp(neutral_language_codes + i, code, 2) == 0) {
            return neutral_language_codes + i + 2;
        }
    }
    return NULL;
}

static char *language_code(const char *str, bool short_code)
{
    char *lower = copy(trimmed(str));
    if (lower == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(common_languages) / sizeof(*common_languages); ++i) {
        if (av_strcasecmp(common_languages[i][0], lower) == 0) {
            av_free(lower);
            return av_strdup(common_languages[i][short_code ? 1 : 2]);
        }
    }
    for (char *p = lower; *p != '\0'; ++p) {
        *p = (char)av_tolower((unsigned char)*p);
    }
    const char *iso3 = short_code ? NULL : neutral_iso3(lower);
    if (iso3 != NULL) {
        av_free(lower);
        return av_strndup(iso3, 3);
    }
    size_t limit = short_code ? 2 : 3;
    const uint8_t *cursor = (const uint8_t *)lower;
    const uint8_t *end = cursor + strlen(lower);
    for (size_t i = 0; i < limit && cursor < end; ++i) {
        const uint8_t *start = cursor;
        int32_t ch;
        if (av_utf8_decode(&ch, &cursor, end, 0) < 0) {
            cursor = start + 1;
        }
    }
    *(char *)cursor = '\0';
    return lower;
}

static char *replace_text(const char *value, const char *search, const char *replacement, bool ignore_case)
{
    if (*search == '\0') {
        return av_strdup(value);
    }
    AVBPrint out;
    av_bprint_init(&out, 0, AV_BPRINT_SIZE_UNLIMITED);
    size_t search_length = strlen(search);
    while (true) {
        const char *end = NULL;
        const char *next = ignore_case ? find_case(value, search, &end) : strstr(value, search);
        if (next == NULL) { break; }
        append(&out, (struct text){value, next});
        append(&out, text_of(replacement));
        value = ignore_case ? end : next + search_length;
    }
    append(&out, text_of(value));
    return finish(&out);
}

static int parse_int(const char *value, int fallback)
{
    if (value == NULL || *value == '\0') {
        return fallback;
    }
    char *end;
    errno = 0;
    intmax_t result = strtoimax(value, &end, 10);
    return errno != 0 || *end != '\0' || result < INT_MIN || result > INT_MAX ? fallback : (int)result;
}

static size_t unicode_length(struct text value, size_t units, const char **end)
{
    const uint8_t *cursor = (const uint8_t *)value.begin;
    size_t length = 0;
    while (cursor < (const uint8_t *)value.end && length < units) {
        const uint8_t *start = cursor;
        int32_t ch = 0;
        if (av_utf8_decode(&ch, &cursor, (const uint8_t *)value.end, 0) < 0) {
            cursor = start + 1;
        }
        length += ch > 0xffff ? 2u : 1u;
    }
    if (end != NULL) {
        *end = (const char *)cursor;
    }
    return length;
}

static size_t slice_index(int64_t index, size_t length)
{
    if (index >= 0) {
        return (uint64_t)index >= length ? length : (size_t)index;
    }
    return (uint64_t)(-index) >= length ? 0 : length - (size_t)(-index);
}

static char *slice_text(const char *value, int64_t first, int64_t last)
{
    struct text source = text_of(value);
    size_t length = unicode_length(source, SIZE_MAX, NULL);
    size_t begin_index = slice_index(first, length);
    size_t end_index = slice_index(last, length);
    if (end_index < begin_index) {
        return av_strdup("");
    }
    struct text slice;
    (void)unicode_length(source, begin_index, &slice.begin);
    (void)unicode_length(source, end_index, &slice.end);
    return copy(slice);
}

static char *pad_text(const char *value, int total, const char *fill, bool right)
{
    struct text source = text_of(value);
    size_t length = unicode_length(source, SIZE_MAX, NULL);
    if (total <= 0 || (size_t)total <= length) {
        return av_strdup(value);
    }
    struct text padding = text_of(*fill != '\0' ? fill : (right ? " " : "0"));
    size_t fill_units = unicode_length(padding, SIZE_MAX, NULL);
    size_t needed = (size_t)total - length;
    AVBPrint out;
    av_bprint_init(&out, 0, AV_BPRINT_SIZE_UNLIMITED);
    if (right) { append(&out, source); }
    while (needed >= fill_units && av_bprint_is_complete(&out)) {
        append(&out, padding);
        needed -= fill_units;
    }
    struct text tail = padding;
    (void)unicode_length(padding, needed, &tail.end);
    append(&out, tail);
    if (!right) { append(&out, source); }
    return finish(&out);
}

enum text_filter {
    FILTER_CLEAN, FILTER_ALPHANUM, FILTER_SPACES, FILTER_SEPARATORS, FILTER_ASCII,
    FILTER_UPPER, FILTER_LOWER, FILTER_CAPITALIZE, FILTER_TITLE, FILTER_FILENAME, FILTER_SLUG,
    FILTER_FOLDER
};

static bool ascii_alnum(int32_t ch)
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
}

static char *filter_text(const char *value, enum text_filter filter, char separator)
{
    AVBPrint out;
    av_bprint_init(&out, 0, AV_BPRINT_SIZE_UNLIMITED);
    struct text text = text_of(value);
    const uint8_t *cursor = (const uint8_t *)text.begin;
    bool previous_separator = false;
    bool in_word = false;
    while (cursor < (const uint8_t *)text.end && av_bprint_is_complete(&out)) {
        const uint8_t *start = cursor;
        int32_t ch = 0;
        bool valid = av_utf8_decode(&ch, &cursor, (const uint8_t *)text.end, 0) >= 0;
        if (!valid) {
            cursor = start + 1;
        }
        bool blank = valid && fmd_unicode_whitespace(ch);
        bool word = valid && unicode_word((uint32_t)ch);
        bool invalid_file = !valid || ch < 32 || (ch >= 127 && ch <= 159) ||
            (ch < 128 && strchr("<>:\"/\\|?*", ch) != NULL);
        bool separate = false;
        switch (filter) {
        case FILTER_CLEAN:
            if (ch < 128 && strchr("<>:\"/\\|?*", ch) != NULL) { continue; }
            break;
        case FILTER_ALPHANUM:
            if (!ascii_alnum(ch) && !blank) { continue; }
            break;
        case FILTER_SPACES: separate = blank; break;
        case FILTER_SEPARATORS: separate = ch == '.' || ch == '_' || ch == '-'; break;
        case FILTER_FILENAME: separate = invalid_file || ch == '_'; break;
        case FILTER_SLUG: separate = !word || blank; break;
        case FILTER_FOLDER: separate = invalid_file || ch == '.'; break;
        case FILTER_ASCII:
            if (valid) {
                put_plain_unicode(&out, (uint32_t)ch);
                continue;
            }
            break;
        default: break;
        }
        if (separate) {
            if (!previous_separator) { av_bprint_chars(&out, separator, 1); }
        } else {
            bool lower = filter == FILTER_LOWER || filter == FILTER_SLUG ||
                (filter == FILTER_CAPITALIZE && start != (const uint8_t *)text.begin) ||
                (filter == FILTER_TITLE && in_word);
            bool upper = filter == FILTER_UPPER || (filter == FILTER_CAPITALIZE && !lower) ||
                (filter == FILTER_TITLE && !in_word && word);
            if (valid && (lower || upper)) {
                uint32_t cased = upper ? unicode_map((uint32_t)ch, upper_ranges, ARRAY_COUNT(upper_ranges)) :
                    unicode_map((uint32_t)ch, lower_ranges, ARRAY_COUNT(lower_ranges));
                put_unicode(&out, cased);
            } else {
                append(&out, (struct text){(const char *)start, (const char *)cursor});
            }
        }
        previous_separator = separate;
        in_word = !blank && (in_word || word);
    }
    char *filtered = finish(&out);
    if (filtered != NULL && (filter == FILTER_CLEAN || filter == FILTER_FILENAME ||
                             filter == FILTER_SLUG || filter == FILTER_FOLDER)) {
        const char separators[] = {separator, '\0'};
        struct text trimmed_value = filter == FILTER_CLEAN ? trimmed(filtered) :
            trim(text_of(filtered), filter == FILTER_FOLDER ? " ." : separators, true, true);
        size_t length = (size_t)(trimmed_value.end - trimmed_value.begin);
        memmove(filtered, trimmed_value.begin, length);
        filtered[length] = '\0';
    }
    return filtered;
}

static char *apply_transform(const char *value, const char *name, struct text arguments)
{
    const char *arg_end = outside(arguments, ",");
    const char *next = arg_end < arguments.end ? arg_end + 1 : arg_end;
    struct text remaining = {next, arguments.end};
    const char *second_end = outside(remaining, ",");
    char *first = copy(unquote((struct text){arguments.begin, arg_end}));
    char *second = copy(unquote((struct text){remaining.begin, second_end}));
    char *result = NULL;
    if (first == NULL || second == NULL) {
        goto done;
    }

    static const struct {
        const char *name;
        enum text_filter filter;
        char separator;
    } filters[] = {
        {"upper", FILTER_UPPER, 0}, {"lower", FILTER_LOWER, 0}, {"capitalize", FILTER_CAPITALIZE, 0},
        {"titleCase", FILTER_TITLE, 0}, {"clean", FILTER_CLEAN, 0}, {"ascii", FILTER_ASCII, 0},
        {"alphanumeric", FILTER_ALPHANUM, 0}, {"dots", FILTER_SPACES, '.'},
        {"underscores", FILTER_SPACES, '_'}, {"dashes", FILTER_SPACES, '-'}, {"spaces", FILTER_SEPARATORS, ' '}
    };
    for (size_t i = 0; i < sizeof(filters) / sizeof(*filters); ++i) {
        if (av_strcasecmp(name, filters[i].name) == 0) {
            result = filter_text(value, filters[i].filter, filters[i].separator);
            goto done;
        }
    }

    if (av_match_name(name, "replace,replaceAll")) {
        result = replace_text(value, first, second, true);
    } else if (av_match_name(name, "remove,coalesce")) {
        result = av_strdup(value);
        while (result != NULL && !empty(arguments)) {
            arg_end = outside(arguments, ",");
            char *part = copy(unquote((struct text){arguments.begin, arg_end}));
            if (part == NULL) {
                av_freep(&result);
                break;
            }
            if (av_strcasecmp(name, "remove") == 0) {
                char *replaced = replace_text(result, part, "", false);
                av_free(result);
                result = replaced;
            } else if (*result == '\0' && *part != '\0') {
                av_free(result);
                result = part;
                break;
            }
            av_free(part);
            arguments.begin = arg_end == arguments.end ? arg_end : arg_end + 1;
        }
    } else if (av_match_name(name, "trim,trimStart,trimEnd")) {
        result = copy(trim(text_of(value), first, av_strcasecmp(name, "trimEnd") != 0,
                           av_strcasecmp(name, "trimStart") != 0));
    } else if (av_match_name(name, "pad,padEnd")) {
        int length = parse_int(first, 2);
        result = pad_text(value, length == 0 ? 2 : length, second, av_strcasecmp(name, "padEnd") == 0);
    } else if (av_match_name(name, "slice,substring,first,last")) {
        int64_t start = parse_int(first, 0);
        int64_t end = parse_int(second, INT_MAX);
        if (av_strcasecmp(name, "substring") == 0) {
            start = start < 0 ? 0 : start;
            end = end < 0 ? start : start + end;
        } else if (av_strcasecmp(name, "first") == 0) {
            start = 0;
            end = parse_int(first, 1);
            end = end < 0 ? 0 : end;
        } else if (av_strcasecmp(name, "last") == 0) {
            start = parse_int(first, 1);
            start = start <= 0 ? INT64_MAX : -start;
        }
        result = slice_text(value, start, end);
    } else if (av_strcasecmp(name, "default") == 0) {
        result = av_strdup(*value == '\0' ? first : value);
    } else if (av_match_name(name, "lang2,lang3")) {
        result = language_code(value, av_strcasecmp(name, "lang2") == 0);
    } else {
        const struct label_map *map = av_strcasecmp(name, "channelLayout") == 0 ? channel_layouts :
            av_strcasecmp(name, "resolution") == 0 ? resolutions :
            av_strcasecmp(name, "hdrFormat") == 0 ? video_ranges :
            av_match_name(name, "codec,codecShort") ? codecs : NULL;
        result = av_strdup(map == NULL ? value : mapped(map, value));
    }
done:
    av_free(first);
    av_free(second);
    return result;
}

static const char *aliased_field(const AVDictionary *fields, const char *name)
{
    static const char *const aliases[][4] = {
        {"title", "media.titlePlain", "media.title"}, {"originalTitle", "media.originalTitle"},
        {"seriesTitle", "media.seriesTitle"}, {"episodeTitle", "media.episodeTitle"},
        {"year", "media.year"}, {"season", "media.seasonNumber"}, {"episode", "media.episodeNumber", "media.episodeCode"},
        {"quality", "plan.videoQuality.label"}, {"hdr", "plan.videoRange.label"},
        {"source", "plan.metadata.plugin.tag", "PluginTag"}, {"releaseGroup", "plan.metadata.output.tag"},
        {"outputTag", "plan.metadata.output.tag"}, {"duration", "media.duration.formatted"},
        {"director", "media.metadata.director"}, {"rating", "media.metadata.rating", "media.metadata.kpRating", "media.metadata.imdbRating"},
        {"country", "media.metadata.country"}, {"language", "track.language"}, {"languageCode", "track.language.normalized"},
        {"codec", "track.codec"}, {"channels", "track.channels"}, {"bitrate", "track.bitrate.kbps", "track.bitrate"},
        {"isForced", "track.forced"}, {"isSDH", "track.hearingImpaired"}, {"isHearingImpaired", "track.hearingImpaired"}
    };
    for (size_t i = 0; i < sizeof(aliases) / sizeof(*aliases); ++i) {
        if (av_strcasecmp(name, aliases[i][0]) == 0) {
            for (size_t j = 1; j < sizeof(aliases[i]) / sizeof(*aliases[i]) && aliases[i][j] != NULL; ++j) {
                const char *value = field(fields, aliases[i][j]);
                if (value != NULL) { return value; }
            }
            break;
        }
    }
    const AVDictionaryEntry *entry = NULL;
    const char *value = NULL;
    unsigned int priority = 0;
    while ((entry = av_dict_iterate(fields, entry)) != NULL) {
        const char *tail = strrchr(entry->key, '.');
        if (tail == NULL || av_strcasecmp(tail + 1, name) != 0) {
            continue;
        }
        unsigned int next_priority = av_strncasecmp(entry->key, "track.", 6) == 0 ? 4 :
            av_strncasecmp(entry->key, "media.", 6) == 0 ? 3 :
            av_strncasecmp(entry->key, "plan.", 5) == 0 ? 2 : 1;
        if (next_priority > priority) {
            value = entry->value;
            priority = next_priority;
        }
    }
    return value;
}

static char *resolve_field(const AVDictionary *fields, char *name)
{
    const char *value = field(fields, name);
    char *suffix = strrchr(name, '.');
    if (value == NULL && suffix == NULL) {
        value = aliased_field(fields, name);
    }
    if (value != NULL || suffix == NULL) {
        return av_strdup(value == NULL ? "" : value);
    }
    *suffix++ = '\0';
    value = field(fields, name);
    if (value == NULL && strchr(name, '.') == NULL) {
        value = aliased_field(fields, name);
    }
    if (value == NULL) {
        return av_strdup("");
    }
    if (av_strcasecmp(suffix, "escaped") == 0) {
        return av_strdup(value);
    }
    if (av_match_name(suffix, "dot,underscore,dash")) {
        const char separator = av_strcasecmp(suffix, "dot") == 0 ? '.' :
            av_strcasecmp(suffix, "dash") == 0 ? '-' : '_';
        return filter_text(value, FILTER_SPACES, separator);
    }
    if (av_strcasecmp(suffix, "file") == 0) {
        return filter_text(value, FILTER_FILENAME, '_');
    }
    if (av_strcasecmp(suffix, "slug") == 0) {
        return filter_text(value, FILTER_SLUG, '-');
    }
    if (av_match_name(suffix, "upper,lower")) {
        return filter_text(value, av_strcasecmp(suffix, "upper") == 0 ? FILTER_UPPER : FILTER_LOWER, 0);
    }
    return av_strdup("");
}

static char *evaluate_variable(struct text expression, const AVDictionary *fields, bool *was_empty)
{
    struct text path = expression;
    for (const char *cursor = expression.begin; cursor < expression.end;) {
        const char *end = outside((struct text){cursor, expression.end}, ".");
        if (outside((struct text){cursor, end}, "(") < end) {
            path.end = cursor == expression.begin ? cursor : cursor - 1;
            break;
        }
        cursor = end == expression.end ? end : end + 1;
    }
    char *name = copy(trim(path, "", true, true));
    if (name == NULL) {
        return NULL;
    }
    char *value = resolve_field(fields, name);
    av_free(name);
    if (was_empty != NULL) { *was_empty = value == NULL || *value == '\0'; }
    for (const char *cursor = path.end; value != NULL && cursor < expression.end;) {
        if (*cursor == '.') { ++cursor; }
        const char *end = outside((struct text){cursor, expression.end}, ".");
        const char *open = outside((struct text){cursor, end}, "(");
        if (open < end && end[-1] == ')') {
            name = copy(trim((struct text){cursor, open}, "", true, true));
            char *next = name == NULL ? NULL : apply_transform(value, name, (struct text){open + 1, end - 1});
            av_free(name);
            av_free(value);
            value = next;
        }
        cursor = end;
    }
    return value;
}

static int evaluate_condition(struct text condition, const AVDictionary *fields)
{
    condition = trim(condition, "", true, true);
    bool negate = !empty(condition) && condition.begin[0] == '!';
    if (negate) { ++condition.begin; }
    struct text left = condition;
    struct text right = {condition.end, condition.end};
    char operation = '\0';
    const char *equals = outside(condition, "=");
    bool equal_operator = equals < condition.end && condition.end - equals >= 2 && equals[1] == '=';
    if (equal_operator ||
        (equals > condition.begin && equals < condition.end && strchr("!~^$", equals[-1]) != NULL)) {
        struct text candidate = trim((struct text){equals + (equal_operator ? 2 : 1), condition.end}, "", true, true);
        if (candidate.end - candidate.begin >= 2 &&
            (*candidate.begin == '"' || *candidate.begin == '\'') && candidate.end[-1] == *candidate.begin) {
            operation = equal_operator ? '=' : equals[-1];
            left.end = equal_operator ? equals : equals - 1;
            right = unquote(candidate);
        }
    }
    bool raw_empty;
    char *value = evaluate_variable(left, fields, &raw_empty);
    char *compare = copy(right);
    if (value == NULL || compare == NULL) {
        av_free(value);
        av_free(compare);
        return AVERROR(ENOMEM);
    }
    if (operation != '\0' && strchr("~^$", operation) != NULL) {
        char *value_case = filter_text(value, FILTER_UPPER, 0);
        char *compare_case = filter_text(compare, FILTER_UPPER, 0);
        av_free(value);
        av_free(compare);
        value = value_case;
        compare = compare_case;
        if (value == NULL || compare == NULL) {
            av_free(value);
            av_free(compare);
            return AVERROR(ENOMEM);
        }
    }
    size_t length = strlen(value);
    size_t comparison_length = strlen(compare);
    bool truth;
    switch (operation) {
    case '=': truth = strcmp(value, compare) == 0; break;
    case '!': truth = strcmp(value, compare) != 0; break;
    case '~': truth = strstr(value, compare) != NULL; break;
    case '^': truth = strncmp(value, compare, comparison_length) == 0; break;
    case '$': truth = length >= comparison_length &&
        strcmp(value + length - comparison_length, compare) == 0; break;
    default: truth = !raw_empty && *value != '\0' && strcmp(value, "0") != 0 && av_strcasecmp(value, "false") != 0; break;
    }
    av_free(value);
    av_free(compare);
    return truth != negate;
}

static int render(AVBPrint *out, struct text text, const AVDictionary *fields, unsigned int depth)
{
    if (depth > 64) {
        return AVERROR(EINVAL);
    }
    while (text.begin < text.end && av_bprint_is_complete(out)) {
        const char *open = memchr(text.begin, '{', (size_t)(text.end - text.begin));
        if (open == NULL) { break; }
        const char *close = outside((struct text){open + 1, text.end}, "}");
        if (close == text.end) { break; }
        append(out, (struct text){text.begin, open});
        struct text expression = trim((struct text){open + 1, close}, "", true, true);
        const char *question = outside(expression, "?");
        const char *colon = question < expression.end ?
            outside((struct text){question + 1, expression.end}, ":") : expression.end;
        if (colon < expression.end) {
            int condition = evaluate_condition((struct text){expression.begin, question}, fields);
            if (condition < 0) { return condition; }
            char *branch = unescape_branch(condition != 0 ?
                (struct text){question + 1, colon} : (struct text){colon + 1, expression.end});
            if (branch == NULL) { return AVERROR(ENOMEM); }
            int result = render(out, text_of(branch), fields, depth + 1);
            av_free(branch);
            if (result < 0) { return result; }
        } else {
            char *value = evaluate_variable(expression, fields, NULL);
            if (value == NULL) { return AVERROR(ENOMEM); }
            append(out, text_of(value));
            av_free(value);
        }
        text.begin = close + 1;
    }
    append(out, text);
    return av_bprint_is_complete(out) ? 0 : AVERROR(ENOMEM);
}

char *fmd_render_template(const char *text, const AVDictionary *fields)
{
    AVBPrint out;
    av_bprint_init(&out, 0, AV_BPRINT_SIZE_UNLIMITED);
    if (render(&out, text_of(text), fields, 0) < 0) {
        (void)av_bprint_finalize(&out, NULL);
        return NULL;
    }
    return finish(&out);
}

static const char *nonempty(const char *value, const char *fallback)
{
    return value == NULL || empty(trimmed(value)) ? fallback : value;
}

static int set_fields(AVDictionary **fields, const struct label_map *entries, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        const char *value = entries[i].output == NULL ? "" : entries[i].output;
        int result = av_dict_set(fields, entries[i].input, value, 0);
        if (result < 0) { return result; }
    }
    return 0;
}

static int add_metadata(AVDictionary **fields, const char *prefix, const struct fmd_header *metadata, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        char *key = av_asprintf("%s%s", prefix, metadata[i].name);
        if (key == NULL) { return AVERROR(ENOMEM); }
        int result = av_dict_set(fields, key, metadata[i].value, AV_DICT_DONT_STRDUP_KEY);
        if (result < 0) { return result; }
    }
    return 0;
}

static char *media_title(const char *value, const char *fallback)
{
    struct text title = trimmed(nonempty(value, fallback));
    for (const char *cursor = title.begin + !empty(title); cursor < title.end; ++cursor) {
        if (*cursor != 'S' && *cursor != 's') { continue; }
        size_t digits = strspn(cursor + 1, "0123456789");
        const char *episode = cursor + 1 + digits;
        if (digits >= 2 && (*episode == 'E' || *episode == 'e') && strspn(episode + 1, "0123456789") >= 2) {
            struct text prefix = trim((struct text){title.begin, cursor}, "", false, true);
            while (!empty(prefix) && strchr(" ._-([", prefix.end[-1]) != NULL) { --prefix.end; }
            if (!empty(prefix)) { title = prefix; }
            break;
        }
    }
    return copy(title);
}

static int quality_dimensions(intmax_t width, int height)
{
    static const int standards[] = {4320, 2880, 2160, 1440, 1080, 720, 576, 540, 480, 360, 240};
    int estimate = width >= 7680 ? 4320 : width >= 5120 ? 2880 : width >= 3800 ? 2160 : width >= 2500 ? 1440 :
        width >= 1900 ? 1080 : width >= 1260 ? 720 : width >= 1024 ? 576 : width >= 960 ? 540 :
        width >= 854 ? 480 : width >= 640 ? 360 : width >= 426 ? 240 : 0;
    height = height > estimate ? height : estimate;
    if (height <= 0) { return 0; }
    int best = standards[0];
    for (size_t i = 0; i < ARRAY_COUNT(standards); ++i) {
        if (abs(height - standards[i]) < abs(height - best)) { best = standards[i]; }
    }
    return best;
}

static int quality_height(const char *value)
{
    if (value == NULL) { return 0; }
    char *end;
    errno = 0;
    intmax_t width = strtoimax(value, &end, 10);
    if (errno == 0 && end != value && (*end == 'x' || *end == 'X')) {
        return quality_dimensions(width, parse_int(end + 1, 0));
    }
    if (errno == 0 && end != value && width > 0 && width <= INT_MAX &&
        (*end == '\0' || av_match_name(end, "p,px"))) {
        return (int)width;
    }
    return av_stristr(value, "8k") != NULL ? 4320 :
        (av_stristr(value, "4k") != NULL || av_stristr(value, "uhd") != NULL) ? 2160 :
        av_stristr(value, "fhd") != NULL ? 1080 : av_stristr(value, "hd") != NULL ? 720 : 0;
}

struct naming_values {
    const char *range;
    char quality[24];
};

static struct naming_values plan_quality(const struct fmd_plan *plan)
{
    const struct fmd_output_naming *naming = plan->output_naming;
    const char *configured_range = naming == NULL ? NULL : naming->video_range;
    const char *range = nonempty(configured_range, metadata_value(plan->metadata, plan->metadata_count, "videoRange"));
    int best = 0;
    for (size_t i = 0; i < plan->track_count; ++i) {
        const struct fmd_track *track = &plan->tracks[i];
        if (track->type != FMD_VIDEO) { continue; }
        const struct fmd_track_naming *info = track->output_naming;
        int height = info == NULL ? 0 : quality_height(info->resolution);
        if (height == 0) {
            height = quality_dimensions(track->coded_width, track->coded_height);
        }
        if (height <= best) { continue; }
        best = height;
        if (empty(trimmed(configured_range))) {
            const char *track_range = nonempty(info == NULL ? NULL : info->range,
                metadata_value(track->metadata, track->metadata_count, "videoRange"));
            range = nonempty(track_range, range);
        }
    }
    struct naming_values result = {.range = mapped(video_ranges, nonempty(range, ""))};
    if (best > 0) {
        (void)snprintf(result.quality, sizeof(result.quality), "%dp", best);
    }
    return result;
}

static int build_plan_fields(const struct fmd_plan *plan, bool file, AVDictionary **fields)
{
    static const struct fmd_output_naming blank = {0};
    const struct fmd_output_naming *naming = plan->output_naming == NULL ? &blank : plan->output_naming;
    char *title = media_title(nonempty(naming->media_title, plan->title), naming->media_id);
    if (title == NULL) { return AVERROR(ENOMEM); }
    const char *series = nonempty(naming->series_title, title);
    const char *year = file && naming->omit_year ? "" : nonempty(naming->year, "");
    char *title_with_year = *year == '\0' ? av_strdup(title) : av_asprintf("%s (%s)", title, year);
    char *plain_with_year = *year == '\0' ? av_strdup(title) : av_asprintf("%s %s", title, year);
    char *slug = plain_with_year == NULL ? NULL : filter_text(plain_with_year, FILTER_FILENAME, '_');
    bool has_season = naming->has_season_number || naming->season_number != 0;
    bool has_episode = naming->has_episode_number || naming->episode_number != 0;
    char season[16] = {0}, episode[16] = {0}, code[35] = {0};
    if (has_season) {
        (void)snprintf(season, sizeof(season), "%" PRId32, naming->season_number);
        if (has_episode) {
            (void)snprintf(code, sizeof(code), "S%02" PRId32 "E%02" PRId32, naming->season_number, naming->episode_number);
        } else {
            (void)snprintf(code, sizeof(code), "S%02" PRId32, naming->season_number);
        }
    }
    if (has_episode) {
        (void)snprintf(episode, sizeof(episode), "%" PRId32, naming->episode_number);
    }
    char duration[24] = {0}, duration_text[32] = {0};
    if (naming->duration_seconds != 0) {
        uint64_t hours = naming->duration_seconds / 3600;
        unsigned int minutes = (unsigned int)(naming->duration_seconds / 60 % 60);
        unsigned int seconds = (unsigned int)(naming->duration_seconds % 60);
        (void)snprintf(duration, sizeof(duration), "%" PRIu64, naming->duration_seconds);
        if (hours != 0) {
            (void)snprintf(duration_text, sizeof(duration_text), "%02" PRIu64 ":%02u:%02u", hours, minutes, seconds);
        } else {
            (void)snprintf(duration_text, sizeof(duration_text), "%02u:%02u", minutes, seconds);
        }
    }
    size_t counts[3] = {0};
    for (size_t i = 0; i < plan->track_count; ++i) { ++counts[plan->tracks[i].type]; }
    char totals[4][24];
    for (size_t i = 0; i < 4; ++i) {
        (void)snprintf(totals[i], sizeof(totals[i]), "%zu", i == 3 ? plan->track_count : counts[i]);
    }
    struct naming_values quality = plan_quality(plan);
    const char *quality_text = nonempty(naming->video_quality, quality.quality);
    const char *extension = fmd_container_extension(plan->container);
    const char *plugin = metadata_value(plan->metadata, plan->metadata_count, "plugin.tag");
    const char *tag = metadata_value(plan->metadata, plan->metadata_count, "output.tag");
    char *quality_suffix = av_asprintf("%s%s", *quality_text == '\0' ? "" : ".", quality_text);
    char *range_suffix = av_asprintf("%s%s", *quality.range == '\0' ? "" : ".", quality.range);
    const struct label_map values[] = {
        {"plan.container", extension == NULL ? "" : extension + 1}, {"plan.outputDirectory", plan->output_directory},
        {"plan.outputFileName", plan->output_file_name}, {"plan.overwriteExisting", plan->overwrite ? "true" : "false"},
        {"plan.trackCount.video", totals[0]}, {"plan.trackCount.audio", totals[1]}, {"plan.trackCount.subtitle", totals[2]},
        {"plan.trackCount.total", totals[3]}, {"plan.videoQuality.label", quality_text}, {"plan.videoQuality.suffix", quality_suffix},
        {"plan.videoRange.label", quality.range}, {"plan.videoRange.suffix", range_suffix},
        {"media.id", naming->media_id}, {"media.title", title}, {"media.titlePlain", title}, {"media.seriesTitle", series},
        {"media.year", year}, {"media.titleWithYear", title_with_year}, {"media.titleWithYearPlain", plain_with_year},
        {"media.seriesOriginalTitle", nonempty(naming->series_original_title, nonempty(naming->original_title, series))},
        {"media.episodeTitle", naming->episode_title}, {"media.episodeOriginalTitle", naming->episode_original_title},
        {"media.seasonNumber", season}, {"media.episodeNumber", episode}, {"media.episodeCode", code},
        {"media.originalTitle", naming->original_title}, {"media.description", naming->description},
        {"media.kind", nonempty(naming->media_kind, "Unknown")}, {"media.duration.seconds", duration},
        {"media.duration.formatted", duration_text}, {"output.slug", slug},
        {"Title", title}, {"SeriesTitle", series}, {"Year", naming->year}, {"Episode", code},
        {"Quality", quality_text}, {"PluginTag", plugin}, {"OutputTag", tag}
    };
    int status = slug == NULL || quality_suffix == NULL || range_suffix == NULL ? AVERROR(ENOMEM) :
        set_fields(fields, values, sizeof(values) / sizeof(*values));
    if (status >= 0) {
        status = add_metadata(fields, "media.metadata.", naming->media_metadata, naming->media_metadata_count);
    }
    if (status >= 0) {
        status = add_metadata(fields, "plan.metadata.", plan->metadata, plan->metadata_count);
    }
    if (status >= 0) {
        status = add_metadata(fields, "", naming->template_fields, naming->template_field_count);
    }
    av_free(title);
    av_free(title_with_year);
    av_free(plain_with_year);
    av_free(slug);
    av_free(quality_suffix);
    av_free(range_suffix);
    return status;
}

static char *safe_name(const char *value, bool dots)
{
    char *safe = filter_text(value, FILTER_FILENAME, '_');
    if (safe == NULL) { return NULL; }
    struct text clean = trim(trimmed(safe), ".", true, true);
    if (!dots) {
        char *result = copy(clean);
        av_free(safe);
        return result;
    }
    AVBPrint out;
    av_bprint_init(&out, 0, AV_BPRINT_SIZE_UNLIMITED);
    const uint8_t *cursor = (const uint8_t *)clean.begin;
    bool previous_dot = false;
    while (cursor < (const uint8_t *)clean.end && av_bprint_is_complete(&out)) {
        const uint8_t *start = cursor;
        int32_t ch;
        if (av_utf8_decode(&ch, &cursor, (const uint8_t *)clean.end, 0) < 0) {
            cursor = start + 1;
            ch = '_';
        }
        bool dot = ch == '.' || fmd_unicode_whitespace(ch);
        if (dot) {
            if (!previous_dot) { av_bprint_chars(&out, '.', 1); }
        } else {
            append(&out, (struct text){(const char *)start, (const char *)cursor});
        }
        previous_dot = dot;
    }
    av_free(safe);
    return finish(&out);
}

static bool ends_with(const char *value, const char *suffix)
{
    size_t value_length = strlen(value);
    size_t suffix_length = strlen(suffix);
    return value_length >= suffix_length &&
        av_strcasecmp(value + value_length - suffix_length, suffix) == 0;
}

static bool add_suffix(AVBPrint *name, const char *text, bool dot_spaces, const char *before)
{
    if (empty(trimmed(text))) { return true; }
    char *safe = safe_name(text, dot_spaces);
    if (safe == NULL) { return false; }
    if (*safe != '\0' && av_bprint_is_complete(name) && av_stristr(name->str, safe) == NULL) {
        char *saved = NULL;
        if (before != NULL && *before != '\0' && ends_with(name->str, before)) {
            size_t length = strlen(before);
            if (length < name->len && name->str[name->len - length - 1] == '.') {
                saved = av_strdup(name->str + name->len - length);
                if (saved == NULL) {
                    av_free(safe);
                    return false;
                }
                name->len -= (unsigned int)(length + 1);
                name->str[name->len] = '\0';
            }
        }
        av_bprintf(name, ".%s", safe);
        if (saved != NULL) { av_bprintf(name, ".%s", saved); }
        av_free(saved);
    }
    av_free(safe);
    return av_bprint_is_complete(name);
}

char *fmd_build_filename(const struct fmd_plan *plan)
{
    static const struct fmd_output_naming blank = {0};
    const struct fmd_output_naming *naming = plan->output_naming == NULL ? &blank : plan->output_naming;
    const char *template = nonempty(naming->output_template, getenv("LW_OUTPUT_FILE_TEMPLATE"));
    struct naming_values quality = plan_quality(plan);
    char *title = media_title(nonempty(naming->media_title, plan->title), naming->media_id);
    if (title == NULL) { return NULL; }
    char *rendered = NULL;
    if (!empty(trimmed(template))) {
        AVDictionary *fields = NULL;
        if (build_plan_fields(plan, true, &fields) >= 0) {
            rendered = fmd_render_template(template, fields);
        }
        av_dict_free(&fields);
    } else if (*title == '\0') {
        rendered = av_strdup("");
    } else {
        const char *year = naming->omit_year ? "" : nonempty(naming->year, "");
        const char *label = nonempty(naming->video_quality, quality.quality);
        rendered = av_asprintf("%s%s%s%s%s", title, *year == '\0' ? "" : " ", year,
                               *label == '\0' ? "" : ".", label);
    }
    if (rendered == NULL) {
        av_free(title);
        return NULL;
    }
    char *basename = safe_name(nonempty(rendered, title), true);
    av_free(rendered);
    if (basename != NULL && *basename == '\0') {
        av_free(basename);
        basename = safe_name(title, true);
    }
    av_free(title);
    if (basename == NULL) { return NULL; }
    AVBPrint name;
    av_bprint_init(&name, 0, AV_BPRINT_SIZE_UNLIMITED);
    append(&name, text_of(basename));
    av_free(basename);
    const char *extension = fmd_container_extension(plan->container);
    bool complete = extension != NULL;
    if (name.len == 0) {
        uint8_t id[16];
        complete = complete && av_random_bytes(id, sizeof(id)) >= 0;
        if (complete) {
            av_bprintf(&name, "widevine-");
            for (size_t i = 0; i < sizeof(id); ++i) { av_bprintf(&name, "%02x", (unsigned int)id[i]); }
        }
    } else {
        const char *range = quality.range;
        const char *tag = metadata_value(plan->metadata, plan->metadata_count, "output.tag");
        const char *suffix = metadata_value(plan->metadata, plan->metadata_count, "output.titleSuffix");
        char *dotted_tag = tag == NULL ? NULL : safe_name(tag, true);
        complete = complete && (tag == NULL || dotted_tag != NULL) &&
            (av_strcasecmp(range, "SDR") == 0 || add_suffix(&name, range, true, NULL)) &&
            add_suffix(&name, suffix, true, dotted_tag) &&
            add_suffix(&name, tag, false, NULL);
        av_free(dotted_tag);
    }
    if (complete && av_bprint_is_complete(&name) && !ends_with(name.str, extension)) {
        av_bprintf(&name, "%s", extension);
    }
    if (complete) {
        return finish(&name);
    }
    (void)av_bprint_finalize(&name, NULL);
    return NULL;
}

int fmd_build_series_folder(const struct fmd_plan *plan, char **folder)
{
    *folder = NULL;
    const struct fmd_output_naming *naming = plan->output_naming;
    if (naming == NULL || empty(trimmed(naming->series_folder_template))) { return 0; }
    const char *kind = nonempty(naming->media_kind, "");
    if (av_match_name(kind, "Movie,Clip") ||
        (!av_match_name(kind, "Series,Season,Episode") &&
            !naming->has_season_number && !naming->has_episode_number &&
            naming->season_number == 0 && naming->episode_number == 0)) { return 0; }
    AVDictionary *fields = NULL;
    int status = build_plan_fields(plan, false, &fields);
    if (status >= 0) {
        char *rendered = fmd_render_template(naming->series_folder_template, fields);
        if (rendered == NULL) {
            status = AVERROR(ENOMEM);
        } else {
            *folder = filter_text(rendered, FILTER_FOLDER, '.');
            status = *folder == NULL ? AVERROR(ENOMEM) : 0;
            av_free(rendered);
        }
    }
    av_dict_free(&fields);
    return status;
}

static const char *track_field(const struct fmd_track *track, const char *key)
{
    return metadata_value(track->metadata, track->metadata_count, key);
}

static char *display_codec(const char *codec)
{
    static const struct label_map display[] = {
        {"avc1", "AVC"}, {"av01", "AV1"}, {"ec-3", "EAC-3"}, {"eac3", "EAC-3"},
        {"e-ac-3", "EAC-3"}, {"mp4a.40.2", "AAC LC"}, {NULL, NULL}
    };
    char *value = copy(trimmed(codec));
    if (value == NULL) { return NULL; }
    const char *mapped_codec = av_strncasecmp(value, "hvc1", 4) == 0 ||
        av_strncasecmp(value, "hevc", 4) == 0 || av_strncasecmp(value, "hev1", 4) == 0 ?
        "HEVC" : mapped(display, value);
    char *result = filter_text(mapped_codec, FILTER_UPPER, 0);
    av_free(value);
    return result;
}

static void add_detail(AVBPrint *out, const char *value)
{
    struct text entry = trimmed(value);
    if (!empty(entry)) {
        if (out->len != 0) { av_bprintf(out, ", "); }
        append(out, entry);
    }
}

static char *subtitle_language(const struct fmd_track *track, const struct fmd_track_naming *naming)
{
    if (!empty(trimmed(naming->subtitle_language))) {
        return copy(trimmed(naming->subtitle_language));
    }
    const char *value = nonempty(track_field(track, "language.manifest.raw"),
        nonempty(track->language, nonempty(track_field(track, "language.manifest"), track_field(track, "display.language"))));
    char *code = copy(trimmed(value));
    if (code == NULL) { return NULL; }
    char *primary = code + strspn(code, "-_");
    primary[strcspn(primary, "-_")] = '\0';
    char *result = language_code(primary, false);
    av_free(code);
    return result;
}

static char *track_suffix(const struct fmd_track *track, const struct fmd_track_naming *naming,
                          const char *type, const char *codec, const char *resolution, int disposition)
{
    AVBPrint details;
    av_bprint_init(&details, 0, AV_BPRINT_SIZE_UNLIMITED);
    if (track->type == FMD_SUBTITLE) {
        if ((disposition & AV_DISPOSITION_FORCED) != 0) { add_detail(&details, "forced"); }
        if ((disposition & AV_DISPOSITION_HEARING_IMPAIRED) != 0) { add_detail(&details, "SDH"); }
        char *language = subtitle_language(track, naming);
        if (language == NULL) {
            (void)av_bprint_finalize(&details, NULL);
            return NULL;
        }
        add_detail(&details, language);
        av_free(language);
    } else {
        add_detail(&details, resolution);
        if (track->type == FMD_VIDEO) {
            const char *range = nonempty(naming->range, track_field(track, "videoRange"));
            if (range == NULL && naming->codec != NULL) {
                if (av_stristr(naming->codec, "dvh") != NULL) {
                    range = "DV";
                } else if (av_stristr(naming->codec, "hdr") != NULL ||
                           av_stristr(naming->codec, "hlg") != NULL) {
                    range = "HDR";
                }
            }
            if (range != NULL && av_strcasecmp(range, "SDR") != 0) {
                add_detail(&details, range);
            }
        } else {
            add_detail(&details, codec);
            if (naming->bitrate_bps != 0) {
                char rate[32];
                (void)snprintf(rate, sizeof(rate), "%" PRIu64 " kbps", naming->bitrate_bps / 1000);
                add_detail(&details, rate);
            }
            add_detail(&details, naming->channels);
        }
    }
    char *suffix = av_bprint_is_complete(&details) ?
        av_asprintf("(%s)", details.len == 0 ? type : details.str) : NULL;
    (void)av_bprint_finalize(&details, NULL);
    return suffix;
}

static char *primary_text(const char *value)
{
    struct text title = trimmed(value);
    const char *separator = strstr(title.begin, "\xe2\x80\xa2");
    if (separator != NULL && separator < title.end) {
        title = trim((struct text){title.begin, separator}, "", false, true);
    }
    return copy(title);
}

int fmd_build_track_title(const struct fmd_plan *plan, size_t index, int disposition, bool encrypted, char **title)
{
    const struct fmd_track *track = &plan->tracks[index];
    static const struct fmd_track_naming blank = {0};
    const struct fmd_track_naming *info = track->output_naming == NULL ? &blank : track->output_naming;
    const char *template = nonempty(info->title_template, nonempty(plan->track_title_template,
        getenv("LW_PROGRESS_TRACK_TEMPLATE")));
    const char *track_id = nonempty(track->track_id, info->track_id);
    *title = NULL;
    if (info == &blank && empty(trimmed(template)) && empty(trimmed(track_id))) {
        return 0;
    }
    static const char *const types[] = {"Video", "Audio", "Subtitle"};
    const char *type = types[track->type];
    const struct fmd_input *input = &plan->inputs[track->input_index];
    char dimensions[32] = {0};
    if (track->coded_width > 0) {
        (void)snprintf(dimensions, sizeof(dimensions), "%" PRId32 "x%" PRId32, track->coded_width, track->coded_height);
    }
    const char *resolution = nonempty(info->resolution, dimensions);
    char *codec = display_codec(info->codec);
    char *suffix = codec == NULL ? NULL : track_suffix(track, info, type, codec, resolution, disposition);
    const char *manifest_label = nonempty(info->label, track_field(track, "label.manifest"));
    const char *fallback = nonempty(manifest_label, nonempty(track->language, nonempty(resolution, track_id)));
    const char *preferred = track->type == FMD_VIDEO ? nonempty(codec, nonempty(resolution, fallback)) :
        nonempty(track->language, fallback);
    char *primary = primary_text(preferred);
    if (empty(trimmed(template))) {
        *title = primary == NULL || suffix == NULL ? NULL :
            av_asprintf("%s%s%s", primary, *primary == '\0' ? "" : " ", suffix);
        av_free(codec);
        av_free(suffix);
        av_free(primary);
        return *title == NULL ? AVERROR(ENOMEM) : 0;
    }
    char *display = primary_text(fallback);
    char *language = filter_text(nonempty(track->language, ""), FILTER_LOWER, 0);
    if (language != NULL) {
        language[strcspn(language, "-_")] = '\0';
    }
    int status = AVERROR(ENOMEM);
    AVDictionary *fields = NULL;
    if (suffix == NULL || primary == NULL || display == NULL || language == NULL) { goto done; }
    size_t index_by_type = 1;
    for (size_t i = 0; i < index; ++i) {
        index_by_type += plan->tracks[i].type == track->type;
    }
    char overall[24], by_type[24], segments[24], bitrate[24] = {0}, kbps[32] = {0};
    (void)snprintf(overall, sizeof(overall), "%zu", index + 1);
    (void)snprintf(by_type, sizeof(by_type), "%zu", index_by_type);
    (void)snprintf(segments, sizeof(segments), "%zu", input->segment_count);
    if (info->bitrate_bps > 0) {
        (void)snprintf(bitrate, sizeof(bitrate), "%" PRIu64, info->bitrate_bps);
        uint64_t hundredths = (info->bitrate_bps % 1000 + 5) / 10;
        uint64_t thousands = info->bitrate_bps / 1000 + hundredths / 100;
        hundredths %= 100;
        if (hundredths % 10 == 0) {
            (void)snprintf(kbps, sizeof(kbps), "%" PRIu64, thousands);
            if (hundredths != 0) {
                (void)snprintf(kbps, sizeof(kbps), "%" PRIu64 ".%" PRIu64, thousands, hundredths / 10);
            }
        } else {
            (void)snprintf(kbps, sizeof(kbps), "%" PRIu64 ".%02" PRIu64, thousands, hundredths);
        }
    }
    const struct label_map values[] = {
        {"track.index", overall}, {"track.indexByType", by_type}, {"track.type", type},
        {"track.id", track_id}, {"track.label", manifest_label}, {"track.language", track->language},
        {"track.language.normalized", language}, {"track.codec", info->codec}, {"track.channels", info->channels},
        {"track.resolution", resolution},
        {"track.requiresDecryption", encrypted ? "true" : "false"},
        {"track.forced", (disposition & AV_DISPOSITION_FORCED) != 0 ? "true" : "false"},
        {"track.hearingImpaired", (disposition & AV_DISPOSITION_HEARING_IMPAIRED) != 0 ? "true" : "false"},
        {"track.segmentCount", segments}, {"track.hasTimeline", input->timescale != 0 ? "True" : "False"},
        {"track.primaryDisplay", primary}, {"track.displayLabel", primary},
        {"track.bitrate", bitrate}, {"track.bitrate.kbps", kbps}, {"track.mux.streamId", info->mux_stream_id},
        {"track.mux.streamType", info->mux_stream_type}, {"track.infoSuffix", suffix},
        {"track.infoSuffix.plain", suffix}, {"track.infoSuffix.markup", suffix},
        {"progress.segments", ""}, {"progress.completedSegments", "0"},
        {"progress.totalSegments", input->segment_count == 0 ? "" : segments},
        {"progress.size", ""}, {"progress.downloadedBytes", "0"}, {"progress.averageSpeed", ""}, {"progress.instantSpeed", ""}
    };
    status = set_fields(&fields, values, sizeof(values) / sizeof(*values));
    if (status >= 0) {
        status = add_metadata(&fields, "track.metadata.", track->metadata, track->metadata_count);
    }
    if (status >= 0) {
        status = add_metadata(&fields, "track.mux.metadata.", track->mux_metadata, track->mux_metadata_count);
    }
    if (status >= 0) {
        status = add_metadata(&fields, "", info->template_fields, info->template_field_count);
    }
    if (status >= 0) {
        *title = fmd_render_template(template, fields);
        if (*title != NULL && empty(trimmed(*title))) {
            av_freep(title);
            *title = av_strdup(display);
        }
        if (*title != NULL) {
            struct text value = trimmed(*title);
            size_t length = (size_t)(value.end - value.begin);
            memmove(*title, value.begin, length);
            (*title)[length] = '\0';
        } else {
            status = AVERROR(ENOMEM);
        }
    }
done:
    av_dict_free(&fields);
    av_free(codec);
    av_free(suffix);
    av_free(primary);
    av_free(display);
    av_free(language);
    return status;
}
