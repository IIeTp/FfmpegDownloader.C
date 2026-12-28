# FfmpegDownloader.C

C23 library for downloading prepared media plans into RAM and remuxing them with stock FFmpeg. The application prepares the plan and supplies the HTTP transport.

## Download and mux

- Parse HLS or DASH in the application, select and order tracks, then submit an `fmd_plan` to `fmd_run`. The core accepts resolved segment URLs and byte ranges, timescales and presentation offsets, and continuous groups with their initialization resources. One physical input can supply multiple selected logical tracks.
- With a single physical input the caller demuxes and submits packets directly while downloads continue. For separate single-track MP4 inputs within one continuous group, each reader hands off up to 32 packets at a time, stopping at 256 KiB or before waiting for more data. The first packet is passed immediately. Other readers hand off one packet at a time. The mux loop writes eligible packets by DTS and uses FFmpeg's interleaver. Initialization changes start a new demux context. Ranged fMP4 media with absolute offsets is mapped into the demuxer's virtual byte positions.
- Subtitle tracks default to SubRip, matching the C# streaming options. Set `subtitle_codec` to `"copy"` to preserve the source packets, or choose a stock FFmpeg text encoder such as `webvtt` or `ass`. Use a codec supported by the selected container. For example, MP4 accepts `mov_text`, while SubRip and ASS are available in Matroska. Prepared raw SubRip inputs can use `FMD_INPUT_SRT`.
- The scheduler compares pending demands by their original queue positions, including requested predecessors. It then selects initialization and regular work. Regular A/V work uses the projected end of assigned segments in the manifest timeline and the accepted A/V clock as a tie-break. With no usable timeline it uses the completed fraction and catch-up budget. The rolling window is tied to parallelism and the consumed prefix. On timed multi-input plans, each completed audio-only fMP4 fragment of up to 320 KiB awaiting consumption can make room for one more request. Demand can bypass the window. Active transfers keep their slots.
- With one fMP4 video input and separate audio inputs, the scheduler estimates extra space while there is more video to assign. It charges the mean eligible audio size per extra position and estimates video from the largest known clear fMP4 fragment. The usual allowance is 16 MiB. The regular audio allowance still applies if larger.
- When the reader consumes the largest fragment, the scheduler uses the largest known size still pending. This prevents a long opening segment from affecting the entire recording. If no sizes are known, the regular allowance applies. To limit work under the session lock, rescanning a backlog of more than 40 descriptors is deferred until only 40 remain.
- With at least four slots and video occupying at least half the window, the scheduler can count just the pending video beyond that share, including the next request as video. If half a window of video would exceed 16 MiB, this adjustment requires at least two full windows of video fragments in the input and uses 32 MiB for the estimate. Initialization segments are excluded. For example, with 20 slots the larger allowance requires at least 40 video fragments.
- Extra positions are capped at one additional window and at 20. With 20 slots, up to 40 media segments can be pending while only 20 transfer at once. These estimates do not bound total memory. Later video fragments can be larger.
- The regular allowance uses up to 320 KiB at the mean eligible audio size, capped at half a window and ten positions. With 20 slots this allows up to 30 outstanding media segments at a 32 KiB mean or 24 at 80 KiB. This rule also covers unknown video sizes and plans with several video inputs.
- Multi-input downloads reuse full-size 64 KiB blocks within one session. At most 512 idle blocks (32 MiB of payload capacity) are kept while downloads are in progress. Blocks are allocated on demand and released after the workers join. Smaller allocations and single-input runs bypass this cache. Progress counts the media bytes still retained by inputs.
- A unique staging file holds muxed output. The final name is published after all downloads, the FFmpeg trailer, and file close succeed. The plan selects overwrite policy, Matroska/WebM/MP4/MOV, and output metadata.

The optional progress callback receives ordered events with a session ID and sequence number. Input snapshots include the active demand and generation, ready and consumed prefixes, assigned and completed counts and retained payload bytes. Track snapshots include the mux-accepted time and EOF. Snapshot pointers are borrowed for the callback. Reading bytes from AVIO and accepting a packet in the interleaver are separate from publishing the result.

`fmd_progress` also reports transferred bytes, total bytes when known, percent, average and current download speed, and the resolved output path. Use the availability flags for optional metrics. `FMD_COMPLETED` confirms the file was published.

An empty optional subtitle track is omitted before execution. Progress snapshots use `input_indices` and `track_indices` to map compacted or reordered arrays back to the supplied plan. A null mapping means the corresponding array keeps its original indices. Request and dispatch indices still refer to the supplied plan.

## Profile the manifest pipeline

With a POSIX test build, enable `FMD_BUILD_MANIFEST_ADAPTER` and optionally `FMD_BUILD_CURL_TESTS`.
The `manifest-memory` runner preloads generated resources before timing `fmd_run_manifest`.
It exercises the regular receiver callbacks, streaming byte ranges and staged file publication.
For DASH, configure MPDParser.C as described below. Use `--kinds hls hls-fmp4` for HLS only.

```sh
python3 tests/manifest_bench.py --cli build/manifest-memory --reference baseline/manifest-memory --runs 7
python3 tests/manifest_bench.py --cli build/manifest-memory --avc --workers 4 --delay-us 250 --progress
python3 tests/manifest_bench.py --cli build/manifest-memory --avc --workers 20 --reference-workers 8 \
    --progress --source-MBps 60 --request-ms 20 --source-chunk-kib 64 --container matroska
python3 tests/manifest_bench.py --http --cli build/ffmpeg-downloader --reference baseline/ffmpeg-downloader \
    --avc --workers 20 --container matroska --source-MBps 60 --request-ms 20 --samples results.csv
```

Set `FMD_TEST_FFMPEG_DIR` to the runtime library directory. The script alternates build order
and compares packet hashes, PTS, DTS and durations after warm-up and at the end.
For two or more pairs it also reports the median of candidate minus reference times,
the median absolute deviation (MAD) of those differences, and the number of pairs where
the candidate took less time. Negative differences mean shorter times. The CSV `order`
column gives each build's position within its pair, starting at one.
Use `--reference-workers 8 --workers 20` to compare parallelism on the same build with
the same response mode. An explicit `--reference` can still select a different executable.
The CSV records the actual setting for each run. With `--startup`, each trace is checked
against its own concurrency limit. With neither reference option, the benchmark compares
whole responses to validated ranges. Timings include output I/O.
For long recordings, set `--runner-timeout 180` to allow each downloader process
up to three minutes, including warm-up runs. The default is 60 seconds per process.
This benchmark timeout leaves the client's HTTP and retry settings unchanged.
Use `--progress` to enable progress callbacks on both sides of a comparison.
The CSV column `progress` records 1 when enabled and 0 otherwise. In HTTP
mode both curl runners need `--progress-summary` support. This CLI option
prints the event count, completed and total segment counts, and downloaded
bytes once on success. The memory runner uses an empty callback. With tracing,
`progress.snapshot` measures copying the input and track state under the
session lock and `progress.callback` measures the observer outside that lock.

In both memory and HTTP mode, `--source-MBps` sets the shared source speed in
decimal MB/s (default unlimited), `--request-ms` adds latency before each response and
`--source-chunk-kib` selects the size of each source delivery (default 16 KiB).
These settings apply only to the fixture source. The downloader remains
unlimited. Memory mode reserves link time per chunk across all workers and
sleeps outside the reservation lock. Its CPU time includes simulating this link,
with no network stack or TLS. In memory mode `before source ms` and
`after source ms` are relative to entry and return of `fmd_run_manifest`,
excluding fixture loading. Both memory runners must support the requested
options. Omit them to use the original unpaced runner interface.

The HTTP mode uses a loopback server and includes CLI startup and runtime loading. Its CPU metric
counts the client process only. Without `--startup`, HTTP runs also report system CPU
time, minor page faults and voluntary and involuntary context switches for the client.
System CPU time is included in total CPU time. These counters require no tracing build.
With `--progress`, the same HTTP and HTTPS timings include `segment bytes`
from the final progress event and `end-to-end MB/s`. This divides the segment
payload, including initialization, by the full CLI wall time in decimal MB/s.
Manifest requests and file publication take time but add no segment bytes.
Use `--startup` for separate transfer and publication rates from the trace.
Use `--https` for the same loopback benchmark with TLS. This needs the `openssl`
executable and curl test clients with `FMD_TEST_HTTPS_CA_FILE` support. Before warm-up,
the benchmark creates a temporary certificate for 127.0.0.1. Only the child clients
receive the certificate path. Hostname and peer verification stay enabled and the
system trust store is unchanged. The temporary directory is removed after the runs.
The CSV `transport` column records `memory`, `http` or `https`.
With `--https --startup`, each sample reports the median and maximum time
from TCP connection to TLS setup, using curl's connection timestamps. Reusing an
existing connection contributes no handshake sample.
Try 10, 30 and 60 for a speed sweep. HTTP mode also supports `--connection-ms`
for the first response on each connection and `--manifest-delay-ms` for playlists.
For relative playlists, `--response range` serves HTTP 206 with a strong ETag,
`--response untagged` omits the ETag and `--response whole` returns HTTP 200
for an open-ended probe starting at byte zero. Explicit bounded ranges still work.
With two builds, both use the same mode unless `--reference-response` overrides it.
For generated inputs, `--segment-ms 4000 --stereo-kbps 160` exercises four-second fragments
and stereo AAC at 160 kbit/s. The default uses two-second segments and mono AAC. The
generator uses 30 fps by default. Choose a rate with `--fps` and a segment
duration that corresponds to a whole number of video frames. For example,
`--fps 48 --segment-ms 2000 --b-frames 3 --avc` generates H.264 with 96 frames
per full segment.
Use `--kinds hls-fmp4 --hls-interleave 4 --avc` to generate one fMP4 playlist with
interleaved H.264 and AAC samples. A value of zero groups each track's samples.
Use `--hevc` to generate HEVC with B-frames or `--av1` for AV1 in fMP4.
The optional profile tests `manifest-hevc` and `manifest-av1` use libx265 and
libsvtav1, respectively. If needed, set `FMD_TEST_HEVC_ENCODER` or
`FMD_TEST_AV1_ENCODER` to the path of a separate FFmpeg executable for fixture
generation. This leaves the downloader's FFmpeg runtime unchanged.
For generated AV1 with `--profile`, the benchmark checks the source frame
count and compares decoded SHA-256 frame hashes against the warm-up output
outside the timed runs. This extra check uses the fixture encoder or the
selected FFmpeg executable with libdav1d or libaom-av1, rawvideo and
framehash support. The benchmark reports when it skips the check.
For clear fMP4 with a single H.264, HEVC or AV1 video stream, the reader can supply
a missing common frame rate when 20 indexed DTS intervals match the declared average.
This applies to 15, 24, 25, 30, 48, 50, 60 and 120 fps, plus 15000, 24000,
30000, 48000 and 60000 divided by 1001. Shorter indices and inconsistent
intervals use regular probing.
For any of those video codecs, a single additional AAC stream is supported when
its first indexed packet precedes the end of that span. If audio only begins
later in the fragment, the reader leaves frame rate detection to FFmpeg.
FFmpeg still checks stream parameters in both cases.
Use `--delay-us 4700` to add 4.7 ms per chunk on each connection independently of the shared link.
Use `--source-chunk-kib 64` to simulate larger bursts.
To stall one HTTP or HTTPS response after its first chunk, add
`--kinds hls --pause-segment playlist0.ts 500` for a 500 ms pause. For generated
DASH and HLS/fMP4 fixtures the first video segment is `chunk-stream0-00001.m4s`.
Use a file larger than one server chunk that all selected manifests request.
The server pauses outside the shared link lock, leaving other responses free to
advance. The same pause applies to both runners, including warm-ups. Each run
checks that the pause occurred. Sample CSVs include the filename and delay.
With `--source-MBps` above zero, each measured run records how many response
body bytes and chunks the source scheduled, including playlists and initialization.
`source busy ms` is the sum of those reservations at the selected rate.
`source gap ms` counts time between reservations with no data scheduled on the
shared link, including any gaps for requests, connections and server scheduling.
It excludes time before the first reservation, time after the last and pauses
between runs. These timings describe the source schedule. Actual delivery and
file publication can finish later.
For HTTP whole-process measurements, `before source ms` runs from CLI launch to
the first body reservation, usually for the manifest. `after source ms`
runs from the end of the last reservation until process exit. This includes
any remaining network delivery, mux work and shutdown. Together with the
busy and gap times these account for the entire wall time. Both extra columns
are omitted with `--startup` because that mode excludes trace export.
The transport may deliver one server write in several callbacks. The memory runner
uses the configured source chunk size, with a default of 16 KiB.
With a single input starting directly with media, such as a transport stream playlist,
the scheduler can dispatch the first segment while it starts the remaining workers.
That segment can reuse the playlist connection. Other requests can start before its
response arrives. Live runtime settings keep the original worker startup sequence.
With at least two slots, a timed, clear fMP4 video input starting with an
initialization segment can queue the first two requests before starting the
workers. This includes a single playlist carrying both video and audio.
With separate video and audio inputs in that order, each starting with an
initialization segment, the scheduler can queue four requests with at least
four slots. In both cases the first video fragment goes to the front of the
worker queue if selected in the batch. It can reuse a manifest connection
while initialization requests run in parallel. FFmpeg reads initialization
data first.
The scheduler still reports dispatches in plan priority order. Actual HTTP
request order depends on worker scheduling. Live runtime settings skip this step.

The [curl adapter](#optional-libcurl-transport) reuses up to 32 idle easy handles
between bursts and shares connections across HTTP/2 streams. Segment parallelism
limits active fetches independently of connection reuse.
For FFmpeg comparisons, pass `--reference-runtime` with the reference build's shared library
directory. A single executable built for both ABIs can be used as both runners. The same
`ffprobe` checks both outputs. Use the same filesystem and Release builds with tracing disabled
for wall and CPU comparisons. `--samples` writes all measured pairs to a new CSV.

FFmpeg releases can handle AAC priming differently. For generated fMP4 and MPEG-TS fixtures
remuxed to Matroska, supply `--reference-ffmpeg /path/to/old/ffmpeg` along with
`--reference-runtime` and `--ffmpeg /path/to/current/ffmpeg` to validate each output
against its own stock FFmpeg remux. This checks exact timestamps and durations within
each version and packet hashes across versions. Video metadata, including the codec
configuration hash, must match each release's stock remux. The configuration hash
can differ between releases, as with HEVC from MPEG-TS. For MPEG-TS the benchmark joins the
local segments in playlist order outside the timed runs and uses FFmpeg's nonseekable
pipe input. The default compares outputs directly.
The `manifest-ts-timing` test checks one and 20 workers against the local FFmpeg
with `--kinds hls --prefer-avc --b-frames 3 --stereo-kbps 192`. The `--b-frames`
option sets the maximum number of consecutive B-frames in generated video except AV1.
The `manifest-ts-aac` and `manifest-ts-aac-44100` cases use 48 fps with mono
AAC at 48 and 44.1 kHz. Set `--audio-hz` to change the generated sample rate
(default 48000). The MPEG-TS probe can finish before FFmpeg fills the initial
AAC packet durations. For complete, single-frame ADTS packets with 1024 samples
and a matching sample rate, the reader can continue a known timestamp. It rounds
the frame duration down in the 90 kHz clock as libavformat does when filling
initial durations (1920 ticks at 48 kHz, 2089 at 44.1 kHz). It preserves
supplied timestamps and resets this estimate at epoch boundaries.

For diagnosis, configure a separate build with `-DFMD_PROFILE=ON` (Clang or GCC on POSIX).
Set `FMD_PROFILE` to a new CSV path when invoking either runner. The default build omits these hooks.
At mux startup, `runtime.avformat_version`, `runtime.avcodec_version` and
`runtime.avutil_version` record the version integers returned by the loaded
libraries in the CSV status field. The report displays major, minor and micro
numbers. These identify the libraries in use even when a single runner supports
several FFmpeg ABIs. Older traces lack this information.
Run `manifest_bench.py --startup` with profiling builds to compare the time from the first segment
request to the first video read, first packet submitted to FFmpeg, first media write and
start of file publication. The media write marks the first nonempty staging file write
callback after packet submission. Matroska can buffer an entire cluster until the next
keyframe or the trailer. The callback does not measure storage durability.
The profile report counts packets and bytes submitted through the call that
triggers the first media write. It also measures how long the mux thread
waited for packets or segment blocks since its first submission. Concurrent
waits on reader threads are excluded from this figure.
The `written by download %` column counts the share of staging bytes written by the end
of the last segment download. It counts writes from the first packet submission onward,
including trailer writes and rewrites. A callback spanning the end of the download counts
as a later write. This measures output activity and can differ from the final file size.
`written at half %` gives the same share at the first receive callback that brings
the total to at least half the incoming segment bytes. This includes initialization
data, retries and all inputs. Callbacks count at entry. The `midpoint lag ms` column
shows how much later the write callbacks reach half their total bytes. A negative
value means that the output reached its midpoint first. If receipt times are missing,
both columns show -1. The trace report also shows this comparison with `--by-concurrency`.
These times exclude CSV export. Separate metrics cover planning and the times from the
manifest request to the first submitted packet and to the start of file publication.
With HTTP, `first video connections` counts new connections opened by the first
request for the first video media segment. Zero means no new connection was opened.
`first video TTFB ms` measures time to the first response byte for that request.
A value of -1 indicates unavailable data. The separate `new connections` count
covers the entire run, including manifest requests.
For each HTTP build, the startup summary also groups runs by whether the first
video request reused a connection or opened at least one. Each group shows
the number of runs, median TTFB and median time from manifest to first packet.
Missing connection counts remain in the denominator only. The TTFB median
uses the available times in the group. These groups can differ in size and
their medians are independent of the paired comparisons.

The report also shows segment throughput through the last
download and up to publication, the remaining time after downloads, concurrent segment
fetches and peak segment buffer allocation. Generated fMP4 fixtures place initialization before media.
The trace report splits time after the last download into muxing, download shutdown
and closing the staging file. It counts only the portion of each operation before
publication and after that download. The mux breakdown includes output I/O, packet
waits and trailer writing. Trailer time includes its own output I/O.
In `--startup` comparisons, `tail output I/O ms` counts only the time inside
write callbacks in this interval, including partial overlap with the last download.
`tail packet wait ms` counts waiting for a reader to supply the next packet.
With a single input the mux thread reads directly, so this wait is zero.
`tail trailer ms` includes the trailer's write callbacks, which also count
toward output I/O. `tail shutdown ms` covers the download shutdown call.
The `video tail read bytes`, `video tail read %` and `video tail segments`
columns measure how much input zero still has to supply to FFmpeg when
all segment downloads finish. They count copies that start at or after
the last `download.segment` ends, their share of all AVIO copy bytes on
that input and the number of distinct segments they touch. Copies already
in progress and bytes already inside FFmpeg are excluded. The profile report
shows each input separately with `--by-concurrency`.

In the same report, the breakdown after the last download shows how long
each input spent in `av_read_frame`, including time copying input bytes and
waiting for segments. Packet submission time includes output callbacks
triggered by the muxer during those calls. Trailer writes are counted
separately. Reads on different threads can overlap each other and the muxer,
so adding the rows can exceed the elapsed time until publication.

`staging write calls`, `mean write KiB` and `staging write ms` cover nonempty
output callbacks on the mux thread from the first packet submission onward.
They include trailer writes and header rewrites, and exclude the initial header.
One cluster can span several callbacks. Callback time measures `fwrite` and
does not include subsequent flushing or closing of the file. The report
and `--startup` also show median, nearest-rank p95 and maximum duration
per callback. `slow write share %` measures the fraction of total callback
time spent in the slowest 5% of writes, rounding the call count up.
A single write therefore accounts for 100% in a one-write run. If total
callback time is zero, the report omits the share and the CSV uses -1.

The `to first write` columns count packets and their bytes submitted up to
and including the call that triggers the first media write. The wait column
counts the time the mux thread spent blocked on packets or segment bytes
after the first submission and before that write. This separates time
waiting for more input from time spent on other work while filling a cluster.
Packet bytes exclude container overhead and can span multiple clusters.

To compare Matroska cluster sizes, run the same profiling build twice per pair.
The candidate below asks FFmpeg to close clusters after about 128 KiB. Smaller clusters
can bring the first media write forward and increase container overhead. Omit the
option in normal use to retain the FFmpeg default.

```sh
python3 tests/manifest_bench.py --https --cli build/ffmpeg-downloader --reference build/ffmpeg-downloader \
    --avc --workers 20 --container matroska --source-MBps 60 --request-ms 20 --startup \
    --source-chunk-kib 64 --progress --candidate-mux-option cluster_size_limit=131072 --runs 7
```

To compare two builds with the same cluster size, also pass
`--reference-mux-option cluster_size_limit=131072` to the benchmark.
Pass `--mux-option cluster_size_limit=131072` to the curl CLI to use that setting for one download.
See [when FFmpeg 9.1 writes a cluster](docs/matroska-mux-options.md#when-ffmpeg-91-writes-a-cluster)
for the thresholds on seekable files and the effect of video keyframes.

The trace report measures HLS and DASH planning from the first manifest operation.
It separates elapsed time fetching playlists and indexes from time outside those requests.
Concurrent requests count once, with the overlap and peak request count shown separately.
The milestones include the elapsed time from manifest start to the first segment request,
first packet, first media write and start of publication.

The report counts new connections from libcurl, measures how much output I/O overlaps
fetches, and shows how often packet and segment waits coincide. For the longest reader
waits, it includes the largest time to first byte (TTFB) for that segment and the
number of connections opened by that particular request, when available.
Successful segments also show the accepted payload divided by the worker's
elapsed time, including retries and backoff. The reader's blocked time is
split at publication of the first block in memory. A long wait after that
point can indicate slow delivery even with a short TTFB. Run with
`--segment INPUT ORDINAL` to see each request, including retries. The libcurl lookup,
connect, TLS, first byte and total times are cumulative microseconds from request
start. Adding them would double-count time. Concurrent waits on separate
threads are counted once for these overlap measurements. Input AVIO byte counts distinguish
opening the demuxer, probing stream information and reading packets. Each byte counts when
copied from a segment, including data FFmpeg buffers for later use.
The report separately counts bytes returned by the input callback to the
current AVIO buffer (`io.read`) and to a destination outside that buffer
(`io.read_external`). External reads can skip an intermediate FFmpeg copy.
The callback still copies from segment memory. A negative callback status
includes FFmpeg's end-of-file code.
For each separate reader the report groups packet preparations by handoff.
It counts the partial batches passed to the mux thread before waiting for
data or returning from the last read. A reader can hand off multiple batches
in a single `reader.fill` call. On a successful run the combined packet and
byte counts should match the submissions from that input. A single physical
input runs on the mux thread and has no handoffs.
Fetch counts use a common interval from the first segment attempt to the end of the last
one, so mean activity per input adds up to the overall mean. Peaks can occur at different
times. The report splits activity at the last segment dispatch to show how much of the
download was spent finishing already assigned requests.
Add `--by-concurrency` to `tools/profile_report.py` to see the total body
bytes and elapsed time for each number of active segment fetches. The report
counts a chunk at the start of its receive callback, including data from retries.
Fetch time includes waiting for the server to respond. Short intervals can
show large bursts. Compare sustained intervals and confirm changes in worker
count with paired downloads on the same source.
For each input, the report totals the bytes received before the first packet
submission. It identifies bytes from segments with no AVIO copy started by
then. The count includes initialization data and retry traffic. A segment
with even one earlier copy contributes only to the total. This measures
how much traffic reached segments still awaiting their first read.
The mean byte delay per input measures the time from the start of a receive
callback to the end of block publication, then to the start of the AVIO
copy. The second interval includes waiting for the reader to reach data
downloaded ahead of time. These intervals overlap across bytes. For each
stage the report weights timestamps by the number of bytes, so callback,
block and copy boundaries can differ. The report shows coverage and only
includes successful segments whose received, published and copied totals
all equal the final size. A retry that discards data or a partial read
excludes that segment. The benchmark's `--startup` summary reports these
two byte-weighted means for input zero as `video receive to publish ms`
and `video publish to AVIO ms`. This includes audio on a combined input.
If `video matched bytes` is zero, both delays are -1.
For each of the five segments with the most reader wait time, the report
also splits bytes received on that input during its waits. It distinguishes
the requested segment from later and earlier ordinals. Each callback counts
at its start, including retries. A wait includes its start and excludes its
end. Other inputs have independent readers and are counted separately.
The same option splits each input's packet bytes into three groups. A packet
can reach FFmpeg before its own segment fetch returns, between that return
and the last fetch in the run, or after all fetches. The report uses the start
of each successful submission with a known, successfully downloaded source
segment. The final attempt defines the fetch end, so the first group includes
retry gaps. Matroska may buffer these packets before writing a cluster.
For each track, `--by-concurrency` measures the time from the end of packet
preparation to the start of submission. It reports the median, 95th percentile
and maximum. At the end of the last download worker's segment, the report
splits pending packets and bytes by whether preparation had already finished.
Events exactly at the boundary count as later. These numbers include packets
without a known segment. They require a complete ordered match between a
track's preparations and successful submissions by byte count and segment.
The longest gap between staging writes runs from the return of a nonempty
output callback to the start of the next one, after the first media write.
It includes submissions that trigger the next write. The report counts
only input waits on the mux thread during the gap. A cluster can span
several callbacks, and the trailer may rewrite metadata. The benchmark's
`max write gap ms` is -1 when there are fewer than two such writes.
Scheduler snapshots at dispatch and before waits show the slot limit, occupied
slots, assigned media awaiting consumption and buffered small audio fragments.
Slots remain occupied until the scheduler processes a completion, including
time spent on retries. The HTTP activity counts only time in the transport.
The report uses elapsed time to weight the averages during full-window waits.
It also shows when the mux thread waits for packets while at least one
reader waits for segment data. With one input, the equivalent is waiting for
bytes during a packet read on the mux thread. Overlapping waits count
once. The breakdown shows how much coincides with a full scheduler window,
the mean number of active fetches then, and how much occurs after the last
dispatch. These overlaps do not establish which request caused the stall.
Peaks refer to the recorded snapshots. Use `--segment` to see the snapshot
for an individual dispatch.
The benchmark's `--startup` table includes video input wait time (input zero,
including any initialization), scheduler window wait time, peak pending media
and mean free slots during window waits. These waits can overlap. A free-slot
mean of -1 indicates no window waits or a trace without slot counts. Older
traces also report -1 for peak pending media.
Across all inputs, `segment waits` counts waits for payload data. The subset
`repeat waits` immediately follows another wait for the same input and segment
under the same parent on the same thread, with no intervening operation
apart from optional mutex diagnostics. This includes timed cancellation polls. The report breaks these counts down
by input. Traces without event or parent IDs give -1 for repeats.
When the caller reads a single input, it polls cancellation every 50 ms
while waiting for segment data. `segment timeouts` counts waits that the OS
reported as timed out. `repeats after timeout` counts those followed by
another wait for the same data. The reader can also resume with data after
a timeout. For `wait.segment`, CSV status 2 records a timeout, 1 any other
return and 0 an older trace with no distinction. Unknown counts appear as -1.
The mux thread also waits for reader threads to open their inputs and
provide packets. For `wait.reader_open` and `wait.packet`, status 2 means
the 50 ms timer expired and 1 means the wait returned without a timeout.
The `mux waits` and `mux timeouts` columns cover both operations. The timeout
count is -1 when any of these events lacks status information.

With `--by-concurrency` the report shows the longest interval between the end
of one nonempty receive callback and the start of the next within a single
fetch on each input. A retry starts a new interval sequence. The gap can
include server, transport and scheduling delays. For input zero, `--startup`
records its length in `video body gap ms`, the overlap with reader waits for
that segment in `video gap wait ms` and bytes received on that attempt before
the gap in `video pre-gap bytes`. `first write before gap end` is 1 if the
first media write started before delivery resumed, including writes before
the gap began, and 0 otherwise. All four values are -1 without two nonempty
callbacks in a single fetch.
The longest gap can occur while FFmpeg is still reading earlier segments.
`video blocking gaps` counts intervals that overlap a wait for the same
segment. `video blocked in gaps ms` adds those overlaps and
`video worst gap wait ms` takes the largest overlap for any one gap, summing
multiple waits within that gap first. These three values are zero when no
overlap is observed. The report identifies the segment and byte count for
the gap with the longest reader wait.
Before any reader runs, the session can be waiting for the first usable media
on any input. `waiting for first media ms` measures this session-wide wait.
`video gap during startup ms` is its overlap with the longest gap on input zero.
An overlap indicates concurrent events. Another input can be the one that
allows the mux to start. Missing wait or gap information gives -1.

The longest pause on one input can coincide with data arriving on another.
With `--by-concurrency`, the report also finds the longest gap **across all
inputs** between nonempty segment receive callbacks. Overlapping callbacks
form a single interval. The first of equally long gaps wins. The measurement
excludes time before the first callback and after the last.
`--startup` reports its duration in `max receive gap ms`, the time-weighted
number of active segment fetches in `gap mean fetches` and the time without
any active fetch in `gap without fetch ms`. The two columns `gap reader wait ms`
and `gap window wait ms` show how long at least one segment reader waited for
data and how long the scheduler waited for space during that gap. Each
column counts overlapping waits once. All five values are -1 when there is
no positive gap. Socket buffers can still be filling during a receive gap.

The three `video open+probe` columns count bytes copied into FFmpeg, total
elapsed time, and time blocked on segment data within `ffmpeg.open` and
`ffmpeg.probe` for input zero. They include initialization, read-ahead and
repeated opens after a stream change. The wait is part of the elapsed time.
A missing operation history for the input gives -1. The profile report
shows this breakdown separately for every input.
For input zero, `before own fetch %` reports the share of located packet
bytes submitted before their own fetch ended. The share submitted after the
last fetch across all inputs appears under `after last fetch %`. Both values
are -1 when no packet bytes could be matched to a fetch. A single input can
carry both video and audio.
For the same input, `pre-packet bytes` sums segment receive callbacks that
started before the first packet submission. `unread at packet %` gives the
share received for segments whose first AVIO copy had yet to start. Both
values are -1 when no early payload was recorded.
For each reader, it measures the time spent waiting for a segment while blocks
were allocated to later segments of the same input. It reports the largest such
allocation and the segment the reader was waiting for. This counts block capacity
including headers and unfilled space. Idle spare blocks are excluded.
With `--by-concurrency` the report also shows waits with later segments
already downloaded but unread. It counts whole payload bytes from successful
worker completion to the first AVIO copy on the same input. A segment read
while downloading or without a recorded first copy contributes nothing.
Each interval counts once even when several later segments are ready.
The report also shows time-weighted mean block capacity in use and, when
available, capacity including idle spares. Both averages cover the interval
from the first segment worker starting a request to the last download ending.
These figures exclude FFmpeg, transport buffers and the trace itself.
For each input, the report breaks down the first block of each segment into worker
start to first body bytes, first bytes to publication in memory, and publication to
first read. These medians include initialization segments and any retry delays.
The reader stall breakdown counts just the blocked intervals for each input.
It splits each wait at worker start, the first nonempty body callback and the
first block publication. Later waits for more blocks count under `after first block`.
Segments with missing milestones count under `unknown`. Waits on different
inputs can run concurrently.
The same waits are grouped by the enclosing FFmpeg operation. Compare
`ffmpeg.probe` with `ffmpeg.read` to distinguish waiting for stream
information from waiting while reading packets. The values exclude time
spent processing data. A wait outside FFmpeg appears under `other`.
The response mode describes eligibility for early reading. `range` has a strong ETag,
`untagged` lacks a strong ETag, `whole` is HTTP 200 and `buffered` covers inputs that
require buffering regardless of the response, such as initialization segments.
The actual read can still occur after the download has finished.

```sh
FMD_PROFILE=run.csv FMD_PROFILE_PACKETS=1 build/ffmpeg-downloader output.mkv --hls "$URL"
python3 tools/profile_report.py run.csv --segment 0 1 --trace timeline.json
```

The report uses zero-based input, segment ordinal and track indices. CSV indices start at one
and zero means unknown. For MPEG-TS and MP4, a packet is linked to the segment containing
FFmpeg's reported source position within that demux context. This locates the start of the
packet or PES, even if the reader has advanced. Packets may span segments. Missing positions
stay unassigned. For each track, the first packet submission time is measured
from the first segment request. With packet positions enabled the report
also shows the byte offset within that segment if the position falls inside
the copied range. Each new demux context resets the virtual byte count.
Thread times overlap. Self time excludes nested events on the same thread.
For each segment, `transport.fetch` reports the HTTP status when supplied, bytes accepted during
that call and the previously accepted offset relative to the segment. `transfer.attempt` includes
response validation. `wait.retry` measures actual backoff, summed across workers in the report.
The maximum per-track submission gap runs from one write return to the next call for that track,
including time spent on other tracks. `FMD_PROFILE_PACKETS=1` adds packet timestamps and DTS checks.
For mapped tracks, each successful `ffmpeg.read` records the original PTS, DTS,
duration, time base and byte position before timing corrections. The report
counts missing PTS, missing DTS and nonpositive durations per track. Compare
these rows with `ffmpeg.write` to see the timing submitted to the muxer.
Use `FMD_PROFILE_CPU=1` for CPU time on nested events. Sampling CPU clocks adds per-event overhead.

To investigate contention, set `FMD_PROFILE_LOCKS=1` together with `FMD_PROFILE`.
For each explicit FMD mutex acquisition, the POSIX profiling build first tries
the mutex without blocking. A busy result triggers the usual blocking call.
The `mutex.acquire` row identifies the calling function and inherits the
current input, segment and track when available. Status 1 means the first
try found a busy mutex. The report groups acquisitions by thread role and
function, with total and longest elapsed time for busy acquisitions.
These durations include the initial try and can overlap across threads.
Reacquisitions inside condition waits are part of the wait itself.
Leave this diagnostic off for throughput measurements. It changes lock
timing and uses extra trace space.
The report shows how much each input retains at the combined buffer peak, each input's own
peak and the five largest segments at the combined peak. Allocation sizes include block headers
and, in tracing builds, two source indices. Shared initialization blocks count once against
their original request until the last reference is released. The peak for active payloads
counts blocks until their last reader releases them. The storage peak also includes blocks
kept for reuse. Traces distinguish assignment and release (`buffer.alloc`, `buffer.free`)
from system allocation and disposal (`buffer.reserve`, `buffer.discard`).
The report separates outstanding payload allocations from the overall process high-water mark
(Linux or macOS), which includes preloaded resources and the trace itself. Traces are held in memory until exit
(default 128 MiB, configurable via `FMD_PROFILE_LIMIT_MIB`). Packet timestamps, queue snapshots and HTTP
details use space in the same budget only when recorded. At exit the CSV exporter requests
a separate 128 KiB stdio buffer and falls back to default buffering if needed. Use a new path
for each run. The exporter preserves existing files and reports a path conflict on stderr.
The report rejects incomplete traces.

## Supply the transport

Set `plan.transport` to an `fmd_transport` with your own synchronous `fetch` function and context. It may use any C downloader that meets the URL, byte range and cancellation contract. Calls can overlap up to the configured parallelism. A zero plan value selects four slots. Supply a runtime snapshot callback for live slot and bandwidth changes and optionally subscribe/unsubscribe callbacks for immediate notification.

For a complete buffered response, the transport can verify it and deliver the bytes through `receiver.write`. To enable early reading and validated resume, report the status, range, effective URL, length, ETag and Retry-After through `receiver.begin` before writing. Propagate receiver failures and poll `receiver.is_cancelled` when a server stalls. Keep all request and receiver pointers within the call. A successful fetch means the response body has arrived in full. An open-ended request has `has_range=true` and `range_length=0`. A `probe_range` request may try `Range: bytes=0-` and use a 200 response from that same request.

The core retries ordinary transient segment failures within the configured budget. Gateway statuses 429, 502, 503 and 504 hold the same slot until recovery or cancellation. Retry-After can increase the delay. After publication, a retry continues from the exact offset only with a verified strong ETag and matching effective resource and response range. Validated MPEG-TS and fMP4 ranges can be read before the response completes. The fMP4 reader relocates offsets with a bounded header buffer. Equivalent initialization requests within an input share the same immutable blocks. A fallback resolver runs on a download worker and receives the source error, zero-based attempt and cancellation check. It returns a replacement request or a null URL to decline. Keep replacement URL and metadata alive until the segment operation ends.

Session, input and segment HTTP metadata is merged in that order. Header names are case-insensitive and cookie names are case-sensitive. Cross-origin fallback drops inherited metadata and applies explicit replacement credentials. Custom transports must scope credentials on redirects they follow.

Set `plan.http_options` for the HTTP proxy, User-Agent and TLS verification policy. The request exposes those settings to the selected transport. Defaults are no configured proxy, `aria2` and TLS verification enabled. An explicit `runtime_override` can set concurrency and bandwidth independently of live settings for this invocation. Standard errors omit transport diagnostics. The caller can opt in with `enable_sensitive_diagnostics`.

A contradictory successful response returns `FMD_RESPONSE_DATA_ERROR`. A valid response that ends early remains eligible for transport retry. An invalid initial runtime snapshot is reported before staging the output.

Use `fmd_validate_plan` to check a prepared plan before any network or output I/O. The execution call borrows the plan, strings, transport, and context until return. It joins all workers before returning, including after failure or cancellation. The application owns the transport's initialization and disposal. See [the C API](include/ffmpeg_downloader.h) and [the libcurl-free transport test](tests/core_contract.c).

Adjacent segments with the same `sequence` share a demux group. Put any initialization segment first in its group. The first segment can override the input's default format with `has_group_format` and `group_format`. An explicit `FMD_INPUT_AUTO` probes the group's bytes. Alternatively, set `group_demuxer` to an exact lowercase stock FFmpeg name supported for direct media input through custom AVIO (`mov`, `mp4`, `mpegts`, `webvtt`, `srt`, `ass`, `matroska`, `webm`, `aac`, `mp3`, `flac` or `wav`). FFmpeg receives the group's bytes from RAM. Nested URL opens are rejected.

### Optional libcurl transport

Enable `-DFMD_BUILD_CURL_ADAPTER=ON` and link the CMake target
`ffmpeg_downloader_curl` for a ready-to-use transport. This also builds
the manifest adapter. The core library and its ABI remain independent of
libcurl. Applications that supply their own `fetch` control their HTTP
version and connection pool themselves.

| CLI `--http-version` | C option | Request policy |
|---|---|---|
| `auto` (default) | `FMD_CURL_AUTO` | Negotiate HTTP/2 over HTTPS when available. Use HTTP/1.1 for plain HTTP and when the server or libcurl lacks HTTP/2 support. |
| `1.1` | `FMD_CURL_HTTP_1_1` | Use HTTP/1.1 with parallel, reusable connections. |
| `2` | `FMD_CURL_HTTP_2` | Require HTTP/2 on every hop. Plain HTTP requires a server that accepts h2c prior knowledge. |

After loading FFmpeg, use one transport for the manifest and all its segments.

```c
#include "ffmpeg_downloader_curl.h"
#include "ffmpeg_downloader_manifest.h"

enum fmd_status download_hls(const char *url, const char *path, struct fmd_error *error)
{
    struct fmd_transport transport;
    const struct fmd_curl_options http = { .http_version = FMD_CURL_AUTO };
    enum fmd_status status = fmd_curl_open_with_options(&transport, &http, error);
    if (status != FMD_OK) {
        return status;
    }
    const struct fmd_manifest_options options = {
        .kind = FMD_HLS, .url = url, .transport = &transport, .parallelism = 20,
        .output_path = path, .container = "matroska"
    };
    status = fmd_run_manifest(&options, error);
    fmd_curl_close(&transport);
    return status;
}
```

`fmd_curl_open(&transport, error)` selects the same defaults. The adapter needs
libcurl 7.85 or newer. Explicit mode `2` returns `FMD_UNSUPPORTED` at open if
libcurl lacks HTTP/2. A server that only speaks HTTP/1.1 can reject the TLS
handshake or return a response that the adapter rejects in this mode.

`parallelism` limits active segment fetches. Compatible requests to the
same origin can share one HTTP/2 connection. Forced HTTP/2 limits connections
to one per host and queues requests above the peer's stream limit. Automatic
mode lets libcurl open additional connections when needed. Separate hosts,
redirects or different proxy or TLS settings can require more connections.

The adapter uses one libcurl multi loop per HTTP/2-capable transport.
Receiver callbacks on this loop deliver bytes directly to the downloader.
Keep callbacks short because blocking one can delay other streams. Keep an
optional `ca_file` path valid until close. Close the transport after the last
run returns. The test CLI also accepts `FMD_TEST_HTTPS_CA_FILE` for loopback
certificates.

## Configure tracks in a prepared plan

`fmd_plan.tracks` selects streams and sets their order within each media type. The muxer writes video tracks first, then audio tracks, subtitles and attachments (including cover art). Preset-selected tracks follow the same rule. Several tracks can refer to the same physical input. The zero-initialized selector uses FFmpeg's automatic stream selection for the requested media type. Set `has_stream_index=true` to select a specific `stream_index`, including index zero. Set `title` and `language` on each track. An omitted language keeps the source value or uses `und` when the source has none.

`fmd_track.output_naming` can carry the manifest label, resolution, codec, channels and other presentation values for an automatic title. Its `title_template` overrides `fmd_plan.track_title_template`. When both are omitted, `LW_PROGRESS_TRACK_TEMPLATE` supplies the template or the default uses the track's primary display and detail suffix. An explicit title or output title tag takes precedence over automatic naming. Template indices `track.index` and `track.indexByType` are one-based in the emitted media track order.
Set both `coded_width` and `coded_height` to supply the selected video representation's dimensions. Video tracks also accept `sample_aspect_ratio` and `frame_rate` as positive numerator/denominator pairs. A zero pair inherits the source. These fields describe the output without re-encoding or retiming the media.

For advanced stream-copy settings, allocate an `AVCodecParameters` with `avcodec_parameters_alloc()` from the same FFmpeg runtime used by the downloader, copy the source parameters into it, and pass it as `fmd_track.codec_parameters`. Keep it alive until `fmd_run` returns. It must match the source media type and codec. The muxer copies the descriptor and its coded side data, then applies explicit dimensions, aspect ratio and frame rate. See [Matroska capabilities](docs/matroska-capabilities.md).

The C subtitle default follows C# `MediaStreamingOptions`. A hand-built C# `TrackDownloadPlan` uses a null `SubtitleCodec` for passthrough. Set `fmd_plan.subtitle_codec` to choose a codec for all subtitles. A track's own `subtitle_codec` overrides it, and `"copy"` selects passthrough at either level. The optional manifest adapter forwards its `subtitle_codec` to the prepared plan.

For a single raw SubRip or WebVTT track, the muxer can write the declared SubRip or WebVTT header before the first subtitle segment arrives. Formats that need source parameters, such as ASS styles, use the actual first segment. A segmented WebVTT reader prioritizes the tail and its predecessors, and suppresses repeated cues across segment boundaries.

`flags` can combine default, forced, hearing-impaired, audio description, commentary, and original or dubbed. Set `FMD_TRACK_TEXT_DESCRIPTIONS` on a Matroska subtitle for the text description flag. On WebM, select one WebVTT role using `FMD_TRACK_CAPTIONS`, `FMD_TRACK_TEXT_DESCRIPTIONS` or `FMD_TRACK_TIMED_METADATA`. `clear_flags` can remove any supported disposition, including an inherited default. Setting and clearing the same flag is an invalid plan.

`metadata` accepts the prepared C# track fields. `label.api` takes precedence over `displayName` and `title` when resolving the track name. The six flag keys (`default`, `forced`, `hearing_impaired`, `audio_description`, `commentary`, `original`) accept case-insensitive `true` and `false`. A typed flag wins over these values. `mux_metadata` supplies fallback flag values when `metadata` has no valid boolean for the key.

The muxer copies source tags, removes the source `vendor_id`, and applies the prepared name and language. It then applies `title`, `artist` and `creation_time` from `metadata`, followed by explicit `tags`. Put arbitrary user-supplied output tags in `tags`. This keeps internal manifest fields out of the output. FFmpeg writes the flags and tags supported by the selected container.

```c
const struct fmd_header audio_tags[] = {{"VOICE_ACTOR", "Example"}};
const struct fmd_track tracks[] = {
    {.input_index = 0, .type = FMD_AUDIO, .stream_index = 1, .has_stream_index = true,
     .title = "Audio description", .language = "eng",
     .flags = FMD_TRACK_AUDIO_DESCRIPTION, .clear_flags = FMD_TRACK_DEFAULT,
     .tags = audio_tags, .tag_count = 1},
    {.input_index = 0, .type = FMD_VIDEO, .stream_index = 0, .has_stream_index = true}
};
```

## Configure the output muxer

Set either `output_path` or `output_directory` and `output_file_name`. The latter accepts a basename whose extension matches the chosen muxer. An omitted name is rendered from `output_naming.output_template`, `LW_OUTPUT_FILE_TEMPLATE`, or the default in that order. The default combines the media title and year with the highest selected video quality. The renderer applies the video range, output title suffix and output tag before ensuring the container extension. Set `output_naming.series_folder_template` to create a named subdirectory for series, seasons and episodes. The default directory is `widevine-lightweight/outputs` under the system temp directory. The operation creates missing parents. Pass an optional `fmd_result` to `fmd_run(&plan, &result, &error)` to get the published path, and call `fmd_result_release` when done.

Filename templates can use fields such as `{media.title}`, `{media.episodeCode}`, `{plan.videoQuality.label}`, `{plan.metadata.output.tag}` and `{media.metadata.rating}`. Track templates can use `{track.indexByType}`, `{track.language.normalized}`, `{track.metadata.displayName}` and `{track.infoSuffix}`. Use `{media.episodeCode?{media.episodeCode}:Movie}` for a conditional and `{track.indexByType.pad(2)}` for a transform. The renderer accepts quoted arguments, nested branches, and the C# comparison operators `==`, `!=`, `~=`, `^=` and `$=`. String, padding, slicing, case, language, channel, resolution, HDR and codec transforms run when preparing names. Casing uses Unicode 15 simple mappings, and slicing keeps the UTF-8 output on a code point boundary.

Use the naming descriptor's `template_fields` for values supplied by the host, such as a custom session ID or DRM scheme. The fields are borrowed and used by custom templates.

The plan's `metadata` uses the C# filter for `title`, `artist` and `creation_time`. Put arbitrary container tags in `fmd_plan.tags`, which is applied last.

Use `attachments` to place files such as an MP3, an MP4, a subtitle font or a PDF inside Matroska. Supply either a local UTF-8 `path` or `data` and `size`, plus `mime_type`. The path provides the default filename. Inline attachments require a filename. `description` is optional. Missing or unreadable requested attachments fail the operation.

Matroska also accepts JPEG and PNG cover art via `cover_arts`. Each entry supplies a UTF-8 local path or bytes, with an optional filename override for a path. Unreadable or unsupported cover paths are skipped. WebM omits covers. Generic attachments are Matroska-only.

Set `container`, `mux_options` and `mux_option_count` on `fmd_plan`. The library passes option names and string values to the selected FFmpeg muxer. Unknown options and invalid values fail preflight. FFmpeg checks stream-dependent combinations when it writes the header. `fmd_mux_option_name` covers [all 11 Matroska/WebM private options in the pinned SDK and FFmpeg 9.1](docs/matroska-mux-options.md), plus three MP4/MOV options.

Use `fmd_chapter.end_us = -1` for an unspecified end. The muxer records the chapter at its start time. Matroska and WebM accept a positive `uid` up to `INT64_MAX`. Use zero to generate the UID from the chapter's one-based position. Explicit UIDs must be unique and cannot collide with generated UIDs. Matroska forwards chapter `tags` to FFmpeg and gives the required `title` precedence over a tag of that name.

A signed presentation time offset is used to calculate the input timeline, and only a positive offset adjusts packet timestamps.

The C and C# APIs default to Matroska and pass no private muxer options unless supplied by the caller. The following option defaults match FFmpeg 8.1.2 and 9.1.

| Output | Defaults |
|---|---|
| Matroska / WebM | `reserve_index_space=0`, `cues_to_front=0`, `cluster_size_limit=-1`, `cluster_time_limit=-1`, `write_crc32=1`, `default_mode=passthrough`, `live=0`, `dash=0`, `dash_track_number=1`, `allow_raw_vfw=0`, `flipped_raw_rgb=0` |
| MP4 / MOV | `movflags=0` (`faststart` and `use_metadata_tags` off), `write_tmcd=auto` (`-1`) |

Both APIs configure packet flushing, `avoid_negative_ts=make_zero`, and `max_interleave_delta=10000000` microseconds on the output context before applying caller options.

`faststart` and `use_metadata_tags` accept boolean strings. They set or clear the corresponding MP4/MOV flags after any explicit `movflags` value. The raw `movflags` syntax is also available.

## Manifest parsing outside the core

[MPDParser.C](https://github.com/IIeTp/MPDParser.C) accepts DASH and HLS data and can supply the track and segment information from which the application builds its plan. The optional [manifest adapter](adapters/manifest/include/ffmpeg_downloader_manifest.h) is available for URL-based tests and examples. It resolves a finite manifest through the supplied transport and submits an `fmd_plan` to the same core. Its manifest credentials are scoped to the original manifest origin. The adapter exposes `container` and `mux_options` for these runs.

- **HLS VOD** accepts `ENDLIST` media playlists and nested masters, playlist variables, multiple audio and WebVTT selections, discontinuities and initialization changes. It handles shared or separate MPEG-TS and fMP4, and explicit or adjacent implicit byte ranges. Select only video or audio for a direct playlist containing a single type. The root master can fetch the selected variant, external audio and subtitle playlists concurrently within the transfer limit. It applies the results in selection order. A one-slot limit or a live runtime settings callback keeps playlist requests sequential.
- **Static DASH** supports SegmentTemplate including Timeline, SegmentList, SegmentBase SIDX or an open media range, presentation time offsets, selected audio or text representations and compatible consecutive Periods. Enable it with the [MPDParser.C v0.0.2 SDK](https://github.com/IIeTp/MPDParser.C/tree/66e203f41c2c76d57342cfe36c842a6cb5f87368/native/MPDParser.C). Consecutive Periods must provide compatible stream parameters and an exactly representable common timeline. For a single Period with one audio selection, audio planning can overlap the video SIDX request. Both indexes can be fetched concurrently when multiple slots are available and no live runtime settings callback is configured. Explicit `video/mp2t` or `audio/mp2t` enables early reading of validated MPEG-TS ranges. For `video/mp4` or `audio/mp4` this requires a separate initialization resource or range. Hints apply only to their own Period. MIME types are matched without regard to ASCII case or media parameters. Representation IDs remain case sensitive.
- Prepared MP4 inputs can receive an explicit AES-128 CENC key in `fmd_input.decryption_key`, or the application can supply `fmd_plan.content_keys`. The library resolves a track's KID first and its case-insensitive `track_id` second. An input marked `requires_decryption` can fall back to the first supplied key. Several different keys in one physical input require identifiable KIDs and stock FFmpeg support for its `decryption_keys` option. Key acquisition belongs to the application. The optional manifest adapter covers clear VOD.

### Mapping C# application settings

| C# setting | Prepared C plan |
|---|---|
| Output path, container, replacement | `output_path` or directory and basename, `container`, `overwrite` |
| Media naming, custom template result | `output_naming` for default components, `output_file_name` for the rendered name |
| Selected IDs, track order and presentation | `tracks` ordered within each media type, each referencing a physical input and stream, with title, language, flags and tags |
| Subtitle format and transcode mode | Plan `subtitle_codec` with optional per-track overrides |
| Content settings | Container metadata, cover art, attachments, chapters and muxer dictionary |
| Download settings | Slots, bandwidth, session retry policy and independent input retry overrides, HTTP metadata and `http_options` |
| Live settings, fallback and progress | Runtime snapshot and notifications, retry resolver and progress callbacks |
| Prepared DRM response | Supply content keys and optional KID/track identifiers, or a resolved key per input |
| FFmpeg installation and log sink | The application passes the shared library directory to `fmd_load_ffmpeg` and controls the stock process-wide FFmpeg logger. |

### Apply a C# JSON preset to a prepared plan

Include [`ffmpeg_downloader_preset.h`](include/ffmpeg_downloader_preset.h). Pass the UTF-8 bytes of a C# streaming configuration to `fmd_preset_parse`. The loader requires `schemaVersion: 2` and validates the settings. Use `fmd_preset_apply` with the prepared physical inputs and logical tracks. Assign `fmd_track.track_id` for any track referenced by preset selection or overrides. The applied plan is available via `fmd_preset_plan_get` and goes directly to `fmd_run`.

Keep the parsed preset, the applied plan and the caller-owned input descriptors alive through the run. Release the applied plan with `fmd_preset_plan_release` and then the preset with `fmd_preset_release`. The application can parse `Ffmpeg.Root` before loading FFmpeg and pass that directory to `fmd_load_ffmpeg`.

## FFmpeg runtime

Pass the absolute UTF-8 path to the directory containing the stock FFmpeg shared libraries. For example, use the `bin` directory of a Windows shared build, a `lib` directory on Linux or a Homebrew formula's `lib` directory on macOS. The directory can come from an application setting or file picker.

```c
#include "ffmpeg_downloader.h"

struct fmd_error error = {0};
enum fmd_status status = fmd_load_ffmpeg("D:/FFmpeg/bin", &error);
```

Check the result before calling `fmd_validate_plan`, `fmd_preset_apply`, `fmd_run` or `fmd_run_manifest`. An unsuccessful load can be retried. After the first successful load, the same directory can be passed again and the DLLs stay loaded for the life of the process. Selecting a different directory requires restarting the process.

A single downloader binary for the operating system and architecture can contain support for several FFmpeg ABI families. The loader chooses the corresponding demux/mux implementation after checking the library majors, minimum minor versions and required function exports. Supply matching libraries from one FFmpeg build. When FFmpeg introduces a new incompatible ABI, update the downloader library to a build that supports it. The application keeps the same C API. [FFmpeg API and ABI policy](https://ffmpeg.org/developer.html#Library-public-interfaces)

The [runtime matrix](docs/runtime-compatibility.md) lists the SDK baselines and CI runtime versions. The application uses the shared libraries directly. The `ffmpeg` and `ffprobe` command-line tools and FFmpeg import libraries are used by the test suite.

Prebuilt libraries are available in [GitHub Releases](https://github.com/IIeTp/FfmpegDownloader.C/releases). The [`FfmpegDownloader.C` NuGet package](packaging/README.md) provides the shared libraries by runtime identifier and the [iOS XCFramework](docs/ios-runtime.md) through GitHub Packages.

## Build and test

Use a C23 compiler, CMake 3.25+, and the FFmpeg development headers for the selected ABI baselines (FFmpeg 6.1 or later). Build the library without the test tools:

```sh
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build
```

Pass `-DFMD_FFMPEG_ROOT=<ffmpeg-sdk>` for the primary SDK and list the additional SDK roots in `FMD_FFMPEG_COMPAT_ROOTS` separated by semicolons. Use the oldest supported SDK per ABI family. Building the downloader requires FFmpeg SDK headers. After building, `cmake --install build --prefix package` stages the shared library and public headers, with the import library on Windows. Use `-DFMD_BUILD_SHARED_LIBRARY=OFF` for a static-library-only build.

Build the optional `ffmpeg_downloader_manifest` target with `-DFMD_BUILD_MANIFEST_ADAPTER=ON`. For DASH in that target, set `FMD_MPD_INCLUDE` to the directory containing `mpd-dash-plan.h` and `FMD_MPD_LIBRARY` to the library or import library. On Windows, `FMD_MPD_RUNTIME_DIR` adds the MPDParser.C DLL directory to adapter tests.

With `BUILD_TESTING=ON`, CTest runs the custom-transport, scheduler and retry contract checks. Tests use Python and `ffmpeg`.

Pass `-DFMD_BUILD_CURL_TESTS=ON` to build the curl and manifest adapters, test CLI and HLS/DASH loopback tests. The CLI requires libcurl 7.85+ and `ffprobe`. For a Windows curl SDK, pass `-DFMD_CURL_ROOT=<libcurl-sdk>`. Set `FMD_TEST_FFMPEG_DIR` to the FFmpeg shared library directory when running the test CLI directly. CTest supplies this setting for the loopback tests.

List additional test runtimes in `FMD_FFMPEG_TEST_RUNTIME_DIRS`, using `bin` directories on Windows and SDK prefixes with `bin` and `lib` on Linux and macOS. CTest runs the same downloader shared library and test executable against every runtime and logs their SHA-256 hashes.

With Node.js and OpenSSL available on Unix, the `http2-smoke` test starts a
local server that waits for 20 simultaneous segment requests on one HTTP/2
connection. It checks HTTP/1.1 fallback, cancellation, a smaller stream limit
and the resulting MKV packet hashes and timestamps. It skips if libcurl
lacks HTTP/2 support.

On Windows, [build-lean-curl.ps1](tools/build-lean-curl.ps1) builds the optional HTTP/1.1 test SDK with Schannel and the OS certificate store. It accepts unpacked [curl 8.24.0 source](https://github.com/curl/curl/releases/tag/curl-8_24_0) and paths to the MinGW Clang, Make and windres executables. Use its install directory as `FMD_CURL_ROOT`.

```sh
ffmpeg-downloader hls.mkv --hls https://example.com/master.m3u8 \
    --http-version auto --parallel 20 --container matroska --mux-option cluster_size_limit=131072
ffmpeg-downloader dash.mkv --dash https://example.com/stream.mpd --video-id v1 --audio-id a1 \
    --http-version auto --parallel 20 --container matroska --mux-option cluster_size_limit=131072
ctest --test-dir build --output-on-failure --no-tests=error
```

Replace the example URLs and DASH representation IDs with values from the source.
These commands allow up to 20 concurrent segment requests with no bandwidth cap.
The downloader reads segments from memory while writing a temporary MKV. The
128 KiB cluster setting can bring the first media write forward. Omit the
`--mux-option` pair to keep FFmpeg's automatic cluster size. The final path
appears after the file closes successfully.

The curl runner accepts prepared inputs through `--input`, `--segment`, `--video`, and `--audio`. The loopback tests compare packet hashes and timestamps with the FFmpeg CLI. [Native CI](.github/workflows/native-ci.yml) runs media and multi-ABI runtime tests on Linux and macOS and checks the core and analyzers on Linux x64. [Windows CI](.github/workflows/windows-ci.yml) checks x64, ARM64 and x86 DLLs with multiple stock FFmpeg runtimes. [Android CI](.github/workflows/android-ci.yml) runs packaged Android apps with separately supplied FFmpeg libraries. [iOS CI](.github/workflows/ios-ci.yml) builds and links the device slice and runs the simulator slice with app-supplied FFmpeg frameworks.
