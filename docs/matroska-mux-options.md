# Matroska and WebM muxer options

The local FFmpeg SDK build `n8.1.2-50-g1a748fe2cd-20260831` and stock FFmpeg `n9.1` list the same eleven private options in `ffmpeg -h muxer=matroska` and `ffmpeg -h muxer=webm`. Pass names and string values in `fmd_plan.mux_options`. The identifiers below resolve names through `fmd_mux_option_name`. Omitting an option uses the linked runtime's default.

| Private option | C identifier | Default | Effect |
| --- | --- | --- | --- |
| `reserve_index_space` | `FMD_MUX_RESERVE_INDEX_SPACE` | `0` | Reserves the given number of bytes at the front for Cues. |
| `cues_to_front` | `FMD_MUX_CUES_TO_FRONT` | `false` | Moves Cues to the front, shifting media when needed. |
| `cluster_size_limit` | `FMD_MUX_CLUSTER_SIZE_LIMIT` | `-1` | Configures the byte threshold for starting a new cluster. |
| `cluster_time_limit` | `FMD_MUX_CLUSTER_TIME_LIMIT` | `-1` | Configures the cluster timestamp span threshold in milliseconds. |
| `write_crc32` | `FMD_MUX_WRITE_CRC32` | `true` | Adds CRC-32 to Matroska elements. WebM omits these elements. |
| `default_mode` | `FMD_MUX_DEFAULT_MODE` | `passthrough` | Uses output track dispositions. `infer` and `infer_no_subs` allow automatic default selection. |
| `live` | `FMD_MUX_LIVE` | `false` | Selects live-file mode and omits the usual file duration and Cues. |
| `dash` | `FMD_MUX_DASH` | `false` | Enables the DASH muxing mode for one media track. |
| `dash_track_number` | `FMD_MUX_DASH_TRACK_NUMBER` | `1` | Sets the track number with DASH mode enabled. Accepts 1 through `INT_MAX`. |
| `allow_raw_vfw` | `FMD_MUX_ALLOW_RAW_VFW` | `false` | Allows Matroska to wrap supported raw video in the VFW codec format. |
| `flipped_raw_rgb` | `FMD_MUX_FLIPPED_RAW_RGB` | `false` | Marks raw RGB in the VFW header as bottom-up, without changing the packet payload. |

The online FFmpeg formats manual also lists `timestamp_scale`. Both builds above lack this option and use the muxer's millisecond clock. The linked runtime controls availability of arbitrary options passed by name. [FFmpeg formats manual](https://ffmpeg.org/ffmpeg-formats.html#matroska)

The native Matroska muxer accepts the Segment title, creation date and writing application through the metadata keys `title`, `creation_time` and `encoding_tool`. Set `encoding_tool` through `fmd_plan.tags`. The muxer generates SegmentUUID for ordinary Matroska output. Explicit SegmentUUID, PrevUUID and NextUUID have no public AVOption in these builds. [FFmpeg 8.1.2 muxer source](https://github.com/FFmpeg/FFmpeg/blob/n8.1.2/libavformat/matroskaenc.c) · [RFC 9559 Segment Info](https://www.rfc-editor.org/rfc/rfc9559.html#section-5.1.2)

## When FFmpeg 9.1 writes a cluster

The downloader writes to a seekable staging file. For this output, FFmpeg 9.1 resolves
`cluster_size_limit=-1` to 5 MiB and `cluster_time_limit=-1` to 5000 ms.
For a non-seekable output or `live=1`, it uses 32 KiB and 1000 ms instead.
These defaults apply independently to each omitted limit.
[FFmpeg 9.1 initialization](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavformat/matroskaenc.c#L2739-L2755)

With the default `dash=0`, FFmpeg checks whether a cluster has exceeded either
threshold when processing the next packet. A video keyframe can also start a
new cluster once the current cluster exceeds 4 KiB. An input DASH manifest
does not enable the output muxer's `dash` mode.
[FFmpeg 9.1 cluster decisions](https://github.com/FFmpeg/FFmpeg/blob/n9.1/libavformat/matroskaenc.c#L3226-L3247)

For earlier media writes during a download, try `--mux-option cluster_size_limit=131072`
on the curl CLI or pass `{"cluster_size_limit", "131072"}` in the mux option array.
A cluster can exceed 128 KiB by a packet and container overhead. Smaller clusters
increase overhead. The first media write goes to the staging file and the downloader
publishes the final file after the trailer and successful close.
