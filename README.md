# FfmpegDownloader.C

C23 library and CLI for downloading prepared media inputs and remuxing them into Matroska with stock FFmpeg. The CLI and library use the same execution path.

## Current scope

- The caller supplies ordered HTTP(S) URLs per physical input and selects audio or video streams separately. Sources can be continuous MPEG-TS or fragmented MP4, with initialization data first when needed.
- One libcurl multi loop downloads up to the configured number of resources concurrently. Payloads stay in 64 KiB blocks in RAM. The mux phase starts after the downloads and releases storage when the session returns.
- FFmpeg opens each physical input through custom AVIO. Audio and video selected from one input share its demuxer. Packets are passed to the stock FFmpeg interleaver.
- An output file appears under its final name only after the muxer and file close succeed. A collision preserves the existing file.

This is the first buffered slice of the C port. URL resolution, HLS/DASH manifest handling, redirects, proxy configuration, HTTP ranges and resume, early muxing, subtitle mapping and managed integration are later milestones. Inputs are complete HTTP 200 responses. HTTPS uses the installed libcurl TLS backend with peer and hostname verification.

## Build and test

Use a C23 compiler, CMake 3.25+, libcurl 7.85+, and FFmpeg development libraries (libavformat/libavcodec 61+, libavutil 59+). Tests also use Python, `ffmpeg` and `ffprobe`.

```sh
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure --no-tests=error
```

For Windows SDK builds, pass `-DFMD_CURL_ROOT=<libcurl-sdk>` and `-DFMD_FFMPEG_ROOT=<ffmpeg-sdk>`. Add their `bin` directories to `PATH` for direct CLI use. CTest sets that path for the smoke test. An existing FFmpeg SDK and a shared libcurl SDK work with Clang and the MinGW generator.

On Windows, [build-lean-curl.ps1](tools/build-lean-curl.ps1) can build the optional HTTP/1.1 libcurl SDK with Schannel and the OS certificate store. It accepts unpacked [curl 8.24.0 source](https://github.com/curl/curl/releases/tag/curl-8_24_0) and paths to the MinGW Clang, Make and windres executables. Pass its install directory as `FMD_CURL_ROOT`. Use a libcurl build with HTTP/2 or HTTP/3 support if the deployment needs those protocols.

```sh
ffmpeg-downloader output.mkv --input https://example.com/init.mp4 \
  --segment https://example.com/part1.m4s --segment https://example.com/part2.m4s \
  --video 0 --audio 0 --parallel 4
```

Each `--input` starts a physical source. The next `--segment` appends to that source. Track options reference zero-based input indices and select the first stream of their type. Every input must be referenced by a track. The C plan in [ffmpeg_downloader.h](include/ffmpeg_downloader.h) also accepts explicit stream indices.

Call `fmd_init` before using the library, then `fmd_run` with a plan whose data remains valid for the duration of the call. Call `fmd_cleanup` after all sessions have returned.

## Verification

`tests/smoke.py` generates unencrypted media, serves it over localhost, and checks segmented and separate-input downloads against the stock `ffmpeg` CLI. It compares per-stream packet hashes, PTS, DTS and durations and exercises parallel requests and failed output publication.

The [native CI](.github/workflows/native-ci.yml) runs a sanitized C23 build and the smoke tests on Linux. It uses Clang Static Analyzer, clang-tidy and Cppcheck in C23 mode, with the analyzer checks from [MPDParser.C](https://github.com/IIeTp/MPDParser.C).

```sh
python3 tools/analyze.py --build-dir build --clang clang --clang-tidy clang-tidy
```
