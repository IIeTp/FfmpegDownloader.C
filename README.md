# FfmpegDownloader.C

C23 library for downloading media segments into RAM and remuxing them into Matroska with stock FFmpeg. The application supplies the HTTP transport. Build and CI can opt into a separate libcurl test runner.

## Download and mux

- `fmd_run` accepts physical inputs in segment order, an optional leading initialization resource, and selected logical audio and video tracks. A single physical input can supply both tracks.
- `fmd_run_manifest` uses the caller's transport to fetch playlists or an MPD and turns them into the same plan.
- FFmpeg consumes complete segments as they become available while other segments are downloading. The reader releases RAM blocks after copying their data into AVIO. A physical input uses one continuous demux context.
- The scheduler prioritizes the current FFmpeg request and its predecessors, then initialization, then the least advanced assigned A/V input. It uses projected media time when every input provides durations and assigned percentages otherwise. The rolling window from the C# scheduler is tied to configured parallelism. FFmpeg demand bypasses the window. Active transfers keep their slots.
- A unique staging file holds muxed output. The final name is published after all downloads, the FFmpeg trailer, and file close succeed. An existing destination is preserved.

## Supply the transport

Set `plan.transport` or `options.transport` to an `fmd_transport` with your own synchronous `fetch` function and context. Each session schedules up to `parallelism` overlapping calls. A zero value selects four slots. Manifest fetches also use this callback.

For each call, validate the HTTP status and requested range, send body chunks through `receiver.write`, propagate its error, and poll `receiver.is_cancelled` when a server stalls. Keep the receiver and request pointers within the call. A successful fetch means the whole response has arrived. A transport that performs retries must avoid sending bytes for a discarded attempt or replaying already accepted bytes.

The execution call borrows the plan, strings, transport, and context until return. It joins all workers before returning, including after failure or cancellation. The application owns the transport's initialization and disposal. See [the C API](include/ffmpeg_downloader.h) and [the libcurl-free transport test](tests/core_contract.c).

## Manifest formats

- **HLS VOD** accepts `ENDLIST` media playlists or a master with the selected variant and optional audio rendition. It handles shared or separate A/V, MPEG-TS, fMP4 with one initialization map, and explicit or adjacent implicit byte ranges. Select only video or audio for a direct playlist containing a single type.
- **Static DASH** accepts one Period with selected A/V representations, SegmentTemplate including Timeline, SegmentList, and SegmentBase SIDX. Enable it by supplying the [MPDParser.C v0.0.2 SDK](https://github.com/IIeTp/MPDParser.C/tree/66e203f41c2c76d57342cfe36c842a6cb5f87368/native/MPDParser.C). Without the SDK, a DASH request returns `FMD_UNSUPPORTED`.
- Live manifests, encryption, subtitles, HLS discontinuities and initialization changes, and multi-period DASH are outside the current port.

## Build and test

Use a C23 compiler, CMake 3.25+, and FFmpeg development libraries (libavformat/libavcodec 61+, libavutil 59+). Build the library without the test tools:

```sh
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build
```

For Windows SDK builds, pass `-DFMD_FFMPEG_ROOT=<ffmpeg-sdk>`. Add its `bin` directory to `PATH` for direct use. To enable DASH, also set `FMD_MPD_INCLUDE` to the directory containing `mpd-dash-plan.h` and `FMD_MPD_LIBRARY` to the library or import library. On Windows, `FMD_MPD_RUNTIME_DIR` adds the MPDParser.C DLL directory to the CTest environment.

With `BUILD_TESTING=ON`, CTest runs the custom-transport and scheduler contract checks. The custom-transport test blocks the final segment until it sees media bytes in the open MKV, checks cancellation and failure cleanup, and decodes the finished file. Tests use Python and `ffmpeg`.

Pass `-DFMD_BUILD_CURL_TESTS=ON` to add the test CLI and HLS/DASH loopback tests. This requires libcurl 7.85+ and `ffprobe`. The core target has no curl headers or link dependency. For a Windows curl SDK, pass `-DFMD_CURL_ROOT=<libcurl-sdk>`.

On Windows, [build-lean-curl.ps1](tools/build-lean-curl.ps1) builds the optional HTTP/1.1 test SDK with Schannel and the OS certificate store. It accepts unpacked [curl 8.24.0 source](https://github.com/curl/curl/releases/tag/curl-8_24_0) and paths to the MinGW Clang, Make and windres executables. Use its install directory as `FMD_CURL_ROOT`.

```sh
ffmpeg-downloader output.mkv --hls https://example.com/master.m3u8 --parallel 4
ffmpeg-downloader output.mkv --dash https://example.com/stream.mpd --video-id v1 --audio-id a1
ctest --test-dir build --output-on-failure --no-tests=error
```

The curl runner accepts prepared inputs through `--input`, `--segment`, `--video`, and `--audio`. The loopback tests compare packet hashes and timestamps with the FFmpeg CLI. [Native CI](.github/workflows/native-ci.yml) checks a core build without curl and a sanitizer-enabled media build. It runs Clang Static Analyzer, clang-tidy and Cppcheck in C23 mode.
