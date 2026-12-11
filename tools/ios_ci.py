"""Build the iOS XCFramework and exercise its simulator slice in a signed test app."""

import argparse
import json
import os
from pathlib import Path
import platform
import plistlib
import re
import shlex
import shutil
import subprocess
import sys
import time

from unix_runtime_ci import ROOT, VERSIONS, build_ffmpeg, relocatable_linker, run, sha256

sys.path.insert(0, str(ROOT / "tests"))
from runtime_smoke import check_fixture, create_fixture


MINIMUM_OS = "15.0"
SDK_NAMES = ("iphoneos", "iphonesimulator")
FRAMEWORKS = ("libavutil", "libswresample", "libavcodec", "libavformat")
APP_NAME = "FmdRuntimeSmoke"
BUNDLE_ID = "com.ffmpegdownloader.runtime-smoke"


def capture(*arguments):
    return subprocess.check_output([str(arg) for arg in arguments], text=True, timeout=120).strip()


def triple(sdk_name):
    simulator = "-simulator" if sdk_name == "iphonesimulator" else ""
    return f"arm64-apple-ios{MINIMUM_OS}{simulator}"


def ffmpeg_source(work, version, checksum):
    archive = work / f"ffmpeg-{version}.tar.xz"
    if not archive.exists():
        partial = archive.with_suffix(".partial")
        run("curl", "--fail", "--silent", "--show-error", "--location", "--retry", "3",
            "--output", partial, f"https://ffmpeg.org/releases/{archive.name}")
        partial.replace(archive)
    if sha256(archive) != checksum:
        raise ValueError(f"SHA-256 mismatch for {archive.name}")
    source = work / f"ffmpeg-{version}"
    if not source.exists():
        run("tar", "-xf", archive, "-C", work)
    return source


def build_ios_ffmpeg(work, source, version, sdk_name, sdk_path, compiler, jobs):
    build = work / "ffmpeg-build" / sdk_name / version
    prefix = work / "ffmpeg-sdk" / sdk_name / version
    build.mkdir(parents=True, exist_ok=True)
    log = work / "logs" / f"ffmpeg-{sdk_name}-{version}.log"
    target_flags = f"-target {triple(sdk_name)}"
    run(source / "configure", f"--prefix={prefix}", "--enable-cross-compile", "--target-os=darwin",
        "--arch=aarch64", f"--sysroot={sdk_path}", f"--cc={compiler}", f"--ld={compiler}",
        f"--extra-cflags={target_flags}", f"--extra-ldflags={target_flags} -Wl,-headerpad_max_install_names",
        "--install-name-dir=@rpath", "--disable-autodetect", "--disable-asm", "--disable-network",
        "--disable-debug", "--disable-doc", "--disable-programs", "--disable-static", "--enable-shared",
        "--disable-everything", "--disable-avdevice", "--disable-avfilter", "--disable-swscale",
        "--enable-demuxer=mpegts", "--enable-muxer=matroska", "--enable-decoder=mpeg2video,mp2",
        "--enable-parser=mpegvideo,mpegaudio", cwd=build, log=log)
    run("make", "--silent", "-j", jobs, cwd=build, log=log)
    run("make", "--silent", "install", cwd=build, log=log)
    return prefix


def build_downloader(work, sdk_name, sdk_path, ffmpeg, compiler, jobs):
    build = work / "downloader" / sdk_name
    primary = ffmpeg["9.0"]
    compatible = ";".join(str(prefix) for version, prefix in ffmpeg.items() if version != "9.0")
    log = work / "logs" / f"downloader-{sdk_name}.log"
    run("cmake", "-S", ROOT, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_SYSTEM_NAME=iOS", f"-DCMAKE_C_COMPILER={compiler}", "-DCMAKE_OSX_ARCHITECTURES=arm64",
        f"-DCMAKE_OSX_SYSROOT={sdk_path}", f"-DCMAKE_OSX_DEPLOYMENT_TARGET={MINIMUM_OS}",
        "-DBUILD_TESTING=OFF", "-DFMD_BUILD_SHARED_LIBRARY=OFF", f"-DFMD_FFMPEG_ROOT={primary}",
        f"-DFMD_FFMPEG_COMPAT_ROOTS={compatible}", log=log)
    run("cmake", "--build", build, "--target", "ffmpeg_downloader", "--parallel", jobs, log=log)
    return build / "libffmpeg_downloader.a"


def build_host_tools(work, compiler, jobs):
    host = work / "host"
    (host / "logs").mkdir(parents=True, exist_ok=True)
    archive = work / "ffmpeg-9.0.tar.xz"
    shutil.copyfile(archive, host / archive.name)
    # The direct Xcode compiler path does not infer a Darwin SDK for host executables.
    sdk = capture("xcrun", "--sdk", "macosx", "--show-sdk-path")
    wrapper = host / "ffmpeg-cc"
    wrapper.write_text(f'#!/bin/sh\nexec {shlex.quote(compiler)} -isysroot {shlex.quote(sdk)} "$@"\n',
                       encoding="utf-8")
    wrapper.chmod(0o755)
    linker = relocatable_linker(host, str(wrapper), "darwin")
    return build_ffmpeg(host, "9.0", VERSIONS["9.0"], wrapper, linker, jobs, "darwin") / "bin"


def build_xcframework(work, downloader):
    headers = work / "headers"
    headers.mkdir(exist_ok=True)
    for name in ("ffmpeg_downloader.h", "ffmpeg_downloader_preset.h"):
        shutil.copyfile(ROOT / "include" / name, headers / name)
    (headers / "module.modulemap").write_text(
        'module FfmpegDownloader {\n  header "ffmpeg_downloader.h"\n'
        '  header "ffmpeg_downloader_preset.h"\n  export *\n}\n', encoding="ascii")
    package = work / "package"
    package.mkdir(exist_ok=True)
    framework = package / "FfmpegDownloader.xcframework"
    options = [option for name in SDK_NAMES for option in ("-library", downloader[name], "-headers", headers)]
    run("xcodebuild", "-create-xcframework", *options, "-output", framework,
        log=work / "logs" / "xcframework.log")
    with (framework / "Info.plist").open("rb") as data:
        slices = plistlib.load(data)["AvailableLibraries"]
    result = {}
    for item in slices:
        if item["SupportedPlatform"] != "ios" or item["SupportedArchitectures"] != ["arm64"]:
            raise ValueError(f"Unexpected XCFramework target: {item}")
        name = "iphonesimulator" if item.get("SupportedPlatformVariant") == "simulator" else "iphoneos"
        directory = framework / item["LibraryIdentifier"]
        library = directory / item["LibraryPath"]
        if sha256(library) != sha256(downloader[name]) or capture("xcrun", "lipo", "-archs", library) != "arm64":
            raise ValueError(f"Unexpected XCFramework archive bytes or architecture for {name}")
        result[name] = (library, directory / item["HeadersPath"])
    if set(result) != set(SDK_NAMES) or len(slices) != len(SDK_NAMES):
        raise ValueError("The XCFramework must include the iOS device and Simulator slices")
    return result


def build_consumer(work, sdk_name, sdk_path, compiler, packaged):
    build = work / "consumer" / sdk_name
    build.mkdir(parents=True, exist_ok=True)
    library, headers = packaged
    tests = ROOT / "tests"
    contract = build / "mobile_runtime_contract.o"
    binary = build / APP_NAME
    command = (compiler, "-target", triple(sdk_name), "-isysroot", sdk_path, "-O2", "-I", headers)
    log = work / "logs" / f"consumer-{sdk_name}.log"
    run(*command, "-std=c23", "-Wall", "-Wextra", "-Werror", "-pedantic-errors", "-c",
        tests / "mobile_runtime_contract.c", "-o", contract, log=log)
    run(*command, "-fobjc-arc", tests / "ios_runtime_app.m", contract, library,
        "-framework", "UIKit", "-framework", "Foundation", "-Wl,-rpath,@executable_path/Frameworks",
        "-o", binary, log=log)
    imports = capture("xcrun", "otool", "-L", binary)
    with log.open("a", encoding="utf-8") as output:
        output.write(f"XCFramework archive SHA-256 {sha256(library)}\n{imports}\n")
    if re.search(r"lib(?:av(?:format|codec|util)|swresample)[./]", imports):
        raise ValueError(f"The {sdk_name} consumer links FFmpeg directly")
    return binary


def plist(bundle, executable, identifier, kind, version):
    properties = {
        "CFBundleExecutable": executable, "CFBundleIdentifier": identifier,
        "CFBundleName": executable, "CFBundlePackageType": kind, "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleShortVersionString": version, "CFBundleVersion": "1", "MinimumOSVersion": MINIMUM_OS,
        "CFBundleSupportedPlatforms": ["iPhoneSimulator"],
    }
    if kind == "APPL":
        properties["UIDeviceFamily"] = [1, 2]
        properties["UIApplicationSceneManifest"] = {
            "UIApplicationSupportsMultipleScenes": False,
            "UISceneConfigurations": {"UIWindowSceneSessionRoleApplication": [{
                "UISceneConfigurationName": "Runtime smoke", "UISceneDelegateClassName": "FmdRuntimeScene",
            }]},
        }
    with (bundle / "Info.plist").open("wb") as data:
        plistlib.dump(properties, data)


def sign(path):
    run("codesign", "--force", "--sign", "-", "--timestamp=none", path)


def embed_ffmpeg_frameworks(app, ffmpeg, version):
    framework_root = app / "Frameworks"
    framework_root.mkdir(parents=True, exist_ok=True)
    external = {name: ffmpeg / "lib" / f"{name}.dylib" for name in FRAMEWORKS}
    ids = {capture("xcrun", "otool", "-D", path).splitlines()[-1].strip(): name
           for name, path in external.items()}
    for name, source in external.items():
        framework = framework_root / f"{name}.framework"
        framework.mkdir()
        target = framework / name
        shutil.copy2(source, target)
        dependencies = capture("xcrun", "otool", "-L", target).splitlines()[1:]
        changes = []
        for line in dependencies:
            dependency = line.strip().split(" (compatibility version", 1)[0]
            if dependency in ids and ids[dependency] != name:
                other = ids[dependency]
                changes.extend(("-change", dependency, f"@rpath/{other}.framework/{other}"))
        run("xcrun", "install_name_tool", "-id", f"@rpath/{name}.framework/{name}", *changes, target)
        plist(framework, name, f"com.ffmpegdownloader.fixture.{name}", "FMWK", version)
        sign(framework)


def stage_app(work, binary, media, ffmpeg, version):
    app = work / "apps" / version / f"{APP_NAME}.app"
    app.mkdir(parents=True)
    shutil.copy2(binary, app / APP_NAME)
    shutil.copyfile(media, app / "input.ts")
    plist(app, APP_NAME, BUNDLE_ID, "APPL", "1.0")
    embed_ffmpeg_frameworks(app, ffmpeg, version)
    sign(app)
    run("codesign", "--verify", "--deep", "--strict", app)
    return app


def available_simulator():
    devices = json.loads(capture("xcrun", "simctl", "list", "--json", "devices", "available"))["devices"]
    runtimes = sorted((key for key in devices if ".iOS-" in key),
                      key=lambda key: tuple(map(int, key.split(".iOS-")[1].split("-"))), reverse=True)
    for runtime in runtimes:
        for device in devices[runtime]:
            if device["isAvailable"] and device["name"].startswith("iPhone"):
                print(f"Using {runtime}: {device['name']} {device['udid']}", flush=True)
                return {**device, "runtime": runtime}
    raise RuntimeError("The runner has no installed iPhone Simulator")


def exercise_app(work, udid, app, ffprobe, media, version, bundle_id=BUNDLE_ID, output=None):
    log = work / "logs" / f"simulator-{version}.log"
    run("xcrun", "simctl", "install", udid, app, log=log)
    try:
        stderr = work / "logs" / f"app-{version}.stderr"
        run("xcrun", "simctl", "launch", f"--stderr={stderr}", udid, bundle_id, log=log)
        data = Path(capture("xcrun", "simctl", "get_app_container", udid, bundle_id, "data")) / "Documents"
        result = data / "result.txt"
        deadline = time.monotonic() + 60
        while not result.is_file() and time.monotonic() < deadline:
            time.sleep(0.25)
        status = result.read_text(encoding="utf-8").strip() if result.is_file() else "No app result received"
        if status != "pass":
            diagnostic = stderr.read_text(encoding="utf-8", errors="replace") if stderr.exists() else ""
            raise RuntimeError(f"FFmpeg {version} Simulator mux did not succeed: {status}\n{diagnostic}")
        produced = data / "output.mkv"
        check_fixture(ffprobe, media, produced)
        if output is not None:
            shutil.copyfile(produced, output)
        print(f"FFmpeg {version} Simulator mux verified audio/video payloads, track order and chapter", flush=True)
    finally:
        run("xcrun", "simctl", "uninstall", udid, bundle_id, log=log)


def stage_release(work, tested_slices):
    package = work / "package"
    revision = capture("git", "-C", ROOT, "rev-parse", "HEAD")
    (package / "SOURCE_COMMIT").write_text(revision + "\n", encoding="ascii")
    (package / "BUILD-INFO.json").write_text(json.dumps({
        "source_commit": revision, "minimum_ios": MINIMUM_OS,
        "ios-arm64": {"validation": "built and linked", "sha256": sha256(tested_slices["iphoneos"][0])},
        "iossimulator-arm64": {"validation": "app executed and packets verified",
                               "ffmpeg_runtime_tests": list(VERSIONS),
                               "sha256": sha256(tested_slices["iphonesimulator"][0])},
    }, indent=2) + "\n", encoding="utf-8")
    shutil.copyfile(ROOT / "THIRD-PARTY-NOTICES.txt", package / "THIRD-PARTY-NOTICES.txt")
    shutil.copyfile(ROOT / "docs" / "ios-runtime.md", package / "README.md")
    entries = sorted(path for path in package.rglob("*") if path.is_file() and path.name != "SHA256SUMS")
    (package / "SHA256SUMS").write_text(
        "".join(f"{sha256(path)}  {path.relative_to(package).as_posix()}\n" for path in entries), encoding="ascii")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", required=True, type=Path)
    options = parser.parse_args()
    if sys.platform != "darwin" or platform.machine() != "arm64":
        parser.error("The iOS build and Simulator test require an Apple silicon macOS runner")
    work = options.work.resolve()
    (work / "logs").mkdir(parents=True, exist_ok=True)
    compiler = capture("xcrun", "--find", "clang")
    jobs = min(os.cpu_count() or 1, 8)
    paths = {name: capture("xcrun", "--sdk", name, "--show-sdk-path") for name in SDK_NAMES}
    sources = {version: ffmpeg_source(work, version, checksum) for version, checksum in VERSIONS.items()}
    host_ffmpeg = build_host_tools(work, compiler, jobs)
    media = work / "input.ts"
    create_fixture(host_ffmpeg / "ffmpeg", media)

    downloader = {}
    ffmpeg = {}
    for name in SDK_NAMES:
        ffmpeg[name] = {version: build_ios_ffmpeg(work, source, version, name, paths[name], compiler, jobs)
                        for version, source in sources.items()}
        downloader[name] = build_downloader(work, name, paths[name], ffmpeg[name], compiler, jobs)
    packaged = build_xcframework(work, downloader)
    binaries = {name: build_consumer(work, name, paths[name], compiler, packaged[name]) for name in SDK_NAMES}

    device = available_simulator()
    udid = device["udid"]
    run("xcrun", "simctl", "bootstatus", udid, "-b", log=work / "logs" / "bootstatus.log")
    try:
        for version, sdk in ffmpeg["iphonesimulator"].items():
            app = stage_app(work, binaries["iphonesimulator"], media, sdk, version)
            exercise_app(work, udid, app, host_ffmpeg / "ffprobe", media, version)
    finally:
        if device["state"] != "Booted":
            run("xcrun", "simctl", "shutdown", udid, log=work / "logs" / "bootstatus.log")
    stage_release(work, packaged)


if __name__ == "__main__":
    main()
