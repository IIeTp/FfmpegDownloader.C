# Matroska capabilities

The prepared C plan writes a container through the stock FFmpeg muxer. The pinned Windows SDK is `n8.1.2-50-g1a748fe2cd`. The format defines playable tracks separately from ancillary file attachments. An audio or video source can appear as a track, as a complete attachment, or in both forms. [RFC 9559 Tracks](https://www.rfc-editor.org/rfc/rfc9559.html#section-5.1.4) · [RFC 9559 Attachments](https://www.rfc-editor.org/rfc/rfc9559.html#section-5.1.6)

| Area | Prepared plan and stock muxer |
| --- | --- |
| Video | Select a track and configure its title, language, flags, tags, coded width/height, sample aspect ratio and frame rate. A supplied `AVCodecParameters` carries technical metadata such as color and field order. FFmpeg reads relevant coded side data for HDR, crop, stereo and projection. |
| Audio | Select a track and configure its title, language, tags and dispositions, including original, dubbed and audio description. FFmpeg uses the codec descriptor and packets for channel layout, frequency, bit depth, codec delay and padding. Preserve these values from the actual encoded track. |
| Subtitles and timed text | Select or transcode supported text codecs. Matroska supports text descriptions. WebM supports separate WebVTT captions, descriptions and timed metadata in addition to subtitles. |
| Attachments | Matroska stores the full payload, filename, MIME type and description. Supply a local file or inline bytes. Cover art is a convenience for PNG/JPEG. |
| Chapters and tags | Set title, start, end and a unique positive chapter UID in Matroska/WebM. Matroska also supports chapter tags. The plan carries arbitrary string tags on the container and tracks. |
| Segment and layout | The muxer accepts title, creation date and `encoding_tool` (writing application), plus [all 11 private options offered by the pinned runtime](matroska-mux-options.md). |

Use the advanced codec parameters with the same FFmpeg runtime as the library. Allocate the descriptor with `avcodec_parameters_alloc` and initialize it from the source with `avcodec_parameters_copy` before setting overrides. This preserves extradata and side data needed by the codec. The muxer checks the descriptor type and codec against the input. Changing an encoded audio sampling frequency or channel layout requires separately prepared audio with the matching packet format.

```c
const struct fmd_attachment extras[] = {
    {.path = "audio/master.flac", .mime_type = "audio/flac", .description = "Audio master"},
    {.path = "video/bonus.mp4", .mime_type = "video/mp4", .description = "Bonus clip"},
    {.path = "fonts/captions.woff2", .mime_type = "font/woff2"}
};
const struct fmd_header chapter_tags[] = {{"COMMENT", "Start of the main program"}};
const struct fmd_chapter chapters[] = {
    {.start_us = 0, .end_us = 30000000, .title = "Opening", .uid = 10,
     .tags = chapter_tags, .tag_count = 1}
};
/* Supply extras and chapters with their counts on the prepared fmd_plan. */
```

The rest of the RFC includes specialized track types (complex, logo, buttons, control), editable track and attachment UIDs, track lacing controls, explicit segment links, ordered and nested chapter editions, typed and nested tags, and distinct BCP 47 language elements. These require writer capabilities beyond the pinned FFmpeg public API. The muxer generates track, attachment and segment identifiers where applicable, and supports WebM metadata through its WebVTT mapping. [RFC 9559 element specification](https://www.rfc-editor.org/rfc/rfc9559.html#section-5) · [Pinned FFmpeg writer](https://github.com/FFmpeg/FFmpeg/blob/1a748fe2cd/libavformat/matroskaenc.c)

The core integration test inspects actual EBML fields and packet hashes. It extracts MP3, MP4 and font attachments and compares their bytes, and verifies WebVTT roles, chapter IDs and text tags. The mux smoke test checks the effect of format options. The new optional public struct members are zero-initializable. Rebuild API consumers against the updated header.
