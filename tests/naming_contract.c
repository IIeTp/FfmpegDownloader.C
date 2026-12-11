#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "fmd_internal.h"
#include "naming.h"
#include "test_ffmpeg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavutil/mem.h>

static bool set_template(const char *name, const char *value)
{
#ifdef _WIN32
    return _putenv_s(name, value) == 0;
#else
    return setenv(name, value, 1) == 0;
#endif
}

static bool expect_path(const struct fmd_plan *plan, const char *expected)
{
    struct fmd_error error = {0};
    char *path = NULL;
    enum fmd_status status = fmd_resolve_output_path(plan, &path, &error);
    bool correct = status == FMD_OK && path != NULL && strcmp(path, expected) == 0;
    if (!correct) {
        fprintf(stderr, "Expected template output %s, got %s (%s)\n", expected,
                path == NULL ? "(none)" : path, error.message);
    }
    av_free(path);
    return correct;
}

static bool expect_title(const struct fmd_plan *plan, size_t index, const char *expected)
{
    char *title = NULL;
    int status = fmd_build_track_title(plan, index, 0, false, &title);
    bool correct = status >= 0 && title != NULL && strcmp(title, expected) == 0;
    if (!correct) {
        fprintf(stderr, "Expected track title %s, got %s\n", expected, title == NULL ? "(none)" : title);
    }
    av_free(title);
    return correct;
}

static bool check_formatter(void)
{
    static const char *const pairs[][2] = {
        {"a}b {missing}", "a}b "}, {"{flag?{title.upper()}:no}", "BANANA"},
        {"{codec==\"h264\"?yes:no}", "yes"}, {"{codec!=\"h264\"?yes:no}", "no"},
        {"{codec~=\"H26\"?yes:no}", "yes"}, {"{codec^=\"H2\"?yes:no}", "yes"},
        {"{codec$=\"64\"?yes:no}", "yes"}, {"{!missing?'empty':'set'}", "empty"},
        {"{missing.default('x')?yes:no}", "no"}, {"{title.replace(a,X).slice(1,-1)}", "XnXn"},
        {"{title.remove(a,n).padEnd(4,'a,b')}", "ba,b"}, {"{number.pad(6,ab)}", "ababa7"},
        {"{title.substring(1,2).capitalize()} {title.first(2)} {title.last(2)}", "An ba na"},
        {"{title.noSuchTransform(x).lower()}", "banana"}, {"{codec.codecShort()}", "x264"},
        {"{lang.lang3()}/{lang.lang2()}", "eng/en"}, {"{track.audioChannels.channelLayout()}", "5.1"},
        {"{comma.replace('a,b','c')}", "c"}, {"{missing.coalesce('',b,c)}", "b"},
        {"{white.trimStart('-').trimEnd('-').dots().spaces().underscores().spaces().dashes()}", "two-words"},
        {"{noise.clean().alphanumeric()}", "x y"}, {"{media.metadata.hidden}", "marked"},
        {"{resolution.resolution()} {range.hdrFormat()}", "2160p HDR10+"},
        {"{ru.upper()} / {ru.lower()} / {ru.titleCase()}", "РУССКИЙ ЁЖ / русский ёж / Русский Ёж"},
        {"{ru~='КИЙ ёж'?ok:bad}", "ok"},
        {"{ru.replace('Ёж','кот').remove('РУССКИЙ')}", "русский кот"},
        {"{accent.ascii()} / {accent.lower()}", "Cafe Angstrom / café ångström"},
        {"{japanese.trim('界').first(1)} {pt.lang3()}", "日 por"}
    };
    const struct fmd_header values[] = {
        {"flag", "1"}, {"title", "banana"}, {"codec", "h264"}, {"number", "7"}, {"lang", "english"},
        {"track.audioChannels", "6"}, {"comma", "a,b"}, {"white", "--two words--"}, {"noise", "<x #y>"},
        {"media.metadata.hidden", "marked"}, {"resolution", "uhd"}, {"range", "hdr10plus"},
        {"ru", "русский ЁЖ"}, {"accent", "Café Ångström"}, {"japanese", "界日本界"}, {"pt", "pt-BR"}
    };
    AVDictionary *fields = NULL;
    for (size_t i = 0; i < sizeof(values) / sizeof(*values); ++i) {
        if (av_dict_set(&fields, values[i].name, values[i].value, 0) < 0) {
            av_dict_free(&fields);
            return false;
        }
    }
    bool correct = fmd_utf8_case_equal("РУСский", "русский") &&
        !fmd_utf8_case_equal("РУСский", "русски") && fmd_utf8_case_equal("\xc0\xff", "\xc0\xff") &&
        !fmd_utf8_case_equal("\xc0\xff", "\xc0\xee");
    for (size_t i = 0; i < sizeof(pairs) / sizeof(*pairs); ++i) {
        char *actual = fmd_render_template(pairs[i][0], fields);
        if (actual == NULL || strcmp(actual, pairs[i][1]) != 0) {
            fprintf(stderr, "Template %s expected '%s', got '%s'\n", pairs[i][0], pairs[i][1],
                    actual == NULL ? "(none)" : actual);
            correct = false;
        }
        av_free(actual);
    }
    av_dict_free(&fields);
    return correct;
}

int main(void)
{
    if (!fmd_test_load_ffmpeg()) {
        return 1;
    }
    const struct fmd_output_naming naming = {.media_title = " Test Film S01E02 ", .year = "2026"};
    const struct fmd_header metadata[] = {{"output.tag", "Group"}, {"output.titleSuffix", "New Cut"}};
    const struct fmd_plan basic_plan = {.output_directory = "downloads", .output_naming = &naming};
    if (!set_template("LW_OUTPUT_FILE_TEMPLATE",
                      "{media.title.upper().replace(' ','_')}.{Year.pad(6)}.{!episode?'Film':'Series'}") ||
        !expect_path(&basic_plan, "downloads/TEST_FILM.002026.Film.mkv")) {
        return 1;
    }
    const struct fmd_output_naming series = {
        .media_title = " Test Film S01E02 ", .year = "2026", .series_title = "Our Series",
        .output_template = "{seriesTitle}.{episode}.{plan.videoQuality.label}.{releaseGroup}",
        .series_folder_template = "{seriesTitle}", .media_kind = "Episode",
        .has_season_number = true, .episode_number = 2, .video_quality = "1080p", .video_range = "HDR10"
    };
    const struct fmd_output_naming movie = {.series_folder_template = "{seriesTitle}", .media_kind = "Movie"};
    const struct fmd_output_naming escaped = {
        .series_folder_template = "../{seriesTitle}/..", .series_title = "Our Series", .media_kind = "Episode"
    };
    const struct fmd_plan case_plans[] = {
        {.output_directory = "downloads", .output_naming = &series, .metadata = metadata, .metadata_count = 2},
        {.output_directory = "downloads", .output_naming = &series, .output_file_name = "explicit.mkv"},
        {.output_directory = "downloads", .output_naming = &movie, .output_file_name = "explicit.mkv"},
        {.output_directory = "downloads", .output_naming = &escaped, .output_file_name = "explicit.mkv"}
    };
    if (!expect_path(&case_plans[0], "downloads/Our Series/Our.Series.S00E02.1080p.Group.HDR10.New.Cut.mkv") ||
        !expect_path(&case_plans[1], "downloads/Our Series/explicit.mkv") ||
        !expect_path(&case_plans[2], "downloads/explicit.mkv") ||
        !expect_path(&case_plans[3], "downloads/Our Series/explicit.mkv") || !check_formatter()) {
        return 1;
    }
    const struct fmd_track_naming video = {.codec = "hevc"};
    const struct fmd_track cropped = {
        .type = FMD_VIDEO, .output_naming = &video, .coded_width = 1920, .coded_height = 800
    };
    const struct fmd_output_naming crowded = {.media_title = "Wide Shot", .output_template = "{title}.{quality}"};
    const struct fmd_plan cropped_plan = {
        .output_directory = "downloads", .output_naming = &crowded, .tracks = &cropped, .track_count = 1
    };
    if (!expect_path(&cropped_plan, "downloads/Wide.Shot.1080p.mkv")) {
        return 1;
    }

    const struct fmd_input inputs[] = {{.segment_count = 3}, {.segment_count = 2}};
    const struct fmd_track_naming audio = {.codec = "mp4a.40.2", .channels = "2", .bitrate_bps = 127999};
    const struct fmd_header extra = {"track.drm.scheme", "CENC"};
    const struct fmd_track_naming subtitle = {
        .title_template = "{track.id.upper()} [{track.language.normalized}] {track.drm.scheme}",
        .subtitle_language = "eng", .template_fields = &extra, .template_field_count = 1
    };
    const struct fmd_track tracks[] = {
        {.type = FMD_AUDIO, .track_id = "audio-one", .language = "en-US", .output_naming = &audio},
        {.type = FMD_SUBTITLE, .track_id = "caption", .input_index = 1, .language = "en-US", .output_naming = &subtitle}
    };
    const struct fmd_plan titles = {
        .inputs = inputs, .input_count = 2, .tracks = tracks, .track_count = 2,
        .track_title_template = "{track.indexByType.pad()}: {languageCode.lang3()} {track.infoSuffix} / {track.bitrate.kbps}"
    };
    return expect_title(&titles, 0, "01: eng (AAC LC, 127 kbps, 2) / 128") &&
        expect_title(&titles, 1, "CAPTION [en] CENC") ? 0 : 1;
}
