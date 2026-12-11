# FFmpeg runtime compatibility

The downloader uses one shared library for each operating system and architecture, with FFmpeg libraries supplied by the application. Call `fmd_load_ffmpeg` with the absolute UTF-8 shared library directory at startup. Restart the application to switch runtimes. Use `ffmpeg_downloader.h` for the public entry points and `ffmpeg_downloader_preset.h` for the optional preset API.

| Platform | Downloader library | Example FFmpeg library |
|---|---|---|
| Windows | `ffmpeg_downloader.dll` | `avformat-62.dll` |
| Linux | `libffmpeg_downloader.so` | `libavformat.so.62` |
| macOS | `libffmpeg_downloader.dylib` | `libavformat.62.dylib` |

| Backend SDK | Minimum libavformat | Minimum libavcodec | Minimum libavutil | Windows runtime tests | Linux and macOS runtime tests |
|---|---:|---:|---:|---|---|
| FFmpeg 6.1 | 60.16 | 60.31 | 58.29 | 6.1 | 6.1.7 |
| FFmpeg 7.0 | 61.1 | 61.3 | 59.8 | 7.0, 7.1 | 7.0 |
| FFmpeg 8.0.1 | 62.3 | 62.11 | 60.8 | 8.0.1, 8.1.4 | 8.0.1 |
| FFmpeg 9.0 | 63.1 | 63.1 | 61.1 | 9.0, 9.1 | 9.0 |

The loader checks the library majors, minimum minors and required exports. Each backend uses the FFmpeg structure layouts from its own SDK. The scheduler, transfers and public plan remain shared. Adding a major requires a compatible backend in the downloader. FFmpeg guarantees backward compatibility within each library major. [FFmpeg ABI policy](https://ffmpeg.org/developer.html#Library-public-interfaces)

Options and codecs depend on the supplied FFmpeg build. For example, multi-key CENC requires the MOV demuxer's `decryption_keys` option. A caller using the advanced `fmd_track.codec_parameters` field must provide a descriptor allocated by the selected runtime.

On macOS, point to the installed library directory when the FFmpeg build uses absolute install names, as Homebrew builds may. Complete runtime selection before other components concurrently load or unload shared libraries. [Apple dyld documentation](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man3/dyld.3.html)

## Reproduce the build

Prepare shared-build SDKs with `include`, `lib` and `bin` directories. Use the 9.0 SDK as the primary SDK and 6.1, 7.0 and 8.0.1 as compatibility SDKs. This Unix example tests the same consumer with each ABI. On Windows, append `/bin` to each entry of `FMD_FFMPEG_TEST_RUNTIME_DIRS`.

```sh
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_BUILD_TYPE=Release \
  "-DFMD_FFMPEG_ROOT=$ffmpeg90" \
  "-DFMD_FFMPEG_COMPAT_ROOTS=$ffmpeg61;$ffmpeg70;$ffmpeg801" \
  "-DFMD_FFMPEG_TEST_RUNTIME_DIRS=$ffmpeg61;$ffmpeg70;$ffmpeg801"
cmake --build build
ctest --test-dir build --output-on-failure --no-tests=error
cmake --install build --prefix package
```

The runtime contract stages the downloader and its consumer together and clears library search path overrides. It checks rollback after failed initialization, verifies the loaded module paths and compares A/V packet hashes, track names, track order and chapter metadata. See `Testing/Temporary/LastTest.log` for the SHA-256 of both the downloader and the consumer in each run.
