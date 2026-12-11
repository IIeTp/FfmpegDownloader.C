# FfmpegDownloader.C native assets

The package provides the C API headers and the native FfmpegDownloader.C library. The application supplies its FFmpeg runtime and HTTP transport. Call `fmd_load_ffmpeg` with the selected runtime directory before using the downloader. [Runtime compatibility](https://github.com/IIeTp/FfmpegDownloader.C/blob/main/docs/runtime-compatibility.md)

Windows, Linux, macOS and Android shared libraries use the NuGet `runtimes/{rid}/native/` layout. Android applications provide their own compatible FFmpeg shared libraries under the corresponding ABI. For .NET for iOS, the package adds a `NativeReference` to the static downloader XCFramework. Import its C API via `__Internal` and provide signed FFmpeg frameworks in the app bundle.

## Pack verified builds

Stage Release outputs built from the same commit as the two headers:

```text
win-x64/ffmpeg_downloader.dll
win-arm64/ffmpeg_downloader.dll
win-x86/ffmpeg_downloader.dll
linux-x64/libffmpeg_downloader.so
linux-arm64/libffmpeg_downloader.so
osx-arm64/libffmpeg_downloader.dylib
android-arm64/libffmpeg_downloader.so
android-arm/libffmpeg_downloader.so
android-x64/libffmpeg_downloader.so
android-x86/libffmpeg_downloader.so
ios/FfmpegDownloader.xcframework/
```

From the repository root, use the .NET 10 SDK. Replace the paths and use the exact source SHA of the staged binaries.

```text
dotnet pack packaging/FfmpegDownloader.C.csproj -c Release -p:PackageVersion=<version> -p:RepositoryCommit=<full-commit-sha> -p:NativeAssetRoot=<staging-directory> --artifacts-path _artifacts/nuget-build -o _artifacts/nuget
```

The source repository currently has no license declaration. The package metadata records the source commit and project URL. [Source repository](https://github.com/IIeTp/FfmpegDownloader.C)
