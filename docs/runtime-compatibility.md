# FFmpeg runtime compatibility

The downloader uses one shared library for each operating system and architecture, with FFmpeg libraries supplied by the application. Call `fmd_load_ffmpeg` with the absolute UTF-8 shared library directory at startup. Restart the application to switch runtimes. Use `ffmpeg_downloader.h` for the public entry points and `ffmpeg_downloader_preset.h` for the optional preset API.

| Platform | Downloader library | Example FFmpeg library |
|---|---|---|
| Windows | `ffmpeg_downloader.dll` | `avformat-62.dll` |
| Linux | `libffmpeg_downloader.so` | `libavformat.so.62` |
| macOS | `libffmpeg_downloader.dylib` | `libavformat.62.dylib` |
| Android | `libffmpeg_downloader.so` | `libavformat.so` |
| iOS | `FfmpegDownloader.xcframework` | `libavformat.framework/libavformat` |

| Backend SDK | Minimum libavformat | Minimum libavcodec | Minimum libavutil | Windows runtime tests | Linux and macOS runtime tests |
|---|---:|---:|---:|---|---|
| FFmpeg 6.1 | 60.16 | 60.31 | 58.29 | 6.1 | 6.1.7 |
| FFmpeg 7.0 | 61.1 | 61.3 | 59.8 | 7.0, 7.1 | 7.0 |
| FFmpeg 8.0.1 | 62.3 | 62.11 | 60.8 | 8.0.1, 8.1.4 | 8.0.1 |
| FFmpeg 9.0 | 63.1 | 63.1 | 61.1 | 9.0, 9.1 | 9.0 |

The loader checks the library majors, minimum minors and required exports. Each backend uses the FFmpeg structure layouts from its own SDK. The scheduler, transfers and public plan remain shared. Adding a major requires a compatible backend in the downloader. FFmpeg guarantees backward compatibility within each library major. [FFmpeg ABI policy](https://ffmpeg.org/developer.html#Library-public-interfaces)

Options and codecs depend on the supplied FFmpeg build. For example, multi-key CENC requires the MOV demuxer's `decryption_keys` option. A caller using the advanced `fmd_track.codec_parameters` field must provide a descriptor allocated by the selected runtime.

On macOS, point to the installed library directory when the FFmpeg build uses absolute install names, as Homebrew builds may. Complete runtime selection before other components concurrently load or unload shared libraries. [Apple dyld documentation](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man3/dyld.3.html)

### Mobile integration

The Android release targets API 26 and later. The application provides `libavutil.so`, `libavcodec.so`, `libavformat.so` and any dependencies, including `libswresample.so` when required, under each Android ABI it ships. Pass the absolute directory containing the extracted files to `fmd_load_ffmpeg`, for example `ApplicationInfo.nativeLibraryDir` for an application configured to extract native libraries. With Android Gradle Plugin this is `jniLibs.useLegacyPackaging = true`. For 16 KiB devices, use compatible FFmpeg binaries and dependencies. [Android ABI packaging](https://developer.android.com/ndk/guides/abis) · [16 KiB page sizes](https://developer.android.com/guide/practices/page-sizes)

Set `fmd_plan.output_path` to an absolute path in an app-writable filesystem, such as a file under `Context.getFilesDir()`. When overwrite is disabled, output publication requires filesystem support for an atomic no-replace rename.

For iOS 15.0 and later, link the downloader's static XCFramework and embed the application-provided FFmpeg dynamic frameworks in the app bundle. Use `libavutil.framework/libavutil`, `libavcodec.framework/libavcodec`, `libavformat.framework/libavformat`, and `libswresample.framework/libswresample` when required. Configure their install names and dependencies for those framework paths and sign the embedded frameworks with the app. Pass the app's `Frameworks` directory to `fmd_load_ffmpeg`. Use matching slices for physical devices and simulators. [Apple bundle layout](https://developer.apple.com/documentation/bundleresources/placing-content-in-a-bundle) · [XCFramework packaging](https://developer.apple.com/documentation/xcode/creating-a-multi-platform-binary-framework-bundle)

Both mobile loaders read the major version from the selected `avformat_version` export before binding the corresponding backend. Include one compatible FFmpeg set per application target. The build jobs record the CPU ABI, the FFmpeg versions exercised, and whether a target ran on a simulator, through Android's ARM translation, or was verified by build only.

On Windows, choose `win-x64`, `win-arm64` or `win-x86` according to the host process architecture. Use FFmpeg DLLs with that architecture. In-process buffering on x86 is subject to the 32-bit process address space, including when a 32-bit program runs under WOW64. [Windows process memory limits](https://learn.microsoft.com/en-us/windows/win32/memory/memory-limits-for-windows-releases)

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
