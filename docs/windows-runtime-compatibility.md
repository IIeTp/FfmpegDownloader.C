# Windows FFmpeg runtime compatibility

The Windows x64 distribution uses one `ffmpeg_downloader.dll` with FFmpeg libraries supplied by the application. Call `fmd_load_ffmpeg` with the absolute UTF-8 DLL directory and restart the application when switching directories. Use `ffmpeg_downloader.h` for the public entry points and `ffmpeg_downloader_preset.h` for the optional preset API.

| Backend SDK | Minimum libavformat | Minimum libavcodec | Minimum libavutil | Runtime smoke matrix |
|---|---:|---:|---:|---|
| FFmpeg 7.0 | 61.1 | 61.3 | 59.8 | 7.0, 7.1 |
| FFmpeg 8.0.1 | 62.3 | 62.11 | 60.8 | 8.0.1, 8.1.4 |
| FFmpeg 9.0 | 63.1 | 63.1 | 61.1 | 9.0, 9.1 |

The loader checks the library majors, minimum minors and required exports. Each backend uses the FFmpeg structure layouts from its own SDK. The scheduler, transfers and public plan remain shared. Adding a major requires a compatible backend in the downloader; FFmpeg's [ABI policy](https://ffmpeg.org/developer.html#Library-public-interfaces) covers later versions within each library major.

Options and codecs depend on the supplied FFmpeg build. For example, multi-key CENC requires the MOV demuxer's `decryption_keys` option. A caller using the advanced `fmd_track.codec_parameters` field must provide a descriptor allocated by the selected runtime.

## Reproduce the build

Prepare the Windows shared-build SDKs with `include`, `lib` and `bin` directories. Use the 9.0 SDK as the primary SDK and 7.0 and 8.0.1 as compatibility SDKs. Give CMake the paths to the compatible runtime directories to run the same contract executable and DLL against every runtime.

```powershell
cmake -S . -B build -G Ninja '-DCMAKE_BUILD_TYPE=Release' `
  "-DFMD_FFMPEG_ROOT=$ffmpeg90" `
  "-DFMD_FFMPEG_COMPAT_ROOTS=$ffmpeg70;$ffmpeg801" `
  "-DFMD_FFMPEG_TEST_RUNTIME_DIRS=$ffmpeg70/bin;$ffmpeg71/bin;$ffmpeg801/bin;$ffmpeg814/bin;$ffmpeg91/bin"
cmake --build build
ctest --test-dir build --output-on-failure --no-tests=error
cmake --install build --prefix package
```

The runtime contract copies the DLL and its consumer into an isolated directory and clears `PATH` for the release executable. It checks rollback after failed initialization, verifies the loaded module paths and compares A/V packet hashes, track names, track order and chapter metadata. See `Testing/Temporary/LastTest.log` for the SHA-256 of both the downloader and the consumer in each run.
