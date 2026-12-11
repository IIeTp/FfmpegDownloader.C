# FfmpegDownloader.C native assets

This package contains the native FfmpegDownloader.C library for `win-x64`, `linux-x64`, `linux-arm64`, and `osx-arm64`. Its `include/` directory contains the C API and preset headers. The application supplies the matching FFmpeg shared libraries and calls `fmd_load_ffmpeg` before using the downloader. It also supplies an HTTP transport through the C API. The package has no managed binding, FFmpeg or curl binaries, or manifest adapter. [Runtime compatibility](https://github.com/IIeTp/FfmpegDownloader.C/blob/main/docs/runtime-compatibility.md)

## Pack verified builds

Stage Release outputs built from the same commit as the two headers:

```text
win-x64/ffmpeg_downloader.dll
linux-x64/libffmpeg_downloader.so
linux-arm64/libffmpeg_downloader.so
osx-arm64/libffmpeg_downloader.dylib
```

From the repository root, use the .NET 10 SDK. Replace the paths and use the exact source SHA of the staged binaries.

```text
dotnet pack packaging/FfmpegDownloader.C.csproj -c Release -p:PackageVersion=0.2.0 -p:RepositoryCommit=<full-commit-sha> -p:NativeAssetRoot=<staging-directory> --artifacts-path _artifacts/nuget-build -o _artifacts/nuget
```

The source repository currently has no license declaration. The package metadata records the source commit and project URL. [Source repository](https://github.com/IIeTp/FfmpegDownloader.C)
