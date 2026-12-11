"""Verify the published FfmpegDownloader.C package in a .NET Android app."""

import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import subprocess
from xml.etree import ElementTree
from zipfile import ZipFile

from android_ci import (
    DOWNLOADER, FFMPEG_LIBRARIES, MIN_API, NDK_VERSION, ROOT, TEST_API, VERSIONS,
    adb_output, await_boot, build_ffmpeg, check_fixture, create_fixture, run, sha256,
)
from runtime_smoke import packet_hashes


ABI = "x86_64"
RID = "android-x64"
APP = "org.ffmpegdownloader.packagesmoke"
PROJECT = ROOT / "tests" / "dotnet-mobile" / "android" / "AndroidPackageSmoke.csproj"
PACKAGE_ID = "FfmpegDownloader.C"
PACKAGE_VERSION = "0.3.0"
FFMPEG_VERSION = "9.0"


def write_nuget_config(path, feed):
    root = ElementTree.Element("configuration")
    sources = ElementTree.SubElement(root, "packageSources")
    ElementTree.SubElement(sources, "clear")
    ElementTree.SubElement(sources, "add", key="published", value=str(feed))
    ElementTree.SubElement(sources, "add", key="nuget.org", value="https://api.nuget.org/v3/index.json")
    mappings = ElementTree.SubElement(root, "packageSourceMapping")
    package_feed = ElementTree.SubElement(mappings, "packageSource", key="published")
    ElementTree.SubElement(package_feed, "package", pattern=PACKAGE_ID)
    dependencies = ElementTree.SubElement(mappings, "packageSource", key="nuget.org")
    ElementTree.SubElement(dependencies, "package", pattern="*")
    ElementTree.ElementTree(root).write(path, encoding="utf-8", xml_declaration=True)


def build_app(work, sdk, prefix, feed):
    project_logs = work / "logs" / "dotnet-build.log"
    config = work / "NuGet.Config"
    write_nuget_config(config, feed)
    source = work / "runtime.ts"
    source.unlink(missing_ok=True)
    create_fixture("ffmpeg", source)
    output = work / "publish"
    properties = (
        f"-p:AndroidSdkDirectory={sdk}", f"-p:FmdFFmpegDirectory={prefix / 'lib'}",
        f"-p:FmdMediaFixture={source}", f"-p:RestorePackagesPath={work / 'nuget'}",
        "-p:UseArtifactsOutput=true", f"-p:ArtifactsPath={work / 'build'}",
    )
    run("dotnet", "restore", PROJECT, "--configfile", config, *properties, log=project_logs)
    run("dotnet", "publish", PROJECT, "-c", "Release", "--no-restore", "-o", output,
        *properties, log=project_logs)
    signed_apks = list(output.glob("*-Signed.apk"))
    if len(signed_apks) != 1:
        raise ValueError(f"Expected one signed APK, found {signed_apks}")
    return signed_apks[0], source


def verify_apk(apk, package, prefix):
    with ZipFile(package) as nuget, ZipFile(apk) as published:
        library = nuget.read(f"runtimes/{RID}/native/{DOWNLOADER}")
        downloader_entries = [name for name in published.namelist() if name.endswith("/" + DOWNLOADER)]
        if downloader_entries != [f"lib/{ABI}/{DOWNLOADER}"]:
            raise ValueError(f"Unexpected APK downloader libraries: {downloader_entries}")
        if library != published.read(downloader_entries[0]):
            raise ValueError("APK downloader differs from the published NuGet binary")
        for component in FFMPEG_LIBRARIES:
            if published.read(f"lib/{ABI}/{component}") != (prefix / "lib" / component).read_bytes():
                raise ValueError(f"APK {component} does not match the app-supplied FFmpeg build")
    return hashlib.sha256(library).hexdigest()


def verify_layout(work, package, toolchain):
    headers = work / "headers"
    headers.mkdir(exist_ok=True)
    with ZipFile(package) as nuget:
        (headers / "ffmpeg_downloader.h").write_bytes(nuget.read("include/ffmpeg_downloader.h"))
    run(toolchain / f"x86_64-linux-android{MIN_API}-clang", "-std=c23", "-fsyntax-only", "-I", headers,
        ROOT / "tests" / "dotnet-mobile" / "check_layout.c", log=work / "logs" / "abi-layout.log")


@contextmanager
def emulator(work, sdk):
    adb = sdk / "platform-tools" / "adb"
    avd_manager = sdk / "cmdline-tools" / "latest" / "bin" / "avdmanager"
    name = "fmd-dotnet"
    image = f"system-images;android-{TEST_API};google_apis;x86_64"
    avd_home = work / "avd"
    avd_home.mkdir(exist_ok=True)
    environment = dict(os.environ, ANDROID_AVD_HOME=str(avd_home))
    subprocess.run([avd_manager, "create", "avd", "--force", "--name", name, "--package", image,
                    "--path", avd_home / f"{name}.avd"], env=environment, input="no\n", text=True, check=True)
    path = work / "logs" / "emulator.log"
    with path.open("w", encoding="utf-8") as log:
        process = subprocess.Popen([sdk / "emulator" / "emulator", "-avd", name, "-no-window", "-no-audio",
                                    "-no-boot-anim", "-no-snapshot", "-gpu", "swiftshader_indirect", "-accel", "on"],
                                   env=environment, stdout=log, stderr=subprocess.STDOUT)
        try:
            try:
                await_boot(adb, process)
            except (RuntimeError, TimeoutError):
                print("\n".join(path.read_text(encoding="utf-8", errors="replace").splitlines()[-80:]), flush=True)
                raise
            yield adb
        finally:
            try:
                adb_output(adb, "emu", "kill", timeout=10)
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                process.terminate()
            try:
                process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def exercise_app(work, sdk, apk, expected_digest):
    result_log = work / "logs" / "instrumentation.log"
    output = work / "runtime.mkv"
    with emulator(work, sdk) as adb:
        abi = adb_output(adb, "shell", "getprop", "ro.product.cpu.abi").decode().strip()
        api = adb_output(adb, "shell", "getprop", "ro.build.version.sdk").decode().strip()
        if (abi, api) != (ABI, str(TEST_API)):
            raise ValueError(f"Unexpected Android emulator ABI {abi} and API {api}")
        run(adb, "install", "-r", "--abi", ABI, apk, log=result_log)
        run(adb, "shell", "am", "instrument", "-w", "-r", f"{APP}/{APP}.RuntimeSmoke", log=result_log)
        report = result_log.read_text(encoding="utf-8")
        print(report, end="", flush=True)
        expected = {
            "INSTRUMENTATION_RESULT: fmdResult=passed",
            "INSTRUMENTATION_RESULT: managedArchitecture=X64",
            f"INSTRUMENTATION_RESULT: downloaderSha256={expected_digest}",
            "INSTRUMENTATION_CODE: -1",
        }
        if not expected.issubset(report.splitlines()):
            diagnostic = adb_output(adb, "logcat", "-d", "-t", "1000")
            (work / "logs" / "logcat.txt").write_bytes(diagnostic)
            raise ValueError("The .NET Android package consumer did not complete successfully")
        output.write_bytes(adb_output(adb, "exec-out", "run-as", APP, "cat", "files/runtime.mkv"))
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--feed", type=Path, required=True)
    options = parser.parse_args()
    work = options.work.resolve()
    sdk = options.sdk.resolve()
    feed = options.feed.resolve()
    package = feed / f"{PACKAGE_ID}.{PACKAGE_VERSION}.nupkg"
    if not package.is_file():
        raise ValueError(f"Missing verified NuGet package: {package}")
    (work / "logs").mkdir(parents=True, exist_ok=True)
    toolchain = sdk / "ndk" / NDK_VERSION / "toolchains" / "llvm" / "prebuilt" / "linux-x86_64" / "bin"
    verify_layout(work, package, toolchain)
    prefix = build_ffmpeg(work, toolchain, ABI, FFMPEG_VERSION, VERSIONS[FFMPEG_VERSION], min(os.cpu_count() or 1, 8))
    apk, source = build_app(work, sdk, prefix, feed)
    library_digest = verify_apk(apk, package, prefix)
    print(f"APK contains the published downloader SHA-256 {library_digest}", flush=True)
    output = exercise_app(work, sdk, apk, library_digest)
    check_fixture("ffprobe", source, output)
    evidence = {
        "package": PACKAGE_ID,
        "package_version": PACKAGE_VERSION,
        "package_sha256": sha256(package),
        "downloader_sha256": library_digest,
        "apk_sha256": sha256(apk),
        "output_sha256": sha256(output),
        "runtime_identifier": RID,
        "emulator_android_api": TEST_API,
        "ffmpeg_version": FFMPEG_VERSION,
        "video_packets": len(packet_hashes("ffprobe", output, "v:0")),
        "audio_packets": len(packet_hashes("ffprobe", output, "a:0")),
        "result": "passed",
    }
    summary = json.dumps(evidence, indent=2)
    (work / "BUILD-INFO.json").write_text(summary + "\n", encoding="utf-8")
    print(summary, flush=True)


if __name__ == "__main__":
    main()
