"""Run the published NuGet package from a standalone .NET for iOS app."""

import argparse
import json
import os
from pathlib import Path
import platform
import plistlib
import re
import shutil
import subprocess
import sys
from xml.etree import ElementTree
from zipfile import ZipFile

from ios_ci import (available_simulator, build_host_tools, build_ios_ffmpeg, capture, create_fixture,
                    embed_ffmpeg_frameworks, exercise_app, ffmpeg_source, triple)
from runtime_smoke import packet_hashes
from unix_runtime_ci import ROOT, VERSIONS, run, sha256


PACKAGE = "FfmpegDownloader.C"
PACKAGE_VERSION = "0.3.0"
FFMPEG_VERSION = "9.0"
BUNDLE_ID = "com.ffmpegdownloader.nuget-ios-smoke"
APP_NAME = "IosPackageSmoke"
RID = "iossimulator-arm64"
XC_ARCHIVE = "buildTransitive/native/FfmpegDownloader.xcframework/ios-arm64-simulator/libffmpeg_downloader.a"


def nuget_config(work, feed):
    config = ElementTree.Element("configuration")
    sources = ElementTree.SubElement(config, "packageSources")
    ElementTree.SubElement(sources, "clear")
    ElementTree.SubElement(sources, "add", key="published", value=str(feed))
    ElementTree.SubElement(sources, "add", key="nuget.org", value="https://api.nuget.org/v3/index.json")
    mapping = ElementTree.SubElement(config, "packageSourceMapping")
    ElementTree.SubElement(ElementTree.SubElement(mapping, "packageSource", key="published"),
                           "package", pattern=PACKAGE)
    ElementTree.SubElement(ElementTree.SubElement(mapping, "packageSource", key="nuget.org"),
                           "package", pattern="*")
    path = work / "NuGet.Config"
    ElementTree.ElementTree(config).write(path, encoding="utf-8", xml_declaration=True)
    return path


def build_app(work, feed):
    source = ROOT / "tests" / "dotnet-mobile"
    consumer = work / "consumer"
    shutil.copytree(source / "ios", consumer / "ios", ignore=shutil.ignore_patterns("obj", "bin"))
    shutil.copyfile(source / "NativeMux.cs", consumer / "NativeMux.cs")
    project = consumer / "ios" / f"{APP_NAME}.csproj"
    cache = work / "nuget-packages"
    log = work / "logs" / "dotnet.log"
    config = nuget_config(work, feed)
    run("dotnet", "restore", project, "--runtime", RID, "--configfile", config, "--packages", cache,
        cwd=work, log=log)

    assets = json.loads((project.parent / "obj" / "project.assets.json").read_text(encoding="utf-8"))
    library = assets["libraries"].get(f"{PACKAGE}/{PACKAGE_VERSION}", {})
    if library.get("type") != "package":
        raise ValueError(f"The consumer must restore exactly {PACKAGE} {PACKAGE_VERSION} as a package")
    package_directory = cache / library["path"]
    package_files = list(package_directory.glob("*.nupkg"))
    source_files = [path for path in feed.glob("*.nupkg")
                    if path.name.casefold() == f"{PACKAGE}.{PACKAGE_VERSION}.nupkg".casefold()]
    if len(package_files) != 1 or len(source_files) != 1 or sha256(package_files[0]) != sha256(source_files[0]):
        raise ValueError("The restored NuGet file differs from the published package")
    package_sha256 = sha256(package_files[0])
    print(f"Restored {PACKAGE} {PACKAGE_VERSION} SHA-256 {package_sha256}", flush=True)
    archive_path = package_directory / XC_ARCHIVE
    with ZipFile(package_files[0]) as package:
        if package.read(XC_ARCHIVE) != archive_path.read_bytes():
            raise ValueError("The restored XCFramework archive differs from the published package")
    archive_sha256 = sha256(archive_path)
    print(f"Restored Simulator XCFramework archive SHA-256 {archive_sha256}", flush=True)
    run("xcrun", "--sdk", "iphonesimulator", "clang", "-target", triple("iphonesimulator"),
        "-std=c23", "-Wall", "-Wextra", "-Werror", "-pedantic-errors", "-fsyntax-only",
        "-I", package_directory / "include", source / "check_layout.c", log=log)

    run("dotnet", "build", project, "--no-restore", "--configuration", "Release", "--runtime", RID,
        cwd=work, log=log)
    apps = list((project.parent / "bin" / "Release").rglob(f"{APP_NAME}.app"))
    if len(apps) != 1:
        raise ValueError(f"Expected one compiled Simulator application, found: {apps}")
    return apps[0], package_sha256, archive_sha256


def stage_app(work, app, ffmpeg, media):
    info = plistlib.loads((app / "Info.plist").read_bytes())
    if info["CFBundleIdentifier"] != BUNDLE_ID:
        raise ValueError(f"Unexpected Simulator bundle id: {info['CFBundleIdentifier']}")
    binary = app / info["CFBundleExecutable"]
    if capture("xcrun", "lipo", "-archs", binary) != "arm64":
        raise ValueError("The managed app executable is not ARM64")
    imports = capture("xcrun", "otool", "-L", binary)
    (work / "logs" / "app-imports.txt").write_text(imports + "\n", encoding="utf-8")
    if re.search(r"lib(?:av(?:format|codec|util)|swresample)[./]", imports):
        raise ValueError("The managed app links FFmpeg directly")
    flags = []
    if subprocess.run(["codesign", "-d", str(app)], capture_output=True).returncode == 0:
        flags.append("--preserve-metadata=entitlements")
    runpaths = capture("xcrun", "otool", "-l", binary)
    if "path @executable_path/Frameworks " not in runpaths:
        run("xcrun", "install_name_tool", "-add_rpath", "@executable_path/Frameworks", binary)
    embed_ffmpeg_frameworks(app, ffmpeg, FFMPEG_VERSION)
    shutil.copyfile(media, app / "input.ts")
    run("codesign", "--force", "--sign", "-", "--timestamp=none", *flags, app)
    run("codesign", "--verify", "--deep", "--strict", app)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--feed", required=True, type=Path)
    options = parser.parse_args()
    if sys.platform != "darwin" or platform.machine() != "arm64":
        parser.error("The .NET for iOS Simulator run requires an Apple silicon macOS runner")
    work = options.work.resolve()
    (work / "logs").mkdir(parents=True, exist_ok=True)
    app, package_sha256, archive_sha256 = build_app(work, options.feed.resolve(strict=True))

    sdk = "iphonesimulator"
    compiler = capture("xcrun", "--find", "clang")
    sdk_path = capture("xcrun", "--sdk", sdk, "--show-sdk-path")
    jobs = min(os.cpu_count() or 1, 8)
    source = ffmpeg_source(work, FFMPEG_VERSION, VERSIONS[FFMPEG_VERSION])
    ffmpeg = build_ios_ffmpeg(work, source, FFMPEG_VERSION, sdk, sdk_path, compiler, jobs)
    host_ffmpeg = build_host_tools(work, compiler, jobs)
    media = work / "input.ts"
    create_fixture(host_ffmpeg / "ffmpeg", media)
    stage_app(work, app, ffmpeg, media)

    device = available_simulator()
    udid = device["udid"]
    log = work / "logs" / "bootstatus.log"
    ffprobe = host_ffmpeg / "ffprobe"
    output = work / "runtime.mkv"
    run("xcrun", "simctl", "bootstatus", udid, "-b", log=log)
    try:
        exercise_app(work, udid, app, ffprobe, media, FFMPEG_VERSION, bundle_id=BUNDLE_ID, output=output)
    finally:
        if device["state"] != "Booted":
            run("xcrun", "simctl", "shutdown", udid, log=log)
    evidence = {
        "package": PACKAGE,
        "package_version": PACKAGE_VERSION,
        "package_sha256": package_sha256,
        "downloader_sha256": archive_sha256,
        "downloader_origin": f"published NuGet XCFramework: {XC_ARCHIVE}",
        "output_sha256": sha256(output),
        "runtime_identifier": RID,
        "simulator_runtime": device["runtime"],
        "ffmpeg_version": FFMPEG_VERSION,
        "video_packets": len(packet_hashes(ffprobe, output, "v:0")),
        "audio_packets": len(packet_hashes(ffprobe, output, "a:0")),
        "result": "passed",
    }
    summary = json.dumps(evidence, indent=2)
    (work / "BUILD-INFO.json").write_text(summary + "\n", encoding="utf-8")
    print(summary, flush=True)


if __name__ == "__main__":
    main()
