# iOS runtime

`FfmpegDownloader.xcframework` contains the downloader static library and its C headers for arm64 iPhone/iPad and arm64 iOS Simulator. It targets iOS 15.0 or later. Add the XCFramework to the app's linked libraries. The Swift module name is `FfmpegDownloader`.

The app supplies its own compatible FFmpeg frameworks. Embed and sign these frameworks with the application for the active SDK:

| Framework | Executable within the framework |
|---|---|
| `libavutil.framework` | `libavutil` |
| `libswresample.framework` | `libswresample` |
| `libavcodec.framework` | `libavcodec` |
| `libavformat.framework` | `libavformat` |

Use framework install names for dependencies, for example `@rpath/libavutil.framework/libavutil`. Build these frameworks from the same FFmpeg version for the same target as the app and make the app's `Frameworks` directory available to dyld through its runpath. Complete signing after preparing the install names. The downloader archive contains no FFmpeg binaries.

Call `fmd_load_ffmpeg` with the absolute UTF-8 path to the app's `Frameworks` directory before validating or running a plan. Swift and Objective-C callers can get this directory through `Bundle.main.privateFrameworksURL` or `NSBundle.mainBundle.privateFrameworksURL`. The loader checks the ABI using the libraries' version exports and verifies that the resolved libraries came from the selected directory. One version is selected per process. For .NET for iOS, use `__Internal` for the C entry points linked from the static archive.

The GitHub workflow builds and links a device consumer with the packaged `ios-arm64` slice. It launches an app on the arm64 iOS Simulator with a separate set of embedded FFmpeg frameworks for each version, using the same packaged Simulator slice for every run. The test checks a public-API MPEG-TS to MKV mux, packet hashes for audio and video, track order and titles, and chapter metadata. `BUILD-INFO.json` records the SDK baselines and which slices were executed. On-device execution requires a signed app and a physical iPhone or iPad.
